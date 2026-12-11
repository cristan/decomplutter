#include "pch.h"
#include "Ssa.h"
#include "CodeAnalyzer.h"
#include "DartFunction.h"
#include "FunctionCfg.h"
#include "il.h"
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

// On-the-fly SSA construction (Braun, Buchwald, Hack, Leißa, Mallon, Zwinkau, CC 2013) over a
// function's committed CFG, run at dump time. It names the single reaching definition of every
// GP register and frame slot so each use's def can be shown, and folds stack spills and register
// moves to their source value. Nothing in the IL is mutated; the result is address-keyed
// annotation text the render loop appends. A value is named by the address of the instruction
// that defines it (v@<addr>); a phi by the address of the join block that carries it (phi@<addr>),
// disambiguated at a use by the register the use reads.

bool Var::operator<(const Var& other) const {
	if (slot != other.slot)
		return !slot;
	if (!slot)
		return reg < other.reg;
	if (offset != other.offset)
		return offset < other.offset;
	return width < other.width;
}

namespace {

// SSA register variables: the caller-saved R0-R14 and the four callee-saved R19/R20/R23/R25.
// Everything else Dart reserves to a fixed role (SP, TMP, NULL, THR, PP, HEAP, FP, LR, ZR,
// DISPATCH_TABLE, CODE_REG, platform R18) and never holds a program value.
bool isSsaReg(int reg) {
	if (reg >= 0 && reg <= 14)
		return true;
	return reg == 19 || reg == 20 || reg == 23 || reg == 25;
}

std::string regName(int reg) {
	return A64::Register{ (A64::Register::Value)reg }.Name();
}

std::string slotName(int offset) {
	return std::format("[fp,{:#x}]", offset);
}

Var RegVar(int reg) {
	Var var;
	var.reg = reg;
	return var;
}

Var SlotVar(int offset, int width) {
	Var var;
	var.slot = true;
	var.offset = offset;
	var.width = width;
	return var;
}

// A frame load or store read out of a disassembly line, keeping the x/w width the shared
// parser discards: "stur x5, [fp, #-0x20]" -> {isLoad=false, reg=5, offset=-0x20, width=8}.
struct FpMemOp {
	bool isLoad;
	int reg;
	int offset;
	int width;
};

std::optional<FpMemOp> parseFpMemOp(const char* asmLine) {
	std::string text(asmLine);
	const auto firstSpace = text.find(' ');
	if (firstSpace == std::string::npos)
		return std::nullopt;
	const auto mnem = text.substr(0, firstSpace);
	bool isLoad;
	if (mnem == "ldr" || mnem == "ldur")
		isLoad = true;
	else if (mnem == "str" || mnem == "stur")
		isLoad = false;
	else
		return std::nullopt;

	auto i = text.find_first_not_of(' ', firstSpace);
	if (i == std::string::npos || (text[i] != 'x' && text[i] != 'w'))
		return std::nullopt;
	const int width = text[i] == 'x' ? 8 : 4;
	++i;
	int reg = 0;
	bool hasReg = false;
	while (i < text.size() && std::isdigit((unsigned char)text[i])) {
		reg = reg * 10 + (text[i] - '0');
		++i;
		hasReg = true;
	}
	if (!hasReg)
		return std::nullopt;

	const auto lbracket = text.find('[', i);
	if (lbracket == std::string::npos)
		return std::nullopt;
	const auto base = lbracket + 1;
	const bool bareFp = text.compare(base, 3, "fp]") == 0;
	if (text.compare(base, 3, "fp,") != 0 && !bareFp)
		return std::nullopt;

	const auto close = text.find(']', lbracket);
	const auto hash = text.find('#', lbracket);
	if (hash == std::string::npos || close == std::string::npos || hash > close)
		// "[fp]" accesses slot 0; "[fp, xN]" is a computed address, not a fixed slot.
		return bareFp ? std::optional<FpMemOp>{ FpMemOp{ isLoad, reg, 0, width } } : std::nullopt;
	return FpMemOp{ isLoad, reg, (int)std::strtol(text.c_str() + hash + 1, nullptr, 0), width };
}

std::string mnemonicOf(const char* text) {
	std::string mnem;
	for (int i = 0; i < (int)sizeof(AsmText::text) && text[i] && text[i] != ' '; ++i)
		mnem += text[i];
	return mnem;
}

// The GP register numbers an assembly line mentions, in operand order. A register token starts
// after an operand separator, so the x in an 0x... immediate is not mistaken for a register, and
// a reserved register already rendered as a name (SP/NULL/THR/PP/HEAP/fp/lr) carries no x/w digit.
std::vector<int> registerTokens(const char* text) {
	std::vector<int> out;
	for (int i = 0; i < (int)sizeof(AsmText::text) && text[i]; ++i) {
		const char ch = text[i];
		if (ch != 'x' && ch != 'w')
			continue;
		const char prev = i == 0 ? ' ' : text[i - 1];
		if (prev != ' ' && prev != ',' && prev != '[' && prev != '(')
			continue;
		int j = i + 1;
		int num = 0;
		bool has = false;
		while (j < (int)sizeof(AsmText::text) && text[j] >= '0' && text[j] <= '9') {
			num = num * 10 + (text[j] - '0');
			++j;
			has = true;
		}
		if (has && num <= 31) {
			const char after = j < (int)sizeof(AsmText::text) ? text[j] : '\0';
			if (!std::isalnum((unsigned char)after))
				out.push_back(num);
		}
		i = j - 1;
	}
	return out;
}

// Mnemonics whose first register operand is a source, not a destination: pure compares, stores,
// and branches. Everything else that reaches the opaque-arithmetic path writes its first operand.
bool writesNoRegister(const std::string& mnem) {
	static const std::set<std::string> set = {
		"cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fccmp",
		"str", "strb", "strh", "stur", "sturb", "sturh", "stp", "stnp", "stlr", "stlrb", "stlrh",
		"b", "bl", "blr", "br", "ret", "cbz", "cbnz", "tbz", "tbnz",
	};
	if (set.count(mnem))
		return true;
	return mnem.size() > 2 && mnem[0] == 'b' && mnem[1] == '.';
}

// A load-pair writes its first two register operands; the rest are address operands.
bool isLoadPair(const std::string& mnem) {
	return mnem == "ldp" || mnem == "ldnp" || mnem == "ldpsw";
}

// Whether il calls a SubtypeNTestCache stub. Such a stub follows TypeTestABI: it returns its result
// in kSubtypeTestCacheResultReg, and TypeTestABI declares kNonPreservedAbiRegisters as the registers it may change.
bool callsSubtypeTestCacheStub(ILInstr* il) {
	static const std::regex stubNames(R"(Subtype\dTestCacheStub)");
	if (il->Kind() != ILInstr::Call)
		return false;
	auto* fn = static_cast<CallInstr*>(il)->GetFunction();
	return fn != nullptr && std::regex_match(fn->FullName(), stubNames);
}

// The registers a direct call passes arguments in: those the called function reads its parameters from.
std::vector<int> argumentRegisters(ILInstr* il) {
	std::vector<int> regs;
	if (il->Kind() != ILInstr::Call)
		return regs;
	auto* callee = static_cast<CallInstr*>(il)->GetFunction();
	if (callee == nullptr || callee->IsStub() || callee->AsFunction()->GetAnalyzedData() == nullptr)
		return regs;
	for (const auto& param : callee->AsFunction()->GetAnalyzedData()->params.params)
		if (param.paramReg.IsSet())
			regs.push_back((int)param.paramReg);
	return regs;
}

class SsaBuilder {
public:
	SsaBuilder(const FunctionCfg& cfg, const std::vector<AsmText>& asmTexts,
		const std::vector<std::unique_ptr<ILInstr>>& il_insns, FnParams& params,
		const std::map<int, int>& stackParamOffsets, bool isRecovered,
		const std::unordered_set<DartFnBase*>& withUnboxedRecordReturn,
		const std::unordered_set<int64_t>& selectorsWithUnboxedRecordReturn)
		: cfg(cfg), asmTexts(asmTexts), il_insns(il_insns), params(params),
		stackParamOffsets(stackParamOffsets), isRecovered(isRecovered), withUnboxedRecordReturn(withUnboxedRecordReturn),
		selectorsWithUnboxedRecordReturn(selectorsWithUnboxedRecordReturn) {}

	SsaAnnotations Build();

private:
	const FunctionCfg& cfg;
	const std::vector<AsmText>& asmTexts;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	FnParams& params;
	const std::map<int, int>& stackParamOffsets;
	bool isRecovered;
	const std::unordered_set<DartFnBase*>& withUnboxedRecordReturn;
	const std::unordered_set<int64_t>& selectorsWithUnboxedRecordReturn;

	const std::vector<CfgBlock>* blocks = nullptr;
	const std::vector<int>* idom = nullptr;
	int numBlocks = 0;

	std::vector<std::unique_ptr<SsaValue>> pool;
	SsaReachingDefs reaching;
	std::map<Var, std::vector<SsaValue*>> currentDef;
	std::vector<bool> sealed;
	std::vector<int> filledPreds;
	std::vector<int> reachablePredCount;
	std::vector<std::vector<int>> reachablePreds;
	std::vector<std::vector<std::pair<Var, SsaValue*>>> incompletePhis;
	std::vector<std::vector<SsaValue*>> phisByBlock;
	std::vector<std::vector<ILInstr*>> bucket;
	std::set<std::pair<int, int>> everWrittenSlots;
	// The bytes the current block's register pushes have added to the stack, minus what its pops have removed.
	int pushedBytes = 0;
	// The value each of those pushes stored, keyed by its slot's depth: pushedBytes counted up to and including that slot.
	std::map<int, SsaValue*> pushedValues;
	std::unordered_map<uint64_t, const AsmText*> asmByAddr;
	std::vector<uint64_t> blockStart;

	struct UseRecord {
		bool ilLine;
		uint64_t addr;
		std::string label;
		SsaValue* value;
	};
	std::vector<UseRecord> useRecords;

	SsaValue* alloc(SsaValue::Kind kind, const Var& var, int block, uint64_t defAddr) {
		auto value = std::make_unique<SsaValue>();
		value->kind = kind;
		value->var = var;
		value->block = block;
		value->defAddr = defAddr;
		SsaValue* raw = value.get();
		pool.push_back(std::move(value));
		return raw;
	}
	SsaValue* newDef(const Var& var, int block, uint64_t addr) { return alloc(SsaValue::Def, var, block, addr); }
	SsaValue* newClobbered(const Var& var, int block, uint64_t addr) { return alloc(SsaValue::Clobbered, var, block, addr); }
	SsaValue* newLiveIn(const Var& var, int block) { return alloc(SsaValue::LiveIn, var, block, 0); }
	SsaValue* newPhi(const Var& var, int block) {
		SsaValue* phi = alloc(SsaValue::Phi, var, block, (*blocks)[block].startAddr);
		phisByBlock[block].push_back(phi);
		return phi;
	}
	SsaValue* newParam(int index) {
		SsaValue* value = alloc(SsaValue::Param, RegVar(0), 0, 0);
		value->paramIndex = index;
		return value;
	}

	SsaValue* resolve(SsaValue* value) {
		int guard = (int)pool.size() + 1;
		while (value && value->replacedBy && guard-- > 0)
			value = value->replacedBy;
		return value;
	}

	void writeVariable(const Var& var, int block, SsaValue* value) {
		auto& column = currentDef[var];
		if ((int)column.size() != numBlocks)
			column.assign(numBlocks, nullptr);
		column[block] = value;
	}
	SsaValue* readVariable(const Var& var, int block) {
		auto& column = currentDef[var];
		if ((int)column.size() != numBlocks)
			column.assign(numBlocks, nullptr);
		if (column[block]) {
			// Trivial-phi removal defers the rewrite to resolve(); path-compress here so a
			// removed phi is never handed out as an operand or copied into another block.
			SsaValue* value = resolve(column[block]);
			column[block] = value;
			return value;
		}
		return readVariableRecursive(var, block);
	}
	SsaValue* readVariableRecursive(const Var& var, int block) {
		SsaValue* value;
		if (!sealed[block]) {
			value = newPhi(var, block);
			incompletePhis[block].push_back({ var, value });
		}
		else if (reachablePreds[block].empty()) {
			value = newLiveIn(var, block);   // a value live on entry, not a fabricated phi
		}
		else if (reachablePreds[block].size() == 1) {
			value = readVariable(var, reachablePreds[block][0]);
		}
		else {
			value = newPhi(var, block);
			writeVariable(var, block, value);   // break cycles before recursing into predecessors
			value = addPhiOperands(var, value);
		}
		writeVariable(var, block, value);
		return value;
	}
	SsaValue* addPhiOperands(const Var& var, SsaValue* phi) {
		for (int pred : reachablePreds[phi->block]) {
			SsaValue* operand = readVariable(var, pred);
			phi->operands.push_back(operand);
			operand->users.push_back(phi);
		}
		return tryRemoveTrivialPhi(phi);
	}
	SsaValue* tryRemoveTrivialPhi(SsaValue* phi) {
		if (phi->replacedBy)
			return resolve(phi);
		SsaValue* same = nullptr;
		for (SsaValue* operand : phi->operands) {
			operand = resolve(operand);
			if (operand == phi || operand == same)
				continue;
			if (same != nullptr)
				return phi;   // at least two distinct operands: a real join value
			same = operand;
		}
		if (same == nullptr)
			return phi;   // zero distinct operands: undefined/self-referential, do not fabricate
		phi->replacedBy = same;
		std::vector<SsaValue*> users;
		for (SsaValue* user : phi->users)
			if (user != phi)
				users.push_back(user);
		for (SsaValue* user : users)
			same->users.push_back(user);
		for (SsaValue* user : users)
			if (user->kind == SsaValue::Phi && user != phi && !user->replacedBy)
				tryRemoveTrivialPhi(user);
		return same;
	}
	void sealBlock(int block) {
		const auto pending = incompletePhis[block];
		for (const auto& entry : pending)
			addPhiOperands(entry.first, entry.second);
		sealed[block] = true;
	}

	void recordUse(bool ilLine, uint64_t addr, std::string label, SsaValue* value) {
		useRecords.push_back({ ilLine, addr, std::move(label), value });
	}
	void useRegister(int reg, int block, bool ilLine, uint64_t addr) {
		if (!isSsaReg(reg))
			return;
		SsaValue* value = readVariable(RegVar(reg), block);
		recordUse(ilLine, addr, regName(reg), value);
		reaching.useOf[{ addr, reg }] = value;
	}
	void defineRegister(int reg, int block, uint64_t addr) {
		if (isSsaReg(reg)) {
			SsaValue* def = newDef(RegVar(reg), block, addr);
			writeVariable(RegVar(reg), block, def);
			reaching.defOf[{ addr, reg }] = def;
		}
	}
	void threadMove(int dst, int src, int block, uint64_t addr, bool ilLine) {
		if (isSsaReg(src)) {
			SsaValue* value = readVariable(RegVar(src), block);
			recordUse(ilLine, addr, regName(src), value);
			if (isSsaReg(dst))
				writeVariable(RegVar(dst), block, value);
		}
		else if (isSsaReg(dst)) {
			writeVariable(RegVar(dst), block, newDef(RegVar(dst), block, addr));
		}
	}
	void clobber(int block, uint64_t addr) {
		for (int reg = 0; reg <= 14; ++reg)
			clobberRegister(reg, block, addr);
	}
	void clobberRegister(int reg, int block, uint64_t addr) {
		writeVariable(RegVar(reg), block, newClobbered(RegVar(reg), block, addr));
	}

	int blockContaining(uint64_t addr) {
		const auto it = std::upper_bound(blockStart.begin(), blockStart.end(), addr);
		if (it == blockStart.begin())
			return -1;
		return (int)(it - blockStart.begin()) - 1;
	}

	void seedParams() {
		const int lastStackParamIndex = stackParamOffsets.empty() ? -1 : stackParamOffsets.rbegin()->first;
		std::vector<SsaValue*> valueOfParam;
		for (int i = 0; i < std::max(params.NumParam(), lastStackParamIndex + 1); ++i)
			valueOfParam.push_back(newParam(i));
		for (const auto& [index, offset] : stackParamOffsets) {
			writeVariable(SlotVar(offset, 8), 0, valueOfParam[index]);
			everWrittenSlots.insert({ offset, 8 });
		}
		for (int i = 0; i < params.NumParam(); ++i) {
			const auto& param = params[i];
			SsaValue* value = valueOfParam[i];
			if (param.valReg.IsSet() && isSsaReg((int)param.valReg))
				writeVariable(RegVar((int)param.valReg), 0, value);
			if (param.paramReg.IsSet() && isSsaReg((int)param.paramReg))
				writeVariable(RegVar((int)param.paramReg), 0, value);
			if (param.localOffset != 0) {
				writeVariable(SlotVar(param.localOffset, 8), 0, value);
				everWrittenSlots.insert({ param.localOffset, 8 });
			}
		}
	}

	// Whether the line at addr calls native code through FFI: a blr that Dart makes after mov sp, SP,
	// which switches to the native stack, with at most stores to the thread (such as its vm_tag) in between.
	// Native code may change r0 to r18, and returns its result in r0, or in r0 and r1 for a struct of two words,
	// so the call defines both.
	bool isNativeCall(uint64_t addr) {
		static const std::regex blr(R"(^blr +x\d+\s*$)");
		static const std::regex toNativeStack(R"(^mov +sp, SP\s*$)");
		static const std::regex threadStore(R"(^str +\w+, \[THR, #)");
		const auto call = asmByAddr.find(addr);
		if (call == asmByAddr.end() || !std::regex_match(call->second->text, blr))
			return false;
		for (uint64_t at = addr - 4;; at -= 4) {
			const auto line = asmByAddr.find(at);
			if (line == asmByAddr.end())
				return false;
			if (std::regex_match(line->second->text, toNativeStack))
				return true;
			if (!std::regex_search(line->second->text, threadStore))
				return false;
		}
	}

	void parseUnknown(uint64_t addr, int block) {
		const auto found = asmByAddr.find(addr);
		if (found == asmByAddr.end())
			return;
		const char* text = found->second->text;

		if (isNativeCall(addr)) {
			for (int reg : registerTokens(text))
				useRegister(reg, block, false, addr);
			clobber(block, addr);
			defineRegister(0, block, addr);
			defineRegister(1, block, addr);
			return;
		}

		if (const auto op = parseFpMemOp(text)) {
			if (!isSsaReg(op->reg))
				return;
			const Var slot = SlotVar(op->offset, op->width);
			if (op->isLoad) {
				SsaValue* value = everWrittenSlots.count({ op->offset, op->width })
					? readVariable(slot, block)
					: newDef(RegVar(op->reg), block, addr);   // caller argument or never-stored slot
				writeVariable(RegVar(op->reg), block, value);
				recordUse(false, addr, regName(op->reg), value);
			}
			else {
				SsaValue* value = readVariable(RegVar(op->reg), block);
				writeVariable(slot, block, value);
				everWrittenSlots.insert({ op->offset, op->width });
				recordUse(false, addr, slotName(op->offset), value);
			}
			return;
		}

		const std::string mnem = mnemonicOf(text);
		const std::vector<int> regs = registerTokens(text);
		if (mnem == "mov" && regs.size() == 2) {
			threadMove(regs[0], regs[1], block, addr, false);
			return;
		}
		if (isLoadPair(mnem) && regs.size() >= 2) {
			for (size_t i = 2; i < regs.size(); ++i)
				useRegister(regs[i], block, false, addr);
			defineRegister(regs[0], block, addr);
			defineRegister(regs[1], block, addr);
			return;
		}
		const bool firstIsDef = !writesNoRegister(mnem);
		int defReg = -1;
		for (size_t i = 0; i < regs.size(); ++i) {
			if (i == 0 && firstIsDef) {
				if (isSsaReg(regs[i]))
					defReg = regs[i];
				continue;
			}
			useRegister(regs[i], block, false, addr);
		}
		if (defReg >= 0)
			writeVariable(RegVar(defReg), block, newDef(RegVar(defReg), block, addr));
	}

	void applyInstr(ILInstr* il, int block) {
		const uint64_t addr = il->Start();
		switch (il->Kind()) {
		case ILInstr::MoveReg: {
			auto* move = static_cast<MoveRegInstr*>(il);
			threadMove((int)move->dstReg, (int)move->srcReg, block, addr, true);
			break;
		}
		case ILInstr::DecompressPointer:
			break;   // value-preserving in place: keep the register's reaching def, define nothing
		case ILInstr::LoadValue: {
			const auto load = il->GetRegisterLoad();
			if (load.reg.IsSet())
				defineRegister((int)load.reg, block, addr);
			break;
		}
		case ILInstr::LoadField: {
			auto* field = static_cast<LoadFieldInstr*>(il);
			useRegister((int)field->objReg, block, true, addr);
			defineRegister((int)field->dstReg, block, addr);
			break;
		}
		case ILInstr::StoreField: {
			auto* field = static_cast<StoreFieldInstr*>(il);
			useRegister((int)field->valReg, block, true, addr);
			useRegister((int)field->objReg, block, true, addr);
			break;
		}
		case ILInstr::LoadArrayElement: {
			auto* load = static_cast<LoadArrayElementInstr*>(il);
			useRegister((int)load->arrReg, block, true, addr);
			if (load->idx.kind == VarStorage::Register)
				useRegister((int)load->idx.reg, block, true, addr);
			defineRegister((int)load->dstReg, block, addr);
			break;
		}
		case ILInstr::StoreArrayElement: {
			auto* store = static_cast<StoreArrayElementInstr*>(il);
			useRegister((int)store->valReg, block, true, addr);
			useRegister((int)store->arrReg, block, true, addr);
			if (store->idx.kind == VarStorage::Register)
				useRegister((int)store->idx.reg, block, true, addr);
			break;
		}
		case ILInstr::LoadClassId: {
			auto* load = static_cast<LoadClassIdInstr*>(il);
			useRegister((int)load->objReg, block, true, addr);
			defineRegister((int)load->cidReg, block, addr);
			break;
		}
		case ILInstr::LoadTaggedClassIdMayBeSmi: {
			auto* load = static_cast<LoadTaggedClassIdMayBeSmiInstr*>(il);
			useRegister((int)load->objReg, block, true, addr);
			defineRegister((int)load->taggedCidReg, block, addr);
			break;
		}
		case ILInstr::LoadInt32: {
			auto* unbox = static_cast<LoadInt32Instr*>(il);
			useRegister((int)unbox->srcObjReg, block, true, addr);
			defineRegister((int)unbox->dstReg, block, addr);
			break;
		}
		case ILInstr::BoxInt64: {
			auto* box = static_cast<BoxInt64Instr*>(il);
			useRegister((int)box->srcReg, block, true, addr);   // read before the inline allocation clobbers
			clobberRegister((int)BoxInt64Instr::tempReg, block, addr);
			defineRegister((int)box->objReg, block, addr);
			break;
		}
		case ILInstr::WriteBarrier: {
			auto* barrier = static_cast<WriteBarrierInstr*>(il);
			useRegister((int)barrier->valReg, block, true, addr);
			useRegister((int)barrier->objReg, block, true, addr);
			break;
		}
		case ILInstr::TestType: {
			auto* test = static_cast<TestTypeInstr*>(il);
			useRegister((int)test->srcReg, block, true, addr);
			break;
		}
		case ILInstr::BranchIfSmi: {
			auto* branch = static_cast<BranchIfSmiInstr*>(il);
			useRegister((int)branch->objReg, block, true, addr);
			break;
		}
		case ILInstr::Compare: {
			auto* compare = static_cast<CompareInstr*>(il);
			if (compare->lhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)compare->lhs.reg, block, true, addr);
			if (compare->rhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)compare->rhs.reg, block, true, addr);
			break;
		}
		case ILInstr::ConditionalBranch: {
			auto* branch = static_cast<ConditionalBranchInstr*>(il);
			if (branch->form != ConditionalBranchInstr::Form::Flags)
				useRegister((int)branch->reg, block, true, addr);
			break;
		}
		case ILInstr::BinaryOp: {
			auto* binop = static_cast<BinaryOpInstr*>(il);
			if (binop->lhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)binop->lhs.reg, block, true, addr);
			if (binop->rhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)binop->rhs.reg, block, true, addr);
			defineRegister((int)binop->dstReg, block, addr);
			break;
		}
		case ILInstr::UnaryOp: {
			auto* unop = static_cast<UnaryOpInstr*>(il);
			useRegister((int)unop->srcReg, block, true, addr);
			defineRegister((int)unop->dstReg, block, addr);
			break;
		}
		case ILInstr::Select: {
			auto* select = static_cast<SelectInstr*>(il);
			if (select->form == SelectInstr::Form::Csel) {
				useRegister((int)select->trueVal.reg, block, true, addr);
				useRegister((int)select->falseVal.reg, block, true, addr);
			}
			defineRegister((int)select->dstReg, block, addr);
			break;
		}
		case ILInstr::Call:
		case ILInstr::GdtCall:
		case ILInstr::ClosureCall:
			if (callsSubtypeTestCacheStub(il)) {
				for (int reg = 0; reg <= 14; ++reg)
					if (dart::TypeTestABI::kNonPreservedAbiRegisters & (1 << reg))
						clobberRegister(reg, block, addr);
				defineRegister((int)dart::TypeTestABI::kSubtypeTestCacheResultReg, block, addr);
				break;
			}
			if (IsCallTo(il, "AllocateArrayStub"))
				useRegister(2, block, true, addr);   // the element count, as a Smi
			for (int reg : argumentRegisters(il))
				useRegister(reg, block, true, addr);
			clobber(block, addr);
			defineRegister(0, block, addr);   // the call result is R0
			if (il->Kind() == ILInstr::Call && withUnboxedRecordReturn.contains(static_cast<CallInstr*>(il)->GetFunction()))
				defineRegister(1, block, addr);
			if (il->Kind() == ILInstr::GdtCall && selectorsWithUnboxedRecordReturn.contains(static_cast<GdtCallInstr*>(il)->Offset()))
				defineRegister(1, block, addr);
			break;
		case ILInstr::AllocateObject: {
			auto* allocate = static_cast<AllocateObjectInstr*>(il);
			clobberRegister((int)allocate->tempReg, block, addr);
			defineRegister((int)allocate->dstReg, block, addr);
			break;
		}
		case ILInstr::SetupParameters:
			break;   // parameters are seeded into the entry block before the walk
		case ILInstr::CallLeafRuntime:
			clobber(block, addr);
			break;
		default: {
			const auto effect = il->ForwardingEffect();
			useRegister((int)effect.read, block, true, addr);
			if (effect.clobbersAll)
				clobber(block, addr);
			defineRegister((int)effect.written, block, addr);
			break;
		}
		}
	}

	// Applies the line at addr if it pushes one or two registers on SP ([SP, #-n]!) or pops them ([SP], #n),
	// and returns whether the line is one.
	// A pop gets the value a push in the same block stored in its slot, so a register saved and restored around a call
	// keeps its value. Without such a push, the popped register gets a new value.
	// A push shows the stored value in the dump, but expressions don't count it as a use: it only saves the value for the pop.
	bool applyPushOrPop(uint64_t addr, int block) {
		static const std::regex pushOrPop(R"(^(str|stp|ldr|ldp) +(\w+), (?:(\w+), )?\[SP(?:, #-(0x[0-9a-f]+|\d+)\]!|\], #(0x[0-9a-f]+|\d+))\s*$)");
		const auto found = asmByAddr.find(addr);
		std::cmatch match;
		if (found == asmByAddr.end() || !std::regex_match(found->second->text, match, pushOrPop))
			return false;
		const bool isPush = match[4].matched;
		const int bytes = std::stoi(isPush ? match[4].str() : match[5].str(), nullptr, 0);
		std::vector<int> regs;
		for (int group : { 2, 3 }) {
			if (!match[group].matched)
				continue;
			const std::string name = match[group].str();
			const bool isXRegister = name[0] == 'x' && name.size() > 1 && std::isdigit((unsigned char)name[1]);
			regs.push_back(isXRegister ? std::stoi(name.substr(1)) : -1);
		}
		const int bytesPerReg = bytes / (int)regs.size();
		if (isPush)
			pushedBytes += bytes;
		for (int i = 0; i < (int)regs.size(); ++i) {
			const int depth = pushedBytes - i * bytesPerReg;
			if (isPush) {
				SsaValue* value = isSsaReg(regs[i]) ? readVariable(RegVar(regs[i]), block) : nullptr;
				if (value != nullptr)
					recordUse(false, addr, regName(regs[i]), value);
				pushedValues[depth] = value;
				continue;
			}
			if (!isSsaReg(regs[i]))
				continue;
			const auto slot = pushedValues.find(depth);
			if (slot != pushedValues.end() && slot->second != nullptr)
				writeVariable(RegVar(regs[i]), block, slot->second);
			else
				defineRegister(regs[i], block, addr);
		}
		if (!isPush)
			pushedBytes -= bytes;
		return true;
	}

	void fillBlock(int block) {
		pushedValues.clear();
		pushedBytes = 0;
		for (ILInstr* il : bucket[block]) {
			const auto kind = il->Kind();
			if ((kind == ILInstr::SaveRegister || kind == ILInstr::RestoreRegister || kind == ILInstr::Unknown) && applyPushOrPop(il->Start(), block))
				continue;
			if (kind == ILInstr::Unknown)
				parseUnknown(il->Start(), block);
			else
				applyInstr(il, block);
		}
	}

	std::string paramName(int index) {
		if (index >= 0 && index < params.NumParam()) {
			const auto& name = params[index].name;
			if (!isRecovered && !name.empty() && name != "_")
				return name;
		}
		return params.ArgName(index);
	}
	std::string nameOf(SsaValue* value) {
		value = resolve(value);
		if (!value)
			return "?";
		switch (value->kind) {
		case SsaValue::Param:
			return paramName(value->paramIndex);
		case SsaValue::Phi:
			return std::format("phi@{:#x}", value->defAddr);
		case SsaValue::Clobbered:
			return std::format("clob@{:#x}", value->defAddr);
		case SsaValue::LiveIn:
			return value->var.slot ? "in" + slotName(value->var.offset) : "in@" + regName(value->var.reg);
		case SsaValue::Def:
			return std::format("v@{:#x}", value->defAddr);
		}
		return "?";
	}

	SsaAnnotations render() {
		SsaAnnotations out;
		for (const auto& use : useRecords) {
			const std::string piece = use.label + "=" + nameOf(use.value);
			auto& hints = use.ilLine ? out.ilHint : out.asmHint;
			std::string& line = hints[use.addr];
			line += line.empty() ? "  ; ssa " + piece : ", " + piece;
		}

		for (int block = 0; block < numBlocks; ++block) {
			if ((*idom)[block] == -1 || reachablePredCount[block] < 2)
				continue;
			std::vector<SsaValue*> survivors;
			for (SsaValue* phi : phisByBlock[block]) {
				if (phi->replacedBy)
					continue;
				std::set<SsaValue*> distinct;
				for (SsaValue* operand : phi->operands) {
					SsaValue* resolved = resolve(operand);
					if (resolved != phi)
						distinct.insert(resolved);
				}
				if (distinct.size() >= 2)
					survivors.push_back(phi);
			}
			std::sort(survivors.begin(), survivors.end(),
				[](SsaValue* a, SsaValue* b) { return a->var < b->var; });
			std::string header;
			for (SsaValue* phi : survivors) {
				const std::string varName = phi->var.slot ? slotName(phi->var.offset) : regName(phi->var.reg);
				std::string operands;
				for (size_t i = 0; i < phi->operands.size(); ++i)
					operands += (i ? ", " : "") + nameOf(phi->operands[i]);
				header += std::format("    // phi@{:#x} {} = phi({})\n", (*blocks)[block].startAddr, varName, operands);
			}
			if (!header.empty())
				out.phiHeader[(*blocks)[block].startAddr] = header;
		}
		return out;
	}
};

SsaAnnotations SsaBuilder::Build() {
	blocks = &cfg.Blocks();
	idom = &cfg.Idom();
	numBlocks = (int)blocks->size();
	if (numBlocks == 0)
		return {};
	if (cfg.IsIrreducible())
		return {};

	sealed.assign(numBlocks, false);
	filledPreds.assign(numBlocks, 0);
	reachablePredCount.assign(numBlocks, 0);
	reachablePreds.assign(numBlocks, {});
	incompletePhis.assign(numBlocks, {});
	phisByBlock.assign(numBlocks, {});
	bucket.assign(numBlocks, {});

	for (const auto& block : *blocks)
		blockStart.push_back(block.startAddr);
	for (int block = 0; block < numBlocks; ++block) {
		if ((*idom)[block] == -1)
			continue;
		for (int pred : (*blocks)[block].preds)
			if ((*idom)[pred] != -1) {
				reachablePreds[block].push_back(pred);
				++reachablePredCount[block];
			}
	}

	for (const auto& at : asmTexts)
		asmByAddr[at.addr] = &at;
	for (const auto& at : asmTexts)
		if (const auto op = parseFpMemOp(at.text); op && !op->isLoad && isSsaReg(op->reg))
			everWrittenSlots.insert({ op->offset, op->width });

	uint64_t rangeEnd = 0;
	for (const auto& il : il_insns) {
		if (il->Start() < rangeEnd)
			continue;   // absorbed into a preceding instruction's range
		const int block = blockContaining(il->Start());
		if (block >= 0 && (*idom)[block] != -1)
			bucket[block].push_back(il.get());
		rangeEnd = il->End();
	}

	seedParams();

	const auto& postorder = cfg.PostOrder();
	for (auto it = postorder.rbegin(); it != postorder.rend(); ++it) {
		const int block = *it;
		if ((*idom)[block] == -1)
			continue;
		if (!sealed[block] && reachablePredCount[block] == 0)
			sealBlock(block);
		fillBlock(block);
		for (int succ : (*blocks)[block].succs) {
			if ((*idom)[succ] == -1)
				continue;
			++filledPreds[succ];
			if (!sealed[succ] && filledPreds[succ] == reachablePredCount[succ])
				sealBlock(succ);
		}
	}
	for (int block = 0; block < numBlocks; ++block)
		if ((*idom)[block] != -1 && !sealed[block])
			sealBlock(block);

	SsaAnnotations out = render();
	// Resolve each use through replacedBy, so a use recorded against a trivial phi that was later
	// removed ends up at the phi's replacement. render() already does this per name while building
	// the hint strings; the exposed use map needs it done up front.
	for (auto& entry : reaching.useOf)
		entry.second = resolve(entry.second);
	// The reaching def of r0 at each return, read after render() so the recovered phi headers are
	// already fixed: a new phi created here never reaches the dump. A plain read, not a recordUse,
	// so the ret line carries no ssa hint and the dump stays byte-identical.
	for (const auto& il : il_insns) {
		if (il->Kind() != ILInstr::Return)
			continue;
		const int block = blockContaining(il->Start());
		if (block >= 0 && (*idom)[block] != -1)
			reaching.returnOf[il->Start()] = resolve(readVariable(RegVar(0), block));
	}
	reaching.pool = std::move(pool);
	out.reaching = std::move(reaching);
	return out;
}

} // namespace

SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const std::vector<AsmText>& asmTexts,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, FnParams& params,
	const std::map<int, int>& stackParamOffsets, bool isRecovered,
	const std::unordered_set<DartFnBase*>& withUnboxedRecordReturn,
	const std::unordered_set<int64_t>& selectorsWithUnboxedRecordReturn) {
	return SsaBuilder(cfg, asmTexts, il_insns, params, stackParamOffsets, isRecovered, withUnboxedRecordReturn,
		selectorsWithUnboxedRecordReturn).Build();
}

bool IsSsaFrameAccess(const char* asmLine) {
	const auto op = parseFpMemOp(asmLine);
	return op && isSsaReg(op->reg);
}

bool IsSsaRegisterMove(const char* asmLine) {
	int dst = -1, src = -1, consumed = 0;
	return std::sscanf(asmLine, "mov x%d, x%d%n", &dst, &src, &consumed) == 2 && asmLine[consumed] == '\0'
		&& isSsaReg(dst) && isSsaReg(src);
}

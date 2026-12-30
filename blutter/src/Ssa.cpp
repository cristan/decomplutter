#include "pch.h"
#include "Ssa.h"
#include "CodeAnalyzer.h"
#include "DartFunction.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <cstdint>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

// On-the-fly SSA construction (Braun, Buchwald, Hack, Leißa, Mallon, Zwinkau, CC 2013) over a
// function's committed CFG, run at dump time. It names the single reaching definition of every
// GP register and frame slot so each use's def can be shown, and folds stack spills and register
// moves to their source value. Nothing in the IL is mutated; the result is address-keyed
// annotation text the render loop appends. A value is named by the address of the instruction
// that defines it (v@<addr>); a phi by the address of the join block that carries it
// and its register or frame slot (phi@<addr> r4 or phi@<addr> [fp,-0x8]).

bool Var::operator<(const Var& other) const {
	if (slot != other.slot)
		return !slot;
	if (!slot)
		return reg < other.reg;
	return offset < other.offset;
}

// SSA register variables: the caller-saved R0-R14, the five callee-saved R19/R20/R23/R24/R25 and the floating-point V0-V31.
// Everything else Dart reserves to a fixed role (SP, TMP, NULL, THR, PP, HEAP, FP, LR, ZR,
// DISPATCH_TABLE, platform R18) and never holds a program value.
bool isSsaReg(int reg) {
	if (reg >= 0 && reg <= 14)
		return true;
	return reg == 19 || reg == 20 || (reg >= 23 && reg <= 25) || A64::Register{ (A64::Register::Value)reg }.IsDecimal();
}

Var RegVar(int reg) {
	Var var;
	var.reg = reg;
	return var;
}

Var SlotVar(int offset) {
	Var var;
	var.slot = true;
	var.offset = offset;
	return var;
}

std::map<Var, int> ParametersAfterPrologue(const FnParams& params) {
	std::map<Var, int> indexes;
	for (int index = 0; index < params.NumParam(); ++index)
		if (params[index].paramReg.IsSet())
			indexes[RegVar((int)params[index].paramReg)] = index;
	for (int index = 0; index < params.NumParam(); ++index)
		for (const auto reg : params[index].copyRegs)
			indexes[RegVar((int)reg)] = index;
	for (int index = 0; index < params.NumParam(); ++index) {
		const auto& param = params[index];
		if (param.valReg.IsSet())
			indexes[RegVar((int)param.valReg)] = index;
		if (param.localOffset != 0)
			indexes[SlotVar(param.localOffset)] = index;
	}
	return indexes;
}

std::string SlotName(int fpOffset) {
	return std::format("[fp,{:#x}]", fpOffset);
}

namespace {

std::string regName(int reg) {
	return A64::Register{ (A64::Register::Value)reg }.Name();
}

auto firstCpuArgumentRegisters(int count) {
	return dart::DartCallingConvention::kCpuRegistersForArgs | std::views::take(std::max(count, 0)) | std::views::transform([](dart::Register reg) { return A64::Register{ reg }; });
}

class SsaBuilder {
public:
	SsaBuilder(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const std::map<int, int>& stackParamOffsets,
		const UnboxedRecordReturns& unboxedRecordReturns, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall)
		: cfg(cfg), analyzed(analyzed), machineInstrs(analyzed.machineInstrs), il_insns(analyzed.il_insns), params(analyzed.params),
		stackParamOffsets(stackParamOffsets), unboxedRecordReturns(unboxedRecordReturns), argumentsOfDispatchCall(argumentsOfDispatchCall) {}

	SsaAnnotations Build();

private:
	const FunctionCfg& cfg;
	const AnalyzedFnData& analyzed;
	const std::vector<MachineInstr>& machineInstrs;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const FnParams& params;
	const std::map<int, int>& stackParamOffsets;
	const UnboxedRecordReturns& unboxedRecordReturns;
	const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall;

	const std::vector<CfgBlock>* blocks = nullptr;
	const std::vector<int>* idom = nullptr;
	int numBlocks = 0;

	std::vector<std::unique_ptr<SsaValue>> pool;
	SsaReachingDefs reaching;
	std::set<std::pair<uint64_t, int>> possibleArguments;
	std::vector<std::pair<uint64_t, int>> fpuRegistersWithValuePerPath;   // at a call
	std::map<Var, std::vector<SsaValue*>> currentDef;
	std::vector<bool> sealed;
	std::vector<int> filledPreds;
	std::vector<std::vector<int>> reachablePreds;
	std::vector<std::vector<ReachableCallInTry>> callsCaughtBy;
	std::map<std::pair<int, Var>, SsaValue*> valueAtStartOfBlock;
	std::map<std::tuple<int, Var, std::string>, SsaValue*> constantsSetByRuntime; // keyed by the catch block, the slot and the constant's text
	std::map<Var, SsaValue*> slotsWrittenInBlock;
	// What the block with the call wrote to stack slots before it, keyed by the call's address.
	std::map<uint64_t, std::map<Var, SsaValue*>> slotsWrittenBeforeCall;
	std::vector<std::vector<std::pair<Var, SsaValue*>>> incompletePhis;
	std::vector<std::vector<SsaValue*>> phisByBlock;
	std::vector<std::vector<ILInstr*>> bucket;
	// The bytes the current block's register pushes have added to the stack, minus what its pops have removed.
	int pushedBytes = 0;
	struct PushedRegister {
		uint64_t addr;
		int reg;
		SsaValue* value;
	};
	// What each of those pushes stored, keyed by its slot's depth: pushedBytes counted up to and including that slot.
	std::map<int, PushedRegister> pushedRegisters;
	// The (instruction address, register) of each store the current block has made on the stack since its previous call, keyed by slot, counted in words above SP.
	std::map<int, std::pair<uint64_t, int>> stackArgumentsOfNextCall;
	std::optional<int> registerArgumentCountOfNextCall;
	std::map<int, SsaValue*> valueInUntrackedRegister;
	// The values that the code reads from another register than a floating-point one, so they aren't unboxed doubles.
	std::set<SsaValue*> valuesReadAsIntOrObject;
	std::unordered_set<uint64_t> addrsOfIlLines;
	std::vector<uint64_t> blockStart;
	// The addresses of the instructions that run while SP still holds its value at the function's entry:
	// none before them on any path moves SP.
	std::unordered_set<uint64_t> addrsWithEntrySp;

	struct UseRecord {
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
		SsaValue* value = readAtStartOfBlock(var, block);
		writeVariable(var, block, value);
		return value;
	}
	SsaValue* readAtStartOfBlock(const Var& var, int block) {
		if (const auto known = valueAtStartOfBlock.find({ block, var }); known != valueAtStartOfBlock.end())
			return resolve(known->second);
		const size_t pathCount = reachablePreds[block].size() + callsCaughtBy[block].size();
		SsaValue* value;
		if (!sealed[block]) {
			value = newPhi(var, block);
			incompletePhis[block].push_back({ var, value });
		}
		else if (pathCount == 0) {
			value = newLiveIn(var, block);   // a value live on entry, not a fabricated phi
		}
		else if (pathCount == 1) {
			value = reachablePreds[block].empty() ? readWhenThrown(var, callsCaughtBy[block].front()) : readVariable(var, reachablePreds[block][0]);
		}
		else {
			value = newPhi(var, block);
			valueAtStartOfBlock[{ block, var }] = value;   // break cycles before recursing into predecessors
			value = addPhiOperands(var, value);
		}
		valueAtStartOfBlock[{ block, var }] = value;
		return value;
	}
	// Returns the value that the stack slot has when the catch block starts after the call threw.
	SsaValue* readWhenThrown(const Var& slot, const ReachableCallInTry& caught) {
		const auto input = std::ranges::find(caught.call->inputs, slot.offset, &CatchBlockInput::offset);
		if (input == caught.call->inputs.end())
			return readSlotAtCall(slot, caught);
		if (input->constant == nullptr && !input->boxesNumber)
			return readSlotAtCall(SlotVar(input->sourceOffset), caught);
		if (input->constant != nullptr) {
			SsaValue*& constant = constantsSetByRuntime[{ caught.catchBlock, slot, input->constant->ToString() }];
			if (constant == nullptr) {
				constant = alloc(SsaValue::SetByRuntime, slot, caught.catchBlock, caught.addr);
				constant->name = input->constant->ToString();
			}
			return constant;
		}
		SsaValue* value = alloc(SsaValue::SetByRuntime, slot, caught.catchBlock, caught.addr);
		value->operands = { readSlotAtCall(SlotVar(input->sourceOffset), caught) };
		return value;
	}
	SsaValue* readSlotAtCall(const Var& slot, const ReachableCallInTry& caught) {
		// Below the function's own stack slots are the registers that the called stub saved.
		if (slot.offset < -(int)analyzed.stackSize)
			return newClobbered(slot, caught.block, caught.addr);
		const auto& written = slotsWrittenBeforeCall.at(caught.addr);
		const auto value = written.find(slot);
		return value != written.end() ? resolve(value->second) : readAtStartOfBlock(slot, caught.block);
	}
	SsaValue* addPhiOperands(const Var& var, SsaValue* phi) {
		const auto addOperand = [&](SsaValue* operand) {
			phi->operands.push_back(operand);
			operand->users.push_back(phi);
		};
		for (int pred : reachablePreds[phi->block])
			addOperand(readVariable(var, pred));
		for (const auto& caught : callsCaughtBy[phi->block])
			addOperand(readWhenThrown(var, caught));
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
		replacePhi(phi, same);
		return same;
	}
	void replacePhi(SsaValue* phi, SsaValue* replacement) {
		phi->replacedBy = replacement;
		std::vector<SsaValue*> users;
		for (SsaValue* user : phi->users)
			if (user != phi)
				users.push_back(user);
		for (SsaValue* user : users)
			replacement->users.push_back(user);
		for (SsaValue* user : users)
			if (user->kind == SsaValue::Phi && user != phi && !user->replacedBy)
				tryRemoveTrivialPhi(user);
	}
	// When this returns true, `phis` only join `other` and each other.
	bool isAlwaysEqualTo(SsaValue* value, SsaValue* other, std::set<SsaValue*>& phis) {
		value = resolve(value);
		return value == other || (value->kind == SsaValue::Phi && (!phis.insert(value).second
			|| std::ranges::all_of(value->operands, [&](SsaValue* operand) { return isAlwaysEqualTo(operand, other, phis); })));
	}
	void addWithOperands(SsaValue* value, std::set<const SsaValue*>& values) {
		value = resolve(value);
		if (values.insert(value).second)
			for (SsaValue* operand : value->operands)
				addWithOperands(operand, values);
	}
	void removeUnreadPhis(std::span<const std::unique_ptr<SsaValue>> values) {
		std::set<const SsaValue*> read;
		for (SsaValue* value : std::views::values(reaching.returnOf))
			addWithOperands(value, read);
		for (SsaValue* value : std::views::values(reaching.possiblyReadRegisterAt))
			addWithOperands(value, read);
		for (const auto& value : values)
			if (value->kind == SsaValue::Phi && !read.contains(value.get()))
				for (SsaValue* operand : value->operands)
					std::erase(resolve(operand)->users, value.get());
	}
	bool tryRemovePhisWithOneValue(SsaValue* phi) {
		return std::ranges::any_of(phi->operands, [&](SsaValue* operand) {
			SsaValue* other = resolve(operand);
			std::set<SsaValue*> phis;
			if (other == phi || !isAlwaysEqualTo(phi, other, phis))
				return false;
			for (SsaValue* redundant : phis)
				if (redundant->replacedBy == nullptr)
					replacePhi(redundant, other);
			return true;
		});
	}
	void removeRedundantPhis() {
		bool removedAny = true;
		while (removedAny) {
			removedAny = false;
			for (const auto& phis : phisByBlock)
				for (SsaValue* phi : phis)
					removedAny = (phi->replacedBy == nullptr && tryRemovePhisWithOneValue(phi)) || removedAny;
		}
	}
	void sealBlock(int block) {
		// Reading an operand can add another incomplete phi to this block, for the slot that the runtime copies from.
		for (size_t i = 0; i < incompletePhis[block].size(); ++i) {
			const auto [var, phi] = incompletePhis[block][i];
			addPhiOperands(var, phi);
		}
		sealed[block] = true;
	}

	SsaValue* readRegister(int reg, int block) {
		SsaValue* value = readVariable(RegVar(reg), block);
		if (reg < A64::Register::V0)
			valuesReadAsIntOrObject.insert(value);
		return value;
	}
	void recordUse(uint64_t addr, std::string label, SsaValue* value) {
		useRecords.push_back({ addr, std::move(label), value });
	}
	void useRegister(int reg, int block, uint64_t addr) {
		if (!isSsaReg(reg))
			return;
		SsaValue* value = readRegister(reg, block);
		recordUse(addr, regName(reg), value);
		reaching.useOf[{ addr, reg }] = value;
	}

	void useStubArguments(DartFnBase* callee, int block, uint64_t addr) {
		if (callee == nullptr || !callee->IsStub())
			return;
		if (const auto argumentRegisters = callee->AsStub()->ArgumentRegisters())
			for (const auto reg : *argumentRegisters)
				useRegister((int)reg, block, addr);
	}
	bool isClobberedOnSomePath(SsaValue* value, std::set<const SsaValue*>& visited) {
		return value->kind == SsaValue::Clobbered || (value->kind == SsaValue::Phi && visited.insert(value).second
			&& std::ranges::any_of(value->operands, [&](SsaValue* operand) { return isClobberedOnSomePath(resolve(operand), visited); }));
	}
	void recordRegistersAtCall(std::map<std::pair<uint64_t, int>, SsaValue*>& registerAtCall, int maxArguments, int block, uint64_t addr) {
		for (const int reg : firstCpuArgumentRegisters(maxArguments)) {
			if (reaching.useOf.contains({ addr, reg }))
				continue;
			registerAtCall[{ addr, reg }] = readVariable(RegVar(reg), block);
			possibleArguments.insert({ addr, reg });
		}
	}
	void addPossibleLeftovers(uint64_t callAddr) {
		for (auto held = reaching.registerAtCall.lower_bound({ callAddr, 0 }); held != reaching.registerAtCall.end() && held->first.first == callAddr; ++held)
			reaching.possibleLeftovers.insert(held->first);
	}
	// Unlike readVariable, this adds no phi, which would count as a use of the values it joins.
	bool collectReachingValues(const Var& var, int block, std::set<int>& visited, std::set<SsaValue*>& values) {
		const auto& valueAfterBlock = currentDef[var];
		if (!valueAfterBlock.empty() && valueAfterBlock[block] != nullptr) {
			values.insert(resolve(valueAfterBlock[block]));
			return true;
		}
		return sealed[block] && !reachablePreds[block].empty() && std::ranges::all_of(reachablePreds[block], [&](int pred) { return !visited.insert(pred).second || collectReachingValues(var, pred, visited, values); });
	}
	SsaValue* onlyValueReaching(int reg, int block) {
		std::set<int> visited{ block };
		std::set<SsaValue*> values;
		return collectReachingValues(RegVar(reg), block, visited, values) && values.size() == 1 ? *values.begin() : nullptr;
	}
	// Without an arguments descriptor, a dispatch call passes its receiver either in r1 or in the highest stack slot.
	bool passesReceiverInRegister(int block) {
		const SsaValue* classId = onlyValueReaching(A64::Register::R0, block);
		const auto load = std::ranges::find_if(il_insns, [&](const auto& il) { return classId != nullptr && il->Kind() == ILInstr::LoadClassId && il->Start() == classId->defAddr; });
		if (load == il_insns.end())
			return false;
		const SsaValue* receiver = resolve(reaching.useOf.at({ classId->defAddr, (int)static_cast<LoadClassIdInstr*>(load->get())->objReg }));
		const auto highest = reaching.useOf.find(stackArgumentsOfNextCall.rbegin()->second);
		return onlyValueReaching(A64::Register::R1, block) == receiver && (highest == reaching.useOf.end() || resolve(highest->second) != receiver);
	}
	void recordFpuRegistersAtCall(const ArgumentsInRegisters* arguments, int block, uint64_t addr) {
		for (int index = 0; index < (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs); ++index) {
			const int reg = A64::Register::V0 + (int)dart::DartCallingConvention::kFpuRegistersForArgs[index];
			SsaValue* value = onlyValueReaching(reg, block);
			if (reaching.useOf.contains({ addr, reg }))
				continue;
			if (value == nullptr) {
				if (index < reaching.maxFpuArgumentsAtCall.at(addr))
					fpuRegistersWithValuePerPath.push_back({ addr, reg });
				continue;
			}
			const bool isPossibleLeftover = arguments != nullptr && index < arguments->maxInFpuRegisters && A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal();
			(isPossibleLeftover ? reaching.registerAtCall : reaching.possiblyReadRegisterAt)[{ addr, reg }] = value;
			if (isPossibleLeftover)
				reaching.possibleLeftovers.insert({ addr, reg });
			possibleArguments.insert({ addr, reg });
		}
	}
	void defineRegister(int reg, int block, uint64_t addr) {
		if (isSsaReg(reg)) {
			SsaValue* def = newDef(RegVar(reg), block, addr);
			writeVariable(RegVar(reg), block, def);
			reaching.defOf[{ addr, reg }] = def;
		}
	}
	void defineRecordFields(const std::vector<std::string>& fieldNames, int block, uint64_t callAddr) {
		SsaValue* record = reaching.defOf.at({ callAddr, 0 });
		record->fieldNames = fieldNames;
		for (const int reg : { 0, 1 }) {
			SsaValue* field = alloc(SsaValue::RecordField, RegVar(reg), block, callAddr);
			field->operands = { record };
			writeVariable(RegVar(reg), block, field);
		}
	}
	bool isCallInDart(const MachineInstr& instr) const {
		return (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR) && !cfg.IsSkippable(instr.addr);
	}
	bool mayBeRead(A64::Register reg, int block, uint64_t from, std::set<int>& visited) const {
		const auto startIndex = std::ranges::lower_bound(machineInstrs, from, {}, &MachineInstr::addr);
		const auto endIndex = std::ranges::lower_bound(machineInstrs, cfg.BlockEnd(block), {}, &MachineInstr::addr);
		for (const auto& instr : std::ranges::subrange(startIndex, endIndex)) {
			if (instr.reads[reg] || isCallInDart(instr))
				return true;
			if (instr.writes[reg])
				return false;
		}
		return std::ranges::any_of((*blocks)[block].succs, [&](int succ) { return visited.insert(succ).second && mayBeRead(reg, succ, (*blocks)[succ].startAddr, visited); });
	}
	// In a function without loops, code that sets a register and returns without reading it does so only to return the value.
	bool isSetForReturn(A64::Register reg, int block, uint64_t before, std::set<int>& visited) {
		const auto endIndex = std::ranges::lower_bound(machineInstrs, before, {}, &MachineInstr::addr);
		const auto startIndex = std::ranges::lower_bound(machineInstrs, (*blocks)[block].startAddr, {}, &MachineInstr::addr);
		for (const auto& instr : std::ranges::subrange(startIndex, endIndex) | std::views::reverse) {
			const bool isRestore = instr.writes[reg] && instr.writes[A64::SP_REG];
			if (instr.writes[reg] && !isRestore) {
				std::set<int> visitedAfter;
				return !cfg.HasLoop() || !mayBeRead(reg, block, instr.addr + 4, visitedAfter);
			}
			if (instr.reads[reg] || isCallInDart(instr) || isRestore)
				return false;
		}
		return std::ranges::any_of(reachablePreds[block], [&](int pred) { return visited.insert(pred).second && isSetForReturn(reg, pred, cfg.BlockEnd(pred), visited); });
	}
	bool mayHoldLeftover(const FunctionInstructions& code, int reg, uint64_t addr) const {
		const auto writers = code.LastWritersOf(A64::Register::Value(reg), addr);
		return std::ranges::any_of(writers, [&](ILInstr* writer) { return writer == nullptr ? !reaching.registersWithPossibleArguments.contains(reg) : code.MayReturnDoubleIn(A64::Register::Value(reg), writer); });
	}
	// Returns whether the function's caller, or a function that it calls, may have left the value in its register by chance.
	bool mayBeLeftover(SsaValue* value, bool isDouble, std::set<SsaValue*>& visited) {
		value = resolve(value);
		if (value->kind != SsaValue::Phi || !visited.insert(value).second)
			return value->kind == SsaValue::Clobbered || value->kind == SsaValue::LiveIn || (isDouble && value->var.reg == A64::Register::R0 && valuesReadAsIntOrObject.contains(value));
		return std::ranges::any_of(value->operands, [&](SsaValue* operand) { return mayBeLeftover(operand, isDouble, visited); });
	}
	ILInstr* instructionAt(uint64_t addr) const {
		return std::ranges::lower_bound(il_insns, addr, {}, [](const auto& il) { return il->Start(); })->get();
	}
	// Null, a new object that only gets its fields set, or a loaded value that is only compared.
	bool mustBeReturned(SsaValue* value, std::set<SsaValue*>& visited) {
		value = resolve(value);
		const auto isRead = [&](const auto& use) { return resolve(use.second) == value; };
		const auto fillsObject = [&](const auto& use) {
			const auto* il = instructionAt(use.first.first);
			return (il->Kind() == ILInstr::StoreField && use.first.second == (int)static_cast<const StoreFieldInstr*>(il)->objReg)
				|| (il->Kind() == ILInstr::WriteBarrier && use.first.second == (int)static_cast<const WriteBarrierInstr*>(il)->objReg);
		};
		const auto isOnlyFilled = [&] { return std::ranges::all_of(reaching.useOf | std::views::filter(isRead), fillsObject) && std::ranges::none_of(reaching.registerAtCall, isRead); };
		const auto isOnlyCompared = [&] { return std::ranges::all_of(reaching.useOf | std::views::filter(isRead), [&](const auto& use) { return instructionAt(use.first.first)->Kind() == ILInstr::Compare; }); };
		if (value->kind == SsaValue::Phi)
			return visited.insert(value).second && isOnlyCompared() && std::ranges::any_of(value->operands, [&](SsaValue* operand) { return mustBeReturned(operand, visited); });
		if (value->kind != SsaValue::Def)
			return false;
		ILInstr* definition = instructionAt(value->defAddr);
		switch (definition->Kind()) {
		case ILInstr::AllocateObject:
		case ILInstr::BoxInt64:
			return isOnlyFilled();
		case ILInstr::Call:
			return allocatesObject(definition) && isOnlyFilled();
		case ILInstr::LoadValue:
			return definition->GetRegisterLoad().value->RawTypeId() == dart::kNullCid;
		case ILInstr::LoadField:
		case ILInstr::LoadStaticField:
			return isOnlyCompared();
		default:
			return false;
		}
	}
	bool isSameValue(SsaValue* value, SsaValue* other) {
		return value == other || (value->kind == SsaValue::Phi && other->kind == SsaValue::Phi && value->block == other->block
			&& std::ranges::equal(value->operands, other->operands, {}, [&](SsaValue* operand) { return resolve(operand); }, [&](SsaValue* operand) { return resolve(operand); }));
	}
	enum class ReturnKind { Double, InR0, InBothRegisters, Unclear };
	ReturnKind kindOfReturn(const FunctionInstructions& code, int block, uint64_t returnAddr) {
		using enum ReturnKind;
		if (const auto resultRegister = analyzed.dartFn.ResultRegister())
			return *resultRegister == A64::Register{ A64::Register::V0 } ? Double : InR0;
		std::set<int> visitedBlocks, visitedBlocksOfNumber;
		const bool setsObject = isSetForReturn(A64::Register::R0, block, returnAddr, visitedBlocks);
		const bool setsDouble = isSetForReturn(A64::Register::V0, block, returnAddr, visitedBlocksOfNumber);
		if (setsObject != setsDouble)
			return setsObject ? InR0 : Double;
		SsaValue* object = resolve(readVariable(RegVar(0), block));
		SsaValue* number = resolve(readVariable(RegVar(A64::Register::V0), block));
		const auto* storeInBox = code.StoreInBoxedDouble(object);
		if (isSameValue(object, number) || (storeInBox != nullptr && isSameValue(resolve(code.ValueReadAt(storeInBox->Start(), storeInBox->valReg)), number)))
			return InBothRegisters;
		std::set<SsaValue*> visited, visitedNumbers;
		const bool isObjectLeftover = mayBeLeftover(object, false, visited);
		if (isObjectLeftover != mayBeLeftover(number, true, visitedNumbers))
			return isObjectLeftover ? Double : InR0;
		if (!code.MayHoldValueWrittenSinceCall(A64::Register::V0, returnAddr, reaching.registersWithPossibleArguments.contains(A64::Register::V0)))
			return InR0;
		std::set<SsaValue*> visitedObjects;
		return !cfg.HasLoop() && mustBeReturned(object, visitedObjects) ? InR0 : Unclear;
	}
	// Returns r0, the double in d0, or the unboxed record in r0 and r1, which can be the one that a call returned.
	SsaValue* returnedValue(int block, uint64_t returnAddr, ReturnKind returnKind) {
		if (returnKind == ReturnKind::Unclear)
			return newClobbered(RegVar(0), block, returnAddr);
		SsaValue* first = resolve(readVariable(RegVar(returnKind == ReturnKind::Double ? A64::Register::V0 : A64::Register::R0), block));
		const auto returned = unboxedRecordReturns.ofFunction.find(&analyzed.dartFn);
		if (returned == unboxedRecordReturns.ofFunction.end())
			return first;
		SsaValue* second = resolve(readVariable(RegVar(1), block));
		if (first->kind == SsaValue::RecordField && second->kind == SsaValue::RecordField && first->operands == second->operands
			&& first->var.reg == 0 && second->var.reg == 1)
			return first->operands[0];
		SsaValue* record = alloc(SsaValue::Record, RegVar(0), block, returnAddr);
		record->operands = { first, second };
		record->fieldNames = returned->second;
		return record;
	}
	void threadMove(int dst, int src, int block, uint64_t addr) {
		if (isSsaReg(src)) {
			SsaValue* value = readRegister(src, block);
			recordUse(addr, regName(src), value);
			reaching.copiedValueAt[addr] = value;
			if (isSsaReg(dst))
				writeVariable(RegVar(dst), block, value);
			else
				valueInUntrackedRegister[dst] = value;
		}
		else if (isSsaReg(dst)) {
			const auto known = valueInUntrackedRegister.find(src);
			if (known != valueInUntrackedRegister.end())
				writeVariable(RegVar(dst), block, known->second);
			else
				defineRegister(dst, block, addr);
		}
	}
	bool mayChangeRegister(const ILInstr* il, int reg) const {
		const auto instrs = std::ranges::subrange(std::ranges::lower_bound(machineInstrs, il->Start(), {}, &MachineInstr::addr), std::ranges::lower_bound(machineInstrs, il->End(), {}, &MachineInstr::addr));
		return std::ranges::any_of(instrs, [&](const MachineInstr& instr) { return instr.writes[reg] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR; });
	}
	void clobber(int block, uint64_t addr) {
		for (int reg = 0; reg <= 14; ++reg)
			clobberRegister(reg, block, addr);
		clobberFpuRegisters(block, addr);
	}
	void clobberFpuRegisters(int block, uint64_t addr) {
		for (int reg = A64::Register::V0; reg <= A64::Register::V31; ++reg)
			clobberRegister(reg, block, addr);
	}
	void clobberTypeTestRegisters(int block, uint64_t addr) {
		for (int reg = 0; reg <= 14; ++reg)
			if (dart::TypeTestABI::kNonPreservedAbiRegisters & (1 << reg))
				clobberRegister(reg, block, addr);
		clobberFpuRegisters(block, addr);
	}
	void clobberRegister(int reg, int block, uint64_t addr) {
		writeVariable(RegVar(reg), block, newClobbered(RegVar(reg), block, addr));
	}

	void writeSlot(const Var& slot, int block, SsaValue* value) {
		writeVariable(slot, block, value);
		slotsWrittenInBlock[slot] = value;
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
		const auto seed = [&](const Var& var, SsaValue* value) {
			writeVariable(var, 0, value);
			valueAtStartOfBlock[{ 0, var }] = value;
		};
		for (int i = 0; i < std::max(params.NumParam(), lastStackParamIndex + 1); ++i)
			valueOfParam.push_back(newParam(i));
		for (const auto& [index, offset] : stackParamOffsets)
			seed(SlotVar(offset), valueOfParam[index]);
		for (const auto& [var, index] : ParametersAfterPrologue(params))
			if (var.slot || isSsaReg(var.reg))
				seed(var, valueOfParam[index]);
	}

	void loadSlot(int reg, int fpOffset, int block, uint64_t addr) {
		SsaValue* value = readVariable(SlotVar(fpOffset), block);
		reaching.copiedValueAt[addr] = value;
		if (!isSsaReg(reg)) {
			valueInUntrackedRegister[reg] = value;
			return;
		}
		writeVariable(RegVar(reg), block, value);
		recordUse(addr, regName(reg), value);
	}

	void storeSlot(int reg, int fpOffset, int block, uint64_t addr) {
		if (!isSsaReg(reg)) {
			writeSlot(SlotVar(fpOffset), block, newDef(SlotVar(fpOffset), block, addr));
			return;
		}
		SsaValue* value = readRegister(reg, block);
		writeSlot(SlotVar(fpOffset), block, value);
		recordUse(addr, SlotName(fpOffset), value);
	}

	void findAddrsWithEntrySp() {
		std::vector<std::vector<const MachineInstr*>> instrsOfBlock(numBlocks);
		for (const auto& instr : machineInstrs)
			if (const int block = blockContaining(instr.addr); block >= 0)
				instrsOfBlock[block].push_back(&instr);
		// In a function without a frame, a field store can save and restore lr on the stack around its call of the write barrier.
		const auto isInFieldStore = [&](uint64_t addr) {
			return std::ranges::any_of(il_insns, [&](const auto& il) { return (il->Kind() == ILInstr::StoreField || il->Kind() == ILInstr::WriteBarrier) && addr >= il->Start() && addr < il->End(); });
		};
		const auto movesSp = [&](const MachineInstr* instr) { return instr->writes[A64::SP_REG] && !isInFieldStore(instr->addr); };
		std::vector<bool> entrySpAtStart(numBlocks, true);
		std::vector<bool> entrySpAtEnd(numBlocks, true);
		const auto& postorder = cfg.PostOrder();
		for (bool changed = true; changed; ) {
			changed = false;
			for (auto it = postorder.rbegin(); it != postorder.rend(); ++it) {
				const int block = *it;
				const bool atStart = std::ranges::all_of(reachablePreds[block], [&](int pred) { return entrySpAtEnd[pred]; });
				const bool atEnd = atStart && std::ranges::none_of(instrsOfBlock[block], movesSp);
				changed |= atStart != entrySpAtStart[block] || atEnd != entrySpAtEnd[block];
				entrySpAtStart[block] = atStart;
				entrySpAtEnd[block] = atEnd;
			}
		}
		for (const int block : postorder) {
			if (!entrySpAtStart[block])
				continue;
			for (const MachineInstr* instr : instrsOfBlock[block]) {
				if (movesSp(instr))
					break;
				addrsWithEntrySp.insert(instr->addr);
			}
		}
	}

	void applyCall(ILInstr* il, int block, uint64_t addr) {
		auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
		useStubArguments(callee, block, addr);
		if (callee != nullptr && !callee->IsStub()) {
			auto* fn = callee->AsFunction();
			if (const auto argumentRegisters = ArgumentRegistersOf(*fn)) {
				for (const auto reg : *argumentRegisters)
					useRegister((int)reg, block, addr);
				const int doubleCount = (int)std::ranges::count_if(*argumentRegisters, &A64::Register::IsDecimal);
				for (const auto reg : firstCpuArgumentRegisters(registerArgumentCountOfNextCall.value_or(0) - doubleCount))
					if (std::ranges::find(*argumentRegisters, reg) == argumentRegisters->end())
						useRegister((int)reg, block, addr);
				if (!registerArgumentCountOfNextCall)
					recordRegistersAtCall(argumentRegisters->empty() ? reaching.registerAtCall : reaching.possiblyReadRegisterAt, fn->ArgumentsFromCallers().maxInCpuRegisters, block, addr);
			}
			else if (registerArgumentCountOfNextCall)
				for (const int reg : firstCpuArgumentRegisters(*registerArgumentCountOfNextCall))
					reaching.registerAtCall[{ addr, reg }] = readVariable(RegVar(reg), block);
			else {
				recordRegistersAtCall(reaching.registerAtCall, (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs), block, addr);
				if (fn->ArgumentsFromCallers().AreCountsKnown())
					for (const auto reg : fn->ArgumentsFromCallers().FpuRegisters())
						reaching.registerAtCall[{ addr, (int)reg }] = readVariable(RegVar((int)reg), block);
			}
			if (fn->OnlyReturnedLiteral()) {
				recordRegistersAtCall(reaching.registerAtCall, (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs), block, addr);
				addPossibleLeftovers(addr);
			}
		}
		const auto* arguments = il->Kind() == ILInstr::GdtCall && !registerArgumentCountOfNextCall ? &argumentsOfDispatchCall.at(addr) : nullptr;
		if (arguments != nullptr) {
			for (const auto reg : arguments->CpuRegistersWithPossibleLeftovers() | std::views::take(arguments->MinInCpuRegisters()))
				useRegister((int)reg, block, addr);
			for (const auto reg : arguments->FpuRegisters() | std::views::take(arguments->MinInFpuRegisters()))
				useRegister((int)reg, block, addr);
			recordRegistersAtCall(reaching.registerAtCall, arguments->maxInCpuRegisters + arguments->possibleLeftoverCount, block, addr);
			addPossibleLeftovers(addr);
			// With the receiver in a register, arguments only go on the stack when the registers are full.
			if (!stackArgumentsOfNextCall.empty() && passesReceiverInRegister(block))
				recordRegistersAtCall(reaching.possiblyReadRegisterAt, (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs), block, addr);
		}
		if (il->Kind() == ILInstr::GdtCall || il->Kind() == ILInstr::ClosureCall)
			useRegister(0, block, addr);
		if (il->Kind() == ILInstr::GdtCall && registerArgumentCountOfNextCall)
			for (const auto reg : firstCpuArgumentRegisters(*registerArgumentCountOfNextCall))
				useRegister((int)reg, block, addr);
		if (il->Kind() == ILInstr::GdtCall || (callee != nullptr && !callee->IsStub())) {
			reaching.maxFpuArgumentsAtCall[addr] = (callee != nullptr ? callee->AsFunction()->ArgumentsFromCallers() : argumentsOfDispatchCall.at(addr)).maxInFpuRegisters;
			recordFpuRegistersAtCall(arguments != nullptr && arguments->maxInCpuRegisters > 0 ? arguments : nullptr, block, addr);
		}
		for (const auto& [slot, store] : stackArgumentsOfNextCall)
			reaching.stackArgumentAtCall[{ addr, slot }] = store;
		stackArgumentsOfNextCall.clear();
		registerArgumentCountOfNextCall.reset();
		clobber(block, addr);
		defineRegister(0, block, addr);   // the call result is R0
		// A function that returns a double leaves it in V0 instead.
		if (callee == nullptr || !callee->IsStub())
			writeVariable(RegVar(A64::Register::V0), block, reaching.defOf.at({ addr, 0 }));
		if (il->Kind() == ILInstr::Call)
			if (const auto record = unboxedRecordReturns.ofFunction.find(callee); record != unboxedRecordReturns.ofFunction.end())
				defineRecordFields(record->second, block, addr);
		if (il->Kind() == ILInstr::GdtCall)
			if (const auto record = unboxedRecordReturns.ofSelector.find(static_cast<GdtCallInstr*>(il)->Offset()); record != unboxedRecordReturns.ofSelector.end())
				defineRecordFields(record->second, block, addr);
	}

	void applyInstr(ILInstr* il, int block) {
		const uint64_t addr = il->Start();
		switch (il->Kind()) {
		case ILInstr::MoveReg: {
			auto* move = static_cast<MoveRegInstr*>(il);
			threadMove((int)move->dstReg, (int)move->srcReg, block, addr);
			break;
		}
		case ILInstr::DecompressPointer:
			break;   // value-preserving in place: keep the register's reaching def, define nothing
		case ILInstr::LoadValue: {
			const auto load = il->GetRegisterLoad();
			if (load.reg.IsSet())
				defineRegister((int)load.reg, block, addr);
			if (const auto& array = dart::Array::Handle(load.reg == A64::Register::R4 ? ArgumentsDescriptorIn(load.value) : dart::Array::null()); !array.IsNull()) {
				const dart::ArgumentsDescriptor descriptor(array);
				registerArgumentCountOfNextCall = (int)(descriptor.Count() - descriptor.Size());
			}
			break;
		}
		case ILInstr::LoadField: {
			auto* field = static_cast<LoadFieldInstr*>(il);
			useRegister((int)field->objReg, block, addr);
			defineRegister((int)field->dstReg, block, addr);
			break;
		}
		case ILInstr::StoreField: {
			auto* field = static_cast<StoreFieldInstr*>(il);
			useRegister((int)field->valReg, block, addr);
			useRegister((int)field->objReg, block, addr);
			break;
		}
		case ILInstr::LoadArrayElement: {
			auto* load = static_cast<LoadArrayElementInstr*>(il);
			useRegister((int)load->arrReg, block, addr);
			if (load->idx.kind == VarStorage::Register)
				useRegister((int)load->idx.reg, block, addr);
			defineRegister((int)load->dstReg, block, addr);
			break;
		}
		case ILInstr::LoadFrameSlot: {
			auto* load = static_cast<LoadFrameSlotInstr*>(il);
			loadSlot((int)load->dstReg, load->fpOffset, block, addr);
			break;
		}
		case ILInstr::StoreFrameSlot: {
			auto* store = static_cast<StoreFrameSlotInstr*>(il);
			storeSlot((int)store->srcReg, store->fpOffset, block, addr);
			break;
		}
		case ILInstr::LoadStackSlot: {
			auto* load = static_cast<LoadStackSlotInstr*>(il);
			// A frame puts fp 16 bytes below SP's value at entry, under the saved fp and lr.
			const int fpOffset = load->slot * (int)dart::kWordSize + 16;
			if (addrsWithEntrySp.contains(addr) && std::ranges::any_of(stackParamOffsets, [&](const auto& param) { return param.second == fpOffset; }))
				loadSlot((int)load->dstReg, fpOffset, block, addr);
			else
				defineRegister((int)load->dstReg, block, addr);
			break;
		}
		case ILInstr::FfiCall:
			useRegister((int)static_cast<FfiCallInstr*>(il)->targetReg, block, addr);
			clobber(block, addr);
			defineRegister(0, block, addr);
			defineRegister(1, block, addr);
			break;
		case ILInstr::BinaryDoubleOp: {
			auto* binary = static_cast<BinaryDoubleOpInstr*>(il);
			useRegister((int)binary->lhsReg, block, addr);
			useRegister((int)binary->rhsReg, block, addr);
			defineRegister((int)binary->dstReg, block, addr);
			break;
		}
		case ILInstr::NegateDouble: {
			auto* negate = static_cast<NegateDoubleInstr*>(il);
			useRegister((int)negate->srcReg, block, addr);
			defineRegister((int)negate->dstReg, block, addr);
			break;
		}
		case ILInstr::CallMathFunction: {
			auto* call = static_cast<CallMathFunctionInstr*>(il);
			for (const auto reg : call->argumentRegs)
				useRegister((int)reg, block, addr);
			if (call->clobbersRegisters)
				clobber(block, addr);
			defineRegister((int)call->dstReg, block, addr);
			break;
		}
		case ILInstr::ToInt: {
			auto* convert = static_cast<ToIntInstr*>(il);
			useRegister((int)convert->srcReg, block, addr);
			defineRegister((int)convert->dstReg, block, addr);
			break;
		}
		case ILInstr::CompareDouble: {
			auto* compare = static_cast<CompareDoubleInstr*>(il);
			useRegister((int)compare->lhsReg, block, addr);
			useRegister((int)compare->rhsReg, block, addr);
			break;
		}
		case ILInstr::Int64ToDouble: {
			auto* convert = static_cast<Int64ToDoubleInstr*>(il);
			useRegister((int)convert->srcReg, block, addr);
			defineRegister((int)convert->dstReg, block, addr);
			break;
		}
		case ILInstr::ConvertFloat32: {
			auto* convert = static_cast<ConvertFloat32Instr*>(il);
			useRegister((int)convert->srcReg, block, addr);
			defineRegister((int)convert->dstReg, block, addr);
			break;
		}
		case ILInstr::SaveRegister:
			push(static_cast<SaveRegisterInstr*>(il)->srcRegs, block, addr);
			break;
		case ILInstr::RestoreRegister:
			pop(static_cast<RestoreRegisterInstr*>(il)->dstRegs, block, addr);
			break;
		case ILInstr::ThrowRuntimeError:
			for (int slot = 0; slot < static_cast<ThrowRuntimeErrorInstr*>(il)->argumentCount; ++slot) {
				const auto& pushed = pushedRegisters.at(pushedBytes - slot * 8);
				reaching.stackArgumentAtCall[{ addr, slot }] = { pushed.addr, pushed.reg };
				if (pushed.value != nullptr)
					reaching.useOf[{ pushed.addr, pushed.reg }] = pushed.value;
			}
			break;
		case ILInstr::Unknown: {
			const auto& instr = static_cast<UnknownInstr*>(il)->machineInstr;
			for (int reg = 0; reg < A64::Register::kNumberOfRegisters; ++reg)
				if (instr.reads[reg])
					useRegister(reg, block, addr);
			if (instr.id == ARM64_INS_BLR) {
				stackArgumentsOfNextCall.clear();
				registerArgumentCountOfNextCall.reset();
				clobber(block, addr);
			}
			for (int reg = 0; reg < A64::Register::kNumberOfRegisters; ++reg)
				if (instr.writes[reg] || (instr.id == ARM64_INS_BLR && reg == A64::Register::R0))
					defineRegister(reg, block, addr);
			break;
		}
		case ILInstr::MoveArgument: {
			auto* store = static_cast<MoveArgumentInstr*>(il);
			for (int i = 0; i < (int)store->srcRegs.size(); ++i) {
				const int srcReg = (int)store->srcRegs[i];
				useRegister(srcReg, block, addr);
				if (const auto known = valueInUntrackedRegister.find(srcReg); known != valueInUntrackedRegister.end())
					reaching.useOf[{ addr, srcReg }] = known->second;
				stackArgumentsOfNextCall[store->firstSlot + i] = { addr, srcReg };
			}
			break;
		}
		case ILInstr::StoreArrayElement: {
			auto* store = static_cast<StoreArrayElementInstr*>(il);
			useRegister((int)store->valReg, block, addr);
			useRegister((int)store->arrReg, block, addr);
			if (store->idx.kind == VarStorage::Register)
				useRegister((int)store->idx.reg, block, addr);
			if (store->addressReg.IsSet())
				clobberRegister((int)store->addressReg, block, addr);
			break;
		}
		case ILInstr::LoadClassId: {
			auto* load = static_cast<LoadClassIdInstr*>(il);
			useRegister((int)load->objReg, block, addr);
			defineRegister((int)load->cidReg, block, addr);
			break;
		}
		case ILInstr::LoadTaggedClassIdMayBeSmi: {
			auto* load = static_cast<LoadTaggedClassIdMayBeSmiInstr*>(il);
			useRegister((int)load->objReg, block, addr);
			defineRegister((int)load->taggedCidReg, block, addr);
			break;
		}
		case ILInstr::LoadInt32: {
			auto* unbox = static_cast<LoadInt32Instr*>(il);
			useRegister((int)unbox->srcObjReg, block, addr);
			defineRegister((int)unbox->dstReg, block, addr);
			break;
		}
		case ILInstr::BoxInt64: {
			auto* box = static_cast<BoxInt64Instr*>(il);
			useRegister((int)box->srcReg, block, addr);   // read before the inline allocation clobbers
			if (box->MayAllocate())
				clobberRegister((int)BoxInt64Instr::tempReg, block, addr);
			defineRegister((int)box->objReg, block, addr);
			break;
		}
		case ILInstr::WriteBarrier: {
			auto* barrier = static_cast<WriteBarrierInstr*>(il);
			useRegister((int)barrier->valReg, block, addr);
			useRegister((int)barrier->objReg, block, addr);
			break;
		}
		case ILInstr::TestType: {
			useRegister((int)TestTypeInstr::instanceReg, block, addr);
			useRegister((int)dart::TypeTestABI::kInstantiatorTypeArgumentsReg, block, addr);
			useRegister((int)dart::TypeTestABI::kFunctionTypeArgumentsReg, block, addr);
			clobberTypeTestRegisters(block, addr);
			break;
		}
		case ILInstr::InstanceOf:
			useRegister((int)InstanceOfInstr::instanceReg, block, addr);
			useRegister((int)dart::TypeTestABI::kInstantiatorTypeArgumentsReg, block, addr);
			useRegister((int)dart::TypeTestABI::kFunctionTypeArgumentsReg, block, addr);
			clobber(block, addr);
			defineRegister((int)dart::TypeTestABI::kInstanceOfResultReg, block, addr);
			break;
		case ILInstr::BranchIfSmi: {
			auto* branch = static_cast<BranchIfSmiInstr*>(il);
			useRegister((int)branch->objReg, block, addr);
			break;
		}
		case ILInstr::Compare: {
			auto* compare = static_cast<CompareInstr*>(il);
			if (compare->lhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)compare->lhs.reg, block, addr);
			if (compare->rhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)compare->rhs.reg, block, addr);
			break;
		}
		case ILInstr::ConditionalBranch: {
			auto* branch = static_cast<ConditionalBranchInstr*>(il);
			if (branch->form != ConditionalBranchInstr::Form::Flags)
				useRegister((int)branch->reg, block, addr);
			break;
		}
		case ILInstr::JumpThroughTable: {
			auto* jump = static_cast<JumpThroughTableInstr*>(il);
			useRegister((int)jump->indexReg, block, addr);
			clobberRegister((int)jump->tableReg, block, addr);
			clobberRegister((int)jump->targetReg, block, addr);
			break;
		}
		case ILInstr::BinaryOp: {
			auto* binop = static_cast<BinaryOpInstr*>(il);
			if (binop->lhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)binop->lhs.reg, block, addr);
			if (binop->rhs.kind == CompareInstr::Operand::Reg)
				useRegister((int)binop->rhs.reg, block, addr);
			defineRegister((int)binop->dstReg, block, addr);
			break;
		}
		case ILInstr::UnaryOp: {
			auto* unop = static_cast<UnaryOpInstr*>(il);
			useRegister((int)unop->srcReg, block, addr);
			defineRegister((int)unop->dstReg, block, addr);
			break;
		}
		case ILInstr::Select: {
			auto* select = static_cast<SelectInstr*>(il);
			if (select->form == SelectInstr::Form::Csel) {
				useRegister((int)select->trueVal.reg, block, addr);
				useRegister((int)select->falseVal.reg, block, addr);
			}
			defineRegister((int)select->dstReg, block, addr);
			break;
		}
		case ILInstr::Call:
		case ILInstr::GdtCall:
		case ILInstr::ClosureCall:
		case ILInstr::DynamicCall:
			applyCall(il, block, addr);
			break;
		case ILInstr::AllocateObject: {
			auto* allocate = static_cast<AllocateObjectInstr*>(il);
			clobberRegister((int)allocate->tempReg, block, addr);
			defineRegister((int)allocate->dstReg, block, addr);
			break;
		}
		case ILInstr::Return:
			break;
		case ILInstr::CallLeafRuntime:
			for (const auto& move : static_cast<CallLeafRuntimeInstr*>(il)->movesBeforeCall)
				applyInstr(move.get(), block);
			clobber(block, addr);
			break;
		default: {
			const auto effect = il->ForwardingEffect();
			useRegister((int)effect.read, block, addr);
			if (effect.clobbersAll)
				clobber(block, addr);
			defineRegister((int)effect.written, block, addr);
			break;
		}
		}
	}

	static int bytesOf(const std::vector<A64::Register>& regs) {
		return (int)regs.size() * (regs.front().IsDecimal() ? 16 : 8);
	}

	// A push shows the stored value in the dump, but expressions don't count it as a use: it only saves the value for the pop.
	void push(const std::vector<A64::Register>& regs, int block, uint64_t addr) {
		pushedBytes += bytesOf(regs);
		for (int i = 0; i < (int)regs.size(); ++i) {
			SsaValue* value = isSsaReg((int)regs[i]) ? readVariable(RegVar((int)regs[i]), block) : nullptr;
			if (value != nullptr)
				recordUse(addr, regName((int)regs[i]), value);
			pushedRegisters[pushedBytes - i * 8] = { addr, (int)regs[i], value };
		}
	}

	// A pop gets the value a push in the same block stored in its slot, so a register saved and restored around a call
	// keeps its value. Without such a push, the popped register gets a new value.
	void pop(const std::vector<A64::Register>& regs, int block, uint64_t addr) {
		for (int i = 0; i < (int)regs.size(); ++i) {
			if (!isSsaReg((int)regs[i]))
				continue;
			const auto slot = pushedRegisters.find(pushedBytes - i * 8);
			if (slot != pushedRegisters.end() && slot->second.value != nullptr)
				writeVariable(RegVar((int)regs[i]), block, slot->second.value);
			else
				defineRegister((int)regs[i], block, addr);
		}
		pushedBytes -= bytesOf(regs);
	}

	// Of the registers, the runtime sets only those with the exception and the stack trace.
	void startCatchBlock(int block) {
		const uint64_t addr = (*blocks)[block].startAddr;
		for (int reg = 0; reg < A64::Register::kNumberOfRegisters; ++reg)
			if (isSsaReg(reg))
				clobberRegister(reg, block, addr);
		for (const auto& [reg, name] : { std::pair{ dart::kExceptionObjectReg, "exception" }, std::pair{ dart::kStackTraceObjectReg, "stackTrace" } }) {
			SsaValue* value = alloc(SsaValue::SetByRuntime, RegVar((int)A64::Register{ reg }), block, addr);
			value->name = std::format("{}@{:#x}", name, addr);
			writeVariable(value->var, block, value);
		}
	}

	// Returns operands as `v@0x43efe4 when any call in 0x43eff0..0x43f010 throws`, for calls in a row that lead to the same value.
	std::string operandsByThrowingCall(const SsaValue* phi) {
		std::string names;
		const auto& calls = callsCaughtBy[phi->block];
		const auto valueAt = [&](size_t i) { return SsaName(resolve(phi->operands[reachablePreds[phi->block].size() + i]), analyzed); };
		for (size_t first = 0, next; first < calls.size(); first = next) {
			for (next = first + 1; next < calls.size() && valueAt(next) == valueAt(first); ++next) {}
			const auto addrs = next - first == 1 ? std::format("{:#x}", calls[first].call->addr) : std::format("any call in {:#x}..{:#x}", calls[first].call->addr, calls[next - 1].call->addr);
			names += std::format("{}{} when {} throws", first == 0 ? "" : ", ", valueAt(first), addrs);
		}
		return names;
	}

	void fillBlock(int block) {
		pushedRegisters.clear();
		pushedBytes = 0;
		stackArgumentsOfNextCall.clear();
		registerArgumentCountOfNextCall.reset();
		valueInUntrackedRegister.clear();
		slotsWrittenInBlock.clear();
		if (cfg.IsCatchBlock(block))
			startCatchBlock(block);
		auto caught = std::ranges::lower_bound(cfg.ReachableCallsInTry(), (*blocks)[block].startAddr, {}, &ReachableCallInTry::addr);
		for (ILInstr* il : bucket[block]) {
			for (; caught != cfg.ReachableCallsInTry().end() && caught->addr < il->End(); ++caught)
				slotsWrittenBeforeCall[caught->addr] = slotsWrittenInBlock;
			std::erase_if(valueInUntrackedRegister, [&](const auto& entry) { return mayChangeRegister(il, entry.first); });
			applyInstr(il, block);
		}
	}

	SsaAnnotations render() {
		SsaAnnotations out;
		for (const auto& use : useRecords) {
			const std::string piece = use.label + "=" + SsaName(resolve(use.value), analyzed);
			auto& hints = addrsOfIlLines.contains(use.addr) ? out.ilHint : out.asmHint;
			std::string& line = hints[use.addr];
			line += line.empty() ? "  ; ssa " + piece : ", " + piece;
		}

		for (int block = 0; block < numBlocks; ++block) {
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
				std::string operands = operandsByThrowingCall(phi);
				for (size_t i = 0; i < reachablePreds[block].size(); ++i)
					operands += (i ? ", " : "") + SsaName(resolve(phi->operands[i]), analyzed);
				header += std::format("    // {} = phi({})\n", SsaName(phi, analyzed), operands);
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
	reachablePreds.assign(numBlocks, {});
	callsCaughtBy.assign(numBlocks, {});
	incompletePhis.assign(numBlocks, {});
	phisByBlock.assign(numBlocks, {});
	bucket.assign(numBlocks, {});

	for (const auto& block : *blocks)
		blockStart.push_back(block.startAddr);
	for (int block = 0; block < numBlocks; ++block) {
		if ((*idom)[block] == -1)
			continue;
		reachablePreds[block] = cfg.ReachablePreds(block);
		callsCaughtBy[block] = cfg.CallsCaughtBy(block);
	}

	for (const auto& il : il_insns)
		if (il->HasOwnLine())
			addrsOfIlLines.insert(il->Start());
	findAddrsWithEntrySp();

	uint64_t rangeEnd = 0;
	for (const auto& il : il_insns) {
		if (il->Start() < rangeEnd)
			continue;   // absorbed into a preceding instruction's range
		// Parameters are seeded into the entry block before the walk.
		// Absorbing the setup's range would lose the constants loaded in it.
		if (il->Kind() == ILInstr::SetupParameters)
			continue;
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
		if (!sealed[block] && cfg.ReachablePredsAndThrowingBlocks(block).empty())
			sealBlock(block);
		fillBlock(block);
		for (int succ : (*blocks)[block].SuccsAndCatchBlocks()) {
			if ((*idom)[succ] == -1)
				continue;
			++filledPreds[succ];
			if (!sealed[succ] && filledPreds[succ] == (int)cfg.ReachablePredsAndThrowingBlocks(succ).size())
				sealBlock(succ);
		}
	}
	for (int block = 0; block < numBlocks; ++block)
		if ((*idom)[block] != -1 && !sealed[block])
			sealBlock(block);
	removeRedundantPhis();

	SsaAnnotations out = render();
	// Resolve each value through replacedBy, so a use recorded against a trivial phi that was later
	// removed ends up at the phi's replacement. render() already does this per name while building
	// the hint strings; the exposed maps need it done up front.
	for (auto* values : { &reaching.useOf, &reaching.registerAtCall, &reaching.possiblyReadRegisterAt })
		for (auto& entry : *values)
			entry.second = resolve(entry.second);
	for (auto& entry : reaching.copiedValueAt)
		entry.second = resolve(entry.second);
	reaching.registersWithPossibleArguments = RegistersWithPossibleArguments(analyzed.dartFn);
	const auto holdsNoArgument = [&](const auto& atCall) {
		const auto& [callAndRegister, value] = atCall;
		if (!possibleArguments.contains(callAndRegister))
			return false;
		std::set<const SsaValue*> visited;
		return (value->kind == SsaValue::LiveIn && !reaching.registersWithPossibleArguments.contains(callAndRegister.second)) || isClobberedOnSomePath(value, visited);
	};
	std::erase_if(reaching.registerAtCall, holdsNoArgument);
	std::erase_if(reaching.possiblyReadRegisterAt, holdsNoArgument);
	std::erase_if(reaching.possibleLeftovers, [&](const auto& callAndRegister) { return !reaching.registerAtCall.contains(callAndRegister); });
	const FunctionInstructions code(cfg, analyzed, reaching);
	for (const auto& [addr, reg] : fpuRegistersWithValuePerPath)
		if (code.MayHoldValueWrittenSinceCall(A64::Register::Value(reg), addr, reaching.registersWithPossibleArguments.contains(reg)) && !mayHoldLeftover(code, reg, addr))
			reaching.possiblyReadRegisterAt[{ addr, reg }] = resolve(readAtStartOfBlock(RegVar(reg), blockContaining(addr)));
	// The value each return returns, read after render() so the recovered phi headers are
	// already fixed: a new phi created here never reaches the dump. A plain read, not a recordUse,
	// so the ret line carries no ssa hint and the dump stays byte-identical.
	const size_t valueCountBeforeReturns = pool.size();
	std::map<uint64_t, ReturnKind> kindOfReturnAt;
	for (const auto& il : il_insns) {
		const int block = il->Kind() == ILInstr::Return && !analyzed.dartFn.HasOnlyReturnsWithoutValue() ? blockContaining(il->Start()) : -1;
		if (block >= 0 && (*idom)[block] != -1)
			kindOfReturnAt[il->Start()] = unboxedRecordReturns.ofFunction.contains(&analyzed.dartFn) ? ReturnKind::InR0 : kindOfReturn(code, block, il->Start());
	}
	// All returns of a function return an unboxed double, or none does.
	const auto returnsAny = [&](ReturnKind returnKind) { return std::ranges::count(std::views::values(kindOfReturnAt), returnKind) != 0; };
	const bool returnsDouble = returnsAny(ReturnKind::Double);
	const bool returnsInR0 = returnsAny(ReturnKind::InR0);
	for (const auto& [addr, returnKind] : kindOfReturnAt) {
		const int block = blockContaining(addr);
		const auto kindInFunction = returnsDouble ? ReturnKind::Double : returnKind == ReturnKind::Unclear && returnsInR0 ? ReturnKind::InR0 : returnKind;
		reaching.returnOf[addr] = returnedValue(block, addr, kindInFunction);
		if (kindInFunction == ReturnKind::Unclear)
			for (const int reg : { (int)A64::Register::R0, (int)A64::Register::V0 }) {
				SsaValue* value = resolve(readVariable(RegVar(reg), block));
				std::set<const SsaValue*> visited;
				if (!isClobberedOnSomePath(value, visited) && !mayHoldLeftover(code, reg, addr))
					reaching.possiblyReadRegisterAt[{ addr, reg }] = value;
			}
	}
	removeUnreadPhis(std::span(pool).subspan(valueCountBeforeReturns));
	reaching.pool = std::move(pool);
	out.reaching = std::move(reaching);
	return out;
}

} // namespace

SsaValue* finalReplacement(SsaValue* value) {
	while (value->replacedBy != nullptr)
		value = value->replacedBy;
	return value;
}

std::string SsaName(const SsaValue* value, const AnalyzedFnData& analyzed) {
	const auto registerOrSlotName = [&] { return value->var.slot ? SlotName(value->var.offset) : regName(value->var.reg); };
	switch (value->kind) {
	case SsaValue::Param:
		return analyzed.OwnNameOfParam(value->paramIndex).value_or(analyzed.params.ArgName(value->paramIndex));
	case SsaValue::Phi:
		return std::format("phi@{:#x} {}", value->defAddr, registerOrSlotName());
	case SsaValue::Clobbered:
		return std::format("clob@{:#x}", value->defAddr);
	case SsaValue::LiveIn:
		return (value->var.slot ? "in" : "in@") + registerOrSlotName();
	case SsaValue::Def:
	case SsaValue::Record:
		return std::format("v@{:#x}", value->defAddr);
	case SsaValue::SetByRuntime:
		return value->operands.empty() ? value->name : "boxed(" + SsaName(finalReplacement(value->operands[0]), analyzed) + ")";
	case SsaValue::RecordField:
		return SsaName(value->operands[0], analyzed) + "." + value->operands[0]->fieldNames[value->var.reg];
	}
	return std::format("unknown@{:#x}", value->defAddr);
}

SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const std::map<int, int>& stackParamOffsets,
	const UnboxedRecordReturns& unboxedRecordReturns, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall) {
	return SsaBuilder(cfg, analyzed, stackParamOffsets, unboxedRecordReturns, argumentsOfDispatchCall).Build();
}

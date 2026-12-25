#include "pch.h"
#include "MixedBody.h"
#include "BodyEmitter.h"
#include "DartStub.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

class MissingInstructions {
public:
	MissingInstructions(const FunctionInstructions& code, const Operations& operations, const ShownAssembly& shown, FunctionStatements& statements, const std::set<uint64_t>& written)
		: code(code), reaching(code.Reaching()), operations(operations), shown(shown), statements(statements), written(written) {
		for (const auto* values : { &reaching.useOf, &reaching.registerAtCall })
			for (const auto& [read, value] : *values)
				addrsReading[value].push_back(read.first);
		for (const auto& [read, value] : reaching.furtherRegisterAtCall)
			if (shown.addrs.contains(read.first))
				addrsReading[value].push_back(read.first);
		for (const auto& [addr, value] : reaching.returnOf) {
			addrsReading[value].push_back(addr);
			for (const SsaValue* operand : value->operands)
				if (value->kind == SsaValue::Record)
					addrsReading[operand].push_back(addr);
		}
		const auto& blocks = code.Cfg().Blocks();
		std::vector<RegisterReads> readsFromBlock(blocks.size());
		// Without loops, an instruction comes after everything that reads its result in this order.
		for (const int block : code.Cfg().PostOrder()) {
			auto& laterReads = readsFromBlock[block];
			for (const int succ : blocks[block].succs) {
				laterReads.any |= readsFromBlock[succ].any;
				laterReads.byMissing |= readsFromBlock[succ].byMissing;
			}
			for (const auto& il : code.InstructionsIn(block) | std::views::reverse) {
				if (!isAccountedFor(il.get(), laterReads))
					missing.insert({ il->Start(), il.get() });
				laterReads = readsFrom(il.get(), laterReads);
			}
		}
	}

	bool IsEmpty() const { return missing.empty(); }

	// Showing an instruction names its result, which can make the instructions that read it writable as Dart.
	std::set<uint64_t> NextToShow() {
		std::set<uint64_t> readyAddrs, blockedAllocationAddrs, allocationAddrs, partAddrs, loadAddrs, blockingAddrs;
		for (ILInstr* il : missing | std::views::values) {
			if (const auto blocking = unwritableValuesReadBy(il); !blocking.empty()) {
				for (SsaValue* value : blocking)
					addDefinitions(value, blockingAddrs);
				continue;
			}
			(isLoadOrConversion(il) ? loadAddrs : isAllocation(il) ? (hasWritableResult(il) ? allocationAddrs : blockedAllocationAddrs) : isPartOfOtherStatement(il) ? partAddrs : readyAddrs).insert(il->Start());
		}
		for (auto* addrs : { &readyAddrs, &blockedAllocationAddrs, &blockingAddrs, &allocationAddrs, &partAddrs, &loadAddrs }) {
			std::erase_if(*addrs, [&](uint64_t addr) { return shown.addrs.contains(addr); });
			if (!addrs->empty())
				return *addrs;
		}
		return {};
	}

private:
	using Registers = std::bitset<A64::Register::kNumberOfRegisters>;

	// The registers that are read before they are written.
	struct RegisterReads {
		Registers any;
		Registers byMissing;
	};

	struct Readers {
		bool any;
		bool allShown;
	};

	const FunctionInstructions& code;
	const SsaReachingDefs& reaching;
	const Operations& operations;
	const ShownAssembly& shown;
	FunctionStatements& statements;
	const std::set<uint64_t>& written;
	std::unordered_map<const SsaValue*, std::vector<uint64_t>> addrsReading;
	std::unordered_map<const SsaValue*, Readers> readersOfValue;
	std::set<std::pair<uint64_t, ILInstr*>> missing;

	bool isAccountedFor(ILInstr* il, const RegisterReads& laterReads) {
		if (written.contains(il->Start()) || statements.IsStoreWithoutStatement(il->Start()) || isHarmless(il))
			return true;
		switch (il->Kind()) {
		case ILInstr::LoadValue:
			return il->GetRegisterLoad().reg.IsSet() && isShownByReaders(il, laterReads);
		case ILInstr::LoadClassId:
		case ILInstr::BoxInt64:
		case ILInstr::LoadInt32:
		case ILInstr::LoadFrameSlot:
			return isShownByReaders(il, laterReads);
		case ILInstr::MoveReg:
			return isSsaReg((int)static_cast<MoveRegInstr*>(il)->srcReg) && !isSsaReg((int)static_cast<MoveRegInstr*>(il)->dstReg) && isShownByReaders(il, laterReads);
		case ILInstr::LoadField:
			return isSsaReg((int)static_cast<LoadFieldInstr*>(il)->dstReg) && statements.IsContext(reaching.defOf.at({ il->Start(), (int)static_cast<LoadFieldInstr*>(il)->dstReg })) && isShownByReaders(il, laterReads);
		case ILInstr::MoveArgument: {
			std::set<uint64_t> callAddrs;
			for (const auto& [callAndSlot, store] : reaching.stackArgumentAtCall)
				if (store.first == il->Start())
					callAddrs.insert(callAndSlot.first);
			return !callAddrs.empty() && std::ranges::all_of(callAddrs, [&](uint64_t addr) { return written.contains(addr); });
		}
		default:
			return false;
		}
	}

	bool isHarmless(ILInstr* il) const {
		const auto keepsValues = [&](const std::vector<A64::Register>& regs) {
			return std::ranges::all_of(regs, [&](A64::Register reg) { return isSsaReg((int)reg) && !reaching.defOf.contains({ il->Start(), (int)reg }); });
		};
		switch (il->Kind()) {
		case ILInstr::EnterFrame:
		case ILInstr::LeaveFrame:
		case ILInstr::AllocateStack:
		case ILInstr::CheckStackOverflow:
		case ILInstr::InitAsync:
		case ILInstr::DecompressPointer:
		case ILInstr::WriteBarrier:
		case ILInstr::SetupParameters:
			return true;
		case ILInstr::SaveRegister:
			return keepsValues(static_cast<SaveRegisterInstr*>(il)->srcRegs);
		case ILInstr::RestoreRegister:
			return keepsValues(static_cast<RestoreRegisterInstr*>(il)->dstRegs);
		case ILInstr::MoveReg:
			return keepsValues({ static_cast<MoveRegInstr*>(il)->dstReg });
		case ILInstr::LoadFrameSlot:
			return isSsaReg((int)static_cast<LoadFrameSlotInstr*>(il)->dstReg);
		case ILInstr::StoreFrameSlot:
			return isSsaReg((int)static_cast<StoreFrameSlotInstr*>(il)->srcReg);
		case ILInstr::LoadStackSlot:
			return keepsValues({ static_cast<LoadStackSlotInstr*>(il)->dstReg });
		case ILInstr::ConditionalBranch:
			return static_cast<ConditionalBranchInstr*>(il)->trueTarget == static_cast<ConditionalBranchInstr*>(il)->falseTarget;
		case ILInstr::Unknown: {
			const auto& instr = static_cast<UnknownInstr*>(il)->machineInstr;
			const bool onlyMovesStackPointer = instr.writes[A64::SP_REG] && instr.writes.count() == 1 && instr.reads.count() == 1 && instr.reads[A64::SP_REG];
			return instr.id == ARM64_INS_DMB || onlyMovesStackPointer || (instr.id == ARM64_INS_B && code.Cfg().Blocks()[code.BlockOf(il->Start())].succs.size() == 1);
		}
		default:
			return false;
		}
	}

	bool isShownByReaders(ILInstr* il, const RegisterReads& laterReads) {
		const auto def = reaching.defOf.lower_bound({ il->Start(), 0 });
		if (def != reaching.defOf.end() && def->first.first == il->Start() && !(il->Kind() == ILInstr::LoadValue && def->first.second == A64::Register::R4 && !addrsReading.contains(def->second))) {
			const auto [isRead, isShown] = readersOf(def->second);
			return isRead && isShown;
		}
		const A64::Register reg = il->Kind() == ILInstr::MoveReg ? static_cast<MoveRegInstr*>(il)->dstReg
			: il->Kind() == ILInstr::LoadFrameSlot ? static_cast<LoadFrameSlotInstr*>(il)->dstReg : il->GetRegisterLoad().reg;
		return reg.IsSet() && laterReads.any[reg] && !laterReads.byMissing[reg];
	}

	RegisterReads readsFrom(ILInstr* il, const RegisterReads& laterReads) const {
		Registers reads, writes;
		for (const auto& instr : code.MachineInstructionsOf(il)) {
			reads |= instr.reads;
			writes |= instr.writes;
		}
		if (code.MayReturnValue(il)) {
			reads.set();
			writes.set();
		}
		return { (laterReads.any & ~writes) | reads, (laterReads.byMissing & ~writes) | (missing.contains({ il->Start(), il }) ? reads : Registers{}) };
	}

	Readers readersOf(const SsaValue* value) {
		if (const auto known = readersOfValue.find(value); known != readersOfValue.end())
			return known->second;
		Readers readers{ false, true };
		if (const auto addrs = addrsReading.find(value); addrs != addrsReading.end())
			readers = { true, std::ranges::none_of(addrs->second, [&](uint64_t addr) { return missing.contains({ addr, code.InstructionAt(addr) }); }) };
		for (const SsaValue* user : value->users)
			if (user->replacedBy == nullptr) {
				const auto ofUser = readersOf(user);
				readers = { readers.any || ofUser.any, readers.allShown && ofUser.allShown };
			}
		readersOfValue.emplace(value, readers);
		return readers;
	}

	bool isResultOfUnwrittenCall(const SsaValue* value) const {
		ILInstr* definition = code.DefinitionOf(value);
		return definition != nullptr && code.MayReturnValue(definition) && missing.contains({ definition->Start(), definition });
	}

	bool isWritable(SsaValue* value) {
		Consumed ignored;
		return statements.Values().ObjectValue(value, ignored).has_value();
	}

	std::vector<SsaValue*> unwritableValuesReadBy(ILInstr* il) {
		if (const auto* operation = operations.Containing(il->Start())) {
			auto values = operation->ReadValues();
			std::erase_if(values, [&](SsaValue* value) { return statements.Values().LoadedConstant(value) != nullptr || (isWritable(value) && !isResultOfUnwrittenCall(value)); });
			if (!values.empty())
				return values;
		}
		return statements.Assembly().UnwritableValuesReadBy(il);
	}

	static bool isLoadOrConversion(ILInstr* il) {
		return il->Kind() == ILInstr::LoadValue || il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::BoxInt64 || il->Kind() == ILInstr::LoadInt32
			|| il->Kind() == ILInstr::MoveArgument || il->Kind() == ILInstr::MoveReg || il->Kind() == ILInstr::LoadFrameSlot;
	}

	bool hasWritableResult(ILInstr* il) {
		const auto def = reaching.defOf.lower_bound({ il->Start(), 0 });
		return def != reaching.defOf.end() && def->first.first == il->Start() && isWritable(def->second);
	}

	bool isPartOfOtherStatement(ILInstr* il) {
		switch (il->Kind()) {
		case ILInstr::Compare:
		case ILInstr::CompareDouble:
		case ILInstr::BinaryDoubleOp:
		case ILInstr::CallMathFunction:
		case ILInstr::DoubleToInt:
		case ILInstr::NegateDouble:
		case ILInstr::Int64ToDouble:
		case ILInstr::ConvertFloat32:
			return true;
		case ILInstr::StoreField:
			return code.StoreInBoxedDouble(code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg)) == il;
		default:
			return !callsOrStoresField(il) && hasWritableResult(il);
		}
	}

	static bool isAllocation(ILInstr* il) {
		return il->Kind() == ILInstr::AllocateObject || (il->Kind() == ILInstr::Call && !callsOrStoresField(il));
	}

	void addDefinitions(SsaValue* value, std::set<uint64_t>& addrs) {
		if (const auto* store = code.StoreInBoxedDouble(value)) {
			addDefinitions(code.ValueReadAt(store->Start(), store->valReg), addrs);
			return;
		}
		if (ILInstr* definition = code.DefinitionOf(value); definition != nullptr && unwritableValuesReadBy(definition).empty())
			addrs.insert(definition->Start());
		const auto preds = value->kind == SsaValue::Phi ? code.Cfg().ReachablePreds(value->block) : std::vector<int>();
		for (size_t i = 0; i < value->operands.size(); ++i) {
			SsaValue* operand = finalReplacement(value->operands[i]);
			ILInstr* definition = code.DefinitionOf(operand);
			if (value->kind != SsaValue::Phi || ConvertsInt(definition) || LoadsUnboxedInt(definition) || !statements.Values().AssignmentAtEndOf(preds[i], value, operand))
				addDefinitions(operand, addrs);
		}
	}
};

bool readsUnknownInput(const FunctionInstructions& code, ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::Unknown: {
		const auto& instr = static_cast<UnknownInstr*>(il)->machineInstr;
		if (instr.id == ARM64_INS_BLR || instr.id == ARM64_INS_BR)
			return true;
		// The code of `sync*` and `async*` also adds a register to `fp`, but to find its own state, and that register holds a constant.
		const bool addsArgumentPositionToFp = instr.id == ARM64_INS_ADD && instr.reads[dart::FPREG] && instr.reads.count() == 2
			&& std::ranges::none_of(std::views::iota(0, (int)A64::Register::kNumberOfRegisters), [&](int reg) { return instr.reads[reg] && code.ConstantReadAt(instr.addr, A64::Register::Value(reg)) != nullptr; });
		if ((!instr.reads[A64::SP_REG] && !instr.reads[dart::FPREG]) || addsArgumentPositionToFp)
			return false;
		return std::ranges::any_of(std::views::iota(0, (int)A64::Register::kNumberOfRegisters), [&](int reg) { return instr.writes[reg] && isSsaReg(reg); });
	}
	case ILInstr::RestoreRegister:
		return std::ranges::any_of(static_cast<RestoreRegisterInstr*>(il)->dstRegs, [](A64::Register reg) { return isSsaReg((int)reg); });
	case ILInstr::FfiCall:
	case ILInstr::LoadStackSlot:
	case ILInstr::LoadFrameSlot:
		return true;
	case ILInstr::LoadValue:
		return !il->GetRegisterLoad().reg.IsSet();
	case ILInstr::CallLeafRuntime:
		return std::ranges::any_of(code.MachineInstructionsOf(il), [](const MachineInstr& instr) {
			return (instr.writes >> A64::Register::V0).any() || std::ranges::any_of(std::views::iota((int)A64::Register::R0, (int)A64::Register::R8), [&](int reg) { return instr.writes[reg]; });
		});
	case ILInstr::SetupParameters:
		return std::ranges::any_of(code.MachineInstructionsOf(il), [&](const MachineInstr& instr) {
			const bool copiesDouble = ((instr.reads & ~instr.writes) >> A64::Register::V0).any();
			return (instr.writes >> A64::Register::V0).any() && !copiesDouble && (instr.addr == il->Start() || code.InstructionAt(instr.addr) == nullptr);
		});
	case ILInstr::Call: {
		auto* callee = static_cast<CallInstr*>(il)->GetFunction();
		if (callee == nullptr)
			return true;
		return callee->IsStub() && !callee->AsStub()->ArgumentRegisters();
	}
	default:
		return false;
	}
}

}  // namespace

std::optional<std::vector<DartText>> MixedBody(const FunctionInstructions& code, FnParams& params, bool isRecovered, bool isGenerativeConstructor, const Operations& operations,
	const std::function<std::string(ILInstr*)>& textOf, const std::function<FunctionStatements(const Operations&, const ShownAssembly&)>& statementsShowing, Consumed& consumed) {
	const auto& cfg = code.Cfg();
	if (cfg.HasLoop() || cfg.HasCatchBlock())
		return std::nullopt;
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !cfg.IsSlowPath(block))
			return std::nullopt;
	ShownAssembly shown{ {}, textOf };
	while (true) {
		const auto otherOperations = operations.Without(shown.addrs);
		auto statements = statementsShowing(otherOperations, shown);
		EmitterStats ignoredStats;
		BodyEmitter emitter(code, params, isRecovered, isGenerativeConstructor, statements, ignoredStats);
		const auto blocksWithUnwrittenCondition = emitter.writeConditions();
		statements.DeclareResults();
		const auto body = emitter.Statements();
		const auto written = InstructionAddrsOf(body);
		MissingInstructions missing(code, otherOperations, shown, statements, written);
		std::set<uint64_t> next;
		for (const uint64_t addr : shown.addrs) {
			if (IsConditionalBranch(code.InstructionAt(addr)) && !emitter.HasConditionInAssembly(code.BlockOf(addr)))
				continue;
			for (ILInstr* writer : statements.Assembly().WritersOfUnlistedRegisters(code.InstructionAt(addr)))
				if (!shown.addrs.contains(writer->Start()))
					next.insert(writer->Start());
		}
		if (next.empty() && missing.IsEmpty())
			for (const int block : blocksWithUnwrittenCondition)
				next.insert(code.InstructionsIn(block).back()->Start());
		if (next.empty() && missing.IsEmpty()) {
			consumed = std::move(statements.ConsumedByStatements());
			auto texts = DartTexts(body);
			if (texts.back() == ReturnWithoutValue)
				texts.pop_back();
			return texts;
		}
		if (next.empty())
			next = missing.NextToShow();
		if (std::ranges::includes(shown.addrs, next) || std::ranges::any_of(next, [&](uint64_t addr) { return readsUnknownInput(code, code.InstructionAt(addr)); }))
			return std::nullopt;
		shown.addrs.merge(next);
	}
}

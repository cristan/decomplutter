#include "pch.h"
#include "MissingInstructions.h"
#include "DartFunction.h"
#include "FilledArray.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <ranges>

MissingInstructions::MissingInstructions(const FunctionInstructions& code, const Operations& operations, const ShownAssembly& shown, FunctionStatements& statements, std::set<uint64_t> written)
	: code(code), reaching(code.Reaching()), operations(operations), shown(shown), statements(statements), written(std::move(written)) {
	for (const auto* values : { &reaching.useOf, &reaching.registerAtCall })
		for (const auto& [read, value] : *values)
			addrsReading[value].push_back(read.first);
	for (const auto& [read, value] : reaching.possiblyReadRegisterAt)
		if (shown.addrs.contains(read.first))
			addrsReading[value].push_back(read.first);
	for (const auto& [addr, value] : reaching.returnOf) {
		addrsReading[value].push_back(addr);
		for (const SsaValue* operand : value->operands)
			if (value->kind == SsaValue::Record)
				addrsReading[operand].push_back(addr);
	}
	for (const int block : code.Cfg().PostOrder())
		for (const auto& il : code.InstructionsIn(block))
			if (!this->written.contains(il->Start()) && !statements.NeedsNoStatement(il->Start()) && !isHarmless(il.get()))
				missing.insert({ il->Start(), il.get() });
	// Each pass visits an instruction after everything that reads its result, except in a loop.
	for (size_t missingBefore = missing.size() + 1; missing.size() < missingBefore; ) {
		missingBefore = missing.size();
		eraseShownByReaders();
	}
}

std::set<uint64_t> MissingInstructions::NextDefinitionsOf(const std::set<SsaValue*>& values) {
	return withMoreAssemblyIfNeeded([&] {
		std::set<uint64_t> addrs;
		std::set<const SsaValue*> visited;
		for (SsaValue* value : values)
			addDefinitions(value, addrs, visited);
		return notShownAmong(std::move(addrs));
	});
}

std::set<uint64_t> MissingInstructions::NextToShow() {
	return withMoreAssemblyIfNeeded([&] {
		const auto next = nextToShowAmong([&](const ILInstr* il) { return !hasDart(il); });
		return next.empty() ? nextToShowAmong([](const ILInstr*) { return true; }) : next;
	});
}

std::set<uint64_t> MissingInstructions::withMoreAssemblyIfNeeded(const std::function<std::set<uint64_t>()>& find) {
	for (const bool splits : { false, true })
		for (const bool showsConversions : { false, true }) {
			splitsOperations = splits;
			showsAllConversions = showsConversions;
			if (const auto addrs = find(); !addrs.empty())
				return addrs;
		}
	return {};
}

std::set<uint64_t> MissingInstructions::notShownAmong(std::set<uint64_t> addrs) const {
	std::erase_if(addrs, [&](uint64_t addr) { return shown.addrs.contains(addr); });
	return addrs;
}

bool MissingInstructions::hasDart(const ILInstr* il) const {
	const auto call = statements.CallAt().find(il->Start());
	return call != statements.CallAt().end() ? !call->second.text.HasUnknownArguments()
		: statements.StoreAt().contains(il->Start()) || statements.ConsumedByStatements().instructions.contains(il->Start());
}

std::set<uint64_t> MissingInstructions::nextToShowAmong(const std::function<bool(const ILInstr*)>& predicate) {
	std::set<uint64_t> readyAddrs, blockedAllocationAddrs, allocationAddrs, partAddrs, loadAddrs, blockingAddrs;
	std::set<const SsaValue*> visited;
	for (ILInstr* il : missing | std::views::values | std::views::filter(predicate)) {
		if (const auto& blocking = unwritableValuesReadBy(il); !blocking.empty()) {
			for (SsaValue* value : blocking)
				addDefinitions(value, blockingAddrs, visited);
			continue;
		}
		(isLoadOrConversion(il) ? loadAddrs : isAllocation(il) ? (hasWritableResult(il) ? allocationAddrs : blockedAllocationAddrs) : isPartOfOtherStatement(il) ? partAddrs : readyAddrs).insert(il->Start());
	}
	for (const auto& candidates : { readyAddrs, blockedAllocationAddrs, blockingAddrs, allocationAddrs, partAddrs, loadAddrs })
		if (const auto addrs = notShownAmong(candidates); !addrs.empty())
			return addrs;
	return {};
}

void MissingInstructions::eraseShownByReaders() {
	auto readsFromBlock = registerReadsFromBlocks();
	for (const int block : code.Cfg().PostOrder()) {
		auto laterReads = readsAfter(block, readsFromBlock);
		for (const auto& il : code.InstructionsIn(block) | std::views::reverse) {
			if (missing.contains({ il->Start(), il.get() }) && isShown(il.get(), laterReads))
				missing.erase({ il->Start(), il.get() });
			laterReads = readsFrom(il.get(), laterReads);
		}
		readsFromBlock[block] = laterReads;
	}
}

std::vector<MissingInstructions::RegisterReads> MissingInstructions::registerReadsFromBlocks() const {
	std::vector<RegisterReads> readsFromBlock(code.Cfg().Blocks().size());
	for (bool changed = true; changed; ) {
		changed = false;
		for (const int block : code.Cfg().PostOrder()) {
			auto reads = readsAfter(block, readsFromBlock);
			for (const auto& il : code.InstructionsIn(block) | std::views::reverse)
				reads = readsFrom(il.get(), reads);
			changed |= reads != readsFromBlock[block];
			readsFromBlock[block] = reads;
		}
	}
	return readsFromBlock;
}

MissingInstructions::RegisterReads MissingInstructions::readsAfter(int block, const std::vector<RegisterReads>& readsFromBlock) const {
	RegisterReads reads;
	for (const int succ : code.Cfg().Blocks()[block].succs) {
		reads.any |= readsFromBlock[succ].any;
		reads.byMissing |= readsFromBlock[succ].byMissing;
	}
	return reads;
}

bool MissingInstructions::isUnreadConstant(ILInstr* load, const RegisterReads& laterReads) const {
	const auto reg = load->GetRegisterLoad().reg;
	const auto def = reaching.defOf.find({ load->Start(), (int)reg });
	return !laterReads.byMissing[reg] && (def == reaching.defOf.end() || !readersOf(def->second).any);
}

bool MissingInstructions::isShown(ILInstr* il, const RegisterReads& laterReads) const {
	switch (il->Kind()) {
	case ILInstr::LoadValue:
		return il->GetRegisterLoad().reg.IsSet() && (isShownByReaders(il, laterReads) || isUnreadConstant(il, laterReads));
	case ILInstr::LoadClassId:
	case ILInstr::BoxInt64:
	case ILInstr::LoadInt32:
	case ILInstr::LoadFrameSlot:
		return isShownByReaders(il, laterReads);
	case ILInstr::MoveReg:
		return isSsaReg((int)static_cast<MoveRegInstr*>(il)->srcReg) && !isSsaReg((int)static_cast<MoveRegInstr*>(il)->dstReg) && isShownByReaders(il, laterReads);
	case ILInstr::LoadField:
		return isSsaReg((int)static_cast<LoadFieldInstr*>(il)->dstReg) && statements.Contexts().IsContext(reaching.defOf.at({ il->Start(), (int)static_cast<LoadFieldInstr*>(il)->dstReg }));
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

bool MissingInstructions::onlySetsStackPointer(const MachineInstr& instr) {
	return instr.writes[A64::SP_REG] && instr.writes.count() == 1 && instr.reads.count() == 1 && (instr.reads[A64::SP_REG] || instr.reads[dart::FPREG]);
}

bool MissingInstructions::isHarmless(ILInstr* il) const {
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
	case ILInstr::BinaryOp:
		return std::ranges::all_of(code.MachineInstructionsOf(il), onlySetsStackPointer);
	case ILInstr::ConditionalBranch:
		// A branch within a block skips a late field's initializer call.
		return static_cast<ConditionalBranchInstr*>(il)->trueTarget == static_cast<ConditionalBranchInstr*>(il)->falseTarget
			|| code.InstructionsIn(code.BlockOf(il->Start())).back().get() != il;
	case ILInstr::Unknown: {
		const auto& instr = static_cast<UnknownInstr*>(il)->machineInstr;
		return instr.id == ARM64_INS_DMB || onlySetsStackPointer(instr) || (instr.id == ARM64_INS_B && code.Cfg().Blocks()[code.BlockOf(il->Start())].succs.size() == 1);
	}
	default:
		return false;
	}
}

bool MissingInstructions::isShownByReaders(ILInstr* il, const RegisterReads& laterReads) const {
	const auto def = reaching.defOf.lower_bound({ il->Start(), 0 });
	if (def != reaching.defOf.end() && def->first.first == il->Start() && !(il->Kind() == ILInstr::LoadValue && def->first.second == A64::Register::R4 && !addrsReading.contains(def->second))) {
		const auto [isRead, isShown] = readersOf(def->second);
		return isRead && isShown;
	}
	const A64::Register reg = il->Kind() == ILInstr::MoveReg ? static_cast<MoveRegInstr*>(il)->dstReg
		: il->Kind() == ILInstr::LoadFrameSlot ? static_cast<LoadFrameSlotInstr*>(il)->dstReg : il->GetRegisterLoad().reg;
	return reg.IsSet() && laterReads.any[reg] && !laterReads.byMissing[reg];
}

MissingInstructions::RegisterReads MissingInstructions::readsFrom(ILInstr* il, const RegisterReads& laterReads) const {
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

MissingInstructions::Readers MissingInstructions::readersOf(const SsaValue* value) const {
	Readers readers{ false, true };
	std::set<const SsaValue*> visited{ value };
	for (std::vector<const SsaValue*> pending{ value }; !pending.empty(); ) {
		const SsaValue* read = pending.back();
		pending.pop_back();
		if (const auto addrs = addrsReading.find(read); addrs != addrsReading.end()) {
			readers.any = true;
			readers.allShown &= std::ranges::none_of(addrs->second, [&](uint64_t addr) { return missing.contains({ addr, code.InstructionAt(addr) }); });
		}
		for (const SsaValue* user : read->users)
			if (user->replacedBy == nullptr && visited.insert(user).second)
				pending.push_back(user);
	}
	return readers;
}

bool MissingInstructions::isResultOfUnwrittenCall(const SsaValue* value) const {
	ILInstr* definition = code.DefinitionOf(value);
	return definition != nullptr && code.MayReturnValue(definition) && missing.contains({ definition->Start(), definition }) && !hasDart(definition);
}

bool MissingInstructions::isWritable(SsaValue* value) {
	const auto [known, isNew] = knownIsWritable.try_emplace(value);
	if (isNew) {
		Consumed ignored;
		known->second = statements.Contexts().IsContext(value) || statements.Values().ObjectValue(value, ignored).has_value();
	}
	return known->second;
}

const std::vector<SsaValue*>& MissingInstructions::unwritableValuesReadBy(ILInstr* il) {
	const auto [known, isNew] = knownUnwritableValuesReadBy.try_emplace({ il, splitsOperations });
	if (isNew)
		known->second = findUnwritableValuesReadBy(il);
	return known->second;
}

std::vector<SsaValue*> MissingInstructions::findUnwritableValuesReadBy(ILInstr* il) {
	if (!splitsOperations) {
		std::vector<SsaValue*> values;
		if (const auto* operation = operations.Containing(il->Start()))
			values = operation->ReadValues();
		else if (const auto entries = IsCallTo(il, kMapFromLiteral) ? FilledArrayPassedTo(code, il) : std::nullopt)
			std::ranges::copy(entries->elements | std::views::transform(&FilledArray::Element::value) | std::views::filter([](SsaValue* value) { return value != nullptr; }), std::back_inserter(values));
		std::erase_if(values, [&](SsaValue* value) { return code.LoadedConstant(value) != nullptr || (isWritable(value) && !isResultOfUnwrittenCall(value)); });
		if (!values.empty())
			return values;
	}
	if (ILInstr* store = splitsOperations ? nullptr : statements.LateFinalStoreCheckedBy(il))
		if (const auto values = statements.Assembly().UnwritableValuesReadBy(store); !values.empty())
			return values;
	return statements.Assembly().UnwritableValuesReadBy(il);
}

bool MissingInstructions::isLoadOrConversion(ILInstr* il) {
	return il->Kind() == ILInstr::LoadValue || il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::BoxInt64 || il->Kind() == ILInstr::LoadInt32
		|| il->Kind() == ILInstr::MoveArgument || il->Kind() == ILInstr::MoveReg || il->Kind() == ILInstr::LoadFrameSlot;
}

bool MissingInstructions::hasWritableResult(ILInstr* il) {
	const auto def = reaching.defOf.lower_bound({ il->Start(), 0 });
	return def != reaching.defOf.end() && def->first.first == il->Start() && isWritable(def->second);
}

bool MissingInstructions::isPartOfOtherStatement(ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::Compare:
	case ILInstr::CompareDouble:
	case ILInstr::BinaryDoubleOp:
	case ILInstr::CallMathFunction:
	case ILInstr::ToInt:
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

bool MissingInstructions::isAllocation(ILInstr* il) {
	return il->Kind() == ILInstr::AllocateObject || (il->Kind() == ILInstr::Call && !callsOrStoresField(il));
}

void MissingInstructions::addDefinitions(SsaValue* value, std::set<uint64_t>& addrs, std::set<const SsaValue*>& visited) {
	if (!visited.insert(value).second)
		return;
	if (const auto* store = code.StoreInBoxedDouble(value)) {
		addDefinitions(code.ValueReadAt(store->Start(), store->valReg), addrs, visited);
		return;
	}
	if (ILInstr* definition = code.DefinitionOf(value)) {
		const auto& blocking = unwritableValuesReadBy(definition);
		// In a loop, a conversion can read the variable that waits for it.
		if (blocking.empty() || (showsAllConversions && ConvertsInt(definition)))
			addrs.insert(definition->Start());
		for (SsaValue* read : blocking)
			addDefinitions(read, addrs, visited);
	}
	const auto preds = value->kind == SsaValue::Phi ? code.Cfg().ReachablePreds(value->block) : std::vector<int>();
	for (size_t i = 0; i < value->operands.size(); ++i) {
		SsaValue* operand = finalReplacement(value->operands[i]);
		ILInstr* definition = code.DefinitionOf(operand);
		if (i >= preds.size() || (showsAllConversions && statements.Assembly().JoinsConvertedInt(operand)) || ConvertsInt(definition) || LoadsUnboxedInt(definition) || !statements.Values().Joined().AssignmentAtEndOf(preds[i], value, operand))
			addDefinitions(operand, addrs, visited);
	}
}

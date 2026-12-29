#include "pch.h"
#include "FrameValues.h"
#include "CodeAnalyzer.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <algorithm>
#include <ranges>
#include <utility>

namespace {

struct Copy {
	Var from;
	Var to;
};

std::optional<Copy> copyMadeBy(const ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::MoveReg: {
		const auto* move = static_cast<const MoveRegInstr*>(il);
		return Copy{ RegVar((int)move->srcReg), RegVar((int)move->dstReg) };
	}
	case ILInstr::LoadFrameSlot: {
		const auto* load = static_cast<const LoadFrameSlotInstr*>(il);
		return Copy{ SlotVar(load->fpOffset), RegVar((int)load->dstReg) };
	}
	case ILInstr::StoreFrameSlot: {
		const auto* store = static_cast<const StoreFrameSlotInstr*>(il);
		return Copy{ RegVar((int)store->srcReg), SlotVar(store->fpOffset) };
	}
	default:
		return std::nullopt;
	}
}

bool loadsClassId(const std::unique_ptr<ILInstr>& il) {
	return il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::LoadTaggedClassIdMayBeSmi;
}

}  // namespace

FrameValues::FrameValues(const FunctionInstructions& code) : code(code), valuesAtStartOfBlock(code.Cfg().Blocks().size()) {
	for (const auto& instr : code.AnalyzedData().machineInstrs)
		writtenRegisters |= instr.writes;

	const auto& cfg = code.Cfg();
	std::vector<std::optional<CopiedValues>> valuesAtEndOfBlock(cfg.Blocks().size());
	for (bool changed = true; changed; ) {
		changed = false;
		for (const int block : cfg.PostOrder() | std::views::reverse) {
			valuesAtStartOfBlock[block] = valuesAfterPredecessors(block, valuesAtEndOfBlock);
			std::optional<CopiedValues> values = valuesAfter(valuesAtStartOfBlock[block], cfg.Blocks()[block].startAddr, cfg.BlockEnd(block));
			changed |= valuesAtEndOfBlock[block] != values;
			valuesAtEndOfBlock[block] = std::move(values);
		}
	}
}

FrameValues::CopiedValues FrameValues::valuesAfterPredecessors(int block, const std::vector<std::optional<CopiedValues>>& valuesAtEndOfBlock) const {
	const auto& cfg = code.Cfg();
	std::optional<CopiedValues> values;
	if (!cfg.IsCatchBlock(block))
		for (const int pred : cfg.ReachablePreds(block)) {
			const auto& valuesAfterPred = valuesAtEndOfBlock[pred];
			if (!valuesAfterPred)
				continue;
			if (!values)
				values = valuesAfterPred;
			std::erase_if(*values, [&](const auto& value) {
				const auto other = valuesAfterPred->find(value.first);
				return other == valuesAfterPred->end() || other->second != value.second;
			});
		}
	return values.value_or(CopiedValues{});
}

bool FrameValues::makesCall(const ILInstr* il) const {
	return std::ranges::any_of(code.MachineInstructionsOf(il), [&](const MachineInstr& instr) {
		return (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR) && !code.Cfg().IsSkippable(instr.addr);
	});
}

FrameValues::CopiedValues FrameValues::valuesAfter(CopiedValues values, uint64_t start, uint64_t end) const {
	for (const auto& il : code.InstructionsBetween(start, end)) {
		if (il->Kind() == ILInstr::SetupParameters) {
			for (const auto& [var, index] : ParametersAfterPrologue(code.Params()))
				values[var] = index;
			continue;
		}
		if (const auto copy = copyMadeBy(il.get())) {
			values[copy->to] = values.try_emplace(copy->from, il->Start()).first->second;
			continue;
		}
		const bool isCall = makesCall(il.get());
		std::erase_if(values, [&](const auto& value) { return !value.first.slot && (isCall || code.WritesRegister(il.get(), A64::Register::Value{ value.first.reg })); });
	}
	return values;
}

bool FrameValues::isReadAfter(const ILInstr* call, const Var& slot) const {
	const auto& cfg = code.Cfg();
	std::set<int> visited;
	for (std::vector<std::pair<int, uint64_t>> pending{ { code.BlockOf(call->Start()), call->End() } }; !pending.empty(); ) {
		const auto [block, start] = pending.back();
		pending.pop_back();
		bool isOverwritten = false;
		for (const auto& il : code.InstructionsBetween(start, cfg.BlockEnd(block))) {
			const auto copy = copyMadeBy(il.get());
			if (copy && copy->from == slot)
				return true;
			isOverwritten = copy && copy->to == slot;
			if (isOverwritten)
				break;
		}
		if (!isOverwritten)
			for (const int next : cfg.Blocks()[block].succs)
				if (visited.insert(next).second)
					pending.push_back({ next, cfg.Blocks()[next].startAddr });
	}
	return false;
}

bool FrameValues::hasUnusedNonArgumentRegister(bool isDecimal) const {
	const auto argumentRegisters = ArgumentsInRegisters{}.PossibleRegisters();
	for (int number = 0; number < A64::Register::kNumberOfRegisters; ++number) {
		const A64::Register reg = A64::Register::Value{ number };
		if (isSsaReg(number) && reg != A64::Register::V31 && reg.IsDecimal() == isDecimal && !writtenRegisters[number] && std::ranges::find(argumentRegisters, reg) == argumentRegisters.end())
			return true;
	}
	return false;
}

std::optional<uint64_t> FrameValues::ValueAtCall(const ILInstr* call, A64::Register reg) const {
	const int block = code.BlockOf(call->Start());
	const auto values = valuesAfter(valuesAtStartOfBlock[block], code.Cfg().Blocks()[block].startAddr, call->Start());
	const auto value = values.find(RegVar((int)reg));
	return value != values.end() ? std::optional(value->second) : std::nullopt;
}

std::set<int> FrameValues::RegistersWithoutArgumentOf(const ILInstr* call) const {
	const int block = code.BlockOf(call->Start());
	const uint64_t blockStart = code.Cfg().Blocks()[block].startAddr;
	const auto beforeCall = code.InstructionsBetween(blockStart, call->Start());
	const auto classIdLoad = std::ranges::find_if(beforeCall | std::views::reverse, loadsClassId);
	const uint64_t classIdLoadEnd = classIdLoad != std::ranges::rend(beforeCall) ? (*classIdLoad)->End() : blockStart;
	const auto values = valuesAfter(valuesAtStartOfBlock[block], blockStart, classIdLoadEnd);
	std::set<int> registers;
	for (const auto& [var, valueId] : values) {
		const A64::Register reg = A64::Register::Value{ var.reg };
		if (!var.slot && hasUnusedNonArgumentRegister(reg.IsDecimal())
			&& std::ranges::none_of(code.InstructionsBetween(classIdLoadEnd, call->Start()), [&](const auto& il) { return code.WritesRegister(il.get(), reg); })
			&& std::ranges::any_of(values, [&](const auto& other) { return other.first.slot && other.second == valueId && isReadAfter(call, other.first); }))
			registers.insert(var.reg);
	}
	return registers;
}

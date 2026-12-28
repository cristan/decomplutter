#include "pch.h"
#include "MixedBody.h"
#include "BodyEmitter.h"
#include "DartStub.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "MissingInstructions.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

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
	case ILInstr::JumpThroughTable:
	case ILInstr::LoadStackSlot:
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

std::optional<std::vector<DartText>> MixedBody(const FunctionInstructions& code, const Operations& operations,
	const std::function<std::string(ILInstr*)>& textOf, const std::function<FunctionStatements(const Operations&, const ShownAssembly&)>& statementsShowing, Consumed& consumed) {
	const auto& cfg = code.Cfg();
	// The SSA has no values for a loop that starts with the function's first instruction.
	if (cfg.IsLoopHeader(0))
		return std::nullopt;
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !cfg.NeedsNoDart(block))
			return std::nullopt;
	ShownAssembly shown{ {}, textOf };
	std::set<uint64_t> constantsCheckedAgain;
	while (true) {
		const auto otherOperations = operations.Without(shown.addrs);
		auto statements = statementsShowing(otherOperations, shown);
		EmitterStats ignoredStats;
		BodyEmitter emitter(code, statements, ignoredStats);
		const auto blocksWithUnwrittenCondition = emitter.writeConditions();
		statements.DeclareResults();
		std::set<uint64_t> next;
		for (const uint64_t addr : shown.addrs) {
			if (IsConditionalBranch(code.InstructionAt(addr)) && !emitter.HasConditionInAssembly(code.BlockOf(addr)))
				continue;
			for (ILInstr* writer : statements.Assembly().WritersOfUnlistedRegisters(code.InstructionAt(addr)))
				if (!shown.addrs.contains(writer->Start()))
					next.insert(writer->Start());
		}
		// The body can only be written when every variable that a loop changes can.
		if (const auto& unwrittenLoopVariables = emitter.UnwrittenLoopVariables(); !unwrittenLoopVariables.empty())
			next.merge(MissingInstructions(code, otherOperations, shown, statements, {}).NextDefinitionsOf(unwrittenLoopVariables));
		else if (next.empty()) {
			const auto body = emitter.Statements();
			MissingInstructions missing(code, otherOperations, shown, statements, InstructionAddrsOf(body));
			if (missing.IsEmpty())
				for (const int block : blocksWithUnwrittenCondition)
					next.insert(code.InstructionsIn(block).back()->Start());
			else
				next = missing.NextToShow();
			if (missing.IsEmpty() && next.empty()) {
				// A constant shown because a call was still assembly may be needless now that the call is Dart.
				// Try once without it.
				if (std::erase_if(shown.addrs, [&](uint64_t addr) {
					return code.InstructionAt(addr)->Kind() == ILInstr::LoadValue && !statements.CallAt().at(addr).resultVariable && constantsCheckedAgain.insert(addr).second;
				}) != 0)
					continue;
				if (!emitter.WroteAllTries())
					return std::nullopt;
				const auto notedBody = WithNotesOnUncaughtErrors(body);
				if (!notedBody)
					return std::nullopt;
				consumed = std::move(statements.ConsumedByStatements());
				return DartTexts(*notedBody);
			}
		}
		if (std::ranges::includes(shown.addrs, next) || std::ranges::any_of(next, [&](uint64_t addr) { return readsUnknownInput(code, code.InstructionAt(addr)); }))
			return std::nullopt;
		shown.addrs.merge(next);
	}
}

#include "pch.h"
#include "FunctionAssembly.h"
#include "CodeAnalyzer.h"
#include "DartDispatchTable.h"
#include "DartFunction.h"
#include "FunctionCfg.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "Ssa.h"
#include "ValueTypes.h"
#include "VarValue.h"
#include "il.h"
#include <sstream>

namespace {

// Forward a compile-time constant from where it is loaded into a register to where
// that register is read, so a use site shows the value instead of a bare register
// name. Keyed by A64::Register's integer value; reset per function.
using RegConstMap = std::unordered_map<int, std::string>;

// Only genuine compile-time constants are forwarded. A runtime value (parameter,
// computed expression, instance) is left as its register name and is never shown as
// if it were fixed.
bool IsForwardableConstant(VarValue* value)
{
	if (value == nullptr || !value->HasValue())
		return false;
	switch (value->RawTypeId()) {
	case dart::kStringCid:
	case dart::kBoolCid:
	case dart::kNullCid:
	case dart::kIntegerCid:
	case dart::kDoubleCid:
	case dart::kTypeCid:
		return true;
	default:
		return false;
	}
}

void AppendKnownValue(const RegConstMap& regConst, A64::Register reg, std::string& hint)
{
	if (!reg.IsSet())
		return;
	const auto it = regConst.find((int)reg);
	if (it == regConst.end())
		return;
	if (!hint.empty())
		hint += ", ";
	hint += std::format("{} = {}", reg.Name(), it->second);
}

void Forget(RegConstMap& regConst, A64::Register reg)
{
	if (reg.IsSet())
		regConst.erase((int)reg);
}

// Advance the register-constant tracking by one instruction and return the value
// hint for a use that reads a tracked register (empty otherwise). A read is resolved
// against the state before this instruction, so an instruction that both reads and
// writes a register shows the incoming value.
std::string TrackAndHint(ILInstr* il, RegConstMap& regConst)
{
	std::string hint;

	const auto loaded = il->GetRegisterLoad();
	if (loaded.reg.IsSet()) {
		Forget(regConst, loaded.reg);
		if (IsForwardableConstant(loaded.value))
			regConst[(int)loaded.reg] = loaded.value->ToString();
		return hint;
	}

	if (il->Kind() == ILInstr::MoveReg) {
		auto* ins = static_cast<MoveRegInstr*>(il);
		const auto it = regConst.find((int)ins->srcReg);
		if (it != regConst.end())
			regConst[(int)ins->dstReg] = it->second;
		else
			Forget(regConst, ins->dstReg);
		return hint;
	}

	const auto effect = il->ForwardingEffect();
	AppendKnownValue(regConst, effect.read, hint);
	if (effect.clobbersAll)
		regConst.clear();
	else {
		Forget(regConst, effect.written);
		Forget(regConst, effect.clobbered);
	}

	return hint.empty() ? hint : "  ; " + hint;
}

// Returns the nameless function that the instruction calls, and null when there is none.
const DartFunction* calledNamelessFunction(ILInstr* il)
{
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && !callee->IsStub() && !callee->AsFunction()->HasFunctionObject() ? callee->AsFunction() : nullptr;
}

} // namespace

std::string FunctionAssembly::methodNamesOf(ILInstr* il) const
{
	if (il->Kind() != ILInstr::GdtCall)
		return {};
	const auto members = types.MembersCalledBy(static_cast<GdtCallInstr*>(il));
	std::string text;
	for (const auto& member : members)
		text += std::format("{}`{}{}`", !text.empty() ? ", " : members.size() > 1 ? "  // calls one of " : "  // calls ", member.isGetterOrTearOff ? "get " : "", member.name);
	return text;
}

std::string FunctionAssembly::variableOf(ILInstr* il) const
{
	const auto variable = contexts.VariableAt(il);
	return variable ? "  // variable `" + variable->name + "`" : std::string();
}

std::string FunctionAssembly::ilBodyOf(ILInstr* il) const
{
	if (const auto* callee = calledNamelessFunction(il))
		return "r0 = " + callee->NameFromAddress() + "()";
	return il->ToString() + methodNamesOf(il) + variableOf(il);
}

std::string FunctionAssembly::TextOf(ILInstr* il) const
{
	if (il->Kind() == ILInstr::InstanceOf)
		return ilBodyOf(il);
	const auto instrs = code.MachineInstructionsOf(il);
	const auto& asmText = code.AnalyzedData().asmTexts.AtAddr(il->Start());
	if (instrs.size() != 1 || (il->Kind() == ILInstr::LoadValue && asmText.dataType == AsmText::PoolOffset)) {
		std::string text = ilBodyOf(il);
		const bool showsWholeValue = IsForwardableConstant(il->GetRegisterLoad().value);
		for (const auto& instr : instrs)
			if (const auto& instrText = code.AnalyzedData().asmTexts.AtAddr(instr.addr); instrText.dataType == AsmText::PoolOffset && !showsWholeValue)
				text += "  // " + annotationOf(instrText);
		return text;
	}
	std::istringstream line(asmText.text);
	std::string text, operands;
	line >> text;
	std::getline(line >> std::ws, operands);
	// The statement around a branch shows where it goes.
	if (IsConditionalBranch(il))
		operands.erase(operands.find_last_of(',') != std::string::npos ? operands.find_last_of(',') : 0);
	if (!operands.empty())
		text += " " + operands;
	const auto fieldOf = [&](A64::Register objReg, uint32_t offset) {
		const auto* object = code.ValueReadAt(il->Start(), objReg);
		return object != nullptr && code.IsReadFromUnboxedField(object) ? std::string() : std::format("field_{:x}", offset + dart::kHeapObjectTag);
	};
	const auto elementOf = [](VarStorage idx, const ArrayOp& arrayOp) { return arrayOp.isAtDataPointer || (idx.kind == VarStorage::SmallImm && arrayOp.arrType == ArrayOp::Unknown) ? std::string() : "element " + idx.Name(); };
	const auto annotation = il->Kind() == ILInstr::LoadField ? fieldOf(static_cast<LoadFieldInstr*>(il)->objReg, static_cast<LoadFieldInstr*>(il)->offset)
		: il->Kind() == ILInstr::StoreField ? fieldOf(static_cast<StoreFieldInstr*>(il)->objReg, static_cast<StoreFieldInstr*>(il)->offset)
		: il->Kind() == ILInstr::LoadArrayElement ? elementOf(static_cast<LoadArrayElementInstr*>(il)->idx, static_cast<LoadArrayElementInstr*>(il)->arrayOp)
		: il->Kind() == ILInstr::StoreArrayElement ? elementOf(static_cast<StoreArrayElementInstr*>(il)->idx, static_cast<StoreArrayElementInstr*>(il)->arrayOp) : annotationOf(asmText);
	return text + (annotation.empty() ? "" : "  // " + annotation) + variableOf(il);
}

// Returns the notes for calls that a catch block handles, by address.
static std::unordered_map<uint64_t, std::string> catchNotes(const FunctionCfg& cfg)
{
	std::unordered_map<uint64_t, std::string> texts;
	for (const auto& caught : cfg.ReachableCallsInTry()) {
		auto& text = texts[caught.call->addr] = std::format("  ; if it throws -> {:#x}", caught.call->catchAddr);
		for (const auto& input : caught.call->inputs) {
			const auto source = input.constant != nullptr ? input.constant->ToString() : SlotName(input.sourceOffset);
			text += ", " + SlotName(input.offset) + "=" + (input.boxesNumber ? "boxed(" + source + ")" : source);
		}
	}
	return texts;
}

std::string FunctionAssembly::Listing(const FunctionCfg& cfg, const SsaAnnotations& ssa, const std::unordered_map<uint64_t, std::string>& expressionAt,
	const std::unordered_map<uint64_t, std::string>& anchorsByAddress) const
{
	std::ostringstream asmBody;
	const auto branchConds = cfg.RecoveredConditions();
	const auto notes = catchNotes(cfg);
	const auto catchNoteAt = [&](uint64_t a) -> std::string {
		const auto it = notes.find(a);
		return it != notes.end() ? it->second : std::string();
	};
	const auto condOf = [&](uint64_t a) -> std::string {
		const auto it = branchConds.find(a);
		return it != branchConds.end() ? "  ; " + it->second : std::string();
	};
	const auto exprOf = [&](uint64_t a) -> std::string {
		const auto it = expressionAt.find(a);
		return it != expressionAt.end() ? "  ;; " + it->second : std::string();
	};
	const auto ssaIlOf = [&](uint64_t a) -> std::string {
		const auto it = ssa.ilHint.find(a);
		return it != ssa.ilHint.end() ? it->second : std::string();
	};
	const auto ssaAsmOf = [&](uint64_t a) -> std::string {
		const auto it = ssa.asmHint.find(a);
		return it != ssa.asmHint.end() ? it->second : std::string();
	};
	const auto calleeAnchorOf = [&](ILInstr* il) -> std::string {
		const auto* callee = calledNamelessFunction(il);
		if (callee == nullptr)
			return {};
		const auto it = anchorsByAddress.find(callee->Address());
		return it != anchorsByAddress.end() ? "  // callee anchors:" + it->second : std::string();
	};
	auto il_itr = code.AnalyzedData().il_insns.begin();
	AddrRange range;
	RegConstMap regConst;
	auto& asmTexts = code.AnalyzedData().asmTexts.Data();
	ASSERT(!asmTexts.empty());
	for (auto& asmText : asmTexts) {
		const std::string extra = annotationOf(asmText);

		if (const auto ph = ssa.phiHeader.find(asmText.addr); ph != ssa.phiHeader.end())
			asmBody << ph->second;

		asmBody << "    // ";

		if (range.Has(asmText.addr)) {
			asmBody << "    ";
		}
		else {
			while ((*il_itr)->Start() < asmText.addr) {
				const auto hint = TrackAndHint((*il_itr).get(), regConst);
				if ((*il_itr)->HasOwnLine()) {
					asmBody << std::format("{:#x}: {}{}{}{}{}{}\n", (*il_itr)->Start(), ilBodyOf((*il_itr).get()), condOf((*il_itr)->Start()), hint, ssaIlOf((*il_itr)->Start()), calleeAnchorOf((*il_itr).get()), exprOf((*il_itr)->Start()));
					asmBody << "    // ";
				}
				++il_itr;
			}
			if ((*il_itr)->Start() == asmText.addr) {
				const auto hint = TrackAndHint((*il_itr).get(), regConst);
				if ((*il_itr)->HasOwnLine()) {
					asmBody << std::format("{:#x}: {}{}{}{}{}{}\n", asmText.addr, ilBodyOf((*il_itr).get()), condOf(asmText.addr), hint, ssaIlOf(asmText.addr), calleeAnchorOf((*il_itr).get()), exprOf(asmText.addr));
					asmBody << "    //     ";
					range = (*il_itr)->Range();
				}
				++il_itr;
			}
		}

		if (extra.empty())
			asmBody << std::format("{:#x}: {}{}{}\n", asmText.addr, &asmText.text[0], ssaAsmOf(asmText.addr), catchNoteAt(asmText.addr));
		else
			asmBody << std::format("{:#x}: {}  ; {}{}{}\n", asmText.addr, &asmText.text[0], extra, ssaAsmOf(asmText.addr), catchNoteAt(asmText.addr));
	}
	return asmBody.str();
}

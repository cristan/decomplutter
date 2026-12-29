#include "pch.h"
#include "LateFieldRead.h"
#include "DartApp.h"
#include "FunctionInstructions.h"
#include <algorithm>
#include <iterator>

namespace {

// Returns the read that the value comes from, when it reads a late field with an initializer.
// The stub sets the field and returns its value, which meets the loaded value in a phi.
std::optional<LateFieldRead> lateFieldReadWithInitializer(const FunctionInstructions& code, SsaValue* value) {
	if (value->kind != SsaValue::Phi || value->operands.size() != 2)
		return std::nullopt;
	ILInstr* load = nullptr;
	ILInstr* stubCall = nullptr;
	for (SsaValue* operand : value->operands) {
		ILInstr* il = code.DefinitionOf(finalReplacement(operand));
		if (il == nullptr)
			return std::nullopt;
		if (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField)
			load = il;
		else if (RunsLateFieldInitializer(il))
			stubCall = il;
	}
	if (load == nullptr || stubCall == nullptr)
		return std::nullopt;
	return LateFieldRead{ load, stubCall, value->defAddr };
}

// Returns the read that loads the value, when the field has no initializer or nothing uses the value.
// The stub runs when the field isn't set.
std::optional<LateFieldRead> lateFieldReadWithoutPhi(const FunctionInstructions& code, SsaValue* value) {
	ILInstr* load = code.DefinitionOf(value);
	if (load == nullptr)
		return std::nullopt;
	if (load->Kind() != ILInstr::LoadField && load->Kind() != ILInstr::LoadStaticField)
		return std::nullopt;
	const auto fromLoad = code.InstructionsBetween(load->Start(), code.Cfg().BlockEnd(code.BlockOf(load->Start())));
	const auto branchIt = std::ranges::find_if(fromLoad, [](const auto& il) { return il->Kind() == ILInstr::ConditionalBranch; });
	if (branchIt == fromLoad.end() || (*std::prev(branchIt))->Kind() != ILInstr::Compare)
		return std::nullopt;
	auto* compare = static_cast<CompareInstr*>(std::prev(branchIt)->get());
	if (code.ValueReadAt(compare->Start(), compare->lhs.reg) != value)
		return std::nullopt;
	auto* branch = static_cast<ConditionalBranchInstr*>(branchIt->get());
	const auto errorInstructions = code.InstructionsIn(code.BlockOf(branch->trueTarget));
	const auto errorCall = std::ranges::find_if(errorInstructions, [](const auto& il) {
		return IsCallTo(il.get(), "LateInitializationErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "LateInitializationErrorSharedWithFPURegsStub");
	});
	if (errorCall != errorInstructions.end())
		return LateFieldRead{ load, errorCall->get(), branch->falseTarget };
	const auto initializerCall = code.InstructionsIn(code.BlockOf(branch->falseTarget)).back().get();
	if (!RunsLateFieldInitializer(initializerCall) || initializerCall->End() != branch->trueTarget || std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0)
		return std::nullopt;
	return LateFieldRead{ load, initializerCall, branch->trueTarget };
}

}  // namespace

bool RunsLateFieldInitializer(ILInstr* il) {
	return IsCallTo(il, "InitLateFinalInstanceFieldStub") || IsCallTo(il, "InitLateInstanceFieldStub")
		|| IsCallTo(il, "InitLateFinalStaticFieldStub") || IsCallTo(il, "InitLateStaticFieldStub") || IsCallTo(il, "InitSharedLateStaticFieldStub");
}

std::optional<LateFieldRead> FindLateFieldRead(const FunctionInstructions& code, SsaValue* value) {
	if (auto read = lateFieldReadWithInitializer(code, value))
		return read;
	return lateFieldReadWithoutPhi(code, value);
}

std::optional<StaticFieldRead> FindStaticFieldRead(const FunctionInstructions& code, SsaValue* value) {
	const auto lateRead = FindLateFieldRead(code, value);
	const auto* load = lateRead ? code.InstructionOfKindAt<LoadStaticFieldInstr>(lateRead->load->Start(), ILInstr::LoadStaticField) : code.StaticFieldLoadOf(value);
	const auto* field = load != nullptr ? code.App().StaticFieldAt(load->fieldOffset) : nullptr;
	if (field == nullptr)
		return std::nullopt;
	StaticFieldRead read{ field, { load->Start() } };
	if (lateRead)
		for (const auto& il : code.InstructionsBetween(load->Start(), lateRead->end))
			read.instructionAddrs.insert(il->Start());
	return read;
}

const DartField& FieldReadBy(const FunctionInstructions& code, const LateFieldRead& read) {
	const auto stubCallIt = std::ranges::find_if(code.All(), [&](const auto& il) { return il == read.stubCall; });
	return static_cast<VarField*>((*std::prev(stubCallIt))->GetRegisterLoad().value)->field;
}

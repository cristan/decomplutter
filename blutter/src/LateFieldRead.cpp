#include "pch.h"
#include "LateFieldRead.h"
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

// Returns the read that the value comes from, when it reads a late field without an initializer.
// The stub throws, and the code jumps to its call when the loaded value shows that the field isn't set.
std::optional<LateFieldRead> lateFieldReadWithoutInitializer(const FunctionInstructions& code, SsaValue* value) {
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
	const auto stubCall = std::ranges::find_if(errorInstructions, [](const auto& il) {
		return IsCallTo(il.get(), "LateInitializationErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "LateInitializationErrorSharedWithFPURegsStub");
	});
	if (stubCall == errorInstructions.end())
		return std::nullopt;
	return LateFieldRead{ load, stubCall->get(), branch->falseTarget };
}

}  // namespace

bool RunsLateFieldInitializer(ILInstr* il) {
	return IsCallTo(il, "InitLateFinalInstanceFieldStub") || IsCallTo(il, "InitLateInstanceFieldStub")
		|| IsCallTo(il, "InitLateFinalStaticFieldStub") || IsCallTo(il, "InitLateStaticFieldStub");
}

std::optional<LateFieldRead> FindLateFieldRead(const FunctionInstructions& code, SsaValue* value) {
	if (auto read = lateFieldReadWithInitializer(code, value))
		return read;
	return lateFieldReadWithoutInitializer(code, value);
}

const DartField& FieldReadBy(const FunctionInstructions& code, const LateFieldRead& read) {
	const auto stubCallIt = std::ranges::find_if(code.All(), [&](const auto& il) { return il.get() == read.stubCall; });
	return static_cast<VarField*>((*std::prev(stubCallIt))->GetRegisterLoad().value)->field;
}

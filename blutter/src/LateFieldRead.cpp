#include "pch.h"
#include "LateFieldRead.h"
#include "DartApp.h"
#include "FunctionInstructions.h"
#include <algorithm>
#include <iterator>

namespace {

// Returns the read that the value comes from, when it reads a late field with an initializer.
// The stub sets the field and returns its value.
std::optional<LateFieldRead> lateFieldReadWithInitializer(const FunctionInstructions& code, SsaValue* value) {
	ILInstr* stubCall = code.DefinitionOf(value);
	if (stubCall == nullptr || !RunsLateFieldInitializer(stubCall))
		return std::nullopt;
	const auto block = code.InstructionsIn(code.BlockOf(stubCall->Start()));
	auto branchIt = std::ranges::find(block, stubCall, [](const auto& il) { return il.get(); });
	while (branchIt != block.begin() && (*branchIt)->Kind() != ILInstr::ConditionalBranch)
		--branchIt;
	if (branchIt == block.begin() || (*std::prev(branchIt))->Kind() != ILInstr::Compare)
		return std::nullopt;
	auto* compare = static_cast<CompareInstr*>(std::prev(branchIt)->get());
	ILInstr* load = code.DefinitionOf(code.ValueReadAt(compare->Start(), compare->lhs.reg));
	if (load == nullptr || (load->Kind() != ILInstr::LoadField && load->Kind() != ILInstr::LoadStaticField))
		return std::nullopt;
	return LateFieldRead{ load, stubCall, stubCall->End() };
}

// Returns the read that loads the value, which the code then compares with the sentinel.
// The stub runs when the field isn't set.
std::optional<LateFieldRead> lateFieldReadByLoad(const FunctionInstructions& code, SsaValue* value) {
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
	if (!code.ComparesWithSentinel(*compare) || code.ValueReadAt(compare->Start(), compare->lhs.reg) != value)
		return std::nullopt;
	auto* branch = static_cast<ConditionalBranchInstr*>(branchIt->get());
	const auto errorInstructions = code.InstructionsIn(code.BlockOf(branch->trueTarget));
	const auto errorCall = std::ranges::find_if(errorInstructions, [](const auto& il) {
		return IsCallTo(il.get(), "LateInitializationErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "LateInitializationErrorSharedWithFPURegsStub");
	});
	if (errorCall != errorInstructions.end())
		return LateFieldRead{ load, errorCall->get(), branch->falseTarget };
	const auto skipped = code.InstructionsBetween(branch->falseTarget, branch->trueTarget);
	if (skipped.empty() || !RunsLateFieldInitializer(skipped.back().get()))
		return std::nullopt;
	return LateFieldRead{ load, skipped.back().get(), branch->trueTarget };
}

}  // namespace

bool RunsLateFieldInitializer(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	if (callee == nullptr || !callee->IsStub())
		return false;
	const auto name = callee->FullName();
	return name == "InitLateFinalInstanceFieldStub" || name == "InitLateInstanceFieldStub"
		|| name == "InitLateFinalStaticFieldStub" || name == "InitLateStaticFieldStub" || name == "InitSharedLateStaticFieldStub";
}

std::optional<LateFieldRead> FindLateFieldRead(const FunctionInstructions& code, SsaValue* value) {
	if (auto read = lateFieldReadWithInitializer(code, value))
		return read;
	return lateFieldReadByLoad(code, value);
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

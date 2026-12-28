#include "pch.h"
#include "LateFinalAssignment.h"
#include "FunctionInstructions.h"
#include "VarValue.h"
#include <algorithm>
#include <optional>

namespace {

// Except the store that boxes an assigned double, which comes after the check.
bool changesNothingBetween(const FunctionInstructions& code, uint64_t from, uint64_t to) {
	return !code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
		const auto* store = code.InstructionOfKindAt<StoreFieldInstr>(il->Start(), ILInstr::StoreField);
		return callsOrStoresField(il) && (store == nullptr || code.StoreInBoxedDouble(code.ValueReadAt(store->Start(), store->objReg)) != store);
	});
}

std::optional<LateFinalAssignment> assignmentCheckedBefore(const FunctionInstructions& code, int errorBlock) {
	const auto errorInstructions = code.InstructionsIn(errorBlock);
	const auto preds = code.Cfg().ReachablePreds(errorBlock);
	if (errorInstructions.size() < 2 || !IsTrap(errorInstructions.back().get()) || preds.size() != 1)
		return std::nullopt;
	ILInstr* errorCall = errorInstructions[errorInstructions.size() - 2].get();
	if (!IsCallTo(errorCall, kThrowFieldAlreadyInitialized))
		return std::nullopt;
	const auto branch = code.EqualityBranchAtEndOf(preds.front());
	if (!branch || !code.ComparesWithSentinel(*branch->compare) || code.BlockOf(branch->targetWhereEqual) == errorBlock)
		return std::nullopt;
	const auto* load = code.FieldLoadOf(code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg));
	if (load == nullptr)
		return std::nullopt;
	const uint64_t branchAddr = code.InstructionsIn(preds.front()).back()->Start();
	const auto store = std::ranges::find_if(code.All(), [&](const auto& il) {
		const auto* fieldStore = code.InstructionOfKindAt<StoreFieldInstr>(il->Start(), ILInstr::StoreField);
		return fieldStore != nullptr && fieldStore->offset == load->offset && code.ValueReadAt(il->Start(), fieldStore->objReg) == code.ValueReadAt(load->Start(), load->objReg)
			&& code.AlwaysRunTogether(code.BlockOf(branch->targetWhereEqual), code.BlockOf(il->Start())) && changesNothingBetween(code, branchAddr, il->Start());
	});
	if (store == code.All().end())
		return std::nullopt;
	const auto* name = code.StackArgumentConstant(errorCall, 0);
	const std::string& nameWithLibraryKey = static_cast<const VarString*>(name)->str;
	LateFinalAssignment assignment{ static_cast<StoreFieldInstr*>(store->get()), errorCall, { load->Start(), branch->compare->Start(), branchAddr }, nameWithLibraryKey.substr(0, nameWithLibraryKey.find('@')) };
	for (const auto& il : errorInstructions)
		assignment.checkAddrs.insert(il->Start());
	return assignment;
}

}  // namespace

std::vector<LateFinalAssignment> FindLateFinalAssignments(const FunctionInstructions& code) {
	std::vector<LateFinalAssignment> assignments;
	for (const int block : code.Cfg().PostOrder())
		if (auto assignment = assignmentCheckedBefore(code, block))
			assignments.push_back(std::move(*assignment));
	return assignments;
}

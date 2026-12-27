#include "pch.h"
#include "TypeArguments.h"
#include "CodeAnalyzer.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <optional>

namespace {

// Returns the block that runs when the function is called without type arguments, if the given one ends with a branch on that.
std::optional<int> blockForMissingTypeArguments(const FunctionInstructions& code, int branchBlock) {
	const auto& condition = code.Cfg().Blocks()[branchBlock].branch;
	if (!condition || !condition->resolved)
		return std::nullopt;
	const auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(condition->terminatorAddr));
	if (branch->form != ConditionalBranchInstr::Form::Cbz && branch->form != ConditionalBranchInstr::Form::Cbnz)
		return std::nullopt;
	const auto* tested = code.ValueReadAt(branch->Start(), branch->reg);
	return tested != nullptr && code.IsTypeArgumentCount(tested) ? std::optional(code.BlockOf(branch->form == ConditionalBranchInstr::Form::Cbz ? branch->trueTarget : branch->falseTarget)) : std::nullopt;
}

}  // namespace

const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code) {
	if (code.Params().defaultTypeArguments)
		return static_cast<const VarTypeArgument*>(code.Params().defaultTypeArguments.get());
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block) {
		const auto blockWithDefaults = code.Cfg().Idom()[block] != -1 ? blockForMissingTypeArguments(code, block) : std::nullopt;
		if (!blockWithDefaults)
			continue;
		for (const auto& il : code.InstructionsIn(*blockWithDefaults))
			if (il->Kind() == ILInstr::LoadValue)
				if (const auto* constant = static_cast<LoadValueInstr*>(il.get())->val.Value(); constant != nullptr && constant->RawTypeId() == dart::kTypeArgumentsCid)
					return static_cast<const VarTypeArgument*>(constant);
	}
	return nullptr;
}

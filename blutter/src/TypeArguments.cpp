#include "pch.h"
#include "TypeArguments.h"
#include "CodeAnalyzer.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <ranges>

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

bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs) {
	const auto& params = code.Params();
	if (!params.typeArguments || value == nullptr)
		return false;
	const auto isImplicitParameter = [&](const SsaValue* candidate, const std::string& name) {
		return candidate != nullptr && candidate->kind == SsaValue::Param && params.implicitParamName == name && !params.ArgNumber(candidate->paramIndex);
	};
	if (value->kind == SsaValue::Param)
		return isImplicitParameter(value, "typeArguments");
	if (const auto* load = code.FieldLoadOf(value)) {
		if ((int32_t)load->offset + dart::kHeapObjectTag != params.typeArguments->offsetInClosure || !isImplicitParameter(code.ValueReadAt(load->Start(), load->objReg), "closure"))
			return false;
		instructionAddrs.insert(load->Start());
		return true;
	}
	return value->kind == SsaValue::LiveIn && (value->var.slot ? value->var.offset == params.typeArguments->localOffset : value->var.reg == (int)params.typeArguments->reg);
}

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

std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, int count, Consumed& consumed) {
	const auto& typeArguments = code.Params().typeArguments;
	if (!typeArguments || count > (int)typeArguments->parameterNames.size() || !HoldsOwnTypeArguments(code, value, consumed.instructions))
		return std::nullopt;
	std::string text;
	for (const auto& name : typeArguments->parameterNames | std::views::take(count))
		text += (text.empty() ? "<" : ", ") + name;
	return text + ">";
}

std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed) {
	if (!HoldsOwnTypeArguments(code, value, consumed.instructions))
		return std::nullopt;
	const auto& parameterNames = code.Params().typeArguments->parameterNames;
	return parameterNames.empty() ? "typeArguments" : OwnTypeArgumentsText(code, value, (int)parameterNames.size(), consumed);
}

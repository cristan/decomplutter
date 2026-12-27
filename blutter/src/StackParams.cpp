#include "pch.h"
#include "StackParams.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "il.h"
#include <algorithm>

int stackParameterCountFromReads(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	const bool hasFrame = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::EnterFrame; });
	int count = 0;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::LoadFrameSlot)
			count = std::max(count, static_cast<LoadFrameSlotInstr*>(il.get())->fpOffset / (int)sizeof(void*) - 1);
		else if (il->Kind() == ILInstr::LoadStackSlot && !hasFrame)
			count = std::max(count, static_cast<LoadStackSlotInstr*>(il.get())->slot + 1);
	return count;
}

StackParams stackParams(DartFunction* dartFn, const DecompilationContext& context)
{
	StackParams result;
	const int countBeforeStack = dartFn->ArgumentsFromCallers().CountBeforeStack();
	int count = 0;
	if (dartFn->NumParam() != 0) {
		if (dartFn->NumOptionalParam() == 0)
			count = dartFn->NumParam();
	}
	// The arguments its callers put on the stack leave out those in registers and can leave out optional ones.
	else if (auto& params = dartFn->GetAnalyzedData()->params;
		params.NumOptionalParam() == 0 && (countBeforeStack != 0 || std::ranges::none_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))) {
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end() && counts->second.onStack) {
			count = countBeforeStack + *counts->second.onStack;
			result.countFromCallers = count;
		}
		else if (countBeforeStack == 0 && !params.implicitParamName) {
			count = stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns);
			result.mayMissFirst = true;
		}
	}
	for (int i = countBeforeStack; i < count; i++)
		result.offsetOfParam[i] = (count + 1 - i) * (int)sizeof(void*);
	return result;
}

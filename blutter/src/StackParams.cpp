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
	int firstOnStack = countBeforeStack;
	int count = 0;
	if (dartFn->NumParam() != 0) {
		if (dartFn->NumOptionalParam() == 0)
			count = dartFn->NumParam();
	}
	// The arguments its callers put on the stack leave out those in registers and can leave out optional ones.
	else if (const auto& params = dartFn->GetAnalyzedData()->params; params.NumOptionalParam() == 0) {
		const auto argumentRegisters = params.ArgumentRegisters();
		const auto counts = context.argumentCountsOfFunction.find(dartFn);
		if (counts != context.argumentCountsOfFunction.end() && counts->second.onStack && (countBeforeStack != 0 || argumentRegisters.empty())) {
			count = countBeforeStack + *counts->second.onStack;
			result.countFromCallers = count;
		}
		else if (!argumentRegisters.empty() || !params.implicitParamName) {
			// When some arguments are in registers, only those that don't fit there are on the stack.
			if (!argumentRegisters.empty()) {
				const auto& passed = dartFn->ArgumentsFromCallers();
				const bool isReceiverUnread = params.implicitParamName && argumentRegisters.front() != A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] };
				firstOnStack = std::max({ (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs), (int)argumentRegisters.size() + isReceiverUnread, passed.MinInCpuRegisters() + passed.MinInFpuRegisters() });
			}
			count = firstOnStack + stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns);
			result.mayMissFirst = true;
		}
		else if (dartFn->Kind() == DartFunction::GETTER) {
			count = std::min(1, stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns));
		}
	}
	for (int i = firstOnStack; i < count; i++)
		result.offsetOfParam[i] = (count + 1 - i) * (int)sizeof(void*);
	return result;
}

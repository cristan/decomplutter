#pragma once
#include "DecompilationContext.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "Ssa.h"
#include "StackParams.h"

struct FunctionAnalysis {
	const FunctionCfg cfg;
	const StackParams stackParameters;
	const SsaAnnotations ssa;
	const FunctionInstructions code;

	FunctionAnalysis(AnalyzedFnData& analyzed, const DecompilationContext& context)
		: cfg(FunctionCfg::Build(analyzed)),
		stackParameters(stackParams(&analyzed.dartFn, context)),
		ssa(BuildSsaAnnotations(cfg, analyzed, stackParameters.offsetOfParam, context.unboxedRecordReturns, context.argumentsOfDispatchCall)),
		code(cfg, analyzed, ssa.reaching) {}
};

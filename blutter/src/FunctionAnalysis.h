#pragma once
#include "DecompilationContext.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "Ssa.h"
#include "StackParams.h"

struct FunctionAnalysis {
	const StackParams stackParameters;
	const FunctionCfg cfg;
	const SsaAnnotations ssa;
	const FunctionInstructions code;

	FunctionAnalysis(AnalyzedFnData& analyzed, const DecompilationContext& context, bool writesAwaitFor = true)
		: stackParameters(stackParams(&analyzed.dartFn, context)),
		cfg(cfgOf(analyzed, context, stackParameters, writesAwaitFor)),
		ssa(ssaOf(cfg, analyzed, context, stackParameters)),
		code(cfg, analyzed, ssa.reaching) {}

private:
	static SsaAnnotations ssaOf(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const DecompilationContext& context, const StackParams& stackParameters) {
		return BuildSsaAnnotations(cfg, analyzed, stackParameters.offsetOfParam, context.unboxedRecordReturns, context.argumentsOfDispatchCall);
	}

	static FunctionCfg cfgOf(AnalyzedFnData& analyzed, const DecompilationContext& context, const StackParams& stackParameters, bool writesAwaitFor) {
		auto cfg = FunctionCfg::Build(analyzed);
		if (!writesAwaitFor || !cfg.HasCatchBlock() || !cfg.HasLoop() || cfg.IsIrreducible())
			return cfg;
		const auto ssa = ssaOf(cfg, analyzed, context, stackParameters);
		if (auto loops = FindAwaitForLoops(FunctionInstructions(cfg, analyzed, ssa.reaching)); !loops.empty())
			cfg.HideCodeImpliedBy(std::move(loops));
		return cfg;
	}
};

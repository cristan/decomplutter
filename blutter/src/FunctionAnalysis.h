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

	FunctionAnalysis(AnalyzedFnData& analyzed, const DecompilationContext& context, bool hidesImpliedCode = true)
		: stackParameters(stackParams(&analyzed.dartFn, context)),
		cfg(cfgOf(analyzed, context, stackParameters, hidesImpliedCode)),
		ssa(ssaOf(cfg, analyzed, context, stackParameters)),
		code(cfg, analyzed, ssa.reaching) {}

private:
	static SsaAnnotations ssaOf(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const DecompilationContext& context, const StackParams& stackParameters) {
		return BuildSsaAnnotations(cfg, analyzed, stackParameters.offsetOfParam, context.unboxedRecordReturns, context.argumentsOfDispatchCall);
	}

	static FunctionCfg cfgOf(AnalyzedFnData& analyzed, const DecompilationContext& context, const StackParams& stackParameters, bool hidesImpliedCode) {
		auto cfg = FunctionCfg::Build(analyzed);
		if (!hidesImpliedCode || cfg.IsIrreducible())
			return cfg;
		if (cfg.HasCatchBlock() && cfg.HasLoop()) {
			const auto ssa = ssaOf(cfg, analyzed, context, stackParameters);
			if (auto loops = FindAwaitForLoops(FunctionInstructions(cfg, analyzed, ssa.reaching)); !loops.empty())
				cfg.HideCodeImpliedBy(std::move(loops));
		}
		if (analyzed.dartFn.AsyncMarker().ends_with('*')) {
			const auto ssa = ssaOf(cfg, analyzed, context, stackParameters);
			if (auto yields = FindYields(FunctionInstructions(cfg, analyzed, ssa.reaching)); !yields.empty())
				cfg.HideCodeImpliedBy(std::move(yields));
		}
		return cfg;
	}
};

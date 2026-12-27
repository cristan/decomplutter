#include "pch.h"
#include "BoxedDoubles.h"
#include "DartApp.h"
#include "FunctionAnalysis.h"
#include "il.h"
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <vector>

// Finds the parameters and results that are doubles in some call.
void findWhereDoublesArePassed(const DartApp& app, const DecompilationContext& context)
{
	// A parameter, by its index, or the result of the function.
	using ParameterOrResult = std::pair<DartFunction*, std::optional<int>>;
	std::map<ParameterOrResult, std::set<ParameterOrResult>> passedOnTo;
	std::vector<ParameterOrResult> pending;
	const auto calledFunction = [](ILInstr* il) -> DartFunction* {
		auto* callee = il != nullptr && il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
		return callee != nullptr && !callee->IsStub() && callee->AsFunction()->GetAnalyzedData() != nullptr ? callee->AsFunction() : nullptr;
	};
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		const auto addValues = [&](const std::set<SsaValue*>& values, const ParameterOrResult& destination) {
			// The class check can rule out a double here, even when the value is a double elsewhere.
			if (std::ranges::any_of(values, [&](const SsaValue* value) { return code.ReadsClassOf(value); }))
				return;
			for (SsaValue* value : values)
				if (code.IsBoxedDouble(value))
					pending.push_back(destination);
				else if (auto* callee = calledFunction(code.DefinitionOf(value)))
					passedOnTo[{ callee, std::nullopt }].insert(destination);
				// A generic function can return what it gets, which isn't a double in every call.
				else if (value->kind == SsaValue::Param && destination.second)
					passedOnTo[{ dartFn, value->paramIndex }].insert(destination);
		};
		addValues(code.ReturnedValues(), { dartFn, std::nullopt });
		for (const auto& il : code.All()) {
			auto* callee = code.IsReachable(il->Start()) ? calledFunction(il.get()) : nullptr;
			if (callee == nullptr)
				continue;
			const auto& params = callee->GetAnalyzedData()->params.params;
			for (int index = 0; index < (int)params.size(); ++index)
				if (SsaValue* argument = params[index].paramReg.IsSet() ? code.ArgumentIn(il.get(), params[index].paramReg) : nullptr)
					addValues(PossibleValuesOf({ argument }), { callee, index });
		}
	}
	std::set<ParameterOrResult> visited;
	while (!pending.empty()) {
		const auto holder = pending.back();
		pending.pop_back();
		if (!visited.insert(holder).second)
			continue;
		const auto& [dartFn, parameterIndex] = holder;
		if (!parameterIndex)
			dartFn->SetMayReturnBoxedDouble();
		else if (const auto number = dartFn->GetAnalyzedData()->params.ArgNumber(*parameterIndex))
			dartFn->GetAnalyzedData()->params.doubleArgs.insert(*number);
		std::ranges::copy(passedOnTo[holder], std::back_inserter(pending));
	}
}

void findStaticFieldsWithDoubles(const DartApp& app, const DecompilationContext& context)
{
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, [](const auto& il) { return il->Kind() == ILInstr::StoreStaticField; }))
			continue;
		const FunctionAnalysis analysis(*analyzed, context);
		for (const auto& il : analyzed->il_insns) {
			if (il->Kind() != ILInstr::StoreStaticField)
				continue;
			const auto* store = static_cast<StoreStaticFieldInstr*>(il.get());
			if (auto* field = app.StaticFieldAt(store->fieldOffset); field != nullptr && analysis.code.IsBoxedDoubleAt(store->Start(), store->valReg))
				field->SetHoldsDouble();
		}
	}
}

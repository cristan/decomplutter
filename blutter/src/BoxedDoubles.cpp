#include "pch.h"
#include "BoxedDoubles.h"
#include "DartApp.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <algorithm>
#include <set>

void BoxedDoubles::AddFunction(DartFunction& dartFn, const FunctionInstructions& code)
{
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
				passedOnTo[{ &dartFn, value->paramIndex }].insert(destination);
	};
	addValues(code.ReturnedValues(), { &dartFn, std::nullopt });
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::StoreStaticField) {
			const auto* store = static_cast<const StoreStaticFieldInstr*>(il);
			if (auto* field = app.StaticFieldAt(store->fieldOffset); field != nullptr && code.IsBoxedDoubleAt(store->Start(), store->valReg))
				field->SetHoldsDouble();
		}
		auto* callee = code.IsReachable(il->Start()) ? calledFunction(il) : nullptr;
		if (callee == nullptr || callee->GetAnalyzedData() == nullptr)
			continue;
		const auto& params = callee->GetAnalyzedData()->params.params;
		for (int index = 0; index < (int)params.size(); ++index)
			if (SsaValue* argument = params[index].paramReg.IsSet() ? code.ArgumentIn(il, params[index].paramReg) : nullptr)
				addValues(PossibleValuesOf({ argument }), { callee, index });
	}
}

void BoxedDoubles::RecordParametersAndResults()
{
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

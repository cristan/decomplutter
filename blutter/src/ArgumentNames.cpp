#include "pch.h"
#include "ArgumentNames.h"
#include "DartFunction.h"
#include <algorithm>
#include <functional>
#include <ranges>

const SourceClass::Method* sourceOfFunctionWithNamedParameters(const DartFunction& calledCode) {
	const auto& callable = calledCode.CallableFunctionsWithItsCode();
	if (callable.size() != 1 || !calledCode.ClassesWithLostMethod().empty())
		return nullptr;
	const auto* method = callable.front()->Class().SourceMethod(callable.front()->Name());
	return method != nullptr && std::ranges::any_of(method->parameters, &SourceClass::MethodParameter::isNamed) ? method : nullptr;
}

namespace {

// When every call passes a named parameter, the compiler makes it positional: after the others, in alphabetical order.
std::vector<SourceClass::MethodParameter> parametersInPassedOrder(const SourceClass::Method& method) {
	auto parameters = method.parameters;
	std::ranges::sort(std::ranges::stable_partition(parameters, std::not_fn(&SourceClass::MethodParameter::isNamed)), {}, &SourceClass::MethodParameter::name);
	return parameters;
}

// The compiler drops parameters that are unused or always the same constant.
std::vector<const SourceClass::MethodParameter*> firstFits(auto&& candidates, auto&& typesOfArguments) {
	std::vector<const SourceClass::MethodParameter*> fits;
	auto types = typesOfArguments.begin();
	for (const auto& parameter : candidates)
		if (types != typesOfArguments.end() && std::ranges::all_of(*types, [&](const DartClass* type) { return parameter.MayHoldValueOf(*type); })) {
			fits.push_back(&parameter);
			++types;
		}
	return fits;
}

}  // namespace

bool mayTake(const SourceClass::Method& method, const std::vector<std::set<const DartClass*>>& typesOfArguments) {
	return firstFits(parametersInPassedOrder(method), typesOfArguments).size() == typesOfArguments.size();
}

std::optional<std::vector<std::string>> namesOfPositionalArguments(const SourceClass::Method& method, const std::vector<std::set<const DartClass*>>& typesOfArguments) {
	const auto parameters = parametersInPassedOrder(method);
	const auto first = firstFits(parameters, typesOfArguments);
	auto last = firstFits(parameters | std::views::reverse, typesOfArguments | std::views::reverse);
	std::ranges::reverse(last);
	if (first.size() != typesOfArguments.size() || first != last)
		return std::nullopt;
	std::vector<std::string> names;
	for (const auto* parameter : first)
		names.push_back(parameter->isNamed ? parameter->name : "");
	return names;
}

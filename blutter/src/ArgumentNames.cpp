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

std::string classOfField(const std::string& field) {
	return field.substr(0, field.find('.'));
}

// The compiler drops parameters that are unused or always the same constant.
std::vector<const SourceClass::MethodParameter*> firstFits(auto&& candidates, auto&& arguments) {
	std::set<std::string> classesSetInSource;
	for (const auto& parameter : candidates)
		for (const auto& field : parameter.reachedFields.value_or(std::set<std::string>{}))
			classesSetInSource.insert(classOfField(field));
	const auto mayHold = [&](const SourceClass::MethodParameter& parameter, const PassedArgument& argument) {
		return std::ranges::all_of(argument.types, [&](const DartClass* type) { return parameter.MayHoldValueOf(*type); })
			&& (!parameter.reachedFields || std::ranges::all_of(argument.reachedFields, [&](const std::string& field) {
				return parameter.reachedFields->contains(field) || !classesSetInSource.contains(classOfField(field));
			}));
	};
	std::vector<const SourceClass::MethodParameter*> fits;
	auto argument = arguments.begin();
	for (const auto& parameter : candidates)
		if (argument != arguments.end() && mayHold(parameter, *argument)) {
			fits.push_back(&parameter);
			++argument;
		}
	return fits;
}

}  // namespace

bool mayTake(const SourceClass::Method& method, const std::vector<PassedArgument>& arguments) {
	return firstFits(parametersInPassedOrder(method), arguments).size() == arguments.size();
}

std::optional<std::vector<std::string>> namesOfPositionalArguments(const SourceClass::Method& method, const std::vector<PassedArgument>& arguments) {
	const auto parameters = parametersInPassedOrder(method);
	const auto first = firstFits(parameters, arguments);
	auto last = firstFits(parameters | std::views::reverse, arguments | std::views::reverse);
	std::ranges::reverse(last);
	if (first.size() != arguments.size() || first != last)
		return std::nullopt;
	std::vector<std::string> names;
	for (const auto* parameter : first)
		names.push_back(parameter->isNamed ? parameter->name : "");
	return names;
}

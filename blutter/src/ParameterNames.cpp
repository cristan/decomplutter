#include "pch.h"
#include "ParameterNames.h"
#include "CallArguments.h"
#include "ClosureLayout.h"
#include "DartApp.h"
#include "DartSignature.h"
#include "FunctionAnalysis.h"
#include "InheritedSignature.h"
#include "SourceClasses.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <vector>

static void setPositionsFromStackSlots(FnParams& params, int paramCount)
{
	for (auto& param : params.params) {
		if (!param.stackSlot)
			continue;
		param.position = paramCount + 1 - *param.stackSlot - (params.implicitParamName ? 1 : 0);
		if (*param.position >= 0 && param.name == "this") {
			param.name.clear();
			param.type = nullptr;
		}
	}
}

void nameParametersFromLast(DartFunction& dartFn, const DecompilationContext& context)
{
	const auto onStack = stackParams(&dartFn, context);
	if (!onStack.mayMissFirst)
		return;
	auto& params = dartFn.GetAnalyzedData()->params;
	for (const int index : onStack.offsetOfParam | std::views::keys) {
		const int fromLast = onStack.offsetOfParam.rbegin()->first - index;
		params.replacementNameOfArg.try_emplace(*params.ArgNumber(index), fromLast == 0 ? "lastArg" : std::format("lastArgMinus{}", fromLast));
	}
}

// A function checks its own parameters before it calls or stores anything, except for storing the ones that closures capture.
// Later checks can be from inlined functions.
static bool isOwnParameterCheck(const FunctionInstructions& code, const TestTypeInstr* test)
{
	const A64::Register typeArgumentsReg{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg };
	const auto* constant = code.ConstantReadAt(test->Start(), typeArgumentsReg);
	const auto* typeArguments = code.ValueReadAt(test->Start(), typeArgumentsReg);
	const auto* load = typeArguments != nullptr ? code.FieldLoadOf(typeArguments) : nullptr;
	const auto* owner = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const bool isOfReceiver = owner != nullptr && owner->kind == SsaValue::Param && owner->paramIndex == 0;
	if (!isOfReceiver && (constant == nullptr || constant->RawTypeId() != dart::kNullCid))
		return false;
	return !code.AnyInstructionBetween(code.All().front()->Start(), test->Start(), [&](ILInstr* il) {
		const auto* object = il->Kind() == ILInstr::StoreField ? code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg) : nullptr;
		ILInstr* definition = object != nullptr ? code.DefinitionOf(object) : nullptr;
		const bool capturesParameter = definition != nullptr && allocatesContext(definition);
		return callsOrStoresField(il) && !capturesParameter;
	});
}

// Returns for each explicit parameter whether it is a double, or nothing when it may also be something else.
static std::vector<std::optional<bool>> areDoubles(const dart::FunctionType& signature)
{
	std::vector<std::optional<bool>> result;
	for (int i = signature.num_implicit_parameters(); i < signature.NumParameters(); ++i) {
		const auto& type = dart::AbstractType::Handle(signature.ParameterTypeAt(i));
		const bool isDouble = type.IsDoubleType() && !type.IsNullable();
		result.push_back(isDouble || !mayHoldDouble(type) ? std::optional(isDouble) : std::nullopt);
	}
	return result;
}

static std::vector<std::optional<bool>> areDoubles(const InheritedSignature& inherited)
{
	static const std::set<std::string> otherTypesOfDoubles{ "double?", "num", "num?", "Object", "Object?", "dynamic" };
	std::vector<std::optional<bool>> result;
	for (const auto& type : inherited.parameters | std::views::transform(&InheritedSignature::Parameter::type))
		result.push_back(type && !otherTypesOfDoubles.contains(type->text) ? std::optional(type->text == "double") : std::nullopt);
	return result;
}

// Doubles come in other registers than the other parameters, each kind in the order of the declaration.
// Returns whether it numbered the parameters.
static bool numberByRegister(FnParams& params, const std::vector<std::optional<bool>>& parametersAreDoubles)
{
	const auto& cpuRegisters = dart::DartCallingConvention::kCpuRegistersForArgs;
	std::vector<int> numbersOfDoubles, numbersOfOthers;
	if (params.implicitParamName)
		numbersOfOthers.push_back(-1);
	for (int number = 0; number < (int)parametersAreDoubles.size(); ++number) {
		if (!parametersAreDoubles[number])
			return false;
		(*parametersAreDoubles[number] ? numbersOfDoubles : numbersOfOthers).push_back(number);
	}
	std::vector<int> positions;
	for (const auto& param : params.ParamsBeforeOptionalOnes()) {
		const bool isDouble = param.paramReg.IsDecimal();
		const auto& numbers = isDouble ? numbersOfDoubles : numbersOfOthers;
		const auto index = isDouble ? param.paramReg - A64::Register::V0
			: std::ranges::find_if(cpuRegisters, [&](dart::Register reg) { return A64::Register{ reg } == param.paramReg; }) - std::begin(cpuRegisters);
		if (index >= std::ssize(numbers))
			return false;
		positions.push_back(numbers[index]);
	}
	for (size_t i = 0; i < positions.size(); ++i)
		params[(int)i].position = positions[i];
	params.NumberNamedParams();
	return true;
}

static void numberParametersOfFunctionsWithDoubles(const DartApp& app, bool isObfuscated)
{
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto& params = dartFn->GetAnalyzedData()->params;
		if (std::ranges::none_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsDecimal(); }))
			continue;
		if (const auto& signature = signatureOf(*dartFn); !signature.IsNull())
			params.isOrderOfDoublesKnown = numberByRegister(params, areDoubles(signature));
		else if (const auto inherited = overriddenSignature(*dartFn, app, isObfuscated))
			params.isOrderOfDoublesKnown = numberByRegister(params, areDoubles(*inherited));
		else if (const auto fixedParams = params.ParamsBeforeOptionalOnes(); std::ranges::all_of(fixedParams, [](const FnParamInfo& param) { return param.paramReg.IsSet(); })) {
			std::vector<std::optional<bool>> parametersAreDoubles;
			for (const auto& param : fixedParams | std::views::drop(params.implicitParamName ? 1 : 0))
				parametersAreDoubles.push_back(param.paramReg.IsDecimal());
			numberByRegister(params, parametersAreDoubles);
			params.isOrderOfDoublesKnown = std::ranges::adjacent_find(parametersAreDoubles, std::not_equal_to{}) == parametersAreDoubles.end();
		}
		else {
			params.isOrderOfDoublesKnown = false;
		}
	}
}

static void nameCheckedParameters(const DartApp& app, const DecompilationContext& context)
{
	const auto namesValue = [](const auto& il) { return il->Kind() == ILInstr::TestType && Util::IsDartIdentifier(static_cast<const TestTypeInstr*>(il.get())->valueName); };
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, namesValue))
			continue;
		auto& params = analyzed->params;
		const FunctionAnalysis analysis(*analyzed, context);
		const auto& code = analysis.code;
		for (const auto& il : analyzed->il_insns | std::views::filter(namesValue)) {
			const SsaValue* value = code.ValueReadAt(il->Start(), TestTypeInstr::instanceReg);
			const auto number = value != nullptr && value->kind == SsaValue::Param ? params.ArgNumber(value->paramIndex) : std::nullopt;
			const auto& name = static_cast<const TestTypeInstr*>(il.get())->valueName;
			if (number && isOwnParameterCheck(code, static_cast<const TestTypeInstr*>(il.get())) && !params.KnownNames().contains(name))
				params.replacementNameOfArg.try_emplace(*number, name);
		}
	}
}

static void findClassesInSignatures(const DartApp& app)
{
	const auto classOfType = [&](const dart::AbstractType& type) { return type.IsType() ? app.GetClass(type.type_class_id()) : nullptr; };
	const auto classOfReturnType = [&](const DartFunction& dartFn) -> const DartClass* {
		if (const auto* method = dartFn.Class().SourceMethod(dartFn.Name()); method != nullptr && method->returnedClass != nullptr)
			return method->returnedClass;
		const auto& signature = signatureOf(dartFn);
		// A function that only uses its parameters can share its code with a function for other types that the app lost.
		if (signature.IsNull() || (signature.NumParameters() != 0 && !dartFn.MakesDirectCallOrCreatesObject()))
			return nullptr;
		return classOfType(dart::AbstractType::Handle(signature.result_type()));
	};
	for (auto* dartFn : app.AllFunctions()) {
		dartFn->SetClassOfReturnType(classOfReturnType(*dartFn));
		for (auto* sharingFn : dartFn->CallableFunctionsWithItsCode())
			sharingFn->SetClassOfReturnType(classOfReturnType(*sharingFn));
		const auto& signature = signatureOf(*dartFn);
		if (dartFn->GetAnalyzedData() == nullptr || signature.IsNull())
			continue;
		const int implicitCount = (int)signature.num_implicit_parameters();
		for (int i = implicitCount; i < signature.num_fixed_parameters() + signature.NumOptionalPositionalParameters(); ++i)
			if (const auto* cls = classOfType(dart::AbstractType::Handle(signature.ParameterTypeAt(i))))
				dartFn->GetAnalyzedData()->params.classOfArg.emplace(i - implicitCount, cls);
	}
}

static void nameInheritedParameters(const DartApp& app, bool isObfuscated)
{
	for (auto* dartFn : app.AllFunctions()) {
		const auto inherited = dartFn->GetAnalyzedData() != nullptr ? overriddenSignature(*dartFn, app, isObfuscated) : std::nullopt;
		if (!inherited)
			continue;
		auto& params = dartFn->GetAnalyzedData()->params;
		if (std::ranges::any_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsDecimal() && !param.position; }))
			continue;
		for (int number = 0; number < (int)inherited->parameters.size(); ++number) {
			const auto& [name, type] = inherited->parameters[number];
			if (!params.KnownNames().contains(name))
				params.replacementNameOfArg.try_emplace(number, name);
			if (type && type->namedClasses.size() == 1)
				params.classOfArg.emplace(number, *type->namedClasses.begin());
			if (type && isDoubleInSource(type->text))
				params.doubleArgs.insert(number);
		}
	}
}

static bool mayHaveTypeArgumentsOfOuterFunction(const DartFunction& dartFn)
{
	if (!dartFn.IsClosure())
		return false;
	const auto& signature = signatureOf(dartFn);
	return signature.IsNull() || signature.NumParentTypeArguments() != 0;
}

static std::optional<OwnTypeArguments> typeArgumentsOfOuterFunction(const DartFunction& dartFn, const DecompilationContext& context)
{
	const auto* outer = dartFn.ParentFunction();
	if (!mayHaveTypeArgumentsOfOuterFunction(dartFn) || signatureOf(dartFn).IsNull() || signatureOf(dartFn).IsGeneric() || outer == nullptr || mayHaveTypeArgumentsOfOuterFunction(*outer))
		return std::nullopt;
	return OwnTypeArguments{ A64::Register{}, 0, typeParameterNames(*outer, context.argumentCountsOfFunction.at(outer), context.isObfuscated), OuterTypeArgumentsOffset(dart::Function::Handle(dartFn.Ptr())) };
}

void addParametersFromCallers(DartFunction& dartFn, const DecompilationContext& context)
{
	auto* data = dartFn.GetAnalyzedData();
	const auto offsetOfParam = stackParams(&dartFn, context).offsetOfParam;
	data->params.stackParamCount = (int)offsetOfParam.size();
	if (!offsetOfParam.empty()) {
		data->params.firstStackParamIndex = offsetOfParam.begin()->first;
		setPositionsFromStackSlots(data->params, offsetOfParam.rbegin()->first + 1);
	}
	if (data->typeArgumentReg.IsSet() && !mayHaveTypeArgumentsOfOuterFunction(dartFn))
		if (const auto counts = context.argumentCountsOfFunction.find(&dartFn); counts != context.argumentCountsOfFunction.end())
			data->params.typeArguments = OwnTypeArguments{ data->typeArgumentReg, data->typeArgumentLocalOffset, typeParameterNames(dartFn, counts->second, context.isObfuscated) };
	if (auto typeArguments = typeArgumentsOfOuterFunction(dartFn, context))
		data->params.typeArguments = std::move(typeArguments);
	if (dartFn.ArgumentsFromCallers().typeArgumentCount && !data->params.typeArguments)
		data->params.typeArguments = OwnTypeArguments{ data->params[0].paramReg, 0, typeParameterNames(dartFn, context.argumentCountsOfFunction.at(&dartFn), context.isObfuscated) };
}

// Changes nothing when the calls contradict each other:
// the compiler merges functions with equal code, so they can be meant for different ones.
static void addPassedNames(FnParams& params, const std::vector<dart::ArrayPtr>& argumentsDescriptors)
{
	std::set<int> positionalCounts;
	std::map<int, std::set<std::string>> namesOfParam;
	std::set<std::string> unreadNames;
	for (const auto descriptor : argumentsDescriptors) {
		if (descriptor == dart::Array::null())
			return;
		const dart::ArgumentsDescriptor arguments(dart::Array::Handle(descriptor));
		std::vector<std::string> names;
		for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
			names.push_back(dart::String::Handle(arguments.NameAt(i)).ToCString());
		positionalCounts.insert((int)arguments.PositionalCount());
		size_t next = 0;
		for (int i = params.numFixedParam; params.isNamedParam && i < params.NumParam(); ++i) {
			if (!params[i].isRequired && (next == names.size() || names[next] != params[i].name))
				continue;
			namesOfParam[i].insert(names.at(next++));
		}
		unreadNames.insert(names.begin() + next, names.end());
	}
	if (positionalCounts.size() != 1 || std::ranges::any_of(namesOfParam | std::views::values, [](const auto& names) { return names.size() != 1; }))
		return;
	if (!params.isNamedParam && unreadNames.empty())
		return;
	for (const auto& [index, names] : namesOfParam)
		params[index].name = *names.begin();
	for (const auto& name : unreadNames)
		params.add(FnParamInfo{ name });
	params.isNamedParam = true;
	params.mayHaveOtherNamedParams = !unreadNames.empty();
	params.numSubtractedFixedParam = *positionalCounts.begin();
	params.NumberNamedParams();
}

static void nameParametersFromCallers(const DartApp& app, const DecompilationContext& context)
{
	for (auto* dartFn : app.AllFunctions())
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end() && dartFn->GetAnalyzedData() != nullptr
			&& signatureOf(*dartFn).IsNull())
			addPassedNames(dartFn->GetAnalyzedData()->params, counts->second.argumentsDescriptors);
}

// Methods with the same name and offset override each other or the same method, so they have equal type parameters.
static void findMethodsWithSameTypeParameters(const DartApp& app)
{
	std::map<std::pair<int64_t, std::string>, const DartFunction*> typedMethodOfSelector;
	std::vector<std::pair<DartFunction*, std::pair<int64_t, std::string>>> untypedMethods;
	for (auto* dartFn : app.AllFunctions())
		if (const auto offset = app.DispatchTable().SelectorOffset(*dartFn)) {
			const auto& signature = signatureOf(*dartFn);
			const std::pair selector{ *offset, dartFn->Name() };
			if (signature.IsNull())
				untypedMethods.emplace_back(dartFn, selector);
			else if (signature.IsGeneric() && dart::TypeArguments::Handle(signature.type_parameters().untag()->bounds()).IsInstantiated(dart::kCurrentClass))
				typedMethodOfSelector.emplace(selector, dartFn);
		}
	for (const auto& [dartFn, selector] : untypedMethods)
		if (const auto typed = typedMethodOfSelector.find(selector); typed != typedMethodOfSelector.end())
			dartFn->SetMethodWithSameTypeParameters(*typed->second);
}

void numberAndNameParameters(const DartApp& app, const DecompilationContext& context)
{
	findMethodsWithSameTypeParameters(app);
	nameParametersFromCallers(app, context);
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			addParametersFromCallers(*dartFn, context);
	numberParametersOfFunctionsWithDoubles(app, context.isObfuscated);
	nameCheckedParameters(app, context);
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			nameParametersFromLast(*dartFn, context);
	findClassesInSignatures(app);
	nameInheritedParameters(app, context.isObfuscated);
}

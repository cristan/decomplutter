#include "pch.h"
#include "DartSignature.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "CodeAnalyzer.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "DartLiterals.h"
#include "TypeArguments.h"
#include "il.h"
#include "Util.h"
#include "DartTypes.h"
#include "DartApp.h"
#include <map>
#include <set>
#include <optional>

namespace {

// What produced a value a function returns, as far as it shows the value's type.
struct ReturnedValue {
	enum Kind { Constant, CallResult, Int, UnboxedDouble, Bool, Unknown } kind;
	VarValue* constant = nullptr;
	DartFnBase* callee = nullptr;
};

// In value ?? fallback, only the non-null edge carries value to the join.
bool excludesNullOnEdge(const FunctionInstructions& code, const SsaValue* value, int from, int to) {
	const auto& successors = code.Cfg().Blocks()[from].succs;
	if (successors.size() != 2 || successors[0] == successors[1])
		return false;
	const auto branch = code.EqualityBranchAtEndOf(from);
	if (!branch || branch->compare->lhs.kind != CompareInstr::Operand::Reg || !branch->compare->rhs.IsNull())
		return false;
	const int ifNull = code.BlockOf(branch->targetWhereEqual);
	if (!((ifNull == successors[0] && to == successors[1]) || (ifNull == successors[1] && to == successors[0])))
		return false;
	const auto tested = code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg);
	return tested != nullptr && finalReplacement(tested) == value;
}

bool nonNullOnPathToJoin(const FunctionInstructions& code, const SsaValue* value, int from, int join) {
	if (excludesNullOnEdge(code, value, from, join))
		return true;
	// A move into the return register can occupy its own block.
	const auto& cfg = code.Cfg();
	const auto preds = cfg.ReachablePreds(from);
	return preds.size() == 1 && !cfg.IsCatchBlock(from) && from != value->block && excludesNullOnEdge(code, value, preds.front(), from);
}

// The same definition can also reach the return without the null guard.
using ReturnPaths = std::set<std::pair<SsaValue*, bool>>;

void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, ReturnPaths& seen,
	std::vector<ReturnedValue>& out);

void collectReturnedValues(const FunctionInstructions& code, SsaValue* value, ReturnPaths& seen, std::vector<ReturnedValue>& out, bool excludesNull = false) {
	value = finalReplacement(value);
	if (!seen.emplace(value, excludesNull).second)
		return;
	if (value->kind == SsaValue::Phi) {
		// SSA appends inputs from throwing calls after the ordinary predecessors.
		const auto preds = code.Cfg().ReachablePreds(value->block);
		for (size_t i = 0; i < value->operands.size(); ++i) {
			auto* input = finalReplacement(value->operands[i]);
			const bool guarded = i < preds.size() && nonNullOnPathToJoin(code, input, preds[i], value->block);
			collectReturnedValues(code, input, seen, out, excludesNull || guarded);
		}
		return;
	}
	ILInstr* il = code.DefinitionOf(value);
	if (il == nullptr) {
		out.push_back({ ReturnedValue::Unknown });
		return;
	}
	if (il->Kind() != ILInstr::Call && A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal()) {
		out.push_back({ ReturnedValue::UnboxedDouble });
		return;
	}
	switch (il->Kind()) {
	case ILInstr::LoadValue: {
		auto* constant = static_cast<LoadValueInstr*>(il)->GetValue().Value();
		if (!excludesNull || constant == nullptr || constant->RawTypeId() != dart::kNullCid)
			out.push_back({ ReturnedValue::Constant, constant });
		return;
	}
	case ILInstr::Call:
		out.push_back({ ReturnedValue::CallResult, nullptr, static_cast<CallInstr*>(il)->GetFunction() });
		return;
	case ILInstr::BoxInt64:
	case ILInstr::DoubleToInt:
		out.push_back({ ReturnedValue::Int });
		return;
	case ILInstr::InstanceOf:
		out.push_back({ ReturnedValue::Bool });
		return;
	case ILInstr::Select: {
		auto* select = static_cast<SelectInstr*>(il);
		if (select->form != SelectInstr::Form::Csel) {
			out.push_back({ ReturnedValue::Unknown });
			return;
		}
		for (const auto& operand : { select->trueVal, select->falseVal })
			collectSelectedValues(code, select, operand, seen, out);
		return;
	}
	case ILInstr::BinaryOp:
		out.push_back({ MayMakeSmi(il) || CalculatedInt(code, il) != nullptr ? ReturnedValue::Int : ReturnedValue::Unknown });
		return;
	default:
		out.push_back({ ReturnedValue::Unknown });
	}
}

// A select often chooses between constants loaded into scratch registers right before it,
// such as `r16 = true; r17 = false; r1 = (eq) ? r16 : r17`, which SSA doesn't track.
void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, ReturnPaths& seen,
	std::vector<ReturnedValue>& out) {
	if (operand.kind != CompareInstr::Operand::Reg) {
		out.push_back({ ReturnedValue::Unknown });
		return;
	}
	if (SsaValue* value = code.ValueReadAt(select->Start(), operand.reg)) {
		collectReturnedValues(code, value, seen, out);
		return;
	}
	const auto& il_insns = code.All();
	auto it = std::find_if(il_insns.begin(), il_insns.end(), [&](const auto& il) { return il == select; });
	while (it != il_insns.begin() && (*std::prev(it))->Kind() == ILInstr::LoadValue) {
		--it;
		const auto load = (*it)->GetRegisterLoad();
		if (load.reg == operand.reg) {
			out.push_back({ ReturnedValue::Constant, load.value });
			return;
		}
	}
	out.push_back({ ReturnedValue::Unknown });
}

// Returns what can produce value, following phis, and selects between two registers, to every value that flows into it.
std::vector<ReturnedValue> returnedValues(const FunctionInstructions& code, SsaValue* value) {
	ReturnPaths seen;
	std::vector<ReturnedValue> out;
	collectReturnedValues(code, value, seen, out);
	return out;
}

// Returns the Dart type of what produced a returned value, such as `String` for a string literal,
// or nothing when that doesn't show a type.
std::optional<DartCode> returnedValueType(const ReturnedValue& returned, DartTypeDb& typeDb)
{
	switch (returned.kind) {
	case ReturnedValue::Constant:
		if (returned.constant == nullptr)
			return std::nullopt;
		switch (returned.constant->RawTypeId()) {
		case dart::kNullCid: return DartCode{ "Null" };
		case dart::kBoolCid: return DartCode{ "bool" };
		case dart::kIntegerCid: return DartCode{ "int" };
		case dart::kDoubleCid: return DartCode{ "double" };
		case dart::kStringCid: return DartCode{ "String" };
		}
		return std::nullopt;
	case ReturnedValue::Int:
		return DartCode{ "int" };
	case ReturnedValue::UnboxedDouble:
		return DartCode{ "double" };
	case ReturnedValue::Bool:
		return DartCode{ "bool" };
	case ReturnedValue::CallResult: {
		if (returned.callee == nullptr || returned.callee->IsStub())
			return std::nullopt;
		const auto& sig = signatureOf(*returned.callee->AsFunction());
		if (sig.IsNull())
			return std::nullopt;
		// A type parameter in the callee's return type stands for a type argument of the object it is called on or of the call,
		// which the caller's code can't name.
		const auto type = dartTypeOrDynamic(sig.result_type(), typeDb, DartTypeScope{});
		return type.text == "dynamic" || hasPrivateName(type) ? std::nullopt : std::optional<DartCode>(type);
	}
	case ReturnedValue::Unknown:
		break;
	}
	return std::nullopt;
}

std::optional<std::string> dartOperator(const std::string& name)
{
	static const std::set<std::string> operators{ "==", "[]", "[]=", "+", "-", "*", "/", "%", "~/",
		"<", ">", "<=", ">=", "<<", ">>", ">>>", "&", "|", "^", "~" };
	if (name == "unary-")
		return "-";
	if (operators.contains(name))
		return name;
	return std::nullopt;
}

// Returns whether a function is an extension type's constructor,
// which the compiler names like `JStaticMethodId|constructor#_`, or `_AxisSize|constructor#` without a name of its own.
bool isExtensionTypeConstructor(const dart::Function& func)
{
	return IsExtensionTypeMember(func) && std::string(dart::String::Handle(func.name()).ToCString()).find("|constructor#") != std::string::npos;
}

// Returns whether the first line that dartSignature writes for a function can declare type parameters:
// that of a closure, or of a regular function or its tear-off,
// other than an extension type's constructor, an operator or a constructor's tear-off, which is written as a factory.
// The compiler gives a member of a generic extension or extension type the extension's type parameters as its own,
// so the jni package's operator `[]` of the extension type `JArray<E>` has an `E` that its Dart can't declare.
bool canDeclareTypeParameters(const DartFunction& dartFn)
{
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	if (func.kind() == dart::UntaggedFunction::kClosureFunction)
		return true;
	if (func.kind() == dart::UntaggedFunction::kImplicitClosureFunction)
		return !isNamedAfterItsClass(dartFn);
	if (func.kind() != dart::UntaggedFunction::kRegularFunction || isExtensionTypeConstructor(func))
		return false;
	const auto member = func.is_extension_member() || IsExtensionTypeMember(func) ? extensionMember(dartFn.Name()) : std::nullopt;
	return !dartOperator(member ? member->name : dartFn.Name());
}

std::vector<std::string> placeholderTypeParameterNames(int count)
{
	std::vector<std::string> names;
	for (int i = 0; i < count; ++i)
		names.push_back(std::format("TypeArg{}", i));
	return names;
}

DartCode namelessTypeParameters(const SignatureClues& clues)
{
	if (clues.typeArgumentCountFromCallers == 0)
		return {};
	DartCode parameters;
	const auto names = placeholderTypeParameterNames(clues.typeArgumentCountFromCallers);
	const auto* defaults = clues.defaultTypeArguments != nullptr ? &clues.defaultTypeArguments->typeArgs : nullptr;
	for (size_t i = 0; i < names.size(); ++i) {
		parameters.text += (i == 0 ? "<" : ", ") + names[i];
		if (defaults == nullptr || i >= defaults->Length())
			continue;
		const auto bound = defaults->At(i).ToDartSyntax({});
		if (!bound)
			parameters.text += " /* extends " + defaults->At(i).ToString() + " */";
		else if (*bound != "dynamic" && *bound != "Object?") {
			parameters.text += " extends " + *bound;
			parameters.namedClasses.merge(defaults->At(i).NamedClasses());
		}
	}
	parameters.text += ">";
	return parameters;
}

std::string nameOfArg(DartFunction& dartFn, int number)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	return analyzed != nullptr ? analyzed->params.NameOfArg(number) : FnParams{}.NameOfArg(number);
}

struct ParameterList {
	std::vector<Parameter> parameters;
	// Such as ` /* order unknown */`.
	std::string comment;
};

// Returns the code between the parentheses, such as `int arg0, {String? name}`.
DartCode codeOf(const ParameterList& list)
{
	DartCode code;
	std::string closingBracket;
	for (const auto& [type, name, defaultValueSuffix, isRequired, isNamed] : list.parameters) {
		code.text += code.text.empty() ? "" : ", ";
		if (closingBracket.empty() && (isNamed || !isRequired)) {
			code.text += isNamed ? "{" : "[";
			closingBracket = isNamed ? "}" : "]";
		}
		code.text += std::format("{}{}{}{}{}", isNamed && isRequired ? "required " : "", type.text, type.text.empty() ? "" : " ", name, defaultValueSuffix.text);
		code.AddReferencesOf(type);
		code.AddReferencesOf(defaultValueSuffix);
	}
	code.text += closingBracket + list.comment;
	return code;
}

std::vector<Parameter> positionalParameters(int count, int requiredCount, DartFunction& dartFn, const std::map<int, std::string>& fieldParameters)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	std::vector<Parameter> parameters;
	for (int i = 0; i < count; ++i) {
		const bool isRequired = i < requiredCount;
		// Dart requires a default value for an optional `double`.
		const bool isDouble = isRequired && analyzed != nullptr && analyzed->params.IsUnboxedDouble(i);
		if (fieldParameters.contains(i))
			parameters.push_back({ .name = fieldParameters.at(i), .isRequired = isRequired });
		else
			parameters.push_back({ .type = { isDouble ? "double" : "dynamic" }, .name = nameOfArg(dartFn, i), .isRequired = isRequired });
	}
	return parameters;
}

std::vector<Parameter> inheritedParameters(const InheritedSignature& inherited, DartFunction& dartFn)
{
	std::vector<Parameter> parameters;
	for (const auto& parameter : inherited.parameters)
		parameters.push_back({ .type = parameter.type.value_or(DartCode{}), .name = nameOfArg(dartFn, (int)parameters.size()) });
	return parameters;
}

std::string commentOnParameters(DartFunction& dartFn, bool mayHaveMoreParameters)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	const bool isOrderKnown = analyzed == nullptr || analyzed->params.isOrderOfDoublesKnown;
	if (isOrderKnown)
		return mayHaveMoreParameters ? " /* other parameters unknown */" : "";
	return mayHaveMoreParameters ? " /* order and other parameters unknown */" : " /* order unknown */";
}

// Returns the parameters of a function whose type the app lost.
ParameterList parametersWithoutType(DartFunction& dartFn, int implicitCount, const ParametersInRegisters& inRegisters, const SignatureClues& clues)
{
	if (clues.parameterCountFromCallers) {
		const int count = *clues.parameterCountFromCallers - implicitCount;
		return { positionalParameters(count, count, dartFn, clues.fieldParameters), commentOnParameters(dartFn, false) };
	}
	int paramCount = inRegisters.count;
	if (!clues.namedArgNumbers.empty())
		paramCount = std::max(paramCount, *clues.namedArgNumbers.rbegin() + 1);
	if (paramCount == 0)
		return { {}, inRegisters.mayHaveMore ? "/* unknown parameters */" : "" };
	const int fieldCount = clues.fieldParameters.empty() ? 0 : clues.fieldParameters.rbegin()->first + 1;
	// The constructors of a subclass don't pass the arguments that a required parameter needs.
	const int requiredCount = clues.isOfSuperclass ? 0 : inRegisters.mayHaveMore ? fieldCount : paramCount;
	return { positionalParameters(paramCount, requiredCount, dartFn, clues.fieldParameters), commentOnParameters(dartFn, inRegisters.mayHaveMore) };
}

std::optional<ParameterList> parametersWithOptionalOnes(DartFunction& dartFn, const SignatureClues& clues)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	if (analyzed == nullptr)
		return std::nullopt;
	const auto& params = analyzed->params;
	const auto declaredFixedCount = DeclaredFixedParameterCount(dartFn);
	if (!declaredFixedCount && params.ParamsBeforeOptionalOnes().size() == params.params.size())
		return std::nullopt;
	auto fixedArgNumbers = clues.namedArgNumbers;
	std::vector<Parameter> optional;
	for (int i = params.numFixedParam; i < params.NumParam(); ++i) {
		const auto& param = params.params[i];
		if (param.name.empty())
			fixedArgNumbers.erase(*params.ArgNumber(i));
		optional.push_back({ .type = { "dynamic" }, .name = param.name.empty() ? params.ArgName(i) : param.name, .defaultValueSuffix = clues.defaultValueSuffixes[i],
			.isRequired = param.isRequired, .isNamed = params.isNamedParam });
	}
	const int knownFixedCount = std::max(params.numFixedParam - (params.implicitParamName ? 1 : 0), fixedArgNumbers.empty() ? 0 : *fixedArgNumbers.rbegin() + 1);
	const int fixedCount = declaredFixedCount.value_or(knownFixedCount);
	auto parameters = positionalParameters(fixedCount, fixedCount, dartFn, clues.fieldParameters);
	std::ranges::move(optional, std::back_inserter(parameters));
	return ParameterList{ parameters, commentOnParameters(dartFn, !declaredFixedCount || params.mayHaveOtherNamedParams) };
}

}  // namespace

// Returns the type of the values a function returns, nullable when one of them is null,
// or for an async function or a generator, the type that its call of InitAsync, InitAsyncStar or InitSyncStar sets up.
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<MachineInstr>& machineInstrs, DartTypeDb& typeDb)
{
	std::set<uint64_t> callAddrs;
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::InitAsync) {
			const auto& type = static_cast<InitAsyncInstr*>(il)->ReturnType();
			const auto text = type.ToDartSyntax(DartTypeScope{});
			return text ? std::optional(DartCode{ *text, type.NamedClasses() }) : std::nullopt;
		}
		if (IsInitAsyncCall(il)) {
			const auto returned = ReturnTypeSetUpByInitAsyncCall(code, contexts, static_cast<CallInstr*>(il));
			return returned ? std::optional(returned->type) : std::nullopt;
		}
		if (il->Kind() == ILInstr::Call)
			callAddrs.insert(il->Start());
	}
	// A call made by a jump returns the callee's result straight to this function's caller.
	for (const auto& instr : machineInstrs)
		if (instr.id == ARM64_INS_B && callAddrs.contains(instr.addr))
			return std::nullopt;

	std::map<std::string, std::set<const DartClass*>> classesOfType;
	bool returnsNull = false;
	for (const auto& il : code.All()) {
		if (il->Kind() != ILInstr::Return)
			continue;
		const auto returnValue = code.Reaching().returnOf.find(il->Start());
		if (returnValue == code.Reaching().returnOf.end())
			return std::nullopt;
		for (const auto& returned : returnedValues(code, returnValue->second)) {
			auto type = returnedValueType(returned, typeDb);
			if (!type)
				return std::nullopt;
			if (type->text == "Null")
				returnsNull = true;
			else
				classesOfType[type->text].merge(type->namedClasses);
		}
	}
	if (classesOfType.size() != 1)
		return std::nullopt;
	const auto& [type, classes] = *classesOfType.begin();
	return DartCode{ returnsNull && !type.ends_with('?') && type != "void" ? type + "?" : type, classes };
}

// Returns whether a function is named after its class, like obfuscated Aves's `tT` or `tgc.prk`, which only a constructor is.
bool isNamedAfterItsClass(const DartFunction& dartFn)
{
	const auto& name = dartFn.Name();
	const auto& className = dartFn.Class().Name();
	return name == className || name.starts_with(className + ".");
}

// The compiler puts a mixin's methods in a class such as `_State&Object&TickerProviderStateMixin`.
std::string nameWithClass(const DartFunction& fn)
{
	const auto& cls = fn.Class();
	const auto& declaring = cls.Mixin() != nullptr ? *cls.Mixin() : cls;
	return cls.IsTopClass() || isNamedAfterItsClass(fn) ? fn.Name() : declaring.Name() + "." + fn.Name();
}

std::vector<DartCode> defaultValueSuffixesOf(const FnParams& params, const std::function<bool(const DartClass&)>& isNameable,
	const ConstantWriter& writeConstant)
{
	std::vector<DartCode> suffixes;
	for (const auto& param : params.params) {
		auto& suffix = suffixes.emplace_back();
		if (!param.val)
			continue;
		if (const auto render = RenderConstant(param.val.get()); render.grounded) {
			suffix.text = " = " + render.text;
			continue;
		}
		Consumed consumed;
		const auto writeOwnName = [](const DartClass& cls, Consumed& named) { named.namedClasses.insert(&cls); return cls.Name(); };
		const auto object = writeConstant(*param.val, writeOwnName, consumed);
		if (object && std::ranges::all_of(consumed.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); }))
			suffix = DartCode{ " = " + object->text.WithClosures({}), consumed.namedClasses };
		else
			suffix.text = std::format(" /* = {} */", param.val->ToString());
	}
	return suffixes;
}

bool isAnonymous(const DartFunction& closure)
{
	return closure.Name() == "<anonymous closure>";
}

std::string closureName(const DartFunction& closure, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure)
{
	if (const auto name = numberedNameOfClosure.find(&closure); name != numberedNameOfClosure.end())
		return name->second;
	return isAnonymous(closure) ? std::format("closure_{:#x}", closure.Address()) : closure.Name();
}

ParametersInRegisters explicitParameters(DartFunction& dartFn)
{
	const auto registers = ExplicitParameterRegisters(dartFn);
	if (!registers)
		return {};
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isStatic = !func.IsNull() && func.IsRegularFunction() && func.is_static();
	return { (int)registers->size(), !dartFn.ArgumentsFromCallers().areAllKnown && !(isStatic && PossibleFurtherArgumentRegisters(dartFn).empty()) };
}

std::vector<std::string> explicitParameterNames(const dart::FunctionType& sig, DartFunction& dartFn)
{
	std::vector<std::string> names;
	for (intptr_t i = sig.num_implicit_parameters(); i < sig.NumParameters(); i++) {
		const bool isNamed = i >= sig.num_fixed_parameters() && !sig.HasOptionalPositionalParameters();
		names.push_back(isNamed ? dart::String::Handle(sig.ParameterNameAt(i)).ToCString() : nameOfArg(dartFn, (int)names.size()));
	}
	return names;
}

std::vector<std::string> typeParameterNames(const DartFunction& dartFn, const ArgumentCounts& argumentCountsFromCallers, bool isObfuscated)
{
	if (!dartFn.HasFunctionObject())
		return placeholderTypeParameterNames(argumentCountsFromCallers.typeArguments);
	if (!canDeclareTypeParameters(dartFn))
		return {};
	const auto& sig = signatureWithTypeParametersOf(dartFn);
	const bool isCommented = !isNonImplicitClosure(dartFn) && isCommentedInDartFolder(dartFn.Class(), isObfuscated);
	if (sig.IsNull())
		return isCommented ? std::vector<std::string>{} : placeholderTypeParameterNames(argumentCountsFromCallers.typeArguments);
	std::vector<std::string> names;
	const auto& typeParams = dart::TypeParameters::Handle(sig.type_parameters());
	for (intptr_t i = 0; i < sig.NumTypeParameters(); ++i)
		names.push_back(isCommented ? std::format("Y{}", i) : TypeParameterName(typeParams, i));
	return names;
}

namespace {

DartCode namelessFunctionDeclaration(DartFunction& dartFn, const SignatureClues& clues)
{
	const auto returnType = clues.inferredType.value_or(DartCode{ "dynamic" });
	const int implicitCount = dartFn.ArgumentsFromCallers().typeArgumentCount ? 1 : 0;
	const auto params = codeOf(parametersWithOptionalOnes(dartFn, clues).value_or(parametersWithoutType(dartFn, implicitCount, explicitParameters(dartFn), clues)));
	const auto typeParameters = namelessTypeParameters(clues);
	return dartCodeOf(std::format("{} {}{}({})", returnType.text, dartFn.NameFromAddress(), typeParameters.text, params.text), { returnType, typeParameters, params });
}

DartTypeScope typeScopeOf(const DartFunction& dartFn)
{
	auto zone = dart::Thread::Current()->zone();
	// A closure is written with its parent function, and one without a known parent inside every function creating it,
	// which can be of any class.
	const DartFunction* outermost = &dartFn;
	while (outermost->ParentFunction() != nullptr)
		outermost = outermost->ParentFunction();
	const bool isWrittenInCreators = dart::Function::Handle(zone, outermost->Ptr()).kind() == dart::UntaggedFunction::kClosureFunction;
	DartTypeScope scope{ isWrittenInCreators ? nullptr : &dartFn.Class() };
	// The type parameters that the function and the functions it is written in declare,
	// and those of a constructor's tear-off, which are its class's.
	for (const DartFunction* fn = &dartFn; fn != nullptr; fn = fn->ParentFunction()) {
		const bool isConstructorTearOff = dart::Function::Handle(zone, fn->Ptr()).kind() == dart::UntaggedFunction::kImplicitClosureFunction
			&& isNamedAfterItsClass(*fn);
		if (!canDeclareTypeParameters(*fn) && !isConstructorTearOff)
			continue;
		const auto& fnSig = signatureWithTypeParametersOf(*fn);
		if (fnSig.IsNull() || fnSig.NumTypeParameters() == 0)
			continue;
		const auto& typeParams = dart::TypeParameters::Handle(zone, fnSig.type_parameters());
		const intptr_t base = fnSig.NumParentTypeArguments();
		scope.functionTypeParams.resize(std::max<size_t>(scope.functionTypeParams.size(), base + typeParams.Length()));
		for (intptr_t i = 0; i < typeParams.Length(); i++)
			scope.functionTypeParams[base + i] = TypeParameterName(typeParams, i);
	}
	return scope;
}

// Returns for example `<E, R extends Object>`, or nothing when a bound can't be written as Dart.
std::optional<DartCode> typeParametersOfFunction(const DartFunction& dartFn, const SignatureClues& clues, const DartTypeScope& scope, DartTypeDb& typeDb)
{
	if (!canDeclareTypeParameters(dartFn))
		return DartCode{};
	const auto& sig = signatureWithTypeParametersOf(dartFn);
	if (sig.IsNull())
		return namelessTypeParameters(clues);
	if (sig.NumTypeParameters() == 0)
		return DartCode{};
	DartCode typeParamList;
	const auto& typeParams = dart::TypeParameters::Handle(sig.type_parameters());
	for (intptr_t i = 0; i < typeParams.Length(); i++) {
		auto bound = dartType(typeParams.BoundAt(i), typeDb, scope);
		if (!bound)
			return std::nullopt;
		typeParamList.text += std::format("{}{}{}", i == 0 ? "<" : ", ", TypeParameterName(typeParams, i),
			bound->text == "Object?" ? "" : " extends " + bound->text);
		typeParamList.namedClasses.merge(bound->namedClasses);
	}
	typeParamList.text += ">";
	return typeParamList;
}

std::vector<Parameter> parametersWithTypes(DartFunction& dartFn, const std::vector<DartCode>& defaultValueSuffixes, const DartTypeScope& scope, DartTypeDb& typeDb)
{
	const auto& signatureFunc = dart::Function::Handle(functionWithType(dart::Function::Handle(dartFn.Ptr())));
	const auto& sig = dart::FunctionType::Handle(signatureFunc.signature());
	const auto numImplicit = sig.num_implicit_parameters();
	const auto numFixed = sig.num_fixed_parameters();
	// The tear-off of an instance method has `Object?` for each covariant parameter,
	// like for the `Map<K, V>?` parameters of package:collection's `MapEquality<K, V>.equals`,
	// so there `Object?` can stand for any type.
	const bool isInstanceTearOff = signatureFunc.IsImplicitInstanceClosureFunction();
	const auto names = explicitParameterNames(sig, dartFn);
	const auto defaultValueSuffixAt = [&](int position) -> DartCode {
		for (size_t i = 0; i < defaultValueSuffixes.size(); ++i) {
			const auto& param = dartFn.GetAnalyzedData()->params.params[i];
			// As an optional parameter, `String? city` already means `String? city = null`.
			if (param.val && param.val->RawTypeId() != dart::kNullCid
				&& (sig.HasOptionalNamedParameters() ? param.name == names[position] : param.position == position))
				return defaultValueSuffixes[i];
		}
		return {};
	};
	std::vector<Parameter> parameters;
	for (intptr_t i = numImplicit; i < sig.NumParameters(); i++) {
		const auto& paramType = dart::AbstractType::Handle(sig.ParameterTypeAt(i));
		const bool isFixed = i < numFixed;
		parameters.push_back({
			.type = isInstanceTearOff && paramType.IsNullableObjectType() ? DartCode{ "dynamic" } : dartTypeOrDynamic(paramType.ptr(), typeDb, scope),
			.name = names[i - numImplicit],
			.defaultValueSuffix = isFixed ? DartCode{} : defaultValueSuffixAt((int)(i - numImplicit)),
			.isRequired = isFixed || (sig.HasOptionalNamedParameters() && sig.IsRequiredAt(i)),
			.isNamed = !isFixed && sig.HasOptionalNamedParameters(),
		});
	}
	return parameters;
}

// Dart fixes how many parameters setters and operators have. Returns nothing for other functions.
std::optional<int> parameterCountOfSetterOrOperator(const dart::Function& func, const std::string& name)
{
	if (func.IsSetterFunction())
		return 1;
	if (name == "[]=")
		return 2;
	if (name == "unary-" || name == "~")
		return 0;
	return dartOperator(name) ? std::optional(1) : std::nullopt;
}

struct ReturnTypeAndParameters {
	DartCode returnType;
	ParameterList parameters;
};

// Returns the signature of a function whose type the app lost, with `dynamic` for what the clues don't show.
ReturnTypeAndParameters returnTypeAndParametersFromClues(DartFunction& dartFn, const std::string& name, const SignatureClues& clues,
	const ParametersInRegisters& parametersOfSelector, const std::optional<InheritedSignature>& inherited)
{
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const auto returnType = clues.inferredType.value_or(DartCode{ "dynamic" });
	const auto fixedCount = parameterCountOfSetterOrOperator(func, name);
	if (const auto withOptionalOnes = fixedCount ? std::nullopt : parametersWithOptionalOnes(dartFn, clues))
		return { returnType, *withOptionalOnes };
	auto inRegisters = explicitParameters(dartFn);
	inRegisters.count = std::max(inRegisters.count, parametersOfSelector.count);
	inRegisters.mayHaveMore &= parametersOfSelector.mayHaveMore;
	const int implicitCount = (int)func.NumImplicitParameters();
	const int knownCount = std::max({ inRegisters.count, clues.parameterCountFromCallers.value_or(0) - implicitCount, clues.namedArgNumbers.empty() ? 0 : *clues.namedArgNumbers.rbegin() + 1 });
	if (inherited && knownCount <= (int)inherited->parameters.size()) {
		// A method can override one that returns void or dynamic with any type, such as `Future<void>`.
		const auto inheritedType = inherited->returnType.value_or(returnType);
		const bool canReturnAnyType = inheritedType.text == "void" || inheritedType.text == "dynamic";
		return { clues.inferredType && canReturnAnyType ? returnType : inheritedType, { inheritedParameters(*inherited, dartFn) } };
	}
	return { returnType, fixedCount ? ParameterList{ positionalParameters(*fixedCount, *fixedCount, dartFn, {}) } : parametersWithoutType(dartFn, implicitCount, inRegisters, clues) };
}

std::optional<DartCode> extensionTypeConstructorDeclaration(const ExtensionMember& member, const DartCode& params)
{
	if (member.name.empty())
		return dartCodeOf(std::format("{}({})", member.extension, params.text), { params });
	if (!Util::IsDartIdentifier(member.name))
		return std::nullopt;
	return dartCodeOf(std::format("{}.{}({})", member.extension, member.name, params.text), { params });
}

std::optional<DartCode> constructorDeclaration(const std::string& name, bool isFactory, const DartCode& params)
{
	const auto dot = name.find('.');
	if (!Util::IsDartIdentifier(name.substr(0, dot)) || (dot != std::string::npos && !Util::IsDartIdentifier(name.substr(dot + 1))))
		return std::nullopt;
	return dartCodeOf(std::format("{}{}({})", isFactory ? "factory " : "", name, params.text), { params });
}

std::optional<DartCode> fieldDeclaration(const dart::Field& field, const std::string& name, const std::string& staticPrefix, const DartTypeScope& scope, DartTypeDb& typeDb)
{
	if (!Util::IsDartIdentifier(name))
		return std::nullopt;
	const auto fieldType = dartTypeOrDynamic(field.type(), typeDb, scope);
	return dartCodeOf(std::format("{}{}{}{} {}", staticPrefix, field.is_late() ? "late " : "", field.is_final() ? "final " : "",
		fieldType.text, name), { fieldType });
}

}  // namespace

std::optional<FunctionDeclaration> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const SignatureClues& clues, const ParametersInRegisters& parametersOfSelector,
	const std::string& localName, const std::optional<InheritedSignature>& inherited, DartTypeDb& typeDb)
{
	if (!dartFn.HasFunctionObject())
		return namelessFunctionDeclaration(dartFn, clues);
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const auto kind = func.kind();
	const bool hasSource = kind == dart::UntaggedFunction::kRegularFunction || kind == dart::UntaggedFunction::kGetterFunction
		|| kind == dart::UntaggedFunction::kSetterFunction || kind == dart::UntaggedFunction::kConstructor
		|| kind == dart::UntaggedFunction::kClosureFunction || kind == dart::UntaggedFunction::kFieldInitializer || dartFn.MergedWith() != nullptr;
	if (!(hasSource || onlyExistsAsTearOff))
		return std::nullopt;
	const auto member = func.is_extension_member() || IsExtensionTypeMember(func) ? extensionMember(dartFn.Name()) : std::nullopt;
	if (func.is_extension_member() && !member)
		return std::nullopt;
	const auto name = member ? member->name : dartFn.Name();
	// The compiler makes a static function of an extension member.
	const auto staticPrefix = member || (func.is_static() && !dartFn.Class().IsTopClass()) ? "static " : "";
	const auto scope = typeScopeOf(dartFn);
	if (kind == dart::UntaggedFunction::kFieldInitializer) {
		const auto& field = dart::Field::Handle(func.accessor_field());
		return fieldDeclaration(field, member ? name : field.UserVisibleNameCString(), staticPrefix, scope, typeDb);
	}

	const auto typeParamList = typeParametersOfFunction(dartFn, clues, scope, typeDb);
	if (!typeParamList)
		return std::nullopt;
	const auto& sig = signatureOf(dartFn);
	auto [returnType, parameterList] = sig.IsNull() ? returnTypeAndParametersFromClues(dartFn, name, clues, parametersOfSelector, inherited)
		: ReturnTypeAndParameters{ dartTypeOrDynamic(sig.result_type(), typeDb, scope), { parametersWithTypes(dartFn, clues.defaultValueSuffixes, scope, typeDb) } };
	const auto params = codeOf(parameterList);

	if (member && isExtensionTypeConstructor(func))
		return extensionTypeConstructorDeclaration(*member, params);
	if (kind == dart::UntaggedFunction::kConstructor || (onlyExistsAsTearOff && isNamedAfterItsClass(dartFn)))
		return constructorDeclaration(name, func.is_static(), params);
	if (clues.omitsReturnType)
		returnType = DartCode{ "dynamic" };
	// Without a return type, an instance member gets that of the member it overrides, such as `bool` for `==`.
	const auto returnTypePrefix = !func.is_static() && returnType.text == "dynamic" ? "" : returnType.text + " ";
	const auto declaration = [&](std::string text) {
		FunctionDeclaration result{ dartCodeOf(std::move(text), { returnType, *typeParamList, params }) };
		result.returnType = returnType.text;
		result.typeParameters = typeParamList->text;
		result.parameters = parameterList.parameters;
		return result;
	};
	switch (kind) {
	case dart::UntaggedFunction::kGetterFunction:
	case dart::UntaggedFunction::kImplicitGetter:
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return declaration(std::format("{}{}get {}", staticPrefix, returnTypePrefix, name));
	case dart::UntaggedFunction::kSetterFunction:
	case dart::UntaggedFunction::kImplicitSetter:
		if (!name.ends_with('=') || !Util::IsDartIdentifier(name.substr(0, name.size() - 1)))
			return std::nullopt;
		return declaration(std::format("{}set {}({})", staticPrefix, name.substr(0, name.size() - 1), params.text));
	case dart::UntaggedFunction::kClosureFunction: {
		if (!Util::IsDartIdentifier(localName))
			return std::nullopt;
		const auto typeParamsAndParams = dartCodeOf(std::format("{}({})", typeParamList->text, params.text), { *typeParamList, params });
		return clues.omitsReturnType ? typeParamsAndParams : dartCodeOf(std::format("{} {}{}", returnType.text, localName, typeParamsAndParams.text), { returnType, typeParamsAndParams });
	}
	default:
		if (isDeclaredAsExtensionGetter(dartFn, clues.typeArgumentCountFromCallers)) {
			if (!Util::IsDartIdentifier(name))
				return std::nullopt;
			return dartCodeOf(std::format("{} get {}", returnType.text, name), { returnType });
		}
		if (const auto op = dartOperator(name)) {
			// Dart requires `[]=` to return void.
			if (name == "[]=")
				return declaration(std::format("void operator []=({})", params.text));
			return declaration(std::format("{}operator {}({})", returnTypePrefix, *op, params.text));
		}
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return declaration(std::format("{}{}{}{}({})", staticPrefix, returnTypePrefix, name, typeParamList->text, params.text));
	}
}

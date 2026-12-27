#include "pch.h"
#include "DartSignature.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "CodeAnalyzer.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "DartLiterals.h"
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

void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
	std::vector<ReturnedValue>& out);

void collectReturnedValues(const FunctionInstructions& code, SsaValue* value, std::set<SsaValue*>& seen, std::vector<ReturnedValue>& out) {
	value = finalReplacement(value);
	if (!seen.insert(value).second)
		return;
	if (value->kind == SsaValue::Phi) {
		for (SsaValue* operand : value->operands)
			collectReturnedValues(code, operand, seen, out);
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
	case ILInstr::LoadValue:
		out.push_back({ ReturnedValue::Constant, static_cast<LoadValueInstr*>(il)->GetValue().Value() });
		return;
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
void collectSelectedValues(const FunctionInstructions& code, SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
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
	auto it = std::find_if(il_insns.begin(), il_insns.end(), [&](const auto& il) { return il.get() == select; });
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
	std::set<SsaValue*> seen;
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

std::string dynamicParameters(int count, DartFunction& dartFn, const std::map<int, std::string>& fieldParameters = {}, int first = 0)
{
	std::string params;
	for (int i = first; i < count; ++i)
		params += (i == first ? "" : ", ") + (fieldParameters.contains(i) ? fieldParameters.at(i) : "dynamic " + nameOfArg(dartFn, i));
	return params;
}

DartCode inheritedParameters(const InheritedSignature& inherited, DartFunction& dartFn)
{
	DartCode params;
	for (size_t i = 0; i < inherited.parameters.size(); ++i) {
		const auto type = inherited.parameters[i].type.value_or(DartCode{});
		params = dartCodeOf(std::format("{}{}{}{}{}", params.text, i == 0 ? "" : ", ", type.text, type.text.empty() ? "" : " ", nameOfArg(dartFn, (int)i)), { params, type });
	}
	return params;
}

std::string commentOnParameters(DartFunction& dartFn, bool mayHaveMoreParameters)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	const bool isOrderKnown = analyzed == nullptr || analyzed->params.isOrderOfDoublesKnown;
	if (isOrderKnown)
		return mayHaveMoreParameters ? " /* other parameters unknown */" : "";
	return mayHaveMoreParameters ? " /* order and other parameters unknown */" : " /* order unknown */";
}

// Returns the parameters of a function whose type the app lost: those known to come in registers, and those that its Dart or its closures name.
std::string parametersWithoutType(DartFunction& dartFn, int registerParamCount, const SignatureClues& clues, bool mayHaveMoreParameters)
{
	int paramCount = registerParamCount;
	if (!clues.namedArgNumbers.empty())
		paramCount = std::max(paramCount, *clues.namedArgNumbers.rbegin() + 1);
	if (paramCount == 0)
		return "/* unknown parameters */";
	// The constructors of a subclass don't pass the arguments that a required parameter needs.
	const int requiredCount = clues.fieldParameters.empty() || clues.isOfSuperclass ? 0 : clues.fieldParameters.rbegin()->first + 1;
	const auto required = dynamicParameters(requiredCount, dartFn, clues.fieldParameters);
	const auto optional = dynamicParameters(paramCount, dartFn, clues.fieldParameters, requiredCount);
	return required + (required.empty() || optional.empty() ? "" : ", ") + (optional.empty() ? "" : "[" + optional + "]") + commentOnParameters(dartFn, mayHaveMoreParameters);
}

std::optional<DartCode> parametersWithOptionalOnes(DartFunction& dartFn, const SignatureClues& clues)
{
	const auto* analyzed = dartFn.GetAnalyzedData();
	if (analyzed == nullptr)
		return std::nullopt;
	const auto& params = analyzed->params;
	const auto declaredFixedCount = DeclaredFixedParameterCount(dartFn);
	if (!declaredFixedCount && params.ParamsBeforeOptionalOnes().size() == params.params.size())
		return std::nullopt;
	auto fixedArgNumbers = clues.namedArgNumbers;
	DartCode optional;
	for (int i = params.numFixedParam; i < params.NumParam(); ++i) {
		const auto& param = params.params[i];
		if (param.name.empty())
			fixedArgNumbers.erase(*params.ArgNumber(i));
		optional = dartCodeOf(std::format("{}{}{}dynamic {}{}", optional.text, optional.text.empty() ? "" : ", ", param.isRequired ? "required " : "",
			param.name.empty() ? params.ArgName(i) : param.name, clues.defaultValueSuffixes[i].text), { optional, clues.defaultValueSuffixes[i] });
	}
	const int knownFixedCount = std::max(params.numFixedParam - (params.implicitParamName ? 1 : 0), fixedArgNumbers.empty() ? 0 : *fixedArgNumbers.rbegin() + 1);
	const auto fixed = dynamicParameters(declaredFixedCount.value_or(knownFixedCount), dartFn, clues.fieldParameters);
	const auto separator = fixed.empty() ? "" : ", ";
	const auto comment = declaredFixedCount && !params.mayHaveOtherNamedParams ? "" : commentOnParameters(dartFn, true);
	return dartCodeOf(std::format("{}{}{}{}{}{}", params.isNamedParam ? "" : "[", fixed, separator, params.isNamedParam ? "{" : "", optional.text, params.isNamedParam ? "}" : "]") + comment, { optional });
}

}  // namespace

// Returns the type of the values a function returns, nullable when one of them is null,
// or for an async function, the Future type that its InitAsync sets up.
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs, DartTypeDb& typeDb)
{
	std::set<uint64_t> callAddrs;
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::InitAsync) {
			const auto& future = static_cast<InitAsyncInstr*>(il.get())->ReturnType();
			const auto text = future.ToDartSyntax(DartTypeScope{});
			return text ? std::optional(DartCode{ *text, future.NamedClasses() }) : std::nullopt;
		}
		if (il->Kind() == ILInstr::Call)
			callAddrs.insert(il->Start());
	}
	// An async or generator function's returns hand values to its suspension instead of its caller.
	if (!code.Function().AsyncMarker().empty())
		return std::nullopt;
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
	return registers ? ParametersInRegisters{ (int)registers->size(), !PossibleFurtherArgumentRegisters(dartFn).empty() } : ParametersInRegisters{ 0, true };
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
	if (dartFn.Ptr() == dart::Function::null())
		return placeholderTypeParameterNames(argumentCountsFromCallers.typeArguments);
	if (!canDeclareTypeParameters(dartFn))
		return {};
	const auto& sig = signatureOf(dartFn);
	const bool isCommented = !isNonImplicitClosure(dartFn) && isCommentedInDartFolder(dartFn.Class(), isObfuscated);
	if (sig.IsNull())
		return isCommented ? std::vector<std::string>{} : placeholderTypeParameterNames(argumentCountsFromCallers.typeArguments);
	std::vector<std::string> names;
	const auto& typeParams = dart::TypeParameters::Handle(sig.type_parameters());
	for (intptr_t i = 0; i < sig.NumTypeParameters(); ++i)
		names.push_back(isCommented ? std::format("Y{}", i) : TypeParameterName(typeParams, i));
	return names;
}

// Returns the first line of a function's Dart source,
// such as `int area(int arg0, int arg1)` for the test app's area function.
// A return type the compiled app lost is clues.inferredType, the type the function's code shows it returns, when it shows one.
// Other types the app lost, and types that ToDartSyntax returns nothing for, such as type parameters the code can't name, become `dynamic`.
// An instance method, getter or operator is written without that `dynamic` return type,
// so that Dart gives it the return type of the member it overrides, if any, like `bool` for an operator `==`.
// The first line of a generic function declares its type parameters when canDeclareTypeParameters says it can,
// like `static Iterable<R> mapIndexed<E, R>(List<E> arg0, R Function(int, E) arg1)` for package:collection's mapIndexed.
// When the app lost all of a function's types, and its tear-off doesn't have them either, its parameters are dynamic:
// as many as its callers pass on the stack, without the implicit one, and otherwise those parametersWithoutType writes,
// but at least numParamsOfSelector, except for setters and operators, whose number of parameters Dart fixes.
// A function without a Function object gets its NameFromAddress, like `fn_0x451e94`.
// A closure's first line is that of a local function, named after its address when the closure is anonymous, like LocalSend's `closure_0xb79f78`,
// or that of a function expression, like `(int arg0)`, when clues.omitsReturnType.
// A field initializer's first line declares its field, like LocalSend's `late final StateProvider<bool> sleepProvider`.
// Returns nothing for code without Dart source of its own, such as tear-offs, field accessors and the compiler's dispatchers,
// with the exception of a function that only exists as its tear-off, whose first line is that function's,
// and a constructor's that of a factory, like obfuscated Aves's `factory tT()`.
// An extension or extension type member is the static function the compiler makes of it,
// except that an extension's instance getter, such as LocalSend's `IterableDoubleExtension.sum`, is a getter,
// and the type parameters of a generic extension are among those of the method, like `E` of mapIndexed's `ListExtensions<E>`,
// which keeps a generic extension's getter a static method.
// For now, it returns nothing for names that aren't Dart, for extension members whose names lost their extension, as in obfuscated apps,
// and for a function declaring type parameters with a bound that ToDartSyntax returns nothing for.
std::optional<DartCode> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const SignatureClues& clues, int numParamsOfSelector,
	const std::string& localName, const std::optional<InheritedSignature>& inherited, DartTypeDb& typeDb)
{
	DartCode returnType = clues.inferredType.value_or(DartCode{ "dynamic" });
	if (dartFn.Ptr() == dart::Function::null()) {
		const int implicitCount = dartFn.ArgumentsFromCallers().typeArgumentCount ? 1 : 0;
		const int paramCount = clues.parameterCountFromCallers ? *clues.parameterCountFromCallers - implicitCount : explicitParameters(dartFn).count;
		const auto params = parametersWithOptionalOnes(dartFn, clues).value_or(DartCode{ parametersWithoutType(dartFn, paramCount, clues, !clues.parameterCountFromCallers) });
		const auto typeParameters = namelessTypeParameters(clues);
		return dartCodeOf(std::format("{} {}{}({})", returnType.text, dartFn.NameFromAddress(), typeParameters.text, params.text), { returnType, typeParameters, params });
	}
	auto zone = dart::Thread::Current()->zone();
	const auto& func = dart::Function::Handle(zone, dartFn.Ptr());
	const auto kind = func.kind();
	const bool hasSource = kind == dart::UntaggedFunction::kRegularFunction || kind == dart::UntaggedFunction::kGetterFunction
		|| kind == dart::UntaggedFunction::kSetterFunction || kind == dart::UntaggedFunction::kConstructor
		|| kind == dart::UntaggedFunction::kClosureFunction || kind == dart::UntaggedFunction::kFieldInitializer;
	if (!(hasSource || onlyExistsAsTearOff))
		return std::nullopt;
	// A closure is written with its parent function, and one without a known parent inside every function creating it,
	// which can be of any class.
	const DartFunction* outermost = &dartFn;
	while (outermost->ParentFunction() != nullptr)
		outermost = outermost->ParentFunction();
	const bool isWrittenInCreators = dart::Function::Handle(zone, outermost->Ptr()).kind() == dart::UntaggedFunction::kClosureFunction;
	const auto member = func.is_extension_member() || IsExtensionTypeMember(func) ? extensionMember(dartFn.Name()) : std::nullopt;
	if (func.is_extension_member() && !member)
		return std::nullopt;
	DartTypeScope scope{ isWrittenInCreators ? nullptr : &dartFn.Class() };
	// The type parameters that the function and the functions it is written in declare,
	// and those of a constructor's tear-off, which are its class's.
	for (const DartFunction* fn = &dartFn; fn != nullptr; fn = fn->ParentFunction()) {
		const bool isConstructorTearOff = dart::Function::Handle(zone, fn->Ptr()).kind() == dart::UntaggedFunction::kImplicitClosureFunction
			&& isNamedAfterItsClass(*fn);
		if (!canDeclareTypeParameters(*fn) && !isConstructorTearOff)
			continue;
		const auto& fnSig = signatureOf(*fn);
		if (fnSig.IsNull() || fnSig.NumTypeParameters() == 0)
			continue;
		const auto& typeParams = dart::TypeParameters::Handle(zone, fnSig.type_parameters());
		const intptr_t base = fnSig.NumParentTypeArguments();
		scope.functionTypeParams.resize(std::max<size_t>(scope.functionTypeParams.size(), base + typeParams.Length()));
		for (intptr_t i = 0; i < typeParams.Length(); i++)
			scope.functionTypeParams[base + i] = TypeParameterName(typeParams, i);
	}

	const auto& signatureFunc = dart::Function::Handle(zone, functionWithType(func));
	const auto& sig = dart::FunctionType::Handle(zone, signatureFunc.signature());
	DartCode typeParamList;
	if (canDeclareTypeParameters(dartFn) && !sig.IsNull() && sig.NumTypeParameters() > 0) {
		const auto& typeParams = dart::TypeParameters::Handle(zone, sig.type_parameters());
		for (intptr_t i = 0; i < typeParams.Length(); i++) {
			auto bound = dartType(typeParams.BoundAt(i), typeDb, scope);
			if (!bound)
				return std::nullopt;
			typeParamList.text += std::format("{}{}{}", i == 0 ? "<" : ", ", TypeParameterName(typeParams, i),
				bound->text == "Object?" ? "" : " extends " + bound->text);
			typeParamList.namedClasses.merge(bound->namedClasses);
		}
		typeParamList.text += ">";
	}
	else if (canDeclareTypeParameters(dartFn) && sig.IsNull())
		typeParamList = namelessTypeParameters(clues);
	auto inRegisters = sig.IsNull() ? explicitParameters(dartFn) : ParametersInRegisters{};
	inRegisters.count = std::max(inRegisters.count, numParamsOfSelector);
	const auto withOptionalOnes = sig.IsNull() && kind != dart::UntaggedFunction::kSetterFunction ? parametersWithOptionalOnes(dartFn, clues) : std::nullopt;
	DartCode params = withOptionalOnes ? *withOptionalOnes : DartCode{ kind == dart::UntaggedFunction::kSetterFunction ? dynamicParameters(1, dartFn)
		: clues.parameterCountFromCallers ? dynamicParameters(*clues.parameterCountFromCallers - (int)func.NumImplicitParameters(), dartFn, clues.fieldParameters)
		: parametersWithoutType(dartFn, inRegisters.count, clues, inRegisters.mayHaveMore || !(kind == dart::UntaggedFunction::kRegularFunction && func.is_static())) };
	bool usesInheritedSignature = false;
	if (sig.IsNull() && inherited && !withOptionalOnes) {
		const int knownCount = std::max({ inRegisters.count, clues.parameterCountFromCallers.value_or(0) - (int)func.NumImplicitParameters(), clues.namedArgNumbers.empty() ? 0 : *clues.namedArgNumbers.rbegin() + 1 });
		usesInheritedSignature = knownCount <= (int)inherited->parameters.size();
		if (usesInheritedSignature) {
			params = inheritedParameters(*inherited, dartFn);
			// A method can override one that returns void or dynamic with any type, such as `Future<void>`.
			const auto inheritedType = inherited->returnType.value_or(returnType);
			if (!clues.inferredType || (inheritedType.text != "void" && inheritedType.text != "dynamic"))
				returnType = inheritedType;
		}
	}
	if (!sig.IsNull()) {
		returnType = dartTypeOrDynamic(sig.result_type(), typeDb, scope);
		const auto numImplicit = sig.num_implicit_parameters();
		const auto numFixed = sig.num_fixed_parameters();
		// The tear-off of an instance method has `Object?` for each covariant parameter,
		// like for the `Map<K, V>?` parameters of package:collection's `MapEquality<K, V>.equals`,
		// so there `Object?` can stand for any type.
		const bool isInstanceTearOff = signatureFunc.IsImplicitInstanceClosureFunction();
		const auto names = explicitParameterNames(sig, dartFn);
		const auto defaultValueSuffixAt = [&](int position) -> DartCode {
			for (size_t i = 0; i < clues.defaultValueSuffixes.size(); ++i) {
				const auto& param = dartFn.GetAnalyzedData()->params.params[i];
				// As an optional parameter, `String? city` already means `String? city = null`.
				if (param.val && param.val->RawTypeId() != dart::kNullCid
					&& (sig.HasOptionalNamedParameters() ? param.name == names[position] : param.position == position))
					return clues.defaultValueSuffixes[i];
			}
			return {};
		};
		std::string required, optional;
		std::set<const DartClass*> paramClasses;
		for (intptr_t i = numImplicit; i < sig.NumParameters(); i++) {
			const auto& paramType = dart::AbstractType::Handle(zone, sig.ParameterTypeAt(i));
			auto type = isInstanceTearOff && paramType.IsNullableObjectType() ? DartCode{ "dynamic" } : dartTypeOrDynamic(paramType.ptr(), typeDb, scope);
			if (i < numFixed || sig.HasOptionalPositionalParameters()) {
				auto& part = i < numFixed ? required : optional;
				part += std::format("{}{} {}", part.empty() ? "" : ", ", type.text, names[i - numImplicit]);
			}
			else {
				optional += std::format("{}{}{} {}", optional.empty() ? "" : ", ", sig.IsRequiredAt(i) ? "required " : "", type.text, names[i - numImplicit]);
			}
			paramClasses.merge(type.namedClasses);
			if (i >= numFixed) {
				auto suffix = defaultValueSuffixAt((int)(i - numImplicit));
				optional += suffix.text;
				paramClasses.merge(suffix.namedClasses);
			}
		}
		params = DartCode{ required, paramClasses };
		if (!optional.empty()) {
			const auto brackets = sig.HasOptionalPositionalParameters() ? "[]" : "{}";
			params.text += std::format("{}{}{}{}", required.empty() ? "" : ", ", brackets[0], optional, brackets[1]);
		}
	}

	if (member && isExtensionTypeConstructor(func)) {
		if (member->name.empty())
			return dartCodeOf(std::format("{}({})", member->extension, params.text), { params });
		if (!Util::IsDartIdentifier(member->name))
			return std::nullopt;
		return dartCodeOf(std::format("{}.{}({})", member->extension, member->name, params.text), { params });
	}

	const auto name = member ? member->name : dartFn.Name();
	const auto staticPrefix = member || (func.is_static() && !dartFn.Class().IsTopClass()) ? "static " : "";
	if (kind == dart::UntaggedFunction::kConstructor || (onlyExistsAsTearOff && isNamedAfterItsClass(dartFn))) {
		const auto dot = name.find('.');
		if (!Util::IsDartIdentifier(name.substr(0, dot)) || (dot != std::string::npos && !Util::IsDartIdentifier(name.substr(dot + 1))))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}({})", func.is_static() ? "factory " : "", name, params.text), { params });
	}
	if (clues.omitsReturnType)
		returnType = DartCode{ "dynamic" };
	const auto returnTypePrefix = !func.is_static() && returnType.text == "dynamic" ? "" : returnType.text + " ";
	switch (kind) {
	case dart::UntaggedFunction::kGetterFunction:
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}get {}", staticPrefix, returnTypePrefix, name), { returnType });
	case dart::UntaggedFunction::kSetterFunction:
		if (!name.ends_with('=') || !Util::IsDartIdentifier(name.substr(0, name.size() - 1)))
			return std::nullopt;
		return dartCodeOf(std::format("{}set {}({})", staticPrefix, name.substr(0, name.size() - 1), params.text), { params });
	case dart::UntaggedFunction::kClosureFunction: {
		if (!Util::IsDartIdentifier(localName))
			return std::nullopt;
		const auto typeParamsAndParams = dartCodeOf(std::format("{}({})", typeParamList.text, params.text), { typeParamList, params });
		return clues.omitsReturnType ? typeParamsAndParams : dartCodeOf(std::format("{} {}{}", returnType.text, localName, typeParamsAndParams.text), { returnType, typeParamsAndParams });
	}
	case dart::UntaggedFunction::kFieldInitializer: {
		const auto& field = dart::Field::Handle(zone, func.accessor_field());
		const std::string fieldName = member ? member->name : field.UserVisibleNameCString();
		if (!Util::IsDartIdentifier(fieldName))
			return std::nullopt;
		const auto fieldType = dartTypeOrDynamic(field.type(), typeDb, scope);
		return dartCodeOf(std::format("{}{}{}{} {}", staticPrefix, field.is_late() ? "late " : "", field.is_final() ? "final " : "",
			fieldType.text, fieldName), { fieldType });
	}
	default:
		if (isDeclaredAsExtensionGetter(dartFn, clues.typeArgumentCountFromCallers)) {
			if (!Util::IsDartIdentifier(name))
				return std::nullopt;
			return dartCodeOf(std::format("{} get {}", returnType.text, name), { returnType });
		}
		if (const auto op = dartOperator(name)) {
			// Dart fixes each operator's number of parameters, and requires `[]=` to return void.
			if (sig.IsNull() && !usesInheritedSignature)
				params = DartCode{ dynamicParameters(name == "[]=" ? 2 : name == "unary-" || name == "~" ? 0 : 1, dartFn) };
			if (name == "[]=")
				return dartCodeOf(std::format("void operator []=({})", params.text), { params });
			return dartCodeOf(std::format("{}operator {}({})", returnTypePrefix, *op, params.text), { returnType, params });
		}
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}{}{}({})", staticPrefix, returnTypePrefix, name, typeParamList.text, params.text), { returnType, typeParamList, params });
	}
}

#include "pch.h"
#include "DartTypes.h"
#include "DartClass.h"
#include "Util.h"
#include <numeric>
#include <set>

const DartTypeArguments DartTypeArguments::Null;

static std::string joined(const std::vector<std::string>& parts)
{
	std::string txt;
	for (const auto& part : parts)
		txt += (txt.empty() ? "" : ", ") + part;
	return txt;
}

std::string TypeParameterName(const dart::TypeParameters& typeParams, intptr_t index)
{
	const std::string name = dart::String::Handle(typeParams.NameAt(index)).ToCString();
	return Util::IsKeyword(name) ? name + "_" : name;
}

std::string DartTypeArguments::SubvectorName(int len) const
{
	ASSERT(len > 0);
	std::string txt;
	txt.reserve(len * 32);
	txt += "<";
	for (auto i = 0; i < len; i++) {
		if (i > 0) {
			txt += ", ";
		}
		if (i < args.size()) {
			txt += args[i]->ToString();
		}
		else {
			txt += "dynamic";
		}
	}
	txt += ">";
	return txt;
}

std::optional<std::string> DartTypeArguments::ToDartSyntax(const DartTypeScope& scope) const
{
	std::vector<std::string> typeArgs;
	for (const auto* arg : args) {
		const auto text = arg->ToDartSyntax(scope);
		if (!text)
			return std::nullopt;
		typeArgs.push_back(*text);
	}
	return "<" + joined(typeArgs) + ">";
}

std::set<const DartClass*> DartTypeArguments::NamedClasses() const
{
	std::set<const DartClass*> classes;
	for (const auto* arg : args)
		classes.merge(arg->NamedClasses());
	return classes;
}

std::string DartType::ToString() const
{
	return ToString(true);
}

std::string DartType::ToString(bool showTypeArgs) const
{
	std::string txt = cls.Name();
	if (showTypeArgs) {
		txt += args->ToString();
	}
	if (IsNullable() && cls.Id() != dart::kDynamicCid) {
		txt += "?";
	}
	return txt;
}

std::string DartTypeScope::NameOf(const DartClass& named) const
{
	if (named.Id() == dart::kVoidCid)
		return named.Name();
	if (className)
		return className(named);
	const auto* classAround = classWithNames != nullptr ? classWithNames : cls;
	return classAround == nullptr || &classAround->Library() == &named.Library() ? named.Name() : named.NameInOtherLibraries();
}

std::optional<std::string> DartType::ToDartSyntax(const DartTypeScope& scope) const
{
	std::string txt = scope.NameOf(cls);
	// A generic class's type without stored type arguments has `dynamic` for each of them.
	if (args->Length() == 0 && cls.NumTypeParameters() > 0)
		txt += "<" + joined(std::vector<std::string>(cls.NumTypeParameters(), "dynamic")) + ">";
	else if (args->Length() > 0) {
		const auto typeArgs = args->ToDartSyntax(scope);
		if (!typeArgs)
			return std::nullopt;
		txt += *typeArgs;
	}
	if (IsNullable() && cls.Id() != dart::kDynamicCid && cls.Id() != dart::kVoidCid && cls.Id() != dart::kNullCid)
		txt += "?";
	return txt;
}

std::set<const DartClass*> DartType::NamedClasses() const
{
	auto classes = args->NamedClasses();
	// `void` is a keyword, although the VM has a class for it.
	if (cls.Id() != dart::kVoidCid)
		classes.insert(&cls);
	return classes;
}

std::string DartRecordType::ToString() const
{
	std::string txt = "(";
	const intptr_t num_positional_fields = fieldTypes.size() - fieldNames.size();
	for (auto i = 0; i < fieldTypes.size(); i++) {
		if (i != 0) {
			txt += ", ";
		}
		if (i == num_positional_fields) {
			txt += '{';
		}
		txt += fieldTypes[i]->ToString();
		if (i >= num_positional_fields) {
			txt += ' ';
			txt += fieldNames[i - num_positional_fields];
		}
	}
	if (num_positional_fields < fieldTypes.size()) {
		txt += '}';
	}
	txt += ')';
	if (IsNullable())
		txt += '?';
	return txt;
}

std::optional<std::string> DartRecordType::ToDartSyntax(const DartTypeScope& scope) const
{
	const size_t numPositional = fieldTypes.size() - fieldNames.size();
	std::vector<std::string> positional, named;
	for (size_t i = 0; i < fieldTypes.size(); i++) {
		const auto field = fieldTypes[i]->ToDartSyntax(scope);
		if (!field)
			return std::nullopt;
		if (i < numPositional)
			positional.push_back(*field);
		else
			named.push_back(*field + " " + fieldNames[i - numPositional]);
	}
	std::string fields = joined(positional);
	if (!named.empty())
		fields += (fields.empty() ? "{" : ", {") + joined(named) + "}";
	// A record of one positional field and no named ones needs a comma, which tells it from a parenthesized type.
	else if (positional.size() == 1)
		fields += ",";
	return "(" + fields + ")" + (IsNullable() ? "?" : "");
}

std::set<const DartClass*> DartRecordType::NamedClasses() const
{
	std::set<const DartClass*> classes;
	for (const auto fieldType : fieldTypes)
		classes.merge(fieldType->NamedClasses());
	return classes;
}

std::optional<std::string> DartTypeParameter::ToDartSyntax(const DartTypeScope& scope) const
{
	const auto suffix = IsNullable() ? "?" : "";
	const auto& functionNames = scope.functionTypeParams;
	if (!isClassTypeParam) {
		if (scope.functionNamesByIndex && (index >= functionNames.size() || functionNames[index].empty()))
			return std::format("Y{}", index) + suffix;
		if (scope.functionTypeParamsOnlyHide || index >= functionNames.size() || functionNames[index].empty() || std::find(functionNames.begin() + index + 1, functionNames.end(), functionNames[index]) != functionNames.end())
			return std::nullopt;
		return functionNames[index] + suffix;
	}
	if (scope.writesSupertype)
		return "dynamic";
	if (scope.classTypeArguments != nullptr) {
		if (scope.classTypeArguments == &DartTypeArguments::Null)
			return "dynamic";
		// Code inlined from a subclass's method can use more type arguments than this class has.
		if (index >= scope.classTypeArguments->Length())
			return std::nullopt;
		const auto& argument = scope.classTypeArguments->At(index);
		auto argumentScope = scope;
		argumentScope.classTypeArguments = nullptr;
		const auto text = argument.ToDartSyntax(argumentScope);
		return text && !argument.IsNullable() ? *text + suffix : text;
	}
	// In a class's code, a class type parameter's index is its position among the class's type arguments,
	// where those of its superclasses come first, and base is where the class's own start.
	const auto* cls = scope.cls;
	if (cls == nullptr && scope.namesByIndex)
		return std::format("X{}", scope.positionsCountSuperclasses ? index : index - base) + suffix;
	if (cls == nullptr || base != cls->FirstTypeParameterIndex() || index - base >= cls->NumTypeParameters())
		return std::nullopt;
	const auto& names = dart::TypeParameters::Handle(dart::Class::Handle((scope.classWithNames != nullptr ? scope.classWithNames : cls)->Ptr()).type_parameters());
	const auto name = TypeParameterName(names, index - base);
	return std::ranges::find(functionNames, name) == functionNames.end() ? std::optional(name + suffix) : std::nullopt;
}

std::set<const DartClass*> DartTypeParameter::NamedClasses() const
{
	return {};
}

std::string DartTypeParameter::ToString() const
{
	// CanonicalName might not start from 0
	std::string txt;
	if (base != 0)
		txt += (isClassTypeParam ? "C" : "F") + std::to_string(base);
	txt += (isClassTypeParam ? "X" : "Y") + std::to_string(index - base);
	if (IsNullable()) {
		txt += "?";
	}
	if (bound->IsType()) {
		auto& cls = bound->AsType()->Class();
		if (cls.Id() != dart::kInstanceCid) {
			txt += " bound " + bound->AsType()->ToString(false);
		}
	}
	return txt;
}

std::string DartFunctionType::ToString() const
{
	std::string txt;
	if (IsNullable()) {
		txt += "(";
	}

	if (!typeParams.empty()) {
		txt += "<";
		txt += std::accumulate(typeParams.begin() + 1, typeParams.end(), typeParams.front()->ToString(),
			[](std::string x, const DartTypeParameter* y) {
				return x + ", " + y->ToString();
			}
		);
		txt += ">";
	}

	txt += "("; // open for function arguments
	if (!params.empty()) {
		auto first = params[0].type->ToString();
		if (hasImplicitParam)
			first += " this";
		txt += std::accumulate(params.begin() + 1, params.end(), first,
			[](std::string x, const Parameter& y) {
				return x + ", " + y.type->ToString();
			}
		);
	}
	if (!optionalParams.empty()) {
		if (!params.empty()) {
			txt += ", ";
		}
		if (hasNamedParam) {
			txt += std::accumulate(optionalParams.begin() + 1, optionalParams.end(), optionalParams[0].type->ToString() + " " + optionalParams[0].name,
				[](std::string x, const Parameter& y) {
					return x + ", " + y.type->ToString() + " " + y.name;
				}
			);
		}
		else {
			txt += std::accumulate(optionalParams.begin() + 1, optionalParams.end(), optionalParams[0].type->ToString(),
				[](std::string x, const Parameter& y) {
					return x + ", " + y.type->ToString();
				}
			);
		}
	}
	txt += ") => " + resultType->ToString(); // close for function arguments and return type
	if (IsNullable()) {
		txt += ")?";
	}
	return txt;
}

std::optional<std::string> DartFunctionType::ToDartSyntax(const DartTypeScope& scope) const
{
	// A `void Function(int)` is a `Function`, but not a `void Function(dynamic)`.
	const auto bareFunction = scope.writesSupertype ? std::optional(IsNullable() ? "Function?" : "Function") : std::nullopt;
	// The function type's own type parameters are in scope in it, after those of the functions around it.
	auto inner = scope;
	inner.writesSupertype = false;
	std::vector<std::string> declared;
	if (!typeParams.empty()) {
		inner.functionTypeParams.resize(std::max<size_t>(inner.functionTypeParams.size(), typeParams.back()->index + 1));
		for (size_t i = 0; i < typeParams.size(); i++)
			inner.functionTypeParams[typeParams[i]->index] = typeParamNames[i];
		for (size_t i = 0; i < typeParams.size(); i++) {
			const auto bound = typeParams[i]->bound->ToDartSyntax(inner);
			if (!bound)
				return bareFunction;
			declared.push_back(typeParamNames[i] + (*bound == "Object?" ? "" : " extends " + *bound));
		}
	}
	auto resultScope = inner;
	resultScope.writesSupertype = scope.writesSupertype;
	const auto result = resultType->ToDartSyntax(resultScope);
	if (!result)
		return std::nullopt;
	std::vector<std::string> fixed, optional;
	// The implicit parameter is the closure itself, which Dart's syntax leaves out.
	for (size_t i = hasImplicitParam ? 1 : 0; i < params.size(); i++) {
		const auto param = params[i].type->ToDartSyntax(inner);
		if (!param)
			return bareFunction;
		fixed.push_back(*param);
	}
	for (const auto& optionalParam : optionalParams) {
		const auto param = optionalParam.type->ToDartSyntax(inner);
		if (!param)
			return bareFunction;
		optional.push_back(hasNamedParam ? std::string(optionalParam.isRequired ? "required " : "") + *param + " " + optionalParam.name : *param);
	}
	std::string paramList = joined(fixed);
	if (!optional.empty())
		paramList += std::string(paramList.empty() ? "" : ", ") + (hasNamedParam ? "{" : "[") + joined(optional) + (hasNamedParam ? "}" : "]");
	const auto typeParamList = declared.empty() ? std::string() : "<" + joined(declared) + ">";
	return std::format("{} Function{}({}){}", *result, typeParamList, paramList, IsNullable() ? "?" : "");
}

std::set<const DartClass*> DartFunctionType::NamedClasses() const
{
	auto classes = resultType->NamedClasses();
	for (const auto typeParam : typeParams)
		classes.merge(typeParam->bound->NamedClasses());
	for (size_t i = hasImplicitParam ? 1 : 0; i < params.size(); i++)
		classes.merge(params[i].type->NamedClasses());
	for (const auto& optionalParam : optionalParams)
		classes.merge(optionalParam.type->NamedClasses());
	return classes;
}

DartType* DartTypeDb::FindOrAdd(dart::TypePtr typePtr)
{
	auto ptr = (intptr_t)typePtr;
	if (typesMap.contains(ptr)) {
		return typesMap[ptr]->AsType();
	}

	const auto& type = dart::Type::Handle(typePtr);
	auto dartCls = classes[type.type_class_id()];
	ASSERT(dartCls);
	// Add it to DB first. the type arguments might be many recursive calls
	auto dartType = new DartType(type.IsNullable(), *dartCls, &DartTypeArguments::Null);
	typesMap[ptr] = dartType;

	dartType->args = FindOrAdd(type.arguments());

	auto& types = typesByCid[dartCls->Id()];
	// can use pointer comparison because we create only one type args for one pointer
	// so different pointer means another type
	auto it = std::find(types.begin(), types.end(), dartType);
	if (it == types.end()) {
		types.push_back(dartType);
	}

	return dartType;
}

DartRecordType* DartTypeDb::FindOrAdd(dart::RecordTypePtr recordTypePtr)
{
	auto ptr = (intptr_t)recordTypePtr;
	if (typesMap.contains(ptr)) {
		return typesMap[ptr]->AsRecordType();
	}

	auto thread = dart::Thread::Current();
	auto zone = thread->zone();

	const auto& recordType = dart::RecordType::Handle(zone, recordTypePtr);

	std::vector<std::string> fieldNames;
	const auto& field_names = dart::Array::Handle(zone, recordType.GetFieldNames(thread));
	auto& name = dart::String::Handle(zone);
	for (intptr_t i = 0; i < field_names.Length(); i++) {
		name ^= field_names.At(i);
		fieldNames.push_back(name.ToCString());
	}

	auto dartRecordType = new DartRecordType(recordType.IsNullable(), std::move(fieldNames));
	typesMap[ptr] = dartRecordType;

	const auto num_fields = recordType.NumFields();
	for (intptr_t i = 0; i < num_fields; i++) {
		auto abTypePtr = recordType.FieldTypeAt(i);
		dartRecordType->fieldTypes.push_back(FindOrAdd(abTypePtr));
	}

	return dartRecordType;
}

DartTypeParameter* DartTypeDb::FindOrAdd(dart::TypeParameterPtr typeParamPtr)
{
	auto ptr = (intptr_t)typeParamPtr;
	if (typesMap.contains(ptr)) {
		return typesMap[ptr]->AsTypeParameter();
	}

	const auto& typeParam = dart::TypeParameter::Handle(typeParamPtr);
	// Add it to DB first. the bound might be many recursive calls
	auto dartTypeParam = new DartTypeParameter(typeParam.IsNullable(), (uint16_t)typeParam.base(), (uint16_t)typeParam.index(), typeParam.IsClassTypeParameter());
	typesMap[ptr] = dartTypeParam;

	// in Dart 3.5, owner.ptr() might be NULL (zero value)
	// code in TypeParameter::bound() is changed between Dart version, do NOT copy it to here
	//   only add the edge case here
	if ((intptr_t)typeParamPtr.untag()->owner() == 0 || (intptr_t)typeParam.parameterized_class() == 0)
		dartTypeParam->bound = FindOrAdd(dart::Isolate::Current()->group()->object_store()->nullable_object_type());
	else
		dartTypeParam->bound = FindOrAdd(typeParam.bound());

	return dartTypeParam;
}

DartFunctionType* DartTypeDb::FindOrAdd(dart::FunctionTypePtr fnTypePtr)
{
	auto ptr = (intptr_t)fnTypePtr;
	if (typesMap.contains(ptr)) {
		return typesMap[ptr]->AsFunctionType();
	}

	const auto& fnType = dart::FunctionType::Handle(fnTypePtr);

	// handle function type parameters
	std::vector<DartTypeParameter*> typeParams;
	std::vector<std::string> typeParamNames;
	if (fnType.NumTypeParameters() != 0) {
		const auto& type_params = dart::TypeParameters::Handle(fnType.type_parameters());
		RELEASE_ASSERT(!type_params.IsNull());
		const intptr_t num_type_params = type_params.Length();
		const intptr_t base = fnType.NumParentTypeArguments();
		const bool kIsClassTypeParameter = false;
		for (intptr_t i = 0; i < num_type_params; i++) {
			auto dartTypeParam = new DartTypeParameter(false, (uint16_t)base, (uint16_t)(base + i), kIsClassTypeParameter);
			dartTypeParam->bound = FindOrAdd(type_params.BoundAt(i));
			typeParamNames.push_back(TypeParameterName(type_params, i));
			// Note: there might be defaults to

			typeParams.push_back(dartTypeParam);
		}
	}

	// Add it to DB first. the bound might be many recursive calls
	auto dartFnType = new DartFunctionType(fnType.IsNullable(), fnType.num_implicit_parameters() != 0, fnType.HasOptionalNamedParameters(), std::move(typeParams));
	dartFnType->typeParamNames = std::move(typeParamNames);
	typesMap[ptr] = dartFnType;

	dartFnType->resultType = FindOrAdd(fnType.result_type());

	const auto num_fixed_params = fnType.num_fixed_parameters();
	dartFnType->params.reserve(num_fixed_params);
	for (auto i = 0; i < num_fixed_params; i++) {
		dartFnType->params.emplace_back("", FindOrAdd(fnType.ParameterTypeAt(i)));
	}

	const auto num_opt_params = fnType.NumOptionalParameters();
	if (num_opt_params > 0) {
		dartFnType->optionalParams.reserve(num_opt_params);
		const auto num_params = num_fixed_params + num_opt_params;
		auto& name = dart::String::Handle();
		const char* tmp = "";
		for (auto i = num_fixed_params; i < num_params; i++) {
			//dartFnType->params[i].type = FindOrAdd(fnType.ParameterTypeAt(i));
			//dartFnType->params[i].name = name.ToCString();
			if (dartFnType->hasNamedParam) {
				name = fnType.ParameterNameAt(i);
				tmp = name.ToCString();
			}
			dartFnType->optionalParams.emplace_back(tmp, FindOrAdd(fnType.ParameterTypeAt(i)), fnType.IsRequiredAt(i));
		}
	}

	return dartFnType;
}

DartAbstractType* DartTypeDb::FindOrAdd(dart::AbstractTypePtr abTypePtr)
{
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	// A null slot in a type context (e.g. an unfilled type argument) means "dynamic".
	// In Dart 3.13 this shows up where older versions stored an explicit dynamic Type.
	if ((intptr_t)abTypePtr == (intptr_t)dart::Object::null()) {
		return FindOrAdd(dart::Type::DynamicType());
	}
#endif

	switch (abTypePtr.GetClassId()) {
	case dart::kTypeCid:
		return FindOrAdd(dart::Type::RawCast(abTypePtr));
	case dart::kRecordTypeCid:
		return FindOrAdd(dart::RecordType::RawCast(abTypePtr));
	case dart::kTypeParameterCid:
		return FindOrAdd(dart::TypeParameter::RawCast(abTypePtr));
	case dart::kFunctionTypeCid:
		return FindOrAdd(dart::FunctionType::RawCast(abTypePtr));
	}
	//return nullptr;
	const auto _cid = abTypePtr.GetClassId();
	const auto& _cls = dart::Class::Handle(dart::IsolateGroup::Current()->class_table()->At(_cid));
	FATAL("Invalid abstract type (cid %d, class %s)", (int)_cid, _cls.ScrubbedNameCString());
}

const DartTypeArguments* DartTypeDb::FindOrAdd(dart::TypeArgumentsPtr typeArgsPtr)
{
	if ((intptr_t)typeArgsPtr == (intptr_t)dart::Object::null()) {
		return &DartTypeArguments::Null;
	}

	auto ptr = (intptr_t)typeArgsPtr;
	if (typeArgsMap.contains(ptr)) {
		return typeArgsMap[ptr];
	}

	auto& typeArgs = dart::TypeArguments::Handle(typeArgsPtr);
	const auto typeArgsLen = typeArgs.Length();
	std::vector<DartAbstractType*> args(typeArgsLen);

	// Add it to DB first. the bound might be many recursive calls
	auto dartTypeArgs = new DartTypeArguments(std::move(args));
	typeArgsMap[ptr] = dartTypeArgs;

	for (auto i = 0; i < typeArgsLen; i++) {
		const auto abTypePtr = typeArgs.TypeAt(i);
		dartTypeArgs->args[i] = FindOrAdd(abTypePtr);
	}

	return dartTypeArgs;
}

DartType* DartTypeDb::FindOrAdd(DartClass& dartCls, const dart::TypeArgumentsPtr typeArgsPtr)
{
	auto args = FindOrAdd(typeArgsPtr);
	auto& types = typesByCid[dartCls.Id()];
	// we want to find same type args
	// so different pointer means another type
	DartType* dartType;
	auto it = std::find_if(types.begin(), types.end(), [&args](const DartType* dtype) {
		return dtype->args == args;
	});
	if (it == types.end()) {
		dartType = new DartType{ false, dartCls, args };
		types.push_back(dartType);
	}
	else {
		dartType = *it;
	}

	return dartType;
}

DartType* DartTypeDb::FindOrAdd(DartClass& dartCls, const dart::Instance& inst)
{
	if (dartCls.NumTypeParameters() == 0) {
		// this class cannot be parameterized
		return dartCls.DeclarationType();
	}

	// the instance always has type arguments because the class can be parameterized
	return FindOrAdd(dartCls, inst.GetTypeArguments());
}


DartType* DartTypeDb::FindOrAdd(uint32_t cid, const DartTypeArguments* typeArgs)
{
	for (auto type : typesByCid[cid]) {
		if (type->args == typeArgs)
			return type;
	}
	auto dartType = new DartType{ false, *classes[cid], typeArgs };
	typesByCid[cid].push_back(dartType);
	return dartType;
}

DartType* DartTypeDb::Get(uint32_t cid)
{
	auto dartCls = classes[cid];
	ASSERT(dartCls->NumTypeParameters() == 0);
	return dartCls->DeclarationType();
}

DartType* DartTypeDb::GetNullable(uint32_t cid)
{
	auto& types = typesByCid[cid];
	const auto known = std::ranges::find_if(types, [](const DartType* type) { return type->IsNullable() && type->args->Length() == 0; });
	return known != types.end() ? *known : types.emplace_back(new DartType{ true, *classes[cid], &DartTypeArguments::Null });
}

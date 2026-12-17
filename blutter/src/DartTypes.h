#pragma once
#include <optional>
#include <set>

// forward declaration
class DartClass;
class DartType;
// RecordType is added in Dart 3.0
#ifdef HAS_RECORD_TYPE
class DartRecordType;
#endif
// TypeRef is removed in Dart 3.1
#ifdef HAS_TYPE_REF
class DartTypeRef;
#endif
class DartTypeParameter;
class DartFunctionType;
class DartTypeDb;

// The type parameters that the code a type is written in can name: those of cls, the class of that code,
// or of no class when the code can go in any class, and functionTypeParams, the names of the type parameters of
// the function the code is in and of the functions around it, by the index the VM gives them, which counts those
// of the functions around it first. An empty name is one of a type parameter the code can't name.
struct DartTypeScope {
	const DartClass* cls{ nullptr };
	std::vector<std::string> functionTypeParams;
	// The class whose type parameters give those of cls their names, when not cls itself.
	const DartClass* classWithNames{ nullptr };
};

// Returns the name that dart/ gives a type parameter, which is `is_` when the obfuscator named it `is`.
std::string TypeParameterName(const dart::TypeParameters& typeParams, intptr_t index);

class DartAbstractType {
public:
	enum Kind : uint8_t {
		TypeParam = 1,
		Type,
#ifdef HAS_RECORD_TYPE
		RecordType,
#endif
#ifdef HAS_TYPE_REF
		TypeRef,  // it is ref to Type, use it when self reference
#endif
		FunctionType,
	};

	explicit DartAbstractType(Kind kind, bool nullable) : kind(kind), nullable(nullable) {}
	DartAbstractType() = delete;

	bool IsNullable() const { return nullable; }

	virtual std::string ToString() const = 0;
	// Returns the type in Dart's syntax, such as `JniResult Function(Pointer<Void>, Pointer<jmethodID_>)`
	// for the jni_flutter package's field `JniFlutterPlugin._get$applicationContext`.
	// A type parameter in scope is written by its name, such as `T` in `late T _state;` of the refena package's `BaseNotifier<T>`.
	// Returns nothing for a type with any other type parameter in it, which code there can't name,
	// and for a type with a TypeRef in it, which older Dart versions use where a type refers to itself.
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const = 0;
	// Returns the classes the type is made of, such as `List` and `SendingTask` for LocalSend's `List<SendingTask>?`.
	virtual std::set<const DartClass*> NamedClasses() const = 0;

	bool IsType() const { return kind == Kind::Type; }
	bool IsTypeParameter() const { return kind == Kind::TypeParam; }

	DartType* AsType() {
		ASSERT(kind == Type);
		return reinterpret_cast<DartType*>(this);
	}
#ifdef HAS_RECORD_TYPE
	DartRecordType* AsRecordType() {
		ASSERT(kind == RecordType);
		return reinterpret_cast<DartRecordType*>(this);
	}
#endif
#ifdef HAS_TYPE_REF
	DartTypeRef* AsTypeRef() {
		ASSERT(kind == TypeRef);
		return reinterpret_cast<DartTypeRef*>(this);
	}
#endif
	DartTypeParameter* AsTypeParameter() {
		ASSERT(kind == TypeParam);
		return reinterpret_cast<DartTypeParameter*>(this);
	}
	DartFunctionType* AsFunctionType() {
		ASSERT(kind == FunctionType);
		return reinterpret_cast<DartFunctionType*>(this);
	}

protected:
	Kind kind;
	bool nullable;
};

class DartTypeArguments {
public:
	explicit DartTypeArguments(std::vector<DartAbstractType*> args) : args(std::move(args)) {}
	explicit DartTypeArguments() {}

	std::string SubvectorName(int from_index, int len) const;
	std::string ToString() const { return args.empty() ? std::string() : SubvectorName(0, (int)args.size()); }
	size_t Length() const { return args.size(); }
	const DartAbstractType& At(size_t i) const { return *args[i]; }
	// Returns the type arguments in Dart's syntax, such as `<String, int>`, or nothing when Dart can't write one of them.
	std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	std::set<const DartClass*> NamedClasses() const;

	static const DartTypeArguments Null;

protected:
	std::vector<DartAbstractType*> args;

	friend class DartTypeDb;
};

class DartType : public DartAbstractType
{
public:
	DartType() = delete;
	const DartTypeArguments& Arguments() const { return *args; }
	const DartClass& Class() const { return cls; }

	virtual std::string ToString() const;
	std::string ToString(bool showTypeArgs) const;
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	virtual std::set<const DartClass*> NamedClasses() const;

protected:
	explicit DartType(bool nullable, DartClass& cls, const DartTypeArguments* args) : DartAbstractType(Kind::Type, nullable), cls(cls), args(args) {}
	// incomplete initialization. we need it to prevent infinite loop when creating a new type
	//explicit DartType(bool nullable, DartClass& cls) : DartAbstractType(Kind::Type, nullable), cls(cls), args(nullptr) {}

	DartClass& cls;
	const DartTypeArguments* args;

	friend class DartTypeDb;
	friend class DartApp;
};

#ifdef HAS_RECORD_TYPE
class DartRecordType : public DartAbstractType
{
public:
	DartRecordType() = delete;

	virtual std::string ToString() const;
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	virtual std::set<const DartClass*> NamedClasses() const;

protected:
	// incomplete initialization. we need it to prevent infinite loop when creating a new type
	explicit DartRecordType(bool nullable, std::vector<std::string> fieldNames) : DartAbstractType(Kind::RecordType, nullable), fieldNames(std::move(fieldNames)) {}

	std::vector<DartAbstractType*> fieldTypes;
	std::vector<std::string> fieldNames;

	friend class DartTypeDb;
};
#endif

#ifdef HAS_TYPE_REF
class DartTypeRef : public DartAbstractType
{
public:
	DartTypeRef() = delete;

	virtual std::string ToString() const;
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	virtual std::set<const DartClass*> NamedClasses() const;

protected:
	// incomplete initialization. we need it to prevent infinite loop when creating a new type
	explicit DartTypeRef(DartType& type) : DartAbstractType(Kind::TypeRef, false), type(type) {}

	DartType& type;

	friend class DartTypeDb;
};
#endif

class DartTypeParameter : public DartAbstractType {
public:
	DartTypeParameter() = delete;

	virtual std::string ToString() const;
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	virtual std::set<const DartClass*> NamedClasses() const;

protected:
	// incomplete initialization. we need it to prevent infinite loop when creating a new type
	explicit DartTypeParameter(bool nullable, uint16_t base, uint16_t index, bool isClassTypeParam)
		: DartAbstractType(Kind::TypeParam, nullable), base(base), index(index), isClassTypeParam(isClassTypeParam), bound(nullptr) {}

	// in UntaggedTypeParameter, base and index use uint16_t
	uint16_t base;
	uint16_t index;
	bool isClassTypeParam;
	DartAbstractType* bound;

	friend class DartTypeDb;
	friend class DartFunctionType;
};

class DartFunctionType : public DartAbstractType {
public:
	DartFunctionType() = delete;

	virtual std::string ToString() const;
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const;
	virtual std::set<const DartClass*> NamedClasses() const;

	// Note: positional parameter names are removed in AOT
	struct Parameter {
		Parameter(std::string name, DartAbstractType* type) : name(std::move(name)), type(type) {}

		std::string name;
		DartAbstractType* type;
	};
	struct OptionalParameter : public Parameter {
		OptionalParameter(std::string name, DartAbstractType* type, void* defaultValue, bool isRequired)
			: Parameter(std::move(name), type), defaultValue(defaultValue), isRequired(isRequired) {}

		// Note: parameter default value is compiled into ObjectPool and code
		void* defaultValue;
		// Whether it is a named parameter marked `required`.
		bool isRequired;
	};

protected:
	// incomplete initialization. we need it to prevent infinite loop when creating a new type
	explicit DartFunctionType(bool nullable, bool hasImplicitParam, bool hasNamedParam, std::vector<DartTypeParameter*> typeParams)
		: DartAbstractType(Kind::FunctionType, nullable), hasImplicitParam(hasImplicitParam), hasNamedParam(hasNamedParam), resultType(nullptr), typeParams(std::move(typeParams)) {}

	bool hasImplicitParam; // this paramter for object method (so can be only 0 or 1)
	// Function parameter cannot contain both optional positional parameters and optional named parameters
	// if hasNamedParam is true, optionalParams are named pareters, else positional parameters
	bool hasNamedParam;

	std::vector<DartTypeParameter*> typeParams; // function type parameters in "<>"
	std::vector<std::string> typeParamNames;
	DartAbstractType *resultType; // function return type

	std::vector<Parameter> params; // fixed function parameters
	std::vector<OptionalParameter> optionalParams; // function parameters in "[]" or "{}"

	friend class DartTypeDb;
};

class DartTypeDb {
public:
	//~DartTypeDb();

	DartType* Get(uint32_t cid);

	DartType* FindOrAdd(dart::TypePtr typePtr);
#ifdef HAS_RECORD_TYPE
	DartRecordType* FindOrAdd(dart::RecordTypePtr recordTypePtr);
#endif
	DartTypeParameter* FindOrAdd(dart::TypeParameterPtr typeParamPtr);
	DartFunctionType* FindOrAdd(dart::FunctionTypePtr fnTypePtr);
	DartAbstractType* FindOrAdd(dart::AbstractTypePtr abTypePtr);

	const DartTypeArguments* FindOrAdd(dart::TypeArgumentsPtr typeArgsPtr);

	DartType* FindOrAdd(DartClass& dartCls, const dart::TypeArgumentsPtr typeArgsPtr);
	DartType* FindOrAdd(DartClass& dartCls, const dart::Instance& inst);
	DartType* FindOrAdd(uint32_t cid, const DartTypeArguments* typeArgs);

protected:
	DartTypeDb(std::vector<DartClass*>& classes) : classes(classes) { typesByCid.resize(classes.size()); }

	std::unordered_map<intptr_t, DartAbstractType*> typesMap; // map dart ptr to the type
	std::vector<std::vector<DartType*>> typesByCid;
	
	// Normally, type arguments are all read-only. no duplicated type arguments in Dart snapshot
	// cache it here for quick lookup
	std::unordered_map<intptr_t, DartTypeArguments*> typeArgsMap;

	std::vector<DartClass*>& classes;

	friend class DartApp;
};

#pragma once
#include <functional>
#include <optional>
#include <set>

// forward declaration
class DartClass;
class DartType;
class DartRecordType;
class DartTypeParameter;
class DartFunctionType;
class DartTypeArguments;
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
	// Whether to name the type parameters of an unknown class by their position, such as `X0` for its first one.
	bool namesByIndex{ false };
	// Whether to write a function's type parameter without a name by its position, such as `Y0` for the first one.
	bool functionNamesByIndex{ false };
	// Whether the positions in classes also count the type arguments of superclasses, which an object has before its own.
	bool positionsCountSuperclasses{ false };
	// What to write for the type parameters of a class, such as `String` for `T`, or `List<E>` with the `E` of cls.
	const DartTypeArguments* classTypeArguments{ nullptr };
	// Returns the name the code uses for a class, unless that only depends on which library the code is in.
	std::function<std::string(const DartClass&)> className{};
	// Whether functionTypeParams can't be written, but still hide type parameters of cls with the same name.
	bool functionTypeParamsOnlyHide{ false };
	// Whether to write a supertype without the type parameters of classes, such as `List<dynamic>` for `List<T>`.
	bool writesSupertype{ false };

	std::string NameOf(const DartClass& named) const;
};

// Returns the name that dart/ gives a type parameter, which is `is_` when the obfuscator named it `is`.
std::string TypeParameterName(const dart::TypeParameters& typeParams, intptr_t index);

class DartAbstractType {
public:
	enum Kind : uint8_t {
		TypeParam = 1,
		Type,
		RecordType,
		FunctionType,
	};

	explicit DartAbstractType(Kind kind, bool nullable) : kind(kind), nullable(nullable) {}
	DartAbstractType() = delete;

	bool IsNullable() const { return nullable; }

	virtual std::string ToString() const = 0;
	// Returns the type in Dart's syntax, such as `JniResult Function(Pointer<Void>, Pointer<jmethodID_>)`
	// for the jni_flutter package's field `JniFlutterPlugin._get$applicationContext`.
	// A type parameter in scope is written by its name, such as `T` in `late T _state;` of the refena package's `BaseNotifier<T>`.
	// Returns nothing for a type with any other type parameter in it, which code there can't name.
	virtual std::optional<std::string> ToDartSyntax(const DartTypeScope& scope) const = 0;
	// Returns the classes the type is made of, such as `List` and `SendingTask` for LocalSend's `List<SendingTask>?`.
	virtual std::set<const DartClass*> NamedClasses() const = 0;

	bool IsType() const { return kind == Kind::Type; }
	bool IsTypeParameter() const { return kind == Kind::TypeParam; }
	bool IsRecordType() const { return kind == Kind::RecordType; }

	DartType* AsType() {
		ASSERT(kind == Type);
		return reinterpret_cast<DartType*>(this);
	}
	DartRecordType* AsRecordType() {
		ASSERT(kind == RecordType);
		return reinterpret_cast<DartRecordType*>(this);
	}
	DartTypeParameter* AsTypeParameter() {
		ASSERT(kind == TypeParam);
		return reinterpret_cast<DartTypeParameter*>(this);
	}
	const DartTypeParameter* AsTypeParameter() const {
		ASSERT(kind == TypeParam);
		return reinterpret_cast<const DartTypeParameter*>(this);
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

	std::string SubvectorName(int len) const;
	std::string ToString() const { return args.empty() ? std::string() : SubvectorName((int)args.size()); }
	size_t Length() const { return args.size(); }
	const DartAbstractType& At(size_t index) const { return *args.at(index); }
	DartTypeArguments Sublist(size_t first, size_t count) const { return DartTypeArguments({ args.begin() + first, args.begin() + first + count }); }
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
};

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

class DartTypeParameter : public DartAbstractType {
public:
	DartTypeParameter() = delete;

	bool IsOfClass() const { return isClassTypeParam; }
	size_t Index() const { return index; }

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
		OptionalParameter(std::string name, DartAbstractType* type, bool isRequired)
			: Parameter(std::move(name), type), isRequired(isRequired) {}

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
	DartType* GetNullable(uint32_t cid);

	DartType* FindOrAdd(dart::TypePtr typePtr);
	DartRecordType* FindOrAdd(dart::RecordTypePtr recordTypePtr);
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

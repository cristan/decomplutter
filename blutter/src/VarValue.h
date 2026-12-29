#pragma once
#include "DartClass.h"
#include "DartStub.h"
#include "DeferredImport.h"
#include "Util.h"
#include "Disassembler.h"
#include <optional>

struct VarStorage {
	enum Kind : int32_t {
		Register = 0,
		Pool, // object in pool
		Immediate,
		SmallImm, // array/object offset
		Uninit,
	};
	VarStorage(A64::Register reg) : kind{ Register }, reg{ reg } {}
	VarStorage(Kind kind) : kind{ kind }, offset{ 0 } {}
	VarStorage(Kind kind, int val) : kind{ kind }, offset{ val } {}

	static VarStorage NewPool(int offset) { return VarStorage(Pool, offset); }
	static VarStorage NewImmediate() { return VarStorage(Immediate); }
	static VarStorage NewSmallImm(int val) { return VarStorage(SmallImm, val); }

	bool IsImmediate() const { return kind == Immediate; }

	std::string Name();

	Kind kind;
	union {
		A64::Register reg;
		int offset; // offset of Pool, Offset
	};
};

using ValueType = int32_t;

struct VarParam;
struct VarValue {
	// use Dart class id to determine what the variable type is
	// custom type use negative value
	enum CustomTypeId : int32_t {
		Expression = -1000,
		NativeInt,
		Parameter, // call parameter (argument)
		ArgsDesc,
		// it will a number of passing named parameter. no use after loading all named parameters but some function stores it into stack without use.
		// so, we need it to suppress an error about use without define.
		CurrNumNameParam,
		Collection,
	};

	VarValue(ValueType typeId, bool hasValue = false) : typeId(typeId), hasValue(hasValue) {}
	//VarValue() : kind(Unknown), hasValue(false) {}
	virtual ~VarValue() {}
	//virtual std::string ToString() = 0;
	virtual std::string ToString() const { return "unknown"; }
	bool HasValue() const { return hasValue; }
	ValueType RawTypeId() const { return typeId; }

	// Returns null unless this is a VarCollection or VarInstance.
	virtual dart::InstancePtr Instance() const { return dart::Instance::null(); }

	VarParam* AsParam() {
		ASSERT(typeId == Parameter);
		return reinterpret_cast<VarParam*>(this);
	}

	ValueType typeId;
	bool hasValue;
};

struct VarNull : public VarValue {
	explicit VarNull(std::optional<std::string> typeCheckedValueName = std::nullopt) : VarValue(dart::kNullCid, true), typeCheckedValueName(std::move(typeCheckedValueName)) {}
	virtual std::string ToString() const {
		return "Null";
	}

	// When this is the cache of a type check, the name the TypeError it throws gives the value it checks,
	// such as a parameter's or field's name, " in type cast" for a cast, or empty. Nothing when this isn't such a cache.
	std::optional<std::string> typeCheckedValueName;
};

struct VarBoolean : public VarValue {
	explicit VarBoolean(bool val) : VarValue(dart::kBoolCid, true), val(val) {}
	virtual std::string ToString() const { return val ? "true" : "false"; }

	bool val;
};

struct VarInteger : public VarValue {
	// int type is same as type in VarValue
	// Note: VarInteger = unknown integer type (maybe native, smi, mint)
	explicit VarInteger(int64_t val, ValueType intTypeId) : VarValue(dart::kIntegerCid, true), intTypeId(intTypeId), val(val) {}
	virtual std::string ToString() const { return std::to_string(Value()); }
	int64_t Value() const { return (intTypeId == dart::kSmiCid) ? val >> dart::kSmiTagSize : val; }

	ValueType intTypeId;
	int64_t val;
};

// Returns the int that the code loads as an immediate, or nothing for another constant.
std::optional<int64_t> Immediate(const VarValue* constant);

// Returns nothing when the constant is null or isn't a list.
std::optional<int64_t> LengthOfConstantList(const VarValue* constant);

struct VarDouble : public VarValue {
	explicit VarDouble(double val) : VarValue(dart::kDoubleCid, true), val(val) {}
	virtual std::string ToString() const;

	double val;
};

struct VarString : public VarValue {
	explicit VarString(std::string str) : VarValue(dart::kStringCid, true), str(std::move(str)) {}
	virtual std::string ToString() const { return Util::UnescapeWithQuote(str); }

	std::string str;
};

struct VarFunctionCode : public VarValue {
	explicit VarFunctionCode(DartFnBase& fn) : VarValue(dart::kFunctionCid, true), fn(fn) {}
	virtual std::string ToString() const { return fn.FullName(); }

	DartFnBase& fn;
};

// A Function object, which code loads to create a closure.
struct VarFunctionObject : public VarValue {
	VarFunctionObject(const DartFnBase* fn, const DartFunction* tornOffCode, std::string text) : VarValue(dart::kFunctionCid, true), fn(fn), tornOffCode(tornOffCode), text(std::move(text)) {}
	virtual std::string ToString() const { return text; }

	const DartFnBase* fn;
	// For the tear-off of an instance method: that method or, when only the tear-off has code of its own, the tear-off. Null otherwise.
	const DartFunction* tornOffCode;
	std::string text;
};

// A Closure object that the code loads as a constant, such as a constructor's tear-off.
struct VarClosure : public VarValue {
	VarClosure(DartFunction* declaration, std::string topLevelName, size_t typeArgumentCount, std::unique_ptr<VarValue> typeArguments, std::string text) : VarValue(dart::kClosureCid, true),
		declaration(declaration), topLevelName(std::move(topLevelName)), typeArgumentCount(typeArgumentCount), typeArguments(std::move(typeArguments)), text(std::move(text)) {}
	virtual std::string ToString() const { return text; }

	// The function dart/ declares for the torn-off one: that one or, when only the tear-off has code of its own, the tear-off.
	// Null when dart/ declares neither.
	DartFunction* declaration;
	std::string topLevelName;
	size_t typeArgumentCount;
	// Such as `<int>` for `identity<int>`.
	std::unique_ptr<VarValue> typeArguments;
	std::string text;
};

struct VarField : public VarValue {
	explicit VarField(DartField& field) : VarValue(dart::kFieldCid, true), field(field) {}
	virtual std::string ToString() const { return field.Name(); }

	DartField& field;
};

struct VarExpression : public VarValue {
	explicit VarExpression(std::string txt) : VarValue(Expression, false), txt(std::move(txt)) {}
	virtual std::string ToString() const { return txt; }

	std::string txt;
};

struct VarDeferredImport : public VarValue {
	explicit VarDeferredImport(DeferredImport import) : VarValue(dart::kLibraryPrefixCid, true), import(std::move(import)) {}
	virtual std::string ToString() const { return import.prefix; }

	DeferredImport import;
};

struct VarArray : public VarValue {
	explicit VarArray(dart::ArrayPtr ptr) : VarValue(dart::kArrayCid, true), ptr(ptr) {}
	virtual std::string ToString() const;

	dart::ArrayPtr ptr;
};

struct VarUnlinkedCall : public VarValue {
	explicit VarUnlinkedCall(DartStub& stub) : VarValue(dart::kUnlinkedCallCid, true), stub(stub) {}
	virtual std::string ToString() const { return std::format("UnlinkedCall_{:#x}", stub.Address()); }

	DartStub& stub;
};

// A const list, map, set or record, like `const <String, String>{"Accept": "*/*"}`.
struct VarCollection : public VarValue {
	VarCollection(dart::InstancePtr collection, std::string commentText) : VarValue(Collection, true), collection(collection), commentText(std::move(commentText)) {}
	virtual std::string ToString() const { return commentText; }
	virtual dart::InstancePtr Instance() const { return collection; }
	std::optional<int64_t> ListLength() const {
		const auto& object = dart::Object::Handle(collection);
		return object.IsArray() ? std::optional(dart::Array::Cast(object).Length()) : std::nullopt;
	}

	dart::InstancePtr collection;
	// Not always Dart, such as `const <int, Color>{50: Color{field_8: 1.0, ...}}`.
	std::string commentText;
};

// object instance
struct VarInstance : public VarValue {
	VarInstance(DartClass* cls, std::string enumValueName, std::string constantText, dart::InstancePtr instance)
		: VarValue(dart::kInstanceCid, true), cls(cls), enumValueName(std::move(enumValueName)), constantText(std::move(constantText)), instance(instance) {}
	// An enum value is written as Dart, such as `ThemeMode.dark`, and another constant object as its constantText.
	virtual std::string ToString() const {
		return enumValueName.empty() ? constantText : cls->Name() + "." + enumValueName;
	}
	virtual dart::InstancePtr Instance() const { return instance; }

	DartClass* cls;
	// The name of the enum value this is, or empty when it isn't one.
	std::string enumValueName;
	// Such as `Duration{field_8: 1000000}`, or empty for an enum value.
	std::string constantText;
	dart::InstancePtr instance;
	//TODO: TypeArguments;
};

struct VarType : public VarValue {
	explicit VarType(const DartType& type) : VarValue(dart::kTypeCid, true), type(type) {}
	virtual std::string ToString() const { return type.ToString(); }

	const DartType& type;
};

struct VarRecordType : public VarValue {
	explicit VarRecordType(const DartRecordType& recordType) : VarValue(dart::kRecordTypeCid, true), recordType(recordType) {}
	virtual std::string ToString() const { return recordType.ToString(); }

	const DartRecordType& recordType;
};

struct VarTypeParameter : public VarValue {
	explicit VarTypeParameter(const DartTypeParameter& typeParam) : VarValue(dart::kTypeParameterCid, true), typeParam(typeParam) {}
	virtual std::string ToString() const { return typeParam.ToString(); }

	const DartTypeParameter& typeParam;
};

struct VarFunctionType : public VarValue {
	explicit VarFunctionType(const DartFunctionType& fnType) : VarValue(dart::kFunctionTypeCid, true), fnType(fnType) {}
	virtual std::string ToString() const { return fnType.ToString(); }

	const DartFunctionType& fnType;
};

struct VarTypeArgument : public VarValue {
	explicit VarTypeArgument(const DartTypeArguments& typeArgs) : VarValue(dart::kTypeArgumentsCid, true), typeArgs(typeArgs) {}
	virtual std::string ToString() const { return typeArgs.ToString(); }

	const DartTypeArguments& typeArgs;
};

// Returns null when the constant isn't a type.
const DartAbstractType* TypeIn(const VarValue& value);

// uninitialized object in dart
struct VarSentinel : public VarValue {
	explicit VarSentinel() : VarValue(dart::kSentinelCid, false) {}
	virtual std::string ToString() const { return "Sentinel"; }
};

struct VarSubtypeTestCache : public VarValue {
	explicit VarSubtypeTestCache() : VarValue(dart::kSubtypeTestCacheCid, false) {}
	virtual std::string ToString() const { return "SubtypeTestCache"; }
};

struct VarParam : public VarValue {
	explicit VarParam(int idx) : VarValue(Parameter, false), idx(idx) {}
	int idx;
};

struct VarItem {
	explicit VarItem() : storage(VarStorage::Uninit) {}
	explicit VarItem(VarStorage storage, VarValue* val) : storage(storage), val(std::unique_ptr<VarValue>(val)) {}

	VarStorage Storage() const { return storage; }

	template <typename T, typename = std::enable_if<std::is_base_of<VarValue, T>::value>>
	T* Get() const { return reinterpret_cast<T*>(val.get()); }
	VarValue* Value() const { return val.get(); }
	std::unique_ptr<VarValue> TakeValue() { return std::move(val); }
	ValueType ValueTypeId() const { return val->RawTypeId(); }

	// TODO: more clever name or value when it is known type
	std::string Name();

	VarStorage storage;
	//VarType type;
	std::unique_ptr<VarValue> val;
};

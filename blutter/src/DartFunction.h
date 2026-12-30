#pragma once
#include "DartFnBase.h"
#include "CodeAnalyzer.h"
#include <map>
#include <optional>
#include <set>

class DartClass;
class DartApp;

struct FnParam {
	std::string name;

	explicit FnParam(std::string name) : name(std::move(name)) {}
};

struct DartFunctionSignature
{
	int NumParam() const { return params.size(); }
	int NumOptionalParam() const { return numOptionalParam; }
	std::vector<FnParam>& Params() { return params; }

	std::vector<FnParam> params;
	int numOptionalParam{ 0 };
};

// Where a call passes an argument.
struct ArgumentPlace {
	bool isOnStack;
	// The register, or the number of arguments that come before it on the stack.
	int number;

	auto operator<=>(const ArgumentPlace&) const = default;
};

class DartFunction : public DartFnBase
{
public:
	enum FunctionKind {
		NORMAL,
		CONSTRUCTOR,
		GETTER,
		SETTER,
	};
	explicit DartFunction(DartClass& cls, const dart::FunctionPtr ptr);
	// for a member that shares its code, and has the name and kind of the namesake
	explicit DartFunction(DartClass& cls, const dart::FunctionPtr namesake, const DartFunction& withSameCode, bool isNameCertain);
	// for creating naked code (only used for obfuscated app)
	explicit DartFunction(DartClass& cls, const dart::Code& code);
	// for code listed only in the instructions table, whose Code object was dropped
	explicit DartFunction(DartClass& cls, uint64_t epOffset, uint64_t sz);
	DartFunction() = delete;
	DartFunction(const DartFunction&) = delete;
	DartFunction(DartFunction&&) = delete;
	DartFunction& operator=(const DartFunction&) = delete;
	virtual ~DartFunction() {}

	DartClass& Class() const { return cls; }
	// Returns the class of the function's `this`, or null when it has none or isn't known to have one.
	DartClass* ClassOfReceiver() const;
	dart::FunctionPtr Ptr() const { return ptr; }
	bool HasFunctionObject() const { return ptr != dart::Function::null(); }
	// The app has no Code object for some functions without a `try`: then it is null, or the SDK's UnknownDartCode.
	dart::CodePtr Code() const { return codePtr; }
	FunctionKind Kind() const { return kind; }

	uint64_t PayloadAddress() const { return payload_addr; }
	uint64_t PayloadSize() const { return size; }
	uint64_t MonomorphicAddress() const { return morphic_addr; }
	bool HasMorphicCode() const { return morphic_addr != ep_addr; }

	virtual int64_t Size() const { return size > 0 ? size - (ep_addr - payload_addr) : 0; }
	virtual std::string FullName() const;
	bool IsNamed(std::string_view otherName) const { return name == otherName; }

	DartFunction* ParentFunction() const { return parent; }
	DartFunction* GetOutermostFunction() const;

	bool IsClosure() const  { return is_closure; }
	bool IsFfi() const      { return is_ffi; }
	bool IsStatic() const   { return is_static; }
	bool IsGenerativeConstructor() const { return kind == CONSTRUCTOR && !is_static; }
	bool HasOnlyReturnsWithoutValue() const;
	// Returns `async`, `async*` or `sync*`, or an empty text for other functions.
	std::string AsyncMarker() const;
	// Whether it is an instance getter of an extension, which the compiler makes a static function named like `IterableDoubleExtension|get#sum`
	// that takes the receiver as its parameter.
	bool IsExtensionInstanceGetter() const { return is_extension_instance_getter; }

	DartFunctionSignature& Signature() { return signature; }
	int NumParam() const { return signature.NumParam(); }
	int FirstParamOffset() const { return NumParam() * sizeof(void*) + sizeof(void*); }
	int NumOptionalParam() const { return signature.NumOptionalParam(); }

	void SetPayload(uint64_t payloadAddr, int64_t payloadSize) { payload_addr = payloadAddr; size = payloadSize; }

	void SetAnalyzedData(std::unique_ptr<AnalyzedFnData> data);
	AnalyzedFnData* GetAnalyzedData() { return analyzedData.get(); }
	ArgumentsInRegisters& ArgumentsFromCallers() { return *argumentsFromCallers; }
	IntEvidence& EvidenceOfReturnedInt() { return evidenceOfReturnedInt; }
	bool MayReturnBoxedDouble() const { return mayReturnBoxedDouble; }
	void SetMayReturnBoxedDouble() { mayReturnBoxedDouble = true; }
	// Returns r0, or d0 for an unboxed double, or nothing when callers read neither or both.
	std::optional<A64::Register> ResultRegister() const { return resultRegister; }
	void SetResultRegister(A64::Register reg) { resultRegister = reg; }
	// The compiler merges functions with equal code.
	// Returns those that the app still knows and that a direct call can be meant for.
	const std::vector<DartFunction*>& CallableFunctionsWithItsCode() const { return callableFunctionsWithItsCode; }
	// Returns classes whose objects run this code as a method whose name the app has lost.
	const std::set<const DartClass*>& ClassesWithLostMethod() const { return classesWithLostMethod; }
	void AddClassWithLostMethod(const DartClass& receiverClass) { classesWithLostMethod.insert(&receiverClass); }
	void SetClassOfReturnType(const DartClass* dartCls) { classOfReturnType = dartCls; }
	const DartClass* ClassOfReturnType() const { return classOfReturnType; }
	// Returns the class of every returned object or a superclass that they share.
	// Returns null when it is unknown, or when functions with this code disagree or may do so.
	const DartClass* ClassOfResult() const;
	bool MakesDirectCallOrCreatesObject() const { return makesDirectCallOrCreatesObject; }
	void AddTypePassedIn(const ArgumentPlace& place, const DartClass& type) { typesPassedIn[place].insert(&type); }
	// Returns the types of the values that calls are seen to pass there. They can pass values of other types too.
	std::set<const DartClass*> TypesPassedIn(const ArgumentPlace& place) const;
	// By register, the fields in which it puts the argument it gets there, or something made from it, in the form of SourceClass::MethodParameter::reachedFields.
	const std::map<int, std::set<std::string>>& FieldsReachedByArguments() const { return fieldsReachedByArguments; }
	void SetFieldsReachedByArguments(std::map<int, std::set<std::string>> fields) { fieldsReachedByArguments = std::move(fields); }
	int DirectCallCount() const { return directCallCount; }
	// The function that this `fn_0x...` is a copy of, if the app has its name.
	const DartFunction* NamedFunction() const { return namedFunction; }
	// For a MergedMember, the function that the app knows its code by, otherwise null.
	const DartFunction* MergedWith() const { return mergedWith; }
	bool IsNameCertain() const { return isNameCertain; }
	// Null unless the app lost this method's type and kept that of one with the same selector.
	const DartFunction* MethodWithSameTypeParameters() const { return methodWithSameTypeParameters; }
	void SetMethodWithSameTypeParameters(const DartFunction& method) { methodWithSameTypeParameters = &method; }

	// Returns the part of a constructor's name after its class, such as `of` for `List.of`, which is empty for an unnamed one.
	std::string ConstructorName() const;

	// Returns the name that dart/ gives a function without one, such as `fn_0x451e94`.
	std::string NameFromAddress() const;

	// Returns the public name that dart/ adds when another library uses a private function, or its own name when it can't have one.
	const std::string& NameInOtherLibraries() const { return publicName.empty() ? name : publicName; }
	void SetNameInOtherLibraries(const std::string& newName) { publicName = newName; }

	// Returns `null`, `true` or `false` when that is all the function does.
	std::optional<std::string> OnlyReturnedLiteral() const;
	const std::vector<const DartClass*>& OverridingClasses() const { return overridingClasses; }

	void PrintHead(std::ostream& of) const;

private:
	DartClass& cls;
	DartFunction* parent; // this value is nullptr for function. parent function/closure for a closure
	dart::FunctionPtr ptr;
	dart::CodePtr codePtr = dart::Code::null();
	FunctionKind kind;
	bool is_closure;
	bool is_ffi; // if a function is FFI, no use of is_static, is_const, is_abstract
	bool is_static;
	bool is_const;
	bool is_abstract;
	bool is_extension_instance_getter = false;
	std::vector<const DartClass*> overridingClasses;

	uint64_t payload_addr; // the start of whole function data (most of them are same as entry point)
	uint64_t morphic_addr; // Monomorphic entry point (used for check class id before normal entry point)

	DartFunctionSignature signature;
	std::unique_ptr<AnalyzedFnData> analyzedData;
	std::shared_ptr<ArgumentsInRegisters> argumentsFromCallers = std::make_shared<ArgumentsInRegisters>();
	IntEvidence evidenceOfReturnedInt;
	bool mayReturnBoxedDouble = false;
	std::optional<A64::Register> resultRegister;
	std::vector<DartFunction*> callableFunctionsWithItsCode;
	std::set<const DartClass*> classesWithLostMethod;
	const DartClass* classOfReturnType = nullptr;
	std::map<ArgumentPlace, std::set<const DartClass*>> typesPassedIn;
	std::map<int, std::set<std::string>> fieldsReachedByArguments;
	int directCallCount = 0;
	bool makesDirectCallOrCreatesObject = false;
	const DartFunction* namedFunction = nullptr;
	const DartFunction* mergedWith = nullptr;
	const DartFunction* methodWithSameTypeParameters = nullptr;
	bool isNameCertain = true;
	std::string publicName;

	friend class DartApp;
	friend class DartClass;
};

// The two parts of an extension member's name, such as `FavoriteDevicesExt` and `findDevice`.
struct ExtensionMember {
	std::string extension;
	std::string name;
};

// Returns the parts of an extension member's name, like LocalSend's `FavoriteDevicesExt.findDevice`,
// or nothing when the name has no extension, as in obfuscated apps.
// An extension without a name, which the compiler calls `_extension#0`, `_extension#1` and so on, is named `_Extension0`, `_Extension1`.
std::optional<ExtensionMember> extensionMember(const std::string& name);

// Returns whether dart/ declares a member of an extension as an instance getter, like `dynamic get ref` of refena_flutter's ContextRefExt.
// A getter can't declare type parameters, which a generic extension's members take as their own, so dart/ declares a generic extension's getter as a static method.
bool isDeclaredAsExtensionGetter(DartFunction& fn, int typeArgumentCountFromCallers);

// Returns the function itself, or its tear-off when the app lost the function's type,
// which an AOT app keeps for every closure, like `Frame Function(String)` for the stack_trace package's `Frame.parseVM`.
dart::FunctionPtr functionWithType(const dart::Function& func);

const dart::FunctionType& signatureOf(const DartFunction& fn);
const dart::FunctionType& signatureWithTypeParametersOf(const DartFunction& fn);

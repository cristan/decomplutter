#pragma once
#include "DartExpression.h"
#include "DartTypes.h"
#include "FilledArray.h"
#include "FunctionInstructions.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

struct AwaitForLoop;
struct Yield;
class BinaryOpInstr;
class CallInstr;
class ILInstr;
class InstanceOfInstr;
class LoadFieldInstr;
class TestTypeInstr;
class FunctionContexts;
class TypeCheck;

// Returns the Dart of the value that the instruction at addr reads from reg, and adds what it takes from the code to consumed.
using ValueWriter = std::function<std::optional<Expression>(uint64_t addr, A64::Register reg, Consumed& consumed)>;

// What has type arguments: an object, or a register that holds them.
struct TypeArgumentsHolder {
	RegisterRead read;
	bool isObject;

	// Returns such as `list` for an object, or `<T>` or `<arg0>` for type arguments.
	std::optional<DartText> Text(const FunctionInstructions& code, const ValueWriter& writeValue, Consumed& consumed) const;
	// Returns the value that the text mentions, or nothing for the type arguments of the function itself.
	std::vector<SsaValue*> ReadValues(const FunctionInstructions& code) const;
};

// Returns the Dart of an element of a list or map literal, or of a field of a record.
std::optional<DartText> ElementText(const FilledArray::Element& element, const ValueWriter& writeValue, Consumed& consumed);

struct ListAccess;

// Something that one or more instructions do, and that Dart writes as one expression, such as a map lookup.
class Operation {
public:
	virtual ~Operation() = default;

	// Returns its Dart, or nothing when part of it can't be written.
	virtual std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const = 0;
	// Returns the values it reads, in the order in which its Dart evaluates them.
	virtual std::vector<SsaValue*> ReadValues() const = 0;
	// Branches represented by the operation and the successor their condition selects.
	virtual std::map<uint64_t, uint64_t> ConsumedBranchTargets() const { return {}; }
	// Returns a comment on what its Dart doesn't say, such as ` /* field_c: late, not set */`.
	virtual std::string OmissionComment() const { return {}; }
	virtual std::optional<FieldsConstructorCall> CallOfFieldsConstructor() const { return std::nullopt; }
	virtual uint64_t AssemblyCommentAddr() const { return *instructionAddrs.rbegin(); }
	virtual const TypeCheck* WrittenTypeCheck() const { return nullptr; }
	// Returns whether its Dart is true when the compared values are equal, or null when its Dart doesn't replace the comparison at the address.
	virtual std::optional<bool> IsTrueWhenEqualAt(uint64_t) const { return std::nullopt; }

	// Returns the values that the code uses without reading them from the result, by the public field that holds them, such as `future` for `Completer()`.
	virtual std::map<const SsaValue*, std::string> FieldsOfResult() const { return {}; }

	uint64_t StatementAddr() const { return statementAddr; }
	SsaValue* Result() const { return result; }
	const std::string& SuggestedName() const { return suggestedName; }
	const std::set<uint64_t>& InstructionAddrs() const { return instructionAddrs; }

protected:
	Operation(std::set<uint64_t> instructionAddrs, uint64_t statementAddr, SsaValue* result, std::string suggestedName)
		: instructionAddrs(std::move(instructionAddrs)), statementAddr(statementAddr), result(result), suggestedName(std::move(suggestedName)) {}

private:
	std::set<uint64_t> instructionAddrs;
	// The address of the one of its instructions where its Dart is written.
	uint64_t statementAddr;
	SsaValue* result;
	// The name to suggest for the variable that holds the result.
	std::string suggestedName;
};

// A type that the code checks a value against or uses as a value.
class CheckedType {
public:
	static std::optional<CheckedType> At(const FunctionInstructions& code, uint64_t checkAddr, const DartAbstractType& type, FunctionContexts& contexts);

	std::optional<DartText> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	// Returns for example `List<dynamic> /* List<X0> of arg0 */`, since Dart has no name for the type parameter of another object.
	std::optional<DartText> WriteSupertype(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	std::vector<SsaValue*> ReadValues() const { return holder ? holder->ReadValues(code) : std::vector<SsaValue*>{}; }
	const DartAbstractType& Type() const { return type; }
	// Returns null when the type arguments aren't read from a field, or when no comment must name where they come from.
	const SsaValue* LoadedTypeArguments() const { return loadedTypeArguments; }
	// Returns the instructions that are written as part of the type.
	const std::set<uint64_t>& TypeArgumentAddrs() const { return typeArgumentAddrs; }
	// Returns null when the type arguments are of the function or of `this`, or when they are only in a register.
	const SsaValue* ObjectWithTypeArguments() const { return holder && holder->isObject ? code.ValueOf(holder->read) : nullptr; }

private:
	CheckedType(const FunctionInstructions& code, const DartAbstractType& type, DartTypeScope scope, std::set<uint64_t> typeArgumentAddrs, const SsaValue* loadedTypeArguments, std::optional<TypeArgumentsHolder> holder)
		: code(code), type(type), scope(std::move(scope)), typeArgumentAddrs(std::move(typeArgumentAddrs)), loadedTypeArguments(loadedTypeArguments), holder(holder) {}

	const FunctionInstructions& code;
	const DartAbstractType& type;
	DartTypeScope scope;
	std::set<uint64_t> typeArgumentAddrs;
	const SsaValue* loadedTypeArguments;
	// Set when a comment must name where the type arguments come from.
	std::optional<TypeArgumentsHolder> holder;

	std::string textIn(DartTypeScope typeScope, const ClassNameWriter& writeClassName, Consumed& consumed) const;
};

// A type check of an `as`, or one that Dart does itself for a covariant parameter or a `dynamic` value.
class TypeCheck : public Operation {
public:
	TypeCheck(const TestTypeInstr* test, SsaValue* value, const CheckedType& type, const std::set<uint64_t>& instructionAddrs, uint64_t statementAddr);

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override;
	std::vector<SsaValue*> ReadValues() const override;
	const TypeCheck* WrittenTypeCheck() const override { return this; }

	const TestTypeInstr* Test() const { return test; }
	SsaValue* Value() const { return value; }
	bool ChecksElementTypeOf(const SsaValue* list) const;
	bool ChecksTypeArgumentOfCallThatReturned(const FunctionInstructions& code, const SsaValue* list) const;
	// Returns the name that the check gives the value, or otherName when that isn't a name Dart can use.
	std::string NameOr(const std::string& otherName) const;
	std::optional<DartText> TypeText(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const { return type.WriteSupertype(writeValue, writeClassName, consumed); }
	std::optional<DartText> Cast(const Expression& valueText, const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const;
	bool IsForDouble() const;

private:
	const TestTypeInstr* test;
	SsaValue* value;
	CheckedType type;
};

// The operations found in a function.
class Operations {
public:
	void Add(std::unique_ptr<Operation> operation);
	// Returns the operations that none of the instructions at the addresses are part of.
	Operations Without(const std::set<uint64_t>& instructionAddrs) const;
	// Returns the operation that is written at the address, or null.
	const Operation* WrittenAt(uint64_t addr) const;
	// Returns an operation that the instruction at the address is part of, or null.
	const Operation* Containing(uint64_t addr) const;
	// Several reads of a growable list's elements can share the load of its array.
	std::vector<const Operation*> AllContaining(uint64_t addr) const;
	// Returns the first check of the value's type, or null.
	const TypeCheck* TypeCheckOf(const SsaValue* value) const;
	// Returns the operation whose result holds the value in a public field, or null.
	const Operation* CreatingObjectHolding(const SsaValue* value) const;
	// Returns the values that public fields of an operation's result hold.
	std::vector<const SsaValue*> ValuesHeldBy(const SsaValue* result) const;
	std::vector<FieldsConstructorCall> FieldsConstructorCalls() const;

private:
	std::unordered_multimap<uint64_t, std::shared_ptr<const Operation>> operationsOfInstruction;
	std::unordered_map<const SsaValue*, std::shared_ptr<const Operation>> operationCheckingValue;
	std::map<const SsaValue*, std::shared_ptr<const Operation>> operationCreatingObjectHolding;
};

// Returns the map lookup that the call is part of, such as `AppConfig.config["theme"]`,
// or null when the call isn't of `_getValueOrData`, or when the code after it doesn't replace the map's `_data` with null.
std::unique_ptr<Operation> FindMapLookup(const FunctionInstructions& code, CallInstr* call);

// Returns the creation of the object that the instruction allocates, such as `AnyhowException(field_8: sse_decode_StringResult)`,
// or null when that can't be written as one expression.
std::unique_ptr<Operation> FindObjectCreation(const FunctionInstructions& code, ILInstr* il, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Returns null unless the call creates a map literal with known entries.
// Dart passes Map._fromLiteral the type arguments and an array of keys and values.
std::unique_ptr<Operation> FindMapLiteral(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts);

// Returns null when the call creates no record, or when the function sets its fields after using it.
std::unique_ptr<Operation> FindRecordCreation(const FunctionInstructions& code, CallInstr* call);

// Returns the inlined constructor or getter of Flutter or the Dart SDK that creates the object that `call` allocates, such as `File(path)`, or null.
std::unique_ptr<Operation> FindInlinedMemberCall(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Returns the inlined public member of the Dart SDK that ends in the private call, such as `map[key] = value` for `_set`, or null.
std::unique_ptr<Operation> FindInlinedMemberEndingIn(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Returns the inlined public member of the Dart SDK that reads the element of a private call's result, such as `date.year`, or null.
std::unique_ptr<Operation> FindInlinedMemberReading(const FunctionInstructions& code, const ListAccess& access, uint64_t statementAddr, SsaValue* element, const std::set<uint64_t>& instructionAddrs,
	const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Returns the list literal that the call creates, such as `<String>["-Command", script]` or `<String>[]`,
// or null when the call doesn't create a list, or when its elements aren't known.
// Operations, such as an inlined `add`, may also read the array if their Dart doesn't.
std::unique_ptr<Operation> FindListLiteral(const FunctionInstructions& code, CallInstr* call, const Operations& operations, FunctionContexts& contexts);

// Returns the creation of typed data or of a list filled with null, such as `Float64List(16)`,
// or null when that can't be written.
std::unique_ptr<Operation> FindListCreation(const FunctionInstructions& code, CallInstr* call, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Finds the creation of an empty map or set, which the compiler inlines.
// Returns null for other calls.
std::unique_ptr<Operation> FindEmptyMapOrSet(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts);

// Returns the string interpolation that the call computes, such as `"Hello, ${arg0}!"`,
// or null when it computes none or its parts aren't known.
std::unique_ptr<Operation> FindStringInterpolation(const FunctionInstructions& code, CallInstr* call);

// Adds the reads and writes of list elements and the inlined calls of `add`, each with the checks that it replaces.
void AddListOperations(Operations& operations, const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts, const std::vector<std::unique_ptr<TypeCheck>>& typeChecks);

// Returns the calculation when it is `%`, or divides or shifts by an int that isn't constant, or null.
// Its check for 0 or a negative int is part of it, and so is what makes `%` of the division.
std::unique_ptr<Operation> FindIntDivisionOrShift(const FunctionInstructions& code, const BinaryOpInstr* calculation);

// Returns null when the call makes no type from a type parameter, or when that type can't be written.
std::unique_ptr<Operation> FindTypeValue(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts);

// Returns null when the type or value can't be written.
std::unique_ptr<Operation> FindInstanceOf(const FunctionInstructions& code, const InstanceOfInstr* test, FunctionContexts& contexts);

// Returns the check that the instruction ends, or null when its type or value can't be written or its instructions do more than check.
std::unique_ptr<TypeCheck> FindTypeCheck(const FunctionInstructions& code, const TestTypeInstr* test, FunctionContexts& contexts);

std::unique_ptr<Operation> OperationOf(const Yield& yield, const FunctionInstructions& code);

// Returns the stream of the `await for`, written at the address where the code stores it in the iterator.
std::unique_ptr<Operation> FindStreamOf(const AwaitForLoop& loop, const FunctionInstructions& code, FunctionContexts& contexts);

Operations FindOperations(const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts);

// Returns the constructor of a superclass that the call runs on an object of the class, or null.
DartFunction* SuperclassConstructor(CallInstr* call, const DartClass& cls);

// Returns the object that the call initializes, when Dart can create it by passing the call's arguments to a constructor of the object's class.
SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call);

// Returns the classes whose constructor the compiler inlined in the function,
// for the objects it creates and, in a constructor, for `this`.
std::set<const DartClass*> ClassesWithInlinedConstructor(const FunctionInstructions& code, FunctionContexts& contexts);

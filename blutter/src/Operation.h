#pragma once
#include "DartExpression.h"
#include "ExprDag.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class CallInstr;
class FunctionInstructions;
class ILInstr;

// Returns the Dart of the value that the instruction at addr reads from reg, and adds what it takes from the code to consumed.
using ValueWriter = std::function<std::optional<Expression>(uint64_t addr, A64::Register reg, Consumed& consumed)>;
// Returns the name by which the code names a class, and adds the class to consumed.
using ClassNameWriter = std::function<std::string(const DartClass& cls, Consumed& consumed)>;

// Returns the Dart of an element of a list or map literal.
std::optional<DartText> ElementText(const FilledArray::Element& element, const ValueWriter& writeValue, Consumed& consumed);

// Something that one or more instructions do, and that Dart writes as one expression, such as a map lookup.
class Operation {
public:
	virtual ~Operation() = default;

	// Returns its Dart, or nothing when part of it can't be written.
	virtual std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const = 0;
	// Returns the values it reads, in the order in which its Dart evaluates them.
	virtual std::vector<SsaValue*> ReadValues() const = 0;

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

// The operations found in a function.
class Operations {
public:
	void Add(std::unique_ptr<Operation> operation);
	// Returns the operation that is written at the address, or null.
	const Operation* WrittenAt(uint64_t addr) const;
	// Returns the operation that the instruction at the address is part of, or null.
	const Operation* Containing(uint64_t addr) const;

private:
	std::unordered_map<uint64_t, std::shared_ptr<const Operation>> operationOfInstruction;
};

// Returns the map lookup that the call is part of, such as `AppConfig.config["theme"]`,
// or null when the call isn't of `_getValueOrData`, or when the code after it doesn't replace the map's `_data` with null.
std::unique_ptr<Operation> FindMapLookup(const FunctionInstructions& code, CallInstr* call);

// Returns the creation of the object that the instruction allocates, such as `AnyhowException(field_8: sse_decode_StringResult)`,
// or null when the instruction doesn't allocate an object, when the object's class has no FieldsConstructor, when a store to it is in another block, or when something uses it before its last store.
std::unique_ptr<Operation> FindObjectCreation(const FunctionInstructions& code, ILInstr* il, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);

// Returns the list literal that the call creates, such as `<String>["-Command", script]` or `<String>[]`,
// or null when the call doesn't create a list, or when its type argument or elements aren't known.
std::unique_ptr<Operation> FindListLiteral(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call);

// Returns the string interpolation that the call computes, such as `"Hello, ${arg0}!"`,
// or null when it computes none or its parts aren't known.
std::unique_ptr<Operation> FindStringInterpolation(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call);

Operations FindOperations(const FunctionInstructions& code, FnParams& params, bool isRecovered, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);

// Returns the object that the call initializes, when the function allocated it as an object of the constructor's class.
// The classes differ when the compiler inlined the constructor of a subclass, which leaves the call of the superclass's constructor.
SsaValue* ConstructedObject(const FunctionInstructions& code, CallInstr* call);

// Returns the Dart of a map literal when the call creates one.
// Dart passes Map._fromLiteral the type arguments and an array of the keys and values on the stack.
std::optional<DartText> MapLiteral(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call, const ValueWriter& writeValue, Consumed& consumed);

#pragma once
#include "DartCode.h"
#include "DartEmitter.h"
#include "InterfaceMembers.h"
#include <map>
#include <optional>
#include <set>
#include <string>

struct FunctionCode {
	DartFunction* dartFn = nullptr;
	// For a closure: its number in CreatedClosure, and the name that the function around it can use, if any.
	int creationNumber = 0;
	std::string name;
	// Empty when dart/ doesn't need the function's assembly.
	std::string asmComments;
	// The classes that asmComments names by their typedef.
	std::set<const DartClass*> classesAliasedInComments;
	std::set<const DartField*> staticFieldsInComments;
	// The functions that dart/ needs as `fn_0x...`:
	// those that the code calls by that name, and those of the SDK or Flutter that may hold arguments of its calls.
	std::set<uint64_t> addrsOfFunctionsToAdd;
	std::set<const DartFunction*> privateFunctionsOfOtherLibraries;
	std::optional<FunctionDeclaration> declaration;
	std::optional<FunctionDeclaration> declarationWithoutReturnType;
	std::optional<DecompiledBody> decompiledBody;
	std::string declarationsAboveClosures;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;
	std::set<const DartClass*> classesWithInlinedConstructor;
	std::set<CalledMember> calledMembers;
	std::set<FieldReadOnType> fieldsReadOnTypes;
	std::set<int32_t> fieldsOfThis;
	std::set<LostMethod> lostMethods;
	// The dispatch table offsets of calls that don't have exactly one possible name.
	std::set<int64_t> offsetsOfUnknownMethods;
	EmitterStats stats;
	// The closures written inside the function, one for each CreatedClosure.
	// If the function is written inside one of them, that one has a name but no code.
	std::vector<FunctionCode> closures;

	std::map<CreatedClosure, std::string> NameOfClosure() const;
};

// Turns FunctionCodes into bytes for another process, and back.
class FunctionCodeBytes {
public:
	FunctionCodeBytes() : isReading(false) {}
	explicit FunctionCodeBytes(std::string bytes) : isReading(true), bytes(std::move(bytes)) {}

	void Add(FunctionCode code);
	FunctionCode Next();
	const std::string& Bytes() const { return bytes; }

private:
	const bool isReading;
	std::string bytes;
	size_t position = 0;

	void readOrWriteBytes(void* value, size_t size);
	template <typename Value> void readOrWrite(Value& value);
};

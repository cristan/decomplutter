#pragma once
#include "DartCode.h"
#include "DartEmitter.h"
#include <optional>
#include <set>
#include <string>

struct FunctionCode {
	// Empty when dart/ doesn't need the function's assembly.
	std::string asmComments;
	// The classes that asmComments names by their typedef.
	std::set<const DartClass*> classesAliasedInComments;
	std::set<const DartField*> staticFieldsInComments;
	// The functions that the code calls by their address because no function of dart/ can be the called one.
	std::set<uint64_t> addrsOfFunctionsWithoutName;
	std::optional<DartCode> declaration;
	std::optional<DecompiledBody> decompiledBody;
	bool callsInitAsync = false;
	std::set<std::string> newVariables;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;
	std::set<const DartClass*> classesWithInlinedConstructor;
	EmitterStats stats;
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

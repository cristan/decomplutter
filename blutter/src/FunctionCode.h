#pragma once
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartSignature.h"
#include <optional>
#include <set>
#include <string>
#include <vector>

struct FunctionCode {
	// Empty when dart/ doesn't need the function's assembly.
	std::string asmComments;
	std::optional<DartCode> declaration;
	std::optional<DecompiledBody> decompiledBody;
	std::optional<DartCode> inferredType;
	ArgumentCounts argumentCountsFromCallers;
	bool callsInitAsync = false;
	std::set<std::string> newVariables;
	std::set<int> namedArgNumbers;
	std::vector<DartCode> defaultValueSuffixes;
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

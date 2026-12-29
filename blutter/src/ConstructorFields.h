#pragma once
#include "DartText.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct DartStatement;
class FunctionInstructions;
class FunctionStatements;

// A value that a constructor sets a field to and that doesn't depend on the constructor's parameters.
struct FixedFieldValue {
	int32_t offset;
	std::string text;
	// Whether the value or its effects can depend on what the statements before it do.
	bool dependsOnOrder;
	std::vector<size_t> statementIndexes;
};

// A parameter that only sets a field, such as `this.member`.
struct FieldParameter {
	int argNumber;
	int32_t offset;
	std::string text;
};

struct FieldInitializer {
	int32_t offset;
	// Such as `rowStride = (arg0 / 2.0).ceil()`.
	std::string text;
	bool isFinal;
};

// What a constructor does before its body, such as `: rowStride = (arg0 / 2.0).ceil(), super(arg0)`.
struct InitializerList {
	std::vector<FieldInitializer> fields;
	std::string superCall;
	size_t replacedStatementCount;
	std::vector<DartText> statementsOfBody;
};

struct FieldsOfConstructor {
	std::vector<FieldParameter> parameters;
	std::vector<FixedFieldValue> fixedValues;
	std::set<int32_t> assignedOffsets;
	// Has no value when Dart accepts everything in the body, or when the list can't be written.
	std::optional<InitializerList> initializerList;
};

// Removes the statements that the returned parameters replace.
FieldsOfConstructor TakeFieldParameters(std::vector<DartStatement>& statements, const FunctionInstructions& code, FunctionStatements& functionStatements);

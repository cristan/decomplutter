#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

struct DartStatement;
struct FnParams;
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

struct FieldsOfConstructor {
	std::vector<FieldParameter> parameters;
	std::vector<FixedFieldValue> fixedValues;
	std::set<int32_t> assignedOffsets;
};

// Removes the statements that the returned parameters replace.
FieldsOfConstructor TakeFieldParameters(std::vector<DartStatement>& statements, const FunctionInstructions& code, const FunctionStatements& functionStatements, const FnParams& params);

#pragma once
#include "DartText.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

class AnalyzedFnData;
class DartTypeDb;
struct DartTypeScope;
class FunctionInstructions;
struct SsaValue;
struct VarValue;

// Returns the double-quoted Dart string literal of a text in UTF-8.
std::string encodeDartString(const std::string& bytes);

// Returns a Dart literal that gives exactly this double.
std::string renderDartDouble(double val);

std::string bitMaskText(int64_t mask);

// Returns the Dart literal of null, an int, a bool, a double or a String, or nothing for other values.
std::optional<std::string> DartLiteral(const dart::Object& value);

// Returns the name of each field, which is `$1`, `$2` and so on for the ones without a name.
std::vector<std::string> RecordFieldNames(dart::RecordShape shape);

// Returns the Dart of a record, such as `(arg1, name: arg0)`.
DartText RecordText(const std::vector<std::string>& fieldNames, const std::vector<DartText>& fields);

// Returns a const list, map, set or record without `const`,
// or nothing for arguments descriptors, other objects or unwritable types and elements.
std::optional<std::string> ConstantCollection(const dart::Object& collection, DartTypeDb& typeDb, const DartTypeScope& scope, const std::function<std::optional<std::string>(const dart::Object&)>& elementText);

enum class ReturnValueKind {
	Literal,        // int, bool or null literal
	Double,         // double literal
	StringLiteral,  // String literal
	Param,          // a function parameter
	Unwritable,
};

// text is the Dart source for value when grounded. grounded is false for a value the emitter must
// not print: an ungrounded SSA value.
// Double and StringLiteral render through their own encoders, never VarValue::ToString.
struct ReturnValueRender {
	std::string text;
	bool grounded;
	ReturnValueKind kind;
	// Whether it is a bool constant, whose own `==` is true only for itself.
	bool equalsOnlyItself = false;
	std::optional<int> argNumber;
};

ReturnValueRender RenderConstant(VarValue* constant);

// Returns how Dart names the parameter at index, ungrounded for a named parameter whose name isn't known.
ReturnValueRender RenderParam(const AnalyzedFnData& analyzed, int index);

ReturnValueRender RenderReturnValue(const FunctionInstructions& code, SsaValue* returnValue);

#pragma once
#include "DartCode.h"
#include <functional>
#include <optional>
#include <set>
#include <string>

class DartClass;
class FunctionInstructions;
struct FnParams;
struct SsaValue;
struct VarValue;

// A double-quoted Dart string literal denoting exactly bytes, verbatim UTF-8 with the quote, escape,
// interpolation and ASCII-control bytes escaped. $ is escaped so interpolation never fires. Returns
// false when the bytes are not valid UTF-8, since then the code units are uncertain.
bool encodeDartString(const std::string& bytes, std::string& out);

// Returns a Dart literal that gives exactly this double.
std::string renderDartDouble(double val);

// Returns the Dart literal of null, an int, a bool or a String,
// or nothing for other values, for a String with a NUL and for one that encodeDartString can't write.
std::optional<std::string> DartLiteral(const dart::Object& value);

// Returns a const list, map or set without `const`,
// or nothing for arguments descriptors, other objects, and when a type or element can't be written.
std::optional<DartCode> ConstantCollection(const dart::Object& collection, DartTypeDb& typeDb, const std::function<std::optional<std::string>(const dart::Object&)>& elementText);

enum class ReturnValueKind {
	Literal,        // int, bool or null literal, an enum value, or a const list, map or set
	Double,         // double literal
	StringLiteral,  // String literal
	Param,          // a function parameter
	Unwritable,
};

// text is the Dart source for value when grounded. grounded is false for a value the emitter must
// not print: an ungrounded SSA value, or a String whose code units are uncertain.
// Double and StringLiteral render through their own encoders, never VarValue::ToString.
struct ReturnValueRender {
	std::string text;
	bool grounded;
	ReturnValueKind kind;
	// The classes that text names, such as the enum of an enum value.
	std::set<const DartClass*> namedClasses;
	// Whether it is an enum or bool constant, whose own `==` is true only for itself.
	bool equalsOnlyItself = false;
	std::optional<int> argNumber;
};

ReturnValueRender RenderConstant(VarValue* constant);

// Returns how Dart names the parameter at index, ungrounded for a named parameter whose name isn't known.
ReturnValueRender RenderParam(FnParams& params, bool isRecovered, int index);

ReturnValueRender RenderReturnValue(const FunctionInstructions& code, FnParams& params, bool isRecovered, SsaValue* returnValue);

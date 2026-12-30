#pragma once
#include "DartSource.h"
#include "InlinedMembers.h"

namespace source {

// The value of an expression, as far as the source shows it.
struct Value {
	enum class Kind {
		Unknown, Null, Bool, Int, Double, String, List, EnumValue, Object,
		// A class rather than an object.
		Class,
		// A static field that isn't constant.
		StaticMember,
		// A function that isn't called.
		TearOff,
		// What a caller passes for a parameter. Has a part for the fallback in `parameter ?? fallback`.
		Argument,
		// What operations with known ints make of an int argument, such as `(value >> 24 & 0xff) / 255`.
		Calculation,
		Call, NamedArgument,
		// An operator, `length`, `field` for a field that only the VM knows, or a type test such as `is String`.
		Operation,
		// The code that a call can compile to: the call itself, or an inlined function's body.
		Alternatives,
		// The object of a constructor with a body, in that body.
		NewObject,
		// Of a body that returns nothing.
		Nothing
	};

	Kind kind = Kind::Unknown;
	// The text of a string or operator, or the name of a parameter, enum value or function.
	std::string text;
	int64_t integer = 0;
	double number = 0;
	const Class* cls = nullptr;
	// The static member or the function that is called.
	InlinedMember::StaticMember member;
	// The elements, arguments, operands, alternatives or, in the order of DartSource::FieldsOf, the values of the fields.
	std::vector<Value> parts;
	// The operator and the known int of each operation of a calculation, in the order in which they run.
	std::vector<std::pair<std::string, int64_t>> operations;
	// Of an argument. Doesn't make two arguments different.
	std::string type;

	static Value Of(int64_t value) { return { .kind = Kind::Int, .integer = value }; }
	static Value Of(double value) { return { .kind = Kind::Double, .number = value }; }
	static Value OfBool(bool value) { return { .kind = Kind::Bool, .integer = value }; }
	static Value OfArgument(const std::string& parameter, const std::string& type = "") { return { .kind = Kind::Argument, .text = parameter, .type = type }; }

	bool operator==(const Value& other) const;
	bool Is(Kind other) const { return kind == other; }
	bool IsBool(bool value) const { return kind == Kind::Bool && (integer != 0) == value; }
	bool IsIntArgument() const { return kind == Kind::Argument && type == "int" && parts.empty(); }

	// The text by which decomplutter compares a constant with one of the app, or an empty text for a value that isn't known.
	std::string ConstantText() const;
};

// Returns an unknown value for operands that aren't known.
Value operate(const std::string& symbol, const std::vector<Value>& operands);

// Where an expression is.
struct Scope {
	const Library& library;
	const Class* cls = nullptr;
	const std::map<std::string, Value>* variables = nullptr;
};

struct Arguments {
	std::vector<Value> positional;
	std::map<std::string, Value> named;
};

class SourceEvaluator {
public:
	explicit SourceEvaluator(const DartSource& source) : source(source) {}

	Value ValueOf(const Expression& expression, const Scope& scope, const std::string& type = "") const;
	Value ValueOfConstant(const Library& library, const Class* cls, const Field& constant) const;
	Value DefaultValueOf(const DartSource::ConstructorParameter& parameter) const;
	Value ObjectOf(const Class& cls, const std::string& constructorName, const Arguments& arguments) const;
	// Returns what the constructor creates when a call passes only the given values, by parameter name.
	Value ObjectWith(const Class& cls, const Constructor& constructor, const std::map<std::string, Value>& valueOfParameter) const;
	// Returns the static function that a call with the callee calls.
	std::optional<InlinedMember::StaticMember> StaticFunctionOf(const Expression& callee, const Scope& scope) const;

private:
	// By the class and name of the field.
	using FieldValues = std::map<std::pair<const Class*, std::string>, Value>;

	Value ValueNamed(const std::string& name, const Library& library, const Class* cls) const;
	Value ValueOfDeclaration(const std::string& name, const NamedDeclaration& declared) const;
	Value ValueOfMember(const Expression& expression, const Scope& scope) const;
	Value ValueOfCall(const Expression& expression, const Scope& scope, const std::string& type) const;
	Value ValueOfBinary(const Expression& expression, const Scope& scope, const std::string& type) const;
	Arguments ArgumentsOf(const Expression& call, const Scope& scope) const;
	// Returns the values that the fields have before the body runs, or nothing when the source doesn't show them.
	std::optional<FieldValues> FieldValuesOf(const Class& cls, const Constructor& constructor, const Arguments& arguments) const;

	const DartSource& source;
};

}  // namespace source

#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

// What the source of Flutter and the Dart SDK declares.
namespace source {

struct Expression {
	enum class Kind { Constant, Name, Member, Shorthand, Call, List, Element, NullCheck, Is, As, Unary, Binary, Conditional, Unsupported };

	Kind kind = Kind::Unsupported;
	// The name, the name of the member, the operator or the type.
	std::string text;
	std::variant<std::nullptr_t, bool, int64_t, double, std::string> constant = nullptr;
	// The operands. A call has the callee first, then its arguments.
	std::vector<Expression> parts;
	// The name of each argument, which is empty for a positional one.
	std::vector<std::string> argumentNames;

	bool operator==(const Expression&) const = default;

	bool IsName(const std::string& name) const { return kind == Kind::Name && text == name; }
};

struct Statement {
	// Other code, such as a loop, is unsupported and ends the statements of its block.
	enum class Kind { Return, Throw, Local, Evaluation, If, Unsupported };

	Kind kind = Kind::Unsupported;
	// Of the local variable.
	std::string name;
	// What it returns, evaluates or tests, or the value of the local variable.
	std::optional<Expression> expression;
	std::vector<Statement> ifTrue;
	std::vector<Statement> ifFalse;
};

struct Parameter {
	enum class Target { None, Field, Super };

	std::string name;
	std::string type;
	// Whether it sets a field or is passed on, such as `this.child` and `super.key`.
	Target target = Target::None;
	bool isNamed = false;
	bool isRequired = true;
	std::optional<Expression> defaultValue;

	// The name in a call: `reviver` for `{this._reviver}`.
	std::string NameInCall() const { return isNamed && name.starts_with('_') ? name.substr(1) : name; }
};

// An argument or variable that the value of a parameter goes to.
struct Destination {
	// Such as `ButtonStyle` or `super`, or empty for a field of `this` or a local variable.
	std::string callee;
	// Empty for a positional argument.
	std::string name;
	size_t position = 0;

	auto operator<=>(const Destination&) const = default;
};
// By parameter. Has no value for a parameter whose value can go anywhere.
using Destinations = std::map<std::string, std::optional<std::set<Destination>>>;

struct Function {
	enum class Accessor { None, Getter, Setter };

	std::string name;
	Accessor accessor = Accessor::None;
	bool isStatic = false;
	bool isAbstract = false;
	bool isGeneric = false;
	bool isExternal = false;
	std::string type;
	std::vector<Parameter> parameters;
	// Has no value for an asynchronous one, and is empty for a constructor that has none.
	std::optional<std::vector<Statement>> body;
	// The name by which the VM finds the function's native code, such as `DateTime_currentTimeMicros`.
	std::string nativeName;
	// The names and keywords in its code, except in asserts, which the compiler leaves out of an app.
	std::unordered_set<std::string> usedNames;
	Destinations destinations;

	bool IsGetter() const { return accessor == Accessor::Getter; }
	// Ends in `=` for a setter.
	std::string NameOfMember() const { return accessor == Accessor::Setter ? name + "=" : name; }
	// The expression that it returns without doing anything else, or null.
	const Expression* ReturnedExpression() const;
};

struct Constructor : Function {
	bool isConst = false;
	// The expressions that the initializer list sets fields to.
	std::map<std::string, Expression> fieldValues;
	std::string superName;
	Expression superCall;
	// The call of the constructor of the same class that it redirects to.
	std::optional<Expression> redirection;
	std::string redirectionName;
};

struct Field {
	std::string name;
	std::string type;
	std::optional<Expression> value;
	bool isLate = false;
	bool isFinal = false;
};

struct Library;

// A class, mixin or enum.
struct Class {
	enum class Kind { Class, Mixin, Enum };

	Kind kind = Kind::Class;
	std::string name;
	const Library* library = nullptr;
	std::string superclass;
	std::vector<std::string> mixins;
	// The types after `implements`, and after the `on` of a mixin.
	std::vector<std::string> interfaces;
	bool isAbstract = false;
	std::vector<Field> fields;
	std::vector<Field> constants;
	std::set<std::string> staticFields;
	std::set<std::string> abstractFields;
	std::vector<std::string> enumValues;
	std::vector<Constructor> constructors;
	std::vector<Constructor> factories;
	std::vector<Function> functions;

	const Constructor* ConstructorNamed(const std::string& name) const;
	const Constructor* ConstructorOrFactoryNamed(const std::string& name) const;
};

struct Import {
	std::string url;
	std::string prefix;
	std::optional<std::set<std::string>> shown;
	std::set<std::string> hidden;
	// Null when it isn't a library of Flutter or the Dart SDK.
	const Library* library = nullptr;
};

struct Library {
	std::string url;
	std::vector<Import> imports;
	std::vector<Import> exports;
	std::vector<Class> classes;
	std::vector<Field> constants;
	std::vector<Function> functions;
	// The names of typedefs of function types, such as `VoidCallback`.
	std::set<std::string> functionTypes;
	// The types that other typedefs name, such as `WidgetStatePropertyAll<T>` by `MaterialStatePropertyAll`.
	std::map<std::string, std::string> namedTypes;
	std::unordered_set<std::string> names;
	// The private names in code outside asserts, except where it declares or assigns them.
	std::unordered_set<std::string> privateNamesRead;

	const Class* ClassNamed(const std::string& name) const;
	bool HasPrefix(const std::string& prefix) const;
	// Whether an app lacks the field because nothing reads it.
	bool IsDropped(const Field& field) const { return field.name.starts_with('_') && !privateNamesRead.contains(field.name); }
};

const Field* fieldNamed(const std::vector<Field>& fields, const std::string& name);

std::vector<std::string> wordsIn(std::string_view text);

inline bool isPrivate(const std::string& name) { return name.starts_with('_'); }

bool isFunctionType(const std::string& type);

// Such as `List` for `List<int>?`.
std::string withoutTypeArguments(const std::string& type);

}  // namespace source

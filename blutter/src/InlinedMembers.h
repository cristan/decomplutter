#pragma once
#include "SourceClasses.h"
#include <optional>
#include <string>
#include <vector>

// A public member of Flutter or the Dart SDK that creates a private object, such as `File(path)`,
// or ends in a private call, such as `map[key] = value`.
struct InlinedMember {
	enum class Kind { Getter, Method, Operator, Function, StaticGetter, Constructor };
	struct StaticMember {
		std::string libraryUrl;
		std::string className;
		std::string name;

		auto operator<=>(const StaticMember&) const = default;
	};
	// A value in the source of the member, such as the object that it creates.
	struct Part {
		enum Kind { Argument, Constant, StaticField, Call, Object, Operation, Alternatives, NamedArgument } kind;
		// The name of the parameter, the text of the constant or the symbol of the operation.
		std::string text;
		StaticMember member;
		// The class of the object or static field.
		const DartClass* cls = nullptr;
		// For `?:`, the call, the value that its result is compared with, and the constant that replaces an equal result.
		// Otherwise the fields, those of the superclass first, the arguments of the call, the operands, the alternatives or the value of the named argument.
		std::vector<Part> parts;
		// For an object in a public final field of the object that the member creates, the name of the field.
		std::string fieldName;

		bool operator==(const Part&) const = default;
	};
	enum class Returned { Object, Nothing, FirstArgument };

	Kind kind;
	std::string libraryUrl;
	std::string className;
	std::string name;
	// Starts with `this` for a member with a receiver.
	std::vector<SourceClass::Parameter> parameters;
	// What it checks to be null before it creates the object, such as `IOOverrides.current`.
	std::optional<StaticMember> nullMember;
	// What it returns, or the call that it ends in.
	Part object{};
	Returned returned = Returned::Object;
	// What must hold for the arguments, for it to do what `object` says.
	std::vector<Part> conditions;
	const DartClass* cls = nullptr;
	bool isOverriddenByApp = false;

	bool HasReceiver() const { return kind == Kind::Getter || kind == Kind::Method || kind == Kind::Operator; }
	// Returns null when it creates the object itself.
	const Part* PrivateCall() const;
};

std::vector<InlinedMember> inlinedMembersOf(const source::DartSource& source);

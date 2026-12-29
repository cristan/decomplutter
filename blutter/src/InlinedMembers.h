#pragma once
#include "SourceClasses.h"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

// A constructor or getter of Flutter or the Dart SDK that uses private code to create an object, such as `File(path)`, which creates a `_File`.
struct InlinedMember {
	struct StaticMember {
		std::string libraryUrl;
		std::string className;
		std::string name;
	};
	// The object that the member creates, or what a field of an object or a parameter of a call gets.
	struct Part {
		enum Kind { Argument, Constant, StaticField, Call, Object } kind;
		// The name of the parameter, or the text of the constant.
		std::string text;
		StaticMember member;
		// The class of the object, or of the static field or method.
		const DartClass* cls = nullptr;
		// The fields, those of the superclass first, or the argument of the call, if it has one.
		std::vector<Part> parts;
		// For an object in a public final field of the object that the member creates, the name of the field.
		std::string fieldName;
	};
	bool isGetter;
	std::string libraryUrl;
	std::string className;
	std::string name;
	// For a getter, only `this`.
	std::vector<SourceClass::Parameter> parameters;
	// What it checks to be null before it creates the object, such as `IOOverrides.current`.
	std::optional<StaticMember> nullMember;
	Part object{};
	const DartClass* cls = nullptr;
	bool isOverriddenByApp = false;
};

// Reads the inlined members from the file that source_classes.py writes.
std::vector<InlinedMember> readInlinedMembers(const std::filesystem::path& path);

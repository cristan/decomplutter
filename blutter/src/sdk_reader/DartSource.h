#pragma once
#include "SourceDeclarations.h"
#include <filesystem>
#include <unordered_map>

namespace source {

// What a name means in a library.
// For a function or a typedef of a function type, it only has the library.
struct NamedDeclaration {
	const Class* cls = nullptr;
	const Field* constant = nullptr;
	// The type that a typedef names.
	const std::string* type = nullptr;
	// The library that declares it, or null when Flutter and the Dart SDK lack it.
	const Library* library = nullptr;
};

// The source of the Dart SDK and, with its directory, of Flutter.
class DartSource {
public:
	DartSource(const std::filesystem::path& sdkLibDir, const std::optional<std::filesystem::path>& flutterDir);

	const std::map<std::string, Library>& Libraries() const { return libraries; }
	// Returns null when it isn't a library of Flutter or the Dart SDK.
	const Library* LibraryAt(const std::string& url) const;

	NamedDeclaration Resolve(const Library& library, const std::string& name, const std::string& prefix = "") const;
	// Returns the class that a type such as `ui.Image?` names in a library, or null.
	const Class* ClassNamed(const Library& library, const std::string& type) const;
	bool IsTypeOfFunctions(const Library& library, const std::string& type) const;
	// Typedefs and type parameters can stand for nullable types.
	bool IsNeverNull(const Library& library, const std::string& type) const { return !type.ends_with('?') && ClassNamed(library, type) != nullptr; }

	// Returns the classes and mixins that an object's fields come from, the superclass first, or nothing when the source lacks one.
	std::vector<const Class*> LayersOf(const Class& cls) const;
	// Returns the class and everything that it extends, mixes in or implements.
	std::vector<const Class*> SupertypesOf(const Class& cls) const;
	// Returns the fields of its objects with the classes that declare them.
	std::vector<std::pair<const Class*, const Field*>> FieldsOf(const Class& cls) const;

	struct ConstructorParameter {
		const Class* cls;
		const Constructor* constructor;
		const Parameter* parameter;
	};
	// Returns null for the constructor when the source doesn't show it.
	std::pair<const Class*, const Constructor*> ConstructorOfSuper(const Class& cls, const Constructor& constructor) const;
	// Returns the parameter of the superclass's constructor that a `super.` parameter stands for.
	std::optional<ConstructorParameter> ParameterPassedOn(const ConstructorParameter& passed) const;
	// Returns the type, which is empty for an untyped parameter, and the library in which its names have their meaning.
	std::pair<const Library*, std::string> TypeOfParameter(const ConstructorParameter& parameter) const;

private:
	NamedDeclaration ResolveType(const Library& library, const std::string& type) const;
	static NamedDeclaration Imported(const std::vector<const Import*>& directives, const std::string& name, std::set<const Library*>& visited);

	std::map<std::string, Library> libraries;
	Import dartCore;
	// By library and by name with prefix.
	mutable std::unordered_map<const Library*, std::unordered_map<std::string, NamedDeclaration>> resolvedNames;
};

}  // namespace source

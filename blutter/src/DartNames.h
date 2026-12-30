#pragma once
#include "DartExpression.h"
#include "SourceClasses.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

class DartClass;
class DartField;
class DartFunction;
class DartLibrary;
struct DeferredLibraryCheck;
struct FnParams;
struct VarValue;

// Returns whether the names of the class and the constructor, such as `fromList` of Uint8List, are identifiers.
// constructorName is empty for an unnamed one.
bool IsNameableConstructor(const DartClass& cls, const std::string& constructorName);

// A nullable read gives null when the field holds null, so it can't be written as a getter that throws then.
enum class FieldAccess { Read, NullableRead, Write };

// How the Dart of a function names classes, fields and constructors.
class DartNames {
public:
	// libraryOfPrivateNames is the function's library, or null when the function is written in the file of another library,
	// where the private names of its own library don't work.
	DartNames(const FnParams& params, const DartClass& classWrittenIn, const DartLibrary* libraryOfPrivateNames, bool isObfuscated)
		: params(params), classWrittenIn(classWrittenIn), libraryOfPrivateNames(libraryOfPrivateNames), isObfuscated(isObfuscated) {}

	// Returns the names for the code that the check is for, such as `l_ar.TranslationsAr`.
	DartNames After(const DeferredLibraryCheck* check) const;
	bool UsesDeferredImport() const { return check != nullptr; }

	// Classes of the SDK and Flutter that dart/ doesn't declare can be named too, even when dart/ can't import them.
	bool IsNameable(const DartClass& cls) const;
	// Also true for a private class that another library can use by a typedef.
	bool HasUsableName(const DartClass& cls) const;
	const DartClass* TypeWithUsableName(std::vector<const DartClass*> types) const;
	bool AreNameable(const std::set<const DartClass*>& classes) const;
	bool IsPrivateToOtherLibrary(const DartClass& cls) const;

	// Returns the name by which the code names the class, which is that of its typedef for a private class of another library.
	std::string ClassName(const DartClass& cls, Consumed& consumed) const;
	ClassNameWriter WriterOfClassNames() const { return [this](const DartClass& cls, Consumed& consumed) { return ClassName(cls, consumed); }; }

	// A parameter hides a top-level variable of the same name.
	bool HasUsableName(const DartField& field) const;
	std::string WrittenFieldName(const DartField& field) const;
	std::string FieldName(const DartField& field, bool isSetter, Consumed& consumed) const;
	std::optional<std::string> InstanceFieldName(const DartClass* cls, int32_t offset, FieldAccess access, Consumed& consumed) const;
	// Returns whether InstanceFieldName gives a getter that checks the field for null, such as State's `widget`.
	bool IsReadWithNullCheck(const DartClass* cls, int32_t offset) const;
	const SourceClass::Getter* GetterWithFallback(const DartClass* cls, int32_t offset) const;
	// Returns the getter that another library calls instead of a private one, such as GlobalKey's `currentContext` for `_currentElement`.
	std::optional<std::string> PublicGetterName(const DartFunction& privateGetter) const;
	// Returns the name of the getter that tests whether the field isn't null, such as State's `mounted`.
	std::optional<std::string> NotNullGetterName(const DartClass* cls, int32_t offset) const;
	bool IsWrittenAsLate(const DartClass* cls, int32_t offset) const;
	// Returns how Dart names a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	std::optional<std::string> StaticFieldName(const DartField& field, bool isSetter, Consumed& consumed) const;

	std::string FunctionName(const DartFunction& fn, Consumed& consumed) const;
	// Returns how Dart names a static method or top-level function, such as `Uri.parse` or `runApp`.
	std::optional<std::string> StaticFunctionName(DartFunction& fn, Consumed& consumed) const;
	std::optional<std::string> StaticSetterName(DartFunction& setter, Consumed& consumed) const;

	// Returns null when the library of the decompiled function can name the static member itself, or when no single public one forwards to it.
	const SourceClass::PublicMember* PublicMemberFor(const std::string& name, const DartClass& cls) const;
	std::string PublicMemberName(const SourceClass::PublicMember& member, Consumed& consumed) const { return ClassName(*member.cls, consumed) + "." + member.name; }

	// Returns the Dart of a tear-off that the code loads as a constant, such as `Settings.new`, `Uint8List.fromList` or `runApp`.
	std::optional<Expression> TearOff(const VarValue* constant, Consumed& consumed) const;

private:
	// Returns such as `l_ar.`, or an empty string when the code doesn't get the name from a deferred import.
	std::string prefixOf(const std::string& name, const DartLibrary& library, Consumed& consumed) const;
	// Returns such as `path_library.`, or an empty string when neither a parameter nor a function of the class or its library hides the imported name.
	std::string prefixOfHiddenName(const std::string& name, const DartLibrary& importedLibrary, Consumed& consumed) const;
	std::optional<std::string> tornOffName(DartFunction& tornOff, const std::string& typeArguments, Consumed& consumed) const;

	const FnParams& params;
	const DartClass& classWrittenIn;
	const DartLibrary* libraryOfPrivateNames;
	bool isObfuscated;
	const DeferredLibraryCheck* check = nullptr;
};

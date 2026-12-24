#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>

class DartClass;
class DartField;
class DartFunction;
class DartLibrary;
struct FnParams;
struct VarValue;

// How the Dart of a function names classes, fields and constructors.
class DartNames {
public:
	DartNames(const FnParams& params, const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable)
		: params(params), libraryOfPrivateNames(libraryOfPrivateNames), isNameable(isNameable) {}

	bool IsNameable(const DartClass& cls) const { return isNameable(cls); }
	bool AreNameable(const std::set<const DartClass*>& classes) const;
	bool IsPrivateToOtherLibrary(const std::string& name, const DartLibrary& library) const;

	// Returns the name by which the code names the class, which is that of its typedef for a private class of another library.
	std::string ClassName(const DartClass& cls, Consumed& consumed) const;

	// A parameter hides a top-level variable of the same name.
	bool HasUsableName(const DartField& field) const;
	std::string WrittenFieldName(const DartField& field) const;
	std::string FieldName(const DartField& field, bool isSetter, Consumed& consumed) const;
	std::optional<std::string> InstanceFieldName(const DartClass* cls, int32_t offset, bool isSetter, Consumed& consumed) const;
	// Returns how Dart names a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	std::optional<std::string> StaticFieldName(const DartField& field, bool isSetter, Consumed& consumed) const;

	// Returns how Dart names a static method or top-level function, such as `Uri.parse` or `runApp`.
	std::optional<std::string> StaticFunctionName(DartFunction& fn, Consumed& consumed) const;

	// Returns the Dart of a constructor's tear-off that the code loads as a constant, such as `Settings.new` or `Uint8List.fromList`.
	std::optional<Expression> ConstructorTearOff(const VarValue* constant, Consumed& consumed) const;

private:
	const FnParams& params;
	const DartLibrary* libraryOfPrivateNames;
	const std::function<bool(const DartClass&)>& isNameable;
};

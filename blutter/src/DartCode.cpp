#include "pch.h"
#include "DartCode.h"
#include "Util.h"
#include "DartClass.h"
#include "DartTypes.h"
#include <algorithm>
#include <optional>
#include <cstring>
#include <cctype>

namespace {

// Returns whether a type's printed form is also Dart syntax, such as `Map<String, int>?` but not `(int) => void`.
bool isDartType(const std::string& type)
{
	int depth = 0;
	char previous = 0;
	for (unsigned char ch : type) {
		if (ch == '<')
			depth++;
		else if (ch == '>' && --depth < 0)
			return false;
		else if (ch == ' ' && previous != ',')
			return false;
		else if (!std::isalnum(ch) && !std::strchr("_$?,<> ", ch))
			return false;
		previous = ch;
	}
	return depth == 0 && Util::IsDartIdentifier(type.substr(0, type.find_first_of("<?")));
}

}  // namespace

void DartCode::AddReferencesOf(const DartCode& other)
{
	namedClasses.insert(other.namedClasses.begin(), other.namedClasses.end());
	namedFunctions.insert(other.namedFunctions.begin(), other.namedFunctions.end());
	namedTopLevelVariables.insert(other.namedTopLevelVariables.begin(), other.namedTopLevelVariables.end());
	usesMathLibrary |= other.usesMathLibrary;
}

// Returns a type in Dart's syntax for code with scope, or nothing when ToDartSyntax returns nothing for it.
std::optional<DartCode> dartType(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope)
{
	const auto* abstractType = typeDb.FindOrAdd(type);
	const auto text = abstractType->ToDartSyntax(scope);
	if (!text)
		return std::nullopt;
	return DartCode{ *text, abstractType->NamedClasses() };
}

// Returns a type the way dart/ writes it in code with scope: in Dart's syntax, or `dynamic` when ToDartSyntax returns nothing for it.
// Code that can go in any class has an empty scope.
DartCode dartTypeOrDynamic(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope)
{
	return dartType(type, typeDb, scope).value_or(DartCode{ "dynamic" });
}

// Returns Dart code of text, which was formatted from parts, and the classes of those parts.
DartCode dartCodeOf(std::string text, std::initializer_list<DartCode> parts)
{
	DartCode code{ std::move(text) };
	for (auto part : parts)
		code.namedClasses.merge(part.namedClasses);
	return code;
}

// Returns whether any class in a type is private, such as dart:core's `_RegExp`, which can't be named outside its library.
bool hasPrivateName(const DartCode& type)
{
	return std::ranges::any_of(type.namedClasses, [](const DartClass* dartCls) { return dartCls->Name().starts_with('_'); });
}

// Returns the Dart type of a value's class, such as `int` for `_Mint` or `List<String>` for `_ImmutableList<String>`,
// or `dynamic` when Dart can't name the class.
DartCode dartTypeOfValue(const DartType& type)
{
	static const std::unordered_map<std::string, std::string> publicTypeOfClass{
		{ "_Mint", "int" }, { "_Double", "double" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" }, { "_Closure", "Function" },
		{ "_ImmutableList", "List" }, { "_ConstSet", "Set" }, { "_ConstMap", "Map" },
	};
	DartCode valueType{ type.ToString(), type.NamedClasses() };
	if (const auto it = publicTypeOfClass.find(type.Class().Name()); it != publicTypeOfClass.end())
		valueType = { it->second + type.Arguments().ToString(), type.Arguments().NamedClasses() };
	if (!isDartType(valueType.text) || hasPrivateName(valueType))
		return DartCode{ "dynamic" };
	return valueType;
}

bool isNullableType(const std::string& typeText)
{
	return typeText == "dynamic" || typeText.ends_with('?');
}

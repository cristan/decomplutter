#include "pch.h"
#include "DartCode.h"
#include "Util.h"
#include "DartTypes.h"
#include <regex>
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
bool hasPrivateName(const std::string& type)
{
	static const std::regex privateName(R"((^|[^\w$])_)");
	return std::regex_search(type, privateName);
}

// Returns the Dart type of a value's class, such as `int` for `_Mint` or `List<String>` for `_ImmutableList<String>`,
// or `dynamic` when Dart can't name the class.
DartCode dartTypeOfValue(const DartAbstractType& type)
{
	static const std::unordered_map<std::string, std::string> publicTypeOfClass{
		{ "_Mint", "int" }, { "_Double", "double" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" }, { "_Closure", "Function" },
		{ "_ImmutableList", "List" }, { "_ConstSet", "Set" }, { "_ConstMap", "Map" },
	};
	auto name = type.ToString();
	const auto className = name.substr(0, name.find('<'));
	if (const auto it = publicTypeOfClass.find(className); it != publicTypeOfClass.end())
		name.replace(0, className.size(), it->second);
	if (!isDartType(name) || hasPrivateName(name))
		return DartCode{ "dynamic" };
	return DartCode{ name, type.NamedClasses() };
}

bool isNullableType(const std::string& typeText)
{
	return typeText == "dynamic" || typeText.ends_with('?');
}

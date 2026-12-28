#include "pch.h"
#include "DartCode.h"
#include "DartClass.h"
#include "DartLibrary.h"
#include "DartTypes.h"
#include <algorithm>
#include <optional>

const std::unordered_map<std::string, std::string> publicRuntimeTypeNames{
	{ "_GrowableList", "List" }, { "_HashMap", "Map" }, { "_HashSet", "Set" },
	{ "_StringBase", "String" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" },
	{ "_Closure", "Function" }, { "_ImmutableList", "List" }, { "_ConstSet", "Set" }, { "_ConstMap", "Map" },
	{ "_AsyncCompleter", "Completer" }, { "_BroadcastStreamController", "StreamController" },
	{ "_StreamController", "StreamController" }, { "_MultiStreamController", "MultiStreamController" },
	{ "_BufferingStreamSubscription", "StreamSubscription" }, { "_RandomAccessFile", "RandomAccessFile" },
	{ "_HttpClient", "HttpClient" }, { "_File", "File" }, { "_Directory", "Directory" },
	{ "_WebSocketImpl", "WebSocket" }, { "_BytesBuilder", "BytesBuilder" },
	{ "CompactLinkedCustomHashMap", "Map" }, { "_ReceivePortImpl", "ReceivePort" },
	{ "_CopyingBytesBuilder", "BytesBuilder" }, { "BytesBuilder", "BytesBuilder" },
};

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
	if (abstractType->IsType()) {
		const auto& projected = *abstractType->AsType();
		if (const auto found = publicRuntimeTypeNames.find(projected.Class().Name()); found != publicRuntimeTypeNames.end()) {
			const auto typeArguments = projected.Arguments().ToDartSyntax(scope);
			if (!typeArguments)
				return std::nullopt;
			std::set<const DartClass*> namedClasses = projected.Arguments().NamedClasses();
			if (const auto publicClass = std::ranges::find(projected.Class().Library().classes, found->second, &DartClass::Name);
				publicClass != projected.Class().Library().classes.end())
				namedClasses.insert(*publicClass);
			std::string text = found->second + *typeArguments;
			if (abstractType->IsNullable())
				text += "?";
			return DartCode{ std::move(text), std::move(namedClasses) };
		}
	}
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
	const auto replacement = publicTypeOfClass.find(type.Class().Name());
	const bool hasReplacement = replacement != publicTypeOfClass.end();
	const auto text = type.ToDartSyntax(DartTypeScope{ .className = [&](const DartClass& dartCls) { return hasReplacement && &dartCls == &type.Class() ? replacement->second : dartCls.Name(); } });
	const DartCode valueType{ text.value_or(""), hasReplacement ? type.Arguments().NamedClasses() : type.NamedClasses() };
	if (!text || hasPrivateName(valueType))
		return DartCode{ "dynamic" };
	return valueType;
}

bool isNullableType(const std::string& typeText)
{
	return typeText == "dynamic" || typeText.ends_with('?');
}

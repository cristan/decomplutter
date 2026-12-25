#pragma once
#include <functional>
#include <string>
class Util
{
public:
	static std::string Utf8(const dart::String& text);
	static std::string UnescapeWithQuote(const std::string& text);
	static std::string Quote(const std::string& s);
	// escape for a Python string literal (quoted with ' or ")
	static std::string EscapePython(std::string_view s);
	static bool IsDartIdentifier(const std::string& name);
	// Such as `is` and `get`, which Dart doesn't allow as the name of a type.
	static bool IsKeyword(const std::string& name);
	// Returns the name without leading underscores, numbered from 2 while it is taken or a keyword, such as `state2` for `_state`.
	static std::string FreePublicName(const std::string& name, const std::function<bool(const std::string&)>& isTaken);
	static std::string IndentedByTwo(const std::string& text);
};


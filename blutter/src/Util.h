#pragma once
#include <functional>
#include <string>
class Util
{
public:
	static std::string Unescape(const std::string& s);
	static std::string Unescape(const char* s);
	static std::string UnescapeWithQuote(const char* s);
	static std::string Quote(const std::string& s);
	static std::string Unquote(const std::string& s);
	// escape for a Python string literal (quoted with ' or ")
	static std::string EscapePython(std::string_view s);
	static bool IsDartIdentifier(const std::string& name);
	// Returns a private name without its leading underscores, numbered from 2 while isTaken says it is taken, such as `state2` for `_state`.
	static std::string FreePublicName(const std::string& privateName, const std::function<bool(const std::string&)>& isTaken);
	static std::string IndentedByTwo(const std::string& text);
};


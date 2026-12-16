#pragma once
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
	static std::string IndentedByTwo(const std::string& text);
};


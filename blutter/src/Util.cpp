#include "pch.h"
#include "Util.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cctype>
#include <functional>
#include <set>

// only ascii and no \0
static void unescape_char(std::string& s, char c)
{
    switch (c)
    {
    case '\a': s += "\\a"; break;
    case '\b': s += "\\b"; break;
    case '\f': s += "\\f"; break;
    case '\n': s += "\\n"; break;
    case '\r': s += "\\r"; break;
    case '\t': s += "\\t"; break;
    case '\v': s += "\\v"; break;
    case '\\': s += "\\\\"; break;
    case '\'': s += "\\'"; break;
    case '\"': s += "\\\""; break;
    case '\?': s += "\\\?"; break;
    default:   s += c; break;
    }
}


std::string Util::UnescapeWithQuote(const char* s)
{
    std::string res;
    res.reserve(strlen(s) * 2);
    res += '"';
    while (char c = *s++) {
        unescape_char(res, c);
    }
    res += '"';
    return res;
}

std::string Util::Quote(const std::string& s)
{
	std::ostringstream ss;
	ss << std::quoted(s);
	return ss.str();
}

std::string Util::EscapePython(std::string_view s)
{
	std::string res;
	res.reserve(s.length());
	for (const char c : s) {
		const auto uc = (unsigned char)c;
		if (c == '\\' || c == '\'' || c == '"') {
			res += '\\';
			res += c;
		}
		else if (uc < 0x20 || uc == 0x7f) {
			res += std::format("\\x{:02x}", uc);
		}
		else {
			res += c;
		}
	}
	return res;
}

bool Util::IsDartIdentifier(const std::string& name)
{
	return !name.empty() && !std::isdigit((unsigned char)name[0])
		&& std::ranges::all_of(name, [](unsigned char ch) { return std::isalnum(ch) || ch == '_' || ch == '$'; });
}

bool Util::IsKeyword(const std::string& name)
{
	static const std::set<std::string> keywords{ "assert", "break", "case", "catch", "class", "const", "continue", "default", "do", "else", "enum",
		"extends", "false", "final", "finally", "for", "if", "in", "is", "new", "null", "rethrow", "return", "super", "switch", "this", "throw", "true", "try",
		"var", "void", "while", "with", "abstract", "as", "covariant", "deferred", "export", "extension", "external", "factory", "get", "implements", "import",
		"interface", "late", "library", "mixin", "operator", "part", "required", "set", "static", "typedef" };
	return keywords.contains(name);
}

std::string Util::FreePublicName(const std::string& name, const std::function<bool(const std::string&)>& isTaken)
{
	const auto publicName = name.substr(name.find_first_not_of('_'));
	auto freeName = publicName;
	for (int number = 2; isTaken(freeName) || IsKeyword(freeName); ++number)
		freeName = publicName + std::to_string(number);
	return freeName;
}

std::string Util::IndentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += (line.empty() ? "" : "  ") + line + "\n";
	return result;
}

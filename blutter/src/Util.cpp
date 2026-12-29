#include "pch.h"
#include "Util.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <platform/unicode.h>

static void unescape_char(std::string& s, char c)
{
    switch (c)
    {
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
    default:   s += (unsigned char)c < 0x20 || c == 0x7f ? std::format("\\x{:02x}", c) : std::string(1, c); break;
    }
}


std::string Util::Utf8(const dart::String& text)
{
    return { text.ToCString(), (size_t)dart::Utf8::Length(text) };
}

std::string Util::UnescapeWithQuote(const std::string& text)
{
    std::string res;
    res.reserve(text.size() * 2);
    res += '"';
    for (const char c : text) {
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
	const auto start = name.find_first_not_of("_0123456789");
	if (start == std::string::npos)
		return name;
	const auto publicName = name.substr(start);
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

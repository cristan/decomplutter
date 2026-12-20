#include "pch.h"
#include "Util.h"
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cctype>
#include <functional>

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


std::string Util::Unescape(const std::string& s)
{
	std::string res;
	res.reserve(s.length() * 2);
    for (char c : s) {
        unescape_char(res, c);
    }
	return res;
}

std::string Util::Unescape(const char* s)
{
    std::string res;
    res.reserve(strlen(s) * 2);
    while (char c = *s++) {
        unescape_char(res, c);
    }
    return res;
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

std::string Util::Unquote(const std::string& s)
{
	std::string result;
	std::istringstream ss(s);
	ss >> std::quoted(result);
	return result;
}

bool Util::IsDartIdentifier(const std::string& name)
{
	return !name.empty() && !std::isdigit((unsigned char)name[0])
		&& std::ranges::all_of(name, [](unsigned char ch) { return std::isalnum(ch) || ch == '_' || ch == '$'; });
}

std::string Util::FreePublicName(const std::string& privateName, const std::function<bool(const std::string&)>& isTaken)
{
	const auto publicName = privateName.substr(privateName.find_first_not_of('_'));
	auto name = publicName;
	for (int number = 2; isTaken(name); ++number)
		name = publicName + std::to_string(number);
	return name;
}

std::string Util::IndentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += (line.empty() ? "" : "  ") + line + "\n";
	return result;
}

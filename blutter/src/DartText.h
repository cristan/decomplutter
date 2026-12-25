#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

class DartFnBase;

// Dart code with references to the closures it uses.
class DartText {
public:
	using Piece = std::variant<std::string, const DartFnBase*>;

	DartText() = default;
	DartText(std::string text);
	DartText(const char* text) : DartText(std::string(text)) {}
	DartText(const DartFnBase* closure) : pieces{ closure } {}

	DartText& operator+=(const DartText& other);
	friend DartText operator+(DartText text, const DartText& other) { return std::move(text += other); }
	bool operator==(const DartText&) const = default;

	bool Contains(std::string_view text) const;
	std::optional<DartText> WithoutPrefix(std::string_view prefix) const;
	int UseCount(const DartFnBase* closure) const;
	DartText IndentedByTwo() const;
	// Returns the code with the Dart of each closure where it is used, its later lines indented like the line it is used on.
	std::string WithClosures(const std::unordered_map<const DartFnBase*, std::string>& dartOfClosure) const;

private:
	std::vector<Piece> pieces;

	friend auto membersOf(DartText& text) { auto& [pieces] = text; return std::tie(pieces); }
};

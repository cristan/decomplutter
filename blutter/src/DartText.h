#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

class DartFnBase;
struct SsaValue;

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
	bool operator==(const DartText& other) const { return pieces == other.pieces; }

	bool Contains(std::string_view text) const;
	std::optional<DartText> WithoutPrefix(std::string_view prefix) const;
	void MarkAsDartOf(const SsaValue* value);
	// Returns what follows the Dart of the value, such as `.length` in `arg0.length`, or nothing when the text doesn't start with it.
	std::optional<DartText> AfterDartOf(const SsaValue* value) const;
	int UseCount(const DartFnBase* closure) const;
	bool UsesClosures() const;
	DartText IndentedByTwo() const;
	// Returns the code with the Dart of each closure where it is used, its later lines indented like the line it is used on.
	std::string WithClosures(const std::unordered_map<const DartFnBase*, std::string>& dartOfClosure) const;

private:
	std::vector<Piece> pieces;
	struct EndOfValue {
		const SsaValue* value;
		size_t pieceCount;
		size_t sizeOfLastPiece;
	};
	std::vector<EndOfValue> valuesAtStart;

	friend auto membersOf(DartText& text) { auto& [pieces, valuesAtStart] = text; return std::tie(pieces); }
};

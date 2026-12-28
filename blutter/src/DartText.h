#pragma once
#include <compare>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

class DartFnBase;
struct SsaValue;

// creationNumber counts the earlier places in the function's code that create the same closure, as each can capture other variables.
// It's 0 for a closure that captures nothing.
struct CreatedClosure {
	const DartFnBase* closure;
	int creationNumber;

	auto operator<=>(const CreatedClosure&) const = default;
};

// Arguments of a call that decomplutter can't write.
enum class UnknownPart { Arguments, TypeArguments };

// Dart code that keeps track of the closures it uses and the arguments it lacks.
class DartText {
public:
	using Piece = std::variant<std::string, CreatedClosure, UnknownPart>;

	DartText() = default;
	DartText(std::string text);
	DartText(const char* text) : DartText(std::string(text)) {}
	DartText(const CreatedClosure& closure) : pieces{ closure } {}
	DartText(UnknownPart part) : pieces{ part } {}

	DartText& operator+=(const DartText& other);
	friend DartText operator+(DartText text, const DartText& other) { return std::move(text += other); }
	bool operator==(const DartText& other) const { return pieces == other.pieces; }

	bool Contains(std::string_view text) const;
	bool HasUnknownArguments() const;
	// Returns nothing when it uses closures or lacks arguments.
	std::optional<std::string> String() const;
	std::optional<DartText> WithoutPrefix(std::string_view prefix) const;
	void MarkAsDartOf(const SsaValue* value);
	// Returns what follows the Dart of the value, such as `.length` in `arg0.length`, or nothing when the text doesn't start with it.
	std::optional<DartText> AfterDartOf(const SsaValue* value) const;
	int UseCount(const CreatedClosure& closure) const;
	bool UsesClosures() const;
	DartText IndentedByTwo() const;
	// Returns the code with the Dart of each closure where it is used, its later lines indented like the line it is used on.
	std::string WithClosures(const std::map<CreatedClosure, std::string>& dartOfClosure) const;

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

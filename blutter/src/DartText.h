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

	bool HasUnknownArguments() const;
	// Returns nothing when it uses closures or lacks arguments.
	std::optional<std::string> String() const;
	std::optional<DartText> WithoutPrefix(std::string_view prefix) const;
	void MarkAsDartOf(const SsaValue* value);
	// Returns what follows the Dart of the value, such as `.length` in `arg0.length`, or nothing when the text doesn't start with it.
	std::optional<DartText> AfterDartOf(const SsaValue* value) const;
	// Returns the variable's name as code that reads it.
	static DartText Variable(std::string name);
	// When the text is only a variable, a value that replaces it gets parentheses if its precedence is lower.
	DartText AsOperand(int precedence) const;
	// Marks what it reads as code that Dart doesn't always run, such as what follows `??`.
	DartText AsConditional() const;
	// Returns a name for each read, in the order of the text.
	std::vector<std::string> VariablesRead() const;
	bool ReadsConditionally(const std::string& variable) const;
	// Returns the text with the value where it reads the variable.
	DartText WithVariableReplaced(const std::string& name, const DartText& value, int precedenceOfValue) const;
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
	struct VariableRead {
		std::string name;
		size_t piece;
		size_t position;
		int precedence;
		bool isConditional;
	};
	std::vector<VariableRead> variableReads;

	friend auto membersOf(DartText& text) { auto& [pieces, valuesAtStart, variableReads] = text; return std::tie(pieces); }
};

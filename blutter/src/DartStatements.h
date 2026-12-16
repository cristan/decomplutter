#pragma once
#include <string>
#include <vector>

struct DartStatement {
	enum Kind {
		Simple,
		Return,   // text, which leaves the function
		If,       // body when condition holds, and elseBody otherwise
		Labeled,  // body, which a Break to the same block leaves
		Break,
	} kind;
	std::string text;
	std::string condition;
	std::string oppositeCondition;
	// The block of the code after the Labeled statement.
	int block = -1;
	std::vector<DartStatement> body;
	std::vector<DartStatement> elseBody;
};

// Removes the Breaks to the block that end the statements, and labels the statements when other Breaks to it remain.
std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block);

// Returns the statements as Dart, such as `if (arg0 == null) {\n  return "none";\n}`.
// The else statements follow the if statement without an `else` when its body never reaches its end.
std::vector<std::string> DartTexts(const std::vector<DartStatement>& statements);

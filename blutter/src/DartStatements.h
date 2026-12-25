#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

struct DartStatement {
	enum Kind {
		Simple,
		Declare,  // the variable, with text as its type
		Assign,   // the value to the variable, after text when that declares the variable
		Return,   // text, which leaves the function
		If,       // body when condition holds, and elseBody otherwise
		Labeled,  // body, which a Break to the same block leaves
		Break,
		Loop,       // body, which repeats while condition holds, or until a BreakLoop when it has none
		BreakLoop,
		Continue,
	} kind;
	DartText text;
	std::string variable = {};
	Expression value = {};
	std::optional<Condition> condition;
	// The block of the code after the Labeled statement, or the loop's header.
	int block = -1;
	std::vector<DartStatement> body;
	std::vector<DartStatement> elseBody;
	// The addresses of the instructions that its text or condition stands for.
	std::set<uint64_t> instructionAddrs = {};
};

std::set<uint64_t> InstructionAddrsOf(const std::vector<DartStatement>& statements);

// Removes the Breaks to the block that end the statements, and labels the statements when other Breaks to it remain.
std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block);

// Merges an if statement with another that is all one of its branches has, when both lead to the same code.
DartStatement WithMergedTests(DartStatement ifStatement);

// Returns nothing unless the statements have exactly one Break to the block, and it is outside loops.
std::optional<std::vector<DartStatement>> WithCodeInPlaceOfBreak(const std::vector<DartStatement>& statements, int block, const std::vector<DartStatement>& codeOfBlock);

DartStatement LoopOver(std::vector<DartStatement> body, int header);

// Returns the statements as Dart, such as `if (arg0 == null) {\n  return "none";\n}`.
// The else statements follow the if statement without an `else` when its body never reaches its end.
std::vector<DartText> DartTexts(const std::vector<DartStatement>& statements);

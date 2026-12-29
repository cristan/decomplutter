#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <vector>

inline const DartText ReturnWithoutValue = "return;";
inline const DartText Rethrow = "rethrow;";

struct DartStatement {
	enum Kind {
		Simple,
		Declare,  // the variable, with text as its type
		Assign,   // the value to the variables, after text when that declares the variable, of which there is then one
		Return,   // leaves the function with the value, or is text such as `return;`
		If,       // body when condition holds, and elseBody otherwise
		Switch,   // the Case in body that matches the value, until its end or a Break to the same block
		Case,     // body, for the values in constants, and if isDefault also for all values that no Case has
		Labeled,  // body, which a Break to the same block leaves
		Break,
		Loop,       // body, which repeats while condition holds, for each event of the stream in value with the variable that text declares, or until a BreakLoop when it has neither
		BreakLoop,
		Continue,
		Try,        // body, with its Catch statements and Finally in elseBody
		Catch,      // body when the `try` before it throws, with its type and variables in text
		Finally,    // body, after the `try` before it however that ends
	} kind;
	DartText text;
	std::vector<std::string> variables = {};
	size_t timesRead = 0;
	Expression value = {};
	std::optional<Condition> condition;
	std::vector<std::string> constants = {};
	bool isDefault = false;
	// Set for a `return` without a value or with a constant.
	bool returnsConstant = false;
	// The block of the code after the Labeled or Switch statement, the loop's header, or the catch block of a Try.
	int block = -1;
	std::vector<DartStatement> body;
	std::vector<DartStatement> elseBody;
	// The addresses of the instructions that its text or condition stands for.
	std::set<uint64_t> instructionAddrs = {};
	std::set<std::string> variablesRead = {};
	// Only calls and stores have one.
	std::optional<uint64_t> addr = {};
	// The calls in a Try whose errors it catches, and those whose errors it doesn't. Both are empty if it catches all of them.
	std::set<uint64_t> caughtAddrs = {};
	std::set<uint64_t> uncaughtAddrs = {};
	std::string note = {};
};

std::set<std::string> VariablesReadIn(const std::vector<DartStatement>& statements);

// Returns how many times the Dart of the statements reads the variable.
size_t CountReads(const std::vector<DartStatement>& statements, const std::string& variable);

// Puts the value where the statements read the variable.
std::vector<DartStatement> WithVariableReplaced(std::vector<DartStatement> statements, const std::string& variable, const Expression& value);

bool CanReachEnd(const std::vector<DartStatement>& statements);

std::set<uint64_t> InstructionAddrsOf(const std::vector<DartStatement>& statements);

// Removes the Breaks to the block that end the statements. If others remain, labels the statements from the first that contains one.
std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block);

// Merges an if statement with another that is all one of its branches has, when both lead to the same code.
DartStatement WithMergedTests(DartStatement ifStatement);

// Merges Case statements that do the same, also with the one that isDefault.
std::vector<DartStatement> WithEqualCasesMerged(std::vector<DartStatement> cases);

// Returns whether the statements have exactly one Break to the block, and it is inside one of them but outside loops and `try` statements.
bool HasOneNestedBreak(const std::vector<DartStatement>& statements, int block);

std::vector<DartStatement> WithCodeInPlaceOfBreak(std::vector<DartStatement> statements, int block, std::vector<DartStatement> codeOfBlock);

bool HasUncaughtErrors(const std::vector<DartStatement>& statements);

bool MayBecomeFinally(std::vector<DartStatement> catchClauses);

// Makes guard clauses until no statement from the first to the last with a caught call throws uncaught errors, or changes nothing.
std::vector<DartStatement> WithGuardClauses(std::vector<DartStatement> statements, const std::function<bool(const DartStatement&)>& hasCaughtCall, const std::function<bool(const DartStatement&)>& throwsUncaughtError);

// Writes `finally` for code that the compiler copied to each way out of a `try`.
std::vector<DartStatement> WithFinallyClauses(std::vector<DartStatement> statements);

// Moves a variable's declaration to before the `try` when code outside the `try` body reads it.
std::vector<DartStatement> WithDeclarationsBeforeTry(std::vector<DartStatement> statements);

// Writes if and switch statements as expressions when they only choose a value,
// and moves values into a next statement that only returns, assigns or tests them.
std::vector<DartStatement> WithChoicesAsValues(std::vector<DartStatement> statements);

// Adds a note to each statement whose errors the `try` around it doesn't catch.
// Returns nothing when notes on statements can't say which errors are caught.
std::optional<std::vector<DartStatement>> WithNotesOnUncaughtErrors(std::vector<DartStatement> statements);

DartStatement LoopOver(std::vector<DartStatement> body, int header);

DartStatement AwaitForOver(const Expression& stream, const DartText& eventDeclaration, std::vector<DartStatement> body, int header);

// Returns the statements as Dart, such as `if (arg0 == null) {\n  return "none";\n}`.
// The else statements follow the if statement without an `else` when its body never reaches its end.
// Leaves out a `return;` at the end.
std::vector<DartText> DartTexts(const std::vector<DartStatement>& statements);

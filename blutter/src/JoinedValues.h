#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

class EvaluationOrder;
class FunctionCfg;
class FunctionInstructions;
class FunctionValues;
class NullChecks;
class Operations;
struct ShownAssembly;
struct SsaValue;

// A variable for a value that depends on the path by which the code reached its block.
struct JoinVariable {
	struct Assignment {
		Expression value;
		Consumed consumed;
	};
	std::string name;
	// The type it is declared with, such as `MarkdownStyleSheet` or `dynamic`.
	std::string type;
	// The value has no text after a block that keeps the variable as it is.
	std::map<int, Assignment> assignmentAfterBlock;
};

// The values that depend on the path the code took, with the variables that Dart needs for them.
class JoinedValues {
public:
	JoinedValues(const FunctionInstructions& code, const Operations& operations, const EvaluationOrder& order, const NullChecks& nullChecks, const ShownAssembly& shown, FunctionValues& values,
		std::set<std::string>& takenNames, bool describesUnwritableValues);

	std::optional<Expression> VariableRead(SsaValue* value, Consumed& consumed);
	bool HasVariable(SsaValue* value) const { return variables.contains(value); }
	const JoinVariable& VariableOf(SsaValue* value) const { return variables.at(value); }
	// Works out what each path sets the variable of a value that changes in a loop to, and returns whether that can be written.
	bool AssignLoopVariable(SsaValue* value);
	// Returns what the path through the block sets the variable of a joined value to, or nothing when that can't be written there.
	std::optional<JoinVariable::Assignment> AssignmentAtEndOf(int block, SsaValue* joinedValue, SsaValue* assigned);

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const Operations& operations;
	const EvaluationOrder& order;
	const NullChecks& nullChecks;
	const ShownAssembly& shown;
	FunctionValues& values;
	std::set<std::string>& takenNames;
	bool describesUnwritableValues;
	std::map<SsaValue*, JoinVariable> variables;

	bool assignOnEachPath(SsaValue* value, JoinVariable& variable);
	std::string suggestedNameOfJoinedValue(SsaValue* value) const;
	bool canBeReadAtEndOf(int block, const std::set<uint64_t>& instructions) const;
};

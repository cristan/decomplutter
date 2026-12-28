#pragma once
#include "DartExpression.h"
#include "DartStatements.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class AsmWriter;
class DartNames;
class FunctionStatements;

// A `switch` that jumps through a table.
struct TableSwitch {
	SwitchedValue switched;
	const JumpThroughTableInstr* jump;
	// The blocks that check the range of the value, if any, and then the one that jumps.
	std::vector<int> blocks;
	// The block that all range checks go to for values outside their range, if there are any checks.
	std::optional<int> defaultBlock;
	std::set<uint64_t> instructionAddrs;
	std::set<SsaValue*> valuesRead;
};

inline const DartText Rethrow = "rethrow;";

// The Dart of a value a function returns that it computes, and what EmitterStats counts it as.
struct ComputedReturn {
	Expression value;
	EmitterOutcome outcome;
	std::set<uint64_t> instructionAddrs;
	std::set<SsaValue*> valuesRead;
};

// Writes a block's code before that of the blocks it dominates, so every variable is declared before its uses and in their scope.
// It follows Norman Ramsey, "Beyond Relooper: recursive translation of unstructured control flow to structured control flow" (2022).
class BodyEmitter {
public:
	BodyEmitter(const FunctionInstructions& code, FunctionStatements& functionStatements, EmitterStats& stats);

	// Writes the conditions of if statements, and returns the blocks whose condition can't be written.
	// Adds what conditions, join variables and returns use to consumed.
	std::set<int> writeConditions();

	// Returns the instruction that sets the flags the block's branch tests, or the branch itself when that instruction isn't known.
	ILInstr* ConditionInstruction(int block) const;

	std::vector<DartStatement> Statements();
	bool WroteAllReturns() const { return allReturnsWritten; }
	bool WroteAllTries() const { return allTriesWritten; }
	// Returns the values that change in a loop in a way that can't be written.
	const std::set<SsaValue*>& UnwrittenLoopVariables() const { return unwrittenLoopVariables; }

	bool ComputesReturnOf(int block) const { return computedReturnOfBlock.contains(block); }
	bool HasConditionInAssembly(int block) const { return blocksWithConditionInAssembly.contains(block); }
	bool WroteBranch() const { return !conditionOfBlock.empty() || !switchStartingAt.empty(); }

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const SsaReachingDefs& reaching;
	const FunctionStatements& functionStatements;
	const DartNames& names;
	const std::map<uint64_t, DartCall>& callAt;
	const std::map<uint64_t, DartText>& storeAt;
	const std::map<uint64_t, DartText>& unsetFieldCommentAt;
	const std::map<uint64_t, std::set<uint64_t>>& instructionsOfStatement;
	const std::map<uint64_t, std::set<SsaValue*>>& valuesReadByStatement;
	Consumed& consumed;
	FunctionValues& values;
	AsmWriter& asmWriter;
	EmitterStats& stats;
	// The blocks that each block is the immediate dominator of, in reverse postorder.
	std::vector<std::vector<int>> immediatelyDominatedBlocks;
	std::unordered_map<int, uint64_t> retAddrOfBlock;
	std::unordered_map<int, ComputedReturn> computedReturnOfBlock;
	std::map<int, Condition> conditionOfBlock;
	std::map<int, std::set<uint64_t>> instructionsOfCondition;
	std::map<int, std::set<SsaValue*>> valuesReadByCondition;
	std::set<int> blocksWithUnwrittenCondition;
	std::map<int, TableSwitch> switchStartingAt;
	std::map<int, int> firstBlockOfSwitch;
	std::set<int> blocksWithConditionInAssembly;
	std::set<SsaValue*> unwrittenLoopVariables;
	// A loop whose statements are being written, and the block that is written after it.
	struct OpenLoop {
		int header;
		std::optional<int> blockAfter;
	};
	std::vector<OpenLoop> openLoops;
	bool allReturnsWritten = true;
	bool allTriesWritten = true;

	void computeReturns();
	void addJoinedValuesOfAssignments();
	std::vector<SsaValue*> joinedValuesWhere(const std::function<bool(int block)>& predicate) const;
	void writeSwitchedValue(int block, const JumpThroughTableInstr* jump);
	void addRangeChecks(TableSwitch& tableSwitch) const;
	int firstBlockOf(int block) const;
	void findImmediatelyDominatedBlocks();
	bool needsIfStatement(int block) const;
	bool isConsumedBranch(int block) const;
	// Returns whether the branch jumps past an instruction that is shown as assembly.
	bool skipsAssembly(int block) const;
	bool endsWithCallFor(SsaValue* value, const std::vector<DartStatement>& statements) const;
	std::optional<Expression> takeCallAtEnd(SsaValue* value, std::vector<DartStatement>& out, DartStatement& reader);
	void moveCallAtEndIntoAssignment(int from, int to, std::vector<DartStatement>& statementsOfBlock, std::vector<DartStatement>& assignments);
	void moveCallAtEndIntoCondition(int block, DartStatement& ifStatement, std::vector<DartStatement>& out);
	const AwaitForLoop* awaitForLoopWith(int block, int AwaitForLoop::* member) const;
	bool isJoin(int block) const;
	bool isWrittenAfterOpenLoop(int block) const;
	bool isLoopEnteredFromOnePlace(int block) const { return code.AllLoops().StartingAt(block) != nullptr && !isJoin(block); }
	bool endsOrRepeatsLoop(int block) const;
	bool readsVariablesOf(const Loop& loop, int blockAfter) const;
	// Returns whether the code from blockAfter on jumps to a block that the loop itself also jumps to.
	bool leadsToOtherBlockAfter(const Loop& loop, int blockAfter) const;
	void declareJoinedValues(const std::vector<SsaValue*>& joinedValues, std::vector<DartStatement>& out) const;
	void writeFrom(std::optional<int> block, std::vector<DartStatement>& out);
	void writeAssignments(int from, int to, std::vector<DartStatement>& out) const;

	// These return the block whose code comes next in out, if any.
	std::optional<int> writeLoop(const Loop& loop, std::vector<DartStatement>& out);
	std::optional<int> writeAwaitFor(const AwaitForLoop& loop, std::vector<DartStatement>& out);
	std::optional<int> writeBlock(int block, std::vector<DartStatement>& out);
	// Puts the statements whose errors the catch block catches in a `try`.
	std::vector<DartStatement> withTry(std::vector<DartStatement> statements, int catchBlock);
	std::vector<DartStatement> catchClauses(std::vector<DartStatement> statements, int catchBlock) const;
	DartStatement catchClause(std::vector<DartStatement> body, const DartText& type, int catchBlock) const;
	std::optional<int> writeGoTo(int to, std::vector<DartStatement>& out);
	std::optional<int> writeBranch(int block, std::vector<DartStatement>& statementsOfBlock, std::vector<DartStatement>& out);
	std::optional<int> writeJump(int from, int to, std::vector<DartStatement>& out);
	DartStatement switchStatement(const TableSwitch& tableSwitch);

	std::vector<DartStatement> statementsOf(int block) const;
	std::set<std::string> variablesOf(const std::set<SsaValue*>& valuesRead) const;
	std::optional<Condition> conditionWhereTaken(int block, Consumed& conditionConsumed);
	std::optional<Condition> dartConditionWhereTaken(int block, Consumed& conditionConsumed);
	void writeReturn(int block, std::vector<DartStatement>& out);
};

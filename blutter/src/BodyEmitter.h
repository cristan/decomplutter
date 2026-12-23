#pragma once
#include "DartExpression.h"
#include "DartStatements.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "il.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartNames;
class FunctionInstructions;
class FunctionValues;

inline const DartText ReturnWithoutValue = "return;";

// A Dart condition and its opposite, such as `arg0 < 0` and `arg0 >= 0`.
struct Condition {
	DartText text;
	DartText opposite;

	Condition Negated() const { return { opposite, text }; }
};

// The Dart of a value a function returns that it computes, and the tally of EmitterStats that counts it.
struct ComputedReturn {
	DartText text;
	int* tally;
};

// Writes a block's code before that of the blocks it dominates, so every variable is declared before its uses and in their scope.
// It follows Norman Ramsey, "Beyond Relooper: recursive translation of unstructured control flow to structured control flow" (2022).
class BodyEmitter {
public:
	BodyEmitter(const FunctionInstructions& code, FnParams& params,
		bool isRecovered, bool isGenerativeConstructor, const DartNames& names,
		const std::map<uint64_t, DartCall>& callAt, const std::map<uint64_t, DartText>& storeAt, const std::unordered_map<int, uint64_t>& retAddrOfBlock,
		const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock, Consumed& consumed, FunctionValues& values, EmitterStats& stats);

	// Writes the conditions of if statements, and returns the blocks whose condition can't be written.
	// Adds what conditions and join variables use to consumed.
	std::set<int> writeConditions();

	// Returns the instruction that sets the flags the block's branch tests, or the branch itself when that instruction isn't known.
	ILInstr* ConditionInstruction(int block) const;

	std::optional<std::vector<DartStatement>> Statements();

	bool WroteBranch() const { return !conditionOfBlock.empty(); }

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	FnParams& params;
	bool isRecovered;
	bool isGenerativeConstructor;
	const DartNames& names;
	const std::map<uint64_t, DartCall>& callAt;
	const std::map<uint64_t, DartText>& storeAt;
	const std::unordered_map<int, uint64_t>& retAddrOfBlock;
	const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock;
	Consumed& consumed;
	FunctionValues& values;
	EmitterStats& stats;
	// The blocks that each block is the immediate dominator of, in reverse postorder.
	std::vector<std::vector<int>> immediatelyDominatedBlocks;
	std::map<int, Condition> conditionOfBlock;
	bool allReturnsWritten = true;

	void addJoinedValuesOfAssignments();
	std::vector<SsaValue*> joinedValuesWhere(const std::function<bool(int block)>& predicate) const;
	bool needsIfStatement(int block) const;
	bool isConsumedBranch(int block) const;
	bool isJoin(int block) const { return cfg.ReachablePreds(block).size() > 1; }
	void writeFrom(int block, std::vector<DartStatement>& out);
	void writeReturnOrBranch(int block, std::vector<DartStatement>& out);
	void writeJump(int from, int to, std::vector<DartStatement>& out);
	std::vector<DartStatement> statementsOf(int block) const;
	std::optional<Condition> takenCondition(int block);
	CompareInstr* lastCompareIn(int block) const;
	std::optional<Condition> conditionOfLastCompare(int block, arm64_cc cc);
	std::optional<Condition> conditionOfSameObject(CompareInstr* compare);
	std::optional<std::string> intAt(uint64_t addr, A64::Register reg);
	void writeReturn(int block, std::vector<DartStatement>& out);
};

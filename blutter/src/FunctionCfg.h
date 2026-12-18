#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class AnalyzedFnData;

enum class BranchCond {
	Eq, Ne,
	SLt, SLe, SGt, SGe,       // signed
	ULt, ULe, UGt, UGe,       // unsigned (rendered with a u marker)
	BitZero, BitNonZero,      // mask/bit test
	IsSmi, NotSmi,            // tbz/tbnz on the tag bit
	RawFlags,                 // opaque: no condition recovered
};

// The predicate that is true on a block's branch-taken edge (succs[0]). lhs and rhs are
// already-rendered operands; cond keeps signed, unsigned and the tag/bit tests apart so
// nothing collapses onto a wrong operator. An unresolved condition is never printed.
struct BranchCondition {
	BranchCond cond;
	std::string lhs;
	std::string rhs;
	bool resolved;
	uint64_t terminatorAddr;
	uint64_t trueTarget;

	std::string ToString() const;
};

struct CfgBlock {
	uint64_t startAddr;
	std::vector<int> succs;
	std::vector<int> preds;
	std::optional<BranchCondition> branch;
};

// Basic blocks and dominator tree of one analyzed function, built from its
// machine instructions. A loop is a back edge: an edge whose target dominates its source.
// A branch that lands within the IL instruction it is part of, or right after it, adds no edge,
// such as the one that skips a store's write barrier.
// Neither does the branch of a stack-overflow check or an inline allocation to its slow path at the function's end:
// that slow path, which jumps back, drops out as unreachable.
class FunctionCfg {
public:
	static FunctionCfg Build(AnalyzedFnData& fnData);

	int LoopCount() const;
	// Terminator address -> rendered taken-edge condition, for the resolved branches only.
	std::unordered_map<uint64_t, std::string> RecoveredConditions() const;

	// A reachable cycle that is entered other than through a dominating header. The SSA
	// construction declines such functions because its fill schedule yields minimal SSA
	// only for reducible control flow.
	bool IsIrreducible() const;

	// Whether the block is the slow path that a stack-overflow check or an inline allocation jumps to.
	bool IsSlowPath(int block) const { return slowPaths.contains(block); }

	// Whether a branch within the instruction's block can skip it, such as the call in a store's write barrier.
	bool IsSkippable(uint64_t addr) const { return skippableAddrs.contains(addr); }

	const std::vector<CfgBlock>& Blocks() const { return blocks; }
	// Immediate dominator per block; the entry maps to itself, an unreachable block to -1.
	const std::vector<int>& Idom() const { return idom; }
	// Immediate post-dominator per block: the nearest block every path from here must reach
	// before leaving the function — the follow/join of a conditional at this block. A block
	// maps to -1 when it has no such block: an unreachable block, a block that reaches no exit,
	// and a conditional whose two arms leave the function without rejoining at any real block.
	const std::vector<int>& Ipdom() const { return ipdom; }
	// Blocks in postorder of the forward DFS from the entry; unreachable blocks are absent.
	const std::vector<int>& PostOrder() const { return postorder; }

	// Returns the block that holds the address, or -1 when the address is before the first block.
	int BlockOf(uint64_t addr) const;
	std::vector<int> ReachablePreds(int block) const;
	uint64_t BlockEnd(int block) const;

	bool IsLoopHeader(int block) const;        // block has a back edge into it
	bool InLoop(int header, int block) const;  // block is in body(header)
	int LoopFollow(int header) const;          // break target, or -1
	const std::vector<int>& LoopBody(int header) const;   // body blocks of a header

private:
	FunctionCfg() = default;
	bool Dominates(int dominator, int block) const;
	void ComputeIpdom();
	void ComputeLoops();

	std::vector<CfgBlock> blocks;
	uint64_t end = 0;
	// Immediate dominator per block; the entry maps to itself, an unreachable block to -1.
	std::vector<int> idom;
	std::vector<int> ipdom;
	std::vector<int> postorder;
	std::unordered_map<int, std::vector<int>> loopBody;
	std::unordered_map<int, int> loopFollow;
	std::unordered_set<int> slowPaths;
	std::unordered_set<uint64_t> skippableAddrs;
};

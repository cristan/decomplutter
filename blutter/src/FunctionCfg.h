#pragma once
#include "AwaitForLoop.h"
#include "Yield.h"
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class AnalyzedFnData;
struct CallInTry;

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
	// The catch blocks that the runtime can jump to while the block runs.
	std::vector<int> catchBlocks;
	// The blocks that the runtime can jump from when the block is a catch block.
	std::vector<int> throwingBlocks;
	std::optional<BranchCondition> branch;

	std::vector<int> SuccsAndCatchBlocks() const;
	std::vector<int> PredsAndThrowingBlocks() const;
};

// A call from which the runtime can jump to a catch block.
struct ReachableCallInTry {
	// The address of the call, or of the instruction that jumps to the slow path with the call.
	uint64_t addr;
	int block;
	int catchBlock;
	const CallInTry* call;
};

// Basic blocks and dominator tree of one analyzed function, built from its
// machine instructions. A loop is a back edge: an edge whose target dominates its source.
// A branch that lands within the IL instruction it is part of, or right after it, adds no edge,
// such as the one that skips a store's write barrier.
// Neither does the branch of a stack-overflow check or an inline allocation to its slow path at the function's end:
// that slow path, which jumps back, drops out as unreachable.
// succs and preds leave out the jumps of the runtime to catch blocks, but dominators, postorder and loops count them.
class FunctionCfg {
public:
	static FunctionCfg Build(AnalyzedFnData& fnData);

	// Leaves out the code that the loops' `await for` implies.
	void HideCodeImpliedBy(std::vector<AwaitForLoop> loops);
	const std::vector<AwaitForLoop>& AwaitForLoops() const { return awaitForLoops; }
	// Leaves out the returns of an `async*` function whose listener has cancelled its subscription.
	void HideCodeImpliedBy(std::vector<Yield> yields);
	const std::vector<Yield>& Yields() const { return yields; }

	bool HasLoop() const;
	// Terminator address -> rendered taken-edge condition, for the resolved branches only.
	std::unordered_map<uint64_t, std::string> RecoveredConditions() const;

	// A reachable cycle that is entered other than through a dominating header. The SSA
	// construction declines such functions because its fill schedule yields minimal SSA
	// only for reducible control flow.
	bool IsIrreducible() const { return isIrreducible; }

	// Whether the block is the slow path that a stack-overflow check or an inline allocation jumps to, or code that an `await for` or `yield` implies.
	bool NeedsNoDart(int block) const { return blocksWithoutDart.contains(block); }

	bool HasCatchBlock() const { return !reachableCallsInTry.empty(); }
	bool IsCatchBlock(int block) const { return !blocks[block].throwingBlocks.empty(); }
	// Ordered by address.
	const std::vector<ReachableCallInTry>& ReachableCallsInTry() const { return reachableCallsInTry; }
	std::vector<ReachableCallInTry> CallsCaughtBy(int catchBlock) const;
	// Returns the innermost catch block that every path to the block goes through, itself included.
	std::optional<int> CatchBlockAround(int block) const;
	// Returns the address where each operand of the block's phis gets its value: the end of a block before it, or a call that throws.
	std::vector<uint64_t> EndsOfPathsInto(int block) const;

	bool EndsInThrowingStubCall(int block) const { return throwingStubCallBlocks.contains(block); }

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
	std::vector<int> ReachablePredsAndThrowingBlocks(int block) const;
	uint64_t BlockEnd(int block) const;

	bool IsLoopHeader(int block) const; // block has a back edge into it
	bool Dominates(int dominator, int block) const;

private:
	FunctionCfg() = default;
	void computeDominators();
	void ComputeIpdom();
	bool hasIrreducibleCycle() const;
	void hideEdges(const std::set<std::pair<int, int>>& edges);

	std::vector<CfgBlock> blocks;
	uint64_t end = 0;
	std::vector<int> idom;
	std::vector<int> ipdom;
	std::vector<int> postorder;
	bool isIrreducible = false;
	std::unordered_set<int> blocksWithoutDart;
	std::vector<AwaitForLoop> awaitForLoops;
	std::vector<Yield> yields;
	std::vector<ReachableCallInTry> reachableCallsInTry;
	std::unordered_set<int> throwingStubCallBlocks;
	std::unordered_set<uint64_t> skippableAddrs;
};

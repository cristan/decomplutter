#pragma once
#include <cstdint>
#include <vector>

class AnalyzedFnData;

struct CfgBlock {
	uint64_t startAddr;
	std::vector<int> succs;
	std::vector<int> preds;
};

// Basic blocks and dominator tree of one analyzed function, built from its
// machine instructions. A loop is a back edge: an edge whose target dominates its source.
// Dart AOT puts allocation and type-test slow paths at the function tail and rejoins
// the fast path with a backward branch; the rejoin target is also reached on the fast
// path, so it does not dominate the slow path and the rejoin is not counted as a loop.
// The stack-overflow guard is skipped while building, so its branch adds no edge and
// its slow path drops out as unreachable.
class FunctionCfg {
public:
	static FunctionCfg Build(AnalyzedFnData& fnData);

	int ReachableBlockCount() const;
	int LoopCount() const;

private:
	FunctionCfg() = default;
	bool Dominates(int dominator, int block) const;

	std::vector<CfgBlock> blocks;
	// Immediate dominator per block; the entry maps to itself, an unreachable block to -1.
	std::vector<int> idom;
};

#pragma once
#include <map>
#include <optional>
#include <set>

class FunctionCfg;

struct Loop {
	int header;
	std::set<int> blocks;
};

// The loops of a function whose control flow is reducible, so each loop is entered only at its header.
class Loops {
public:
	explicit Loops(const FunctionCfg& cfg);

	const Loop* StartingAt(int block) const;
	const Loop* InnermostAround(int block) const;
	// Returns the block to write after the loop, or null when the code doesn't show which one that is.
	std::optional<int> BlockAfter(const Loop& loop) const;

private:
	const FunctionCfg& cfg;
	std::map<int, Loop> loopOfHeader;
};

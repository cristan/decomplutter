#include "pch.h"
#include "Loops.h"
#include "FunctionCfg.h"
#include <algorithm>
#include <ranges>
#include <vector>

Loops::Loops(const FunctionCfg& cfg) : cfg(cfg) {
	for (const int header : cfg.PostOrder())
		for (const int last : cfg.ReachablePreds(header)) {
			if (!cfg.Dominates(header, last))
				continue;
			auto& blocks = loopOfHeader.try_emplace(header, Loop{ header, { header } }).first->second.blocks;
			for (std::vector<int> pending{ last }; !pending.empty(); ) {
				const int block = pending.back();
				pending.pop_back();
				if (blocks.insert(block).second)
					std::ranges::copy(cfg.ReachablePredsAndThrowingBlocks(block), std::back_inserter(pending));
			}
		}
}

const Loop* Loops::StartingAt(int block) const {
	const auto loop = loopOfHeader.find(block);
	return loop != loopOfHeader.end() ? &loop->second : nullptr;
}

const Loop* Loops::InnermostAround(int block) const {
	const Loop* innermost = nullptr;
	for (const auto& loop : std::views::values(loopOfHeader))
		if (loop.blocks.contains(block) && (innermost == nullptr || loop.blocks.size() < innermost->blocks.size()))
			innermost = &loop;
	return innermost;
}

std::optional<int> Loops::BlockAfter(const Loop& loop) const {
	const auto exitsOf = [&](int block) {
		auto exits = cfg.Blocks()[block].succs;
		std::erase_if(exits, [&](int succ) { return loop.blocks.contains(succ) || cfg.EndsInThrowingStubCall(succ); });
		return exits;
	};
	if (const auto exits = exitsOf(loop.header); exits.size() == 1)
		return exits.front();
	std::map<int, int> edgesToExit;
	for (const int block : loop.blocks)
		for (const int exit : exitsOf(block)) {
			if (std::ranges::count(cfg.Blocks()[block].succs, loop.header) != 0)
				return exit;
			++edgesToExit[exit];
		}
	const auto join = std::ranges::find_if(edgesToExit, [](const auto& entry) { return entry.second > 1; });
	return edgesToExit.size() == 1 ? std::optional(edgesToExit.begin()->first) : join != edgesToExit.end() ? std::optional(join->first) : std::nullopt;
}

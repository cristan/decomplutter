#include "pch.h"
#include "FunctionCfg.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "il.h"
#include <algorithm>
#include <regex>
#include <unordered_map>

namespace {

enum class TermKind { None, Jump, CondBranch, Return, IndirectJump, Trap };

TermKind classify(const MachineInstr& instr) {
	switch (instr.id) {
	case ARM64_INS_B:
		return instr.cc == ARM64_CC_INVALID ? TermKind::Jump : TermKind::CondBranch;
	case ARM64_INS_CBZ:
	case ARM64_INS_CBNZ:
	case ARM64_INS_TBZ:
	case ARM64_INS_TBNZ:
		return TermKind::CondBranch;
	case ARM64_INS_RET:
		return TermKind::Return;
	case ARM64_INS_BR:
		return TermKind::IndirectJump;
	case ARM64_INS_BRK: // a trap; it never falls through, so it ends the block
		return TermKind::Trap;
	default:
		return TermKind::None;
	}
}

// Whether the instruction calls a shared stub that throws an error and never returns, e.g. RangeErrorSharedWithoutFPURegsStub.
bool callsThrowingStub(const MachineInstr& instr, DartApp& app) {
	static const std::regex throwingStubNames(R"(\w+ErrorSharedWith(out)?FPURegsStub)");
	if (instr.id != ARM64_INS_BL)
		return false;
	const auto* stub = app.GetFunction(instr.branchTarget);
	return stub != nullptr && std::regex_match(stub->FullName(), throwingStubNames);
}

int intersect(int finger1, int finger2, const std::vector<int>& postorder, const std::vector<int>& idom) {
	while (finger1 != finger2) {
		while (postorder[finger1] < postorder[finger2])
			finger1 = idom[finger1];
		while (postorder[finger2] < postorder[finger1])
			finger2 = idom[finger2];
	}
	return finger1;
}

} // namespace

FunctionCfg FunctionCfg::Build(AnalyzedFnData& fnData) {
	FunctionCfg cfg;

	const auto& instrs = fnData.machineInstrs;
	if (instrs.empty())
		return cfg;

	const uint64_t firstAddr = instrs.front().addr;

	std::vector<AddrRange> guardRanges;
	for (const auto& ilp : fnData.il_insns) {
		if (ilp->Kind() == ILInstr::CheckStackOverflow)
			guardRanges.push_back(ilp->Range());
	}
	const auto isGuard = [&](uint64_t addr) {
		for (const auto& range : guardRanges)
			if (range.Has(addr))
				return true;
		return false;
	};

	const auto n = instrs.size();
	std::unordered_map<uint64_t, size_t> instrIdxOfAddr;
	for (size_t i = 0; i < n; ++i)
		instrIdxOfAddr[instrs[i].addr] = i;

	std::vector<TermKind> term(n, TermKind::None);
	for (size_t i = 0; i < n; ++i) {
		if (isGuard(instrs[i].addr))
			continue;
		const TermKind kind = callsThrowingStub(instrs[i], fnData.app) ? TermKind::Trap : classify(instrs[i]);
		term[i] = kind;
	}

	std::vector<uint64_t> leaders{ firstAddr };
	for (size_t i = 0; i < n; ++i) {
		if (term[i] == TermKind::None)
			continue;
		if ((term[i] == TermKind::Jump || term[i] == TermKind::CondBranch) && instrIdxOfAddr.contains(instrs[i].branchTarget))
			leaders.push_back(instrs[i].branchTarget);
		if (i + 1 < n)
			leaders.push_back(instrs[i + 1].addr);
	}
	std::sort(leaders.begin(), leaders.end());
	leaders.erase(std::unique(leaders.begin(), leaders.end()), leaders.end());

	std::unordered_map<uint64_t, int> blockOfAddr;
	for (int i = 0; i < (int)leaders.size(); ++i) {
		cfg.blocks.push_back(CfgBlock{ leaders[i], {}, {} });
		blockOfAddr[leaders[i]] = i;
	}

	for (int i = 0; i < (int)cfg.blocks.size(); ++i) {
		const size_t endInstrIdx = (i + 1 < (int)cfg.blocks.size()) ? instrIdxOfAddr.at(cfg.blocks[i + 1].startAddr) : n;
		const size_t lastInstrIdx = endInstrIdx - 1;
		const int fallthrough = (i + 1 < (int)cfg.blocks.size()) ? i + 1 : -1;

		auto& succs = cfg.blocks[i].succs;
		const auto addEdge = [&](int to) {
			if (to >= 0 && std::find(succs.begin(), succs.end(), to) == succs.end())
				succs.push_back(to);
		};
		const auto targetBlock = [&]() -> int {
			const auto it = blockOfAddr.find(instrs[lastInstrIdx].branchTarget);
			return it != blockOfAddr.end() ? it->second : -1;
		};

		switch (term[lastInstrIdx]) {
		case TermKind::Jump:
			addEdge(targetBlock());
			break;
		case TermKind::CondBranch:
			addEdge(targetBlock());
			addEdge(fallthrough);
			break;
		case TermKind::Return:
		case TermKind::IndirectJump:
		case TermKind::Trap:
			break;
		case TermKind::None:
			addEdge(fallthrough);
			break;
		}
	}

	for (int i = 0; i < (int)cfg.blocks.size(); ++i)
		for (int succ : cfg.blocks[i].succs)
			cfg.blocks[succ].preds.push_back(i);

	const int numBlocks = (int)cfg.blocks.size();
	std::vector<int> postorderOf(numBlocks, -1);
	std::vector<int> postorder;
	{
		std::vector<bool> seen(numBlocks, false);
		std::vector<std::pair<int, size_t>> stack{ { 0, 0 } };
		seen[0] = true;
		while (!stack.empty()) {
			const int block = stack.back().first;
			if (stack.back().second < cfg.blocks[block].succs.size()) {
				const int succ = cfg.blocks[block].succs[stack.back().second++];
				if (!seen[succ]) {
					seen[succ] = true;
					stack.push_back({ succ, 0 });
				}
			}
			else {
				postorderOf[block] = (int)postorder.size();
				postorder.push_back(block);
				stack.pop_back();
			}
		}
	}

	cfg.idom.assign(numBlocks, -1);
	cfg.idom[0] = 0;
	bool changed = true;
	while (changed) {
		changed = false;
		for (auto it = postorder.rbegin(); it != postorder.rend(); ++it) {
			const int block = *it;
			if (block == 0)
				continue;
			int newIdom = -1;
			for (int pred : cfg.blocks[block].preds) {
				if (cfg.idom[pred] == -1)
					continue;
				newIdom = (newIdom == -1) ? pred : intersect(pred, newIdom, postorderOf, cfg.idom);
			}
			if (newIdom != -1 && cfg.idom[block] != newIdom) {
				cfg.idom[block] = newIdom;
				changed = true;
			}
		}
	}

	return cfg;
}

// Both blocks must be reachable; the idom chain of a reachable block stays reachable.
bool FunctionCfg::Dominates(int dominator, int block) const {
	int walk = block;
	while (true) {
		if (walk == dominator)
			return true;
		if (walk == idom[walk]) // reached the entry without passing through dominator
			return false;
		walk = idom[walk];
	}
}

int FunctionCfg::ReachableBlockCount() const {
	return (int)std::count_if(idom.begin(), idom.end(), [](int d) { return d != -1; });
}

int FunctionCfg::LoopCount() const {
	std::vector<bool> isHeader(blocks.size(), false);
	for (int block = 0; block < (int)blocks.size(); ++block) {
		if (idom[block] == -1)
			continue;
		for (int succ : blocks[block].succs) {
			if (idom[succ] != -1 && Dominates(succ, block))
				isHeader[succ] = true;
		}
	}
	return (int)std::count(isHeader.begin(), isHeader.end(), true);
}

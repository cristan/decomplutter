#include "pch.h"
#include "FunctionCfg.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "il.h"
#include <algorithm>
#include <charconv>
#include <regex>
#include <string_view>
#include <unordered_map>

namespace {

enum class TermKind { None, Jump, CondBranch, Return, IndirectJump, Trap };

std::string_view mnemonicOf(const char* text) {
	size_t len = 0;
	while (len < sizeof(AsmText::text) && text[len] != '\0' && text[len] != ' ')
		++len;
	return { text, len };
}

TermKind classify(std::string_view mnem) {
	if (mnem == "b")
		return TermKind::Jump;
	if (mnem == "ret")
		return TermKind::Return;
	if (mnem == "br")
		return TermKind::IndirectJump;
	if (mnem == "brk") // a trap; it never falls through, so it ends the block
		return TermKind::Trap;
	if (mnem == "cbz" || mnem == "cbnz" || mnem == "tbz" || mnem == "tbnz")
		return TermKind::CondBranch;
	if (mnem.size() > 2 && mnem[0] == 'b' && mnem[1] == '.')
		return TermKind::CondBranch;
	return TermKind::None;
}

// Whether the instruction calls a shared stub that throws an error and never returns, e.g. RangeErrorSharedWithoutFPURegsStub.
bool callsThrowingStub(const AsmText& asmText, DartApp& app) {
	static const std::regex throwingStubNames(R"(\w+ErrorSharedWith(out)?FPURegsStub)");
	if (asmText.dataType != AsmText::Call)
		return false;
	const auto* stub = app.GetFunction(asmText.callAddress);
	return stub != nullptr && std::regex_match(stub->FullName(), throwingStubNames);
}

// A branch's destination is its last immediate operand, e.g. "tbz x5, #0x3f, #0xaac9b0".
void branchTarget(const char* text, uint64_t& target) {
	const char* const end = text + sizeof(AsmText::text);
	for (size_t i = 0; i + 2 < sizeof(AsmText::text) && text[i] != '\0'; ++i) {
		if (text[i] == '#' && text[i + 1] == '0' && text[i + 2] == 'x') {
			uint64_t value = 0;
			if (std::from_chars(&text[i + 3], end, value, 16).ptr != &text[i + 3])
				target = value;
		}
	}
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

	const auto& asmTexts = fnData.asmTexts.Data();
	if (asmTexts.empty())
		return cfg;

	const uint64_t firstAddr = asmTexts.front().addr;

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

	const auto n = asmTexts.size();
	std::unordered_map<uint64_t, size_t> asmIdxOfAddr;
	for (size_t i = 0; i < n; ++i)
		asmIdxOfAddr[asmTexts[i].addr] = i;

	std::vector<TermKind> term(n, TermKind::None);
	std::vector<uint64_t> target(n, 0);
	for (size_t i = 0; i < n; ++i) {
		if (isGuard(asmTexts[i].addr))
			continue;
		const TermKind kind = callsThrowingStub(asmTexts[i], fnData.app) ? TermKind::Trap : classify(mnemonicOf(asmTexts[i].text));
		term[i] = kind;
		if (kind == TermKind::Jump || kind == TermKind::CondBranch)
			branchTarget(asmTexts[i].text, target[i]);
	}

	std::vector<uint64_t> leaders{ firstAddr };
	for (size_t i = 0; i < n; ++i) {
		if (term[i] == TermKind::None)
			continue;
		if ((term[i] == TermKind::Jump || term[i] == TermKind::CondBranch) && asmIdxOfAddr.contains(target[i]))
			leaders.push_back(target[i]);
		if (i + 1 < n)
			leaders.push_back(asmTexts[i + 1].addr);
	}
	std::sort(leaders.begin(), leaders.end());
	leaders.erase(std::unique(leaders.begin(), leaders.end()), leaders.end());

	std::unordered_map<uint64_t, int> blockOfAddr;
	for (int i = 0; i < (int)leaders.size(); ++i) {
		cfg.blocks.push_back(CfgBlock{ leaders[i], {}, {} });
		blockOfAddr[leaders[i]] = i;
	}

	for (int i = 0; i < (int)cfg.blocks.size(); ++i) {
		const size_t endAsmIdx = (i + 1 < (int)cfg.blocks.size()) ? asmIdxOfAddr.at(cfg.blocks[i + 1].startAddr) : n;
		const size_t lastAsmIdx = endAsmIdx - 1;
		const int fallthrough = (i + 1 < (int)cfg.blocks.size()) ? i + 1 : -1;

		auto& succs = cfg.blocks[i].succs;
		const auto addEdge = [&](int to) {
			if (to >= 0 && std::find(succs.begin(), succs.end(), to) == succs.end())
				succs.push_back(to);
		};
		const auto targetBlock = [&]() -> int {
			const auto it = blockOfAddr.find(target[lastAsmIdx]);
			return it != blockOfAddr.end() ? it->second : -1;
		};

		switch (term[lastAsmIdx]) {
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

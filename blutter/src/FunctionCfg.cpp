#include "pch.h"
#include "FunctionCfg.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "LateFieldRead.h"
#include "LateFinalAssignment.h"
#include "il.h"
#include <algorithm>
#include <ranges>
#include <unordered_map>

namespace {

enum class TermKind { None, Jump, CondBranch, Return, IndirectJump, Trap, ThrowingStubCall };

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
bool callsThrowingStub(const MachineInstr& instr, const DartApp& app) {
	if ((instr.id != ARM64_INS_BL && instr.id != ARM64_INS_BLR) || instr.branchTarget == 0)
		return false;
	auto* callee = app.FunctionStartingAt(instr.branchTarget);
	return callee != nullptr && callee->IsStub() && callee->AsStub()->ThrowsError();
}

// Whether reg was produced by a class-id load earlier in the block, which marks an
// unsigned compare against it as a class-id range guard rather than a program condition.
bool hasClassIdProvenance(A64::Register reg, const std::vector<MachineInstr>& instrs,
	size_t firstInstrIdx, size_t cmpInstrIdx, const std::unordered_map<uint64_t, ILInstr*>& ilAtAddr) {
	for (size_t i = cmpInstrIdx; i > firstInstrIdx; ) {
		--i;
		const auto it = ilAtAddr.find(instrs[i].addr);
		if (it == ilAtAddr.end())
			continue;
		ILInstr* il = it->second;
		if (il->Kind() == ILInstr::LoadClassId && static_cast<LoadClassIdInstr*>(il)->cidReg == reg)
			return true;
		if (il->Kind() == ILInstr::LoadTaggedClassIdMayBeSmi && static_cast<LoadTaggedClassIdMayBeSmiInstr*>(il)->taggedCidReg == reg)
			return true;
	}
	return false;
}

BranchCondition composeFromCompare(arm64_cc cc, CompareInstr* cmp, bool guardProvenance, BranchCondition out) {
	using Op = CompareInstr::Op;
	const auto lhsName = cmp->lhs.Name();
	const auto rhsName = cmp->rhs.Name();

	if (cmp->op == Op::Tst) {
		if (cc == ARM64_CC_EQ)
			out.cond = BranchCond::BitZero;
		else if (cc == ARM64_CC_NE)
			out.cond = BranchCond::BitNonZero;
		else
			return out;
		out.lhs = std::format("({} & {})", lhsName, rhsName);
		out.rhs = "0";
		out.resolved = true;
		return out;
	}

	if (cmp->op == Op::Cmn) {
		switch (cc) {
		case ARM64_CC_EQ: out.cond = BranchCond::Eq; break;
		case ARM64_CC_NE: out.cond = BranchCond::Ne; break;
		case ARM64_CC_LT: out.cond = BranchCond::SLt; break;
		case ARM64_CC_LE: out.cond = BranchCond::SLe; break;
		case ARM64_CC_GT: out.cond = BranchCond::SGt; break;
		case ARM64_CC_GE: out.cond = BranchCond::SGe; break;
		default: return out;
		}
		out.lhs = std::format("({} + {})", lhsName, rhsName);
		out.rhs = "0";
		out.resolved = true;
		return out;
	}

	// Dart emits CompareObject as `cmp reg, NULL_REG`, so null sits on the right and
	// Operand::Name() already renders it as "null"; no operand reordering is needed.
	switch (cc) {
	case ARM64_CC_EQ: out.cond = BranchCond::Eq; break;
	case ARM64_CC_NE: out.cond = BranchCond::Ne; break;
	case ARM64_CC_LT: out.cond = BranchCond::SLt; break;
	case ARM64_CC_LE: out.cond = BranchCond::SLe; break;
	case ARM64_CC_GT: out.cond = BranchCond::SGt; break;
	case ARM64_CC_GE: out.cond = BranchCond::SGe; break;
	case ARM64_CC_LO: case ARM64_CC_LS: case ARM64_CC_HI: case ARM64_CC_HS:
		if (guardProvenance)
			return out;
		out.cond = cc == ARM64_CC_LO ? BranchCond::ULt : cc == ARM64_CC_LS ? BranchCond::ULe
			: cc == ARM64_CC_HI ? BranchCond::UGt : BranchCond::UGe;
		break;
	default: return out;
	}
	out.lhs = lhsName;
	out.rhs = rhsName;
	out.resolved = true;
	return out;
}

BranchCondition recoverCondition(ConditionalBranchInstr* br, const std::vector<MachineInstr>& instrs,
	size_t firstInstrIdx, size_t lastInstrIdx, const std::unordered_map<uint64_t, ILInstr*>& ilAtAddr) {
	using Form = ConditionalBranchInstr::Form;
	BranchCondition out{ BranchCond::RawFlags, {}, {}, false, br->Start(), br->trueTarget };

	switch (br->form) {
	case Form::Cbz:
		out.cond = BranchCond::Eq; out.lhs = br->reg.Name(); out.rhs = "0"; out.resolved = true; return out;
	case Form::Cbnz:
		out.cond = BranchCond::Ne; out.lhs = br->reg.Name(); out.rhs = "0"; out.resolved = true; return out;
	case Form::Tbz:
	case Form::Tbnz: {
		const bool bitSet = br->form == Form::Tbnz;
		if (br->bit == 0) {
			out.cond = bitSet ? BranchCond::NotSmi : BranchCond::IsSmi;
			out.lhs = br->reg.Name();
		}
		else if (br->bit == br->width * 8 - 1) {
			out.cond = bitSet ? BranchCond::SLt : BranchCond::SGe;
			out.lhs = br->reg.Name(); out.rhs = "0";
		}
		else {
			out.cond = bitSet ? BranchCond::BitNonZero : BranchCond::BitZero;
			out.lhs = std::format("(({} >> {}) & 1)", br->reg.Name(), br->bit); out.rhs = "0";
		}
		out.resolved = true;
		return out;
	}
	case Form::Flags:
		break;
	}

	if (br->cc == ARM64_CC_VS || br->cc == ARM64_CC_VC)
		return out;

	for (size_t i = lastInstrIdx; i > firstInstrIdx; ) {
		--i;
		// Any instruction that writes the flags between a compare and a branch makes the branch read its flags, not those of the compare.
		if (!instrs[i].writesFlags)
			continue;
		const auto it = ilAtAddr.find(instrs[i].addr);
		if (it == ilAtAddr.end() || it->second->Kind() != ILInstr::Compare)
			return out;
		auto* cmp = static_cast<CompareInstr*>(it->second);
		const bool guardProvenance = cmp->lhs.kind == CompareInstr::Operand::Reg
			&& hasClassIdProvenance(cmp->lhs.reg, instrs, firstInstrIdx, i, ilAtAddr);
		return composeFromCompare(br->cc, cmp, guardProvenance, out);
	}
	return out;
}

struct DominatorTree {
	std::vector<int> postorder;
	std::vector<int> immediateDominators;
};

std::vector<int> joined(std::vector<int> blocks, const std::vector<int>& others) {
	blocks.insert(blocks.end(), others.begin(), others.end());
	return blocks;
}

// Keith D. Cooper, Timothy J. Harvey and Ken Kennedy, "A Simple, Fast Dominance Algorithm" (2001).
DominatorTree dominatorTree(const std::vector<CfgBlock>& nodes, int root) {
	DominatorTree tree{ {}, std::vector<int>(nodes.size(), -1) };
	auto& [postorder, idom] = tree;
	std::vector<int> positionInPostorder(nodes.size(), -1);
	std::vector<bool> seen(nodes.size(), false);
	std::vector<std::pair<int, size_t>> stack{ { root, 0 } };
	seen[root] = true;
	while (!stack.empty()) {
		const int node = stack.back().first;
		const auto succs = nodes[node].SuccsAndCatchBlocks();
		if (stack.back().second < succs.size()) {
			const int succ = succs[stack.back().second++];
			if (!seen[succ]) {
				seen[succ] = true;
				stack.push_back({ succ, 0 });
			}
		}
		else {
			positionInPostorder[node] = (int)postorder.size();
			postorder.push_back(node);
			stack.pop_back();
		}
	}

	const auto intersect = [&](int finger1, int finger2) {
		while (finger1 != finger2) {
			while (positionInPostorder[finger1] < positionInPostorder[finger2])
				finger1 = idom[finger1];
			while (positionInPostorder[finger2] < positionInPostorder[finger1])
				finger2 = idom[finger2];
		}
		return finger1;
	};
	idom[root] = root;
	for (bool changed = true; changed; ) {
		changed = false;
		for (const int node : postorder | std::views::reverse) {
			if (node == root)
				continue;
			int newIdom = -1;
			for (int pred : nodes[node].PredsAndThrowingBlocks())
				if (idom[pred] != -1)
					newIdom = newIdom == -1 ? pred : intersect(pred, newIdom);
			if (newIdom != -1 && idom[node] != newIdom) {
				idom[node] = newIdom;
				changed = true;
			}
		}
	}
	return tree;
}

} // namespace

std::vector<int> CfgBlock::SuccsAndCatchBlocks() const {
	return joined(succs, catchBlocks);
}

std::vector<int> CfgBlock::PredsAndThrowingBlocks() const {
	return joined(preds, throwingBlocks);
}

FunctionCfg FunctionCfg::Build(AnalyzedFnData& fnData) {
	FunctionCfg cfg;

	const auto& instrs = fnData.machineInstrs;
	if (instrs.empty())
		return cfg;

	const uint64_t firstAddr = instrs.front().addr;
	cfg.end = instrs.back().addr + 4;

	const auto n = instrs.size();
	std::unordered_map<uint64_t, size_t> instrIdxOfAddr;
	for (size_t i = 0; i < n; ++i)
		instrIdxOfAddr[instrs[i].addr] = i;

	std::unordered_set<uint64_t> addrsOfTrapsAfterThrow;
	std::unordered_map<uint64_t, std::vector<uint64_t>> targetsOfJumpAt;
	for (const auto& il : fnData.il_insns)
		if (il->Kind() == ILInstr::ThrowRuntimeError)
			addrsOfTrapsAfterThrow.insert(il->End() - dart::Instr::kInstrSize);
		else if (il->Kind() == ILInstr::JumpThroughTable)
			targetsOfJumpAt.emplace(il->End() - dart::Instr::kInstrSize, static_cast<JumpThroughTableInstr*>(il.get())->targets);
	for (size_t i = 1; i < fnData.il_insns.size(); ++i)
		if (IsTrap(fnData.il_insns[i].get()) && IsCallTo(fnData.il_insns[i - 1].get(), kThrowFieldAlreadyInitialized))
			addrsOfTrapsAfterThrow.insert(fnData.il_insns[i]->Start());

	std::unordered_set<uint64_t> addrsOfBranchesWithoutEdge;
	// A jump around a late field's initializer call doesn't end a block.
	const ILInstr* lastBranch = nullptr;
	for (const auto& il : fnData.il_insns)
		if (il->Kind() == ILInstr::ConditionalBranch)
			lastBranch = il.get();
		else if (lastBranch != nullptr && static_cast<const ConditionalBranchInstr*>(lastBranch)->trueTarget == il->End() && RunsLateFieldInitializer(il.get()))
			addrsOfBranchesWithoutEdge.insert(lastBranch->End() - dart::Instr::kInstrSize);
	std::map<uint64_t, uint64_t> jumpToSlowPathAt;
	for (const auto& il : fnData.il_insns) {
		const auto range = il->Range();
		const auto landsWithinOrRightAfter = [&](uint64_t target) { return target >= range.start && target <= range.end; };
		const bool branchesOutToSlowPath = il->Kind() == ILInstr::CheckStackOverflow || il->Kind() == ILInstr::AllocateObject || il->Kind() == ILInstr::ToInt;
		for (auto i = instrIdxOfAddr.at(range.start); i < n && instrs[i].addr < range.end; ++i) {
			const auto kind = classify(instrs[i]);
			if (kind != TermKind::Jump && kind != TermKind::CondBranch)
				continue;
			if (landsWithinOrRightAfter(instrs[i].branchTarget)) {
				addrsOfBranchesWithoutEdge.insert(instrs[i].addr);
				for (auto skipped = i + 1; skipped < n && instrs[skipped].addr < instrs[i].branchTarget; ++skipped)
					cfg.skippableAddrs.insert(instrs[skipped].addr);
			}
			else if (il->Kind() == ILInstr::Compare)
				addrsOfBranchesWithoutEdge.insert(instrs[i].addr);
			else if (branchesOutToSlowPath) {
				addrsOfBranchesWithoutEdge.insert(instrs[i].addr);
				jumpToSlowPathAt[instrs[i].branchTarget] = il->Start();
			}
		}
	}

	std::vector<TermKind> term(n, TermKind::None);
	for (size_t i = 0; i < n; ++i)
		if (!addrsOfBranchesWithoutEdge.contains(instrs[i].addr))
			term[i] = callsThrowingStub(instrs[i], fnData.app) || addrsOfTrapsAfterThrow.contains(instrs[i].addr) ? TermKind::ThrowingStubCall : classify(instrs[i]);

	std::vector<uint64_t> leaders{ firstAddr };
	std::ranges::copy(jumpToSlowPathAt | std::views::keys, std::back_inserter(leaders));
	std::ranges::copy(fnData.callsInTry | std::views::transform(&CallInTry::catchAddr), std::back_inserter(leaders));
	std::ranges::copy(fnData.catchAddrsOfTriesWithoutCalls, std::back_inserter(leaders));
	for (const auto& targets : targetsOfJumpAt | std::views::values)
		std::ranges::copy(targets, std::back_inserter(leaders));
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
	for (const auto addr : jumpToSlowPathAt | std::views::keys)
		cfg.blocksWithoutDart.insert(blockOfAddr.at(addr));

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
		case TermKind::IndirectJump:
			if (const auto targets = targetsOfJumpAt.find(instrs[lastInstrIdx].addr); targets != targetsOfJumpAt.end())
				for (const uint64_t target : targets->second)
					addEdge(blockOfAddr.at(target));
			break;
		case TermKind::Return:
		case TermKind::Trap:
			break;
		case TermKind::ThrowingStubCall:
			cfg.throwingStubCallBlocks.insert(i);
			break;
		case TermKind::None:
			addEdge(fallthrough);
			break;
		}
	}

	for (int i = 0; i < (int)cfg.blocks.size(); ++i)
		for (int succ : cfg.blocks[i].succs)
			cfg.blocks[succ].preds.push_back(i);

	for (const auto& call : fnData.callsInTry) {
		const auto jumpToSlowPath = jumpToSlowPathAt.find(cfg.blocks[cfg.BlockOf(call.addr)].startAddr);
		const uint64_t addr = jumpToSlowPath != jumpToSlowPathAt.end() ? jumpToSlowPath->second : call.addr;
		const ReachableCallInTry caught{ addr, cfg.BlockOf(addr), blockOfAddr.at(call.catchAddr), &call };
		cfg.reachableCallsInTry.push_back(caught);
		auto& catchBlocks = cfg.blocks[caught.block].catchBlocks;
		if (std::ranges::count(catchBlocks, caught.catchBlock) == 0) {
			catchBlocks.push_back(caught.catchBlock);
			cfg.blocks[caught.catchBlock].throwingBlocks.push_back(caught.block);
		}
	}
	std::ranges::sort(cfg.reachableCallsInTry, {}, &ReachableCallInTry::addr);

	cfg.computeDominators();
	for (const uint64_t catchAddr : fnData.catchAddrsOfTriesWithoutCalls)
		cfg.hideUnreachableFrom(blockOfAddr.at(catchAddr));

	std::unordered_map<uint64_t, ILInstr*> ilAtAddr;
	for (const auto& ilp : fnData.il_insns)
		for (auto i = instrIdxOfAddr.at(ilp->Start()); i < n && instrs[i].addr < ilp->End(); ++i)
			ilAtAddr[instrs[i].addr] = ilp.get();

	for (int b = 0; b < (int)cfg.blocks.size(); ++b) {
		const size_t firstInstrIdx = instrIdxOfAddr.at(cfg.blocks[b].startAddr);
		const size_t endInstrIdx = (b + 1 < (int)cfg.blocks.size()) ? instrIdxOfAddr.at(cfg.blocks[b + 1].startAddr) : n;
		const uint64_t termAddr = instrs[endInstrIdx - 1].addr;
		const auto it = ilAtAddr.find(termAddr);
		if (it == ilAtAddr.end() || it->second->Kind() != ILInstr::ConditionalBranch)
			continue;
		auto* br = static_cast<ConditionalBranchInstr*>(it->second);
		cfg.blocks[b].branch = recoverCondition(br, instrs, firstInstrIdx, endInstrIdx - 1, ilAtAddr);
	}

	return cfg;
}

void FunctionCfg::computeDominators() {
	auto tree = dominatorTree(blocks, 0);
	idom = std::move(tree.immediateDominators);
	std::erase_if(reachableCallsInTry, [&](const ReachableCallInTry& call) { return idom[call.block] == -1; });
	postorder = std::move(tree.postorder);
	isIrreducible = hasIrreducibleCycle();
	ComputeIpdom();
}

void FunctionCfg::hideUnreachableFrom(int block) {
	if (idom[block] == -1 && blocksWithoutDart.insert(block).second)
		for (const int succ : blocks[block].SuccsAndCatchBlocks())
			hideUnreachableFrom(succ);
}

void FunctionCfg::hideEdges(const std::set<std::pair<int, int>>& edges) {
	const auto reachableBefore = postorder;
	for (const auto& [from, to] : edges) {
		std::erase(blocks[from].succs, to);
		std::erase(blocks[to].preds, from);
		blocks[from].branch.reset();
	}
	computeDominators();
	std::ranges::copy_if(reachableBefore, std::inserter(blocksWithoutDart, blocksWithoutDart.end()), [&](int block) { return idom[block] == -1; });
}

void FunctionCfg::HideCodeImpliedBy(std::vector<AwaitForLoop> loops) {
	std::set<std::pair<int, int>> edges;
	for (const auto& loop : loops)
		edges.insert(loop.hiddenEdges.begin(), loop.hiddenEdges.end());
	hideEdges(edges);
	awaitForLoops = std::move(loops);
}

void FunctionCfg::HideCodeImpliedBy(std::vector<Yield> yieldsOfFunction) {
	std::set<std::pair<int, int>> edges;
	for (const auto& yield : yieldsOfFunction)
		edges.insert(yield.hiddenEdges.begin(), yield.hiddenEdges.end());
	hideEdges(edges);
	yields = std::move(yieldsOfFunction);
}

// Post-dominators are dominators on the reversed graph with one virtual sink the exits flow
// into. The sink is internal and maps to -1 at the result, so a conditional whose arms never rejoin reads -1.
void FunctionCfg::ComputeIpdom() {
	const int numBlocks = (int)blocks.size();
	const int sink = numBlocks;
	const auto reachable = [&](int block) { return idom[block] != -1; };

	// The edges lead from a block to its forward predecessors, and from the sink to every exit (a reachable block with no successor).
	std::vector<CfgBlock> reversed(numBlocks + 1);
	const auto addReversedEdge = [&](int from, int to) {
		reversed[from].succs.push_back(to);
		reversed[to].preds.push_back(from);
	};
	for (int block = 0; block < numBlocks; ++block) {
		if (!reachable(block))
			continue;
		if (blocks[block].succs.empty())
			addReversedEdge(sink, block);
		for (int succ : blocks[block].succs)
			if (reachable(succ))
				addReversedEdge(succ, block);
	}

	const auto idomRev = dominatorTree(reversed, sink).immediateDominators;
	ipdom.assign(numBlocks, -1);
	for (int block = 0; block < numBlocks; ++block) {
		if (idomRev[block] != -1 && idomRev[block] != sink)
			ipdom[block] = idomRev[block];
	}
}

int FunctionCfg::BlockOf(uint64_t addr) const {
	return (int)(std::ranges::upper_bound(blocks, addr, {}, &CfgBlock::startAddr) - blocks.begin()) - 1;
}

std::vector<int> FunctionCfg::ReachablePreds(int block) const {
	std::vector<int> preds;
	std::ranges::copy_if(blocks[block].preds, std::back_inserter(preds), [&](int pred) { return idom[pred] != -1; });
	return preds;
}

std::vector<int> FunctionCfg::ReachablePredsAndThrowingBlocks(int block) const {
	auto preds = blocks[block].PredsAndThrowingBlocks();
	std::erase_if(preds, [&](int pred) { return idom[pred] == -1; });
	return preds;
}

std::vector<ReachableCallInTry> FunctionCfg::CallsCaughtBy(int catchBlock) const {
	std::vector<ReachableCallInTry> calls;
	std::ranges::copy_if(reachableCallsInTry, std::back_inserter(calls), [&](const ReachableCallInTry& call) { return call.catchBlock == catchBlock; });
	return calls;
}

std::optional<int> FunctionCfg::CatchBlockAround(int block) const {
	while (!IsCatchBlock(block) && block != idom[block])
		block = idom[block];
	return IsCatchBlock(block) ? std::optional(block) : std::nullopt;
}

std::vector<uint64_t> FunctionCfg::EndsOfPathsInto(int block) const {
	std::vector<uint64_t> addrs;
	for (const int pred : ReachablePreds(block))
		addrs.push_back(BlockEnd(pred) - 1);
	for (const auto& call : CallsCaughtBy(block))
		addrs.push_back(call.addr);
	return addrs;
}

uint64_t FunctionCfg::BlockEnd(int block) const {
	return block + 1 < (int)blocks.size() ? blocks[block + 1].startAddr : end;
}

bool FunctionCfg::IsLoopHeader(int block) const {
	return std::ranges::any_of(ReachablePreds(block), [&](int pred) { return Dominates(block, pred); });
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

std::string BranchCondition::ToString() const {
	switch (cond) {
	case BranchCond::Eq: return std::format("{} == {}", lhs, rhs);
	case BranchCond::Ne: return std::format("{} != {}", lhs, rhs);
	case BranchCond::SLt: return std::format("{} < {}", lhs, rhs);
	case BranchCond::SLe: return std::format("{} <= {}", lhs, rhs);
	case BranchCond::SGt: return std::format("{} > {}", lhs, rhs);
	case BranchCond::SGe: return std::format("{} >= {}", lhs, rhs);
	case BranchCond::ULt: return std::format("{} <u {}", lhs, rhs);
	case BranchCond::ULe: return std::format("{} <=u {}", lhs, rhs);
	case BranchCond::UGt: return std::format("{} >u {}", lhs, rhs);
	case BranchCond::UGe: return std::format("{} >=u {}", lhs, rhs);
	case BranchCond::BitZero: return std::format("{} == {}", lhs, rhs);
	case BranchCond::BitNonZero: return std::format("{} != {}", lhs, rhs);
	case BranchCond::IsSmi: return std::format("isSmi({})", lhs);
	case BranchCond::NotSmi: return std::format("!isSmi({})", lhs);
	default: return "<opaque>";
	}
}

std::unordered_map<uint64_t, std::string> FunctionCfg::RecoveredConditions() const {
	std::unordered_map<uint64_t, std::string> out;
	for (const auto& block : blocks) {
		if (block.branch && block.branch->resolved)
			out[block.branch->terminatorAddr] = std::format("if ({}) -> {:#x}", block.branch->ToString(), block.branch->trueTarget);
	}
	return out;
}

bool FunctionCfg::HasLoop() const {
	return std::ranges::any_of(std::views::iota(0, (int)blocks.size()), [&](int block) { return IsLoopHeader(block); });
}

// Each cycle has an edge to a block at or after its source in postorder.
// The graph is irreducible if that block doesn't dominate the source.
bool FunctionCfg::hasIrreducibleCycle() const {
	std::vector<int> positionInPostorder(blocks.size());
	for (int i = 0; i < (int)postorder.size(); ++i)
		positionInPostorder[postorder[i]] = i;
	return std::ranges::any_of(postorder, [&](int block) {
		return std::ranges::any_of(blocks[block].SuccsAndCatchBlocks(), [&](int succ) {
			return positionInPostorder[succ] >= positionInPostorder[block] && !Dominates(succ, block);
		});
	});
}

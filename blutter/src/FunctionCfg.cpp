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
	if (instr.id != ARM64_INS_BL && instr.id != ARM64_INS_BLR)
		return false;
	const auto* stub = app.GetFunction(instr.branchTarget);
	return stub != nullptr && std::regex_match(stub->FullName(), throwingStubNames);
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
	cfg.end = instrs.back().addr + 4;

	const auto n = instrs.size();
	std::unordered_map<uint64_t, size_t> instrIdxOfAddr;
	for (size_t i = 0; i < n; ++i)
		instrIdxOfAddr[instrs[i].addr] = i;

	std::unordered_set<uint64_t> addrsOfBranchesWithoutEdge;
	std::vector<uint64_t> slowPathAddrs;
	for (const auto& il : fnData.il_insns) {
		const auto range = il->Range();
		const auto landsWithinOrRightAfter = [&](uint64_t target) { return target >= range.start && target <= range.end; };
		const bool branchesOutToSlowPath = il->Kind() == ILInstr::CheckStackOverflow || il->Kind() == ILInstr::AllocateObject;
		for (auto i = instrIdxOfAddr.at(range.start); i < n && instrs[i].addr < range.end; ++i) {
			const auto kind = classify(instrs[i]);
			if (kind != TermKind::Jump && kind != TermKind::CondBranch)
				continue;
			if (landsWithinOrRightAfter(instrs[i].branchTarget)) {
				addrsOfBranchesWithoutEdge.insert(instrs[i].addr);
				for (auto skipped = i + 1; skipped < n && instrs[skipped].addr < instrs[i].branchTarget; ++skipped)
					cfg.skippableAddrs.insert(instrs[skipped].addr);
			}
			else if (branchesOutToSlowPath) {
				addrsOfBranchesWithoutEdge.insert(instrs[i].addr);
				slowPathAddrs.push_back(instrs[i].branchTarget);
			}
		}
	}

	std::vector<TermKind> term(n, TermKind::None);
	for (size_t i = 0; i < n; ++i)
		if (!addrsOfBranchesWithoutEdge.contains(instrs[i].addr))
			term[i] = callsThrowingStub(instrs[i], fnData.app) ? TermKind::Trap : classify(instrs[i]);

	std::vector<uint64_t> leaders{ firstAddr };
	leaders.insert(leaders.end(), slowPathAddrs.begin(), slowPathAddrs.end());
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
	for (const auto addr : slowPathAddrs)
		cfg.slowPaths.insert(blockOfAddr.at(addr));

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

	cfg.postorder = std::move(postorder);

	cfg.ComputeIpdom();
	cfg.ComputeLoops();

	std::unordered_map<uint64_t, ILInstr*> ilAtAddr;
	for (const auto& ilp : fnData.il_insns)
		ilAtAddr[ilp->Start()] = ilp.get();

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

// Post-dominators are dominators on the reversed graph with one virtual sink the exits flow
// into. This reimplements the Cooper-Harvey-Kennedy postorder DFS and iterative fixpoint on the
// reversed edges, sharing only intersect(); the sink is internal and maps to -1 at the result,
// so a conditional whose arms never rejoin reads -1.
void FunctionCfg::ComputeIpdom() {
	const int numBlocks = (int)blocks.size();
	const int sink = numBlocks;
	const auto reachable = [&](int block) { return idom[block] != -1; };

	// Reverse-graph predecessors used by the intersect: a block's forward successors, and the
	// sink for every exit (a reachable block with no successor).
	std::vector<std::vector<int>> predsRev(numBlocks + 1);
	// Reverse-graph successors used by the DFS: a block's forward predecessors, and every exit
	// from the sink.
	std::vector<std::vector<int>> succsRev(numBlocks + 1);
	for (int block = 0; block < numBlocks; ++block) {
		if (!reachable(block))
			continue;
		if (blocks[block].succs.empty()) {
			predsRev[block].push_back(sink);
			succsRev[sink].push_back(block);
		}
		for (int succ : blocks[block].succs) {
			if (reachable(succ)) {
				predsRev[block].push_back(succ);
				succsRev[succ].push_back(block);
			}
		}
	}

	std::vector<int> postRev(numBlocks + 1, -1);
	std::vector<int> orderRev;
	{
		std::vector<bool> seen(numBlocks + 1, false);
		std::vector<std::pair<int, size_t>> stack{ { sink, 0 } };
		seen[sink] = true;
		while (!stack.empty()) {
			const int node = stack.back().first;
			if (stack.back().second < succsRev[node].size()) {
				const int next = succsRev[node][stack.back().second++];
				if (!seen[next]) {
					seen[next] = true;
					stack.push_back({ next, 0 });
				}
			}
			else {
				postRev[node] = (int)orderRev.size();
				orderRev.push_back(node);
				stack.pop_back();
			}
		}
	}

	std::vector<int> idomRev(numBlocks + 1, -1);
	idomRev[sink] = sink;
	bool changed = true;
	while (changed) {
		changed = false;
		for (auto it = orderRev.rbegin(); it != orderRev.rend(); ++it) {
			const int node = *it;
			if (node == sink)
				continue;
			int newIdom = -1;
			for (int pred : predsRev[node]) {
				if (idomRev[pred] == -1)
					continue;
				newIdom = (newIdom == -1) ? pred : intersect(pred, newIdom, postRev, idomRev);
			}
			if (newIdom != -1 && idomRev[node] != newIdom) {
				idomRev[node] = newIdom;
				changed = true;
			}
		}
	}

	ipdom.assign(numBlocks, -1);
	for (int block = 0; block < numBlocks; ++block) {
		if (idomRev[block] != -1 && idomRev[block] != sink)
			ipdom[block] = idomRev[block];
	}
}

void FunctionCfg::ComputeLoops() {
	for (int block = 0; block < (int)blocks.size(); ++block) {
		if (idom[block] == -1)
			continue;
		for (int succ : blocks[block].succs) {
			if (idom[succ] == -1 || !Dominates(succ, block))
				continue;
			auto& body = loopBody[succ];
			if (body.empty())
				body.push_back(succ);
			std::unordered_set<int> inBody(body.begin(), body.end());
			std::vector<int> stack{ block };
			while (!stack.empty()) {
				const int node = stack.back();
				stack.pop_back();
				if (!inBody.insert(node).second)
					continue;
				body.push_back(node);
				for (int pred : blocks[node].preds)
					if (pred != succ && idom[pred] != -1)
						stack.push_back(pred);
			}
		}
	}

	for (const auto& [header, body] : loopBody) {
		const std::unordered_set<int> inBody(body.begin(), body.end());
		std::vector<int> targets;
		for (int node : body)
			for (int succ : blocks[node].succs)
				if (idom[succ] != -1 && !inBody.contains(succ))
					targets.push_back(succ);
		std::sort(targets.begin(), targets.end());
		targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
		// With several distinct exit targets the structurer models only this one follow, so the tree
		// pulls the other exits' blocks into the loop region. Every brace is gated on an address-
		// contiguous block range, so the over-inclusive tree still yields no misleading brace.
		int follow = -1;
		if (targets.size() == 1)
			follow = targets.front();
		else if (targets.size() > 1 && ipdom[header] != -1 && !inBody.contains(ipdom[header]))
			follow = ipdom[header];
		loopFollow[header] = follow;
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

uint64_t FunctionCfg::BlockEnd(int block) const {
	return block + 1 < (int)blocks.size() ? blocks[block + 1].startAddr : end;
}

bool FunctionCfg::IsLoopHeader(int block) const {
	return loopBody.contains(block);
}

bool FunctionCfg::InLoop(int header, int block) const {
	const auto it = loopBody.find(header);
	if (it == loopBody.end())
		return false;
	return std::find(it->second.begin(), it->second.end(), block) != it->second.end();
}

int FunctionCfg::LoopFollow(int header) const {
	const auto it = loopFollow.find(header);
	return it != loopFollow.end() ? it->second : -1;
}

const std::vector<int>& FunctionCfg::LoopBody(int header) const {
	static const std::vector<int> empty;
	const auto it = loopBody.find(header);
	return it != loopBody.end() ? it->second : empty;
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

// Reducible iff the edges that remain after dropping the back edges form a DAG. A back
// edge is u->v with Dominates(v, u). A cycle among the remaining forward edges is entered
// other than through a dominating header, which is irreducibility.
bool FunctionCfg::IsIrreducible() const {
	const int numBlocks = (int)blocks.size();
	std::vector<int> state(numBlocks, 0); // 0 unvisited, 1 on the DFS stack, 2 finished
	for (int root = 0; root < numBlocks; ++root) {
		if (idom[root] == -1 || state[root] != 0)
			continue;
		std::vector<std::pair<int, size_t>> stack{ { root, 0 } };
		state[root] = 1;
		while (!stack.empty()) {
			const int block = stack.back().first;
			if (stack.back().second < blocks[block].succs.size()) {
				const int succ = blocks[block].succs[stack.back().second++];
				if (idom[succ] == -1 || Dominates(succ, block))
					continue;
				if (state[succ] == 1)
					return true;
				if (state[succ] == 0) {
					state[succ] = 1;
					stack.push_back({ succ, 0 });
				}
			}
			else {
				state[block] = 2;
				stack.pop_back();
			}
		}
	}
	return false;
}

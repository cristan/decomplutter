#include "pch.h"
#include "Structure.h"
#include "FunctionCfg.h"
#include "CodeAnalyzer.h"
#include "DartFnBase.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <string_view>
#include <unordered_set>

namespace {

// A sync*/async* generator carries no distinguishing IL kind; the AOT lowering calls one of
// these VM stubs. A function that calls any of them was a generator state machine, whose raw
// CFG is the post-transform dispatch, not the source.
bool isGeneratorStubName(std::string_view name) {
	static constexpr std::string_view generatorStubNames[] = {
		"InitSyncStar", "InitAsyncStar",
		"SuspendSyncStarAtStart", "SuspendSyncStarAtYield",
		"YieldAsyncStar", "ReturnAsyncStar",
	};
	for (const auto candidate : generatorStubNames)
		if (name == candidate)
			return true;
	return false;
}

enum class DeclineReason { None, Irreducible, Async, Generator, Reentry, OuterBreak, TooDeep };

const BranchCondition* branchOf(const CfgBlock& block) {
	return block.branch ? &*block.branch : nullptr;
}

bool isTerminalLeaf(const CfgBlock& block) {
	return block.succs.empty();
}

// A loop currently being structured: the header block and the block its breaks exit to.
struct LoopFrame {
	int header;
	int follow;
};

class Structurer {
public:
	Structurer(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns)
		: cfg(cfg), blocks(cfg.Blocks()), il_insns(il_insns) {}

	StructureTree Build(StructureStats& stats) {
		StructureTree tree;
		if (blocks.empty())
			return tree;
		if (cfg.IsIrreducible()) {
			reason = DeclineReason::Irreducible;
			return declineTree(stats, tree);
		}
		for (const auto& il : il_insns) {
			if (il->Kind() == ILInstr::InitAsync) {
				sawAsync = true;
				reason = DeclineReason::Async;
			}
			if (il->Kind() == ILInstr::Call) {
				auto* call = static_cast<CallInstr*>(il.get());
				if (auto* fn = call->GetFunction(); fn && fn->IsStub() && isGeneratorStubName(fn->Name())) {
					sawGenerator = true;
					reason = DeclineReason::Generator;
				}
			}
		}
		if (reason != DeclineReason::None)
			return declineTree(stats, tree);

		root = structure(0, -1);
		if (reason != DeclineReason::None)
			return declineTree(stats, tree);

		tree.regions = std::move(regions);
		tree.root = root;
		++stats.functions;
		++stats.structured;
		stats.joinFollow += joinFollow;
		stats.noFollow += noFollow;
		stats.successorFollow += successorFollow;
		stats.breakRegions += breakCount;
		stats.continueRegions += continueCount;
		return tree;
	}

private:
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;

	std::vector<Region> regions;
	RegionId root = -1;
	std::unordered_set<int> emitted;
	std::unordered_map<int, RegionId> blockRegion;
	std::vector<LoopFrame> loopStack;
	DeclineReason reason = DeclineReason::None;
	bool sawAsync = false;
	bool sawGenerator = false;
	int joinFollow = 0, noFollow = 0, successorFollow = 0;
	int breakCount = 0, continueCount = 0;
	// A function nested past this many region levels declines rather than overflowing the stack
	// through the structure/structureIf/structureLoop recursion; real code stays far below it.
	static constexpr int kMaxStructureDepth = 1000;
	int structureDepth = 0;

	StructureTree declineTree(StructureStats& stats, StructureTree& tree) {
		++stats.functions;
		++stats.declined;
		stats.asyncSeen += sawAsync ? 1 : 0;
		stats.generatorsSeen += sawGenerator ? 1 : 0;
		switch (reason) {
		case DeclineReason::Irreducible: ++stats.declineIrreducible; break;
		case DeclineReason::Async: ++stats.declineAsync; break;
		case DeclineReason::Generator: ++stats.declineGenerator; break;
		case DeclineReason::Reentry: ++stats.declineReentry; break;
		case DeclineReason::OuterBreak: ++stats.declineOuterBreak; break;
		case DeclineReason::TooDeep: ++stats.declineTooDeep; break;
		case DeclineReason::None: break;
		}
		tree.root = -1;
		return tree;
	}

	RegionId add(Region region) {
		regions.push_back(std::move(region));
		return (RegionId)regions.size() - 1;
	}

	bool onLoopStack(int block) const {
		for (const auto& frame : loopStack)
			if (frame.header == block)
				return true;
		return false;
	}

	RegionId makeLeaf(int block, RegionKind kind) {
		emitted.insert(block);
		Region region;
		region.kind = kind;
		region.header = block;
		const RegionId id = add(std::move(region));
		blockRegion[block] = id;
		return id;
	}

	RegionId makeBreak() {
		++breakCount;
		Region region;
		region.kind = RegionKind::Break;
		return add(std::move(region));
	}

	RegionId makeContinue() {
		++continueCount;
		Region region;
		region.kind = RegionKind::Continue;
		return add(std::move(region));
	}

	RegionId makeSeq(std::vector<RegionId> children) {
		if (children.empty())
			return -1;
		if (children.size() == 1)
			return children.front();
		Region region;
		region.kind = RegionKind::Seq;
		region.children = std::move(children);
		return add(std::move(region));
	}

	// Walk from start to (excluding) follow, building the region that covers that block range.
	RegionId structure(int start, int follow) {
		std::vector<RegionId> children;
		if (++structureDepth > kMaxStructureDepth)
			reason = DeclineReason::TooDeep;
		int cursor = start;
		while (cursor != follow) {
			if (reason != DeclineReason::None)
				break;

			if (!loopStack.empty() && cursor == loopStack.back().follow) {
				children.push_back(makeBreak());
				break;
			}
			if (!loopStack.empty() && cursor == loopStack.back().header && emitted.contains(cursor)) {
				// Only the body-level walk (its follow is the loop follow) reaching the header
				// after emitting body blocks is the implicit iteration; any other reach is a continue.
				if (!children.empty() && follow == cfg.LoopFollow(loopStack.back().header))
					break;
				children.push_back(makeContinue());
				break;
			}
			// Reaching an outer loop's follow needs a labelled break the tree cannot name.
			bool outerEscape = false;
			for (size_t i = 0; i + 1 < loopStack.size(); ++i)
				if (cursor == loopStack[i].follow)
					outerEscape = true;
			if (outerEscape) {
				reason = DeclineReason::OuterBreak;
				break;
			}

			if (emitted.contains(cursor)) {
				if (isTerminalLeaf(blocks[cursor])) {
					children.push_back(blockRegion.at(cursor));
					break;
				}
				reason = DeclineReason::Reentry;
				break;
			}

			if (cfg.IsLoopHeader(cursor) && !onLoopStack(cursor)) {
				children.push_back(structureLoop(cursor));
				if (reason != DeclineReason::None)
					break;
				cursor = cfg.LoopFollow(cursor);
				if (cursor == -1)
					break;
				continue;
			}

			const auto& succs = blocks[cursor].succs;
			if (succs.empty()) {
				children.push_back(makeLeaf(cursor, RegionKind::Return));
				break;
			}
			if (succs.size() == 1) {
				children.push_back(makeLeaf(cursor, RegionKind::Block));
				cursor = succs[0];
				continue;
			}
			// Two-way branch.
			emitted.insert(cursor);
			int continuation = -1;
			children.push_back(structureIf(cursor, continuation));
			if (reason != DeclineReason::None)
				break;
			if (continuation == -1)
				break;
			cursor = continuation;
		}
		--structureDepth;
		return makeSeq(std::move(children));
	}

	// Classify a two-way branch into the three measured follow-node shapes and build the node.
	// Sets continuation to the block the enclosing sequence resumes at.
	RegionId structureIf(int block, int& continuation) {
		const auto& succs = blocks[block].succs;
		const int taken = succs[0];
		const int fall = succs[1];
		const BranchCondition* condition = branchOf(blocks[block]);

		int follow = cfg.Ipdom()[block];
		if (!loopStack.empty()) {
			const int header = loopStack.back().header;
			if (follow != -1 && !cfg.InLoop(header, follow))
				follow = -1;
		}
		if (follow == block)
			follow = -1;

		Region region;
		region.header = block;
		region.condition = condition;

		if (follow == -1) {
			++noFollow;
			region.kind = RegionKind::IfThen;
			region.thenArm = structure(taken, -1);
			anchorJumpMarker(region.thenArm, block);
			continuation = fall;
			return add(std::move(region));
		}
		if (follow == fall) {
			++successorFollow;
			region.kind = RegionKind::IfThen;
			region.thenArm = structure(taken, follow);
			anchorJumpMarker(region.thenArm, block);
			continuation = follow;
			return add(std::move(region));
		}
		if (follow == taken) {
			++successorFollow;
			region.kind = RegionKind::IfThen;
			region.negated = true;
			region.thenArm = structure(fall, follow);
			anchorJumpMarker(region.thenArm, block);
			continuation = follow;
			return add(std::move(region));
		}
		++joinFollow;
		const RegionId thenArm = structure(taken, follow);
		const RegionId elseArm = structure(fall, follow);
		continuation = follow;
		if (elseArm == -1) {
			region.kind = RegionKind::IfThen;
			region.thenArm = thenArm;
			return add(std::move(region));
		}
		if (thenArm == -1) {
			region.kind = RegionKind::IfThen;
			region.negated = true;
			region.thenArm = elseArm;
			return add(std::move(region));
		}
		region.kind = RegionKind::IfThenElse;
		region.thenArm = thenArm;
		region.elseArm = elseArm;
		anchorJumpMarker(thenArm, block);
		anchorJumpMarker(elseArm, block);
		return add(std::move(region));
	}

	// A break/continue arm with no block of its own anchors its marker on the branching block
	// whose edge produced the jump; an arm that is a sequence ending in a jump is not anchored,
	// so its marker is not drawn.
	void anchorJumpMarker(RegionId arm, int branchBlock) {
		if (arm < 0)
			return;
		Region& region = regions[arm];
		if (region.kind == RegionKind::Break || region.kind == RegionKind::Continue) {
			if (region.header == -1)
				region.header = branchBlock;
		}
	}

	int exitTestOrTail(int header) {
		int cursor = header;
		std::unordered_set<int> seen;
		while (seen.insert(cursor).second) {
			const auto& succs = blocks[cursor].succs;
			if (succs.size() == 2)
				return cursor;
			if (succs.size() == 1 && cfg.InLoop(header, succs[0]) && succs[0] != header) {
				cursor = succs[0];
				continue;
			}
			return cursor;
		}
		return cursor;
	}

	RegionId structureLoop(int header) {
		const int follow = cfg.LoopFollow(header);
		loopStack.push_back({ header, follow });

		Region region;
		region.kind = RegionKind::While;
		region.header = header;

		const int exitTest = exitTestOrTail(header);
		bool preTested = false;
		int bodyEntry = header;
		if (blocks[exitTest].succs.size() == 2) {
			const int taken = blocks[exitTest].succs[0];
			const int fall = blocks[exitTest].succs[1];
			if (taken == follow && cfg.InLoop(header, fall)) {
				preTested = true;
				region.loopConditionNegated = true;
				bodyEntry = fall;
			}
			else if (fall == follow && cfg.InLoop(header, taken)) {
				preTested = true;
				region.loopConditionNegated = false;
				bodyEntry = taken;
			}
		}

		if (preTested) {
			emitted.insert(header);
			region.loopCondition = branchOf(blocks[exitTest]);
			region.body = structure(bodyEntry, follow);
		}
		else {
			region.body = structure(header, follow);
		}

		loopStack.pop_back();
		return add(std::move(region));
	}

};

} // namespace

namespace {

struct Marker {
	uint64_t addr;
	bool isOpen;
	bool isBrace;    // participates in brace balance (ends in "{" or is "// }")
	bool reopens;    // the "// } else {" marker: closes one brace and opens the next
	int depth;
	int order;
	std::string text;
};

class Renderer {
public:
	Renderer(const StructureTree& tree, const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs)
		: tree(tree), cfg(cfg), blocks(cfg.Blocks()), idom(cfg.Idom()) {
		const int n = (int)blocks.size();
		lastAsm.assign(n, 0);
		for (int i = 0; i < n; ++i) {
			const uint64_t lo = blocks[i].startAddr;
			const uint64_t hi = (i + 1 < n) ? blocks[i + 1].startAddr : UINT64_MAX;
			uint64_t best = lo;
			for (const auto& instr : machineInstrs)
				if (instr.addr < hi && instr.addr >= best)
					best = instr.addr;
			lastAsm[i] = best;
		}
	}

	StructureAnnotations Render(StructureStats& stats) {
		StructureAnnotations out;
		if (tree.root == -1)
			return out;
		out.structured = true;
		walk(tree.root, 0);

		// Several regions can open, and several can close, at one address. Open markers print
		// outermost-first (shallowest depth first), close markers innermost-first, so the braces
		// nest; ties fall back to emission order.
		std::unordered_map<uint64_t, std::vector<const Marker*>> opensAt, closesAt;
		for (const auto& marker : markers) {
			if (marker.isOpen)
				opensAt[marker.addr].push_back(&marker);
			else
				closesAt[marker.addr].push_back(&marker);
		}
		for (auto& [addr, list] : opensAt) {
			std::sort(list.begin(), list.end(), [](const Marker* a, const Marker* b) {
				return a->depth != b->depth ? a->depth < b->depth : a->order < b->order;
			});
			std::string text;
			for (const Marker* marker : list)
				text += marker->text;
			out.openMarker[addr] = text;
		}
		for (auto& [addr, list] : closesAt) {
			std::sort(list.begin(), list.end(), [](const Marker* a, const Marker* b) {
				return a->depth != b->depth ? a->depth > b->depth : a->order > b->order;
			});
			std::string text;
			for (const Marker* marker : list)
				text += marker->text;
			out.closeMarker[addr] = text;
		}

		stats.bracedRegions += bracedRegions;
		stats.braceBalanceViolations += checkBalance();
		return out;
	}

private:
	const StructureTree& tree;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<int>& idom;
	std::vector<uint64_t> lastAsm;
	std::vector<Marker> markers;
	std::unordered_map<RegionId, std::vector<int>> emittedMemo;
	int order = 0;
	int bracedRegions = 0;

	bool reachable(int block) const { return idom[block] != -1; }

	const std::vector<int>& emittedBlocks(RegionId id) {
		if (auto it = emittedMemo.find(id); it != emittedMemo.end())
			return it->second;
		emittedMemo[id] = {};   // guard against a shared-leaf cycle
		std::unordered_set<int> acc;
		const Region& region = tree.regions[id];
		const auto addSub = [&](RegionId child) {
			if (child >= 0)
				for (int block : emittedBlocks(child))
					acc.insert(block);
		};
		switch (region.kind) {
		case RegionKind::Block:
		case RegionKind::Return:
			acc.insert(region.header);
			break;
		case RegionKind::IfThen:
			acc.insert(region.header);
			addSub(region.thenArm);
			break;
		case RegionKind::IfThenElse:
			acc.insert(region.header);
			addSub(region.thenArm);
			addSub(region.elseArm);
			break;
		case RegionKind::While:
			for (int block : cfg.LoopBody(region.header))
				acc.insert(block);
			addSub(region.body);
			break;
		case RegionKind::Seq:
			for (RegionId child : region.children)
				addSub(child);
			break;
		default:
			break;
		}
		std::vector<int> result(acc.begin(), acc.end());
		std::sort(result.begin(), result.end());
		emittedMemo[id] = result;
		return emittedMemo[id];
	}

	std::vector<int> braceBlocks(RegionId id) {
		const Region& region = tree.regions[id];
		if (region.kind == RegionKind::While) {
			std::vector<int> body = cfg.LoopBody(region.header);
			std::sort(body.begin(), body.end());
			return body;
		}
		return emittedBlocks(id);
	}

	// A region is braceable when its enclosed blocks form one contiguous run with no foreign
	// reachable block inside, and the arms are laid out in nesting order.
	bool braceable(RegionId id, const std::vector<int>& regionBlocks) {
		if (regionBlocks.empty())
			return false;
		const int lo = regionBlocks.front();
		const int hi = regionBlocks.back();
		const std::unordered_set<int> inRegion(regionBlocks.begin(), regionBlocks.end());
		for (int i = lo; i <= hi; ++i)
			if (reachable(i) && !inRegion.contains(i))
				return false;
		const Region& region = tree.regions[id];
		if (region.kind == RegionKind::IfThen || region.kind == RegionKind::IfThenElse
			|| region.kind == RegionKind::While)
			if (region.header != lo)
				return false;
		if (region.kind == RegionKind::IfThenElse) {
			const auto& thenB = emittedBlocks(region.thenArm);
			const auto& elseB = emittedBlocks(region.elseArm);
			if (thenB.empty() || elseB.empty() || thenB.back() >= elseB.front())
				return false;
		}
		return true;
	}

	std::string condText(const BranchCondition* condition, bool negated) {
		std::string base = (condition == nullptr || !condition->resolved) ? "/* cond */" : condition->ToString();
		return negated ? "!(" + base + ")" : base;
	}

	void pushMarker(uint64_t addr, bool isOpen, bool isBrace, bool reopens, int depth, std::string text) {
		markers.push_back(Marker{ addr, isOpen, isBrace, reopens, depth, order++, std::move(text) });
	}

	void walk(RegionId id, int depth) {
		if (id < 0)
			return;
		const Region& region = tree.regions[id];
		switch (region.kind) {
		case RegionKind::Seq:
			for (RegionId child : region.children)
				walk(child, depth);
			return;
		case RegionKind::Block:
		case RegionKind::Return:
			return;
		case RegionKind::Break:
			if (region.header >= 0)
				pushMarker(lastAsm[region.header], false, false, false, depth, "    //   break;\n");
			return;
		case RegionKind::Continue:
			if (region.header >= 0)
				pushMarker(lastAsm[region.header], false, false, false, depth, "    //   continue;\n");
			return;
		case RegionKind::IfThen: {
			const auto regionBlocks = braceBlocks(id);
			if (braceable(id, regionBlocks)) {
				++bracedRegions;
				pushMarker(blocks[region.header].startAddr, true, true, false, depth,
					std::format("    // if ({}) {{\n", condText(region.condition, region.negated)));
				walk(region.thenArm, depth + 1);
				pushMarker(lastAsm[regionBlocks.back()], false, true, false, depth, "    // }\n");
			}
			else {
				walk(region.thenArm, depth);
			}
			return;
		}
		case RegionKind::IfThenElse: {
			const auto regionBlocks = braceBlocks(id);
			if (braceable(id, regionBlocks)) {
				++bracedRegions;
				const auto& thenB = emittedBlocks(region.thenArm);
				pushMarker(blocks[region.header].startAddr, true, true, false, depth,
					std::format("    // if ({}) {{\n", condText(region.condition, region.negated)));
				walk(region.thenArm, depth + 1);
				pushMarker(lastAsm[thenB.back()], false, true, true, depth, "    // } else {\n");
				walk(region.elseArm, depth + 1);
				pushMarker(lastAsm[regionBlocks.back()], false, true, false, depth, "    // }\n");
			}
			else {
				walk(region.thenArm, depth);
				walk(region.elseArm, depth);
			}
			return;
		}
		case RegionKind::While: {
			const auto regionBlocks = braceBlocks(id);
			if (braceable(id, regionBlocks)) {
				++bracedRegions;
				pushMarker(blocks[region.header].startAddr, true, true, false, depth,
					std::format("    // while ({}) {{\n", condText(region.loopCondition, region.loopConditionNegated)));
				walk(region.body, depth + 1);
				pushMarker(lastAsm[regionBlocks.back()], false, true, false, depth, "    // }\n");
			}
			else {
				walk(region.body, depth);
			}
			return;
		}
		default:
			return;
		}
	}

	int checkBalance() {
		std::vector<const Marker*> ordered;
		for (const auto& marker : markers)
			if (marker.isBrace)
				ordered.push_back(&marker);
		std::sort(ordered.begin(), ordered.end(), [](const Marker* a, const Marker* b) {
			if (a->addr != b->addr)
				return a->addr < b->addr;
			if (a->isOpen != b->isOpen)
				return a->isOpen;   // an opener prints before the block's asm, a closer after
			return a->isOpen ? (a->depth < b->depth) : (a->depth > b->depth);
		});
		int violations = 0;
		int depth = 0;
		for (const Marker* marker : ordered) {
			if (marker->isOpen) {
				++depth;
			}
			else if (marker->reopens) {
				// "// } else {" closes the then-arm and reopens for the else-arm: net zero.
				if (depth <= 0)
					++violations;
			}
			else {
				--depth;
				if (depth < 0)
					++violations;
			}
		}
		if (depth != 0)
			++violations;
		return violations;
	}
};

} // namespace

StructureAnnotations RenderStructureComments(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<MachineInstr>& machineInstrs, StructureStats& stats) {
	Renderer renderer(tree, cfg, machineInstrs);
	return renderer.Render(stats);
}

StructureTree BuildStructure(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	StructureStats& stats) {
	Structurer structurer(cfg, il_insns);
	return structurer.Build(stats);
}

#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class FunctionCfg;
class ILInstr;
struct CfgBlock;
struct BranchCondition;
struct MachineInstr;

using RegionId = int;

enum class RegionKind {
	Block,        // a single CFG block's straight-line body; header names it
	Seq,          // ordered children, emitted in turn
	IfThen,       // condition + thenArm; no else
	IfThenElse,   // condition + thenArm + elseArm
	While,        // pre-tested loop: loopCondition (may be absent) + body
	Break,        // leave the enclosing loop
	Continue,     // re-enter the enclosing loop
	Return,       // block ends the function (ret/trap/indirect tail)
};

struct Region {
	RegionKind kind;
	int        header = -1;   // the block naming or anchoring the region; -1 for a Seq or unanchored break/continue

	const BranchCondition* condition = nullptr;
	bool       negated = false;
	RegionId   thenArm = -1;
	RegionId   elseArm = -1;

	const BranchCondition* loopCondition = nullptr;
	bool       loopConditionNegated = false;
	RegionId   body = -1;

	std::vector<RegionId> children;
};

struct StructureTree {
	std::vector<Region> regions;   // regions[root] is the function root; empty => declined
	RegionId root = -1;
};

// Per-dump structuring tallies, accumulated across functions and reported once at the end.
struct StructureStats {
	int functions = 0;
	int structured = 0;
	int declined = 0;
	int declineIrreducible = 0;
	int declineAsync = 0;
	int declineGenerator = 0;
	int declineReentry = 0;
	int declineOuterBreak = 0;
	int declineTooDeep = 0;
	int joinFollow = 0;         // follow is a separate join of both arms
	int noFollow = 0;           // arms never rejoin
	int successorFollow = 0;    // follow is one of the two successors
	int breakRegions = 0;
	int continueRegions = 0;
	int generatorsSeen = 0;
	int asyncSeen = 0;
	int bracedRegions = 0;
	int braceBalanceViolations = 0;
};

StructureTree BuildStructure(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	StructureStats& stats);

// openMarker is printed before the first asm line of the block at this address; closeMarker
// after the last asm line of the block at this address. Empty when the tree declined.
struct StructureAnnotations {
	std::unordered_map<uint64_t, std::string> openMarker;
	std::unordered_map<uint64_t, std::string> closeMarker;
	bool structured = false;
};

StructureAnnotations RenderStructureComments(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<MachineInstr>& machineInstrs, StructureStats& stats);

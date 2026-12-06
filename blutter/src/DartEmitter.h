#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class FunctionCfg;
class ILInstr;
struct MachineInstr;
struct StructureTree;
struct SsaReachingDefs;
struct FnParams;

// Per-dump tallies of the `// dart:` emitter's outcome, reported once at the end. gate-pass (the
// functions that cleared the structural gate) is emitted-real plus the four reject-return counts.
struct EmitterStats {
	int emittedReal = 0;
	int emittedLiteral = 0;
	int emittedDouble = 0;
	int emittedString = 0;
	int emittedParam = 0;
	int emittedInterpolation = 0;
	int rejectBranch = 0;
	int rejectCall = 0;
	int rejectLoop = 0;
	int rejectEffectful = 0;
	int rejectUnmodeled = 0;
	int rejectReturnUnrecovered = 0;
	int rejectReturnUnexpressible = 0;
	int rejectDoubleNonRoundtrip = 0;
	int rejectStringUnencodable = 0;
	int treeDeclined = 0;
};

// Returns the single Dart statement that makes up one function's body, and tallies the outcome into stats.
// It returns `return <value>;` for a branch-free, loop-free function
// whose reachable code makes no call and has no effect, other than building the string interpolation it returns,
// and whose single return is a grounded literal, parameter or string interpolation.
// It returns nothing for any other function.
// Keys off tree.root != -1, so single-block functions are in scope.
std::optional<std::string> EmitFunctionDart(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, EmitterStats& stats);

std::string UnimplementedStatement(uint64_t fnAddr);

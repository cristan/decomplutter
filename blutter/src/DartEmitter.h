#pragma once
#include <cstdint>
#include <memory>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// What decompiled Dart writes for the arguments of a call it can't write them for.
inline constexpr std::string_view UnknownArguments = "/* unknown arguments */";

class DartClass;
class DartFunction;
class FunctionCfg;
class ILInstr;
struct MachineInstr;
struct StructureTree;
struct SsaReachingDefs;
struct FnParams;

// Per-dump tallies of the `// dart:` emitter's outcome, reported once at the end. gate-pass (the
// functions that cleared the structural gate) is emitted-real plus the four reject-return counts and the unnameable-class count.
// The emitted kinds count return statements, of which a function with branches has several.
struct EmitterStats {
	int emittedReal = 0;
	int emittedWithBranches = 0;
	int emittedBoxed = 0;
	int emittedField = 0;
	int emittedLiteral = 0;
	int emittedDouble = 0;
	int emittedString = 0;
	int emittedParam = 0;
	int emittedInterpolation = 0;
	int emittedReturnedCall = 0;
	int emittedIfNull = 0;
	int emittedWithCalls = 0;
	int emittedWithStores = 0;
	int rejectBranch = 0;
	int rejectCall = 0;
	int rejectLoop = 0;
	int rejectEffectful = 0;
	int rejectUnmodeled = 0;
	int rejectReturnUnrecovered = 0;
	int rejectReturnUnexpressible = 0;
	int rejectDoubleNonRoundtrip = 0;
	int rejectStringUnencodable = 0;
	int rejectUnreachableCode = 0;
	int rejectUnnameableClass = 0;
	int treeDeclined = 0;
};

// The Dart statements of a function's body, and the classes and top-level functions they name.
struct DecompiledBody {
	std::vector<std::string> statements;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
};

// Returns the Dart statements that make up one function's body, and tallies the outcome into stats.
// It returns them for a loop-free function whose reachable code has no effect
// other than calls to top-level functions, static methods, functions without a name
// and instance methods called directly on `this`, a parameter or the result of an earlier call,
// stores to fields of `this` of null or a value it can write, and building the string interpolations it returns.
// Its branches must each compare an int parameter with another or with a constant, such as `if (arg0 < 0) {`,
// and no block may lie on every path from a branch to the function's returns.
// A branch whose arms make no call or store and stay in the function, such as the slow path of an allocation, needs neither.
// Each return becomes `return <value>;`, with a grounded literal, parameter,
// string interpolation, an int or double the function boxes, or the result of a call as the value.
// Every other call becomes a statement such as `TaskbarHelper.clearProgressBar();`,
// `fn_0x4c7068(/* unknown arguments */);` or `arg0.toJson();`, and each store to a field of `this` one like `this._offset = arg0;`.
// A call whose result a later statement or a return reads declares a variable for it, such as `final cloneResult = this.clone();`,
// unless the call is the statement right before a return that reads it, which then becomes `return this.clone();`.
// A generative constructor returns no value: its returns become `return;`, and the one that ends its body is left out.
// It returns nothing for any other function.
// Nor does it for a function with unreachable code, such as a catch handler,
// unless that code is only the slow path of its stack-overflow check.
// Nor for a function whose statements name a class that isNameable says its code can't name.
// Keys off tree.root != -1, so single-block functions are in scope.
std::optional<DecompiledBody> EmitFunctionDart(const StructureTree& tree, const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, bool isGenerativeConstructor, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	EmitterStats& stats);

// Returns whether d0 rather than r0 was written last on some path to the return at retAddr.
// A function that returns an unboxed double returns it in d0, so r0 then holds something else.
bool D0WrittenLast(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr);

std::string UnimplementedStatement(uint64_t fnAddr);

// Returns the function itself, or its tear-off when the app lost the function's type,
// which an AOT app keeps for every closure, like `Frame Function(String)` for the stack_trace package's `Frame.parseVM`.
dart::FunctionPtr functionWithType(const dart::Function& func);

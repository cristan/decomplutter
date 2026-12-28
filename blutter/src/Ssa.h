#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

class AnalyzedFnData;
class DartFnBase;
class FunctionCfg;
struct ArgumentsInRegisters;
struct FnParams;

// The SSA variable domain: one physical register, or one fp-relative frame slot keyed by its offset.
struct Var {
	bool slot = false;
	int reg = 0;
	int offset = 0;

	bool operator<(const Var& other) const;
	bool operator==(const Var& other) const = default;
};

Var RegVar(int reg);
Var SlotVar(int offset);

bool isSsaReg(int reg);

std::string SlotName(int fpOffset);

// Returns the index of the parameter in each register and local slot that holds one after the function's prologue.
std::map<Var, int> ParametersAfterPrologue(const FnParams& params);

struct SsaValue {
	// Record is the unboxed record that a function returns, and RecordField the r0 or r1 of a call that returns one.
	// SetByRuntime is an exception, stack trace, constant or boxed number that the runtime passes to a catch block.
	enum Kind { Def, Phi, Clobbered, Param, LiveIn, Record, RecordField, SetByRuntime } kind;
	Var var;
	int block = 0;
	uint64_t defAddr = 0;      // defining instruction, or join-block leader for a phi
	int paramIndex = -1;
	// phi: one per path into its block; Record: its fields; RecordField: the result of the call; SetByRuntime: the number to box
	std::vector<SsaValue*> operands;
	std::vector<std::string> fieldNames;   // of a Record or a call's result, such as `$1` or `name`
	std::string name;                  // of a SetByRuntime without operand, such as `exception@0x43efe4`
	std::vector<SsaValue*> users;      // phis that reference this value as an operand
	SsaValue* replacedBy = nullptr;    // set when a trivial phi is removed
};

// Returns the value itself, or the one that replaced it when the SSA found it to be a trivial phi.
SsaValue* finalReplacement(SsaValue* value);

// Returns the name that the assembly gives the value, such as `v@0x43efe4` for the result of the instruction at that address.
std::string SsaName(const SsaValue* value, const AnalyzedFnData& analyzed);

// Outlives Build() so a later pass can read the reaching definition behind a register use.
// pool owns every SsaValue; the maps point into it, keyed by (instruction address, register).
struct SsaReachingDefs {
	std::vector<std::unique_ptr<SsaValue>> pool;
	std::map<std::pair<uint64_t, int>, SsaValue*> defOf;   // value defined in the register at this address
	std::map<std::pair<uint64_t, int>, SsaValue*> useOf;   // value read by the register's use at this address
	std::map<uint64_t, SsaValue*> copiedValueAt;           // value that the MoveRegInstr or LoadFrameSlotInstr at this address copies to a register
	std::map<uint64_t, SsaValue*> returnOf;                // value that the ReturnInstr at this address returns
	// The value a register Dart passes arguments in holds at a call to a Dart function whose argument registers aren't known.
	std::map<std::pair<uint64_t, int>, SsaValue*> registerAtCall;
	// The keys of registerAtCall whose register may hold a leftover instead of an argument.
	std::set<std::pair<uint64_t, int>> possibleLeftovers;
	// The value of a register that a call may read besides its known arguments, or a return when its result may be in r0 or d0.
	std::map<std::pair<uint64_t, int>, SsaValue*> possiblyReadRegisterAt;
	std::unordered_map<uint64_t, int> maxFpuArgumentsAtCall;
	// The store that filled a stack slot for a call, as (instruction address, register), keyed by the call's address and the slot, counted in words above SP,
	// when the call's block made that store after its previous call.
	std::map<std::pair<uint64_t, int>, std::pair<uint64_t, int>> stackArgumentAtCall;
	std::set<int> registersWithPossibleArguments;
};

// Additive SSA naming for one function's disassembly, keyed by address so the render loop
// can look each annotation up as it walks the asm and IL. Everything here is empty when SSA was
// declined, so a declined function renders through the existing path unchanged.
struct SsaAnnotations {
	// Appended to the IL comment line of the instruction that starts at this address.
	std::unordered_map<uint64_t, std::string> ilHint;
	// Appended to the raw asm line at this address (an instruction with no IL line).
	std::unordered_map<uint64_t, std::string> asmHint;
	// Printed as its own comment line before the first line of the block that starts here.
	std::unordered_map<uint64_t, std::string> phiHeader;
	SsaReachingDefs reaching;
};

// The field names of the two-field records that functions return in r0 and r1.
struct UnboxedRecordReturns {
	std::unordered_map<const DartFnBase*, std::vector<std::string>> ofFunction;
	// Keyed by the offset that a dispatch table call adds to the class id.
	std::unordered_map<int64_t, std::vector<std::string>> ofSelector;
};

// stackParamOffsets maps a parameter index to the fp offset of the slot the caller passes it in.
SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const std::map<int, int>& stackParamOffsets,
	const UnboxedRecordReturns& unboxedRecordReturns, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall);

#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class DartFnBase;
class FunctionCfg;
class ILInstr;
struct MachineInstr;
struct FnParams;

// The SSA variable domain: one physical register, or one fp-relative frame slot keyed by its offset.
struct Var {
	bool slot = false;
	int reg = 0;
	int offset = 0;

	bool operator<(const Var& other) const;
};

struct SsaValue {
	enum Kind { Def, Phi, Clobbered, Param, LiveIn } kind;
	Var var;
	int block = 0;
	uint64_t defAddr = 0;      // defining instruction, or join-block leader for a phi
	int paramIndex = -1;
	std::vector<SsaValue*> operands;   // phi: one per reachable predecessor
	std::vector<SsaValue*> users;      // phis that reference this value as an operand
	SsaValue* replacedBy = nullptr;    // set when a trivial phi is removed
};

// Returns the value itself, or the one that replaced it when the SSA found it to be a trivial phi.
SsaValue* finalReplacement(SsaValue* value);

// Outlives Build() so a later pass can read the reaching definition behind a register use.
// pool owns every SsaValue; the maps point into it, keyed by (instruction address, register).
struct SsaReachingDefs {
	std::vector<std::unique_ptr<SsaValue>> pool;
	std::map<std::pair<uint64_t, int>, SsaValue*> defOf;   // value defined in the register at this address
	std::map<std::pair<uint64_t, int>, SsaValue*> useOf;   // value read by the register's use at this address
	std::map<uint64_t, SsaValue*> returnOf;                // value in r0 at the ReturnInstr at this address
	// The value a register Dart passes arguments in holds at a call to a Dart function whose argument registers aren't known,
	// when the call's block read or wrote that register before the call.
	std::map<std::pair<uint64_t, int>, SsaValue*> registerAtCall;
	// The store that filled a stack slot for a call, as (instruction address, register), keyed by the call's address and the slot, counted in words above SP,
	// when the call's block made that store after its previous call.
	std::map<std::pair<uint64_t, int>, std::pair<uint64_t, int>> stackArgumentAtCall;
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

// stackParamOffsets maps a parameter index to the fp offset of the slot the caller passes it in.
// withUnboxedRecordReturn holds the functions a caller reads r1 from right after calling them:
// such a function returns an unboxed record of two fields in r0 and r1.
// selectorsWithUnboxedRecordReturn holds the same for dispatch table calls: the offsets such a call adds to the class id.
SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, FnParams& params,
	const std::map<int, int>& stackParamOffsets, bool isRecovered,
	const std::unordered_set<DartFnBase*>& withUnboxedRecordReturn,
	const std::unordered_set<int64_t>& selectorsWithUnboxedRecordReturn);

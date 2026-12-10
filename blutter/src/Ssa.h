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
struct AsmText;
struct FnParams;

// The SSA variable domain: one physical register, or one fp-relative frame slot keyed by its
// offset and access width (a 4-byte and an 8-byte use of the same offset are distinct).
struct Var {
	bool slot = false;
	int reg = 0;
	int offset = 0;
	int width = 0;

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

// Outlives Build() so a later pass can read the reaching definition behind a register use.
// pool owns every SsaValue; the maps point into it, keyed by (instruction address, register).
struct SsaReachingDefs {
	std::vector<std::unique_ptr<SsaValue>> pool;
	std::map<std::pair<uint64_t, int>, SsaValue*> defOf;   // value defined in the register at this address
	std::map<std::pair<uint64_t, int>, SsaValue*> useOf;   // value read by the register's use at this address
	std::map<uint64_t, SsaValue*> returnOf;                // value in r0 at the ReturnInstr at this address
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

// stackParamOffsets maps a signature parameter index to the fp offset of the slot the caller passes it in.
// withUnboxedRecordReturn holds the functions a caller reads r1 from right after calling them:
// such a function returns an unboxed record of two fields in r0 and r1.
// selectorsWithUnboxedRecordReturn holds the same for dispatch table calls: the offsets such a call adds to the class id.
SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const std::vector<AsmText>& asmTexts,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, FnParams& params,
	const std::map<int, int>& stackParamOffsets, bool isRecovered,
	const std::unordered_set<DartFnBase*>& withUnboxedRecordReturn,
	const std::unordered_set<int64_t>& selectorsWithUnboxedRecordReturn);

// A load or store between an SSA register and an fp-relative frame slot.
bool IsSsaFrameAccess(const char* asmLine);

// A 64-bit copy between two SSA registers, such as `mov x1, x0`.
bool IsSsaRegisterMove(const char* asmLine);

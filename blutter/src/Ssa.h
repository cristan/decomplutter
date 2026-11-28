#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class FunctionCfg;
class ILInstr;
struct AsmText;
struct FnParams;

// Additive SSA naming for one function's disassembly, keyed by address so the render loop
// can look each annotation up as it walks the asm and IL. Every map is empty when SSA was
// declined, so a declined function renders through the existing path unchanged.
struct SsaAnnotations {
	// Appended to the IL comment line of the instruction that starts at this address.
	std::unordered_map<uint64_t, std::string> ilHint;
	// Appended to the raw asm line at this address (an instruction with no IL line).
	std::unordered_map<uint64_t, std::string> asmHint;
	// Printed as its own comment line before the first line of the block that starts here.
	std::unordered_map<uint64_t, std::string> phiHeader;
};

SsaAnnotations BuildSsaAnnotations(const FunctionCfg& cfg, const std::vector<AsmText>& asmTexts,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, FnParams& params, bool isRecovered);

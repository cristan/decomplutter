#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include <memory>

class ILInstr;
struct SsaReachingDefs;
struct FnParams;

// Recovered Dart expressions for one function, keyed by the address of the IL instruction whose
// line carries the annotation. Empty when SSA was declined (so a declined function is untouched).
// contradictions collects the per-function invariant violations; it stays empty on a faithful dump.
std::unordered_map<uint64_t, std::string> BuildExpressions(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, uint64_t fnAddr, std::vector<std::string>& contradictions);

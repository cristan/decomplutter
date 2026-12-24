#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>

class FunctionInstructions;
struct FnParams;

// Recovered Dart expressions for one function, keyed by the address of the IL instruction whose
// line carries the annotation. Empty when SSA was declined (so a declined function is untouched).
std::unordered_map<uint64_t, std::string> BuildExpressions(const FunctionInstructions& code, FnParams& params, bool isRecovered);

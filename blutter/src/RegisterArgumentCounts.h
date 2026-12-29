#pragma once
#include "CodeAnalyzer.h"
#include <cstdint>
#include <unordered_map>

class DartApp;
class DartFunction;

// Counts the arguments that direct calls pass to each function, and stores the counts in its ArgumentsFromCallers.
// Returns the counts of each dispatch table call, by the address of the call.
std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsInRegisters(DartApp& app);

// Returns the argument counts of the function's dispatch table calls, by the address of the call.
std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsOfDispatchCallsIn(DartFunction& dartFn, const DartApp& app);

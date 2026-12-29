#pragma once
#include "CodeAnalyzer.h"
#include <cstdint>
#include <unordered_map>

class DartApp;
class DartFunction;

// Counts the arguments that direct calls pass to each function, and stores the counts in its ArgumentsFromCallers.
// Returns the counts of each dispatch table call, by the address of the call.
std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsInRegisters(DartApp& app);

// Counts the arguments of the calls in a function that is analyzed after countArgumentsInRegisters, and returns the counts of its dispatch table calls.
std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsOfCallsIn(DartFunction& dartFn, const DartApp& app);

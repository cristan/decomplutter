#pragma once
#include "CodeAnalyzer.h"
#include <cstdint>
#include <unordered_map>

class DartApp;

// Counts the arguments that direct calls pass to each function, and stores the counts in its ArgumentsFromCallers.
// Returns the counts of each dispatch table call, by the address of the call.
std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsInRegisters(DartApp& app);

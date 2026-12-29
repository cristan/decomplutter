#pragma once
#include "Disassembler.h"
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

class FunctionInstructions;
class ILInstr;

// A `yield` or `yield*`, which compiles to a store in the iterator or an add to the stream, and a call that suspends the function.
struct Yield {
	uint64_t storeOrCallAddr;
	// The instruction that stores the value or passes it to the call, and the register it does that from.
	uint64_t valueReadAddr;
	A64::Register valueReg;
	bool isYieldStar;
	std::set<uint64_t> instructionAddrs;
	// The jumps to the return for when the stream's listener has cancelled its subscription.
	std::set<std::pair<int, int>> hiddenEdges;
};

// Returns nothing when a yield can't be written as Dart, such as one in a `try` whose `finally` also runs when the listener cancels.
std::vector<Yield> FindYields(const FunctionInstructions& code);

// Returns whether a generator makes the call before its own code: to suspend itself, or to copy the captured parameters for each iterator.
bool StartsGenerator(const FunctionInstructions& code, ILInstr* call);

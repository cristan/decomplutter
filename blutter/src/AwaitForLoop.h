#pragma once
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

class FunctionInstructions;

// An `await for`, which compiles to a loop over a `StreamIterator` with its methods inlined, and to code that cancels its subscription.
struct AwaitForLoop {
	int header;
	// The block that awaits whether there is a next event, and those that it leads to.
	int awaitBlock;
	int bodyBlock;
	int blockAfter;
	// The block that cancels the subscription and rethrows when the loop throws.
	int catchBlock;
	uint64_t rethrowAddr;
	uint64_t streamStoreAddr;
	uint64_t eventLoadAddr;
	std::set<uint64_t> instructionAddrs;
	// The jumps to code that `await for` implies, such as that of `cancel`.
	std::set<std::pair<int, int>> hiddenEdges;
};

// Leaves out loops with code that Dart would run before it cancels the subscription and that the app runs after it.
std::vector<AwaitForLoop> FindAwaitForLoops(const FunctionInstructions& code);

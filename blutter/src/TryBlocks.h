#pragma once
#include "VarValue.h"
#include <cstdint>
#include <memory>
#include <vector>

class DartApp;
class DartFunction;

// What the runtime puts in a stack slot before it jumps to a catch block: a constant, or the value of another slot.
struct CatchBlockInput {
	int offset; // from FP
	int sourceOffset; // from FP
	// Whether the source slot holds an int or double itself, for which the runtime creates an object.
	bool boxesNumber;
	std::shared_ptr<const VarValue> constant;
};

// A call from which the runtime jumps to a catch block when it throws.
struct CallInTry {
	uint64_t addr;
	uint64_t catchAddr;
	std::vector<CatchBlockInput> inputs;
};

// Returns the calls ordered by address.
std::vector<CallInTry> CallsInTry(const DartFunction& fn, DartApp& app);

std::vector<uint64_t> CatchAddrsOfTriesWithoutCalls(const DartFunction& fn);

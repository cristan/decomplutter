#pragma once
#include "ListAccess.h"
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

// The code of `list.add(x)`, which calls a method that makes a larger array when the old one is full.
// TODO: Recognize it from the SDK's source and remove this special case.
struct InlinedListAdd {
	List list;
	uint64_t statementAddr;
	std::set<uint64_t> instructionAddrs;
	// What the instructions compute, which later code can read too.
	std::vector<SsaValue*> computedValues;
};

std::optional<InlinedListAdd> InlinedListAddEndingAt(const FunctionInstructions& code, ILInstr* il);

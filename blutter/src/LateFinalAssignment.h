#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

class FunctionInstructions;
class ILInstr;
class StoreFieldInstr;

// An assignment to a `late final` field without an initializer: the store, and the check that throws when the field is already set.
struct LateFinalAssignment {
	StoreFieldInstr* store;
	ILInstr* errorCall;
	std::set<uint64_t> checkAddrs;
	std::string fieldName;
};

inline const std::string kThrowFieldAlreadyInitialized = "[dart:_internal] LateError::_throwFieldAlreadyInitialized";

std::vector<LateFinalAssignment> FindLateFinalAssignments(const FunctionInstructions& code);

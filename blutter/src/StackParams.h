#pragma once
#include <map>
#include <memory>
#include <optional>
#include <vector>

class DartFunction;
class ILInstr;
struct DecompilationContext;

// The frame offsets of a function's stack parameters by their indexes, and the number of all its parameters when only its callers show it.
struct StackParams {
	std::map<int, int> offsetOfParam;
	std::optional<int> countFromCallers;
	// Whether there can be more parameters before those in offsetOfParam.
	bool mayMissFirst = false;
};

int stackParameterCountFromReads(const std::vector<std::unique_ptr<ILInstr>>& il_insns);
StackParams stackParams(DartFunction* dartFn, const DecompilationContext& context);

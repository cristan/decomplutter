#pragma once
#include "Disassembler.h"
#include "Ssa.h"
#include <bitset>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

class FunctionInstructions;
class ILInstr;

class FrameValues {
public:
	explicit FrameValues(const FunctionInstructions& code);

	// Returns registers not written since the class id load whose value is read after the call.
	// Dart's compiler copies such an argument after that load.
	std::set<int> RegistersWithoutArgumentOf(const ILInstr* call) const;
	// Equal numbers mean the same value: a parameter's index, or the address of the first instruction that copied it.
	std::optional<uint64_t> ValueAtCall(const ILInstr* call, A64::Register reg) const;

private:
	using CopiedValues = std::map<Var, uint64_t>;

	const FunctionInstructions& code;
	std::vector<CopiedValues> valuesAtStartOfBlock;
	std::bitset<A64::Register::kNumberOfRegisters> writtenRegisters;

	CopiedValues valuesAfter(CopiedValues values, uint64_t start, uint64_t end) const;
	CopiedValues valuesAfterPredecessors(int block, const std::vector<std::optional<CopiedValues>>& valuesAtEndOfBlock) const;
	bool makesCall(const ILInstr* il) const;
	bool hasUnusedNonArgumentRegister(bool isDecimal) const;
	bool isReadAfter(const ILInstr* call, const Var& slot) const;
};

#pragma once
#include "IntCalculation.h"
#include "Uint32Calculations.h"
#include <cstdint>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

class FunctionContexts;
class FunctionInstructions;
class ILInstr;
struct LateFieldRead;
class LoadFieldInstr;
class LoadStaticFieldInstr;
class Operations;
struct ShownAssembly;
struct SsaValue;

// Where a function uses its values, and what may run before that.
class EvaluationOrder {
public:
	EvaluationOrder(const FunctionInstructions& code, const Operations& operations, FunctionContexts& contexts, const ShownAssembly& shown, bool writesIntCalculations);

	// Returns the int that the instruction calculates when it can be written as Dart, or null.
	SsaValue* WritableCalculatedInt(const ILInstr* il) const { return writesIntCalculations ? CalculatedInt(code, il) : nullptr; }
	const Uint32Calculations& Uint32() const { return uint32Calculations; }
	// Returns the result of a calculation, which gets a variable if it is read more than once, or null.
	SsaValue* CalculationResult(const ILInstr* il) const;

	// Returns the addresses of the instructions that read the value from a register or the stack.
	std::vector<uint64_t> ReadAddrs(const SsaValue* value) const;

	// Returns the addresses of the instructions that use the value: as an operand, as an argument of a call, or to return it.
	// An instruction that is part of an operation uses it where the operation is written.
	std::vector<uint64_t> UseAddrs(const SsaValue* value, bool includesPossibleLeftovers = true) const;

	// Returns the last address of each block after which a value that depends on the path becomes this one or one computed from it.
	std::vector<uint64_t> EndsOfPathsJoining(const SsaValue* value) const;

	bool IsUsedOnceInItsLoop(const SsaValue* value) const;
	size_t TimesRead(const SsaValue* value) const;
	bool IsReadOnce(const SsaValue* value) const { return TimesRead(value) == 1; }
	bool IsWrittenWhereRead(ILInstr* calculation) const;

	bool MayChangeFieldsBetween(uint64_t from, uint64_t to) const;
	bool ReachesAnyBeforeFieldChange(uint64_t from, const std::vector<uint64_t>& addrs) const;
	bool MayChangeBefore(uint64_t addr, ILInstr* load) const;
	bool MayChangeBeforeRead(const SsaValue* value, ILInstr* load, std::optional<uint64_t> readAddr) const;

	// Reading the field can run its initializer or throw, so the order changes when its value is used after a later call or field store,
	// after a later field read, unless it is the first value of a list or object or the first argument of a call,
	// or in a later block than the one that starts where the read ends, as a branch may skip that later block.
	bool KeepsOrderWhereUsed(const LateFieldRead& read, SsaValue* value) const;
	bool KeepsOrderAtEndOf(int block, const LateFieldRead& read) const;
	bool IsJoinedOrUsedAfter(uint64_t addr, const SsaValue* value) const;

private:
	const FunctionInstructions& code;
	const Operations& operations;
	FunctionContexts& contexts;
	const ShownAssembly& shown;
	bool writesIntCalculations;
	Uint32Calculations uint32Calculations;
	std::unordered_map<const SsaValue*, std::vector<uint64_t>> readAddrsOfValue;

	// Returns the values that the instruction, or a select after it, computes from what it reads, and that Dart writes where they are used.
	std::vector<const SsaValue*> valuesComputedFromReadAt(uint64_t readAddr) const;
	bool isReceiverOfCall(const std::pair<uint64_t, int>& callAndRegister) const;
	bool isWrittenAsOperand(const ILInstr* il) const;
	bool mayChangeBetween(uint64_t from, uint64_t to, ILInstr* load) const;
	bool mayChangeBetween(uint64_t from, uint64_t to, LoadFieldInstr* load) const;
	bool mayChangeBetween(uint64_t from, uint64_t to, const LoadStaticFieldInstr* load) const;
	bool mayChangeFields(ILInstr* il) const;
	bool isEvaluatedFirst(const SsaValue* value, uint64_t addr) const;
};

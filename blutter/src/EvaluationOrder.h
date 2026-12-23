#pragma once
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

class FunctionContexts;
class FunctionInstructions;
class ILInstr;
struct LateFieldRead;
class LoadFieldInstr;
class Operations;
struct SsaValue;

// Where a function uses its values, and what may run before that.
class EvaluationOrder {
public:
	EvaluationOrder(const FunctionInstructions& code, const Operations& operations, FunctionContexts& contexts)
		: code(code), operations(operations), contexts(contexts) {}

	// Returns the addresses of the instructions that use the value: as an operand, as an argument of a call, or to return it.
	// An instruction that is part of an operation uses it where the operation is written.
	std::vector<uint64_t> UseAddrs(const SsaValue* value) const;

	bool MayChangeFieldsBetween(uint64_t from, uint64_t to) const;
	bool MayChangeBefore(uint64_t addr, LoadFieldInstr* load) const;
	bool MayChangeBeforeRead(const SsaValue* value, LoadFieldInstr* load, std::optional<uint64_t> readAddr) const;

	// Returns whether every call and field store from the first instruction that an interpolation or its elements stand for up to the return at returnAddr
	// is also one they stand for, and that the call that builds the string and those of the elements are in the same block as the return.
	// The instructions that allocate and fill the interpolation's array can be in other blocks, as boxing an int that is an element starts a new block.
	bool RunsInOrder(const std::set<uint64_t>& interpolationAddrs, const std::set<uint64_t>& elementsConsumed, uint64_t returnAddr) const;

	// Reading the field can run its initializer or throw, so the order changes when its value is used after a later call or field store,
	// after a later field read, unless it is the first value of a list or object or the first argument of a call,
	// or in a later block than the one that starts where the read ends, as a branch may skip that later block.
	bool KeepsOrderWhereUsed(const LateFieldRead& read, SsaValue* value) const;

private:
	const FunctionInstructions& code;
	const Operations& operations;
	FunctionContexts& contexts;

	bool mayChangeFields(ILInstr* il) const;
	bool isEvaluatedFirst(const SsaValue* value, uint64_t addr) const;
};

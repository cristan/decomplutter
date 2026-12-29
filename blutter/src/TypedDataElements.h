#pragma once
#include "FilledArray.h"
#include "ListAccess.h"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

class TypedDataElements {
public:
	explicit TypedDataElements(const FunctionInstructions& code);
	std::optional<ListAccess> AccessBy(ILInstr* il) const;
	// Typed data holds an int itself, where other lists hold twice a small int.
	FilledArray::Element ElementStoredBy(const SsaValue* typedData, ILInstr* store, A64::Register valReg) const;

private:
	const FunctionInstructions& code;
	// The constant indexes that the code compares with the length, for all typed data with an index check.
	std::unordered_map<const SsaValue*, std::set<int64_t>> checkedIndexesOfTypedData;
	// The largest constant index that the code accesses, for each number of bytes that it accesses at once.
	std::unordered_map<const SsaValue*, std::map<uint32_t, int64_t>> largestIndexPerSize;
	// Whether the elements are doubles.
	// Has no typed data in which the code only stores zeros, as 0 and 0.0 are the same bits.
	std::unordered_map<const SsaValue*, bool> holdsDoubles;

	// To access several bytes of a list at once, code checks the index of the last one.
	bool isAccessedAsBytes(const SsaValue* typedData, uint32_t size) const;
};

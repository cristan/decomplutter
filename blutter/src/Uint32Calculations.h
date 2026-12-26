#pragma once
#include <cstdint>
#include <optional>
#include <unordered_map>

class BinaryOpInstr;
class FunctionInstructions;
struct SsaValue;

// Tells where Dart needs `& 0xffffffff` to give the ints that a function calculates in 32-bit registers.
class Uint32Calculations {
public:
	explicit Uint32Calculations(const FunctionInstructions& code) : code(code) {}

	// Returns whether the calculation leaves out higher bits that Dart's operator can set and that the function uses.
	bool NeedsMask(const BinaryOpInstr* calculation) const;
	bool FitsIn32Bits(const SsaValue* value) const;
	bool OnlyClearsHigherBits(const BinaryOpInstr* calculation) const;

private:
	const FunctionInstructions& code;
	mutable std::unordered_map<const SsaValue*, std::optional<uint64_t>> knownHighestInts;

	// These return the highest int that the value's Dart can give, or nothing when that isn't known or its Dart can give a negative int.
	std::optional<uint64_t> highestInt(const SsaValue* value) const;
	std::optional<uint64_t> calculateHighestInt(const SsaValue* value) const;
	std::optional<uint64_t> highestIntWithoutMask(const BinaryOpInstr* calculation) const;

	bool usesOnlyLowest32Bits(const SsaValue* value) const;
};

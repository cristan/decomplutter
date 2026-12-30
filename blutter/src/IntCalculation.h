#pragma once
#include <cstdint>
#include <optional>
#include <set>
#include <string>

class BinaryOpInstr;
class FunctionInstructions;
class ILInstr;
class SelectInstr;
struct SsaValue;

// The choice between two small ints, such as `isOpen ? 4 : 2`, by a select and the calculations that follow it.
struct SelectedSmi {
	const SelectInstr* select;
	int64_t whereTrue;
	int64_t whereFalse;
	std::set<uint64_t> instructionAddrs;
};

// Whether an immediate can represent a tagged small integer on the target.
bool CanBeTaggedSmi(int64_t immediate);

// Returns whether the instruction shifts an int left by 1, which either makes a small int an object or doubles it.
bool MayMakeSmi(const ILInstr* il);

std::optional<SelectedSmi> SelectedSmiFrom(const FunctionInstructions& code, const ILInstr* il);

// Returns the result when a Dart operator always gives the same int, or null.
// For a 32-bit instruction, the operator only gives the same lowest 32 bits.
// A shift left by 1 may put an int in an object.
SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il);

// Returns whether what sets the value shows that it is an int itself, rather than an object.
bool IsSetAsUnboxedInt(const FunctionInstructions& code, const SsaValue* value);

// Doesn't recognize constants.
bool IsSetAsObject(const FunctionInstructions& code, const SsaValue* value);

bool MayBeBool(const FunctionInstructions& code, const SsaValue* value);

bool NegatesBool(const FunctionInstructions& code, const BinaryOpInstr* binary);

// Returns whether the code uses or sets the value as an int itself, rather than as an object, which holds twice a small int.
bool HoldsUnboxedInt(const FunctionInstructions& code, SsaValue* value, bool ignoresBoolTests = false);

// Returns whether the code uses the value as an object, rather than as an unboxed int.
bool HoldsObject(const FunctionInstructions& code, SsaValue* value);

// Returns the map or set whose length the instruction calculates, or null.
// A map's data has two places for each entry.
SsaValue* MapOrSetWithLengthFrom(const FunctionInstructions& code, const ILInstr* il);

std::string VariableNameForIntCalculation(const FunctionInstructions& code, const ILInstr* il);

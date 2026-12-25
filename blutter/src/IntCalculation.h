#pragma once
#include <string>

class FunctionInstructions;
class ILInstr;
struct SsaValue;

// Returns the result when a Dart operator always gives the same int, or null.
// A shift left by 1 may put an int in an object.
SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il);

// Returns whether the code uses or sets the value as an int itself, rather than as an object, which holds twice a small int.
bool HoldsUnboxedInt(const FunctionInstructions& code, SsaValue* value);

// Returns whether the code uses the value as an object, rather than as an unboxed int.
bool HoldsObject(const FunctionInstructions& code, const SsaValue* value);

std::string VariableNameForIntCalculation(const ILInstr* il);

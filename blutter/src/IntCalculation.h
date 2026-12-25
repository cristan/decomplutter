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

std::string VariableNameForIntCalculation(const ILInstr* il);

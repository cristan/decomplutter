#pragma once
#include <string>

class FunctionInstructions;
class ILInstr;
struct SsaValue;

// Returns the result when a Dart operator always gives the same int, or null.
// A shift left by 1 may put an int in an object.
SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il);

std::string VariableNameForIntCalculation(const ILInstr* il);

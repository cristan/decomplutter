#pragma once
#include "DartFunction.h"
#include <set>

class DartApp;
class FunctionInstructions;
class GdtCallInstr;

// Returns the methods that the call can reach, or none when the method called likely lost its name.
std::set<DispatchedMember> DispatchedMembersOf(const GdtCallInstr* call, const FunctionInstructions& code, const DartApp& app);

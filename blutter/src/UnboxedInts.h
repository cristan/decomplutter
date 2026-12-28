#pragma once
#include "CodeAnalyzer.h"
#include "DartDispatchTable.h"
#include <functional>
#include <set>

class DartApp;
class DartFunction;
class FunctionInstructions;
class GdtCallInstr;
struct DecompilationContext;
struct SsaValue;

IntEvidence EvidenceOfArgument(ILInstr* call, int reg, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context);
IntEvidence EvidenceOfInt(const FunctionInstructions& code, SsaValue* value, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context);
void findWhetherArgumentsAreUnboxedInts(const DartApp& app, DecompilationContext& context);
void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context);
void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);

#pragma once
#include "CodeAnalyzer.h"
#include "DartDispatchTable.h"
#include <functional>
#include <set>

class DartApp;
class DartFunction;
class GdtCallInstr;
struct DecompilationContext;

IntEvidence EvidenceOfArgument(ILInstr* call, int reg, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context);
void findWhetherArgumentsAreUnboxedInts(const DartApp& app, DecompilationContext& context);
void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context);
void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);

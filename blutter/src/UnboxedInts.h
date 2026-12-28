#pragma once
#include "CodeAnalyzer.h"

class DartApp;
class DartFunction;
struct DecompilationContext;

IntEvidence EvidenceOfArgument(ILInstr* call, int reg, const DecompilationContext& context);
void findWhetherArgumentsAreUnboxedInts(const DartApp& app, DecompilationContext& context);
void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context);
void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);

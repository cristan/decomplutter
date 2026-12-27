#pragma once

class DartApp;
class DartFunction;
struct DecompilationContext;

void findWhetherEvenNumbersAreSmis(const DartApp& app, const DecompilationContext& context);
void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context);
void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context);

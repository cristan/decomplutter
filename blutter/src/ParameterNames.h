#pragma once

class DartApp;
class DartFunction;
struct DecompilationContext;

void numberAndNameParameters(const DartApp& app, const DecompilationContext& context);
void addParametersFromCallers(DartFunction& dartFn, const DecompilationContext& context);
void nameParametersFromLast(DartFunction& dartFn, const DecompilationContext& context);

#pragma once

class DartApp;
struct DecompilationContext;

void findStaticFieldsWithDoubles(const DartApp& app, const DecompilationContext& context);
void findWhereDoublesArePassed(const DartApp& app, const DecompilationContext& context);

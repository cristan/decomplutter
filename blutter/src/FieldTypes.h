#pragma once

class DartApp;
struct DecompilationContext;

void findWhatFieldsHold(const DartApp& app, const DecompilationContext& context);

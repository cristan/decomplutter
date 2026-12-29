#pragma once
#include "DeferredImport.h"
#include <cstdint>
#include <optional>
#include <vector>

class CallInstr;
class FunctionInstructions;

// The call that Dart adds before code such as `l_ar.TranslationsAr()`, which throws when the library isn't loaded.
struct DeferredLibraryCheck {
	CallInstr* call;
	DeferredImport import;
	// The address of the call or allocation that it is for, or nothing when that isn't known.
	std::optional<uint64_t> useAddr;
};

// Returns null when the call doesn't pass a deferred import as its first argument on the stack.
const DeferredImport* DeferredImportPassedTo(const FunctionInstructions& code, const CallInstr* call);

std::vector<DeferredLibraryCheck> FindDeferredLibraryChecks(const FunctionInstructions& code);

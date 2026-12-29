#include "pch.h"
#include "DeferredLibraryCheck.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

bool usesLibrary(const FunctionInstructions& code, CallInstr* call, const DartLibrary& library) {
	auto* callee = call->GetFunction();
	if (allocatesObject(call))
		return &code.App().GetClass(callee->ReturnType())->Library() == &library;
	return callee != nullptr && !callee->IsStub() && std::ranges::any_of(callee->AsFunction()->CallableFunctionsWithItsCode(), [&](const DartFunction* fn) {
		return fn->IsStatic() && &fn->Class().Library() == &library;
	});
}

}  // namespace

const DeferredImport* DeferredImportPassedTo(const FunctionInstructions& code, const CallInstr* call) {
	const auto* argument = code.StackArgumentConstant(call, 0);
	return argument != nullptr && argument->RawTypeId() == dart::kLibraryPrefixCid ? &static_cast<const VarDeferredImport*>(argument)->import : nullptr;
}

std::vector<DeferredLibraryCheck> FindDeferredLibraryChecks(const FunctionInstructions& code) {
	std::vector<DeferredLibraryCheck> checks;
	for (ILInstr* il : code.InExecutionOrder()) {
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* call = static_cast<CallInstr*>(il);
		if (const auto* import = DeferredImportPassedTo(code, call); import != nullptr && IsCallTo(call, "[dart:core] ::_checkLoaded")) {
			checks.push_back({ call, *import });
			continue;
		}
		// Dart checks before it evaluates the arguments, which can need checks of their own.
		const auto check = std::ranges::find_if(checks | std::views::reverse, [&](const DeferredLibraryCheck& earlier) {
			return !earlier.useAddr && code.AlwaysRunTogether(code.BlockOf(earlier.call->Start()), code.BlockOf(call->Start())) && usesLibrary(code, call, *earlier.import.library);
		});
		if (check != checks.rend())
			check->useAddr = call->Start();
	}
	return checks;
}

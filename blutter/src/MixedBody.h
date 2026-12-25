#pragma once
#include "AsmWriter.h"
#include "DartText.h"
#include "Operation.h"
#include <functional>
#include <optional>
#include <vector>

class FunctionInstructions;
class FunctionStatements;
struct FnParams;

// Returns nothing when Dart with `asm("...")` for what it can't write wouldn't show everything the function does.
std::optional<std::vector<DartText>> MixedBody(const FunctionInstructions& code, FnParams& params, bool isRecovered, bool isGenerativeConstructor, const Operations& operations,
	const std::function<std::string(ILInstr*)>& textOf, const std::function<FunctionStatements(const Operations&, const ShownAssembly&)>& statementsShowing, std::set<int>& argNumbers, std::set<const DartClass*>& aliasedClasses);

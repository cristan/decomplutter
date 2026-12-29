#pragma once
#include "DispatchedMembers.h"
#include "FunctionContexts.h"
#include "SourceClasses.h"
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

class DartApp;
class DartClass;
class FunctionInstructions;
struct DecompilationContext;

// Returns, by offset in the dispatch table, the member that the calls run when only one in the Dart SDK fits both those calls and the code there.
std::map<int64_t, SdkMember> recoveredSdkMembers(DartApp& app, const std::vector<DartClass*>& classes, const std::map<std::pair<std::string, std::string>, SourceClass>& sourceClasses,
	const DecompilationContext& context, const std::function<FunctionContexts(const FunctionInstructions&)>& contextsOf);

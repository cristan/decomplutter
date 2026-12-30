#pragma once
#include "DartCode.h"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartApp;
class DartClass;
class DartFunction;
class DartTypeDb;
class FunctionContexts;
class FunctionInstructions;
struct MachineInstr;

struct ReturnedTypes {
	std::map<std::string, std::set<const DartClass*>> classesOfType;
	bool includesNull = false;
	// The functions whose result it returns and whose type the app lost.
	std::set<const DartFunction*> callees;
};
using ReturnTypeOfFunction = std::unordered_map<const DartFunction*, DartCode>;

// Returns nothing when a returned value has an unknown type and isn't the result of a callee.
std::optional<ReturnedTypes> returnedTypes(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs, DartTypeDb& typeDb);
// Leaves out types that the callers can't name, and `Object?`, which allows fewer uses than `dynamic`.
ReturnTypeOfFunction returnTypesOfCallees(const std::unordered_map<const DartFunction*, ReturnedTypes>& returnedByFunction, const DartApp& app, bool isObfuscated);
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<MachineInstr>& machineInstrs, const ReturnTypeOfFunction& returnTypesOfCallees, DartTypeDb& typeDb);
// A method can override one that returns void or dynamic with any type, such as `Future<void>`.
bool canOverrideWithAnyReturnType(const DartCode& inheritedType);

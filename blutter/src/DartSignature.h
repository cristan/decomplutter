#pragma once
#include "DartCode.h"
#include "InheritedSignature.h"
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class FunctionCfg;
class ILInstr;
struct FnParams;
struct MachineInstr;
struct ReturnValueRender;
struct SsaReachingDefs;
struct VarInstance;

struct ArgumentCounts {
	// The arguments on the stack, the implicit one included, when each call passes the same number and at least one.
	std::optional<int> onStack;
	int typeArguments = 0;
};

// What a function whose type the app lost shows of its explicit parameters.
struct ParametersInRegisters {
	int count;
	bool mayHaveMore;
};

std::optional<DartCode> inferredReturnType(const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	const std::vector<MachineInstr>& machineInstrs, const FunctionCfg& cfg, const SsaReachingDefs& reaching, FnParams& params, DartTypeDb& typeDb);
bool isNamedAfterItsClass(const DartFunction& dartFn);
std::vector<DartCode> defaultValueSuffixesOf(const FnParams& params, const std::function<bool(const DartClass&)>& isNameable,
	const std::function<ReturnValueRender(const VarInstance&)>& constantObject);
bool isAnonymous(const DartFunction& closure);
std::string closureName(const DartFunction& closure, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure);
ParametersInRegisters explicitParameters(DartFunction& dartFn);
std::vector<std::string> explicitParameterNames(const dart::FunctionType& sig, DartFunction& dartFn);
std::optional<DartCode> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const std::set<int>& namedArgNumbers,
	const std::optional<DartCode>& inferredType, const ArgumentCounts& argumentCountsFromCallers, int numParamsOfSelector,
	const std::vector<DartCode>& defaultValueSuffixes, const std::string& localName, const std::optional<InheritedSignature>& inherited, DartTypeDb& typeDb);

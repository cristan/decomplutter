#pragma once
#include "DartCode.h"
#include <memory>
#include <optional>
#include <string>
#include <vector>

class FunctionCfg;
class ILInstr;
struct DecompiledBody;
struct FnParams;
struct MachineInstr;
struct SsaReachingDefs;

// What a function whose type the app lost shows of its explicit parameters.
struct ParametersInRegisters {
	int count;
	bool mayHaveMore;
};

std::optional<DartCode> inferredReturnType(const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	const std::vector<MachineInstr>& machineInstrs, const FunctionCfg& cfg, const SsaReachingDefs& reaching, FnParams& params, DartTypeDb& typeDb);
bool isNamedAfterItsClass(const DartFunction& dartFn);
bool isAnonymous(const DartFunction& closure);
std::string closureName(const DartFunction& closure);
ParametersInRegisters explicitParameters(DartFunction& dartFn);
std::optional<DartCode> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const std::optional<DecompiledBody>& decompiledBody,
	const std::optional<DartCode>& inferredType, std::optional<int> numStackParamsFromCallers, int numParamsOfSelector, DartTypeDb& typeDb, bool isObfuscated);

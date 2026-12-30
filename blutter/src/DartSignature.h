#pragma once
#include "DartCode.h"
#include "DartExpression.h"
#include "InheritedSignature.h"
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class FunctionContexts;
class FunctionInstructions;
struct FnParams;
struct MachineInstr;
struct VarTypeArgument;

struct ArgumentCounts {
	// The arguments on the stack, the implicit one included, when each call passes the same number and at least one.
	std::optional<int> onStack;
	int typeArguments = 0;
	// Those of the direct calls, with null for a call without one.
	std::vector<dart::ArrayPtr> argumentsDescriptors;
};

struct SignatureClues {
	// Empty when the function isn't a closure, or when the function around it can't use its name.
	std::string closureName;
	std::optional<DartCode> inferredType;
	// Includes the implicit parameters.
	std::optional<int> parameterCountFromCallers;
	int typeArgumentCountFromCallers = 0;
	// Null when the function's code has none.
	const VarTypeArgument* defaultTypeArguments = nullptr;
	std::set<int> namedArgNumbers;
	std::vector<DartCode> defaultValueSuffixes;
	// The parameters that set a field, such as `this.member`, by N of argN.
	std::map<int, std::string> fieldParameters;
	bool isOfSuperclass = false;
	// For a closure, also omits the name, as in a function expression.
	bool omitsReturnType = false;
};

// What a function whose type the app lost shows of its explicit parameters.
struct ParametersInRegisters {
	int count = 0;
	bool mayHaveMore = true;
};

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
bool isNamedAfterItsClass(const DartFunction& dartFn);
std::string nameWithClass(const DartFunction& fn);
std::vector<DartCode> defaultValueSuffixesOf(const FnParams& params, const std::function<bool(const DartClass&)>& isNameable,
	const ConstantWriter& writeConstant);
bool isAnonymous(const DartFunction& closure);
std::string closureName(const DartFunction& closure, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure);
ParametersInRegisters explicitParameters(DartFunction& dartFn);
std::vector<std::string> typeParameterNames(const DartFunction& dartFn, const ArgumentCounts& argumentCountsFromCallers, bool isObfuscated);
std::vector<std::string> explicitParameterNames(const dart::FunctionType& sig, DartFunction& dartFn);
std::optional<FunctionDeclaration> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const SignatureClues& clues, const ParametersInRegisters& parametersOfSelector,
	const std::string& localName, const std::optional<InheritedSignature>& inherited, DartTypeDb& typeDb);

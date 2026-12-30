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
class ILInstr;
struct MachineInstr;
struct SsaValue;

// What a function returns or, with a number, what its callers pass as argN.
struct ResultOrParameter {
	const DartFunction* dartFn;
	std::optional<int> argNumber;

	auto operator<=>(const ResultOrParameter&) const = default;
};
using TypeOfResultOrParameter = std::map<ResultOrParameter, DartCode>;

// The types of all values that a function returns, or that its callers pass as one parameter.
struct PossibleTypes {
	struct ValueWithLostType {
		ResultOrParameter source;
		bool isAwaited;
		bool isNotNull;

		auto operator<=>(const ValueWithLostType&) const = default;
	};
	std::map<std::string, std::set<const DartClass*>> classesOfType;
	std::set<ValueWithLostType> withLostType;
	bool includesNull = false;
	bool includesUnknown = false;

	void AddValue(const FunctionInstructions& code, SsaValue* value, const ILInstr* reader, DartTypeDb& typeDb);
	std::optional<DartCode> SharedType(const TypeOfResultOrParameter& inferredTypes) const;

private:
	void addType(const std::optional<DartCode>& type);
};

// Infers the types of results and parameters of functions without a signature, from what they return, what their callers pass and what they override.
class LostTypes {
public:
	explicit LostTypes(const DartApp& app) : app(app) {}

	void AddFunction(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs);
	// Leaves out types that other functions can't name, and `Object?`, which allows fewer uses than `dynamic`.
	TypeOfResultOrParameter Infer(bool isObfuscated) const;

private:
	const DartApp& app;
	std::map<ResultOrParameter, PossibleTypes> possibleTypes;
	std::unordered_map<const DartFunction*, int> callCount;

	void addArguments(const FunctionInstructions& code, const ILInstr* call, DartFunction& callee);
	bool hasUnknownCallers(const DartFunction& dartFn) const;
};

std::map<int, DartCode> typeByArgNumber(const DartFunction& dartFn, const TypeOfResultOrParameter& inferredTypes);
std::optional<DartCode> inferredReturnType(const FunctionInstructions& code, FunctionContexts& contexts, const std::vector<MachineInstr>& machineInstrs, const TypeOfResultOrParameter& inferredTypes, DartTypeDb& typeDb);
// A method can override one that returns void or dynamic with any type, such as `Future<void>`.
bool canOverrideWithAnyReturnType(const DartCode& inheritedType);

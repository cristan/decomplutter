#pragma once
#include "CallArguments.h"
#include "CallWriter.h"
#include "DartExpression.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionValues.h"
#include "NullChecks.h"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class FunctionStatements {
public:
	FunctionStatements(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, const DartClass* thisClass,
		const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable, const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector,
		const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
		const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject,
		const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure, FunctionContexts& contexts, const Operations& operations);

private:
	const FunctionInstructions& code;
	FnParams& params;
	bool isRecovered;
	const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure;
	FunctionContexts& contexts;
	const Operations& operations;
	const EvaluationOrder order;
	NullChecks nullChecks;

public:
	const DartNames names;
	FunctionValues values;
	std::map<uint64_t, DartCall> callAt;
	std::map<uint64_t, DartText> storeAt;
	std::set<uint64_t> changedFieldReads;
	Consumed consumed;

private:
	CallArguments arguments;
	CallWriter calls;

	void writeCalls();
	void writeStores();
	void addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
	void addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName);
};

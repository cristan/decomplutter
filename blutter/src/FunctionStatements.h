#pragma once
#include "CallArguments.h"
#include "CallWriter.h"
#include "DartExpression.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionValues.h"
#include "NullChecks.h"
#include "Operation.h"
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
	// libraryOfPrivateNames is the function's library, or null when the function is written in the file of another library,
	// where the private names of its own library don't work.
	// nameOfClosure has the names by which the function can refer to the closures written inside it.
	FunctionStatements(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, const DartClass* thisClass,
		const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable,
		const std::function<const std::set<DispatchedMember>&(int64_t offset)>& dispatchedMembersAt, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall, const std::function<std::vector<const DartClass*>(int64_t firstId, int64_t lastId)>& typesOfClassIds,
		const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
		const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject,
		const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure, FunctionContexts& contexts, const Operations& operations, bool describesUnwritableValues);

	const DartNames& Names() const { return names; }
	FunctionValues& Values() { return values; }
	Consumed& ConsumedByStatements() { return consumed; }
	const std::map<uint64_t, DartCall>& CallAt() const { return callAt; }
	const std::map<uint64_t, DartText>& StoreAt() const { return storeAt; }

	// Declares a variable for every call result that consumed has.
	void DeclareResults();
	// Returns the text to show at an instruction's address: its statement, or the value it computes from other instructions.
	std::unordered_map<uint64_t, std::string> AssemblyComments();

private:
	const FunctionInstructions& code;
	FnParams& params;
	bool isRecovered;
	const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure;
	FunctionContexts& contexts;
	const Operations& operations;
	bool describesUnwritableValues;
	const EvaluationOrder order;
	NullChecks nullChecks;
	const DartNames names;
	FunctionValues values;
	CallArguments arguments;
	CallWriter calls;
	Consumed consumed;
	std::map<uint64_t, DartCall> callAt;
	std::map<uint64_t, DartText> storeAt;
	std::set<uint64_t> changedFieldReads;

	void writeCalls();
	void writeStores();
	void addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
	void addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
};

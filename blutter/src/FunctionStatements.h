#pragma once
#include "AsmWriter.h"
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

// A store to a field of `this` that its class declares, other than a late one.
struct OwnFieldStore {
	int32_t offset;
	FieldAssignment assignment;
	// N of argN when that is the value.
	std::optional<int> argNumber;
};

class FunctionStatements {
public:
	// libraryOfPrivateNames is the function's library, or null when the function is written in the file of another library,
	// where the private names of its own library don't work.
	// nameOfClosure has the names by which the function can refer to the closures written inside it.
	FunctionStatements(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, std::optional<bool> returnsUnboxedInt, bool isGenerativeConstructor, const DartClass* thisClass,
		const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable,
		const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall, const std::function<ClassesInIdRanges(const ClassIdRange&)>& classesWithIds, const std::function<const DispatchTargets&(int64_t offset)>& dispatchTargetsAt,
		const std::function<const DartField*(uint32_t offset)>& staticFieldAt,
		const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const ConstantWriter& writeConstant,
		const std::map<CreatedClosure, std::string>& nameOfClosure, FunctionContexts& contexts, const Operations& operations, const ShownAssembly& shownAssembly, bool describesUnwritableValues);

	const DartNames& Names() const { return names; }
	FunctionValues& Values() { return values; }
	const FunctionValues& Values() const { return values; }
	Consumed& ConsumedByStatements() { return consumed; }
	const std::map<uint64_t, DartCall>& CallAt() const { return callAt; }
	const std::map<uint64_t, DartText>& StoreAt() const { return storeAt; }
	const std::map<uint64_t, DartText>& UnsetFieldCommentAt() const { return unsetFieldCommentAt; }
	// The addresses of the instructions that each statement stands for, besides the one at its own address.
	const std::map<uint64_t, std::set<uint64_t>>& InstructionsOfStatement() const { return instructionsOfStatement; }
	// The values that the statement at the address reads from variables.
	const std::map<uint64_t, std::set<SsaValue*>>& ValuesReadByStatement() const { return valuesReadByStatement; }
	const std::map<uint64_t, OwnFieldStore>& OwnFieldStoreAt() const { return ownFieldStoreAt; }
	bool ReadsThis(uint64_t statementAddr) const { return statementsReadingThis.contains(statementAddr); }
	// Returns whether the statement reads a parameter other than `this`, or a variable.
	bool ReadsLocals(uint64_t statementAddr) const;
	// Counts a parameter that closures capture as one more read.
	size_t TimesRead(int argNumber) const;
	// Such as a store of `this` in a closure's context, or one that leaves a declared late field unset.
	bool IsStoreWithoutStatement(uint64_t addr) const { return storesWithoutStatement.contains(addr); }
	bool IsContext(SsaValue* value);
	AsmWriter& Assembly() { return asmWriter; }

	// Declares a variable for every call result that consumed has.
	void DeclareResults();
	// Returns the text to show at an instruction's address: its statement, or the value it computes from other instructions.
	std::unordered_map<uint64_t, std::string> AssemblyComments();

private:
	const FunctionInstructions& code;
	FnParams& params;
	bool isRecovered;
	const std::map<CreatedClosure, std::string>& nameOfClosure;
	FunctionContexts& contexts;
	const Operations& operations;
	bool describesUnwritableValues;
	const EvaluationOrder order;
	NullChecks nullChecks;
	const DartNames names;
	FunctionValues values;
	CallArguments arguments;
	CallWriter calls;
	AsmWriter asmWriter;
	Consumed consumed;
	std::map<uint64_t, DartCall> callAt;
	std::map<uint64_t, DartText> storeAt;
	std::map<uint64_t, DartText> unsetFieldCommentAt;
	std::map<uint64_t, std::set<uint64_t>> instructionsOfStatement;
	std::map<uint64_t, std::set<SsaValue*>> valuesReadByStatement;
	std::map<uint64_t, OwnFieldStore> ownFieldStoreAt;
	std::set<uint64_t> statementsReadingThis;
	std::set<uint64_t> statementsReadingParameters;
	std::set<uint64_t> storesWithoutStatement;
	std::set<uint64_t> statementsOnlyForVariables;

	void writeCalls();
	void writeStores();
	std::optional<DartText> writeFieldStore(StoreFieldInstr* store, Consumed& storeConsumed);
	void consume(uint64_t statementAddr, Consumed& statementConsumed);
	void addAssembly(ILInstr* il);
	void addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
	void addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
};

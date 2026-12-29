#pragma once
#include "AsmWriter.h"
#include "CallArguments.h"
#include "CallWriter.h"
#include "DartExpression.h"
#include "DartNames.h"
#include "DeferredLibraryCheck.h"
#include "EvaluationOrder.h"
#include "FunctionValues.h"
#include "LateFinalAssignment.h"
#include "NullChecks.h"
#include "Operation.h"
#include "StoreWriter.h"
#include <cstdint>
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
	// nameOfClosure has the names by which the function can refer to the closures written inside it.
	FunctionStatements(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
		const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const ShownAssembly& shownAssembly, bool describesUnwritableValues, CapturedVariableDeclarations capturedVariableDeclarations);

	const DartNames& Names() const { return names; }
	FunctionContexts& Contexts() { return contexts; }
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
	bool NeedsNoStatement(uint64_t addr) const { return addrsNeedingNoStatement.contains(addr); }
	// If the instruction is part of the check of a `late final` field, returns the store that the check is for, otherwise null.
	ILInstr* LateFinalStoreCheckedBy(const ILInstr* il) const;
	AsmWriter& Assembly() { return asmWriter; }
	const CallWriter& Calls() const { return calls; }

	// Declares a variable for every call result that consumed has.
	void DeclareResults();
	// Returns the text to show at an instruction's address: its statement, or the value it computes from other instructions.
	std::unordered_map<uint64_t, std::string> AssemblyComments();

private:
	const FunctionInstructions& code;
	const std::map<CreatedClosure, std::string>& nameOfClosure;
	FunctionContexts& contexts;
	const DartNames& names;
	const Operations& operations;
	bool describesUnwritableValues;
	const std::vector<LateFinalAssignment> lateFinalAssignments;
	const std::vector<DeferredLibraryCheck> deferredLibraryChecks;
	const EvaluationOrder order;
	NullChecks nullChecks;
	FunctionValues values;
	StoreWriter stores;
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
	std::set<uint64_t> addrsNeedingNoStatement;
	std::set<uint64_t> statementsOnlyForVariables;

	void writeCalls();
	void writeDeferredLibraryChecks();
	void writeStores();
	void consumeTrapsAfterCalls();
	// Returns the address of the statement that creates an object, such as `HomePageController()`, when it already makes this call to the constructor of a superclass.
	std::optional<uint64_t> objectCreationMaking(CallInstr* call);
	void writeDirectCall(CallInstr* call);
	std::optional<DartText> writeFieldStore(StoreFieldInstr* store, Consumed& storeConsumed);
	void consume(uint64_t statementAddr, Consumed& statementConsumed);
	void addAssembly(ILInstr* il);
	void addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
	void addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName, int precedence = kPrimaryPrecedence);
};

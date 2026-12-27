#pragma once
#include "DartLiterals.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "SourceClasses.h"
#include "Operation.h"
#include "Ssa.h"
#include "il.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class DartNames;
class FunctionCfg;
class FunctionContexts;
struct ClassIdTest;
struct DecompilationContext;
struct DispatchedMember;
struct LateFieldRead;
struct Loop;
class NullChecks;
struct ShownAssembly;

// Such as `this.member` and the value that a store sets it to.
struct FieldAssignment {
	DartText field;
	DartText value;
};

struct CheckedReadStatement {
	DartText text;
	SsaValue* value;
	std::optional<std::string> suggestedName;
};

// A variable for a value that depends on the path by which the code reached its block.
struct JoinVariable {
	struct Assignment {
		Expression value;
		Consumed consumed;
	};
	std::string name;
	// The type it is declared with, such as `MarkdownStyleSheet` or `dynamic`.
	std::string type;
	// The value has no text after a block that keeps the variable as it is.
	std::map<int, Assignment> assignmentAfterBlock;
};

// The value and the constants of a `switch`, as Dart.
struct SwitchedValue {
	Expression value;
	// The constant for each entry of the table that it jumps through, such as `AppLocale.ar`.
	std::vector<std::string> constants;
	bool coversWholeEnum;
};

// A value that a statement written as Dart computes, such as the result of a call, which can be read from a variable.
struct NamedResult {
	std::string suggestedName;
	uint64_t statementAddr;
	// The type of the object, when the statement creates it.
	std::optional<std::string> createdType;
	// The variable's name, once something reads it.
	std::optional<std::string> variable;
};

enum class CapturedVariableDeclarations { InBody, AboveClosures };

// Writes values a function computes as Dart expressions,
// collecting the addresses of the instructions that an expression stands for in its place.
class FunctionValues {
public:
	FunctionValues(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
		const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const EvaluationOrder& order, NullChecks& nullChecks, const ShownAssembly& shown, bool describesUnwritableValues, CapturedVariableDeclarations capturedVariableDeclarations);

	ValueWriter ObjectValueWriter() {
		return [this](uint64_t addr, A64::Register reg, Consumed& consumed) { return ObjectAt(addr, reg, consumed); };
	}

	std::optional<Expression> ObjectValue(SsaValue* value, Consumed& consumed);
	// Returns what the instruction computes or loads, such as `arg0.field_8 & 3`.
	std::optional<Expression> ComputedValue(ILInstr* il, Consumed& consumed);
	// Returns the Dart of the object the register holds where the instruction at the address reads it.
	std::optional<Expression> ObjectAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	// Runs `write` with the call in place of its result's variable, and returns how many times it was used.
	int WriteWithCallInPlace(SsaValue* result, const Expression& call, const std::function<void()>& write);
	// Returns the Dart of the unboxed int the register holds at the address.
	std::optional<DartText> UnboxedIntAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Condition> ConditionReadBy(const ILInstr* il, arm64_cc cc, Consumed& consumed);
	std::optional<SwitchedValue> ValueSwitchedOnBy(const JumpThroughTableInstr* jump, Consumed& consumed);
	std::optional<Condition> BoolAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> Uint32At(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Condition> BitTest(uint64_t addr, A64::Register reg, int64_t mask, Consumed& consumed);
	const VarValue* LoadedConstant(const SsaValue* value) const;
	// Returns null when the value isn't a constant int, or when it isn't known whether that is a Smi.
	std::optional<int64_t> ReturnedInt(const SsaValue* value) const;
	// Returns the int that a path sets a joined value to, or null when that isn't known.
	std::optional<int64_t> AssignedInt(SsaValue* joinedValue, const SsaValue* assigned) const;
	bool IsOwnTypeArguments(const SsaValue* value, Consumed& consumed) const;
	// Returns the first `count` type arguments of the function, or of the one around a closure, such as `<T>`. Returns nothing for other values.
	std::optional<std::string> OwnTypeArguments(const SsaValue* value, int count, Consumed& consumed) const;
	// Returns all type arguments of the function, such as `<T, R>`, or `typeArguments` without known names. Returns nothing for other values.
	std::optional<std::string> OwnTypeArguments(const SsaValue* value, Consumed& consumed) const;
	// Returns what the path through the block sets the variable of a joined value to, or nothing when that can't be written there.
	std::optional<JoinVariable::Assignment> AssignmentAtEndOf(int block, SsaValue* joinedValue, SsaValue* assigned);
	std::optional<Expression> ConstantObject(const VarValue* constant, Consumed& consumed) const;
	bool HoldsThis(uint64_t addr, A64::Register reg);
	bool IsThis(SsaValue* value);
	bool IsContext(SsaValue* value);
	const DartClass* ThisClass() const;
	// Uses the types that the app kept and those in the source of Flutter and the Dart SDK.
	const DartClass* DeclaredClassOf(SsaValue* value);
	// Leaves out the members that the receiver's class rules out.
	std::set<DispatchedMember> MembersCalledBy(const GdtCallInstr* call);
	// Names the method's class when the receiver may override it, such as ` /* Iterable.join */`.
	std::string OverriddenMethodComment(SsaValue* receiver, const DartFunction& method);

	std::optional<FieldAssignment> FieldStore(StoreFieldInstr* store, Consumed& consumed);
	bool HasSignature() const { return !signature.IsNull(); }
	// Returns whether the store sets a field that the class declares, other than a late one, of `this`.
	bool SetsOwnField(StoreFieldInstr* store);
	std::optional<DartText> ArrayStore(StoreArrayElementInstr* store, Consumed& consumed);
	std::optional<DartText> CreatedListStore(StoreArrayElementInstr* store, Consumed& consumed);
	// Returns a comment for a store that leaves a late field unset, empty when the field's declaration already says that it is late.
	std::optional<DartText> UnsetLateFieldComment(StoreFieldInstr* store, Consumed& consumed);
	std::optional<DartText> CapturedVariableStore(StoreFieldInstr* store, Consumed& consumed);
	// Returns the Dart of a store to a static field or top-level variable, such as `AppConfig.config = newMap`, when both the field and the value can be written.
	// Final fields are left out, because the code that initializes one also checks that it isn't set yet.
	std::optional<DartText> StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed);
	std::optional<DartText> VariablesStartingAsNull(ILInstr* il) const;
	std::optional<CheckedReadStatement> NullCheckStatement(ILInstr* compare, Consumed& consumed);
	std::optional<CheckedReadStatement> LateFieldReadStatement(ILInstr* load, Consumed& consumed);
	// Returns the read of a field whose type the code checks, or that something may change before the code uses the value, if that read can be written.
	std::optional<CheckedReadStatement> ChangedFieldReadStatement(ILInstr* load, Consumed& consumed);

	// Lets the expressions written after this read the value from a variable, which the statement at the address sets.
	void AddNamedResult(SsaValue* value, uint64_t statementAddr, const std::string& name, std::optional<std::string> createdType = std::nullopt);
	void AddNamedClosure(SsaValue* closure, uint64_t statementAddr, const std::string& name);
	bool NeedsVariable(SsaValue* closure, const DartFunction& fn) const;
	// Returns the name of the variable that holds a value that a statement written as Dart computes.
	std::optional<std::string> ResultVariable(SsaValue* value);
	std::optional<std::string> NameOf(SsaValue* value);
	size_t TimesRead(SsaValue* value) const { return order.TimesRead(code.WithoutIntConversion(value)); }
	bool IsReadOnce(SsaValue* value) const { return TimesRead(value) == 1; }
	// Returns whether the Dart of the value has `unboxed(…)` or `boxed(…)` in it.
	bool WritesIntConversion(SsaValue* value) const;
	uint64_t StatementAddr(SsaValue* value) const { return namedResults.at(code.WithoutIntConversion(value)).statementAddr; }
	const std::string& SuggestedName(SsaValue* value) const { return namedResults.at(value).suggestedName; }
	// Returns the name of the catch block's exception or stack trace, or nothing when no expression reads it.
	std::optional<std::string> NameOfCaughtObject(int catchBlock, int reg) const;
	const JoinVariable& VariableOfJoinedValue(SsaValue* value) const { return joinVariables.at(value); }
	// Works out what each path sets the variable of a value that changes in a loop to, and returns whether that can be written.
	bool AssignLoopVariable(SsaValue* value);
	// Returns whether the Dart of the value reads a variable that is declared inside the loop.
	bool ReadsVariableOf(const Loop& loop, SsaValue* value) const;

	// Returns the awaited value when it is the result of a call that `await` can be written in front of, as in `await this.stopServer()`, or null:
	// nothing else uses the result, and no other call or field store runs in between.
	SsaValue* CallResultOnlyAwaited(const ILInstr* await) const;

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	const dart::FunctionType& signature;
	std::set<SsaValue*> returnedValues;
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const DartNames& names;
	const std::map<CreatedClosure, std::string>& nameOfClosure;
	const Operations& operations;
	const EvaluationOrder& order;
	NullChecks& nullChecks;
	const ShownAssembly& shown;
	bool describesUnwritableValues;
	CapturedVariableDeclarations capturedVariableDeclarations;
	std::set<std::string> takenNames;
	std::map<SsaValue*, NamedResult> namedResults;
	std::map<SsaValue*, JoinVariable> joinVariables;
	std::map<std::pair<int, int>, std::string> nameOfCaughtObject; // keyed by the catch block and the register
	struct CallInPlace {
		SsaValue* result;
		Expression call;
		int count = 0;
	};
	std::optional<CallInPlace> callInPlace;

	std::optional<Expression> writableValue(SsaValue* value, Consumed& consumed);
	Expression describedValue(SsaValue* value, Consumed& consumed);
	std::optional<SwitchedValue> enumSwitchedOnBy(const JumpThroughTableInstr* jump, const SwitchedInt& number, Consumed& consumed);
	std::optional<Condition> typeTest(const ClassIdTest& test, Consumed& consumed);
	std::optional<Condition> hasClassId(const Expression& object, const SsaValue* value, int64_t firstId, int64_t lastId, Consumed& consumed) const;
	bool mayBeUnboxedInt(const CompareInstr* compare, const CompareInstr::Operand& operand) const;
	std::optional<Condition> conditionOfSameObject(CompareInstr* compare, Consumed& consumed);
	std::optional<Expression> selectedValue(SelectInstr* select, Consumed& consumed);
	std::optional<Expression> selectedSmi(SsaValue* value, Consumed& consumed);
	std::optional<Expression> negatedBool(BinaryOpInstr* binary, Consumed& consumed);
	bool isKnownInt(SsaValue* value) const;
	bool isIntOnSomePath(SsaValue* value) const;
	bool isKnownBool(SsaValue* value, std::set<SsaValue*> joinedInto = {}) const;
	std::string staticTypeOfInt(SsaValue* value, std::set<SsaValue*> joinedInts) const;
	std::optional<Expression> calculationOperand(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> arrayElement(uint64_t addr, A64::Register array, VarStorage index, const ArrayOp& arrayOp, Consumed& consumed);
	std::optional<Expression> valueBeforeNullCheck(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed);
	std::optional<Expression> constantOrParameter(SsaValue* value, Consumed& consumed) const;
	std::optional<Expression> expressionOf(const ReturnValueRender& render, Consumed& consumed) const;
	std::optional<Expression> tearOffOrObject(const VarValue* constant, Consumed& consumed) const;
	std::optional<DartText> storedValue(const StoreFieldInstr& store, Consumed& consumed);
	std::optional<DartText> storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed);
	bool isInPromotableVariable(SsaValue* value);
	std::optional<Expression> recordLiteral(const SsaValue& record, Consumed& consumed);
	std::optional<Expression> joinedValue(SsaValue* value, Consumed& consumed);
	bool assignOnEachPath(SsaValue* value, JoinVariable& variable);
	std::string suggestedNameOfJoinedValue(SsaValue* value) const;
	std::optional<std::string> createdOrLiteralType(SsaValue* value) const;
	bool canBeReadAtEndOf(int block, const std::set<uint64_t>& instructions) const;
	std::optional<Expression> tearOff(ILInstr* allocation, const DartFunction& method, Consumed& consumed);
	std::optional<Expression> createdClosure(const SsaValue* value, Consumed& consumed);
	std::optional<std::string> capturedVariableRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) const;
	std::optional<Expression> fieldRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed);
	std::optional<Expression> staticFieldRead(SsaValue* value, LoadStaticFieldInstr* load, std::optional<uint64_t> readAddr, Consumed& consumed) const;
	bool isComparedWithSentinel(const SsaValue* value) const;
	bool mayBeTypedData(SsaValue* object);
	std::optional<int64_t> indexInCreatedList(const SsaValue* object, int32_t offset, uint32_t size) const;
	std::optional<DartText> fieldAccessText(SsaValue* object, int32_t offset, uint32_t size, bool isSetter, Consumed& consumed);
	std::optional<std::string> variableNameForFieldValue(const SsaValue* value);
	std::string nullCheckOf(const SsaValue* value);
	const DartClass* classWithFieldReadBy(const LoadFieldInstr& load);
	const DartClass* classWithFieldsOf(SsaValue* object);
	const DartClass* declaredClassOfReceiver(const GdtCallInstr* call);
	std::set<DispatchedMember> membersCalledOn(const DartClass* receiverClass, const GdtCallInstr* call) const;
	const DartClass* declaredClassOfResult(const GdtCallInstr* call);
	bool isKnownClosure(SsaValue* value) const;
	bool isRecordParameter(SsaValue* value) const;
	std::optional<DartText> lateFieldText(const LateFieldRead& read, Consumed& consumed);
	std::optional<Expression> lateField(SsaValue* value, Consumed& consumed);
	const dart::AbstractType& declaredParameterType(int argNumber) const;
	std::optional<std::string> paramText(SsaValue* value, Consumed& consumed);
	std::optional<Expression> doubleExpression(SsaValue* value, Consumed& consumed);
	bool isPartOfDoubleExpression(ILInstr* il) const;
	bool unboxesDouble(const LoadFieldInstr& load);
	bool isDoubleInSomeCall(SsaValue* object);
	std::optional<Expression> numberBeforeConversion(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> convertedToInt(const DoubleToIntInstr& convert, Consumed& consumed);
	std::optional<Expression> mathCall(const CallMathFunctionInstr& call, Consumed& consumed);
	std::optional<Condition> conditionOfDoubles(CompareDoubleInstr* compare, arm64_cc cc, Consumed& consumed);
};

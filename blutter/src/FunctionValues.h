#pragma once
#include "ConditionWriter.h"
#include "DartLiterals.h"
#include "DoubleWriter.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "JoinedValues.h"
#include "Operation.h"
#include "Ssa.h"
#include "ValueTypes.h"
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
enum class FieldAccess;
class FunctionContexts;
struct DecompilationContext;
struct LateFieldRead;
struct Loop;
class NullChecks;
struct ShownAssembly;

struct CheckedReadStatement {
	DartText text;
	SsaValue* value;
	std::optional<std::string> suggestedName;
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

// Writes values a function computes as Dart expressions,
// collecting the addresses of the instructions that an expression stands for in its place.
class FunctionValues {
public:
	FunctionValues(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
		const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const EvaluationOrder& order, NullChecks& nullChecks, const ShownAssembly& shown, bool describesUnwritableValues);

	ValueWriter ObjectValueWriter() {
		return [this](uint64_t addr, A64::Register reg, Consumed& consumed) { return ObjectAt(addr, reg, consumed); };
	}

	ValueTypes& Types() { return types; }
	const ValueTypes& Types() const { return types; }
	ConditionWriter& Conditions() { return conditions; }
	JoinedValues& Joined() { return joinedValues; }

	std::optional<Expression> ObjectValue(SsaValue* value, Consumed& consumed);
	// Returns what the instruction computes or loads, such as `arg0.field_8 & 3`.
	std::optional<Expression> ComputedValue(ILInstr* il, Consumed& consumed);
	// Returns the Dart of the object the register holds where the instruction at the address reads it.
	std::optional<Expression> ObjectAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	// Runs `write` with the call in place of its result's variable, and returns how many times it was used.
	int WriteWithCallInPlace(SsaValue* result, const Expression& call, const std::function<void()>& write);
	// Returns the Dart of the unboxed int the register holds at the address.
	std::optional<DartText> UnboxedIntAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> Uint32At(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> ArrayElement(uint64_t addr, A64::Register array, VarStorage index, const ArrayOp& arrayOp, Consumed& consumed);
	std::optional<DartText> FieldAccessText(SsaValue* object, int32_t offset, uint32_t size, uint64_t addr, FieldAccess access, Consumed& consumed);
	std::optional<Expression> ConstantObject(const VarValue* constant, Consumed& consumed) const;
	// Returns the getter that tests a field for null, such as `this.mounted` for `_element` of a State, unless the field's value is in a variable.
	std::optional<Expression> NotNullGetter(SsaValue* value, Consumed& consumed);
	// Returns the condition under which the compared values are equal, when an operation's Dart replaces the comparison, such as `!regExp.hasMatch(text)`.
	std::optional<Condition> ResultOfComparison(const CompareInstr* compare, Consumed& consumed);
	// Names the method's class when the receiver may override it, such as ` /* Iterable.join */`.
	std::string OverriddenMethodComment(SsaValue* receiver, const DartFunction& method);

	std::optional<CheckedReadStatement> NullCheckStatement(ILInstr* compare, Consumed& consumed);
	std::optional<CheckedReadStatement> LateFieldReadStatement(ILInstr* load, Consumed& consumed);
	// Returns the read of a field whose type the code checks, or that something may change before the code uses the value, if that read can be written.
	std::optional<CheckedReadStatement> ChangedFieldReadStatement(ILInstr* load, Consumed& consumed);

	// Lets the expressions written after this read the value from a variable, which the statement at the address sets.
	void AddNamedResult(SsaValue* value, uint64_t statementAddr, const std::string& name, std::optional<std::string> createdType = std::nullopt);
	void AddNamedClosure(SsaValue* closure, uint64_t statementAddr, const std::string& name);
	bool NeedsVariable(SsaValue* closure, const DartFunction& fn) const;
	std::optional<std::string> CreatedOrLiteralType(SsaValue* value) const;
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
	// Returns whether the Dart of the value reads a variable that is declared inside the loop.
	bool ReadsVariableOf(const Loop& loop, SsaValue* value) const;

	// Returns the awaited value when it is the result of a call that `await` can be written in front of, as in `await this.stopServer()`, or null:
	// nothing else uses the result, and no other call or field store runs in between.
	SsaValue* CallResultOnlyAwaited(const ILInstr* await) const;

private:
	const FunctionInstructions& code;
	const std::vector<ILInstr*>& il_insns;
	const SsaReachingDefs& reaching;
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const DartNames& names;
	const std::map<CreatedClosure, std::string>& nameOfClosure;
	const Operations& operations;
	const EvaluationOrder& order;
	NullChecks& nullChecks;
	const ShownAssembly& shown;
	ValueTypes types;
	DoubleWriter doubles;
	ConditionWriter conditions;
	bool describesUnwritableValues;
	std::set<std::string> takenNames;
	JoinedValues joinedValues;
	std::map<SsaValue*, NamedResult> namedResults;
	std::map<std::pair<int, int>, std::string> nameOfCaughtObject; // keyed by the catch block and the register
	struct CallInPlace {
		SsaValue* result;
		Expression call;
		int count = 0;
	};
	std::optional<CallInPlace> callInPlace;

	std::optional<Expression> writableValue(SsaValue* value, Consumed& consumed);
	Expression describedValue(SsaValue* value, Consumed& consumed);
	std::optional<Expression> selectedValue(SelectInstr* select, Consumed& consumed);
	std::optional<Expression> selectedSmi(SsaValue* value, Consumed& consumed);
	std::optional<Expression> negatedBool(BinaryOpInstr* binary, Consumed& consumed);
	std::optional<Expression> calculationOperand(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> valueBeforeNullCheck(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed);
	std::optional<Expression> constantOrParameter(SsaValue* value, Consumed& consumed) const;
	std::optional<Expression> expressionOf(const ReturnValueRender& render, Consumed& consumed) const;
	std::optional<Expression> tearOffOrObject(const VarValue* constant, Consumed& consumed) const;
	bool isInPromotableVariable(SsaValue* value);
	bool canBeWrittenWhereRead(SsaValue* fieldValue);
	std::optional<Expression> recordLiteral(const SsaValue& record, Consumed& consumed);
	std::optional<std::string> capturedVariableRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) const;
	std::optional<Expression> fieldRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed);
	std::optional<Expression> staticFieldRead(SsaValue* value, LoadStaticFieldInstr* load, std::optional<uint64_t> readAddr, Consumed& consumed) const;
	std::optional<int64_t> indexInCreatedList(const SsaValue* object, int32_t offset, uint32_t size) const;
	std::optional<std::string> recordFieldName(SsaValue* object, int32_t offset) const;
	std::optional<std::string> variableNameForFieldValue(const SsaValue* value);
	std::string nullCheckOf(SsaValue* value);
	DartText castIfNeeded(SsaValue* object, const Expression& objectText, const DartClass& cls, const std::string& member, uint64_t addr, Consumed& consumed);
	FieldAccess kindOfRead(const SsaValue* loaded, bool isInVariable);
	std::optional<DartText> lateFieldText(const LateFieldRead& read, Consumed& consumed);
	std::optional<Expression> lateField(SsaValue* value, Consumed& consumed);
	std::optional<std::string> paramText(SsaValue* value, Consumed& consumed);
};

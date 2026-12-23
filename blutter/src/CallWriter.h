#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class CallArguments;
class CallInstr;
class DartNames;
class EvaluationOrder;
class FunctionInstructions;
class FunctionValues;
class GdtCallInstr;

struct BinaryOperator {
	int precedence;
	std::string resultNamePrefix;
};

inline const std::map<std::string, BinaryOperator> kBinaryOperators = {
	{ "==", { kEqualityPrecedence, "equals" } },
};

class CallWriter {
public:
	CallWriter(const FunctionInstructions& code, const DartClass* thisClass, const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector,
		const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
		const DartNames& names, const EvaluationOrder& order, FunctionValues& values, CallArguments& arguments)
		: code(code), thisClass(thisClass), getterOrOperatorNameOfSelector(getterOrOperatorNameOfSelector), dispatchTargetsAt(dispatchTargetsAt),
		names(names), order(order), values(values), arguments(arguments) {}

	// Returns the Dart of a call to a top-level function, a static method, a factory or a function without a name,
	// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(arg0)`, with the class of a static method or factory, or the function of the others.
	std::optional<DartCall> StaticCall(CallInstr* call, Consumed& consumed);

	// Returns the Dart of a constructor call that initializes the object, such as `UnwatchManager(this)`.
	std::optional<DartCall> GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed);

	// Returns the Dart of a direct call to an instance method or getter, such as `(arg0 / 1000.0).toStringAsFixed(1)` or `arg0.isFirst`.
	// The receiver comes in r1.
	std::optional<DartCall> InstanceCall(CallInstr* call, Consumed& consumed);

	struct DispatchCallText {
		DartText text;
		std::string calleeName;
	};

	// Returns the Dart of a call through the dispatch table, such as `arg0.hashCode` or `arg0 == arg1`,
	// on the object the call's class id was loaded from.
	// A binary operator's second operand is the last argument, which is in the stack slot at SP.
	std::optional<DispatchCallText> DispatchCall(GdtCallInstr* call, Consumed& consumed);

	// Returns the Dart of the result of a call to an instance method that a string interpolation reads, when the interpolation is its only use.
	std::optional<DartText> CallResult(SsaValue* value, Consumed& consumed);

private:
	const FunctionInstructions& code;
	const DartClass* thisClass;
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector;
	const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt;
	const DartNames& names;
	const EvaluationOrder& order;
	FunctionValues& values;
	CallArguments& arguments;

	std::optional<DartCall> extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<DartCall> constructorCall(DartFunction& fn, CallInstr* call, const VarValue* typeArguments, Consumed& consumed);
	std::optional<int32_t> droppedFieldOfThis(const SsaValue* value);
};

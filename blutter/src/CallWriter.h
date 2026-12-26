#pragma once
#include "CallArguments.h"
#include "DartExpression.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

class CallInstr;
class ClosureCallInstr;
class DartNames;
class DynamicCallInstr;
class EvaluationOrder;
class FunctionInstructions;
class FunctionValues;
class GdtCallInstr;
struct DispatchedMember;

class CallWriter {
public:
	CallWriter(const FunctionInstructions& code, const DartClass* thisClass, bool isGenerativeConstructor, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf,
		const DartNames& names, const EvaluationOrder& order, FunctionValues& values, CallArguments& arguments)
		: code(code), thisClass(thisClass), isGenerativeConstructor(isGenerativeConstructor), dispatchedMembersOf(dispatchedMembersOf),
		names(names), order(order), values(values), arguments(arguments) {}

	struct DirectCallText {
		DartCall call;
		std::string resultName;
		int precedence;
		std::string overriddenMethodComment;
	};

	std::optional<DirectCallText> DirectCall(CallInstr* call, Consumed& consumed);
	// Returns the called function when it may hold constant arguments that the compiler moved out of the call, or null.
	DartFunction* FunctionThatMayHoldArguments(CallInstr* call);

	// Returns the Dart of a constructor call that initializes the object, such as `UnwatchManager(this)`.
	std::optional<DartCall> GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed);

	struct CallText {
		DartCall call;
		std::string calleeName;
	};

	// Returns the Dart of a call through the dispatch table, such as `arg0.hashCode` or `arg0 == arg1`,
	// on the object the call's class id was loaded from.
	std::optional<CallText> DispatchCall(GdtCallInstr* call, Consumed& consumed);
	std::optional<CallText> ClosureCall(ClosureCallInstr* call, Consumed& consumed);
	std::optional<CallText> DynamicCall(DynamicCallInstr* call, Consumed& consumed);

private:
	const FunctionInstructions& code;
	const DartClass* thisClass;
	bool isGenerativeConstructor;
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf;
	const DartNames& names;
	const EvaluationOrder& order;
	FunctionValues& values;
	CallArguments& arguments;

	// Such as ` /* constant arguments may be in fn_0xa84e3c */`.
	std::string movedArgumentsComment(CallInstr* call);
	bool receiverMayRun(CallInstr* call, DartFunction& fn) { return receiverClassWithoutMethod(call, fn) == nullptr; }
	// Returns the receiver's class, or its declared type, when that is known and can't run the function. Returns null otherwise.
	const DartClass* receiverClassWithoutMethod(CallInstr* call, DartFunction& fn);
	bool mayRunFunctionInDartFolder(CallInstr* call);
	// Can return a function that `this` can't run,
	// when the app has lost the name of the one that is called.
	DartFunction* calledFunction(CallInstr* call);

	std::optional<DartCall> superConstructorCall(CallInstr* call, Consumed& consumed);

	// Returns the Dart of a call to a top-level function, a static method, a factory or a function without a name,
	// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(arg0)`, with the class of a static method or factory, or the function of the others.
	std::optional<DartCall> staticCall(DartFunction& fn, CallInstr* call, Consumed& consumed);

	// Returns the Dart of a direct call to an instance method, getter or setter, such as `(arg0 / 1000.0).toStringAsFixed(1)`, `arg0.isFirst` or `arg0.text = arg1`.
	// The receiver comes in r1.
	std::optional<DartCall> instanceCall(DartFunction& fn, CallInstr* call, Consumed& consumed);

	std::optional<DartCall> memberCall(const Expression& receiver, const std::string& name, const std::optional<CallArguments::PassedArguments>& passed) const;
	std::optional<DispatchedMember> dispatchedMember(GdtCallInstr* call) const;
	std::optional<DartCall> extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<DartCall> toListCall(SsaValue* iterable, bool growable, Consumed& consumed);
	std::optional<DartCall> constructorCall(DartFunction& fn, CallInstr* call, const VarValue* typeArguments, Consumed& consumed);
	std::optional<int32_t> droppedFieldOfThis(const SsaValue* value);
	// After a check of a field's class, a function can call methods that only some of the field's values have.
	bool readsClassIdOf(int32_t droppedField);
};

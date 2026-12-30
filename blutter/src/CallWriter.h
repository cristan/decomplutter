#pragma once
#include "CallArguments.h"
#include "DartExpression.h"
#include "DeferredLibraryCheck.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

class CallInstr;
class ClosureCallInstr;
class DartNames;
class DynamicCallInstr;
class EvaluationOrder;
class FunctionContexts;
class FunctionInstructions;
class FunctionValues;
class GdtCallInstr;
struct DecompilationContext;
struct DispatchedMember;

class CallWriter {
public:
	CallWriter(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names, const EvaluationOrder& order, FunctionValues& values, CallArguments& arguments, const std::vector<DeferredLibraryCheck>& deferredLibraryChecks)
		: code(code), decompilationContext(decompilationContext), contexts(contexts), names(names), order(order), values(values), arguments(arguments), deferredLibraryChecks(deferredLibraryChecks) {}

	struct DirectCallText {
		DartCall call;
		std::string resultName;
		int precedence;
		std::string overriddenMethodComment;
	};

	// Returns how the code at the addresses names what it calls or creates.
	DartNames NamesUsedAt(const std::set<uint64_t>& addrs) const;
	std::optional<DirectCallText> DirectCall(CallInstr* call, Consumed& consumed);
	// Returns the called function when it may hold constant arguments that the compiler moved out of the call, or null.
	DartFunction* FunctionThatMayHoldArguments(CallInstr* call);
	// Remembers the class that declares the called method as a type of the field, when the receiver is a field of `this`.
	void AddClassOfReceiver(SsaValue* receiver, DartFunction& fn, CallInstr* call, Consumed& consumed);

	// Returns the Dart of a constructor call that initializes the object, such as `UnwatchManager(this)`.
	std::optional<DartCall> GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed);
	// Those whose constructor is inlined, so that the code calls the constructor of a superclass.
	const std::vector<FieldsConstructorCall>& FieldsConstructorCalls() const { return fieldsConstructorCalls; }
	// Returns whether the call is to a constructor that Dart also runs without `super(…)` in the source: an unnamed one of a superclass, without arguments.
	bool IsImplicitSuperConstructorCall(CallInstr* call);
	bool IsImplicitSuperConstructorCallOnThis(CallInstr* call, Consumed& consumed);
	// Such as ` /* constant arguments may be in fn_0xa84e3c */`.
	std::string MovedArgumentsComment(CallInstr* call);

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
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const DartNames& names;
	const EvaluationOrder& order;
	FunctionValues& values;
	CallArguments& arguments;
	const std::vector<DeferredLibraryCheck>& deferredLibraryChecks;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;

	bool receiverMayRun(CallInstr* call, DartFunction& fn) { return receiverClassWithoutMethod(call, fn) == nullptr; }
	// Returns a class that the receiver has or can have and that can't run the function, or null when none is known.
	const DartClass* receiverClassWithoutMethod(CallInstr* call, DartFunction& fn);
	bool mayRunFunctionWithLostName(CallInstr* call, DartFunction& fn);
	// Returns the class of a receiver that is `this` or was just created, or null when the call can be meant for a function that the app still knows with this code.
	const DartClass* receiverClassWithLostMethod(CallInstr* call, DartFunction& fn);
	bool mayRunFunctionInDartFolder(CallInstr* call);
	// Can return a function that `this` can't run,
	// when the app has lost the name of the one that is called.
	DartFunction* calledFunction(CallInstr* call);

	bool mayConstructSuperclassOfThis(CallInstr* call);
	bool isImplicitConstructorCall(const DartClass& cls, CallInstr* call);
	std::optional<DartCall> superConstructorCall(CallInstr* call, Consumed& consumed);
	// Such as `TranslationProvider(LocaleSettings.instance)`, when the compiler inlined that constructor but not that of a superclass.
	std::optional<DartCall> constructorCallWithSuperArguments(const DartClass& cls, DartFunction& superConstructor, CallInstr* call, SsaValue* object, Consumed& consumed);

	// Returns the Dart of a call to a top-level function, a static method, a factory or a function without a name,
	// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(arg0)`, with the class of a static method or factory, or the function of the others.
	std::optional<DartCall> staticCall(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<DartCall> staticSetterCall(DartFunction& fn, CallInstr* call, const DartNames& calleeNames, Consumed& consumed);

	// Returns the Dart of a direct call to an instance method, getter or setter, such as `(arg0 / 1000.0).toStringAsFixed(1)`, `arg0.isFirst` or `arg0.text = arg1`.
	// The receiver comes in r1.
	std::optional<DartCall> instanceCall(DartFunction& fn, CallInstr* call, Consumed& consumed);

	std::optional<DartCall> memberCall(const Expression& receiver, const std::string& name, const std::optional<CallArguments::PassedArguments>& passed) const;
	std::optional<DispatchedMember> dispatchedMember(GdtCallInstr* call) const;
	std::optional<DartCall> extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<DartCall> toListCall(SsaValue* iterable, bool growable, Consumed& consumed);
	std::optional<DartCall> constructorCall(DartFunction& fn, CallInstr* call, const DartNames& classNames, const DartText& typeArguments, Consumed& consumed);
	std::optional<int32_t> droppedFieldOfThis(const SsaValue* value);
	// After a check of a field's class, a function can call methods that only some of the field's values have.
	bool readsClassOf(int32_t droppedField);
};

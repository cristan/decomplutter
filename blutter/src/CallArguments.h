#pragma once
#include "CodeAnalyzer.h"
#include "DartExpression.h"
#include <optional>
#include <span>
#include <string>
#include <vector>

class CallInstr;
class DynamicCallInstr;
class GdtCallInstr;
class DartFunction;
class DartNames;
class FunctionContexts;
class FunctionInstructions;
class FunctionValues;
class PassedTypeArguments;
struct DecompilationContext;
struct DispatchedMember;

// Returns whether a parameter of the type may hold a double, which Dart may pass unboxed in a floating-point register.
bool mayHoldDouble(const dart::AbstractType& type);

// Writes what a call passes in registers and on the stack: the receiver, type arguments and arguments.
class CallArguments {
public:
	struct Receiver {
		Expression expression;
		// Null when the call passes it on the stack.
		SsaValue* value;
	};

	struct PassedArguments {
		DartText typeArguments;
		std::vector<Expression> arguments;
		// Such as `/* maybe bounds */`.
		DartText argumentsComment;

		bool HasUnknownArguments() const { return argumentsComment.HasUnknownArguments(); }
	};

	CallArguments(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names, FunctionValues& values)
		: code(code), decompilationContext(decompilationContext), contexts(contexts), names(names), values(values) {}

	// Returns the type arguments and arguments, such as `<int>(arg0, name: "vue")`, or `(/* unknown arguments */)`.
	static DartText Text(const std::optional<PassedArguments>& passed);
	DartText ArgumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed) { return Text(ArgumentsOf(fn, call, consumed)); }
	// When all calls pass the same constant, the compiler can move it into the function.
	bool LacksUsedArguments(DartFunction& fn, CallInstr* call) const;
	// Returns a called function that isn't in dart/ yet and uses more arguments than the call passes, or null.
	DartFunction* FunctionUsingMoreArguments(GdtCallInstr* call, const DispatchedMember& member) const;
	bool MayPassLeftoverForIgnoredArgument(DartFunction& fn, const ILInstr* call) const;
	std::optional<PassedArguments> ArgumentsOf(DartFunction& fn, ILInstr* call, Consumed& consumed);
	std::optional<PassedArguments> ArgumentsWithReceiver(DartFunction& target, CallInstr* call, Consumed& consumed);
	std::optional<PassedArguments> DispatchArguments(GdtCallInstr* call, const DispatchedMember& member, Consumed& consumed);
	bool PassesReceiverInRegister(DartFunction& fn, const ILInstr* call) const;
	std::optional<Receiver> InstanceReceiver(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<Expression> DynamicReceiver(DynamicCallInstr* call, Consumed& consumed);
	// Closure calls and dynamic calls pass all arguments as objects on the stack, after the closure or receiver.
	std::optional<PassedArguments> ArgumentsOnStack(ILInstr* call, Consumed& consumed);
	// Returns the `iterable` of a factory call such as `List<E>.of(iterable)`, or null when E isn't read from it.
	SsaValue* ObjectWithPassedTypeArguments(CallInstr* call) const;
	std::optional<Expression> StackObject(ILInstr* call, int slot, Consumed& consumed);
	// Returns the type arguments that a constructor gives the new object, such as `<int>`.
	DartText TypeArgumentsOfConstructedObject(const SsaValue* object, const DartClass& cls, Consumed& consumed) const;
	DartText TypeArgumentsForFactory(const ILInstr* call, const DartClass& cls, Consumed& consumed) const;
	// Dart code doesn't mention these stores: a closure has access to the type arguments of the function around it.
	bool StoresOwnTypeArgumentsInClosure(const StoreFieldInstr* store, Consumed& consumed) const;

private:
	struct DescribedArguments {
		int typeArgumentCount;
		// The number of arguments, the receiver included.
		int count;
		int stackCount;
		std::vector<std::string> names;
		// The registers of the arguments that aren't on the stack, in the order of the arguments.
		std::vector<A64::Register> registers;
	};

	struct DispatchRegisters {
		std::vector<A64::Register> certain;
		std::vector<A64::Register> possible;
	};

	const FunctionInstructions& code;
	const DecompilationContext& decompilationContext;
	FunctionContexts& contexts;
	const DartNames& names;
	FunctionValues& values;

	DispatchRegisters argumentRegistersOf(const GdtCallInstr* call, const DispatchedMember& member) const;
	DartText commentOnPossibleArguments(ILInstr* call, std::span<const A64::Register> certain, std::span<const A64::Register> possible, Consumed& consumed);
	std::vector<A64::Register> withoutContexts(const ILInstr* call, std::span<const A64::Register> registers) const;
	bool holdsReturnedObject(const ILInstr* call, A64::Register fpuRegister) const;
	std::vector<A64::Register> registersUpToLastWrittenFor(const ILInstr* call) const;
	bool mayPassDouble(const ILInstr* call) const;
	std::optional<std::vector<A64::Register>> argumentRegisters(DartFunction& fn, const ILInstr* call) const;
	std::optional<std::vector<A64::Register>> explicitArgumentRegisters(DartFunction& fn, const ILInstr* call) const;
	std::optional<std::vector<A64::Register>> registersOfSourceParameters(DartFunction& fn, const ILInstr* call, const SourceClass::Method& method) const;
	std::optional<int> explicitStackArgumentCount(DartFunction& fn, const ILInstr* call) const;
	std::optional<DescribedArguments> argumentsInDescriptor(const ILInstr* call) const;
	std::optional<DescribedArguments> writableDescribedArguments(DartFunction& fn, const ILInstr* call) const;
	std::vector<std::optional<Expression>> describedArguments(ILInstr* call, const DescribedArguments& described, int firstIndex, Consumed& consumed);
	std::vector<std::optional<Expression>> argumentsInRegisters(ILInstr* call, std::span<const A64::Register> registers, Consumed& consumed);
	std::optional<Expression> describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed);
	// Returns a name for each register and then each slot, which is empty for an argument that is positional in the source.
	std::vector<std::string> sourceNamesOf(ILInstr* call, std::span<const A64::Register> registers, std::span<const int> stackSlots) const;
	SsaValue* valueInStackSlot(const ILInstr* call, int slot) const;
	// Returns the number of arguments, the receiver included, when the call passes all on the stack without an arguments descriptor, or nothing.
	std::optional<int> argumentCountIfAllOnStack(DartFunction& fn, const ILInstr* call) const;
	std::optional<Expression> stackArgument(ILInstr* call, int slot, Consumed& consumed);
	std::vector<std::optional<Expression>> stackArguments(ILInstr* call, int count, Consumed& consumed);
	// Returns nothing for an even number other than 0 when it isn't known whether it is the int itself or a Smi, twice the int.
	std::optional<Expression> argumentValue(SsaValue* value, std::optional<bool> holdsUnboxedInt, Consumed& consumed);
	std::optional<Expression> registerArgument(ILInstr* call, A64::Register reg, Consumed& consumed);
	// Such as `<String>` or `<T>`, or `/* <list.field_8> */` for type arguments that the calling function has no names for.
	DartText typeArgumentText(const PassedTypeArguments& typeArguments, Consumed& consumed) const;
	DartText typeArgumentsOfNewObject(const PassedTypeArguments& typeArguments, Consumed& consumed) const;
	DartText typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const;
	DartText typeArgumentsInFirstRegister(const ILInstr* call, int count, Consumed& consumed) const;
};

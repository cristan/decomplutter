#pragma once
#include "CodeAnalyzer.h"
#include "DartExpression.h"
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

class CallInstr;
class DynamicCallInstr;
class GdtCallInstr;
class DartFunction;
class DartNames;
class FunctionInstructions;
class FunctionValues;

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

		bool EndsWithUnknownArguments() const;
	};

	CallArguments(const FunctionInstructions& code, const FnParams& params, const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount,
		const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall, const DartNames& names, FunctionValues& values)
		: code(code), params(params), stackArgumentCount(stackArgumentCount), argumentsOfDispatchCall(argumentsOfDispatchCall), names(names), values(values) {}

	// Returns the type arguments and arguments, such as `<int>(arg0, name: "vue")`, or `(/* unknown arguments */)`.
	static DartText Text(const std::optional<PassedArguments>& passed);
	DartText ArgumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed) { return Text(ArgumentsOf(fn, call, consumed)); }
	// When all calls pass the same constant, the compiler can move it into the function.
	bool LacksUsedArguments(DartFunction& fn, CallInstr* call) const;
	bool MayPassLeftoverForIgnoredArgument(DartFunction& fn, const ILInstr* call) const;
	std::optional<PassedArguments> ArgumentsOf(DartFunction& fn, ILInstr* call, Consumed& consumed);
	std::optional<PassedArguments> ArgumentsWithReceiver(DartFunction& target, CallInstr* call, Consumed& consumed);
	std::optional<PassedArguments> DispatchArguments(GdtCallInstr* call, Consumed& consumed);
	bool PassesReceiverInRegister(DartFunction& fn, const ILInstr* call) const;
	std::optional<Receiver> InstanceReceiver(DartFunction& fn, CallInstr* call, Consumed& consumed);
	std::optional<Expression> DynamicReceiver(DynamicCallInstr* call, Consumed& consumed);
	// Closure calls and dynamic calls pass all arguments as objects on the stack, after the closure or receiver.
	std::optional<PassedArguments> ArgumentsOnStack(ILInstr* call, Consumed& consumed);
	std::optional<Expression> ExtensionGetterReceiver(CallInstr* call, Consumed& consumed);
	// Returns the `iterable` of a factory call such as `List<E>.of(iterable)`, or null when E isn't read from it.
	SsaValue* ObjectWithPassedTypeArguments(CallInstr* call) const;
	std::optional<Expression> StackObject(ILInstr* call, int slot, Consumed& consumed);
	// Dart code doesn't mention these stores: a closure has access to the type arguments of the function around it.
	bool StoresOwnTypeArgumentsInClosure(const StoreFieldInstr* store, Consumed& consumed) const;

private:
	struct DescribedArguments {
		int typeArgumentCount;
		// The number of arguments, the receiver included.
		int count;
		int stackCount;
		std::vector<std::string> names;
	};

	const FunctionInstructions& code;
	const FnParams& params;
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount;
	const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall;
	const DartNames& names;
	FunctionValues& values;

	std::vector<A64::Register> registersUpToLastWrittenFor(const ILInstr* call) const;
	bool mayPassDouble(const ILInstr* call) const;
	std::optional<std::vector<A64::Register>> argumentRegisters(DartFunction& fn, const ILInstr* call) const;
	std::optional<std::vector<A64::Register>> explicitArgumentRegisters(DartFunction& fn, const ILInstr* call) const;
	std::optional<int> explicitStackArgumentCount(DartFunction& fn, const ILInstr* call) const;
	std::optional<DescribedArguments> argumentsInDescriptor(const ILInstr* call) const;
	void consumeArgumentsDescriptor(ILInstr* call, Consumed& consumed) const;
	std::optional<DescribedArguments> writableDescribedArguments(DartFunction& fn, const ILInstr* call) const;
	std::vector<std::optional<Expression>> describedArguments(ILInstr* call, const DescribedArguments& described, int firstIndex, Consumed& consumed,
		std::span<const A64::Register> registers = {}, int registerIndexOffset = 0);
	std::vector<std::optional<Expression>> argumentsInRegisters(ILInstr* call, std::span<const A64::Register> registers, Consumed& consumed);
	// Such as `/* maybe bounds */` for `view.layout(bounds)`, which can compile to the same instructions as `view.layout(bounds, bounds)`.
	std::optional<Expression> possibleLeftovers(GdtCallInstr* call, const ArgumentsInRegisters& passed, Consumed& consumed);
	std::optional<Expression> describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed,
		std::span<const A64::Register> registers = {}, int registerIndexOffset = 0);
	SsaValue* valueInStackSlot(const ILInstr* call, int slot) const;
	// Returns the number of arguments, the receiver included, when the call passes all on the stack without an arguments descriptor, or nothing.
	std::optional<int> argumentCountIfAllOnStack(DartFunction& fn, const ILInstr* call) const;
	std::optional<Expression> stackArgument(ILInstr* call, int slot, Consumed& consumed);
	// Returns nothing for an even number other than 0 when it isn't known whether it is the int itself or a Smi, twice the int.
	std::optional<Expression> argumentValue(SsaValue* value, std::optional<bool> holdsUnboxedInt, Consumed& consumed);
	std::optional<Expression> registerArgument(ILInstr* call, A64::Register reg, Consumed& consumed);
	// Returns type arguments that contain type parameters that the calling function has or shares, such as `<List<T>>`, or nothing for other values.
	std::optional<std::string> instantiatedTypeArguments(const SsaValue* value, int count, Consumed& consumed) const;
	std::optional<std::string> constantTypeArguments(const VarValue* typeArguments, int count, Consumed& consumed, const std::vector<std::string>& functionTypeParameterNames = {}) const;
	std::optional<std::vector<A64::Register>> declarationArgumentRegisters(DartFunction& fn) const;
	// Returns the calling function's own type arguments, such as `<T>`, when the call passes those on, or nothing.
	std::optional<std::string> ownTypeArguments(const ILInstr* call, int slot, int count) const;
	std::string typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const;
	// Such as `<String>` or `<T>`, or `/* <list.field_8> */` for other type arguments.
	DartText typeArgumentsInFirstRegister(ILInstr* call, int count, Consumed& consumed);
};

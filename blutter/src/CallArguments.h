#pragma once
#include "CodeAnalyzer.h"
#include "DartExpression.h"
#include <functional>
#include <optional>
#include <string>
#include <vector>

class ClosureCallInstr;
class DartFunction;
class DartNames;
class FunctionInstructions;
class FunctionValues;

// Writes what a call passes in registers and on the stack: the receiver, type arguments and arguments.
class CallArguments {
public:
	struct Receiver {
		Expression expression;
		// Null when the call passes it on the stack.
		SsaValue* value;
	};

	CallArguments(const FunctionInstructions& code, const FnParams& params, const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const DartNames& names, FunctionValues& values)
		: code(code), params(params), stackArgumentCount(stackArgumentCount), names(names), values(values) {}

	// Returns the type arguments and arguments, such as `<int>(arg0, name: "vue")`, or `(/* unknown arguments */)`.
	DartText ArgumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed);
	// Like ArgumentPart, but returns nothing when no usable arguments descriptor shows where the arguments are.
	std::optional<DartText> DescribedArgumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed);
	std::optional<Receiver> InstanceReceiver(DartFunction& fn, CallInstr* call, Consumed& consumed);
	// Dart passes a closure all its arguments as objects on the stack, after the closure itself.
	DartText ClosureArgumentPart(ClosureCallInstr* call, Consumed& consumed);
	std::optional<Expression> ExtensionGetterReceiver(CallInstr* call, Consumed& consumed);
	// Returns null when the call doesn't pass one.
	dart::ArrayPtr ArgumentsDescriptor(const ILInstr* call) const;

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
	const DartNames& names;
	FunctionValues& values;

	std::optional<std::vector<A64::Register>> explicitArgumentRegisters(DartFunction& fn, const ILInstr* call) const;
	std::optional<DescribedArguments> argumentsInDescriptor(const ILInstr* call) const;
	std::optional<DescribedArguments> writableDescribedArguments(DartFunction& fn, const ILInstr* call) const;
	std::optional<Expression> closureArgument(ClosureCallInstr* call, int slot, Consumed& consumed);
	std::optional<Expression> describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed);
	std::optional<Expression> stackArgument(ILInstr* call, int slot, Consumed& consumed);
	std::optional<Expression> argumentValue(SsaValue* value, Consumed& consumed);
	std::string typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const;
	std::optional<DartText> knownArgumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed);
};

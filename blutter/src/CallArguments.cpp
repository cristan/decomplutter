#include "pch.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "DartClass.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartFunction.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>

namespace {

int implicitArgumentCount(const DartFunction& fn) {
	return fn.Ptr() == dart::Function::null() ? 0 : (int)dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
}

std::optional<Expression> withName(const std::string& name, std::optional<Expression> argument) {
	if (argument && !name.empty())
		argument->text = name + ": " + argument->text;
	return argument;
}

std::optional<CallArguments::PassedArguments> withTypeArguments(std::string typeArguments, const std::vector<std::optional<Expression>>& arguments) {
	CallArguments::PassedArguments passed{ std::move(typeArguments) };
	for (const auto& argument : arguments) {
		if (!argument)
			return std::nullopt;
		passed.arguments.push_back(*argument);
	}
	return passed;
}

}  // namespace

DartText CallArguments::Text(const std::optional<PassedArguments>& passed) {
	if (!passed)
		return std::format("({})", UnknownArguments);
	DartText text;
	for (const auto& argument : passed->arguments)
		text += (text == "" ? "" : ", ") + argument.text;
	return passed->typeArguments + "(" + text + ")";
}

bool mayHoldDouble(const dart::AbstractType& type) {
	return !type.HasTypeClass() || dart::Type::Handle(dart::Type::Double()).IsSubtypeOf(type, dart::Heap::kNew);
}

std::optional<CallArguments::PassedArguments> CallArguments::DispatchArguments(GdtCallInstr* call, Consumed& consumed) {
	const auto& fromCallers = argumentsOfDispatchCall.at(call->Start());
	auto registers = fromCallers.KnownRegisters();
	// Selector offsets can be shared by unrelated methods. If aggregation leaves
	// an extra possible register, recover the exact prefix written by this call
	// only when it agrees with the aggregate lower bound. Registers not written
	// after the class-id load may carry an unrelated live value and are excluded.
	if (!registers && fromCallers.maxInFpuRegisters == 0) {
		const auto writtenForThisCall = registersUpToLastWrittenFor(call);
		if ((int)writtenForThisCall.size() == fromCallers.MinInCpuRegisters())
			registers = writtenForThisCall;
	}
	Consumed argumentsConsumed;
	std::string typesText;
	std::vector<std::optional<Expression>> arguments;
	if (const auto described = argumentsInDescriptor(call); described && fromCallers.maxInFpuRegisters == 0) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, 1, argumentsConsumed);
	}
	else if (const auto receiverSlot = code.SlotOfReceiver(call); !described && receiverSlot) {
		for (int slot = *receiverSlot - 1; slot >= 0; --slot)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (!described && registers && !code.HasStackArguments(call)) {
		arguments = argumentsInRegisters(call, *registers | std::views::drop(1), argumentsConsumed);
	}
	else {
		return std::nullopt;
	}
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsWithReceiver(DartFunction& target, CallInstr* call, Consumed& consumed) {
	Consumed argumentsConsumed;
	std::string typesText;
	std::vector<std::optional<Expression>> arguments;
	// The bundled Dart/Flutter source classes retain exact fixed signatures for
	// internal methods whose AOT FunctionType can be absent.  A source method
	// with no explicit parameters proves an empty argument list even when the
	// call site has unrelated floating-point register liveness.  Keep this
	// source-backed fact separate from the conservative register fallback.
	const auto* sourceMethod = target.Class().SourceMethod(target.Name());
	if (sourceMethod != nullptr && sourceMethod->hasFixedParameters && sourceMethod->parameters.empty()) {
		return CallArguments::PassedArguments{};
	}
	if (const auto described = argumentsInDescriptor(call); described && !mayPassDouble(call)) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, 0, argumentsConsumed);
	}
	else if (!described && !code.HasStackArguments(call)) {
		const auto known = target.OnlyReturnsNull() ? std::nullopt : argumentRegisters(target, call);
		const auto registers = known.value_or(registersUpToLastWrittenFor(call));
		const auto nextRegister = dart::DartCallingConvention::kCpuRegistersForArgs | std::views::drop(registers.size()) | std::views::take(1);
		arguments = argumentsInRegisters(call, registers, argumentsConsumed);
		if (!known && (mayPassDouble(call) || std::ranges::any_of(nextRegister, [&](auto reg) { return code.MayHoldValueWrittenSinceCall(A64::Register{ reg }, call->Start(), true); })))
			arguments.push_back(literal(std::string(UnknownArguments)));
	}
	else {
		return std::nullopt;
	}
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

bool CallArguments::PassesReceiverInRegister(DartFunction& fn, const ILInstr* call) const {
	return kPassesArgumentsInRegisters && !argumentCountIfAllOnStack(fn, call);
}

std::optional<CallArguments::Receiver> CallArguments::InstanceReceiver(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	if (!PassesReceiverInRegister(fn, call)) {
		const auto slot = code.SlotOfFirstStackArgument(call);
		auto expression = slot ? StackObject(call, *slot, consumed) : std::nullopt;
		return expression ? std::optional(Receiver{ std::move(*expression), valueInStackSlot(call, *slot) }) : std::nullopt;
	}
	const auto described = writableDescribedArguments(fn, call);
	// When a call to a function that wasn't analyzed stores arguments on the stack,
	// only an arguments descriptor shows where the receiver is.
	if (fn.GetAnalyzedData() == nullptr && !described && code.HasStackArguments(call))
		return std::nullopt;
	SsaValue* value = described && described->count == described->stackCount ? nullptr : code.ArgumentIn(call, A64::Register::R1);
	auto expression = described ? describedArgument(call, *described, 0, consumed)
		: value != nullptr ? values.ObjectValue(value, consumed) : std::nullopt;
	return expression ? std::optional(Receiver{ std::move(*expression), value }) : std::nullopt;
}

std::optional<Expression> CallArguments::DynamicReceiver(DynamicCallInstr* call, Consumed& consumed) {
	return StackObject(call, argumentsInDescriptor(call)->count - 1, consumed);
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsOnStack(ILInstr* call, Consumed& consumed) {
	const auto described = *argumentsInDescriptor(call);
	Consumed argumentsConsumed;
	const auto typesText = typeArgumentPart(call, described, argumentsConsumed);
	std::vector<std::optional<Expression>> arguments;
	for (int i = 1; i < described.count; ++i)
		arguments.push_back(withName(described.names[i], StackObject(call, described.count - 1 - i, argumentsConsumed)));
	auto passed = withTypeArguments(typesText, arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

SsaValue* CallArguments::ObjectWithPassedTypeArguments(CallInstr* call) const {
	const bool isOnStack = code.Reaching().stackArgumentAtCall.contains({ call->Start(), 1 });
	SsaValue* typeArguments = isOnStack ? valueInStackSlot(call, 1) : code.ArgumentIn(call, A64::Register::R1);
	SsaValue* object = isOnStack ? valueInStackSlot(call, 0) : code.ArgumentIn(call, A64::Register::R2);
	auto* load = typeArguments != nullptr ? code.FieldLoadOf(typeArguments) : nullptr;
	return load != nullptr && code.ValueReadAt(load->Start(), load->objReg) == object ? object : nullptr;
}

std::optional<std::vector<A64::Register>> CallArguments::argumentRegisters(DartFunction& fn, const ILInstr* call) const {
	const auto& fromCallers = fn.ArgumentsFromCallers();
	if (!ExplicitParameterRegisters(fn) || code.HasStackArguments(call) || !PossibleFurtherArgumentRegisters(fn).empty())
		return std::nullopt;
	const auto registers = ArgumentRegistersOf(fn);
	const bool mayTakeUnreadArguments = registers->empty() && (fromCallers.maxInCpuRegisters != 0 || fromCallers.maxInFpuRegisters != 0);
	return mayTakeUnreadArguments ? std::nullopt : registers;
}

// Returns the registers of the explicit arguments of a call to the function, or nothing when they aren't known:
// when it has optional or type parameters, when a parameter may hold an unboxed double and the function doesn't show which register it comes in,
// or when the app lost the function's type and the function may take more arguments than it is known to.
// The registers of a function that wasn't analyzed are those Dart passes arguments in, in order.
std::optional<std::vector<A64::Register>> CallArguments::explicitArgumentRegisters(DartFunction& fn, const ILInstr* call) const {
	const auto* analyzed = fn.GetAnalyzedData();
	const auto& sig = signatureOf(fn);
	if (sig.IsNull()) {
		// A missing FunctionType does not erase the parameter positions recovered
		// from the callee prologue. Use those registers when every parameter is
		// fixed and the call has no stack arguments. This preserves declaration
		// order across CPU and FPU registers, while optional parameters remain
		// unresolved below.
		if (analyzed != nullptr && analyzed->params.NumOptionalParam() == 0 && !code.HasStackArguments(call))
			if (const auto declared = declarationArgumentRegisters(fn))
				return declared;
		return argumentRegisters(fn, call) ? ExplicitParameterRegisters(fn) : std::nullopt;
	}
	if (sig.IsGeneric() || sig.NumOptionalParameters() != 0)
		return std::nullopt;
	if (sig.NumParameters() == sig.num_implicit_parameters())
		return std::vector<A64::Register>{};
	const int implicitCount = implicitArgumentCount(fn);
	std::vector<bool> mayBeInFpuRegister(implicitCount, false);
	for (int i = sig.num_implicit_parameters(); i < sig.NumParameters(); ++i)
		mayBeInFpuRegister.push_back(fn.ArgumentsFromCallers().maxInFpuRegisters != 0 && mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i))));
	const auto countInFpuRegisters = std::ranges::count(mayBeInFpuRegister, true);
	const int argumentCount = sig.NumParameters() - sig.num_implicit_parameters() + implicitCount;
	std::vector<A64::Register> registers;
	if (analyzed != nullptr) {
		registers = analyzed->params.ArgumentRegisters();
		// The floating-point registers come last here, while the arguments are in the order of the declaration.
		const auto fpuRegisters = std::ranges::find_if(registers, &A64::Register::IsDecimal);
		if (fpuRegisters != registers.end()) {
			if ((int)registers.size() != argumentCount || registers.end() - fpuRegisters != countInFpuRegisters)
				return std::nullopt;
			std::vector<A64::Register> inOrder;
			auto nextCpu = registers.begin(), nextFpu = fpuRegisters;
			for (const bool isInFpuRegister : mayBeInFpuRegister)
				inOrder.push_back(isInFpuRegister ? *nextFpu++ : *nextCpu++);
			registers = std::move(inOrder);
		}
	}
	else if (countInFpuRegisters == 0 && !code.HasStackArguments(call))
		for (int i = 0; i < argumentCount && i < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs); ++i)
			registers.push_back(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[i] });
	if ((int)registers.size() != argumentCount || !std::ranges::all_of(registers, &A64::Register::IsSet))
		return std::nullopt;
	registers.erase(registers.begin(), registers.begin() + implicitCount);
	return registers;
}

std::optional<int> CallArguments::explicitStackArgumentCount(DartFunction& fn, const ILInstr* call) const {
	const int implicitCount = implicitArgumentCount(fn);
	if (kPassesArgumentsInRegisters)
		return implicitCount == 0 ? stackArgumentCount(fn) : std::nullopt;
	const int count = code.SlotOfFirstStackArgument(call).value_or(-1) + 1 - implicitCount;
	const auto& sig = signatureOf(fn);
	// The compiler merges functions of equal code, so a call can be meant for one that takes another number of arguments.
	if (!sig.IsNull() && sig.NumParameters() - sig.num_implicit_parameters() != count)
		return std::nullopt;
	return count;
}

std::optional<CallArguments::DescribedArguments> CallArguments::argumentsInDescriptor(const ILInstr* call) const {
	const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call));
	if (descriptor.IsNull())
		return std::nullopt;
	const dart::ArgumentsDescriptor arguments(descriptor);
	DescribedArguments described{ (int)arguments.TypeArgsLen(), (int)arguments.Count(), (int)arguments.Size(), std::vector<std::string>(arguments.Count()) };
	for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
		described.names[arguments.PositionAt(i)] = dart::String::Handle(arguments.NameAt(i)).ToCString();
	return described;
}

std::vector<A64::Register> CallArguments::registersUpToLastWrittenFor(const ILInstr* call) const {
	std::vector<A64::Register> registers(std::begin(dart::DartCallingConvention::kCpuRegistersForArgs), std::end(dart::DartCallingConvention::kCpuRegistersForArgs));
	while (!registers.empty() && !code.IsWrittenOnlyFor(call, registers.back()))
		registers.pop_back();
	return registers;
}

bool CallArguments::mayPassDouble(const ILInstr* call) const {
	return std::ranges::any_of(dart::DartCallingConvention::kFpuRegistersForArgs, [&](auto fpuRegister) {
		const A64::Register reg{ (A64::Register::Value)(A64::Register::V0 + (int)fpuRegister) };
		return code.MayHoldValueWrittenSinceCall(reg, call->Start(), std::ranges::any_of(params.params, [&](const FnParamInfo& param) { return param.paramReg == reg; }));
	});
}

std::optional<CallArguments::DescribedArguments> CallArguments::writableDescribedArguments(DartFunction& fn, const ILInstr* call) const {
	const auto& sig = signatureOf(fn);
	const auto described = argumentsInDescriptor(call);
	if (!described)
		return std::nullopt;
	if (sig.IsNull())
		return fn.ArgumentsFromCallers().maxInFpuRegisters != 0 && mayPassDouble(call) ? std::nullopt : described;
	// A static function's type taken from its tear-off counts the closure as an implicit parameter, which a call doesn't pass.
	const int implicitCount = implicitArgumentCount(fn);
	for (int i = implicitCount; i < described->count - described->stackCount; ++i)
		if (mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i - implicitCount + sig.num_implicit_parameters())))
			&& mayPassDouble(call))
			return std::nullopt;
	return described;
}

std::optional<Expression> CallArguments::describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed,
	std::span<const A64::Register> registers, int registerIndexOffset) {
	const int countInRegisters = described.count - described.stackCount;
	if (index >= countInRegisters) {
		// Optional parameters take objects.
		// An argument on the stack is optional when other arguments come in registers without filling them.
		const bool isOptional = !described.names[index].empty() || (countInRegisters > 0 && countInRegisters < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs));
		const int slot = described.count - 1 - index;
		return isOptional ? StackObject(call, slot, consumed) : stackArgument(call, slot, consumed);
	}
	const int registerIndex = index - registerIndexOffset;
	const auto reg = !registers.empty() && registerIndex >= 0 && registerIndex < (int)registers.size()
		? registers[registerIndex] : A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[index] };
	return registerArgument(call, reg, consumed);
}

std::vector<std::optional<Expression>> CallArguments::describedArguments(ILInstr* call, const DescribedArguments& described, int firstIndex, Consumed& consumed,
	std::span<const A64::Register> registers, int registerIndexOffset) {
	std::vector<std::optional<Expression>> arguments;
	for (int i = firstIndex; i < described.count; ++i)
		arguments.push_back(withName(described.names[i], describedArgument(call, described, i, consumed, registers, registerIndexOffset)));
	return arguments;
}

std::vector<std::optional<Expression>> CallArguments::argumentsInRegisters(ILInstr* call, std::span<const A64::Register> registers, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	for (const auto reg : registers)
		arguments.push_back(registerArgument(call, reg, consumed));
	return arguments;
}

std::optional<Expression> CallArguments::ExtensionGetterReceiver(CallInstr* call, Consumed& consumed) {
	if (const auto described = argumentsInDescriptor(call))
		return described->count == 1 ? describedArgument(call, *described, 0, consumed) : std::nullopt;
	if (!kPassesArgumentsInRegisters)
		return stackArgument(call, 0, consumed);
	return registerArgument(call, A64::Register::R1, consumed);
}

SsaValue* CallArguments::valueInStackSlot(const ILInstr* call, int slot) const {
	const auto [storeAddr, reg] = code.Reaching().stackArgumentAtCall.at({ call->Start(), slot });
	return code.ValueReadAt(storeAddr, A64::Register::Value{ reg });
}

std::optional<int> CallArguments::argumentCountIfAllOnStack(DartFunction& fn, const ILInstr* call) const {
	const auto slot = code.ArgumentsDescriptor(call) == dart::Array::null() ? code.SlotOfFirstStackArgument(call) : std::nullopt;
	if (!slot)
		return std::nullopt;
	const auto known = kOperators.find(fn.Name());
	const auto& passed = fn.ArgumentsFromCallers();
	const bool isOnlyOnStack = (known != kOperators.end() && *slot == known->second.argumentCount) || (kPassesArgumentsInRegisters && passed.maxInCpuRegisters == 0 && passed.maxInFpuRegisters == 0);
	return isOnlyOnStack ? std::optional(*slot + 1) : std::nullopt;
}

// Returns the Dart of the argument that the call passes in the stack slot, counted in words above SP.
std::optional<Expression> CallArguments::stackArgument(ILInstr* call, int slot, Consumed& consumed) {
	const auto& storeOfArgument = code.Reaching().stackArgumentAtCall;
	const auto store = storeOfArgument.find({ call->Start(), slot });
	if (store == storeOfArgument.end())
		return std::nullopt;
	const auto [storeAddr, reg] = store->second;
	SsaValue* value = code.ValueReadAt(storeAddr, A64::Register::Value{ reg });
	return value != nullptr ? argumentValue(value, std::nullopt, consumed) : values.ObjectAt(storeAddr, A64::Register::Value{ reg }, consumed);
}

std::optional<Expression> CallArguments::argumentValue(SsaValue* value, std::optional<bool> holdsUnboxedInt, Consumed& consumed) {
	if (auto argument = values.ObjectValue(value, consumed))
		return argument;
	const auto number = Immediate(values.LoadedConstant(value));
	const bool isEven = number && *number % 2 == 0;
	if (!number || (isEven && number != 0 && !holdsUnboxedInt))
		return std::nullopt;
	return literal(std::to_string(isEven && holdsUnboxedInt == false ? *number >> dart::kSmiTagSize : *number));
}

std::optional<Expression> CallArguments::registerArgument(ILInstr* call, A64::Register reg, Consumed& consumed) {
	if (reg.IsDecimal()) {
		const auto* constant = code.ConstantReadAt(call->Start(), reg);
		if (constant != nullptr && constant->RawTypeId() == dart::kDoubleCid)
			return literal(constant->ToString());
	}
	SsaValue* value = code.ArgumentIn(call, reg);
	auto* callee = call->Kind() == ILInstr::Call ? static_cast<CallInstr*>(call)->GetFunction() : nullptr;
	return value != nullptr ? argumentValue(value, callee != nullptr ? callee->AsFunction()->ArgumentsFromCallers().HoldsUnboxedInt(reg) : std::nullopt, consumed) : std::nullopt;
}

std::optional<std::vector<A64::Register>> CallArguments::declarationArgumentRegisters(DartFunction& fn) const {
	const auto* analyzed = fn.GetAnalyzedData();
	if (analyzed == nullptr)
		return std::nullopt;
	std::vector<A64::Register> registers;
	for (const auto& param : analyzed->params.params) {
		if (!param.position || *param.position < 0)
			continue;
		if ((int)registers.size() <= *param.position)
			registers.resize(*param.position + 1, A64::Register{});
		if (!param.paramReg.IsSet())
			return std::nullopt;
		registers[*param.position] = param.paramReg;
	}
	return std::ranges::all_of(registers, &A64::Register::IsSet) ? std::optional(std::move(registers)) : std::nullopt;
}

std::optional<Expression> CallArguments::StackObject(ILInstr* call, int slot, Consumed& consumed) {
	const auto store = code.Reaching().stackArgumentAtCall.find({ call->Start(), slot });
	if (store == code.Reaching().stackArgumentAtCall.end())
		return std::nullopt;
	const auto [storeAddr, regNumber] = store->second;
	const A64::Register reg = A64::Register::Value{ regNumber };
	if (reg == A64::Register::ZR)
		return literal("0");
	// A small int is passed as a Smi, which is twice its value.
	const auto* constant = code.ConstantReadAt(storeAddr, reg);
	if (constant != nullptr && constant->RawTypeId() == dart::kIntegerCid && static_cast<const VarInteger*>(constant)->intTypeId == VarValue::NativeInt)
		return literal(std::to_string(static_cast<const VarInteger*>(constant)->val >> dart::kSmiTagSize));
	SsaValue* value = code.ValueReadAt(storeAddr, reg);
	ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	auto* shift = definition != nullptr && definition->Kind() == ILInstr::BinaryOp ? static_cast<BinaryOpInstr*>(definition) : nullptr;
	if (shift == nullptr || shift->op != BinaryOpInstr::Op::Shl || shift->rhs.kind != CompareInstr::Operand::Imm || shift->rhs.imm != dart::kSmiTagSize)
		return stackArgument(call, slot, consumed);
	SsaValue* number = code.ValueReadAt(shift->Start(), shift->lhs.reg);
	return number != nullptr ? argumentValue(number, true, consumed) : std::nullopt;
}

std::optional<std::string> CallArguments::ownTypeArguments(const ILInstr* call, int slot, int count) const {
	if (!params.typeArguments || !code.Reaching().stackArgumentAtCall.contains({ call->Start(), slot }) || count > (int)params.typeArguments->parameterNames.size())
		return std::nullopt;
	const auto& [reg, localOffset, parameterNames] = *params.typeArguments;
	const auto* value = valueInStackSlot(call, slot);
	if (value == nullptr || value->kind != SsaValue::LiveIn || (value->var.slot ? value->var.offset != localOffset : value->var.reg != (int)reg))
		return std::nullopt;
	std::string text;
	for (const auto& name : parameterNames | std::views::take(count))
		text += (text.empty() ? "<" : ", ") + name;
	return text + ">";
}

std::string CallArguments::typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const {
	if (described.typeArgumentCount == 0)
		return "";
	if (const auto own = ownTypeArguments(call, described.stackCount, described.typeArgumentCount))
		return *own;
	const auto* typeArguments = code.StackArgumentConstant(call, described.stackCount);
	Consumed typesConsumed;
	const auto text = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, described.typeArgumentCount, names.WriterOfClassNames(), typesConsumed) : std::nullopt;
	if (!text || !names.AreNameable(typesConsumed.namedClasses))
		return std::string(UnknownTypeArguments);
	consumed.merge(typesConsumed);
	return *text;
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsOf(DartFunction& fn, ILInstr* call, Consumed& consumed) {
	Consumed argumentsConsumed;
	std::string typesText;
	std::vector<std::optional<Expression>> arguments;
	const int implicitCount = implicitArgumentCount(fn);
	if (const auto count = argumentCountIfAllOnStack(fn, call)) {
		for (int slot = *count - implicitCount - 1; slot >= 0; --slot)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (const auto described = argumentsInDescriptor(call)) {
		if (const auto writable = writableDescribedArguments(fn, call)) {
			typesText = typeArgumentPart(call, *writable, argumentsConsumed);
			arguments = describedArguments(call, *writable, implicitCount, argumentsConsumed);
		}
		else {
			const auto registers = declarationArgumentRegisters(fn);
			const int countInRegisters = described->count - described->stackCount;
			const int explicitInRegisters = countInRegisters - implicitCount;
			if (!registers || explicitInRegisters < 0 || (int)registers->size() < explicitInRegisters)
				return std::nullopt;
			typesText = typeArgumentPart(call, *described, argumentsConsumed);
			arguments = describedArguments(call, *described, implicitCount, argumentsConsumed, *registers, implicitCount);
		}
	}
	else if (const auto registers = explicitArgumentRegisters(fn, call)) {
		arguments = argumentsInRegisters(call, *registers, argumentsConsumed);
	}
	else if (const auto stackCount = explicitStackArgumentCount(fn, call)) {
		for (int slot = *stackCount - 1; slot >= 0; --slot)
			arguments.push_back(stackArgument(call, slot, argumentsConsumed));
	}
	else {
		// A direct call can share a target with methods whose aggregate
		// signature is wider than this call. When there is no descriptor or
		// stack argument, accept the exact register prefix written by this call
		// only if it agrees with the aggregate lower bound. A live-in register
		// is never treated as an omitted argument by this fallback.
		bool recoveredLocally = false;
		const auto& fromCallers = fn.ArgumentsFromCallers();
		if (argumentsInDescriptor(call) == std::nullopt && !code.HasStackArguments(call)
			&& fromCallers.maxInFpuRegisters == 0) {
			// The receiver and any other implicit values are not necessarily
			// written by this call. If every observed call to the target uses
			// exactly the implicit CPU prefix, the explicit argument list is
			// proven empty without requiring the receiver register to be
			// write-only at this site.
			if (fromCallers.maxInCpuRegisters == implicitCount
				&& fromCallers.MinInCpuRegisters() <= implicitCount) {
				arguments = {};
				recoveredLocally = true;
			}
			if (!recoveredLocally) {
				const auto writtenForThisCall = registersUpToLastWrittenFor(call);
				// A direct call without an arguments descriptor may pass a positional
				// prefix of an optional-parameter target.  The aggregate caller facts
				// describe the smallest and largest prefixes seen at all call sites,
				// while this call's write-only register prefix gives the actual count.
				// Accept it only inside that proven interval.  A live-in register is
				// still excluded by registersUpToLastWrittenFor and
				// argumentsInRegisters, so an omitted middle argument cannot be
				// silently invented.
				if ((int)writtenForThisCall.size() >= fromCallers.MinInCpuRegisters()
					&& (int)writtenForThisCall.size() <= fromCallers.maxInCpuRegisters
					&& (int)writtenForThisCall.size() >= implicitCount) {
					const std::span<const A64::Register> explicitRegisters{ writtenForThisCall.data() + implicitCount,
						writtenForThisCall.size() - implicitCount };
					arguments = argumentsInRegisters(call, explicitRegisters, argumentsConsumed);
					recoveredLocally = true;
				}
			}
		}
		if (!recoveredLocally)
			return std::nullopt;
	}
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

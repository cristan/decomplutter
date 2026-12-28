#include "pch.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "DartClass.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "StackParams.h"
#include "TypeArguments.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <ranges>
#include <utility>

namespace {

int implicitArgumentCount(DartFunction& fn) {
	if (fn.Ptr() == dart::Function::null())
		return fn.ArgumentsFromCallers().typeArgumentCount ? 1 : 0;
	const int fromFunction = (int)dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
	// Some stripped internal Function objects report no implicit parameters even
	// though an instance call still passes its receiver in the first CPU slot.
	return fn.IsStatic() ? fromFunction : std::max(1, fromFunction);
}

std::optional<Expression> withName(const std::string& name, std::optional<Expression> argument) {
	if (argument && !name.empty())
		argument->text = name + ": " + argument->text;
	return argument;
}

std::vector<Expression> writtenBeforeFirstUnknown(const std::vector<std::optional<Expression>>& arguments) {
	std::vector<Expression> written;
	for (const auto& argument : arguments) {
		if (!argument)
			break;
		written.push_back(*argument);
	}
	return written;
}

std::optional<CallArguments::PassedArguments> withTypeArguments(DartText typeArguments, const std::vector<std::optional<Expression>>& arguments) {
	CallArguments::PassedArguments passed{ std::move(typeArguments), writtenBeforeFirstUnknown(arguments) };
	return passed.arguments.size() == arguments.size() ? std::optional(std::move(passed)) : std::nullopt;
}

// Source declarations with fixed parameters provide a safe argument count even
// when the AOT FunctionType was stripped.  Keep this fallback CPU-only.  A
// source type that may be passed in an FPU/SIMD register must continue through
// the AOT register evidence path instead of being guessed here.
bool sourceParameterMayUseNonCpuRegister(const SourceClass::MethodParameter& parameter) {
	const auto& type = parameter.type;
	return type.find("double") != std::string::npos || type.find("num") != std::string::npos
		|| type.find("Float32x4") != std::string::npos || type.find("Float64x2") != std::string::npos
		|| type.find("Int32x4") != std::string::npos;
}

}  // namespace

static DartText joined(const std::vector<DartText>& parts, const char* separator) {
	DartText text;
	for (const auto& part : parts)
		if (part != "")
			text += (text == "" ? "" : separator) + part;
	return text;
}

static DartText joined(const std::vector<Expression>& arguments) {
	std::vector<DartText> texts;
	std::ranges::transform(arguments, std::back_inserter(texts), &Expression::text);
	return joined(texts, ", ");
}

// Such as `/* maybe bounds */` for `view.layout(bounds)`, which can compile to the same instructions as `view.layout(bounds, bounds)`.
static DartText commentOn(const std::vector<std::optional<Expression>>& possibleArguments, bool isOrderKnown) {
	const auto written = writtenBeforeFirstUnknown(possibleArguments);
	return joined({ written.empty() ? "" : "/* maybe " + joined(written) + " */",
		written.size() < possibleArguments.size() ? DartText(UnknownPart::Arguments) : isOrderKnown ? "" : "/* order unknown */" }, " ");
}

DartText CallArguments::Text(const std::optional<PassedArguments>& passed) {
	if (!passed)
		return "(" + DartText(UnknownPart::Arguments) + ")";
	return passed->typeArguments + "(" + joined({ joined(passed->arguments), passed->argumentsComment }, ", ") + ")";
}

bool mayHoldDouble(const dart::AbstractType& type) {
	return !type.HasTypeClass() || dart::Type::Handle(dart::Type::Double()).IsSubtypeOf(type, dart::Heap::kNew);
}

std::optional<CallArguments::PassedArguments> CallArguments::DispatchArguments(GdtCallInstr* call, const DispatchedMember& member, Consumed& consumed) {
	const auto& fromCallers = decompilationContext.argumentsOfDispatchCall.at(call->Start());
	Consumed argumentsConsumed;
	DartText typesText, argumentsComment;
	std::vector<std::optional<Expression>> arguments;
	if (const auto described = argumentsInDescriptor(call); described && fromCallers.maxInFpuRegisters == 0) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, 1, argumentsConsumed);
	}
	else if (const auto receiverSlot = code.SlotOfReceiver(call); !described && receiverSlot) {
		for (int slot = *receiverSlot - 1; slot >= 0; --slot)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (!described && fromCallers.maxInCpuRegisters > 0 && !code.HasStackArguments(call)) {
		const auto registers = argumentRegistersOf(call, member);
		const auto certain = registers.certain | std::views::drop(1);
		const auto doubleCount = std::ranges::count_if(certain, &A64::Register::IsDecimal) + std::ranges::count_if(registers.possible, &A64::Register::IsDecimal);
		arguments = argumentsInRegisters(call, certain, argumentsConsumed);
		const auto possibleArguments = argumentsInRegisters(call, registers.possible, argumentsConsumed);
		const bool isOrderKnown = doubleCount == 0 || doubleCount == (int)(arguments.size() + possibleArguments.size());
		argumentsComment = commentOn(possibleArguments, isOrderKnown);
	}
	else {
		return std::nullopt;
	}
	auto written = writtenBeforeFirstUnknown(arguments);
	if (written.size() < arguments.size())
		argumentsComment = UnknownPart::Arguments;
	consumed.merge(argumentsConsumed);
	return PassedArguments{ std::move(typesText), std::move(written), std::move(argumentsComment) };
}

CallArguments::DispatchRegisters CallArguments::argumentRegistersOf(const GdtCallInstr* call, const DispatchedMember& member) const {
	const auto& passed = decompilationContext.argumentsOfDispatchCall.at(call->Start());
	const auto count = decompilationContext.dispatchedMembers.ArgumentCountOf(member, call->Offset());
	DispatchRegisters registers;
	auto& [certain, possible] = registers;
	const auto add = [&](const std::vector<A64::Register>& inOrder, int certainCount) {
		std::ranges::copy(inOrder | std::views::take(certainCount), std::back_inserter(certain));
		std::ranges::copy(inOrder | std::views::drop(certainCount), std::back_inserter(possible));
	};
	add(passed.CpuRegistersWithPossibleLeftovers(), std::max(passed.MinInCpuRegisters(), (int)registersUpToLastWrittenFor(call).size()));
	add(passed.FpuRegisters(), passed.MinInFpuRegisters());
	std::erase_if(possible, [&](A64::Register reg) { return reg.IsDecimal() && holdsReturnedObject(call, reg); });

	const int maxUncertainArguments = count.highest.value_or(-1) - (int)certain.size();
	const bool includesDouble = std::ranges::any_of(possible, &A64::Register::IsDecimal);
	if (maxUncertainArguments == 0 || (maxUncertainArguments > 0 && !includesDouble && maxUncertainArguments < (int)possible.size()))
		possible.resize(maxUncertainArguments);
	if (count.exact == (int)(certain.size() + possible.size()))
		std::ranges::move(std::exchange(possible, {}), std::back_inserter(certain));
	return registers;
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsWithReceiver(DartFunction& target, CallInstr* call, Consumed& consumed) {
	Consumed argumentsConsumed;
	DartText typesText, argumentsComment;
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
		const auto known = target.OnlyReturnedLiteral() ? std::nullopt : argumentRegisters(target, call);
		const auto registers = known.value_or(registersUpToLastWrittenFor(call));
		std::vector<A64::Register> possible;
		for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs | std::views::drop(registers.size())) {
			if (!code.MayHoldValueWrittenSinceCall(A64::Register{ reg }, call->Start(), true))
				break;
			possible.push_back(A64::Register{ reg });
		}
		arguments = argumentsInRegisters(call, registers, argumentsConsumed);
		if (!known && (mayPassDouble(call) || (!target.OnlyReturnedLiteral() && !possible.empty())))
			argumentsComment = UnknownPart::Arguments;
		else if (!known)
			argumentsComment = commentOn(argumentsInRegisters(call, possible, argumentsConsumed), true);
	}
	else {
		return std::nullopt;
	}
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed) {
		passed->argumentsComment = std::move(argumentsComment);
		consumed.merge(argumentsConsumed);
	}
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
	if (described && std::ranges::none_of(described->names, &std::string::empty))
		return std::nullopt;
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
		const auto* sourceMethod = fn.Class().SourceMethod(fn.Name());
		if (sourceMethod != nullptr && sourceMethod->hasFixedParameters && sourceMethod->parameters.empty())
			return std::vector<A64::Register>{};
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
		return implicitCount == 0 && fn.GetAnalyzedData() != nullptr ? stackParams(&fn, decompilationContext).countFromCallers : std::nullopt;
	const int count = code.SlotOfFirstStackArgument(call).value_or(-1) + 1 - implicitCount;
	const auto& sig = signatureOf(fn);
	// The compiler merges functions of equal code, so a call can be meant for one that takes another number of arguments.
	if (!sig.IsNull() && sig.NumParameters() - sig.num_implicit_parameters() != count)
		return std::nullopt;
	return count;
}

void CallArguments::consumeArgumentsDescriptor(ILInstr* call, Consumed& consumed) const {
	if (call == nullptr || call->Kind() == ILInstr::ClosureCall || call->Kind() == ILInstr::DynamicCall)
		return;
	const auto* lastWrite = code.LastWriteOfRegister(A64::Register::R4, call->Start());
	const auto* definition = lastWrite != nullptr ? code.InstructionAt(lastWrite->addr) : nullptr;
	if (definition != nullptr && definition->Kind() == ILInstr::LoadValue
		&& ArgumentsDescriptorIn(definition->GetRegisterLoad().value) != dart::Array::null())
		consumed.instructions.insert(definition->Start());
}

std::optional<CallArguments::DescribedArguments> CallArguments::argumentsInDescriptor(const ILInstr* call) const {
	const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call));
	if (descriptor.IsNull())
		return std::nullopt;
	const dart::ArgumentsDescriptor arguments(descriptor);
	DescribedArguments described{ (int)arguments.TypeArgsLen(), (int)arguments.Count(), (int)arguments.Size(), std::vector<std::string>(arguments.Count()) };
	for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
		described.names[arguments.PositionAt(i)] = dart::String::Handle(arguments.NameAt(i)).ToCString();
	for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs | std::views::take(described.count - described.stackCount))
		described.registers.push_back(A64::Register{ reg });
	return described;
}

// A call's result has one SSA value for r0 and v0. When it's read from a general register, it's an object, not a double.
bool CallArguments::holdsReturnedObject(const ILInstr* call, A64::Register fpuRegister) const {
	const auto held = code.Reaching().furtherRegisterAtCall.find({ call->Start(), (int)fpuRegister });
	return held != code.Reaching().furtherRegisterAtCall.end() && std::ranges::any_of(code.Reaching().useOf, [&](const auto& use) {
		return use.second == held->second && !A64::Register{ (A64::Register::Value)use.first.second }.IsDecimal();
	});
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
		return code.MayHoldValueWrittenSinceCall(reg, call->Start(), std::ranges::any_of(code.Params().params, [&](const FnParamInfo& param) { return param.paramReg == reg; }));
	});
}

std::optional<CallArguments::DescribedArguments> CallArguments::writableDescribedArguments(DartFunction& fn, const ILInstr* call) const {
	const auto& sig = signatureOf(fn);
	auto described = argumentsInDescriptor(call);
	if (!described || !mayPassDouble(call))
		return described;
	const int implicitCount = implicitArgumentCount(fn);
	if (sig.IsNull()) {
		if (fn.ArgumentsFromCallers().maxInFpuRegisters == 0)
			return described;
		const auto registers = ExplicitParameterRegisters(fn);
		if (!registers || (int)registers->size() + implicitCount != described->count - described->stackCount)
			return std::nullopt;
		described->registers.resize(implicitCount);
		described->registers.insert(described->registers.end(), registers->begin(), registers->end());
		return described;
	}
	// A static function's type taken from its tear-off counts the closure as an implicit parameter, which a call doesn't pass.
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
	return registerArgument(call, described.registers[index], consumed);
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
	// A context is never an argument, so the registers after it hold none either, except for doubles.
	const auto context = std::ranges::find_if(registers, [&](A64::Register reg) { return values.IsContext(code.ArgumentIn(call, reg)); });
	for (auto reg = registers.begin(); reg != registers.end(); ++reg)
		if (reg < context || reg->IsDecimal())
			arguments.push_back(registerArgument(call, *reg, consumed));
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

std::vector<std::optional<Expression>> CallArguments::stackArguments(ILInstr* call, int count, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	for (int slot = count - 1; slot >= 0; --slot)
		arguments.push_back(stackArgument(call, slot, consumed));
	return arguments;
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
	if (definition == nullptr || !MayMakeSmi(definition))
		return stackArgument(call, slot, consumed);
	SsaValue* number = code.ValueReadAt(definition->Start(), static_cast<BinaryOpInstr*>(definition)->lhs.reg);
	return number != nullptr ? argumentValue(number, true, consumed) : std::nullopt;
}

bool CallArguments::StoresOwnTypeArgumentsInClosure(const StoreFieldInstr* store, Consumed& consumed) const {
	const auto* object = code.ValueReadAt(store->Start(), store->objReg);
	auto* allocation = object != nullptr ? code.DefinitionOf(object) : nullptr;
	const auto* closure = allocation != nullptr && allocatesClosure(allocation) ? code.ConstantReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg }) : nullptr;
	if (closure == nullptr)
		return false;
	auto* fn = const_cast<DartFnBase*>(static_cast<const VarFunctionObject*>(closure)->fn)->AsFunction();
	return (int32_t)store->offset + dart::kHeapObjectTag == OuterTypeArgumentsOffset(dart::Function::Handle(fn->Ptr()))
		&& HoldsOwnTypeArguments(code, code.ValueReadAt(store->Start(), store->valReg), consumed.instructions);
}

DartText CallArguments::typeArgumentText(const PassedTypeArguments& typeArguments, Consumed& consumed) const {
	Consumed typesConsumed;
	if (auto text = typeArguments.Names(names.WriterOfClassNames(), typesConsumed); text && names.AreNameable(typesConsumed.namedClasses)) {
		consumed.merge(typesConsumed);
		return *text;
	}
	return typeArguments.Comment(values.ObjectValueWriter(), names.WriterOfClassNames(), consumed).value_or(UnknownPart::TypeArguments);
}

DartText CallArguments::typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const {
	if (described.typeArgumentCount == 0)
		return "";
	const auto read = code.ReadOfStackArgument(call, described.stackCount);
	return read ? typeArgumentText({ code, contexts, *read, 0, (size_t)described.typeArgumentCount }, consumed) : UnknownPart::TypeArguments;
}

DartText CallArguments::typeArgumentsInFirstRegister(const ILInstr* call, int count, Consumed& consumed) const {
	const RegisterRead read{ (uint64_t)call->Start(), A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] } };
	return typeArgumentText({ code, contexts, read, 0, (size_t)count }, consumed);
}

DartText CallArguments::typeArgumentsOfNewObject(const PassedTypeArguments& typeArguments, Consumed& consumed) const {
	const auto text = typeArguments.WriteForNewObject(values.ObjectValueWriter(), names.WriterOfClassNames(), consumed);
	return text ? DartText(*text) : UnknownPart::TypeArguments;
}

DartText CallArguments::TypeArgumentsOfConstructedObject(const SsaValue* object, const DartClass& cls, Consumed& consumed) const {
	const auto typeArguments = TypeArgumentsOfObjectAllocatedAt(code, contexts, object->defAddr, cls);
	return typeArguments ? typeArgumentsOfNewObject(*typeArguments, consumed) : "";
}

DartText CallArguments::TypeArgumentsForFactory(const ILInstr* call, const DartClass& cls, Consumed& consumed) const {
	if (cls.NumTypeParameters() == 0)
		return "";
	const size_t first = code.SlotOfTypeArguments(call) ? 0 : cls.FirstTypeParameterIndex();
	const auto read = code.ReadOfFactoryTypeArguments(call);
	return read ? typeArgumentsOfNewObject({ code, contexts, *read, first, cls.NumTypeParameters() }, consumed) : UnknownPart::TypeArguments;
}

bool CallArguments::LacksUsedArguments(DartFunction& fn, CallInstr* call) const {
	const auto* source = fn.GetAnalyzedData() == nullptr ? fn.Class().SourceMethod(fn.Name()) : nullptr;
	if (source == nullptr)
		return false;
	const auto described = argumentsInDescriptor(call);
	std::optional<int> count;
	if (const auto countOnStack = argumentCountIfAllOnStack(fn, call))
		count = *countOnStack - implicitArgumentCount(fn);
	else if (described)
		count = described->count - implicitArgumentCount(fn);
	else if (const auto registers = explicitArgumentRegisters(fn, call))
		count = (int)registers->size();
	else if (const auto stackCount = explicitStackArgumentCount(fn, call))
		count = stackCount;
	else if (!code.HasStackArguments(call))
		count = (int)std::ranges::count_if(fn.ArgumentsFromCallers().PossibleRegisters(), [&](A64::Register reg) {
			return code.MayHoldValueWrittenSinceCall(reg, call->Start(), code.Reaching().registersWithPossibleArguments.contains((int)reg));
		}) - implicitArgumentCount(fn);
	// An optional argument that several calls lack is nearly always one that none of them passes in the source.
	// A call with an arguments descriptor but no type arguments shows that the function still takes its optional arguments itself.
	const bool mayLackOptionalArgument = call->GetFunction()->AsFunction()->DirectCallCount() == 1 && (!described || described->typeArgumentCount != 0);
	return count && (*count < source->usedRequiredParameterCount || (mayLackOptionalArgument && *count < source->usedParameterCount));
}

bool CallArguments::MayPassLeftoverForIgnoredArgument(DartFunction& fn, const ILInstr* call) const {
	const auto registers = fn.GetAnalyzedData() != nullptr ? explicitArgumentRegisters(fn, call) : std::nullopt;
	return registers && std::ranges::any_of(*registers, [&](A64::Register reg) { return !fn.ArgumentsFromCallers().registersMaybeRead.contains((int)reg) && !code.IsWrittenOnlyFor(call, reg); });
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsOf(DartFunction& fn, ILInstr* call, Consumed& consumed) {
	if (fn.ArgumentsFromCallers().hasArgumentInUnknownRegister)
		return std::nullopt;
	Consumed argumentsConsumed;
	consumeArgumentsDescriptor(call, argumentsConsumed);
	DartText typesText;
	std::vector<std::optional<Expression>> arguments;
	const int implicitCount = implicitArgumentCount(fn);
	const auto sourceFixedArguments = [&]() -> std::optional<std::pair<std::vector<std::optional<Expression>>, Consumed>> {
		const auto* sourceMethod = fn.Class().SourceMethod(fn.Name());
		if (sourceMethod == nullptr || sourceMethod->parameters.empty() || sourceMethod->isGeneric || fn.IsStatic()
			|| argumentsInDescriptor(call) != std::nullopt || code.HasStackArguments(call)
			|| std::ranges::any_of(sourceMethod->parameters, [&](const auto& parameter) {
				return parameter.isNamed || sourceParameterMayUseNonCpuRegister(parameter);
			}))
			return std::nullopt;
		Consumed sourceConsumed;
		std::vector<std::optional<Expression>> sourceArguments;
		// R0 is reserved for the return value. Instance receivers start at R1,
		// so the first explicit source parameter is R2.
		const size_t sourceImplicitCount = 2;
		const size_t requiredExplicit = sourceMethod->hasFixedParameters
			? sourceMethod->parameters.size()
			: (size_t)std::ranges::count_if(sourceMethod->parameters, [](const auto& parameter) { return parameter.isRequired; });
		for (size_t index = 0; index < sourceMethod->parameters.size(); ++index) {
			const auto reg = A64::Register{ (A64::Register::Value)(A64::Register::R0 + sourceImplicitCount + (int)index) };
			auto argument = registerArgument(call, reg, sourceConsumed);
			if (!argument)
				argument = values.ObjectAt(call->Start(), reg, sourceConsumed);
			if (!argument && sourceMethod->parameters[index].type.find("int") != std::string::npos)
				if (const auto integer = values.UnboxedIntAt(call->Start(), reg, sourceConsumed))
					argument = Expression{ *integer, kPrimaryPrecedence };
			if (!argument && sourceMethod->parameters[index].type.find("int") != std::string::npos) {
				const auto* constant = code.ConstantReadAt(call->Start(), reg);
				if (constant != nullptr && constant->RawTypeId() == dart::kIntegerCid
					&& static_cast<const VarInteger*>(constant)->intTypeId == VarValue::NativeInt)
					argument = literal(std::to_string(static_cast<const VarInteger*>(constant)->Value()));
			}
			if (!argument && index < requiredExplicit)
				return std::nullopt;
			if (!argument)
				break;
			sourceArguments.push_back(std::move(argument));
		}
		if (sourceArguments.size() < requiredExplicit)
			return std::nullopt;
		return std::pair{ std::move(sourceArguments), std::move(sourceConsumed) };
	};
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
		Consumed candidateConsumed;
		arguments = argumentsInRegisters(call, *registers, candidateConsumed);
		if (std::ranges::all_of(arguments, [](const auto& argument) { return argument.has_value(); }))
			argumentsConsumed.merge(candidateConsumed);
		else if (auto source = sourceFixedArguments()) {
			arguments = std::move(source->first);
			argumentsConsumed.merge(source->second);
		}
	}
	else if (auto source = sourceFixedArguments()) {
		arguments = std::move(source->first);
		argumentsConsumed.merge(source->second);
	}
	else if (const auto slot = code.SlotOfFirstStackArgument(call); slot && fn.ArgumentsFromCallers().CountBeforeStack() != 0 && !mayPassDouble(call)) {
		arguments = argumentsInRegisters(call, fn.ArgumentsFromCallers().PossibleRegisters() | std::views::drop(implicitCount), argumentsConsumed);
		std::ranges::move(stackArguments(call, *slot + 1, argumentsConsumed), std::back_inserter(arguments));
	}
	else if (const auto stackCount = explicitStackArgumentCount(fn, call)) {
		arguments = stackArguments(call, *stackCount, argumentsConsumed);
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
	if (const auto typeArgumentCount = fn.ArgumentsFromCallers().typeArgumentCount)
		typesText = typeArgumentsInFirstRegister(call, *typeArgumentCount, argumentsConsumed);
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

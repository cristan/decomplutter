#include "pch.h"
#include "CallArguments.h"
#include "ArgumentNames.h"
#include "AsmWriter.h"
#include "ClosureLayout.h"
#include "DartNames.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartApp.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "FieldTypes.h"
#include "IntCalculation.h"
#include "StackParams.h"
#include "TypeArguments.h"
#include "UnboxedInts.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <ranges>
#include <utility>

namespace {

int implicitArgumentCount(DartFunction& fn) {
	return fn.HasFunctionObject() ? (int)dart::Function::Handle(fn.Ptr()).NumImplicitParameters() : fn.ArgumentsFromCallers().typeArgumentCount ? 1 : 0;
}

std::optional<Expression> withName(const std::string& name, std::optional<Expression> argument) {
	if (argument && !name.empty()) {
		argument->text = name + ": " + argument->text;
		argument->argumentName = name;
	}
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
		arguments = argumentsInRegisters(call, certain, argumentsConsumed);
		argumentsComment = commentOnPossibleArguments(call, certain, withoutContexts(call, registers.possible), argumentsConsumed);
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

DartText CallArguments::commentOnPossibleArguments(ILInstr* call, std::span<const A64::Register> certain, std::span<const A64::Register> possible, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	std::vector<A64::Register> callerRegisters;
	for (const auto reg : possible) {
		auto argument = registerArgument(call, reg, consumed);
		const auto writers = code.LastWritersOf(reg, call->Start());
		if (argument || writers != std::set<ILInstr*>{ nullptr }) {
			const bool isReturned = std::ranges::all_of(writers, [&](ILInstr* writer) { return writer != nullptr && code.MayReturnDoubleIn(reg, writer); });
			arguments.push_back(!argument && isReturned ? literal(kReturnedDouble) : std::move(argument));
			callerRegisters.clear();
			continue;
		}
		if (!callerRegisters.empty() && (int)reg == (int)callerRegisters.back() + 1)
			arguments.pop_back();
		else
			callerRegisters.clear();
		callerRegisters.push_back(reg);
		arguments.push_back(literal(CallerRegisterName(callerRegisters.front()) + (callerRegisters.size() > 1 ? " to " + CallerRegisterName(reg) : "")));
	}
	const auto doubleCount = std::ranges::count_if(certain, &A64::Register::IsDecimal) + std::ranges::count_if(possible, &A64::Register::IsDecimal);
	return commentOn(arguments, doubleCount == 0 || doubleCount == (int)(certain.size() + possible.size()));
}

CallArguments::DispatchRegisters CallArguments::argumentRegistersOf(const GdtCallInstr* call, const DispatchedMember& member) const {
	const auto& passed = decompilationContext.argumentsOfDispatchCall.at(call->Start());
	const auto* sdkMember = decompilationContext.SdkMemberCalledBy(call);
	const auto count = sdkMember != nullptr ? sdkMember->argumentCount : decompilationContext.dispatchedMembers.ArgumentCountOf(member, call->Offset());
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

std::optional<std::vector<A64::Register>> CallArguments::registersOfSourceParameters(DartFunction& fn, const ILInstr* call, const SourceClass::Method& method) const {
	const auto& fromCallers = fn.ArgumentsFromCallers();
	const int implicitCount = implicitArgumentCount(fn);
	const auto doubleCount = (int)std::ranges::count(method.parameters, "double", &SourceClass::MethodParameter::type);
	if (!method.hasFixedParameters || doubleCount == 0 || !fromCallers.AreCountsKnown() || fromCallers.maxInFpuRegisters != doubleCount
		|| fromCallers.maxInCpuRegisters != implicitCount + (int)method.parameters.size() - doubleCount || code.HasStackArguments(call) || !PossibleFurtherArgumentRegisters(fn).empty())
		return std::nullopt;
	const auto inCpuRegisters = fromCallers.CpuRegistersWithPossibleLeftovers();
	const auto inFpuRegisters = fromCallers.FpuRegisters();
	auto nextCpu = inCpuRegisters.begin() + implicitCount;
	auto nextFpu = inFpuRegisters.begin();
	std::vector<A64::Register> registers;
	for (const auto& parameter : method.parameters)
		registers.push_back(parameter.type == "double" ? *nextFpu++ : *nextCpu++);
	return registers;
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
		if (argumentRegisters(fn, call))
			return ExplicitParameterRegisters(fn);
		return sourceMethod != nullptr ? registersOfSourceParameters(fn, call, *sourceMethod) : std::nullopt;
	}
	if (sig.IsGeneric() || sig.NumOptionalParameters() != 0)
		return std::nullopt;
	if (sig.NumParameters() == sig.num_implicit_parameters())
		return std::vector<A64::Register>{};
	const auto& fromCallers = fn.ArgumentsFromCallers();
	const int implicitCount = implicitArgumentCount(fn);
	std::vector<bool> mayBeInFpuRegister(implicitCount, false);
	for (int i = sig.num_implicit_parameters(); i < sig.NumParameters(); ++i)
		mayBeInFpuRegister.push_back(fromCallers.maxInFpuRegisters != 0 && mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i))));
	const auto countInFpuRegisters = std::ranges::count(mayBeInFpuRegister, true);
	const int argumentCount = sig.NumParameters() - sig.num_implicit_parameters() + implicitCount;
	std::vector<A64::Register> registers;
	if (analyzed != nullptr)
		registers = analyzed->params.ArgumentRegisters();
	else if (fromCallers.AreCountsKnown())
		registers = fromCallers.PossibleRegisters();
	else if (countInFpuRegisters == 0 && !code.HasStackArguments(call))
		for (int i = 0; i < argumentCount && i < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs); ++i)
			registers.push_back(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[i] });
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
	const auto held = code.Reaching().possiblyReadRegisterAt.find({ call->Start(), (int)fpuRegister });
	return held != code.Reaching().possiblyReadRegisterAt.end() && std::ranges::any_of(code.Reaching().useOf, [&](const auto& use) {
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
		if (mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i - implicitCount + sig.num_implicit_parameters()))))
			return std::nullopt;
	return described;
}

std::optional<Expression> CallArguments::describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed) {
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

std::vector<std::optional<Expression>> CallArguments::describedArguments(ILInstr* call, const DescribedArguments& described, int firstIndex, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	for (int i = firstIndex; i < described.count; ++i)
		arguments.push_back(withName(described.names[i], describedArgument(call, described, i, consumed)));
	return arguments;
}

// A context is never an argument, so the registers after it hold none either, except for doubles.
std::vector<A64::Register> CallArguments::withoutContexts(const ILInstr* call, std::span<const A64::Register> registers) const {
	const auto context = std::ranges::find_if(registers, [&](A64::Register reg) { return contexts.IsContext(code.ArgumentIn(call, reg)); });
	std::vector<A64::Register> withArgument(registers.begin(), context);
	std::copy_if(context, registers.end(), std::back_inserter(withArgument), [](A64::Register reg) { return reg.IsDecimal(); });
	return withArgument;
}

std::vector<std::optional<Expression>> CallArguments::argumentsInRegisters(ILInstr* call, std::span<const A64::Register> registers, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	for (const auto reg : withoutContexts(call, registers))
		arguments.push_back(registerArgument(call, reg, consumed));
	return arguments;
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
	const auto number = Immediate(code.LoadedConstant(value));
	if (!number)
		return std::nullopt;
	const bool mayBeTagged = CanBeTaggedSmi(*number);
	if ((mayBeTagged && *number != 0 && !holdsUnboxedInt) || (!mayBeTagged && holdsUnboxedInt == false))
		return std::nullopt;
	return literal(std::to_string(holdsUnboxedInt == false ? *number >> dart::kSmiTagSize : *number));
}

std::optional<Expression> CallArguments::registerArgument(ILInstr* call, A64::Register reg, Consumed& consumed) {
	SsaValue* value = code.ArgumentIn(call, reg);
	const auto membersCalledBy = [&](const GdtCallInstr* dispatchCall) { return values.Types().MembersCalledBy(dispatchCall); };
	return value != nullptr ? argumentValue(value, EvidenceOfArgument(call, (int)reg, membersCalledBy, decompilationContext).IsUnboxed(), consumed) : std::nullopt;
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
	const auto* closure = allocation != nullptr ? code.FunctionOfClosure(allocation) : nullptr;
	if (closure == nullptr)
		return false;
	auto* fn = const_cast<DartFnBase*>(closure->fn)->AsFunction();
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
	// The calls of a superclass's constructor can all come from one `super(…)`.
	const auto* createdClass = code.ClassOfObjectConstructedBy(call);
	const bool isSuperConstructorCall = createdClass != nullptr && fn.IsGenerativeConstructor() && createdClass != &fn.Class();
	const bool mayLackOptionalArgument = (call->GetFunction()->AsFunction()->DirectCallCount() == 1 || isSuperConstructorCall) && (!described || described->typeArgumentCount != 0);
	return count && (*count < source->usedRequiredParameterCount || (mayLackOptionalArgument && *count < source->usedParameterCount));
}

DartFunction* CallArguments::FunctionUsingMoreArguments(GdtCallInstr* call, const DispatchedMember& member) const {
	const auto& methods = code.App().DispatchTable().TargetsAt(call->Offset()).methods;
	const auto called = methods.find(member);
	// With an arguments descriptor, the function sets the arguments that the call lacks to their defaults.
	if (called == methods.end() || argumentsInDescriptor(call))
		return nullptr;
	const auto registers = argumentRegistersOf(call, member);
	const int count = code.SlotOfReceiver(call).value_or((int)(registers.certain.size() + registers.possible.size()) - 1);
	for (const auto methodPtr : called->second) {
		const auto& method = dart::Function::Handle(methodPtr);
		const auto* source = code.App().GetClass(method.Owner().untag()->id())->SourceMethod(member.name);
		auto* fn = source != nullptr && count < source->usedParameterCount ? code.App().FunctionOf(method) : nullptr;
		if (fn != nullptr && !fn->IsStub() && fn->AsFunction()->GetAnalyzedData() == nullptr)
			return fn->AsFunction();
	}
	return nullptr;
}

bool CallArguments::MayPassLeftoverForIgnoredArgument(DartFunction& fn, const ILInstr* call) const {
	const auto registers = fn.GetAnalyzedData() != nullptr ? explicitArgumentRegisters(fn, call) : std::nullopt;
	return registers && std::ranges::any_of(*registers, [&](A64::Register reg) { return !fn.ArgumentsFromCallers().registersMaybeRead.contains((int)reg) && !code.IsWrittenOnlyFor(call, reg); });
}

std::vector<std::string> CallArguments::sourceNamesOf(ILInstr* call, std::span<const A64::Register> registers, std::span<const int> stackSlots) const {
	const auto* called = calledFunction(call);
	const auto* method = called != nullptr ? sourceOfFunctionWithNamedParameters(*called) : nullptr;
	if (method == nullptr)
		return {};
	std::vector<PassedArgument> arguments;
	const auto addArgument = [&](std::set<const DartClass*> knownTypes, SsaValue* value) {
		if (const auto* cls = value != nullptr ? values.Types().ClassOfArgument(value) : nullptr)
			knownTypes.insert(cls);
		arguments.push_back({ std::move(knownTypes) });
	};
	const auto& fieldsReached = called->FieldsReachedByArguments();
	for (const auto reg : registers) {
		if (reg.IsDecimal())
			arguments.push_back({ { code.App().GetClass(dart::kDoubleCid) } });
		else
			addArgument(called->TypesPassedIn({ false, (int)reg }), code.ArgumentIn(call, reg));
		if (const auto reached = fieldsReached.find((int)reg); reached != fieldsReached.end())
			arguments.back().reachedFields = reached->second;
	}
	for (const int slot : stackSlots)
		addArgument(called->TypesPassedIn({ true, *code.SlotOfFirstStackArgument(call) - slot }), valueInStackSlot(call, slot));
	return namesOfPositionalArguments(*method, arguments).value_or(std::vector<std::string>{});
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsOf(DartFunction& fn, ILInstr* call, Consumed& consumed) {
	if (fn.ArgumentsFromCallers().hasArgumentInUnknownRegister)
		return std::nullopt;
	Consumed argumentsConsumed;
	DartText typesText;
	std::vector<std::optional<Expression>> arguments;
	std::vector<A64::Register> unnamedInRegisters;
	std::vector<int> unnamedInSlots;
	const auto addSlots = [&](int count) {
		for (int slot = count - 1; slot >= 0; --slot)
			unnamedInSlots.push_back(slot);
	};
	const int implicitCount = implicitArgumentCount(fn);
	if (const auto count = argumentCountIfAllOnStack(fn, call)) {
		addSlots(*count - implicitCount);
		for (const int slot : unnamedInSlots)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (const auto described = writableDescribedArguments(fn, call)) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, implicitCount, argumentsConsumed);
		for (int i = implicitCount; i < described->count && described->names[i].empty(); ++i) {
			if (i < described->count - described->stackCount)
				unnamedInRegisters.push_back(described->registers[i]);
			else
				unnamedInSlots.push_back(described->count - 1 - i);
		}
	}
	else if (const auto registers = explicitArgumentRegisters(fn, call)) {
		unnamedInRegisters = *registers;
		arguments = argumentsInRegisters(call, *registers, argumentsConsumed);
	}
	else if (const auto slot = code.SlotOfFirstStackArgument(call); slot && fn.ArgumentsFromCallers().CountBeforeStack() != 0 && !mayPassDouble(call)) {
		const auto registersBeforeStack = fn.ArgumentsFromCallers().PossibleRegisters();
		unnamedInRegisters.assign(registersBeforeStack.begin() + implicitCount, registersBeforeStack.end());
		arguments = argumentsInRegisters(call, unnamedInRegisters, argumentsConsumed);
		addSlots(*slot + 1);
		std::ranges::move(stackArguments(call, *slot + 1, argumentsConsumed), std::back_inserter(arguments));
	}
	else if (const auto stackCount = explicitStackArgumentCount(fn, call)) {
		addSlots(*stackCount);
		arguments = stackArguments(call, *stackCount, argumentsConsumed);
	}
	else {
		return std::nullopt;
	}
	if (std::ranges::all_of(arguments, [](const auto& argument) { return argument.has_value(); }) && arguments.size() >= unnamedInRegisters.size() + unnamedInSlots.size()) {
		const auto sourceNames = sourceNamesOf(call, unnamedInRegisters, unnamedInSlots);
		for (size_t i = 0; i < sourceNames.size(); ++i)
			arguments[i] = withName(sourceNames[i], std::move(arguments[i]));
	}
	if (const auto typeArgumentCount = fn.ArgumentsFromCallers().typeArgumentCount)
		typesText = typeArgumentsInFirstRegister(call, *typeArgumentCount, argumentsConsumed);
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

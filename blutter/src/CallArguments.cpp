#include "pch.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "StackParams.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <ranges>

namespace {

int implicitArgumentCount(DartFunction& fn) {
	return fn.Ptr() == dart::Function::null() ? (fn.ArgumentsFromCallers().typeArgumentCount ? 1 : 0) : (int)dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
}

std::optional<Expression> withName(const std::string& name, std::optional<Expression> argument) {
	if (argument && !name.empty())
		argument->text = name + ": " + argument->text;
	return argument;
}

std::optional<CallArguments::PassedArguments> withTypeArguments(DartText typeArguments, const std::vector<std::optional<Expression>>& arguments) {
	CallArguments::PassedArguments passed{ std::move(typeArguments) };
	for (const auto& argument : arguments) {
		if (!argument)
			return std::nullopt;
		passed.arguments.push_back(*argument);
	}
	return passed;
}

}  // namespace

static DartText joined(const std::vector<Expression>& arguments) {
	DartText text;
	for (const auto& argument : arguments)
		text += (text == "" ? "" : ", ") + argument.text;
	return text;
}

// Such as `/* maybe bounds */` for `view.layout(bounds)`, which can compile to the same instructions as `view.layout(bounds, bounds)`.
static std::optional<Expression> commentWith(const std::vector<std::optional<Expression>>& possibleLeftovers) {
	const auto passed = withTypeArguments("", possibleLeftovers);
	return passed ? std::optional(Expression{ "/* maybe " + joined(passed->arguments) + " */", kPrimaryPrecedence }) : std::nullopt;
}

bool CallArguments::PassedArguments::EndsWithUnknownArguments() const {
	return !arguments.empty() && arguments.back().text == DartText(UnknownPart::Arguments);
}

DartText CallArguments::Text(const std::optional<PassedArguments>& passed) {
	return passed ? passed->typeArguments + "(" + joined(passed->arguments) + ")" : "(" + DartText(UnknownPart::Arguments) + ")";
}

bool mayHoldDouble(const dart::AbstractType& type) {
	return !type.HasTypeClass() || dart::Type::Handle(dart::Type::Double()).IsSubtypeOf(type, dart::Heap::kNew);
}

std::optional<CallArguments::PassedArguments> CallArguments::DispatchArguments(GdtCallInstr* call, Consumed& consumed) {
	const auto& fromCallers = decompilationContext.argumentsOfDispatchCall.at(call->Start());
	const auto registers = fromCallers.KnownRegisters();
	Consumed argumentsConsumed;
	DartText typesText;
	std::vector<std::optional<Expression>> arguments;
	if (const auto described = argumentsInDescriptor(call); described && fromCallers.maxInFpuRegisters == 0) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, 1, argumentsConsumed);
	}
	else if (const auto receiverSlot = code.SlotOfReceiver(call); !described && receiverSlot) {
		for (int slot = *receiverSlot - 1; slot >= 0; --slot)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (!described && (registers || !mayPassDouble(call)) && !code.HasStackArguments(call)) {
		arguments = argumentsInRegisters(call, registers.value_or(registersUpToLastWrittenFor(call)) | std::views::drop(1), argumentsConsumed);
		if (!registers)
			arguments.push_back(Expression{ UnknownPart::Arguments, kPrimaryPrecedence });
		else if (const auto leftovers = possibleLeftovers(call, fromCallers, argumentsConsumed); !leftovers.empty())
			arguments.push_back(commentWith(leftovers));
	}
	else {
		return std::nullopt;
	}
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

std::vector<std::optional<Expression>> CallArguments::possibleLeftovers(GdtCallInstr* call, const ArgumentsInRegisters& passed, Consumed& consumed) {
	std::vector<A64::Register> registers;
	for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs | std::views::drop(passed.maxInCpuRegisters) | std::views::take(passed.possibleLeftoverCount))
		registers.push_back(A64::Register{ reg });
	return argumentsInRegisters(call, registers, consumed);
}

std::optional<CallArguments::PassedArguments> CallArguments::ArgumentsWithReceiver(DartFunction& target, CallInstr* call, Consumed& consumed) {
	Consumed argumentsConsumed;
	DartText typesText;
	std::vector<std::optional<Expression>> arguments;
	if (const auto described = argumentsInDescriptor(call); described && !mayPassDouble(call)) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, 0, argumentsConsumed);
	}
	else if (!described && !code.HasStackArguments(call)) {
		const auto known = target.OnlyReturnedLiteral() ? std::nullopt : argumentRegisters(target, call);
		const auto registers = known.value_or(registersUpToLastWrittenFor(call));
		const auto nextRegister = dart::DartCallingConvention::kCpuRegistersForArgs | std::views::drop(registers.size()) | std::views::take(1);
		arguments = argumentsInRegisters(call, registers, argumentsConsumed);
		if (!known && (mayPassDouble(call) || std::ranges::any_of(nextRegister, [&](auto reg) { return code.MayHoldValueWrittenSinceCall(A64::Register{ reg }, call->Start(), true); })))
			arguments.push_back(Expression{ UnknownPart::Arguments, kPrimaryPrecedence });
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

std::vector<std::optional<Expression>> CallArguments::argumentsInRegisters(ILInstr* call, std::span<const A64::Register> registers, Consumed& consumed) {
	std::vector<std::optional<Expression>> arguments;
	for (const auto reg : registers) {
		// A context is never an argument, so the registers after it hold none either.
		if (values.IsContext(code.ArgumentIn(call, reg)))
			break;
		arguments.push_back(registerArgument(call, reg, consumed));
	}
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
	SsaValue* value = code.ArgumentIn(call, reg);
	auto* callee = call->Kind() == ILInstr::Call ? static_cast<CallInstr*>(call)->GetFunction() : nullptr;
	return value != nullptr ? argumentValue(value, callee != nullptr ? callee->AsFunction()->ArgumentsFromCallers().HoldsUnboxedInt(reg) : std::nullopt, consumed) : std::nullopt;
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
		&& values.IsOwnTypeArguments(code.ValueReadAt(store->Start(), store->valReg), consumed);
}

std::optional<std::string> CallArguments::instantiatedTypeArguments(const SsaValue* value, int count, Consumed& consumed) const {
	auto* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	auto* stub = definition != nullptr && definition->Kind() == ILInstr::Call ? static_cast<CallInstr*>(definition)->GetFunction() : nullptr;
	Consumed typesConsumed;
	if (stub == nullptr || !stub->IsStub() || !stub->Name().starts_with("InstantiateTypeArguments")
		|| !values.IsOwnTypeArguments(code.ValueReadAt(definition->Start(), A64::Register{ dart::InstantiationABI::kFunctionTypeArgumentsReg }), typesConsumed))
		return std::nullopt;
	auto text = constantTypeArguments(code.ConstantReadAt(definition->Start(), A64::Register{ dart::InstantiationABI::kUninstantiatedTypeArgumentsReg }), count, typesConsumed, code.Params().typeArguments->parameterNames);
	if (text) {
		typesConsumed.instructions.insert(definition->Start());
		consumed.merge(typesConsumed);
	}
	return text;
}

std::optional<std::string> CallArguments::constantTypeArguments(const VarValue* typeArguments, int count, Consumed& consumed, const std::vector<std::string>& functionTypeParameterNames) const {
	Consumed typesConsumed;
	auto text = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, count, names.WriterOfClassNames(), typesConsumed, 0, functionTypeParameterNames) : std::nullopt;
	if (!text || !names.AreNameable(typesConsumed.namedClasses))
		return std::nullopt;
	consumed.merge(typesConsumed);
	return text;
}

DartText CallArguments::typeArgumentPart(const ILInstr* call, const DescribedArguments& described, Consumed& consumed) const {
	if (described.typeArgumentCount == 0)
		return "";
	const auto* passed = code.Reaching().stackArgumentAtCall.contains({ call->Start(), described.stackCount }) ? valueInStackSlot(call, described.stackCount) : nullptr;
	if (const auto own = values.OwnTypeArguments(passed, described.typeArgumentCount, consumed))
		return *own;
	if (const auto instantiated = instantiatedTypeArguments(passed, described.typeArgumentCount, consumed))
		return *instantiated;
	const auto constant = constantTypeArguments(code.StackArgumentConstant(call, described.stackCount), described.typeArgumentCount, consumed);
	return constant ? *constant : DartText(UnknownPart::TypeArguments);
}

DartText CallArguments::typeArgumentsInFirstRegister(ILInstr* call, int count, Consumed& consumed) {
	const A64::Register reg{ dart::DartCallingConvention::kCpuRegistersForArgs[0] };
	SsaValue* value = code.ArgumentIn(call, reg);
	if (const auto own = values.OwnTypeArguments(value, count, consumed))
		return *own;
	if (const auto instantiated = instantiatedTypeArguments(value, count, consumed))
		return *instantiated;
	if (const auto constant = constantTypeArguments(code.ConstantReadAt(call->Start(), reg), count, consumed))
		return *constant;
	const auto object = value != nullptr ? values.ObjectValue(value, consumed) : std::nullopt;
	return object ? "/* <" + object->text + "> */" : DartText(UnknownPart::TypeArguments);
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
	DartText typesText;
	std::vector<std::optional<Expression>> arguments;
	const int implicitCount = implicitArgumentCount(fn);
	if (const auto count = argumentCountIfAllOnStack(fn, call)) {
		for (int slot = *count - implicitCount - 1; slot >= 0; --slot)
			arguments.push_back(StackObject(call, slot, argumentsConsumed));
	}
	else if (const auto described = writableDescribedArguments(fn, call)) {
		typesText = typeArgumentPart(call, *described, argumentsConsumed);
		arguments = describedArguments(call, *described, implicitCount, argumentsConsumed);
	}
	else if (const auto registers = explicitArgumentRegisters(fn, call)) {
		arguments = argumentsInRegisters(call, *registers, argumentsConsumed);
	}
	else if (const auto slot = code.SlotOfFirstStackArgument(call); slot && fn.ArgumentsFromCallers().CountBeforeStack() != 0 && !mayPassDouble(call)) {
		arguments = argumentsInRegisters(call, fn.ArgumentsFromCallers().PossibleRegisters() | std::views::drop(implicitCount), argumentsConsumed);
		std::ranges::move(stackArguments(call, *slot + 1, argumentsConsumed), std::back_inserter(arguments));
	}
	else if (const auto stackCount = explicitStackArgumentCount(fn, call)) {
		arguments = stackArguments(call, *stackCount, argumentsConsumed);
	}
	else {
		return std::nullopt;
	}
	if (const auto typeArgumentCount = fn.ArgumentsFromCallers().typeArgumentCount)
		typesText = typeArgumentsInFirstRegister(call, *typeArgumentCount, argumentsConsumed);
	auto passed = withTypeArguments(std::move(typesText), arguments);
	if (passed)
		consumed.merge(argumentsConsumed);
	return passed;
}

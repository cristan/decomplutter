#include "pch.h"
#include "CallWriter.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <format>

namespace {

bool mayTakeArguments(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
	const auto& func = dart::Function::Handle(target.method);
	if (func.IsGetterFunction() || func.IsImplicitGetterFunction() || func.IsSetterFunction() || func.IsImplicitSetterFunction())
		return false;
	const auto& withType = dart::Function::Handle(functionWithType(func));
	return withType.signature() == dart::FunctionType::null() || withType.AreValidArguments(arguments, nullptr);
}

// A call passes an arguments descriptor only through a selector with a generic method or one with optional parameters,
// and type arguments only to a generic one.
bool mayHaveOptionalOrTypeParameters(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
	const auto& withType = dart::Function::Handle(functionWithType(dart::Function::Handle(target.method)));
	if (withType.signature() == dart::FunctionType::null())
		return true;
	return arguments.TypeArgsLen() != 0 ? withType.IsGeneric() : withType.IsGeneric() || withType.HasOptionalParameters();
}

// An offset can hold the methods of unrelated selectors, such as String.contains and LocalSend's runFix.
// The methods of one selector have one name, but one of them can have optional parameters that another doesn't.
const DispatchTarget* targetTakingArguments(const std::vector<DispatchTarget>& targets, const dart::ArgumentsDescriptor& arguments) {
	std::set<std::string> takingNames, namesWithDescriptor;
	for (const auto& target : targets) {
		const bool takes = mayTakeArguments(target, arguments);
		const bool withDescriptor = mayHaveOptionalOrTypeParameters(target, arguments);
		if (target.name.empty()) {
			if (takes && withDescriptor)
				return nullptr;
			continue;
		}
		if (takes)
			takingNames.insert(target.name);
		if (withDescriptor)
			namesWithDescriptor.insert(target.name);
	}
	std::erase_if(takingNames, [&](const std::string& name) { return !namesWithDescriptor.contains(name); });
	if (takingNames.size() != 1)
		return nullptr;
	// Arguments are written for the parameters of the function blutter registered for the code, which must be the method itself.
	const auto writable = std::ranges::find_if(targets, [&](const DispatchTarget& target) {
		return target.name == *takingNames.begin() && target.registeredFunction != nullptr && target.registeredFunction->Ptr() == target.method && mayTakeArguments(target, arguments);
	});
	return writable != targets.end() ? &*writable : nullptr;
}

bool isComparedWithNull(const FunctionInstructions& code, const SsaValue* value) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		auto* compare = il->Kind() == ILInstr::Compare ? static_cast<CompareInstr*>(il.get()) : nullptr;
		return compare != nullptr && compare->op == CompareInstr::Op::Cmp && compare->rhs.IsNull() && code.ValueReadAt(compare->Start(), compare->lhs.reg) == value;
	});
}

}  // namespace

std::optional<DartCall> CallWriter::StaticCall(CallInstr* call, Consumed& consumed) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return std::nullopt;
	auto* fn = static_cast<DartFunction*>(call->GetFunction());
	const auto writeArguments = [&] { return arguments.ArgumentPart(*fn, call, consumed); };
	if (fn->Name() == "__unknown_function__")
		return DartCall{ std::format("fn_{:#x}", fn->Address()) + writeArguments(), nullptr, fn };
	const auto& func = dart::Function::Handle(fn->Ptr());
	if (func.IsFactory())
		return constructorCall(*fn, call, code.ConstantReadAt(call->Start(), A64::Register::R1), consumed);
	const bool isGetter = func.IsGetterFunction();
	if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || !func.is_static())
		return std::nullopt;
	if (func.is_extension_member())
		return isGetter ? std::nullopt : extensionMemberCall(*fn, call, consumed);
	const auto& cls = fn->Class();
	if (!Util::IsDartIdentifier(fn->Name()) || (!cls.IsTopClass() && !Util::IsDartIdentifier(cls.Name())))
		return std::nullopt;
	const auto nameAndArguments = isGetter ? DartText(fn->Name()) : fn->Name() + writeArguments();
	if (cls.IsTopClass())
		return DartCall{ nameAndArguments, nullptr, fn };
	return DartCall{ names.ClassName(cls, consumed) + "." + nameAndArguments, &cls };
}

std::optional<DartCall> CallWriter::GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed) {
	return constructorCall(*call->GetFunction()->AsFunction(), call, code.ConstantReadAt(object->defAddr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }), consumed);
}

std::optional<DartCall> CallWriter::InstanceCall(CallInstr* call, Consumed& consumed) {
	auto* callee = call->GetFunction();
	if (callee == nullptr || callee->IsStub())
		return std::nullopt;
	auto* fn = static_cast<DartFunction*>(callee);
	const auto& func = dart::Function::Handle(fn->Ptr());
	const bool isGetter = func.IsGetterFunction();
	if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || func.is_static() || func.is_extension_member() || !Util::IsDartIdentifier(fn->Name()))
		return std::nullopt;
	// A call that passes an arguments descriptor to a getter is meant for another function, whose equal code the compiler merged with the getter's.
	if (isGetter && arguments.ArgumentsDescriptor(call) != dart::Array::null())
		return std::nullopt;
	// A function that wasn't analyzed is of a library with a dart: URL or of Flutter, which dart/ doesn't write, so a call can't name a private one.
	if (fn->GetAnalyzedData() == nullptr && fn->Name().starts_with('_'))
		return std::nullopt;
	Consumed receiverConsumed;
	auto receiver = arguments.InstanceReceiver(*fn, call, receiverConsumed);
	if (!receiver)
		return std::nullopt;
	const auto argumentText = isGetter ? DartText() : arguments.ArgumentPart(*fn, call, consumed);
	consumed.merge(receiverConsumed);
	if (thisClass != nullptr && receiver->expression.text == DartText("this") && thisClass->Overrides(*fn))
		receiver->expression.text = "super";
	const auto field = receiver->value != nullptr ? droppedFieldOfThis(receiver->value) : std::nullopt;
	const auto& calleeClass = fn->Class();
	if (field && Util::IsDartIdentifier(calleeClass.Name()) && names.IsNameable(calleeClass) && (&calleeClass.Library() == &thisClass->Library() || calleeClass.NameInOtherLibraries() == calleeClass.Name()))
		consumed.fieldValueClasses.insert({ thisClass, *field, &calleeClass, isComparedWithNull(code, receiver->value) });
	return DartCall{ operandText(receiver->expression, kPrimaryPrecedence) + "." + fn->Name() + argumentText };
}

std::optional<CallWriter::DispatchCallText> CallWriter::DispatchCall(GdtCallInstr* call, Consumed& consumed) {
	SsaValue* classId = code.ValueReadAt(call->Start(), A64::Register::R0);
	if (classId->kind != SsaValue::Def)
		return std::nullopt;
	auto* load = code.InstructionOfKindAt<LoadClassIdInstr>(classId->defAddr, ILInstr::LoadClassId);
	if (load == nullptr || (int)load->cidReg != classId->var.reg)
		return std::nullopt;
	const auto receiver = values.ObjectAt(load->Start(), load->objReg, consumed);
	if (!receiver)
		return std::nullopt;
	if (const auto& descriptor = dart::Array::Handle(arguments.ArgumentsDescriptor(call)); !descriptor.IsNull()) {
		const auto targets = dispatchTargetsAt(call->Offset());
		const auto* target = targets ? targetTakingArguments(*targets, dart::ArgumentsDescriptor(descriptor)) : nullptr;
		const auto argumentText = target != nullptr ? arguments.DescribedArgumentPart(*target->registeredFunction, call, consumed) : std::nullopt;
		if (!argumentText)
			return std::nullopt;
		return DispatchCallText{ operandText(*receiver, kPrimaryPrecedence) + "." + target->name + *argumentText, target->name };
	}
	const auto name = getterOrOperatorNameOfSelector.find(call->Offset());
	if (name == getterOrOperatorNameOfSelector.end())
		return std::nullopt;
	if (Util::IsDartIdentifier(name->second))
		return DispatchCallText{ operandText(*receiver, kPrimaryPrecedence) + "." + name->second, name->second };
	const auto binaryOperator = kBinaryOperators.find(name->second);
	const auto& reaching = code.Reaching();
	const auto argumentStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
	if (binaryOperator == kBinaryOperators.end() || argumentStore == reaching.stackArgumentAtCall.end())
		return std::nullopt;
	SsaValue* argument = code.ValueReadAt(argumentStore->second.first, A64::Register::Value{ argumentStore->second.second });
	if (argument == nullptr)
		return std::nullopt;
	const auto operand = values.ObjectValue(argument, consumed);
	if (!operand)
		return std::nullopt;
	const int operandPrecedence = binaryOperator->second.precedence + 1;
	return DispatchCallText{ operandText(*receiver, operandPrecedence) + " " + name->second + " " + operandText(*operand, operandPrecedence), name->second };
}

std::optional<DartText> CallWriter::CallResult(SsaValue* value, Consumed& consumed) {
	if (value->kind != SsaValue::Def || value->var.reg != 0)
		return std::nullopt;
	auto* call = code.InstructionOfKindAt<CallInstr>(value->defAddr, ILInstr::Call);
	if (call == nullptr || order.UseAddrs(value).size() != 1)
		return std::nullopt;
	Consumed callConsumed;
	const auto instanceCall = InstanceCall(call, callConsumed);
	if (!instanceCall || HasUnknownArguments(instanceCall->text))
		return std::nullopt;
	consumed.merge(callConsumed);
	consumed.instructions.insert(call->Start());
	return instanceCall->text;
}

// Returns the Dart of a call to a member of an extension as dart/ declares it:
// a getter of the receiver, such as `ContextRefExt(arg0).ref`, or a static method that takes the receiver first, such as `FilePathStringExt.guessFileType(arg0)`.
// A function that wasn't analyzed is of a library that dart/ doesn't write, such as dart:core's EnumByName, whose members aren't declared that way.
std::optional<DartCall> CallWriter::extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	if (fn.GetAnalyzedData() == nullptr)
		return std::nullopt;
	const auto member = extensionMember(fn.Name());
	if (!member || !Util::IsDartIdentifier(member->extension) || !Util::IsDartIdentifier(member->name))
		return std::nullopt;
	if (names.IsPrivateToOtherLibrary(member->extension, fn.Class().Library()) || names.IsPrivateToOtherLibrary(member->name, fn.Class().Library()))
		return std::nullopt;
	if (!isDeclaredAsExtensionGetter(fn))
		return DartCall{ .text = member->extension + "." + member->name + arguments.ArgumentPart(fn, call, consumed), .namedFunction = &fn };
	const auto receiver = arguments.ExtensionGetterReceiver(call, consumed);
	if (!receiver)
		return std::nullopt;
	return DartCall{ .text = member->extension + "(" + receiver->text + ")." + member->name, .namedFunction = &fn };
}

// Returns the Dart of a call of a constructor, such as `UnwatchManager(this)` or `List<WindowListener>.from(arg0)`.
// typeArguments is the constant with the type arguments of the object, or null when they aren't constant.
// A private constructor of the SDK is written as the public factory that only calls it, such as `RegExp(...)` for `_RegExp(...)`.
std::optional<DartCall> CallWriter::constructorCall(DartFunction& fn, CallInstr* call, const VarValue* typeArguments, Consumed& consumed) {
	const auto& objectCls = fn.Class();
	const auto& publicFactory = fn.PublicFactoryCallingIt();
	const auto& cls = publicFactory ? *publicFactory->cls : objectCls;
	const auto constructorName = publicFactory ? publicFactory->name : fn.Name().substr(std::min(objectCls.Name().size() + 1, fn.Name().size()));
	if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || names.IsPrivateToOtherLibrary(constructorName, cls.Library()))
		return std::nullopt;
	std::string typesText;
	if (objectCls.NumTypeParameters() != 0) {
		if (typeArguments == nullptr || objectCls.NumTypeArguments() != objectCls.NumTypeParameters())
			return std::nullopt;
		const auto text = TypeArgumentsText(*typeArguments, objectCls.NumTypeParameters(), consumed);
		if (!text)
			return std::nullopt;
		typesText = *text;
	}
	const auto argumentText = arguments.ArgumentPart(fn, call, consumed);
	const auto className = names.ClassName(cls, consumed);
	return DartCall{ .text = className + typesText + (constructorName.empty() ? "" : "." + constructorName) + argumentText, .namedClass = &cls,
		.createdType = className + typesText };
}

std::optional<int32_t> CallWriter::droppedFieldOfThis(const SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	if (load == nullptr || !values.HoldsThis(load->Start(), load->objReg))
		return std::nullopt;
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	return thisClass->HoldsDroppedField(offset) ? std::optional(offset) : std::nullopt;
}

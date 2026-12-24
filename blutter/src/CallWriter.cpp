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
std::optional<std::string> nameOfTargetTakingArguments(const std::vector<DispatchTarget>& targets, const dart::ArgumentsDescriptor& arguments) {
	std::set<std::string> takingNames, namesWithDescriptor;
	for (const auto& target : targets) {
		const bool takes = mayTakeArguments(target, arguments);
		const bool withDescriptor = mayHaveOptionalOrTypeParameters(target, arguments);
		if (target.name.empty()) {
			if (takes && withDescriptor)
				return std::nullopt;
			continue;
		}
		if (takes)
			takingNames.insert(target.name);
		if (withDescriptor)
			namesWithDescriptor.insert(target.name);
	}
	std::erase_if(takingNames, [&](const std::string& name) { return !namesWithDescriptor.contains(name); });
	return takingNames.size() == 1 ? std::optional(*takingNames.begin()) : std::nullopt;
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
	bool isGetter = false;
	if (fn->Name() != "__unknown_function__") {
		const auto& func = dart::Function::Handle(fn->Ptr());
		if (func.IsFactory()) {
			const bool isGrowable = IsCallTo(call, "[dart:core] _GrowableList::_GrowableList.of");
			SsaValue* iterable = isGrowable || IsCallTo(call, "[dart:core] _List::_List.of") ? arguments.ObjectWithPassedTypeArguments(call) : nullptr;
			return iterable != nullptr ? toListCall(iterable, isGrowable, consumed) : constructorCall(*fn, call, code.FirstArgumentConstant(call), consumed);
		}
		isGetter = func.IsGetterFunction();
		if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || !func.is_static())
			return std::nullopt;
		if (func.is_extension_member())
			return isGetter ? std::nullopt : extensionMemberCall(*fn, call, consumed);
	}
	const auto name = names.StaticFunctionName(*fn, consumed);
	if (!name)
		return std::nullopt;
	return DartCall{ isGetter ? DartText(*name) : *name + arguments.ArgumentPart(*fn, call, consumed) };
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
	if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter && !func.IsSetterFunction()) || func.is_static() || func.is_extension_member())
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
	const auto passed = isGetter ? std::nullopt : arguments.ArgumentsOf(*fn, call, consumed);
	if (thisClass != nullptr && receiver->expression.text == DartText("this") && thisClass->Overrides(*fn))
		receiver->expression.text = "super";
	const auto field = receiver->value != nullptr ? droppedFieldOfThis(receiver->value) : std::nullopt;
	const auto& calleeClass = fn->Class();
	if (field && !readsClassIdOf(*field) && Util::IsDartIdentifier(calleeClass.Name()) && names.IsNameable(calleeClass) && (&calleeClass.Library() == &thisClass->Library() || calleeClass.NameInOtherLibraries() == calleeClass.Name()))
		consumed.fieldValueClasses.insert({ thisClass, *field, &calleeClass, isComparedWithNull(code, receiver->value) });
	const auto text = isGetter ? operandText(receiver->expression, kPrimaryPrecedence) + "." + fn->Name() : memberCallText(call, receiver->expression, fn->Name(), passed);
	if (!text)
		return std::nullopt;
	consumed.merge(receiverConsumed);
	return DartCall{ *text };
}

std::optional<CallWriter::CallText> CallWriter::DispatchCall(GdtCallInstr* call, Consumed& consumed) {
	const auto* load = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	if (load == nullptr)
		return std::nullopt;
	const auto member = dispatchedMember(call);
	const auto receiver = member ? values.ObjectAt(load->Start(), load->objReg, consumed) : std::nullopt;
	if (!receiver)
		return std::nullopt;
	if (member->isGetterOrTearOff)
		return CallText{ operandText(*receiver, kPrimaryPrecedence) + "." + member->name, member->name };
	const auto passed = arguments.DispatchArguments(call, code.ValueReadAt(load->Start(), load->objReg), consumed);
	const auto text = memberCallText(call, *receiver, member->name, passed);
	return text ? std::optional(CallText{ *text, member->name }) : std::nullopt;
}

std::optional<DartText> CallWriter::memberCallText(const ILInstr* call, const Expression& receiver, const std::string& name, const std::optional<CallArguments::PassedArguments>& passed) const {
	if (Util::IsDartIdentifier(name))
		return operandText(receiver, kPrimaryPrecedence) + "." + name + CallArguments::Text(passed);
	const auto assignedName = name.substr(0, name.size() - 1);
	if (name.ends_with('=') && Util::IsDartIdentifier(assignedName)) {
		const SsaValue* result = code.ResultOfCallAt(call->Start());
		const bool usesResult = !order.UseAddrs(result).empty() || std::ranges::count(result->users, nullptr, &SsaValue::replacedBy) != 0;
		// A call with a result or an arguments descriptor is meant for a method,
		// whose equal code the compiler merged with the setter's.
		if (usesResult || arguments.ArgumentsDescriptor(call) != dart::Array::null() || !passed || passed->arguments.size() != 1)
			return std::nullopt;
		return operandText(receiver, kPrimaryPrecedence) + "." + assignedName + " = " + passed->arguments[0].text;
	}
	const auto known = kOperators.find(name);
	if (known == kOperators.end() || !passed || (int)passed->arguments.size() != known->second.argumentCount)
		return std::nullopt;
	if (name == "[]")
		return operandText(receiver, kPrimaryPrecedence) + "[" + passed->arguments[0].text + "]";
	if (name == "[]=")
		return operandText(receiver, kPrimaryPrecedence) + "[" + passed->arguments[0].text + "] = " + passed->arguments[1].text;
	const int precedence = known->second.precedence;
	const bool isLeftAssociative = precedence > kRelationalPrecedence;
	return operandText(receiver, isLeftAssociative ? precedence : precedence + 1) + " " + name + " " + operandText(passed->arguments[0], precedence + 1);
}

std::optional<DispatchedMember> CallWriter::dispatchedMember(GdtCallInstr* call) const {
	const auto& members = dispatchedMembersAt(call->Offset());
	if (members.empty())
		return DispatchedMember{ std::format("method_{}{:x}", call->Offset() < 0 ? "minus_" : "", std::abs(call->Offset())) };
	if (members.size() == 1)
		return *members.begin();
	const auto& descriptor = dart::Array::Handle(arguments.ArgumentsDescriptor(call));
	const auto& targets = dispatchTargetsAt(call->Offset());
	const auto name = !descriptor.IsNull() && targets ? nameOfTargetTakingArguments(*targets, dart::ArgumentsDescriptor(descriptor)) : std::nullopt;
	return name ? std::optional(DispatchedMember{ *name }) : std::nullopt;
}

std::optional<CallWriter::CallText> CallWriter::ClosureCall(ClosureCallInstr* call, Consumed& consumed) {
	const auto closure = values.ObjectAt(call->Start(), A64::Register::R0, consumed);
	if (!closure)
		return std::nullopt;
	const auto name = values.NameOf(code.ValueReadAt(call->Start(), A64::Register::R0));
	return CallText{ operandText(*closure, kPrimaryPrecedence) + arguments.ClosureArgumentPart(call, consumed), name.value_or("closure") };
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
	if (!isDeclaredAsExtensionGetter(fn)) {
		consumed.namedFunctions.insert(&fn);
		return DartCall{ member->extension + "." + member->name + arguments.ArgumentPart(fn, call, consumed) };
	}
	const auto receiver = arguments.ExtensionGetterReceiver(call, consumed);
	if (!receiver)
		return std::nullopt;
	consumed.namedFunctions.insert(&fn);
	return DartCall{ member->extension + "(" + receiver->text + ")." + member->name };
}

// Returns the Dart of a call `List<E>.of(iterable)` that the compiler made from `iterable.toList()`.
std::optional<DartCall> CallWriter::toListCall(SsaValue* iterable, bool growable, Consumed& consumed) {
	const auto iterableText = values.ObjectValue(iterable, consumed);
	if (!iterableText)
		return std::nullopt;
	// An app's own toList can call `List.of(this)`, where `this.toList()` would call itself.
	if (iterableText->text == DartText("this"))
		return DartCall{ growable ? "List.of(this)" : "List.of(this, growable: false)" };
	return DartCall{ operandText(*iterableText, kPrimaryPrecedence) + (growable ? ".toList()" : ".toList(growable: false)") };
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
		if (typeArguments == nullptr)
			return std::nullopt;
		const auto text = TypeArgumentsText(*typeArguments, objectCls.NumTypeParameters(), consumed, objectCls.FirstTypeParameterIndex());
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

bool CallWriter::readsClassIdOf(int32_t droppedField) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		const auto* object = il->Kind() == ILInstr::LoadClassId ? code.ValueReadAt(il->Start(), static_cast<LoadClassIdInstr*>(il.get())->objReg) : nullptr;
		return object != nullptr && droppedFieldOfThis(object) == droppedField;
	});
}

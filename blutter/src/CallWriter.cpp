#include "pch.h"
#include "CallWriter.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartClass.h"
#include "DartClosures.h"
#include "DartDispatchTable.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "DartSignature.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <set>

namespace {

bool isComparedWithNull(const FunctionInstructions& code, const SsaValue* value) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		auto* compare = il->Kind() == ILInstr::Compare ? static_cast<CompareInstr*>(il.get()) : nullptr;
		return compare != nullptr && compare->op == CompareInstr::Op::Cmp && compare->rhs.IsNull() && code.ValueReadAt(compare->Start(), compare->lhs.reg) == value;
	});
}

std::string sharedCodeComment(const DartFunction& target, const DartClass* classWithoutMethod = nullptr) {
	if (const auto literal = target.OnlyReturnedLiteral())
		return "/* ignores its arguments and returns " + *literal + " */";
	std::set<std::string> sharingNames;
	for (const auto* fn : target.CallableFunctionsWithItsCode())
		sharingNames.insert(nameWithClass(*fn) + (classWithoutMethod != nullptr && classWithoutMethod->Name() == fn->Class().Name() ? " of " + fn->Class().Library().url : ""));
	if (sharingNames.empty() && !target.IsClosure())
		sharingNames.insert(nameWithClass(target));
	std::string text;
	for (const auto& name : sharingNames)
		text += (text.empty() ? "/* same code as " : ", ") + name;
	return text.empty() ? "" : text + (classWithoutMethod != nullptr ? ", maybe another name */" : " */");
}

}  // namespace

const DartClass* CallWriter::receiverClassWithoutMethod(CallInstr* call, DartFunction& fn) {
	if (fn.Ptr() == dart::Function::null() || fn.IsStatic() || !arguments.PassesReceiverInRegister(fn, call))
		return nullptr;
	SsaValue* receiver = code.ArgumentIn(call, A64::Register::R1);
	if (receiver == nullptr)
		return nullptr;
	if (values.IsThis(receiver))
		return thisClass->MayRun(fn) ? nullptr : thisClass;
	if (const auto* created = values.ClassOfCreatedObject(receiver))
		return created->MayRun(fn) ? nullptr : created;
	if (const auto* declared = values.DeclaredClassOf(receiver))
		return declared->ValuesOfTypeMayRun(fn) ? nullptr : declared;
	const auto field = droppedFieldOfThis(receiver);
	if (!field || readsClassOf(*field))
		return nullptr;
	const auto storedTypes = thisClass->TypesStoredInField(*field);
	const auto withoutMethod = std::ranges::find_if(storedTypes, [&](const DartClass* type) { return !type->ValuesOfTypeMayRun(fn); });
	return withoutMethod != storedTypes.end() ? *withoutMethod : nullptr;
}

DartFunction* CallWriter::calledFunction(CallInstr* call) {
	auto* target = call->GetFunction()->AsFunction();
	if (target->OnlyReturnedLiteral())
		return nullptr;
	if (target->Name() == "__unknown_function__")
		return target;
	const bool passesDescriptor = code.ArgumentsDescriptor(call) != dart::Array::null();
	const SsaValue* result = code.ResultOfCallAt(call->Start());
	const bool usesResult = !order.UseAddrs(result).empty() || std::ranges::count(result->users, nullptr, &SsaValue::replacedBy) != 0;
	std::vector<DartFunction*> callable, runnable;
	// A call to a getter or setter passes no arguments descriptor.
	std::ranges::copy_if(target->CallableFunctionsWithItsCode(), std::back_inserter(callable), [&](DartFunction* fn) {
		const auto& func = dart::Function::Handle(fn->Ptr());
		return func.IsSetterFunction() ? !passesDescriptor && !usesResult : !passesDescriptor || !func.IsGetterFunction();
	});
	std::ranges::copy_if(callable, std::back_inserter(runnable), [&](DartFunction* fn) { return receiverMayRun(call, *fn); });
	const auto& possible = runnable.empty() ? callable : runnable;
	const auto isWrittenLikeFirst = [&](const DartFunction* fn) {
		return fn->Name() == possible.front()->Name() && fn->Kind() == possible.front()->Kind() && fn->IsStatic() == possible.front()->IsStatic()
			&& (!fn->IsStatic() || &fn->Class() == &possible.front()->Class());
	};
	if (possible.empty() || !std::ranges::all_of(possible, isWrittenLikeFirst))
		return nullptr;
	return std::ranges::find(possible, target) != possible.end() ? target : possible.front();
}

bool CallWriter::mayRunFunctionInDartFolder(CallInstr* call) {
	auto* target = call->GetFunction()->AsFunction();
	const auto& callable = target->CallableFunctionsWithItsCode();
	if (callable.empty())
		return target->Ptr() == dart::Function::null() || (isNonImplicitClosure(*target) && target->GetAnalyzedData() != nullptr);
	return std::ranges::any_of(callable, [&](DartFunction* fn) { return fn->GetAnalyzedData() != nullptr && receiverMayRun(call, *fn); });
}

std::optional<CallWriter::DirectCallText> CallWriter::DirectCall(CallInstr* call, Consumed& consumed) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return std::nullopt;
	auto* target = call->GetFunction()->AsFunction();
	// A literal-returning instance getter still needs its receiver expression
	// evaluated. Let the normal instance-call writer preserve that receiver
	// instead of falling through to a synthetic call with unknown arguments.
	if (target->OnlyReturnedLiteral() && !target->IsStatic()
		&& dart::Function::Handle(target->Ptr()).IsGetterFunction())
		if (auto dart = instanceCall(*target, call, consumed))
			return DirectCallText{ std::move(*dart), callResultName(*target), callPrecedence(target->Name()) };
	if (auto superCall = superConstructorCall(call, consumed))
		return DirectCallText{ std::move(*superCall), callResultName(*target), kPrimaryPrecedence };
	if (auto* fn = calledFunction(call)) {
		auto dart = staticCall(*fn, call, consumed);
		if (!dart) {
			consumed = {};
			dart = instanceCall(*fn, call, consumed);
		}
		const auto* classWithoutMethod = receiverClassWithoutMethod(call, *fn);
		if (dart && classWithoutMethod != nullptr)
			dart->text += " " + sharedCodeComment(*target, classWithoutMethod);
		if (dart) {
			dart->text += movedArgumentsComment(call);
			return DirectCallText{ std::move(*dart), callResultName(*fn), callPrecedence(fn->Name()), values.OverriddenMethodComment(code.ArgumentIn(call, A64::Register::R1), *fn) };
		}
		if (classWithoutMethod == nullptr)
			return std::nullopt;
		consumed = {};
	}
	const auto name = std::format("fn_{:#x}", target->Address());
	const auto passed = arguments.ArgumentsWithReceiver(*target, call, consumed);
	if (target->OnlyReturnedLiteral() != "null" && !mayRunFunctionInDartFolder(call))
		consumed.addrsOfFunctionsToAdd.insert(target->Address());
	return DirectCallText{ DartCall{ name + sharedCodeComment(*target) + CallArguments::Text(passed) }, callResultName(name), kPrimaryPrecedence };
}

DartFunction* CallWriter::FunctionThatMayHoldArguments(CallInstr* call) {
	auto* fn = call->GetFunction() != nullptr && !call->GetFunction()->IsStub() ? calledFunction(call) : nullptr;
	return fn != nullptr && arguments.LacksUsedArguments(*fn, call) ? fn : nullptr;
}

std::string CallWriter::movedArgumentsComment(CallInstr* call) {
	const auto* fn = FunctionThatMayHoldArguments(call);
	return fn != nullptr ? std::format(" /* constant arguments may be in fn_{:#x} */", fn->Address()) : "";
}

// Such as `super.fromReference(arg0)`.
std::optional<DartCall> CallWriter::superConstructorCall(CallInstr* call, Consumed& consumed) {
	// The compiler merges functions with equal code, so a later call of that code on `this` can be of a method.
	const auto callsSameCodeOnThis = [&](ILInstr* il) {
		return il->Kind() == ILInstr::Call && static_cast<CallInstr*>(il)->GetFunction() == call->GetFunction() && values.IsThis(code.FirstArgument(il));
	};
	if (!isGenerativeConstructor || code.AnyInstructionBetween(code.All().front()->Start(), call->Start(), callsSameCodeOnThis))
		return std::nullopt;
	const auto callable = call->GetFunction()->AsFunction()->CallableFunctionsWithItsCode();
	const auto constructorOf = [&](const DartClass* cls) -> DartFunction* {
		const auto constructor = std::ranges::find_if(callable, [&](const DartFunction* fn) { return &fn->Class() == cls && dart::Function::Handle(fn->Ptr()).IsGenerativeConstructor(); });
		return constructor != callable.end() ? *constructor : nullptr;
	};
	DartFunction* constructor = nullptr;
	for (const auto* superclass = thisClass->Parent(); constructor == nullptr && superclass != nullptr; superclass = superclass->IsMixinApplication() ? superclass->Parent() : nullptr)
		constructor = constructorOf(superclass);
	Consumed callConsumed;
	const auto receiver = constructor != nullptr ? arguments.InstanceReceiver(*constructor, call, callConsumed) : std::nullopt;
	if (!receiver || receiver->expression.text != DartText("this"))
		return std::nullopt;
	const auto name = constructor->ConstructorName();
	const auto passed = arguments.ArgumentsOf(*constructor, call, callConsumed);
	consumed.merge(callConsumed);
	return DartCall{ "super" + (name.empty() ? "" : "." + name) + CallArguments::Text(passed) + movedArgumentsComment(call) };
}

std::optional<DartCall> CallWriter::staticCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	const auto& calleeClass = fn.Class();
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "_BigIntImpl" && fn.Name() == "parse") {
		const auto sourceValue = code.ArgumentIn(call, A64::Register::R1);
		const auto source = sourceValue != nullptr ? values.ObjectValue(sourceValue, consumed) : std::nullopt;
		if (!source)
			return std::nullopt;
		const auto radixValue = code.ArgumentIn(call, A64::Register::R2);
		const auto radix = radixValue != nullptr ? values.UnboxedIntAt(call->Start(), A64::Register::R2, consumed) : std::nullopt;
		if (radix)
			return DartCall{ "BigInt.parse(" + source->text + ", radix: " + *radix + ")" };
		if (radixValue == nullptr)
			return DartCall{ "BigInt.parse(" + source->text + ")" };
		return std::nullopt;
	}
	if (calleeClass.Library().url == "dart:io" && calleeClass.Name() == "_File" && fn.Name() == "_File") {
		const auto pathValue = code.ArgumentIn(call, A64::Register::R2);
		const auto path = pathValue != nullptr ? values.ObjectValue(pathValue, consumed) : std::nullopt;
		return path ? std::optional(DartCall{ "File(" + path->text + ")" }) : std::nullopt;
	}
	if (calleeClass.Name() == "TickerMode" && fn.Name() == "getNotifier"
		&& calleeClass.Library().url.starts_with("package:flutter")) {
		const auto contextValue = code.ArgumentIn(call, A64::Register::R1);
		const auto context = contextValue != nullptr ? values.ObjectValue(contextValue, consumed) : std::nullopt;
		if (context) {
			consumed.namedClasses.insert(&calleeClass);
			return DartCall{ "TickerMode.getNotifier(" + context->text + ")" };
		}
		return std::nullopt;
	}
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "Object" && fn.Name() == "hash") {
		std::vector<DartText> parts;
		Consumed argumentConsumed;
		for (int reg = (int)A64::Register::R1; reg <= (int)A64::Register::R7; ++reg) {
			const auto value = code.ArgumentIn(call, A64::Register{ (A64::Register::Value)reg });
			if (value == nullptr)
				break;
			const auto object = values.ObjectValue(value, argumentConsumed);
			if (!object)
				break;
			parts.push_back(object->text);
		}
		if (parts.size() >= 2) {
			consumed.merge(argumentConsumed);
			DartText text = "Object.hash(";
			for (size_t i = 0; i < parts.size(); ++i)
				text += (i == 0 ? "" : ", ") + parts[i];
			return DartCall{ text + ")" };
		}
	}
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "Object" && fn.Name() == "hashAll") {
		Consumed argumentConsumed;
		std::optional<Expression> valuesArgument;
		if (const auto value = code.ArgumentIn(call, A64::Register::R1))
			valuesArgument = values.ObjectValue(value, argumentConsumed);
		if (!valuesArgument && code.HasStackArguments(call))
			valuesArgument = arguments.StackObject(call, 0, argumentConsumed);
		if (valuesArgument) {
			consumed.merge(argumentConsumed);
			return DartCall{ "Object.hashAll(" + valuesArgument->text + ")" };
		}
	}
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "int" && fn.Name() == "parse") {
		Consumed argumentConsumed;
		const auto sourceValue = code.ArgumentIn(call, A64::Register::R1);
		const auto source = sourceValue != nullptr ? values.ObjectValue(sourceValue, argumentConsumed) : std::nullopt;
		if (source) {
			if (const auto radix = arguments.StackObject(call, 0, argumentConsumed)) {
				consumed.merge(argumentConsumed);
				return DartCall{ "int.parse(" + source->text + ", radix: " + radix->text + ")" };
			}
			if (!code.HasStackArguments(call)) {
				consumed.merge(argumentConsumed);
				return DartCall{ "int.parse(" + source->text + ")" };
			}
		}
	}
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "_StringBase" && fn.Name() == "createFromCharCodes") {
		Consumed argumentConsumed;
		const auto charsValue = code.ArgumentIn(call, A64::Register::R1);
		const auto chars = charsValue != nullptr ? values.ObjectValue(charsValue, argumentConsumed) : std::nullopt;
		if (chars) {
			const auto start = values.UnboxedIntAt(call->Start(), A64::Register::R2, argumentConsumed);
			const auto end = values.UnboxedIntAt(call->Start(), A64::Register::R3, argumentConsumed);
			if (start && end) {
				consumed.merge(argumentConsumed);
				return DartCall{ "String.fromCharCodes(" + chars->text + ", start: " + *start + ", end: " + *end + ")" };
			}
			if (start && *start == DartText("0")) {
				consumed.merge(argumentConsumed);
				return DartCall{ "String.fromCharCodes(" + chars->text + ")" };
			}
		}
	}
	if (calleeClass.Library().url == "dart:convert" && calleeClass.IsTopClass() && fn.Name() == "jsonDecode") {
		const auto sourceValue = code.ArgumentIn(call, A64::Register::R1);
		const auto source = sourceValue != nullptr ? values.ObjectValue(sourceValue, consumed) : std::nullopt;
		if (source)
			return DartCall{ "jsonDecode(" + source->text + ")" };
	}
	if (calleeClass.Library().url == "dart:core" && calleeClass.Name() == "ArgumentError" && fn.Name() == "checkNotNull") {
		const auto value = code.HasStackArguments(call) ? arguments.StackObject(call, 0, consumed) : std::nullopt;
		if (value)
			return DartCall{ "ArgumentError.checkNotNull(" + value->text + ")" };
	}
	if (fn.Name() == "_message" && calleeClass.Name() == "Intl" && calleeClass.Library().url == "package:intl/intl.dart") {
		const auto messageValue = code.ArgumentIn(call, A64::Register::R1);
		const auto keyValue = code.ArgumentIn(call, A64::Register::R2);
		const auto argsValue = code.ArgumentIn(call, A64::Register::R3);
		if (messageValue == nullptr || keyValue == nullptr || argsValue == nullptr || argsValue->kind != SsaValue::Def)
			return std::nullopt;
		Consumed messageConsumed, keyConsumed;
		const auto message = values.ObjectValue(messageValue, messageConsumed);
		const auto key = values.ObjectValue(keyValue, keyConsumed);
		const auto* argsCall = code.InstructionOfKindAt<CallInstr>(argsValue->defAddr, ILInstr::Call);
		const auto length = argsCall != nullptr ? code.ConstantReadAt(argsCall->Start(), A64::Register::R2) : nullptr;
		if (!message || !key || argsCall == nullptr || !IsCallTo(const_cast<CallInstr*>(argsCall), "[dart:core] _GrowableList::_GrowableList")
			|| length == nullptr || length->RawTypeId() != dart::kIntegerCid || static_cast<const VarInteger*>(length)->Value() != 0)
			return std::nullopt;
		consumed.merge(messageConsumed);
		consumed.merge(keyConsumed);
		consumed.instructions.insert(argsCall->Start());
		return DartCall{ names.ClassName(calleeClass, consumed) + ".message(" + message->text + ", name: " + key->text + ")" };
	}
	if (calleeClass.Library().url.starts_with("package:flutter/")
		&& (fn.Name() == "showDialog" || fn.Name() == "showCupertinoModalPopup")) {
		Consumed argumentConsumed;
		const auto passed = arguments.ArgumentsOf(fn, call, argumentConsumed);
		if (passed && passed->arguments.size() == 2 && !passed->arguments[0].text.Contains(": ") && !passed->arguments[1].text.Contains(": ")) {
			CallArguments::PassedArguments namedArguments{ passed->typeArguments };
			namedArguments.arguments = {
				Expression{ "builder: " + passed->arguments[0].text, kPrimaryPrecedence },
				Expression{ "context: " + passed->arguments[1].text, kPrimaryPrecedence },
			};
			const auto name = names.StaticFunctionName(fn, consumed);
			if (name) {
				consumed.merge(argumentConsumed);
				return DartCall{ *name + CallArguments::Text(namedArguments) };
			}
		}
	}
	bool isGetter = false;
	if (fn.Name() != "__unknown_function__") {
		const auto& func = dart::Function::Handle(fn.Ptr());
		if (func.IsFactory()) {
			if (IsCallTo(call, "[dart:core] _Double::_Double.fromInteger"))
				if (auto converted = arguments.StackObject(call, 0, consumed))
					return DartCall{ operandText(*converted, kPrimaryPrecedence) + ".toDouble()" };
			const bool isGrowable = IsCallTo(call, "[dart:core] _GrowableList::_GrowableList.of");
			SsaValue* iterable = isGrowable || IsCallTo(call, "[dart:core] _List::_List.of") ? arguments.ObjectWithPassedTypeArguments(call) : nullptr;
			return iterable != nullptr ? toListCall(iterable, isGrowable, consumed) : constructorCall(fn, call, code.FactoryTypeArguments(call), consumed);
		}
		isGetter = func.IsGetterFunction();
		if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || !func.is_static())
			return std::nullopt;
		if (func.is_extension_member())
			return isGetter ? std::nullopt : extensionMemberCall(fn, call, consumed);
	}
	const auto name = names.StaticFunctionName(fn, consumed);
	if (!name)
		return std::nullopt;
	return DartCall{ isGetter ? DartText(*name) : *name + arguments.ArgumentPart(fn, call, consumed) };
}

std::optional<DartCall> CallWriter::GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed) {
	auto dart = constructorCall(*call->GetFunction()->AsFunction(), call, code.ConstantReadAt(object->defAddr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }), consumed);
	if (dart)
		dart->text += movedArgumentsComment(call);
	return dart;
}

std::optional<DartCall> CallWriter::instanceCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	const bool isGetter = func.IsGetterFunction();
	if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter && !func.IsSetterFunction()) || func.is_static() || func.is_extension_member())
		return std::nullopt;
	// A function that wasn't analyzed is of a library with a dart: URL or of Flutter, which dart/ doesn't write, so a call can't name a private one.
	if (fn.GetAnalyzedData() == nullptr && fn.Name().starts_with('_'))
		return std::nullopt;
	Consumed receiverConsumed;
	auto receiver = arguments.InstanceReceiver(fn, call, receiverConsumed);
	if (!receiver)
		return std::nullopt;
	// The compiler merges functions with equal code.
	// The call can be meant for one without the ignored parameter, and then the register holds a leftover.
	const bool mayRun = receiverMayRun(call, fn);
	const bool hasUnknownArguments = !mayRun && arguments.MayPassLeftoverForIgnoredArgument(fn, call);
	auto passed = isGetter || hasUnknownArguments ? std::nullopt : arguments.ArgumentsOf(fn, call, consumed);
	if (!isGetter && !passed) {
		const auto& signature = signatureOf(fn);
		if (!signature.IsNull() && signature.NumParameters() == signature.num_implicit_parameters())
			passed = CallArguments::PassedArguments{};
		else if (std::ranges::any_of(std::array{
			"clear", "moveNext", "existsSync", "lengthSync", "unscheduleTick", "scheduleTick", "getBounds",
			"_close$Method$FfiNative", "_reset$Method$FfiNative", "_restore$Method$FfiNative", "_save$Method$FfiNative"
		}, [&](const char* name) { return fn.Name() == name; }))
			passed = CallArguments::PassedArguments{};
	}
	if (thisClass != nullptr && receiver->expression.text == DartText("this") && thisClass->HasOwnVersionOf(fn))
		receiver->expression.text = "super";
	const auto field = receiver->value != nullptr ? droppedFieldOfThis(receiver->value) : std::nullopt;
	const auto& calleeClass = fn.Class();
	if (field && mayRun && !readsClassOf(*field) && Util::IsDartIdentifier(calleeClass.Name()) && names.IsNameable(calleeClass) && (&calleeClass.Library() == &thisClass->Library() || calleeClass.NameInOtherLibraries() == calleeClass.Name()))
		consumed.fieldValueClasses.insert({ thisClass, *field, &calleeClass, isComparedWithNull(code, receiver->value) });
	auto dart = isGetter ? DartCall{ operandText(receiver->expression, kPrimaryPrecedence) + "." + fn.Name() } : memberCall(receiver->expression, fn.Name(), passed);
	if (dart)
		consumed.merge(receiverConsumed);
	return dart;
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
		return CallText{ DartCall{ operandText(*receiver, kPrimaryPrecedence) + "." + member->name }, member->name };
	const auto passed = arguments.DispatchArguments(call, consumed);
	if (!passed) {
		const auto receiverText = operandText(*receiver, kPrimaryPrecedence);
		if (member->name == "clear" || member->name == "moveNext")
			return CallText{ DartCall{ receiverText + "." + member->name + "()" }, member->name };
		if (member->name == "elementAt") {
			Consumed indexConsumed;
			const auto index = values.UnboxedIntAt(call->Start(), A64::Register::R2, indexConsumed);
			if (index) {
				consumed.merge(indexConsumed);
				return CallText{ DartCall{ receiverText + ".elementAt(" + *index + ")" }, member->name };
			}
			if (const auto indexValue = code.ArgumentIn(call, A64::Register::R2))
				if (const auto object = values.ObjectValue(indexValue, indexConsumed)) {
					consumed.merge(indexConsumed);
					return CallText{ DartCall{ receiverText + ".elementAt(" + object->text + ")" }, member->name };
				}
		}
	}
	auto dart = memberCall(*receiver, member->name, passed);
	return dart ? std::optional(CallText{ std::move(*dart), member->name }) : std::nullopt;
}

std::optional<DartCall> CallWriter::memberCall(const Expression& receiver, const std::string& name, const std::optional<CallArguments::PassedArguments>& passed) const {
	if (Util::IsDartIdentifier(name))
		return DartCall{ operandText(receiver, kPrimaryPrecedence) + "." + name + CallArguments::Text(passed) };
	if (!passed || passed->EndsWithUnknownArguments())
		return std::nullopt;
	const auto assignedName = name.substr(0, name.size() - 1);
	if (name.ends_with('=') && Util::IsDartIdentifier(assignedName)) {
		if (passed->arguments.size() != 1)
			return std::nullopt;
		return DartCall{ operandText(receiver, kPrimaryPrecedence) + "." + assignedName + " = " + passed->arguments[0].text };
	}
	const auto known = kOperators.find(name);
	if (known == kOperators.end() || (int)passed->arguments.size() != known->second.argumentCount)
		return std::nullopt;
	if (name == "[]")
		return DartCall{ operandText(receiver, kPrimaryPrecedence) + "[" + passed->arguments[0].text + "]" };
	if (name == "[]=")
		return DartCall{ operandText(receiver, kPrimaryPrecedence) + "[" + passed->arguments[0].text + "] = " + passed->arguments[1].text };
	const int precedence = known->second.precedence;
	const bool isLeftAssociative = precedence > kRelationalPrecedence;
	const auto lhs = operandText(receiver, isLeftAssociative ? precedence : precedence + 1);
	const auto rhs = operandText(passed->arguments[0], precedence + 1);
	return DartCall{ .text = lhs + " " + name + " " + rhs, .condition = name == "==" ? std::optional(comparison(lhs, name, rhs)) : std::nullopt };
}

std::optional<DispatchedMember> CallWriter::dispatchedMember(GdtCallInstr* call) const {
	const auto members = dispatchedMembersOf(call);
	if (members.empty())
		return DispatchedMember{ std::format("method_{}{:x}", call->Offset() < 0 ? "minus_" : "", std::abs(call->Offset())) };
	return members.size() == 1 ? std::optional(*members.begin()) : std::nullopt;
}

std::optional<CallWriter::CallText> CallWriter::ClosureCall(ClosureCallInstr* call, Consumed& consumed) {
	const auto closure = values.ObjectAt(call->Start(), A64::Register::R0, consumed);
	if (!closure)
		return std::nullopt;
	const auto name = values.NameOf(code.ValueReadAt(call->Start(), A64::Register::R0));
	return CallText{ DartCall{ operandText(*closure, kPrimaryPrecedence) + CallArguments::Text(arguments.ArgumentsOnStack(call, consumed)) }, name.value_or("closure") };
}

std::optional<CallWriter::CallText> CallWriter::DynamicCall(DynamicCallInstr* call, Consumed& consumed) {
	const auto receiver = arguments.DynamicReceiver(call, consumed);
	if (!receiver)
		return std::nullopt;
	const auto passed = arguments.ArgumentsOnStack(call, consumed);
	const auto name = call->selector.substr(call->selector.find(':') + 1);
	if (call->selector == "implicit:call")
		return CallText{ DartCall{ operandText(*receiver, kPrimaryPrecedence) + CallArguments::Text(passed) }, name };
	if (call->selector.starts_with("get:"))
		return CallText{ DartCall{ operandText(*receiver, kPrimaryPrecedence) + "." + name }, name };
	auto dart = memberCall(*receiver, call->selector.starts_with("set:") ? name + "=" : name, passed);
	return dart ? std::optional(CallText{ std::move(*dart), name }) : std::nullopt;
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
	const auto* publicFactory = objectCls.PublicFactoryFor(fn.ConstructorName());
	const auto& cls = publicFactory != nullptr ? *publicFactory->cls : objectCls;
	const auto constructorName = publicFactory != nullptr ? publicFactory->name : fn.ConstructorName();
	if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || names.IsPrivateToOtherLibrary(constructorName, cls.Library()))
		return std::nullopt;
	std::string typesText;
	if (objectCls.NumTypeParameters() != 0) {
		if (typeArguments == nullptr)
			return std::nullopt;
		const size_t firstTypeArgument = code.SlotOfTypeArguments(call) ? 0 : objectCls.FirstTypeParameterIndex();
		const auto text = TypeArgumentsText(*typeArguments, objectCls.NumTypeParameters(), names.WriterOfClassNames(), consumed, firstTypeArgument);
		if (!text)
			return std::nullopt;
		typesText = *text;
	}
	std::optional<CallArguments::PassedArguments> passed;
	if (objectCls.Library().url == "dart:typed_data" && objectCls.Name() == "ByteData" && code.HasStackArguments(call)) {
		const auto length = arguments.StackObject(call, 0, consumed);
		if (!length)
			return std::nullopt;
		passed = CallArguments::PassedArguments{ .arguments = { *length } };
	}
	else if (objectCls.Library().url == "dart:io" && objectCls.Name() == "_File") {
		const auto pathValue = code.ArgumentIn(call, A64::Register::R2);
		const auto path = pathValue != nullptr ? values.ObjectValue(pathValue, consumed) : std::nullopt;
		if (!path)
			return std::nullopt;
		passed = CallArguments::PassedArguments{ .arguments = { *path } };
	}
	else
		passed = arguments.ArgumentsOf(fn, call, consumed);
	if (passed && objectCls.Library().url.starts_with("package:flutter/")) {
		const auto named = [](std::string_view name, const Expression& argument) {
			return Expression{std::string(name) + ": " + argument.text, kPrimaryPrecedence};
		};
		if (objectCls.Name() == "AnimationController" && !passed->arguments.empty() && !passed->arguments.front().text.Contains(": "))
			passed->arguments.front() = named("vsync", passed->arguments.front());
		else if (objectCls.Name() == "CurvedAnimation" && passed->arguments.size() == 2
			&& !passed->arguments[0].text.Contains(": ") && !passed->arguments[1].text.Contains(": ")) {
			const auto curve = passed->arguments[0];
			const auto parent = passed->arguments[1];
			passed->arguments = { named("parent", parent), named("curve", curve) };
		}
		else if (objectCls.Name() == "OverlayEntry" && passed->arguments.size() == 1 && !passed->arguments.front().text.Contains(": "))
			passed->arguments.front() = named("builder", passed->arguments.front());
	}
	if (!passed && objectCls.Library().url.starts_with("package:flutter/") && objectCls.Name() == "Positioned" && constructorName == "fromRect") {
		Consumed argumentConsumed;
		const auto childValue = code.ArgumentIn(call, A64::Register::R2);
		const auto rectValue = code.ArgumentIn(call, A64::Register::R3);
		const auto child = childValue != nullptr ? values.ObjectValue(childValue, argumentConsumed) : std::nullopt;
		const auto rect = rectValue != nullptr ? values.ObjectValue(rectValue, argumentConsumed) : std::nullopt;
		if (child && rect) {
			consumed.merge(argumentConsumed);
			passed = CallArguments::PassedArguments{ .arguments = {
				Expression{ "rect: " + rect->text, kPrimaryPrecedence },
				Expression{ "child: " + child->text, kPrimaryPrecedence },
			} };
		}
	}
	if (!passed && objectCls.Library().url == "package:crypto/src/hmac.dart" && objectCls.Name() == "Hmac") {
		Consumed argumentConsumed;
		const auto digestValue = code.ArgumentIn(call, A64::Register::R2);
		const auto keyValue = code.ArgumentIn(call, A64::Register::R3);
		const auto digest = digestValue != nullptr ? values.ObjectValue(digestValue, argumentConsumed) : std::nullopt;
		const auto key = keyValue != nullptr ? values.ObjectValue(keyValue, argumentConsumed) : std::nullopt;
		if (digest && key) {
			consumed.merge(argumentConsumed);
			passed = CallArguments::PassedArguments{ .arguments = { Expression{ digest->text, kPrimaryPrecedence }, Expression{ key->text, kPrimaryPrecedence } } };
		}
	}
	if (passed)
		passed->typeArguments = {};
	if (publicFactory != nullptr && !publicFactory->addedArgument.empty()) {
		if (!passed)
			passed = CallArguments::PassedArguments{ .arguments = { literal(std::string(UnknownArguments)) } };
		auto& written = passed->arguments;
		written.insert(written.end() - (passed->EndsWithUnknownArguments() ? 1 : 0), literal(publicFactory->addedArgument));
	}
	const auto className = names.ClassName(cls, consumed);
	return DartCall{ .text = className + typesText + (constructorName.empty() ? "" : "." + constructorName) + CallArguments::Text(passed), .namedClass = &cls,
		.createdType = className + typesText };
}

std::optional<int32_t> CallWriter::droppedFieldOfThis(const SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	if (load == nullptr || !values.HoldsThis(load->Start(), load->objReg))
		return std::nullopt;
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	return thisClass->HoldsDroppedField(offset) ? std::optional(offset) : std::nullopt;
}

bool CallWriter::readsClassOf(int32_t droppedField) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		const auto* object = code.ObjectWithClassReadBy(il.get());
		return object != nullptr && droppedFieldOfThis(object) == droppedField;
	});
}

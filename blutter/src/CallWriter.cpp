#include "pch.h"
#include "CallWriter.h"
#include "CallArguments.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "DartClass.h"
#include "DartClosures.h"
#include "DartDispatchTable.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "DartSignature.h"
#include "DecompilationContext.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <set>

namespace {

bool mayDeclare(const DartClass& type, const DartFunction& method) {
	return type.Parent() != nullptr && method.Class().IsSubtypeOf(type) && (type.Source() == nullptr || type.SourceMethod(method.Name()) != nullptr);
}

bool mayHaveMethod(const DartClass& cls, const DartFunction& method) {
	return cls.ValuesOfTypeMayRun(method) || std::ranges::any_of(cls.TypesOfObjects(), [&](const DartClass* type) { return mayDeclare(*type, method); });
}

std::string methodNameFromOffset(int64_t offset) {
	return std::format("method_{}{:x}", offset < 0 ? "minus_" : "", std::abs(offset));
}

std::string movedArgumentsComment(const DartFunction& calledFunction) {
	return " /* constant arguments may be in " + calledFunction.NameFromAddress() + " */";
}

std::string sharedCodeComment(const DartFunction& target, bool mayBeAnotherMethod = false, const DartClass* classWithoutMethod = nullptr) {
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
	return text.empty() ? "" : text + (mayBeAnotherMethod ? ", maybe another name */" : " */");
}

}  // namespace

const DartClass* CallWriter::receiverClassWithoutMethod(CallInstr* call, DartFunction& fn) {
	if (!fn.HasFunctionObject() || fn.IsStatic() || !arguments.PassesReceiverInRegister(fn, call))
		return nullptr;
	SsaValue* receiver = code.ArgumentIn(call, A64::Register::R1);
	if (receiver == nullptr)
		return nullptr;
	if (const auto* cls = values.Types().ClassOfThisOrCreatedObject(receiver))
		return cls->MayRun(fn) ? nullptr : cls;
	if (const auto* declared = values.Types().DeclaredClassOf(receiver))
		return declared->ValuesOfTypeMayRun(fn) ? nullptr : declared;
	const auto field = droppedFieldOfThis(receiver);
	if (!field || readsClassOf(*field))
		return nullptr;
	const auto storedTypes = contexts.ThisClass()->TypesStoredInField(*field);
	const auto withoutMethod = std::ranges::find_if(storedTypes, [&](const DartClass* type) { return !type->ValuesOfTypeMayRun(fn); });
	return withoutMethod != storedTypes.end() ? *withoutMethod : nullptr;
}

bool CallWriter::mayRunFunctionWithLostName(CallInstr* call, DartFunction& fn) {
	if (receiverClassWithoutMethod(call, fn) != nullptr)
		return true;
	const auto& classes = call->GetFunction()->AsFunction()->ClassesWithLostMethod();
	if (classes.empty() || fn.IsStatic() || !arguments.PassesReceiverInRegister(fn, call))
		return false;
	SsaValue* receiver = code.FirstArgument(call);
	const auto* cls = receiver != nullptr ? values.Types().ClassOf(receiver) : nullptr;
	return cls == nullptr || (!cls->HasOrInherits(fn) && std::ranges::any_of(classes, [&](const DartClass* other) { return other->IsSubtypeOf(*cls) || cls->IsSubtypeOf(*other); }));
}

const DartClass* CallWriter::receiverClassWithLostMethod(CallInstr* call, DartFunction& fn) {
	const auto* cls = receiverClassWithoutMethod(call, fn) != nullptr ? values.Types().ClassOfThisOrCreatedObject(code.ArgumentIn(call, A64::Register::R1)) : nullptr;
	const auto mayBeCalled = [&](const DartFunction* sharingFn) { return sharingFn->IsStatic() || mayHaveMethod(*cls, *sharingFn); };
	return cls == nullptr || std::ranges::any_of(call->GetFunction()->AsFunction()->CallableFunctionsWithItsCode(), mayBeCalled) ? nullptr : cls;
}

DartFunction* CallWriter::calledFunction(CallInstr* call) {
	auto* target = call->GetFunction()->AsFunction();
	if (target->OnlyReturnedLiteral())
		return nullptr;
	if (!target->HasFunctionObject())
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
		return !target->HasFunctionObject() || (isNonImplicitClosure(*target) && target->GetAnalyzedData() != nullptr);
	return std::ranges::any_of(callable, [&](DartFunction* fn) { return fn->GetAnalyzedData() != nullptr && receiverMayRun(call, *fn); });
}

DartNames CallWriter::NamesUsedAt(const std::set<uint64_t>& addrs) const {
	const auto check = std::ranges::find_if(deferredLibraryChecks, [&](const DeferredLibraryCheck& deferred) { return deferred.useAddr && addrs.contains(*deferred.useAddr); });
	return names.After(check != deferredLibraryChecks.end() ? &*check : nullptr);
}

std::optional<CallWriter::DirectCallText> CallWriter::DirectCall(CallInstr* call, Consumed& consumed) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
		return std::nullopt;
	auto* target = call->GetFunction()->AsFunction();
	if (auto superCall = superConstructorCall(call, consumed))
		return DirectCallText{ std::move(*superCall), callResultName(*target), kPrimaryPrecedence };
	if (auto* fn = calledFunction(call)) {
		auto dart = staticCall(*fn, call, consumed);
		if (!dart) {
			consumed = {};
			dart = instanceCall(*fn, call, consumed);
		}
		const bool mayBeAnotherMethod = mayRunFunctionWithLostName(call, *fn);
		if (dart && mayBeAnotherMethod)
			dart->text += " " + sharedCodeComment(*target, true, receiverClassWithoutMethod(call, *fn));
		if (dart) {
			if (const auto* receiverClass = receiverClassWithLostMethod(call, *fn))
				consumed.lostMethods.insert({ target, receiverClass });
			dart->text += MovedArgumentsComment(call);
			return DirectCallText{ std::move(*dart), callResultName(*fn), callPrecedence(fn->Name()), values.OverriddenMethodComment(code.ArgumentIn(call, A64::Register::R1), *fn) };
		}
		const auto hasSameName = [&](const DartFunction* sharingFn) { return sharingFn->Name() == fn->Name(); };
		if (!mayBeAnotherMethod && std::ranges::all_of(target->CallableFunctionsWithItsCode(), hasSameName))
			return std::nullopt;
		consumed = {};
	}
	const auto name = target->NameFromAddress();
	const auto passed = arguments.ArgumentsWithReceiver(*target, call, consumed);
	if (target->OnlyReturnedLiteral() != "null" && !mayRunFunctionInDartFolder(call))
		consumed.addrsOfFunctionsToAdd.insert(target->Address());
	const auto comment = sharedCodeComment(*target);
	return DirectCallText{ DartCall{ name + (comment.empty() ? "" : " " + comment + " ") + CallArguments::Text(passed) }, callResultName(name), kPrimaryPrecedence };
}

DartFunction* CallWriter::FunctionThatMayHoldArguments(CallInstr* call) {
	auto* fn = call->GetFunction() != nullptr && !call->GetFunction()->IsStub() ? calledFunction(call) : nullptr;
	return fn != nullptr && arguments.LacksUsedArguments(*fn, call) ? fn : nullptr;
}

std::string CallWriter::MovedArgumentsComment(CallInstr* call) {
	const auto* fn = FunctionThatMayHoldArguments(call);
	return fn != nullptr ? movedArgumentsComment(*fn) : "";
}

// Such as `super.fromReference(arg0)`.
std::optional<DartCall> CallWriter::superConstructorCall(CallInstr* call, Consumed& consumed) {
	if (!mayConstructSuperclassOfThis(call))
		return std::nullopt;
	const auto callable = call->GetFunction()->AsFunction()->CallableFunctionsWithItsCode();
	const auto constructorOf = [&](const DartClass* cls) -> DartFunction* {
		const auto constructor = std::ranges::find_if(callable, [&](const DartFunction* fn) { return &fn->Class() == cls && fn->IsGenerativeConstructor(); });
		return constructor != callable.end() ? *constructor : nullptr;
	};
	DartFunction* constructor = nullptr;
	for (const auto* superclass = contexts.ThisClass()->Parent(); constructor == nullptr && superclass != nullptr; superclass = superclass->IsMixinApplication() ? superclass->Parent() : nullptr)
		constructor = constructorOf(superclass);
	Consumed callConsumed;
	const auto receiver = constructor != nullptr ? arguments.InstanceReceiver(*constructor, call, callConsumed) : std::nullopt;
	if (!receiver || receiver->expression.text != DartText("this"))
		return std::nullopt;
	const auto name = constructor->ConstructorName();
	const auto passed = arguments.ArgumentsOf(*constructor, call, callConsumed);
	consumed.merge(callConsumed);
	return DartCall{ .text = "super" + (name.empty() ? "" : "." + name) + CallArguments::Text(passed) + MovedArgumentsComment(call), .isSuperConstructorCall = true };
}

bool CallWriter::IsImplicitSuperConstructorCall(CallInstr* call) {
	const auto* cls = code.ClassOfObjectConstructedBy(call);
	return cls != nullptr && isImplicitConstructorCall(*cls, call);
}

bool CallWriter::IsImplicitSuperConstructorCallOnThis(CallInstr* call, Consumed& consumed) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub() || !mayConstructSuperclassOfThis(call) || !contexts.IsThis(code.FirstArgument(call))
		|| !isImplicitConstructorCall(*contexts.ThisClass(), call) || !MovedArgumentsComment(call).empty())
		return false;
	// Before Dart 3.4, `this` is pushed on the stack.
	if (const auto slot = code.SlotOfFirstStackArgument(call))
		consumed.instructions.insert(code.ReadOfStackArgument(call, *slot)->addr);
	return true;
}

bool CallWriter::mayConstructSuperclassOfThis(CallInstr* call) {
	// The compiler merges functions with equal code, so a later call of that code on `this` can be of a method.
	const auto callsSameCodeOnThis = [&](ILInstr* il) {
		return il->Kind() == ILInstr::Call && static_cast<CallInstr*>(il)->GetFunction() == call->GetFunction() && contexts.IsThis(code.FirstArgument(il));
	};
	return code.Function().IsGenerativeConstructor() && !code.AnyInstructionBetween(code.All().front()->Start(), call->Start(), callsSameCodeOnThis);
}

bool CallWriter::isImplicitConstructorCall(const DartClass& cls, CallInstr* call) {
	const auto callable = call->GetFunction()->AsFunction()->CallableFunctionsWithItsCode();
	for (auto* superclass = cls.Parent(); superclass != nullptr; superclass = superclass->Parent()) {
		const auto constructor = std::ranges::find_if(callable, [&](const DartFunction* fn) { return &fn->Class() == superclass && fn->IsGenerativeConstructor() && fn->ConstructorName().empty(); });
		if (constructor != callable.end()) {
			Consumed argumentsConsumed;
			return arguments.ArgumentPart(**constructor, call, argumentsConsumed) == DartText("()");
		}
		if (std::ranges::any_of(superclass->Functions(), [](const DartFunction* fn) { return fn->IsGenerativeConstructor() && !fn->ConstructorName().empty(); }))
			return false;
	}
	return false;
}

std::optional<DartCall> CallWriter::staticCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	if (DeferredImportPassedTo(code, call) != nullptr && IsCallTo(call, "[dart:core] ::_loadLibrary"))
		if (const auto prefix = arguments.StackObject(call, 0, consumed))
			return DartCall{ prefix->text + ".loadLibrary()" };
	const auto calleeNames = NamesUsedAt({ call->Start() });
	bool isGetter = false;
	if (fn.HasFunctionObject()) {
		const auto& func = dart::Function::Handle(fn.Ptr());
		if (func.IsFactory()) {
			if (IsCallTo(call, "[dart:core] _Double::_Double.fromInteger"))
				if (auto converted = arguments.StackObject(call, 0, consumed))
					return DartCall{ operandText(*converted, kPrimaryPrecedence) + ".toDouble()" };
			const bool isGrowable = IsCallTo(call, "[dart:core] _GrowableList::_GrowableList.of");
			SsaValue* iterable = isGrowable || IsCallTo(call, "[dart:core] _List::_List.of") ? arguments.ObjectWithPassedTypeArguments(call) : nullptr;
			return iterable != nullptr ? toListCall(iterable, isGrowable, consumed) : constructorCall(fn, call, calleeNames, arguments.TypeArgumentsForFactory(call, fn.Class(), consumed), consumed);
		}
		if (func.IsSetterFunction() && func.is_static())
			return staticSetterCall(fn, call, calleeNames, consumed);
		isGetter = func.IsGetterFunction();
		if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || !func.is_static())
			return std::nullopt;
		if (func.is_extension_member())
			return isGetter ? std::nullopt : extensionMemberCall(fn, call, consumed);
	}
	if (const auto* member = fn.HasFunctionObject() ? names.PublicMemberFor(fn.Name(), fn.Class()) : nullptr) {
		Consumed memberConsumed;
		const auto passed = member->isGetter ? std::nullopt : arguments.ArgumentsOf(fn, call, memberConsumed);
		if (member->isGetter || (passed && !passed->HasUnknownArguments() && (int)passed->arguments.size() == member->parameterCount && !arguments.LacksUsedArguments(fn, call))) {
			const auto memberName = names.PublicMemberName(*member, memberConsumed);
			consumed.merge(memberConsumed);
			return DartCall{ member->isGetter ? DartText(memberName) : memberName + CallArguments::Text(passed) };
		}
	}
	const auto name = calleeNames.StaticFunctionName(fn, consumed);
	if (!name)
		return std::nullopt;
	return DartCall{ isGetter ? DartText(*name) : *name + arguments.ArgumentPart(fn, call, consumed) };
}

std::optional<DartCall> CallWriter::staticSetterCall(DartFunction& fn, CallInstr* call, const DartNames& calleeNames, Consumed& consumed) {
	Consumed setterConsumed;
	const auto name = calleeNames.StaticSetterName(fn, setterConsumed);
	const auto passed = name ? arguments.ArgumentsOf(fn, call, setterConsumed) : std::nullopt;
	if (!passed || passed->arguments.size() != 1)
		return std::nullopt;
	consumed.merge(setterConsumed);
	return DartCall{ *name + " = " + passed->arguments[0].text };
}

std::optional<DartCall> CallWriter::GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed) {
	const auto& cls = *code.ClassOfObjectConstructedBy(call);
	auto* superConstructor = SuperclassConstructor(call, cls);
	auto dart = superConstructor != nullptr ? constructorCallWithSuperArguments(cls, *superConstructor, call, object, consumed)
		: constructorCall(*call->GetFunction()->AsFunction(), call, NamesUsedAt({ object->defAddr }), arguments.TypeArgumentsOfConstructedObject(object, cls, consumed), consumed);
	if (dart)
		dart->text += MovedArgumentsComment(call);
	return dart;
}

std::optional<DartCall> CallWriter::constructorCallWithSuperArguments(const DartClass& cls, DartFunction& superConstructor, CallInstr* call, SsaValue* object, Consumed& consumed) {
	const auto constructorName = superConstructor.ConstructorName();
	if (!IsNameableConstructor(cls, constructorName))
		return std::nullopt;
	consumed.instructions.merge(code.ObjectAllocatedBy(static_cast<CallInstr*>(code.DefinitionOf(object))).instructionAddrs);
	const auto passed = arguments.ArgumentsOf(superConstructor, call, consumed);
	const auto classNames = NamesUsedAt({ object->defAddr });
	const auto type = classNames.ClassName(cls, consumed) + arguments.TypeArgumentsOfConstructedObject(object, cls, consumed);
	auto constructorSuffix = constructorName.empty() ? "" : "." + constructorName;
	if (!cls.IsInternal()) {
		SuperArguments superArguments{ &superConstructor };
		for (const auto& argument : passed ? passed->arguments : std::vector<Expression>{})
			if (argument.argumentName.empty())
				++superArguments.positionalCount;
			else
				superArguments.names.insert(argument.argumentName);
		const auto* source = superConstructor.Class().SourceMethod(superConstructor.Name());
		if (source != nullptr && superArguments.positionalCount > std::ranges::count(source->parameters, false, &SourceClass::MethodParameter::isNamed))
			return std::nullopt;
		if (constructorName.empty())
			constructorSuffix = decompilationContext.fieldsConstructorOfClassId.at(cls.Id()).WithTypeArguments("", "");
		const bool passesNothing = constructorName.empty() && passed && passed->arguments.empty();
		fieldsConstructorCalls.push_back({ &cls, {}, passesNothing ? std::nullopt : std::optional(std::move(superArguments)) });
	}
	return DartCall{ .text = type + constructorSuffix + CallArguments::Text(passed), .namedClass = &cls, .createdType = classNames.UsesDeferredImport() ? std::nullopt : std::optional(type.String()) };
}

std::optional<DartCall> CallWriter::instanceCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	const bool isGetter = func.IsGetterFunction();
	if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter && !func.IsSetterFunction()) || func.is_static() || func.is_extension_member())
		return std::nullopt;
	Consumed receiverConsumed;
	auto receiver = arguments.InstanceReceiver(fn, call, receiverConsumed);
	if (!receiver)
		return std::nullopt;
	// The compiler merges functions with equal code.
	// The call can be meant for one without the ignored parameter, and then the register holds a leftover.
	const bool hasUnknownArguments = !receiverMayRun(call, fn) && arguments.MayPassLeftoverForIgnoredArgument(fn, call);
	const auto passed = isGetter || hasUnknownArguments ? std::nullopt : arguments.ArgumentsOf(fn, call, consumed);
	if (contexts.ThisClass() != nullptr && receiver->expression.text == DartText("this") && contexts.ThisClass()->HasOwnVersionOf(fn))
		receiver->expression.text = "super";
	const auto field = receiver->value != nullptr ? droppedFieldOfThis(receiver->value) : std::nullopt;
	const auto& calleeClass = fn.Class();
	if (field && !mayRunFunctionWithLostName(call, fn) && !readsClassOf(*field) && Util::IsDartIdentifier(calleeClass.Name()) && names.IsNameable(calleeClass) && (&calleeClass.Library() == &contexts.ThisClass()->Library() || calleeClass.NameInOtherLibraries() == calleeClass.Name()))
		consumed.fieldValueClasses.insert({ contexts.ThisClass(), *field, &calleeClass, !code.NullComparisonsOf(receiver->value).empty() });
	const auto publicGetter = isGetter ? names.PublicGetterName(fn) : std::nullopt;
	const auto name = mayRunFunctionWithLostName(call, fn) ? fn.Name() : publicGetter ? *publicGetter : names.FunctionName(fn, consumed);
	auto dart = isGetter ? DartCall{ operandText(receiver->expression, kPrimaryPrecedence) + "." + name } : memberCall(receiver->expression, name, passed);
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
	const auto passed = arguments.DispatchArguments(call, *member, consumed);
	auto dart = memberCall(*receiver, member->name, passed);
	if (!dart && decompilationContext.SdkMemberCalledBy(call) != nullptr)
		dart = memberCall(*receiver, methodNameFromOffset(call->Offset()), passed);
	if (!dart)
		return std::nullopt;
	if (const auto* fn = passed ? arguments.FunctionUsingMoreArguments(call, *member) : nullptr) {
		consumed.addrsOfFunctionsToAdd.insert(fn->Address());
		dart->text += movedArgumentsComment(*fn);
	}
	return CallText{ std::move(*dart), member->name };
}

std::optional<DartCall> CallWriter::memberCall(const Expression& receiver, const std::string& name, const std::optional<CallArguments::PassedArguments>& passed) const {
	if (Util::IsDartIdentifier(name))
		return DartCall{ operandText(receiver, kPrimaryPrecedence) + "." + name + CallArguments::Text(passed) };
	if (!passed || passed->argumentsComment != "")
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
	const auto members = values.Types().MembersCalledBy(call);
	if (members.empty())
		return DispatchedMember{ methodNameFromOffset(call->Offset()) };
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

// Returns the Dart of a call to a getter of an extension, such as `ContextRefExt(arg0).ref` or `IterableExtensions<String>(arg0).firstOrNull`,
// or to a member that dart/ declares as a static method that takes the receiver first, such as `FilePathStringExt.guessFileType(arg0)`.
// Returns null for the other members of an extension of the SDK or Flutter, such as those of dart:core's EnumByName.
std::optional<DartCall> CallWriter::extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
	const auto member = extensionMember(fn.Name());
	if (!member || !Util::IsDartIdentifier(member->extension) || !Util::IsDartIdentifier(member->name))
		return std::nullopt;
	const bool isInDartFolder = fn.GetAnalyzedData() != nullptr;
	if (!isInDartFolder && (!fn.IsExtensionInstanceGetter() || member->extension.starts_with('_')))
		return std::nullopt;
	if (isInDartFolder && !isDeclaredAsExtensionGetter(fn, decompilationContext.TypeArgumentCountFromCallers(fn))) {
		consumed.namedFunctions.insert(&fn);
		return DartCall{ member->extension + "." + member->name + arguments.ArgumentPart(fn, call, consumed) };
	}
	const auto passed = arguments.ArgumentsOf(fn, call, consumed);
	if (!passed)
		return std::nullopt;
	consumed.namedFunctions.insert(&fn);
	const auto receiver = passed->arguments.empty() ? "null /* no receiver passed */" : passed->arguments.front().text;
	return DartCall{ member->extension + passed->typeArguments + "(" + receiver + ")." + member->name };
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
// A private constructor of the SDK is written as the public factory that only calls it, such as `RegExp(...)` for `_RegExp(...)`.
std::optional<DartCall> CallWriter::constructorCall(DartFunction& fn, CallInstr* call, const DartNames& classNames, const DartText& typeArguments, Consumed& consumed) {
	const auto& objectCls = fn.Class();
	const auto* publicFactory = objectCls.PublicFactoryFor(fn.ConstructorName());
	const auto& cls = publicFactory != nullptr ? *publicFactory->cls : objectCls;
	const auto constructorName = publicFactory != nullptr ? publicFactory->name : fn.ConstructorName();
	if (!IsNameableConstructor(cls, constructorName))
		return std::nullopt;
	auto passed = arguments.ArgumentsOf(fn, call, consumed);
	if (passed)
		passed->typeArguments = {};
	if (publicFactory != nullptr && !publicFactory->addedArgument.empty()) {
		if (!passed)
			passed = CallArguments::PassedArguments{ .argumentsComment = UnknownPart::Arguments };
		passed->arguments.push_back(literal(publicFactory->addedArgument));
	}
	const auto className = classNames.ClassName(cls, consumed);
	const auto type = className + typeArguments;
	return DartCall{ .text = type + (constructorName.empty() ? "" : "." + constructorName) + CallArguments::Text(passed), .namedClass = &cls, .createdType = classNames.UsesDeferredImport() ? std::nullopt : std::optional(type.String()) };
}

std::optional<int32_t> CallWriter::droppedFieldOfThis(const SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	if (load == nullptr || !contexts.IsThis(code.ValueReadAt(load->Start(), load->objReg)))
		return std::nullopt;
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	return contexts.ThisClass()->HoldsDroppedField(offset) ? std::optional(offset) : std::nullopt;
}

bool CallWriter::readsClassOf(int32_t droppedField) {
	return std::ranges::any_of(code.All(), [&](const auto& il) {
		const auto* object = code.ObjectWithClassReadBy(il);
		return object != nullptr && droppedFieldOfThis(object) == droppedField;
	});
}

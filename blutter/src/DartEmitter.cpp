#include "pch.h"
#include "DartEmitter.h"
#include "CapturedThis.h"
#include "DartSignature.h"
#include "ExprDag.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "Ssa.h"
#include "il.h"
#include "DartFunction.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartLibrary.h"
#include "DartStatements.h"
#include "Util.h"
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

bool needsNoStatement(ILInstr* il) {
	switch (il->Kind()) {
	// Frame scaffolding that produces no statement, and pure value defs that fold into an expression.
	case ILInstr::EnterFrame:
	case ILInstr::LeaveFrame:
	case ILInstr::AllocateStack:
	case ILInstr::CheckStackOverflow:
	case ILInstr::SaveRegister:
	case ILInstr::RestoreRegister:
	case ILInstr::SetupParameters:
	case ILInstr::InitAsync:
	case ILInstr::DecompressPointer:
	case ILInstr::Return:
	case ILInstr::MoveReg:
	case ILInstr::BinaryDoubleOp:
	case ILInstr::NegateDouble:
	case ILInstr::Int64ToDouble:
	case ILInstr::BoxInt64:
	case ILInstr::LoadStackSlot:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
	case ILInstr::LoadArrayElement:
	case ILInstr::LoadClassId:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::LoadInt32:
	case ILInstr::Compare:
	case ILInstr::Select:
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp:
	// A branch becomes an if statement, is part of an expression or makes no difference, or the function isn't written as Dart.
	case ILInstr::ConditionalBranch:
		return true;
	case ILInstr::LoadValue:
		// A real LoadValueInstr defines a register; StoreObjectPoolInstr shares this kind but writes
		// into the pool, so it defines no register and its write would be dropped.
		return il->GetRegisterLoad().reg.IsSet();
	case ILInstr::Unknown: {
		// A jump only moves along the control flow the statements write,
		// and a store barrier (dmb ishst) only orders the stores to an allocated object.
		const auto id = static_cast<UnknownInstr*>(il)->machineInstr.id;
		return id == ARM64_INS_B || id == ARM64_INS_DMB;
	}
	default:
		// Calls, stores, barriers, static-field reads and writes, casts, allocations,
		// branches and any kind not modelled above: a side effect or value the emitter would drop.
		return false;
	}
}

const DartText ReturnWithoutValue = "return;";

DartText returnStatement(const DartText& value) {
	return "return " + value + ";";
}

std::string unknownArgumentPart() {
	return std::format("({})", UnknownArguments);
}

// The result of `value ?? fallback`, and the Dart after the value, such as ` ?? "light"`.
struct NullReplacement {
	SsaValue* result;
	DartText ifNullSuffix;
};

struct CheckedReadStatement {
	DartText text;
	SsaValue* value;
	std::optional<std::string> suggestedName;
};

struct BinaryOperator {
	int precedence;
	std::string resultNamePrefix;
};

const std::map<std::string, BinaryOperator> kBinaryOperators = {
	{ "==", { kEqualityPrecedence, "equals" } },
};

std::string fieldNameFromOffset(int32_t offset) {
	return std::format("field_{:x}", offset);
}

Expression asDouble(const Expression& value) {
	if (!value.isInt)
		return value;
	return { operandText(value, kPrimaryPrecedence) + ".toDouble()", kPrimaryPrecedence };
}

// A variable for a value that depends on the path by which the code reached its block.
struct JoinVariable {
	struct Assignment {
		DartText text;
		Consumed consumed;
	};
	std::string name;
	// The type it is declared with, such as `MarkdownStyleSheet` or `dynamic`.
	std::string type;
	std::map<int, Assignment> assignmentAfterBlock;
};

// A value that a statement written as Dart computes, such as the result of a call, which can be read from a variable.
struct NamedResult {
	std::string suggestedName;
	uint64_t statementAddr;
	// The type of the object, when the statement creates it.
	std::optional<std::string> createdType;
	// The variable's name, once something reads it.
	std::optional<std::string> variable;
};

// Returns whether a parameter of the type may hold a double, which Dart may pass unboxed in a floating-point register.
bool mayHoldDouble(const dart::AbstractType& type) {
	return !type.HasTypeClass() || dart::Type::Handle(dart::Type::Double()).IsSubtypeOf(type, dart::Heap::kNew);
}

// Writes values a function computes as Dart expressions,
// collecting the addresses of the instructions that an expression stands for in its place.
class FunctionValues {
public:
	FunctionValues(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass,
		const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
		const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
		const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject,
		const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure, const std::function<bool(const DartClass&)>& isNameable,
		FunctionContexts& contexts)
		: code(code), cfg(code.Cfg()), il_insns(code.All()), reaching(code.Reaching()), params(params), signature(signature), isRecovered(isRecovered), libraryOfPrivateNames(libraryOfPrivateNames), thisClass(thisClass),
		getterOrOperatorNameOfSelector(getterOrOperatorNameOfSelector), staticFieldAt(staticFieldAt), dispatchTargetsAt(dispatchTargetsAt),
		stackArgumentCount(stackArgumentCount), constantObject(constantObject), nameOfClosure(nameOfClosure), isNameable(isNameable), contexts(contexts), takenNames(contexts.VariableNames()) {
		for (const auto& param : params.params)
			takenNames.insert(param.name);
		for (const auto& name : std::views::values(nameOfClosure))
			takenNames.insert(name);
		for (const auto& il : il_insns)
			if (const auto* field = il->Kind() == ILInstr::StoreStaticField ? staticFieldAt(static_cast<StoreStaticFieldInstr*>(il.get())->fieldOffset) : nullptr;
				field != nullptr && field->cls.IsTopClass())
				takenNames.insert(field->Name());
		// The code of a late field read loads the field's Field object.
		for (const auto& il : il_insns)
			if (const auto load = il->GetRegisterLoad(); load.value != nullptr && load.value->RawTypeId() == dart::kFieldCid)
				if (const auto& field = static_cast<VarField*>(load.value)->field; field.cls.IsTopClass())
					takenNames.insert(field.Name());
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::Int64ToDouble)
				if (SsaValue* value = code.ValueReadAt(il->Start(), static_cast<Int64ToDoubleInstr*>(il.get())->srcReg))
					unboxedInts.insert(value);
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::BoxInt64)
				if (SsaValue* value = code.ValueReadAt(il->Start(), static_cast<BoxInt64Instr*>(il.get())->srcReg))
					unboxedInts.insert(value);
		std::set<uint64_t> constructedAllocations;
		for (const auto& il : il_insns)
			if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
				if (SsaValue* object = constructedObject(call))
					constructedAllocations.insert(object->defAddr);
		for (const auto& il : il_insns)
			if (auto creation = !constructedAllocations.contains(il->Start()) ? FindObjectCreation(code, il.get(), fieldsConstructorOfClassId) : nullptr)
				operations.Add(std::move(creation));
		for (const int block : cfg.PostOrder())
			if (const auto check = code.NullCheckAtEndOf(block)) {
				nullChecksOf[check->value].push_back(*check);
				nullCheckAddrs.insert(check->instructionAddrs.begin(), check->instructionAddrs.end());
			}
		for (const auto& il : il_insns)
			if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call)) {
				if (auto lookup = FindMapLookup(code, call))
					operations.Add(std::move(lookup));
				if (auto list = FindListLiteral(code, params, isRecovered, call))
					operations.Add(std::move(list));
			}
	}

	ValueWriter ObjectValueWriter() {
		return [this](SsaValue* value, Consumed& consumed) { return ObjectValue(value, consumed); };
	}

	// Returns the name by which the code names the class, which is that of its typedef for a private class of another library.
	std::string ClassName(const DartClass& cls, Consumed& consumed) const {
		if (&cls.Library() == libraryOfPrivateNames || cls.NameInOtherLibraries() == cls.Name()) {
			consumed.namedClasses.insert(&cls);
			return cls.Name();
		}
		consumed.aliasedClasses.insert(&cls);
		return cls.NameInOtherLibraries();
	}

	const Operations& AllOperations() const { return operations; }

	const Operation* OperationWrittenAt(uint64_t addr) const { return operations.WrittenAt(addr); }

	uint64_t StatementAddr(SsaValue* value) const { return namedResults.at(withoutIntBox(value)).statementAddr; }

	// Returns the Dart of the int that an unboxed value holds: a parameter that the function unboxes,
	// or one that it gets unboxed, as the function's boxing or conversion of it to a double shows.
	std::optional<std::string> IntValue(SsaValue* value, Consumed& consumed) {
		if (value->kind == SsaValue::Def)
			if (auto* unbox = code.InstructionOfKindAt<LoadInt32Instr>(value->defAddr, ILInstr::LoadInt32); unbox != nullptr && (int)unbox->dstReg == value->var.reg) {
				SsaValue* source = code.ValueReadAt(unbox->Start(), unbox->srcObjReg);
				if (source == nullptr)
					return std::nullopt;
				const auto variable = capturedVariableRead(source, std::nullopt, consumed);
				return variable ? variable : paramText(source, consumed);
			}
		return unboxedInts.contains(value) ? paramText(value, consumed) : std::nullopt;
	}

	std::optional<Expression> ObjectValue(SsaValue* value, Consumed& consumed) {
		const bool isNullChecked = nullChecksOf.contains(value);
		const bool isCheckedWhereRead = isNullChecked && isNullCheckedWhereRead(value);
		if (isNullChecked && !isCheckedWhereRead && !isInPromotableVariable(value))
			return std::nullopt;
		auto object = valueBeforeNullCheck(value, std::nullopt, consumed);
		if (object && isCheckedWhereRead) {
			consumeNullChecks(value, consumed);
			return Expression{ operandText(*object, kPrimaryPrecedence) + "!", kPrimaryPrecedence };
		}
		return object;
	}

	std::optional<Expression> valueBeforeNullCheck(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) {
		if (const auto variable = ResultVariable(value)) {
			consumed.results.insert(value);
			return Expression{ *variable, kPrimaryPrecedence };
		}
		if (value->kind == SsaValue::RecordField) {
			const auto record = ObjectValue(value->operands[0], consumed);
			return record ? std::optional(Expression{ record->text + "." + value->operands[0]->fieldNames[value->var.reg], kPrimaryPrecedence }) : std::nullopt;
		}
		if (value->kind == SsaValue::Record)
			return recordLiteral(*value, consumed);
		if (auto expression = constantOrParameter(value, consumed))
			return expression;
		if (auto object = ConstantObject(LoadedConstant(value), consumed))
			return object;
		if (SsaValue* intInBox = withoutIntBox(value); intInBox != value) {
			const auto text = IntValue(intInBox, consumed);
			auto number = text ? Expression{ *text, kPrimaryPrecedence } : fieldRead(intInBox, readAddr, consumed);
			if (number)
				consumed.instructions.insert(value->defAddr);
			return number;
		}
		if (auto closure = createdClosure(value, consumed))
			return closure;
		if (auto field = lateField(value, consumed))
			return field;
		if (auto field = fieldRead(value, readAddr, consumed))
			return field;
		if (auto number = boxedDouble(value, consumed))
			return number;
		return joinedValue(value, consumed);
	}

	// Returns the Dart of a call to a top-level function, a static method, a factory or a function without a name,
	// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(arg0)`, with the class of a static method or factory, or the function of the others.
	std::optional<DartCall> StaticCall(CallInstr* call, Consumed& consumed) {
		if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
			return std::nullopt;
		auto* fn = static_cast<DartFunction*>(call->GetFunction());
		const auto arguments = [&] { return argumentPart(*fn, call, consumed).value_or(unknownArgumentPart()); };
		if (fn->Name() == "__unknown_function__")
			return DartCall{ std::format("fn_{:#x}", fn->Address()) + arguments(), nullptr, fn };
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
		const auto nameAndArguments = isGetter ? DartText(fn->Name()) : fn->Name() + arguments();
		if (cls.IsTopClass())
			return DartCall{ nameAndArguments, nullptr, fn };
		return DartCall{ ClassName(cls, consumed) + "." + nameAndArguments, &cls };
	}

	// Returns the Dart of a call to a member of an extension as dart/ declares it:
	// a getter of the receiver, such as `ContextRefExt(arg0).ref`, or a static method that takes the receiver first, such as `FilePathStringExt.guessFileType(arg0)`.
	// A function that wasn't analyzed is of a library that dart/ doesn't write, such as dart:core's EnumByName, whose members aren't declared that way.
	std::optional<DartCall> extensionMemberCall(DartFunction& fn, CallInstr* call, Consumed& consumed) {
		if (fn.GetAnalyzedData() == nullptr)
			return std::nullopt;
		const auto member = extensionMember(fn.Name());
		if (!member || !Util::IsDartIdentifier(member->extension) || !Util::IsDartIdentifier(member->name))
			return std::nullopt;
		const bool isPrivate = member->extension.starts_with('_') || member->name.starts_with('_');
		if (isPrivate && &fn.Class().Library() != libraryOfPrivateNames)
			return std::nullopt;
		if (!isDeclaredAsExtensionGetter(fn))
			return DartCall{ .text = member->extension + "." + member->name + argumentPart(fn, call, consumed).value_or(unknownArgumentPart()), .namedFunction = &fn };
		const auto receiver = extensionGetterReceiver(call, consumed);
		if (!receiver)
			return std::nullopt;
		return DartCall{ .text = member->extension + "(" + receiver->text + ")." + member->name, .namedFunction = &fn };
	}

	// Returns the object that the call initializes, when the function allocated it as an object of the constructor's class.
	// The classes differ when the compiler inlined the constructor of a subclass, which leaves the call of the superclass's constructor.
	SsaValue* constructedObject(CallInstr* call) const {
		if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
			return nullptr;
		auto* fn = static_cast<DartFunction*>(call->GetFunction());
		if (fn->Ptr() == dart::Function::null() || !dart::Function::Handle(fn->Ptr()).IsGenerativeConstructor())
			return nullptr;
		SsaValue* object = code.ArgumentIn(call, A64::Register::R1);
		ILInstr* allocation = object != nullptr && object->kind == SsaValue::Def ? code.InstructionAt(object->defAddr) : nullptr;
		if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != fn->Class().Id())
			return nullptr;
		return object;
	}

	// Returns the Dart of a constructor call that initializes the object, such as `UnwatchManager(this)`.
	std::optional<DartCall> GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed) {
		return constructorCall(*call->GetFunction()->AsFunction(), call, code.ConstantReadAt(object->defAddr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }), consumed);
	}

	// Returns the Dart of a call of a constructor, such as `UnwatchManager(this)` or `List<WindowListener>.from(arg0)`.
	// typeArguments is the constant with the type arguments of the object, or null when they aren't constant.
	// A private constructor of the SDK is written as the public factory that only calls it, such as `RegExp(...)` for `_RegExp(...)`.
	std::optional<DartCall> constructorCall(DartFunction& fn, CallInstr* call, const VarValue* typeArguments, Consumed& consumed) {
		const auto& objectCls = fn.Class();
		const auto& publicFactory = fn.PublicFactoryCallingIt();
		const auto& cls = publicFactory ? *publicFactory->cls : objectCls;
		const auto constructorName = publicFactory ? publicFactory->name : fn.Name().substr(std::min(objectCls.Name().size() + 1, fn.Name().size()));
		const bool isPrivateToOtherLibrary = constructorName.starts_with('_') && &cls.Library() != libraryOfPrivateNames;
		if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || isPrivateToOtherLibrary)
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
		const auto arguments = argumentPart(fn, call, consumed).value_or(unknownArgumentPart());
		const auto className = ClassName(cls, consumed);
		return DartCall{ .text = className + typesText + (constructorName.empty() ? "" : "." + constructorName) + arguments, .namedClass = &cls,
			.createdType = className + typesText };
	}

	// Returns the Dart of a direct call to an instance method or getter, such as `(arg0 / 1000.0).toStringAsFixed(1)` or `arg0.isFirst`.
	// The receiver comes in r1.
	std::optional<DartCall> InstanceCall(CallInstr* call, Consumed& consumed) {
		auto* callee = call->GetFunction();
		if (callee == nullptr || callee->IsStub())
			return std::nullopt;
		auto* fn = static_cast<DartFunction*>(callee);
		const auto& func = dart::Function::Handle(fn->Ptr());
		const bool isGetter = func.IsGetterFunction();
		if ((func.kind() != dart::UntaggedFunction::kRegularFunction && !isGetter) || func.is_static() || func.is_extension_member() || !Util::IsDartIdentifier(fn->Name()))
			return std::nullopt;
		// A call that passes an arguments descriptor to a getter is meant for another function, whose equal code the compiler merged with the getter's.
		if (isGetter && argumentsInDescriptor(call))
			return std::nullopt;
		const auto described = writableDescribedArguments(*fn, call);
		// A function that wasn't analyzed is of a library with a dart: URL or of Flutter, which dart/ doesn't write, so a call can't name a private one.
		// Nor is it known where a call to one that stores arguments on the stack passes the receiver, unless an arguments descriptor counts them.
		if (fn->GetAnalyzedData() == nullptr && (fn->Name().starts_with('_') || (!described && code.HasStackArguments(call))))
			return std::nullopt;
		Consumed receiverConsumed;
		std::optional<Expression> receiver;
		SsaValue* receiverValue = described && described->count == described->stackCount ? nullptr : code.ArgumentIn(call, A64::Register::R1);
		if (described)
			receiver = describedArgument(call, *described, 0, receiverConsumed);
		else if (receiverValue != nullptr)
			receiver = ObjectValue(receiverValue, receiverConsumed);
		if (!receiver)
			return std::nullopt;
		const auto arguments = isGetter ? DartText() : argumentPart(*fn, call, consumed).value_or(unknownArgumentPart());
		consumed.merge(receiverConsumed);
		if (thisClass != nullptr && receiver->text == DartText("this") && thisClass->Overrides(*fn))
			receiver->text = "super";
		const auto field = receiverValue != nullptr ? droppedFieldOfThis(receiverValue) : std::nullopt;
		const auto& calleeClass = fn->Class();
		if (field && Util::IsDartIdentifier(calleeClass.Name()) && isNameable(calleeClass) && (&calleeClass.Library() == &thisClass->Library() || calleeClass.NameInOtherLibraries() == calleeClass.Name()))
			consumed.fieldValueClasses.insert({ thisClass, *field, &calleeClass, isComparedWithNull(receiverValue) });
		return DartCall{ operandText(*receiver, kPrimaryPrecedence) + "." + fn->Name() + arguments };
	}

	struct DispatchCallText {
		DartText text;
		std::string calleeName;
	};

	// Returns the Dart of a call through the dispatch table, such as `arg0.hashCode` or `arg0 == arg1`,
	// on the object the call's class id was loaded from.
	// A binary operator's second operand is the last argument, which is in the stack slot at SP.
	std::optional<DispatchCallText> DispatchCall(GdtCallInstr* call, Consumed& consumed) {
		SsaValue* classId = code.ValueReadAt(call->Start(), A64::Register::R0);
		if (classId->kind != SsaValue::Def)
			return std::nullopt;
		auto* load = code.InstructionOfKindAt<LoadClassIdInstr>(classId->defAddr, ILInstr::LoadClassId);
		if (load == nullptr || (int)load->cidReg != classId->var.reg)
			return std::nullopt;
		const auto receiver = ObjectAt(load->Start(), load->objReg, consumed);
		if (!receiver)
			return std::nullopt;
		if (const auto& descriptor = dart::Array::Handle(argumentsDescriptor(call)); !descriptor.IsNull()) {
			const auto targets = dispatchTargetsAt(call->Offset());
			const auto* target = targets ? targetTakingArguments(*targets, dart::ArgumentsDescriptor(descriptor)) : nullptr;
			const auto arguments = target != nullptr && writableDescribedArguments(*target->registeredFunction, call) ? argumentPart(*target->registeredFunction, call, consumed) : std::nullopt;
			if (!arguments)
				return std::nullopt;
			return DispatchCallText{ operandText(*receiver, kPrimaryPrecedence) + "." + target->name + *arguments, target->name };
		}
		const auto name = getterOrOperatorNameOfSelector.find(call->Offset());
		if (name == getterOrOperatorNameOfSelector.end())
			return std::nullopt;
		if (Util::IsDartIdentifier(name->second))
			return DispatchCallText{ operandText(*receiver, kPrimaryPrecedence) + "." + name->second, name->second };
		const auto binaryOperator = kBinaryOperators.find(name->second);
		const auto argumentStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
		if (binaryOperator == kBinaryOperators.end() || argumentStore == reaching.stackArgumentAtCall.end())
			return std::nullopt;
		SsaValue* argument = code.ValueReadAt(argumentStore->second.first, A64::Register::Value{ argumentStore->second.second });
		if (argument == nullptr)
			return std::nullopt;
		const auto operand = ObjectValue(argument, consumed);
		if (!operand)
			return std::nullopt;
		const int operandPrecedence = binaryOperator->second.precedence + 1;
		return DispatchCallText{ operandText(*receiver, operandPrecedence) + " " + name->second + " " + operandText(*operand, operandPrecedence), name->second };
	}

	// Returns the Dart of a map literal when the call creates one.
	// Dart passes Map._fromLiteral the type arguments and an array of the keys and values on the stack.
	std::optional<DartText> MapLiteral(CallInstr* call, Consumed& consumed) {
		if (!IsCallTo(call, kMapFromLiteral))
			return std::nullopt;
		const auto* typeArguments = code.StackArgumentConstant(call, 1);
		if (typeArguments == nullptr)
			return std::nullopt;
		const auto entries = mapEntries(call, consumed);
		if (!entries)
			return std::nullopt;
		const auto typesText = TypeArgumentsText(*typeArguments, 2, consumed);
		if (!typesText)
			return std::nullopt;
		return *typesText + "{" + *entries + "}";
	}

	std::optional<DartText> FieldStore(StoreFieldInstr* store, Consumed& consumed) {
		SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
		const auto field = object != nullptr ? fieldAccessText(object, (int32_t)store->offset + dart::kHeapObjectTag, true, consumed) : std::nullopt;
		const auto value = field ? storedValue(store->Start(), store->valReg, consumed) : std::nullopt;
		return value ? std::optional(*field + " = " + *value) : std::nullopt;
	}

	std::optional<DartText> CapturedVariableStore(StoreFieldInstr* store, Consumed& consumed) {
		const auto variable = contexts.VariableAt(store);
		const auto value = variable ? storedValue(store->Start(), store->valReg, consumed) : std::nullopt;
		if (!value)
			return std::nullopt;
		if (*value == DartText(variable->name))
			return DartText();
		const std::string declaration = !contexts.IsDeclaration(store) ? "" : variable->isFinal ? "final " : "dynamic ";
		return declaration + variable->name + " = " + *value;
	}

	std::optional<DartText> VariableDeclarations(ILInstr* il) const {
		if (!IsCallTo(il, "AllocateContextStub"))
			return std::nullopt;
		DartText names;
		for (const auto& name : contexts.UndeclaredVariables(code.ResultOfCallAt(il->Start())))
			names += (names == "" ? "dynamic " : ", ") + name;
		return names;
	}

	bool NeedsVariable(SsaValue* closure, const DartFunction& fn) const {
		return !isAnonymous(fn) || useAddrs(closure).size() + std::ranges::count(closure->users, nullptr, &SsaValue::replacedBy) != 1;
	}

	// Returns the Dart of a store to a static field or top-level variable, such as `AppConfig.config = newMap`, when both the field and the value can be written.
	// Final fields are left out, because the code that initializes one also checks that it isn't set yet.
	std::optional<DartText> StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed) {
		const auto* field = staticFieldAt(store->fieldOffset);
		const auto name = field != nullptr && !field->IsFinal() ? staticFieldName(*field, true, consumed) : std::nullopt;
		const auto value = storedValue(store->Start(), store->valReg, consumed);
		return name && value ? std::optional(*name + " = " + *value) : std::nullopt;
	}

	// Returns the Dart of the result of a call to an instance method that a string interpolation reads, when the interpolation is its only use.
	std::optional<DartText> CallResult(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Def || value->var.reg != 0)
			return std::nullopt;
		auto* call = code.InstructionOfKindAt<CallInstr>(value->defAddr, ILInstr::Call);
		if (call == nullptr || useAddrs(value).size() != 1)
			return std::nullopt;
		Consumed callConsumed;
		const auto instanceCall = InstanceCall(call, callConsumed);
		if (!instanceCall || HasUnknownArguments(instanceCall->text))
			return std::nullopt;
		consumed.merge(callConsumed);
		consumed.instructions.insert(call->Start());
		return instanceCall->text;
	}

	// Returns whether every call and field store from the first instruction that an interpolation or its elements stand for up to the return at returnAddr
	// is also one they stand for, and that the call that builds the string and those of the elements are in the same block as the return.
	// The instructions that allocate and fill the interpolation's array can be in other blocks, as boxing an int that is an element starts a new block.
	bool RunsInOrder(const std::set<uint64_t>& interpolationAddrs, const std::set<uint64_t>& elementsConsumed, uint64_t returnAddr) const {
		auto consumed = interpolationAddrs;
		consumed.insert(elementsConsumed.begin(), elementsConsumed.end());
		const uint64_t interpolateCallAddr = *interpolationAddrs.rbegin();
		const int returnBlock = code.BlockOf(returnAddr);
		return std::ranges::none_of(il_insns, [&](const auto& il) {
			const bool fillsArray = il->Start() != interpolateCallAddr && interpolationAddrs.contains(il->Start());
			return il->Start() >= *consumed.begin() && il->Start() < returnAddr && mayChangeFields(il.get()) && !fillsArray
				&& !(consumed.contains(il->Start()) && code.BlockOf(il->Start()) == returnBlock);
		});
	}

	bool ConsumeNullCheckOfResult(SsaValue* result, uint64_t statementAddr, Consumed& consumed) {
		const auto checks = nullChecksOf.find(result);
		if (checks == nullChecksOf.end() || checks->second.size() != 1)
			return false;
		if (!reachesAnyBeforeFieldChange(statementAddr, { checks->second.front().compareAddr }))
			return false;
		consumeNullChecks(result, consumed);
		nullChecksOf.erase(checks);
		return true;
	}

	std::optional<CheckedReadStatement> NullCheckStatement(ILInstr* compare, Consumed& consumed) {
		const auto check = code.NullCheckAtEndOf(code.BlockOf(compare->Start()));
		if (!check || check->compareAddr != compare->Start() || isNullCheckedWhereRead(check->value))
			return std::nullopt;
		const auto object = valueBeforeNullCheck(check->value, compare->Start(), consumed);
		if (!object)
			return std::nullopt;
		consumed.instructions.insert(check->instructionAddrs.begin(), check->instructionAddrs.end());
		CheckedReadStatement statement{ operandText(*object, kPrimaryPrecedence) + "!", check->value };
		if (isInPromotableVariable(check->value))
			return statement;
		statement.suggestedName = variableNameForFieldValue(check->value);
		if (!statement.suggestedName || nullChecksOf.at(check->value).size() != 1 || !isReadOnlyAfterNullChecks(check->value))
			return std::nullopt;
		nullChecksOf.erase(check->value);
		return statement;
	}

	// Lets the expressions written after this read the value from a variable, which the statement at the address sets.
	void AddNamedResult(SsaValue* value, uint64_t statementAddr, const std::string& name, std::optional<std::string> createdType = std::nullopt) {
		namedResults.insert_or_assign(value, NamedResult{ name, statementAddr, std::move(createdType), std::nullopt });
	}

	void AddNamedClosure(SsaValue* closure, uint64_t statementAddr, const std::string& name) {
		AddNamedResult(closure, statementAddr, name);
		takenNames.erase(name);
	}

	// Returns the awaited value when it is the result of a call that `await` can be written in front of, as in `await this.stopServer()`, or null:
	// nothing else uses the result, and no other call or field store runs in between.
	SsaValue* CallResultOnlyAwaited(const ILInstr* await) const {
		SsaValue* value = code.ValueReadAt(await->Start(), A64::Register::R0);
		const auto result = namedResults.find(value);
		if (result == namedResults.end() || useAddrs(value).size() != 1 || std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0
			|| code.BlockOf(result->second.statementAddr) != code.BlockOf(await->Start())
			|| code.AnyInstructionBetween(result->second.statementAddr, await->Start(), callsOrStoresField))
			return nullptr;
		return value;
	}

	const std::string& SuggestedName(SsaValue* value) const { return namedResults.at(value).suggestedName; }

	// Returns the replacement when the code only uses the value as `value ?? fallback`, and the fallback can be written as Dart.
	std::optional<NullReplacement> ReplacementOfNull(const SsaValue* value, Consumed& consumed) const {
		const auto& blocks = cfg.Blocks();
		const int block = code.BlockOf(value->defAddr);
		const auto branch = code.EqualityBranchAtEndOf(block);
		if (!branch || !branch->compare->rhs.IsNull() || useAddrs(value) != std::vector{ branch->compare->Start() }
			|| std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 1)
			return std::nullopt;
		const int nullBlock = code.BlockOf(branch->targetWhereEqual);
		if (blocks[nullBlock].preds != std::vector{ block } || blocks[nullBlock].succs.size() != 1)
			return std::nullopt;
		const int joinBlock = blocks[nullBlock].succs[0];
		const auto& preds = blocks[joinBlock].preds;
		if (preds.size() != 2)
			return std::nullopt;
		// A phi has its operands in the order of the predecessors of its block.
		const int nullIndex = preds[0] == nullBlock ? 0 : 1;
		SsaValue* result = *std::ranges::find(value->users, nullptr, &SsaValue::replacedBy);
		if (result->block != joinBlock || finalReplacement(result->operands[1 - nullIndex]) != value)
			return std::nullopt;
		const auto fallback = constantOrParameter(finalReplacement(result->operands[nullIndex]), consumed);
		return fallback ? std::optional(NullReplacement{ result, " ?? " + fallback->text }) : std::nullopt;
	}

	std::optional<CheckedReadStatement> LateFieldReadStatement(ILInstr* load, Consumed& consumed) {
		const auto def = reaching.defOf.find({ load->Start(), (int)load->ForwardingEffect().written });
		if (def == reaching.defOf.end())
			return std::nullopt;
		SsaValue* loaded = def->second;
		const auto readWithInitializer = std::ranges::find_if(loaded->users, [&](SsaValue* user) { return lateFieldRead(user).has_value(); });
		SsaValue* value = readWithInitializer != loaded->users.end() ? *readWithInitializer : loaded;
		const auto read = lateFieldRead(value);
		if (!read || keepsOrderWhereUsed(*read, value))
			return std::nullopt;
		auto text = lateFieldText(*read, consumed);
		return text ? std::optional(CheckedReadStatement{ std::move(*text), value, fromFirstLetter(fieldOf(*read).Name()) }) : std::nullopt;
	}

	// Returns the name of the variable that holds a value that a statement written as Dart computes.
	std::optional<std::string> ResultVariable(SsaValue* value) {
		const auto result = namedResults.find(withoutIntBox(value));
		if (result == namedResults.end())
			return std::nullopt;
		auto& variable = result->second.variable;
		if (!variable)
			variable = takeName(result->second.suggestedName, takenNames);
		return variable;
	}

	// Returns the Dart of the object the register holds where the instruction at the address reads it.
	std::optional<Expression> ObjectAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
		if (reg == A64::NULL_REG)
			return literal("null");
		if (SsaValue* value = code.ValueReadAt(addr, reg))
			return ObjectValue(value, consumed);
		// The code often loads a constant into a scratch register, which the SSA doesn't track.
		VarValue* constant = code.ConstantReadAt(addr, reg);
		if (auto tearOff = ConstructorTearOff(constant, consumed))
			return tearOff;
		if (auto object = ConstantObject(constant, consumed))
			return object;
		return expressionOf(RenderConstant(constant), consumed);
	}

	const VarValue* LoadedConstant(const SsaValue* value) const {
		ILInstr* load = value->kind == SsaValue::Def ? code.InstructionAt(value->defAddr) : nullptr;
		return load != nullptr && (int)load->GetRegisterLoad().reg == value->var.reg ? load->GetRegisterLoad().value : nullptr;
	}

	// Returns the Dart of a constructor's tear-off that the code loads as a constant, such as `Settings.new` or `Uint8List.fromList`.
	std::optional<Expression> ConstructorTearOff(const VarValue* constant, Consumed& consumed) const {
		if (constant == nullptr || constant->RawTypeId() != dart::kClosureCid)
			return std::nullopt;
		const auto* closure = static_cast<const VarClosure*>(constant);
		const auto& target = dart::Function::Handle(dart::Function::Handle(dart::Closure::Handle(closure->ptr).function()).parent_function());
		if (closure->declaration == nullptr || !(target.IsGenerativeConstructor() || target.IsFactory()))
			return std::nullopt;
		const auto& cls = closure->declaration->Class();
		const std::string name = target.UserVisibleNameCString();
		const auto constructorName = name.substr(std::min(cls.Name().size() + 1, name.size()));
		const bool isPrivateToOtherLibrary = constructorName.starts_with('_') && &cls.Library() != libraryOfPrivateNames;
		if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || isPrivateToOtherLibrary)
			return std::nullopt;
		return Expression{ std::format("{}.{}", ClassName(cls, consumed), constructorName.empty() ? "new" : constructorName), kPrimaryPrecedence };
	}

	std::optional<Expression> ConstantObject(const VarValue* constant, Consumed& consumed) const {
		if (constant == nullptr || constant->RawTypeId() != dart::kInstanceCid)
			return std::nullopt;
		return expressionOf(constantObject(*static_cast<const VarInstance*>(constant)), consumed);
	}

	const JoinVariable& VariableOfJoinedValue(SsaValue* value) const { return joinVariables.at(value); }

private:
	std::optional<Expression> constantOrParameter(SsaValue* value, Consumed& consumed) const {
		return expressionOf(RenderReturnValue(il_insns, reaching, params, isRecovered, value), consumed);
	}

	std::optional<Expression> expressionOf(const ReturnValueRender& render, Consumed& consumed) const {
		if (!render.grounded || !std::ranges::all_of(render.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); }))
			return std::nullopt;
		consumed.add(render);
		auto expression = literal(render.text);
		expression.equalsOnlyItself = render.equalsOnlyItself;
		return expression;
	}

	// Returns the Dart of the value that the instruction at the address stores from the register.
	std::optional<DartText> storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed) {
		const auto value = ObjectAt(storeAddr, valReg, consumed);
		return value ? std::optional(value->text) : std::nullopt;
	}

	// Returns whether the instruction may change a field that the function reads. The field stores of an operation go to an object that it creates.
	bool mayChangeFields(ILInstr* il) const {
		return callsOrStoresField(il) && !(il->Kind() == ILInstr::StoreField && operations.Containing(il->Start()) != nullptr);
	}

	bool mayChangeFieldsBetween(uint64_t from, uint64_t to) const {
		const auto* operation = operations.WrittenAt(to);
		return code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
			return mayChangeFields(il) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start()));
		});
	}

	// Stores to contexts only change captured variables.
	bool mayChangeBefore(uint64_t addr, LoadFieldInstr* load) const {
		const auto variable = contexts.VariableAt(load);
		if (variable && variable->isFinal)
			return false;
		return code.AnyInstructionBetween(load->Start(), addr, [&](ILInstr* il) {
			if (il->Kind() != ILInstr::StoreField)
				return callsOrStoresField(il);
			SsaValue* object = code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg);
			return variable ? contexts.MayBeContext(object) : mayChangeFields(il) && !contexts.IsContext(object);
		});
	}

	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	FnParams& params;
	const dart::FunctionType& signature;
	bool isRecovered;
	const DartLibrary* libraryOfPrivateNames;
	const DartClass* thisClass;
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector;
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt;
	const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt;
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount;
	const std::function<ReturnValueRender(const VarInstance&)>& constantObject;
	const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure;
	const std::function<bool(const DartClass&)>& isNameable;
	FunctionContexts& contexts;
	std::set<std::string> takenNames;
	std::set<SsaValue*> unboxedInts;
	Operations operations;
	std::map<SsaValue*, NamedResult> namedResults;
	std::map<SsaValue*, JoinVariable> joinVariables;
	std::map<SsaValue*, std::vector<NullCheck>> nullChecksOf;
	std::set<uint64_t> nullCheckAddrs;

	void consumeNullChecks(SsaValue* value, Consumed& consumed) const {
		for (const auto& check : nullChecksOf.at(value))
			consumed.instructions.insert(check.instructionAddrs.begin(), check.instructionAddrs.end());
	}

	bool isInPromotableVariable(SsaValue* value) {
		auto* load = code.FieldLoadOf(value);
		const auto captured = load != nullptr ? contexts.VariableAt(load) : std::nullopt;
		Consumed ignored;
		return namedResults.contains(value) || joinVariables.contains(value) || (captured && captured->isFinal) || paramText(value, ignored);
	}

	std::vector<uint64_t> addrsWhereDartReads(const SsaValue* value) const {
		std::vector<uint64_t> addrs;
		for (const uint64_t use : useAddrs(value)) {
			ILInstr* il = code.InstructionAt(use);
			switch (il->Kind()) {
			case ILInstr::MoveReg:
			case ILInstr::StoreFrameSlot:
				break;
			case ILInstr::MoveArgument:
				for (const auto& [callAndSlot, store] : reaching.stackArgumentAtCall)
					if (store.first == use)
						addrs.push_back(callAndSlot.first);
				break;
			case ILInstr::LoadField:
			case ILInstr::LoadClassId:
				if (const auto loaded = reaching.defOf.lower_bound({ use, 0 }); loaded != reaching.defOf.end() && loaded->first.first == use)
					std::ranges::copy(addrsWhereDartReads(loaded->second), std::back_inserter(addrs));
				break;
			default:
				addrs.push_back(use);
			}
		}
		for (const auto* user : value->users)
			if (user->kind == SsaValue::Phi && user->replacedBy == nullptr) {
				const auto preds = cfg.ReachablePreds(user->block);
				for (size_t i = 0; i < preds.size(); ++i)
					if (finalReplacement(user->operands[i]) == value)
						addrs.push_back(cfg.BlockEnd(preds[i]) - 1);
			}
		return addrs;
	}

	std::vector<uint64_t> addrsWhereDartReadsOutsideNullChecks(SsaValue* value) const {
		auto addrs = addrsWhereDartReads(value);
		std::erase_if(addrs, [&](uint64_t addr) { return std::ranges::count(nullChecksOf.at(value), addr, &NullCheck::compareAddr) != 0; });
		return addrs;
	}

	bool isReadOnlyAfterNullChecks(SsaValue* value) const {
		return std::ranges::all_of(addrsWhereDartReadsOutsideNullChecks(value), [&](uint64_t addr) {
			const int block = code.BlockOf(addr);
			return std::ranges::any_of(nullChecksOf.at(value), [&](const NullCheck& check) {
				const int checkBlock = code.BlockOf(check.compareAddr);
				return checkBlock == block ? check.compareAddr < addr : cfg.Dominates(checkBlock, block);
			});
		});
	}

	bool reachesAnyBeforeFieldChange(uint64_t from, const std::vector<uint64_t>& addrs) const {
		std::set<int> visited;
		for (std::optional<int> block = code.BlockOf(from); block && visited.insert(*block).second; ) {
			if (std::ranges::any_of(addrs, [&](uint64_t addr) { return code.BlockOf(addr) == *block && !mayChangeFieldsBetween(from, addr); }))
				return true;
			auto next = cfg.Blocks()[*block].succs;
			std::erase_if(next, [&](int succ) { return cfg.EndsInThrowingStubCall(succ); });
			const int join = cfg.Ipdom()[*block];
			block = next.size() == 1 ? std::optional(next.front()) : join != -1 ? std::optional(join) : std::nullopt;
		}
		return false;
	}

	bool isNullCheckedWhereRead(SsaValue* value) const {
		auto* load = code.FieldLoadOf(value);
		if (!isReadOnlyAfterNullChecks(value) || (load != nullptr && mayChangeBeforeRead(value, load, std::nullopt)))
			return false;
		const auto addrs = addrsWhereDartReadsOutsideNullChecks(value);
		return std::ranges::all_of(nullChecksOf.at(value), [&](const NullCheck& check) { return reachesAnyBeforeFieldChange(check.compareAddr, addrs); });
	}

	// Returns the Dart of a record the function creates, such as `(age: arg1, name: arg0)`, when all its fields can be written.
	std::optional<Expression> recordLiteral(const SsaValue& record, Consumed& consumed) {
		DartText fields;
		for (size_t i = 0; i < record.operands.size(); ++i) {
			const auto field = ObjectValue(record.operands[i], consumed);
			if (!field)
				return std::nullopt;
			const auto& name = record.fieldNames[i];
			const bool isPositional = name == std::format("${}", i + 1);
			fields += (i > 0 ? ", " : "") + (isPositional ? "" : name + ": ") + field->text;
		}
		return Expression{ "(" + fields + ")", kPrimaryPrecedence };
	}

	// Returns the variable for a value that depends on the path the code took, when what every path sets it to can be written as Dart.
	std::optional<Expression> joinedValue(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Phi || cfg.IsLoopHeader(value->block))
			return std::nullopt;
		if (!joinVariables.contains(value)) {
			JoinVariable variable;
			std::vector<std::optional<std::string>> assignedTypes;
			const auto preds = cfg.ReachablePreds(value->block);
			for (size_t i = 0; i < preds.size(); ++i) {
				JoinVariable::Assignment assignment;
				SsaValue* operand = finalReplacement(value->operands[i]);
				const auto assigned = ObjectValue(operand, assignment.consumed);
				if (!assigned || !canBeReadAtEndOf(preds[i], assignment.consumed))
					return std::nullopt;
				assignment.text = assigned->text;
				variable.assignmentAfterBlock.emplace(preds[i], std::move(assignment));
				assignedTypes.push_back(createdOrLiteralType(operand));
			}
			variable.name = takeName("value", takenNames);
			variable.type = commonType(assignedTypes);
			joinVariables.emplace(value, std::move(variable));
		}
		consumed.joinedValues.insert(value);
		return Expression{ joinVariables.at(value).name, kPrimaryPrecedence };
	}

	// Returns the type of a value that a constructor or factory creates or that the function loads as a literal, such as `String` or `Null`.
	std::optional<std::string> createdOrLiteralType(SsaValue* value) const {
		if (const auto result = namedResults.find(value); result != namedResults.end())
			return result->second.createdType;
		ILInstr* load = value->kind == SsaValue::Def ? code.InstructionAt(value->defAddr) : nullptr;
		const VarValue* constant = load != nullptr && (int)load->GetRegisterLoad().reg == value->var.reg ? load->GetRegisterLoad().value : nullptr;
		static const std::unordered_map<int32_t, std::string> literalTypes{
			{ dart::kNullCid, "Null" }, { dart::kBoolCid, "bool" }, { dart::kIntegerCid, "int" }, { dart::kDoubleCid, "double" }, { dart::kStringCid, "String" } };
		const auto type = constant != nullptr ? literalTypes.find(constant->RawTypeId()) : literalTypes.end();
		return type != literalTypes.end() ? std::optional(type->second) : std::nullopt;
	}

	// Returns the type a variable needs to hold values of these types:
	// their one type, nullable when some are `Null`, or `dynamic` otherwise.
	static std::string commonType(const std::vector<std::optional<std::string>>& types) {
		std::set<std::string> nonNullTypes;
		bool hasNull = false;
		for (const auto& type : types) {
			if (!type)
				return "dynamic";
			if (*type == "Null")
				hasNull = true;
			else
				nonNullTypes.insert(*type);
		}
		if (nonNullTypes.size() != 1)
			return "dynamic";
		return *nonNullTypes.begin() + (hasNull ? "?" : "");
	}

	bool canBeReadAtEndOf(int block, const Consumed& expression) const {
		const uint64_t lastAddr = cfg.BlockEnd(block) - 1;
		return std::ranges::all_of(expression.instructions, [&](uint64_t addr) {
			ILInstr* instruction = code.InstructionAt(addr);
			const auto kind = instruction->Kind();
			return kind == ILInstr::BoxInt64 || allocatesClosure(instruction) || nullCheckAddrs.contains(addr)
				|| (kind == ILInstr::LoadField && !mayChangeBefore(lastAddr, static_cast<LoadFieldInstr*>(instruction)));
		});
	}

	// Returns a reference to a closure that the function creates and that is written inside it.
	std::optional<Expression> createdClosure(const SsaValue* value, Consumed& consumed) const {
		ILInstr* allocation = value->kind == SsaValue::Def ? code.InstructionAt(value->defAddr) : nullptr;
		if (allocation == nullptr || !allocatesClosure(allocation) || value != code.ResultOfCallAt(allocation->Start()))
			return std::nullopt;
		const auto* context = code.ConstantReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
		const auto* function = code.ConstantReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg });
		const bool hasContext = context == nullptr || context->RawTypeId() != dart::kNullCid;
		if (function == nullptr)
			return std::nullopt;
		const auto* fn = static_cast<const VarFunctionObject*>(function)->fn;
		if (!nameOfClosure.contains(fn))
			return std::nullopt;
		if (hasContext) {
			const auto createsClosure = [&](const auto& il) {
				const auto* created = allocatesClosure(il.get()) ? code.ConstantReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg }) : nullptr;
				return created != nullptr && static_cast<const VarFunctionObject*>(created)->fn == fn;
			};
			if (const_cast<DartFnBase*>(fn)->AsFunction()->Class().Library().isInternal || !contexts.IsContext(code.ValueReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg }))
				|| std::ranges::count_if(il_insns, createsClosure) != 1)
				return std::nullopt;
			consumed.capturingClosures.insert(fn);
		}
		consumed.instructions.insert(allocation->Start());
		return Expression{ fn, kPrimaryPrecedence };
	}

	bool mayChangeBeforeRead(const SsaValue* value, LoadFieldInstr* load, std::optional<uint64_t> readAddr) const {
		return std::ranges::any_of(readAddr ? std::vector{ *readAddr } : useAddrs(value), [&](uint64_t addr) { return mayChangeBefore(addr, load); });
	}

	std::optional<std::string> capturedVariableRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) const {
		auto* load = code.FieldLoadOf(value);
		const auto variable = load != nullptr ? contexts.VariableAt(load) : std::nullopt;
		if (!variable || mayChangeBeforeRead(value, load, readAddr))
			return std::nullopt;
		consumed.instructions.insert(load->Start());
		return variable->name;
	}

	// Returns the Dart of the field that the value was read from, such as `this._offset` or `arg0.field_10`.
	std::optional<Expression> fieldRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) {
		auto* load = code.FieldLoadOf(value);
		if (load == nullptr)
			return std::nullopt;
		if (isThis(value)) {
			consumed.instructions.insert(load->Start());
			return literal("this");
		}
		if (const auto variable = capturedVariableRead(value, readAddr, consumed))
			return literal(*variable);
		if (mayChangeBeforeRead(value, load, readAddr))
			return std::nullopt;
		SsaValue* object = code.ValueReadAt(load->Start(), load->objReg);
		// A `String` or list keeps its length where objects of other classes keep their fields.
		if (object == nullptr || (!isThis(object) && (load->isKnownSmi || isRecordParameter(object))))
			return std::nullopt;
		auto field = fieldAccessText(object, (int32_t)load->offset + dart::kHeapObjectTag, false, consumed);
		if (!field)
			return std::nullopt;
		consumed.instructions.insert(load->Start());
		return Expression{ std::move(*field), kPrimaryPrecedence };
	}

	std::optional<DartText> fieldAccessText(SsaValue* object, int32_t offset, bool isSetter, Consumed& consumed) {
		const bool isOfThis = isThis(object);
		if (isOfThis ? offset == thisClass->TypeArgumentsOffset() : isKnownClosure(object))
			return std::nullopt;
		const auto objectText = isOfThis ? literal("this") : ObjectValue(object, consumed);
		if (!objectText)
			return std::nullopt;
		const auto name = isOfThis ? nameOfFieldOfThis(offset, isSetter, consumed) : std::nullopt;
		return objectText->text + "." + name.value_or(fieldNameFromOffset(offset));
	}

	std::optional<std::string> variableNameForFieldValue(const SsaValue* value) {
		auto* load = code.FieldLoadOf(value);
		if (load == nullptr)
			return std::nullopt;
		if (const auto variable = contexts.VariableAt(load))
			return variable->name;
		const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
		Consumed ignored;
		const auto name = holdsThis(load->Start(), load->objReg) ? nameOfFieldOfThis(offset, false, ignored) : std::nullopt;
		return name ? fromFirstLetter(*name) : fieldNameFromOffset(offset);
	}

	std::optional<std::string> nameOfFieldOfThis(int32_t offset, bool isSetter, Consumed& consumed) const {
		for (const auto* cls = thisClass; cls != nullptr; cls = cls->Parent())
			if (const auto* field = cls->InstanceField(offset); field != nullptr && field->Ptr() != nullptr && hasUsableName(*field))
				return accessedFieldName(*field, isSetter, consumed);
		return std::nullopt;
	}

	bool isKnownClosure(SsaValue* value) const {
		if (value->kind == SsaValue::Param)
			return params.implicitParamName == "closure" && !params.ArgNumber(value->paramIndex);
		ILInstr* definition = value->kind == SsaValue::Def ? code.InstructionAt(value->defAddr) : nullptr;
		return definition != nullptr && allocatesClosure(definition);
	}

	bool isRecordParameter(SsaValue* value) const {
#ifdef HAS_RECORD_TYPE
		const auto argNumber = RenderReturnValue(il_insns, reaching, params, isRecovered, value).argNumber;
		return argNumber && !signature.IsNull() && *argNumber + signature.num_implicit_parameters() < signature.num_fixed_parameters()
			&& dart::AbstractType::Handle(signature.ParameterTypeAt(*argNumber + signature.num_implicit_parameters())).IsRecordType();
#else
		return false;
#endif
	}

	// A read of a late field: the load of the field, the call to a stub for when the field isn't set,
	// and the address where the code goes on with the field's value.
	struct LateFieldRead {
		ILInstr* load;
		ILInstr* stubCall;
		uint64_t end;
	};

	// Returns the read that the value comes from, when it reads a late field with an initializer.
	// The stub sets the field and returns its value, which meets the loaded value in a phi.
	std::optional<LateFieldRead> lateFieldReadWithInitializer(SsaValue* value) const {
		if (value->kind != SsaValue::Phi || value->operands.size() != 2)
			return std::nullopt;
		ILInstr* load = nullptr;
		ILInstr* stubCall = nullptr;
		for (SsaValue* operand : value->operands) {
			operand = finalReplacement(operand);
			if (operand->kind != SsaValue::Def)
				return std::nullopt;
			if (ILInstr* il = code.InstructionAt(operand->defAddr); il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField)
				load = il;
			else if (IsCallTo(il, "InitLateFinalInstanceFieldStub") || IsCallTo(il, "InitLateInstanceFieldStub")
				|| IsCallTo(il, "InitLateFinalStaticFieldStub") || IsCallTo(il, "InitLateStaticFieldStub"))
				stubCall = il;
		}
		if (load == nullptr || stubCall == nullptr)
			return std::nullopt;
		return LateFieldRead{ load, stubCall, value->defAddr };
	}

	// Returns the read that the value comes from, when it reads a late field without an initializer.
	// The stub throws, and the code jumps to its call when the loaded value shows that the field isn't set.
	std::optional<LateFieldRead> lateFieldReadWithoutInitializer(SsaValue* value) const {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		ILInstr* load = code.InstructionAt(value->defAddr);
		if (load->Kind() != ILInstr::LoadField && load->Kind() != ILInstr::LoadStaticField)
			return std::nullopt;
		const auto branchIt = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Start() > load->Start() && il->Kind() == ILInstr::ConditionalBranch; });
		if (branchIt == il_insns.end() || (*std::prev(branchIt))->Kind() != ILInstr::Compare)
			return std::nullopt;
		auto* compare = static_cast<CompareInstr*>(std::prev(branchIt)->get());
		if (code.ValueReadAt(compare->Start(), compare->lhs.reg) != value)
			return std::nullopt;
		auto* branch = static_cast<ConditionalBranchInstr*>(branchIt->get());
		const int errorBlock = code.BlockOf(branch->trueTarget);
		const auto stubCall = std::ranges::find_if(il_insns, [&](const auto& il) {
			return code.BlockOf(il->Start()) == errorBlock
				&& (IsCallTo(il.get(), "LateInitializationErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "LateInitializationErrorSharedWithFPURegsStub"));
		});
		if (stubCall == il_insns.end())
			return std::nullopt;
		return LateFieldRead{ load, stubCall->get(), branch->falseTarget };
	}

	// A parameter hides a top-level variable of the same name.
	bool hasUsableName(const DartField& field) const {
		const bool isHidden = field.cls.IsTopClass() && std::ranges::any_of(params.params, [&](const FnParamInfo& param) { return param.name == writtenFieldName(field); });
		return !isHidden && Util::IsDartIdentifier(field.Name());
	}

	// Returns the name by which the code reads or sets the field, which is that of an accessor for a private field of another library.
	std::string writtenFieldName(const DartField& field) const {
		return &field.cls.Library() == libraryOfPrivateNames ? field.Name() : field.NameInOtherLibraries();
	}

	std::string accessedFieldName(const DartField& field, bool isSetter, Consumed& consumed) const {
		const auto name = writtenFieldName(field);
		if (name != field.Name())
			consumed.fieldAccessors.insert({ &field, isSetter });
		return name;
	}

	// Returns how Dart names a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	std::optional<std::string> staticFieldName(const DartField& field, bool isSetter, Consumed& consumed) const {
		if (!hasUsableName(field))
			return std::nullopt;
		consumed.staticFields.insert(&field);
		const auto name = accessedFieldName(field, isSetter, consumed);
		return field.cls.IsTopClass() ? name : std::format("{}.{}", ClassName(field.cls, consumed), name);
	}

	// Returns whether Dart evaluates the value before the other values that the operation or call at the address reads.
	bool isEvaluatedFirst(const SsaValue* value, uint64_t addr) const {
		if (const auto* operation = operations.WrittenAt(addr)) {
			const auto readValues = operation->ReadValues();
			return !readValues.empty() && readValues.front() == value;
		}
		auto* call = code.InstructionOfKindAt<CallInstr>(addr, ILInstr::Call);
		return call != nullptr && call->GetFunction() != nullptr && !call->GetFunction()->IsStub() && code.ArgumentIn(call, A64::Register::R1) == value;
	}

	std::optional<LateFieldRead> lateFieldRead(SsaValue* value) const {
		if (auto read = lateFieldReadWithInitializer(value))
			return read;
		return lateFieldReadWithoutInitializer(value);
	}

	// Right before the call to the stub, the code loads the field's Field object.
	const DartField& fieldOf(const LateFieldRead& read) const {
		const auto stubCallIt = std::ranges::find_if(il_insns, [&](const auto& il) { return il.get() == read.stubCall; });
		return static_cast<VarField*>((*std::prev(stubCallIt))->GetRegisterLoad().value)->field;
	}

	// Reading the field can run its initializer or throw, so the order changes when its value is used after a later call or field store,
	// after a later field read, unless it is the first value of a list or object or the first argument of a call,
	// or in a later block than the one that starts where the read ends, as a branch may skip that later block.
	bool keepsOrderWhereUsed(const LateFieldRead& read, SsaValue* value) const {
		const auto wouldChangeOrderAt = [&](uint64_t use) {
			const auto* operation = operations.WrittenAt(use);
			return std::ranges::any_of(il_insns, [&](const auto& il) {
				if (il->Start() < read.end || il->Start() >= use)
					return false;
				const bool isFieldLoad = il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField;
				return (isFieldLoad && !isEvaluatedFirst(value, use))
					|| (callsOrStoresField(il.get()) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start())));
			});
		};
		const int blockAfterRead = code.BlockOf(read.end);
		return std::ranges::none_of(useAddrs(value), [&](uint64_t use) {
			return use >= read.end && (code.BlockOf(use) != blockAfterRead || wouldChangeOrderAt(use));
		});
	}

	// Returns the Dart of a read of a late field: a field of an object, such as `this._unwatchManager`,
	// a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	// Dart makes a static field or top-level variable late when its initializer isn't a constant.
	std::optional<DartText> lateFieldText(const LateFieldRead& read, Consumed& consumed) {
		const auto& field = fieldOf(read);
		if (!hasUsableName(field))
			return std::nullopt;
		DartText text;
		if (read.load->Kind() == ILInstr::LoadField) {
			const auto object = ObjectAt(read.load->Start(), static_cast<LoadFieldInstr*>(read.load)->objReg, consumed);
			if (!object)
				return std::nullopt;
			text = operandText(*object, kPrimaryPrecedence) + "." + accessedFieldName(field, false, consumed);
		}
		else {
			text = *staticFieldName(field, false, consumed);
		}
		for (const auto& il : il_insns)
			if (il->Start() >= read.load->Start() && il->Start() < read.end)
				consumed.instructions.insert(il->Start());
		consumed.instructions.insert(read.stubCall->Start());
		return text;
	}

	std::optional<Expression> lateField(SsaValue* value, Consumed& consumed) {
		const auto read = lateFieldRead(value);
		if (!read || !keepsOrderWhereUsed(*read, value))
			return std::nullopt;
		auto text = lateFieldText(*read, consumed);
		return text ? std::optional(Expression{ std::move(*text), kPrimaryPrecedence }) : std::nullopt;
	}

	bool holdsThis(uint64_t addr, A64::Register reg) { return isThis(code.ValueReadAt(addr, reg)); }

	bool isThis(SsaValue* value) { return thisClass != nullptr && contexts.PathsToThis(value).contains(FieldPath{}); }

	bool isComparedWithNull(const SsaValue* value) const {
		return std::ranges::any_of(il_insns, [&](const auto& il) {
			auto* compare = il->Kind() == ILInstr::Compare ? static_cast<CompareInstr*>(il.get()) : nullptr;
			return compare != nullptr && compare->op == CompareInstr::Op::Cmp && compare->rhs.IsNull() && code.ValueReadAt(compare->Start(), compare->lhs.reg) == value;
		});
	}

	std::optional<int32_t> droppedFieldOfThis(const SsaValue* value) {
		auto* load = code.FieldLoadOf(value);
		if (load == nullptr || !holdsThis(load->Start(), load->objReg))
			return std::nullopt;
		const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
		return thisClass->HoldsDroppedField(offset) ? std::optional(offset) : std::nullopt;
	}

	SsaValue* withoutIntBox(SsaValue* value) const {
		auto* box = value->kind == SsaValue::Def ? code.InstructionOfKindAt<BoxInt64Instr>(value->defAddr, ILInstr::BoxInt64) : nullptr;
		SsaValue* intInBox = box != nullptr && (int)box->objReg == value->var.reg ? code.ValueReadAt(box->Start(), box->srcReg) : nullptr;
		return intInBox != nullptr ? intInBox : value;
	}

	// Returns the addresses of the instructions that use the value: as an operand, as an argument of a call, or to return it.
	// An instruction that is part of an operation uses it where the operation is written.
	std::vector<uint64_t> useAddrs(const SsaValue* value) const {
		std::vector<uint64_t> addrs;
		for (const auto& [use, usedValue] : reaching.useOf)
			if (usedValue == value) {
				if (auto* box = code.InstructionOfKindAt<BoxInt64Instr>(use.first, ILInstr::BoxInt64)) {
					std::ranges::copy(useAddrs(reaching.defOf.at({ box->Start(), (int)box->objReg })), std::back_inserter(addrs));
					continue;
				}
				auto* unbox = code.InstructionOfKindAt<LoadInt32Instr>(use.first, ILInstr::LoadInt32);
				const auto unboxed = unbox != nullptr ? reaching.defOf.find({ unbox->Start(), (int)unbox->dstReg }) : reaching.defOf.end();
				if (unboxed != reaching.defOf.end()) {
					std::ranges::copy(useAddrs(unboxed->second), std::back_inserter(addrs));
					continue;
				}
				const auto* operation = operations.Containing(use.first);
				addrs.push_back(operation != nullptr ? operation->StatementAddr() : use.first);
			}
		for (const auto& [use, usedValue] : reaching.registerAtCall)
			if (usedValue == value)
				addrs.push_back(use.first);
		for (const auto& [returnAddr, returnedValue] : reaching.returnOf)
			if (returnedValue == value || (returnedValue->kind == SsaValue::Record && std::ranges::count(returnedValue->operands, value) != 0))
				addrs.push_back(returnAddr);
		return addrs;
	}

	std::optional<std::string> paramText(SsaValue* value, Consumed& consumed) {
		const auto render = RenderReturnValue(il_insns, reaching, params, isRecovered, value);
		if (render.kind != ReturnValueKind::Param)
			return std::nullopt;
		consumed.add(render);
		return render.text;
	}

	// Returns the registers of the explicit arguments of a call to the function, or nothing when they aren't known:
	// when it has optional or type parameters, when a parameter may hold an unboxed double and the function doesn't show which register it comes in,
	// or when the app lost the function's type and the function may take more arguments than it is known to.
	// The registers of a function that wasn't analyzed are those Dart passes arguments in, in order.
	std::optional<std::vector<A64::Register>> explicitArgumentRegisters(DartFunction& fn, const ILInstr* call) const {
		const auto* analyzed = fn.GetAnalyzedData();
		const auto& sig = signatureOf(fn);
		if (sig.IsNull()) {
			const auto& fromCallers = fn.ArgumentsFromCallers();
			const auto registers = ExplicitParameterRegisters(fn);
			if (!registers || code.HasStackArguments(call) || !PossibleFurtherArgumentRegisters(fn).empty())
				return std::nullopt;
			const bool mayTakeUnreadArguments = ArgumentRegistersOf(fn)->empty() && (fromCallers.maxInCpuRegisters != 0 || fromCallers.maxInFpuRegisters != 0);
			return mayTakeUnreadArguments ? std::nullopt : registers;
		}
		if (sig.IsGeneric() || sig.NumOptionalParameters() != 0)
			return std::nullopt;
		if (sig.NumParameters() == sig.num_implicit_parameters())
			return std::vector<A64::Register>{};
		bool anyParameterMayBeInFpuRegister = false;
		for (int i = sig.num_implicit_parameters(); i < sig.NumParameters(); ++i)
			anyParameterMayBeInFpuRegister = anyParameterMayBeInFpuRegister || (fn.ArgumentsFromCallers().maxInFpuRegisters != 0 && mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i))));
		const int implicitCount = dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
		const int argumentCount = sig.NumParameters() - sig.num_implicit_parameters() + implicitCount;
		std::vector<A64::Register> registers;
		if (analyzed != nullptr && !anyParameterMayBeInFpuRegister)
			registers = analyzed->params.ArgumentRegisters();
		else if (analyzed != nullptr)
			for (const auto& param : analyzed->params.params)
				registers.push_back(param.paramReg);
		else if (!anyParameterMayBeInFpuRegister && !code.HasStackArguments(call))
			for (int i = 0; i < argumentCount && i < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs); ++i)
				registers.push_back(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[i] });
		if ((int)registers.size() != argumentCount || !std::ranges::all_of(registers, &A64::Register::IsSet))
			return std::nullopt;
		registers.erase(registers.begin(), registers.begin() + implicitCount);
		return registers;
	}

	struct DescribedArguments {
		int typeArgumentCount;
		// The number of arguments, the receiver included.
		int count;
		int stackCount;
		std::vector<std::string> names;
	};

	dart::ArrayPtr argumentsDescriptor(const ILInstr* call) const {
		return ArgumentsDescriptorIn(code.ConstantReadAt(call->Start(), A64::Register::R4));
	}

	static bool mayTakeArguments(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
		const auto& func = dart::Function::Handle(target.method);
		if (func.IsGetterFunction() || func.IsImplicitGetterFunction() || func.IsSetterFunction() || func.IsImplicitSetterFunction())
			return false;
		const auto& withType = dart::Function::Handle(functionWithType(func));
		return withType.signature() == dart::FunctionType::null() || withType.AreValidArguments(arguments, nullptr);
	}

	// A call passes an arguments descriptor only through a selector with a generic method or one with optional parameters,
	// and type arguments only to a generic one.
	static bool mayHaveOptionalOrTypeParameters(const DispatchTarget& target, const dart::ArgumentsDescriptor& arguments) {
		const auto& withType = dart::Function::Handle(functionWithType(dart::Function::Handle(target.method)));
		if (withType.signature() == dart::FunctionType::null())
			return true;
		return arguments.TypeArgsLen() != 0 ? withType.IsGeneric() : withType.IsGeneric() || withType.HasOptionalParameters();
	}

	// An offset can hold the methods of unrelated selectors, such as String.contains and LocalSend's runFix.
	// The methods of one selector have one name, but one of them can have optional parameters that another doesn't.
	const DispatchTarget* targetTakingArguments(const std::vector<DispatchTarget>& targets, const dart::ArgumentsDescriptor& arguments) const {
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

	std::optional<DescribedArguments> argumentsInDescriptor(const ILInstr* call) const {
		const auto& descriptor = dart::Array::Handle(argumentsDescriptor(call));
		if (descriptor.IsNull())
			return std::nullopt;
		const dart::ArgumentsDescriptor arguments(descriptor);
		DescribedArguments described{ (int)arguments.TypeArgsLen(), (int)arguments.Count(), (int)arguments.Size(), std::vector<std::string>(arguments.Count()) };
		for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
			described.names[arguments.PositionAt(i)] = dart::String::Handle(arguments.NameAt(i)).ToCString();
		return described;
	}

	std::optional<DescribedArguments> writableDescribedArguments(DartFunction& fn, const ILInstr* call) const {
		const auto& sig = signatureOf(fn);
		const auto described = argumentsInDescriptor(call);
		if (!described)
			return std::nullopt;
		if (sig.IsNull()) {
			const bool mayPassDouble = std::ranges::any_of(dart::DartCallingConvention::kFpuRegistersForArgs, [&](auto fpuRegister) {
				const A64::Register reg{ (A64::Register::Value)(A64::Register::V0 + (int)fpuRegister) };
				return code.MayHoldValueWrittenSinceCall(reg, call->Start(), std::ranges::any_of(params.params, [&](const FnParamInfo& param) { return param.paramReg == reg; }));
			});
			return mayPassDouble ? std::nullopt : described;
		}
		// A static function's type taken from its tear-off counts the closure as an implicit parameter, which a call doesn't pass.
		const int implicitCount = dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
		for (int i = implicitCount; i < described->count - described->stackCount; ++i)
			if (mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i - implicitCount + sig.num_implicit_parameters()))))
				return std::nullopt;
		return described;
	}

	std::optional<Expression> describedArgument(ILInstr* call, const DescribedArguments& described, int index, Consumed& consumed) {
		if (index >= described.count - described.stackCount)
			return stackArgument(call, described.count - 1 - index, consumed);
		SsaValue* value = code.ArgumentIn(call, A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[index] });
		return value != nullptr ? argumentValue(value, consumed) : std::nullopt;
	}

	std::optional<Expression> extensionGetterReceiver(CallInstr* call, Consumed& consumed) {
		if (const auto described = argumentsInDescriptor(call))
			return described->count == 1 ? describedArgument(call, *described, 0, consumed) : std::nullopt;
		SsaValue* value = code.ArgumentIn(call, A64::Register::R1);
		return value != nullptr ? argumentValue(value, consumed) : std::nullopt;
	}

	// Returns the Dart of the argument that the call passes in the stack slot, counted in words above SP.
	std::optional<Expression> stackArgument(ILInstr* call, int slot, Consumed& consumed) {
		const auto store = reaching.stackArgumentAtCall.find({ call->Start(), slot });
		if (store == reaching.stackArgumentAtCall.end())
			return std::nullopt;
		const auto [storeAddr, reg] = store->second;
		SsaValue* value = code.ValueReadAt(storeAddr, A64::Register::Value{ reg });
		return value != nullptr ? argumentValue(value, consumed) : ObjectAt(storeAddr, A64::Register::Value{ reg }, consumed);
	}

	// Returns the Dart of an argument that is an object expression, an unboxed int, or an odd immediate, which only an unboxed int can be.
	std::optional<Expression> argumentValue(SsaValue* value, Consumed& consumed) {
		if (auto argument = ObjectValue(value, consumed))
			return argument;
		if (const auto intText = IntValue(value, consumed).value_or(oddImmediate(value).value_or("")); !intText.empty())
			return literal(intText);
		return std::nullopt;
	}

	std::optional<DartText> argumentPart(DartFunction& fn, ILInstr* call, Consumed& consumed) {
		Consumed argumentsConsumed;
		std::string typesText;
		std::vector<std::optional<Expression>> arguments;
		const int implicitCount = fn.Ptr() == dart::Function::null() ? 0 : (int)dart::Function::Handle(fn.Ptr()).NumImplicitParameters();
		if (const auto described = writableDescribedArguments(fn, call)) {
			if (described->typeArgumentCount != 0) {
				const auto* typeArguments = code.StackArgumentConstant(call, described->stackCount);
				Consumed typesConsumed;
				const auto text = typeArguments != nullptr ? TypeArgumentsText(*typeArguments, described->typeArgumentCount, typesConsumed) : std::nullopt;
				const bool isWritable = text && std::ranges::all_of(typesConsumed.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); });
				typesText = isWritable ? *text : UnknownTypeArguments;
				if (isWritable)
					argumentsConsumed.merge(typesConsumed);
			}
			for (int i = implicitCount; i < described->count; ++i) {
				auto argument = describedArgument(call, *described, i, argumentsConsumed);
				if (argument && !described->names[i].empty())
					argument->text = described->names[i] + ": " + argument->text;
				arguments.push_back(argument);
			}
		}
		else if (const auto registers = explicitArgumentRegisters(fn, call)) {
			for (const auto reg : *registers) {
				SsaValue* value = code.ArgumentIn(call, reg);
				arguments.push_back(value != nullptr ? argumentValue(value, argumentsConsumed) : std::nullopt);
			}
		}
		else if (const auto stackCount = implicitCount == 0 ? stackArgumentCount(fn) : std::nullopt) {
			for (int slot = *stackCount - 1; slot >= 0; --slot)
				arguments.push_back(stackArgument(call, slot, argumentsConsumed));
		}
		else {
			return std::nullopt;
		}
		DartText text;
		for (const auto& argument : arguments) {
			if (!argument)
				return std::nullopt;
			text += (text == "" ? "" : ", ") + argument->text;
		}
		consumed.merge(argumentsConsumed);
		return typesText + "(" + text + ")";
	}

	// Returns an odd immediate the value was loaded as: a Smi is even, so only an unboxed int can be odd.
	std::optional<std::string> oddImmediate(SsaValue* value) {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		ILInstr* il = code.InstructionAt(value->defAddr);
		if (il == nullptr || il->Kind() != ILInstr::LoadValue)
			return std::nullopt;
		const auto load = il->GetRegisterLoad();
		if ((int)load.reg != value->var.reg || load.value == nullptr || load.value->RawTypeId() != dart::kIntegerCid
			|| static_cast<VarInteger*>(load.value)->intTypeId != VarValue::NativeInt || (static_cast<VarInteger*>(load.value)->val & 1) == 0)
			return std::nullopt;
		return std::to_string(static_cast<VarInteger*>(load.value)->val);
	}

	// Returns the Dart of a double the function boxes: it allocates the object inline,
	// and the one store to the new object sets its value before anything else reads it.
	std::optional<Expression> boxedDouble(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		auto* allocation = code.InstructionOfKindAt<AllocateObjectInstr>(value->defAddr, ILInstr::AllocateObject);
		if (allocation == nullptr || allocation->dartCls.Id() != dart::kDoubleCid || (int)allocation->dstReg != value->var.reg)
			return std::nullopt;
		std::vector<StoreFieldInstr*> stores;
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::StoreField && code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il.get())->objReg) == value)
				stores.push_back(static_cast<StoreFieldInstr*>(il.get()));
		if (stores.size() != 1 || stores[0]->offset != dart::Double::value_offset() - dart::kHeapObjectTag || !stores[0]->valReg.IsDecimal())
			return std::nullopt;
		auto* store = stores[0];
		const int storeBlock = code.BlockOf(store->Start());
		for (const auto& [use, usedValue] : reaching.useOf)
			if (usedValue == value && use.first != store->Start() && (use.first < store->Start() || code.BlockOf(use.first) != storeBlock))
				return std::nullopt;
		const auto stored = doubleIn(store->valReg, store->Start(), consumed);
		if (!stored)
			return std::nullopt;
		consumed.instructions.insert({ allocation->Start(), store->Start() });
		return asDouble(*stored);
	}

	// Returns the Dart of the entries of the map that the call creates, each on its own line, such as `"vue": Ghl,`.
	// Dart evaluates them where the map is written, which is after the code did. So this returns nothing when the code
	// may change a field between reading it for an entry and creating the map. Instructions that the entries stand for don't count.
	std::optional<DartText> mapEntries(CallInstr* call, Consumed& consumed) {
		if (const auto* array = code.StackArgumentConstant(call, 0); array != nullptr && array->RawTypeId() == dart::kArrayCid
			&& static_cast<const VarArray*>(array)->ptr == dart::Object::empty_array().ptr())
			return "";
		const auto array = FilledArrayPassedTo(il_insns, reaching, params, isRecovered, call);
		if (!array || !std::ranges::is_sorted(array->elements, {}, &FilledArray::Element::storeAddr))
			return std::nullopt;
		DartText text = "\n";
		Consumed entriesConsumed;
		std::optional<uint64_t> firstStoreOfReadValue;
		for (size_t i = 0; i < array->elements.size(); ++i) {
			const auto& element = array->elements[i];
			Consumed elementConsumed;
			const auto elementText = ElementText(element, ObjectValueWriter(), elementConsumed);
			if (!elementText)
				return std::nullopt;
			if (!firstStoreOfReadValue && !elementConsumed.instructions.empty())
				firstStoreOfReadValue = element.storeAddr;
			entriesConsumed.merge(elementConsumed);
			text += i % 2 == 0 ? "  " + *elementText + ": " : *elementText + ",\n";
		}
		entriesConsumed.instructions.insert(array->instructionAddrs.begin(), array->instructionAddrs.end());
		const auto mayChangeEntry = [&](ILInstr* il) { return callsOrStoresField(il) && !entriesConsumed.instructions.contains(il->Start()); };
		if (firstStoreOfReadValue && code.AnyInstructionBetween(*firstStoreOfReadValue, call->Start(), mayChangeEntry))
			return std::nullopt;
		consumed.merge(entriesConsumed);
		return text;
	}

	// Returns the Dart of the double in a floating-point register at the address,
	// computed from double constants and ints converted to doubles with addition, subtraction, multiplication, division and negation.
	std::optional<Expression> doubleIn(A64::Register reg, uint64_t addr, Consumed& consumed) {
		const MachineInstr* write = code.LastWriteOfRegister(reg, addr);
		if (write == nullptr)
			return std::nullopt;
		if (auto* binary = code.InstructionOfKindAt<BinaryDoubleOpInstr>(write->addr, ILInstr::BinaryDoubleOp)) {
			const auto lhs = doubleIn(binary->lhsReg, write->addr, consumed);
			const auto rhs = doubleIn(binary->rhsReg, write->addr, consumed);
			if (!lhs || !rhs)
				return std::nullopt;
			const int precedence = binary->op == '+' || binary->op == '-' ? kAdditivePrecedence : kMultiplicativePrecedence;
			const auto lhsText = binary->op == '/' ? operandText(*lhs, precedence) : operandText(asDouble(*lhs), precedence);
			return Expression{ lhsText + std::format(" {} ", binary->op) + operandText(*rhs, precedence + 1), precedence };
		}
		if (auto* negate = code.InstructionOfKindAt<NegateDoubleInstr>(write->addr, ILInstr::NegateDouble)) {
			const auto operand = doubleIn(negate->srcReg, write->addr, consumed);
			if (!operand)
				return std::nullopt;
			return Expression{ "-" + operandText(asDouble(*operand), kPrimaryPrecedence), kPrefixPrecedence };
		}
		if (auto* move = code.InstructionOfKindAt<MoveRegInstr>(write->addr, ILInstr::MoveReg))
			return doubleIn(move->srcReg, write->addr, consumed);
		if (auto* convert = code.InstructionOfKindAt<Int64ToDoubleInstr>(write->addr, ILInstr::Int64ToDouble)) {
			SsaValue* source = code.ValueReadAt(convert->Start(), convert->srcReg);
			const auto intValue = source != nullptr ? IntValue(source, consumed) : std::nullopt;
			if (!intValue)
				return std::nullopt;
			return Expression{ *intValue, kPrimaryPrecedence, true };
		}
		const VarValue* constant = code.ConstantReadAt(addr, reg);
		if (constant == nullptr || constant->RawTypeId() != dart::kDoubleCid)
			return std::nullopt;
		bool grounded;
		auto text = renderDartDouble(static_cast<const VarDouble*>(constant)->val, grounded);
		if (!grounded)
			return std::nullopt;
		return literal(std::move(text));
	}
};


// A Dart condition and its opposite, such as `arg0 < 0` and `arg0 >= 0`.
struct Condition {
	DartText text;
	DartText opposite;

	Condition Negated() const { return { opposite, text }; }
};

Condition comparison(const DartText& lhs, const std::string& op, const DartText& rhs) {
	static const std::unordered_map<std::string, std::string> opposite{
		{ "==", "!=" }, { "!=", "==" }, { "<", ">=" }, { ">=", "<" }, { ">", "<=" }, { "<=", ">" } };
	return { lhs + " " + op + " " + rhs, lhs + " " + opposite.at(op) + " " + rhs };
}

// The Dart of a value a function returns that it computes, and the tally of EmitterStats that counts it.
struct ComputedReturn {
	DartText text;
	int* tally;
};

// Writes a block's code before that of the blocks it dominates, so every variable is declared before its uses and in their scope.
// It follows Norman Ramsey, "Beyond Relooper: recursive translation of unstructured control flow to structured control flow" (2022).
class BodyEmitter {
public:
	BodyEmitter(const FunctionInstructions& code, FnParams& params,
		bool isRecovered, bool isGenerativeConstructor, const std::function<bool(const DartClass&)>& isNameable,
		const std::map<uint64_t, DartCall>& callAt, const std::map<uint64_t, DartText>& storeAt, const std::unordered_map<int, uint64_t>& retAddrOfBlock,
		const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock, Consumed& consumed, FunctionValues& values, EmitterStats& stats)
		: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), il_insns(code.All()), reaching(code.Reaching()), params(params), isRecovered(isRecovered),
		isGenerativeConstructor(isGenerativeConstructor), isNameable(isNameable), callAt(callAt), storeAt(storeAt), retAddrOfBlock(retAddrOfBlock),
		computedReturnOfBlock(computedReturnOfBlock), consumed(consumed), values(values), stats(stats), immediatelyDominatedBlocks(blocks.size()) {
		for (const int block : cfg.PostOrder() | std::views::reverse)
			if (block != 0)
				immediatelyDominatedBlocks[cfg.Idom()[block]].push_back(block);
	}

	// Writes the conditions of if statements, and returns the blocks whose condition can't be written.
	// Adds what conditions and join variables use to consumed.
	std::set<int> writeConditions() {
		std::set<int> unwritten;
		// A condition can read a joined value, which makes the branches that choose that value need an if statement too.
		for (size_t written = SIZE_MAX; written != conditionOfBlock.size(); ) {
			written = conditionOfBlock.size();
			addJoinedValuesOfAssignments();
			for (const int block : cfg.PostOrder()) {
				if (blocks[block].succs.size() != 2 || conditionOfBlock.contains(block) || !needsIfStatement(block))
					continue;
				if (const auto condition = blocks[block].branch ? takenCondition(block) : std::nullopt)
					conditionOfBlock.emplace(block, *condition);
				else
					unwritten.insert(block);
			}
		}
		return unwritten;
	}

	// Returns the instruction that sets the flags the block's branch tests, or the branch itself when that instruction isn't known.
	ILInstr* ConditionInstruction(int block) const {
		ILInstr* branch = nullptr;
		ILInstr* beforeBranch = nullptr;
		for (const auto& il : il_insns)
			if (il->Start() >= blocks[block].startAddr && il->Start() < cfg.BlockEnd(block))
				beforeBranch = std::exchange(branch, il.get());
		if (branch->Kind() != ILInstr::ConditionalBranch || static_cast<ConditionalBranchInstr*>(branch)->form != ConditionalBranchInstr::Form::Flags)
			return branch;
		if (blocks[block].branch->resolved)
			return lastCompareIn(block);
		const bool isUnmodeledCompare = beforeBranch != nullptr && beforeBranch->Kind() == ILInstr::Unknown;
		return isUnmodeledCompare ? beforeBranch : branch;
	}

	std::optional<std::vector<DartStatement>> Statements() {
		std::vector<DartStatement> statements;
		writeFrom(0, statements);
		return allReturnsWritten ? std::optional(std::move(statements)) : std::nullopt;
	}

	bool WroteBranch() const { return !conditionOfBlock.empty(); }

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	FnParams& params;
	bool isRecovered;
	bool isGenerativeConstructor;
	const std::function<bool(const DartClass&)>& isNameable;
	const std::map<uint64_t, DartCall>& callAt;
	const std::map<uint64_t, DartText>& storeAt;
	const std::unordered_map<int, uint64_t>& retAddrOfBlock;
	const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock;
	Consumed& consumed;
	FunctionValues& values;
	EmitterStats& stats;
	// The blocks that each block is the immediate dominator of, in reverse postorder.
	std::vector<std::vector<int>> immediatelyDominatedBlocks;
	std::map<int, Condition> conditionOfBlock;
	bool allReturnsWritten = true;

	void addJoinedValuesOfAssignments() {
		std::set<SsaValue*> added;
		while (added.size() != consumed.joinedValues.size())
			for (SsaValue* value : std::vector(consumed.joinedValues.begin(), consumed.joinedValues.end()))
				if (added.insert(value).second)
					for (auto assignment : std::views::values(values.VariableOfJoinedValue(value).assignmentAfterBlock))
						consumed.merge(assignment.consumed);
	}

	// Returns the joined values that the function reads of the blocks for which the predicate holds, in the order of their variables' names.
	std::vector<SsaValue*> joinedValuesWhere(const std::function<bool(int block)>& predicate) const {
		std::vector<SsaValue*> found;
		std::ranges::copy_if(consumed.joinedValues, std::back_inserter(found), [&](const SsaValue* value) { return predicate(value->block); });
		std::ranges::sort(found, {}, [&](SsaValue* value) { return values.VariableOfJoinedValue(value).name; });
		return found;
	}

	// Returns whether the branch that ends the block has to be written: its paths never meet, or a statement or joined value depends on it.
	// That isn't the case for a branch that is part of an expression or of one instruction,
	// such as the Smi test of an unboxing that skips its Mint load, or the slow path of an allocation.
	bool needsIfStatement(int block) const {
		const int join = cfg.Ipdom()[block];
		if (join == -1)
			return !isConsumedBranch(block);
		const auto choosesJoinedValue = [&](int target) {
			return std::ranges::any_of(consumed.joinedValues, [&](const SsaValue* value) { return value->block == target; });
		};
		if (choosesJoinedValue(join))
			return true;
		std::set<int> visited{ join };
		for (std::vector<int> pending = blocks[block].succs; !pending.empty(); ) {
			const int between = pending.back();
			pending.pop_back();
			if (!visited.insert(between).second)
				continue;
			if (!statementsOf(between).empty() || choosesJoinedValue(between))
				return true;
			pending.insert(pending.end(), blocks[between].succs.begin(), blocks[between].succs.end());
		}
		return false;
	}

	bool isConsumedBranch(int block) const {
		return blocks[block].branch && consumed.instructions.contains(blocks[block].branch->terminatorAddr);
	}

	bool isJoin(int block) const { return cfg.ReachablePreds(block).size() > 1; }

	// Appends the code of the block and of those it dominates.
	// A block that several paths reach is written after the statements that lead to it. Those get there by a `break`, or by simply ending.
	void writeFrom(int block, std::vector<DartStatement>& out) {
		std::ranges::move(statementsOf(block), std::back_inserter(out));
		for (SsaValue* value : joinedValuesWhere([&](int join) { return cfg.Idom()[join] == block; }))
			out.push_back({ .kind = DartStatement::Simple, .text = std::format("{} {};", values.VariableOfJoinedValue(value).type, values.VariableOfJoinedValue(value).name) });
		const auto firstAfterBlock = out.size();
		writeReturnOrBranch(block, out);
		for (const int dominated : immediatelyDominatedBlocks[block]) {
			if (!isJoin(dominated))
				continue;
			const auto start = out.begin() + firstAfterBlock;
			auto leadingToJoin = WithLabelIfNeeded({ std::make_move_iterator(start), std::make_move_iterator(out.end()) }, dominated);
			out.erase(start, out.end());
			std::ranges::move(leadingToJoin, std::back_inserter(out));
			writeFrom(dominated, out);
		}
	}

	void writeReturnOrBranch(int block, std::vector<DartStatement>& out) {
		const auto& succs = blocks[block].succs;
		if (succs.empty()) {
			writeReturn(block, out);
			return;
		}
		if (succs.size() == 1) {
			writeJump(block, succs[0], out);
			return;
		}
		const int taken = succs[0];
		const int notTaken = succs[1];
		if (const auto condition = conditionOfBlock.find(block); condition != conditionOfBlock.end()) {
			// What runs when the branch isn't taken goes first, as that is the order in which the code lays them out.
			DartStatement ifStatement{ .kind = DartStatement::If, .condition = condition->second.opposite, .oppositeCondition = condition->second.text };
			writeJump(block, notTaken, ifStatement.body);
			writeJump(block, taken, ifStatement.elseBody);
			out.push_back(std::move(ifStatement));
			return;
		}
		// The branch of a check that throws, such as the null check of `!`, jumps to the code that throws.
		writeJump(block, cfg.Ipdom()[block] != -1 ? cfg.Ipdom()[block] : notTaken, out);
	}

	void writeJump(int from, int to, std::vector<DartStatement>& out) {
		for (SsaValue* value : joinedValuesWhere([&](int join) { return join == to; })) {
			const auto& variable = values.VariableOfJoinedValue(value);
			out.push_back({ .kind = DartStatement::Simple, .text = variable.name + " = " + variable.assignmentAfterBlock.at(from).text + ";" });
		}
		if (isJoin(to))
			out.push_back({ .kind = DartStatement::Break, .block = to });
		else
			writeFrom(to, out);
	}

	static DartText callStatement(const DartCall& call) {
		return call.resultVariable ? "final " + *call.resultVariable + " = " + call.text + call.ifNullSuffix + ";" : call.text + ";";
	}

	std::vector<DartStatement> statementsOf(int block) const {
		const auto inBlock = [&](const auto& statementAt) {
			return std::ranges::subrange(statementAt.lower_bound(blocks[block].startAddr), statementAt.lower_bound(cfg.BlockEnd(block)));
		};
		std::map<uint64_t, DartText> textAt;
		for (const auto& [addr, call] : inBlock(callAt))
			textAt.emplace(addr, callStatement(call));
		for (const auto& [addr, store] : inBlock(storeAt))
			textAt.emplace(addr, store + ";");
		std::vector<DartStatement> statements;
		for (auto& text : std::views::values(textAt))
			statements.push_back({ .kind = DartStatement::Simple, .text = std::move(text) });
		return statements;
	}

	// Returns the condition under which the branch that ends the block is taken:
	// a comparison of ints, a bool, whether an object is null, or whether two objects are the same. Returns nothing when it is something else or can't be written as Dart.
	std::optional<Condition> takenCondition(int block) {
		const auto& condition = *blocks[block].branch;
		auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(condition.terminatorAddr));
		using Form = ConditionalBranchInstr::Form;
		switch (branch->form) {
		case Form::Cbz:
		case Form::Cbnz: {
			const std::string op = branch->form == Form::Cbz ? "==" : "!=";
			if (branch->width != 8) {
				const auto number = values.ObjectAt(branch->Start(), branch->reg, consumed);
				return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op, "0")) : std::nullopt;
			}
			const auto value = intAt(branch->Start(), branch->reg);
			return value ? std::optional(comparison(*value, op, "0")) : std::nullopt;
		}
		case Form::Tbz:
		case Form::Tbnz: {
			// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
			if (branch->bit == dart::kBoolValueBitPosition) {
				const auto value = values.ObjectAt(branch->Start(), branch->reg, consumed);
				if (!value)
					return std::nullopt;
				const Condition isTrue{ value->text, "!" + operandText(*value, kPrefixPrecedence) };
				return branch->form == Form::Tbz ? isTrue : isTrue.Negated();
			}
			// Bit 63 is the sign of a 64-bit int.
			const auto value = intAt(branch->Start(), branch->reg);
			if (branch->width != 8 || branch->bit != 63 || !value)
				return std::nullopt;
			return comparison(*value, branch->form == Form::Tbz ? ">=" : "<", "0");
		}
		case Form::Flags:
			// A resolved condition reads the flags of the block's last compare.
			if (!condition.resolved)
				return std::nullopt;
			return conditionOfLastCompare(block, branch->cc);
		}
		return std::nullopt;
	}

	CompareInstr* lastCompareIn(int block) const {
		CompareInstr* compare = nullptr;
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::Compare && il->Start() >= blocks[block].startAddr && il->Start() < cfg.BlockEnd(block))
				compare = static_cast<CompareInstr*>(il.get());
		return compare;
	}

	std::optional<Condition> conditionOfLastCompare(int block, arm64_cc cc) {
		static const std::unordered_map<arm64_cc, std::string> signedOperators{
			{ ARM64_CC_EQ, "==" }, { ARM64_CC_NE, "!=" }, { ARM64_CC_LT, "<" }, { ARM64_CC_LE, "<=" }, { ARM64_CC_GT, ">" }, { ARM64_CC_GE, ">=" } };
		CompareInstr* compare = lastCompareIn(block);
		const auto op = signedOperators.find(cc);
		if (compare->op != CompareInstr::Op::Cmp || op == signedOperators.end())
			return std::nullopt;
		if (compare->rhs.IsNull()) {
			const auto value = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
			return value ? std::optional(comparison(operandText(*value, kEqualityPrecedence + 1), op->second, "null")) : std::nullopt;
		}
		if (compare->width != 8) {
			if (cc != ARM64_CC_EQ && cc != ARM64_CC_NE)
				return std::nullopt;
			if (compare->rhs.kind == CompareInstr::Operand::Imm) {
				// A small int is stored as twice its value.
				const auto number = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
				return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op->second, std::to_string(compare->rhs.imm / 2))) : std::nullopt;
			}
			const auto isSame = conditionOfSameObject(compare);
			return isSame && cc == ARM64_CC_NE ? std::optional(isSame->Negated()) : isSame;
		}
		const auto lhs = intAt(compare->Start(), compare->lhs.reg);
		auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? std::optional(std::to_string(compare->rhs.imm)) : intAt(compare->Start(), compare->rhs.reg);
		if (!rhs && compare->rhs.kind == CompareInstr::Operand::Reg)
			if (const auto loaded = code.IntLoadedBefore(compare, compare->rhs.reg))
				rhs = std::to_string(*loaded);
		if (!lhs || !rhs)
			return std::nullopt;
		return comparison(*lhs, op->second, *rhs);
	}

	// Returns the condition under which the compared registers hold the same object, such as `arg0 == QuickSaveMode.on`.
	std::optional<Condition> conditionOfSameObject(CompareInstr* compare) {
		const auto lhs = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
		const auto rhs = values.ObjectAt(compare->Start(), compare->rhs.reg, consumed);
		if (!lhs || !rhs)
			return std::nullopt;
		if (lhs->equalsOnlyItself || rhs->equalsOnlyItself)
			return comparison(operandText(*lhs, kEqualityPrecedence + 1), "==", operandText(*rhs, kEqualityPrecedence + 1));
		const auto identical = "identical(" + lhs->text + ", " + rhs->text + ")";
		return Condition{ identical, "!" + identical };
	}

	// Returns the Dart of the unboxed int the register holds at the address.
	std::optional<std::string> intAt(uint64_t addr, A64::Register reg) {
		SsaValue* value = code.ValueReadAt(addr, reg);
		return value != nullptr ? values.IntValue(value, consumed) : std::nullopt;
	}

	void writeReturn(int block, std::vector<DartStatement>& out) {
		const auto appendReturn = [&](DartText text) { out.push_back({ .kind = DartStatement::Return, .text = std::move(text) }); };
		const auto retAddr = retAddrOfBlock.find(block);
		if (retAddr == retAddrOfBlock.end()) {
			allReturnsWritten = false;   // trap or indirect tail, not a ReturnInstr
			return;
		}
		if (isGenerativeConstructor) {
			appendReturn(ReturnWithoutValue);
			return;
		}
		SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
		if (const auto resultVariable = values.ResultVariable(returnValue)) {
			const auto& returnedCall = callAt.at(values.StatementAddr(returnValue));
			++stats.emittedReturnedCall;
			if (out.empty() || out.back().text != callStatement(returnedCall)) {
				appendReturn(returnStatement(*resultVariable));
				return;
			}
			out.pop_back();
			appendReturn(returnStatement(returnedCall.text + returnedCall.ifNullSuffix));
			return;
		}
		if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
			++*computed->second.tally;
			appendReturn(returnStatement(computed->second.text));
			return;
		}

		const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, returnValue);
		switch (value.kind) {
		case ReturnValueKind::Literal:
			if (!std::ranges::all_of(value.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); })) {
				allReturnsWritten = false;
				return;
			}
			++stats.emittedLiteral;
			break;
		case ReturnValueKind::Param:
			++stats.emittedParam;
			break;
		case ReturnValueKind::Double:
			if (!value.grounded) {
				allReturnsWritten = false;
				return;
			}
			++stats.emittedDouble;
			break;
		case ReturnValueKind::StringLiteral:
			if (!value.grounded) {
				allReturnsWritten = false;
				return;
			}
			++stats.emittedString;
			break;
		case ReturnValueKind::Unwritable:
			allReturnsWritten = false;
			return;
		}
		consumed.add(value);
		appendReturn(returnStatement(value.text));
	}
};

}  // namespace

std::string UnimplementedStatement(uint64_t fnAddr) {
	return std::format("throw UnimplementedError('decompiled: {:#x}');", fnAddr);
}

dart::FunctionPtr functionWithType(const dart::Function& func) {
	return func.signature() == dart::FunctionType::null() && func.HasImplicitClosureFunction() ? func.ImplicitClosureFunction() : func.ptr();
}

const dart::FunctionType& signatureOf(const DartFunction& fn) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	return dart::FunctionType::Handle(func.IsNull() ? dart::FunctionType::null() : dart::Function::Handle(functionWithType(func)).signature());
}

std::optional<ExtensionMember> extensionMember(const std::string& name) {
	const auto dot = name.find('.');
	if (dot == std::string::npos)
		return std::nullopt;
	static const std::regex unnamed(R"(_extension#(\d+))");
	std::smatch match;
	auto extension = name.substr(0, dot);
	if (std::regex_match(extension, match, unnamed))
		extension = "_Extension" + match[1].str();
	return ExtensionMember{ extension, name.substr(dot + 1) };
}

bool isDeclaredAsExtensionGetter(DartFunction& fn) {
	if (!fn.IsExtensionInstanceGetter())
		return false;
	const auto& sig = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(dart::Function::Handle(fn.Ptr()))).signature());
	return sig.IsNull() || sig.NumTypeParameters() == 0;
}

// Converting a double to an int can save and restore d0, even when nothing uses it afterwards.
static bool restoresD0FromStack(const MachineInstr& instr) { return instr.writes[A64::Register::V0] && instr.writes[A64::Register::R15]; }

static bool isUnskippableCall(const FunctionCfg& cfg, const MachineInstr& instr) {
	return (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR) && !cfg.IsSkippable(instr.addr);
}

static std::span<const MachineInstr> instructionsBetween(const std::vector<MachineInstr>& machineInstrs, uint64_t start, uint64_t end) {
	return { std::ranges::lower_bound(machineInstrs, start, {}, &MachineInstr::addr), std::ranges::lower_bound(machineInstrs, end, {}, &MachineInstr::addr) };
}

// A call counts as a read, as it may take d0 as an argument.
static bool mayReadD0From(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t addr) {
	const auto& blocks = cfg.Blocks();
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> mayRead = [&](int block, uint64_t from) {
		for (const auto& instr : instructionsBetween(machineInstrs, from, cfg.BlockEnd(block))) {
			if (instr.reads[A64::Register::V0] || isUnskippableCall(cfg, instr))
				return true;
			if (instr.writes[A64::Register::V0])
				return false;
		}
		return std::ranges::any_of(blocks[block].succs, [&](int succ) {
			return visited.insert(succ).second && mayRead(succ, blocks[succ].startAddr);
		});
	};
	return mayRead(cfg.BlockOf(addr), addr);
}

bool ReturnsInD0(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr) {
	const auto& blocks = cfg.Blocks();
	std::set<std::pair<int, bool>> visited;
	const std::function<bool(int, uint64_t, bool)> returnsInD0 = [&](int block, uint64_t before, bool writesR0Later) {
		for (const auto& instr : instructionsBetween(machineInstrs, blocks[block].startAddr, before) | std::views::reverse) {
			if (instr.writes[A64::Register::V0])
				return !writesR0Later || (!restoresD0FromStack(instr) && !mayReadD0From(cfg, machineInstrs, instr.addr + 4));
			if (isUnskippableCall(cfg, instr))
				return false;
			writesR0Later |= instr.writes[A64::Register::R0];
		}
		if (!visited.insert({ block, writesR0Later }).second)
			return false;
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return returnsInD0(pred, cfg.BlockEnd(pred), writesR0Later); });
	};
	return returnsInD0(cfg.BlockOf(retAddr), retAddr, false);
}

std::optional<DecompiledBody> EmitFunctionDart(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs,
	FnParams& params, const dart::FunctionType& signature, bool isRecovered, bool isGenerativeConstructor, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject, const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure,
	FunctionContexts& contexts, EmitterStats& stats) {
	const auto& cfg = code.Cfg();
	const auto& il_insns = code.All();
	const auto& reaching = code.Reaching();
	if (cfg.IsIrreducible()) {
		++stats.rejectIrreducible;
		return std::nullopt;
	}
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !cfg.IsSlowPath(block)) {
			++stats.rejectUnreachableCode;
			return std::nullopt;
		}
	std::set<std::string> unwrittenKinds;
	if (cfg.HasLoop())
		unwrittenKinds.insert("loop");
	FunctionValues values(code, params, signature, isRecovered, libraryOfPrivateNames, thisClass, getterOrOperatorNameOfSelector, fieldsConstructorOfClassId, staticFieldAt, dispatchTargetsAt, stackArgumentCount, constantObject, nameOfClosure, isNameable, contexts);
	Consumed consumed;

	std::unordered_map<int, uint64_t> retAddrOfBlock;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Return) {
			const int block = code.BlockOf(il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}
	std::unordered_map<int, ComputedReturn> computedReturnOfBlock;
	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || returnValue->second == nullptr)
			continue;
		Consumed elementsConsumed;
		const auto element = [&](SsaValue* value) -> std::optional<DartText> {
			if (const auto object = values.ObjectValue(value, elementsConsumed))
				return object->text;
			return values.CallResult(value, elementsConsumed);
		};
		if (auto interpolation = RenderStringInterpolation(il_insns, reaching, params, isRecovered, returnValue->second, element);
			interpolation && values.RunsInOrder(interpolation->instructionAddrs, elementsConsumed.instructions, retAddr)) {
			consumed.instructions.insert(interpolation->instructionAddrs.begin(), interpolation->instructionAddrs.end());
			consumed.merge(elementsConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ std::move(interpolation->text), &stats.emittedInterpolation });
		}
	}

	std::map<uint64_t, DartCall> callAt;
	const auto addStatementWithResult = [&](uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence) {
		if (call.ifNullSuffix == DartText() && values.ConsumeNullCheckOfResult(result, addr, consumed))
			call.text = operandText({ call.text, precedence }, kPrimaryPrecedence) + "!";
		values.AddNamedResult(result, addr, suggestedName, call.createdType);
		callAt.emplace(addr, std::move(call));
	};
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		if (const auto* operation = values.OperationWrittenAt(il->Start())) {
			Consumed operationConsumed;
			if (auto written = operation->Write(values.ObjectValueWriter(), [&](const DartClass& cls, Consumed& classConsumed) { return values.ClassName(cls, classConsumed); }, operationConsumed)) {
				const auto replacement = values.ReplacementOfNull(operation->Result(), operationConsumed);
				if (replacement)
					written->ifNullSuffix = replacement->ifNullSuffix;
				consumed.merge(operationConsumed);
				consumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
				addStatementWithResult(il->Start(), std::move(*written), replacement ? replacement->result : operation->Result(), operation->SuggestedName());
			}
			continue;
		}
		if (il->Kind() == ILInstr::GdtCall) {
			auto* call = static_cast<GdtCallInstr*>(il.get());
			Consumed callConsumed;
			if (const auto dispatchCall = values.DispatchCall(call, callConsumed)) {
				consumed.merge(callConsumed);
				const auto binaryOperator = kBinaryOperators.find(dispatchCall->calleeName);
				addStatementWithResult(il->Start(), DartCall{ dispatchCall->text }, code.ResultOfCallAt(call->Start()),
					callResultName(binaryOperator != kBinaryOperators.end() ? binaryOperator->second.resultNamePrefix : dispatchCall->calleeName),
					binaryOperator != kBinaryOperators.end() ? binaryOperator->second.precedence : kPrimaryPrecedence);
			}
			continue;
		}
		if (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField) {
			Consumed readConsumed;
			if (const auto read = values.LateFieldReadStatement(il.get(), readConsumed)) {
				consumed.merge(readConsumed);
				addStatementWithResult(il->Start(), DartCall{ read->text }, read->value, *read->suggestedName);
			}
			continue;
		}
		if (il->Kind() == ILInstr::Compare) {
			Consumed checkConsumed;
			if (const auto check = values.NullCheckStatement(il.get(), checkConsumed)) {
				consumed.merge(checkConsumed);
				callAt.emplace(il->Start(), DartCall{ check->text });
				if (check->suggestedName)
					values.AddNamedResult(check->value, il->Start(), *check->suggestedName);
			}
			continue;
		}
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* call = static_cast<CallInstr*>(il.get());
		Consumed callConsumed;
		if (allocatesClosure(call)) {
			SsaValue* closure = code.ResultOfCallAt(call->Start());
			if (const auto created = values.ObjectValue(closure, callConsumed); created && !callConsumed.capturingClosures.empty()) {
				auto* fn = const_cast<DartFnBase*>(*callConsumed.capturingClosures.begin())->AsFunction();
				if (values.NeedsVariable(closure, *fn)) {
					callAt.emplace(il->Start(), DartCall{ created->text });
					consumed.capturingClosures.merge(callConsumed.capturingClosures);
					values.AddNamedClosure(closure, call->Start(), nameOfClosure.at(fn));
				}
			}
			continue;
		}
		if (IsAwait(call)) {
			SsaValue* result = code.ResultOfCallAt(call->Start());
			if (SsaValue* awaited = values.CallResultOnlyAwaited(call)) {
				auto awaitedCall = callAt.extract(values.StatementAddr(awaited)).mapped();
				consumed.instructions.insert(values.StatementAddr(awaited));
				awaitedCall.text = "await " + awaitedCall.text;
				awaitedCall.createdType.reset();
				addStatementWithResult(il->Start(), std::move(awaitedCall), result, values.SuggestedName(awaited), kPrefixPrecedence);
			}
			else if (const auto future = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				consumed.merge(callConsumed);
				addStatementWithResult(il->Start(), DartCall{ "await " + operandText(*future, kPrefixPrecedence) }, result, "awaitedValue", kPrefixPrecedence);
			}
			continue;
		}
		if (SsaValue* object = values.constructedObject(call)) {
			if (const auto constructed = values.GenerativeConstructorCall(call, object, callConsumed)) {
				consumed.merge(callConsumed);
				consumed.instructions.insert(object->defAddr);
				addStatementWithResult(il->Start(), *constructed, object, newObjectName(constructed->namedClass->Name()));
			}
			continue;
		}
		if (const auto map = values.MapLiteral(call, callConsumed)) {
			consumed.merge(callConsumed);
			addStatementWithResult(il->Start(), DartCall{ *map }, code.ResultOfCallAt(call->Start()), newObjectName("Map"));
			continue;
		}
		auto dart = values.StaticCall(call, callConsumed);
		if (!dart)
			dart = values.InstanceCall(call, callConsumed);
		if (dart) {
			SsaValue* result = code.ResultOfCallAt(call->Start());
			if (const auto replacement = values.ReplacementOfNull(result, callConsumed)) {
				dart->ifNullSuffix = replacement->ifNullSuffix;
				result = replacement->result;
			}
			consumed.merge(callConsumed);
			addStatementWithResult(il->Start(), std::move(*dart), result, callResultName(*call->GetFunction()->AsFunction()));
		}
	}

	std::map<uint64_t, DartText> storeAt;
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		Consumed storeConsumed;
		auto* fieldStore = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get()) : nullptr;
		const bool storesInContext = fieldStore != nullptr && contexts.IsContext(code.ValueReadAt(fieldStore->Start(), fieldStore->objReg));
		const auto store = storesInContext && contexts.StoresParentOrThis(fieldStore) ? DartText()
			: storesInContext ? values.CapturedVariableStore(fieldStore, storeConsumed)
			: fieldStore != nullptr ? values.FieldStore(fieldStore, storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? values.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il.get()), storeConsumed)
			: values.VariableDeclarations(il.get());
		if (!store)
			continue;
		consumed.merge(storeConsumed);
		if (*store == DartText())
			consumed.instructions.insert(il->Start());
		else
			storeAt.emplace(il->Start(), *store);
	}

	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || computedReturnOfBlock.contains(block) || values.ResultVariable(returnValue->second))
			continue;
		Consumed objectConsumed;
		if (const auto tearOff = values.ConstructorTearOff(values.LoadedConstant(returnValue->second), objectConsumed)) {
			consumed.merge(objectConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ tearOff->text, &stats.emittedClosure });
			continue;
		}
		if (const auto object = values.ConstantObject(values.LoadedConstant(returnValue->second), objectConsumed)) {
			consumed.merge(objectConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ object->text, &stats.emittedLiteral });
			continue;
		}
		const auto object = values.ObjectValue(returnValue->second, objectConsumed);
		const bool isRecordOrRecordField = returnValue->second->kind == SsaValue::Record || returnValue->second->kind == SsaValue::RecordField;
		if (!object || (!isRecordOrRecordField && objectConsumed.instructions.empty() && objectConsumed.joinedValues.empty()))
			continue;
		const bool isField = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) {
			return code.InstructionAt(addr)->Kind() == ILInstr::LoadField || code.InstructionAt(addr)->Kind() == ILInstr::LoadStaticField;
		});
		const bool isClosure = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) { return allocatesClosure(code.InstructionAt(addr)); });
		int& tally = isRecordOrRecordField ? stats.emittedRecord : isField ? stats.emittedField : isClosure ? stats.emittedClosure : objectConsumed.joinedValues.empty() ? stats.emittedBoxed : stats.emittedJoinedValue;
		consumed.merge(objectConsumed);
		computedReturnOfBlock.emplace(block, ComputedReturn{ object->text, &tally });
	}

	BodyEmitter emitter(code, params, isRecovered, isGenerativeConstructor, isNameable, callAt, storeAt, retAddrOfBlock,
		computedReturnOfBlock, consumed, values, stats);
	const auto blocksWithUnwrittenCondition = emitter.writeConditions();

	std::set<SsaValue*> declaredResults = consumed.results;
	for (const auto& [retAddr, returnValue] : reaching.returnOf)
		if (values.ResultVariable(returnValue))
			declaredResults.insert(returnValue);
	for (SsaValue* result : declaredResults)
		callAt.at(values.StatementAddr(result)).resultVariable = values.ResultVariable(result);

	const auto isWritable = [&](SsaValue* value) {
		Consumed ignored;
		return values.ObjectValue(value, ignored) || values.IntValue(value, ignored);
	};
	UnwrittenCode unwrittenCode(code, values.AllOperations(), dispatchTargetsAt, isWritable);
	bool storesStackArgument = false;
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()) || callAt.contains(il->Start()) || storeAt.contains(il->Start()))
			continue;
		if (il->Kind() == ILInstr::MoveArgument)
			storesStackArgument = true;
		else if (!needsNoStatement(il.get()))
			unwrittenKinds.merge(unwrittenCode.KindsOf(il.get()));
	}
	if (storesStackArgument && callAt.empty() && unwrittenKinds.empty())
		unwrittenKinds.insert("stack argument");
	for (const int block : blocksWithUnwrittenCondition)
		unwrittenKinds.merge(unwrittenCode.KindsOf(emitter.ConditionInstruction(block)));
	for (const auto& retAddr : std::views::keys(reaching.returnOf))
		if (!isGenerativeConstructor && ReturnsInD0(cfg, machineInstrs, retAddr))
			unwrittenKinds.insert("return of a double");

	DecompiledBody body;
	for (const auto& [addr, call] : callAt) {
		if (call.namedFunction != nullptr)
			body.namedFunctions.insert(call.namedFunction);
		if (call.fieldsConstructorCall)
			body.fieldsConstructorCalls.push_back(*call.fieldsConstructorCall);
	}
	body.fieldAccessors = consumed.fieldAccessors;
	body.fieldValueClasses = consumed.fieldValueClasses;
	body.aliasedClasses = consumed.aliasedClasses;
	body.capturingClosures = consumed.capturingClosures;
	for (const auto* field : consumed.staticFields)
		if (field->cls.IsTopClass())
			body.namedTopLevelVariables.insert(field);
	if (!std::ranges::all_of(consumed.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); }))
		unwrittenKinds.insert("class that dart/ has no name for");

	const auto statements = unwrittenKinds.empty() ? emitter.Statements() : std::nullopt;
	if (!statements) {
		for (const auto& [retAddr, returnValue] : reaching.returnOf)
			if (!isGenerativeConstructor && !computedReturnOfBlock.contains(code.BlockOf(retAddr)) && !ReturnsInD0(cfg, machineInstrs, retAddr)) {
				const auto& kinds = unwrittenCode.KindsOf(returnValue);
				unwrittenKinds.insert(kinds.begin(), kinds.end());
			}
		if (unwrittenKinds.empty())
			unwrittenKinds.insert("return value");
	}
	if (std::ranges::any_of(std::views::values(callAt), [](const DartCall& call) { return HasUnknownArguments(call.text); }))
		unwrittenKinds.insert("unknown arguments of a call");
	countUnwrittenCode(unwrittenKinds, cfg.Blocks()[0].startAddr, stats.unwrittenCode);
	if (!statements)
		return std::nullopt;
	body.statements = DartTexts(*statements);
	if (body.statements.back() == ReturnWithoutValue)
		body.statements.pop_back();
	body.namedClasses = consumed.namedClasses;
	body.argNumbers = consumed.argNumbers;
	++stats.emittedReal;
	if (!callAt.empty())
		++stats.emittedWithCalls;
	if (!storeAt.empty())
		++stats.emittedWithStores;
	if (emitter.WroteBranch())
		++stats.emittedWithBranches;
	return body;
}

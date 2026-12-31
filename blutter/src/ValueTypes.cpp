#include "pch.h"
#include "ValueTypes.h"
#include "ArgumentNames.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLiterals.h"
#include "DartNames.h"
#include "DecompilationContext.h"
#include "EvaluationOrder.h"
#include "FieldTypes.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "LateFieldRead.h"
#include "ListAccess.h"
#include "Operation.h"
#include "SourceClasses.h"
#include "Ssa.h"
#include "UnboxedInts.h"
#include <algorithm>
#include <functional>
#include <iterator>
#include <ranges>

namespace {

std::map<const SsaValue*, std::map<int, ClassIdBranch>> findClassIdBranches(const FunctionInstructions& code) {
	std::map<const SsaValue*, std::map<int, ClassIdBranch>> branches;
	for (const auto& il : code.All()) {
		const auto* branch = il->Kind() == ILInstr::ConditionalBranch ? static_cast<const ConditionalBranchInstr*>(il) : nullptr;
		const auto test = branch != nullptr ? code.ClassIdTestReadBy(branch, branch->cc) : std::nullopt;
		if (!test)
			continue;
		const int blockWhereTrue = code.BlockOf(branch->trueTarget);
		const int blockWhereFalse = code.BlockOf(branch->falseTarget);
		branches[code.ValueReadAt(test->load->Start(), test->load->objReg)].try_emplace(code.BlockOf(branch->Start()), test->firstId, test->lastId,
			test->holdsOutsideRange ? blockWhereFalse : blockWhereTrue, test->holdsOutsideRange ? blockWhereTrue : blockWhereFalse);
	}
	return branches;
}

}  // namespace

ValueTypes::ValueTypes(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const Operations& operations, const EvaluationOrder& order)
	: code(code), reaching(code.Reaching()), signature(signatureOf(code.Function())), returnedValues(code.ReturnedValues()), decompilationContext(decompilationContext), contexts(contexts), operations(operations), order(order), classIdBranches(findClassIdBranches(code)) {}

const DartClass* ValueTypes::ClassOfThisOrCreatedObject(SsaValue* value) {
	return contexts.IsThis(value) ? contexts.ThisClass() : code.ClassOfObjectCreatedBy(code.DefinitionOf(value));
}

const DartClass* ValueTypes::ClassOf(SsaValue* value) {
	if (const auto* cls = ClassOfThisOrCreatedObject(value))
		return cls;
	const auto* constant = code.LoadedConstant(value);
	if (constant != nullptr && constant->Instance() != dart::Instance::null())
		return code.App().GetClass(constant->Instance().untag()->GetClassId());
	const auto* cls = DeclaredClassOf(value);
	return cls == nullptr && value->kind == SsaValue::Phi ? classOfJoinedValue(value) : cls;
}

const DartClass* ValueTypes::classOfJoinedValue(SsaValue* joinedValue) {
	// A loop can read the value's next object from the value itself, such as `node = node.parent`.
	const auto [known, isNew] = classOfJoinedValues.try_emplace(joinedValue, nullptr);
	if (!isNew)
		return known->second;
	std::set<const DartClass*> classes;
	for (SsaValue* possible : PossibleValuesOf({ joinedValue })) {
		const auto* constant = code.LoadedConstant(possible);
		if (possible->kind != SsaValue::Phi && (constant == nullptr || constant->RawTypeId() != dart::kNullCid))
			classes.insert(ClassOf(possible));
	}
	return known->second = closestSharedSuperclass(classes);
}

const DartClass* ValueTypes::DeclaredClassOf(SsaValue* value) {
	if (const auto read = FindLateFieldRead(code, value))
		return FieldReadBy(code, *read).DeclaredClass();
	if (value->kind == SsaValue::Param)
		return code.Params().ClassOfParam(value->paramIndex);
	ILInstr* definition = code.DefinitionOf(value);
	if (definition != nullptr && definition->Kind() == ILInstr::LoadArrayElement) {
		if (const auto element = ElementAccessedBy(code, definition)) {
			if (const auto* array = code.ValueReadAt(definition->Start(), element->arrReg)) {
				if (const auto* constant = code.LoadedConstant(array)) {
					const auto& object = dart::Object::Handle(constant->Instance());
					if (object.IsArray()) {
						const auto& typeArguments = dart::TypeArguments::Handle(dart::Array::Cast(object).GetTypeArguments());
						const auto& type = dart::AbstractType::Handle(typeArguments.TypeAtNullSafe(0));
						if (type.IsType())
							return code.App().GetClass(type.type_class_id());
					}
				}
			}
		}
	}
	if (const auto* load = code.StaticFieldLoadOf(value)) {
		const auto* field = code.App().StaticFieldAt(load->fieldOffset);
		return field != nullptr ? field->DeclaredClass() : nullptr;
	}
	if (auto* load = code.FieldLoadOf(value)) {
		if (const auto captured = contexts.VariableAt(load))
			return captured->cls;
		const auto* cls = classWithFieldReadBy(*load);
		return cls != nullptr ? cls->DeclaredClassOfField((int32_t)load->offset + dart::kHeapObjectTag) : nullptr;
	}
	definition = code.DefinitionOf(value);
	if (definition != nullptr && definition->Kind() == ILInstr::GdtCall)
		return declaredClassOfResult(static_cast<const GdtCallInstr*>(definition));
	const auto* callee = calledFunction(definition);
	return callee != nullptr ? callee->ClassOfResult() : nullptr;
}

const DartClass* ValueTypes::ClassOfArgument(SsaValue* value) {
	if (const auto* known = code.App().GetClass(classIdOf(code, value)))
		return known;
	return IsKnownInt(value) ? code.App().GetClass(dart::kMintCid) : ClassOf(value);
}

const DartClass* ValueTypes::ClassOfReceiver(const GdtCallInstr* call) {
	const auto* load = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	SsaValue* receiver = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	if (receiver == nullptr)
		return nullptr;
	const auto* receiverClass = ClassOf(receiver);
	return receiverClass != nullptr && receiverClass->Parent() != nullptr ? receiverClass : nullptr;
}

std::set<DispatchedMember> ValueTypes::MembersCalledBy(const GdtCallInstr* call) {
	return membersCalledOn(ClassOfReceiver(call), call);
}

std::set<DispatchedMember> ValueTypes::membersCalledOn(const DartClass* receiverClass, const GdtCallInstr* call) {
	if (const auto* sdkMember = decompilationContext.SdkMemberCalledBy(call))
		return { sdkMember->member };
	auto members = decompilationContext.MembersCalledBy(call, code);
	const auto& table = code.App().DispatchTable();
	if (receiverClass != nullptr) {
		std::erase_if(members, [&](const DispatchedMember& member) { return !table.ObjectsOfTypeMayHave(member, *receiverClass, call->Offset()); });
		const auto isOnReceiver = [&](const DispatchedMember& member) { return !table.MethodsOnType(member, *receiverClass, call->Offset()).empty(); };
		if (std::ranges::any_of(members, isOnReceiver))
			std::erase_if(members, std::not_fn(isOnReceiver));
	}
	if (members.size() < 2)
		return members;
	const auto& methods = table.TargetsAt(call->Offset()).methods;
	const auto arguments = ArgumentsAfterReceiver(call);
	std::erase_if(members, [&](const DispatchedMember& member) {
		return !member.isGetterOrTearOff && std::ranges::none_of(methods.at(member), [&](dart::FunctionPtr method) {
			const auto* source = code.App().GetClass(dart::Function::Handle(method).Owner().untag()->id())->SourceMethod(member.name);
			return source == nullptr || mayTake(*source, arguments);
		});
	});
	return members;
}

std::vector<PassedArgument> ValueTypes::ArgumentsAfterReceiver(const GdtCallInstr* call) {
	std::vector<PassedArgument> arguments;
	const auto passed = decompilationContext.argumentsOfDispatchCall.find(call->Start());
	if (passed == decompilationContext.argumentsOfDispatchCall.end())
		return arguments;
	for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs | std::views::take(passed->second.MinInCpuRegisters()) | std::views::drop(1)) {
		SsaValue* argument = code.ArgumentIn(call, A64::Register{ reg });
		const auto* cls = argument != nullptr ? ClassOfArgument(argument) : nullptr;
		arguments.push_back({ cls != nullptr ? std::set{ cls } : std::set<const DartClass*>{} });
	}
	return arguments;
}

const DartClass* ValueTypes::declaredClassOfResult(const GdtCallInstr* call) {
	const auto* receiverClass = ClassOfReceiver(call);
	const auto members = membersCalledOn(receiverClass, call);
	if (members.size() != 1)
		return nullptr;
	const auto& member = *members.begin();
	const auto& table = code.App().DispatchTable();
	std::set<const DartClass*> classes;
	for (const auto method : receiverClass != nullptr ? table.MethodsOnType(member, *receiverClass, call->Offset()) : table.MethodsOnUnknownType(member, call->Offset()))
		classes.insert(code.App().ClassOfReturnType(dart::Function::Handle(method)));
	return closestSharedSuperclass(classes);
}

const DartClass* ValueTypes::classWithFieldReadBy(const LoadFieldInstr& load) {
	SsaValue* object = code.ValueReadAt(load.Start(), load.objReg);
	return object != nullptr ? ClassWithFieldsOf(object) : nullptr;
}

const DartClass* ValueTypes::ClassWithFieldsOf(SsaValue* object) {
	if (const auto* cls = ClassOfThisOrCreatedObject(object))
		return cls;
	const auto* cls = ClassOf(object);
	if (cls == nullptr || !cls->IsImplementedByOthers())
		return cls;
	// The implementations can share a superclass that has the fields, such as Element for BuildContext.
	return closestSharedSuperclass({ cls->ConcreteSubtypes().begin(), cls->ConcreteSubtypes().end() });
}

// Splits the class ids into ranges that no branch divides.
// Returns, by block, the first id of each range that the object's class can be in.
std::vector<std::set<int64_t>> ValueTypes::possibleIdRangesInBlocks(const std::map<int, ClassIdBranch>& branches) const {
	const auto& cfg = code.Cfg();
	std::vector<std::set<int64_t>> possible(cfg.Blocks().size());
	possible.front().insert(0);
	for (const auto& branch : std::views::values(branches))
		possible.front().insert({ branch.firstId, branch.lastId + 1 });
	const auto addRangesFrom = [&](int pred, int block) {
		const auto branch = branches.find(pred);
		const auto sizeBefore = possible[block].size();
		for (const int64_t id : possible[pred]) {
			if (branch != branches.end()) {
				const auto& [firstId, lastId, blockWhereInRange, blockWhereOutsideRange] = branch->second;
				if (blockWhereInRange != blockWhereOutsideRange && block == (id >= firstId && id <= lastId ? blockWhereOutsideRange : blockWhereInRange))
					continue;
			}
			possible[block].insert(id);
		}
		return possible[block].size() != sizeBefore;
	};
	for (bool isChanged = true; isChanged; ) {
		isChanged = false;
		for (const int block : cfg.PostOrder() | std::views::reverse)
			for (const int pred : cfg.ReachablePredsAndThrowingBlocks(block))
				isChanged |= addRangesFrom(pred, block);
	}
	return possible;
}

const DartClass* ValueTypes::remainingClassAt(SsaValue* object, uint64_t addr) {
	const auto branches = classIdBranches.find(object);
	if (branches == classIdBranches.end())
		return nullptr;
	auto& possibleInBlock = possibleIdRangesOf[object];
	if (possibleInBlock.empty())
		possibleInBlock = possibleIdRangesInBlocks(branches->second);
	const int block = code.BlockOf(addr);
	const auto& possible = possibleInBlock[block];
	const auto& allRanges = possibleInBlock.front();
	if (possible == allRanges)
		return nullptr;
	const auto [known, isNew] = remainingClassInBlock.try_emplace({ object, block }, nullptr);
	auto& checked = known->second;
	if (!isNew)
		return checked;
	const auto* declared = ClassOf(object);
	const bool hasKnownSubtypes = declared != nullptr && !declared->ConcreteSubtypes().empty();
	for (const auto* cls : (hasKnownSubtypes ? declared : code.App().GetClass(dart::kInstanceCid))->ConcreteSubtypes()) {
		if (!possible.contains(*std::prev(allRanges.upper_bound(cls->Id()))))
			continue;
		checked = closestSharedSuperclass({ checked != nullptr ? checked : cls, cls });
		if (checked->Parent() == nullptr)
			break;
	}
	return checked;
}

const DartClass* ValueTypes::ClassWithFieldAt(SsaValue* object, int32_t offset, uint64_t addr) {
	const auto* cls = ClassWithFieldsOf(object);
	if (cls != nullptr && offset < cls->Size())
		return cls;
	const auto* checked = remainingClassAt(object, addr);
	return checked != nullptr && offset < checked->Size() ? checked : cls;
}

bool ValueTypes::NeedsCastTo(const DartClass& cls, SsaValue* object, bool isInPromotableVariable, uint64_t addr, const DartNames& names) {
	std::vector<const DartClass*> knownTypes;
	if (const auto* declared = ClassOf(object)) {
		if (declared == &cls || declared->IsSubtypeOf(cls))
			return false;
		knownTypes.push_back(declared);
	}
	// Dart doesn't promote `this`.
	if (const auto branches = classIdBranches.find(object); branches != classIdBranches.end() && isInPromotableVariable && !contexts.IsThis(object))
		for (const auto& branch : std::views::values(branches->second))
			if (code.Cfg().Blocks()[branch.blockWhereInRange].preds.size() == 1 && code.Cfg().Dominates(branch.blockWhereInRange, code.BlockOf(addr))) {
				const auto types = code.App().ClassesWithIds({ { branch.firstId, branch.lastId } }).types;
				if (names.IsPrivateToOtherLibrary(cls) && cls.NameInOtherLibraries() == cls.Name())
					knownTypes.insert(knownTypes.end(), types.begin(), types.end());
				else if (const auto* type = names.TypeWithUsableName(types))
					knownTypes.push_back(type);
			}
	return !knownTypes.empty() && std::ranges::none_of(knownTypes, [&](const DartClass* known) { return known->IsSubtypeOf(cls); });
}

bool ValueTypes::IsKnownClosure(SsaValue* value) const {
	if (value->kind == SsaValue::Param)
		return code.Params().implicitParamName == "closure" && !code.Params().ArgNumber(value->paramIndex);
	ILInstr* definition = code.DefinitionOf(value);
	return definition != nullptr && allocatesClosure(definition);
}

const dart::AbstractType& ValueTypes::declaredParameterType(int argNumber) const {
	const int index = argNumber + (signature.IsNull() ? 0 : signature.num_implicit_parameters());
	return dart::AbstractType::Handle(signature.IsNull() || index >= signature.num_fixed_parameters() ? dart::Object::dynamic_type().ptr() : signature.ParameterTypeAt(index));
}

const dart::AbstractType& ValueTypes::declaredTypeOfParameter(SsaValue* value) const {
	const auto argNumber = RenderReturnValue(code, value).argNumber;
	return argNumber ? declaredParameterType(*argNumber) : dart::Object::dynamic_type();
}

std::optional<dart::RecordShape> ValueTypes::ShapeOfRecordParameter(SsaValue* value) const {
	const auto& type = declaredTypeOfParameter(value);
	return type.IsRecordType() ? std::optional(dart::RecordType::Cast(type).shape()) : std::nullopt;
}

bool ValueTypes::IsKnownInt(SsaValue* value) const {
	if (auto* load = code.FieldLoadOf(value))
		return load->size != dart::kCompressedWordSize || load->isKnownSmi;
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition != nullptr && (definition->Kind() == ILInstr::ToInt || SelectedSmiFrom(code, definition) || order.WritableCalculatedInt(definition) != nullptr))
		return true;
	const auto argNumber = RenderReturnValue(code, value).argNumber;
	return code.WithoutIntConversion(value) != value || (argNumber && declaredParameterType(*argNumber).IsIntType());
}

bool ValueTypes::IsIntOnSomePath(SsaValue* value) const {
	return std::ranges::any_of(PossibleValuesOf({ value }), [&](SsaValue* possible) { return !MayBeBool(code, possible) || IsKnownInt(possible); });
}

bool ValueTypes::isKnownBool(SsaValue* value, std::set<SsaValue*>& visited) const {
	if (!visited.insert(value).second || IsKnownInt(value))
		return false;
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition != nullptr && definition->Kind() == ILInstr::InstanceOf)
		return true;
	const auto returnsBool = [](const dart::FunctionType& type) {
		const auto& returnType = dart::AbstractType::Handle(type.IsNull() ? dart::Object::dynamic_type().ptr() : type.result_type());
		return returnType.IsBoolType() && !returnType.IsNullable();
	};
	const auto* callee = calledFunction(code.DefinitionOf(value));
	if (callee != nullptr && returnsBool(signatureOf(*callee)))
		return true;
	const auto checksTypeOrNull = [&](uint64_t addr) {
		const ILInstr* reader = code.InstructionAt(addr);
		switch (reader->Kind()) {
		case ILInstr::BranchIfSmi:
		case ILInstr::LoadClassId:
		case ILInstr::LoadTaggedClassIdMayBeSmi:
		case ILInstr::TestType: return true;
		case ILInstr::Compare: return static_cast<const CompareInstr*>(reader)->rhs.IsNull();
		default: return false;
		}
	};
	if (std::ranges::any_of(order.ReadAddrs(value), checksTypeOrNull))
		return false;
	if (returnsBool(signature) && std::ranges::count(std::views::values(reaching.returnOf), value) != 0)
		return true;
	if (std::ranges::any_of(value->users, [&](SsaValue* user) { return user->kind == SsaValue::Phi && user->replacedBy == nullptr && isKnownBool(user, visited); }))
		return true;
	return std::ranges::any_of(order.UseAddrs(value), [&](uint64_t addr) {
		ILInstr* reader = code.InstructionAt(addr);
		if (reader->Kind() == ILInstr::BinaryOp)
			return NegatesBool(code, static_cast<BinaryOpInstr*>(reader)) && code.ValueReadAt(addr, static_cast<BinaryOpInstr*>(reader)->lhs.reg) == value;
		if (reader->Kind() != ILInstr::ConditionalBranch)
			return false;
		const auto* branch = static_cast<ConditionalBranchInstr*>(reader);
		return (branch->form == ConditionalBranchInstr::Form::Tbz || branch->form == ConditionalBranchInstr::Form::Tbnz) && branch->bit == dart::kBoolValueBitPosition && code.ValueReadAt(addr, branch->reg) == value;
	});
}

// In Dart, an `int` plus, minus or times a `dynamic` is a `num`.
std::string ValueTypes::StaticTypeOfInt(SsaValue* value, std::set<SsaValue*> joinedInts) const {
	value = code.WithoutIntConversion(value);
	if (Immediate(code.LoadedConstant(value)))
		return "int";
	if (value->kind == SsaValue::Phi) {
		if (!joinedInts.insert(value).second)
			return "int";
		return std::ranges::all_of(value->operands, [&](SsaValue* operand) {
			SsaValue* assigned = finalReplacement(operand);
			return assigned == value || Immediate(code.LoadedConstant(assigned)) || (IsKnownInt(assigned) && StaticTypeOfInt(assigned, joinedInts) != "num");
		}) ? "int" : "dynamic";
	}
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr || order.WritableCalculatedInt(definition) == nullptr) {
		const auto argNumber = RenderReturnValue(code, value).argNumber;
		return argNumber && declaredParameterType(*argNumber).IsIntType() ? "int" : "dynamic";
	}
	const auto typeAt = [&](const CompareInstr::Operand& operand) {
		return code.ImmediateReadAt(definition->Start(), operand) ? "int" : StaticTypeOfInt(code.ValueReadAt(definition->Start(), operand.reg), joinedInts);
	};
	if (definition->Kind() == ILInstr::UnaryOp)
		return typeAt(CompareInstr::Operand::FromReg(static_cast<const UnaryOpInstr*>(definition)->srcReg));
	auto* binary = static_cast<const BinaryOpInstr*>(definition);
	using Op = BinaryOpInstr::Op;
	const bool keepsNum = binary->op == Op::Add || binary->op == Op::Sub || binary->op == Op::Mul;
	const auto lhsType = typeAt(binary->lhs);
	return lhsType == "int" && keepsNum && typeAt(binary->rhs) != "int" ? "num" : lhsType;
}

bool ValueTypes::MayBeUnboxedInt(const CompareInstr* compare, const CompareInstr::Operand& operand) const {
	const auto* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(compare->Start(), operand.reg) : nullptr;
	auto* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && (definition->Kind() == ILInstr::UnaryOp || definition->Kind() == ILInstr::Unknown || definition->Kind() == ILInstr::LoadInt32
		|| (definition->Kind() == ILInstr::LoadArrayElement && static_cast<LoadArrayElementInstr*>(definition)->arrayOp.arrType != ArrayOp::List)
		|| (definition->Kind() == ILInstr::BinaryOp && !NegatesBool(code, static_cast<BinaryOpInstr*>(definition))));
}

std::optional<int64_t> ValueTypes::ReturnedInt(const SsaValue* value) const {
	const auto number = Immediate(code.LoadedConstant(value));
	if (!number || number == 0)
		return number;
	const auto returnsUnboxedInt = code.Function().EvidenceOfReturnedInt().IsUnboxed();
	return returnsUnboxedInt ? std::optional(*returnsUnboxedInt ? *number : *number >> dart::kSmiTagSize) : std::nullopt;
}

std::optional<int64_t> ValueTypes::AssignedInt(SsaValue* joinedValue, const SsaValue* assigned) const {
	const auto number = Immediate(code.LoadedConstant(assigned));
	if (!number || HoldsUnboxedInt(code, joinedValue))
		return number;
	if (returnedValues.contains(joinedValue))
		return ReturnedInt(assigned);
	return HoldsObject(code, joinedValue) ? std::optional(*number >> dart::kSmiTagSize) : std::nullopt;
}

std::string ValueTypes::ConstantIntAt(uint64_t addr, A64::Register reg, SsaValue* value, int64_t constant) {
	const auto number = std::to_string(constant);
	if (constant == 0 || constant % 2 != 0 || !dart::Smi::IsValid(constant >> dart::kSmiTagSize))
		return number;
	const auto membersCalledBy = [&](const GdtCallInstr* call) { return MembersCalledBy(call); };
	auto evidence = EvidenceOfArgument(code.InstructionAt(addr), (int)reg, membersCalledBy, decompilationContext);
	if (value != nullptr)
		evidence |= EvidenceOfInt(code, value, membersCalledBy, decompilationContext);
	if (const auto* calculation = code.InstructionOfKindAt<BinaryOpInstr>(addr, ILInstr::BinaryOp))
		evidence.hasUnboxedInt |= calculation->width == sizeof(int64_t);
	if (const auto* compare = code.InstructionOfKindAt<CompareInstr>(addr, ILInstr::Compare)) {
		const bool comparesWholeRegisters = compare->width == sizeof(int64_t);
		evidence |= { comparesWholeRegisters, !comparesWholeRegisters && !MayBeUnboxedInt(compare, compare->lhs) && !MayBeUnboxedInt(compare, compare->rhs) };
	}
	const auto isUnboxed = evidence.IsUnboxed();
	const auto smi = std::to_string(constant >> dart::kSmiTagSize);
	return isUnboxed ? *isUnboxed ? number : smi : number + " /* or " + smi + " */";
}

bool ValueTypes::UnboxesDouble(const LoadFieldInstr& load) {
	SsaValue* object = FunctionInstructions::MayUnboxDouble(load) ? code.ValueReadAt(load.Start(), load.objReg) : nullptr;
	if (object == nullptr)
		return false;
	const auto* typeCheck = operations.TypeCheckOf(object);
	if (code.IsCheckedToBeNumber(object, load.Start()) == true || (typeCheck != nullptr && typeCheck->IsForDouble() && code.AlwaysRunsBefore(typeCheck->StatementAddr(), load.Start())))
		return true;
	// This reads a number without checking the class, so the object is a double here when it is one in any call.
	return !code.ReadsClassOf(object) && std::ranges::any_of(PossibleValuesOf({ object }), [&](SsaValue* possible) { return isDoubleInSomeCall(possible); });
}

bool ValueTypes::ReadsFieldOrDouble(const LoadFieldInstr& load) {
	SsaValue* object = FunctionInstructions::MayUnboxDouble(load) ? code.ValueReadAt(load.Start(), load.objReg) : nullptr;
	if (object == nullptr || operations.TypeCheckOf(object) != nullptr || UnboxesDouble(load) || code.IsCheckedToBeNumber(object, load.Start()) == false)
		return false;
	const auto hasTypeOfObject = [&](const SsaValue* value) { return value == object || haveSameDeclaredType(value, object); };
	const auto showsOtherClass = [&](const auto& il) {
		if (il->Kind() == ILInstr::StoreField)
			return hasTypeOfObject(code.ValueReadAt(il->Start(), static_cast<const StoreFieldInstr*>(il)->objReg));
		const auto* read = il->Kind() == ILInstr::LoadField ? static_cast<const LoadFieldInstr*>(il) : nullptr;
		return read != nullptr && read->offset != load.offset && hasTypeOfObject(code.ValueReadAt(read->Start(), read->objReg));
	};
	const auto mayBeDouble = [&](const DartClass* cls) { return code.App().GetClass(dart::kDoubleCid)->IsSubtypeOf(*cls); };
	const auto* cls = ClassOf(object);
	const auto* objectLoad = code.FieldLoadOf(object);
	return (cls == nullptr || mayBeDouble(cls)) && std::ranges::none_of(code.All(), showsOtherClass)
		&& (objectLoad == nullptr || std::ranges::all_of(typesStoredInFieldReadBy(*objectLoad), mayBeDouble));
}

bool ValueTypes::haveSameDeclaredType(const SsaValue* value, const SsaValue* other) const {
	if (value == nullptr || other == nullptr)
		return false;
	const auto* load = code.FieldLoadOf(value);
	const auto* otherLoad = code.FieldLoadOf(other);
	const bool areFromSameField = load != nullptr && otherLoad != nullptr && load->offset == otherLoad->offset
		&& haveSameDeclaredType(code.ValueReadAt(load->Start(), load->objReg), code.ValueReadAt(otherLoad->Start(), otherLoad->objReg));
	return (value == other || areFromSameField) && !code.ReadsClassOf(value) && !code.ReadsClassOf(other);
}

std::set<const DartClass*> ValueTypes::typesStoredInFieldReadBy(const LoadFieldInstr& load) {
	SsaValue* object = code.ValueReadAt(load.Start(), load.objReg);
	const auto* cls = object != nullptr ? ClassWithFieldsOf(object) : nullptr;
	const int32_t offset = (int32_t)load.offset + dart::kHeapObjectTag;
	auto types = cls != nullptr && !cls->IsFieldOfGenericClass(offset) ? cls->TypesStoredInField(offset) : std::set<const DartClass*>{};
	for (const auto& il : code.All()) {
		const auto* store = il->Kind() == ILInstr::StoreField ? static_cast<const StoreFieldInstr*>(il) : nullptr;
		SsaValue* stored = store != nullptr ? code.ValueReadAt(store->Start(), store->valReg) : nullptr;
		if (stored == nullptr || store->offset != load.offset || !haveSameDeclaredType(code.ValueReadAt(store->Start(), store->objReg), object))
			continue;
		for (SsaValue* possible : PossibleValuesOf({ stored }))
			if (const auto* storedClass = code.IsBoxedDouble(possible) ? code.App().GetClass(dart::kDoubleCid) : ClassOf(possible))
				types.insert(storedClass);
	}
	return types;
}

bool ValueTypes::isDoubleInSomeCall(SsaValue* object) {
	if (code.IsBoxedDouble(object) || isElementOfConstantDoubleList(object))
		return true;
	const auto* doubleClass = code.App().GetClass(dart::Type::Handle(dart::Type::Double()).type_class_id());
	const auto isDouble = [&](const DartClass* cls) { return cls->IsSubtypeOf(*doubleClass); };
	if (auto* load = code.FieldLoadOf(object)) {
		if (std::ranges::any_of(typesStoredInFieldReadBy(*load), isDouble))
			return true;
		if (const auto captured = contexts.VariableAt(load))
			return captured->isDouble || (captured->cls != nullptr && isDouble(captured->cls));
		SsaValue* record = code.ValueReadAt(load->Start(), load->objReg);
		if (const auto& type = record != nullptr ? declaredTypeOfParameter(record) : dart::Object::dynamic_type(); type.IsRecordType()) {
			const intptr_t index = ((int32_t)load->offset + dart::kHeapObjectTag - dart::Record::field_offset(0)) / dart::kCompressedWordSize;
			return dart::AbstractType::Handle(dart::RecordType::Cast(type).FieldTypeAt(index)).IsDoubleType();
		}
	}
	const auto* declaredClass = DeclaredClassOf(object);
	if (declaredClass != nullptr && isDouble(declaredClass))
		return true;
	if (const auto* load = code.StaticFieldLoadOf(object)) {
		const auto* field = code.App().StaticFieldAt(load->fieldOffset);
		return field != nullptr && field->HoldsDouble();
	}
	if (const auto argNumber = RenderReturnValue(code, object).argNumber)
		return declaredParameterType(*argNumber).IsDoubleType() || code.Params().doubleArgs.contains(*argNumber);
	const auto returnsDouble = [&](const DartFunction* fn) {
		const auto* method = fn->Class().SourceMethod(fn->Name());
		const auto& type = signatureOf(*fn);
		// The number that a member of these classes returns is a double when the code reads one from it.
		const auto classId = fn->Class().Id();
		return classId == dart::kDoubleCid || classId == dart::kNumberCid || classId == dart::kIntegerCid || (method != nullptr && isDoubleInSource(method->returnType))
			|| (!type.IsNull() && dart::AbstractType::Handle(type.result_type()).IsDoubleType());
	};
	ILInstr* definition = code.DefinitionOf(object);
	if (definition != nullptr && definition->Kind() == ILInstr::GdtCall) {
		// Of what the methods of small ints return, only a double contains an unboxed double.
		const auto* load = code.ClassIdLoadReadAt(definition->Start(), A64::Register::R0);
		return load != nullptr && load->mayBeSmi;
	}
	const auto* callee = calledFunction(definition);
	return callee != nullptr && (callee->MayReturnBoxedDouble() || (!callee->CallableFunctionsWithItsCode().empty() && std::ranges::all_of(callee->CallableFunctionsWithItsCode(), returnsDouble)));
}

bool ValueTypes::isElementOfConstantDoubleList(SsaValue* object) const {
	ILInstr* load = code.DefinitionOf(object);
	const auto element = load != nullptr ? ElementAccessedBy(code, load) : std::nullopt;
	const SsaValue* array = element ? code.ValueReadAt(load->Start(), element->arrReg) : nullptr;
	const auto* constant = array != nullptr ? code.LoadedConstant(array) : nullptr;
	if (constant == nullptr)
		return false;
	const auto& list = dart::Object::Handle(constant->Instance());
	return list.IsArray() && dart::AbstractType::Handle(dart::TypeArguments::Handle(dart::Array::Cast(list).GetTypeArguments()).TypeAtNullSafe(0)).IsDoubleType();
}

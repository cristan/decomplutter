#include "pch.h"
#include "FunctionValues.h"
#include "AsmWriter.h"
#include "ClassFields.h"
#include "DartApp.h"
#include "DartNames.h"
#include "DartSignature.h"
#include "DartStub.h"
#include "DecompilationContext.h"
#include "EvaluationOrder.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "NullChecks.h"
#include "TypeArguments.h"
#include "DartClass.h"
#include "DartEmitter.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <functional>
#include <ranges>
#include <utility>

namespace {

std::string fieldNameFromOffset(int32_t offset) {
	return std::format("field_{:x}", offset);
}

// Returns the type a variable needs to hold values of these types:
// their one type, nullable when some are `Null`, or `dynamic` otherwise.
std::string commonType(const std::vector<std::optional<std::string>>& types) {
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

int64_t listElementSize(intptr_t classId) {
	return dart::IsTypedDataClassId(classId) ? dart::TypedDataBase::ElementSizeInBytes(classId) : dart::kCompressedWordSize;
}

// The bits of 0.0 are those of the int 0.
bool storesZeroDouble(intptr_t listClassId, A64::Register valReg) {
	return valReg == A64::Register::ZR && (listClassId == dart::kTypedDataFloat32ArrayCid || listClassId == dart::kTypedDataFloat64ArrayCid);
}

Expression lowest32BitsOf(const Expression& number) {
	return { operandText(number, kBitwiseAndPrecedence) + " & 0xffffffff", kBitwiseAndPrecedence };
}

std::string bitMaskText(int64_t mask) {
	return mask > -10 && mask < 10 ? std::to_string(mask) : std::format("{:#x}", mask);
}

// A Smi is loaded as twice its value.
bool mayBeSmi(const VarValue* value) {
	const int64_t loaded = Immediate(value).value_or(0);
	return loaded != 0 && loaded % 2 == 0;
}

}  // namespace

FunctionValues::FunctionValues(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const EvaluationOrder& order, NullChecks& nullChecks, const ShownAssembly& shown, bool describesUnwritableValues, CapturedVariableDeclarations capturedVariableDeclarations)
	: code(code), cfg(code.Cfg()), il_insns(code.All()), reaching(code.Reaching()), signature(signatureOf(code.Function())), returnedValues(code.ReturnedValues()),
	decompilationContext(decompilationContext), contexts(contexts), names(names), nameOfClosure(nameOfClosure), operations(operations), order(order), nullChecks(nullChecks), shown(shown), describesUnwritableValues(describesUnwritableValues), capturedVariableDeclarations(capturedVariableDeclarations), takenNames(contexts.VariableNames()) {
	takenNames.merge(code.Params().KnownNames());
	for (const auto& name : std::views::values(nameOfClosure))
		takenNames.insert(name);
	for (const auto& il : il_insns)
		if (const auto* field = il->Kind() == ILInstr::StoreStaticField ? code.App().StaticFieldAt(static_cast<StoreStaticFieldInstr*>(il.get())->fieldOffset)
				: il->Kind() == ILInstr::LoadStaticField ? code.App().StaticFieldAt(static_cast<LoadStaticFieldInstr*>(il.get())->fieldOffset) : nullptr;
			field != nullptr && field->cls.IsTopClass())
			takenNames.insert(names.WrittenFieldName(*field));
	// The code of a late field read loads the field's Field object.
	for (const auto& il : il_insns)
		if (const auto load = il->GetRegisterLoad(); load.value != nullptr && load.value->RawTypeId() == dart::kFieldCid)
			if (const auto& field = static_cast<VarField*>(load.value)->field; field.cls.IsTopClass())
				takenNames.insert(names.WrittenFieldName(field));
}

std::optional<Expression> FunctionValues::ObjectValue(SsaValue* value, Consumed& consumed) {
	Consumed valueConsumed;
	if (auto object = writableValue(value, valueConsumed)) {
		object->text.MarkAsDartOf(WritesIntConversion(value) ? value : code.WithoutIntConversion(value));
		consumed.merge(valueConsumed);
		return object;
	}
	return describesUnwritableValues ? std::optional(describedValue(value, consumed)) : std::nullopt;
}

Expression FunctionValues::describedValue(SsaValue* value, Consumed& consumed) {
	ILInstr* il = code.DefinitionOf(value);
	auto* constant = il != nullptr ? il->GetRegisterLoad().value : nullptr;
	if (constant != nullptr && !mayBeSmi(constant))
		return literal(constant->ToString());
	const auto useAddrs = order.UseAddrs(value);
	if (il != nullptr && useAddrs.size() == 1 && std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) == 0
		&& (!MayMakeSmi(il) || code.InstructionOfKindAt<BinaryOpInstr>(useAddrs[0], ILInstr::BinaryOp) != nullptr)) {
		Consumed valueConsumed;
		const auto mayChange = [&](uint64_t addr) {
			ILInstr* load = code.InstructionAt(addr);
			return load->Kind() == ILInstr::LoadField || load->Kind() == ILInstr::LoadStaticField ? order.MayChangeBefore(useAddrs[0], load)
				: load->Kind() == ILInstr::LoadArrayElement && code.AnyInstructionBetween(addr, useAddrs[0], [](ILInstr* between) { return callsOrStoresField(between) || between->Kind() == ILInstr::StoreArrayElement; });
		};
		valueConsumed.instructions.insert(il->Start());
		if (auto computed = ComputedValue(il, valueConsumed); computed && std::ranges::none_of(valueConsumed.instructions, mayChange)) {
			consumed.merge(valueConsumed);
			return *computed;
		}
	}
	return { SsaName(value, code.AnalyzedData()), value->kind == SsaValue::Phi ? 0 : kPrimaryPrecedence };
}

std::optional<Expression> FunctionValues::ComputedValue(ILInstr* il, Consumed& consumed) {
	const bool combinesBits = il->Kind() == ILInstr::BinaryOp && static_cast<BinaryOpInstr*>(il)->combinesBits();
	const auto operandAt = [&](const CompareInstr::Operand& operand) -> std::optional<Expression> {
		if (const auto mask = combinesBits && !describesUnwritableValues ? code.ImmediateReadAt(il->Start(), operand) : std::nullopt)
			return literal(bitMaskText(*mask));
		return operand.kind == CompareInstr::Operand::Reg ? calculationOperand(il->Start(), operand.reg, consumed) : literal(describesUnwritableValues ? operand.Name() : std::to_string(operand.imm));
	};
	switch (il->Kind()) {
	case ILInstr::BinaryOp: {
		auto* binary = static_cast<BinaryOpInstr*>(il);
		if (auto negated = negatedBool(binary, consumed))
			return negated;
		const auto lhs = binary->op == BinaryOpInstr::Op::LShr && binary->width == sizeof(uint32_t) ? Uint32At(binary->Start(), binary->lhs.reg, consumed) : operandAt(binary->lhs);
		const auto rhs = lhs ? operandAt(binary->rhs) : std::nullopt;
		if (!lhs)
			return std::nullopt;
		if (binary->op == BinaryOpInstr::Op::BitExtract) {
			if (binary->bitWidth == 0 || binary->bitOffset > 63 || binary->bitWidth > 64 - binary->bitOffset)
				return std::nullopt;
			// Dart's unsigned shift has the same zero-fill semantics as UBFX.
			// Masking is required when the extracted field is narrower than the
			// source register.  The full-width case is only valid at offset zero.
			DartText expression = "(" + lhs->text + " >>> " + DartText(std::to_string(binary->bitOffset)) + ")";
			if (binary->bitWidth < 64) {
				const uint64_t mask = (uint64_t{ 1 } << binary->bitWidth) - 1;
				expression += " & " + DartText(std::to_string(mask));
			}
			return Expression{ std::move(expression), kPrimaryPrecedence };
		}
		if (!rhs)
			return std::nullopt;
		if (binary->op == BinaryOpInstr::Op::UDiv)
			return Expression{ "unsignedDivide(" + lhs->text + ", " + rhs->text + ")", kPrimaryPrecedence };
		if (SsaValue* mapOrSet = MapOrSetWithLengthFrom(code, il); mapOrSet != nullptr && !IsThis(mapOrSet))
			if (const auto object = ObjectValue(mapOrSet, consumed))
				return Expression{ operandText(*object, kPrimaryPrecedence) + ".length", kPrimaryPrecedence };
		const int precedence = callPrecedence(binary->infixOperator());
		const auto calculation = order.Uint32().OnlyClearsHigherBits(binary) ? *lhs : Expression{ operandText(*lhs, precedence) + " " + binary->infixOperator() + " " + operandText(*rhs, precedence + 1), precedence };
		return order.Uint32().NeedsMask(binary) ? lowest32BitsOf(calculation) : calculation;
	}
	case ILInstr::UnaryOp: {
		auto* unary = static_cast<UnaryOpInstr*>(il);
		if (unary->op == UnaryOpInstr::Op::SignExtendInt32)
			return order.WritableCalculatedInt(il) != nullptr ? calculationOperand(il->Start(), unary->srcReg, consumed) : std::nullopt;
		const auto operand = calculationOperand(il->Start(), unary->srcReg, consumed);
		if (!operand)
			return std::nullopt;
		return Expression{ (unary->op == UnaryOpInstr::Op::Neg ? "-" : "~") + operandText(*operand, kPrimaryPrecedence), kPrefixPrecedence };
	}
	case ILInstr::Select: {
		auto* select = static_cast<SelectInstr*>(il);
		if (auto selected = selectedValue(select, consumed))
			return selected;
		const auto condition = std::format("({}) ? ", conditionCodeName(select->cc));
		if (select->form != SelectInstr::Form::Csel)
			return Expression{ condition + (select->form == SelectInstr::Form::Cset ? "1 : 0" : "-1 : 0"), 0 };
		const auto trueValue = operandAt(select->trueVal);
		const auto falseValue = operandAt(select->falseVal);
		return trueValue && falseValue ? std::optional(Expression{ condition + trueValue->text + " : " + falseValue->text, 0 }) : std::nullopt;
	}
	case ILInstr::LoadField:
	case ILInstr::LoadStaticField: {
		const auto loaded = reaching.defOf.find({ il->Start(), (int)il->ForwardingEffect().written });
		return loaded != reaching.defOf.end() ? fieldRead(loaded->second, il->Start(), consumed) : std::nullopt;
	}
	case ILInstr::LoadArrayElement: {
		auto* load = static_cast<LoadArrayElementInstr*>(il);
		return arrayElement(il->Start(), load->arrReg, load->idx, load->arrayOp, consumed);
	}
	default:
		return std::nullopt;
	}
}

std::optional<Condition> FunctionValues::ConditionReadBy(const ILInstr* il, arm64_cc cc, Consumed& consumed) {
	static const std::unordered_map<arm64_cc, std::string> signedOperators{
		{ ARM64_CC_EQ, "==" }, { ARM64_CC_NE, "!=" }, { ARM64_CC_LT, "<" }, { ARM64_CC_LE, "<=" }, { ARM64_CC_GT, ">" }, { ARM64_CC_GE, ">=" } };
	if (auto* compareDouble = code.DoubleCompareReadBy(il))
		return conditionOfDoubles(compareDouble, cc, consumed);
	CompareInstr* compare = code.CompareReadBy(il);
	const auto op = signedOperators.find(cc);
	if (const auto test = code.ClassIdTestReadBy(il, cc))
		if (auto condition = typeTest(*test, consumed)) {
			consumed.instructions.insert({ test->load->Start(), test->classIdReader->Start(), compare->Start() });
			return condition;
		}
	if (compare == nullptr || op == signedOperators.end())
		return std::nullopt;
	consumed.instructions.insert(compare->Start());
	if (compare->op == CompareInstr::Op::Tst) {
		const auto isAnyBitSet = compare->rhs.kind == CompareInstr::Operand::Imm && (cc == ARM64_CC_EQ || cc == ARM64_CC_NE) ? BitTest(compare->Start(), compare->lhs.reg, compare->rhs.imm, consumed) : std::nullopt;
		return isAnyBitSet && cc == ARM64_CC_EQ ? std::optional(isAnyBitSet->Negated()) : isAnyBitSet;
	}
	const bool comparesWithNegative = compare->op == CompareInstr::Op::Cmn;
	if (comparesWithNegative && compare->rhs.kind != CompareInstr::Operand::Imm)
		return std::nullopt;
	if (compare->rhs.IsNull()) {
		const auto value = ObjectAt(compare->Start(), compare->lhs.reg, consumed);
		return value ? std::optional(comparisonToNull(*value, code.ValueReadAt(compare->Start(), compare->lhs.reg), op->second == "==")) : std::nullopt;
	}
	if (compare->width != 8) {
		const int64_t immediate = comparesWithNegative ? -compare->rhs.imm : compare->rhs.imm;
		if (cc != ARM64_CC_EQ && cc != ARM64_CC_NE)
			return std::nullopt;
		if (IsSetAsUnboxedInt(code, code.ValueReadAt(compare->Start(), compare->lhs.reg)) || IsSetAsUnboxedInt(code, code.ValueReadAt(compare->Start(), compare->rhs.reg))) {
			const auto lhs = Uint32At(compare->Start(), compare->lhs.reg, consumed);
			const auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? literal(std::to_string((uint32_t)immediate)) : Uint32At(compare->Start(), compare->rhs.reg, consumed);
			return lhs && rhs ? std::optional(comparison(operandText(*lhs, kEqualityPrecedence + 1), op->second, operandText(*rhs, kEqualityPrecedence + 1))) : std::nullopt;
		}
		if (mayBeUnboxedInt(compare, compare->lhs) || mayBeUnboxedInt(compare, compare->rhs))
			return std::nullopt;
		if (compare->rhs.kind == CompareInstr::Operand::Imm) {
			// A small int is stored as twice its value.
			const auto number = ObjectAt(compare->Start(), compare->lhs.reg, consumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op->second, std::to_string(immediate / 2))) : std::nullopt;
		}
		const auto isSame = conditionOfSameObject(compare, consumed);
		return isSame && cc == ARM64_CC_NE ? std::optional(isSame->Negated()) : isSame;
	}
	const auto lhs = UnboxedIntAt(compare->Start(), compare->lhs.reg, consumed);
	const auto immediate = code.ImmediateReadAt(compare->Start(), compare->rhs);
	const auto rhs = immediate ? std::optional<DartText>(std::to_string(comparesWithNegative ? -*immediate : *immediate)) : UnboxedIntAt(compare->Start(), compare->rhs.reg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	return comparison(*lhs, op->second, *rhs);
}

std::optional<SwitchedValue> FunctionValues::ValueSwitchedOnBy(const JumpThroughTableInstr* jump, Consumed& consumed) {
	const auto number = code.IntSwitchedOnBy(jump);
	if (auto switched = enumSwitchedOnBy(jump, number, consumed))
		return switched;
	const auto index = Immediate(LoadedConstant(number.value));
	const auto value = index ? literal(std::to_string(*index >> dart::kSmiTagSize)) : ObjectValue(number.value, consumed);
	if (!value)
		return std::nullopt;
	consumed.instructions.insert(number.instructionAddrs.begin(), number.instructionAddrs.end());
	SwitchedValue switched{ .value = *value, .coversWholeEnum = false };
	for (int64_t i = 0; i < (int64_t)jump->targets.size(); ++i)
		switched.constants.push_back(std::to_string(number.first + i));
	return switched;
}

std::optional<SwitchedValue> FunctionValues::enumSwitchedOnBy(const JumpThroughTableInstr* jump, const SwitchedInt& number, Consumed& consumed) {
	const auto* load = code.FieldLoadOf(number.value);
	SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const auto* cls = object != nullptr ? classWithFieldsOf(object) : nullptr;
	const auto& indexField = dart::Field::Handle(dart::IsolateGroup::Current()->object_store()->enum_index_field());
	if (cls == nullptr || (intptr_t)load->offset + dart::kHeapObjectTag != indexField.TargetOffset() || !names.IsNameable(*cls) || order.MayChangeFieldsBetween(load->Start(), jump->Start()))
		return std::nullopt;
	const auto nameAtIndex = decompilationContext.enumValueNames.find(cls->Id());
	const auto indexes = std::views::iota(number.first, number.first + (int64_t)jump->targets.size());
	if (nameAtIndex == decompilationContext.enumValueNames.end() || !std::ranges::all_of(indexes, [&](int64_t index) { return nameAtIndex->second.contains(index); }))
		return std::nullopt;
	const auto value = ObjectAt(load->Start(), load->objReg, consumed);
	if (!value)
		return std::nullopt;
	SwitchedValue switched{ .value = *value, .coversWholeEnum = nameAtIndex->second.size() == jump->targets.size() };
	for (const int64_t index : indexes)
		switched.constants.push_back(names.ClassName(*cls, consumed) + "." + nameAtIndex->second.at(index));
	consumed.instructions.insert(number.instructionAddrs.begin(), number.instructionAddrs.end());
	consumed.instructions.insert(load->Start());
	return switched;
}

// Returns the condition under which the value in the register has any of the mask's bits set.
std::optional<Condition> FunctionValues::BitTest(uint64_t addr, A64::Register reg, int64_t mask, Consumed& consumed) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	if (value == nullptr)
		return std::nullopt;
	// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
	if (mask == int64_t{ 1 } << dart::kBoolValueBitPosition && !isKnownInt(value) && !HoldsUnboxedInt(code, value, true)) {
		const auto isTrue = BoolAt(addr, reg, consumed);
		return isTrue ? std::optional(isTrue->Negated()) : std::nullopt;
	}
	const auto* load = code.FieldLoadOf(value);
	// A test of the lowest bit can also check whether the register holds a small int or an object.
	const bool isUnboxed = load != nullptr ? load->size == sizeof(int64_t) : (mask != 1 && isKnownInt(value)) || HoldsUnboxedInt(code, value);
	const auto number = isUnboxed ? ObjectValue(value, consumed) : std::nullopt;
	if (!number)
		return std::nullopt;
	if (mask == 1)
		return Condition{ operandText(*number, kPrimaryPrecedence) + ".isOdd", operandText(*number, kPrimaryPrecedence) + ".isEven" };
	return comparison(operandText(*number, kBitwiseAndPrecedence) + " & " + bitMaskText(mask), "!=", "0");
}

std::optional<Condition> FunctionValues::typeTest(const ClassIdTest& test, Consumed& consumed) {
	std::optional<Condition> isOfAnyType;
	const SsaValue* value = code.ValueReadAt(test.load->Start(), test.load->objReg);
	for (int64_t firstId = test.firstId; firstId <= test.lastId; ) {
		const auto object = ObjectAt(test.load->Start(), test.load->objReg, consumed);
		if (!object)
			return std::nullopt;
		int64_t lastId = test.lastId;
		auto isOfType = hasClassId(*object, value, firstId, lastId, consumed);
		while (!isOfType && lastId > firstId)
			isOfType = hasClassId(*object, value, firstId, --lastId, consumed);
		if (!isOfType)
			return std::nullopt;
		isOfAnyType = isOfAnyType ? eitherOf(*isOfAnyType, *isOfType) : *isOfType;
		firstId = lastId + 1;
	}
	return test.holdsOutsideRange ? isOfAnyType->Negated() : isOfAnyType;
}

std::optional<Condition> FunctionValues::hasClassId(const Expression& object, const SsaValue* value, int64_t firstId, int64_t lastId, Consumed& consumed) const {
	auto [types, onlyClass] = code.App().ClassesWithIds({ { firstId, lastId } });
	std::erase_if(types, [&](const DartClass* type) { return !names.IsNameable(*type) && type->NameInOtherLibraries() == type->Name(); });
	if (!types.empty()) {
		const auto publicType = std::ranges::find_if_not(types, [&](const DartClass* type) { return names.IsPrivateToOtherLibrary(type->Name(), type->Library()); });
		return isInstanceOf(operandText(object, kRelationalPrecedence + 1), value, names.ClassName(publicType != types.end() ? **publicType : *types.front(), consumed));
	}
	// A class that the VM predefines can have another runtimeType, such as int for a _Smi, and that of a generic class has type arguments.
	if (onlyClass == nullptr || !names.IsNameable(*onlyClass) || onlyClass->Id() < dart::kNumPredefinedCids || onlyClass->NumTypeParameters() != 0)
		return std::nullopt;
	return comparison(operandText(object, kPrimaryPrecedence) + ".runtimeType", "==", names.ClassName(*onlyClass, consumed));
}

bool FunctionValues::mayBeUnboxedInt(const CompareInstr* compare, const CompareInstr::Operand& operand) const {
	const auto* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(compare->Start(), operand.reg) : nullptr;
	auto* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && (definition->Kind() == ILInstr::UnaryOp || definition->Kind() == ILInstr::Unknown
		|| (definition->Kind() == ILInstr::LoadArrayElement && static_cast<LoadArrayElementInstr*>(definition)->arrayOp.arrType != ArrayOp::List)
		|| (definition->Kind() == ILInstr::BinaryOp && !NegatesBool(code, static_cast<BinaryOpInstr*>(definition))));
}

// Returns the condition under which the compared registers hold the same object or int, such as `arg0 == QuickSaveMode.on`.
std::optional<Condition> FunctionValues::conditionOfSameObject(CompareInstr* compare, Consumed& consumed) {
	const auto lhs = ObjectAt(compare->Start(), compare->lhs.reg, consumed);
	const auto rhs = ObjectAt(compare->Start(), compare->rhs.reg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	if (lhs->equalsOnlyItself || rhs->equalsOnlyItself || compare->op == CompareInstr::Op::CompareNullableInts)
		return comparison(operandText(*lhs, kEqualityPrecedence + 1), "==", operandText(*rhs, kEqualityPrecedence + 1));
	const auto identical = "identical(" + lhs->text + ", " + rhs->text + ")";
	return Condition{ identical, "!" + identical };
}

std::optional<DartText> FunctionValues::UnboxedIntAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	const auto number = value != nullptr ? ObjectValue(value, consumed) : std::nullopt;
	return number ? std::optional(operandText(*number, kRelationalPrecedence + 1)) : std::nullopt;
}

std::optional<Expression> FunctionValues::selectedValue(SelectInstr* select, Consumed& consumed) {
	// A conditional repeats its operands, so nesting `min` calls would double the Dart with each one.
	if (select->form != SelectInstr::Form::Csel || code.IsNestedSelect(select))
		return std::nullopt;
	const auto condition = ConditionReadBy(select, select->cc, consumed);
	const auto trueValue = ObjectAt(select->Start(), select->trueVal.reg, consumed);
	const auto falseValue = ObjectAt(select->Start(), select->falseVal.reg, consumed);
	return condition && trueValue && falseValue ? std::optional(choice(*condition, *trueValue, *falseValue)) : std::nullopt;
}

std::optional<Expression> FunctionValues::selectedSmi(SsaValue* value, Consumed& consumed) {
	const ILInstr* definition = code.DefinitionOf(value);
	const auto selected = definition != nullptr ? SelectedSmiFrom(code, definition) : std::nullopt;
	const auto condition = selected ? ConditionReadBy(selected->select, selected->select->cc, consumed) : std::nullopt;
	if (!condition)
		return std::nullopt;
	consumed.instructions.insert(selected->instructionAddrs.begin(), selected->instructionAddrs.end());
	return choice(*condition, literal(std::to_string(selected->whereTrue)), literal(std::to_string(selected->whereFalse)));
}

std::optional<Condition> FunctionValues::BoolAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	if (value != nullptr && isIntOnSomePath(value))
		return std::nullopt;
	ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	if (definition != nullptr && definition->Kind() == ILInstr::BinaryOp && NegatesBool(code, static_cast<BinaryOpInstr*>(definition))) {
		consumed.instructions.insert(definition->Start());
		const auto operand = BoolAt(definition->Start(), static_cast<BinaryOpInstr*>(definition)->lhs.reg, consumed);
		return operand ? std::optional(operand->Negated()) : std::nullopt;
	}
	const auto text = ObjectAt(addr, reg, consumed);
	return text ? std::optional(conditionThat(*text)) : std::nullopt;
}

std::optional<Expression> FunctionValues::negatedBool(BinaryOpInstr* binary, Consumed& consumed) {
	SsaValue* operand = NegatesBool(code, binary) ? code.ValueReadAt(binary->Start(), binary->lhs.reg) : nullptr;
	const auto value = operand != nullptr && !isKnownInt(operand) ? ObjectValue(operand, consumed) : std::nullopt;
	if (!value)
		return std::nullopt;
	return valueOf(conditionThat(*value).Negated());
}

std::optional<Expression> FunctionValues::calculationOperand(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const auto* value = code.ValueReadAt(addr, reg);
	const auto number = Immediate(value != nullptr ? LoadedConstant(value) : code.ConstantReadAt(addr, reg));
	return number ? literal(std::to_string(*number)) : ObjectAt(addr, reg, consumed);
}

std::optional<Expression> FunctionValues::Uint32At(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const auto number = calculationOperand(addr, reg, consumed);
	const auto* value = code.ValueReadAt(addr, reg);
	return number && value != nullptr && !order.Uint32().FitsIn32Bits(value) ? lowest32BitsOf(*number) : number;
}

std::optional<Expression> FunctionValues::arrayElement(uint64_t addr, A64::Register array, VarStorage index, const ArrayOp& arrayOp, Consumed& consumed) {
	const auto arrayText = ObjectAt(addr, array, consumed);
	const auto* indexValue = index.kind == VarStorage::Register ? code.ValueReadAt(addr, index.reg) : nullptr;
	const auto constantIndex = Immediate(indexValue != nullptr ? LoadedConstant(indexValue) : nullptr);
	const auto indexText = constantIndex ? std::optional(literal(std::to_string(*constantIndex >> (arrayOp.hasSmiIndex ? dart::kSmiTagSize : 0))))
		: index.kind == VarStorage::Register ? ObjectAt(addr, index.reg, consumed) : literal(index.Name());
	if (!arrayText || !indexText)
		return std::nullopt;
	const auto text = operandText(*arrayText, kPrimaryPrecedence);
	return Expression{ arrayOp.arrType == ArrayOp::String && arrayOp.isLoad ? text + ".codeUnitAt(" + indexText->text + ")" : text + "[" + indexText->text + "]", kPrimaryPrecedence };
}

std::optional<DartText> FunctionValues::ArrayStore(StoreArrayElementInstr* store, Consumed& consumed) {
	if (store->arrayOp.arrType == ArrayOp::String)
		return std::nullopt;
	const auto element = arrayElement(store->Start(), store->arrReg, store->idx, store->arrayOp, consumed);
	const auto value = element ? storedValue(store->Start(), store->valReg, consumed) : std::nullopt;
	return value ? std::optional(element->text + " = " + *value) : std::nullopt;
}

std::optional<DartText> FunctionValues::CreatedListStore(StoreArrayElementInstr* store, Consumed& consumed) {
	const auto* list = code.ValueReadAt(store->Start(), store->arrReg);
	const auto cid = list != nullptr ? code.ClassIdOfCreatedList(list) : dart::kIllegalCid;
	if (cid == dart::kIllegalCid || store->arrayOp.arrType == ArrayOp::Unknown || store->arrayOp.size != listElementSize(cid))
		return std::nullopt;
	const auto element = arrayElement(store->Start(), store->arrReg, store->idx, store->arrayOp, consumed);
	const auto constantInt = code.ConstantIntStoredBy(*store);
	const auto value = storesZeroDouble(cid, store->valReg) ? std::optional<DartText>("0.0") : constantInt ? std::to_string(*constantInt) : storedValue(store->Start(), store->valReg, consumed);
	return element && value ? std::optional(element->text + " = " + *value) : std::nullopt;
}

std::optional<Expression> FunctionValues::writableValue(SsaValue* value, Consumed& consumed) {
	if (contexts.IsContext(value))
		return std::nullopt;
	const bool isNullChecked = nullChecks.IsChecked(value);
	const bool isCheckedWhereRead = isNullChecked && nullChecks.IsCheckedWhereRead(value);
	if (isNullChecked && !isCheckedWhereRead && !isInPromotableVariable(value))
		return std::nullopt;
	auto object = valueBeforeNullCheck(value, std::nullopt, consumed);
	if (object && isCheckedWhereRead) {
		nullChecks.Consume(value, consumed);
		return Expression{ operandText(*object, kPrimaryPrecedence) + nullCheckOf(value), kPrimaryPrecedence };
	}
	return object;
}

std::optional<FieldAssignment> FunctionValues::FieldStore(StoreFieldInstr* store, Consumed& consumed) {
	// A field holds a number as an object or as 64 bits, so 32 bits of it go to an element of typed data.
	const auto* stored = code.ValueReadAt(store->Start(), store->valReg);
	if (const auto* definition = stored != nullptr ? code.DefinitionOf(stored) : nullptr; store->size == 4 && (store->valReg.IsDecimal() || (definition != nullptr && definition->Kind() == ILInstr::LoadInt32)))
		return std::nullopt;
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (object != nullptr && store->size == 4 && (int32_t)store->offset + dart::kHeapObjectTag >= dart::UntaggedTypedData::payload_offset() && (store->valReg == A64::Register::ZR || code.ConstantIntStoredBy(*store)) && mayBeTypedData(object))
		return std::nullopt;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	const auto field = object != nullptr ? fieldAccessText(object, offset, store->size, true, consumed) : std::nullopt;
	if (!field)
		return std::nullopt;
	const auto cid = code.ClassIdOfCreatedList(object);
	if (storesZeroDouble(cid, store->valReg))
		return FieldAssignment{ *field, "0.0" };
	if (store->valReg == A64::Register::ZR && store->size > dart::kCompressedWordSize && !dart::IsTypedDataClassId(cid))
		return FieldAssignment{ *field, zeroInUnboxedField(classWithFieldsOf(object), offset) };
	const auto value = storedValue(*store, consumed);
	return value ? std::optional(FieldAssignment{ *field, *value }) : std::nullopt;
}

bool FunctionValues::SetsOwnField(StoreFieldInstr* store) {
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (object == nullptr || !IsThis(object))
		return false;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	const auto* field = ThisClass()->InstanceField(offset);
	return field != nullptr ? !field->IsLate() : ThisClass()->HoldsDroppedField(offset);
}

bool FunctionValues::mayBeTypedData(SsaValue* object) {
	return code.ClassIdOfCreatedList(object) == dart::kIllegalCid && classWithFieldsOf(object) == nullptr && code.ReadsLengthOfTypedData(object);
}

std::optional<DartText> FunctionValues::UnsetLateFieldComment(StoreFieldInstr* store, Consumed& consumed) {
	const auto* value = code.ValueReadAt(store->Start(), store->valReg);
	const auto* constant = value != nullptr ? LoadedConstant(value) : nullptr;
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (constant == nullptr || constant->RawTypeId() != dart::kSentinelCid || object == nullptr)
		return std::nullopt;
	if (const auto variable = contexts.VariableAt(store))
		return capturedVariableDeclarations == CapturedVariableDeclarations::AboveClosures ? std::optional("/* " + variable->name + ": late, not set */") : std::nullopt;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	if (names.IsWrittenAsLate(classWithFieldsOf(object), offset))
		return DartText();
	const auto field = fieldAccessText(object, offset, store->size, false, consumed);
	return field ? std::optional("/* " + *field + ": late, not set */") : std::nullopt;
}

std::optional<DartText> FunctionValues::CapturedVariableStore(StoreFieldInstr* store, Consumed& consumed) {
	const auto variable = contexts.VariableAt(store);
	const auto value = variable ? storedValue(*store, consumed) : std::nullopt;
	if (!value)
		return std::nullopt;
	if (*value == DartText(variable->name))
		return DartText();
	const std::string declaration = capturedVariableDeclarations == CapturedVariableDeclarations::AboveClosures || !contexts.IsDeclaration(store) ? "" : variable->isFinal ? "final " : "dynamic ";
	return declaration + variable->name + " = " + *value;
}

std::optional<DartText> FunctionValues::VariablesStartingAsNull(ILInstr* il) const {
	if (!allocatesContext(il))
		return std::nullopt;
	SsaValue* allocation = code.ResultOfCallAt(il->Start());
	const auto variables = contexts.UndeclaredVariables(allocation);
	DartText text;
	if (capturedVariableDeclarations == CapturedVariableDeclarations::InBody)
		for (const auto& variable : variables)
			text += (text == "" ? "dynamic " : ", ") + variable;
	else if (!variables.empty() && contexts.IsAllocatedInLoop(allocation)) {
		for (const auto& variable : variables)
			text += variable + " = ";
		text += "null";
	}
	return text;
}

bool FunctionValues::NeedsVariable(SsaValue* closure, const DartFunction& fn) const {
	return !isAnonymous(fn) || !order.IsUsedOnceInItsLoop(closure);
}

std::optional<DartText> FunctionValues::StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed) {
	const auto* field = code.App().StaticFieldAt(store->fieldOffset);
	const auto name = field != nullptr && !field->IsFinal() ? names.StaticFieldName(*field, true, consumed) : std::nullopt;
	const auto value = storedValue(store->Start(), store->valReg, consumed);
	return name && value ? std::optional(*name + " = " + *value) : std::nullopt;
}

std::optional<CheckedReadStatement> FunctionValues::NullCheckStatement(ILInstr* compare, Consumed& consumed) {
	const auto check = code.NullCheckAtEndOf(code.BlockOf(compare->Start()));
	if (!check || check->compareAddr != compare->Start() || nullChecks.IsCheckedWhereRead(check->value))
		return std::nullopt;
	const auto object = valueBeforeNullCheck(check->value, compare->Start(), consumed);
	if (!object)
		return std::nullopt;
	consumed.instructions.insert(check->instructionAddrs.begin(), check->instructionAddrs.end());
	CheckedReadStatement statement{ operandText(*object, kPrimaryPrecedence) + nullCheckOf(check->value), check->value };
	if (isInPromotableVariable(check->value))
		return statement;
	statement.suggestedName = variableNameForFieldValue(check->value);
	if (!statement.suggestedName || !nullChecks.HasOneCheckBeforeAllReads(check->value))
		return std::nullopt;
	nullChecks.Remove(check->value);
	return statement;
}

void FunctionValues::AddNamedResult(SsaValue* value, uint64_t statementAddr, const std::string& name, std::optional<std::string> createdType) {
	namedResults.insert_or_assign(value, NamedResult{ name, statementAddr, std::move(createdType), std::nullopt });
}

void FunctionValues::AddNamedClosure(SsaValue* closure, uint64_t statementAddr, const std::string& name) {
	AddNamedResult(closure, statementAddr, name);
	takenNames.erase(name);
}

SsaValue* FunctionValues::CallResultOnlyAwaited(const ILInstr* await) const {
	SsaValue* value = code.ValueReadAt(await->Start(), A64::Register::R0);
	const auto result = namedResults.find(value);
	if (result == namedResults.end() || order.UseAddrs(value).size() != 1 || std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0
		|| code.BlockOf(result->second.statementAddr) != code.BlockOf(await->Start())
		|| code.AnyInstructionBetween(result->second.statementAddr, await->Start(), callsOrStoresField))
		return nullptr;
	return value;
}

std::optional<CheckedReadStatement> FunctionValues::LateFieldReadStatement(ILInstr* load, Consumed& consumed) {
	const auto def = reaching.defOf.find({ load->Start(), (int)load->ForwardingEffect().written });
	if (def == reaching.defOf.end())
		return std::nullopt;
	SsaValue* loaded = def->second;
	const auto readWithInitializer = std::ranges::find_if(loaded->users, [&](SsaValue* user) { return FindLateFieldRead(code, user).has_value(); });
	SsaValue* value = readWithInitializer != loaded->users.end() ? *readWithInitializer : loaded;
	const auto read = FindLateFieldRead(code, value);
	if (!read || (order.IsJoinedOrUsedAfter(read->end, value) && order.KeepsOrderWhereUsed(*read, value)))
		return std::nullopt;
	auto text = lateFieldText(*read, consumed);
	return text ? std::optional(CheckedReadStatement{ std::move(*text), value, fromFirstLetter(FieldReadBy(code, *read).Name()) }) : std::nullopt;
}

std::optional<CheckedReadStatement> FunctionValues::ChangedFieldReadStatement(ILInstr* load, Consumed& consumed) {
	const auto def = reaching.defOf.find({ load->Start(), (int)load->ForwardingEffect().written });
	auto* objectFieldLoad = load->Kind() == ILInstr::LoadField ? static_cast<LoadFieldInstr*>(load) : nullptr;
	if (def == reaching.defOf.end() || (objectFieldLoad != nullptr && unboxesDouble(*objectFieldLoad)))
		return std::nullopt;
	Consumed ignored;
	const bool isTypeChecked = operations.TypeCheckOf(def->second) != nullptr && !(objectFieldLoad != nullptr && contexts.VariableAt(objectFieldLoad));
	if (!isTypeChecked && (nullChecks.IsChecked(def->second) || fieldRead(def->second, std::nullopt, ignored)))
		return std::nullopt;
	auto field = fieldRead(def->second, load->Start(), consumed);
	return field ? std::optional(CheckedReadStatement{ std::move(field->text), def->second, variableNameForFieldValue(def->second) }) : std::nullopt;
}

std::optional<std::string> FunctionValues::ResultVariable(SsaValue* value) {
	const auto result = namedResults.find(code.WithoutIntConversion(value));
	if (result == namedResults.end())
		return std::nullopt;
	auto& variable = result->second.variable;
	if (!variable)
		variable = takeName(result->second.suggestedName, takenNames);
	return variable;
}

std::optional<std::string> FunctionValues::NameOf(SsaValue* value) {
	if (const auto variable = ResultVariable(value))
		return variable;
	if (const auto read = FindLateFieldRead(code, value))
		return FieldReadBy(code, *read).Name();
	if (const auto name = variableNameForFieldValue(value))
		return name;
	Consumed ignored;
	return paramText(value, ignored);
}

int FunctionValues::WriteWithCallInPlace(SsaValue* result, const Expression& call, const std::function<void()>& write) {
	callInPlace = CallInPlace{ result, call };
	write();
	return std::exchange(callInPlace, std::nullopt)->count;
}

std::optional<Expression> FunctionValues::ObjectAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
	if (reg == A64::NULL_REG)
		return literal("null");
	if (reg == A64::Register::ZR)
		return literal("0");
	if (SsaValue* value = code.ValueOf({ addr, reg }))
		return ObjectValue(value, consumed);
	// The code often loads a constant into a scratch register, which the SSA doesn't track.
	VarValue* constant = code.ConstantReadAt(addr, reg);
	if (auto expression = tearOffOrObject(constant, consumed))
		return expression;
	auto expression = expressionOf(RenderConstant(constant), consumed);
	return expression || constant == nullptr || !describesUnwritableValues || mayBeSmi(constant) ? expression : literal(constant->ToString());
}

const VarValue* FunctionValues::LoadedConstant(const SsaValue* value) const {
	return code.LoadedConstant(value);
}

std::optional<Expression> FunctionValues::tearOffOrObject(const VarValue* constant, Consumed& consumed) const {
	auto tearOff = names.TearOff(constant, consumed);
	return tearOff ? tearOff : ConstantObject(constant, consumed);
}

std::optional<Expression> FunctionValues::ConstantObject(const VarValue* constant, Consumed& consumed) const {
	Consumed constantConsumed;
	const auto writeTearOff = [&](const VarValue* tearOff, Consumed& tearOffConsumed) { return names.TearOff(tearOff, tearOffConsumed); };
	auto expression = constant != nullptr ? ConstantExpression(*constant, code.App(), decompilationContext.fieldsConstructorOfClassId, { names.WriterOfClassNames(), writeTearOff }, constantConsumed) : std::nullopt;
	if (!expression || !names.AreNameable(constantConsumed.namedClasses))
		return std::nullopt;
	consumed.merge(constantConsumed);
	return expression;
}

std::optional<Expression> FunctionValues::valueBeforeNullCheck(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) {
	if (callInPlace && callInPlace->result == code.WithoutIntConversion(value)) {
		++callInPlace->count;
		return callInPlace->call;
	}
	if (const auto variable = ResultVariable(value)) {
		consumed.results.insert(value);
		return Expression{ WritesIntConversion(value) ? WithIntConversion(*code.DefinitionOf(value), *variable) : *variable, kPrimaryPrecedence };
	}
	if (value->kind == SsaValue::SetByRuntime && !value->var.slot && !describesUnwritableValues) {
		auto& name = nameOfCaughtObject[{ value->block, value->var.reg }];
		if (name.empty())
			name = takeName(value->var.reg == dart::kExceptionObjectReg ? "error" : "stackTrace", takenNames);
		consumed.caughtObjects.insert(value);
		return Expression{ name, kPrimaryPrecedence };
	}
	if (const auto* operation = operations.CreatingObjectHolding(value)) {
		const auto object = ObjectValue(operation->Result(), consumed);
		return object ? std::optional(Expression{ object->text + "." + operation->FieldsOfResult().at(value), kPrimaryPrecedence }) : std::nullopt;
	}
	if (value->kind == SsaValue::RecordField) {
		const auto record = ObjectValue(value->operands[0], consumed);
		return record ? std::optional(Expression{ record->text + "." + value->operands[0]->fieldNames[value->var.reg], kPrimaryPrecedence }) : std::nullopt;
	}
	if (value->kind == SsaValue::Record)
		return recordLiteral(*value, consumed);
	if (auto expression = constantOrParameter(value, consumed))
		return expression;
	if (auto constant = tearOffOrObject(LoadedConstant(value), consumed))
		return constant;
	if (SsaValue* source = code.WithoutIntConversion(value); source != value) {
		auto number = ObjectValue(source, consumed);
		if (number)
			consumed.instructions.insert(value->defAddr);
		if (number && WritesIntConversion(value))
			return Expression{ WithIntConversion(*code.DefinitionOf(value), number->text), kPrimaryPrecedence };
		return number;
	}
	if (auto number = selectedSmi(value, consumed))
		return number;
	if (ILInstr* il = code.DefinitionOf(value); il != nullptr && order.WritableCalculatedInt(il) != nullptr) {
		auto calculation = ComputedValue(il, consumed);
		if (calculation)
			consumed.instructions.insert(il->Start());
		return calculation;
	}
	if (ILInstr* il = code.DefinitionOf(value); il != nullptr && (il->Kind() == ILInstr::Select || il->Kind() == ILInstr::BinaryOp)) {
		auto computed = il->Kind() == ILInstr::Select ? selectedValue(static_cast<SelectInstr*>(il), consumed) : negatedBool(static_cast<BinaryOpInstr*>(il), consumed);
		if (computed)
			consumed.instructions.insert(il->Start());
		return computed;
	}
	if (auto computed = doubleExpression(value, consumed))
		return computed;
	if (auto closure = createdClosure(value, consumed))
		return closure;
	if (auto field = lateField(value, consumed))
		return field;
	if (auto field = fieldRead(value, readAddr, consumed))
		return field;
	return joinedValue(value, consumed);
}

std::optional<Expression> FunctionValues::constantOrParameter(SsaValue* value, Consumed& consumed) const {
	return expressionOf(RenderReturnValue(code, value), consumed);
}

std::optional<Expression> FunctionValues::expressionOf(const ReturnValueRender& render, Consumed& consumed) const {
	if (!render.grounded)
		return std::nullopt;
	consumed.add(render);
	auto expression = literal(render.text);
	expression.equalsOnlyItself = render.equalsOnlyItself;
	return expression;
}

std::optional<DartText> FunctionValues::storedValue(const StoreFieldInstr& store, Consumed& consumed) {
	const auto constantInt = code.ConstantIntStoredBy(store);
	return constantInt ? std::to_string(*constantInt) : storedValue(store.Start(), store.valReg, consumed);
}

// Returns the Dart of the value that the instruction at the address stores from the register.
std::optional<DartText> FunctionValues::storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed) {
	const auto value = ObjectAt(storeAddr, valReg, consumed);
	return value ? std::optional(value->text) : std::nullopt;
}

bool FunctionValues::isInPromotableVariable(SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	const auto captured = load != nullptr ? contexts.VariableAt(load) : std::nullopt;
	Consumed ignored;
	return namedResults.contains(value) || joinVariables.contains(value) || (captured && captured->isFinal) || paramText(value, ignored);
}

// Returns the Dart of a record the function creates, such as `(age: arg1, name: arg0)`, when all its fields can be written.
std::optional<Expression> FunctionValues::recordLiteral(const SsaValue& record, Consumed& consumed) {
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
std::optional<Expression> FunctionValues::joinedValue(SsaValue* value, Consumed& consumed) {
	if (value->kind != SsaValue::Phi || describesUnwritableValues || cfg.IsCatchBlock(value->block))
		return std::nullopt;
	if (!joinVariables.contains(value)) {
		JoinVariable variable;
		// What a loop sets the variable to can depend on the variable itself, so AssignLoopVariable adds that once it has a name.
		if (!cfg.IsLoopHeader(value->block) && !assignOnEachPath(value, variable))
			return std::nullopt;
		variable.name = takeName(suggestedNameOfJoinedValue(value), takenNames);
		joinVariables.emplace(value, std::move(variable));
	}
	consumed.joinedValues.insert(value);
	const auto& variable = joinVariables.at(value);
	const bool isBool = !variable.assignmentAfterBlock.empty() && std::ranges::all_of(std::views::values(variable.assignmentAfterBlock), [](const auto& assignment) { return assignment.value.text == DartText() || assignment.value.isBool; });
	return Expression{ .text = variable.name, .precedence = kPrimaryPrecedence, .isBool = isBool };
}

std::string FunctionValues::suggestedNameOfJoinedValue(SsaValue* value) const {
	const auto* typeCheck = operations.TypeCheckOf(value);
	const auto addsConstantToVariable = [&](SsaValue* assigned) {
		ILInstr* definition = code.DefinitionOf(finalReplacement(assigned));
		if (definition == nullptr || definition->Kind() != ILInstr::BinaryOp || order.WritableCalculatedInt(definition) == nullptr)
			return false;
		auto* binary = static_cast<BinaryOpInstr*>(definition);
		return (binary->op == BinaryOpInstr::Op::Add || binary->op == BinaryOpInstr::Op::Sub) && binary->lhs.kind == CompareInstr::Operand::Reg && code.ValueReadAt(binary->Start(), binary->lhs.reg) == value && code.ImmediateReadAt(binary->Start(), binary->rhs);
	};
	return cfg.IsLoopHeader(value->block) && std::ranges::any_of(value->operands, addsConstantToVariable) ? "counter" : typeCheck != nullptr ? typeCheck->NameOr("value") : "value";
}

std::optional<JoinVariable::Assignment> FunctionValues::AssignmentAtEndOf(int block, SsaValue* joinedValue, SsaValue* assigned) {
	JoinVariable::Assignment assignment;
	const auto number = AssignedInt(joinedValue, assigned);
	auto text = number ? literal(std::to_string(*number)) : ObjectValue(assigned, assignment.consumed);
	if (const auto typeArguments = shown.textOf != nullptr && !text ? OwnTypeArgumentsText(code, assigned, assignment.consumed) : std::nullopt)
		text = literal(*typeArguments);
	auto readAtEnd = assignment.consumed.instructions;
	if (const auto read = FindLateFieldRead(code, assigned); read && order.KeepsOrderAtEndOf(block, *read))
		std::erase_if(readAtEnd, [&](uint64_t addr) { return (addr >= read->load->Start() && addr < read->end) || addr == read->stubCall->Start(); });
	if (!text || !canBeReadAtEndOf(block, readAtEnd))
		return std::nullopt;
	assignment.value = *text;
	if (number)
		assignment.consumed.instructions.insert(assigned->defAddr);
	return assignment;
}

bool FunctionValues::assignOnEachPath(SsaValue* value, JoinVariable& variable) {
	std::vector<std::optional<std::string>> assignedTypes;
	const auto preds = cfg.ReachablePreds(value->block);
	const bool isBool = isKnownBool(value);
	for (size_t i = 0; i < preds.size(); ++i) {
		SsaValue* operand = finalReplacement(value->operands[i]);
		if (operand == value) {
			variable.assignmentAfterBlock[preds[i]];
			continue;
		}
		auto assignment = AssignmentAtEndOf(preds[i], value, operand);
		if (!assignment)
			return false;
		assignment->value.isBool |= assignment->value.text != DartText("null") && (isBool || isKnownBool(operand));
		variable.assignmentAfterBlock[preds[i]] = std::move(*assignment);
		assignedTypes.push_back(!isKnownInt(operand) ? createdOrLiteralType(operand) : staticTypeOfInt(operand, { value }) == "num" ? std::nullopt : std::optional<std::string>("int"));
	}
	variable.type = A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal() ? "double" : commonType(assignedTypes);
	return true;
}

std::optional<int64_t> FunctionValues::ReturnedInt(const SsaValue* value) const {
	const auto number = Immediate(LoadedConstant(value));
	if (!number || number == 0)
		return number;
	const auto returnsUnboxedInt = code.Function().EvidenceOfReturnedInt().IsUnboxed();
	return returnsUnboxedInt ? std::optional(*returnsUnboxedInt ? *number : *number >> dart::kSmiTagSize) : std::nullopt;
}

std::optional<int64_t> FunctionValues::AssignedInt(SsaValue* joinedValue, const SsaValue* assigned) const {
	const auto number = Immediate(LoadedConstant(assigned));
	if (!number || HoldsUnboxedInt(code, joinedValue))
		return number;
	if (returnedValues.contains(joinedValue))
		return ReturnedInt(assigned);
	return HoldsObject(code, joinedValue) ? std::optional(*number >> dart::kSmiTagSize) : std::nullopt;
}

std::optional<std::string> FunctionValues::NameOfCaughtObject(int catchBlock, int reg) const {
	const auto name = nameOfCaughtObject.find({ catchBlock, reg });
	return name != nameOfCaughtObject.end() ? std::optional(name->second) : std::nullopt;
}

bool FunctionValues::AssignLoopVariable(SsaValue* value) {
	auto& variable = joinVariables.at(value);
	return variable.assignmentAfterBlock.empty() ? assignOnEachPath(value, variable) : true;
}

bool FunctionValues::ReadsVariableOf(const Loop& loop, SsaValue* value) const {
	if (value->kind == SsaValue::Phi)
		return loop.blocks.contains(value->block) && value->block != loop.header;
	if (value->kind == SsaValue::Record || value->kind == SsaValue::RecordField)
		return std::ranges::any_of(value->operands, [&](SsaValue* operand) { return ReadsVariableOf(loop, finalReplacement(operand)); });
	ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr || !loop.blocks.contains(code.BlockOf(value->defAddr)))
		return false;
	if (namedResults.contains(value) || definition->Kind() == ILInstr::Call || definition->Kind() == ILInstr::AllocateObject)
		return true;
	const auto reads = std::ranges::subrange(reaching.useOf.lower_bound({ value->defAddr, 0 }), reaching.useOf.lower_bound({ value->defAddr + 1, 0 }));
	return std::ranges::any_of(std::views::values(reads), [&](SsaValue* read) { return ReadsVariableOf(loop, read); });
}

// Returns the type of a value that a constructor or factory creates or that the function loads as a literal, such as `String` or `Null`.
std::optional<std::string> FunctionValues::createdOrLiteralType(SsaValue* value) const {
	if (const auto result = namedResults.find(value); result != namedResults.end())
		return result->second.createdType;
	ILInstr* load = code.DefinitionOf(value);
	const VarValue* constant = load != nullptr && (int)load->GetRegisterLoad().reg == value->var.reg ? load->GetRegisterLoad().value : nullptr;
	static const std::unordered_map<int32_t, std::string> literalTypes{
		{ dart::kNullCid, "Null" }, { dart::kBoolCid, "bool" }, { dart::kIntegerCid, "int" }, { dart::kDoubleCid, "double" }, { dart::kStringCid, "String" } };
	const auto type = constant != nullptr ? literalTypes.find(constant->RawTypeId()) : literalTypes.end();
	return type != literalTypes.end() ? std::optional(type->second) : std::nullopt;
}

bool FunctionValues::isPartOfDoubleExpression(ILInstr* il) const {
	switch (il->Kind()) {
	case ILInstr::BinaryDoubleOp:
	case ILInstr::CallMathFunction:
	case ILInstr::DoubleToInt:
	case ILInstr::NegateDouble:
	case ILInstr::Int64ToDouble:
	case ILInstr::ConvertFloat32:
	case ILInstr::CompareDouble:
		return true;
	case ILInstr::AllocateObject:
		return static_cast<AllocateObjectInstr*>(il)->dartCls.Id() == dart::kDoubleCid;
	case ILInstr::StoreField:
		return code.StoreInBoxedDouble(code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg)) == il;
	default:
		return false;
	}
}

bool FunctionValues::canBeReadAtEndOf(int block, const std::set<uint64_t>& instructions) const {
	const uint64_t lastAddr = cfg.BlockEnd(block) - 1;
	return std::ranges::all_of(instructions, [&](uint64_t addr) {
		ILInstr* instruction = code.InstructionAt(addr);
		const auto kind = instruction->Kind();
		return kind == ILInstr::BoxInt64 || kind == ILInstr::LoadInt32 || kind == ILInstr::LoadClassId || kind == ILInstr::Select || kind == ILInstr::Compare || kind == ILInstr::BinaryOp || kind == ILInstr::UnaryOp || isPartOfDoubleExpression(instruction)
			|| allocatesClosure(instruction) || nullChecks.IsPartOfCheck(addr)
			|| ((kind == ILInstr::LoadField || kind == ILInstr::LoadStaticField) && !order.MayChangeBefore(lastAddr, instruction));
	});
}

std::optional<Expression> FunctionValues::tearOff(ILInstr* allocation, const DartFunction& method, Consumed& consumed) {
	const A64::Register receiverReg{ dart::AllocateClosureABI::kContextReg };
	auto receiver = Util::IsDartIdentifier(method.Name()) ? ObjectAt(allocation->Start(), receiverReg, consumed) : std::nullopt;
	if (!receiver)
		return std::nullopt;
	if (HoldsThis(allocation->Start(), receiverReg) && ThisClass()->HasOwnVersionOf(method))
		receiver = literal("super");
	consumed.instructions.insert(allocation->Start());
	const auto classComment = !code.Function().HasFunctionObject() ? " /* " + nameWithClass(method) + " */" : OverriddenMethodComment(code.ValueReadAt(allocation->Start(), receiverReg), method);
	return Expression{ operandText(*receiver, kPrimaryPrecedence) + "." + method.Name() + classComment, kPrimaryPrecedence };
}

// Returns the tear-off of a method, or a reference to a closure that the function creates and that is written inside it.
std::optional<Expression> FunctionValues::createdClosure(const SsaValue* value, Consumed& consumed) {
	ILInstr* allocation = code.DefinitionOf(value);
	if (allocation == nullptr || !allocatesClosure(allocation) || value != code.ResultOfCallAt(allocation->Start()))
		return std::nullopt;
	if (const auto* method = code.MethodTornOffBy(allocation))
		return tearOff(allocation, *method, consumed);
	const auto closure = code.ClosureCreatedBy(allocation);
	if (!closure || !nameOfClosure.contains(*closure))
		return std::nullopt;
	if (code.CapturesContext(allocation)) {
		if (const_cast<DartFnBase*>(closure->closure)->AsFunction()->GetAnalyzedData() == nullptr || !contexts.IsContext(code.ValueReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg })))
			return std::nullopt;
		consumed.capturingClosures.insert(*closure);
	}
	consumed.instructions.insert(allocation->Start());
	return Expression{ *closure, kPrimaryPrecedence };
}

std::optional<std::string> FunctionValues::capturedVariableRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) const {
	auto* load = code.FieldLoadOf(value);
	const auto variable = load != nullptr ? contexts.VariableAt(load) : std::nullopt;
	if (!variable || order.MayChangeBeforeRead(value, load, readAddr))
		return std::nullopt;
	consumed.instructions.insert(load->Start());
	consumed.readsNamedParameterOrCapturedVariable = true;
	return variable->name;
}

// Returns the Dart of the field that the value was read from, such as `this._offset` or `arg0.field_10`.
std::optional<Expression> FunctionValues::fieldRead(SsaValue* value, std::optional<uint64_t> readAddr, Consumed& consumed) {
	if (auto* load = code.StaticFieldLoadOf(value))
		return staticFieldRead(value, load, readAddr, consumed);
	auto* load = code.FieldLoadOf(value);
	if (load == nullptr)
		return std::nullopt;
	if (IsThis(value)) {
		consumed.instructions.insert(load->Start());
		consumed.readsThis = true;
		return literal("this");
	}
	if (const auto variable = capturedVariableRead(value, readAddr, consumed))
		return literal(*variable);
	if (order.MayChangeBeforeRead(value, load, readAddr))
		return std::nullopt;
	SsaValue* object = code.ValueReadAt(load->Start(), load->objReg);
	const bool isLength = code.ReadsLength(*load);
	if (object == nullptr || (!IsThis(object) && !describesUnwritableValues && isRecordParameter(object)))
		return std::nullopt;
	Consumed fieldConsumed;
	std::optional<DartText> field;
	if (!isLength)
		field = fieldAccessText(object, (int32_t)load->offset + dart::kHeapObjectTag, load->size, false, fieldConsumed);
	else if (const auto objectText = ObjectValue(object, fieldConsumed))
		field = operandText(*objectText, kPrimaryPrecedence) + ".length";
	const auto readsChangedVariable = [&](uint64_t addr) {
		auto* read = code.InstructionOfKindAt<LoadFieldInstr>(addr, ILInstr::LoadField);
		return read != nullptr && order.MayChangeBeforeRead(value, read, readAddr);
	};
	if (!field || std::ranges::any_of(fieldConsumed.instructions, readsChangedVariable))
		return std::nullopt;
	consumed.merge(fieldConsumed);
	consumed.instructions.insert(load->Start());
	consumed.readsThis |= IsThis(object);
	return Expression{ std::move(*field), kPrimaryPrecedence };
}

std::optional<Expression> FunctionValues::staticFieldRead(SsaValue* value, LoadStaticFieldInstr* load, std::optional<uint64_t> readAddr, Consumed& consumed) const {
	const auto* field = code.App().StaticFieldAt(load->fieldOffset);
	if (field == nullptr || isComparedWithSentinel(value) || order.MayChangeBeforeRead(value, load, readAddr))
		return std::nullopt;
	const auto name = names.StaticFieldName(*field, false, consumed);
	if (!name)
		return std::nullopt;
	consumed.instructions.insert(load->Start());
	return literal(*name);
}

bool FunctionValues::isComparedWithSentinel(const SsaValue* value) const {
	return std::ranges::any_of(order.ReadAddrs(value), [&](uint64_t addr) {
		const auto* compare = code.InstructionOfKindAt<CompareInstr>(addr, ILInstr::Compare);
		const auto* constant = compare != nullptr && compare->rhs.kind == CompareInstr::Operand::Reg ? code.ConstantReadAt(addr, compare->rhs.reg) : nullptr;
		return constant != nullptr && constant->RawTypeId() == dart::kSentinelCid;
	});
}

std::optional<int64_t> FunctionValues::indexInCreatedList(const SsaValue* object, int32_t offset, uint32_t size) const {
	const auto cid = code.ClassIdOfCreatedList(object);
	const bool isTypedData = dart::IsTypedDataClassId(cid);
	if (cid != dart::kArrayCid && !isTypedData)
		return std::nullopt;
	const int64_t elementSize = listElementSize(cid);
	const int64_t elementsOffset = isTypedData ? dart::UntaggedTypedData::payload_offset() : dart::Array::data_offset();
	return offset >= elementsOffset && size == elementSize ? std::optional((offset - elementsOffset) / elementSize) : std::nullopt;
}

std::optional<DartText> FunctionValues::fieldAccessText(SsaValue* object, int32_t offset, uint32_t size, bool isSetter, Consumed& consumed) {
	const bool isOfThis = IsThis(object);
	if (!describesUnwritableValues && (isOfThis ? offset == ThisClass()->TypeArgumentsOffset() : isKnownClosure(object)))
		return std::nullopt;
	const auto objectText = isOfThis ? literal("this") : ObjectValue(object, consumed);
	if (!objectText)
		return std::nullopt;
	if (const auto index = indexInCreatedList(object, offset, size))
		return operandText(*objectText, kPrimaryPrecedence) + "[" + std::to_string(*index) + "]";
	// A typed-data object can be stored in a field before its elements are
	// accessed. When its class is not available, the length load is still a
	// stable typed-data fact. Preserve the element access for that case instead
	// of inventing a field name such as field_18.
	const auto payloadOffset = (int32_t)dart::UntaggedTypedData::payload_offset();
	if (size != 0 && mayBeTypedData(object) && offset >= payloadOffset && (offset - payloadOffset) % size == 0)
		return operandText(*objectText, kPrimaryPrecedence) + "[" + std::to_string((offset - payloadOffset) / size) + "]";
	const auto fieldClass = classWithFieldsOf(object);
	if (!isSetter && fieldClass != nullptr && fieldClass->Ptr() != dart::Class::null()
		&& dart::Class::Handle(fieldClass->Ptr()).is_enum_class())
		for (auto* declaring = fieldClass; declaring != nullptr; declaring = declaring->Parent())
			if (const auto* field = declaring->InstanceField(offset); field != nullptr && field->Name() == "_name")
				return operandText(*objectText, kPrimaryPrecedence) + ".name";
	const auto name = names.InstanceFieldName(fieldClass, offset, isSetter, consumed);
	if (!isSetter && name && fieldClass != nullptr) {
		if (*name == "_dx" && fieldClass->Name() == "Size")
			return operandText(*objectText, kPrimaryPrecedence) + ".width";
		if (*name == "_dy" && fieldClass->Name() == "Size")
			return operandText(*objectText, kPrimaryPrecedence) + ".height";
		if (*name == "_dx" && fieldClass->Name() == "Offset")
			return operandText(*objectText, kPrimaryPrecedence) + ".dx";
		if (*name == "_dy" && fieldClass->Name() == "Offset")
			return operandText(*objectText, kPrimaryPrecedence) + ".dy";
	}
	return operandText(*objectText, kPrimaryPrecedence) + "." + name.value_or(fieldNameFromOffset(offset));
}

std::optional<std::string> FunctionValues::variableNameForFieldValue(const SsaValue* value) {
	if (const auto* load = code.StaticFieldLoadOf(value)) {
		const auto* field = code.App().StaticFieldAt(load->fieldOffset);
		return field != nullptr ? std::optional(fromFirstLetter(field->Name()) + (field->Ptr() == nullptr ? "Value" : "")) : std::nullopt;
	}
	auto* load = code.FieldLoadOf(value);
	if (load == nullptr)
		return std::nullopt;
	if (const auto variable = contexts.VariableAt(load))
		return variable->name;
	if (code.ReadsLength(*load))
		return "length";
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	Consumed ignored;
	SsaValue* object = code.ValueReadAt(load->Start(), load->objReg);
	const auto name = object != nullptr ? names.InstanceFieldName(classWithFieldsOf(object), offset, false, ignored) : std::nullopt;
	return name ? fromFirstLetter(*name) : fieldNameFromOffset(offset);
}

// A getter such as State's `widget` already checks its field for null.
std::string FunctionValues::nullCheckOf(const SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const bool isDoneByGetter = object != nullptr && !contexts.VariableAt(load) && names.IsReadWithNullCheck(classWithFieldsOf(object), (int32_t)load->offset + dart::kHeapObjectTag);
	return isDoneByGetter ? "" : "!";
}

const DartClass* FunctionValues::ClassOfThisOrCreatedObject(SsaValue* value) {
	return IsThis(value) ? ThisClass() : code.ClassOfObjectCreatedBy(code.DefinitionOf(value));
}

const DartClass* FunctionValues::ClassOf(SsaValue* value) {
	const auto* cls = ClassOfThisOrCreatedObject(value);
	return cls != nullptr ? cls : DeclaredClassOf(value);
}

const DartClass* FunctionValues::DeclaredClassOf(SsaValue* value) {
	return declaredClassOf(value);
}

// Returns null unless the source of Flutter or the Dart SDK gives the type of the value.
const DartClass* FunctionValues::declaredClassOf(SsaValue* value) {
	std::set<SsaValue*> visiting;
	return declaredClassOf(value, visiting);
}

const DartClass* FunctionValues::declaredClassOf(SsaValue* value, std::set<SsaValue*>& visiting) {
	if (value == nullptr)
		return nullptr;
	value = finalReplacement(value);
	if (!visiting.insert(value).second)
		return nullptr;
	struct VisitGuard {
		std::set<SsaValue*>& visiting;
		SsaValue* value;
		~VisitGuard() { visiting.erase(value); }
	} guard{ visiting, value };
	if (value->kind == SsaValue::Phi) {
		const DartClass* resolved = nullptr;
		for (auto* operand : value->operands) {
			const auto* candidate = declaredClassOf(operand, visiting);
			if (candidate == nullptr || (resolved != nullptr && resolved != candidate))
				return nullptr;
			resolved = candidate;
		}
		return resolved;
	}
	if (const auto read = FindLateFieldRead(code, value))
		return FieldReadBy(code, *read).DeclaredClass();
	if (value->kind == SsaValue::Param) {
		const auto& params = code.Params();
		const auto number = params.ArgNumber(value->paramIndex);
		const auto found = number ? params.classOfArg.find(*number) : params.classOfArg.end();
		return found != params.classOfArg.end() ? found->second : nullptr;
	}
	if (const auto* load = code.StaticFieldLoadOf(value)) {
		const auto* field = code.App().StaticFieldAt(load->fieldOffset);
		return field != nullptr ? field->DeclaredClass() : nullptr;
	}
	if (auto* load = code.FieldLoadOf(value)) {
		const auto* cls = classWithFieldReadBy(*load);
		return cls != nullptr ? cls->DeclaredClassOfField((int32_t)load->offset + dart::kHeapObjectTag) : nullptr;
	}
	ILInstr* definition = code.DefinitionOf(value);
	if (definition != nullptr && definition->Kind() == ILInstr::GdtCall)
		return declaredClassOfResult(static_cast<const GdtCallInstr*>(definition));
	const auto* callee = calledFunction(definition);
	return callee != nullptr ? callee->DeclaredClassOfResult() : nullptr;
}

const DartClass* FunctionValues::declaredClassOfReceiver(const GdtCallInstr* call) {
	const auto* load = code.ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	SsaValue* receiver = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	if (receiver == nullptr)
		return nullptr;
	const auto* receiverClass = IsThis(receiver) ? contexts.ThisClass() : DeclaredClassOf(receiver);
	return receiverClass != nullptr && receiverClass->Parent() != nullptr ? receiverClass : nullptr;
}

std::set<DispatchedMember> FunctionValues::MembersCalledBy(const GdtCallInstr* call) {
	return membersCalledOn(declaredClassOfReceiver(call), call);
}

std::set<DispatchedMember> FunctionValues::membersCalledOn(const DartClass* receiverClass, const GdtCallInstr* call) const {
	auto members = decompilationContext.MembersCalledBy(call, code);
	if (receiverClass == nullptr)
		return members;
	const auto& table = code.App().DispatchTable();
	std::erase_if(members, [&](const DispatchedMember& member) { return !table.ObjectsOfTypeMayHave(member, *receiverClass, call->Offset()); });
	const auto isOnReceiver = [&](const DispatchedMember& member) { return !table.MethodsOnType(member, *receiverClass, call->Offset()).empty(); };
	if (std::ranges::any_of(members, isOnReceiver))
		std::erase_if(members, std::not_fn(isOnReceiver));
	return members;
}

const DartClass* FunctionValues::declaredClassOfResult(const GdtCallInstr* call) {
	const auto* receiverClass = declaredClassOfReceiver(call);
	const auto members = membersCalledOn(receiverClass, call);
	if (members.size() != 1)
		return nullptr;
	const auto& member = *members.begin();
	const auto& table = code.App().DispatchTable();
	std::set<const DartClass*> classes;
	for (const auto method : receiverClass != nullptr ? table.MethodsOnType(member, *receiverClass, call->Offset()) : table.MethodsOnUnknownType(member, call->Offset()))
		classes.insert(code.App().ClassOfReturnType(dart::Function::Handle(method)));
	if (classes.empty() || classes.contains(nullptr))
		return nullptr;
	const auto* sharedClass = *classes.begin();
	while (sharedClass != nullptr && !std::ranges::all_of(classes, [&](const DartClass* cls) { return cls == sharedClass || cls->IsSubclassOf(*sharedClass); }))
		sharedClass = sharedClass->Parent();
	return sharedClass;
}

const DartClass* FunctionValues::classWithFieldReadBy(const LoadFieldInstr& load) {
	SsaValue* object = code.ValueReadAt(load.Start(), load.objReg);
	return object != nullptr ? classWithFieldsOf(object) : nullptr;
}

const DartClass* FunctionValues::classWithFieldsOf(SsaValue* object) {
	if (IsThis(object))
		return ThisClass();
	const auto* cls = DeclaredClassOf(object);
	return cls != nullptr && !cls->IsImplementedByOthers() ? cls : nullptr;
}

bool FunctionValues::isKnownClosure(SsaValue* value) const {
	if (value->kind == SsaValue::Param)
		return code.Params().implicitParamName == "closure" && !code.Params().ArgNumber(value->paramIndex);
	ILInstr* definition = code.DefinitionOf(value);
	return definition != nullptr && allocatesClosure(definition);
}

const dart::AbstractType& FunctionValues::declaredParameterType(int argNumber) const {
	const int index = argNumber + (signature.IsNull() ? 0 : signature.num_implicit_parameters());
	return dart::AbstractType::Handle(signature.IsNull() || index >= signature.num_fixed_parameters() ? dart::Object::dynamic_type().ptr() : signature.ParameterTypeAt(index));
}

bool FunctionValues::isRecordParameter(SsaValue* value) const {
	const auto argNumber = RenderReturnValue(code, value).argNumber;
	return argNumber && declaredParameterType(*argNumber).IsRecordType();
}

// Returns the Dart of a read of a late field: a field of an object, such as `this._unwatchManager`,
// a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
// Dart makes a static field or top-level variable late when its initializer isn't a constant.
std::optional<DartText> FunctionValues::lateFieldText(const LateFieldRead& read, Consumed& consumed) {
	const auto& field = FieldReadBy(code, read);
	if (!names.HasUsableName(field))
		return std::nullopt;
	DartText text;
	if (read.load->Kind() == ILInstr::LoadField) {
		const auto object = ObjectAt(read.load->Start(), static_cast<LoadFieldInstr*>(read.load)->objReg, consumed);
		if (!object)
			return std::nullopt;
		text = operandText(*object, kPrimaryPrecedence) + "." + names.FieldName(field, false, consumed);
	}
	else {
		text = *names.StaticFieldName(field, false, consumed);
	}
	for (const auto& il : code.InstructionsBetween(read.load->Start(), read.end))
		consumed.instructions.insert(il->Start());
	consumed.instructions.insert(read.stubCall->Start());
	return text;
}

std::optional<Expression> FunctionValues::lateField(SsaValue* value, Consumed& consumed) {
	const auto read = FindLateFieldRead(code, value);
	if (!read || !order.KeepsOrderWhereUsed(*read, value))
		return std::nullopt;
	auto text = lateFieldText(*read, consumed);
	return text ? std::optional(Expression{ std::move(*text), kPrimaryPrecedence }) : std::nullopt;
}

bool FunctionValues::HoldsThis(uint64_t addr, A64::Register reg) {
	return IsThis(code.ValueReadAt(addr, reg));
}

const DartClass* FunctionValues::ThisClass() const {
	return contexts.ThisClass();
}

bool FunctionValues::IsThis(SsaValue* value) {
	return contexts.IsThis(value);
}

bool FunctionValues::IsContext(SsaValue* value) {
	return contexts.IsContext(value);
}

std::string FunctionValues::OverriddenMethodComment(SsaValue* receiver, const DartFunction& method) {
	const bool isThis = receiver != nullptr && IsThis(receiver);
	const bool mayBeOverridden = std::ranges::any_of(method.OverridingClasses(), [&](const DartClass* cls) { return !isThis || cls->IsSubclassOf(*ThisClass()); });
	return mayBeOverridden ? " /* " + nameWithClass(method) + " */" : "";
}

bool FunctionValues::isKnownInt(SsaValue* value) const {
	if (auto* load = code.FieldLoadOf(value))
		return load->size != dart::kCompressedWordSize || load->isKnownSmi;
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition != nullptr && (definition->Kind() == ILInstr::DoubleToInt || SelectedSmiFrom(code, definition) || order.WritableCalculatedInt(definition) != nullptr))
		return true;
	const auto argNumber = RenderReturnValue(code, value).argNumber;
	return code.WithoutIntConversion(value) != value || (argNumber && declaredParameterType(*argNumber).IsIntType());
}

bool FunctionValues::isIntOnSomePath(SsaValue* value) const {
	return std::ranges::any_of(PossibleValuesOf({ value }), [&](SsaValue* possible) { return !MayBeBool(code, possible) || isKnownInt(possible); });
}

bool FunctionValues::isKnownBool(SsaValue* value, std::set<SsaValue*> joinedInto) const {
	if (isKnownInt(value) || !joinedInto.insert(value).second)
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
	if (std::ranges::any_of(value->users, [&](SsaValue* user) { return user->kind == SsaValue::Phi && user->replacedBy == nullptr && isKnownBool(user, joinedInto); }))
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
std::string FunctionValues::staticTypeOfInt(SsaValue* value, std::set<SsaValue*> joinedInts) const {
	value = code.WithoutIntConversion(value);
	if (Immediate(LoadedConstant(value)))
		return "int";
	if (value->kind == SsaValue::Phi) {
		if (!joinedInts.insert(value).second)
			return "int";
		return std::ranges::all_of(value->operands, [&](SsaValue* operand) {
			SsaValue* assigned = finalReplacement(operand);
			return assigned == value || Immediate(LoadedConstant(assigned)) || (isKnownInt(assigned) && staticTypeOfInt(assigned, joinedInts) != "num");
		}) ? "int" : "dynamic";
	}
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr || order.WritableCalculatedInt(definition) == nullptr) {
		const auto argNumber = RenderReturnValue(code, value).argNumber;
		return argNumber && declaredParameterType(*argNumber).IsIntType() ? "int" : "dynamic";
	}
	const auto typeAt = [&](const CompareInstr::Operand& operand) {
		return code.ImmediateReadAt(definition->Start(), operand) ? "int" : staticTypeOfInt(code.ValueReadAt(definition->Start(), operand.reg), joinedInts);
	};
	if (definition->Kind() == ILInstr::UnaryOp)
		return typeAt(CompareInstr::Operand::FromReg(static_cast<const UnaryOpInstr*>(definition)->srcReg));
	auto* binary = static_cast<const BinaryOpInstr*>(definition);
	using Op = BinaryOpInstr::Op;
	const bool keepsNum = binary->op == Op::Add || binary->op == Op::Sub || binary->op == Op::Mul;
	const auto lhsType = typeAt(binary->lhs);
	return lhsType == "int" && keepsNum && typeAt(binary->rhs) != "int" ? "num" : lhsType;
}

bool FunctionValues::WritesIntConversion(SsaValue* value) const {
	SsaValue* source = code.WithoutIntConversion(value);
	const auto isShown = [&](const SsaValue* number) {
		const ILInstr* definition = code.DefinitionOf(number);
		return definition != nullptr && shown.addrs.contains(definition->Start());
	};
	return source != value && (isShown(source) || isShown(value));
}

std::optional<std::string> FunctionValues::paramText(SsaValue* value, Consumed& consumed) {
	const auto render = RenderReturnValue(code, value);
	if (render.kind != ReturnValueKind::Param)
		return std::nullopt;
	consumed.add(render);
	return render.text;
}

std::optional<Expression> FunctionValues::doubleExpression(SsaValue* value, Consumed& consumed) {
	if (auto* store = code.StoreInBoxedDouble(value)) {
		consumed.instructions.insert({ value->defAddr, store->Start() });
		return ObjectAt(store->Start(), store->valReg, consumed);
	}
	ILInstr* il = code.DefinitionOf(value);
	const auto operand = [&](A64::Register reg) { return ObjectAt(il->Start(), reg, consumed); };
	// Dart converts an int operand of these operators to a double, unless both are ints. Its int / always gives a double.
	const auto operandWithoutConversion = [&](A64::Register reg) { return numberBeforeConversion(il->Start(), reg, consumed); };
	std::optional<Expression> written;
	switch (il != nullptr ? il->Kind() : ILInstr::Unknown) {
	case ILInstr::BinaryDoubleOp: {
		auto* binary = static_cast<BinaryDoubleOpInstr*>(il);
		const auto lhs = binary->op == '/' ? operandWithoutConversion(binary->lhsReg) : operand(binary->lhsReg);
		const auto rhs = operandWithoutConversion(binary->rhsReg);
		const int precedence = binary->op == '+' || binary->op == '-' ? kAdditivePrecedence : kMultiplicativePrecedence;
		if (lhs && rhs)
			written = Expression{ operandText(*lhs, precedence) + std::format(" {} ", binary->op) + operandText(*rhs, precedence + 1), precedence };
		break;
	}
	case ILInstr::CallMathFunction:
		written = mathCall(*static_cast<CallMathFunctionInstr*>(il), consumed);
		break;
	case ILInstr::DoubleToInt:
		written = convertedToInt(*static_cast<DoubleToIntInstr*>(il), consumed);
		break;
	case ILInstr::NegateDouble:
		if (const auto negated = operand(static_cast<NegateDoubleInstr*>(il)->srcReg))
			written = Expression{ "-" + operandText(*negated, kPrimaryPrecedence), kPrefixPrecedence };
		break;
	case ILInstr::Int64ToDouble:
		if (const auto converted = operand(static_cast<Int64ToDoubleInstr*>(il)->srcReg))
			written = Expression{ operandText(*converted, kPrimaryPrecedence) + ".toDouble()", kPrimaryPrecedence };
		break;
	case ILInstr::ConvertFloat32: {
		const auto* convert = static_cast<ConvertFloat32Instr*>(il);
		const auto isStoredInList = [&](uint64_t addr) { return code.InstructionAt(addr)->Kind() == ILInstr::StoreArrayElement || code.InstructionAt(addr)->Kind() == ILInstr::StoreField; };
		// Storing in a Float32List rounds to 32 bits by itself.
		// For any other use, this Dart wouldn't show the rounding.
		if (!convert->isToFloat32 || (std::ranges::none_of(value->users, [](const SsaValue* user) { return user->replacedBy == nullptr; }) && std::ranges::all_of(order.ReadAddrs(value), isStoredInList)))
			written = operand(convert->srcReg);
		break;
	}
	case ILInstr::LoadField: {
		auto* load = static_cast<LoadFieldInstr*>(il);
		if (unboxesDouble(*load))
			written = ObjectAt(load->Start(), load->objReg, consumed);
		break;
	}
	default:
		break;
	}
	if (written)
		consumed.instructions.insert(il->Start());
	return written;
}

bool FunctionValues::unboxesDouble(const LoadFieldInstr& load) {
	SsaValue* object = FunctionInstructions::MayUnboxDouble(load) ? code.ValueReadAt(load.Start(), load.objReg) : nullptr;
	if (object == nullptr)
		return false;
	const auto* typeCheck = operations.TypeCheckOf(object);
	if (code.IsCheckedToBeNumber(object, load.Start()) || (typeCheck != nullptr && typeCheck->IsForDouble() && code.AlwaysRunsBefore(typeCheck->StatementAddr(), load.Start())))
		return true;
	// This reads a number without checking the class, so the object is a double here when it is one in any call.
	return !code.ReadsClassOf(object) && std::ranges::any_of(PossibleValuesOf({ object }), [&](SsaValue* possible) { return isDoubleInSomeCall(possible); });
}

bool FunctionValues::isDoubleInSomeCall(SsaValue* object) {
	if (code.IsBoxedDouble(object))
		return true;
	if (auto* load = code.FieldLoadOf(object))
		if (const auto captured = contexts.VariableAt(load))
			return captured->isDouble;
	const auto* declaredClass = DeclaredClassOf(object);
	if (declaredClass != nullptr && declaredClass->Id() == dart::Type::Handle(dart::Type::Double()).type_class_id())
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

// Returns the int that the double was converted from, or else the double. A body mixed with assembly shows every conversion.
std::optional<Expression> FunctionValues::numberBeforeConversion(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const SsaValue* value = shown.textOf == nullptr ? code.ValueReadAt(addr, reg) : nullptr;
	const auto* convert = value != nullptr && value->kind == SsaValue::Def ? code.InstructionOfKindAt<Int64ToDoubleInstr>(value->defAddr, ILInstr::Int64ToDouble) : nullptr;
	return convert != nullptr ? ObjectAt(convert->Start(), convert->srcReg, consumed) : ObjectAt(addr, reg, consumed);
}

// Dart defines `x.round()` as `x.roundToDouble().toInt()`.
std::optional<Expression> FunctionValues::convertedToInt(const DoubleToIntInstr& convert, Consumed& consumed) {
	SsaValue* number = code.ValueReadAt(convert.Start(), convert.srcReg);
	auto* rounding = number != nullptr && number->kind == SsaValue::Def ? code.InstructionOfKindAt<CallMathFunctionInstr>(number->defAddr, ILInstr::CallMathFunction) : nullptr;
	const bool isRound = rounding != nullptr && rounding->function.name == "roundToDouble" && convert.method == "toInt" && order.IsReadOnce(number) && !shown.addrs.contains(rounding->Start());
	if (isRound)
		consumed.instructions.insert(rounding->Start());
	const auto converted = isRound ? ObjectAt(rounding->Start(), rounding->argumentRegs[0], consumed) : ObjectAt(convert.Start(), convert.srcReg, consumed);
	return converted ? std::optional(Expression{ operandText(*converted, kPrimaryPrecedence) + "." + (isRound ? "round" : convert.method) + "()", kPrimaryPrecedence }) : std::nullopt;
}

std::optional<Expression> FunctionValues::mathCall(const CallMathFunctionInstr& call, Consumed& consumed) {
	const auto& function = call.function;
	std::vector<Expression> arguments;
	for (const auto reg : call.argumentRegs) {
		const bool isReceiver = function.kind != MathFunction::Kind::TopLevel && arguments.empty();
		auto argument = function.needsDoubleArguments || isReceiver ? ObjectAt(call.Start(), reg, consumed) : numberBeforeConversion(call.Start(), reg, consumed);
		if (!argument)
			return std::nullopt;
		arguments.push_back(std::move(*argument));
	}
	if (function.kind == MathFunction::Kind::Operator)
		return Expression{ operandText(arguments[0], kMultiplicativePrecedence) + " " + function.name + " " + operandText(arguments[1], kMultiplicativePrecedence + 1), kMultiplicativePrecedence };
	consumed.usesMathLibrary |= function.kind == MathFunction::Kind::TopLevel;
	DartText text = function.kind == MathFunction::Kind::TopLevel ? "math." + function.name + "(" + arguments[0].text : operandText(arguments[0], kPrimaryPrecedence) + "." + function.name + "(";
	if (arguments.size() == 2)
		text += (function.kind == MathFunction::Kind::TopLevel ? ", " : "") + arguments[1].text;
	// Dart declares pow to return a num.
	return Expression{ text + (function.name == "pow" ? ").toDouble()" : ")"), kPrimaryPrecedence };
}

// `!(a < b)` isn't `a >= b` when one of them is NaN.
std::optional<Condition> FunctionValues::conditionOfDoubles(CompareDoubleInstr* compare, arm64_cc cc, Consumed& consumed) {
	struct OrderedCondition {
		std::string op;
		std::string opWithSwappedOperands;
		bool isNegated;
	};
	static const std::unordered_map<arm64_cc, OrderedCondition> conditions{
		{ ARM64_CC_EQ, { "==", "==", false } }, { ARM64_CC_NE, { "==", "==", true } }, { ARM64_CC_GT, { ">", "<", false } }, { ARM64_CC_LE, { ">", "<", true } },
		{ ARM64_CC_GE, { ">=", "<=", false } }, { ARM64_CC_LT, { ">=", "<=", true } }, { ARM64_CC_MI, { "<", ">", false } }, { ARM64_CC_PL, { "<", ">", true } },
		{ ARM64_CC_LS, { "<=", ">=", false } }, { ARM64_CC_HI, { "<=", ">=", true } } };
	const auto lhs = numberBeforeConversion(compare->Start(), compare->lhsReg, consumed);
	const auto rhs = numberBeforeConversion(compare->Start(), compare->rhsReg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	consumed.instructions.insert(compare->Start());
	if (cc == ARM64_CC_VS || cc == ARM64_CC_VC) {
		if (compare->lhsReg != compare->rhsReg)
			return std::nullopt;
		const Condition isNaN{ operandText(*lhs, kPrimaryPrecedence) + ".isNaN", "!" + operandText(*lhs, kPrimaryPrecedence) + ".isNaN" };
		return cc == ARM64_CC_VS ? isNaN : isNaN.Negated();
	}
	const auto condition = conditions.find(cc);
	if (condition == conditions.end())
		return std::nullopt;
	const auto& [op, opWithSwappedOperands, isNegated] = condition->second;
	const int precedence = op == "==" ? kEqualityPrecedence + 1 : kRelationalPrecedence + 1;
	// The compiler turns `x < 0.0` into `0.0 > x`.
	const auto text = LoadedConstant(code.ValueReadAt(compare->Start(), compare->lhsReg)) != nullptr
		? operandText(*rhs, precedence) + " " + opWithSwappedOperands + " " + operandText(*lhs, precedence)
		: operandText(*lhs, precedence) + " " + op + " " + operandText(*rhs, precedence);
	const Condition ordered{ text, op == "==" ? operandText(*lhs, precedence) + " != " + operandText(*rhs, precedence) : "!(" + text + ")" };
	return isNegated ? ordered.Negated() : ordered;
}

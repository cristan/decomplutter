#include "pch.h"
#include "ConditionWriter.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartLiterals.h"
#include "DartNames.h"
#include "DecompilationContext.h"
#include "DoubleWriter.h"
#include "EvaluationOrder.h"
#include "FunctionValues.h"
#include "IntCalculation.h"
#include "Ssa.h"
#include <algorithm>
#include <ranges>
#include <unordered_map>

std::optional<Condition> ConditionWriter::ConditionReadBy(const ILInstr* il, arm64_cc cc, Consumed& consumed) {
	static const std::unordered_map<arm64_cc, std::string> signedOperators{
		{ ARM64_CC_EQ, "==" }, { ARM64_CC_NE, "!=" }, { ARM64_CC_LT, "<" }, { ARM64_CC_LE, "<=" }, { ARM64_CC_GT, ">" }, { ARM64_CC_GE, ">=" } };
	if (auto* compareDouble = code.DoubleCompareReadBy(il))
		return doubles.ConditionOfDoubles(compareDouble, cc, consumed);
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
	if (const auto isEqual = values.ResultOfComparison(compare, consumed))
		return cc == ARM64_CC_EQ ? *isEqual : isEqual->Negated();
	if (compare->op == CompareInstr::Op::Tst) {
		const auto isAnyBitSet = compare->rhs.kind == CompareInstr::Operand::Imm && (cc == ARM64_CC_EQ || cc == ARM64_CC_NE) ? BitTest(compare->Start(), compare->lhs.reg, compare->rhs.imm, consumed) : std::nullopt;
		return isAnyBitSet && cc == ARM64_CC_EQ ? std::optional(isAnyBitSet->Negated()) : isAnyBitSet;
	}
	const bool comparesWithNegative = compare->op == CompareInstr::Op::Cmn;
	if (comparesWithNegative && compare->rhs.kind != CompareInstr::Operand::Imm)
		return std::nullopt;
	if (compare->rhs.IsNull()) {
		SsaValue* value = code.ValueReadAt(compare->Start(), compare->lhs.reg);
		const auto object = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
		if (!object)
			return std::nullopt;
		const bool holdsForNull = op->second == "==";
		if (const auto isNotNull = value != nullptr ? values.NotNullGetter(value, consumed) : std::nullopt)
			return holdsForNull ? conditionThat(*isNotNull).Negated() : conditionThat(*isNotNull);
		return comparisonToNull(*object, value, holdsForNull);
	}
	if (compare->width != 8) {
		const int64_t immediate = comparesWithNegative ? -compare->rhs.imm : compare->rhs.imm;
		if (cc != ARM64_CC_EQ && cc != ARM64_CC_NE)
			return std::nullopt;
		if (IsSetAsUnboxedInt(code, code.ValueReadAt(compare->Start(), compare->lhs.reg)) || IsSetAsUnboxedInt(code, code.ValueReadAt(compare->Start(), compare->rhs.reg))) {
			const auto lhs = values.Uint32At(compare->Start(), compare->lhs.reg, consumed);
			const auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? literal(std::to_string((uint32_t)immediate)) : values.Uint32At(compare->Start(), compare->rhs.reg, consumed);
			return lhs && rhs ? std::optional(comparison(operandText(*lhs, kEqualityPrecedence + 1), op->second, operandText(*rhs, kEqualityPrecedence + 1))) : std::nullopt;
		}
		if (values.Types().MayBeUnboxedInt(compare, compare->lhs) || values.Types().MayBeUnboxedInt(compare, compare->rhs))
			return std::nullopt;
		if (compare->rhs.kind == CompareInstr::Operand::Imm) {
			// A small int is stored as twice its value.
			const auto number = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op->second, std::to_string(immediate / 2))) : std::nullopt;
		}
		const auto isSame = conditionOfSameObject(compare, consumed);
		return isSame && cc == ARM64_CC_NE ? std::optional(isSame->Negated()) : isSame;
	}
	const auto lhs = values.UnboxedIntAt(compare->Start(), compare->lhs.reg, consumed);
	const auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? std::optional<DartText>(std::to_string(comparesWithNegative ? -compare->rhs.imm : compare->rhs.imm)) : values.UnboxedIntAt(compare->Start(), compare->rhs.reg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	return comparison(*lhs, op->second, *rhs);
}

// Returns the condition under which the value in the register has any of the mask's bits set.
std::optional<Condition> ConditionWriter::BitTest(uint64_t addr, A64::Register reg, int64_t mask, Consumed& consumed) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	if (value == nullptr)
		return std::nullopt;
	// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
	if (mask == int64_t{ 1 } << dart::kBoolValueBitPosition && !values.Types().IsKnownInt(value) && !HoldsUnboxedInt(code, value, true)) {
		const auto isTrue = boolAt(addr, reg, consumed);
		return isTrue ? std::optional(isTrue->Negated()) : std::nullopt;
	}
	const auto* load = code.FieldLoadOf(value);
	// A test of the lowest bit can also check whether the register holds a small int or an object.
	const bool isUnboxed = load != nullptr ? load->size == sizeof(int64_t) : (mask != 1 && values.Types().IsKnownInt(value)) || HoldsUnboxedInt(code, value);
	const auto number = isUnboxed ? values.ObjectValue(value, consumed) : std::nullopt;
	if (!number)
		return std::nullopt;
	if (mask == 1)
		return Condition{ operandText(*number, kPrimaryPrecedence) + ".isOdd", operandText(*number, kPrimaryPrecedence) + ".isEven" };
	return comparison(operandText(*number, kBitwiseAndPrecedence) + " & " + bitMaskText(mask), "!=", "0");
}

std::optional<Condition> ConditionWriter::boolAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	if (value != nullptr && values.Types().IsIntOnSomePath(value))
		return std::nullopt;
	ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	if (definition != nullptr && definition->Kind() == ILInstr::BinaryOp && NegatesBool(code, static_cast<BinaryOpInstr*>(definition))) {
		consumed.instructions.insert(definition->Start());
		const auto operand = boolAt(definition->Start(), static_cast<BinaryOpInstr*>(definition)->lhs.reg, consumed);
		return operand ? std::optional(operand->Negated()) : std::nullopt;
	}
	const auto text = values.ObjectAt(addr, reg, consumed);
	return text ? std::optional(conditionThat(*text)) : std::nullopt;
}

std::optional<Condition> ConditionWriter::typeTest(const ClassIdTest& test, Consumed& consumed) {
	std::optional<Condition> isOfAnyType;
	const SsaValue* value = code.ValueReadAt(test.load->Start(), test.load->objReg);
	for (int64_t firstId = test.firstId; firstId <= test.lastId; ) {
		const auto object = values.ObjectAt(test.load->Start(), test.load->objReg, consumed);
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

std::optional<Condition> ConditionWriter::hasClassId(const Expression& object, const SsaValue* value, int64_t firstId, int64_t lastId, Consumed& consumed) const {
	const auto [types, onlyClass] = code.App().ClassesWithIds({ { firstId, lastId } });
	if (const auto* type = names.TypeWithUsableName(types))
		return isInstanceOf(operandText(object, kRelationalPrecedence + 1), value, names.ClassName(*type, consumed));
	// A class that the VM predefines can have another runtimeType, such as int for a _Smi, and that of a generic class has type arguments.
	if (onlyClass == nullptr || !names.IsNameable(*onlyClass) || onlyClass->Id() < dart::kNumPredefinedCids || onlyClass->NumTypeParameters() != 0)
		return std::nullopt;
	return comparison(operandText(object, kPrimaryPrecedence) + ".runtimeType", "==", names.ClassName(*onlyClass, consumed));
}

// Returns the condition under which the compared registers hold the same object or int, such as `arg0 == QuickSaveMode.on`.
std::optional<Condition> ConditionWriter::conditionOfSameObject(CompareInstr* compare, Consumed& consumed) {
	const auto lhs = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
	const auto rhs = values.ObjectAt(compare->Start(), compare->rhs.reg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	if (lhs->equalsOnlyItself || rhs->equalsOnlyItself || compare->op == CompareInstr::Op::CompareNullableInts)
		return comparison(operandText(*lhs, kEqualityPrecedence + 1), "==", operandText(*rhs, kEqualityPrecedence + 1));
	const auto identical = "identical(" + lhs->text + ", " + rhs->text + ")";
	return Condition{ identical, "!" + identical };
}

std::optional<SwitchedValue> ConditionWriter::ValueSwitchedOnBy(const JumpThroughTableInstr* jump, Consumed& consumed) {
	const auto number = code.IntSwitchedOnBy(jump);
	if (auto switched = enumSwitchedOnBy(jump, number, consumed))
		return switched;
	const auto index = Immediate(code.LoadedConstant(number.value));
	const auto value = index ? literal(std::to_string(*index >> dart::kSmiTagSize)) : values.ObjectValue(number.value, consumed);
	if (!value)
		return std::nullopt;
	consumed.instructions.insert(number.instructionAddrs.begin(), number.instructionAddrs.end());
	SwitchedValue switched{ .value = *value, .coversWholeEnum = false };
	for (int64_t i = 0; i < (int64_t)jump->targets.size(); ++i)
		switched.constants.push_back(std::to_string(number.first + i));
	return switched;
}

std::optional<SwitchedValue> ConditionWriter::enumSwitchedOnBy(const JumpThroughTableInstr* jump, const SwitchedInt& number, Consumed& consumed) {
	const auto* load = code.FieldLoadOf(number.value);
	SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const auto* cls = object != nullptr ? values.Types().ClassWithFieldsOf(object) : nullptr;
	const auto& indexField = dart::Field::Handle(dart::IsolateGroup::Current()->object_store()->enum_index_field());
	if (cls == nullptr || (intptr_t)load->offset + dart::kHeapObjectTag != indexField.TargetOffset() || !names.IsNameable(*cls) || order.MayChangeFieldsBetween(load->Start(), jump->Start()))
		return std::nullopt;
	const auto nameAtIndex = decompilationContext.enumValueNames.find(cls->Id());
	const auto indexes = std::views::iota(number.first, number.first + (int64_t)jump->targets.size());
	if (nameAtIndex == decompilationContext.enumValueNames.end() || !std::ranges::all_of(indexes, [&](int64_t index) { return nameAtIndex->second.contains(index); }))
		return std::nullopt;
	const auto value = values.ObjectAt(load->Start(), load->objReg, consumed);
	if (!value)
		return std::nullopt;
	SwitchedValue switched{ .value = *value, .coversWholeEnum = nameAtIndex->second.size() == jump->targets.size() };
	for (const int64_t index : indexes)
		switched.constants.push_back(names.ClassName(*cls, consumed) + "." + nameAtIndex->second.at(index));
	consumed.instructions.insert(number.instructionAddrs.begin(), number.instructionAddrs.end());
	consumed.instructions.insert(load->Start());
	return switched;
}

#include "pch.h"
#include "FunctionValues.h"
#include "AsmWriter.h"
#include "ClassFields.h"
#include "CreatedClosureExpression.h"
#include "DartApp.h"
#include "DartNames.h"
#include "DartSignature.h"
#include "DartStub.h"
#include "DecompilationContext.h"
#include "EvaluationOrder.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "NullChecks.h"
#include "DartClass.h"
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

Expression lowest32BitsOf(const Expression& number) {
	return { operandText(number, kBitwiseAndPrecedence) + " & 0xffffffff", kBitwiseAndPrecedence };
}

// A Smi is loaded as twice its value.
bool mayBeSmi(const VarValue* value) {
	const int64_t loaded = Immediate(value).value_or(0);
	return loaded != 0 && loaded % 2 == 0;
}

}  // namespace

FunctionValues::FunctionValues(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const EvaluationOrder& order, NullChecks& nullChecks, const ShownAssembly& shown, bool describesUnwritableValues)
	: code(code), il_insns(code.All()), reaching(code.Reaching()),
	decompilationContext(decompilationContext), contexts(contexts), names(names), nameOfClosure(nameOfClosure), operations(operations), order(order), nullChecks(nullChecks), shown(shown), types(code, decompilationContext, contexts, operations, order), doubles(code, order, shown, types, ObjectValueWriter()), conditions(code, decompilationContext, names, order, doubles, *this), describesUnwritableValues(describesUnwritableValues), takenNames(contexts.VariableNames()), joinedValues(code, operations, order, nullChecks, shown, *this, takenNames, describesUnwritableValues) {
	takenNames.merge(code.Params().KnownNames());
	for (const auto& name : std::views::values(nameOfClosure))
		takenNames.insert(name);
	for (const auto& il : il_insns)
		if (const auto* field = il->Kind() == ILInstr::StoreStaticField ? code.App().StaticFieldAt(static_cast<StoreStaticFieldInstr*>(il)->fieldOffset)
				: il->Kind() == ILInstr::LoadStaticField ? code.App().StaticFieldAt(static_cast<LoadStaticFieldInstr*>(il)->fieldOffset) : nullptr;
			field != nullptr && field->cls.IsTopClass())
			takenNames.insert(names.WrittenFieldName(*field));
	for (const auto& il : il_insns)
		if (const auto* callee = calledFunction(il))
			for (const auto* fn : callee->CallableFunctionsWithItsCode())
				if (fn->Class().IsTopClass() && fn->NameInOtherLibraries() != fn->Name())
					takenNames.insert(fn->NameInOtherLibraries());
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
		if (!rhs)
			return std::nullopt;
		if (binary->op == BinaryOpInstr::Op::UDiv)
			return Expression{ "unsignedDivide(" + lhs->text + ", " + rhs->text + ")", kPrimaryPrecedence };
		if (SsaValue* mapOrSet = MapOrSetWithLengthFrom(code, il); mapOrSet != nullptr && !contexts.IsThis(mapOrSet))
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
		return operand ? std::optional(Expression{ (unary->op == UnaryOpInstr::Op::Neg ? "-" : "~") + operandText(*operand, kPrimaryPrecedence), kPrefixPrecedence }) : std::nullopt;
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
		return ArrayElement(il->Start(), load->arrReg, load->idx, load->arrayOp, consumed);
	}
	default:
		return std::nullopt;
	}
}

std::optional<DartText> FunctionValues::UnboxedIntAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
	if (code.ValueReadAt(addr, reg) == nullptr && !Immediate(code.ConstantReadAt(addr, reg)))
		return std::nullopt;
	const auto number = calculationOperand(addr, reg, consumed);
	return number ? std::optional(operandText(*number, kRelationalPrecedence + 1)) : std::nullopt;
}

std::optional<Expression> FunctionValues::selectedValue(SelectInstr* select, Consumed& consumed) {
	// A conditional repeats its operands, so nesting `min` calls would double the Dart with each one.
	if (select->form != SelectInstr::Form::Csel || code.IsNestedSelect(select))
		return std::nullopt;
	const auto result = reaching.defOf.find({ select->Start(), (int)select->dstReg });
	const auto valueIn = [&](A64::Register reg) {
		const auto* value = code.ValueReadAt(select->Start(), reg);
		const auto number = value != nullptr && result != reaching.defOf.end() ? types.AssignedInt(result->second, value) : std::nullopt;
		return number ? std::optional(literal(std::to_string(*number))) : ObjectAt(select->Start(), reg, consumed);
	};
	const auto condition = conditions.ConditionReadBy(select, select->cc, consumed);
	const auto trueValue = valueIn(select->trueVal.reg);
	const auto falseValue = valueIn(select->falseVal.reg);
	return condition && trueValue && falseValue ? std::optional(choice(*condition, *trueValue, *falseValue)) : std::nullopt;
}

std::optional<Expression> FunctionValues::selectedSmi(SsaValue* value, Consumed& consumed) {
	const ILInstr* definition = code.DefinitionOf(value);
	const auto selected = definition != nullptr ? SelectedSmiFrom(code, definition) : std::nullopt;
	const auto condition = selected ? conditions.ConditionReadBy(selected->select, selected->select->cc, consumed) : std::nullopt;
	if (!condition)
		return std::nullopt;
	consumed.instructions.insert(selected->instructionAddrs.begin(), selected->instructionAddrs.end());
	return choice(*condition, literal(std::to_string(selected->whereTrue)), literal(std::to_string(selected->whereFalse)));
}

std::optional<Expression> FunctionValues::negatedBool(BinaryOpInstr* binary, Consumed& consumed) {
	SsaValue* operand = NegatesBool(code, binary) ? code.ValueReadAt(binary->Start(), binary->lhs.reg) : nullptr;
	const auto value = operand != nullptr && !types.IsKnownInt(operand) ? ObjectValue(operand, consumed) : std::nullopt;
	if (!value)
		return std::nullopt;
	return valueOf(conditionThat(*value).Negated());
}

std::optional<Expression> FunctionValues::calculationOperand(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const auto* value = code.ValueReadAt(addr, reg);
	const auto number = Immediate(value != nullptr ? code.LoadedConstant(value) : code.ConstantReadAt(addr, reg));
	return number ? literal(std::to_string(*number)) : ObjectAt(addr, reg, consumed);
}

std::optional<Expression> FunctionValues::Uint32At(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const auto number = calculationOperand(addr, reg, consumed);
	const auto* value = code.ValueReadAt(addr, reg);
	return number && value != nullptr && !order.Uint32().FitsIn32Bits(value) ? lowest32BitsOf(*number) : number;
}

std::optional<Expression> FunctionValues::ArrayElement(uint64_t addr, A64::Register array, VarStorage index, const ArrayOp& arrayOp, Consumed& consumed) {
	if (arrayOp.isAtDataPointer)
		return std::nullopt;
	const auto arrayText = ObjectAt(addr, array, consumed);
	const auto* indexValue = index.kind == VarStorage::Register ? code.ValueReadAt(addr, index.reg) : nullptr;
	const auto constantIndex = Immediate(indexValue != nullptr ? code.LoadedConstant(indexValue) : nullptr);
	const auto indexText = constantIndex ? std::optional(literal(std::to_string(*constantIndex >> (arrayOp.hasSmiIndex ? dart::kSmiTagSize : 0))))
		: index.kind == VarStorage::Register ? ObjectAt(addr, index.reg, consumed) : literal(index.Name());
	if (!arrayText || !indexText)
		return std::nullopt;
	const auto text = operandText(*arrayText, kPrimaryPrecedence);
	return Expression{ arrayOp.arrType == ArrayOp::String && arrayOp.isLoad ? text + ".codeUnitAt(" + indexText->text + ")" : text + "[" + indexText->text + "]", kPrimaryPrecedence };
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

bool FunctionValues::NeedsVariable(SsaValue* closure, const DartFunction& fn) const {
	return !isAnonymous(fn) || !order.IsUsedOnceInItsLoop(closure);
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
		|| code.CatchBlockAfterErrorIn(code.InstructionAt(result->second.statementAddr)) != code.CatchBlockAfterErrorIn(await)
		|| code.AnyInstructionBetween(result->second.statementAddr, await->Start(), callsOrStoresField))
		return nullptr;
	return value;
}

std::optional<CheckedReadStatement> FunctionValues::LateFieldReadStatement(ILInstr* load, Consumed& consumed) {
	const auto def = reaching.defOf.find({ load->Start(), (int)load->ForwardingEffect().written });
	if (def == reaching.defOf.end())
		return std::nullopt;
	SsaValue* value = def->second;
	auto read = FindLateFieldRead(code, value);
	if (read && RunsLateFieldInitializer(read->stubCall)) {
		value = code.ResultOfCallAt(read->stubCall->Start());
		read = FindLateFieldRead(code, value);
	}
	if (!read || (order.IsJoinedOrUsedAfter(read->end, value) && order.KeepsOrderWhereUsed(*read, value)))
		return std::nullopt;
	auto text = lateFieldText(*read, consumed);
	return text ? std::optional(CheckedReadStatement{ std::move(*text), value, fromFirstLetter(FieldReadBy(code, *read).NameInExtension()) }) : std::nullopt;
}

std::optional<CheckedReadStatement> FunctionValues::ChangedFieldReadStatement(ILInstr* load, Consumed& consumed) {
	const auto def = reaching.defOf.find({ load->Start(), (int)load->ForwardingEffect().written });
	auto* objectFieldLoad = load->Kind() == ILInstr::LoadField ? static_cast<LoadFieldInstr*>(load) : nullptr;
	if (def == reaching.defOf.end() || FindLateFieldRead(code, def->second) || (objectFieldLoad != nullptr && types.UnboxesDouble(*objectFieldLoad)))
		return std::nullopt;
	const bool isTypeChecked = operations.TypeCheckOf(def->second) != nullptr && !(objectFieldLoad != nullptr && contexts.VariableAt(objectFieldLoad));
	if (!isTypeChecked && canBeWrittenWhereRead(def->second))
		return std::nullopt;
	auto field = fieldRead(def->second, load->Start(), consumed);
	return field ? std::optional(CheckedReadStatement{ std::move(field->text), def->second, variableNameForFieldValue(def->second) }) : std::nullopt;
}

bool FunctionValues::canBeWrittenWhereRead(SsaValue* fieldValue) {
	if (nullChecks.IsChecked(fieldValue))
		return isInPromotableVariable(fieldValue) || nullChecks.IsCheckedWhereRead(fieldValue) || nullChecks.HasOneCheckBeforeAllReads(fieldValue);
	Consumed ignored;
	return fieldRead(fieldValue, std::nullopt, ignored).has_value();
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
		return FieldReadBy(code, *read).NameInExtension();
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
		return WritesIntConversion(value) ? Expression{ WithIntConversion(*code.DefinitionOf(value), *variable), kPrimaryPrecedence } : variableRead(*variable);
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
		return object ? std::optional(Expression{ operandText(*object, kPrimaryPrecedence) + "." + operation->FieldsOfResult().at(value), kPrimaryPrecedence }) : std::nullopt;
	}
	if (value->kind == SsaValue::RecordField) {
		const auto record = ObjectValue(value->operands[0], consumed);
		return record ? std::optional(Expression{ operandText(*record, kPrimaryPrecedence) + "." + value->operands[0]->fieldNames[value->var.reg], kPrimaryPrecedence }) : std::nullopt;
	}
	if (value->kind == SsaValue::Record)
		return recordLiteral(*value, consumed);
	if (auto expression = constantOrParameter(value, consumed))
		return expression;
	if (auto constant = tearOffOrObject(code.LoadedConstant(value), consumed))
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
	if (auto computed = doubles.DoubleExpression(value, consumed))
		return computed;
	if (auto closure = CreatedClosureExpression(code, contexts, names, nameOfClosure, *this, value, consumed))
		return closure;
	if (auto field = lateField(value, consumed))
		return field;
	if (auto field = fieldRead(value, readAddr, consumed))
		return field;
	return joinedValues.VariableRead(value, consumed);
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

bool FunctionValues::isInPromotableVariable(SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	const auto captured = load != nullptr ? contexts.VariableAt(load) : std::nullopt;
	Consumed ignored;
	return namedResults.contains(value) || joinedValues.HasVariable(value) || (captured && captured->isFinal) || paramText(value, ignored);
}

// Returns the Dart of a record that the function returns unboxed, such as `(age: arg1, name: arg0)`, when all its fields can be written.
std::optional<Expression> FunctionValues::recordLiteral(const SsaValue& record, Consumed& consumed) {
	std::vector<DartText> fields;
	for (SsaValue* operand : record.operands) {
		const auto field = ObjectValue(operand, consumed);
		if (!field)
			return std::nullopt;
		fields.push_back(field->text);
	}
	return Expression{ RecordText(record.fieldNames, fields), kPrimaryPrecedence };
}

std::optional<std::string> FunctionValues::NameOfCaughtObject(int catchBlock, int reg) const {
	const auto name = nameOfCaughtObject.find({ catchBlock, reg });
	return name != nameOfCaughtObject.end() ? std::optional(name->second) : std::nullopt;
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
std::optional<std::string> FunctionValues::CreatedOrLiteralType(SsaValue* value) const {
	if (const auto result = namedResults.find(value); result != namedResults.end())
		return result->second.createdType;
	ILInstr* load = code.DefinitionOf(value);
	const VarValue* constant = load != nullptr && (int)load->GetRegisterLoad().reg == value->var.reg ? load->GetRegisterLoad().value : nullptr;
	static const std::unordered_map<int32_t, std::string> literalTypes{
		{ dart::kNullCid, "Null" }, { dart::kBoolCid, "bool" }, { dart::kIntegerCid, "int" }, { dart::kDoubleCid, "double" }, { dart::kStringCid, "String" } };
	const auto type = constant != nullptr ? literalTypes.find(constant->RawTypeId()) : literalTypes.end();
	return type != literalTypes.end() ? std::optional(type->second) : std::nullopt;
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
	if (contexts.IsThis(value)) {
		if (load != nullptr)
			consumed.instructions.insert(load->Start());
		consumed.readsThis = true;
		return variableRead("this");
	}
	if (load == nullptr)
		return std::nullopt;
	if (const auto variable = capturedVariableRead(value, readAddr, consumed))
		return literal(*variable);
	if (order.MayChangeBeforeRead(value, load, readAddr))
		return std::nullopt;
	SsaValue* object = code.ValueReadAt(load->Start(), load->objReg);
	const bool isLength = code.ReadsLength(*load);
	if (object == nullptr)
		return std::nullopt;
	// A closer load is more often a field of an object that also has one where typed data keeps its length.
	if (load->isKnownSmi && (int32_t)load->offset > 255 && code.ReadsLengthOfTypedData(object))
		return std::nullopt;
	Consumed fieldConsumed;
	std::optional<DartText> field;
	if (!isLength && !types.UnboxesDouble(*load))
		field = FieldAccessText(object, (int32_t)load->offset + dart::kHeapObjectTag, load->size, load->Start(), kindOfRead(value, readAddr.has_value()), fieldConsumed);
	else if (const auto objectText = ObjectValue(object, fieldConsumed))
		field = operandText(*objectText, kPrimaryPrecedence) + (isLength ? ".length" : "");
	const auto readsChangedVariable = [&](uint64_t addr) {
		auto* read = code.InstructionOfKindAt<LoadFieldInstr>(addr, ILInstr::LoadField);
		return read != nullptr && order.MayChangeBeforeRead(value, read, readAddr);
	};
	if (!field || std::ranges::any_of(fieldConsumed.instructions, readsChangedVariable))
		return std::nullopt;
	consumed.merge(fieldConsumed);
	consumed.instructions.insert(load->Start());
	consumed.readsThis |= contexts.IsThis(object);
	if (!CreatedOrLiteralType(object) && types.ReadsFieldOrDouble(*load))
		*field += " /* without .field_8 if it's a double */";
	Expression read{ std::move(*field), kPrimaryPrecedence };
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	const auto* cls = isLength ? nullptr : types.ClassWithFieldAt(object, offset, load->Start());
	if (const auto* getter = names.GetterWithFallback(cls, offset)) {
		if (const auto objectText = ObjectValue(object, consumed)) {
			const auto receiver = castIfNeeded(object, *objectText, *cls, getter->name, load->Start(), consumed) + ".";
			// If the fallback is such a getter too and its field is never null, its inlined read is just `_name`.
			read.behindGetter = { receiver + getter->name, { receiver + getter->fallback, receiver + "_" + getter->fallback } };
		}
	}
	return read;
}

std::optional<Expression> FunctionValues::staticFieldRead(SsaValue* value, LoadStaticFieldInstr* load, std::optional<uint64_t> readAddr, Consumed& consumed) const {
	const auto* field = code.App().StaticFieldAt(load->fieldOffset);
	if (field == nullptr || order.IsComparedWithSentinel(value) || order.MayChangeBeforeRead(value, load, readAddr))
		return std::nullopt;
	const auto name = names.StaticFieldName(*field, false, consumed);
	if (!name)
		return std::nullopt;
	consumed.instructions.insert(load->Start());
	return literal(*name);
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

std::optional<DartText> FunctionValues::FieldAccessText(SsaValue* object, int32_t offset, uint32_t size, uint64_t addr, FieldAccess access, Consumed& consumed) {
	if (code.IsReadFromUnboxedField(object))
		return std::nullopt;
	const bool isOfThis = contexts.IsThis(object);
	if (!describesUnwritableValues && (isOfThis ? offset == contexts.ThisClass()->TypeArgumentsOffset() : types.IsKnownClosure(object)))
		return std::nullopt;
	const auto objectText = isOfThis ? variableRead("this") : ObjectValue(object, consumed);
	if (!objectText)
		return std::nullopt;
	if (const auto index = indexInCreatedList(object, offset, size))
		return operandText(*objectText, kPrimaryPrecedence) + "[" + std::to_string(*index) + "]";
	const auto recordField = recordFieldName(object, offset);
	const auto* cls = types.ClassWithFieldAt(object, offset, addr);
	const auto name = recordField ? recordField : names.InstanceFieldName(cls, offset, access, consumed);
	const auto objectWithField = cls != nullptr && offset < cls->Size() ? castIfNeeded(object, *objectText, *cls, name.value_or(""), addr, consumed) : operandText(*objectText, kPrimaryPrecedence);
	return objectWithField + "." + name.value_or(fieldNameFromOffset(offset));
}

DartText FunctionValues::castIfNeeded(SsaValue* object, const Expression& objectText, const DartClass& cls, const std::string& member, uint64_t addr, Consumed& consumed) {
	const auto* declared = types.DeclaredClassOf(object);
	const bool isDeclaredInSource = declared != nullptr && declared->SourceMethod(member) != nullptr;
	if (isDeclaredInSource || !types.NeedsCastTo(cls, object, isInPromotableVariable(object), addr, names) || !names.HasUsableName(cls))
		return operandText(objectText, kPrimaryPrecedence);
	return "(" + operandText(objectText, kRelationalPrecedence + 1) + " as " + names.ClassName(cls, consumed) + ")";
}

std::optional<Condition> FunctionValues::ResultOfComparison(const CompareInstr* compare, Consumed& consumed) {
	for (const auto& operand : { compare->lhs, compare->rhs }) {
		SsaValue* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(compare->Start(), operand.reg) : nullptr;
		const auto* operation = value != nullptr ? operations.Containing(value->defAddr) : nullptr;
		const auto isTrueWhenEqual = operation != nullptr && operation->Result() == value ? operation->IsTrueWhenEqualAt(compare->Start()) : std::nullopt;
		const auto isTrue = isTrueWhenEqual ? ObjectValue(value, consumed) : std::nullopt;
		if (isTrue)
			return *isTrueWhenEqual ? conditionThat(*isTrue) : conditionThat(*isTrue).Negated();
	}
	return std::nullopt;
}

std::optional<Expression> FunctionValues::NotNullGetter(SsaValue* value, Consumed& consumed) {
	auto* load = namedResults.contains(value) ? nullptr : code.FieldLoadOf(value);
	SsaValue* object = load != nullptr && !contexts.VariableAt(load) ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	if (object == nullptr)
		return std::nullopt;
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	const auto* cls = types.ClassWithFieldAt(object, offset, load->Start());
	const auto name = names.NotNullGetterName(cls, offset);
	const auto objectText = name ? ObjectValue(object, consumed) : std::nullopt;
	return objectText ? std::optional(Expression{ castIfNeeded(object, *objectText, *cls, *name, load->Start(), consumed) + "." + *name, kPrimaryPrecedence }) : std::nullopt;
}

std::optional<std::string> FunctionValues::recordFieldName(SsaValue* object, int32_t offset) const {
	const auto parameterShape = types.ShapeOfRecordParameter(object);
	const auto shape = parameterShape ? parameterShape : code.ShapeOfRecord(object);
	return shape && offset >= dart::Record::field_offset(0) ? std::optional(RecordFieldNames(*shape)[(offset - dart::Record::field_offset(0)) / dart::kCompressedWordSize]) : std::nullopt;
}

std::optional<std::string> FunctionValues::variableNameForFieldValue(const SsaValue* value) {
	if (const auto* load = code.StaticFieldLoadOf(value)) {
		const auto* field = code.App().StaticFieldAt(load->fieldOffset);
		return field != nullptr ? std::optional(fromFirstLetter(field->NameInExtension()) + (field->Ptr() == nullptr ? "Value" : "")) : std::nullopt;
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
	if (const auto recordField = object != nullptr ? recordFieldName(object, offset) : std::nullopt)
		return recordField->starts_with('$') ? "field" + recordField->substr(1) : *recordField;
	const auto name = object != nullptr ? names.InstanceFieldName(types.ClassWithFieldAt(object, offset, load->Start()), offset, kindOfRead(value, true), ignored) : std::nullopt;
	return name ? fromFirstLetter(*name) : fieldNameFromOffset(offset);
}

FieldAccess FunctionValues::kindOfRead(const SsaValue* loaded, bool isInVariable) {
	auto* load = code.FieldLoadOf(loaded);
	const int32_t offset = (int32_t)load->offset + dart::kHeapObjectTag;
	const auto* cls = types.ClassWithFieldAt(code.ValueReadAt(load->Start(), load->objReg), offset, load->Start());
	if (!names.IsReadWithNullCheck(cls, offset) || (!isInVariable && names.NotNullGetterName(cls, offset)))
		return FieldAccess::Read;
	const auto comparisons = code.NullComparisonsOf(loaded);
	return std::ranges::all_of(comparisons, [&](uint64_t addr) { return nullChecks.IsPartOfCheck(addr); }) ? FieldAccess::Read : FieldAccess::NullableRead;
}

// A getter such as State's `widget` already checks its field for null.
std::string FunctionValues::nullCheckOf(SsaValue* value) {
	auto* load = code.FieldLoadOf(value);
	SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const bool isDoneByGetter = object != nullptr && !contexts.VariableAt(load) && names.IsReadWithNullCheck(types.ClassWithFieldAt(object, (int32_t)load->offset + dart::kHeapObjectTag, load->Start()), (int32_t)load->offset + dart::kHeapObjectTag)
		&& kindOfRead(value, namedResults.contains(value)) == FieldAccess::Read;
	return isDoneByGetter ? "" : "!";
}

// Returns the Dart of a read of a late field: a field of an object, such as `this._unwatchManager`,
// a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
// Dart makes a static field or top-level variable late when its initializer isn't a constant.
std::optional<DartText> FunctionValues::lateFieldText(const LateFieldRead& read, Consumed& consumed) {
	const auto& field = FieldReadBy(code, read);
	if (!names.HasUsableName(field))
		return std::nullopt;
	DartText text;
	Consumed readConsumed;
	if (read.load->Kind() == ILInstr::LoadField) {
		const auto object = ObjectAt(read.load->Start(), static_cast<LoadFieldInstr*>(read.load)->objReg, readConsumed);
		if (!object)
			return std::nullopt;
		auto* objectValue = code.ValueReadAt(read.load->Start(), static_cast<LoadFieldInstr*>(read.load)->objReg);
		const auto name = names.FieldName(field, false, readConsumed);
		text = castIfNeeded(objectValue, *object, field.cls, name, read.load->Start(), readConsumed) + "." + name;
	}
	else {
		text = *names.StaticFieldName(field, false, readConsumed);
	}
	for (const auto& il : code.InstructionsBetween(read.load->Start(), read.end))
		readConsumed.instructions.insert(il->Start());
	readConsumed.instructions.insert(read.stubCall->Start());
	readConsumed.instructionsOfLateFields = readConsumed.instructions;
	consumed.merge(readConsumed);
	return text;
}

std::optional<Expression> FunctionValues::lateField(SsaValue* value, Consumed& consumed) {
	const auto read = FindLateFieldRead(code, value);
	if (!read || !order.KeepsOrderWhereUsed(*read, value))
		return std::nullopt;
	auto text = lateFieldText(*read, consumed);
	return text ? std::optional(Expression{ std::move(*text), kPrimaryPrecedence }) : std::nullopt;
}

std::string FunctionValues::OverriddenMethodComment(SsaValue* receiver, const DartFunction& method) {
	const bool isThis = receiver != nullptr && contexts.IsThis(receiver);
	const bool mayBeOverridden = std::ranges::any_of(method.OverridingClasses(), [&](const DartClass* cls) { return !isThis || cls->IsSubclassOf(*contexts.ThisClass()); });
	return mayBeOverridden ? " /* " + nameWithClass(method) + " */" : "";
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

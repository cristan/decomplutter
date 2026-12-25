#include "pch.h"
#include "IntCalculation.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <optional>
#include <ranges>
#include <vector>

namespace {

using Op = BinaryOpInstr::Op;

std::optional<int64_t> constantOperand(const FunctionInstructions& code, const ILInstr* il, const CompareInstr::Operand& operand) {
	const SsaValue* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(il->Start(), operand.reg) : nullptr;
	ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && definition->Kind() == ILInstr::LoadValue ? Immediate(definition->GetRegisterLoad().value) : code.ImmediateReadAt(il->Start(), operand);
}

bool holdsObject(const FunctionInstructions& code, const ILInstr* il, const CompareInstr::Operand& operand) {
	const SsaValue* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(il->Start(), operand.reg) : nullptr;
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && (definition->Kind() == ILInstr::BoxInt64 || definition->Kind() == ILInstr::LoadStaticField
		|| (definition->Kind() == ILInstr::LoadField && static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize));
}

// Returns the numbers as the registers hold them, where a small int is twice its value.
std::optional<SelectedSmi> selectedNumbers(const FunctionInstructions& code, const ILInstr* il) {
	if (il->Kind() == ILInstr::Select) {
		const auto* select = static_cast<const SelectInstr*>(il);
		if (select->form == SelectInstr::Form::Csel)
			return std::nullopt;
		return SelectedSmi{ select, select->form == SelectInstr::Form::Cset ? 1 : -1, 0, { il->Start() } };
	}
	const auto* binary = il->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(il) : nullptr;
	if (binary == nullptr || binary->rhs.kind != CompareInstr::Operand::Imm)
		return std::nullopt;
	const SsaValue* value = code.ValueReadAt(il->Start(), binary->lhs.reg);
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	auto selected = definition != nullptr ? selectedNumbers(code, definition) : std::nullopt;
	if (!selected)
		return std::nullopt;
	for (int64_t* number : { &selected->whereTrue, &selected->whereFalse })
		switch (binary->op) {
		case Op::Shl: *number <<= binary->rhs.imm; break;
		case Op::And: *number &= binary->rhs.imm; break;
		case Op::Add: *number += binary->rhs.imm; break;
		case Op::Sub: *number -= binary->rhs.imm; break;
		default: return std::nullopt;
		}
	selected->instructionAddrs.insert(il->Start());
	return selected;
}

bool isIntOperator(const FunctionInstructions& code, const BinaryOpInstr* binary) {
	if (binary->width != sizeof(int64_t) || NegatesBool(code, binary) || selectedNumbers(code, binary) || holdsObject(code, binary, binary->lhs) || holdsObject(code, binary, binary->rhs))
		return false;
	const auto rhs = constantOperand(code, binary, binary->rhs);
	switch (binary->op) {
	case Op::SDiv: return rhs && rhs != 0;
	case Op::Shl: return rhs && rhs > 1 && rhs < 64;
	case Op::LShr:
	case Op::AShr: return rhs && rhs >= 0 && rhs < 64;
	case Op::UDiv: return false;
	default: return true;
	}
}

}  // namespace

bool MayMakeSmi(const ILInstr* il) {
	const auto* binary = il->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(il) : nullptr;
	return binary != nullptr && binary->op == Op::Shl && binary->rhs.kind == CompareInstr::Operand::Imm && binary->rhs.imm == dart::kSmiTagSize;
}

std::optional<SelectedSmi> SelectedSmiFrom(const FunctionInstructions& code, const ILInstr* il) {
	auto selected = selectedNumbers(code, il);
	if (!selected || selected->whereTrue % 2 != 0 || selected->whereFalse % 2 != 0)
		return std::nullopt;
	selected->whereTrue /= 2;
	selected->whereFalse /= 2;
	return selected;
}

bool NegatesBool(const FunctionInstructions& code, const BinaryOpInstr* binary) {
	if (!binary->mayNegateBool())
		return false;
	const auto* operand = code.ValueReadAt(binary->Start(), binary->lhs.reg);
	const ILInstr* definition = operand != nullptr ? code.DefinitionOf(operand) : nullptr;
	if (definition == nullptr)
		return true;
	switch (definition->Kind()) {
	case ILInstr::LoadInt32:
	case ILInstr::Unknown: return false;
	case ILInstr::LoadField: return static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize;
	case ILInstr::LoadArrayElement: return static_cast<const LoadArrayElementInstr*>(definition)->arrayOp.size == dart::kCompressedWordSize;
	default: return CalculatedInt(code, definition) == nullptr;
	}
}

SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il) {
	A64::Register dstReg;
	if (il->Kind() == ILInstr::UnaryOp && static_cast<const UnaryOpInstr*>(il)->width == sizeof(int64_t))
		dstReg = static_cast<const UnaryOpInstr*>(il)->dstReg;
	else if (il->Kind() == ILInstr::BinaryOp && isIntOperator(code, static_cast<const BinaryOpInstr*>(il)))
		dstReg = static_cast<const BinaryOpInstr*>(il)->dstReg;
	const auto result = code.Reaching().defOf.find({ il->Start(), (int)dstReg });
	return result != code.Reaching().defOf.end() ? result->second : nullptr;
}

bool HoldsUnboxedInt(const FunctionInstructions& code, SsaValue* value) {
	const auto isUnboxed = [&](const SsaValue* number) {
		const ILInstr* definition = code.DefinitionOf(number);
		return definition != nullptr && (definition->Kind() == ILInstr::LoadInt32 || CalculatedInt(code, definition) != nullptr);
	};
	const auto isReadUnboxed = [&](const SsaValue* number, const auto& read) {
		const ILInstr* reader = read.second == number ? code.InstructionAt(read.first.first) : nullptr;
		if (reader == nullptr)
			return false;
		switch (reader->Kind()) {
		case ILInstr::BoxInt64: return true;
		case ILInstr::BinaryOp:
			// A 32-bit shift can double a Smi, to index the arguments descriptor.
			return (MayMakeSmi(reader) && static_cast<const BinaryOpInstr*>(reader)->width == sizeof(int64_t)) || CalculatedInt(code, reader) != nullptr;
		case ILInstr::StoreField:
			return static_cast<const StoreFieldInstr*>(reader)->size > dart::kCompressedWordSize && read.first.second == (int)static_cast<const StoreFieldInstr*>(reader)->valReg;
		case ILInstr::Compare: return static_cast<const CompareInstr*>(reader)->width == sizeof(int64_t);
		case ILInstr::LoadArrayElement: return (int)static_cast<const LoadArrayElementInstr*>(reader)->arrReg != read.first.second;
		case ILInstr::StoreArrayElement: {
			const auto& index = static_cast<const StoreArrayElementInstr*>(reader)->idx;
			return index.kind == VarStorage::Register && (int)index.reg == read.first.second;
		}
		default: return CalculatedInt(code, reader) != nullptr;
		}
	};
	// A value that depends on the path is unboxed when what it can be, or what it is passed on to, is.
	const auto isAnyUnboxed = [&](const auto& nextOf) {
		std::vector<SsaValue*> numbers{ value };
		for (size_t i = 0; i < numbers.size(); ++i) {
			if (isUnboxed(numbers[i]) || std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) { return isReadUnboxed(numbers[i], read); }))
				return true;
			for (SsaValue* next : nextOf(numbers[i]))
				if (std::ranges::count(numbers, next) == 0)
					numbers.push_back(next);
		}
		return false;
	};
	const auto valuesOnEachPath = [](const SsaValue* number) {
		std::vector<SsaValue*> assigned;
		if (number->kind == SsaValue::Phi)
			std::ranges::transform(number->operands, std::back_inserter(assigned), finalReplacement);
		return assigned;
	};
	const auto joinedValuesSetTo = [](const SsaValue* number) {
		auto joined = number->users;
		std::erase_if(joined, [](const SsaValue* user) { return user->kind != SsaValue::Phi || user->replacedBy != nullptr; });
		return joined;
	};
	return isAnyUnboxed(valuesOnEachPath) || isAnyUnboxed(joinedValuesSetTo);
}

bool HoldsObject(const FunctionInstructions& code, const SsaValue* value) {
	return std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) {
		const ILInstr* reader = read.second == value ? code.InstructionAt(read.first.first) : nullptr;
		if (reader == nullptr)
			return false;
		const auto isReadFrom = [&](A64::Register reg) { return read.first.second == (int)reg; };
		switch (reader->Kind()) {
		case ILInstr::LoadInt32:
		case ILInstr::LoadClassId:
		case ILInstr::InstanceOf:
			return true;
		case ILInstr::LoadField: return isReadFrom(static_cast<const LoadFieldInstr*>(reader)->objReg);
		case ILInstr::StoreField: {
			auto* store = static_cast<const StoreFieldInstr*>(reader);
			// In typed data, 32 bits can be part of an unboxed int, so only values stored in a call's result count.
			const SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
			const ILInstr* call = object != nullptr ? code.DefinitionOf(object) : nullptr;
			return isReadFrom(store->objReg) || (store->size == dart::kCompressedWordSize && call != nullptr && call->Kind() == ILInstr::Call);
		}
		case ILInstr::Compare: return static_cast<const CompareInstr*>(reader)->rhs.IsNull();
		default: return false;
		}
	});
}

SsaValue* MapOrSetWithLengthFrom(const FunctionInstructions& code, const ILInstr* il) {
	const auto* subtraction = il->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(il) : nullptr;
	if (subtraction == nullptr || subtraction->op != Op::Sub || subtraction->rhs.kind != CompareInstr::Operand::Reg)
		return nullptr;
	const auto definitionOf = [&](const ILInstr* reader, A64::Register reg) {
		const SsaValue* value = code.ValueReadAt(reader->Start(), reg);
		return value != nullptr ? code.DefinitionOf(value) : nullptr;
	};
	const auto objectWithSmi = [&](ILInstr* unboxing, intptr_t offset) -> SsaValue* {
		const auto* smi = unboxing != nullptr && unboxing->Kind() == ILInstr::LoadInt32 ? definitionOf(unboxing, static_cast<const LoadInt32Instr*>(unboxing)->srcObjReg) : nullptr;
		const auto* load = smi != nullptr && smi->Kind() == ILInstr::LoadField ? static_cast<const LoadFieldInstr*>(smi) : nullptr;
		return load != nullptr && load->isKnownSmi && (int32_t)load->offset + dart::kHeapObjectTag == offset ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	};
	SsaValue* object = objectWithSmi(definitionOf(subtraction, subtraction->rhs.reg), dart::LinkedHashBase::deleted_keys_offset());
	ILInstr* usedData = definitionOf(subtraction, subtraction->lhs.reg);
	if (const auto* half = usedData != nullptr && usedData->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(usedData) : nullptr; half != nullptr && half->op == Op::AShr && code.ImmediateReadAt(half->Start(), half->rhs) == 1)
		usedData = definitionOf(half, half->lhs.reg);
	return object != nullptr && object == objectWithSmi(usedData, dart::LinkedHashBase::used_data_offset()) ? object : nullptr;
}

std::string VariableNameForIntCalculation(const FunctionInstructions& code, const ILInstr* il) {
	if (MapOrSetWithLengthFrom(code, il) != nullptr)
		return "length";
	if (il->Kind() == ILInstr::UnaryOp)
		return static_cast<const UnaryOpInstr*>(il)->op == UnaryOpInstr::Op::Neg ? "negated" : "bits";
	switch (static_cast<const BinaryOpInstr*>(il)->op) {
	case Op::Add: return "sum";
	case Op::Sub: return "difference";
	case Op::Mul: return "product";
	case Op::SDiv: return "quotient";
	default: return "bits";
	}
}

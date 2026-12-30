#include "pch.h"
#include "IntCalculation.h"
#include "DartStub.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <algorithm>
#include <functional>
#include <optional>
#include <ranges>
#include <vector>

namespace {

using Op = BinaryOpInstr::Op;

const SsaValue* valueOf(const FunctionInstructions& code, const ILInstr* il, const CompareInstr::Operand& operand) {
	return operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(il->Start(), operand.reg) : nullptr;
}

std::optional<int64_t> constantOperand(const FunctionInstructions& code, const ILInstr* il, const CompareInstr::Operand& operand) {
	const SsaValue* value = valueOf(code, il, operand);
	ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && definition->Kind() == ILInstr::LoadValue ? Immediate(definition->GetRegisterLoad().value) : code.ImmediateReadAt(il->Start(), operand);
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
	const auto operand = binary != nullptr ? code.ImmediateReadAt(il->Start(), binary->rhs) : std::nullopt;
	if (!operand)
		return std::nullopt;
	const SsaValue* value = code.ValueReadAt(il->Start(), binary->lhs.reg);
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	auto selected = definition != nullptr ? selectedNumbers(code, definition) : std::nullopt;
	if (!selected)
		return std::nullopt;
	for (int64_t* number : { &selected->whereTrue, &selected->whereFalse })
		switch (binary->op) {
		case Op::Shl: *number <<= *operand; break;
		case Op::And: *number &= *operand; break;
		case Op::Add: *number += *operand; break;
		case Op::Sub: *number -= *operand; break;
		default: return std::nullopt;
		}
	selected->instructionAddrs.insert(il->Start());
	return selected;
}

bool isIntOperator(const FunctionInstructions& code, const BinaryOpInstr* binary) {
	const SsaValue* lhsValue = valueOf(code, binary, binary->lhs);
	const SsaValue* rhsValue = valueOf(code, binary, binary->rhs);
	if (NegatesBool(code, binary) || selectedNumbers(code, binary) || IsSetAsObject(code, lhsValue) || IsSetAsObject(code, rhsValue))
		return false;
	const auto rhs = constantOperand(code, binary, binary->rhs);
	const bool is64Bit = binary->width == sizeof(int64_t);
	// A 32-bit instruction can also calculate with small ints that are objects.
	if (!is64Bit && !IsSetAsUnboxedInt(code, lhsValue) && !IsSetAsUnboxedInt(code, rhsValue))
		return false;
	switch (binary->op) {
	case Op::SDiv: return is64Bit && rhs && rhs != 0;
	case Op::Shl: return rhs && rhs > 1 && rhs < 8 * binary->width;
	case Op::AShr: return is64Bit && rhs && rhs >= 0 && rhs < 64;
	case Op::LShr: return rhs && rhs >= 0 && rhs < 8 * binary->width;
	case Op::UDiv: return false;
	default: return true;
	}
}

}  // namespace

bool CanBeTaggedSmi(int64_t immediate) {
	return immediate % 2 == 0 && dart::Smi::IsValid(immediate >> dart::kSmiTagSize);
}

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

bool IsSetAsUnboxedInt(const FunctionInstructions& code, const SsaValue* value) {
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && (definition->Kind() == ILInstr::LoadInt32 || CalculatedInt(code, definition) != nullptr
		|| (definition->Kind() == ILInstr::LoadArrayElement && static_cast<const LoadArrayElementInstr*>(definition)->arrayOp.size != dart::kCompressedWordSize));
}

bool IsSetAsObject(const FunctionInstructions& code, const SsaValue* value) {
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && (definition->Kind() == ILInstr::BoxInt64 || definition->Kind() == ILInstr::LoadStaticField
		|| (definition->Kind() == ILInstr::LoadField && static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize));
}

bool MayBeBool(const FunctionInstructions& code, const SsaValue* value) {
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr)
		return true;
	switch (definition->Kind()) {
	case ILInstr::LoadInt32: return false;
	case ILInstr::Unknown: return static_cast<const UnknownInstr*>(definition)->machineInstr.id == ARM64_INS_LDR;
	case ILInstr::LoadField: return static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize;
	case ILInstr::LoadArrayElement: return static_cast<const LoadArrayElementInstr*>(definition)->arrayOp.size == dart::kCompressedWordSize;
	case ILInstr::BinaryOp: return static_cast<const BinaryOpInstr*>(definition)->mayNegateBool();
	default: return CalculatedInt(code, definition) == nullptr;
	}
}

bool NegatesBool(const FunctionInstructions& code, const BinaryOpInstr* binary) {
	if (!binary->mayNegateBool())
		return false;
	SsaValue* operand = code.ValueReadAt(binary->Start(), binary->lhs.reg);
	return operand == nullptr || std::ranges::all_of(PossibleValuesOf({ operand }), [&](const SsaValue* possible) { return MayBeBool(code, possible); });
}

static bool isReadFromSignedIntList(const FunctionInstructions& code, const SsaValue* value) {
	const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
	return definition != nullptr && definition->Kind() == ILInstr::LoadArrayElement && static_cast<const LoadArrayElementInstr*>(definition)->arrayOp.arrType == ArrayOp::TypedSigned;
}

static bool isOnlyStoredIn32Bits(const FunctionInstructions& code, const SsaValue* value) {
	const auto& reaching = code.Reaching();
	const auto isValue = [&](const auto& read) { return read.second == value; };
	if (std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0 || std::ranges::any_of(reaching.registerAtCall, isValue) || std::ranges::any_of(reaching.returnOf, isValue))
		return false;
	return std::ranges::all_of(reaching.useOf | std::views::filter(isValue), [&](const auto& read) {
		const auto* store = code.InstructionOfKindAt<StoreArrayElementInstr>(read.first.first, ILInstr::StoreArrayElement);
		return store != nullptr && read.first.second == (int)store->valReg && store->arrayOp.size == sizeof(int32_t);
	});
}

SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il) {
	A64::Register dstReg;
	const auto* unary = il->Kind() == ILInstr::UnaryOp ? static_cast<const UnaryOpInstr*>(il) : nullptr;
	if (unary != nullptr && unary->width == sizeof(int64_t))
		dstReg = unary->dstReg;
	else if (il->Kind() == ILInstr::BinaryOp && isIntOperator(code, static_cast<const BinaryOpInstr*>(il)))
		dstReg = static_cast<const BinaryOpInstr*>(il)->dstReg;
	const auto result = code.Reaching().defOf.find({ il->Start(), (int)dstReg });
	if (result == code.Reaching().defOf.end())
		return nullptr;
	const bool needsSignExtension = unary != nullptr && unary->op == UnaryOpInstr::Op::SignExtendInt32
		&& !isReadFromSignedIntList(code, code.ValueReadAt(il->Start(), unary->srcReg)) && !isOnlyStoredIn32Bits(code, result->second);
	return needsSignExtension ? nullptr : result->second;
}

namespace {

// Phis join the values of several paths: this checks the value, what it can be, and the phis that it goes into.
bool anyJoinedValue(SsaValue* value, const std::function<bool(SsaValue*)>& predicate) {
	std::vector<SsaValue*> valueAndPhis{ value };
	for (size_t i = 0; i < valueAndPhis.size(); ++i)
		for (SsaValue* user : valueAndPhis[i]->users)
			if (user->kind == SsaValue::Phi && user->replacedBy == nullptr && std::ranges::count(valueAndPhis, user) == 0)
				valueAndPhis.push_back(user);
	return std::ranges::any_of(PossibleValuesOf({ value }), predicate) || std::ranges::any_of(valueAndPhis, predicate);
}

bool joinsConstantWhere(const FunctionInstructions& code, SsaValue* value, const std::function<bool(const VarValue*)>& predicate) {
	// A register's value from before a branch is also joined when nothing reads it afterwards.
	const bool isReadPhi = value->kind == SsaValue::Phi && std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) { return read.second == value; });
	return isReadPhi && std::ranges::any_of(PossibleValuesOf({ value }), [&](const SsaValue* possible) {
		const auto* constant = code.LoadedConstant(possible);
		return constant != nullptr && predicate(constant);
	});
}

bool readsObject(const FunctionInstructions& code, const std::pair<uint64_t, int>& read) {
	ILInstr* reader = code.InstructionAt(read.first);
	if (reader == nullptr)
		return false;
	const auto isReadFrom = [&](A64::Register reg) { return read.second == (int)reg; };
	switch (reader->Kind()) {
	case ILInstr::InstanceOf:
	case ILInstr::JumpThroughTable:
	case ILInstr::LoadClassId:
	case ILInstr::LoadInt32:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::StoreStaticField:
	case ILInstr::TestType:
		return true;
	case ILInstr::LoadField: return isReadFrom(static_cast<const LoadFieldInstr*>(reader)->objReg);
	case ILInstr::StoreField: return isReadFrom(static_cast<const StoreFieldInstr*>(reader)->objReg) || code.StoresObject(*static_cast<const StoreFieldInstr*>(reader));
	case ILInstr::LoadArrayElement: return static_cast<const LoadArrayElementInstr*>(reader)->arrayOp.hasSmiIndex;
	case ILInstr::StoreArrayElement: {
		auto* store = static_cast<const StoreArrayElementInstr*>(reader);
		return (isReadFrom(store->valReg) && store->arrayOp.arrType == ArrayOp::List) || (store->arrayOp.hasSmiIndex && isReadFrom(store->idx.reg));
	}
	case ILInstr::MoveArgument:
		return std::ranges::any_of(code.Reaching().stackArgumentAtCall, [&](const auto& argument) {
			const auto callKind = code.InstructionAt(argument.first.first)->Kind();
			return argument.second == read && (callKind == ILInstr::ClosureCall || callKind == ILInstr::DynamicCall);
		});
	case ILInstr::Call: {
		auto* callee = static_cast<CallInstr*>(reader)->GetFunction();
		return callee != nullptr && callee->IsStub() && callee->AsStub()->TakesObjectIn(A64::Register::Value(read.second));
	}
	case ILInstr::Int64ToDouble: return static_cast<const Int64ToDoubleInstr*>(reader)->isFromSmi;
	case ILInstr::Compare: {
		const auto* compare = static_cast<const CompareInstr*>(reader);
		const SsaValue* value = code.ValueReadAt(read.first, A64::Register::Value(read.second));
		const ILInstr* definition = value != nullptr ? code.DefinitionOf(value) : nullptr;
		// A 64-bit calculation has an unboxed int as result, unless its last step makes that a Smi.
		const bool isMadeSmi = definition != nullptr && MayMakeSmi(definition) && static_cast<const BinaryOpInstr*>(definition)->width == sizeof(int64_t);
		return compare->rhs.IsNull() || compare->op == CompareInstr::Op::CompareNullableInts || compare->op == CompareInstr::Op::Identical || (isMadeSmi && compare->width != sizeof(int64_t));
	}
	default: return false;
	}
}

}  // namespace

bool HoldsUnboxedInt(const FunctionInstructions& code, SsaValue* value, bool ignoresBoolTests) {
	const auto isReadUnboxed = [&](const SsaValue* number, const auto& read) {
		const ILInstr* reader = read.second == number ? code.InstructionAt(read.first.first) : nullptr;
		if (reader == nullptr)
			return false;
		switch (reader->Kind()) {
		case ILInstr::BoxInt64: return true;
		case ILInstr::BinaryOp:
			// A 32-bit shift can double a Smi, to index the arguments descriptor.
			return (MayMakeSmi(reader) && static_cast<const BinaryOpInstr*>(reader)->width == sizeof(int64_t)) || CalculatedInt(code, reader) != nullptr;
		case ILInstr::StoreField: {
			const auto* store = static_cast<const StoreFieldInstr*>(reader);
			const auto* object = code.ValueReadAt(store->Start(), store->objReg);
			return (store->size > dart::kCompressedWordSize || (object != nullptr && code.IsReadFromUnboxedField(object))) && read.first.second == (int)store->valReg;
		}
		case ILInstr::Compare: {
			const auto* compare = static_cast<const CompareInstr*>(reader);
			const bool testsBool = compare->op == CompareInstr::Op::Tst && compare->rhs.kind == CompareInstr::Operand::Imm && compare->rhs.imm == dart::kBoolValueMask;
			return compare->width == sizeof(int64_t) && !(ignoresBoolTests && testsBool);
		}
		case ILInstr::LoadArrayElement: {
			const auto* load = static_cast<const LoadArrayElementInstr*>(reader);
			return (int)load->arrReg != read.first.second && !load->arrayOp.hasSmiIndex;
		}
		case ILInstr::StoreArrayElement: {
			const auto* store = static_cast<const StoreArrayElementInstr*>(reader);
			const bool storesUnboxed = store->arrayOp.arrType != ArrayOp::List && store->arrayOp.arrType != ArrayOp::Unknown;
			return (storesUnboxed && (int)store->valReg == read.first.second) || (store->idx.kind == VarStorage::Register && (int)store->idx.reg == read.first.second && !store->arrayOp.hasSmiIndex);
		}
		default: return CalculatedInt(code, reader) != nullptr;
		}
	};
	return anyJoinedValue(value, [&](SsaValue* number) {
		return IsSetAsUnboxedInt(code, number) || joinsConstantWhere(code, number, [](const VarValue* constant) { return Immediate(constant).value_or(0) % 2 != 0; }) || std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) { return isReadUnboxed(number, read); });
	});
}

bool HoldsObject(const FunctionInstructions& code, SsaValue* value) {
	return anyJoinedValue(value, [&](SsaValue* number) {
		return joinsConstantWhere(code, number, [](const VarValue* constant) { return !Immediate(constant); }) || std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) { return read.second == number && readsObject(code, read.first); });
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

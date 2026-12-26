#include "pch.h"
#include "Uint32Calculations.h"
#include "FunctionInstructions.h"
#include "IntCalculation.h"
#include "il.h"
#include <algorithm>
#include <bit>
#include <ranges>

namespace {

using Op = BinaryOpInstr::Op;

constexpr uint64_t kHighestUint32 = UINT32_MAX;

}  // namespace

bool Uint32Calculations::FitsIn32Bits(const SsaValue* value) const {
	const auto highest = highestInt(value);
	return highest && *highest <= kHighestUint32;
}

bool Uint32Calculations::NeedsMask(const BinaryOpInstr* calculation) const {
	const auto* result = CalculatedInt(code, calculation);
	if (result == nullptr || (calculation->width != sizeof(uint32_t) && !OnlyClearsHigherBits(calculation)))
		return false;
	const auto highest = highestIntWithoutMask(calculation);
	return !(highest && *highest <= kHighestUint32) && !usesOnlyLowest32Bits(result);
}

bool Uint32Calculations::OnlyClearsHigherBits(const BinaryOpInstr* calculation) const {
	return calculation->op == Op::And && calculation->rhs.kind == CompareInstr::Operand::Imm && calculation->rhs.imm == kHighestUint32 && CalculatedInt(code, calculation) != nullptr;
}

std::optional<uint64_t> Uint32Calculations::highestInt(const SsaValue* value) const {
	const auto [known, isNew] = knownHighestInts.try_emplace(value);
	if (isNew) {
		const auto highest = calculateHighestInt(value);
		knownHighestInts[value] = highest;
		return highest;
	}
	return known->second;
}

std::optional<uint64_t> Uint32Calculations::calculateHighestInt(const SsaValue* value) const {
	if (const auto number = Immediate(code.LoadedConstant(value)))
		return number >= 0 ? std::optional<uint64_t>(*number) : std::nullopt;
	const ILInstr* definition = code.DefinitionOf(value);
	if (definition == nullptr)
		return std::nullopt;
	if (definition->Kind() == ILInstr::LoadArrayElement) {
		const auto& arrayOp = static_cast<const LoadArrayElementInstr*>(definition)->arrayOp;
		return arrayOp.arrType != ArrayOp::TypedSigned && arrayOp.size <= sizeof(uint32_t) ? std::optional((uint64_t{ 1 } << (8 * arrayOp.size)) - 1) : std::nullopt;
	}
	if (definition->Kind() != ILInstr::BinaryOp || CalculatedInt(code, definition) == nullptr)
		return std::nullopt;
	const auto* calculation = static_cast<const BinaryOpInstr*>(definition);
	return NeedsMask(calculation) ? kHighestUint32 : highestIntWithoutMask(calculation);
}

std::optional<uint64_t> Uint32Calculations::highestIntWithoutMask(const BinaryOpInstr* calculation) const {
	const auto highestOf = [&](const CompareInstr::Operand& operand) -> std::optional<uint64_t> {
		const auto* value = operand.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(calculation->Start(), operand.reg) : nullptr;
		if (value != nullptr)
			return highestInt(value);
		const auto number = code.ImmediateReadAt(calculation->Start(), operand);
		return number && number >= 0 ? std::optional<uint64_t>(*number) : std::nullopt;
	};
	const auto lhs = highestOf(calculation->lhs);
	if (OnlyClearsHigherBits(calculation))
		return lhs;
	const auto rhs = highestOf(calculation->rhs);
	if (calculation->op == Op::And)
		return lhs && rhs ? std::min(*lhs, *rhs) : lhs ? lhs : rhs;
	if (calculation->op == Op::LShr && calculation->width == sizeof(uint32_t) && rhs)
		return (lhs && *lhs <= kHighestUint32 ? *lhs : kHighestUint32) >> *rhs;
	if (!lhs || !rhs || *lhs > kHighestUint32 || *rhs > kHighestUint32)
		return std::nullopt;
	switch (calculation->op) {
	case Op::Or:
	case Op::Xor: return std::bit_ceil(std::max(*lhs, *rhs) + 1) - 1;
	case Op::Add: return *lhs + *rhs;
	case Op::Mul: return *lhs * *rhs <= INT64_MAX ? std::optional(*lhs * *rhs) : std::nullopt;
	case Op::Shl: return *rhs < 32 ? std::optional(*lhs << *rhs) : std::nullopt;
	case Op::LShr:
	case Op::AShr: return *lhs >> *rhs;
	default: return std::nullopt;
	}
}

bool Uint32Calculations::usesOnlyLowest32Bits(const SsaValue* value) const {
	if (std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0)
		return false;
	const auto isValue = [&](const auto& read) { return read.second == value; };
	if (std::ranges::any_of(code.Reaching().registerAtCall, isValue) || std::ranges::any_of(code.Reaching().returnOf, isValue))
		return false;
	return std::ranges::all_of(code.Reaching().useOf | std::views::filter(isValue), [&](const auto& read) {
		if (const auto* store = code.InstructionOfKindAt<StoreArrayElementInstr>(read.first.first, ILInstr::StoreArrayElement); store != nullptr)
			return read.first.second == (int)store->valReg && store->arrayOp.size <= sizeof(uint32_t);
		const auto* reader = code.InstructionOfKindAt<BinaryOpInstr>(read.first.first, ILInstr::BinaryOp);
		const auto* result = reader != nullptr ? CalculatedInt(code, reader) : nullptr;
		if (result == nullptr)
			return false;
		const auto mask = reader->op == Op::And ? code.ImmediateReadAt(reader->Start(), reader->rhs) : std::nullopt;
		const bool shiftsRight = reader->op == Op::LShr || reader->op == Op::AShr || reader->op == Op::SDiv;
		return (mask && mask >= 0 && *mask <= kHighestUint32) || (!shiftsRight && (reader->width == sizeof(uint32_t) || usesOnlyLowest32Bits(result)));
	});
}

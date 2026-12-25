#include "pch.h"
#include "IntCalculation.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <optional>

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
	return definition != nullptr && (definition->Kind() == ILInstr::BoxInt64
		|| (definition->Kind() == ILInstr::LoadField && static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize));
}

bool isIntOperator(const FunctionInstructions& code, const BinaryOpInstr* binary) {
	if (binary->width != sizeof(int64_t) || binary->mayNegateBool() || holdsObject(code, binary, binary->lhs) || holdsObject(code, binary, binary->rhs))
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

SsaValue* CalculatedInt(const FunctionInstructions& code, const ILInstr* il) {
	A64::Register dstReg;
	if (il->Kind() == ILInstr::UnaryOp && static_cast<const UnaryOpInstr*>(il)->width == sizeof(int64_t))
		dstReg = static_cast<const UnaryOpInstr*>(il)->dstReg;
	else if (il->Kind() == ILInstr::BinaryOp && isIntOperator(code, static_cast<const BinaryOpInstr*>(il)))
		dstReg = static_cast<const BinaryOpInstr*>(il)->dstReg;
	const auto result = code.Reaching().defOf.find({ il->Start(), (int)dstReg });
	return result != code.Reaching().defOf.end() ? result->second : nullptr;
}

std::string VariableNameForIntCalculation(const ILInstr* il) {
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

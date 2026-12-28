#include "pch.h"
#include "DoubleWriter.h"
#include "AsmWriter.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "Ssa.h"
#include "ValueTypes.h"
#include <algorithm>
#include <format>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

bool IsPartOfDoubleExpression(const FunctionInstructions& code, ILInstr* il) {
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

std::optional<Expression> DoubleWriter::DoubleExpression(SsaValue* value, Consumed& consumed) {
	if (auto* store = code.StoreInBoxedDouble(value)) {
		consumed.instructions.insert({ value->defAddr, store->Start() });
		return writeObject(store->Start(), store->valReg, consumed);
	}
	ILInstr* il = code.DefinitionOf(value);
	const auto operand = [&](A64::Register reg) { return writeObject(il->Start(), reg, consumed); };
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
		if (types.UnboxesDouble(*load))
			written = writeObject(load->Start(), load->objReg, consumed);
		break;
	}
	default:
		break;
	}
	if (written)
		consumed.instructions.insert(il->Start());
	return written;
}

// Returns the int that the double was converted from, or else the double. A body mixed with assembly shows every conversion.
std::optional<Expression> DoubleWriter::numberBeforeConversion(uint64_t addr, A64::Register reg, Consumed& consumed) {
	const SsaValue* value = shown.textOf == nullptr ? code.ValueReadAt(addr, reg) : nullptr;
	const auto* convert = value != nullptr && value->kind == SsaValue::Def ? code.InstructionOfKindAt<Int64ToDoubleInstr>(value->defAddr, ILInstr::Int64ToDouble) : nullptr;
	return convert != nullptr ? writeObject(convert->Start(), convert->srcReg, consumed) : writeObject(addr, reg, consumed);
}

// Dart defines `x.round()` as `x.roundToDouble().toInt()`.
std::optional<Expression> DoubleWriter::convertedToInt(const DoubleToIntInstr& convert, Consumed& consumed) {
	SsaValue* number = code.ValueReadAt(convert.Start(), convert.srcReg);
	auto* rounding = number != nullptr && number->kind == SsaValue::Def ? code.InstructionOfKindAt<CallMathFunctionInstr>(number->defAddr, ILInstr::CallMathFunction) : nullptr;
	const bool isRound = rounding != nullptr && rounding->function.name == "roundToDouble" && convert.method == "toInt" && order.IsReadOnce(number) && !shown.addrs.contains(rounding->Start());
	if (isRound)
		consumed.instructions.insert(rounding->Start());
	const auto converted = isRound ? writeObject(rounding->Start(), rounding->argumentRegs[0], consumed) : writeObject(convert.Start(), convert.srcReg, consumed);
	return converted ? std::optional(Expression{ operandText(*converted, kPrimaryPrecedence) + "." + (isRound ? "round" : convert.method) + "()", kPrimaryPrecedence }) : std::nullopt;
}

std::optional<Expression> DoubleWriter::mathCall(const CallMathFunctionInstr& call, Consumed& consumed) {
	const auto& function = call.function;
	std::vector<Expression> arguments;
	for (const auto reg : call.argumentRegs) {
		const bool isReceiver = function.kind != MathFunction::Kind::TopLevel && arguments.empty();
		auto argument = function.needsDoubleArguments || isReceiver ? writeObject(call.Start(), reg, consumed) : numberBeforeConversion(call.Start(), reg, consumed);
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
std::optional<Condition> DoubleWriter::ConditionOfDoubles(CompareDoubleInstr* compare, arm64_cc cc, Consumed& consumed) {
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
	const auto text = code.LoadedConstant(code.ValueReadAt(compare->Start(), compare->lhsReg)) != nullptr
		? operandText(*rhs, precedence) + " " + opWithSwappedOperands + " " + operandText(*lhs, precedence)
		: operandText(*lhs, precedence) + " " + op + " " + operandText(*rhs, precedence);
	const Condition ordered{ text, op == "==" ? operandText(*lhs, precedence) + " != " + operandText(*rhs, precedence) : "!(" + text + ")" };
	return isNegated ? ordered.Negated() : ordered;
}

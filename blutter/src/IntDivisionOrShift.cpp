#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

using Op = BinaryOpInstr::Op;

constexpr int64_t kHighestShiftCount = 63;

class IntDivisionOrShift : public Operation {
public:
	IntDivisionOrShift(const FunctionInstructions& code, const BinaryOpInstr* calculation, std::string dartOperator, const std::set<uint64_t>& instructionAddrs, uint64_t statementAddr, SsaValue* result)
		: Operation(instructionAddrs, statementAddr, result, dartOperator == "~/" ? "quotient" : dartOperator == "%" ? "remainder" : "bits"),
		code(code), calculation(calculation), dartOperator(std::move(dartOperator)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto lhs = operand(calculation->lhs.reg, writeValue, consumed);
		const auto rhs = lhs ? operand(calculation->rhs.reg, writeValue, consumed) : std::nullopt;
		if (!rhs)
			return std::nullopt;
		const int precedence = callPrecedence(dartOperator);
		return DartCall{ .text = operandText(*lhs, precedence) + " " + dartOperator + " " + operandText(*rhs, precedence + 1), .precedence = precedence };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto reg : { calculation->lhs.reg, calculation->rhs.reg })
			if (SsaValue* value = code.ValueReadAt(calculation->Start(), reg); value != nullptr && !constantIn(reg))
				values.push_back(value);
		return values;
	}

private:
	const FunctionInstructions& code;
	const BinaryOpInstr* calculation;
	std::string dartOperator;

	std::optional<int64_t> constantIn(A64::Register reg) const {
		const SsaValue* value = code.ValueReadAt(calculation->Start(), reg);
		return Immediate(value != nullptr ? code.LoadedConstant(value) : code.ConstantReadAt(calculation->Start(), reg));
	}

	std::optional<Expression> operand(A64::Register reg, const ValueWriter& writeValue, Consumed& consumed) const {
		const auto constant = constantIn(reg);
		return constant ? literal(std::to_string(*constant)) : writeValue(calculation->Start(), reg, consumed);
	}
};

class IntDivisionOrShiftFinder {
public:
	IntDivisionOrShiftFinder(const FunctionInstructions& code, const BinaryOpInstr* calculation)
		: code(code), blocks(code.Cfg().Blocks()), calculation(calculation), block(code.BlockOf(calculation->Start())),
		rhs(calculation->rhs.kind == CompareInstr::Operand::Reg ? code.ValueReadAt(calculation->Start(), calculation->rhs.reg) : nullptr), addrs{ calculation->Start() } {}

	std::unique_ptr<Operation> Find() {
		if (rhs == nullptr || calculation->width != sizeof(int64_t))
			return nullptr;
		switch (calculation->op) {
		case Op::SDiv: return division();
		case Op::Shl: return shift("<<");
		case Op::AShr: return shift(">>");
		case Op::LShr: return shift(">>>");
		default: return nullptr;
		}
	}

private:
	const FunctionInstructions& code;
	const std::vector<CfgBlock>& blocks;
	const BinaryOpInstr* calculation;
	int block;
	SsaValue* rhs;
	std::set<uint64_t> addrs;

	std::unique_ptr<Operation> division() {
		const auto* check = branchJustBefore();
		if (check != nullptr && check->form == ConditionalBranchInstr::Form::Cbz && code.ValueReadAt(check->Start(), check->reg) == rhs && addThrowIn(code.BlockOf(check->trueTarget), "IntegerDivisionByZeroException"))
			addrs.insert(check->Start());
		const uint64_t statementAddr = *addrs.begin();
		if (SsaValue* modulo = moduloAfterDivision())
			return operation("%", statementAddr, modulo);
		if (code.LoadedConstant(rhs) != nullptr)
			return nullptr;
		return operation("~/", statementAddr, calculatedValue());
	}

	// `%` never gives a negative result, so the code adds the absolute value of the divisor to a negative remainder.
	SsaValue* moduloAfterDivision() {
		const auto instructions = code.InstructionsBetween(calculation->End(), code.Cfg().BlockEnd(block));
		if (instructions.size() != 3 || instructions[0]->Kind() != ILInstr::Unknown || static_cast<const UnknownInstr*>(instructions[0].get())->machineInstr.id != ARM64_INS_MSUB)
			return nullptr;
		const auto* branch = branchAtEndOf(block);
		const auto* compare = branch != nullptr ? code.CompareReadBy(branch) : nullptr;
		if (compare == nullptr || compare != instructions[1].get() || branch->cc != ARM64_CC_LT)
			return nullptr;
		const int adjustingBlock = code.BlockOf(branch->trueTarget);
		SsaValue* modulo = valueJoinedAfter(adjustingBlock, code.ValueReadAt(compare->Start(), compare->lhs.reg));
		if (modulo == nullptr)
			return nullptr;
		addAll(instructions);
		addAll(code.InstructionsIn(adjustingBlock));
		return modulo;
	}

	// The processor only looks at the lowest 6 bits of the count, where Dart shifts everything out when the count is higher than 63.
	std::unique_ptr<Operation> shift(const std::string& dartOperator) {
		const auto* check = branchJustBefore();
		const auto* compare = check != nullptr && check->form == ConditionalBranchInstr::Form::Flags && check->cc == ARM64_CC_HI ? code.CompareReadBy(check) : nullptr;
		if (compare == nullptr || code.ValueReadAt(compare->Start(), compare->lhs.reg) != rhs || code.ImmediateReadAt(compare->Start(), compare->rhs) != kHighestShiftCount)
			return nullptr;
		const int slowBlock = code.BlockOf(check->trueTarget);
		const auto* signTest = branchAtEndOf(slowBlock);
		if (signTest == nullptr || signTest->Start() != blocks[slowBlock].startAddr || signTest->form != ConditionalBranchInstr::Form::Tbnz || code.ValueReadAt(signTest->Start(), signTest->reg) != rhs)
			return nullptr;
		const int highCountBlock = code.BlockOf(signTest->falseTarget);
		SsaValue* shifted = valueJoinedAfter(highCountBlock, calculatedValue());
		if (shifted == nullptr || !addThrowIn(code.BlockOf(signTest->trueTarget), "ArgumentErrorUnboxedInt64"))
			return nullptr;
		addrs.insert({ compare->Start(), check->Start(), signTest->Start() });
		addAll(code.InstructionsIn(highCountBlock));
		return operation(dartOperator, compare->Start(), shifted);
	}

	std::unique_ptr<Operation> operation(const std::string& dartOperator, uint64_t statementAddr, SsaValue* result) const {
		return std::make_unique<IntDivisionOrShift>(code, calculation, dartOperator, addrs, statementAddr, result);
	}

	SsaValue* calculatedValue() const {
		return code.Reaching().defOf.at({ calculation->Start(), (int)calculation->dstReg });
	}

	const ConditionalBranchInstr* branchAtEndOf(int branchingBlock) const {
		return code.InstructionOfKindAt<ConditionalBranchInstr>(code.InstructionsIn(branchingBlock).back()->Start(), ILInstr::ConditionalBranch);
	}

	const ConditionalBranchInstr* branchJustBefore() const {
		const auto preds = code.Cfg().ReachablePreds(block);
		return preds.size() == 1 && blocks[block].startAddr == calculation->Start() ? branchAtEndOf(preds.front()) : nullptr;
	}

	bool addThrowIn(int throwingBlock, const std::string& runtimeEntry) {
		const auto instructions = code.InstructionsIn(throwingBlock);
		if (instructions.back()->Kind() != ILInstr::ThrowRuntimeError || static_cast<const ThrowRuntimeErrorInstr*>(instructions.back().get())->runtimeEntry != runtimeEntry)
			return false;
		addAll(instructions);
		return true;
	}

	void addAll(std::span<const std::unique_ptr<ILInstr>> instructions) {
		for (const auto& il : instructions)
			addrs.insert(il->Start());
	}

	// Returns what the code after both paths reads when one goes through the block and the other keeps `value`, or null.
	SsaValue* valueJoinedAfter(int otherBlock, const SsaValue* value) const {
		if (blocks[otherBlock].preds.size() != 1 || blocks[otherBlock].succs.size() != 1)
			return nullptr;
		const int joiningBlock = blocks[otherBlock].succs.front();
		const auto joined = std::ranges::find_if(value->users, [&](const SsaValue* user) { return user->replacedBy == nullptr && user->kind == SsaValue::Phi && user->block == joiningBlock; });
		return joined != value->users.end() && code.Cfg().ReachablePreds(joiningBlock).size() == 2 ? *joined : nullptr;
	}
};

}  // namespace

std::unique_ptr<Operation> FindIntDivisionOrShift(const FunctionInstructions& code, const BinaryOpInstr* calculation) {
	return IntDivisionOrShiftFinder(code, calculation).Find();
}

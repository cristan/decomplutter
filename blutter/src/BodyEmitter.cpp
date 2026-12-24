#include "pch.h"
#include "BodyEmitter.h"
#include "DartNames.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>
#include <utility>

namespace {

DartText returnStatement(const DartText& value) {
	return "return " + value + ";";
}

Condition comparison(const DartText& lhs, const std::string& op, const DartText& rhs) {
	static const std::unordered_map<std::string, std::string> opposite{
		{ "==", "!=" }, { "!=", "==" }, { "<", ">=" }, { ">=", "<" }, { ">", "<=" }, { "<=", ">" } };
	return { lhs + " " + op + " " + rhs, lhs + " " + opposite.at(op) + " " + rhs };
}

DartText callStatement(const DartCall& call) {
	return call.resultVariable ? "final " + *call.resultVariable + " = " + call.text + call.ifNullSuffix + ";" : call.text + ";";
}

}  // namespace

BodyEmitter::BodyEmitter(const FunctionInstructions& code, FnParams& params,
	bool isRecovered, bool isGenerativeConstructor, const DartNames& names,
	const std::map<uint64_t, DartCall>& callAt, const std::map<uint64_t, DartText>& storeAt, const std::unordered_map<int, uint64_t>& retAddrOfBlock,
	const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock, Consumed& consumed, FunctionValues& values, EmitterStats& stats)
	: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), il_insns(code.All()), reaching(code.Reaching()), params(params), isRecovered(isRecovered),
	isGenerativeConstructor(isGenerativeConstructor), names(names), callAt(callAt), storeAt(storeAt), retAddrOfBlock(retAddrOfBlock),
	computedReturnOfBlock(computedReturnOfBlock), consumed(consumed), values(values), stats(stats), immediatelyDominatedBlocks(blocks.size()) {
	for (const int block : cfg.PostOrder() | std::views::reverse)
		if (block != 0)
			immediatelyDominatedBlocks[cfg.Idom()[block]].push_back(block);
}

std::set<int> BodyEmitter::writeConditions() {
	std::set<int> unwritten;
	// A condition can read a joined value, which makes the branches that choose that value need an if statement too.
	for (size_t written = SIZE_MAX; written != conditionOfBlock.size(); ) {
		written = conditionOfBlock.size();
		addJoinedValuesOfAssignments();
		for (const int block : cfg.PostOrder()) {
			if (blocks[block].succs.size() != 2 || conditionOfBlock.contains(block) || !needsIfStatement(block))
				continue;
			if (const auto condition = blocks[block].branch ? takenCondition(block) : std::nullopt)
				conditionOfBlock.emplace(block, *condition);
			else
				unwritten.insert(block);
		}
	}
	return unwritten;
}

ILInstr* BodyEmitter::ConditionInstruction(int block) const {
	ILInstr* branch = nullptr;
	ILInstr* beforeBranch = nullptr;
	for (const auto& il : il_insns)
		if (il->Start() >= blocks[block].startAddr && il->Start() < cfg.BlockEnd(block))
			beforeBranch = std::exchange(branch, il.get());
	if (branch->Kind() != ILInstr::ConditionalBranch || static_cast<ConditionalBranchInstr*>(branch)->form != ConditionalBranchInstr::Form::Flags)
		return branch;
	if (blocks[block].branch->resolved)
		return lastCompareIn(block);
	const bool isUnmodeledCompare = beforeBranch != nullptr && beforeBranch->Kind() == ILInstr::Unknown;
	return isUnmodeledCompare ? beforeBranch : branch;
}

std::optional<std::vector<DartStatement>> BodyEmitter::Statements() {
	std::vector<DartStatement> statements;
	writeFrom(0, statements);
	return allReturnsWritten ? std::optional(std::move(statements)) : std::nullopt;
}

void BodyEmitter::addJoinedValuesOfAssignments() {
	std::set<SsaValue*> added;
	while (added.size() != consumed.joinedValues.size())
		for (SsaValue* value : std::vector(consumed.joinedValues.begin(), consumed.joinedValues.end()))
			if (added.insert(value).second)
				for (auto assignment : std::views::values(values.VariableOfJoinedValue(value).assignmentAfterBlock))
					consumed.merge(assignment.consumed);
}

// Returns the joined values that the function reads of the blocks for which the predicate holds, in the order of their variables' names.
std::vector<SsaValue*> BodyEmitter::joinedValuesWhere(const std::function<bool(int block)>& predicate) const {
	std::vector<SsaValue*> found;
	std::ranges::copy_if(consumed.joinedValues, std::back_inserter(found), [&](const SsaValue* value) { return predicate(value->block); });
	std::ranges::sort(found, {}, [&](SsaValue* value) { return values.VariableOfJoinedValue(value).name; });
	return found;
}

// Returns whether the branch that ends the block has to be written: its paths never meet, or a statement or joined value depends on it.
// That isn't the case for a branch that is part of an expression or of one instruction,
// such as the Smi test of an unboxing that skips its Mint load, or the slow path of an allocation.
bool BodyEmitter::needsIfStatement(int block) const {
	if (isConsumedBranch(block))
		return false;
	const int join = cfg.Ipdom()[block];
	if (join == -1)
		return true;
	const auto choosesJoinedValue = [&](int target) {
		return std::ranges::any_of(consumed.joinedValues, [&](const SsaValue* value) { return value->block == target; });
	};
	if (choosesJoinedValue(join))
		return true;
	std::set<int> visited{ join };
	for (std::vector<int> pending = blocks[block].succs; !pending.empty(); ) {
		const int between = pending.back();
		pending.pop_back();
		if (!visited.insert(between).second)
			continue;
		if (!statementsOf(between).empty() || choosesJoinedValue(between))
			return true;
		pending.insert(pending.end(), blocks[between].succs.begin(), blocks[between].succs.end());
	}
	return false;
}

bool BodyEmitter::isConsumedBranch(int block) const {
	return consumed.instructions.contains(cfg.BlockEnd(block) - dart::Instr::kInstrSize);
}

// Appends the code of the block and of those it dominates.
// A block that several paths reach is written after the statements that lead to it. Those get there by a `break`, or by simply ending.
void BodyEmitter::writeFrom(int block, std::vector<DartStatement>& out) {
	std::ranges::move(statementsOf(block), std::back_inserter(out));
	for (SsaValue* value : joinedValuesWhere([&](int join) { return cfg.Idom()[join] == block; }))
		out.push_back({ .kind = DartStatement::Simple, .text = std::format("{} {};", values.VariableOfJoinedValue(value).type, values.VariableOfJoinedValue(value).name) });
	const auto firstAfterBlock = out.size();
	writeReturnOrBranch(block, out);
	for (const int dominated : immediatelyDominatedBlocks[block]) {
		if (!isJoin(dominated))
			continue;
		const auto start = out.begin() + firstAfterBlock;
		auto leadingToJoin = WithLabelIfNeeded({ std::make_move_iterator(start), std::make_move_iterator(out.end()) }, dominated);
		out.erase(start, out.end());
		std::ranges::move(leadingToJoin, std::back_inserter(out));
		writeFrom(dominated, out);
	}
}

void BodyEmitter::writeReturnOrBranch(int block, std::vector<DartStatement>& out) {
	const auto& succs = blocks[block].succs;
	if (succs.empty()) {
		writeReturn(block, out);
		return;
	}
	if (succs.size() == 1) {
		writeJump(block, succs[0], out);
		return;
	}
	const int taken = succs[0];
	const int notTaken = succs[1];
	if (const auto condition = conditionOfBlock.find(block); condition != conditionOfBlock.end()) {
		// What runs when the branch isn't taken goes first, as that is the order in which the code lays them out.
		DartStatement ifStatement{ .kind = DartStatement::If, .condition = condition->second.opposite, .oppositeCondition = condition->second.text };
		writeJump(block, notTaken, ifStatement.body);
		writeJump(block, taken, ifStatement.elseBody);
		out.push_back(std::move(ifStatement));
		return;
	}
	// A null check branches to the code that throws, and a type check branches past its call.
	writeJump(block, isConsumedBranch(block) ? notTaken : cfg.Ipdom()[block], out);
}

void BodyEmitter::writeJump(int from, int to, std::vector<DartStatement>& out) {
	for (SsaValue* value : joinedValuesWhere([&](int join) { return join == to; })) {
		const auto& variable = values.VariableOfJoinedValue(value);
		out.push_back({ .kind = DartStatement::Simple, .text = variable.name + " = " + variable.assignmentAfterBlock.at(from).text + ";" });
	}
	if (isJoin(to))
		out.push_back({ .kind = DartStatement::Break, .block = to });
	else
		writeFrom(to, out);
}

std::vector<DartStatement> BodyEmitter::statementsOf(int block) const {
	const auto inBlock = [&](const auto& statementAt) {
		return std::ranges::subrange(statementAt.lower_bound(blocks[block].startAddr), statementAt.lower_bound(cfg.BlockEnd(block)));
	};
	std::map<uint64_t, DartText> textAt;
	for (const auto& [addr, call] : inBlock(callAt))
		textAt.emplace(addr, callStatement(call));
	for (const auto& [addr, store] : inBlock(storeAt))
		textAt.emplace(addr, store + ";");
	std::vector<DartStatement> statements;
	for (auto& text : std::views::values(textAt))
		statements.push_back({ .kind = DartStatement::Simple, .text = std::move(text) });
	return statements;
}

// Returns the condition under which the branch that ends the block is taken:
// a comparison of ints, a bool, whether an object is null, or whether two objects are the same. Returns nothing when it is something else or can't be written as Dart.
std::optional<Condition> BodyEmitter::takenCondition(int block) {
	const auto& condition = *blocks[block].branch;
	auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(condition.terminatorAddr));
	using Form = ConditionalBranchInstr::Form;
	switch (branch->form) {
	case Form::Cbz:
	case Form::Cbnz: {
		const std::string op = branch->form == Form::Cbz ? "==" : "!=";
		if (branch->width != 8) {
			const auto number = values.ObjectAt(branch->Start(), branch->reg, consumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op, "0")) : std::nullopt;
		}
		const auto value = intAt(branch->Start(), branch->reg);
		return value ? std::optional(comparison(*value, op, "0")) : std::nullopt;
	}
	case Form::Tbz:
	case Form::Tbnz: {
		// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
		if (branch->bit == dart::kBoolValueBitPosition) {
			const auto value = values.ObjectAt(branch->Start(), branch->reg, consumed);
			if (!value)
				return std::nullopt;
			const Condition isTrue{ value->text, "!" + operandText(*value, kPrefixPrecedence) };
			return branch->form == Form::Tbz ? isTrue : isTrue.Negated();
		}
		// Bit 63 is the sign of a 64-bit int.
		const auto value = intAt(branch->Start(), branch->reg);
		if (branch->width != 8 || branch->bit != 63 || !value)
			return std::nullopt;
		return comparison(*value, branch->form == Form::Tbz ? ">=" : "<", "0");
	}
	case Form::Flags:
		// A resolved condition reads the flags of the block's last compare.
		if (!condition.resolved)
			return std::nullopt;
		return conditionOfLastCompare(block, branch->cc);
	}
	return std::nullopt;
}

CompareInstr* BodyEmitter::lastCompareIn(int block) const {
	CompareInstr* compare = nullptr;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Compare && il->Start() >= blocks[block].startAddr && il->Start() < cfg.BlockEnd(block))
			compare = static_cast<CompareInstr*>(il.get());
	return compare;
}

std::optional<Condition> BodyEmitter::conditionOfLastCompare(int block, arm64_cc cc) {
	static const std::unordered_map<arm64_cc, std::string> signedOperators{
		{ ARM64_CC_EQ, "==" }, { ARM64_CC_NE, "!=" }, { ARM64_CC_LT, "<" }, { ARM64_CC_LE, "<=" }, { ARM64_CC_GT, ">" }, { ARM64_CC_GE, ">=" } };
	CompareInstr* compare = lastCompareIn(block);
	const auto op = signedOperators.find(cc);
	if (compare->op != CompareInstr::Op::Cmp || op == signedOperators.end())
		return std::nullopt;
	if (compare->rhs.IsNull()) {
		const auto value = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
		return value ? std::optional(comparison(operandText(*value, kEqualityPrecedence + 1), op->second, "null")) : std::nullopt;
	}
	if (compare->width != 8) {
		if (cc != ARM64_CC_EQ && cc != ARM64_CC_NE)
			return std::nullopt;
		if (compare->rhs.kind == CompareInstr::Operand::Imm) {
			// A small int is stored as twice its value.
			const auto number = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op->second, std::to_string(compare->rhs.imm / 2))) : std::nullopt;
		}
		const auto isSame = conditionOfSameObject(compare);
		return isSame && cc == ARM64_CC_NE ? std::optional(isSame->Negated()) : isSame;
	}
	const auto lhs = intAt(compare->Start(), compare->lhs.reg);
	auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? std::optional(std::to_string(compare->rhs.imm)) : intAt(compare->Start(), compare->rhs.reg);
	if (!rhs && compare->rhs.kind == CompareInstr::Operand::Reg)
		if (const auto loaded = code.IntLoadedBefore(compare, compare->rhs.reg))
			rhs = std::to_string(*loaded);
	if (!lhs || !rhs)
		return std::nullopt;
	return comparison(*lhs, op->second, *rhs);
}

// Returns the condition under which the compared registers hold the same object, such as `arg0 == QuickSaveMode.on`.
std::optional<Condition> BodyEmitter::conditionOfSameObject(CompareInstr* compare) {
	const auto lhs = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
	const auto rhs = values.ObjectAt(compare->Start(), compare->rhs.reg, consumed);
	if (!lhs || !rhs)
		return std::nullopt;
	if (lhs->equalsOnlyItself || rhs->equalsOnlyItself)
		return comparison(operandText(*lhs, kEqualityPrecedence + 1), "==", operandText(*rhs, kEqualityPrecedence + 1));
	const auto identical = "identical(" + lhs->text + ", " + rhs->text + ")";
	return Condition{ identical, "!" + identical };
}

// Returns the Dart of the unboxed int the register holds at the address.
std::optional<std::string> BodyEmitter::intAt(uint64_t addr, A64::Register reg) {
	SsaValue* value = code.ValueReadAt(addr, reg);
	return value != nullptr ? values.IntValue(value, consumed) : std::nullopt;
}

void BodyEmitter::writeReturn(int block, std::vector<DartStatement>& out) {
	const auto appendReturn = [&](DartText text) { out.push_back({ .kind = DartStatement::Return, .text = std::move(text) }); };
	const auto retAddr = retAddrOfBlock.find(block);
	if (retAddr == retAddrOfBlock.end()) {
		allReturnsWritten = false;   // trap or indirect tail, not a ReturnInstr
		return;
	}
	if (isGenerativeConstructor) {
		appendReturn(ReturnWithoutValue);
		return;
	}
	SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
	if (const auto resultVariable = values.ResultVariable(returnValue)) {
		const auto& returnedCall = callAt.at(values.StatementAddr(returnValue));
		++stats.emittedReturnedCall;
		if (out.empty() || out.back().text != callStatement(returnedCall)) {
			appendReturn(returnStatement(*resultVariable));
			return;
		}
		out.pop_back();
		appendReturn(returnStatement(returnedCall.text + returnedCall.ifNullSuffix));
		return;
	}
	if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
		++*computed->second.tally;
		appendReturn(returnStatement(computed->second.text));
		return;
	}

	const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, returnValue);
	switch (value.kind) {
	case ReturnValueKind::Literal:
		if (!names.AreNameable(value.namedClasses)) {
			allReturnsWritten = false;
			return;
		}
		++stats.emittedLiteral;
		break;
	case ReturnValueKind::Param:
		++stats.emittedParam;
		break;
	case ReturnValueKind::Double:
		if (!value.grounded) {
			allReturnsWritten = false;
			return;
		}
		++stats.emittedDouble;
		break;
	case ReturnValueKind::StringLiteral:
		if (!value.grounded) {
			allReturnsWritten = false;
			return;
		}
		++stats.emittedString;
		break;
	case ReturnValueKind::Unwritable:
		allReturnsWritten = false;
		return;
	}
	consumed.add(value);
	appendReturn(returnStatement(value.text));
}

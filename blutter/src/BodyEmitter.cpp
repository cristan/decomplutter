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

}  // namespace

BodyEmitter::BodyEmitter(const FunctionInstructions& code, FnParams& params,
	bool isRecovered, bool isGenerativeConstructor, const DartNames& names,
	const std::map<uint64_t, DartCall>& callAt, const std::map<uint64_t, DartText>& storeAt, const std::unordered_map<int, uint64_t>& retAddrOfBlock,
	const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock, Consumed& consumed, FunctionValues& values, EmitterStats& stats)
	: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), reaching(code.Reaching()), params(params), isRecovered(isRecovered),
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
	const auto instructions = code.InstructionsIn(block);
	ILInstr* branch = instructions.back().get();
	if (branch->Kind() != ILInstr::ConditionalBranch || static_cast<ConditionalBranchInstr*>(branch)->form != ConditionalBranchInstr::Form::Flags)
		return branch;
	if (blocks[block].branch->resolved)
		return code.CompareReadBy(branch);
	const bool isUnmodeledCompare = instructions.size() > 1 && instructions[instructions.size() - 2]->Kind() == ILInstr::Unknown;
	return isUnmodeledCompare ? instructions[instructions.size() - 2].get() : branch;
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
		textAt.emplace(addr, withResultVariable(call) + ";");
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
	auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(blocks[block].branch->terminatorAddr));
	using Form = ConditionalBranchInstr::Form;
	switch (branch->form) {
	case Form::Cbz:
	case Form::Cbnz: {
		const std::string op = branch->form == Form::Cbz ? "==" : "!=";
		if (branch->width != 8) {
			const auto number = values.ObjectAt(branch->Start(), branch->reg, consumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op, "0")) : std::nullopt;
		}
		const auto value = values.UnboxedIntAt(branch->Start(), branch->reg, consumed);
		return value ? std::optional(comparison(*value, op, "0")) : std::nullopt;
	}
	case Form::Tbz:
	case Form::Tbnz: {
		// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
		if (branch->bit == dart::kBoolValueBitPosition) {
			const auto isTrue = values.BoolAt(branch->Start(), branch->reg, consumed);
			return isTrue && branch->form == Form::Tbnz ? std::optional(isTrue->Negated()) : isTrue;
		}
		// Bit 63 is the sign of a 64-bit int.
		const auto value = values.UnboxedIntAt(branch->Start(), branch->reg, consumed);
		if (branch->width != 8 || branch->bit != 63 || !value)
			return std::nullopt;
		return comparison(*value, branch->form == Form::Tbz ? ">=" : "<", "0");
	}
	case Form::Flags:
		return values.ConditionReadBy(branch, branch->cc, consumed);
	}
	return std::nullopt;
}

std::optional<DartText> BodyEmitter::takeCallAtEnd(SsaValue* value, std::vector<DartStatement>& out) {
	if (value == nullptr || !values.ResultVariable(value))
		return std::nullopt;
	const auto& call = callAt.at(values.StatementAddr(value));
	if (out.empty() || out.back().text != withResultVariable(call) + ";")
		return std::nullopt;
	out.pop_back();
	return call.text + call.ifNullSuffix;
}

void BodyEmitter::writeReturn(int block, std::vector<DartStatement>& out) {
	const auto appendReturn = [&](DartText text) { out.push_back({ .kind = DartStatement::Return, .text = std::move(text) }); };
	const auto retAddr = retAddrOfBlock.find(block);
	if (retAddr == retAddrOfBlock.end()) {
		const auto instructions = code.InstructionsIn(block);
		if (!IsTrap(instructions.back().get()) || !consumed.instructions.contains(instructions.back()->Start()))
			allReturnsWritten = false;   // indirect tail, or a trap after something not written as Dart
		else if (ILInstr* call = instructions[instructions.size() - 2].get(); IsThrow(call)) {
			DartText thrown = std::move(out.back().text);
			out.pop_back();
			const auto thrownCall = takeCallAtEnd(code.ValueReadAt(call->Start(), A64::Register::R0), out);
			appendReturn(thrownCall ? "throw " + *thrownCall + ";" : thrown);
		}
		return;
	}
	if (isGenerativeConstructor) {
		appendReturn(ReturnWithoutValue);
		return;
	}
	SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
	if (const auto resultVariable = values.ResultVariable(returnValue)) {
		++stats.emittedReturnedCall;
		const auto returnedCall = takeCallAtEnd(returnValue, out);
		appendReturn(returnStatement(returnedCall ? *returnedCall : *resultVariable));
		return;
	}
	if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
		++*computed->second.tally;
		appendReturn(returnStatement(computed->second.text));
		return;
	}

	const ReturnValueRender value = RenderReturnValue(code, params, isRecovered, returnValue);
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

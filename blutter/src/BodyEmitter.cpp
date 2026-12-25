#include "pch.h"
#include "BodyEmitter.h"
#include "DartNames.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "FunctionValues.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>
#include <utility>

BodyEmitter::BodyEmitter(const FunctionInstructions& code, FnParams& params, bool isRecovered, bool isGenerativeConstructor, FunctionStatements& functionStatements, EmitterStats& stats)
	: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), reaching(code.Reaching()), params(params), isRecovered(isRecovered),
	isGenerativeConstructor(isGenerativeConstructor), names(functionStatements.Names()), callAt(functionStatements.CallAt()), storeAt(functionStatements.StoreAt()), unsetFieldCommentAt(functionStatements.UnsetFieldCommentAt()),
	instructionsOfStatement(functionStatements.InstructionsOfStatement()), consumed(functionStatements.ConsumedByStatements()), values(functionStatements.Values()), asmWriter(functionStatements.Assembly()),
	stats(stats), immediatelyDominatedBlocks(blocks.size()) {
	for (const int block : cfg.PostOrder() | std::views::reverse)
		if (block != 0)
			immediatelyDominatedBlocks[cfg.Idom()[block]].push_back(block);
	computeReturns();
}

void BodyEmitter::computeReturns() {
	for (const auto& il : code.All())
		if (il->Kind() == ILInstr::Return) {
			const int block = code.BlockOf(il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}

	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || values.ResultVariable(returnValue->second))
			continue;
		Consumed objectConsumed;
		if (const auto tearOff = names.TearOff(values.LoadedConstant(returnValue->second), objectConsumed)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ *tearOff, EmitterOutcome::Closure, objectConsumed.instructions });
			consumed.merge(objectConsumed);
			continue;
		}
		if (const auto object = values.ConstantObject(values.LoadedConstant(returnValue->second), objectConsumed)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ *object, EmitterOutcome::Literal, objectConsumed.instructions });
			consumed.merge(objectConsumed);
			continue;
		}
		if (const auto number = values.ReturnedInt(returnValue->second)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ literal(std::to_string(*number)), EmitterOutcome::Literal, { returnValue->second->defAddr } });
			consumed.instructions.insert(returnValue->second->defAddr);
			continue;
		}
		const auto object = values.ObjectValue(returnValue->second, objectConsumed);
		const bool isRecordOrRecordField = returnValue->second->kind == SsaValue::Record || returnValue->second->kind == SsaValue::RecordField;
		if (!object || (!isRecordOrRecordField && objectConsumed.instructions.empty() && objectConsumed.joinedValues.empty()))
			continue;
		const bool isField = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) {
			return code.InstructionAt(addr)->Kind() == ILInstr::LoadField || code.InstructionAt(addr)->Kind() == ILInstr::LoadStaticField;
		});
		const bool isClosure = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) { return allocatesClosure(code.InstructionAt(addr)); });
		const auto outcome = isRecordOrRecordField ? EmitterOutcome::Record : isField ? EmitterOutcome::Field : isClosure ? EmitterOutcome::Closure : objectConsumed.joinedValues.empty() ? EmitterOutcome::Boxed : EmitterOutcome::JoinedValue;
		computedReturnOfBlock.emplace(block, ComputedReturn{ *object, outcome, objectConsumed.instructions });
		consumed.merge(objectConsumed);
	}
}

std::set<int> BodyEmitter::writeConditions() {
	// A condition can read a joined value, which makes the branches that choose that value need an if statement too.
	for (size_t written = SIZE_MAX; written != conditionOfBlock.size(); ) {
		written = conditionOfBlock.size();
		addJoinedValuesOfAssignments();
		for (const int block : cfg.PostOrder()) {
			if (blocks[block].succs.size() != 2 || conditionOfBlock.contains(block) || !needsIfStatement(block))
				continue;
			Consumed conditionConsumed;
			if (const auto condition = conditionWhereTaken(block, conditionConsumed)) {
				conditionOfBlock.emplace(block, *condition);
				instructionsOfCondition.emplace(block, conditionConsumed.instructions).first->second.insert(code.InstructionsIn(block).back()->Start());
				consumed.merge(conditionConsumed);
			}
			else
				blocksWithUnwrittenCondition.insert(block);
		}
	}
	for (const auto& [retAddr, returnValue] : reaching.returnOf)
		if (values.ResultVariable(returnValue))
			consumed.results.insert(returnValue);
	return blocksWithUnwrittenCondition;
}

ILInstr* BodyEmitter::ConditionInstruction(int block) const {
	const auto instructions = code.InstructionsIn(block);
	ILInstr* branch = instructions.back().get();
	if (branch->Kind() != ILInstr::ConditionalBranch || static_cast<ConditionalBranchInstr*>(branch)->form != ConditionalBranchInstr::Form::Flags)
		return branch;
	if (blocks[block].branch->resolved)
		return code.CompareReadBy(branch);
	if (auto* compare = code.DoubleCompareReadBy(branch))
		return compare;
	const bool isUnmodeledCompare = instructions.size() > 1 && instructions[instructions.size() - 2]->Kind() == ILInstr::Unknown;
	return isUnmodeledCompare ? instructions[instructions.size() - 2].get() : branch;
}

std::vector<DartStatement> BodyEmitter::Statements() {
	std::vector<DartStatement> statements;
	writeFrom(0, statements);
	return WithChoicesAsValues(std::move(statements));
}

void BodyEmitter::addJoinedValuesOfAssignments() {
	std::set<SsaValue*> added;
	while (added.size() != consumed.joinedValues.size())
		for (SsaValue* value : joinedValuesWhere([](int) { return true; }))
			if (added.insert(value).second) {
				if (cfg.IsLoopHeader(value->block) && !values.AssignLoopVariable(value))
					unwrittenLoopVariables.insert(value);
				for (auto assignment : std::views::values(values.VariableOfJoinedValue(value).assignmentAfterBlock))
					consumed.merge(assignment.consumed);
			}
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
	if (asmWriter.Shows(code.InstructionsIn(block).back()->Start()))
		return true;
	const int join = cfg.Ipdom()[block];
	if (join == -1 || endsOrRepeatsLoop(block))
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
		if (!statementsOf(between).empty() || choosesJoinedValue(between) || cfg.IsLoopHeader(between))
			return true;
		pending.insert(pending.end(), blocks[between].succs.begin(), blocks[between].succs.end());
	}
	return false;
}

bool BodyEmitter::isConsumedBranch(int block) const {
	return consumed.instructions.contains(cfg.BlockEnd(block) - dart::Instr::kInstrSize) && !skipsAssembly(block);
}

bool BodyEmitter::skipsAssembly(int block) const {
	const int join = cfg.Ipdom()[block];
	if (join == -1)
		return false;
	std::set<int> visited{ join };
	for (std::vector<int> pending{ blocks[block].succs[1] }; !pending.empty(); ) {
		const int between = pending.back();
		pending.pop_back();
		if (!visited.insert(between).second)
			continue;
		if (std::ranges::any_of(code.InstructionsIn(between), [&](const auto& il) { return asmWriter.Shows(il->Start()); }))
			return true;
		pending.insert(pending.end(), blocks[between].succs.begin(), blocks[between].succs.end());
	}
	return false;
}

bool BodyEmitter::isJoin(int block) const {
	return std::ranges::count_if(cfg.ReachablePreds(block), [&](int pred) { return !cfg.Dominates(block, pred); }) > 1;
}

bool BodyEmitter::isWrittenAfterOpenLoop(int block) const {
	return std::ranges::count(openLoops, block, &OpenLoop::blockAfter) != 0;
}

bool BodyEmitter::endsOrRepeatsLoop(int block) const {
	const auto* loop = code.AllLoops().InnermostAround(block);
	return loop != nullptr && std::ranges::any_of(blocks[block].succs, [&](int succ) { return succ == loop->header || !loop->blocks.contains(succ); });
}

bool BodyEmitter::readsVariablesOf(const Loop& loop, int blockAfter) const {
	const auto isAfter = [&](int block) { return cfg.Dominates(blockAfter, block); };
	const auto isReadAfter = [&](const auto& read) { return code.IsReachable(read.first.first) && isAfter(code.BlockOf(read.first.first)) && values.ReadsVariableOf(loop, read.second); };
	return std::ranges::any_of(reaching.useOf, isReadAfter) || std::ranges::any_of(reaching.registerAtCall, isReadAfter)
		|| std::ranges::any_of(reaching.returnOf, [&](const auto& returned) { return isAfter(code.BlockOf(returned.first)) && values.ReadsVariableOf(loop, returned.second); })
		|| std::ranges::any_of(consumed.joinedValues, [&](SsaValue* value) {
			const auto preds = cfg.ReachablePreds(value->block);
			return std::ranges::any_of(std::views::iota(0, (int)preds.size()), [&](int i) { return isAfter(preds[i]) && values.ReadsVariableOf(loop, finalReplacement(value->operands[i])); });
		});
}

bool BodyEmitter::leadsToOtherBlockAfter(const Loop& loop, int blockAfter) const {
	return std::ranges::any_of(cfg.PostOrder(), [&](int block) {
		return cfg.Dominates(blockAfter, block)
			&& std::ranges::any_of(blocks[block].succs, [&](int succ) { return cfg.Dominates(loop.header, succ) && !cfg.Dominates(blockAfter, succ); });
	});
}

void BodyEmitter::declareJoinedValues(const std::vector<SsaValue*>& joinedValues, std::vector<DartStatement>& out) const {
	for (SsaValue* value : joinedValues)
		out.push_back({ .kind = DartStatement::Declare, .text = values.VariableOfJoinedValue(value).type, .variables = { values.VariableOfJoinedValue(value).name }, .timesRead = values.TimesRead(value) });
}

void BodyEmitter::writeFrom(std::optional<int> block, std::vector<DartStatement>& out) {
	while (block) {
		const auto* loop = code.AllLoops().StartingAt(*block);
		block = loop ? writeLoop(*loop, out) : writeBlock(*block, out);
	}
}

// A loop's variables don't exist after it, so later code that reads them is written inside it, at the place that leaves the loop.
std::optional<int> BodyEmitter::writeLoop(const Loop& loop, std::vector<DartStatement>& out) {
	auto blockAfter = code.AllLoops().BlockAfter(loop);
	const bool followsOnlyThisLoop = blockAfter && cfg.Dominates(loop.header, *blockAfter) && !isWrittenAfterOpenLoop(*blockAfter);
	if (followsOnlyThisLoop && (readsVariablesOf(loop, *blockAfter) || leadsToOtherBlockAfter(loop, *blockAfter)))
		blockAfter.reset();
	if (blockAfter && followsOnlyThisLoop)
		declareJoinedValues(joinedValuesWhere([&](int join) { return join == *blockAfter; }), out);
	openLoops.push_back({ loop.header, blockAfter });
	std::vector<DartStatement> body;
	writeFrom(writeBlock(loop.header, body), body);
	openLoops.pop_back();
	out.push_back(LoopOver(std::move(body), loop.header));
	return blockAfter && !followsOnlyThisLoop ? writeGoTo(*blockAfter, out) : blockAfter;
}

// A join comes after the statements that lead to it, which reach it by a `break` or by ending.
std::optional<int> BodyEmitter::writeBlock(int block, std::vector<DartStatement>& out) {
	auto statementsOfBlock = statementsOf(block);
	std::vector<DartStatement> leadingToJoin;
	auto blockAfter = blocks[block].succs.empty() ? std::nullopt : writeBranch(block, statementsOfBlock, leadingToJoin);
	std::ranges::move(statementsOfBlock, std::back_inserter(out));
	declareJoinedValues(joinedValuesWhere([&](int join) { return cfg.Idom()[join] == block && !isWrittenAfterOpenLoop(join) && !isLoopEnteredFromOnePlace(join); }), out);
	if (blocks[block].succs.empty())
		writeReturn(block, out);
	for (const int dominated : immediatelyDominatedBlocks[block]) {
		if (!isJoin(dominated) || isWrittenAfterOpenLoop(dominated))
			continue;
		writeFrom(std::exchange(blockAfter, std::nullopt), leadingToJoin);
		if (HasOneNestedBreak(leadingToJoin, dominated)) {
			std::vector<DartStatement> codeOfJoin;
			writeFrom(dominated, codeOfJoin);
			leadingToJoin = WithCodeInPlaceOfBreak(std::move(leadingToJoin), dominated, std::move(codeOfJoin));
			continue;
		}
		leadingToJoin = WithLabelIfNeeded(std::move(leadingToJoin), dominated);
		blockAfter = dominated;
	}
	std::ranges::move(leadingToJoin, std::back_inserter(out));
	return blockAfter;
}

std::optional<int> BodyEmitter::writeBranch(int block, std::vector<DartStatement>& statementsOfBlock, std::vector<DartStatement>& out) {
	const auto& succs = blocks[block].succs;
	if (succs.size() == 1) {
		const auto blockAfter = writeJump(block, succs[0], out);
		moveCallAtEndIntoAssignment(block, succs[0], statementsOfBlock, out);
		return blockAfter;
	}
	const int taken = succs[0];
	const int notTaken = succs[1];
	if (conditionOfBlock.contains(block) || blocksWithUnwrittenCondition.contains(block)) {
		// What runs when the branch isn't taken goes first, as that is the order in which the code lays them out.
		DartStatement ifStatement{ .kind = DartStatement::If, .condition = conditionOfBlock[block].Negated(), .instructionAddrs = instructionsOfCondition[block] };
		moveCallAtEndIntoCondition(block, ifStatement, statementsOfBlock);
		writeFrom(writeJump(block, notTaken, ifStatement.body), ifStatement.body);
		writeFrom(writeJump(block, taken, ifStatement.elseBody), ifStatement.elseBody);
		out.push_back(WithMergedTests(std::move(ifStatement)));
		return std::nullopt;
	}
	// A null check branches to the code that throws, and a type check branches past its call.
	return writeJump(block, isConsumedBranch(block) ? notTaken : cfg.Ipdom()[block], out);
}

// The assignments happen at once: a variable that others are set from gets its new value after them, or together with them in a record.
void BodyEmitter::writeAssignments(int from, int to, std::vector<DartStatement>& out) const {
	auto pending = joinedValuesWhere([&](int join) { return join == to; });
	const auto assignmentOf = [&](SsaValue* value) -> const auto& { return values.VariableOfJoinedValue(value).assignmentAfterBlock.at(from); };
	std::erase_if(pending, [&](SsaValue* value) { return assignmentOf(value).value.text == DartText(); });
	const bool isDeclaration = isLoopEnteredFromOnePlace(to) && !cfg.Dominates(to, from);
	while (!pending.empty()) {
		const auto next = std::ranges::find_if(pending, [&](SsaValue* value) {
			return std::ranges::none_of(pending, [&](SsaValue* other) { return other != value && assignmentOf(other).consumed.joinedValues.contains(value); });
		});
		std::vector<SsaValue*> assigned;
		if (next != pending.end()) {
			assigned.push_back(*next);
			pending.erase(next);
		}
		else
			assigned.swap(pending);
		std::vector<std::string> names;
		DartText newValues;
		std::set<uint64_t> instructionAddrs;
		for (SsaValue* value : assigned) {
			newValues += (names.empty() ? "" : ", ") + assignmentOf(value).value.text;
			names.push_back(values.VariableOfJoinedValue(value).name);
			instructionAddrs.insert(assignmentOf(value).consumed.instructions.begin(), assignmentOf(value).consumed.instructions.end());
		}
		out.push_back({ .kind = DartStatement::Assign, .text = isDeclaration ? values.VariableOfJoinedValue(assigned.front()).type : "", .variables = std::move(names),
			.value = assigned.size() == 1 ? assignmentOf(assigned.front()).value : Expression{ "(" + newValues + ")", kPrimaryPrecedence }, .instructionAddrs = std::move(instructionAddrs) });
	}
}

std::optional<int> BodyEmitter::writeJump(int from, int to, std::vector<DartStatement>& out) {
	writeAssignments(from, to, out);
	return writeGoTo(to, out);
}

std::optional<int> BodyEmitter::writeGoTo(int to, std::vector<DartStatement>& out) {
	for (const auto& loop : openLoops | std::views::reverse)
		if (loop.header == to || loop.blockAfter == to) {
			out.push_back({ .kind = loop.header == to ? DartStatement::Continue : DartStatement::BreakLoop, .block = loop.header });
			return std::nullopt;
		}
	if (!isJoin(to))
		return to;
	out.push_back({ .kind = DartStatement::Break, .block = to });
	return std::nullopt;
}

std::vector<DartStatement> BodyEmitter::statementsOf(int block) const {
	const auto inBlock = [&](const auto& statementAt) {
		return std::ranges::subrange(statementAt.lower_bound(blocks[block].startAddr), statementAt.lower_bound(cfg.BlockEnd(block)));
	};
	std::map<uint64_t, DartStatement> statementAt;
	for (const auto& [addr, call] : inBlock(callAt))
		statementAt.emplace(addr, call.resultVariable ? DartStatement{ .kind = DartStatement::Assign, .text = "final", .variables = { *call.resultVariable }, .timesRead = call.timesResultRead, .value = resultOf(call) }
			: DartStatement{ .kind = DartStatement::Simple, .text = call.text + ";" });
	for (const auto& [addr, store] : inBlock(storeAt))
		statementAt.emplace(addr, DartStatement{ .kind = DartStatement::Simple, .text = store + ";" });
	for (const auto& [addr, comment] : inBlock(unsetFieldCommentAt))
		statementAt.emplace(addr, DartStatement{ .kind = DartStatement::Simple, .text = comment });
	std::vector<DartStatement> statements;
	for (auto& [addr, statement] : statementAt) {
		if (!HasUnknownArguments(statement.text) && !HasUnknownArguments(statement.value.text)) {
			statement.instructionAddrs = { addr };
			if (const auto others = instructionsOfStatement.find(addr); others != instructionsOfStatement.end())
				statement.instructionAddrs.insert(others->second.begin(), others->second.end());
		}
		statements.push_back(std::move(statement));
	}
	return statements;
}

std::optional<Condition> BodyEmitter::conditionWhereTaken(int block, Consumed& conditionConsumed) {
	if (blocks[block].branch)
		if (const auto condition = dartConditionWhereTaken(block, conditionConsumed))
			return condition;
	conditionConsumed = {};
	ILInstr* branch = code.InstructionsIn(block).back().get();
	const auto text = asmWriter.Shows(branch->Start()) ? asmWriter.Write(branch, conditionConsumed) : std::nullopt;
	if (!text)
		return std::nullopt;
	blocksWithConditionInAssembly.insert(block);
	return Condition{ *text, "!" + *text };
}

// Returns the condition under which the branch that ends the block is taken:
// a comparison of ints, a bool, whether an object is null, or whether two objects are the same. Returns nothing when it is something else or can't be written as Dart.
std::optional<Condition> BodyEmitter::dartConditionWhereTaken(int block, Consumed& conditionConsumed) {
	auto* branch = static_cast<ConditionalBranchInstr*>(code.InstructionAt(blocks[block].branch->terminatorAddr));
	using Form = ConditionalBranchInstr::Form;
	switch (branch->form) {
	case Form::Cbz:
	case Form::Cbnz: {
		const std::string op = branch->form == Form::Cbz ? "==" : "!=";
		if (branch->width != 8) {
			const auto number = values.ObjectAt(branch->Start(), branch->reg, conditionConsumed);
			return number ? std::optional(comparison(operandText(*number, kEqualityPrecedence + 1), op, "0")) : std::nullopt;
		}
		const auto value = values.UnboxedIntAt(branch->Start(), branch->reg, conditionConsumed);
		return value ? std::optional(comparison(*value, op, "0")) : std::nullopt;
	}
	case Form::Tbz:
	case Form::Tbnz: {
		// Bit 63 is the sign of a 64-bit int.
		if (branch->bit == 63) {
			const auto value = values.UnboxedIntAt(branch->Start(), branch->reg, conditionConsumed);
			return value ? std::optional(comparison(*value, branch->form == Form::Tbz ? ">=" : "<", "0")) : std::nullopt;
		}
		const auto isBitSet = values.BitTest(branch->Start(), branch->reg, int64_t{ 1 } << branch->bit, conditionConsumed);
		return isBitSet && branch->form == Form::Tbz ? std::optional(isBitSet->Negated()) : isBitSet;
	}
	case Form::Flags:
		return values.ConditionReadBy(branch, branch->cc, conditionConsumed);
	}
	return std::nullopt;
}

bool BodyEmitter::endsWithCallFor(SsaValue* value, const std::vector<DartStatement>& statements) const {
	const auto variable = values.ResultVariable(value);
	return variable && callAt.contains(values.StatementAddr(value)) && !statements.empty() && statements.back().kind == DartStatement::Assign && statements.back().variables == std::vector{ *variable };
}

std::optional<Expression> BodyEmitter::takeCallAtEnd(SsaValue* value, std::vector<DartStatement>& out, std::set<uint64_t>& instructionAddrs) {
	if (value == nullptr || !endsWithCallFor(value, out))
		return std::nullopt;
	instructionAddrs.merge(out.back().instructionAddrs);
	out.pop_back();
	return resultOf(callAt.at(values.StatementAddr(value)));
}

void BodyEmitter::moveCallAtEndIntoAssignment(int from, int to, std::vector<DartStatement>& statementsOfBlock, std::vector<DartStatement>& assignments) {
	const auto joinedValues = joinedValuesWhere([&](int join) { return join == to; });
	const auto preds = cfg.ReachablePreds(to);
	const auto index = std::ranges::find(preds, from) - preds.begin();
	for (SsaValue* joinedValue : joinedValues) {
		SsaValue* value = finalReplacement(joinedValue->operands[index]);
		if (!endsWithCallFor(value, statementsOfBlock) || !values.IsReadOnce(value))
			continue;
		auto& first = assignments.front();
		if (first.kind != DartStatement::Assign || first.variables != std::vector{ values.VariableOfJoinedValue(joinedValue).name } || first.value.text != DartText(*values.ResultVariable(value)))
			return;
		const bool isBool = first.value.isBool;
		first.value = resultOf(callAt.at(values.StatementAddr(value)));
		first.value.isBool |= isBool;
		takeCallAtEnd(value, statementsOfBlock, first.instructionAddrs);
		return;
	}
}

void BodyEmitter::moveCallAtEndIntoCondition(int block, DartStatement& ifStatement, std::vector<DartStatement>& out) {
	const auto operandValues = blocks[block].branch ? code.ValuesInFirstOperand(static_cast<ConditionalBranchInstr*>(code.InstructionAt(blocks[block].branch->terminatorAddr))) : std::vector<SsaValue*>{};
	const auto result = std::ranges::find_if(operandValues, [&](SsaValue* value) { return endsWithCallFor(value, out); });
	if (result == operandValues.end() || !std::ranges::all_of(operandValues.begin(), std::next(result), [&](SsaValue* value) { return values.IsReadOnce(value); }) || !code.MayReturnValue(code.InstructionAt(values.StatementAddr(*result))) || asmWriter.Shows(values.StatementAddr(*result)))
		return;
	Consumed ignored;
	std::optional<Condition> condition;
	if (values.WriteWithCallInPlace(*result, resultOf(callAt.at(values.StatementAddr(*result))), [&] { condition = dartConditionWhereTaken(block, ignored); }) != 1 || !condition)
		return;
	ifStatement.condition = condition->Negated();
	takeCallAtEnd(*result, out, ifStatement.instructionAddrs);
}

void BodyEmitter::writeReturn(int block, std::vector<DartStatement>& out) {
	std::set<uint64_t> instructionAddrs;
	const auto appendReturn = [&](Expression value) { out.push_back({ .kind = DartStatement::Return, .value = std::move(value), .instructionAddrs = std::move(instructionAddrs) }); };
	const auto retAddr = retAddrOfBlock.find(block);
	if (retAddr == retAddrOfBlock.end()) {
		const auto instructions = code.InstructionsIn(block);
		ILInstr* last = instructions.back().get();
		if (asmWriter.Shows(last->Start()) && callAt.contains(last->Start()))
			out.back().kind = DartStatement::Return;
		else if (!IsTrap(last) || !consumed.instructions.contains(last->Start()))
			allReturnsWritten = false;   // indirect tail, or a trap after something not written as Dart
		else {
			out.back().instructionAddrs.insert(last->Start());
			if (ILInstr* call = instructions[instructions.size() - 2].get(); IsThrow(call)) {
				DartText thrown = std::move(out.back().text);
				instructionAddrs = std::move(out.back().instructionAddrs);
				out.pop_back();
				const auto thrownCall = takeCallAtEnd(code.ValueReadAt(call->Start(), A64::Register::R0), out, instructionAddrs);
				out.push_back({ .kind = DartStatement::Return, .text = thrownCall ? "throw " + thrownCall->text + ";" : thrown, .instructionAddrs = std::move(instructionAddrs) });
			}
		}
		return;
	}
	instructionAddrs.insert(retAddr->second);
	if (asmWriter.Shows(retAddr->second)) {
		Consumed returnConsumed;
		const auto text = asmWriter.Write(code.InstructionAt(retAddr->second), returnConsumed);
		if (text)
			appendReturn({ *text, kPrimaryPrecedence });
		else
			allReturnsWritten = false;
		return;
	}
	if (isGenerativeConstructor) {
		out.push_back({ .kind = DartStatement::Return, .text = ReturnWithoutValue, .instructionAddrs = std::move(instructionAddrs) });
		return;
	}
	SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
	if (const auto resultVariable = values.ResultVariable(returnValue)) {
		stats.outcomes.push_back(EmitterOutcome::ReturnedCall);
		const auto returned = takeCallAtEnd(returnValue, out, instructionAddrs).value_or(literal(*resultVariable));
		appendReturn(values.WritesIntConversion(returnValue) ? Expression{ WithIntConversion(*code.DefinitionOf(returnValue), returned.text), kPrimaryPrecedence } : returned);
		return;
	}
	if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
		stats.outcomes.push_back(computed->second.outcome);
		instructionAddrs.insert(computed->second.instructionAddrs.begin(), computed->second.instructionAddrs.end());
		appendReturn(computed->second.value);
		return;
	}

	const ReturnValueRender value = RenderReturnValue(code, params, isRecovered, returnValue);
	switch (value.kind) {
	case ReturnValueKind::Literal:
		stats.outcomes.push_back(EmitterOutcome::Literal);
		break;
	case ReturnValueKind::Param:
		stats.outcomes.push_back(EmitterOutcome::Param);
		break;
	case ReturnValueKind::Double:
		if (!value.grounded) {
			allReturnsWritten = false;
			return;
		}
		stats.outcomes.push_back(EmitterOutcome::Double);
		break;
	case ReturnValueKind::StringLiteral:
		if (!value.grounded) {
			allReturnsWritten = false;
			return;
		}
		stats.outcomes.push_back(EmitterOutcome::String);
		break;
	case ReturnValueKind::Unwritable:
		allReturnsWritten = false;
		return;
	}
	consumed.add(value);
	appendReturn(literal(value.text));
}

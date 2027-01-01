#include "pch.h"
#include "BodyEmitter.h"
#include "DartNames.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "FunctionValues.h"
#include "IntCalculation.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>
#include <utility>

BodyEmitter::BodyEmitter(const FunctionInstructions& code, FunctionStatements& functionStatements, EmitterStats& stats)
	: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), reaching(code.Reaching()),
	functionStatements(functionStatements), names(functionStatements.Names()), callAt(functionStatements.CallAt()), storeAt(functionStatements.StoreAt()), unsetFieldCommentAt(functionStatements.UnsetFieldCommentAt()),
	instructionsOfStatement(functionStatements.InstructionsOfStatement()), valuesReadByStatement(functionStatements.ValuesReadByStatement()), consumed(functionStatements.ConsumedByStatements()), values(functionStatements.Values()), asmWriter(functionStatements.Assembly()),
	stats(stats), immediatelyDominatedBlocks(blocks.size()) {
	computeReturns();
}

void BodyEmitter::findImmediatelyDominatedBlocks() {
	for (const int block : cfg.PostOrder() | std::views::reverse) {
		if (block == 0 || awaitForLoopWith(block, &AwaitForLoop::catchBlock) != nullptr)
			continue;
		// A failed check's code is written with the check, so a catch block that only it leads to belongs to the block before.
		int dominator = block;
		do dominator = cfg.Idom()[dominator]; while (cfg.EndsInThrowingStubCall(dominator));
		immediatelyDominatedBlocks[firstBlockOf(dominator)].push_back(block);
	}
}

void BodyEmitter::computeReturns() {
	for (const auto& il : code.All())
		if (il->Kind() == ILInstr::Return) {
			const int block = code.BlockOf(il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}

	for (const auto& [block, retAddr] : retAddrOfBlock) {
		if (asmWriter.Shows(retAddr)) {
			asmWriter.Write(code.InstructionAt(retAddr), consumed);
			continue;
		}
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || values.ResultVariable(returnValue->second))
			continue;
		Consumed objectConsumed;
		if (const auto tearOff = names.TearOff(code.LoadedConstant(returnValue->second), objectConsumed)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ *tearOff, EmitterOutcome::Closure, objectConsumed.instructions, objectConsumed.VariablesRead() });
			consumed.merge(objectConsumed);
			continue;
		}
		if (const auto object = values.ConstantObject(code.LoadedConstant(returnValue->second), objectConsumed)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ *object, EmitterOutcome::Literal, objectConsumed.instructions, objectConsumed.VariablesRead() });
			consumed.merge(objectConsumed);
			continue;
		}
		if (const auto number = values.Types().ReturnedInt(returnValue->second)) {
			computedReturnOfBlock.emplace(block, ComputedReturn{ literal(std::to_string(*number)), EmitterOutcome::Literal, { returnValue->second->defAddr }, {} });
			consumed.instructions.insert(returnValue->second->defAddr);
			continue;
		}
		const auto object = values.ObjectValue(returnValue->second, objectConsumed);
		const bool isRecordOrRecordField = returnValue->second->kind == SsaValue::Record || returnValue->second->kind == SsaValue::RecordField;
		if (!object || (!isRecordOrRecordField && objectConsumed.instructions.empty() && objectConsumed.joinedValues.empty() && objectConsumed.results.empty()))
			continue;
		// No instruction reads a field of a created object, such as `completer.future`.
		const bool isField = objectConsumed.instructions.empty() || std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) {
			return code.InstructionAt(addr)->Kind() == ILInstr::LoadField || code.InstructionAt(addr)->Kind() == ILInstr::LoadStaticField;
		});
		const bool isClosure = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) { return allocatesClosure(code.InstructionAt(addr)); });
		const auto outcome = isRecordOrRecordField ? EmitterOutcome::Record : isField ? EmitterOutcome::Field : isClosure ? EmitterOutcome::Closure : objectConsumed.joinedValues.empty() ? EmitterOutcome::Boxed : EmitterOutcome::JoinedValue;
		computedReturnOfBlock.emplace(block, ComputedReturn{ *object, outcome, objectConsumed.instructions, objectConsumed.VariablesRead() });
		consumed.merge(objectConsumed);
	}
}

std::set<int> BodyEmitter::writeConditions() {
	// A condition can read a joined value, which makes the branches that choose that value need an if statement too.
	const auto writtenCount = [&] { return conditionOfBlock.size() + switchStartingAt.size(); };
	for (size_t written = SIZE_MAX; written != writtenCount(); ) {
		written = writtenCount();
		addJoinedValuesOfAssignments();
		for (const int block : cfg.PostOrder()) {
			if (const auto* jump = code.InstructionOfKindAt<JumpThroughTableInstr>(code.InstructionsIn(block).back()->Start(), ILInstr::JumpThroughTable)) {
				if (!switchStartingAt.contains(block))
					writeSwitchedValue(block, jump);
				continue;
			}
			if (blocks[block].succs.size() != 2 || conditionOfBlock.contains(block) || !needsIfStatement(block))
				continue;
			Consumed conditionConsumed;
			if (const auto condition = conditionWhereTaken(block, conditionConsumed)) {
				conditionOfBlock.emplace(block, *condition);
				instructionsOfCondition.emplace(block, conditionConsumed.instructions).first->second.insert(code.InstructionsIn(block).back()->Start());
				valuesReadByCondition.emplace(block, conditionConsumed.VariablesRead());
				consumed.merge(conditionConsumed);
			}
			else
				blocksWithUnwrittenCondition.insert(block);
		}
	}
	std::map<int, TableSwitch> switches;
	for (auto& tableSwitch : switchStartingAt | std::views::values) {
		addRangeChecks(tableSwitch);
		for (const int block : tableSwitch.blocks) {
			firstBlockOfSwitch.emplace(block, tableSwitch.blocks.front());
			blocksWithUnwrittenCondition.erase(block);
		}
		switches.emplace(tableSwitch.blocks.front(), std::move(tableSwitch));
	}
	switchStartingAt = std::move(switches);
	findImmediatelyDominatedBlocks();
	for (const auto& [retAddr, returnValue] : reaching.returnOf)
		if (values.ResultVariable(returnValue))
			consumed.results.insert(returnValue);
	return blocksWithUnwrittenCondition;
}

void BodyEmitter::writeSwitchedValue(int block, const JumpThroughTableInstr* jump) {
	Consumed switchConsumed;
	auto switched = values.Conditions().ValueSwitchedOnBy(jump, switchConsumed);
	if (!switched) {
		blocksWithUnwrittenCondition.insert(block);
		return;
	}
	TableSwitch tableSwitch{ .switched = std::move(*switched), .jump = jump, .blocks = { block }, .instructionAddrs = switchConsumed.instructions, .valuesRead = switchConsumed.VariablesRead() };
	tableSwitch.instructionAddrs.insert(jump->Start());
	switchStartingAt.emplace(block, std::move(tableSwitch));
	consumed.merge(switchConsumed);
}

void BodyEmitter::addRangeChecks(TableSwitch& tableSwitch) const {
	const auto number = code.IntSwitchedOnBy(tableSwitch.jump);
	const auto& targets = tableSwitch.jump->targets;
	while (true) {
		const int first = tableSwitch.blocks.front();
		const auto preds = cfg.ReachablePreds(first);
		if (preds.size() != 1 || cfg.IsCatchBlock(first) || code.AllLoops().InnermostAround(first) != code.AllLoops().InnermostAround(preds.front()) || !statementsOf(first).empty())
			return;
		const auto check = code.RangeCheckAtEndOf(preds.front(), first, number.value);
		if (!check)
			return;
		const int blockOutsideRange = blocks[preds.front()].succs[0];
		const auto isInRangeOrLeadsOutside = [&](size_t i) {
			const int64_t value = number.first + (int64_t)i;
			return (value >= check->first && value <= check->last) || code.BlockOf(targets[i]) == blockOutsideRange;
		};
		if (tableSwitch.defaultBlock.value_or(blockOutsideRange) != blockOutsideRange || !std::ranges::all_of(std::views::iota(size_t{ 0 }, targets.size()), isInRangeOrLeadsOutside))
			return;
		tableSwitch.blocks.insert(tableSwitch.blocks.begin(), preds.front());
		tableSwitch.defaultBlock = blockOutsideRange;
		tableSwitch.instructionAddrs.insert(check->instructionAddrs.begin(), check->instructionAddrs.end());
	}
}

int BodyEmitter::firstBlockOf(int block) const {
	const auto first = firstBlockOfSwitch.find(block);
	return first != firstBlockOfSwitch.end() ? first->second : block;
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
	const auto writtenAddrs = InstructionAddrsOf(statements);
	if (cfg.HasCatchBlock() && std::ranges::any_of(code.All(), [&](const auto& il) { return code.MayThrow(il) && !writtenAddrs.contains(il->Start()) && !functionStatements.NeedsNoStatement(il->Start()); }))
		allTriesWritten = false;
	statements = WithFinallyClauses(std::move(statements));
	if (!asmWriter.MixesInAssembly() && HasUncaughtErrors(statements))
		allTriesWritten = false;
	return WithChoicesAsValues(WithDeclarationsBeforeTry(std::move(statements)));
}

void BodyEmitter::addJoinedValuesOfAssignments() {
	std::set<SsaValue*> added;
	while (added.size() != consumed.joinedValues.size())
		for (SsaValue* value : joinedValuesWhere([](int) { return true; }))
			if (added.insert(value).second) {
				if (cfg.IsLoopHeader(value->block) && !values.Joined().AssignLoopVariable(value))
					unwrittenLoopVariables.insert(value);
				for (auto assignment : std::views::values(values.Joined().VariableOf(value).assignmentAfterBlock))
					consumed.merge(assignment.consumed);
			}
}

// Returns the joined values that the function reads of the blocks for which the predicate holds, in the order of their variables' names.
std::vector<SsaValue*> BodyEmitter::joinedValuesWhere(const std::function<bool(int block)>& predicate) const {
	std::vector<SsaValue*> found;
	std::ranges::copy_if(consumed.joinedValues, std::back_inserter(found), [&](const SsaValue* value) { return predicate(value->block); });
	std::ranges::sort(found, {}, [&](SsaValue* value) { return values.Joined().VariableOf(value).name; });
	return found;
}

// Returns whether the branch that ends the block has to be written: its paths never meet, or a statement or joined value depends on it.
// That isn't the case for a branch that is part of an expression or of one instruction,
// such as the Smi test of an unboxing that skips its Mint load, or the slow path of an allocation.
bool BodyEmitter::needsIfStatement(int block) const {
	if (isConsumedBranch(block) || awaitForLoopWith(block, &AwaitForLoop::awaitBlock) != nullptr)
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

const AwaitForLoop* BodyEmitter::awaitForLoopWith(int block, int AwaitForLoop::* member) const {
	const auto loop = std::ranges::find(cfg.AwaitForLoops(), block, member);
	return loop != cfg.AwaitForLoops().end() ? &*loop : nullptr;
}

bool BodyEmitter::isJoin(int block) const {
	std::set<int> leading;
	for (const int pred : cfg.ReachablePreds(block))
		if (!cfg.Dominates(block, pred))
			leading.insert(firstBlockOf(pred));
	return leading.size() > 1;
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
		out.push_back({ .kind = DartStatement::Declare, .text = values.Joined().VariableOf(value).type, .variables = { values.Joined().VariableOf(value).name }, .timesRead = values.TimesRead(value) });
}

void BodyEmitter::writeFrom(std::optional<int> block, std::vector<DartStatement>& out) {
	while (block) {
		const auto* loop = awaitForLoopWith(*block, &AwaitForLoop::header) == nullptr ? code.AllLoops().StartingAt(*block) : nullptr;
		block = loop ? writeLoop(*loop, out) : writeBlock(*block, out);
	}
}

// A loop's variables don't exist after it, so later code that reads them is written inside it, at the place that leaves the loop.
std::optional<int> BodyEmitter::writeLoop(const Loop& loop, std::vector<DartStatement>& out) {
	auto blockAfter = code.AllLoops().BlockAfter(loop);
	const bool followsOnlyThisLoop = blockAfter && cfg.Dominates(loop.header, *blockAfter) && !isWrittenAfterOpenLoop(*blockAfter);
	const auto isInCatchBlockInLoop = [&] { return cfg.CatchBlockAround(*blockAfter) != cfg.CatchBlockAround(loop.header); };
	if (followsOnlyThisLoop && (readsVariablesOf(loop, *blockAfter) || leadsToOtherBlockAfter(loop, *blockAfter) || isInCatchBlockInLoop()))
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

std::optional<int> BodyEmitter::writeAwaitFor(const AwaitForLoop& loop, std::vector<DartStatement>& out) {
	// A `break` skips blockAfter, so that block may do nothing but cancel the subscription.
	const auto& succs = blocks[loop.blockAfter].succs;
	const bool canBreak = succs.size() == 1 && statementsOf(loop.blockAfter).empty() && joinedValuesWhere([&](int join) { return join == succs.front(); }).empty();
	openLoops.push_back({ loop.header, canBreak ? std::optional(succs.front()) : std::nullopt });
	std::vector<DartStatement> body;
	writeFrom(writeJump(loop.awaitBlock, loop.bodyBlock, body), body);
	openLoops.pop_back();
	const auto stream = callAt.find(loop.streamStoreAddr);
	if (stream == callAt.end()) {
		allReturnsWritten = false;
		return std::nullopt;
	}
	const auto& [text, namedClass, event, timesEventRead, precedence, condition, eventType, isSuperConstructorCall] = stream->second;
	auto statement = AwaitForOver({ text, precedence }, "final " + (eventType ? *eventType + " " : "") + event.value_or("_"), std::move(body), loop.header);
	statement.instructionAddrs = instructionsOfStatement.at(loop.streamStoreAddr);
	statement.variablesRead = variablesOf(valuesReadByStatement.at(loop.streamStoreAddr));
	out.push_back(std::move(statement));
	return writeJump(loop.awaitBlock, loop.blockAfter, out);
}

// A join comes after the statements that lead to it, which reach it by a `break` or by ending.
std::optional<int> BodyEmitter::writeBlock(int block, std::vector<DartStatement>& out) {
	auto statementsOfBlock = statementsOf(block);
	std::vector<DartStatement> leadingToJoin;
	auto blockAfter = blocks[block].succs.empty() ? std::nullopt : writeBranch(block, statementsOfBlock, leadingToJoin);
	const bool hasCatchBlock = std::ranges::any_of(immediatelyDominatedBlocks[block], [&](int dominated) { return cfg.IsCatchBlock(dominated); });
	if (!hasCatchBlock)
		std::ranges::move(statementsOfBlock, std::back_inserter(out));
	declareJoinedValues(joinedValuesWhere([&](int join) { return firstBlockOf(cfg.Idom()[join]) == block && !isWrittenAfterOpenLoop(join) && !isLoopEnteredFromOnePlace(join); }), out);
	if (blocks[block].succs.empty())
		writeReturn(block, hasCatchBlock ? statementsOfBlock : out);
	for (const int dominated : immediatelyDominatedBlocks[block]) {
		if (cfg.IsCatchBlock(dominated)) {
			writeFrom(std::exchange(blockAfter, std::nullopt), leadingToJoin);
			std::ranges::move(leadingToJoin, std::back_inserter(statementsOfBlock));
			leadingToJoin = withTry(std::exchange(statementsOfBlock, {}), dominated);
			continue;
		}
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

std::vector<DartStatement> BodyEmitter::withTry(std::vector<DartStatement> statements, int catchBlock) {
	auto caughtCalls = cfg.CallsCaughtBy(catchBlock);
	for (size_t i = 0; i < caughtCalls.size(); ++i)
		if (const auto loop = std::ranges::find(cfg.AwaitForLoops(), caughtCalls[i].addr, &AwaitForLoop::rethrowAddr); loop != cfg.AwaitForLoops().end())
			std::ranges::copy(cfg.CallsCaughtBy(loop->catchBlock), std::back_inserter(caughtCalls));
	std::set<uint64_t> caughtAddrs;
	for (const auto& call : caughtCalls)
		if (ILInstr* il = code.InstructionContaining(call.addr); code.MayThrow(il))
			caughtAddrs.insert(il->Start());
	const auto isCaught = [&](uint64_t addr) { return caughtAddrs.contains(addr); };
	const auto hasCaughtCall = [&](const DartStatement& statement) { return std::ranges::any_of(InstructionAddrsOf({ statement }), isCaught); };
	// A `try` inside the statement catches what its body throws.
	const std::function<bool(const DartStatement&)> throwsUncaughtError = [&](const DartStatement& statement) {
		return std::ranges::any_of(statement.instructionAddrs, [&](uint64_t addr) { return !isCaught(addr) && code.MayThrow(code.InstructionAt(addr)); })
			|| (statement.kind == DartStatement::Try ? !std::ranges::all_of(statement.uncaughtAddrs, isCaught) : std::ranges::any_of(statement.body, throwsUncaughtError)) || std::ranges::any_of(statement.elseBody, throwsUncaughtError);
	};
	std::vector<DartStatement> statementsOfCatchBlock;
	writeFrom(catchBlock, statementsOfCatchBlock);
	DartStatement tryStatement{ .kind = DartStatement::Try, .block = catchBlock, .elseBody = catchClauses(std::move(statementsOfCatchBlock), catchBlock) };
	if (!MayBecomeFinally(tryStatement.elseBody) && std::ranges::none_of(tryStatement.elseBody, [](const DartStatement& clause) { return CanReachEnd({ clause }); }))
		statements = WithGuardClauses(std::move(statements), hasCaughtCall, throwsUncaughtError);
	const auto first = std::ranges::find_if(statements, hasCaughtCall);
	if (first == statements.end() || !std::ranges::includes(InstructionAddrsOf(statements), caughtAddrs)) {
		allTriesWritten = false;
		return statements;
	}
	const auto afterLast = std::ranges::find_if(statements | std::views::reverse, hasCaughtCall).base();
	const auto end = std::any_of(afterLast, statements.end(), throwsUncaughtError) ? afterLast : statements.end();
	const auto addrsInTry = InstructionAddrsOf({ first, end });
	// A `try` can't hold the declaration of a captured variable that code outside it uses.
	const auto isUsedElsewhere = [&](uint64_t addr) {
		if (!allocatesContext(code.InstructionAt(addr)))
			return false;
		SsaValue* context = code.ResultOfCallAt(addr);
		return std::ranges::any_of(reaching.useOf, [&](const auto& read) {
			const auto* reader = code.InstructionAt(read.first.first);
			return read.second == context && !addrsInTry.contains(reader->Start()) && reader->Kind() != ILInstr::MoveReg && reader->Kind() != ILInstr::StoreFrameSlot && !functionStatements.NeedsNoStatement(reader->Start());
		});
	};
	const bool hasUncaughtCall = std::any_of(first, afterLast, throwsUncaughtError);
	if (std::ranges::any_of(addrsInTry, isUsedElsewhere)) {
		allTriesWritten = false;
		return statements;
	}
	if (hasUncaughtCall) {
		tryStatement.caughtAddrs = std::move(caughtAddrs);
		std::ranges::copy_if(addrsInTry, std::inserter(tryStatement.uncaughtAddrs, tryStatement.uncaughtAddrs.end()), [&](uint64_t addr) { return !tryStatement.caughtAddrs.contains(addr) && code.MayThrow(code.InstructionAt(addr)); });
	}
	tryStatement.body.assign(std::make_move_iterator(first), std::make_move_iterator(end));
	statements.insert(statements.erase(first, end), std::move(tryStatement));
	return statements;
}

std::vector<DartStatement> BodyEmitter::catchClauses(std::vector<DartStatement> statements, int catchBlock) const {
	std::vector<DartStatement> clauses;
	while (!statements.empty() && statements.front().kind == DartStatement::If && statements.front().condition->typeTest) {
		DartStatement test = statements.front();
		const auto& [value, type, holdsForType] = *test.condition->typeTest;
		auto& body = holdsForType ? test.body : test.elseBody;
		auto& others = holdsForType ? test.elseBody : test.body;
		if (value->kind != SsaValue::SetByRuntime || value->var.slot || value->block != catchBlock || (statements.size() > 1 && CanReachEnd(body)))
			break;
		clauses.push_back(catchClause(std::move(body), type, catchBlock));
		clauses.back().instructionAddrs = std::move(test.instructionAddrs);
		statements.erase(statements.begin());
		statements.insert(statements.begin(), std::make_move_iterator(others.begin()), std::make_move_iterator(others.end()));
	}
	// A `rethrow` of all other exceptions needs no clause.
	if (!clauses.empty() && statements.size() == 1 && statements.front().text == Rethrow)
		clauses.back().instructionAddrs.merge(statements.front().instructionAddrs);
	else
		clauses.push_back(catchClause(std::move(statements), {}, catchBlock));
	return clauses;
}

DartStatement BodyEmitter::catchClause(std::vector<DartStatement> body, const DartText& type, int catchBlock) const {
	const auto variablesRead = VariablesReadIn(body);
	const auto nameWhenRead = [&](int reg) {
		const auto name = values.NameOfCaughtObject(catchBlock, reg);
		return name && variablesRead.contains(*name) ? name : std::nullopt;
	};
	const auto exception = nameWhenRead(dart::kExceptionObjectReg);
	const auto stackTrace = nameWhenRead(dart::kStackTraceObjectReg);
	DartText text = type == DartText() ? "" : "on " + type;
	if (exception || stackTrace || type == DartText())
		text += (type == DartText() ? "" : " ") + ("catch (" + exception.value_or("_") + (stackTrace ? ", " + *stackTrace : "") + ")");
	return { .kind = DartStatement::Catch, .text = text, .body = std::move(body) };
}

std::optional<int> BodyEmitter::writeBranch(int block, std::vector<DartStatement>& statementsOfBlock, std::vector<DartStatement>& out) {
	if (const auto tableSwitch = switchStartingAt.find(block); tableSwitch != switchStartingAt.end()) {
		out.push_back(switchStatement(tableSwitch->second));
		return std::nullopt;
	}
	if (const auto* loop = awaitForLoopWith(block, &AwaitForLoop::awaitBlock))
		return writeAwaitFor(*loop, out);
	if (blocks[block].branch)
		if (const auto consumedBranch = consumed.branchTargets.find(blocks[block].branch->terminatorAddr); consumedBranch != consumed.branchTargets.end())
			return writeJump(block, code.BlockOf(consumedBranch->second), out);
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
		DartStatement ifStatement{ .kind = DartStatement::If, .condition = conditionOfBlock[block].Negated(), .instructionAddrs = instructionsOfCondition[block], .variablesRead = variablesOf(valuesReadByCondition[block]) };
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
	const auto assignmentOf = [&](SsaValue* value) -> const auto& { return values.Joined().VariableOf(value).assignmentAfterBlock.at(from); };
	std::erase_if(pending, [&](SsaValue* value) { return assignmentOf(value).value.text == DartText(); });
	const bool isDeclaration = isLoopEnteredFromOnePlace(to) && !cfg.Dominates(to, from) && !isWrittenAfterOpenLoop(to);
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
		std::set<std::string> variablesRead;
		for (SsaValue* value : assigned) {
			newValues += (names.empty() ? "" : ", ") + assignmentOf(value).value.text;
			names.push_back(values.Joined().VariableOf(value).name);
			instructionAddrs.insert(assignmentOf(value).consumed.instructions.begin(), assignmentOf(value).consumed.instructions.end());
			variablesRead.merge(variablesOf(assignmentOf(value).consumed.VariablesRead()));
		}
		out.push_back({ .kind = DartStatement::Assign, .text = isDeclaration ? values.Joined().VariableOf(assigned.front()).type : "", .variables = std::move(names),
			.value = assigned.size() == 1 ? assignmentOf(assigned.front()).value : Expression{ "(" + newValues + ")", kPrimaryPrecedence }, .instructionAddrs = std::move(instructionAddrs), .variablesRead = std::move(variablesRead) });
	}
}

DartStatement BodyEmitter::switchStatement(const TableSwitch& tableSwitch) {
	const auto& [value, constants, coversWholeEnum] = tableSwitch.switched;
	const auto& targets = tableSwitch.jump->targets;
	std::vector<int> targetBlocks;
	std::map<int, std::vector<std::string>> constantsOfBlock;
	for (size_t i = 0; i < targets.size(); ++i) {
		const int target = code.BlockOf(targets[i]);
		if (target == tableSwitch.defaultBlock)
			continue;
		if (!constantsOfBlock.contains(target))
			targetBlocks.push_back(target);
		constantsOfBlock[target].push_back(constants[i]);
	}
	if (tableSwitch.defaultBlock)
		targetBlocks.push_back(*tableSwitch.defaultBlock);
	DartStatement statement{ .kind = DartStatement::Switch, .value = value, .instructionAddrs = tableSwitch.instructionAddrs, .variablesRead = variablesOf(tableSwitch.valuesRead) };
	for (const int target : targetBlocks) {
		DartStatement switchCase{ .kind = DartStatement::Case, .constants = std::move(constantsOfBlock[target]), .isDefault = target == tableSwitch.defaultBlock };
		const int from = *std::ranges::find_if(tableSwitch.blocks, [&](int block) { return std::ranges::count(blocks[block].succs, target) != 0; });
		writeFrom(writeJump(from, target, switchCase.body), switchCase.body);
		statement.body.push_back(std::move(switchCase));
	}
	statement.body = WithEqualCasesMerged(std::move(statement.body));
	// The value always has an entry in the table, but Dart only knows that when the cases cover a whole enum.
	if (!tableSwitch.defaultBlock && !coversWholeEnum)
		statement.body.back().isDefault = true;
	return statement;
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
	const auto isUnnamedInt = [&](uint64_t addr, const DartCall& call) {
		const auto load = code.InstructionAt(addr)->GetRegisterLoad();
		return !call.resultVariable && Immediate(load.value) && code.Reaching().defOf.contains({ addr, (int)load.reg });
	};
	for (const auto& [addr, call] : inBlock(callAt) | std::views::filter([&](const auto& entry) { return std::ranges::count(cfg.AwaitForLoops(), entry.first, &AwaitForLoop::streamStoreAddr) == 0 && !isUnnamedInt(entry.first, entry.second); }))
		statementAt.emplace(addr, call.resultVariable ? DartStatement{ .kind = DartStatement::Assign, .text = "final", .variables = { *call.resultVariable }, .timesRead = call.timesResultRead, .value = resultOf(call) }
			: DartStatement{ .kind = DartStatement::Simple, .text = call.text + ";" });
	for (const auto& [addr, store] : inBlock(storeAt))
		statementAt.emplace(addr, DartStatement{ .kind = DartStatement::Simple, .text = store + ";" });
	for (const auto& [addr, comment] : inBlock(unsetFieldCommentAt))
		statementAt.emplace(addr, DartStatement{ .kind = DartStatement::Simple, .text = comment });
	std::vector<DartStatement> statements;
	for (auto& [addr, statement] : statementAt) {
		statement.addr = addr;
		if (!statement.text.HasUnknownArguments() && !statement.value.text.HasUnknownArguments()) {
			statement.instructionAddrs = { addr };
			if (const auto others = instructionsOfStatement.find(addr); others != instructionsOfStatement.end())
				statement.instructionAddrs.insert(others->second.begin(), others->second.end());
		}
		if (const auto valuesRead = valuesReadByStatement.find(addr); valuesRead != valuesReadByStatement.end())
			statement.variablesRead = variablesOf(valuesRead->second);
		statements.push_back(std::move(statement));
	}
	return statements;
}

std::set<std::string> BodyEmitter::variablesOf(const std::set<SsaValue*>& valuesRead) const {
	std::set<std::string> variables;
	for (SsaValue* value : valuesRead)
		variables.insert(value->kind == SsaValue::SetByRuntime ? *values.NameOfCaughtObject(value->block, value->var.reg)
			: consumed.joinedValues.contains(value) ? values.Joined().VariableOf(value).name : *values.ResultVariable(value));
	return variables;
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
			const bool isUint32 = IsSetAsUnboxedInt(code, code.ValueReadAt(branch->Start(), branch->reg));
			const auto number = isUint32 ? values.Uint32At(branch->Start(), branch->reg, conditionConsumed) : values.ObjectAt(branch->Start(), branch->reg, conditionConsumed);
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
		const auto isBitSet = values.Conditions().BitTest(branch->Start(), branch->reg, int64_t{ 1 } << branch->bit, conditionConsumed);
		return isBitSet && branch->form == Form::Tbz ? std::optional(isBitSet->Negated()) : isBitSet;
	}
	case Form::Flags:
		return values.Conditions().ConditionReadBy(branch, branch->cc, conditionConsumed);
	}
	return std::nullopt;
}

bool BodyEmitter::endsWithCallFor(SsaValue* value, const std::vector<DartStatement>& statements) const {
	const auto variable = values.ResultVariable(value);
	return variable && callAt.contains(values.StatementAddr(value)) && !statements.empty() && statements.back().kind == DartStatement::Assign && statements.back().variables == std::vector{ *variable };
}

std::optional<Expression> BodyEmitter::takeCallAtEnd(SsaValue* value, std::vector<DartStatement>& out, DartStatement& reader) {
	if (value == nullptr || !endsWithCallFor(value, out))
		return std::nullopt;
	reader.instructionAddrs.merge(out.back().instructionAddrs);
	reader.variablesRead.merge(out.back().variablesRead);
	reader.variablesRead.erase(*values.ResultVariable(value));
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
		if (first.kind != DartStatement::Assign || first.variables != std::vector{ values.Joined().VariableOf(joinedValue).name } || first.value.text != DartText(*values.ResultVariable(value)))
			return;
		const bool isBool = first.value.isBool;
		first.value = resultOf(callAt.at(values.StatementAddr(value)));
		first.value.isBool |= isBool;
		takeCallAtEnd(value, statementsOfBlock, first);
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
	takeCallAtEnd(*result, out, ifStatement);
}

void BodyEmitter::writeReturn(int block, std::vector<DartStatement>& out) {
	DartStatement returned{ .kind = DartStatement::Return };
	const auto appendReturn = [&](Expression value) {
		returned.value = std::move(value);
		out.push_back(std::move(returned));
	};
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
			if (ILInstr* call = instructions[instructions.size() - 2].get(); IsThrow(call) || IsRethrow(call)) {
				returned = std::move(out.back());
				returned.kind = DartStatement::Return;
				out.pop_back();
				if (const auto thrownCall = takeCallAtEnd(code.ValueReadAt(call->Start(), A64::Register::R0), out, returned))
					returned.text = "throw " + thrownCall->text + ";";
				out.push_back(std::move(returned));
			}
		}
		return;
	}
	returned.instructionAddrs.insert(retAddr->second);
	if (code.Function().HasOnlyReturnsWithoutValue()) {
		returned.text = ReturnWithoutValue;
		returned.returnsConstant = true;
		out.push_back(std::move(returned));
		return;
	}
	if (asmWriter.Shows(retAddr->second)) {
		Consumed returnConsumed;
		const auto text = asmWriter.Write(code.InstructionAt(retAddr->second), returnConsumed);
		returned.variablesRead = variablesOf(returnConsumed.VariablesRead());
		if (text)
			appendReturn({ *text, kPrimaryPrecedence });
		else
			allReturnsWritten = false;
		return;
	}
	SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
	if (const auto resultVariable = values.ResultVariable(returnValue)) {
		stats.outcomes.push_back(EmitterOutcome::ReturnedCall);
		returned.variablesRead.insert(*resultVariable);
		const auto result = takeCallAtEnd(returnValue, out, returned).value_or(literal(*resultVariable));
		appendReturn(values.WritesIntConversion(returnValue) ? Expression{ WithIntConversion(*code.DefinitionOf(returnValue), result.text), kPrimaryPrecedence } : result);
		return;
	}
	if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
		stats.outcomes.push_back(computed->second.outcome);
		returned.instructionAddrs.insert(computed->second.instructionAddrs.begin(), computed->second.instructionAddrs.end());
		returned.variablesRead = variablesOf(computed->second.valuesRead);
		appendReturn(computed->second.value);
		return;
	}

	const ReturnValueRender value = RenderReturnValue(code, returnValue);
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
	returned.returnsConstant = value.kind != ReturnValueKind::Param;
	appendReturn(literal(value.text));
}

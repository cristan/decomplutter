#include "pch.h"
#include "AwaitForLoop.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <optional>
#include <ranges>

namespace {

constexpr uint32_t kSubscription = OffsetInGenericClass(1);
constexpr uint32_t kStateData = OffsetInGenericClass(2);
constexpr uint32_t kHasValue = OffsetInGenericClass(3);

bool readsOrChangesField(ILInstr* il) {
	return il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField || (callsOrStoresField(il) && il->Kind() != ILInstr::Return);
}

class AwaitForLoopFinder {
public:
	AwaitForLoopFinder(const FunctionInstructions& code, int header)
		: code(code), cfg(code.Cfg()), blocks(cfg.Blocks()), loop{ .header = header } {}

	std::optional<AwaitForLoop> Find() {
		return findIterator() && findNextEvent() && findCatchBlock() && findCancels() ? std::optional(loop) : std::nullopt;
	}

private:
	const FunctionInstructions& code;
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	AwaitForLoop loop;
	const SsaValue* iterator = nullptr;

	bool loadsFieldOfIterator(const LoadFieldInstr* load, uint32_t offset) const {
		return load != nullptr && load->offset == offset && code.ValueReadAt(load->Start(), load->objReg) == iterator;
	}

	void add(ILInstr* il) { loop.instructionAddrs.insert(il->Start()); }

	void addBlock(int block) {
		for (const auto& il : code.InstructionsIn(block))
			add(il.get());
	}

	// Returns where the block goes on if the iterator has no subscription, when that is what it checks at its end.
	std::optional<int> nextWithoutSubscription(int block) const {
		const auto branch = code.EqualityBranchAtEndOf(block);
		if (!branch || !branch->compare->rhs.IsNull())
			return std::nullopt;
		const auto* load = code.FieldLoadOf(code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg));
		return loadsFieldOfIterator(load, kSubscription) ? std::optional(code.BlockOf(branch->targetWhereEqual)) : std::nullopt;
	}

	std::optional<uint64_t> targetWhenTrue(int block) const {
		if (const auto compared = code.EqualityBranchAtEndOf(block))
			return compared->targetWhereEqual;
		const auto* branch = code.InstructionOfKindAt<ConditionalBranchInstr>(code.InstructionsIn(block).back()->Start(), ILInstr::ConditionalBranch);
		if (branch == nullptr || branch->form != ConditionalBranchInstr::Form::Tbnz || branch->bit != dart::kBoolValueBitPosition)
			return std::nullopt;
		return branch->falseTarget;
	}

	void hideOtherEdge(int block, int next) {
		for (const int succ : blocks[block].succs)
			if (succ != next)
				loop.hiddenEdges.insert({ block, succ });
	}

	bool findIterator() {
		auto preds = cfg.ReachablePreds(loop.header);
		std::erase_if(preds, [&](int pred) { return cfg.Dominates(loop.header, pred); });
		if (preds.size() != 1)
			return false;
		const auto instructions = code.InstructionsIn(preds.front());
		const auto allocation = std::ranges::find_if(instructions | std::views::reverse, [](const auto& il) { return IsCallTo(il.get(), "Allocate_StreamIteratorStub"); });
		if (allocation == instructions.rend())
			return false;
		iterator = code.ResultOfCallAt((*allocation)->Start());
		add(allocation->get());
		for (const auto& il : std::ranges::subrange(allocation.base(), instructions.end())) {
			if (!callsOrStoresField(il.get()))
				continue;
			const auto* store = code.InstructionOfKindAt<StoreFieldInstr>(il->Start(), ILInstr::StoreField);
			if (store == nullptr || code.ValueReadAt(store->Start(), store->objReg) != iterator)
				return false;
			if (store->offset == kStateData)
				loop.streamStoreAddr = store->Start();
			add(il.get());
		}
		return loop.streamStoreAddr != 0;
	}

	bool findNextEvent() {
		// The check for stack overflow ends the header.
		const int subscriptionBlock = blocks[loop.header].succs.front();
		const auto firstTime = nextWithoutSubscription(subscriptionBlock);
		if (!firstTime)
			return false;
		loop.awaitBlock = blocks[*firstTime].succs.front();
		const auto hasNext = targetWhenTrue(loop.awaitBlock);
		if (!hasNext)
			return false;
		loop.bodyBlock = code.BlockOf(*hasNext);
		const auto& succs = blocks[loop.awaitBlock].succs;
		loop.blockAfter = *std::ranges::find_if(succs, [&](int succ) { return succ != loop.bodyBlock; });

		auto* hasValue = code.InstructionOfKindAt<ConditionalBranchInstr>(code.InstructionsIn(loop.bodyBlock).back()->Start(), ILInstr::ConditionalBranch);
		if (hasValue == nullptr)
			return false;
		auto* hasValueLoad = code.FieldLoadOf(code.ValueReadAt(hasValue->Start(), hasValue->reg));
		const int eventBlock = code.BlockOf(hasValue->falseTarget);
		auto* event = code.InstructionOfKindAt<LoadFieldInstr>(blocks[eventBlock].startAddr, ILInstr::LoadField);
		if (!loadsFieldOfIterator(hasValueLoad, kHasValue) || !loadsFieldOfIterator(event, kStateData))
			return false;
		loop.eventLoadAddr = event->Start();
		add(hasValueLoad);
		add(hasValue);
		add(event);
		hideOtherEdge(subscriptionBlock, *firstTime);
		hideOtherEdge(loop.bodyBlock, eventBlock);
		for (const int block : { loop.header, subscriptionBlock, *firstTime, loop.awaitBlock })
			addBlock(block);
		return true;
	}

	bool findCatchBlock() {
		const auto& calls = cfg.ReachableCallsInTry();
		const auto awaitCall = std::ranges::find(calls, loop.awaitBlock, &ReachableCallInTry::block);
		if (awaitCall == calls.end())
			return false;
		loop.catchBlock = awaitCall->catchBlock;
		const auto next = nextWithoutSubscription(loop.catchBlock);
		if (!next)
			return false;
		// The inlined `cancel()` of an explicit `StreamIterator` stores fields before it checks the subscription.
		for (const int block : { loop.catchBlock, *next })
			for (const auto& il : code.InstructionsIn(block)) {
				if (IsRethrow(il.get()))
					loop.rethrowAddr = il->Start();
				else if (callsOrStoresField(il.get()))
					return false;
				add(il.get());
			}
		hideOtherEdge(loop.catchBlock, *next);
		return loop.rethrowAddr != 0;
	}

	// Hides the cancelling that starts at the end of the block, and returns the block after it.
	std::optional<int> addCancel(int block) {
		const auto next = nextWithoutSubscription(block);
		if (!next)
			return std::nullopt;
		const auto branch = code.EqualityBranchAtEndOf(block);
		add(code.InstructionAt(code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg)->defAddr));
		add(branch->compare);
		add(code.InstructionsIn(block).back().get());
		hideOtherEdge(block, *next);
		return next;
	}

	bool findCancels() {
		std::set<int> visited;
		for (std::vector<std::pair<int, bool>> pending{ { loop.bodyBlock, false } }; !pending.empty(); ) {
			const auto [block, isCancelled] = pending.back();
			pending.pop_back();
			if (!cfg.Dominates(loop.bodyBlock, block) || !visited.insert(block).second)
				continue;
			// Dart inside the loop runs before the cancelling, which can call code that changes fields.
			if (isCancelled && std::ranges::any_of(code.InstructionsIn(block), [](const auto& il) { return readsOrChangesField(il.get()); }))
				return false;
			if (const auto next = isCancelled ? std::nullopt : addCancel(block))
				pending.push_back({ *next, true });
			else
				for (const int succ : blocks[block].SuccsAndCatchBlocks())
					pending.push_back({ succ, isCancelled });
		}
		return addCancel(loop.blockAfter).has_value();
	}
};

class AwaitFor : public Operation {
public:
	AwaitFor(std::set<uint64_t> instructionAddrs, const StoreFieldInstr* streamStore, SsaValue* stream, std::unique_ptr<TypeCheck> eventCheck)
		: Operation(std::move(instructionAddrs), streamStore->Start(), nullptr, "event"), streamStore(streamStore), stream(stream), eventCheck(std::move(eventCheck)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto streamText = writeValue(StatementAddr(), streamStore->valReg, consumed);
		const auto eventType = eventCheck != nullptr ? eventCheck->TypeText(writeValue, writeClassName, consumed) : std::nullopt;
		if (!streamText)
			return std::nullopt;
		return DartCall{ .text = streamText->text, .precedence = streamText->precedence, .createdType = eventType ? eventType->String() : std::nullopt };
	}

	std::vector<SsaValue*> ReadValues() const override { return { stream }; }
	const TypeCheck* WrittenTypeCheck() const override { return eventCheck.get(); }

private:
	const StoreFieldInstr* streamStore;
	SsaValue* stream;
	std::unique_ptr<TypeCheck> eventCheck;
};

}  // namespace

std::vector<AwaitForLoop> FindAwaitForLoops(const FunctionInstructions& code) {
	std::vector<AwaitForLoop> loops;
	for (const int block : code.Cfg().PostOrder())
		if (code.AllLoops().StartingAt(block) != nullptr)
			if (auto loop = AwaitForLoopFinder(code, block).Find())
				loops.push_back(std::move(*loop));
	return loops;
}

std::unique_ptr<Operation> FindStreamOf(const AwaitForLoop& loop, const FunctionInstructions& code, FunctionContexts& contexts) {
	const auto* streamStore = code.InstructionOfKindAt<StoreFieldInstr>(loop.streamStoreAddr, ILInstr::StoreField);
	auto instructionAddrs = loop.instructionAddrs;
	std::unique_ptr<TypeCheck> eventCheck;
	for (const auto& il : code.All()) {
		const auto* test = code.InstructionOfKindAt<TestTypeInstr>(il->Start(), ILInstr::TestType);
		auto check = test != nullptr ? FindTypeCheck(code, test, contexts) : nullptr;
		if (check == nullptr || check->ReadValues() != std::vector{ check->Value() } || check->Value()->defAddr != loop.eventLoadAddr || code.BlockOf(check->StatementAddr()) != code.BlockOf(loop.eventLoadAddr)
			|| code.AnyInstructionBetween(loop.eventLoadAddr, check->StatementAddr(), callsOrStoresField))
			continue;
		instructionAddrs.insert(check->InstructionAddrs().begin(), check->InstructionAddrs().end());
		eventCheck = std::move(check);
		break;
	}
	return std::make_unique<AwaitFor>(std::move(instructionAddrs), streamStore, code.ValueReadAt(streamStore->Start(), streamStore->valReg), std::move(eventCheck));
}

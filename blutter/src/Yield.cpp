#include "pch.h"
#include "Yield.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <optional>
#include <ranges>

namespace {

constexpr uint32_t kCurrentOfIterator = OffsetInGenericClass(4);
constexpr uint32_t kYieldStarIterableOfIterator = OffsetInGenericClass(5);
constexpr uint32_t kSuspendStateInFrame = -dart::kWordSize;

// Returns the last call or field store before the instruction in its block, or null.
ILInstr* callOrStoreBefore(const FunctionInstructions& code, const ILInstr* il) {
	const auto before = code.InstructionsBetween(code.Cfg().Blocks()[code.BlockOf(il->Start())].startAddr, il->Start()) | std::views::reverse;
	const auto last = std::ranges::find_if(before, [](const auto& other) { return callsOrStoresField(other.get()) || other->Kind() == ILInstr::InitAsync; });
	return last != before.end() ? last->get() : nullptr;
}

// Returns the addresses of the instructions that load the object from the function's suspend state: its iterator or the controller of its stream.
std::set<uint64_t> loadFromSuspendState(const FunctionInstructions& code, const SsaValue* object) {
	const auto* load = object != nullptr ? code.FieldLoadOf(object) : nullptr;
	if (load == nullptr || load->offset != dart::SuspendState::function_data_offset() - dart::kHeapObjectTag)
		return {};
	const auto* stateLoad = code.FieldLoadOf(code.ValueReadAt(load->Start(), load->objReg));
	if (stateLoad == nullptr || stateLoad->offset != kSuspendStateInFrame)
		return {};
	const auto* add = code.DefinitionOf(code.ValueReadAt(stateLoad->Start(), stateLoad->objReg));
	return { (uint64_t)add->Start(), (uint64_t)stateLoad->Start(), (uint64_t)load->Start() };
}

std::optional<Yield> syncYieldBefore(const FunctionInstructions& code, const ILInstr* suspension) {
	ILInstr* last = callOrStoreBefore(code, suspension);
	const auto* store = last != nullptr ? code.InstructionOfKindAt<StoreFieldInstr>(last->Start(), ILInstr::StoreField) : nullptr;
	if (store == nullptr || (store->offset != kCurrentOfIterator && store->offset != kYieldStarIterableOfIterator))
		return std::nullopt;
	auto instructionAddrs = loadFromSuspendState(code, code.ValueReadAt(store->Start(), store->objReg));
	if (instructionAddrs.empty())
		return std::nullopt;
	instructionAddrs.insert({ (uint64_t)store->Start(), (uint64_t)suspension->Start() });
	for (const auto& il : code.InstructionsBetween(store->Start(), suspension->Start()))
		if (il->Kind() == ILInstr::WriteBarrier)
			instructionAddrs.insert(il->Start());
	return Yield{ (uint64_t)store->Start(), (uint64_t)store->Start(), store->valReg, store->offset == kYieldStarIterableOfIterator, std::move(instructionAddrs), {} };
}

bool onlyReturns(const FunctionInstructions& code, int block) {
	const auto& blocks = code.Cfg().Blocks();
	const auto doesNothing = [&](int visited) {
		return std::ranges::none_of(code.InstructionsIn(visited), [](const auto& il) { return callsOrStoresField(il.get()) || il->Kind() == ILInstr::StoreArrayElement; });
	};
	while (doesNothing(block) && blocks[block].succs == std::vector{ code.Cfg().Ipdom()[block] })
		block = blocks[block].succs.front();
	return doesNothing(block) && code.InstructionsIn(block).back()->Kind() == ILInstr::Return;
}

std::optional<Yield> asyncYieldBefore(const FunctionInstructions& code, const ILInstr* suspension) {
	const int blockAfterAdding = code.BlockOf(suspension->Start());
	const auto preds = code.Cfg().ReachablePreds(blockAfterAdding);
	if (preds.size() != 1)
		return std::nullopt;
	const auto* addingBranch = code.InstructionOfKindAt<ConditionalBranchInstr>(code.InstructionsIn(preds.front()).back()->Start(), ILInstr::ConditionalBranch);
	using Form = ConditionalBranchInstr::Form;
	if (addingBranch == nullptr || (addingBranch->form != Form::Tbz && addingBranch->form != Form::Tbnz) || addingBranch->bit != dart::kBoolValueBitPosition)
		return std::nullopt;
	const auto* isCancelled = code.ValueReadAt(addingBranch->Start(), addingBranch->reg);
	ILInstr* call = isCancelled != nullptr ? code.DefinitionOf(isCancelled) : nullptr;
	const auto* callee = calledFunction(call);
	const auto name = callee != nullptr ? callee->FullName() : "";
	const bool isYieldStar = name == "[dart:async] _AsyncStarStreamController::addStream";
	if (!isYieldStar && name != "[dart:async] _AsyncStarStreamController::add")
		return std::nullopt;
	const auto yielded = code.ReadOfStackArgument(call, 0);
	const auto controller = code.ReadOfStackArgument(call, 1);
	const auto branchAfterSuspension = code.EqualityBranchAtEndOf(blockAfterAdding);
	if (!yielded || !controller || !branchAfterSuspension || code.ValueReadAt(branchAfterSuspension->compare->Start(), branchAfterSuspension->compare->lhs.reg) != code.ResultOfCallAt(suspension->Start()))
		return std::nullopt;
	auto instructionAddrs = loadFromSuspendState(code, code.ValueOf(*controller));
	const int returnAfterAdding = code.BlockOf(addingBranch->form == Form::Tbz ? addingBranch->trueTarget : addingBranch->falseTarget);
	const int returnAfterSuspension = code.BlockOf(branchAfterSuspension->targetWhereEqual);
	if (instructionAddrs.empty() || !onlyReturns(code, returnAfterAdding) || !onlyReturns(code, returnAfterSuspension))
		return std::nullopt;
	instructionAddrs.insert({ yielded->addr, (uint64_t)call->Start(), (uint64_t)addingBranch->Start(), (uint64_t)suspension->Start(),
		(uint64_t)branchAfterSuspension->compare->Start(), (uint64_t)code.InstructionsIn(blockAfterAdding).back()->Start() });
	return Yield{ (uint64_t)call->Start(), yielded->addr, yielded->reg, isYieldStar, std::move(instructionAddrs), { { preds.front(), returnAfterAdding }, { blockAfterAdding, returnAfterSuspension } } };
}

class YieldOperation : public Operation {
public:
	YieldOperation(const Yield& yield, FilledArray::Element yielded)
		: Operation(yield.instructionAddrs, yield.storeOrCallAddr, nullptr, ""), keyword(yield.isYieldStar ? "yield* " : "yield "), yielded(std::move(yielded)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto text = ElementText(yielded, writeValue, consumed);
		return text ? std::optional(DartCall{ keyword + *text }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return yielded.value != nullptr ? std::vector{ yielded.value } : std::vector<SsaValue*>{}; }

private:
	const std::string keyword;
	const FilledArray::Element yielded;
};

}  // namespace

bool StartsGenerator(const FunctionInstructions& code, ILInstr* call) {
	if (IsCallTo(call, "SuspendSyncStarAtStartStub"))
		return true;
	ILInstr* before = callOrStoreBefore(code, call);
	if (before == nullptr)
		return false;
	return IsCallTo(call, "YieldAsyncStarStub") ? before->Kind() == ILInstr::InitAsync || IsInitAsyncCall(before)
		: clonesContext(call) && IsCallTo(before, "SuspendSyncStarAtStartStub");
}

std::vector<Yield> FindYields(const FunctionInstructions& code) {
	std::vector<Yield> yields;
	for (ILInstr* il : code.All()) {
		const bool isInAsyncFunction = IsCallTo(il, "YieldAsyncStarStub");
		if ((!isInAsyncFunction && !IsCallTo(il, "SuspendSyncStarAtYieldStub")) || !code.IsReachable(il->Start()) || StartsGenerator(code, il))
			continue;
		auto yield = isInAsyncFunction ? asyncYieldBefore(code, il) : syncYieldBefore(code, il);
		if (!yield)
			return {};
		yields.push_back(std::move(*yield));
	}
	return yields;
}

std::unique_ptr<Operation> OperationOf(const Yield& yield, const FunctionInstructions& code) {
	return std::make_unique<YieldOperation>(yield, StoredElement(code, yield.valueReadAddr, yield.valueReg));
}

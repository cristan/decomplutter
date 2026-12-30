#include "pch.h"
#include "RegisterArgumentCounts.h"
#include "ArgumentCountNarrower.h"
#include "DartApp.h"
#include "DispatchedMembers.h"
#include "FrameValues.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "Ssa.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <utility>
#include <vector>

// See Function::MaxNumberOfParametersInRegisters of the Dart SDK.
static bool takesArgumentsOnStack(const DartFunction& dartFn)
{
	switch (dart::Function::Handle(dartFn.Ptr()).kind()) {
	case dart::UntaggedFunction::kClosureFunction:
	case dart::UntaggedFunction::kImplicitClosureFunction:
	case dart::UntaggedFunction::kNoSuchMethodDispatcher:
	case dart::UntaggedFunction::kInvokeFieldDispatcher:
	case dart::UntaggedFunction::kDynamicInvocationForwarder:
	case dart::UntaggedFunction::kMethodExtractor:
	case dart::UntaggedFunction::kFfiTrampoline:
	case dart::UntaggedFunction::kFieldInitializer:
		return true;
	default:
		return false;
	}
}

static void shareArgumentCounts(const std::vector<ArgumentsInRegisters*>& callsAtOffset)
{
	std::set<std::pair<int, int>> rangesWithoutDoubles;
	for (const auto* call : callsAtOffset)
		if (call->maxInFpuRegisters == 0)
			rangesWithoutDoubles.insert({ call->MinInCpuRegisters(), call->maxInCpuRegisters });
	for (auto* call : callsAtOffset) {
		const bool passesArgumentsOnStack = call->maxInCpuRegisters == 0;
		const auto mayPassAsMany = [&](const std::pair<int, int>& range) { return passesArgumentsOnStack || (range.first <= call->maxInCpuRegisters && call->MinInCpuRegisters() <= range.second); };
		if (call->writtenFpuRegisterIndexes.empty() && std::ranges::any_of(rangesWithoutDoubles, mayPassAsMany))
			call->maxInFpuRegisters = 0;
	}
	std::set<int> counts;
	for (const auto* call : callsAtOffset)
		if (call->MinInCpuRegisters() == call->maxInCpuRegisters && call->maxInFpuRegisters == 0)
			counts.insert(call->maxInCpuRegisters);
	for (auto* call : callsAtOffset) {
		const auto first = counts.lower_bound(call->MinInCpuRegisters());
		if (first == counts.end() || *first > call->maxInCpuRegisters || (std::next(first) != counts.end() && *std::next(first) <= call->maxInCpuRegisters))
			continue;
		call->writtenCpuRegisterIndexes.insert(*first - 1);
		call->maxInCpuRegisters = *first;
	}
}

struct CallOnReceiver {
	const ILInstr* call;
	ArgumentsInRegisters* passed;
};

// Groups calls on the same object with the first of them, which runs before the others on every path.
static std::vector<std::vector<ArgumentsInRegisters*>> callsGroupedByFirst(const std::vector<CallOnReceiver>& callsOnReceiver, const FunctionCfg& cfg)
{
	const auto runsBefore = [&](const ILInstr* first, const ILInstr* second) {
		const int firstBlock = cfg.BlockOf(first->Start()), secondBlock = cfg.BlockOf(second->Start());
		return firstBlock == secondBlock ? first->Start() < second->Start() : cfg.Dominates(firstBlock, secondBlock);
	};
	std::map<const ILInstr*, std::vector<ArgumentsInRegisters*>> callsByFirst;
	for (const auto& [call, passed] : callsOnReceiver) {
		const ILInstr* first = call;
		for (const auto& other : callsOnReceiver)
			if (runsBefore(other.call, first))
				first = other.call;
		callsByFirst[first].push_back(passed);
	}
	const auto groups = callsByFirst | std::views::values;
	return { groups.begin(), groups.end() };
}

// Calls with one offset on the same object run the same method, so they pass equally many arguments.
static void shareArgumentCountsOnReceiver(const std::vector<ArgumentsInRegisters*>& callsOnReceiver)
{
	for (const auto& order : argumentRegisterOrders()) {
		std::set<int> indexes;
		for (const auto* call : callsOnReceiver)
			indexes.insert((call->*order.indexesWithArgument).begin(), (call->*order.indexesWithArgument).end());
		const int max = std::ranges::min(callsOnReceiver | std::views::transform(order.maxArguments));
		for (auto* call : callsOnReceiver) {
			call->*order.indexesWithArgument = indexes;
			call->*order.maxArguments = max;
		}
	}
}

static void intersectArgumentCounts(const std::vector<ArgumentsInRegisters*>& callsAtOffset)
{
	std::vector<ArgumentsInRegisters*> callsWithoutDoubles;
	std::ranges::copy_if(callsAtOffset, std::back_inserter(callsWithoutDoubles), [](const auto* call) { return call->maxInCpuRegisters != 0 && call->maxInFpuRegisters == 0; });
	if (callsWithoutDoubles.empty())
		return;
	const auto maxWithLeftovers = [](const ArgumentsInRegisters* call) { return call->maxInCpuRegisters + call->possibleLeftoverCount; };
	const int min = std::ranges::max(callsWithoutDoubles | std::views::transform(&ArgumentsInRegisters::MinInCpuRegisters));
	const int max = std::ranges::min(callsWithoutDoubles | std::views::transform(maxWithLeftovers));
	// Methods with different names can have the same offset, so a likely leftover in one call can be an argument in another.
	if (min > std::ranges::min(callsWithoutDoubles | std::views::transform(&ArgumentsInRegisters::maxInCpuRegisters)))
		return;
	for (auto* call : callsWithoutDoubles) {
		call->writtenCpuRegisterIndexes.insert(min - 1);
		call->maxInCpuRegisters = std::min(call->maxInCpuRegisters, max);
		call->possibleLeftoverCount = std::min(call->possibleLeftoverCount, max - call->maxInCpuRegisters);
	}
}

namespace {

struct DispatchCall {
	int64_t offset;
	ArgumentsInRegisters* passed;
	std::optional<int> firstPossibleLeftoverIndex;
};

struct ArgumentRegister {
	int ArgumentsInRegisters::* maxArguments;
	int index;
};

struct ArgumentsAtCall {
	ArgumentsInRegisters inRegisters;
	std::vector<ArgumentRegister> heldSinceEntry;
};

// An argument that a function can only pass on when its own callers pass it in the same register.
struct HeldArgument {
	const ArgumentsInRegisters* ofCaller;
	ArgumentsInRegisters* passed;
	ArgumentRegister reg;
};

struct RecordedCalls {
	std::unordered_map<uint64_t, ArgumentsInRegisters> argumentsOfDispatchCall;
	std::vector<DispatchCall> dispatchCalls;
	std::vector<std::vector<ArgumentsInRegisters*>> dispatchCallsOfSameMethod;
	std::vector<HeldArgument> heldSinceEntry;
	std::set<ArgumentsInRegisters*> passingOnStackWithoutDescriptor;
	std::set<DartFunction*> calledFunctionsWithoutAnalysis;
	std::map<DartFunction*, int> registerCountsInDescriptors;
};

} // namespace

static bool lowerMaxArguments(ArgumentsInRegisters& arguments, int ArgumentsInRegisters::* maxArguments, int count)
{
	return std::exchange(arguments.*maxArguments, std::min(arguments.*maxArguments, count)) > count;
}

static ArgumentsAtCall argumentsInRegistersAt(const FunctionInstructions& code, const ILInstr* call, const std::set<int>& registersWithoutArgument)
{
	ArgumentsAtCall arguments;
	auto& [passed, heldSinceEntry] = arguments;
	for (const auto& [registers, maxArguments, indexesWithArgument] : argumentRegisterOrders()) {
		for (int index = 0; index < (int)registers.size(); ++index) {
			const auto reg = registers[index];
			if (code.HoldsValueMadeFor(call, reg)) {
				passed.withValueMadeForCall.insert((int)reg);
				// Arguments fill the registers in order, so the registers before this one hold arguments too.
				for (int earlierIndex = 0; earlierIndex < index; ++earlierIndex)
					(passed.*indexesWithArgument).insert(earlierIndex);
			}
			if (code.IsWrittenOnlyFor(call, reg))
				(passed.*indexesWithArgument).insert(index);
			else if (registersWithoutArgument.contains((int)reg) || !code.MayHoldValueWrittenSinceCall(reg, call->Start(), true))
				lowerMaxArguments(passed, maxArguments, index);
			else if (!code.MayHoldValueWrittenSinceCall(reg, call->Start(), false))
				heldSinceEntry.push_back({ maxArguments, index });
		}
	}
	return arguments;
}

static std::optional<int> registerCountInDescriptor(const FunctionInstructions& code, const ILInstr* call)
{
	const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(call));
	if (descriptor.IsNull())
		return std::nullopt;
	const dart::ArgumentsDescriptor described(descriptor);
	return (int)(described.Count() - described.Size());
}

static ArgumentsAtCall argumentsOfDirectCall(const FunctionInstructions& code, const ILInstr* call, const DartFunction& callee, std::optional<int> countInDescriptor)
{
	if (countInDescriptor == 0)
		return { { .maxInCpuRegisters = 0, .maxInFpuRegisters = 0 } };
	auto arguments = argumentsInRegistersAt(code, call, {});
	if (kPassesArgumentsInRegisters && !callee.HasFunctionObject())
		if (const auto* constant = code.ConstantReadAt(call->Start(), A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] }); constant != nullptr && constant->RawTypeId() == dart::kTypeArgumentsCid)
			arguments.inRegisters.typeArgumentCount = (int)static_cast<const VarTypeArgument*>(constant)->typeArgs.Length();
	return arguments;
}

static void addArgumentsOfCall(ArgumentsInRegisters& ofFunction, const ArgumentsInRegisters& ofCall)
{
	for (const auto& order : argumentRegisterOrders()) {
		(ofFunction.*order.indexesWithArgument).insert((ofCall.*order.indexesWithArgument).begin(), (ofCall.*order.indexesWithArgument).end());
		lowerMaxArguments(ofFunction, order.maxArguments, ofCall.*order.maxArguments);
	}
	ofFunction.withValueMadeForCall.insert(ofCall.withValueMadeForCall.begin(), ofCall.withValueMadeForCall.end());
	if (ofCall.typeArgumentCount)
		ofFunction.typeArgumentCount = std::min(ofFunction.typeArgumentCount.value_or(*ofCall.typeArgumentCount), *ofCall.typeArgumentCount);
}

static ArgumentsAtCall argumentsOfDispatchCall(const FunctionInstructions& code, const ILInstr* call, const FrameValues& frameValues)
{
	auto arguments = argumentsInRegistersAt(code, call, frameValues.RegistersWithoutArgumentOf(call));
	arguments.inRegisters.writtenCpuRegisterIndexes.insert(0);
	if (code.HasStackArguments(call))
		arguments.inRegisters.maxInCpuRegisters = 0;
	return arguments;
}

static DartFunction* analyzedFunctionOf(dart::FunctionPtr method, const DartApp& app)
{
	auto* fn = app.FunctionOf(dart::Function::Handle(method));
	return fn != nullptr && !fn->IsStub() && fn->AsFunction()->GetAnalyzedData() != nullptr ? fn->AsFunction() : nullptr;
}

static std::optional<int> firstPossibleLeftoverIndex(const FunctionInstructions& code, const GdtCallInstr* call, const ArgumentsInRegisters& passed)
{
	const auto& members = code.App().DispatchTable().MembersAt(call->Offset());
	const auto isReadByMember = [&](A64::Register reg) {
		return std::ranges::any_of(members | std::views::values, [&](const auto& methods) {
			return std::ranges::any_of(methods, [&](dart::FunctionPtr method) {
				auto* analyzed = analyzedFunctionOf(method, code.App());
				if (analyzed == nullptr)
					return false;
				const auto readRegisters = ArgumentRegistersReadBy(*analyzed);
				return std::ranges::find(readRegisters, reg) != readRegisters.end();
			});
		});
	};
	for (int index = passed.MinInCpuRegisters(); index < passed.maxInCpuRegisters; ++index)
		if (const A64::Register reg{ dart::DartCallingConvention::kCpuRegistersForArgs[index] }; code.IsLeftoverOfCopiedArgument(call, reg) && !isReadByMember(reg))
			return index;
	return std::nullopt;
}

static void addHeldSinceEntry(std::vector<HeldArgument>& heldSinceEntry, const ArgumentsAtCall& arguments, DartFunction& caller, ArgumentsInRegisters& passed)
{
	for (const auto& reg : arguments.heldSinceEntry)
		heldSinceEntry.push_back({ &caller.ArgumentsFromCallers(), &passed, reg });
}

// Records what each direct call shows on its own, in the ArgumentsFromCallers of the function it calls.
static void recordDirectCalls(DartFunction& caller, const FunctionInstructions& code, RecordedCalls& recorded)
{
	for (const auto& il : caller.GetAnalyzedData()->il_insns) {
		auto* callee = calledFunction(il.get());
		if (callee == nullptr || !code.IsReachable(il->Start()))
			continue;
		const auto countInDescriptor = registerCountInDescriptor(code, il.get());
		const auto arguments = argumentsOfDirectCall(code, il.get(), *callee, countInDescriptor);
		auto& passed = callee->ArgumentsFromCallers();
		addArgumentsOfCall(passed, arguments.inRegisters);
		addHeldSinceEntry(recorded.heldSinceEntry, arguments, caller, passed);
		if (callee->GetAnalyzedData() == nullptr)
			recorded.calledFunctionsWithoutAnalysis.insert(callee);
		if (countInDescriptor)
			recorded.registerCountsInDescriptors[callee] = std::max(recorded.registerCountsInDescriptors[callee], *countInDescriptor);
		else if (code.HasStackArguments(il.get()))
			recorded.passingOnStackWithoutDescriptor.insert(&passed);
	}
}

static void recordDispatchCalls(DartFunction& caller, const FunctionCfg& cfg, const FunctionInstructions& code, RecordedCalls& recorded)
{
	std::optional<FrameValues> frameValues;
	std::map<std::pair<int64_t, uint64_t>, std::vector<CallOnReceiver>> callsOnReceiver;
	for (const auto& il : caller.GetAnalyzedData()->il_insns) {
		if (il->Kind() != ILInstr::GdtCall || !code.IsReachable(il->Start()))
			continue;
		const auto* call = static_cast<GdtCallInstr*>(il.get());
		if (!frameValues)
			frameValues.emplace(code);
		const auto arguments = argumentsOfDispatchCall(code, call, *frameValues);
		auto& passed = recorded.argumentsOfDispatchCall[call->Start()];
		addArgumentsOfCall(passed, arguments.inRegisters);
		addHeldSinceEntry(recorded.heldSinceEntry, arguments, caller, passed);
		recorded.dispatchCalls.push_back({ call->Offset(), &passed, firstPossibleLeftoverIndex(code, call, passed) });
		const auto receiver = frameValues->ValueAtCall(call, A64::Register::R1);
		if (receiver && !registerCountInDescriptor(code, call) && !code.HasStackArguments(call))
			callsOnReceiver[{ call->Offset(), *receiver }].push_back({ call, &passed });
	}
	for (const auto& calls : callsOnReceiver | std::views::values)
		std::ranges::copy(callsGroupedByFirst(calls, cfg), std::back_inserter(recorded.dispatchCallsOfSameMethod));
}

static RecordedCalls recordCalls(const DartApp& app)
{
	RecordedCalls recorded;
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		const auto cfg = FunctionCfg::Build(*dartFn->GetAnalyzedData());
		if (cfg.IsIrreducible())
			continue;
		const SsaReachingDefs noReachingDefs;
		const FunctionInstructions code(cfg, *dartFn->GetAnalyzedData(), noReachingDefs);
		recordDirectCalls(*dartFn, code, recorded);
		recordDispatchCalls(*dartFn, cfg, code, recorded);
	}
	return recorded;
}

static void removeArgumentsCallersLack(const std::vector<HeldArgument>& heldSinceEntry, const std::set<ArgumentsInRegisters*>& passingOnStackWithoutDescriptor)
{
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& [ofCaller, passed, reg] : heldSinceEntry)
			if (ofCaller->*reg.maxArguments <= reg.index)
				changed |= lowerMaxArguments(*passed, reg.maxArguments, reg.index);
		// Without an arguments descriptor, the stack holds either all arguments or those that don't fit in the registers.
		for (auto* passed : passingOnStackWithoutDescriptor) {
			const bool mayFillRegisters = passed->maxInCpuRegisters == (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) || passed->maxInFpuRegisters == (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs);
			if (!mayFillRegisters) {
				changed |= lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInCpuRegisters, 0);
				changed |= lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInFpuRegisters, 0);
			}
		}
	}
}

static void narrowArgumentCounts(DartApp& app, RecordedCalls& calls)
{
	removeArgumentsCallersLack(calls.heldSinceEntry, calls.passingOnStackWithoutDescriptor);
	ArgumentCountNarrower narrower(app, calls.calledFunctionsWithoutAnalysis, calls.argumentsOfDispatchCall);
	narrower.AddReadArguments();
	narrower.LimitToDeclaredParameters(app);
	removeArgumentsCallersLack(calls.heldSinceEntry, calls.passingOnStackWithoutDescriptor);
	for (auto* dartFn : app.AllFunctions()) {
		auto& arguments = dartFn->ArgumentsFromCallers();
		arguments.maxPassedInCpuRegisters = arguments.maxInCpuRegisters;
		arguments.maxPassedInFpuRegisters = arguments.maxInFpuRegisters;
	}
	narrower.AddDescribedArguments(calls.registerCountsInDescriptors);
	// Removing unread arguments also lowers the maximum of a call that does fill the registers, which would then seem to pass all its arguments on the stack.
	std::erase_if(calls.passingOnStackWithoutDescriptor, [](const auto* passed) { return passed->MinInCpuRegisters() > 0; });
	while (narrower.RemoveUnreadArguments())
		removeArgumentsCallersLack(calls.heldSinceEntry, calls.passingOnStackWithoutDescriptor);
}

static bool methodAtOffsetMayTakeArgument(const DartApp& app, int64_t offset, int index)
{
	const auto& members = app.DispatchTable().MembersAt(offset);
	return members.empty() || std::ranges::any_of(members | std::views::values, [&](const auto& methods) {
		return std::ranges::any_of(methods, [&](dart::FunctionPtr method) {
			const auto highestCount = HighestArgumentCount(method, app);
			auto* analyzed = analyzedFunctionOf(method, app);
			return (!highestCount || index < *highestCount)
				&& (analyzed == nullptr || analyzed->ArgumentsFromCallers().registersMaybeRead.contains((int)dart::DartCallingConvention::kCpuRegistersForArgs[index]));
		});
	});
}

static void combineArgumentCountsAtOffsets(const std::vector<DispatchCall>& dispatchCalls, const DartApp& app)
{
	std::map<int64_t, std::vector<ArgumentsInRegisters*>> callsAtOffset;
	for (const auto& call : dispatchCalls)
		callsAtOffset[call.offset].push_back(call.passed);
	const auto shareCountsAtOffsets = [&] {
		for (const auto& [offset, calls] : callsAtOffset)
			if (!app.DispatchTable().MayRunUnrelatedMethodsAt(offset))
				shareArgumentCounts(calls);
	};
	shareCountsAtOffsets();
	for (const auto& [offset, passed, firstPossibleLeftoverIndex] : dispatchCalls)
		if (firstPossibleLeftoverIndex && passed->MinInCpuRegisters() <= *firstPossibleLeftoverIndex && !methodAtOffsetMayTakeArgument(app, offset, *firstPossibleLeftoverIndex))
			lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInCpuRegisters, *firstPossibleLeftoverIndex);
	shareCountsAtOffsets();
	for (const auto& [_, passed, firstPossibleLeftoverIndex] : dispatchCalls)
		if (firstPossibleLeftoverIndex && passed->MinInCpuRegisters() == *firstPossibleLeftoverIndex && passed->maxInCpuRegisters > *firstPossibleLeftoverIndex && passed->maxInFpuRegisters == 0)
			passed->possibleLeftoverCount = std::exchange(passed->maxInCpuRegisters, *firstPossibleLeftoverIndex) - *firstPossibleLeftoverIndex;
	for (const auto& [offset, calls] : callsAtOffset)
		if (!app.DispatchTable().UnrelatedMethodsOftenShare(offset))
			intersectArgumentCounts(calls);
}

std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsInRegisters(DartApp& app)
{
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr && dartFn->HasFunctionObject() && takesArgumentsOnStack(*dartFn))
			dartFn->ArgumentsFromCallers().maxInCpuRegisters = dartFn->ArgumentsFromCallers().maxInFpuRegisters = 0;
	auto calls = recordCalls(app);
	narrowArgumentCounts(app, calls);
	std::ranges::for_each(calls.dispatchCallsOfSameMethod, shareArgumentCountsOnReceiver);
	combineArgumentCountsAtOffsets(calls.dispatchCalls, app);
	return std::move(calls.argumentsOfDispatchCall);
}

std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsOfCallsIn(DartFunction& dartFn, const DartApp& app)
{
	RecordedCalls calls;
	const auto cfg = FunctionCfg::Build(*dartFn.GetAnalyzedData());
	if (!cfg.IsIrreducible()) {
		const SsaReachingDefs noReachingDefs;
		const FunctionInstructions code(cfg, *dartFn.GetAnalyzedData(), noReachingDefs);
		recordDirectCalls(dartFn, code, calls);
		recordDispatchCalls(dartFn, cfg, code, calls);
	}
	removeArgumentsCallersLack(calls.heldSinceEntry, calls.passingOnStackWithoutDescriptor);
	std::ranges::for_each(calls.dispatchCallsOfSameMethod, shareArgumentCountsOnReceiver);
	combineArgumentCountsAtOffsets(calls.dispatchCalls, app);
	return std::move(calls.argumentsOfDispatchCall);
}

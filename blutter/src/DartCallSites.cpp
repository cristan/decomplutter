#include "pch.h"
#include "DartDumper.h"
#include "ArgumentCountNarrower.h"
#include "DartEmitter.h"
#include "DartLiterals.h"
#include "DartSignature.h"
#include "DispatchedMembers.h"
#include "FrameValues.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "Disassembler.h"
#include "CodeAnalyzer.h"
#include "il.h"
#include "Ssa.h"
#include "DartApp.h"
#include <ranges>
#include <map>
#include <set>
#include <span>
#include <optional>

// Returns whether the caller reads the register after the call that ends at callEnd, before writing it or reaching a call or branch.
// With passesConditionalBranches, goes on as if those aren't taken.
static bool readsAfterCall(A64::Register reg, const std::vector<MachineInstr>& machineInstrs, uint64_t callEnd, bool passesConditionalBranches)
{
	static const std::set<unsigned int> conditionalBranches{ ARM64_INS_CBZ, ARM64_INS_CBNZ, ARM64_INS_TBZ, ARM64_INS_TBNZ };
	static const std::set<unsigned int> callsAndOtherBranches{ ARM64_INS_B, ARM64_INS_BL, ARM64_INS_BLR, ARM64_INS_BR, ARM64_INS_RET };
	for (auto instr = std::ranges::lower_bound(machineInstrs, callEnd, {}, &MachineInstr::addr); instr != machineInstrs.end(); ++instr) {
		if (instr->reads[reg])
			return true;
		const bool isConditional = conditionalBranches.contains(instr->id) || (instr->id == ARM64_INS_B && instr->cc != ARM64_CC_INVALID);
		if (instr->writes[reg] || (isConditional ? !passesConditionalBranches : callsAndOtherBranches.contains(instr->id)))
			return false;
	}
	return false;
}

static const std::vector<std::string> kPositionalFieldNames{ "$1", "$2" };

// Returns the field names of a record with named fields that the caller boxes right after the call.
static std::optional<std::vector<std::string>> namedFieldsOfRecord(std::span<const std::unique_ptr<ILInstr>> afterCall)
{
	const auto shapeLoad = std::ranges::find_if(afterCall, [](const auto& il) { return il->Kind() != ILInstr::MoveReg; });
	if (std::distance(shapeLoad, afterCall.end()) < 2 || !IsCallTo(std::next(shapeLoad)->get(), "AllocateRecord2NamedStub"))
		return std::nullopt;
	const auto* shape = static_cast<VarInteger*>((*shapeLoad)->GetRegisterLoad().value);
	return RecordFieldNames(dart::RecordShape(shape->val >> dart::kSmiTagSize));
}

// Returns whether r1 is set, and not read afterwards, by the moves and loads right before a return.
static bool setsR1ToReturn(const AnalyzedFnData& data)
{
	static const std::set<ILInstr::ILKind> movesAndLoads{ ILInstr::LeaveFrame, ILInstr::MoveReg, ILInstr::LoadValue, ILInstr::LoadFrameSlot };
	for (auto ret = data.il_insns.begin(); ret != data.il_insns.end(); ++ret) {
		if ((*ret)->Kind() != ILInstr::Return)
			continue;
		for (auto il = ret; il != data.il_insns.begin() && movesAndLoads.contains((*std::prev(il))->Kind()); --il) {
			const auto instr = std::ranges::lower_bound(data.machineInstrs, (*std::prev(il))->Start(), {}, &MachineInstr::addr);
			if (instr->reads[A64::Register::R1])
				break;
			if (instr->writes[A64::Register::R1])
				return true;
		}
	}
	return false;
}

// A function returns an unboxed record if it sets r1 right before returning, or if a caller reads r1 after calling it.
UnboxedRecordReturns DartDumper::unboxedRecordReturns()
{
	UnboxedRecordReturns records;
	for (auto* dartFn : app.AllFunctions()) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		if (setsR1ToReturn(*data))
			records.ofFunction.try_emplace(dartFn, kPositionalFieldNames);
		const std::span il_insns(data->il_insns);
		for (size_t i = 0; i < il_insns.size(); ++i) {
			auto* il = il_insns[i].get();
			auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
			const bool isDartCall = il->Kind() == ILInstr::GdtCall || (callee != nullptr && !callee->IsStub());
			if (!isDartCall || !readsAfterCall(A64::Register::R1, data->machineInstrs, il->End(), false))
				continue;
			auto& fieldNames = callee != nullptr ? records.ofFunction[callee] : records.ofSelector[static_cast<GdtCallInstr*>(il)->Offset()];
			if (const auto namedFields = namedFieldsOfRecord(il_insns.subspan(i + 1)))
				fieldNames = *namedFields;
			else if (fieldNames.empty())
				fieldNames = kPositionalFieldNames;
		}
	}
	return records;
}

// A caller that uses the result reads it from the register that the function returns it in.
void DartDumper::findResultRegisters()
{
	std::unordered_map<const DartFunction*, std::set<int>> readAfterCallsOfFunction;
	std::unordered_map<int64_t, std::set<int>> readAfterCallsOfSelector;
	for (auto* caller : app.AllFunctions()) {
		const auto* data = caller->GetAnalyzedData();
		if (data == nullptr)
			continue;
		for (const auto& il : data->il_insns) {
			const auto* callee = calledFunction(il.get());
			if (callee == nullptr && il->Kind() != ILInstr::GdtCall)
				continue;
			auto& registersRead = callee != nullptr ? readAfterCallsOfFunction[callee] : readAfterCallsOfSelector[static_cast<GdtCallInstr*>(il.get())->Offset()];
			for (const auto reg : { A64::Register::R0, A64::Register::V0 })
				if (readsAfterCall(reg, data->machineInstrs, il->End(), true))
					registersRead.insert(reg);
		}
	}
	for (auto* dartFn : app.AllFunctions()) {
		const auto selector = app.DispatchTable().SelectorOffset(*dartFn);
		const auto& registersRead = !readAfterCallsOfFunction[dartFn].empty() || !selector ? readAfterCallsOfFunction[dartFn] : readAfterCallsOfSelector[*selector];
		if (registersRead.size() == 1)
			dartFn->SetResultRegister(A64::Register::Value(*registersRead.begin()));
	}
}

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

void DartDumper::addRegisterParameters(DartFunction& dartFn)
{
	auto& params = dartFn.GetAnalyzedData()->params;
	if (!std::ranges::all_of(params.ParamsBeforeOptionalOnes(), [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))
		return;
	const auto& arguments = dartFn.ArgumentsFromCallers();
	const bool takesDoubles = arguments.maxInFpuRegisters != 0 && (!arguments.writtenFpuRegisterIndexes.empty() || std::ranges::any_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsDecimal(); }));
	const int numImplicit = params.implicitParamName ? 1 : 0;
	auto next = params.params.begin();
	const auto addParameters = [&](const ArgumentRegisterOrder& order) {
		const auto isInOrder = [&](const FnParamInfo& param) { return std::ranges::find(order.registers, param.paramReg) != order.registers.end(); };
		for (int index = 0; (next != params.params.end() && isInOrder(*next)) || (index < arguments.*order.maxArguments && (arguments.*order.indexesWithArgument).contains(index)); ++index) {
			FnParamInfo param{ order.registers[index], A64::Register{}, 0 };
			if (next != params.params.end() && next->paramReg == param.paramReg) {
				++next;
				continue;
			}
			if (!takesDoubles)
				param.position = index - numImplicit;
			if (index < numImplicit && !param.paramReg.IsDecimal())
				param.name = *params.implicitParamName;
			next = params.params.insert(next, std::move(param)) + 1;
			++params.numFixedParam;
		}
	};
	for (const auto& order : argumentRegisterOrders())
		addParameters(order);
	params.NumberNamedParams();
}

void DartDumper::findTypeArgumentsParameter(DartFunction& dartFn)
{
	auto& params = dartFn.GetAnalyzedData()->params;
	auto& typeArgumentCount = dartFn.ArgumentsFromCallers().typeArgumentCount;
	if (!kPassesArgumentsInRegisters || params.empty() || params[0].paramReg != A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] })
		typeArgumentCount.reset();
	if (!typeArgumentCount)
		return;
	std::vector<int> numbers;
	for (int i = 0; i < params.NumParam(); ++i)
		numbers.push_back(*params.ArgNumber(i));
	params.implicitParamName = "typeArguments";
	for (int i = 0; i < params.NumParam(); ++i)
		params[i].position = numbers[i] - 1;
	params[0].name = *params.implicitParamName;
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
		return std::ranges::any_of(members | std::views::values | std::views::join, [&](dart::FunctionPtr method) {
			auto* analyzed = analyzedFunctionOf(method, code.App());
			if (analyzed == nullptr)
				return false;
			const auto readRegisters = ArgumentRegistersReadBy(*analyzed);
			return std::ranges::find(readRegisters, reg) != readRegisters.end();
		});
	};
	for (int index = passed.MinInCpuRegisters(); index < passed.maxInCpuRegisters; ++index)
		if (const A64::Register reg{ dart::DartCallingConvention::kCpuRegistersForArgs[index] }; code.IsLeftoverOfCopiedArgument(call, reg) && !isReadByMember(reg))
			return index;
	return std::nullopt;
}

// Records what each call shows on its own, for a direct call in the ArgumentsFromCallers of the function it calls.
static RecordedCalls recordCalls(const DartApp& app)
{
	RecordedCalls recorded;
	for (auto* dartFn : app.AllFunctions()) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		const auto cfg = FunctionCfg::Build(*data);
		if (cfg.IsIrreducible())
			continue;
		const SsaReachingDefs noReachingDefs;
		const FunctionInstructions code(cfg, *data, noReachingDefs);
		std::optional<FrameValues> frameValues;
		std::map<std::pair<int64_t, uint64_t>, std::vector<CallOnReceiver>> callsOnReceiver;
		const auto addHeldSinceEntry = [&](const ArgumentsAtCall& arguments, ArgumentsInRegisters& passed) {
			for (const auto& reg : arguments.heldSinceEntry)
				recorded.heldSinceEntry.push_back({ &dartFn->ArgumentsFromCallers(), &passed, reg });
		};
		for (const auto& il : data->il_insns) {
			if (!code.IsReachable(il->Start()))
				continue;
			if (auto* callee = calledFunction(il.get())) {
				const auto countInDescriptor = registerCountInDescriptor(code, il.get());
				const auto arguments = argumentsOfDirectCall(code, il.get(), *callee, countInDescriptor);
				auto& passed = callee->ArgumentsFromCallers();
				addArgumentsOfCall(passed, arguments.inRegisters);
				addHeldSinceEntry(arguments, passed);
				if (callee->GetAnalyzedData() == nullptr)
					recorded.calledFunctionsWithoutAnalysis.insert(callee);
				if (countInDescriptor)
					recorded.registerCountsInDescriptors[callee] = std::max(recorded.registerCountsInDescriptors[callee], *countInDescriptor);
				else if (code.HasStackArguments(il.get()))
					recorded.passingOnStackWithoutDescriptor.insert(&passed);
			}
			else if (il->Kind() == ILInstr::GdtCall) {
				const auto* call = static_cast<GdtCallInstr*>(il.get());
				if (!frameValues)
					frameValues.emplace(code);
				const auto arguments = argumentsOfDispatchCall(code, call, *frameValues);
				auto& passed = recorded.argumentsOfDispatchCall[call->Start()];
				addArgumentsOfCall(passed, arguments.inRegisters);
				addHeldSinceEntry(arguments, passed);
				recorded.dispatchCalls.push_back({ call->Offset(), &passed, firstPossibleLeftoverIndex(code, call, passed) });
				const auto receiver = frameValues->ValueAtCall(call, A64::Register::R1);
				if (receiver && !registerCountInDescriptor(code, call) && !code.HasStackArguments(call))
					callsOnReceiver[{ call->Offset(), *receiver }].push_back({ call, &passed });
			}
		}
		for (const auto& calls : callsOnReceiver | std::views::values)
			std::ranges::copy(callsGroupedByFirst(calls, cfg), std::back_inserter(recorded.dispatchCallsOfSameMethod));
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
	return members.empty() || std::ranges::any_of(members | std::views::values | std::views::join, [&](dart::FunctionPtr method) {
		const auto highestCount = HighestArgumentCount(method, app);
		auto* analyzed = analyzedFunctionOf(method, app);
		return (!highestCount || index < *highestCount)
			&& (analyzed == nullptr || analyzed->ArgumentsFromCallers().registersMaybeRead.contains((int)dart::DartCallingConvention::kCpuRegistersForArgs[index]));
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

// Counts the arguments that direct calls pass a function in its ArgumentsFromCallers.
// Returns those of each dispatch table call, by the address of the call.
static std::unordered_map<uint64_t, ArgumentsInRegisters> countArgumentsInRegisters(DartApp& app)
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

// A call sets the register of each parameter that comes in one, even if the function doesn't read it.
std::unordered_map<uint64_t, ArgumentsInRegisters> DartDumper::findRegisterParametersFromCalls()
{
	auto argumentsOfDispatchCall = countArgumentsInRegisters(app);
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr) {
			addRegisterParameters(*dartFn);
			findTypeArgumentsParameter(*dartFn);
		}
	return argumentsOfDispatchCall;
}

// Type arguments, which a call passes in the stack slot above its other arguments, don't count as arguments on the stack.
// A call that loads an arguments descriptor into r4 passes the number of arguments it gives.
// Another passes one for each stack slot up to the highest that it stores at SP after the previous call in address order,
// which leaves out those it passes in registers.
std::unordered_map<const DartFunction*, ArgumentCounts> DartDumper::argumentCountsFromCallers()
{
	struct Counts {
		std::set<int> onStack;
		int typeArguments = 0;
		std::vector<dart::ArrayPtr> argumentsDescriptors;
	};
	std::unordered_map<int64_t, Counts> countsOfSelector;
	std::unordered_map<const DartFnBase*, Counts> countsOfCallee;
	for (auto* dartFn : app.AllFunctions()) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		auto instr = data->machineInstrs.begin();
		int slotsStored = 0;
		auto& r4Descriptor = dart::Array::Handle();
		for (const auto& il : data->il_insns) {
			if (il->Kind() == ILInstr::GdtCall || il->Kind() == ILInstr::Call) {
				const int count = r4Descriptor.IsNull() ? slotsStored : (int)dart::ArgumentsDescriptor(r4Descriptor).Size();
				auto& counts = il->Kind() == ILInstr::GdtCall ? countsOfSelector[static_cast<GdtCallInstr*>(il.get())->Offset()]
					: countsOfCallee[static_cast<CallInstr*>(il.get())->GetFunction()];
				counts.onStack.insert(count);
				counts.argumentsDescriptors.push_back(r4Descriptor.ptr());
				if (!r4Descriptor.IsNull())
					counts.typeArguments = std::max(counts.typeArguments, (int)dart::ArgumentsDescriptor(r4Descriptor).TypeArgsLen());
			}
			else if (il->Kind() == ILInstr::LoadValue && il->GetRegisterLoad().reg == A64::Register::R4)
				r4Descriptor = ArgumentsDescriptorIn(static_cast<LoadValueInstr*>(il.get())->GetValue().Value());
			else if (il->Kind() == ILInstr::MoveArgument) {
				auto* store = static_cast<MoveArgumentInstr*>(il.get());
				slotsStored = std::max(slotsStored, store->firstSlot + (int)store->srcRegs.size());
			}
			for (; instr != data->machineInstrs.end() && instr->addr < il->End(); ++instr)
				if (instr->id == ARM64_INS_BL || instr->id == ARM64_INS_BLR) {
					slotsStored = 0;
					r4Descriptor = dart::Array::null();
				}
		}
	}
	std::unordered_map<int64_t, std::set<std::string>> namesOfSelector;
	for (const auto* dartFn : std::views::values(app.functions))
		if (const auto selector = app.DispatchTable().SelectorOffset(*dartFn))
			namesOfSelector[*selector].insert(dartFn->Name());
	const auto mayLackOptionalArgument = [](dart::ArrayPtr descriptor) { return descriptor != dart::Array::null() && dart::ArgumentsDescriptor(dart::Array::Handle(descriptor)).TypeArgsLen() == 0; };
	const auto areAllWritten = [](const std::set<int>& writtenIndexes, int count) {
		return std::ranges::all_of(std::views::iota(0, count), [&](int index) { return writtenIndexes.contains(index); });
	};
	std::unordered_map<const DartFunction*, ArgumentCounts> countsOfFunction;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto [onStack, typeArguments, argumentsDescriptors] = countsOfCallee[dartFn];
		auto& inRegisters = dartFn->ArgumentsFromCallers();
		// A direct call of merged code can be meant for a function that takes fewer parameters.
		inRegisters.areAllKnown = onStack == std::set{ 0 } && dartFn->CallableFunctionsWithItsCode().size() <= 1 && !inRegisters.hasArgumentInUnknownRegister
			&& std::ranges::none_of(argumentsDescriptors, mayLackOptionalArgument)
			&& areAllWritten(inRegisters.writtenCpuRegisterIndexes, inRegisters.maxPassedInCpuRegisters) && areAllWritten(inRegisters.writtenFpuRegisterIndexes, inRegisters.maxPassedInFpuRegisters);
		if (const auto selector = app.DispatchTable().SelectorOffset(*dartFn)) {
			const auto& selectorCounts = countsOfSelector[*selector];
			onStack.insert(selectorCounts.onStack.begin(), selectorCounts.onStack.end());
			// Selectors of unrelated classes can have the same offset.
			if (namesOfSelector[*selector].size() == 1)
				typeArguments = std::max(typeArguments, selectorCounts.typeArguments);
		}
		countsOfFunction[dartFn] = { onStack.size() == 1 && *onStack.begin() != 0 ? std::optional(*onStack.begin()) : std::nullopt, std::max(typeArguments, inRegisters.typeArgumentCount.value_or(0)), argumentsDescriptors };
	}
	return countsOfFunction;
}

// Returns what is known of a method's explicit parameters, by the offset of its selector in the dispatch table and its name.
// Methods with the same selector override each other or the same method, like the `build` of two widgets,
// so their callers pass them the same arguments in registers, also when one of them doesn't read them.
// Selectors of unrelated classes can have the same offset, so the name is part of the key. Unrelated methods that share both are counted together.
std::map<std::pair<int64_t, std::string>, ParametersInRegisters> DartDumper::parametersOfSelectors()
{
	std::map<std::pair<int64_t, std::string>, ParametersInRegisters> parametersOfSelector;
	for (auto* dartFn : app.AllFunctions())
		if (const auto selector = app.DispatchTable().SelectorOffset(*dartFn)) {
			auto& parameters = parametersOfSelector[{ *selector, dartFn->Name() }];
			const auto ofMethod = explicitParameters(*dartFn);
			parameters.count = std::max(parameters.count, ofMethod.count);
			parameters.mayHaveMore &= ofMethod.mayHaveMore;
		}
	return parametersOfSelector;
}

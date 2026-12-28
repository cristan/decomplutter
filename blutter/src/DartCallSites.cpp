#include "pch.h"
#include "DartDumper.h"
#include "DartEmitter.h"
#include "DartSignature.h"
#include "DispatchedMembers.h"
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

// Returns whether the caller reads r1 after the call that ends at callEnd, before writing r1 or reaching a call or branch.
static bool readsR1AfterCall(const std::vector<MachineInstr>& machineInstrs, uint64_t callEnd)
{
	static const std::set<unsigned int> callsAndBranches{ ARM64_INS_B, ARM64_INS_BL, ARM64_INS_BLR, ARM64_INS_BR, ARM64_INS_RET,
		ARM64_INS_CBZ, ARM64_INS_CBNZ, ARM64_INS_TBZ, ARM64_INS_TBNZ };
	for (auto instr = std::ranges::lower_bound(machineInstrs, callEnd, {}, &MachineInstr::addr); instr != machineInstrs.end(); ++instr) {
		if (instr->reads[A64::Register::R1])
			return true;
		if (instr->writes[A64::Register::R1] || callsAndBranches.contains(instr->id))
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
	const auto& names = dart::Array::Handle(dart::RecordShape(shape->val >> dart::kSmiTagSize).GetFieldNames(dart::Thread::Current()));
	auto fieldNames = kPositionalFieldNames;
	for (intptr_t i = 0; i < names.Length(); ++i)
		fieldNames[fieldNames.size() - names.Length() + i] = dart::String::Handle(dart::String::RawCast(names.At(i))).ToCString();
	return fieldNames;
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
			if (!isDartCall || !readsR1AfterCall(data->machineInstrs, il->End()))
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

namespace {

struct ArgumentRegisterOrder {
	std::vector<A64::Register> registers;
	int ArgumentsInRegisters::* maxArguments;
	std::set<int> ArgumentsInRegisters::* indexesWithArgument;
};

const std::array<ArgumentRegisterOrder, 2>& argumentRegisterOrders()
{
	static const auto inOrder = [](const auto& order, int firstRegister) {
		std::vector<A64::Register> registers;
		for (const auto reg : order)
			registers.push_back(A64::Register{ (A64::Register::Value)(firstRegister + (int)reg) });
		return registers;
	};
	static const std::array<ArgumentRegisterOrder, 2> orders{ {
		{ inOrder(dart::DartCallingConvention::kCpuRegistersForArgs, A64::Register::R0), &ArgumentsInRegisters::maxInCpuRegisters, &ArgumentsInRegisters::writtenCpuRegisterIndexes },
		{ inOrder(dart::DartCallingConvention::kFpuRegistersForArgs, A64::Register::V0), &ArgumentsInRegisters::maxInFpuRegisters, &ArgumentsInRegisters::writtenFpuRegisterIndexes },
	} };
	return orders;
}

}  // namespace

void DartDumper::addRegisterParameters(DartFunction& dartFn)
{
	auto& params = dartFn.GetAnalyzedData()->params;
	if (!std::ranges::all_of(params.ParamsBeforeOptionalOnes(), [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))
		return;
	auto& arguments = dartFn.ArgumentsFromCallers();
	// Preserve a live-in register forwarded to a direct SDK/Flutter method
	// whose source declaration has positional parameters but whose AOT type was
	// stripped. This supplies a bounded parameter fact for the caller; named,
	// stack and non-CPU source parameters stay conservative.
	for (const auto& il : dartFn.GetAnalyzedData()->il_insns) {
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
		if (callee == nullptr || callee->IsStub())
			continue;
		const auto& calleeFn = *callee->AsFunction();
		const auto* source = calleeFn.Class().SourceMethod(calleeFn.Name());
		if (source == nullptr || source->isGeneric || calleeFn.IsStatic() || calleeFn.Ptr() == dart::Function::null())
			continue;
		const bool cpuOnly = std::ranges::all_of(source->parameters, [](const auto& parameter) {
			return !parameter.isNamed && parameter.type.find("double") == std::string::npos && parameter.type.find("num") == std::string::npos
				&& parameter.type.find("Float32x4") == std::string::npos && parameter.type.find("Float64x2") == std::string::npos
				&& parameter.type.find("Int32x4") == std::string::npos;
		});
		if (cpuOnly) {
			for (size_t index = 0; index < source->parameters.size(); ++index) {
				const int registerIndex = 1 + (int)index;
				if (arguments.registersMaybeRead.contains((int)A64::Register{ (A64::Register::Value)(A64::Register::R0 + registerIndex) })) {
					arguments.maxInCpuRegisters = std::max(arguments.maxInCpuRegisters, registerIndex + 1);
					arguments.writtenCpuRegisterIndexes.insert(registerIndex);
				}
			}
		}
	}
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
	if (params.empty() || params[0].paramReg != A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[0] })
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

int minArguments(const ArgumentsInRegisters& arguments, const ArgumentRegisterOrder& order)
{
	const auto& indexes = arguments.*order.indexesWithArgument;
	return indexes.empty() ? 0 : *indexes.rbegin() + 1;
}

// Narrows down how many arguments functions and dispatch table calls take in registers by what the called code does with those registers.
class ArgumentCountNarrower {
public:
	ArgumentCountNarrower(DartApp& app, const std::set<DartFunction*>& calledFunctionsWithoutAnalysis, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall);

	// Counts each register that a function reads, or passes on untouched in a direct call to one that reads it,
	// and all registers before it.
	void AddReadArguments();
	// Adds the arguments that a function ignores, which only the arguments descriptors of its calls count.
	static void AddDescribedArguments(const std::map<DartFunction*, int>& registerCountsInDescriptors);
	// Lowers the highest possible counts, for registers that no called code reads. Returns whether any changed.
	bool RemoveUnreadArguments();

private:
	struct DispatchedCode {
		std::vector<DartFunction*> functions;
		bool hasUnknownCode = false;
		std::vector<ArgumentsInRegisters*> calls;
		std::set<int> registersMaybeRead;
	};
	struct DispatchCall {
		const ArgumentsInRegisters* passed;
		const DispatchedCode* called;
	};
	struct Use {
		DartFunction* fn;
		const ArgumentRegisterOrder* order;
		int index;
		bool mayBeRead;
		bool isReadUnchanged;
		bool isPassedToUnknownCode;
		std::vector<DartFunction*> callees;
		std::vector<DispatchCall> dispatchCalls;

		int Register() const { return (int)order->registers[index]; }
	};

	std::vector<DartFunction*> functions;
	std::set<DartFunction*> functionsWithReadCode;
	std::map<int64_t, DispatchedCode> dispatchedCodeAtOffset;
	std::vector<Use> uses;

	void findUses(const DartApp& app, DartFunction& fn, const std::vector<MachineInstr>& code, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall);
	bool mayRead(DartFunction& fn, const ArgumentRegisterOrder& order, int index) const;
	static bool mayRead(const DispatchCall& call, const ArgumentRegisterOrder& order, int index);
};

ArgumentCountNarrower::ArgumentCountNarrower(DartApp& app, const std::set<DartFunction*>& calledFunctionsWithoutAnalysis, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall) : functions(app.AllFunctions())
{
	for (auto* fn : functions) {
		if (fn->GetAnalyzedData() == nullptr)
			continue;
		findUses(app, *fn, fn->GetAnalyzedData()->machineInstrs, argumentsOfDispatchCall);
		auto& arguments = fn->ArgumentsFromCallers();
		const auto registers = *ArgumentRegistersOf(*fn);
		for (const auto reg : registers)
			for (const auto& order : argumentRegisterOrders())
				if (const int index = (int)(std::ranges::find(order.registers, reg) - order.registers.begin()); index < arguments.*order.maxArguments)
					(arguments.*order.indexesWithArgument).insert(index);
	}
	CodeAnalyzer analyzer(app);
	for (std::vector<DartFunction*> pending(calledFunctionsWithoutAnalysis.begin(), calledFunctionsWithoutAnalysis.end()); !pending.empty(); ) {
		auto* fn = pending.back();
		pending.pop_back();
		if (fn->GetAnalyzedData() != nullptr || fn->Size() == 0 || functionsWithReadCode.contains(fn))
			continue;
		const auto firstUse = uses.size();
		findUses(app, *fn, analyzer.MachineCodeOf(*fn), argumentsOfDispatchCall);
		for (const auto& use : uses | std::views::drop(firstUse))
			pending.insert(pending.end(), use.callees.begin(), use.callees.end());
	}
	for (auto& [offset, called] : dispatchedCodeAtOffset) {
		for (auto* entry : app.DispatchTable().EntriesAt(offset)) {
			if (entry == nullptr || entry->IsStub())
				called.hasUnknownCode = true;
			else
				called.functions.push_back(entry->AsFunction());
		}
	}
}

void ArgumentCountNarrower::findUses(const DartApp& app, DartFunction& fn, const std::vector<MachineInstr>& code, std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall)
{
	functionsWithReadCode.insert(&fn);
	std::unordered_map<uint64_t, DispatchCall> dispatchCallAt;
	std::set<uint64_t> addrsOfCallsWithAllArgumentsOnStack;
	if (fn.GetAnalyzedData() != nullptr) {
		for (const auto& il : fn.GetAnalyzedData()->il_insns) {
			const auto branchAddr = il->End() - sizeof(uint32_t);
			if (il->Kind() == ILInstr::ClosureCall || il->Kind() == ILInstr::DynamicCall)
				addrsOfCallsWithAllArgumentsOnStack.insert(branchAddr);
			const auto passed = il->Kind() == ILInstr::GdtCall ? argumentsOfDispatchCall.find(il->Start()) : argumentsOfDispatchCall.end();
			if (passed == argumentsOfDispatchCall.end())
				continue;
			auto& called = dispatchedCodeAtOffset[static_cast<GdtCallInstr*>(il.get())->Offset()];
			called.calls.push_back(&passed->second);
			dispatchCallAt.emplace(branchAddr, DispatchCall{ &passed->second, &called });
		}
	}
	// Calls can still pass an argument for a parameter that the code doesn't read.
	int countWithIgnored = 0;
	for (const auto* callable : fn.CallableFunctionsWithItsCode())
		if (const auto* source = callable->Class().SourceMethod(callable->Name()); source != nullptr && source->usedParameterCount < (int)source->parameters.size())
			countWithIgnored = std::max(countWithIgnored, (int)(source->parameters.size() + dart::Function::Handle(callable->Ptr()).NumImplicitParameters()));
	for (const auto& order : argumentRegisterOrders()) {
		for (int index = 0; index < fn.ArgumentsFromCallers().*order.maxArguments; ++index) {
			const auto [mayBeRead, isReadUnchanged, callAddrs] = UseOfCallerValue(app, code, order.registers[index]);
			Use use{ .fn = &fn, .order = &order, .index = index, .mayBeRead = mayBeRead || index < countWithIgnored, .isReadUnchanged = isReadUnchanged };
			for (const auto callAddr : callAddrs) {
				auto* callee = app.FunctionStartingAt(std::ranges::lower_bound(code, callAddr, {}, &MachineInstr::addr)->branchTarget);
				if (callee != nullptr)
					use.callees.push_back(callee->AsFunction());
				else if (const auto dispatchCall = dispatchCallAt.find(callAddr); dispatchCall != dispatchCallAt.end())
					use.dispatchCalls.push_back(dispatchCall->second);
				else if (!addrsOfCallsWithAllArgumentsOnStack.contains(callAddr))
					use.isPassedToUnknownCode = true;
			}
			if (use.mayBeRead || use.isPassedToUnknownCode || !use.callees.empty() || !use.dispatchCalls.empty())
				uses.push_back(std::move(use));
		}
	}
}

bool ArgumentCountNarrower::mayRead(DartFunction& fn, const ArgumentRegisterOrder& order, int index) const
{
	const auto& arguments = fn.ArgumentsFromCallers();
	return index < arguments.*order.maxArguments
		&& (!functionsWithReadCode.contains(&fn) || index < minArguments(arguments, order) || arguments.registersMaybeRead.contains((int)order.registers[index]));
}

bool ArgumentCountNarrower::mayRead(const DispatchCall& call, const ArgumentRegisterOrder& order, int index)
{
	return index < call.passed->*order.maxArguments
		&& (call.called->hasUnknownCode || index < minArguments(*call.passed, order) || call.called->registersMaybeRead.contains((int)order.registers[index]));
}

void ArgumentCountNarrower::AddReadArguments()
{
	std::set<std::pair<DartFunction*, int>> readRegisters;
	for (auto* fn : functions)
		if (fn->GetAnalyzedData() == nullptr)
			for (const auto reg : fn->ArgumentsFromCallers().KnownRegisters().value_or(std::vector<A64::Register>{}))
				readRegisters.emplace(fn, (int)reg);
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& use : uses) {
			const bool isRead = use.isReadUnchanged || std::ranges::any_of(use.callees, [&](DartFunction* callee) { return readRegisters.contains({ callee, use.Register() }); });
			if (!isRead || !readRegisters.emplace(use.fn, use.Register()).second)
				continue;
			changed = true;
			for (int index = 0; index <= use.index; ++index)
				(use.fn->ArgumentsFromCallers().*use.order->indexesWithArgument).insert(index);
		}
	}
}

void ArgumentCountNarrower::AddDescribedArguments(const std::map<DartFunction*, int>& registerCountsInDescriptors)
{
	for (const auto& [fn, describedCount] : registerCountsInDescriptors) {
		auto& arguments = fn->ArgumentsFromCallers();
		const int countInCpuRegisters = describedCount - arguments.MinInFpuRegisters();
		if (countInCpuRegisters <= arguments.MinInCpuRegisters())
			continue;
		arguments.hasArgumentInUnknownRegister = arguments.MinInFpuRegisters() < arguments.maxInFpuRegisters;
		if (!arguments.hasArgumentInUnknownRegister && countInCpuRegisters <= arguments.maxInCpuRegisters)
			arguments.writtenCpuRegisterIndexes.insert(countInCpuRegisters - 1);
	}
}

bool ArgumentCountNarrower::RemoveUnreadArguments()
{
	for (auto* fn : functions)
		fn->ArgumentsFromCallers().registersMaybeRead.clear();
	for (auto& called : dispatchedCodeAtOffset | std::views::values)
		called.registersMaybeRead.clear();
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& use : uses) {
			auto& arguments = use.fn->ArgumentsFromCallers();
			if (use.index < arguments.*use.order->maxArguments && !arguments.registersMaybeRead.contains(use.Register())
				&& (use.mayBeRead || use.isPassedToUnknownCode || std::ranges::any_of(use.callees, [&](DartFunction* callee) { return mayRead(*callee, *use.order, use.index); })
					|| std::ranges::any_of(use.dispatchCalls, [&](const DispatchCall& call) { return mayRead(call, *use.order, use.index); })))
				changed = arguments.registersMaybeRead.insert(use.Register()).second;
		}
		for (auto& called : dispatchedCodeAtOffset | std::views::values)
			for (const auto& order : argumentRegisterOrders())
				for (int index = 0; index < (int)order.registers.size(); ++index)
					if (!called.registersMaybeRead.contains((int)order.registers[index]) && std::ranges::any_of(called.functions, [&](DartFunction* fn) { return mayRead(*fn, order, index); }))
						changed = called.registersMaybeRead.insert((int)order.registers[index]).second;
	}
	bool removed = false;
	const auto lowerTo = [&](ArgumentsInRegisters& arguments, const ArgumentRegisterOrder& order, int count) {
		if (count < arguments.*order.maxArguments) {
			arguments.*order.maxArguments = count;
			removed = true;
		}
	};
	for (const auto& order : argumentRegisterOrders()) {
		for (auto* fn : functionsWithReadCode) {
			const bool passesReceiver = fn->Ptr() != dart::Function::null() && !fn->IsStatic() && order.maxArguments == &ArgumentsInRegisters::maxInCpuRegisters;
			// Arguments come in the registers in order, so code can only pass a register on when those before it hold arguments too.
			int count = std::max(minArguments(fn->ArgumentsFromCallers(), order), passesReceiver ? 1 : 0);
			while (count < (int)order.registers.size() && fn->ArgumentsFromCallers().registersMaybeRead.contains((int)order.registers[count]))
				++count;
			lowerTo(fn->ArgumentsFromCallers(), order, count);
		}
		for (const auto& called : dispatchedCodeAtOffset | std::views::values) {
			if (called.hasUnknownCode || called.functions.empty())
				continue;
			const int count = std::ranges::max(called.functions | std::views::transform([&](DartFunction* fn) { return fn->ArgumentsFromCallers().*order.maxArguments; }));
			for (auto* passed : called.calls)
				lowerTo(*passed, order, std::max(minArguments(*passed, order), count));
		}
	}
	return removed;
}

}  // namespace

// A call sets the register of each parameter that comes in one, even if the function doesn't read it.
std::unordered_map<uint64_t, ArgumentsInRegisters> DartDumper::findRegisterParametersFromCalls()
{
	struct HeldArgument {
		const ArgumentsInRegisters& ofCaller;
		ArgumentsInRegisters& passed;
		int index;
		int ArgumentsInRegisters::* maxArguments;
	};
	const auto lowerMaxArguments = [](ArgumentsInRegisters& arguments, int ArgumentsInRegisters::* maxArguments, int count) {
		return std::exchange(arguments.*maxArguments, std::min(arguments.*maxArguments, count)) > count;
	};
	std::unordered_map<uint64_t, ArgumentsInRegisters> argumentsOfDispatchCall;
	std::unordered_map<int64_t, std::vector<ArgumentsInRegisters*>> callsAtOffset;
	std::vector<HeldArgument> heldSinceEntry;
	std::set<ArgumentsInRegisters*> passingOnStackWithoutDescriptor;
	std::set<DartFunction*> calledFunctionsWithoutAnalysis;
	std::map<DartFunction*, int> registerCountsInDescriptors;
	struct Leftovers {
		int firstIndex;
		int64_t dispatchOffset;
	};
	std::unordered_map<ArgumentsInRegisters*, Leftovers> leftoversOfCall;
	for (auto* dartFn : app.AllFunctions()) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		if (dartFn->Ptr() != dart::Function::null() && takesArgumentsOnStack(*dartFn)) {
			lowerMaxArguments(dartFn->ArgumentsFromCallers(), &ArgumentsInRegisters::maxInCpuRegisters, 0);
			lowerMaxArguments(dartFn->ArgumentsFromCallers(), &ArgumentsInRegisters::maxInFpuRegisters, 0);
		}
		const auto cfg = FunctionCfg::Build(*data);
		const SsaReachingDefs noReachingDefs;
		const FunctionInstructions code(cfg, *data, noReachingDefs);
		for (const auto& il : data->il_insns) {
			auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il.get())->GetFunction() : nullptr;
			const bool isDartCall = il->Kind() == ILInstr::GdtCall || (callee != nullptr && !callee->IsStub());
			if (!isDartCall || cfg.IsIrreducible() || cfg.Idom()[code.BlockOf(il->Start())] == -1)
				continue;
			auto& passed = callee != nullptr ? callee->AsFunction()->ArgumentsFromCallers() : argumentsOfDispatchCall[il->Start()];
			if (callee != nullptr && callee->AsFunction()->GetAnalyzedData() == nullptr)
				calledFunctionsWithoutAnalysis.insert(callee->AsFunction());
			if (const auto& descriptor = dart::Array::Handle(code.ArgumentsDescriptor(il.get())); callee != nullptr && !descriptor.IsNull()) {
				const dart::ArgumentsDescriptor described(descriptor);
				auto& count = registerCountsInDescriptors[callee->AsFunction()];
				count = std::max(count, (int)(described.Count() - described.Size()));
			}
			if (callee == nullptr) {
				callsAtOffset[static_cast<GdtCallInstr*>(il.get())->Offset()].push_back(&passed);
				passed.writtenCpuRegisterIndexes.insert(0);
				if (code.HasStackArguments(il.get()))
					passed.maxInCpuRegisters = 0;
			}
			bool sourceAritySeeded = false;
			// SDK/Flutter source declarations remain available even when the AOT
			// FunctionType and the callee body were stripped. For direct calls
			// without an arguments descriptor, use the declaration only to seed
			// registers that have an actual reaching SSA value at this call.
			if (callee != nullptr && !code.HasStackArguments(il.get()) && code.ArgumentsDescriptor(il.get()) == dart::Array::null()) {
				auto& calleeFn = *callee->AsFunction();
				const auto* source = calleeFn.Class().SourceMethod(calleeFn.Name());
				if (source != nullptr && !source->isGeneric && !calleeFn.IsStatic() && calleeFn.Ptr() != dart::Function::null()) {
					for (size_t index = 0; index < source->parameters.size(); ++index) {
						const auto& parameter = source->parameters[index];
						if (parameter.isNamed || parameter.type.find("double") != std::string::npos || parameter.type.find("num") != std::string::npos
							|| parameter.type.find("Float32x4") != std::string::npos || parameter.type.find("Float64x2") != std::string::npos
							|| parameter.type.find("Int32x4") != std::string::npos)
							break;
						const int argumentIndex = 1 + (int)index;
						const A64::Register reg{ (A64::Register::Value)(A64::Register::R0 + argumentIndex) };
						if (code.ArgumentIn(il.get(), reg) == nullptr)
							break;
						passed.writtenCpuRegisterIndexes.insert(argumentIndex);
						sourceAritySeeded = true;
					}
				}
			}
			const auto recordArguments = [&](const auto& order, int firstRegister, int ArgumentsInRegisters::* maxArguments, std::set<int>& writtenIndexes) {
				for (int index = 0; index < (int)std::size(order); ++index) {
					const A64::Register reg{ (A64::Register::Value)(firstRegister + (int)order[index]) };
					if (code.HoldsValueMadeFor(il.get(), reg)) {
						passed.withValueMadeForCall.insert((int)reg);
						// Arguments fill the registers in order, so the registers before this one hold arguments too.
						for (int earlierIndex = 0; earlierIndex < index; ++earlierIndex)
							writtenIndexes.insert(earlierIndex);
					}
					if (code.IsWrittenOnlyFor(il.get(), reg))
						writtenIndexes.insert(index);
					else if (!code.MayHoldValueWrittenSinceCall(reg, il->Start(), true))
						lowerMaxArguments(passed, maxArguments, index);
					else if (!code.MayHoldValueWrittenSinceCall(reg, il->Start(), false))
						heldSinceEntry.push_back({ dartFn->ArgumentsFromCallers(), passed, index, maxArguments });
				}
			};
			recordArguments(dart::DartCallingConvention::kCpuRegistersForArgs, A64::Register::R0, &ArgumentsInRegisters::maxInCpuRegisters, passed.writtenCpuRegisterIndexes);
			recordArguments(dart::DartCallingConvention::kFpuRegistersForArgs, A64::Register::V0, &ArgumentsInRegisters::maxInFpuRegisters, passed.writtenFpuRegisterIndexes);
			if (sourceAritySeeded)
				passed.maxInCpuRegisters = std::max(passed.maxInCpuRegisters, passed.MinInCpuRegisters());
			if (callee == nullptr) {
				const auto dispatchOffset = static_cast<GdtCallInstr*>(il.get())->Offset();
				const auto& members = app.DispatchTable().MembersAt(dispatchOffset);
				const auto isReadByMember = [&](A64::Register reg) {
					return std::ranges::any_of(members | std::views::values, [&](const auto& methods) {
						return std::ranges::any_of(methods, [&](dart::FunctionPtr method) {
							auto* fn = app.FunctionOf(dart::Function::Handle(method));
							if (fn == nullptr || fn->IsStub() || fn->AsFunction()->GetAnalyzedData() == nullptr)
								return false;
							const auto readRegisters = ArgumentRegistersReadBy(*fn->AsFunction());
							return std::ranges::find(readRegisters, reg) != readRegisters.end();
						});
					});
				};
				for (int index = passed.MinInCpuRegisters(); index < passed.maxInCpuRegisters; ++index)
					if (const A64::Register reg{ dart::DartCallingConvention::kCpuRegistersForArgs[index] }; code.IsLeftoverOfCopiedArgument(il.get(), reg) && !isReadByMember(reg)) {
						leftoversOfCall.emplace(&passed, Leftovers{ index, dispatchOffset });
						break;
					}
			}
			else {
				for (int index = 0; index < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs); ++index) {
					const A64::Register reg{ dart::DartCallingConvention::kCpuRegistersForArgs[index] };
					const auto* constant = code.ConstantReadAt(il->Start(), reg);
					const auto number = Immediate(constant);
					if (index == 0 && callee->AsFunction()->Ptr() == dart::Function::null() && constant != nullptr && constant->RawTypeId() == dart::kTypeArgumentsCid) {
						const int count = (int)static_cast<const VarTypeArgument*>(constant)->typeArgs.Length();
						passed.typeArgumentCount = std::min(passed.typeArgumentCount.value_or(count), count);
					}
					if (constant != nullptr && number != 0)
						(!number ? passed.withObject : *number % 2 == 0 ? passed.withEvenNumber : passed.withUnboxedInt).insert((int)reg);
				}
			}
			if (callee != nullptr && code.HasStackArguments(il.get()) && ArgumentsDescriptorIn(code.ConstantReadAt(il->Start(), A64::Register::R4)) == dart::Array::null())
				passingOnStackWithoutDescriptor.insert(&passed);
		}
	}
	const auto removeArgumentsCallersLack = [&] {
		for (bool changed = true; changed; ) {
			changed = false;
			for (const auto& held : heldSinceEntry)
				if (held.ofCaller.*held.maxArguments <= held.index)
					changed |= lowerMaxArguments(held.passed, held.maxArguments, held.index);
			// Without an arguments descriptor, the stack holds either all arguments or those that don't fit in the registers.
			for (auto* passed : passingOnStackWithoutDescriptor) {
				const bool mayFillRegisters = passed->maxInCpuRegisters == (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) || passed->maxInFpuRegisters == (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs);
				if (!mayFillRegisters) {
					changed |= lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInCpuRegisters, 0);
					changed |= lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInFpuRegisters, 0);
				}
			}
		}
	};
	removeArgumentsCallersLack();
	for (auto* dartFn : app.AllFunctions()) {
		auto& arguments = dartFn->ArgumentsFromCallers();
		arguments.maxPassedInCpuRegisters = arguments.maxInCpuRegisters;
		arguments.maxPassedInFpuRegisters = arguments.maxInFpuRegisters;
	}
	ArgumentCountNarrower narrower(app, calledFunctionsWithoutAnalysis, argumentsOfDispatchCall);
	narrower.AddReadArguments();
	narrower.AddDescribedArguments(registerCountsInDescriptors);
	// Removing unread arguments also lowers the maximum of a call that does fill the registers, which would then seem to pass all its arguments on the stack.
	std::erase_if(passingOnStackWithoutDescriptor, [](const auto* passed) { return passed->MinInCpuRegisters() > 0; });
	while (narrower.RemoveUnreadArguments())
		removeArgumentsCallersLack();
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr) {
			addRegisterParameters(*dartFn);
			findTypeArgumentsParameter(*dartFn);
		}
	const auto mayTakeArgument = [&](dart::FunctionPtr method, int index) {
		const auto highestCount = HighestArgumentCount(method, app);
		auto* fn = app.FunctionOf(dart::Function::Handle(method));
		const bool isAnalyzed = fn != nullptr && !fn->IsStub() && fn->AsFunction()->GetAnalyzedData() != nullptr;
		return (!highestCount || index < *highestCount)
			&& (!isAnalyzed || fn->AsFunction()->ArgumentsFromCallers().registersMaybeRead.contains((int)dart::DartCallingConvention::kCpuRegistersForArgs[index]));
	};
	const auto areCertain = [&](const Leftovers& leftovers) {
		const auto& members = app.DispatchTable().MembersAt(leftovers.dispatchOffset);
		return !members.empty() && std::ranges::none_of(members | std::views::values, [&](const auto& methods) {
			return std::ranges::any_of(methods, [&](dart::FunctionPtr method) { return mayTakeArgument(method, leftovers.firstIndex); });
		});
	};
	const auto shareCountsAtOffsets = [&] {
		for (const auto& [offset, calls] : callsAtOffset)
			if (!app.DispatchTable().UnrelatedMethodsOftenShare(offset) || app.DispatchTable().MembersAt(offset).size() == 1)
				shareArgumentCounts(calls);
	};
	shareCountsAtOffsets();
	for (const auto& [passed, leftovers] : leftoversOfCall)
		if (passed->MinInCpuRegisters() <= leftovers.firstIndex && areCertain(leftovers))
			lowerMaxArguments(*passed, &ArgumentsInRegisters::maxInCpuRegisters, leftovers.firstIndex);
	shareCountsAtOffsets();
	for (const auto& [passed, leftovers] : leftoversOfCall)
		if (passed->MinInCpuRegisters() == leftovers.firstIndex && passed->maxInCpuRegisters > leftovers.firstIndex && passed->maxInFpuRegisters == 0)
			passed->possibleLeftoverCount = std::exchange(passed->maxInCpuRegisters, leftovers.firstIndex) - leftovers.firstIndex;
	for (const auto& [offset, calls] : callsAtOffset)
		if (!app.DispatchTable().UnrelatedMethodsOftenShare(offset))
			intersectArgumentCounts(calls);
	return argumentsOfDispatchCall;
}

// Type arguments, which a call passes in the stack slot above its other arguments, don't count as arguments on the stack.
// A call that loads an arguments descriptor into r4 passes the number of arguments it gives.
// Another passes one for each stack slot up to the highest that it stores at SP after the previous call in address order,
// which leaves out those it passes in registers.
std::unordered_map<const DartFunction*, ArgumentCounts> DartDumper::argumentCountsFromCallers()
{
	const auto& pool = app.GetObjectPool();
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
			else if (il->Kind() == ILInstr::LoadValue && il->GetRegisterLoad().reg == A64::Register::R4) {
				const auto storage = static_cast<LoadValueInstr*>(il.get())->GetValue().Storage();
				const auto& object = dart::Object::Handle(storage.kind == VarStorage::Pool ? pool.ObjectAt(dart::ObjectPool::IndexFromOffset(storage.offset)) : dart::Object::null());
				r4Descriptor = object.IsArray() && IsArgumentsDescriptor(dart::Array::Cast(object)) ? dart::Array::Cast(object).ptr() : dart::Array::null();
			}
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
	for (auto* dartFn : std::views::values(app.functions))
		if (const auto selector = app.DispatchTable().SelectorOffset(*dartFn)) {
			auto& parameters = parametersOfSelector[{ *selector, dartFn->Name() }];
			const auto ofMethod = explicitParameters(*dartFn);
			parameters.count = std::max(parameters.count, ofMethod.count);
			parameters.mayHaveMore &= ofMethod.mayHaveMore;
		}
	return parametersOfSelector;
}

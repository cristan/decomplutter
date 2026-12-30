#include "pch.h"
#include "ArgumentCountNarrower.h"
#include "DartApp.h"
#include "DispatchedMembers.h"
#include "il.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <ranges>
#include <utility>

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

static int minArguments(const ArgumentsInRegisters& arguments, const ArgumentRegisterOrder& order)
{
	const auto& indexes = arguments.*order.indexesWithArgument;
	return indexes.empty() ? 0 : *indexes.rbegin() + 1;
}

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
		findUses(app, *fn, analyzer.MachineCodeOf(*fn, &fn->ArgumentsFromCallers()), argumentsOfDispatchCall);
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

void ArgumentCountNarrower::LimitToDeclaredParameters(const DartApp& app)
{
	for (auto* fn : functions) {
		if (fn->CallableFunctionsWithItsCode().size() != 1)
			continue;
		const int declaredCount = HighestArgumentCount(fn->CallableFunctionsWithItsCode().front()->Ptr(), app).value_or(std::numeric_limits<int>::max());
		auto& arguments = fn->ArgumentsFromCallers();
		for (const auto& order : argumentRegisterOrders())
			std::erase_if(arguments.*order.indexesWithArgument, [&](int index) { return index >= declaredCount; });
		const int minInCpuRegisters = std::max(arguments.MinInCpuRegisters(), fn->IsStatic() ? 0 : 1);
		const int minInFpuRegisters = arguments.MinInFpuRegisters();
		if (minInCpuRegisters + minInFpuRegisters > declaredCount)
			continue;
		arguments.maxInCpuRegisters = std::min(arguments.maxInCpuRegisters, declaredCount - minInFpuRegisters);
		arguments.maxInFpuRegisters = std::min(arguments.maxInFpuRegisters, declaredCount - minInCpuRegisters);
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
			const bool passesReceiver = fn->HasFunctionObject() && !fn->IsStatic() && order.maxArguments == &ArgumentsInRegisters::maxInCpuRegisters;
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

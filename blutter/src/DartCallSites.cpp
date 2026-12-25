#include "pch.h"
#include "DartDumper.h"
#include "DartEmitter.h"
#include "DartSignature.h"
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

static void addRegisterParameters(DartFunction& dartFn)
{
	const auto registers = ExplicitParameterRegisters(dartFn);
	if (!registers || std::ranges::any_of(*registers, &A64::Register::IsDecimal))
		return;
	const auto& arguments = dartFn.ArgumentsFromCallers();
	auto& params = dartFn.GetAnalyzedData()->params;
	const int numImplicit = params.implicitParamName ? 1 : 0;
	auto next = params.params.begin();
	for (int index = 0; next != params.params.end() || (index < arguments.maxInCpuRegisters && arguments.writtenCpuRegisterIndexes.contains(index)); ++index) {
		FnParamInfo param{ A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[index] }, A64::Register{}, 0 };
		if (next != params.params.end() && next->paramReg == param.paramReg) {
			++next;
			continue;
		}
		param.position = index - numImplicit;
		if (index < numImplicit)
			param.name = *params.implicitParamName;
		next = params.params.insert(next, std::move(param)) + 1;
		++params.numFixedParam;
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
		if (const auto registers = call->KnownRegisters())
			counts.insert((int)registers->size());
	for (auto* call : callsAtOffset) {
		const auto first = counts.lower_bound(call->MinInCpuRegisters());
		if (first == counts.end() || *first > call->maxInCpuRegisters || (std::next(first) != counts.end() && *std::next(first) <= call->maxInCpuRegisters))
			continue;
		call->writtenCpuRegisterIndexes.insert(*first - 1);
		call->maxInCpuRegisters = *first;
	}
}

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
		const FunctionInstructions code(cfg, data->il_insns, data->machineInstrs, noReachingDefs);
		for (const auto& il : data->il_insns) {
			auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il.get())->GetFunction() : nullptr;
			const bool isDartCall = il->Kind() == ILInstr::GdtCall || (callee != nullptr && !callee->IsStub());
			if (!isDartCall || cfg.IsIrreducible() || cfg.Idom()[code.BlockOf(il->Start())] == -1)
				continue;
			auto& passed = callee != nullptr ? callee->AsFunction()->ArgumentsFromCallers() : argumentsOfDispatchCall[il->Start()];
			if (callee == nullptr) {
				callsAtOffset[static_cast<GdtCallInstr*>(il.get())->Offset()].push_back(&passed);
				passed.writtenCpuRegisterIndexes.insert(0);
				if (code.HasStackArguments(il.get()))
					passed.maxInCpuRegisters = 0;
			}
			const auto recordArguments = [&](const auto& order, int firstRegister, int ArgumentsInRegisters::* maxArguments, std::set<int>& writtenIndexes) {
				for (int index = 0; index < (int)std::size(order); ++index) {
					const A64::Register reg{ (A64::Register::Value)(firstRegister + (int)order[index]) };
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
			// Without an arguments descriptor, the stack holds either all arguments or those that don't fit in the registers.
			const bool mayFillRegisters = passed.maxInCpuRegisters == (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) || passed.maxInFpuRegisters == (int)std::size(dart::DartCallingConvention::kFpuRegistersForArgs);
			if (callee != nullptr && !mayFillRegisters && code.HasStackArguments(il.get()) && ArgumentsDescriptorIn(code.ConstantReadAt(il->Start(), A64::Register::R4)) == dart::Array::null()) {
				lowerMaxArguments(passed, &ArgumentsInRegisters::maxInCpuRegisters, 0);
				lowerMaxArguments(passed, &ArgumentsInRegisters::maxInFpuRegisters, 0);
			}
		}
	}
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& held : heldSinceEntry)
			if (held.ofCaller.*held.maxArguments <= held.index)
				changed |= lowerMaxArguments(held.passed, held.maxArguments, held.index);
	}
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			addRegisterParameters(*dartFn);
	for (const auto& [offset, calls] : callsAtOffset)
		if (!DartApp::UnrelatedMethodsOftenShare(offset) || app.DispatchedMembersAt(offset).size() == 1)
			shareArgumentCounts(calls);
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
		if (const auto selector = app.SelectorOffset(*dartFn))
			namesOfSelector[*selector].insert(dartFn->Name());
	std::unordered_map<const DartFunction*, ArgumentCounts> countsOfFunction;
	for (const auto* dartFn : std::views::values(app.functions)) {
		auto [onStack, typeArguments] = countsOfCallee[dartFn];
		if (const auto selector = app.SelectorOffset(*dartFn)) {
			const auto& selectorCounts = countsOfSelector[*selector];
			onStack.insert(selectorCounts.onStack.begin(), selectorCounts.onStack.end());
			// Selectors of unrelated classes can have the same offset.
			if (namesOfSelector[*selector].size() == 1)
				typeArguments = std::max(typeArguments, selectorCounts.typeArguments);
		}
		countsOfFunction[dartFn] = { onStack.size() == 1 && *onStack.begin() != 0 ? std::optional(*onStack.begin()) : std::nullopt, typeArguments };
	}
	return countsOfFunction;
}

// Returns the highest number of explicit parameters that any method is seen to take in registers,
// by the offset of its selector in the dispatch table and its name.
// Methods with the same selector override each other or the same method, like the `build` of two widgets,
// so their callers pass them the same arguments in registers, also when one of them doesn't read them.
// Selectors of unrelated classes can have the same offset, so the name is part of the key. Unrelated methods that share both are counted together.
std::map<std::pair<int64_t, std::string>, int> DartDumper::dispatchParameterCounts()
{
	std::map<std::pair<int64_t, std::string>, int> counts;
	for (auto* dartFn : std::views::values(app.functions))
		if (const auto selector = app.SelectorOffset(*dartFn)) {
			auto& count = counts[{ *selector, dartFn->Name() }];
			count = std::max(count, explicitParameters(*dartFn).count);
		}
	return counts;
}

#include "pch.h"
#include "DartDumper.h"
#include "ArgumentCountNarrower.h"
#include "DartEmitter.h"
#include "DartLiterals.h"
#include "DartSignature.h"
#include "FunctionInstructions.h"
#include "StackParams.h"
#include "Disassembler.h"
#include "CodeAnalyzer.h"
#include "il.h"
#include "RegisterArgumentCounts.h"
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
	std::unordered_map<int64_t, std::map<std::string, int>> typeArgumentsOfDirectCallsByName;
	for (const auto* dartFn : std::views::values(app.functions))
		if (const auto selector = app.DispatchTable().SelectorOffset(*dartFn)) {
			auto& typeArguments = typeArgumentsOfDirectCallsByName[*selector][dartFn->Name()];
			typeArguments = std::max(typeArguments, countsOfCallee[dartFn].typeArguments);
		}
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
			const auto& typeArgumentsByName = typeArgumentsOfDirectCallsByName.at(*selector);
			typeArguments = typeArgumentsByName.at(dartFn->Name());
			// Selectors of unrelated classes can have the same offset.
			if (typeArgumentsByName.size() == 1) {
				typeArguments = std::max(typeArguments, selectorCounts.typeArguments);
				// Calls that pass more are for an override with optional parameters.
				const auto* data = dartFn->GetAnalyzedData();
				if (onStack.size() > 1 && data != nullptr && data->params.NumOptionalParam() == 0 && stackParameterCountFromReads(data->il_insns) == *onStack.begin())
					onStack = { *onStack.begin() };
			}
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

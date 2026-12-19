#include "pch.h"
#include "DartDumper.h"
#include "DartSignature.h"
#include "Disassembler.h"
#include "CodeAnalyzer.h"
#include "il.h"
#include "Util.h"
#include "DartApp.h"
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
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

// Returns the Dart functions whose callers read r1 after calling them, before writing r1 or reaching a call or branch.
// A call to a Dart function leaves something to read in r1 only when the function returns an unboxed record
// of two fields, which it returns in r0 and r1.
std::unordered_set<DartFnBase*> DartDumper::functionsWithUnboxedRecordReturn()
{
	std::unordered_set<DartFnBase*> functions;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		for (const auto& il : data->il_insns) {
			if (il->Kind() != ILInstr::Call)
				continue;
			auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
			if (callee == nullptr || callee->IsStub() || functions.contains(callee))
				continue;
			if (readsR1AfterCall(data->machineInstrs, il->End()))
				functions.insert(callee);
		}
	}
	return functions;
}

// Returns the offsets that dispatch table calls add to the class id, for each selector that some caller reads r1 after
// calling through, before writing r1 or reaching a call or branch. The functions a call through such a selector
// reaches return an unboxed record of two fields in r0 and r1.
std::unordered_set<int64_t> DartDumper::dispatchSelectorsWithUnboxedRecordReturn()
{
	std::unordered_set<int64_t> selectors;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		for (const auto& il : data->il_insns) {
			if (il->Kind() == ILInstr::GdtCall && readsR1AfterCall(data->machineInstrs, il->End()))
				selectors.insert(static_cast<GdtCallInstr*>(il.get())->Offset());
		}
	}
	return selectors;
}

// Returns whether an array has the shape of an arguments descriptor: four counts first and null last.
static bool isArgumentsDescriptor(const dart::Array& array)
{
	if (array.Length() < 5 || array.At(array.Length() - 1) != dart::Object::null())
		return false;
	for (intptr_t i = 0; i < 4; i++)
		if (!array.At(i).IsSmi())
			return false;
	return true;
}

// Returns how many arguments each function's callers pass on the stack, for the functions whose direct calls
// and calls through their dispatch table selector all pass the same number, and at least one.
// The type arguments that a call to a generic function passes in the stack slot above them don't count.
// A call that loads an arguments descriptor into r4 passes the number of arguments it gives.
// Another passes one for each stack slot up to the highest that it stores at SP after the previous call in address order,
// which leaves out those it passes in registers.
std::unordered_map<const DartFunction*, int> DartDumper::stackArgumentCounts()
{
	const auto& pool = app.GetObjectPool();
	std::unordered_map<int64_t, std::set<int>> countsOfSelector;
	std::unordered_map<const DartFnBase*, std::set<int>> countsOfCallee;
	for (auto* dartFn : std::views::values(app.functions)) {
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
				counts.insert(count);
			}
			else if (il->Kind() == ILInstr::LoadValue && il->GetRegisterLoad().reg == A64::Register::R4) {
				const auto storage = static_cast<LoadValueInstr*>(il.get())->GetValue().Storage();
				const auto& object = dart::Object::Handle(storage.kind == VarStorage::Pool ? pool.ObjectAt(dart::ObjectPool::IndexFromOffset(storage.offset)) : dart::Object::null());
				r4Descriptor = object.IsArray() && isArgumentsDescriptor(dart::Array::Cast(object)) ? dart::Array::Cast(object).ptr() : dart::Array::null();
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
	std::unordered_map<const DartFunction*, int> stackArgumentCountOfFunction;
	for (const auto* dartFn : std::views::values(app.functions)) {
		auto counts = countsOfCallee[dartFn];
		if (const auto selector = app.SelectorOffset(*dartFn)) {
			const auto& selectorCounts = countsOfSelector[*selector];
			counts.insert(selectorCounts.begin(), selectorCounts.end());
		}
		if (counts.size() == 1 && *counts.begin() != 0)
			stackArgumentCountOfFunction.emplace(dartFn, *counts.begin());
	}
	return stackArgumentCountOfFunction;
}

// Returns, by the offset that dispatch table calls add to the class id, the name of the getters or operators at that offset,
// for each offset where every method is a getter or an operator, and all have one name.
std::unordered_map<int64_t, std::string> DartDumper::dispatchGetterAndOperatorNames()
{
	std::unordered_map<int64_t, std::optional<std::string>> sharedNameOfSelector;
	for (auto* dartFn : std::views::values(app.functions)) {
		const auto selector = app.SelectorOffset(*dartFn);
		if (!selector)
			continue;
		const auto kind = dart::Function::Handle(dartFn->Ptr()).kind();
		const bool isGetter = kind == dart::UntaggedFunction::kGetterFunction || kind == dart::UntaggedFunction::kImplicitGetter;
		const bool isOperator = kind == dart::UntaggedFunction::kRegularFunction && !Util::IsDartIdentifier(dartFn->Name());
		const auto name = isGetter || isOperator ? std::optional(dartFn->Name()) : std::nullopt;
		if (const auto [known, isNew] = sharedNameOfSelector.try_emplace(*selector, name); !isNew && known->second != name)
			known->second = std::nullopt;
	}
	std::unordered_map<int64_t, std::string> names;
	for (const auto& [selector, name] : sharedNameOfSelector)
		if (name)
			names.emplace(selector, *name);
	return names;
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

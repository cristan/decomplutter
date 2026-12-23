#include "pch.h"
#include "UnwrittenCode.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <format>

namespace {

std::string kindOfStub(const DartStub& stub) {
	if (stub.kind == DartStub::AllocateUserObjectStub)
		return "object creation";
	if (stub.kind == DartStub::TypeCheckStub)
		return "type check";
	// The first part that the stub's name has counts: `InstantiateTypeNonNullableClassTypeParameter` also has `Null`.
	static const std::vector<std::pair<std::string, std::string>> kindOfNamePart{
		{ "TypeTest", "type check" },
		{ "Subtype", "type check" },
		{ "InstanceOf", "type check" },
		{ "InstantiateType", "generic type argument" },
		{ "Closure", "closure creation" },
		{ "Context", "closure creation" },
		{ "Record", "record creation" },
		{ "Array", "list creation or string interpolation" },
		{ "StaticField", "static field read" },
		{ "Late", "late field read" },
		{ "Null", "null check" },
		{ "RangeError", "index check" },
		{ "Throw", "throw or other call that never returns" },
		{ "DoubleToInteger", "conversion of a double to an int" },
		{ "Identical", "call of identical()" },
		{ "Async", "async or generator function" },
		{ "SyncStar", "async or generator function" },
		{ "SuspendState", "async or generator function" },
	};
	const auto name = stub.FullName();
	const auto match = std::ranges::find_if(kindOfNamePart, [&](const auto& entry) { return name.find(entry.first) != std::string::npos; });
	return match != kindOfNamePart.end() ? match->second : "math or runtime call";
}

std::string kindOfCall(DartFnBase* callee) {
	if (callee->IsStub())
		return kindOfStub(*callee->AsStub());
	switch (callee->AsFunction()->Kind()) {
	case DartFunction::CONSTRUCTOR: return "constructor call";
	case DartFunction::GETTER: return "getter call";
	case DartFunction::SETTER: return "setter call";
	default: return "method or function call";
	}
}

std::string kindOfDispatchCall(const std::optional<std::vector<DispatchTarget>>& targets) {
	const auto isAnyTarget = [&](const std::function<bool(const dart::Function&)>& predicate) {
		return targets && std::ranges::any_of(*targets, [&](const DispatchTarget& target) { return predicate(dart::Function::Handle(target.method)); });
	};
	if (isAnyTarget([](const dart::Function& method) { return method.IsSetterFunction() || method.IsImplicitSetterFunction(); }))
		return "setter call";
	if (isAnyTarget([](const dart::Function& method) { return method.IsGetterFunction() || method.IsImplicitGetterFunction(); }))
		return "getter call";
	return "method or function call";
}

// Returns whether the instruction only passes a value on, in another form or another place.
bool passesValueOn(ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::LoadClassId:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::MoveReg:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadStackSlot:
	case ILInstr::LoadInt32:
	case ILInstr::BoxInt64:
		return true;
	default:
		return false;
	}
}

}  // namespace

void countUnwrittenCode(const std::set<std::string>& kindsInFunction, uint64_t fnAddr, UnwrittenCodeCounts& counts) {
	for (const auto& kind : kindsInFunction) {
		auto& count = counts[kind];
		const bool isOnlyKind = kindsInFunction.size() == 1;
		if (count.functions == 0 || (isOnlyKind && count.functionsWithoutOtherKinds == 0))
			count.exampleAddr = fnAddr;
		++count.functions;
		count.functionsWithoutOtherKinds += isOnlyKind;
	}
}

std::string unwrittenCodeText(const UnwrittenCodeCounts& counts) {
	std::vector<std::pair<std::string, UnwrittenCodeCount>> sorted(counts.begin(), counts.end());
	std::ranges::sort(sorted, std::greater{}, [](const auto& entry) { return std::pair{ entry.second.functionsWithoutOtherKinds, entry.second.functions }; });
	std::string text = std::format("\nwhat keeps functions from being complete Dart:\n{:>9}  {:>12}  {}\n", "functions", "nothing else", "kind");
	for (const auto& [kind, count] : sorted)
		text += std::format("{:>9}  {:>12}  {}, for example in the function at {:#x}\n", count.functions, count.functionsWithoutOtherKinds, kind, count.exampleAddr);
	return text;
}

std::string UnwrittenCode::kindOfUnknown(const MachineInstr& instr) const {
	// The compiler puts a `brk` after a call that never returns.
	if (instr.id == ARM64_INS_BRK)
		return "throw or other call that never returns";
	const auto isDynamicCallTarget = [&](A64::Register reg) {
		const auto* constant = code.ConstantReadAt(instr.addr, reg);
		return constant != nullptr && constant->RawTypeId() == dart::kFunctionCid && !static_cast<const VarFunctionCode*>(constant)->dynamicCallSelector.empty();
	};
	// A dynamic call loads its target as a constant, or with an `ldp` from the constant's address in the object pool.
	if (instr.id == ARM64_INS_LDP && instr.writes[A64::Register::LR] && isDynamicCallTarget(A64::TMP_REG))
		return "dynamic call";
	if (instr.id == ARM64_INS_BLR) {
		if (isDynamicCallTarget(A64::Register::LR))
			return "dynamic call";
		if (const auto* load = code.LastWriteOfRegister(A64::Register::LR, instr.addr); load != nullptr && load->id == ARM64_INS_LDP)
			return kindOfUnknown(*load);
		const auto* cache = code.ConstantReadAt(instr.addr, A64::Register{ dart::TypeTestABI::kSubtypeTestCacheReg });
		if (cache != nullptr && cache->RawTypeId() == dart::kNullCid && static_cast<const VarNull*>(cache)->typeCheckedValueName)
			return "type check";
	}
	return std::format("unrecognized instruction `{}`", GetCsInstructionName((arm64_insn)instr.id));
}

std::string UnwrittenCode::kindOf(ILInstr* il) const {
	switch (il->Kind()) {
	case ILInstr::Unknown: return kindOfUnknown(static_cast<UnknownInstr*>(il)->machineInstr);
	case ILInstr::Call: return kindOfCall(static_cast<CallInstr*>(il)->GetFunction());
	case ILInstr::GdtCall: return kindOfDispatchCall(dispatchTargetsAt(static_cast<GdtCallInstr*>(il)->Offset()));
	case ILInstr::ClosureCall: return "closure call";
	case ILInstr::CallLeafRuntime: return "math or runtime call";
	case ILInstr::FfiCall: return "native call";
	case ILInstr::LoadValue: return "constant";
	case ILInstr::LoadField: return "field read";
	case ILInstr::StoreField:
	case ILInstr::WriteBarrier: return "field write";
	case ILInstr::LoadStaticField: return "static field read";
	case ILInstr::StoreStaticField: return "static field write";
	case ILInstr::LoadArrayElement: return "list element read";
	case ILInstr::StoreArrayElement: return "list element write";
	case ILInstr::AllocateObject: return static_cast<AllocateObjectInstr*>(il)->dartCls.Id() == dart::kDoubleCid ? "double value" : "object creation";
	case ILInstr::Compare:
	case ILInstr::ConditionalBranch: return "condition";
	case ILInstr::BranchIfSmi:
	case ILInstr::TestType: return "type check";
	case ILInstr::Select: return "value that depends on a condition";
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp: return "int arithmetic";
	default: return "unrecognized assembly";
	}
}

std::set<std::string> UnwrittenCode::KindsOf(ILInstr* il) {
	std::set<std::string> kinds;
	const auto* operation = operations.Containing(il->Start());
	for (SsaValue* value : operation != nullptr ? operation->ReadValues() : valuesReadBy(il)) {
		const auto& kindsBehindValue = KindsOf(value);
		kinds.insert(kindsBehindValue.begin(), kindsBehindValue.end());
	}
	ILInstr* named = operation != nullptr ? code.InstructionAt(*operation->InstructionAddrs().begin()) : il;
	if (kinds.empty() && !passesValueOn(named))
		kinds.insert(kindOf(named));
	return kinds;
}

const std::set<std::string>& UnwrittenCode::KindsOf(SsaValue* value) {
	const auto [known, isNew] = kindsOfValue.try_emplace(value);
	auto& kinds = known->second;
	if (!isNew || isWritable(value))
		return kinds;
	if (value->kind == SsaValue::Def)
		kinds = KindsOf(code.InstructionAt(value->defAddr));
	else {
		if (value->kind == SsaValue::Phi && code.Cfg().IsLoopHeader(value->block))
			kinds.insert("loop");
		for (SsaValue* operand : value->operands) {
			const auto& kindsBehindOperand = KindsOf(finalReplacement(operand));
			kinds.insert(kindsBehindOperand.begin(), kindsBehindOperand.end());
		}
		if (value->kind == SsaValue::Phi && kinds.empty())
			kinds.insert("value that depends on a condition");
	}
	return kinds;
}

std::vector<SsaValue*> UnwrittenCode::valuesReadBy(ILInstr* il) const {
	const auto& uses = code.Reaching().useOf;
	std::vector<SsaValue*> values;
	for (auto use = uses.lower_bound({ il->Start(), 0 }); use != uses.end() && use->first.first < il->End(); ++use)
		values.push_back(use->second);
	if (il->Kind() == ILInstr::Call) {
		auto* callee = static_cast<CallInstr*>(il)->GetFunction();
		SsaValue* receiver = callee->IsStub() || callee->AsFunction()->IsStatic() ? nullptr : code.ArgumentIn(il, A64::Register::R1);
		if (receiver != nullptr)
			values.push_back(receiver);
	}
	return values;
}

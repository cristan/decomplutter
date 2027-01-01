#include "pch.h"
#include "UnboxedInts.h"
#include "DartApp.h"
#include "DartClosures.h"
#include "FunctionAnalysis.h"
#include "IntCalculation.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <unordered_map>
#include <vector>

static bool hasShiftThatMayMakeSmi(DartFunction& dartFn)
{
	return dartFn.GetAnalyzedData() != nullptr && std::ranges::any_of(dartFn.GetAnalyzedData()->il_insns, [](const auto& il) { return MayMakeSmi(il.get()); });
}

static std::vector<SsaValue*> shiftsThatMayMakeSmis(const FunctionInstructions& code)
{
	std::vector<SsaValue*> shifts;
	for (const auto& value : code.Reaching().pool)
		if (const ILInstr* definition = code.DefinitionOf(value.get()); definition != nullptr && MayMakeSmi(definition) && !SelectedSmiFrom(code, definition))
			shifts.push_back(value.get());
	return shifts;
}

IntEvidence EvidenceOfArgument(ILInstr* call, int location, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context)
{
	if (auto* callee = calledFunction(call))
		return callee->ArgumentsFromCallers().intEvidence[location];
	if (call->Kind() != ILInstr::GdtCall)
		return {};
	const auto* dispatchCall = static_cast<GdtCallInstr*>(call);
	const auto& evidenceOfArgument = context.evidenceOfDispatchedArgument;
	auto evidence = evidenceOfArgument.find({ dispatchCall->Offset(), std::nullopt, location });
	if (evidence == evidenceOfArgument.end())
		if (const auto members = membersCalledBy(dispatchCall); members.size() == 1)
			evidence = evidenceOfArgument.find({ dispatchCall->Offset(), *members.begin(), location });
	return evidence != evidenceOfArgument.end() ? evidence->second : IntEvidence{};
}

IntEvidence EvidenceOfInt(const FunctionInstructions& code, SsaValue* value, const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& membersCalledBy, const DecompilationContext& context)
{
	IntEvidence evidence{ HoldsUnboxedInt(code, value), HoldsObject(code, value) };
	if (code.ReturnedValues().contains(value))
		evidence |= code.Function().EvidenceOfReturnedInt();
	for (const auto& [read, readValue] : code.Reaching().useOf)
		if (readValue == value)
			evidence |= EvidenceOfArgument(code.InstructionAt(read.first), read.second, membersCalledBy, context);
	return evidence;
}

void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context)
{
	if (!hasShiftThatMayMakeSmi(dartFn))
		return;
	std::map<uint64_t, bool> isDoubledAt;
	{
		const FunctionAnalysis analysis(*dartFn.GetAnalyzedData(), context);
		const auto& code = analysis.code;
		const auto membersCalledBy = [&](const GdtCallInstr* call) { return context.MembersCalledBy(call, code); };
		for (SsaValue* shift : shiftsThatMayMakeSmis(code))
			if (const auto isUnboxed = EvidenceOfInt(code, shift, membersCalledBy, context).IsUnboxed())
				isDoubledAt.emplace(shift->defAddr, *isUnboxed);
	}
	for (auto& il : dartFn.GetAnalyzedData()->il_insns)
		if (const auto found = isDoubledAt.find(il->Start()); found != isDoubledAt.end()) {
			const auto* shift = static_cast<const BinaryOpInstr*>(il.get());
			const bool isDoubled = found->second;
			if (isDoubled)
				il = std::make_unique<BinaryOpInstr>(il->Range(), BinaryOpInstr::Op::Mul, shift->width, shift->dstReg, shift->lhs, CompareInstr::Operand::FromImm(2));
			else
				il = std::make_unique<BoxInt64Instr>(il->Range(), shift->dstReg, shift->lhs.reg);
		}
}

// Records whether the parameters hold ints or objects, and returns that by the value of each parameter.
static std::map<const SsaValue*, IntEvidence*> recordEvidenceOfParameters(const FunctionInstructions& code)
{
	std::map<const SsaValue*, IntEvidence*> evidenceOfParameter;
	for (const auto& value : code.Reaching().pool) {
		const auto reg = code.ArgumentRegisterOf(*value);
		if (!reg.IsSet())
			continue;
		auto& evidence = code.Function().ArgumentsFromCallers().intEvidence[(int)reg];
		evidence |= { HoldsUnboxedInt(code, value.get(), true), HoldsObject(code, value.get()) };
		evidenceOfParameter.emplace(value.get(), &evidence);
	}
	return evidenceOfParameter;
}

IntEvidence* UnboxedIntArguments::evidenceOfDispatchedArgument(int64_t offset, const std::optional<DispatchedMember>& calledMember, int reg)
{
	const auto [evidence, isNew] = context.evidenceOfDispatchedArgument.try_emplace({ offset, calledMember, reg });
	if (isNew)
		for (const auto& [member, methods] : app.DispatchTable().MembersAt(offset))
			if (!calledMember || member == *calledMember)
				for (const auto method : methods)
					if (auto* fn = app.FunctionOf(dart::Function::Handle(method)); fn != nullptr && !fn->IsStub())
						evidenceWherePassedOn[&evidence->second].insert(&fn->AsFunction()->ArgumentsFromCallers().intEvidence[reg]);
	return &evidence->second;
}

IntEvidence* UnboxedIntArguments::evidenceOfPassedArgument(const FunctionInstructions& code, ILInstr* call, int reg)
{
	if (auto* callee = calledFunction(call))
		return &callee->ArgumentsFromCallers().intEvidence[reg];
	if (call->Kind() != ILInstr::GdtCall)
		return nullptr;
	const auto* dispatchCall = static_cast<GdtCallInstr*>(call);
	const auto offset = dispatchCall->Offset();
	if (!app.DispatchTable().MayRunUnrelatedMethodsAt(offset))
		return evidenceOfDispatchedArgument(offset, std::nullopt, reg);
	for (const auto& member : app.DispatchTable().MembersAt(offset) | std::views::keys)
		evidenceOfDispatchedArgument(offset, member, reg);
	const auto members = context.MembersCalledBy(dispatchCall, code);
	return members.size() == 1 ? evidenceOfDispatchedArgument(offset, *members.begin(), reg) : nullptr;
}

void UnboxedIntArguments::AddFunction(const FunctionInstructions& code)
{
	const auto evidenceOfParameter = recordEvidenceOfParameters(code);
	const auto evidenceFromConstant = [&](const SsaValue* value) {
		const auto* constant = code.LoadedConstant(value);
		const auto number = Immediate(constant);
		return IntEvidence{ number.value_or(0) % 2 != 0, constant != nullptr && !number };
	};
	const auto addCalleePassedEvenNumber = [&](ILInstr* call, const SsaValue* value) {
		const auto number = Immediate(code.LoadedConstant(value)).value_or(0);
		if (auto* callee = calledFunction(call); callee != nullptr && number != 0 && number % 2 == 0)
			calleesPassedEvenNumbers.insert(callee);
	};
	for (const auto& [read, value] : code.Reaching().useOf) {
		auto* evidence = evidenceOfPassedArgument(code, code.InstructionAt(read.first), read.second);
		if (evidence == nullptr)
			continue;
		addCalleePassedEvenNumber(code.InstructionAt(read.first), value);
		*evidence |= evidenceFromConstant(value);
		*evidence |= { IsSetAsUnboxedInt(code, value), IsSetAsObject(code, value) };
		if (const auto parameter = evidenceOfParameter.find(value); parameter != evidenceOfParameter.end())
			evidenceWherePassedOn[parameter->second].insert(evidence);
	}
	for (const auto& [read, value] : code.Reaching().registerAtCall) {
		if (code.Reaching().possibleLeftovers.contains(read))
			continue;
		auto* call = code.InstructionAt(read.first);
		addCalleePassedEvenNumber(call, value);
		if (auto* evidence = evidenceOfPassedArgument(code, call, read.second))
			*evidence |= evidenceFromConstant(value);
	}
	for (const auto& [argument, store] : code.Reaching().stackArgumentAtCall) {
		const auto [callAddr, slot] = argument;
		auto* call = code.InstructionAt(callAddr);
		const SsaValue* value = code.ValueReadAt(store.first, A64::Register::Value{ store.second });
		// Calls with an arguments descriptor can pass fewer arguments, which moves the others to other slots.
		if (value == nullptr || code.ArgumentsDescriptor(call) != dart::Array::null())
			continue;
		if (auto* evidence = evidenceOfPassedArgument(code, call, stackArgumentLocation(slot))) {
			*evidence |= evidenceFromConstant(value);
			*evidence |= { IsSetAsUnboxedInt(code, value), IsSetAsObject(code, value) };
		}
	}
}

#ifndef NO_CODE_ANALYSIS
void UnboxedIntArguments::AddParametersOfCalleesPassedEvenNumbers(CodeAnalyzer& analyzer)
{
	for (auto* callee : calleesPassedEvenNumbers) {
		if (callee->GetAnalyzedData() != nullptr)
			continue;
		analyzer.Analyze(*callee);
		if (callee->GetAnalyzedData() == nullptr)
			continue;
		for (const auto& il : callee->GetAnalyzedData()->il_insns)
			if (il->Kind() == ILInstr::GdtCall)
				context.argumentsOfDispatchCall.try_emplace(il->Start());
		recordEvidenceOfParameters(FunctionAnalysis(*callee->GetAnalyzedData(), context).code);
		callee->SetAnalyzedData(nullptr);
	}
}
#endif // NO_CODE_ANALYSIS

void UnboxedIntArguments::AddEvidenceWherePassedOn()
{
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& [evidence, evidenceOfPassedArguments] : evidenceWherePassedOn) {
			const auto previousEvidence = *evidence;
			for (const auto* passedOn : evidenceOfPassedArguments)
				*evidence |= *passedOn;
			changed |= *evidence != previousEvidence;
		}
	}
}

// Records how functions return ints, and returns those that return an int shifted left by 1, or an even constant other than 0.
static std::set<DartFunction*> findFunctionsReturningEvenInts(const DartApp& app, const DecompilationContext& context)
{
	std::set<DartFunction*> withEvenNumber;
	const auto loadsReturnedImmediate = [](const auto& il) {
		const auto load = il->GetRegisterLoad();
		return load.reg == A64::Register{ A64::Register::R0 } && Immediate(load.value).value_or(0) != 0;
	};
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr || (std::ranges::none_of(dartFn->GetAnalyzedData()->il_insns, loadsReturnedImmediate) && !hasShiftThatMayMakeSmi(*dartFn)))
			continue;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		auto& evidence = dartFn->EvidenceOfReturnedInt();
		// Closures, field initializers and async functions always return objects.
		evidence.hasObject = isNonImplicitClosure(*dartFn) || dartFn->AsyncMarker() == "async" || dart::Function::Handle(dartFn->Ptr()).kind() == dart::UntaggedFunction::kFieldInitializer;
		for (SsaValue* value : code.ReturnedValues()) {
			const auto* constant = code.LoadedConstant(value);
			const int64_t number = Immediate(constant).value_or(0);
			const bool isOdd = number % 2 != 0;
			const ILInstr* definition = code.DefinitionOf(value);
			if ((number != 0 && !isOdd) || (definition != nullptr && MayMakeSmi(definition)))
				withEvenNumber.insert(dartFn);
			evidence.hasUnboxedInt |= isOdd || HoldsUnboxedInt(code, value);
			evidence.hasObject |= (constant != nullptr && !Immediate(constant)) || IsSetAsObject(code, value) || HoldsObject(code, value);
		}
	}
	return withEvenNumber;
}

void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context)
{
	const auto withEvenNumber = findFunctionsReturningEvenInts(app, context);
	using FunctionsByMember = std::map<DispatchedMember, std::vector<DartFunction*>>;
	std::unordered_map<int64_t, FunctionsByMember> functionsAtOffset;
	const auto functionsByMemberAtOffsetOf = [&](const GdtCallInstr* call) -> const FunctionsByMember& {
		const auto [known, isNew] = functionsAtOffset.try_emplace(call->Offset());
		if (const auto& targets = app.DispatchTable().TargetsAt(call->Offset()); isNew && !targets.hasUnknownMethod)
			for (const auto& [member, methods] : targets.methods)
				for (const auto method : methods)
					if (auto* fn = app.FunctionOf(dart::Function::Handle(method)); fn != nullptr && !fn->IsStub() && withEvenNumber.contains(fn->AsFunction()))
						known->second[member].push_back(fn->AsFunction());
		return known->second;
	};
	const auto mayCallFunctionWithEvenNumber = [&](ILInstr* il) {
		return il->Kind() == ILInstr::GdtCall ? !functionsByMemberAtOffsetOf(static_cast<GdtCallInstr*>(il)).empty() : withEvenNumber.contains(calledFunction(il));
	};
	const auto functionsCalledBy = [&](ILInstr* il, const FunctionInstructions& code) {
		if (il->Kind() != ILInstr::GdtCall)
			return std::vector{ calledFunction(il) };
		const auto& functionsByMember = functionsByMemberAtOffsetOf(static_cast<GdtCallInstr*>(il));
		const auto members = context.MembersCalledBy(static_cast<GdtCallInstr*>(il), code);
		const auto functions = members.size() == 1 ? functionsByMember.find(*members.begin()) : functionsByMember.end();
		return functions != functionsByMember.end() ? functions->second : std::vector<DartFunction*>{};
	};
	for (auto* caller : app.AllFunctions()) {
		if (caller->GetAnalyzedData() == nullptr || std::ranges::none_of(caller->GetAnalyzedData()->il_insns, [&](const auto& il) { return mayCallFunctionWithEvenNumber(il.get()); }))
			continue;
		const FunctionAnalysis analysis(*caller->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		for (const auto& il : code.All()) {
			if (!code.IsReachable(il->Start()) || !mayCallFunctionWithEvenNumber(il))
				continue;
			SsaValue* result = code.ResultOfCallAt(il->Start());
			for (auto* fn : functionsCalledBy(il, code)) {
				fn->EvidenceOfReturnedInt().hasUnboxedInt |= HoldsUnboxedInt(code, result);
				fn->EvidenceOfReturnedInt().hasObject |= HoldsObject(code, result);
			}
		}
	}
	// Methods that override the same method return an int the same way.
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->MergedWith() == nullptr)
			continue;
		for (const auto& methods : app.DispatchTable().TargetsAt(*app.DispatchTable().SelectorOffset(*dartFn)).methods | std::views::values)
			if (std::ranges::find(methods, dartFn->Ptr()) != methods.end())
				for (const auto method : methods)
					dartFn->EvidenceOfReturnedInt() |= app.FunctionOf(dart::Function::Handle(method))->AsFunction()->EvidenceOfReturnedInt();
	}
}

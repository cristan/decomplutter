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

static std::vector<std::pair<DartFunction*, int>> parametersSetTo(const FunctionInstructions& code, const SsaValue* argument)
{
	std::vector<std::pair<DartFunction*, int>> parameters;
	for (const auto& [read, value] : code.Reaching().useOf) {
		auto* call = value == argument ? code.InstructionOfKindAt<CallInstr>(read.first, ILInstr::Call) : nullptr;
		if (call != nullptr && call->GetFunction() != nullptr && !call->GetFunction()->IsStub())
			parameters.emplace_back(call->GetFunction()->AsFunction(), read.second);
	}
	return parameters;
}

void interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context)
{
	if (!hasShiftThatMayMakeSmi(dartFn))
		return;
	std::map<uint64_t, bool> isDoubledAt;
	{
		const FunctionAnalysis analysis(*dartFn.GetAnalyzedData(), context);
		const auto& code = analysis.code;
		const auto returnedValues = code.ReturnedValues();
		for (SsaValue* shift : shiftsThatMayMakeSmis(code)) {
			IntEvidence evidence{ HoldsUnboxedInt(code, shift), HoldsObject(code, shift) };
			if (returnedValues.contains(shift))
				evidence |= dartFn.EvidenceOfReturnedInt();
			for (const auto& [callee, reg] : parametersSetTo(code, shift))
				evidence |= callee->ArgumentsFromCallers().evidenceFromUse[reg];
			if (const auto isUnboxed = evidence.IsUnboxed())
				isDoubledAt.emplace(shift->defAddr, *isUnboxed);
		}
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

void findWhetherEvenNumbersAreSmis(const DartApp& app, const DecompilationContext& context)
{
	std::vector<std::pair<DartFunction*, int>> pending;
	for (auto* dartFn : app.AllFunctions()) {
		for (const int reg : dartFn->ArgumentsFromCallers().withEvenNumber)
			pending.emplace_back(dartFn, reg);
		if (!hasShiftThatMayMakeSmi(*dartFn))
			continue;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		for (const SsaValue* shift : shiftsThatMayMakeSmis(analysis.code))
			std::ranges::copy(parametersSetTo(analysis.code, shift), std::back_inserter(pending));
	}
	std::map<std::pair<DartFunction*, int>, std::vector<std::pair<DartFunction*, int>>> passedOnTo;
	for (size_t i = 0; i < pending.size(); ++i) {
		const auto [dartFn, reg] = pending[i];
		if (dartFn->GetAnalyzedData() == nullptr || !passedOnTo.try_emplace(pending[i]).second)
			continue;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		const auto& params = dartFn->GetAnalyzedData()->params;
		const auto argument = std::ranges::find_if(code.Reaching().pool, [&](const auto& value) {
			return value->kind == SsaValue::Param ? value->paramIndex < params.NumParam() && params.params[value->paramIndex].paramReg == A64::Register::Value{ reg }
				: value->kind == SsaValue::LiveIn && !value->var.slot && value->var.reg == reg;
		});
		if (argument == code.Reaching().pool.end())
			continue;
		dartFn->ArgumentsFromCallers().evidenceFromUse[reg] = { HoldsUnboxedInt(code, argument->get()), HoldsObject(code, argument->get()) };
		for (const auto& parameter : parametersSetTo(code, argument->get())) {
			pending.push_back(parameter);
			passedOnTo[{ dartFn, reg }].push_back(parameter);
		}
	}
	for (bool changed = true; changed; ) {
		changed = false;
		for (const auto& [parameter, passedOn] : passedOnTo) {
			auto& evidence = parameter.first->ArgumentsFromCallers().evidenceFromUse[parameter.second];
			const auto previousEvidence = evidence;
			for (const auto& [callee, reg] : passedOn)
				evidence |= callee->ArgumentsFromCallers().evidenceFromUse[reg];
			changed |= evidence != previousEvidence;
		}
	}
}

static bool isLoadedAsObject(const FunctionInstructions& code, const SsaValue* value)
{
	const auto* constant = code.LoadedConstant(value);
	const ILInstr* definition = code.DefinitionOf(value);
	return (constant != nullptr && !Immediate(constant)) || (definition != nullptr && (definition->Kind() == ILInstr::BoxInt64 || definition->Kind() == ILInstr::LoadStaticField
		|| (definition->Kind() == ILInstr::LoadField && static_cast<const LoadFieldInstr*>(definition)->size == dart::kCompressedWordSize)));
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
		// Closures and field initializers always return objects.
		evidence.hasObject = isNonImplicitClosure(*dartFn) || dart::Function::Handle(dartFn->Ptr()).kind() == dart::UntaggedFunction::kFieldInitializer;
		for (SsaValue* value : code.ReturnedValues()) {
			const int64_t number = Immediate(code.LoadedConstant(value)).value_or(0);
			const bool isOdd = number % 2 != 0;
			const ILInstr* definition = code.DefinitionOf(value);
			if ((number != 0 && !isOdd) || (definition != nullptr && MayMakeSmi(definition)))
				withEvenNumber.insert(dartFn);
			evidence.hasUnboxedInt |= isOdd || HoldsUnboxedInt(code, value);
			evidence.hasObject |= isLoadedAsObject(code, value) || HoldsObject(code, value);
		}
	}
	return withEvenNumber;
}

void findWhetherReturnedIntsAreUnboxed(const DartApp& app, const DecompilationContext& context)
{
	const auto withEvenNumber = findFunctionsReturningEvenInts(app, context);
	std::unordered_map<int64_t, std::vector<DartFunction*>> functionsAtOffset;
	const auto functionsCalledBy = [&](ILInstr* il) -> std::vector<DartFunction*> {
		if (il->Kind() == ILInstr::Call) {
			auto* callee = static_cast<CallInstr*>(il)->GetFunction();
			return callee != nullptr && !callee->IsStub() && withEvenNumber.contains(callee->AsFunction()) ? std::vector{ callee->AsFunction() } : std::vector<DartFunction*>{};
		}
		if (il->Kind() != ILInstr::GdtCall)
			return {};
		const auto offset = static_cast<GdtCallInstr*>(il)->Offset();
		const auto [known, isNew] = functionsAtOffset.try_emplace(offset);
		if (const auto& targets = app.DispatchTable().TargetsAt(offset); isNew && !targets.hasUnknownMethod)
			for (const auto& methods : targets.methods | std::views::values)
				for (const auto method : methods)
					if (auto* fn = app.FunctionOf(dart::Function::Handle(method)); fn != nullptr && !fn->IsStub() && withEvenNumber.contains(fn->AsFunction()))
						known->second.push_back(fn->AsFunction());
		return known->second;
	};
	for (auto* caller : app.AllFunctions()) {
		if (caller->GetAnalyzedData() == nullptr || std::ranges::all_of(caller->GetAnalyzedData()->il_insns, [&](const auto& il) { return functionsCalledBy(il.get()).empty(); }))
			continue;
		const FunctionAnalysis analysis(*caller->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		for (const auto& il : code.All()) {
			const auto called = code.IsReachable(il->Start()) ? functionsCalledBy(il.get()) : std::vector<DartFunction*>{};
			if (called.empty() || (il->Kind() == ILInstr::GdtCall && context.MembersCalledBy(static_cast<GdtCallInstr*>(il.get()), code).size() != 1))
				continue;
			SsaValue* result = code.ResultOfCallAt(il->Start());
			for (auto* fn : called) {
				fn->EvidenceOfReturnedInt().hasUnboxedInt |= HoldsUnboxedInt(code, result);
				fn->EvidenceOfReturnedInt().hasObject |= HoldsObject(code, result);
			}
		}
	}
}

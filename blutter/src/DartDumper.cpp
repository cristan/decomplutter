#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartLiterals.h"
#include "DartSignature.h"
#include "DartThreadInfo.h"
#include "DecompilationContext.h"
#include "DispatchedMembers.h"
#include "CallArguments.h"
#include "CodeAnalyzer.h"
#include "FunctionAssembly.h"
#include "FunctionCfg.h"
#include "FunctionCode.h"
#include "Ssa.h"
#include "DartEmitter.h"
#include "CapturedThis.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "IntCalculation.h"
#include "MixedBody.h"
#include "Operation.h"
#include "ProcessResults.h"
#include "il.h"
#include "Util.h"
#include "VarValue.h"
#include "DartApp.h"
#include <sstream>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <optional>
#include <functional>

#ifndef NO_CODE_ANALYSIS
// TODO: move arm64 specific code to *_arm64 file

namespace {

// Returns short strings that a recovered function loads and names of functions it calls, to recognise it by.
// Stubs and unnamed functions are omitted.
static std::string recoveredFunctionAnchors(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	std::vector<std::string> strings;
	std::vector<std::string> calls;
	std::unordered_set<std::string> seenStr;
	std::unordered_set<std::string> seenCall;
	for (const auto& ilp : il_insns) {
		ILInstr* il = ilp.get();
		if (const auto loaded = il->GetRegisterLoad(); loaded.value != nullptr && loaded.value->RawTypeId() == dart::kStringCid) {
			const auto& text = reinterpret_cast<VarString*>(loaded.value)->str;
			if (!text.empty() && text.size() <= 40 && strings.size() < 6 && seenStr.insert(text).second)
				strings.push_back(RenderConstant(loaded.value).text);
		}
		else if (il->Kind() == ILInstr::Call) {
			if (auto* fn = static_cast<CallInstr*>(il)->GetFunction(); fn != nullptr && !fn->IsStub() && fn->Name() != "__unknown_function__") {
				auto name = fn->FullName();
				if (name.size() <= 60 && calls.size() < 4 && seenCall.insert(name).second)
					calls.push_back(std::move(name));
			}
		}
	}
	if (strings.empty() && calls.empty())
		return {};

	std::string out;
	for (size_t i = 0; i < strings.size(); i++)
		out += (i == 0 ? " " : ", ") + strings[i];
	for (size_t i = 0; i < calls.size(); i++)
		out += (i == 0 ? (strings.empty() ? " calls " : "; calls ") : ", ") + calls[i];
	return out;
}

} // namespace

// The frame offsets of a function's stack parameters by their indexes, and their number when only its callers show it.
struct StackParams {
	std::map<int, int> offsetOfParam;
	std::optional<int> countFromCallers;
	// Whether there can be more parameters before those in offsetOfParam.
	bool mayMissFirst = false;
};

static int stackParameterCountFromReads(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	const bool hasFrame = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::EnterFrame; });
	int count = 0;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::LoadFrameSlot)
			count = std::max(count, static_cast<LoadFrameSlotInstr*>(il.get())->fpOffset / (int)sizeof(void*) - 1);
		else if (il->Kind() == ILInstr::LoadStackSlot && !hasFrame)
			count = std::max(count, static_cast<LoadStackSlotInstr*>(il.get())->slot + 1);
	return count;
}

static StackParams stackParams(DartFunction* dartFn, const DecompilationContext& context)
{
	StackParams result;
	int count = 0;
	if (dartFn->NumParam() != 0) {
		if (dartFn->NumOptionalParam() == 0)
			count = dartFn->NumParam();
	}
	// The arguments its callers put on the stack leave out those in registers and can leave out optional ones,
	// so they are all its parameters only for a function that reads neither.
	else if (auto& params = dartFn->GetAnalyzedData()->params;
		params.NumOptionalParam() == 0 && std::ranges::none_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end() && counts->second.onStack) {
			count = *counts->second.onStack;
			result.countFromCallers = count;
		}
		else if (!params.implicitParamName) {
			count = stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns);
			result.mayMissFirst = true;
		}
	for (int i = 0; i < count; i++)
		result.offsetOfParam[i] = (count + 1 - i) * (int)sizeof(void*);
	return result;
}

static bool onlyReturnsTearOffOfArgument(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	constexpr int kOffsetOfLastStackArgument = 2 * (int)sizeof(void*);
	const auto loadsArgument = [](const auto& il) { return il->Kind() == ILInstr::LoadFrameSlot && static_cast<LoadFrameSlotInstr*>(il.get())->fpOffset == kOffsetOfLastStackArgument; };
	return std::ranges::count_if(il_insns, loadsArgument) == 1 && std::ranges::count_if(il_insns, [](const auto& il) { return allocatesClosure(il.get()); }) == 1
		&& std::ranges::all_of(il_insns, [&](const auto& il) {
			return il->Kind() == ILInstr::EnterFrame || il->Kind() == ILInstr::LoadValue || il->Kind() == ILInstr::LeaveFrame || il->Kind() == ILInstr::Return
				|| loadsArgument(il) || allocatesClosure(il.get());
		});
}

static void setPositionsFromStackSlots(FnParams& params, int paramCount)
{
	for (auto& param : params.params) {
		if (!param.stackSlot)
			continue;
		param.position = paramCount + 1 - *param.stackSlot - (params.implicitParamName ? 1 : 0);
		if (*param.position >= 0 && param.name == "this") {
			param.name.clear();
			param.type = nullptr;
		}
	}
}

void DartDumper::nameParametersFromLast(DartFunction& dartFn, const DecompilationContext& context)
{
	const auto onStack = stackParams(&dartFn, context);
	const int paramCount = onStack.mayMissFirst ? (int)onStack.offsetOfParam.size() : 0;
	for (int fromLast = 0; fromLast < paramCount; ++fromLast)
		dartFn.GetAnalyzedData()->params.replacementNameOfArg.try_emplace(paramCount - 1 - fromLast, fromLast == 0 ? "lastArg" : std::format("lastArgMinus{}", fromLast));
}

struct FunctionAnalysis {
	const FunctionCfg cfg;
	const StackParams stackParameters;
	const SsaAnnotations ssa;
	const FunctionInstructions code;

	FunctionAnalysis(AnalyzedFnData& analyzed, const DecompilationContext& context)
		: cfg(FunctionCfg::Build(analyzed)),
		stackParameters(stackParams(&analyzed.dartFn, context)),
		ssa(BuildSsaAnnotations(cfg, analyzed.machineInstrs, analyzed.il_insns, analyzed.params, stackParameters.offsetOfParam,
			analyzed.dartFn.Name() == "__unknown_function__", context.unboxedRecordReturns, context.argumentsOfDispatchCall, &analyzed.dartFn)),
		code(cfg, analyzed.il_insns, analyzed.machineInstrs, ssa.reaching) {}
};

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

void DartDumper::interpretLeftShiftsByOne(DartFunction& dartFn, const DecompilationContext& context)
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

void DartDumper::findWhetherEvenNumbersAreSmis(const DecompilationContext& context)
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
std::set<DartFunction*> DartDumper::findFunctionsReturningEvenInts(const DecompilationContext& context)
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

void DartDumper::findWhetherReturnedIntsAreUnboxed(DecompilationContext& context)
{
	const auto withEvenNumber = findFunctionsReturningEvenInts(context);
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
			if (called.empty() || (il->Kind() == ILInstr::GdtCall && context.dispatchedMembers.Of(static_cast<GdtCallInstr*>(il.get()), code, context.argumentsOfDispatchCall).size() != 1))
				continue;
			SsaValue* result = code.ResultOfCallAt(il->Start());
			for (auto* fn : called) {
				fn->EvidenceOfReturnedInt().hasUnboxedInt |= HoldsUnboxedInt(code, result);
				fn->EvidenceOfReturnedInt().hasObject |= HoldsObject(code, result);
			}
		}
	}
}

// Finds the parameters and results that are doubles in some call.
void DartDumper::findWhereDoublesArePassed(const DecompilationContext& context)
{
	// A parameter, by its index, or the result of the function.
	using ParameterOrResult = std::pair<DartFunction*, std::optional<int>>;
	std::map<ParameterOrResult, std::set<ParameterOrResult>> passedOnTo;
	std::vector<ParameterOrResult> pending;
	const auto calledFunction = [](ILInstr* il) -> DartFunction* {
		auto* callee = il != nullptr && il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
		return callee != nullptr && !callee->IsStub() && callee->AsFunction()->GetAnalyzedData() != nullptr ? callee->AsFunction() : nullptr;
	};
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		const auto addValues = [&](const std::set<SsaValue*>& values, const ParameterOrResult& destination) {
			// The class check can rule out a double here, even when the value is a double elsewhere.
			if (std::ranges::any_of(values, [&](const SsaValue* value) { return code.ReadsClassOf(value); }))
				return;
			for (SsaValue* value : values)
				if (code.IsBoxedDouble(value))
					pending.push_back(destination);
				else if (auto* callee = calledFunction(code.DefinitionOf(value)))
					passedOnTo[{ callee, std::nullopt }].insert(destination);
				// A generic function can return what it gets, which isn't a double in every call.
				else if (value->kind == SsaValue::Param && destination.second)
					passedOnTo[{ dartFn, value->paramIndex }].insert(destination);
		};
		addValues(code.ReturnedValues(), { dartFn, std::nullopt });
		for (const auto& il : code.All()) {
			auto* callee = code.IsReachable(il->Start()) ? calledFunction(il.get()) : nullptr;
			if (callee == nullptr)
				continue;
			const auto& params = callee->GetAnalyzedData()->params.params;
			for (int index = 0; index < (int)params.size(); ++index)
				if (SsaValue* argument = params[index].paramReg.IsSet() ? code.ArgumentIn(il.get(), params[index].paramReg) : nullptr)
					addValues(PossibleValuesOf({ argument }), { callee, index });
		}
	}
	std::set<ParameterOrResult> visited;
	while (!pending.empty()) {
		const auto holder = pending.back();
		pending.pop_back();
		if (!visited.insert(holder).second)
			continue;
		const auto& [dartFn, parameterIndex] = holder;
		if (!parameterIndex)
			dartFn->SetMayReturnBoxedDouble();
		else if (const auto number = dartFn->GetAnalyzedData()->params.ArgNumber(*parameterIndex))
			dartFn->GetAnalyzedData()->params.doubleArgs.insert(*number);
		std::ranges::copy(passedOnTo[holder], std::back_inserter(pending));
	}
}

// Returns the class of the function's `this`, or null when it has none or isn't known to have one.
static DartClass* classOfReceiver(const DartFunction& dartFn)
{
	return dartFn.Name() != "__unknown_function__" && !dartFn.IsStatic() && !isNonImplicitClosure(dartFn) && !dartFn.IsFfi() ? &dartFn.Class() : nullptr;
}

struct UnboxedFieldAccess {
	A64::Register objReg;
	int32_t offset;
	DartClass::UnboxedType type;
};

static std::optional<UnboxedFieldAccess> unboxedFieldAccess(ILInstr* il)
{
	const auto accessOf = [](const auto& instr, A64::Register reg) {
		return instr.size == sizeof(int64_t) && reg != A64::Register::ZR
			? std::optional(UnboxedFieldAccess{ instr.objReg, (int32_t)instr.offset + dart::kHeapObjectTag, reg.IsDecimal() ? DartClass::UnboxedType::Double : DartClass::UnboxedType::Int }) : std::nullopt;
	};
	switch (il->Kind()) {
	case ILInstr::LoadField: {
		const auto* load = static_cast<LoadFieldInstr*>(il);
		return accessOf(*load, load->dstReg);
	}
	case ILInstr::StoreField: {
		const auto* store = static_cast<StoreFieldInstr*>(il);
		return accessOf(*store, store->valReg);
	}
	default: return std::nullopt;
	}
}

void DartDumper::findWhatFieldsHold(const DecompilationContext& context)
{
	using Field = std::pair<DartClass*, int32_t>;
	std::unordered_map<const DartFunction*, std::set<const DartClass*>> createdClassesReturnedBy;
	std::unordered_map<const DartFunction*, std::set<Field>> fieldsHoldingResultOf;
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		const auto mayShowFieldType = [](const auto& il) { return il->Kind() == ILInstr::StoreField || allocatesObject(il.get()) || unboxedFieldAccess(il.get()); };
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, mayShowFieldType))
			continue;
		const FunctionAnalysis analysis(*analyzed, context);
		const auto& code = analysis.code;
		const auto classOfCreatedObject = [&](const SsaValue* value) -> DartClass* {
			ILInstr* definition = code.DefinitionOf(value);
			return definition != nullptr && allocatesObject(definition) ? app.GetClass(static_cast<CallInstr*>(definition)->GetFunction()->ReturnType()) : nullptr;
		};
		const auto classOf = [&](SsaValue* value) -> DartClass* {
			if (value == nullptr || value->kind != SsaValue::Param)
				return value != nullptr ? classOfCreatedObject(value) : nullptr;
			return RenderReturnValue(code, analyzed->params, false, value).text == "this" ? classOfReceiver(*dartFn) : nullptr;
		};
		const bool isAsync = std::ranges::any_of(analyzed->il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		for (const auto* returned : code.ReturnedValues())
			if (const auto* created = isAsync ? nullptr : classOfCreatedObject(returned))
				createdClassesReturnedBy[dartFn].insert(created);
		for (const auto& il : analyzed->il_insns) {
			if (const auto access = unboxedFieldAccess(il.get())) {
				auto* cls = classOf(code.ValueReadAt(il->Start(), access->objReg));
				if (cls != nullptr && access->offset < cls->Size() && cls->UnboxedFieldsBitmap().Get(access->offset / dart::kCompressedWordSize))
					cls->AddUnboxedFieldAccess(access->offset, access->type);
			}
			else if (il->Kind() == ILInstr::StoreField) {
				const auto* store = static_cast<StoreFieldInstr*>(il.get());
				SsaValue* stored = code.ValueReadAt(store->Start(), store->valReg);
				auto* cls = stored != nullptr ? classOf(code.ValueReadAt(store->Start(), store->objReg)) : nullptr;
				if (cls == nullptr)
					continue;
				const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
				for (const SsaValue* possible : PossibleValuesOf({ stored })) {
					if (const auto* created = classOfCreatedObject(possible))
						cls->AddTypeStoredInField(offset, *created);
					else if (const auto* callee = calledFunction(code.DefinitionOf(possible)))
						fieldsHoldingResultOf[callee].insert({ cls, offset });
				}
			}
		}
	}
	for (const auto& [callee, fields] : fieldsHoldingResultOf) {
		auto types = createdClassesReturnedBy[callee];
		if (const auto* declared = callee->DeclaredClassOfResult())
			types.insert(declared);
		for (const auto& [cls, offset] : fields)
			for (const auto* type : types)
				cls->AddTypeStoredInField(offset, *type);
	}
}

void DartDumper::findStaticFieldsWithDoubles(const DecompilationContext& context)
{
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, [](const auto& il) { return il->Kind() == ILInstr::StoreStaticField; }))
			continue;
		const FunctionAnalysis analysis(*analyzed, context);
		for (const auto& il : analyzed->il_insns) {
			if (il->Kind() != ILInstr::StoreStaticField)
				continue;
			const auto* store = static_cast<StoreStaticFieldInstr*>(il.get());
			if (auto* field = app.StaticFieldAt(store->fieldOffset); field != nullptr && analysis.code.IsBoxedDoubleAt(store->Start(), store->valReg))
				field->SetHoldsDouble();
		}
	}
}

static std::set<std::string> namesInClosures(DartFunction* dartFn, DecompilationContext& context)
{
	std::set<std::string> names;
	std::set<const DartFunction*> visited;
	const std::function<void(DartFunction*)> addNamesIn = [&](DartFunction* fn) {
		for (const auto& name : std::views::values(context.closureNamesOfFunction[fn]))
			names.insert(name);
		const auto closuresInside = context.closures.find(fn);
		if (closuresInside == context.closures.end())
			return;
		for (auto* closure : closuresInside->second) {
			if (!visited.insert(closure).second)
				continue;
			for (const auto& parameterName : explicitParameterNames(signatureOf(*closure), *closure))
				names.insert(parameterName);
			addNamesIn(closure);
		}
	};
	addNamesIn(dartFn);
	return names;
}

// Returns what each closure to write inside the function captures, with a FunctionCode that has no code yet.
static std::vector<std::pair<FunctionCode, Captures>> closuresToWrite(const FunctionInstructions& code, const std::vector<DartFunction*>& closuresInside,
	const std::unordered_map<const DartFnBase*, std::string>& nameOfFirstCreation, const DartClass* thisClass, FunctionContexts& contexts)
{
	std::map<CreatedClosure, Captures> capturesOfClosure;
	for (const auto& il : code.All())
		if (const auto closure = code.ClosureCreatedBy(il.get())) {
			SsaValue* closureContext = code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
			capturesOfClosure.try_emplace(*closure, Captures{ thisClass, thisClass != nullptr ? contexts.PathsToThis(closureContext) : std::set<FieldPath>{}, contexts.VariablesIn(closureContext) });
		}
	std::set<std::string> takenNames;
	for (const auto& name : std::views::values(nameOfFirstCreation))
		takenNames.insert(name);
	std::vector<std::pair<FunctionCode, Captures>> closures;
	for (auto* closure : closuresInside) {
		const auto firstName = nameOfFirstCreation.find(closure);
		std::string name = firstName != nameOfFirstCreation.end() ? firstName->second : "";
		closures.push_back({ FunctionCode{ .dartFn = closure, .name = name }, capturesOfClosure[{ closure, 0 }] });
		for (int number = 1; capturesOfClosure.contains({ closure, number }); ++number) {
			for (int suffix = 2; !name.empty() && !takenNames.insert(name).second; ++suffix)
				name = std::format("{}_{}", firstName->second, suffix);
			closures.push_back({ FunctionCode{ .dartFn = closure, .creationNumber = number, .name = name }, capturesOfClosure[{ closure, number }] });
		}
	}
	return closures;
}

FunctionContexts DartDumper::contextsOf(const FunctionInstructions& code, DartFunction* dartFn, const Captures& captures, DecompilationContext& context)
{
	return FunctionContexts(code, *dartFn->GetAnalyzedData(), dartFn->Name() == "__unknown_function__", captures, namesInClosures(dartFn, context),
		[&](const DartFnBase* closure) { return contextWrites(closure, context); });
}

// A function checks its own parameters before it calls or stores anything, except for storing the ones that closures capture.
// Later checks can be from inlined functions.
static bool isOwnParameterCheck(const FunctionInstructions& code, const TestTypeInstr* test)
{
	const A64::Register typeArgumentsReg{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg };
	const auto* constant = code.ConstantReadAt(test->Start(), typeArgumentsReg);
	const auto* typeArguments = code.ValueReadAt(test->Start(), typeArgumentsReg);
	const auto* load = typeArguments != nullptr ? code.FieldLoadOf(typeArguments) : nullptr;
	const auto* owner = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr;
	const bool isOfReceiver = owner != nullptr && owner->kind == SsaValue::Param && owner->paramIndex == 0;
	if (!isOfReceiver && (constant == nullptr || constant->RawTypeId() != dart::kNullCid))
		return false;
	return !code.AnyInstructionBetween(code.All().front()->Start(), test->Start(), [&](ILInstr* il) {
		const auto* object = il->Kind() == ILInstr::StoreField ? code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg) : nullptr;
		ILInstr* definition = object != nullptr ? code.DefinitionOf(object) : nullptr;
		const bool capturesParameter = definition != nullptr && IsCallTo(definition, "AllocateContextStub");
		return callsOrStoresField(il) && !capturesParameter;
	});
}

// Returns for each explicit parameter whether it is a double, or nothing when it may also be something else.
static std::vector<std::optional<bool>> areDoubles(const dart::FunctionType& signature)
{
	std::vector<std::optional<bool>> result;
	for (int i = signature.num_implicit_parameters(); i < signature.NumParameters(); ++i) {
		const auto& type = dart::AbstractType::Handle(signature.ParameterTypeAt(i));
		const bool isDouble = type.IsDoubleType() && !type.IsNullable();
		result.push_back(isDouble || !mayHoldDouble(type) ? std::optional(isDouble) : std::nullopt);
	}
	return result;
}

static std::vector<std::optional<bool>> areDoubles(const InheritedSignature& inherited)
{
	static const std::set<std::string> otherTypesOfDoubles{ "double?", "num", "num?", "Object", "Object?", "dynamic" };
	std::vector<std::optional<bool>> result;
	for (const auto& type : inherited.parameters | std::views::transform(&InheritedSignature::Parameter::type))
		result.push_back(type && !otherTypesOfDoubles.contains(type->text) ? std::optional(type->text == "double") : std::nullopt);
	return result;
}

// Doubles come in other registers than the other parameters, each kind in the order of the declaration.
// Returns whether it numbered the parameters.
static bool numberByRegister(FnParams& params, const std::vector<std::optional<bool>>& parametersAreDoubles)
{
	const auto& cpuRegisters = dart::DartCallingConvention::kCpuRegistersForArgs;
	std::vector<int> numbersOfDoubles, numbersOfOthers;
	if (params.implicitParamName)
		numbersOfOthers.push_back(-1);
	for (int number = 0; number < (int)parametersAreDoubles.size(); ++number) {
		if (!parametersAreDoubles[number])
			return false;
		(*parametersAreDoubles[number] ? numbersOfDoubles : numbersOfOthers).push_back(number);
	}
	std::vector<int> positions;
	for (const auto& param : params.ParamsBeforeOptionalOnes()) {
		const bool isDouble = param.paramReg.IsDecimal();
		const auto& numbers = isDouble ? numbersOfDoubles : numbersOfOthers;
		const auto index = isDouble ? param.paramReg - A64::Register::V0
			: std::ranges::find_if(cpuRegisters, [&](dart::Register reg) { return A64::Register{ reg } == param.paramReg; }) - std::begin(cpuRegisters);
		if (index >= std::ssize(numbers))
			return false;
		positions.push_back(numbers[index]);
	}
	for (size_t i = 0; i < positions.size(); ++i)
		params[(int)i].position = positions[i];
	params.NumberNamedParams();
	return true;
}

void DartDumper::numberParametersOfFunctionsWithDoubles(bool isObfuscated)
{
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto& params = dartFn->GetAnalyzedData()->params;
		if (std::ranges::none_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsDecimal(); }))
			continue;
		if (const auto& signature = signatureOf(*dartFn); !signature.IsNull())
			params.isOrderOfDoublesKnown = numberByRegister(params, areDoubles(signature));
		else if (const auto inherited = overriddenSignature(*dartFn, app, isObfuscated))
			params.isOrderOfDoublesKnown = numberByRegister(params, areDoubles(*inherited));
		else if (const auto fixedParams = params.ParamsBeforeOptionalOnes(); std::ranges::all_of(fixedParams, [](const FnParamInfo& param) { return param.paramReg.IsSet(); })) {
			std::vector<std::optional<bool>> parametersAreDoubles;
			for (const auto& param : fixedParams | std::views::drop(params.implicitParamName ? 1 : 0))
				parametersAreDoubles.push_back(param.paramReg.IsDecimal());
			numberByRegister(params, parametersAreDoubles);
			params.isOrderOfDoublesKnown = std::ranges::adjacent_find(parametersAreDoubles, std::not_equal_to{}) == parametersAreDoubles.end();
		}
		else {
			params.isOrderOfDoublesKnown = false;
		}
	}
}

void DartDumper::nameCheckedParameters(const DecompilationContext& context)
{
	const auto namesValue = [](const auto& il) { return il->Kind() == ILInstr::TestType && Util::IsDartIdentifier(static_cast<const TestTypeInstr*>(il.get())->valueName); };
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, namesValue))
			continue;
		auto& params = analyzed->params;
		const FunctionAnalysis analysis(*analyzed, context);
		const auto& code = analysis.code;
		for (const auto& il : analyzed->il_insns | std::views::filter(namesValue)) {
			const SsaValue* value = code.ValueReadAt(il->Start(), TestTypeInstr::instanceReg);
			const auto number = value != nullptr && value->kind == SsaValue::Param ? params.ArgNumber(value->paramIndex) : std::nullopt;
			const auto& name = static_cast<const TestTypeInstr*>(il.get())->valueName;
			if (number && isOwnParameterCheck(code, static_cast<const TestTypeInstr*>(il.get())) && !params.KnownNames().contains(name))
				params.replacementNameOfArg.try_emplace(*number, name);
		}
	}
}

void DartDumper::findClassesInSignatures()
{
	const auto classOfType = [&](const dart::AbstractType& type) { return type.IsType() ? app.GetClass(type.type_class_id()) : nullptr; };
	const auto classOfReturnType = [&](const DartFunction& dartFn) -> const DartClass* {
		if (const auto* method = dartFn.Class().SourceMethod(dartFn.Name()); method != nullptr && method->returnedClass != nullptr)
			return method->returnedClass;
		const auto& signature = signatureOf(dartFn);
		// A function that only uses its parameters can share its code with a function for other types that the app lost.
		if (signature.IsNull() || (signature.NumParameters() != 0 && !dartFn.MakesDirectCallOrCreatesObject()))
			return nullptr;
		return classOfType(dart::AbstractType::Handle(signature.result_type()));
	};
	for (auto* dartFn : app.AllFunctions()) {
		dartFn->SetClassOfReturnType(classOfReturnType(*dartFn));
		for (auto* sharingFn : dartFn->CallableFunctionsWithItsCode())
			sharingFn->SetClassOfReturnType(classOfReturnType(*sharingFn));
		const auto& signature = signatureOf(*dartFn);
		if (dartFn->GetAnalyzedData() == nullptr || signature.IsNull())
			continue;
		const int implicitCount = (int)signature.num_implicit_parameters();
		for (int i = implicitCount; i < signature.num_fixed_parameters() + signature.NumOptionalPositionalParameters(); ++i)
			if (const auto* cls = classOfType(dart::AbstractType::Handle(signature.ParameterTypeAt(i))))
				dartFn->GetAnalyzedData()->params.classOfArg.emplace(i - implicitCount, cls);
	}
}

void DartDumper::nameInheritedParameters(bool isObfuscated)
{
	for (auto* dartFn : app.AllFunctions()) {
		const auto inherited = dartFn->GetAnalyzedData() != nullptr ? overriddenSignature(*dartFn, app, isObfuscated) : std::nullopt;
		if (!inherited)
			continue;
		auto& params = dartFn->GetAnalyzedData()->params;
		if (std::ranges::any_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsDecimal() && !param.position; }))
			continue;
		for (int number = 0; number < (int)inherited->parameters.size(); ++number) {
			const auto& [name, type] = inherited->parameters[number];
			if (!params.KnownNames().contains(name))
				params.replacementNameOfArg.try_emplace(number, name);
			if (type && type->namedClasses.size() == 1)
				params.classOfArg.emplace(number, *type->namedClasses.begin());
			if (type && (type->text == "double" || type->text == "double?"))
				params.doubleArgs.insert(number);
		}
	}
}

// Returns what the closure and the closures it creates store to contexts, which is unknown for code of the SDK or Flutter.
ContextWrites DartDumper::contextWrites(const DartFnBase* closure, DecompilationContext& context)
{
	const auto [known, isNew] = context.contextWritesOfClosure.emplace(closure, ContextWrites{ .createsUnknownClosure = true });
	auto& writes = known->second;
	if (!isNew || closure == nullptr || closure->IsStub())
		return writes;
	if (auto* dartFn = const_cast<DartFnBase*>(closure)->AsFunction(); dartFn->GetAnalyzedData() != nullptr)
		writes = contextsOf(FunctionAnalysis(*dartFn->GetAnalyzedData(), context).code, dartFn, {}, context).Writes();
	return writes;
}

std::string DartDumper::annotationOf(const AsmText& asmText)
{
	std::string text;
	switch (asmText.dataType) {
	case AsmText::ThreadOffset:
		text = "THR::" + GetThreadOffsetName(asmText.threadOffset);
		break;
	case AsmText::PoolOffset:
		text = getPoolObjectDescription(asmText.poolOffset);
		break;
	case AsmText::Boolean:
		text = asmText.boolVal ? "true" : "false";
		break;
	case AsmText::Call: {
		auto* fn = app.FunctionStartingAt(asmText.callAddress);
		if (fn) {
			text = fn->FullName();
			auto retCid = fn->ReturnType();
			if (retCid != dart::kIllegalCid) {
				auto retCls = app.classes.at(retCid);
				text += std::format(" -> {} (size={:#x})", retCls->FullName(), retCls->Size());
			}
			if (const auto literal = fn->IsStub() ? std::nullopt : fn->AsFunction()->OnlyReturnedLiteral())
				text += " (only returns " + *literal + ")";
		}
		break;
	}
	}
	return text;
}

FunctionCode DartDumper::functionCode(FunctionCode result, DecompilationContext& context, const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf,
	const Captures& captures, std::vector<DartFunction*> enclosing)
{
	auto* dartFn = result.dartFn;
	SignatureClues clues{ .closureName = result.name };
	// use as app is loaded at zero
	if (dartFn->GetAnalyzedData() != nullptr) {
		const auto& machineInstrs = dartFn->GetAnalyzedData()->machineInstrs;
		auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
		result.callsInitAsync = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		const bool isRecovered = dartFn->Name() == "__unknown_function__";
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		clues.argumentCountsFromCallers.onStack = analysis.stackParameters.countFromCallers;
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end())
			clues.argumentCountsFromCallers.typeArguments = counts->second.typeArguments;
		const DartLibrary* libraryOfPrivateNames = context.closuresInFilesOfOtherLibraries.contains(dartFn) ? nullptr : &dartFn->Class().Library();
		// Classes of the SDK and Flutter that dart/ doesn't declare are written by their own name, even when dart/ can't import them.
		const std::function<bool(const DartClass&)> isNameable = [&](const DartClass& dartCls) {
			return &dartCls.Library() == libraryOfPrivateNames || dartCls.IsInternal() || isNameableOutsideItsLibrary(dartCls, context.isObfuscated);
		};
		const ConstantWriter writeConstant = [&](const VarValue& constant, const ClassNameWriter& writeClassName, Consumed& consumed) { return ConstantExpression(constant, app, context.fieldsConstructorOfClassId, writeClassName, consumed); };
		clues.defaultValueSuffixes = defaultValueSuffixesOf(dartFn->GetAnalyzedData()->params, isNameable, writeConstant);
		const DartClass* thisClass = captures.cls != nullptr ? captures.cls : classOfReceiver(*dartFn);
		auto contexts = contextsOf(code, dartFn, captures, context);
		result.newVariables = contexts.VariablesOfNewContexts();
		if (const auto closuresInside = context.closures.find(dartFn); closuresInside != context.closures.end()) {
			enclosing.push_back(dartFn);
			for (const auto& [closure, capturesInside] : closuresToWrite(code, closuresInside->second, context.closureNamesOfFunction[dartFn], thisClass, contexts))
				if (std::ranges::find(enclosing, closure.dartFn) == enclosing.end())
					result.closures.push_back(functionCode(closure, context, declarationOf, capturesInside, enclosing));
				else if (std::ranges::none_of(code.All(), [&](const auto& il) { const auto created = code.ClosureCreatedBy(il.get()); return created && created->closure == closure.dartFn && code.CapturesContext(il.get()); }))
					result.closures.push_back(closure);
		}
		const auto nameOfClosure = result.NameOfClosure();
		clues.namedArgNumbers = contexts.CapturedArgNumbers();
		const std::function<ClassesInIdRanges(const ClassIdRange&)> classesWithIds = [&](const ClassIdRange& range) { return app.ClassesWithIds({ range }); };
		const std::function<const DartField*(uint32_t)> staticFieldAt = [&](uint32_t offset) { return app.StaticFieldAt(offset); };
		const std::function<const DispatchTargets&(int64_t)> dispatchTargetsAt = [&](int64_t offset) -> const auto& { return app.DispatchTable().TargetsAt(offset); };
		const std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf = [&](const GdtCallInstr* call) { return context.dispatchedMembers.Of(call, code, context.argumentsOfDispatchCall); };
		const std::function<std::optional<int>(DartFunction&)> stackArgumentCount = [&](DartFunction& callee) { return callee.GetAnalyzedData() != nullptr ? stackParams(&callee, context).countFromCallers : std::nullopt; };
		const auto operations = analysis.cfg.IsIrreducible() ? Operations()
			: FindOperations(code, dartFn->GetAnalyzedData()->params, isRecovered, context.fieldsConstructorOfClassId, thisClass, contexts);
		const bool isGenerativeConstructor = !isRecovered && dart::Function::Handle(dartFn->Ptr()).IsGenerativeConstructor();
		const auto functionStatements = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly, bool describesUnwritableValues) {
			return FunctionStatements(code, dartFn->GetAnalyzedData()->params, signatureOf(*dartFn), isRecovered, dartFn->EvidenceOfReturnedInt().IsUnboxed(), isGenerativeConstructor, thisClass, libraryOfPrivateNames, isNameable, dispatchedMembersOf, context.argumentsOfDispatchCall, classesWithIds,
				staticFieldAt, stackArgumentCount, writeConstant, nameOfClosure, contexts, writtenOperations, shownAssembly, describesUnwritableValues);
		};
		const ShownAssembly noAssembly;
		if (analysis.cfg.IsIrreducible())
			result.stats.outcomes.push_back(EmitterOutcome::RejectIrreducible);
		else {
			auto statements = functionStatements(operations, noAssembly, false);
			result.decompiledBody = EmitFunctionDart(code, dartFn->GetAnalyzedData()->params, isRecovered, isGenerativeConstructor, dispatchTargetsAt, operations, statements, result.stats);
			result.addrsOfFunctionsToAdd = statements.ConsumedByStatements().addrsOfFunctionsToAdd;
			result.calledMembers = MembersCalledOnTypes(code, statements.Values(), thisClass, dispatchedMembersOf, app.IsObfuscated());
		}
		result.fieldsConstructorCalls = operations.FieldsConstructorCalls();
		result.classesWithInlinedConstructor = ClassesWithInlinedConstructor(code, isGenerativeConstructor ? thisClass : nullptr, contexts, [&](uint32_t id) { return app.GetClass(id); });
		if (result.decompiledBody) {
			clues.namedArgNumbers.insert(result.decompiledBody->argNumbers.begin(), result.decompiledBody->argNumbers.end());
			if (const auto& fields = result.decompiledBody->fieldsOfConstructor; fields && !fields->parameters.empty()) {
				for (const auto& parameter : fields->parameters)
					clues.fieldParameters.emplace(parameter.argNumber, parameter.text);
				clues.isOfSuperclass = std::ranges::any_of(app.classes, [&](const DartClass* dartCls) { return dartCls != nullptr && dartCls->ExtendedClass() == &dartFn->Class(); });
			}
		}
		const FunctionAssembly assembly(*dartFn->GetAnalyzedData(), code, contexts, [&](const AsmText& asmText) { return annotationOf(asmText); }, dispatchedMembersOf);
		const bool isFinished = result.decompiledBody && std::ranges::none_of(result.decompiledBody->statements, HasUnknownArguments);
		const auto writeMixedBody = [&] {
			const auto statementsShowing = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly) { return functionStatements(writtenOperations, shownAssembly, false); };
			Consumed consumedByComments;
			const auto mixedBody = MixedBody(code, dartFn->GetAnalyzedData()->params, isRecovered, isGenerativeConstructor, operations, [&](ILInstr* il) { return assembly.TextOf(il); }, statementsShowing, consumedByComments);
			if (!mixedBody)
				return;
			clues.namedArgNumbers.merge(consumedByComments.argNumbers);
			result.classesAliasedInComments = consumedByComments.aliasedClasses;
			result.staticFieldsInComments = consumedByComments.staticFields;
			result.addrsOfFunctionsToAdd.merge(consumedByComments.addrsOfFunctionsToAdd);
			if (dartFn->IsClosure())
				for (const auto& il : il_insns | std::views::filter([](const auto& il) { return il->Kind() == ILInstr::InitAsync; }))
					result.asmComments += "    // asm(\"" + il->ToString() + "\")\n";
			for (const auto& text : *mixedBody) {
				std::istringstream lines(text.WithClosures(nameOfClosure));
				for (std::string line; std::getline(lines, line); )
					result.asmComments += "    // " + line + "\n";
			}
		};
		if (!analysis.cfg.IsIrreducible() && !isFinished)
			writeMixedBody();
		clues.inferredType = inferredReturnType(code, machineInstrs, *app.TypeDb());
		result.declaration = declarationOf(*dartFn, clues);
		clues.omitsReturnType = true;
		result.declarationWithoutReturnType = declarationOf(*dartFn, clues);
		if (result.declaration && isFinished)
			return result;
		if (isFinished)
			writeMixedBody();
		if (!result.asmComments.empty()) {
			if (!result.declaration && dartFn->GetAnalyzedData()->params.NumOptionalParam() > 0)
				for (const auto& il : il_insns | std::views::filter([](const auto& il) { return il->Kind() == ILInstr::SetupParameters; }))
					result.asmComments.insert(0, "    // asm(\"" + il->ToString() + "\")\n");
			return result;
		}

		std::unordered_map<uint64_t, std::string> comments;
		if (!analysis.cfg.IsIrreducible()) {
			auto statements = functionStatements(operations, noAssembly, true);
			comments = statements.AssemblyComments();
			result.classesAliasedInComments = statements.ConsumedByStatements().aliasedClasses;
			result.staticFieldsInComments = statements.ConsumedByStatements().staticFields;
			result.addrsOfFunctionsToAdd.merge(statements.ConsumedByStatements().addrsOfFunctionsToAdd);
		}
		result.asmComments = assembly.Listing(analysis.cfg, analysis.ssa, comments, context.anchorsByAddress);
	}
	return result;
}

std::unordered_map<const DartFunction*, FunctionCode> DartDumper::codeWrittenByProcesses(const std::vector<DartFunction*>& functions, DecompilationContext& context,
	const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf)
{
	constexpr size_t processCount = 4;
	const auto bytesOfProcess = resultsOfProcesses(processCount, [&](size_t process) {
		FunctionCodeBytes codes;
		for (size_t i = process; i < functions.size(); i += processCount)
			codes.Add(functionCode({ .dartFn = functions[i] }, context, declarationOf, {}, {}));
		return codes.Bytes();
	});
	std::unordered_map<const DartFunction*, FunctionCode> result;
	for (size_t process = 0; process < processCount; ++process) {
		FunctionCodeBytes codes(bytesOfProcess[process]);
		for (size_t i = process; i < functions.size(); i += processCount)
			result.emplace(functions[i], codes.Next());
	}
	return result;
}

DecompilationContext DartDumper::decompilationContext(bool isObfuscated, const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures,
	const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure)
{
	DecompilationContext context{ .isObfuscated = isObfuscated, .closures = closures, .dispatchedMembers = DispatchedMembers(app) };
	for (const auto& [entryAddr, dartFn] : app.functions) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto anchors = recoveredFunctionAnchors(dartFn->GetAnalyzedData()->il_insns);
		if (!anchors.empty())
			context.anchorsByAddress.emplace(entryAddr, std::move(anchors));
	}
	context.unboxedRecordReturns = unboxedRecordReturns();
	context.argumentsOfDispatchCall = findRegisterParametersFromCalls();
	context.argumentCountsOfFunction = argumentCountsFromCallers();
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->Ptr() == dart::Function::null() && dartFn->GetAnalyzedData() != nullptr && onlyReturnsTearOffOfArgument(dartFn->GetAnalyzedData()->il_insns)) {
			auto& argumentsOnStack = context.argumentCountsOfFunction[dartFn].onStack;
			if (!argumentsOnStack)
				argumentsOnStack = 1;
		}
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr || context.argumentCountsOfFunction[dartFn].onStack || stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns) == 0)
			continue;
		if (const auto inherited = overriddenSignature(*dartFn, app, isObfuscated))
			context.argumentCountsOfFunction[dartFn].onStack = 1 + (int)inherited->parameters.size();
	}
	context.fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	context.closuresInFilesOfOtherLibraries = closuresInFilesOfOtherLibraries(closures);
	for (const auto& [dartFn, closuresInside] : closures)
		context.closureNamesOfFunction.emplace(dartFn, namesOfClosures(closuresInside, numberedNameOfClosure));
	return context;
}

static bool mayHaveTypeArgumentsOfOuterFunction(const DartFunction& dartFn)
{
	if (!dartFn.IsClosure())
		return false;
	const auto& signature = signatureOf(dartFn);
	return signature.IsNull() || signature.NumParentTypeArguments() != 0;
}

static std::optional<OwnTypeArguments> typeArgumentsOfOuterFunction(const DartFunction& dartFn, const std::unordered_map<const DartFunction*, ArgumentCounts>& argumentCountsOfFunction)
{
	const auto* outer = dartFn.ParentFunction();
	if (!mayHaveTypeArgumentsOfOuterFunction(dartFn) || signatureOf(dartFn).IsNull() || signatureOf(dartFn).IsGeneric() || outer == nullptr || mayHaveTypeArgumentsOfOuterFunction(*outer))
		return std::nullopt;
	return OwnTypeArguments{ A64::Register{}, 0, typeParameterNames(*outer, argumentCountsOfFunction.at(outer)), OuterTypeArgumentsOffset(dart::Function::Handle(dartFn.Ptr())) };
}

void DartDumper::addParametersFromCallers(DartFunction& dartFn, const DecompilationContext& context)
{
	auto* data = dartFn.GetAnalyzedData();
	if (const auto paramCount = stackParams(&dartFn, context).offsetOfParam.size())
		setPositionsFromStackSlots(data->params, (int)paramCount);
	if (data->typeArgumentReg.IsSet() && !mayHaveTypeArgumentsOfOuterFunction(dartFn))
		if (const auto counts = context.argumentCountsOfFunction.find(&dartFn); counts != context.argumentCountsOfFunction.end())
			data->params.typeArguments = OwnTypeArguments{ data->typeArgumentReg, data->typeArgumentLocalOffset, typeParameterNames(dartFn, counts->second) };
	if (auto typeArguments = typeArgumentsOfOuterFunction(dartFn, context.argumentCountsOfFunction))
		data->params.typeArguments = std::move(typeArguments);
	if (dartFn.ArgumentsFromCallers().typeArgumentCount && !data->params.typeArguments)
		data->params.typeArguments = OwnTypeArguments{ data->params[0].paramReg, 0, typeParameterNames(dartFn, context.argumentCountsOfFunction.at(&dartFn)) };
}

// Changes nothing when the calls contradict each other:
// the compiler merges functions with equal code, so they can be meant for different ones.
static void addPassedNames(FnParams& params, const std::vector<dart::ArrayPtr>& argumentsDescriptors)
{
	std::set<int> positionalCounts;
	std::map<int, std::set<std::string>> namesOfParam;
	std::set<std::string> unreadNames;
	for (const auto descriptor : argumentsDescriptors) {
		if (descriptor == dart::Array::null())
			return;
		const dart::ArgumentsDescriptor arguments(dart::Array::Handle(descriptor));
		std::vector<std::string> names;
		for (intptr_t i = 0; i < arguments.NamedCount(); ++i)
			names.push_back(dart::String::Handle(arguments.NameAt(i)).ToCString());
		positionalCounts.insert((int)arguments.PositionalCount());
		size_t next = 0;
		for (int i = params.numFixedParam; params.isNamedParam && i < params.NumParam(); ++i) {
			if (!params[i].isRequired && (next == names.size() || names[next] != params[i].name))
				continue;
			namesOfParam[i].insert(names.at(next++));
		}
		unreadNames.insert(names.begin() + next, names.end());
	}
	if (positionalCounts.size() != 1 || std::ranges::any_of(namesOfParam | std::views::values, [](const auto& names) { return names.size() != 1; }))
		return;
	if (!params.isNamedParam && unreadNames.empty())
		return;
	for (const auto& [index, names] : namesOfParam)
		params[index].name = *names.begin();
	for (const auto& name : unreadNames)
		params.add(FnParamInfo{ name });
	params.isNamedParam = true;
	params.mayHaveOtherNamedParams = !unreadNames.empty();
	params.numSubtractedFixedParam = *positionalCounts.begin();
	params.NumberNamedParams();
}

void DartDumper::nameParametersFromCallers(const DecompilationContext& context)
{
	for (auto* dartFn : app.AllFunctions())
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end() && dartFn->GetAnalyzedData() != nullptr
			&& signatureOf(*dartFn).IsNull())
			addPassedNames(dartFn->GetAnalyzedData()->params, counts->second.argumentsDescriptors);
}

void DartDumper::numberAndNameParameters(const DecompilationContext& context)
{
	nameParametersFromCallers(context);
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			addParametersFromCallers(*dartFn, context);
	numberParametersOfFunctionsWithDoubles(context.isObfuscated);
	nameCheckedParameters(context);
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			nameParametersFromLast(*dartFn, context);
	findClassesInSignatures();
	nameInheritedParameters(context.isObfuscated);
}
#endif

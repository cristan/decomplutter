#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartSignature.h"
#include "DartThreadInfo.h"
#include "DecompilationContext.h"
#include "DispatchedMembers.h"
#include "CallArguments.h"
#include "CodeAnalyzer.h"
#include "FunctionCfg.h"
#include "FunctionCode.h"
#include "Ssa.h"
#include "DartEmitter.h"
#include "CapturedThis.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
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

// Forward a compile-time constant from where it is loaded into a register to where
// that register is read, so a use site shows the value instead of a bare register
// name. Keyed by A64::Register's integer value; reset per function.
using RegConstMap = std::unordered_map<int, std::string>;

// Only genuine compile-time constants are forwarded. A runtime value (parameter,
// computed expression, instance) is left as its register name and is never shown as
// if it were fixed.
bool IsForwardableConstant(VarValue* value)
{
	if (value == nullptr || !value->HasValue())
		return false;
	switch (value->RawTypeId()) {
	case dart::kStringCid:
	case dart::kBoolCid:
	case dart::kNullCid:
	case dart::kIntegerCid:
	case dart::kDoubleCid:
	case dart::kTypeCid:
		return true;
	default:
		return false;
	}
}

void AppendKnownValue(const RegConstMap& regConst, A64::Register reg, std::string& hint)
{
	if (!reg.IsSet())
		return;
	const auto it = regConst.find((int)reg);
	if (it == regConst.end())
		return;
	if (!hint.empty())
		hint += ", ";
	hint += std::format("{} = {}", reg.Name(), it->second);
}

void Forget(RegConstMap& regConst, A64::Register reg)
{
	if (reg.IsSet())
		regConst.erase((int)reg);
}

// Advance the register-constant tracking by one instruction and return the value
// hint for a use that reads a tracked register (empty otherwise). A read is resolved
// against the state before this instruction, so an instruction that both reads and
// writes a register shows the incoming value.
std::string TrackAndHint(ILInstr* il, RegConstMap& regConst)
{
	std::string hint;

	const auto loaded = il->GetRegisterLoad();
	if (loaded.reg.IsSet()) {
		Forget(regConst, loaded.reg);
		if (IsForwardableConstant(loaded.value))
			regConst[(int)loaded.reg] = loaded.value->ToString();
		return hint;
	}

	if (il->Kind() == ILInstr::MoveReg) {
		auto* ins = static_cast<MoveRegInstr*>(il);
		const auto it = regConst.find((int)ins->srcReg);
		if (it != regConst.end())
			regConst[(int)ins->dstReg] = it->second;
		else
			Forget(regConst, ins->dstReg);
		return hint;
	}

	const auto effect = il->ForwardingEffect();
	AppendKnownValue(regConst, effect.read, hint);
	if (effect.clobbersAll)
		regConst.clear();
	else {
		Forget(regConst, effect.written);
		Forget(regConst, effect.clobbered);
	}

	return hint.empty() ? hint : "  ; " + hint;
}

// A function recovered from the instructions table has no name; the string literals it
// loads and the named functions it calls are what is left to recognise it by. A called
// stub names only shared boilerplate and a called recovered function names nothing, so
// neither is listed. A snapshot string or an obfuscated name can hold any byte, so each
// is kept to one printable line.
static std::string recoveredFunctionAnchors(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	auto oneLine = [](const std::string& text) {
		std::string out;
		for (unsigned char ch : text) {
			if (ch == '\\') out += "\\\\";
			else if (ch == '"') out += "\\\"";
			else if (ch == '\n') out += "\\n";
			else if (ch == '\r') out += "\\r";
			else if (ch == '\t') out += "\\t";
			else if (ch >= 0x20) out += (char)ch;
		}
		return out;
	};

	std::vector<std::string> strings;
	std::vector<std::string> calls;
	std::unordered_set<std::string> seenStr;
	std::unordered_set<std::string> seenCall;
	for (const auto& ilp : il_insns) {
		ILInstr* il = ilp.get();
		if (const auto loaded = il->GetRegisterLoad(); loaded.value != nullptr && loaded.value->RawTypeId() == dart::kStringCid) {
			const auto& text = reinterpret_cast<VarString*>(loaded.value)->str;
			if (!text.empty() && text.size() <= 40) {
				auto line = oneLine(text);
				if (strings.size() < 6 && seenStr.insert(line).second)
					strings.push_back(std::move(line));
			}
		}
		else if (il->Kind() == ILInstr::Call) {
			if (auto* fn = static_cast<CallInstr*>(il)->GetFunction(); fn != nullptr && !fn->IsStub() && fn->Name() != "__unknown_function__") {
				auto line = oneLine(fn->FullName());
				if (line.size() <= 60 && calls.size() < 4 && seenCall.insert(line).second)
					calls.push_back(std::move(line));
			}
		}
	}
	if (strings.empty() && calls.empty())
		return {};

	std::string out;
	for (size_t i = 0; i < strings.size(); i++)
		out += (i == 0 ? " \"" : ", \"") + strings[i] + "\"";
	for (size_t i = 0; i < calls.size(); i++)
		out += (i == 0 ? (strings.empty() ? " calls " : "; calls ") : ", ") + calls[i];
	return out;
}

} // namespace

// The bl target of a call to a recovered function (one with no name of its own), or
// nothing otherwise. The target is the callee's entry address.
static std::optional<uint64_t> recoveredCallTarget(ILInstr* il)
{
	if (il->Kind() != ILInstr::Call)
		return std::nullopt;
	auto* call = static_cast<CallInstr*>(il);
	auto* fn = call->GetFunction();
	if (fn == nullptr || fn->Name() != "__unknown_function__")
		return std::nullopt;
	return call->GetCallAddress();
}

class FunctionAssembly {
public:
	FunctionAssembly(AnalyzedFnData& analyzed, const FunctionInstructions& code, FunctionContexts& contexts,
		std::function<std::string(const AsmText&)> annotationOf, std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf)
		: analyzed(analyzed), code(code), contexts(contexts), annotationOf(std::move(annotationOf)), dispatchedMembersOf(std::move(dispatchedMembersOf)) {}

	std::string TextOf(ILInstr* il) const;
	std::string Listing(const FunctionCfg& cfg, const SsaAnnotations& ssa, const std::unordered_map<uint64_t, std::string>& expressionAt,
		const std::unordered_map<uint64_t, std::string>& anchorsByAddress) const;

private:
	AnalyzedFnData& analyzed;
	const FunctionInstructions& code;
	FunctionContexts& contexts;
	const std::function<std::string(const AsmText&)> annotationOf;
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf;

	std::string methodNamesOf(ILInstr* il) const;
	std::string variableOf(ILInstr* il) const;
	std::string ilBodyOf(ILInstr* il) const;
};

std::string FunctionAssembly::methodNamesOf(ILInstr* il) const
{
	if (il->Kind() != ILInstr::GdtCall)
		return {};
	const auto members = dispatchedMembersOf(static_cast<GdtCallInstr*>(il));
	std::string text;
	for (const auto& member : members)
		text += std::format("{}`{}{}`", !text.empty() ? ", " : members.size() > 1 ? "  // calls one of " : "  // calls ", member.isGetterOrTearOff ? "get " : "", member.name);
	return text;
}

std::string FunctionAssembly::variableOf(ILInstr* il) const
{
	const auto variable = contexts.VariableAt(il);
	return variable ? "  // variable `" + variable->name + "`" : std::string();
}

std::string FunctionAssembly::ilBodyOf(ILInstr* il) const
{
	if (const auto target = recoveredCallTarget(il))
		return std::format("r0 = fn_{:#x}()", *target);
	return il->ToString() + methodNamesOf(il) + variableOf(il);
}

std::string FunctionAssembly::TextOf(ILInstr* il) const
{
	const auto instrs = code.MachineInstructionsOf(il);
	if (instrs.size() != 1) {
		std::string text = ilBodyOf(il);
		for (const auto& instr : instrs)
			if (const auto& asmText = analyzed.asmTexts.AtAddr(instr.addr); asmText.dataType == AsmText::PoolOffset)
				text += "  // " + annotationOf(asmText);
		return text;
	}
	const auto& asmText = analyzed.asmTexts.AtAddr(il->Start());
	std::istringstream line(asmText.text);
	std::string text, operands;
	line >> text;
	std::getline(line >> std::ws, operands);
	// The statement around a branch shows where it goes.
	if (IsConditionalBranch(il))
		operands.erase(operands.find_last_of(',') != std::string::npos ? operands.find_last_of(',') : 0);
	if (!operands.empty())
		text += " " + operands;
	const auto fieldOf = [](uint32_t offset) { return std::format("field_{:x}", offset + dart::kHeapObjectTag); };
	const auto elementOf = [](VarStorage idx, const ArrayOp& arrayOp) { return idx.kind == VarStorage::SmallImm && arrayOp.arrType == ArrayOp::Unknown ? std::string() : "element " + idx.Name(); };
	const auto annotation = il->Kind() == ILInstr::LoadField ? fieldOf(static_cast<LoadFieldInstr*>(il)->offset)
		: il->Kind() == ILInstr::StoreField ? fieldOf(static_cast<StoreFieldInstr*>(il)->offset)
		: il->Kind() == ILInstr::LoadArrayElement ? elementOf(static_cast<LoadArrayElementInstr*>(il)->idx, static_cast<LoadArrayElementInstr*>(il)->arrayOp)
		: il->Kind() == ILInstr::StoreArrayElement ? elementOf(static_cast<StoreArrayElementInstr*>(il)->idx, static_cast<StoreArrayElementInstr*>(il)->arrayOp) : annotationOf(asmText);
	return text + (annotation.empty() ? "" : "  // " + annotation) + variableOf(il);
}

std::string FunctionAssembly::Listing(const FunctionCfg& cfg, const SsaAnnotations& ssa, const std::unordered_map<uint64_t, std::string>& expressionAt,
	const std::unordered_map<uint64_t, std::string>& anchorsByAddress) const
{
	std::ostringstream asmBody;
	const auto branchConds = cfg.RecoveredConditions();
	const auto condOf = [&](uint64_t a) -> std::string {
		const auto it = branchConds.find(a);
		return it != branchConds.end() ? "  ; " + it->second : std::string();
	};
	const auto exprOf = [&](uint64_t a) -> std::string {
		const auto it = expressionAt.find(a);
		return it != expressionAt.end() ? "  ;; " + it->second : std::string();
	};
	const auto ssaIlOf = [&](uint64_t a) -> std::string {
		const auto it = ssa.ilHint.find(a);
		return it != ssa.ilHint.end() ? it->second : std::string();
	};
	const auto ssaAsmOf = [&](uint64_t a) -> std::string {
		const auto it = ssa.asmHint.find(a);
		return it != ssa.asmHint.end() ? it->second : std::string();
	};
	const auto calleeAnchorOf = [&](ILInstr* il) -> std::string {
		const auto target = recoveredCallTarget(il);
		if (!target)
			return {};
		const auto it = anchorsByAddress.find(*target);
		return it != anchorsByAddress.end() ? "  // callee anchors:" + it->second : std::string();
	};
	auto il_itr = analyzed.il_insns.begin();
	AddrRange range;
	RegConstMap regConst;
	auto& asmTexts = analyzed.asmTexts.Data();
	ASSERT(!asmTexts.empty());
	for (auto& asmText : asmTexts) {
		const std::string extra = annotationOf(asmText);

		if (const auto ph = ssa.phiHeader.find(asmText.addr); ph != ssa.phiHeader.end())
			asmBody << ph->second;

		asmBody << "    // ";

		if (range.Has(asmText.addr)) {
			asmBody << "    ";
		}
		else {
			while ((*il_itr)->Start() < asmText.addr) {
				const auto hint = TrackAndHint((*il_itr).get(), regConst);
				if ((*il_itr)->HasOwnLine()) {
					asmBody << std::format("{:#x}: {}{}{}{}{}{}\n", (*il_itr)->Start(), ilBodyOf((*il_itr).get()), condOf((*il_itr)->Start()), hint, ssaIlOf((*il_itr)->Start()), calleeAnchorOf((*il_itr).get()), exprOf((*il_itr)->Start()));
					asmBody << "    // ";
				}
				++il_itr;
			}
			if ((*il_itr)->Start() == asmText.addr) {
				const auto hint = TrackAndHint((*il_itr).get(), regConst);
				if ((*il_itr)->HasOwnLine()) {
					asmBody << std::format("{:#x}: {}{}{}{}{}{}\n", asmText.addr, ilBodyOf((*il_itr).get()), condOf(asmText.addr), hint, ssaIlOf(asmText.addr), calleeAnchorOf((*il_itr).get()), exprOf(asmText.addr));
					asmBody << "    //     ";
					range = (*il_itr)->Range();
				}
				++il_itr;
			}
		}

		if (extra.empty())
			asmBody << std::format("{:#x}: {}{}\n", asmText.addr, &asmText.text[0], ssaAsmOf(asmText.addr));
		else
			asmBody << std::format("{:#x}: {}  ; {}{}\n", asmText.addr, &asmText.text[0], extra, ssaAsmOf(asmText.addr));
	}
	return asmBody.str();
}

// The frame offsets of a function's stack parameters by their indexes, and their number when only its callers show it.
struct StackParams {
	std::map<int, int> offsetOfParam;
	std::optional<int> countFromCallers;
};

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

// Returns the class of the function's `this`, or null when it has none or isn't known to have one.
static const DartClass* classOfReceiver(const DartFunction& dartFn)
{
	return dartFn.Name() != "__unknown_function__" && !dartFn.IsStatic() && !isNonImplicitClosure(dartFn) && !dartFn.IsFfi() ? &dartFn.Class() : nullptr;
}

// Returns what the closure captures, as far as the functions that create it agree on the paths and names.
const Captures& DartDumper::capturesOf(DartFunction* closure, DecompilationContext& context)
{
	const auto [known, isNew] = context.capturesOfClosure.try_emplace(closure);
	auto& captures = known->second;
	if (!isNew || !isNonImplicitClosure(*closure))
		return captures;
	std::optional<Captures> common;
	std::optional<std::map<FieldPath, CapturedVariable>> variables;
	bool isEveryCreationKnown = true;
	if (const auto creators = context.closureLoaders.find(closure); creators != context.closureLoaders.end())
		for (auto* creator : creators->second) {
			const auto [first, last] = capturesOfCreatedClosures(creator, context).equal_range(closure);
			isEveryCreationKnown = isEveryCreationKnown && first != last;
			for (const auto& atCreation : std::ranges::subrange(first, last) | std::views::values) {
				if (!common)
					common = atCreation;
				else
					std::erase_if(common->pathsToThis, [&](const FieldPath& path) { return common->cls != atCreation.cls || !atCreation.pathsToThis.contains(path); });
				// Another function that creates the closure has the code of one it is written in, inlined.
				if (!context.closureNamesOfFunction[creator].contains(closure))
					continue;
				if (!variables)
					variables = atCreation.variables;
				std::erase_if(*variables, [&](const auto& entry) { return !atCreation.variables.contains(entry.first) || atCreation.variables.at(entry.first) != entry.second; });
			}
		}
	if (common && isEveryCreationKnown && !common->pathsToThis.empty())
		captures = { common->cls, common->pathsToThis };
	if (variables)
		captures.variables = *variables;
	return captures;
}

static std::set<std::string> namesInClosures(const DartFunction* dartFn, DecompilationContext& context)
{
	std::set<std::string> names;
	std::set<const DartFnBase*> visited;
	const std::function<void(const DartFunction*)> addNamesIn = [&](const DartFunction* fn) {
		for (const auto& [closure, name] : context.closureNamesOfFunction[fn]) {
			if (!visited.insert(closure).second)
				continue;
			names.insert(name);
			auto* closureFn = const_cast<DartFnBase*>(closure)->AsFunction();
			for (const auto& parameterName : explicitParameterNames(signatureOf(*closureFn), *closureFn))
				names.insert(parameterName);
			addNamesIn(closureFn);
		}
	};
	addNamesIn(dartFn);
	return names;
}

// Returns what each closure the function creates captures, once per creation, or nothing when one of those closures isn't known.
const std::unordered_multimap<const DartFnBase*, Captures>& DartDumper::capturesOfCreatedClosures(DartFunction* creator, DecompilationContext& context)
{
	if (const auto known = context.capturesOfCreatedClosures.find(creator); known != context.capturesOfCreatedClosures.end())
		return known->second;
	const auto& captures = capturesOf(creator, context);
	const DartClass* cls = captures.cls != nullptr ? captures.cls : classOfReceiver(*creator);
	std::unordered_multimap<const DartFnBase*, Captures> created;
	const FunctionAnalysis analysis(*creator->GetAnalyzedData(), context);
	const auto& code = analysis.code;
	auto contexts = contextsOf(code, creator, captures, context);
	for (const auto& il : code.All()) {
		if (!allocatesClosure(il.get()))
			continue;
		const auto* function = code.ConstantReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg });
		if (function == nullptr) {
			created.clear();
			break;
		}
		Captures atCreation{ cls };
		SsaValue* closureContext = code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
		if (cls != nullptr)
			atCreation.pathsToThis = contexts.PathsToThis(closureContext);
		atCreation.variables = contexts.VariablesIn(closureContext);
		created.emplace(static_cast<const VarFunctionObject*>(function)->fn, std::move(atCreation));
	}
	return context.capturesOfCreatedClosures.insert_or_assign(creator, std::move(created)).first->second;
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
static void numberByRegister(FnParams& params, const std::vector<std::optional<bool>>& parametersAreDoubles)
{
	const auto& cpuRegisters = dart::DartCallingConvention::kCpuRegistersForArgs;
	std::vector<int> numbersOfDoubles, numbersOfOthers;
	if (params.implicitParamName)
		numbersOfOthers.push_back(-1);
	for (int number = 0; number < (int)parametersAreDoubles.size(); ++number) {
		if (!parametersAreDoubles[number])
			return;
		(*parametersAreDoubles[number] ? numbersOfDoubles : numbersOfOthers).push_back(number);
	}
	std::vector<int> positions;
	for (const auto& param : params.params) {
		const bool isDouble = param.paramReg.IsDecimal();
		const auto& numbers = isDouble ? numbersOfDoubles : numbersOfOthers;
		const auto index = isDouble ? param.paramReg - A64::Register::V0
			: std::ranges::find_if(cpuRegisters, [&](dart::Register reg) { return A64::Register{ reg } == param.paramReg; }) - std::begin(cpuRegisters);
		if (index >= std::ssize(numbers))
			return;
		positions.push_back(numbers[index]);
	}
	for (size_t i = 0; i < positions.size(); ++i)
		params[(int)i].position = positions[i];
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
			numberByRegister(params, areDoubles(signature));
		else if (const auto inherited = overriddenSignature(*dartFn, app, isObfuscated))
			numberByRegister(params, areDoubles(*inherited));
		else if (const auto registers = ExplicitParameterRegisters(*dartFn))
			numberByRegister(params, std::vector<std::optional<bool>>(registers->size(), true));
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
				params.checkedNameOfArg.try_emplace(*number, name);
		}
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
				params.checkedNameOfArg.try_emplace(number, name);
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
		}
		break;
	}
	}
	return text;
}

FunctionCode DartDumper::functionCode(DartFunction* dartFn, DecompilationContext& context, const std::function<std::optional<DartCode>(DartFunction&, const FunctionCode&)>& declarationOf)
{
	FunctionCode result;
	// use as app is loaded at zero
	if (dartFn->Size() > 0) {
		const auto& machineInstrs = dartFn->GetAnalyzedData()->machineInstrs;
		auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
		result.callsInitAsync = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		const bool isRecovered = dartFn->Name() == "__unknown_function__";
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& code = analysis.code;
		result.argumentCountsFromCallers.onStack = analysis.stackParameters.countFromCallers;
		if (const auto counts = context.argumentCountsOfFunction.find(dartFn); counts != context.argumentCountsOfFunction.end())
			result.argumentCountsFromCallers.typeArguments = counts->second.typeArguments;
		const DartLibrary* libraryOfPrivateNames = context.closuresInFilesOfOtherLibraries.contains(dartFn) ? nullptr : &dartFn->Class().Library();
		// A private class of the SDK or Flutter is written by its private name, which no file of dart/ can use,
		// as dart/ has no file for its library to declare a public name in.
		const std::function<bool(const DartClass&)> isNameable = [&](const DartClass& dartCls) {
			const bool isPrivateClassOfSdkOrFlutter = dartCls.Name().starts_with('_') && dartCls.Library().isInternal;
			return &dartCls.Library() == libraryOfPrivateNames || isNameableOutsideItsLibrary(dartCls, context.isObfuscated)
				|| (isPrivateClassOfSdkOrFlutter && hasSourceName(dartCls, context.isObfuscated));
		};
		const std::function<ReturnValueRender(const VarInstance&)> constantObject = [&](const VarInstance& constant) { return constantObjectRender(constant, app, context.fieldsConstructorOfClassId); };
		result.defaultValueSuffixes = defaultValueSuffixesOf(dartFn->GetAnalyzedData()->params, isNameable, constantObject);
		const auto& captures = capturesOf(dartFn, context);
		const DartClass* thisClass = captures.cls != nullptr ? captures.cls : classOfReceiver(*dartFn);
		auto contexts = contextsOf(code, dartFn, captures, context);
		result.newVariables = contexts.VariablesOfNewContexts();
		result.namedArgNumbers = contexts.CapturedArgNumbers();
		const std::function<std::vector<const DartClass*>(int64_t, int64_t)> typesOfClassIds = [&](int64_t firstId, int64_t lastId) { return app.TypesOfClassIds(firstId, lastId); };
		const std::function<const DartField*(uint32_t)> staticFieldAt = [&](uint32_t offset) { return app.StaticFieldAt(offset); };
		const std::function<const DispatchTargets&(int64_t)> dispatchTargetsAt = [&](int64_t offset) -> const auto& { return app.DispatchTargetsAt(offset); };
		const std::function<std::set<DispatchedMember>(const GdtCallInstr*)> dispatchedMembersOf = [&](const GdtCallInstr* call) { return context.dispatchedMembers.Of(call, code, context.argumentsOfDispatchCall); };
		const std::function<std::optional<int>(DartFunction&)> stackArgumentCount = [&](DartFunction& callee) { return callee.GetAnalyzedData() != nullptr ? stackParams(&callee, context).countFromCallers : std::nullopt; };
		const auto operations = analysis.cfg.IsIrreducible() ? Operations()
			: FindOperations(code, dartFn->GetAnalyzedData()->params, isRecovered, context.fieldsConstructorOfClassId, thisClass, contexts);
		const auto functionStatements = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly, bool describesUnwritableValues) {
			return FunctionStatements(code, dartFn->GetAnalyzedData()->params, signatureOf(*dartFn), isRecovered, thisClass, libraryOfPrivateNames, isNameable, dispatchedMembersOf, context.argumentsOfDispatchCall, typesOfClassIds,
				staticFieldAt, stackArgumentCount, constantObject, context.closureNamesOfFunction[dartFn], contexts, writtenOperations, shownAssembly, describesUnwritableValues);
		};
		const ShownAssembly noAssembly;
		const bool isGenerativeConstructor = !isRecovered && dart::Function::Handle(dartFn->Ptr()).IsGenerativeConstructor();
		if (analysis.cfg.IsIrreducible())
			result.stats.outcomes.push_back(EmitterOutcome::RejectIrreducible);
		else {
			auto statements = functionStatements(operations, noAssembly, false);
			result.decompiledBody = EmitFunctionDart(code, dartFn->GetAnalyzedData()->params, isRecovered, isGenerativeConstructor, dispatchTargetsAt, operations, statements, result.stats);
		}
		if (result.decompiledBody)
			result.namedArgNumbers.insert(result.decompiledBody->argNumbers.begin(), result.decompiledBody->argNumbers.end());
		const FunctionAssembly assembly(*dartFn->GetAnalyzedData(), code, contexts, [&](const AsmText& asmText) { return annotationOf(asmText); }, dispatchedMembersOf);
		const bool isFinished = result.decompiledBody && std::ranges::none_of(result.decompiledBody->statements, HasUnknownArguments);
		if (!analysis.cfg.IsIrreducible() && !isFinished) {
			const auto statementsShowing = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly) { return functionStatements(writtenOperations, shownAssembly, false); };
			if (const auto mixedBody = MixedBody(code, dartFn->GetAnalyzedData()->params, isRecovered, isGenerativeConstructor, operations, [&](ILInstr* il) { return assembly.TextOf(il); }, statementsShowing, result.namedArgNumbers)) {
				if (dartFn->IsClosure())
					for (const auto& il : il_insns | std::views::filter([](const auto& il) { return il->Kind() == ILInstr::InitAsync; }))
						result.asmComments += "    // asm(\"" + il->ToString() + "\")\n";
				for (const auto& text : *mixedBody) {
					std::istringstream lines(text.WithClosures(context.closureNamesOfFunction[dartFn]));
					for (std::string line; std::getline(lines, line); )
						result.asmComments += "    // " + line + "\n";
				}
			}
		}
		result.inferredType = inferredReturnType(code, machineInstrs, *app.TypeDb());
		result.declaration = declarationOf(*dartFn, result);
		if (result.declaration && isFinished)
			return result;
		if (result.declaration && !result.asmComments.empty())
			return result;

		const auto comments = analysis.cfg.IsIrreducible() ? std::unordered_map<uint64_t, std::string>{} : functionStatements(operations, noAssembly, true).AssemblyComments();
		result.asmComments = assembly.Listing(analysis.cfg, analysis.ssa, comments, context.anchorsByAddress);
	}
	return result;
}

std::unordered_map<const DartFunction*, FunctionCode> DartDumper::codeWrittenByProcesses(const std::vector<DartFunction*>& functions, DecompilationContext& context,
	const std::function<std::optional<DartCode>(DartFunction&, const FunctionCode&)>& declarationOf)
{
	constexpr size_t processCount = 4;
	const auto bytesOfProcess = resultsOfProcesses(processCount, [&](size_t process) {
		FunctionCodeBytes codes;
		for (size_t i = process; i < functions.size(); i += processCount)
			codes.Add(functionCode(functions[i], context, declarationOf));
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
	const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure, std::unordered_map<DartFunction*, std::set<DartFunction*>> loaders)
{
	DecompilationContext context{ .isObfuscated = isObfuscated, .dispatchedMembers = DispatchedMembers(app) };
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
	context.fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	context.closuresInFilesOfOtherLibraries = closuresInFilesOfOtherLibraries(closures);
	for (const auto& [dartFn, closuresInside] : closures)
		context.closureNamesOfFunction.emplace(dartFn, namesOfClosures(closuresInside, numberedNameOfClosure));
	context.closureLoaders = std::move(loaders);
	return context;
}

void DartDumper::numberAndNameParameters(const DecompilationContext& context)
{
	for (auto* dartFn : app.AllFunctions())
		if (dartFn->GetAnalyzedData() != nullptr)
			if (const auto paramCount = stackParams(dartFn, context).offsetOfParam.size())
				setPositionsFromStackSlots(dartFn->GetAnalyzedData()->params, (int)paramCount);
	numberParametersOfFunctionsWithDoubles(context.isObfuscated);
	nameCheckedParameters(context);
	nameInheritedParameters(context.isObfuscated);
}
#endif

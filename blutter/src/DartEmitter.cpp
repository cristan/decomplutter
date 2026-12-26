#include "pch.h"
#include "DartEmitter.h"
#include "BodyEmitter.h"
#include "CapturedThis.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "Operation.h"
#include "Ssa.h"
#include "UnwrittenCode.h"
#include "il.h"
#include "DartFunction.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartStatements.h"
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

static bool needsNoStatement(ILInstr* il) {
	switch (il->Kind()) {
	// Frame scaffolding that produces no statement, and pure value defs that fold into an expression.
	case ILInstr::EnterFrame:
	case ILInstr::LeaveFrame:
	case ILInstr::AllocateStack:
	case ILInstr::CheckStackOverflow:
	case ILInstr::SaveRegister:
	case ILInstr::RestoreRegister:
	case ILInstr::SetupParameters:
	case ILInstr::InitAsync:
	case ILInstr::DecompressPointer:
	case ILInstr::Return:
	case ILInstr::MoveReg:
	case ILInstr::BinaryDoubleOp:
	case ILInstr::CallMathFunction:
	case ILInstr::NegateDouble:
	case ILInstr::Int64ToDouble:
	case ILInstr::ConvertFloat32:
	case ILInstr::CompareDouble:
	case ILInstr::BoxInt64:
	case ILInstr::LoadStackSlot:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
	case ILInstr::LoadArrayElement:
	case ILInstr::LoadClassId:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::LoadInt32:
	case ILInstr::Compare:
	case ILInstr::Select:
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp:
	// A branch becomes an if statement, is part of an expression or makes no difference, or the function isn't written as Dart.
	case ILInstr::ConditionalBranch:
	case ILInstr::BranchIfSmi:
		return true;
	case ILInstr::LoadValue:
		// A real LoadValueInstr defines a register; StoreObjectPoolInstr shares this kind but writes
		// into the pool, so it defines no register and its write would be dropped.
		return il->GetRegisterLoad().reg.IsSet();
	case ILInstr::Unknown: {
		// A jump only moves along the control flow the statements write,
		// and a store barrier (dmb ishst) only orders the stores to an allocated object.
		const auto id = static_cast<UnknownInstr*>(il)->machineInstr.id;
		return id == ARM64_INS_B || id == ARM64_INS_DMB;
	}
	default:
		// Calls, stores, barriers, static-field reads and writes, casts, allocations,
		// branches and any kind not modelled above: a side effect or value the emitter would drop.
		return false;
	}
}

std::string FieldsConstructor::WithTypeArguments(const std::string& className, const std::string& typeArguments) const {
	return className + typeArguments + name.substr(cls->Name().size());
}

std::string UnimplementedStatement(uint64_t fnAddr) {
	return std::format("throw UnimplementedError('decompiled: {:#x}');", fnAddr);
}

dart::FunctionPtr functionWithType(const dart::Function& func) {
	return func.signature() == dart::FunctionType::null() && func.HasImplicitClosureFunction() ? func.ImplicitClosureFunction() : func.ptr();
}

const dart::FunctionType& signatureOf(const DartFunction& fn) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	return dart::FunctionType::Handle(func.IsNull() ? dart::FunctionType::null() : dart::Function::Handle(functionWithType(func)).signature());
}

std::optional<ExtensionMember> extensionMember(const std::string& name) {
	const auto dot = name.find('.');
	if (dot == std::string::npos)
		return std::nullopt;
	static const std::regex unnamed(R"(_extension#(\d+))");
	std::smatch match;
	auto extension = name.substr(0, dot);
	if (std::regex_match(extension, match, unnamed))
		extension = "_Extension" + match[1].str();
	return ExtensionMember{ extension, name.substr(dot + 1) };
}

bool isDeclaredAsExtensionGetter(DartFunction& fn) {
	if (!fn.IsExtensionInstanceGetter())
		return false;
	const auto& sig = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(dart::Function::Handle(fn.Ptr()))).signature());
	return sig.IsNull() || sig.NumTypeParameters() == 0;
}

std::optional<DecompiledBody> EmitFunctionDart(const FunctionInstructions& code, FnParams& params, bool isRecovered, bool isGenerativeConstructor,
	const std::function<const DispatchTargets&(int64_t offset)>& dispatchTargetsAt, const Operations& operations, FunctionStatements& functionStatements, EmitterStats& stats) {
	const auto& cfg = code.Cfg();
	const auto& il_insns = code.All();
	const auto& reaching = code.Reaching();
	const auto& callAt = functionStatements.CallAt();
	const auto& storeAt = functionStatements.StoreAt();
	const auto& names = functionStatements.Names();
	auto& values = functionStatements.Values();
	auto& consumed = functionStatements.ConsumedByStatements();
	// An arguments descriptor is VM call metadata, not a Dart constant.  It is
	// loaded into R4 immediately before a call and may be left unconsumed when
	// the call itself is rejected (for example because its private target is
	// outside the generated library).  Mark only arrays that pass the strict
	// descriptor shape check as consumed.  Other object-pool arrays remain
	// visible to the unwritten-code audit.
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::LoadValue) {
			const auto load = il->GetRegisterLoad();
			if (load.reg == A64::Register::R4 && ArgumentsDescriptorIn(load.value) != dart::Array::null())
				consumed.instructions.insert(il->Start());
		}
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !cfg.IsSlowPath(block)) {
			stats.outcomes.push_back(EmitterOutcome::RejectUnreachableCode);
			return std::nullopt;
		}
	auto& unwrittenKinds = stats.unwrittenKinds;
	// The SSA has no values for a loop that starts with the function's first instruction.
	if (cfg.IsLoopHeader(0))
		unwrittenKinds.insert("loop");

	BodyEmitter emitter(code, params, isRecovered, isGenerativeConstructor, functionStatements, stats);
	const auto blocksWithUnwrittenCondition = emitter.writeConditions();
	functionStatements.DeclareResults();

	const auto isWritable = [&](SsaValue* value) {
		Consumed ignored;
		return values.ObjectValue(value, ignored).has_value();
	};
	UnwrittenCode unwrittenCode(code, operations, dispatchTargetsAt, isWritable);
	bool storesStackArgument = false;
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()) || callAt.contains(il->Start()) || storeAt.contains(il->Start()))
			continue;
		if (il->Kind() == ILInstr::MoveArgument)
			storesStackArgument = true;
		else if (!needsNoStatement(il.get()))
			unwrittenKinds.merge(unwrittenCode.KindsOf(il.get()));
	}
	if (storesStackArgument && callAt.empty() && unwrittenKinds.empty())
		unwrittenKinds.insert("stack argument");
	for (const SsaValue* variable : emitter.UnwrittenLoopVariables()) {
		unwrittenKinds.insert("loop");
		for (SsaValue* assigned : variable->operands)
			unwrittenKinds.merge(std::set(unwrittenCode.KindsOf(finalReplacement(assigned))));
	}
	for (const int block : blocksWithUnwrittenCondition)
		unwrittenKinds.merge(unwrittenCode.KindsOf(emitter.ConditionInstruction(block)));

	DecompiledBody body;
	body.namedFunctions = consumed.namedFunctions;
	body.usesMathLibrary = consumed.usesMathLibrary;
	body.fieldAccessors = consumed.fieldAccessors;
	body.fieldValueClasses = consumed.fieldValueClasses;
	body.aliasedClasses = consumed.aliasedClasses;
	body.capturingClosures = consumed.capturingClosures;
	for (const auto* field : consumed.staticFields)
		if (field->cls.IsTopClass())
			body.namedTopLevelVariables.insert(field);
	if (!names.AreNameable(consumed.namedClasses))
		unwrittenKinds.insert("class that dart/ has no name for");

	auto statements = unwrittenKinds.empty() ? emitter.Statements() : std::vector<DartStatement>{};
	const bool isWritten = unwrittenKinds.empty() && emitter.WroteAllReturns() && emitter.WroteAllTries();
	if (!isWritten) {
		for (const auto& [retAddr, returnValue] : reaching.returnOf)
			if (!isGenerativeConstructor && !emitter.ComputesReturnOf(code.BlockOf(retAddr))) {
				const auto& kinds = unwrittenCode.KindsOf(returnValue);
				unwrittenKinds.insert(kinds.begin(), kinds.end());
			}
		if (!emitter.WroteAllTries())
			unwrittenKinds.insert("catch block");
		if (unwrittenKinds.empty())
			unwrittenKinds.insert("return value");
	}
	if (std::ranges::any_of(std::views::values(callAt), [](const DartCall& call) { return HasUnknownArguments(call.text); }))
		unwrittenKinds.insert("unknown arguments of a call");
	if (!isWritten)
		return std::nullopt;
	if (isGenerativeConstructor && unwrittenKinds.empty())
		body.fieldsOfConstructor = TakeFieldParameters(statements, code, functionStatements, params);
	body.statements = DartTexts(statements);
	if (body.statements.back() == ReturnWithoutValue)
		body.statements.pop_back();
	body.namedClasses = consumed.namedClasses;
	body.argNumbers = { consumed.argNumbers.begin(), consumed.argNumbers.end() };
	stats.outcomes.push_back(EmitterOutcome::Real);
	if (!callAt.empty())
		stats.outcomes.push_back(EmitterOutcome::WithCalls);
	if (!storeAt.empty())
		stats.outcomes.push_back(EmitterOutcome::WithStores);
	if (emitter.WroteBranch())
		stats.outcomes.push_back(EmitterOutcome::WithBranches);
	return body;
}

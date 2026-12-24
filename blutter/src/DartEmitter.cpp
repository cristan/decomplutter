#include "pch.h"
#include "DartEmitter.h"
#include "BodyEmitter.h"
#include "CapturedThis.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "Operation.h"
#include "Ssa.h"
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
#include <span>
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
	case ILInstr::NegateDouble:
	case ILInstr::Int64ToDouble:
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

// Converting a double to an int can save and restore d0, even when nothing uses it afterwards.
static bool restoresD0FromStack(const MachineInstr& instr) { return instr.writes[A64::Register::V0] && instr.writes[A64::Register::R15]; }

static bool isUnskippableCall(const FunctionCfg& cfg, const MachineInstr& instr) {
	return (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR) && !cfg.IsSkippable(instr.addr);
}

static std::span<const MachineInstr> instructionsBetween(const std::vector<MachineInstr>& machineInstrs, uint64_t start, uint64_t end) {
	return { std::ranges::lower_bound(machineInstrs, start, {}, &MachineInstr::addr), std::ranges::lower_bound(machineInstrs, end, {}, &MachineInstr::addr) };
}

// A call counts as a read, as it may take d0 as an argument.
static bool mayReadD0From(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t addr) {
	const auto& blocks = cfg.Blocks();
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> mayRead = [&](int block, uint64_t from) {
		for (const auto& instr : instructionsBetween(machineInstrs, from, cfg.BlockEnd(block))) {
			if (instr.reads[A64::Register::V0] || isUnskippableCall(cfg, instr))
				return true;
			if (instr.writes[A64::Register::V0])
				return false;
		}
		return std::ranges::any_of(blocks[block].succs, [&](int succ) {
			return visited.insert(succ).second && mayRead(succ, blocks[succ].startAddr);
		});
	};
	return mayRead(cfg.BlockOf(addr), addr);
}

bool ReturnsInD0(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr) {
	const auto& blocks = cfg.Blocks();
	std::set<std::pair<int, bool>> visited;
	const std::function<bool(int, uint64_t, bool)> returnsInD0 = [&](int block, uint64_t before, bool writesR0Later) {
		for (const auto& instr : instructionsBetween(machineInstrs, blocks[block].startAddr, before) | std::views::reverse) {
			if (instr.writes[A64::Register::V0])
				return !writesR0Later || (!restoresD0FromStack(instr) && !mayReadD0From(cfg, machineInstrs, instr.addr + 4));
			if (isUnskippableCall(cfg, instr))
				return false;
			writesR0Later |= instr.writes[A64::Register::R0];
		}
		if (!visited.insert({ block, writesR0Later }).second)
			return false;
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return returnsInD0(pred, cfg.BlockEnd(pred), writesR0Later); });
	};
	return returnsInD0(cfg.BlockOf(retAddr), retAddr, false);
}

std::optional<DecompiledBody> EmitFunctionDart(const FunctionInstructions& code, const std::vector<MachineInstr>& machineInstrs,
	FnParams& params, const dart::FunctionType& signature, bool isRecovered, bool isGenerativeConstructor, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject, const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure,
	FunctionContexts& contexts, EmitterStats& stats) {
	const auto& cfg = code.Cfg();
	const auto& il_insns = code.All();
	const auto& reaching = code.Reaching();
	if (cfg.IsIrreducible()) {
		++stats.rejectIrreducible;
		return std::nullopt;
	}
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !cfg.IsSlowPath(block)) {
			++stats.rejectUnreachableCode;
			return std::nullopt;
		}
	std::set<std::string> unwrittenKinds;
	if (cfg.HasLoop())
		unwrittenKinds.insert("loop");
	const auto operations = FindOperations(code, params, isRecovered, fieldsConstructorOfClassId, thisClass, contexts);
	FunctionStatements functionStatements(code, params, signature, isRecovered, thisClass, libraryOfPrivateNames, isNameable, getterOrOperatorNameOfSelector,
		staticFieldAt, dispatchTargetsAt, stackArgumentCount, constantObject, nameOfClosure, contexts, operations);
	auto& callAt = functionStatements.callAt;
	const auto& storeAt = functionStatements.storeAt;
	const auto& names = functionStatements.names;
	auto& values = functionStatements.values;
	auto& consumed = functionStatements.consumed;

	std::unordered_map<int, uint64_t> retAddrOfBlock;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Return) {
			const int block = code.BlockOf(il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}

	std::unordered_map<int, ComputedReturn> computedReturnOfBlock;
	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || values.ResultVariable(returnValue->second))
			continue;
		Consumed objectConsumed;
		if (const auto tearOff = names.TearOff(values.LoadedConstant(returnValue->second), objectConsumed)) {
			consumed.merge(objectConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ tearOff->text, &stats.emittedClosure });
			continue;
		}
		if (const auto object = values.ConstantObject(values.LoadedConstant(returnValue->second), objectConsumed)) {
			consumed.merge(objectConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ object->text, &stats.emittedLiteral });
			continue;
		}
		const auto object = values.ObjectValue(returnValue->second, objectConsumed);
		const bool isRecordOrRecordField = returnValue->second->kind == SsaValue::Record || returnValue->second->kind == SsaValue::RecordField;
		if (!object || (!isRecordOrRecordField && objectConsumed.instructions.empty() && objectConsumed.joinedValues.empty()))
			continue;
		const bool isField = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) {
			return code.InstructionAt(addr)->Kind() == ILInstr::LoadField || code.InstructionAt(addr)->Kind() == ILInstr::LoadStaticField;
		});
		const bool isClosure = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) { return allocatesClosure(code.InstructionAt(addr)); });
		int& tally = isRecordOrRecordField ? stats.emittedRecord : isField ? stats.emittedField : isClosure ? stats.emittedClosure : objectConsumed.joinedValues.empty() ? stats.emittedBoxed : stats.emittedJoinedValue;
		consumed.merge(objectConsumed);
		computedReturnOfBlock.emplace(block, ComputedReturn{ object->text, &tally });
	}

	BodyEmitter emitter(code, params, isRecovered, isGenerativeConstructor, names, callAt, storeAt, retAddrOfBlock,
		computedReturnOfBlock, consumed, values, stats);
	const auto blocksWithUnwrittenCondition = emitter.writeConditions();

	std::set<SsaValue*> declaredResults = consumed.results;
	for (const auto& [retAddr, returnValue] : reaching.returnOf)
		if (values.ResultVariable(returnValue))
			declaredResults.insert(returnValue);
	for (SsaValue* result : declaredResults)
		callAt.at(values.StatementAddr(result)).resultVariable = values.ResultVariable(result);
	std::erase_if(callAt, [&](const auto& entry) { return functionStatements.changedFieldReads.contains(entry.first) && !entry.second.resultVariable; });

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
	for (const int block : blocksWithUnwrittenCondition)
		unwrittenKinds.merge(unwrittenCode.KindsOf(emitter.ConditionInstruction(block)));
	for (const auto& retAddr : std::views::keys(reaching.returnOf))
		if (!isGenerativeConstructor && ReturnsInD0(cfg, machineInstrs, retAddr))
			unwrittenKinds.insert("return of a double");

	DecompiledBody body;
	body.namedFunctions = consumed.namedFunctions;
	for (const auto& [addr, call] : callAt) {
		if (call.fieldsConstructorCall)
			body.fieldsConstructorCalls.push_back(*call.fieldsConstructorCall);
	}
	body.fieldAccessors = consumed.fieldAccessors;
	body.fieldValueClasses = consumed.fieldValueClasses;
	body.aliasedClasses = consumed.aliasedClasses;
	body.capturingClosures = consumed.capturingClosures;
	for (const auto* field : consumed.staticFields)
		if (field->cls.IsTopClass())
			body.namedTopLevelVariables.insert(field);
	if (!names.AreNameable(consumed.namedClasses))
		unwrittenKinds.insert("class that dart/ has no name for");

	const auto statements = unwrittenKinds.empty() ? emitter.Statements() : std::nullopt;
	if (!statements) {
		for (const auto& [retAddr, returnValue] : reaching.returnOf)
			if (!isGenerativeConstructor && !computedReturnOfBlock.contains(code.BlockOf(retAddr)) && !ReturnsInD0(cfg, machineInstrs, retAddr)) {
				const auto& kinds = unwrittenCode.KindsOf(returnValue);
				unwrittenKinds.insert(kinds.begin(), kinds.end());
			}
		if (unwrittenKinds.empty())
			unwrittenKinds.insert("return value");
	}
	if (std::ranges::any_of(std::views::values(callAt), [](const DartCall& call) { return HasUnknownArguments(call.text); }))
		unwrittenKinds.insert("unknown arguments of a call");
	countUnwrittenCode(unwrittenKinds, cfg.Blocks()[0].startAddr, stats.unwrittenCode);
	if (!statements)
		return std::nullopt;
	body.statements = DartTexts(*statements);
	if (body.statements.back() == ReturnWithoutValue)
		body.statements.pop_back();
	body.namedClasses = consumed.namedClasses;
	body.argNumbers = consumed.argNumbers;
	++stats.emittedReal;
	if (!callAt.empty())
		++stats.emittedWithCalls;
	if (!storeAt.empty())
		++stats.emittedWithStores;
	if (emitter.WroteBranch())
		++stats.emittedWithBranches;
	return body;
}

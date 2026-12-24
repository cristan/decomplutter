#include "pch.h"
#include "DartEmitter.h"
#include "BodyEmitter.h"
#include "CallArguments.h"
#include "CallWriter.h"
#include "CapturedThis.h"
#include "DartNames.h"
#include "EvaluationOrder.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "NullChecks.h"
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
	const EvaluationOrder order(code, operations, contexts);
	NullChecks nullChecks(code, order);
	const DartNames names(params, libraryOfPrivateNames, isNameable);
	FunctionValues values(code, params, signature, isRecovered, thisClass, staticFieldAt, constantObject, nameOfClosure, contexts, names, operations, order, nullChecks);
	CallArguments arguments(code, params, stackArgumentCount, names, values);
	CallWriter calls(code, thisClass, getterOrOperatorNameOfSelector, dispatchTargetsAt, names, values, arguments);
	Consumed consumed;

	std::unordered_map<int, uint64_t> retAddrOfBlock;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Return) {
			const int block = code.BlockOf(il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}

	std::map<uint64_t, DartCall> callAt;
	std::set<uint64_t> changedFieldReads;
	const auto addStatementWithResult = [&](uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence = kPrimaryPrecedence) {
		if (call.ifNullSuffix == DartText() && nullChecks.ConsumeCheckOfResult(result, addr, consumed))
			call = { .text = operandText({ call.text, std::exchange(precedence, kPrimaryPrecedence) }, kPrimaryPrecedence) + "!" };
		const auto* typeCheck = operations.TypeCheckOf(result);
		if (typeCheck != nullptr && call.ifNullSuffix == DartText() && order.ReachesAnyBeforeFieldChange(addr, { typeCheck->StatementAddr() })) {
			call.text = typeCheck->Cast({ call.text, precedence }, consumed);
			consumed.instructions.insert(typeCheck->InstructionAddrs().begin(), typeCheck->InstructionAddrs().end());
		}
		values.AddNamedResult(result, addr, typeCheck != nullptr ? typeCheck->NameOr(suggestedName) : suggestedName, call.createdType);
		callAt.emplace(addr, std::move(call));
	};
	const auto addCall = [&](uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName) {
		SsaValue* result = code.ResultOfCallAt(addr);
		if (const auto replacement = values.ReplacementOfNull(result, callConsumed)) {
			call.ifNullSuffix = replacement->ifNullSuffix;
			result = replacement->result;
		}
		consumed.merge(callConsumed);
		addStatementWithResult(addr, std::move(call), result, suggestedName);
	};
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		if (const auto* operation = operations.WrittenAt(il->Start())) {
			Consumed operationConsumed;
			if (auto written = operation->Write(values.ObjectValueWriter(), [&](const DartClass& cls, Consumed& classConsumed) { return names.ClassName(cls, classConsumed); }, operationConsumed)) {
				if (operation->Result() == nullptr) {
					consumed.merge(operationConsumed);
					consumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
					callAt.emplace(il->Start(), std::move(*written));
					continue;
				}
				const auto replacement = values.ReplacementOfNull(operation->Result(), operationConsumed);
				if (replacement)
					written->ifNullSuffix = replacement->ifNullSuffix;
				consumed.merge(operationConsumed);
				consumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
				addStatementWithResult(il->Start(), std::move(*written), replacement ? replacement->result : operation->Result(), operation->SuggestedName());
			}
			continue;
		}
		if (il->Kind() == ILInstr::GdtCall) {
			auto* call = static_cast<GdtCallInstr*>(il.get());
			Consumed callConsumed;
			if (const auto dispatchCall = calls.DispatchCall(call, callConsumed)) {
				consumed.merge(callConsumed);
				const auto binaryOperator = kBinaryOperators.find(dispatchCall->calleeName);
				addStatementWithResult(il->Start(), DartCall{ dispatchCall->text }, code.ResultOfCallAt(call->Start()),
					callResultName(binaryOperator != kBinaryOperators.end() ? binaryOperator->second.resultNamePrefix : dispatchCall->calleeName),
					binaryOperator != kBinaryOperators.end() ? binaryOperator->second.precedence : kPrimaryPrecedence);
			}
			continue;
		}
		if (il->Kind() == ILInstr::ClosureCall) {
			Consumed callConsumed;
			if (const auto closureCall = calls.ClosureCall(static_cast<ClosureCallInstr*>(il.get()), callConsumed))
				addCall(il->Start(), DartCall{ closureCall->text }, callConsumed, callResultName(closureCall->calleeName));
			continue;
		}
		if (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField) {
			Consumed readConsumed;
			auto read = values.LateFieldReadStatement(il.get(), readConsumed);
			if (!read && il->Kind() == ILInstr::LoadField) {
				read = values.ChangedFieldReadStatement(static_cast<LoadFieldInstr*>(il.get()), readConsumed);
				if (read && operations.TypeCheckOf(read->value) == nullptr)
					changedFieldReads.insert(il->Start());
			}
			if (read) {
				consumed.merge(readConsumed);
				addStatementWithResult(il->Start(), DartCall{ read->text }, read->value, *read->suggestedName);
			}
			continue;
		}
		if (il->Kind() == ILInstr::Compare) {
			Consumed checkConsumed;
			if (const auto check = values.NullCheckStatement(il.get(), checkConsumed)) {
				consumed.merge(checkConsumed);
				callAt.emplace(il->Start(), DartCall{ check->text });
				if (check->suggestedName)
					values.AddNamedResult(check->value, il->Start(), *check->suggestedName);
			}
			continue;
		}
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* call = static_cast<CallInstr*>(il.get());
		Consumed callConsumed;
		if (allocatesClosure(call)) {
			SsaValue* closure = code.ResultOfCallAt(call->Start());
			if (const auto created = values.ObjectValue(closure, callConsumed); created && !callConsumed.capturingClosures.empty()) {
				auto* fn = const_cast<DartFnBase*>(*callConsumed.capturingClosures.begin())->AsFunction();
				if (values.NeedsVariable(closure, *fn)) {
					callAt.emplace(il->Start(), DartCall{ created->text });
					consumed.capturingClosures.merge(callConsumed.capturingClosures);
					values.AddNamedClosure(closure, call->Start(), nameOfClosure.at(fn));
				}
			}
			continue;
		}
		if (IsAwait(call)) {
			SsaValue* result = code.ResultOfCallAt(call->Start());
			if (SsaValue* awaited = values.CallResultOnlyAwaited(call)) {
				auto awaitedCall = callAt.extract(values.StatementAddr(awaited)).mapped();
				consumed.instructions.insert(values.StatementAddr(awaited));
				awaitedCall.text = "await " + awaitedCall.text;
				awaitedCall.createdType.reset();
				addStatementWithResult(il->Start(), std::move(awaitedCall), result, values.SuggestedName(awaited), kPrefixPrecedence);
			}
			else if (const auto future = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				consumed.merge(callConsumed);
				addStatementWithResult(il->Start(), DartCall{ "await " + operandText(*future, kPrefixPrecedence) }, result, "awaitedValue", kPrefixPrecedence);
			}
			continue;
		}
		if (SsaValue* object = ConstructedObject(code, call)) {
			if (const auto constructed = calls.GenerativeConstructorCall(call, object, callConsumed)) {
				consumed.merge(callConsumed);
				consumed.instructions.insert(object->defAddr);
				addStatementWithResult(il->Start(), *constructed, object, newObjectName(constructed->namedClass->Name()));
			}
			continue;
		}
		if (const auto map = MapLiteral(code, params, isRecovered, call, values.ObjectValueWriter(), callConsumed)) {
			consumed.merge(callConsumed);
			addStatementWithResult(il->Start(), DartCall{ *map }, code.ResultOfCallAt(call->Start()), newObjectName("Map"));
			continue;
		}
		auto dart = calls.StaticCall(call, callConsumed);
		if (!dart)
			dart = calls.InstanceCall(call, callConsumed);
		if (dart)
			addCall(il->Start(), std::move(*dart), callConsumed, callResultName(*call->GetFunction()->AsFunction()));
	}

	std::map<uint64_t, DartText> storeAt;
	for (const auto& il : il_insns) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		Consumed storeConsumed;
		auto* fieldStore = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get()) : nullptr;
		const bool storesInContext = fieldStore != nullptr && contexts.IsContext(code.ValueReadAt(fieldStore->Start(), fieldStore->objReg));
		const auto store = storesInContext && contexts.StoresParentOrThis(fieldStore) ? DartText()
			: storesInContext ? values.CapturedVariableStore(fieldStore, storeConsumed)
			: fieldStore != nullptr ? values.FieldStore(fieldStore, storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? values.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il.get()), storeConsumed)
			: values.VariableDeclarations(il.get());
		if (!store)
			continue;
		consumed.merge(storeConsumed);
		if (*store == DartText())
			consumed.instructions.insert(il->Start());
		else
			storeAt.emplace(il->Start(), *store);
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
	std::erase_if(callAt, [&](const auto& entry) { return changedFieldReads.contains(entry.first) && !entry.second.resultVariable; });

	const auto isWritable = [&](SsaValue* value) {
		Consumed ignored;
		return values.ObjectValue(value, ignored) || values.IntValue(value, ignored);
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

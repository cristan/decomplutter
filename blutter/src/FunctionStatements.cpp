#include "pch.h"
#include "FunctionStatements.h"
#include "CapturedThis.h"
#include "DartFunction.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <sstream>
#include <utility>

FunctionStatements::FunctionStatements(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, const DartClass* thisClass,
	const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable,
	const std::function<const std::set<DispatchedMember>&(int64_t offset)>& dispatchedMembersAt, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall, const std::function<std::vector<const DartClass*>(int64_t firstId, int64_t lastId)>& typesOfClassIds,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<const std::optional<std::vector<DispatchTarget>>&(int64_t offset)>& dispatchTargetsAt,
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const std::function<ReturnValueRender(const VarInstance&)>& constantObject,
	const std::unordered_map<const DartFnBase*, std::string>& nameOfClosure, FunctionContexts& contexts, const Operations& operations, bool describesUnwritableValues)
	: code(code), params(params), isRecovered(isRecovered), nameOfClosure(nameOfClosure), contexts(contexts), operations(operations), describesUnwritableValues(describesUnwritableValues), order(code, operations, contexts), nullChecks(code, order),
	names(params, libraryOfPrivateNames, isNameable), values(code, params, signature, isRecovered, thisClass, typesOfClassIds, staticFieldAt, constantObject, nameOfClosure, contexts, names, operations, order, nullChecks, describesUnwritableValues),
	arguments(code, params, stackArgumentCount, argumentsOfDispatchCall, names, values), calls(code, thisClass, dispatchedMembersAt, dispatchTargetsAt, names, order, values, arguments) {
	writeCalls();
	writeStores();
}

void FunctionStatements::addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence) {
	if (call.ifNullSuffix == DartText() && nullChecks.ConsumeCheckOfResult(result, addr, consumed))
		call = { .text = operandText({ call.text, std::exchange(precedence, kPrimaryPrecedence) }, kPrimaryPrecedence) + "!" };
	const auto* typeCheck = operations.TypeCheckOf(result);
	if (typeCheck != nullptr && call.ifNullSuffix == DartText() && order.ReachesAnyBeforeFieldChange(addr, { typeCheck->StatementAddr() })) {
		call.text = typeCheck->Cast({ call.text, precedence }, consumed);
		consumed.instructions.insert(typeCheck->InstructionAddrs().begin(), typeCheck->InstructionAddrs().end());
	}
	values.AddNamedResult(result, addr, typeCheck != nullptr ? typeCheck->NameOr(suggestedName) : suggestedName, call.createdType);
	callAt.emplace(addr, std::move(call));
}

void FunctionStatements::addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName, int precedence) {
	SsaValue* result = code.ResultOfCallAt(addr);
	if (const auto replacement = values.ReplacementOfNull(result, callConsumed)) {
		call.ifNullSuffix = replacement->ifNullSuffix;
		result = replacement->result;
	}
	consumed.merge(callConsumed);
	addStatementWithResult(addr, std::move(call), result, suggestedName, precedence);
}

void FunctionStatements::writeCalls() {
	const auto& cfg = code.Cfg();
	for (const auto& il : code.All()) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		if (const auto* operation = operations.WrittenAt(il->Start())) {
			Consumed operationConsumed;
			if (auto written = operation->Write(values.ObjectValueWriter(), [&](const DartClass& cls, Consumed& classConsumed) { return names.ClassName(cls, classConsumed); }, operationConsumed)) {
				if (operation->Result() == nullptr) {
					consumed.merge(operationConsumed);
					consumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
					callAt.emplace(describesUnwritableValues ? *operation->InstructionAddrs().rbegin() : il->Start(), std::move(*written));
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
				addStatementWithResult(il->Start(), DartCall{ dispatchCall->text }, code.ResultOfCallAt(call->Start()),
					callResultName(dispatchCall->calleeName), callPrecedence(dispatchCall->calleeName));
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
		if (IsThrow(call)) {
			if (const auto thrown = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				consumed.merge(callConsumed);
				callAt.emplace(il->Start(), DartCall{ "throw " + thrown->text });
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
		auto map = MapLiteral(code, params, isRecovered, call, values.ObjectValueWriter(), callConsumed);
		if (!map && describesUnwritableValues) {
			const ValueWriter writeSsaName = [&](uint64_t addr, A64::Register reg, Consumed&) {
				SsaValue* value = code.ValueReadAt(addr, reg);
				return value != nullptr ? std::optional(literal(SsaName(value, params, isRecovered))) : std::nullopt;
			};
			map = MapLiteral(code, params, isRecovered, call, writeSsaName, callConsumed);
		}
		if (map) {
			consumed.merge(callConsumed);
			addStatementWithResult(il->Start(), DartCall{ *map }, code.ResultOfCallAt(call->Start()), newObjectName("Map"));
			continue;
		}
		auto dart = calls.StaticCall(call, callConsumed);
		if (!dart)
			dart = calls.InstanceCall(call, callConsumed);
		if (dart)
			addCall(il->Start(), std::move(*dart), callConsumed, callResultName(*call->GetFunction()->AsFunction()), callPrecedence(call->GetFunction()->Name()));
	}
	const auto& il_insns = code.All();
	for (size_t i = 1; i < il_insns.size(); ++i)
		if (IsTrap(il_insns[i].get()) && callAt.contains(il_insns[i - 1]->Start()))
			consumed.instructions.insert(il_insns[i]->Start());
}

void FunctionStatements::writeStores() {
	const auto& cfg = code.Cfg();
	for (const auto& il : code.All()) {
		const int block = code.BlockOf(il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		Consumed storeConsumed;
		auto* fieldStore = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get()) : nullptr;
		const bool storesInContext = fieldStore != nullptr && contexts.IsContext(code.ValueReadAt(fieldStore->Start(), fieldStore->objReg));
		auto store = storesInContext && contexts.StoresParentOrThis(fieldStore) ? DartText()
			: storesInContext ? values.CapturedVariableStore(fieldStore, storeConsumed)
			: fieldStore != nullptr ? values.FieldStore(fieldStore, storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? values.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il.get()), storeConsumed)
			: values.VariableDeclarations(il.get());
		if (describesUnwritableValues && (!store || *store == DartText()))
			store = fieldStore != nullptr ? values.FieldStore(fieldStore, storeConsumed)
				: il->Kind() == ILInstr::StoreArrayElement ? values.ArrayStore(static_cast<StoreArrayElementInstr*>(il.get()), storeConsumed)
				: std::nullopt;
		if (!store)
			continue;
		consumed.merge(storeConsumed);
		if (*store == DartText())
			consumed.instructions.insert(il->Start());
		else
			storeAt.emplace(il->Start(), *store);
	}
}

void FunctionStatements::DeclareResults() {
	for (SsaValue* result : consumed.results)
		callAt.at(values.StatementAddr(result)).resultVariable = values.ResultVariable(result);
	std::erase_if(callAt, [&](const auto& entry) { return changedFieldReads.contains(entry.first) && !entry.second.resultVariable; });
}

std::unordered_map<uint64_t, std::string> FunctionStatements::AssemblyComments() {
	std::unordered_map<uint64_t, std::string> comments;
	const auto textOf = [&](const DartText& dart) {
		std::istringstream lines(dart.WithClosures(nameOfClosure));
		std::string text;
		for (std::string line; std::getline(lines, line); )
			text += (text.empty() ? "" : " ") + line.substr(std::min(line.find_first_not_of(' '), line.size()));
		return text;
	};
	for (const auto& il : code.All()) {
		Consumed valueConsumed;
		const auto value = values.ComputedValue(il.get(), valueConsumed);
		const bool isCalculation = il->Kind() == ILInstr::BinaryOp || il->Kind() == ILInstr::UnaryOp;
		if (!value || (isCalculation && valueConsumed.instructions.empty() && valueConsumed.results.empty()))
			continue;
		comments.emplace(il->Start(), textOf(value->text));
		consumed.results.merge(valueConsumed.results);
	}
	DeclareResults();
	for (const auto& [addr, call] : callAt) {
		const auto text = textOf(call.text);
		comments.insert_or_assign(addr, call.resultVariable == text ? text : textOf(withResultVariable(call)));
	}
	for (const auto& [addr, store] : storeAt)
		comments.insert_or_assign(addr, textOf(store));
	return comments;
}

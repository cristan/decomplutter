#include "pch.h"
#include "FunctionStatements.h"
#include "CapturedThis.h"
#include "DartFunction.h"
#include "FunctionCfg.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <sstream>
#include <utility>

static std::string calculationName(const FunctionInstructions& code, const ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::CallMathFunction: return callResultName(static_cast<const CallMathFunctionInstr*>(il)->function.name);
	case ILInstr::DoubleToInt: return callResultName(static_cast<const DoubleToIntInstr*>(il)->method);
	case ILInstr::BinaryDoubleOp: return callResultName(std::string(1, static_cast<const BinaryDoubleOpInstr*>(il)->op));
	default: return VariableNameForIntCalculation(code, il);
	}
}

FunctionStatements::FunctionStatements(const FunctionInstructions& code, FnParams& params, const dart::FunctionType& signature, bool isRecovered, std::optional<bool> returnsUnboxedInt, bool isGenerativeConstructor, const DartClass* thisClass,
	const DartLibrary* libraryOfPrivateNames, const std::function<bool(const DartClass&)>& isNameable,
	const std::function<std::set<DispatchedMember>(const GdtCallInstr*)>& dispatchedMembersOf, const std::unordered_map<uint64_t, ArgumentsInRegisters>& argumentsOfDispatchCall, const std::function<ClassesInIdRanges(const ClassIdRange&)>& classesWithIds, const std::function<const DispatchTargets&(int64_t offset)>& dispatchTargetsAt,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt,
	const std::function<std::optional<int>(DartFunction&)>& stackArgumentCount, const ConstantWriter& writeConstant,
	const std::map<CreatedClosure, std::string>& nameOfClosure, FunctionContexts& contexts, const Operations& operations, const ShownAssembly& shownAssembly, bool describesUnwritableValues)
	: code(code), params(params), isRecovered(isRecovered), nameOfClosure(nameOfClosure), contexts(contexts), operations(operations), describesUnwritableValues(describesUnwritableValues), order(code, operations, contexts, shownAssembly, !describesUnwritableValues && shownAssembly.addrs.empty()), nullChecks(code, order),
	names(params, libraryOfPrivateNames, isNameable), values(code, params, signature, isRecovered, returnsUnboxedInt, thisClass, classesWithIds, dispatchTargetsAt, staticFieldAt, writeConstant, nameOfClosure, contexts, names, operations, order, nullChecks, shownAssembly, describesUnwritableValues),
	arguments(code, params, stackArgumentCount, argumentsOfDispatchCall, names, values), calls(code, thisClass, isGenerativeConstructor, dispatchedMembersOf, names, order, values, arguments),
	asmWriter(code, params, isRecovered, values, contexts, shownAssembly) {
	writeCalls();
	writeStores();
}

bool FunctionStatements::IsContext(SsaValue* value) {
	return contexts.IsContext(value);
}

void FunctionStatements::consume(uint64_t statementAddr, Consumed& statementConsumed) {
	instructionsOfStatement[statementAddr].insert(statementConsumed.instructions.begin(), statementConsumed.instructions.end());
	valuesReadByStatement[statementAddr].merge(statementConsumed.VariablesRead());
	if (statementConsumed.readsThis)
		statementsReadingThis.insert(statementAddr);
	if (!statementConsumed.argNumbers.empty() || statementConsumed.readsNamedParameterOrCapturedVariable)
		statementsReadingParameters.insert(statementAddr);
	consumed.merge(statementConsumed);
}

bool FunctionStatements::ReadsLocals(uint64_t statementAddr) const {
	const auto valuesRead = valuesReadByStatement.find(statementAddr);
	return statementsReadingParameters.contains(statementAddr) || (valuesRead != valuesReadByStatement.end() && !valuesRead->second.empty());
}

size_t FunctionStatements::TimesRead(int argNumber) const {
	return consumed.argNumbers.count(argNumber) + contexts.CapturedArgNumbers().count(argNumber);
}

void FunctionStatements::addStatementWithResult(uint64_t addr, DartCall call, SsaValue* result, const std::string& suggestedName, int precedence) {
	Consumed checksConsumed;
	if (nullChecks.ConsumeCheckOfResult(result, addr, checksConsumed))
		call = { .text = operandText({ call.text, std::exchange(precedence, kPrimaryPrecedence) }, kPrimaryPrecedence) + "!" };
	const auto* typeCheck = operations.TypeCheckOf(result);
	if (typeCheck != nullptr && order.ReachesAnyBeforeFieldChange(addr, { typeCheck->StatementAddr() })) {
		if (const auto cast = typeCheck->Cast({ call.text, precedence }, values.ObjectValueWriter(), names.WriterOfClassNames(), checksConsumed)) {
			call.text = *cast;
			precedence = kRelationalPrecedence;
			checksConsumed.instructions.insert(typeCheck->InstructionAddrs().begin(), typeCheck->InstructionAddrs().end());
		}
	}
	call.precedence = precedence;
	consume(addr, checksConsumed);
	values.AddNamedResult(result, addr, typeCheck != nullptr ? typeCheck->NameOr(suggestedName) : suggestedName, call.createdType);
	callAt.emplace(addr, std::move(call));
}

void FunctionStatements::addCall(uint64_t addr, DartCall call, Consumed& callConsumed, const std::string& suggestedName, int precedence) {
	consume(addr, callConsumed);
	addStatementWithResult(addr, std::move(call), code.ResultOfCallAt(addr), suggestedName, precedence);
}

void FunctionStatements::addAssembly(ILInstr* il) {
	if (il->Kind() == ILInstr::Return || IsConditionalBranch(il))
		return;
	Consumed asmConsumed;
	const auto text = asmWriter.Write(il, asmConsumed);
	if (!text)
		return;
	consume(il->Start(), asmConsumed);
	callAt.emplace(il->Start(), DartCall{ *text });
	const auto& defOf = code.Reaching().defOf;
	const auto written = defOf.lower_bound({ il->Start(), 0 });
	if (written == defOf.end() || written->first.first != il->Start())
		return;
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	const A64::Register reg = A64::Register::Value(written->first.second);
	values.AddNamedResult(written->second, il->Start(), callee != nullptr && !callee->IsStub() ? callResultName(*callee->AsFunction()) : std::format("{}_{:x}", reg.Name(), il->Start()));
}

void FunctionStatements::writeCalls() {
	for (ILInstr* il : code.InExecutionOrder()) {
		if (il->Kind() == ILInstr::Call)
			if (const auto* fn = calls.FunctionThatMayHoldArguments(static_cast<CallInstr*>(il)))
				consumed.addrsOfFunctionsToAdd.insert(fn->Address());
		if (asmWriter.Shows(il->Start())) {
			addAssembly(il);
			continue;
		}
		if (consumed.instructions.contains(il->Start()))
			continue;
		if (const auto* operation = operations.WrittenAt(il->Start())) {
			Consumed operationConsumed;
			if (auto written = operation->Write(values.ObjectValueWriter(), names.WriterOfClassNames(), operationConsumed)) {
				if (asmWriter.MixesInAssembly())
					written->text += operation->OmissionComment();
				if (operation->Result() == nullptr) {
					operationConsumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
					consume(il->Start(), operationConsumed);
					callAt.emplace(describesUnwritableValues ? operation->AssemblyCommentAddr() : il->Start(), std::move(*written));
					continue;
				}
				operationConsumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
				consume(il->Start(), operationConsumed);
				const int precedence = written->precedence;
				addStatementWithResult(il->Start(), std::move(*written), operation->Result(), operation->SuggestedName(), precedence);
			}
			continue;
		}
		if (il->Kind() == ILInstr::GdtCall) {
			auto* call = static_cast<GdtCallInstr*>(il);
			Consumed callConsumed;
			if (auto dispatchCall = calls.DispatchCall(call, callConsumed)) {
				consume(il->Start(), callConsumed);
				addStatementWithResult(il->Start(), std::move(dispatchCall->call), code.ResultOfCallAt(call->Start()),
					callResultName(dispatchCall->calleeName), callPrecedence(dispatchCall->calleeName));
			}
			continue;
		}
		if (il->Kind() == ILInstr::ClosureCall) {
			Consumed callConsumed;
			if (auto closureCall = calls.ClosureCall(static_cast<ClosureCallInstr*>(il), callConsumed))
				addCall(il->Start(), std::move(closureCall->call), callConsumed, callResultName(closureCall->calleeName));
			continue;
		}
		if (il->Kind() == ILInstr::DynamicCall) {
			Consumed callConsumed;
			if (auto dynamicCall = calls.DynamicCall(static_cast<DynamicCallInstr*>(il), callConsumed))
				addCall(il->Start(), std::move(dynamicCall->call), callConsumed, callResultName(dynamicCall->calleeName), callPrecedence(dynamicCall->calleeName));
			continue;
		}
		if (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField) {
			Consumed readConsumed;
			auto read = values.LateFieldReadStatement(il, readConsumed);
			if (!read) {
				read = values.ChangedFieldReadStatement(il, readConsumed);
				if (read && operations.TypeCheckOf(read->value) == nullptr)
					statementsOnlyForVariables.insert(il->Start());
			}
			if (read) {
				consume(il->Start(), readConsumed);
				addStatementWithResult(il->Start(), DartCall{ read->text }, read->value, *read->suggestedName);
			}
			continue;
		}
		if (SsaValue* calculated = order.CalculationResult(il)) {
			Consumed calculationConsumed;
			if (const auto calculation = order.IsWrittenWhereRead(il) ? std::nullopt : values.ObjectValue(calculated, calculationConsumed)) {
				consume(il->Start(), calculationConsumed);
				addStatementWithResult(il->Start(), DartCall{ calculation->text }, calculated, calculationName(code, il), calculation->precedence);
				if (il->Kind() != ILInstr::DoubleToInt)
					statementsOnlyForVariables.insert(il->Start());
			}
			continue;
		}
		if (il->Kind() == ILInstr::Compare) {
			Consumed checkConsumed;
			if (const auto check = values.NullCheckStatement(il, checkConsumed)) {
				consume(il->Start(), checkConsumed);
				callAt.emplace(il->Start(), DartCall{ check->text });
				if (check->suggestedName)
					values.AddNamedResult(check->value, il->Start(), *check->suggestedName);
			}
			continue;
		}
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* call = static_cast<CallInstr*>(il);
		Consumed callConsumed;
		if (allocatesClosure(call)) {
			SsaValue* closure = code.ResultOfCallAt(call->Start());
			if (const auto* method = code.MethodTornOffBy(call)) {
				if (const auto tearOff = order.IsUsedOnceInItsLoop(closure) ? std::nullopt : values.ObjectValue(closure, callConsumed))
					addCall(il->Start(), DartCall{ tearOff->text }, callConsumed, fromFirstLetter(method->Name()));
				continue;
			}
			if (const auto created = values.ObjectValue(closure, callConsumed); created && !callConsumed.capturingClosures.empty()) {
				const auto createdClosure = *callConsumed.capturingClosures.begin();
				if (values.NeedsVariable(closure, *const_cast<DartFnBase*>(createdClosure.closure)->AsFunction())) {
					callAt.emplace(il->Start(), DartCall{ created->text });
					consumed.capturingClosures.merge(callConsumed.capturingClosures);
					values.AddNamedClosure(closure, call->Start(), nameOfClosure.at(createdClosure));
				}
			}
			continue;
		}
		if (IsAwait(call)) {
			SsaValue* result = code.ResultOfCallAt(call->Start());
			if (SsaValue* awaited = values.CallResultOnlyAwaited(call)) {
				auto awaitedCall = callAt.extract(values.StatementAddr(awaited)).mapped();
				callConsumed.instructions = std::move(instructionsOfStatement.at(values.StatementAddr(awaited)));
				callConsumed.instructions.insert(values.StatementAddr(awaited));
				valuesReadByStatement[il->Start()] = valuesReadByStatement[values.StatementAddr(awaited)];
				consume(il->Start(), callConsumed);
				awaitedCall.text = "await " + awaitedCall.text;
				awaitedCall.createdType.reset();
				addStatementWithResult(il->Start(), std::move(awaitedCall), result, values.SuggestedName(awaited), kPrefixPrecedence);
			}
			else if (const auto future = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				consume(il->Start(), callConsumed);
				addStatementWithResult(il->Start(), DartCall{ "await " + operandText(*future, kPrefixPrecedence) }, result, "awaitedValue", kPrefixPrecedence);
			}
			continue;
		}
		if (IsThrow(call)) {
			if (const auto thrown = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				consume(il->Start(), callConsumed);
				callAt.emplace(il->Start(), DartCall{ "throw " + thrown->text });
			}
			continue;
		}
		if (IsRethrow(call)) {
			SsaValue* exception = code.ValueReadAt(call->Start(), A64::Register{ dart::kExceptionObjectReg });
			SsaValue* stackTrace = code.ValueReadAt(call->Start(), A64::Register{ dart::kStackTraceObjectReg });
			const auto catchBlock = code.Cfg().CatchBlockAround(code.BlockOf(call->Start()));
			const auto isCaught = [&](const SsaValue* value, int reg) { return catchBlock == value->block && value->kind == SsaValue::SetByRuntime && !value->var.slot && value->var.reg == reg; };
			if (isCaught(exception, dart::kExceptionObjectReg) && isCaught(stackTrace, dart::kStackTraceObjectReg)) {
				callAt.emplace(il->Start(), DartCall{ "rethrow" });
				continue;
			}
			const auto thrown = values.ObjectValue(exception, callConsumed);
			const auto trace = values.ObjectValue(stackTrace, callConsumed);
			if (thrown && trace) {
				consume(il->Start(), callConsumed);
				callAt.emplace(il->Start(), DartCall{ "Error.throwWithStackTrace(" + thrown->text + ", " + trace->text + ")" });
			}
			continue;
		}
		if (SsaValue* object = ConstructedObject(code, call); object != nullptr && !asmWriter.Shows(object->defAddr)) {
			if (const auto constructed = calls.GenerativeConstructorCall(call, object, callConsumed)) {
				callConsumed.instructions.insert(object->defAddr);
				consume(il->Start(), callConsumed);
				addStatementWithResult(il->Start(), *constructed, object, newObjectName(constructed->namedClass->Name()));
			}
			continue;
		}
		Consumed mapConsumed;
		auto map = MapLiteral(code, params, isRecovered, call, values.ObjectValueWriter(), names.WriterOfClassNames(), mapConsumed);
		if (!map && describesUnwritableValues) {
			const ValueWriter writeSsaName = [&](uint64_t addr, A64::Register reg, Consumed&) {
				SsaValue* value = code.ValueReadAt(addr, reg);
				return value != nullptr ? std::optional(literal(SsaName(value, params, isRecovered))) : std::nullopt;
			};
			mapConsumed = {};
			map = MapLiteral(code, params, isRecovered, call, writeSsaName, names.WriterOfClassNames(), mapConsumed);
		}
		if (map) {
			consume(il->Start(), mapConsumed);
			addStatementWithResult(il->Start(), DartCall{ *map }, code.ResultOfCallAt(call->Start()), newObjectName("Map"));
			continue;
		}
		if (auto direct = calls.DirectCall(call, callConsumed)) {
			if (asmWriter.MixesInAssembly())
				direct->call.text += direct->overriddenMethodComment;
			addCall(il->Start(), std::move(direct->call), callConsumed, direct->resultName, direct->precedence);
		}
	}
	const auto& il_insns = code.All();
	for (size_t i = 1; i < il_insns.size(); ++i)
		if (IsTrap(il_insns[i].get()) && callAt.contains(il_insns[i - 1]->Start()) && !asmWriter.Shows(il_insns[i - 1]->Start()))
			consumed.instructions.insert(il_insns[i]->Start());
}

std::optional<DartText> FunctionStatements::writeFieldStore(StoreFieldInstr* store, Consumed& storeConsumed) {
	const auto assignment = values.FieldStore(store, storeConsumed);
	if (!assignment)
		return std::nullopt;
	if (values.SetsOwnField(store)) {
		const auto& argNumbers = storeConsumed.argNumbers;
		const bool isParameter = argNumbers.size() == 1 && assignment->value == DartText(params.NameOfArg(*argNumbers.begin()));
		ownFieldStoreAt.insert_or_assign(store->Start(), OwnFieldStore{ (int32_t)store->offset + dart::kHeapObjectTag, *assignment, isParameter ? std::optional(*argNumbers.begin()) : std::nullopt });
	}
	return assignment->field + " = " + assignment->value;
}

void FunctionStatements::writeStores() {
	for (const auto& il : code.All()) {
		if (!code.IsReachable(il->Start()) || consumed.instructions.contains(il->Start()) || asmWriter.Shows(il->Start()))
			continue;
		Consumed storeConsumed;
		auto* fieldStore = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get()) : nullptr;
		auto* elementStore = il->Kind() == ILInstr::StoreArrayElement ? static_cast<StoreArrayElementInstr*>(il.get()) : nullptr;
		SsaValue* object = fieldStore != nullptr ? code.ValueReadAt(fieldStore->Start(), fieldStore->objReg) : nullptr;
		const bool isObjectShown = object != nullptr && asmWriter.Shows(object->defAddr);
		if (fieldStore != nullptr && !isObjectShown && code.StoreInBoxedDouble(object) == fieldStore)
			continue;
		const bool storesInContext = fieldStore != nullptr && contexts.IsContext(object) && !isObjectShown;
		if (const auto unsetFieldComment = fieldStore != nullptr && !storesInContext ? values.UnsetLateFieldComment(fieldStore, storeConsumed) : std::nullopt) {
			storeConsumed.instructions.insert(il->Start());
			consume(il->Start(), storeConsumed);
			if (*unsetFieldComment == DartText())
				storesWithoutStatement.insert(il->Start());
			else
				unsetFieldCommentAt.emplace(il->Start(), *unsetFieldComment);
			continue;
		}
		auto store = storesInContext && contexts.StoresParentOrThis(fieldStore) ? DartText()
			: storesInContext ? values.CapturedVariableStore(fieldStore, storeConsumed)
			: fieldStore != nullptr && arguments.StoresOwnTypeArgumentsInClosure(fieldStore, storeConsumed) ? DartText()
			: fieldStore != nullptr ? writeFieldStore(fieldStore, storeConsumed)
			: elementStore != nullptr ? values.CreatedListStore(elementStore, storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? values.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il.get()), storeConsumed)
			: il->Kind() == ILInstr::StoreArrayElement && static_cast<StoreArrayElementInstr*>(il.get())->arrayOp.arrType != ArrayOp::Unknown
				&& static_cast<StoreArrayElementInstr*>(il.get())->arrayOp.arrType != ArrayOp::String
				? values.ArrayStore(static_cast<StoreArrayElementInstr*>(il.get()), storeConsumed)
			: values.VariableDeclarations(il.get());
		if (describesUnwritableValues && (!store || *store == DartText()))
			store = fieldStore != nullptr ? writeFieldStore(fieldStore, storeConsumed)
				: elementStore != nullptr ? values.ArrayStore(elementStore, storeConsumed)
				: std::nullopt;
		if (!store)
			continue;
		if (const auto variable = fieldStore != nullptr && !storesInContext ? contexts.VariableAt(fieldStore) : std::nullopt)
			*store += " /* variable `" + variable->name + "` */";
		consume(il->Start(), storeConsumed);
		if (*store == DartText()) {
			consumed.instructions.insert(il->Start());
			storesWithoutStatement.insert(il->Start());
		}
		else
			storeAt.emplace(il->Start(), *store);
	}
}

void FunctionStatements::DeclareResults() {
	for (SsaValue* result : consumed.results) {
		auto& call = callAt.at(values.StatementAddr(result));
		call.resultVariable = values.ResultVariable(result);
		call.timesResultRead = values.TimesRead(result);
	}
	std::erase_if(callAt, [&](const auto& entry) { return statementsOnlyForVariables.contains(entry.first) && !entry.second.resultVariable; });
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
		consumed.aliasedClasses.merge(valueConsumed.aliasedClasses);
		consumed.staticFields.merge(valueConsumed.staticFields);
	}
	DeclareResults();
	for (const auto& [addr, call] : callAt) {
		const auto text = textOf(call.text);
		comments.insert_or_assign(addr, call.resultVariable == text ? text : textOf(withResultVariable(call)));
	}
	for (const auto* statementAt : { &storeAt, &unsetFieldCommentAt })
		for (const auto& [addr, statement] : *statementAt)
			comments.insert_or_assign(addr, textOf(statement));
	return comments;
}

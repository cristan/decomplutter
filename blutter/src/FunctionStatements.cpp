#include "pch.h"
#include "FunctionStatements.h"
#include "DartFunction.h"
#include "DecompilationContext.h"
#include "FunctionCfg.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "TypeArguments.h"
#include "Yield.h"
#include "il.h"
#include <sstream>
#include <utility>

static std::string calculationName(const FunctionInstructions& code, const ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::CallMathFunction: return callResultName(static_cast<const CallMathFunctionInstr*>(il)->function.name);
	case ILInstr::ToInt: return callResultName(static_cast<const ToIntInstr*>(il)->method);
	case ILInstr::BinaryDoubleOp: return callResultName(std::string(1, static_cast<const BinaryDoubleOpInstr*>(il)->op));
	default: return VariableNameForIntCalculation(code, il);
	}
}

static std::vector<LateFinalAssignment> lateFinalAssignmentsToWrite(const FunctionInstructions& code, const ShownAssembly& shownAssembly) {
	auto assignments = FindLateFinalAssignments(code);
	const auto isShown = [&](uint64_t addr) { return shownAssembly.addrs.contains(addr); };
	std::erase_if(assignments, [&](const LateFinalAssignment& assignment) { return isShown(assignment.store->Start()) || std::ranges::any_of(assignment.checkAddrs, isShown); });
	return assignments;
}

FunctionStatements::FunctionStatements(const FunctionInstructions& code, const DecompilationContext& decompilationContext, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, const Operations& operations, const ShownAssembly& shownAssembly, bool describesUnwritableValues, CapturedVariableDeclarations capturedVariableDeclarations)
	: code(code), nameOfClosure(nameOfClosure), contexts(contexts), names(names), operations(operations), describesUnwritableValues(describesUnwritableValues),
	lateFinalAssignments(describesUnwritableValues ? std::vector<LateFinalAssignment>{} : lateFinalAssignmentsToWrite(code, shownAssembly)), deferredLibraryChecks(FindDeferredLibraryChecks(code)), order(code, operations, contexts, shownAssembly, !describesUnwritableValues && shownAssembly.addrs.empty()), nullChecks(code, order),
	values(code, decompilationContext, contexts, names, nameOfClosure, operations, order, nullChecks, shownAssembly, describesUnwritableValues), stores(code, contexts, names, values, capturedVariableDeclarations),
	arguments(code, decompilationContext, contexts, names, values), calls(code, decompilationContext, contexts, names, order, values, arguments, deferredLibraryChecks),
	asmWriter(code, values, contexts, shownAssembly) {
	if (code.Cfg().IsIrreducible())
		return;
	writeCalls();
	writeDeferredLibraryChecks();
	writeStores();
	consumeTrapsAfterCalls();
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
		if (consumed.instructions.contains(il->Start()) || std::ranges::count(lateFinalAssignments, il, &LateFinalAssignment::errorCall) != 0 || std::ranges::count(deferredLibraryChecks, il, &DeferredLibraryCheck::call) != 0)
			continue;
		if (const auto* operation = operations.WrittenAt(il->Start())) {
			Consumed operationConsumed;
			const auto operationNames = calls.NamesUsedAt(operation->InstructionAddrs());
			if (auto written = operation->Write(values.ObjectValueWriter(), operationNames.WriterOfClassNames(), operationConsumed)) {
				// Dart doesn't allow a type from a deferred import in a declaration.
				if (operationNames.UsesDeferredImport())
					written->createdType.reset();
				if (asmWriter.MixesInAssembly())
					written->text += operation->OmissionComment();
				if (operation->Result() == nullptr) {
					operationConsumed.instructions.insert(operation->InstructionAddrs().begin(), operation->InstructionAddrs().end());
					consume(il->Start(), operationConsumed);
					const auto& loops = code.Cfg().AwaitForLoops();
					if (const auto loop = std::ranges::find(loops, il->Start(), &AwaitForLoop::streamStoreAddr); loop != loops.end())
						values.AddNamedResult(code.Reaching().defOf.lower_bound({ loop->eventLoadAddr, 0 })->second, il->Start(), operation->SuggestedName(), written->createdType);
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
		if (const auto* operation = operations.Containing(il->Start()); operation != nullptr && (il->Kind() == ILInstr::Call || il->Kind() == ILInstr::GdtCall) && operation->StatementAddr() > il->Start())
			continue;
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
				if (il->Kind() != ILInstr::ToInt)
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
			const auto created = values.ObjectValue(closure, callConsumed);
			if (!created)
				continue;
			const bool isUnread = code.Function().HasOnlyReturnsWithoutValue() && order.TimesRead(closure) == 0;
			const auto createdClosure = callConsumed.capturingClosures.begin();
			const auto* function = createdClosure != callConsumed.capturingClosures.end() ? const_cast<DartFnBase*>(createdClosure->closure)->AsFunction() : nullptr;
			if (function != nullptr && (isUnread ? !isAnonymous(*function) : values.NeedsVariable(closure, *function))) {
				callAt.emplace(il->Start(), DartCall{ created->text });
				consume(il->Start(), callConsumed);
				values.AddNamedClosure(closure, call->Start(), nameOfClosure.at(*createdClosure));
				if (!isAnonymous(*function))
					consumed.results.insert(closure);
			}
			else if (isUnread)
				addCall(il->Start(), DartCall{ created->text }, callConsumed, "closure");
			continue;
		}
		if (IsInitAsyncCall(call)) {
			if (const auto returned = ReturnTypeSetUpByInitAsyncCall(code, contexts, call)) {
				consumed.instructions.insert(returned->instructionAddrs.begin(), returned->instructionAddrs.end());
				addrsNeedingNoStatement.insert(returned->instructionAddrs.begin(), returned->instructionAddrs.end());
			}
			continue;
		}
		if (StartsGenerator(code, call)) {
			consumed.instructions.insert(call->Start());
			addrsNeedingNoStatement.insert(call->Start());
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
		if (calls.IsImplicitSuperConstructorCallOnThis(call, callConsumed)) {
			callConsumed.instructions.insert(call->Start());
			consumed.merge(callConsumed);
			addrsNeedingNoStatement.insert(callConsumed.instructions.begin(), callConsumed.instructions.end());
			continue;
		}
		if (const auto creationAddr = objectCreationMaking(call)) {
			callAt.at(*creationAddr).text += calls.MovedArgumentsComment(call);
			callConsumed.instructions.insert(call->Start());
			consume(*creationAddr, callConsumed);
			continue;
		}
		Consumed mapConsumed;
		auto map = MapLiteral(code, call, contexts, values.ObjectValueWriter(), names.WriterOfClassNames(), mapConsumed);
		if (!map && describesUnwritableValues) {
			const ValueWriter writeSsaName = [&](uint64_t addr, A64::Register reg, Consumed&) {
				SsaValue* value = code.ValueReadAt(addr, reg);
				return value != nullptr ? std::optional(literal(SsaName(value, code.AnalyzedData()))) : std::nullopt;
			};
			mapConsumed = {};
			map = MapLiteral(code, call, contexts, writeSsaName, names.WriterOfClassNames(), mapConsumed);
		}
		if (map) {
			consume(il->Start(), mapConsumed);
			addStatementWithResult(il->Start(), DartCall{ *map }, code.ResultOfCallAt(call->Start()), newObjectName("Map"));
			continue;
		}
		writeDirectCall(call);
	}
}

void FunctionStatements::writeDeferredLibraryChecks() {
	for (const auto& check : deferredLibraryChecks) {
		if (asmWriter.Shows(check.call->Start()))
			continue;
		if (!consumed.instructions.contains(check.call->Start())) {
			writeDirectCall(check.call);
			continue;
		}
		Consumed prefixConsumed;
		arguments.StackObject(check.call, 0, prefixConsumed);
		consumed.merge(prefixConsumed);
		addrsNeedingNoStatement.insert(check.call->Start());
	}
}

void FunctionStatements::consumeTrapsAfterCalls() {
	const auto& il_insns = code.All();
	for (size_t i = 1; i < il_insns.size(); ++i)
		if (IsTrap(il_insns[i]) && callAt.contains(il_insns[i - 1]->Start()) && !asmWriter.Shows(il_insns[i - 1]->Start()))
			consumed.instructions.insert(il_insns[i]->Start());
}

std::optional<uint64_t> FunctionStatements::objectCreationMaking(CallInstr* call) {
	if (call->GetFunction() == nullptr || call->GetFunction()->IsStub() || !calls.IsImplicitSuperConstructorCall(call))
		return std::nullopt;
	const auto* creation = operations.Containing(code.FirstArgument(call)->defAddr);
	return creation != nullptr && callAt.contains(creation->StatementAddr()) && !code.AnyInstructionBetween(creation->StatementAddr(), call->Start(), callsOrStoresField)
		? std::optional(creation->StatementAddr()) : std::nullopt;
}

void FunctionStatements::writeDirectCall(CallInstr* call) {
	Consumed callConsumed;
	if (auto direct = calls.DirectCall(call, callConsumed)) {
		if (asmWriter.MixesInAssembly())
			direct->call.text += direct->overriddenMethodComment;
		addCall(call->Start(), std::move(direct->call), callConsumed, direct->resultName, direct->precedence);
	}
}

std::optional<DartText> FunctionStatements::writeFieldStore(StoreFieldInstr* store, Consumed& storeConsumed) {
	const auto assignment = stores.FieldStore(store, storeConsumed);
	if (!assignment)
		return std::nullopt;
	if (stores.SetsOwnField(store)) {
		const auto& argNumbers = storeConsumed.argNumbers;
		const bool isParameter = argNumbers.size() == 1 && assignment->value == DartText(code.Params().NameOfArg(*argNumbers.begin()));
		ownFieldStoreAt.insert_or_assign(store->Start(), OwnFieldStore{ (int32_t)store->offset + dart::kHeapObjectTag, *assignment, isParameter ? std::optional(*argNumbers.begin()) : std::nullopt });
	}
	return assignment->field + " = " + assignment->value;
}

void FunctionStatements::writeStores() {
	for (const auto& il : code.All()) {
		if (!code.IsReachable(il->Start()) || consumed.instructions.contains(il->Start()) || asmWriter.Shows(il->Start()))
			continue;
		Consumed storeConsumed;
		auto* fieldStore = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il) : nullptr;
		auto* elementStore = il->Kind() == ILInstr::StoreArrayElement ? static_cast<StoreArrayElementInstr*>(il) : nullptr;
		SsaValue* object = fieldStore != nullptr ? code.ValueReadAt(fieldStore->Start(), fieldStore->objReg) : nullptr;
		if (object != nullptr && !asmWriter.Shows(object->defAddr) && code.StoreInBoxedDouble(object) == fieldStore) {
			if (code.IsUnreadBoxedDouble(object))
				consumed.instructions.insert({ object->defAddr, fieldStore->Start() });
			continue;
		}
		const bool storesInContext = fieldStore != nullptr && contexts.IsContext(object);
		if (const auto unsetFieldComment = fieldStore != nullptr ? stores.UnsetLateFieldComment(fieldStore, storeConsumed) : std::nullopt) {
			storeConsumed.instructions.insert(il->Start());
			consume(il->Start(), storeConsumed);
			if (*unsetFieldComment == DartText())
				addrsNeedingNoStatement.insert(il->Start());
			else
				unsetFieldCommentAt.emplace(il->Start(), *unsetFieldComment);
			continue;
		}
		auto store = storesInContext && contexts.StoresParentOrThis(fieldStore) ? DartText()
			: storesInContext ? stores.CapturedVariableStore(fieldStore, storeConsumed)
			: fieldStore != nullptr && arguments.StoresOwnTypeArgumentsInClosure(fieldStore, storeConsumed) ? DartText()
			: fieldStore != nullptr ? writeFieldStore(fieldStore, storeConsumed)
			: elementStore != nullptr ? stores.CreatedListStore(elementStore, storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? stores.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il), storeConsumed)
			: stores.VariablesStartingAsNull(il);
		if (describesUnwritableValues && (!store || *store == DartText()))
			store = fieldStore != nullptr ? writeFieldStore(fieldStore, storeConsumed)
				: elementStore != nullptr ? stores.ArrayStore(elementStore, storeConsumed)
				: std::nullopt;
		const auto lateFinalAssignment = std::ranges::find(lateFinalAssignments, il, &LateFinalAssignment::store);
		if (!store) {
			if (lateFinalAssignment != lateFinalAssignments.end())
				writeDirectCall(static_cast<CallInstr*>(lateFinalAssignment->errorCall));
			continue;
		}
		if (lateFinalAssignment != lateFinalAssignments.end()) {
			storeConsumed.instructions.insert(lateFinalAssignment->checkAddrs.begin(), lateFinalAssignment->checkAddrs.end());
			*store += stores.LateFinalComment(*lateFinalAssignment);
		}
		consume(il->Start(), storeConsumed);
		if (*store == DartText()) {
			consumed.instructions.insert(il->Start());
			addrsNeedingNoStatement.insert(il->Start());
		}
		else
			storeAt.emplace(il->Start(), *store);
	}
}

ILInstr* FunctionStatements::LateFinalStoreCheckedBy(const ILInstr* il) const {
	const auto assignment = std::ranges::find_if(lateFinalAssignments, [&](const LateFinalAssignment& assignment) { return assignment.checkAddrs.contains(il->Start()); });
	return assignment != lateFinalAssignments.end() ? assignment->store : nullptr;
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
		const auto value = values.ComputedValue(il, valueConsumed);
		const bool isCalculation = il->Kind() == ILInstr::BinaryOp || il->Kind() == ILInstr::UnaryOp;
		if (!value || (isCalculation && valueConsumed.instructions.empty() && valueConsumed.results.empty()))
			continue;
		comments.emplace(il->Start(), textOf(value->text));
		consumed.results.merge(valueConsumed.results);
		consumed.aliasedClasses.merge(valueConsumed.aliasedClasses);
		consumed.staticFields.merge(valueConsumed.staticFields);
		consumed.privateFunctionsOfOtherLibraries.merge(valueConsumed.privateFunctionsOfOtherLibraries);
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

#include "pch.h"
#include "DartDumper.h"
#include "BoxedDoubles.h"
#include "ClassFields.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartLiterals.h"
#include "DartSignature.h"
#include "DartThreadInfo.h"
#include "DecompilationContext.h"
#include "DispatchedMembers.h"
#include "FieldTypes.h"
#include "CodeAnalyzer.h"
#include "FunctionAnalysis.h"
#include "FunctionAssembly.h"
#include "FunctionCode.h"
#include "FunctionContexts.h"
#include "DartEmitter.h"
#include "FunctionStatements.h"
#include "LostTypes.h"
#include "MixedBody.h"
#include "Operation.h"
#include "ParameterNames.h"
#include "ProcessResults.h"
#include "StackParams.h"
#include "TypeArguments.h"
#include "UnboxedInts.h"
#include "il.h"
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
			if (auto* fn = static_cast<CallInstr*>(il)->GetFunction(); fn != nullptr && !fn->IsStub() && fn->AsFunction()->HasFunctionObject()) {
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
	const std::unordered_map<const DartFnBase*, std::string>& nameOfFirstCreation, FunctionContexts& contexts)
{
	std::map<CreatedClosure, Captures> capturesOfClosure;
	for (const auto& il : code.All())
		if (const auto closure = code.ClosureCreatedBy(il))
			capturesOfClosure.try_emplace(*closure, contexts.CapturesIn(code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg })));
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

FunctionContexts DartDumper::contextsOf(const FunctionInstructions& code, const Captures& captures, DecompilationContext& context)
{
	return FunctionContexts(code, captures, namesInClosures(&code.Function(), context),
		[&](const DartFnBase* closure) { return contextWrites(closure, context); });
}

// Returns what the closure and the closures it creates store to contexts, which is unknown for code of the SDK or Flutter.
ContextWrites DartDumper::contextWrites(const DartFnBase* closure, DecompilationContext& context)
{
	const auto [known, isNew] = context.contextWritesOfClosure.emplace(closure, ContextWrites{ .createsUnknownClosure = true });
	auto& writes = known->second;
	if (!isNew || closure == nullptr || closure->IsStub())
		return writes;
	if (auto* dartFn = const_cast<DartFnBase*>(closure)->AsFunction(); dartFn->GetAnalyzedData() != nullptr)
		writes = contextsOf(FunctionAnalysis(*dartFn->GetAnalyzedData(), context).code, {}, context).Writes();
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

FunctionCode DartDumper::functionCode(FunctionCode result, DecompilationContext& context, const std::function<std::optional<FunctionDeclaration>(DartFunction&, const SignatureClues&)>& declarationOf,
	const Captures& captures, std::vector<DartFunction*> enclosing, bool hidesImpliedCode)
{
	auto* dartFn = result.dartFn;
	SignatureClues clues{ .closureName = result.name };
	clues.isOfSuperclass = dartFn->IsGenerativeConstructor() && std::ranges::any_of(app.classes, [&](const DartClass* dartCls) { return dartCls != nullptr && dartCls->ExtendedClass() == &dartFn->Class(); });
	// use as app is loaded at zero
	if (dartFn->GetAnalyzedData() != nullptr) {
		const auto& machineInstrs = dartFn->GetAnalyzedData()->machineInstrs;
		auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context, hidesImpliedCode);
		const auto& code = analysis.code;
		clues.parameterCountFromCallers = analysis.stackParameters.countFromCallers;
		clues.typeArgumentCountFromCallers = context.TypeArgumentCountFromCallers(*dartFn);
		clues.defaultTypeArguments = DefaultTypeArguments(code);
		clues.parameterTypesFromCallers = typeByArgNumber(*dartFn, context.inferredTypes);
		const auto& library = dartFn->Class().Library();
		const bool isInFileOfItsLibrary = enclosing.empty() || &enclosing.front()->Class().Library() == &library;
		const DartLibrary* libraryOfPrivateNames = isInFileOfItsLibrary ? &library : nullptr;
		const DartClass& classWrittenIn = enclosing.empty() ? dartFn->Class() : enclosing.front()->Class();
		const DartNames names(code.Params(), classWrittenIn, libraryOfPrivateNames, context.isObfuscated);
		const ConstantWriter writeConstant = [&](const VarValue& constant, const ClassNameWriter& writeClassName, Consumed& consumed) { return ConstantExpression(constant, app, context.fieldsConstructorOfClassId, { writeClassName }, consumed); };
		clues.defaultValueSuffixes = defaultValueSuffixesOf(code.Params(), [&](const DartClass& dartCls) { return names.IsNameable(dartCls); }, writeConstant);
		auto contexts = contextsOf(code, captures, context);
		if (const auto closuresInside = context.closures.find(dartFn); closuresInside != context.closures.end()) {
			enclosing.push_back(dartFn);
			for (const auto& [closure, capturesInside] : closuresToWrite(code, closuresInside->second, context.closureNamesOfFunction[dartFn], contexts))
				if (std::ranges::find(enclosing, closure.dartFn) == enclosing.end())
					result.closures.push_back(functionCode(closure, context, declarationOf, capturesInside, enclosing));
				else if (std::ranges::none_of(code.All(), [&](const auto& il) { const auto created = code.ClosureCreatedBy(il); return created && created->closure == closure.dartFn && code.CapturesContext(il); }))
					result.closures.push_back(closure);
		}
		const auto nameOfClosure = result.NameOfClosure();
		clues.namedArgNumbers = contexts.CapturedArgNumbers();
		const auto operations = analysis.cfg.IsIrreducible() ? Operations()
			: FindOperations(code, context.fieldsConstructorOfClassId, contexts);
		const auto functionStatements = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly, bool describesUnwritableValues) {
			return FunctionStatements(code, context, contexts, names, nameOfClosure, writtenOperations, shownAssembly, describesUnwritableValues, result.declarationsAboveClosures.empty() ? CapturedVariableDeclarations::InBody : CapturedVariableDeclarations::AboveClosures);
		};
		const ShownAssembly noAssembly;
		auto statements = functionStatements(operations, noAssembly, false);
		if (analysis.cfg.IsIrreducible())
			result.stats.outcomes.push_back(EmitterOutcome::RejectIrreducible);
		else {
			result.decompiledBody = EmitFunctionDart(code, operations, statements, result.stats);
			result.addrsOfFunctionsToAdd = statements.ConsumedByStatements().addrsOfFunctionsToAdd;
			result.privateFunctionsOfOtherLibraries = statements.ConsumedByStatements().privateFunctionsOfOtherLibraries;
			result.lostMethods = statements.ConsumedByStatements().lostMethods;
			result.calledMembers = MembersCalledOnTypes(code, contexts, statements.Values().Types(), context);
			result.fieldsReadOnTypes = FieldsReadOnTypes(code, statements.Values().Types(), context);
		}
		if (!result.decompiledBody && declarationOf(*dartFn, clues))
			result.declarationsAboveClosures = contexts.DeclarationsOfNewVariables();
		result.fieldsConstructorCalls = operations.FieldsConstructorCalls();
		std::ranges::copy(statements.Calls().FieldsConstructorCalls(), std::back_inserter(result.fieldsConstructorCalls));
		result.classesWithInlinedConstructor = ClassesWithInlinedConstructor(code, contexts);
		result.fieldsOfThis = contexts.FieldsOfThis();
		if (result.decompiledBody) {
			clues.namedArgNumbers.insert(result.decompiledBody->argNumbers.begin(), result.decompiledBody->argNumbers.end());
			if (const auto& fields = result.decompiledBody->fieldsOfConstructor; fields && !fields->parameters.empty()) {
				for (const auto& parameter : fields->parameters)
					clues.fieldParameters.emplace(parameter.argNumber, parameter.text);
			}
		}
		for (const auto& il : code.All())
			if (il->Kind() == ILInstr::GdtCall)
				if (const auto* call = static_cast<const GdtCallInstr*>(il); context.sdkMemberAtOffset.contains(call->Offset()) || statements.Values().Types().MembersCalledBy(call).size() != 1)
					result.offsetsOfUnknownMethods.insert(call->Offset());
		const FunctionAssembly assembly(code, statements.Values().Types(), contexts, [&](const AsmText& asmText) { return annotationOf(asmText); });
		const bool isFinished = result.decompiledBody && std::ranges::none_of(result.decompiledBody->statements, &DartText::HasUnknownArguments);
		const auto writeMixedBody = [&] {
			const auto statementsShowing = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly) { return functionStatements(writtenOperations, shownAssembly, false); };
			Consumed consumedByComments;
			const auto mixedBody = MixedBody(code, operations, [&](ILInstr* il) { return assembly.TextOf(il); }, statementsShowing, consumedByComments);
			if (!mixedBody)
				return;
			clues.namedArgNumbers.merge(consumedByComments.argNumbers);
			result.classesAliasedInComments = consumedByComments.aliasedClasses;
			result.staticFieldsInComments = consumedByComments.staticFields;
			result.addrsOfFunctionsToAdd.merge(consumedByComments.addrsOfFunctionsToAdd);
			result.privateFunctionsOfOtherLibraries.merge(consumedByComments.privateFunctionsOfOtherLibraries);
			result.lostMethods.merge(consumedByComments.lostMethods);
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
		clues.inferredType = inferredReturnType(code, contexts, machineInstrs, context.inferredTypes, *app.TypeDb());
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

		if (!analysis.cfg.AwaitForLoops().empty() || !analysis.cfg.Yields().empty())
			return functionCode({ .dartFn = dartFn, .creationNumber = result.creationNumber, .name = result.name }, context, declarationOf, captures, std::move(enclosing), false);
		std::unordered_map<uint64_t, std::string> comments;
		if (!analysis.cfg.IsIrreducible()) {
			auto statements = functionStatements(operations, noAssembly, true);
			comments = statements.AssemblyComments();
			result.classesAliasedInComments = statements.ConsumedByStatements().aliasedClasses;
			result.staticFieldsInComments = statements.ConsumedByStatements().staticFields;
			result.addrsOfFunctionsToAdd.merge(statements.ConsumedByStatements().addrsOfFunctionsToAdd);
			result.privateFunctionsOfOtherLibraries.merge(statements.ConsumedByStatements().privateFunctionsOfOtherLibraries);
			result.lostMethods.merge(statements.ConsumedByStatements().lostMethods);
		}
		result.asmComments = assembly.Listing(analysis.cfg, analysis.ssa, comments, context.anchorsByAddress);
	}
	return result;
}

std::unordered_map<const DartFunction*, FunctionCode> DartDumper::codeWrittenByProcesses(const std::vector<DartFunction*>& functions, DecompilationContext& context,
	const std::function<std::optional<FunctionDeclaration>(DartFunction&, const SignatureClues&)>& declarationOf)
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

void DartDumper::rewriteCallersOfLostMethods(const std::vector<DartFunction*>& functions, std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DecompilationContext& context,
	const std::function<std::optional<FunctionDeclaration>(DartFunction&, const SignatureClues&)>& declarationOf)
{
	const std::function<void(const FunctionCode&)> addLostMethods = [&](const FunctionCode& code) {
		for (const auto& [functionWithItsCode, receiverClass] : code.lostMethods)
			functionWithItsCode->AddClassWithLostMethod(*receiverClass);
		std::ranges::for_each(code.closures, addLostMethods);
	};
	std::ranges::for_each(codeOfFunction | std::views::values, addLostMethods);
	const auto mayBeCallOfLostMethod = [](const auto& il) {
		const auto* callee = calledFunction(il.get());
		return callee != nullptr && !callee->ClassesWithLostMethod().empty();
	};
	const std::function<bool(const FunctionCode&)> mayContainCallOfLostMethod = [&](const FunctionCode& code) {
		const auto* analyzed = code.dartFn->GetAnalyzedData();
		return (analyzed != nullptr && std::ranges::any_of(analyzed->il_insns, mayBeCallOfLostMethod)) || std::ranges::any_of(code.closures, mayContainCallOfLostMethod);
	};
	std::vector<DartFunction*> callers;
	std::ranges::copy_if(functions, std::back_inserter(callers), [&](const DartFunction* dartFn) { return mayContainCallOfLostMethod(codeOfFunction.at(dartFn)); });
	for (auto& [caller, code] : codeWrittenByProcesses(callers, context, declarationOf))
		codeOfFunction.at(caller) = std::move(code);
}

DecompilationContext DartDumper::decompilationContext(bool isObfuscated, const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures,
	const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure)
{
	DecompilationContext context{ .isObfuscated = isObfuscated, .closures = closures, .enumValueNames = enumValueNames(), .dispatchedMembers = DispatchedMembers(app) };
	for (const auto& [entryAddr, dartFn] : app.functions) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto anchors = recoveredFunctionAnchors(dartFn->GetAnalyzedData()->il_insns);
		if (!anchors.empty())
			context.anchorsByAddress.emplace(entryAddr, std::move(anchors));
	}
	context.unboxedRecordReturns = unboxedRecordReturns();
	findResultRegisters();
	context.argumentsOfDispatchCall = findRegisterParametersFromCalls();
	context.argumentCountsOfFunction = argumentCountsFromCallers();
	for (auto* dartFn : app.AllFunctions())
		if (!dartFn->HasFunctionObject() && dartFn->GetAnalyzedData() != nullptr && onlyReturnsTearOffOfArgument(dartFn->GetAnalyzedData()->il_insns)) {
			auto& argumentsOnStack = context.argumentCountsOfFunction[dartFn].onStack;
			if (!argumentsOnStack)
				argumentsOnStack = 1;
		}
	for (auto* dartFn : app.AllFunctions()) {
		if (dartFn->GetAnalyzedData() == nullptr || context.argumentCountsOfFunction[dartFn].onStack || stackParameterCountFromReads(dartFn->GetAnalyzedData()->il_insns) == 0)
			continue;
		if (const auto inherited = overriddenSignature(*dartFn, app, isObfuscated))
			context.argumentCountsOfFunction[dartFn].onStack = 1 + (int)inherited->parameters.size() - dartFn->ArgumentsFromCallers().CountBeforeStack();
	}
	context.fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	for (const auto& [dartFn, closuresInside] : closures)
		context.closureNamesOfFunction.emplace(dartFn, namesOfClosures(closuresInside, numberedNameOfClosure));

	numberAndNameParameters(app, context);
	UnboxedIntArguments unboxedIntArguments(app, context);
	FieldAndArgumentTypes fieldAndArgumentTypes(app);
	BoxedDoubles boxedDoubles(app);
	LostTypes lostTypes(app);
	for (auto* dartFn : app.AllFunctions())
		if (auto* analyzed = dartFn->GetAnalyzedData()) {
			const FunctionAnalysis analysis(*analyzed, context);
			unboxedIntArguments.AddFunction(analysis.code);
			fieldAndArgumentTypes.AddFunction(*dartFn, analysis.code);
			boxedDoubles.AddFunction(*dartFn, analysis.code);
			lostTypes.AddFunction(analysis.code, analyzed->machineInstrs);
		}
	CodeAnalyzer calleeAnalyzer(app);
	unboxedIntArguments.AddParametersOfCalleesPassedEvenNumbers(calleeAnalyzer);
	unboxedIntArguments.AddEvidenceWherePassedOn();
	fieldAndArgumentTypes.RecordTypesOfCallResults();
	boxedDoubles.RecordParametersAndResults();
	context.inferredTypes = lostTypes.Infer(context.isObfuscated);
	const auto* doubleClass = app.GetClass(dart::Type::Handle(dart::Type::Double()).type_class_id());
	for (auto* dartFn : app.AllFunctions())
		for (const auto& [argNumber, type] : typeByArgNumber(*dartFn, context.inferredTypes))
			if (type.text == "double")
				dartFn->GetAnalyzedData()->params.classOfArg.emplace(argNumber, doubleClass);
	findWhetherReturnedIntsAreUnboxed(app, context);
	for (auto* dartFn : app.AllFunctions())
		interpretLeftShiftsByOne(*dartFn, context);
	return context;
}
#endif

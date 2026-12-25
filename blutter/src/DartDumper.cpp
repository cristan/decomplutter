#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartImports.h"
#include "DartSignature.h"
#include "DartThreadInfo.h"
#include "DispatchedMembers.h"
#include "CallArguments.h"
#include "CodeAnalyzer.h"
#include "FunctionCfg.h"
#include "FunctionCode.h"
#include "Ssa.h"
#include "DartLiterals.h"
#include "DartEmitter.h"
#include "CapturedThis.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "MixedBody.h"
#include "Operation.h"
#include "ProcessResults.h"
#include "UnwrittenCode.h"
#include "il.h"
#include "Util.h"
#include "VarValue.h"
#include "DartApp.h"
#include <fstream>
#include <sstream>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <optional>
#include <functional>
#include <filesystem>
#include <cctype>
#include <vm/version.h>

// TODO: move arm64 specific code to *_arm64 file

static std::string toLower(std::string text)
{
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return std::tolower(ch); });
	return text;
}

static std::string casePattern(const std::string& text)
{
	std::string pattern;
	for (unsigned char ch : text) {
		if (std::isupper(ch))
			pattern.push_back('U');
		else if (std::islower(ch))
			pattern.push_back('l');
	}
	return pattern;
}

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

std::string dedentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += line.substr(2) + "\n";
	return result;
}

// Returns a function's assembly as Dart comments, indented two less.
std::string asmComments(const std::string& asmBody)
{
	// Dart ends a comment at a carriage return, and the assembly shows some string literals with raw ones.
	auto comments = dedentedByTwo(asmBody);
	for (auto pos = comments.find('\r'); pos != std::string::npos; pos = comments.find('\r', pos))
		comments.replace(pos, 1, "\\r");
	return comments;
}

DartFunctionSource dartFunctionSource(const DartCode& signature, const DartFunction& dartFn,
	const std::optional<DecompiledBody>& decompiledBody, const std::string& asmBody, bool callsInitAsync, const std::set<std::string>& newVariables)
{
	const auto commentedAsm = asmComments(asmBody);
	DartText statements;
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			statements += statement.IndentedByTwo();
	// Dart with calls whose arguments it can't write keeps the assembly, which shows those arguments.
	const auto body = !decompiledBody ? DartText(std::format("{}  {}\n", commentedAsm, UnimplementedStatement(dartFn.Address())))
		: HasUnknownArguments(statements) ? commentedAsm + statements
		: statements;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isFieldInitializer = !func.IsNull() && func.kind() == dart::UntaggedFunction::kFieldInitializer;
	const auto fieldComment = isFieldInitializer ? dartFieldComment(dart::Field::Handle(func.accessor_field())) : "";
	const auto opening = isFieldInitializer ? "= (() { // " + fieldComment : "{";
	const auto marker = func.IsNull() ? (callsInitAsync ? " async" : "") : func.IsAsyncFunction() ? " async" : func.IsAsyncGenerator() ? " async*" : func.IsSyncGenerator() ? " sync*" : "";
	auto namedClasses = signature.namedClasses;
	if (decompiledBody) {
		namedClasses.insert(decompiledBody->namedClasses.begin(), decompiledBody->namedClasses.end());
		namedClasses.insert(decompiledBody->aliasedClasses.begin(), decompiledBody->aliasedClasses.end());
	}
	const auto sizeAndAddress = std::format("\n// {:#x} bytes at {:#x}\n", dartFn.PayloadSize(), dartFn.Address());
	std::optional<DartText> declarationWithValue;
	if (isFieldInitializer && decompiledBody && !HasUnknownArguments(statements) && decompiledBody->statements.size() == 1)
		if (const auto value = decompiledBody->statements[0].WithoutPrefix("return "))
			declarationWithValue = sizeAndAddress + signature.text + " = " + *value + " // " + fieldComment + "\n";
	std::string declarations;
	if (!decompiledBody)
		for (const auto& name : newVariables)
			declarations += std::format("  dynamic {};\n", name);
	return { std::format("{}{}{} {}\n{}", sizeAndAddress, signature.text, marker, opening, declarations),
		body + (isFieldInitializer ? "})();\n" : "}\n"), namedClasses,
		decompiledBody ? decompiledBody->namedFunctions : std::set<DartFunction*>(),
		decompiledBody ? decompiledBody->namedTopLevelVariables : std::set<const DartField*>(),
		decompiledBody && decompiledBody->usesMathLibrary,
		decompiledBody ? decompiledBody->capturingClosures : std::set<const DartFnBase*>(), std::move(declarationWithValue) };
}

// Returns the comment block of a function without Dart: its size and address, its head, then its assembly,
// such as `// const get _ canClose(/* No info */)` for the getter of the markdown package's SimpleDelimiter.canClose.
std::string commentedFunction(const DartFunction& dartFn, const std::string& asmBody)
{
	std::ostringstream head;
	dartFn.PrintHead(head);
	return std::format("\n// {:#x} bytes at {:#x}\n// {}\n{}", dartFn.PayloadSize(), dartFn.Address(), head.str(), dedentedByTwo(asmComments(asmBody)));
}

// What to write of a class, enum or extension to its library's Dart file: the lines that declare its fields, constructor or enum values,
// then its functions, except its closures, which go inside other functions,
// then its functions without Dart, except those that only wrap a function written as Dart,
// as comments with their assembly, each followed by the Dart of its closures.
// When they are members, header holds the opening lines of the class, enum or extension, and they go after it, indented.
// A class other than a library's top-level class that has no header declares nothing:
// its declarations are its head and fields, as comments.
struct DartClassSource {
	std::optional<DartCode> header;
	std::vector<DartCode> declarations;
	std::vector<DartFunction*> functions;
	std::vector<DartFunction*> functionsWithoutDart;
	// The class whose fields it declares, or null when it declares none.
	DartClass* classOfFields = nullptr;
	// The fields that a written initializer already declares.
	std::vector<dart::FieldPtr> initializedFields;
};

} // namespace

// Returns the function a compiler-generated function wraps, such as the function a tear-off or a dynamic-invocation forwarder calls.
// For a method extractor, that is the method, or the tear-off when the method has no code of its own.
// For the getter of a field, it is the initializer.
// Returns nothing for other functions, such as the getter of a field without an initializer and code without a Function object,
// and when the wrapped function has no code or shares it with another function.
DartFunction* DartDumper::wrappedFunction(const DartFunction& dartFn)
{
	if (dartFn.Ptr() == dart::Function::null())
		return nullptr;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	auto& target = dart::Function::Handle();
	switch (func.kind()) {
	case dart::UntaggedFunction::kImplicitClosureFunction:
		target = func.parent_function();
		break;
	case dart::UntaggedFunction::kDynamicInvocationForwarder:
		target = func.ForwardingTarget();
		break;
	case dart::UntaggedFunction::kMethodExtractor:
		return codeOfTearOff(app, dart::Function::Handle(func.extracted_method_closure()));
	case dart::UntaggedFunction::kImplicitGetter:
		target = dart::Field::Handle(func.accessor_field()).InitializerFunction();
		break;
	default:
		return nullptr;
	}
	if (target.IsNull() || !target.HasCode())
		return nullptr;
	auto* function = app.FunctionOf(target);
	return function != nullptr && !function->IsStub() && function->AsFunction()->Ptr() == target.ptr() ? function->AsFunction() : nullptr;
}

struct ClassHead {
	bool isTopLevel;
	bool isEnum;
	std::optional<std::vector<std::string>> enumLines;
	// Empty for a top-level class, nothing when dart/ can't declare the class.
	std::optional<DartCode> header;
};

#ifndef NO_CODE_ANALYSIS
// What decompiling a function reads about the whole app, and what it works out that other functions need too.
struct DecompilationContext {
	bool isObfuscated;
	std::unordered_map<uint64_t, std::string> anchorsByAddress;
	UnboxedRecordReturns unboxedRecordReturns;
	std::unordered_map<const DartFunction*, ArgumentCounts> argumentCountsOfFunction;
	std::unordered_map<uint64_t, ArgumentsInRegisters> argumentsOfDispatchCall;
	std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructorOfClassId;
	std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries;
	std::unordered_map<const DartFunction*, std::unordered_map<const DartFnBase*, std::string>> closureNamesOfFunction;
	std::unordered_map<DartFunction*, std::set<DartFunction*>> closureLoaders;
	std::unordered_map<const DartFunction*, Captures> capturesOfClosure;
	std::unordered_map<const DartFunction*, std::unordered_multimap<const DartFnBase*, Captures>> capturesOfCreatedClosures;
	std::unordered_map<const DartFnBase*, ContextWrites> contextWritesOfClosure;
	DispatchedMembers dispatchedMembers;
};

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

void printDecompilationStats(std::map<EmitterOutcome, int> countOfOutcome, const UnwrittenCodeCounts& unwrittenCode)
{
	std::cerr << std::format("dart emitter: {} emitted-real ({} with calls, {} with stores, {} with branches)\n",
		countOfOutcome[EmitterOutcome::Real], countOfOutcome[EmitterOutcome::WithCalls], countOfOutcome[EmitterOutcome::WithStores], countOfOutcome[EmitterOutcome::WithBranches]);
	std::cerr << std::format("  emitted-real kinds: literal={} double={} string={} param={} boxed={} field={} returned-call={} joined-value={} closure={} record={}\n",
		countOfOutcome[EmitterOutcome::Literal], countOfOutcome[EmitterOutcome::Double], countOfOutcome[EmitterOutcome::String], countOfOutcome[EmitterOutcome::Param],
		countOfOutcome[EmitterOutcome::Boxed], countOfOutcome[EmitterOutcome::Field], countOfOutcome[EmitterOutcome::ReturnedCall], countOfOutcome[EmitterOutcome::JoinedValue], countOfOutcome[EmitterOutcome::Closure], countOfOutcome[EmitterOutcome::Record]);
	std::cerr << std::format("  rejects: unreachable-code={} irreducible={}\n", countOfOutcome[EmitterOutcome::RejectUnreachableCode], countOfOutcome[EmitterOutcome::RejectIrreducible]);
	std::cerr << unwrittenCodeText(unwrittenCode);
}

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

FunctionCode DartDumper::functionCode(DartFunction* dartFn, DecompilationContext& context, const std::function<std::optional<DartCode>(DartFunction&, const FunctionCode&)>& declarationOf)
{
	std::ostringstream asmBody;
	FunctionCode result;
	// use as app is loaded at zero
	if (dartFn->Size() > 0) {
		auto& asmTexts = dartFn->GetAnalyzedData()->asmTexts.Data();
		const auto& machineInstrs = dartFn->GetAnalyzedData()->machineInstrs;
		auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
		result.callsInitAsync = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		const bool isRecovered = dartFn->Name() == "__unknown_function__";
		const FunctionAnalysis analysis(*dartFn->GetAnalyzedData(), context);
		const auto& ssa = analysis.ssa;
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
		const auto annotationOf = [&](const AsmText& asmText) {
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
		};
		const auto methodNamesOf = [&](ILInstr* il) -> std::string {
			if (il->Kind() != ILInstr::GdtCall)
				return {};
			const auto members = dispatchedMembersOf(static_cast<GdtCallInstr*>(il));
			std::string text;
			for (const auto& member : members)
				text += std::format("{}`{}{}`", !text.empty() ? ", " : members.size() > 1 ? "  // calls one of " : "  // calls ", member.isGetterOrTearOff ? "get " : "", member.name);
			return text;
		};
		const auto variableOf = [&](ILInstr* il) -> std::string {
			const auto variable = contexts.VariableAt(il);
			return variable ? "  // variable `" + variable->name + "`" : std::string();
		};
		const auto ilBodyOf = [&](ILInstr* il) -> std::string {
			if (const auto target = recoveredCallTarget(il))
				return std::format("r0 = fn_{:#x}()", *target);
			return il->ToString() + methodNamesOf(il) + variableOf(il);
		};
		const auto assemblyOf = [&](ILInstr* il) -> std::string {
			auto& analyzedTexts = dartFn->GetAnalyzedData()->asmTexts;
			const auto instrs = code.MachineInstructionsOf(il);
			if (instrs.size() != 1) {
				std::string text = ilBodyOf(il);
				for (const auto& instr : instrs)
					if (const auto& asmText = analyzedTexts.AtAddr(instr.addr); asmText.dataType == AsmText::PoolOffset)
						text += "  // " + annotationOf(asmText);
				return text;
			}
			const auto& asmText = analyzedTexts.AtAddr(il->Start());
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
		};
		const bool isFinished = result.decompiledBody && std::ranges::none_of(result.decompiledBody->statements, HasUnknownArguments);
		if (!analysis.cfg.IsIrreducible() && !isFinished) {
			const auto statementsShowing = [&](const Operations& writtenOperations, const ShownAssembly& shownAssembly) { return functionStatements(writtenOperations, shownAssembly, false); };
			if (const auto mixedBody = MixedBody(code, dartFn->GetAnalyzedData()->params, isRecovered, isGenerativeConstructor, operations, assemblyOf, statementsShowing, result.namedArgNumbers)) {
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
		result.asmComments.clear();

		const auto comments = analysis.cfg.IsIrreducible() ? std::unordered_map<uint64_t, std::string>{} : functionStatements(operations, noAssembly, true).AssemblyComments();
		const auto branchConds = analysis.cfg.RecoveredConditions();
		const auto condOf = [&](uint64_t a) -> std::string {
			const auto it = branchConds.find(a);
			return it != branchConds.end() ? "  ; " + it->second : std::string();
		};
		const auto exprOf = [&](uint64_t a) -> std::string {
			const auto it = comments.find(a);
			return it != comments.end() ? "  ;; " + it->second : std::string();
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
			const auto it = context.anchorsByAddress.find(*target);
			return it != context.anchorsByAddress.end() ? "  // callee anchors:" + it->second : std::string();
		};
		auto il_itr = il_insns.begin();
		AddrRange range;
		RegConstMap regConst;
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
	}
	result.asmComments = asmBody.str();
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

namespace {

struct DartFile {
	std::filesystem::path path;
	const DartLibrary* library;
	std::vector<DartClassSource> classes;
};

// Returns the source of the class, when it has any, and of the extensions whose members the compiler made functions of the class.
std::vector<DartClassSource> classSources(DartClass& dartCls, const ClassHead& head, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources)
{
	const auto& [isTopLevel, isEnum, enumLines, classHeader] = head;
	DartClassSource dartClass{ isTopLevel ? std::nullopt : classHeader };
	if (enumLines)
		for (const auto& line : *enumLines)
			dartClass.declarations.push_back(DartCode{ line });
	std::vector<DartClassSource> extensions;
	std::unordered_map<std::string, size_t> extensionIndex;
	const auto extensionSource = [&](const std::string& header) -> DartClassSource& {
		const auto [it, added] = extensionIndex.try_emplace(header, extensions.size());
		if (added)
			extensions.push_back({ DartCode{ header } });
		return extensions[it->second];
	};
	std::vector<dart::FieldPtr> initializedFields;

	for (auto dartFn : dartCls.Functions()) {
		if (!dartSources.contains(dartFn)) {
			if (dartFn->Size() > 0)
				dartClass.functionsWithoutDart.push_back(dartFn);
			continue;
		}
		if (!isNonImplicitClosure(*dartFn)) {
			const auto header = extensionHeader(*dartFn);
			(header ? extensionSource(*header) : dartClass).functions.push_back(dartFn);
		}
		if (dartFn->Ptr() != dart::Function::null()) {
			const auto& func = dart::Function::Handle(dartFn->Ptr());
			if (func.kind() == dart::UntaggedFunction::kFieldInitializer)
				initializedFields.push_back(func.accessor_field());
		}
	}

	if (classHeader && !isEnum) {
		dartClass.classOfFields = &dartCls;
		dartClass.initializedFields = std::move(initializedFields);
	}
	if (!classHeader) {
		dartClass.declarations.push_back(DartCode{ classHeadComment(dartCls) });
		for (auto dartField : dartCls.Fields()) {
			std::ostringstream field;
			dartField->Print(field);
			dartClass.declarations.push_back(DartCode{ "// " + field.str() });
		}
	}
	std::vector<DartClassSource> sources;
	if (dartClass.header || !dartCls.Fields().empty() || !dartClass.declarations.empty() || !dartClass.functions.empty() || !dartClass.functionsWithoutDart.empty())
		sources.push_back(std::move(dartClass));
	std::ranges::move(extensions, std::back_inserter(sources));
	return sources;
}

void addFieldUses(const DecompiledBody& body, ClassesWithFields& classes)
{
	for (const auto& call : body.fieldsConstructorCalls)
		classes.constructorCallsOfClass[call.cls].push_back(call.passedFields);
	classes.fieldAccessors.insert(body.fieldAccessors.begin(), body.fieldAccessors.end());
	classes.fieldValueClasses.insert(body.fieldValueClasses.begin(), body.fieldValueClasses.end());
}

void addFieldDeclarations(std::vector<DartFile>& dartFiles, ClassesWithFields& classes)
{
	const auto directConstructorCalls = classes.constructorCallsOfClass;
	for (const auto& dartFile : dartFiles)
		for (auto* dartCls : dartFile.library->classes)
			if (auto* superclass = classes.DeclaredSuperclass(*dartCls); superclass != nullptr && classes.declaredClasses.contains(dartCls)) {
				classes.declaredSuperclasses.insert(superclass);
				moveInheritedFields(*dartCls, classes);
				// A call of a class's FieldsConstructor passes on the fields of its superclass to that one's.
				if (const auto calls = directConstructorCalls.find(dartCls); calls != directConstructorCalls.end())
					for (; superclass != nullptr && hasUnnamedFieldsConstructor(*superclass); superclass = classes.DeclaredSuperclass(*superclass))
						for (const auto& passedFields : calls->second)
							classes.constructorCallsOfClass[superclass].push_back({ passedFields.begin(), passedFields.lower_bound(superclass->Size()) });
			}
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			if (dartClass.classOfFields != nullptr)
				std::ranges::move(dartFieldDeclarations(*dartClass.classOfFields, dartClass.initializedFields, classes),
					std::back_inserter(dartClass.declarations));
}

// The functions written as Dart inside a class: its functions, with the closures written inside them.
// A closure can be written inside more than one function, and closures can create each other, so each is added once.
std::unordered_set<const DartFunction*> functionsWrittenInClasses(const std::vector<DartFile>& dartFiles, const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures,
	const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources)
{
	std::unordered_set<const DartFunction*> written;
	const std::function<void(DartFunction*)> addWithClosures = [&](DartFunction* dartFn) {
		if (!written.insert(dartFn).second)
			return;
		if (const auto it = closures.find(dartFn); it != closures.end())
			for (const auto closure : it->second)
				if (dartSources.contains(closure))
					addWithClosures(closure);
	};
	for (const auto& dartFile : dartFiles)
		for (const auto& dartClass : dartFile.classes)
			for (const auto dartFn : dartClass.functions)
				addWithClosures(dartFn);
	return written;
}

DartCode codeOfClasses(const std::vector<DartClassSource>& dartClasses, const std::function<DartCode(DartFunction*, const DartLibrary&)>& sourceOf,
	const std::function<DartCode(DartFunction*)>& commentsAndClosuresOf)
{
	DartCode code;
	for (const auto& dartClass : dartClasses) {
		std::string declarations;
		for (const auto& declaration : dartClass.declarations) {
			declarations += declaration.text + "\n";
			code.AddReferencesOf(declaration);
		}
		if (dartClass.header) {
			code.text += "\n" + dartClass.header->text + Util::IndentedByTwo(declarations);
			code.AddReferencesOf(*dartClass.header);
		}
		else if (!declarations.empty())
			code.text += "\n" + declarations;
		const auto add = [&](const DartCode& source) {
			code.text += dartClass.header ? Util::IndentedByTwo(source.text) : source.text;
			code.AddReferencesOf(source);
		};
		for (auto* dartFn : dartClass.functions)
			add(sourceOf(dartFn, dartFn->Class().Library()));
		for (auto* dartFn : dartClass.functionsWithoutDart)
			add(commentsAndClosuresOf(dartFn));
		if (dartClass.header)
			code.text += "}\n";
	}
	return code;
}

} // namespace

std::unordered_map<const DartClass*, ClassHead> DartDumper::classHeads(const std::unordered_set<const DartClass*>& mixins)
{
	const auto enumConstantsByCid = enumConstants();
	std::unordered_map<const DartClass*, ClassHead> headOfClass;
	for (auto dartLib : app.libs) {
		if (dartLib->isInternal)
			continue;
		for (auto dartCls : dartLib->classes) {
			const bool isTopLevel = dartCls->IsTopClass() || dartCls->Ptr() == dart::Class::null();
			const bool isEnum = dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class();
			auto enumLines = isEnum && enumConstantsByCid.contains(dartCls->Id())
				? dartEnumLines(*dartCls, enumConstantsByCid.at(dartCls->Id())) : std::nullopt;
			auto header = isTopLevel ? std::optional<DartCode>(DartCode{})
				: isEnum && !enumLines ? std::nullopt : dartClassHeader(*dartCls, *app.TypeDb(), mixins.contains(dartCls));
			headOfClass.emplace(dartCls, ClassHead{ isTopLevel, isEnum, std::move(enumLines), std::move(header) });
		}
	}
	return headOfClass;
}

void DartDumper::declareVariablesWithoutFieldObject(const std::set<const DartField*>& variables)
{
	auto& recoveredClass = *app.recoveredLib->topClass;
	for (const auto* variable : variables)
		if (variable->Ptr() == nullptr && recoveredClass.FindField(variable->Offset()) == nullptr) {
			auto& fields = recoveredClass.Fields();
			fields.insert(std::ranges::upper_bound(fields, variable->Offset(), {}, &DartField::Offset), app.StaticFieldAt(variable->Offset()));
		}
}

void DartDumper::DumpCode(const std::filesystem::path& dartDir)
{
	std::unordered_set<std::string> takenPaths;
	auto loaders = closureLoaders();
	const auto closures = closuresByParent(loaders);
	const auto numberedNameOfClosure = numberedClosureNames(closures);
	std::unordered_map<DartFunction*, DartFunctionSource> dartSources;
	std::vector<DartFile> dartFiles;
	std::unordered_map<const DartLibrary*, std::filesystem::path> fileOfLibrary;
	ClassesWithFields classes{ .typeDb = *app.TypeDb() };
	std::set<const DartClass*> aliasedClasses;
	// The obfuscator renames the URLs of most of an app's libraries to names without a scheme, like LocalSend's `AJk`.
	// The library of recovered functions, which isn't in the snapshot, has none either.
	const bool isObfuscated = std::ranges::any_of(app.libs,
		[](const DartLibrary* dartLib) { return dartLib->ptr != nullptr && dartLib->url.find(':') == std::string::npos; });

#ifndef NO_CODE_ANALYSIS
	auto context = decompilationContext(isObfuscated, closures, numberedNameOfClosure, std::move(loaders));
	numberAndNameParameters(context);
#endif

	const auto paramCountOfSelector = dispatchParameterCounts();

	std::unordered_set<const DartClass*> mixins;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dart::Class::Handle(dartCls->Mixin()->Ptr()).is_mixin_class())
			mixins.insert(dartCls->Mixin());

	const auto headOfClass = classHeads(mixins);
	std::vector<DartFunction*> functions;
	for (const auto* dartLib : app.libs)
		if (!dartLib->isInternal)
			for (auto* dartCls : dartLib->classes)
				std::ranges::copy(dartCls->Functions(), std::back_inserter(functions));

	const auto declarationOf = [&](DartFunction& dartFn, const FunctionCode& code) -> std::optional<DartCode> {
		const bool isClosure = isNonImplicitClosure(dartFn);
		if ((!headOfClass.at(&dartFn.Class()).header && !isClosure) || dartFn.Size() <= 0)
			return std::nullopt;
		const bool onlyExistsAsTearOff = dartFn.IsClosure() && !isClosure && dartFn.ParentFunction() == nullptr
			&& std::ranges::none_of(dartFn.Class().Functions(),
				[&](DartFunction* fn) { return !fn->IsClosure() && !isMethodExtractor(*fn) && fn->Name() == dartFn.Name(); });
		const auto selector = app.SelectorOffset(dartFn);
		return dartSignature(dartFn, onlyExistsAsTearOff, code.namedArgNumbers, code.inferredType, code.argumentCountsFromCallers,
			selector ? paramCountOfSelector.at({ *selector, dartFn.Name() }) : 0, code.defaultValueSuffixes,
			closureName(dartFn, numberedNameOfClosure), overriddenSignature(dartFn, app, isObfuscated), *app.TypeDb());
	};
#ifndef NO_CODE_ANALYSIS
	const auto codeOfFunction = codeWrittenByProcesses(functions, context, declarationOf);
#else
	std::unordered_map<const DartFunction*, FunctionCode> codeOfFunction;
	for (auto* dartFn : functions)
		codeOfFunction.emplace(dartFn, FunctionCode{ .declaration = declarationOf(*dartFn, {}) });
#endif

	for (auto* dartFn : functions)
		if (const auto& code = codeOfFunction.at(dartFn); code.declaration) {
			dartSources.emplace(dartFn, dartFunctionSource(*code.declaration, *dartFn, code.decompiledBody, code.asmComments, code.callsInitAsync, code.newVariables));
			if (code.decompiledBody) {
				addFieldUses(*code.decompiledBody, classes);
				aliasedClasses.insert(code.decompiledBody->aliasedClasses.begin(), code.decompiledBody->aliasedClasses.end());
				declareVariablesWithoutFieldObject(code.decompiledBody->namedTopLevelVariables);
			}
		}

	for (auto dartLib : app.libs) {
		if (dartLib->isInternal)
			continue;

		auto out_file = dartLib->FilePath(dartDir.string());
		if (takenPaths.contains(toLower(out_file)))
			out_file.insert(out_file.length() - 5, "_" + casePattern(dartLib->url));
		takenPaths.insert(toLower(out_file));

		std::vector<DartClassSource> dartClasses;
		for (auto dartCls : dartLib->classes) {
			const auto& head = headOfClass.at(dartCls);
			if (head.header && !head.isTopLevel) {
				classes.declaredClasses.insert(dartCls);
				if (!mixins.contains(dartCls) && !classHierarchy(*dartCls, *app.TypeDb()).superclasses.empty())
					classes.superclassOfClass.emplace(dartCls, dartCls->ExtendedClass());
			}
			std::ranges::move(classSources(*dartCls, head, dartSources), std::back_inserter(dartClasses));
		}

		if (!dartClasses.empty()) {
			fileOfLibrary.emplace(dartLib, out_file);
			dartFiles.push_back({ out_file, dartLib, std::move(dartClasses) });
		}
	}

	for (auto& [_, dartLib, dartClasses] : dartFiles) {
		DartClassSource aliases;
		for (auto* dartCls : dartLib->classes)
			if (aliasedClasses.contains(dartCls) && classes.declaredClasses.contains(dartCls))
				aliases.declarations.push_back(dartTypeAlias(*dartCls, *app.TypeDb()));
		if (!aliases.declarations.empty())
			dartClasses.push_back(std::move(aliases));
	}

	addFieldDeclarations(dartFiles, classes);

	const auto writtenFunctions = functionsWrittenInClasses(dartFiles, closures, dartSources);
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			std::erase_if(dartClass.functionsWithoutDart, [&](DartFunction* dartFn) { return writtenFunctions.contains(wrappedFunction(*dartFn)); });

	const auto sourceOf = [&](DartFunction* dartFn, const DartLibrary& surroundingLibrary) { return sourceWithClosures(dartFn, surroundingLibrary, dartSources, closures, numberedNameOfClosure); };
	const auto commentsAndClosuresOf = [&](DartFunction* dartFn) {
		DartCode comments{ commentedFunction(*dartFn, codeOfFunction.at(dartFn).asmComments) };
		// A closure goes inside the Dart of the function that creates it, so the closures of a function without Dart go after it.
		if (const auto it = closures.find(dartFn); it != closures.end())
			for (auto* closure : it->second)
				if (dartSources.contains(closure)) {
					const auto closureSource = sourceOf(closure, dartFn->Class().Library());
					comments.text += closureSource.text;
					comments.AddReferencesOf(closureSource);
				}
		return comments;
	};
	std::set<std::string> importedUris;
	for (const auto& [path, library, dartClasses] : dartFiles) {
		const auto code = codeOfClasses(dartClasses, sourceOf, commentsAndClosuresOf);
		const auto namesOfImport = importedNames(path, *library, code.namedClasses, aliasedClasses, code.namedFunctions, code.namedTopLevelVariables, fileOfLibrary, classes.declaredClasses, dartSources, isObfuscated);
		for (const auto& [uri, _] : namesOfImport)
			importedUris.insert(uri);
		std::filesystem::create_directories(path.parent_path());
		std::ofstream(path) << (code.usesMathLibrary ? "import 'dart:math' as math;\n" : "") << importDirectives(namesOfImport) << code.text;
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

#ifndef NO_CODE_ANALYSIS
	std::map<EmitterOutcome, int> countOfOutcome;
	UnwrittenCodeCounts unwrittenCode;
	for (const auto* dartFn : functions) {
		const auto& stats = codeOfFunction.at(dartFn).stats;
		for (const auto outcome : stats.outcomes)
			++countOfOutcome[outcome];
		countUnwrittenCode(stats.unwrittenKinds, dartFn->Address(), unwrittenCode);
	}
	printDecompilationStats(countOfOutcome, unwrittenCode);
#endif
}

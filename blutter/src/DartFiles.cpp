#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartClassHeader.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartImports.h"
#include "DartSignature.h"
#include "DecompilationContext.h"
#include "FunctionCode.h"
#include "UnwrittenCode.h"
#include "Util.h"
#include "il.h"
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <unordered_set>
#include <vm/version.h>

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

static std::string jsonQuote(std::string_view text)
{
	std::string result = "\"";
	for (const unsigned char ch : text) {
		switch (ch) {
		case '\\': result += "\\\\"; break;
		case '"': result += "\\\""; break;
		case '\n': result += "\\n"; break;
		case '\r': result += "\\r"; break;
		case '\t': result += "\\t"; break;
		default: result += (ch < 0x20 ? '?' : (char)ch); break;
		}
	}
	return result + '"';
}

static std::string sourceOriginOf(const DartLibrary& library)
{
	if (!library.isInternal)
		return "application_source";
	if (library.url.starts_with("package:flutter/") || library.url.starts_with("package:flutter_localizations/")
		|| library.url == "dart:ui" || library.url.starts_with("dart:ui/"))
		return "flutter_sdk";
	if (library.url.starts_with("dart:"))
		return "dart_sdk";
	return "internal_sdk";
}

namespace {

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
			if (dartFn->Size() > 0 && !dartCls.IsInternal())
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
		// The AOT keeps intl's private implementation entry but tree-shakes the
		// public factory used by generated localization code. Re-expose the
		// documented API with the same three arguments that CallWriter projects
		// at _message, instead of leaving every Intl.message call unresolved.
		if (dartClass.header && (!dartClass.functions.empty() || !dartClass.functionsWithoutDart.empty())) {
			const auto* representative = !dartClass.functions.empty() ? dartClass.functions.front() : dartClass.functionsWithoutDart.front();
			const auto& dartCls = representative->Class();
			const bool isIntl = dartCls.Name() == "Intl" && dartCls.Library().url == "package:intl/intl.dart";
			const auto hasName = [&](std::string_view name) {
				return std::ranges::any_of(dartClass.functions, [&](const auto* fn) { return fn->Name() == name; })
					|| std::ranges::any_of(dartClass.functionsWithoutDart, [&](const auto* fn) { return fn->Name() == name; });
			};
			const bool hasPrivateMessage = hasName("_message");
			const bool hasPublicMessage = hasName("message");
			if (isIntl && hasPrivateMessage && !hasPublicMessage)
				code.text += "  static dynamic message([dynamic arg0], {dynamic name, dynamic args}) => _message(arg0, name, args ?? const []);\n";
		}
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
	const bool isObfuscated = app.IsObfuscated();
	std::map<const DartClass*, std::string> namesOfClassesWithMethodsOf;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dartCls->IsInternal() && std::ranges::any_of(dartCls->Functions(), [](const DartFunction* dartFn) { return dartFn->Size() > 0; })) {
			auto& names = namesOfClassesWithMethodsOf[dartCls->Mixin()];
			names += (names.empty() ? "" : ", ") + dartCls->Name();
		}
	for (auto dartLib : app.libs) {
		for (auto dartCls : dartLib->classes) {
			if (!isDeclaredInDartFolder(*dartCls, isObfuscated))
				continue;
			const bool isTopLevel = dartCls->IsTopClass() || dartCls->Ptr() == dart::Class::null();
			const bool isEnum = dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class();
			auto enumLines = isEnum && enumConstantsByCid.contains(dartCls->Id())
				? dartEnumLines(*dartCls, enumConstantsByCid.at(dartCls->Id())) : std::nullopt;
			auto header = isTopLevel ? std::optional<DartCode>(DartCode{})
				: isEnum && !enumLines ? std::nullopt : dartClassHeader(*dartCls, *app.TypeDb(), mixins.contains(dartCls));
			if (const auto names = namesOfClassesWithMethodsOf.find(dartCls); header && names != namesOfClassesWithMethodsOf.end())
				header->text = std::format("// The compiler put copies of its methods in: {}\n{}", names->second, header->text);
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

#ifndef NO_CODE_ANALYSIS
void DartDumper::writeFunctionsWithoutName(std::vector<DartFunction*>& functions, std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DecompilationContext& context,
	const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf)
{
	CodeAnalyzer analyzer(app);
	std::map<uint64_t, DartFunction*> addedFunctionAt;
	for (size_t i = 0; i < functions.size(); ++i) {
		auto& code = codeOfFunction.at(functions[i]);
		for (const auto addr : code.addrsOfFunctionsWithoutName) {
			auto*& dartFn = addedFunctionAt[addr];
			if (dartFn == nullptr) {
				dartFn = &app.AddFunctionWithoutName(addr);
				analyzer.Analyze(*dartFn);
				addRegisterParameters(*dartFn);
				context.argumentCountsOfFunction.emplace(dartFn, context.argumentCountsOfFunction.at(app.FunctionStartingAt(addr)->AsFunction()));
				addParametersFromCallers(*dartFn, context);
				for (const auto& il : dartFn->GetAnalyzedData()->il_insns)
					if (il->Kind() == ILInstr::GdtCall)
						context.argumentsOfDispatchCall.try_emplace(il->Start());
				functions.push_back(dartFn);
				codeOfFunction.emplace(dartFn, functionCode(dartFn, context, declarationOf));
			}
			if (code.decompiledBody)
				code.decompiledBody->namedFunctions.insert(dartFn);
		}
	}
}
#endif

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
	const bool isObfuscated = app.IsObfuscated();

#ifndef NO_CODE_ANALYSIS
	auto context = decompilationContext(isObfuscated, closures, numberedNameOfClosure, std::move(loaders));
	numberAndNameParameters(context);
	findWhetherEvenNumbersAreSmis(context);
	findTypesOfUnboxedFields(context);
	findWhetherReturnedIntsAreUnboxed(context);
#endif

	const auto paramCountOfSelector = dispatchParameterCounts();

	std::unordered_set<const DartClass*> mixins;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dart::Class::Handle(dartCls->Mixin()->Ptr()).is_mixin_class())
			mixins.insert(dartCls->Mixin());

	const auto headOfClass = classHeads(mixins);
	std::vector<DartFunction*> functions;
	for (const auto* dartLib : app.libs)
		for (auto* dartCls : dartLib->classes)
			if (!dartCls->IsInternal())
				std::ranges::copy(dartCls->Functions(), std::back_inserter(functions));

	std::ranges::copy_if(app.AllFunctions(), std::back_inserter(functions), [](DartFunction* dartFn) { return dartFn->Class().IsInternal() && dartFn->GetAnalyzedData() != nullptr; });

	const auto declarationOf = [&](DartFunction& dartFn, const SignatureClues& clues) -> std::optional<DartCode> {
		const bool isClosure = isNonImplicitClosure(dartFn);
		if ((!isClosure && !headOfClass.at(&dartFn.Class()).header) || dartFn.Size() <= 0)
			return std::nullopt;
		const bool onlyExistsAsTearOff = dartFn.IsClosure() && !isClosure && dartFn.ParentFunction() == nullptr
			&& std::ranges::none_of(dartFn.Class().Functions(),
				[&](DartFunction* fn) { return !fn->IsClosure() && !isMethodExtractor(*fn) && fn->Name() == dartFn.Name(); });
		const auto selector = app.SelectorOffset(dartFn);
		return dartSignature(dartFn, onlyExistsAsTearOff, clues, selector ? paramCountOfSelector.at({ *selector, dartFn.Name() }) : 0,
			closureName(dartFn, numberedNameOfClosure), overriddenSignature(dartFn, app, isObfuscated), *app.TypeDb());
	};
#ifndef NO_CODE_ANALYSIS
	auto codeOfFunction = codeWrittenByProcesses(functions, context, declarationOf);
	writeFunctionsWithoutName(functions, codeOfFunction, context, declarationOf);
#else
	std::unordered_map<const DartFunction*, FunctionCode> codeOfFunction;
	for (auto* dartFn : functions)
		codeOfFunction.emplace(dartFn, FunctionCode{ .declaration = declarationOf(*dartFn, {}) });
#endif

	const auto addAliasedClassesOf = [&](const DartCode& code, const DartLibrary& library) {
		std::ranges::copy_if(code.namedClasses, std::inserter(aliasedClasses, aliasedClasses.end()),
			[&](const DartClass* named) { return &named->Library() != &library && named->NameInOtherLibraries() != named->Name(); });
	};
	for (auto* dartFn : functions) {
		const auto& code = codeOfFunction.at(dartFn);
		aliasedClasses.insert(code.classesAliasedInComments.begin(), code.classesAliasedInComments.end());
		if (code.declaration) {
			addAliasedClassesOf(*code.declaration, dartFn->Class().Library());
			dartSources.emplace(dartFn, dartFunctionSource(*code.declaration, *dartFn, code.decompiledBody, code.asmComments, code.callsInitAsync, code.newVariables));
			if (code.decompiledBody) {
				addFieldUses(*code.decompiledBody, classes);
				aliasedClasses.insert(code.decompiledBody->aliasedClasses.begin(), code.decompiledBody->aliasedClasses.end());
				declareVariablesWithoutFieldObject(code.decompiledBody->namedTopLevelVariables);
			}
		}
	}

	for (auto dartLib : app.libs) {
		std::vector<DartClass*> classesOfFile;
		std::ranges::copy_if(dartLib->classes, std::back_inserter(classesOfFile), [&](const DartClass* dartCls) { return headOfClass.contains(dartCls); });
		if (classesOfFile.empty())
			continue;

		auto out_file = dartLib->FilePath(dartDir.string());
		if (takenPaths.contains(toLower(out_file)))
			out_file.insert(out_file.length() - 5, "_" + casePattern(dartLib->url));
		takenPaths.insert(toLower(out_file));

		std::vector<DartClassSource> dartClasses;
		if (dartLib->ptr == nullptr)
			dartClasses.push_back({ .declarations = { DartCode{ "// The names and libraries of the top-level functions and variables in this file are unknown." } } });
		if (dartLib->isInternal)
			dartClasses.push_back({ .declarations = { DartCode{ std::format("// Classes of {} that the obfuscator seems to have renamed, without their functions.", dartLib->url) } } });
		for (auto dartCls : classesOfFile) {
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

	addFieldDeclarations(dartFiles, classes);
	for (const auto& dartFile : dartFiles)
		for (const auto& dartClass : dartFile.classes) {
			if (dartClass.header)
				addAliasedClassesOf(*dartClass.header, *dartFile.library);
			for (const auto& declaration : dartClass.declarations)
				addAliasedClassesOf(declaration, *dartFile.library);
		}

	for (auto& [_, dartLib, dartClasses] : dartFiles) {
		DartClassSource aliases;
		for (auto* dartCls : dartLib->classes)
			if (aliasedClasses.contains(dartCls) && classes.declaredClasses.contains(dartCls))
				aliases.declarations.push_back(dartTypeAlias(*dartCls, *app.TypeDb()));
		if (!aliases.declarations.empty())
			dartClasses.push_back(std::move(aliases));
	}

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
		std::ofstream(path) << (code.usesMathLibrary ? "import 'dart:math' as math;\n" : "") << importDirectives(namesOfImport) << commentOnClassesThatCantBeImported(code.namedClasses, isObfuscated) << code.text;
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

	// Keep a stable retained-function denominator beside the generated Dart tree.
	// SDK/internal functions are recorded as dependency candidates and remain
	// unresolved until an explicit matching SDK provenance file is supplied.
	{
		std::ostringstream facts;
		facts << "{\n  \"format\": \"decomplutter-function-facts-v1\",\n";
		facts << "  \"retained_function_count\": " << app.AllFunctions().size() << ",\n  \"functions\": [\n";
		std::unordered_map<std::string, size_t> idCounts;
		for (size_t index = 0; index < app.AllFunctions().size(); ++index) {
			const auto* dartFn = app.AllFunctions()[index];
			if (dartFn == nullptr)
				continue;
			const auto& library = dartFn->Class().Library();
			const auto size = (uint64_t)std::max<int64_t>(0, dartFn->Size());
			const auto idBase = std::format("fn:{:#x}:{:#x}:{}:{}:{}", dartFn->Address(), size, library.url, dartFn->Class().Id(), dartFn->Name());
			const auto ordinal = ++idCounts[idBase];
			const auto id = ordinal == 1 ? idBase : std::format("{}#{}", idBase, ordinal);
			const auto codeIt = codeOfFunction.find(const_cast<DartFunction*>(dartFn));
			const bool emitted = codeIt != codeOfFunction.end() && codeIt->second.declaration.has_value();
			const bool decompiled = codeIt != codeOfFunction.end() && codeIt->second.decompiledBody.has_value();
			const bool hasAssembly = codeIt != codeOfFunction.end() && !codeIt->second.asmComments.empty();
			std::string dartFile;
			if (const auto file = fileOfLibrary.find(&library); file != fileOfLibrary.end()) {
				const auto relative = file->second.lexically_relative(dartDir);
				dartFile = (relative.empty() || relative.native().starts_with("..")) ? file->second.filename().generic_string() : relative.generic_string();
			}
			const auto status = library.isInternal ? "internal_library" : dartFn->Size() == 0 ? "no_code" : decompiled ? "source_emitted" : emitted ? "source_emitted_body_unresolved" : hasAssembly ? "assembly_only" : "unresolved";
			const auto signatureStatus = dartFn->Size() == 0 ? "no_code" : codeIt != codeOfFunction.end() && codeIt->second.declaration ? "known" : "unknown";
			const auto bodyStatus = dartFn->Size() == 0 ? "no_code" : decompiled ? "decompiled" : hasAssembly ? "assembly_only" : "unknown";
			facts << (index == 0 ? "    {\n" : ",\n    {\n")
				<< "      \"id\": " << jsonQuote(id) << ",\n"
				<< "      \"address_range\": {\"start\": " << dartFn->Address() << ", \"end\": " << dartFn->AddressEnd() << "},\n"
				<< "      \"library_url\": " << jsonQuote(library.url) << ",\n"
				<< "      \"class_id\": " << dartFn->Class().Id() << ",\n"
				<< "      \"class_name\": " << jsonQuote(dartFn->Class().Name()) << ",\n"
				<< "      \"name\": " << jsonQuote(dartFn->Name()) << ",\n"
				<< "      \"kind\": \"unknown\",\n"
				<< "      \"source_origin\": " << jsonQuote(sourceOriginOf(library)) << ",\n"
				<< "      \"analyzed\": " << (const_cast<DartFunction*>(dartFn)->GetAnalyzedData() != nullptr ? "true" : "false") << ",\n"
				<< "      \"emitted_source\": " << (emitted ? "true" : "false") << ",\n"
				<< "      \"dart_file\": " << jsonQuote(dartFile) << ",\n"
				<< "      \"signature_status\": " << jsonQuote(signatureStatus) << ",\n"
				<< "      \"signature_text\": " << jsonQuote(codeIt != codeOfFunction.end() && codeIt->second.declaration ? codeIt->second.declaration->text : "") << ",\n"
				<< "      \"body_status\": " << jsonQuote(bodyStatus) << ",\n"
				<< "      \"status\": " << jsonQuote(status) << ",\n"
				<< "      \"raw_analysis\": null,\n"
				<< "      \"evidence\": [" << jsonQuote(std::format("DartFiles.cpp:functions[{}]", index)) << "]\n"
				<< "    }";
		}
		facts << "\n  ]\n}\n";
		std::ofstream(dartDir.parent_path() / "aot_function_facts.json") << facts.str();
	}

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

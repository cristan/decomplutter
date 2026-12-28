#include "pch.h"
#include "DartDumper.h"
#include "BoxedDoubles.h"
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
#include "DispatchTableText.h"
#include "FieldTypes.h"
#include "FunctionCode.h"
#include "ParameterNames.h"
#include "UnboxedInts.h"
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

// Returns for example `// Same code as Clipboard.getData(String format) of package:flutter/src/services/clipboard.dart`, or nothing when the source isn't known.
std::string sourceComment(const DartFunction* namedFunction)
{
	const auto* method = namedFunction != nullptr ? namedFunction->Class().SourceMethod(namedFunction->Name()) : nullptr;
	if (method == nullptr)
		return "";
	std::string parameters;
	for (const auto& parameter : method->parameters)
		parameters += (parameters.empty() ? "" : ", ") + parameter.type + (parameter.type.empty() ? "" : " ") + parameter.name;
	return std::format("// Same code as {}({}) of {}\n", nameWithClass(*namedFunction), parameters, namedFunction->Class().DeclaringClass().Library().url);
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

// decompiledBody is that of the code, or a version of it with fewer statements.
DartFunctionSource dartFunctionSource(const FunctionCode& code, const std::optional<DecompiledBody>& decompiledBody)
{
	const auto& dartFn = *code.dartFn;
	const auto& signature = *code.declaration;
	const auto commentedAsm = asmComments(code.asmComments);
	DartText statements;
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			statements += statement.IndentedByTwo();
	// Dart with calls whose arguments it can't write keeps the assembly, which shows those arguments.
	const auto body = !decompiledBody ? DartText(std::format("{}  {}\n", commentedAsm, UnimplementedStatement(dartFn.Address())))
		: statements.HasUnknownArguments() ? commentedAsm + statements
		: statements;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isFieldInitializer = !func.IsNull() && func.kind() == dart::UntaggedFunction::kFieldInitializer;
	const auto fieldComment = isFieldInitializer ? dartFieldComment(dart::Field::Handle(func.accessor_field())) : "";
	const bool isConstructorWithoutBody = decompiledBody && decompiledBody->statements.empty() && !func.IsNull() && func.IsGenerativeConstructor();
	const auto opening = isFieldInitializer ? " = (() { // " + fieldComment : isConstructorWithoutBody ? ";" : " {";
	const auto marker = dartFn.AsyncMarker();
	std::string initializerText;
	if (decompiledBody && decompiledBody->superInitializer) {
		initializerText = decompiledBody->superInitializer->WithClosures({});
		while (!initializerText.empty() && std::isspace((unsigned char)initializerText.back()))
			initializerText.pop_back();
		if (!initializerText.empty() && initializerText.back() == ';')
			initializerText.pop_back();
	}
	const auto initializer = initializerText.empty() ? "" : std::format(" : {}", initializerText);
	DartFunctionSource source{
		.completeInlineBody = decompiledBody && !statements.HasUnknownArguments() && code.stats.unwrittenKinds.empty() && code.addrsOfFunctionsToAdd.empty(),
		.dartFn = code.dartFn,
		.creationNumber = code.creationNumber,
		.comments = std::format("\n{}// {:#x} bytes at {:#x}\n", sourceComment(dartFn.NamedFunction()), dartFn.PayloadSize(), dartFn.Address()),
		.declaration = signature.text,
		.declarationWithoutReturnType = code.declarationWithoutReturnType.value_or(DartCode{}).text,
		.opening = (marker.empty() ? "" : " " + marker) + initializer + opening,
		.declarationsAboveClosures = Util::IndentedByTwo(code.declarationsAboveClosures),
		.body = body + (isFieldInitializer ? "})();\n" : isConstructorWithoutBody ? "" : "}\n"),
		.references = { .namedClasses = signature.namedClasses },
		.nameOfClosure = code.NameOfClosure(),
	};
	if (decompiledBody) {
		source.references.AddReferencesOf({ "", decompiledBody->namedClasses, decompiledBody->namedFunctions, decompiledBody->namedTopLevelVariables, decompiledBody->usesMathLibrary });
		source.references.AddReferencesOf({ .namedClasses = decompiledBody->aliasedClasses });
		source.capturingClosures = decompiledBody->capturingClosures;
		if (isFieldInitializer && !statements.HasUnknownArguments() && decompiledBody->statements.size() == 1)
			if (const auto value = decompiledBody->statements[0].WithoutPrefix("return "))
				source.declarationWithValue = signature.text + " = " + *value + " // " + fieldComment + "\n";
	}
	for (const auto& closure : code.closures)
		if (closure.declaration)
			source.closures.push_back(dartFunctionSource(closure, closure.decompiledBody));
	return source;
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
	std::vector<DartCode> enumDeclarations;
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
std::vector<DartClassSource> classSources(DartClass& dartCls, const ClassHead& head, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated)
{
	const auto& [isTopLevel, enumDeclarations, classHeader] = head;
	DartClassSource dartClass{ isTopLevel ? std::nullopt : classHeader, enumDeclarations };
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
			if (dartFn->Size() > 0 && isWrittenInDartFolder(*dartFn, isObfuscated))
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

	if (classHeader) {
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
	classes.fieldAccessors.insert(body.fieldAccessors.begin(), body.fieldAccessors.end());
	classes.fieldValueClasses.insert(body.fieldValueClasses.begin(), body.fieldValueClasses.end());
}

// Returns what the class's constructors set, or nothing when the Dart of one of them isn't complete.
std::vector<FieldsOfConstructor> fieldsOfConstructors(const std::vector<DartFunction*>& constructors, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction)
{
	std::vector<FieldsOfConstructor> fields;
	for (const auto* constructor : constructors) {
		const auto code = codeOfFunction.find(constructor);
		if (code == codeOfFunction.end() || !code->second.declaration || !code->second.decompiledBody || !code->second.decompiledBody->fieldsOfConstructor)
			return {};
		fields.push_back(*code->second.decompiledBody->fieldsOfConstructor);
	}
	return fields;
}

DecompiledBody withoutFieldValues(DecompiledBody body, const std::map<int32_t, std::string>& valueOfField)
{
	std::set<size_t> movedIndexes;
	for (const auto& fixedValue : body.fieldsOfConstructor->fixedValues)
		if (valueOfField.contains(fixedValue.offset))
			movedIndexes.insert(fixedValue.statementIndexes.begin(), fixedValue.statementIndexes.end());
	for (const auto index : movedIndexes | std::views::reverse)
		body.statements.erase(body.statements.begin() + index);
	return body;
}

void addFieldDeclarations(std::vector<DartFile>& dartFiles, ClassesWithFields& classes, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction,
	std::unordered_map<DartFunction*, DartFunctionSource>& dartSources)
{
	const auto directConstructorCalls = classes.constructorCallsOfClass;
	for (const auto& dartFile : dartFiles)
		for (auto* dartCls : dartFile.library->classes)
			if (auto* superclass = classes.DeclaredSuperclass(*dartCls); superclass != nullptr && classes.declaredClasses.contains(dartCls)) {
				classes.declaredSuperclasses.insert(superclass);
				moveInheritedFields(*dartCls, classes);
				// A call of a class's FieldsConstructor passes on the fields of its superclass to that one's.
				if (const auto calls = directConstructorCalls.find(dartCls); calls != directConstructorCalls.end())
					for (; superclass != nullptr; superclass = classes.DeclaredSuperclass(*superclass))
						for (const auto& [passedFields, isInComment] : calls->second) {
							std::set<int32_t> superclassFields{ passedFields.begin(), passedFields.lower_bound(superclass->Size()) };
							if (!superclassFields.empty() || hasUnnamedFieldsConstructor(*superclass))
								classes.constructorCallsOfClass[superclass].push_back({ std::move(superclassFields), isInComment });
						}
			}
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			if (dartClass.classOfFields != nullptr) {
				const auto constructors = generativeConstructors(*dartClass.classOfFields);
				const auto valueOfField = fieldValuesOfAllConstructors(*dartClass.classOfFields, fieldsOfConstructors(constructors, codeOfFunction), classes);
				if (!valueOfField.empty())
					for (auto* constructor : constructors) {
						const auto& code = codeOfFunction.at(constructor);
						dartSources.insert_or_assign(constructor, dartFunctionSource(code, withoutFieldValues(*code.decompiledBody, valueOfField)));
					}
				std::ranges::move(dartFieldDeclarations(*dartClass.classOfFields, dartClass.initializedFields, valueOfField, classes),
					std::back_inserter(dartClass.declarations));
			}
}

// Returns the function's code and that of the closures that dart/ has inside it, at any depth.
std::vector<const FunctionCode*> withWrittenClosures(const FunctionCode& code)
{
	std::vector<const FunctionCode*> written{ &code };
	for (const auto& closure : code.closures)
		if (closure.declaration)
			std::ranges::copy(withWrittenClosures(closure), std::back_inserter(written));
	return written;
}

std::unordered_set<const DartFunction*> functionsWrittenInClasses(const std::vector<DartFile>& dartFiles, const std::unordered_map<const DartFunction*, const FunctionCode*>& codeOfFunction)
{
	std::unordered_set<const DartFunction*> written;
	for (const auto& dartFile : dartFiles)
		for (const auto& dartClass : dartFile.classes)
			for (const auto* dartFn : dartClass.functions)
				for (const auto* code : withWrittenClosures(*codeOfFunction.at(dartFn)))
					written.insert(code->dartFn);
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
				code.text += "  static dynamic message(dynamic arg0, {dynamic name, dynamic args}) => _message(arg0, name, args ?? const []);\n";
		}
		if (dartClass.header)
			code.text += "}\n";
	}
	return code;
}

} // namespace

std::unordered_map<const DartClass*, ClassHead> DartDumper::classHeads(const std::unordered_set<const DartClass*>& mixins)
{
	auto enumConstantsByCid = enumConstants();
	std::unordered_map<const DartClass*, ClassHead> headOfClass;
	const bool isObfuscated = app.IsObfuscated();
	const auto fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	std::map<const DartClass*, std::string> namesOfClassesWithMethodsOf;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dartCls->IsInternal() && std::ranges::any_of(dartCls->Functions(), [](const DartFunction* dartFn) { return dartFn->Size() > 0; })) {
			auto& names = namesOfClassesWithMethodsOf[dartCls->Mixin()];
			names += (names.empty() ? "" : ", ") + dartCls->Name();
		}
	for (auto dartLib : app.libs) {
		for (auto dartCls : dartLib->classes) {
			const bool isDeclared = isDeclaredInDartFolder(*dartCls, isObfuscated);
			if (!isDeclared && std::ranges::none_of(dartCls->Functions(), [&](const DartFunction* dartFn) { return dartFn->Size() > 0 && isWrittenInDartFolder(*dartFn, isObfuscated); }))
				continue;
			const bool isTopLevel = dartCls->IsTopClass() || dartCls->Ptr() == dart::Class::null();
			const bool isEnum = dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class();
			auto header = isTopLevel ? std::optional<DartCode>(DartCode{}) : isDeclared ? dartClassHeader(*dartCls, *app.TypeDb(), mixins.contains(dartCls)) : std::nullopt;
			if (const auto names = namesOfClassesWithMethodsOf.find(dartCls); header && names != namesOfClassesWithMethodsOf.end())
				header->text = std::format("// The compiler put copies of its methods in: {}\n{}", names->second, header->text);
			headOfClass.emplace(dartCls, ClassHead{ isTopLevel, isDeclared && isEnum ? enumDeclarations(*dartCls, enumConstantsByCid[dartCls->Id()], fieldsConstructorOfClassId) : std::vector<DartCode>{}, std::move(header) });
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
void DartDumper::writeAddedFunctions(std::vector<DartFunction*>& functions, std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DecompilationContext& context,
	const std::function<std::optional<DartCode>(DartFunction&, const SignatureClues&)>& declarationOf)
{
	CodeAnalyzer analyzer(app);
	std::map<uint64_t, DartFunction*> addedFunctionAt;
	const std::function<void(FunctionCode&)> writeFunctionsCalledBy = [&](FunctionCode& code) {
		for (const auto addr : code.addrsOfFunctionsToAdd) {
			auto*& dartFn = addedFunctionAt[addr];
			if (dartFn == nullptr) {
				dartFn = &app.AddFunctionAt(addr);
				analyzer.Analyze(*dartFn);
				addRegisterParameters(*dartFn);
				findTypeArgumentsParameter(*dartFn);
				context.argumentCountsOfFunction.emplace(dartFn, context.argumentCountsOfFunction.at(app.FunctionStartingAt(addr)->AsFunction()));
				addParametersFromCallers(*dartFn, context);
				nameParametersFromLast(*dartFn, context);
				for (const auto& il : dartFn->GetAnalyzedData()->il_insns)
					if (il->Kind() == ILInstr::GdtCall)
						context.argumentsOfDispatchCall.try_emplace(il->Start());
				interpretLeftShiftsByOne(*dartFn, context);
				functions.push_back(dartFn);
				codeOfFunction.emplace(dartFn, functionCode({ .dartFn = dartFn }, context, declarationOf, {}, {}));
			}
			if (code.decompiledBody)
				code.decompiledBody->namedFunctions.insert(dartFn);
		}
		std::ranges::for_each(code.closures, writeFunctionsCalledBy);
	};
	for (size_t i = 0; i < functions.size(); ++i)
		writeFunctionsCalledBy(codeOfFunction.at(functions[i]));
}
#endif

void DartDumper::DumpCode(const std::filesystem::path& dartDir)
{
	std::unordered_set<std::string> takenPaths;
	const auto closures = closuresByParent(closureLoaders());
	const auto numberedNameOfClosure = numberedClosureNames(closures);
	std::unordered_map<DartFunction*, DartFunctionSource> dartSources;
	std::vector<DartFile> dartFiles;
	std::unordered_map<const DartLibrary*, std::filesystem::path> fileOfLibrary;
	ClassesWithFields classes{ .typeDb = *app.TypeDb() };
	std::set<const DartClass*> aliasedClasses;
	const bool isObfuscated = app.IsObfuscated();

#ifndef NO_CODE_ANALYSIS
	auto context = decompilationContext(isObfuscated, closures, numberedNameOfClosure);
	numberAndNameParameters(app, context);
	findWhetherEvenNumbersAreSmis(app, context);
	findWhatFieldsHold(app, context);
	findWhetherReturnedIntsAreUnboxed(app, context);
	findBoxedDoubles(app, context);
	for (auto* dartFn : app.AllFunctions())
		interpretLeftShiftsByOne(*dartFn, context);
#endif
	for (auto* dartCls : app.classes)
		if (dartCls != nullptr)
			dartCls->FindSourceFields();

	const auto parametersOfSelector = parametersOfSelectors();

	std::unordered_set<const DartClass*> mixins;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dart::Class::Handle(dartCls->Mixin()->Ptr()).is_mixin_class())
			mixins.insert(dartCls->Mixin());

	for (const DartClass* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->HasConstantObject())
			for (; dartCls != nullptr; dartCls = dartCls->Parent())
				classes.classesWithInlinedConstructor.insert(dartCls);

	const auto headOfClass = classHeads(mixins);
	std::vector<DartFunction*> functions;
	for (const auto* dartLib : app.libs)
		for (auto* dartCls : dartLib->classes)
			std::ranges::copy_if(dartCls->Functions(), std::back_inserter(functions), [&](const DartFunction* dartFn) { return isWrittenInDartFolder(*dartFn, isObfuscated); });

	std::ranges::copy_if(app.AllFunctions(), std::back_inserter(functions), [&](DartFunction* dartFn) { return !isWrittenInDartFolder(*dartFn, isObfuscated) && dartFn->GetAnalyzedData() != nullptr; });
	std::unordered_set<const DartFunction*> functionsInsideOthers;
	for (const auto& closuresInside : std::views::values(closures))
		functionsInsideOthers.insert(closuresInside.begin(), closuresInside.end());
	std::erase_if(functions, [&](const DartFunction* dartFn) { return functionsInsideOthers.contains(dartFn); });

	const auto declarationOf = [&](DartFunction& dartFn, const SignatureClues& clues) -> std::optional<DartCode> {
		const bool isClosure = isNonImplicitClosure(dartFn);
		if (dartFn.Size() <= 0 || (!isClosure && !headOfClass.at(&dartFn.Class()).header))
			return std::nullopt;
		const bool onlyExistsAsTearOff = dartFn.IsClosure() && !isClosure && dartFn.ParentFunction() == nullptr
			&& std::ranges::none_of(dartFn.Class().Functions(),
				[&](DartFunction* fn) { return !fn->IsClosure() && !isMethodExtractor(*fn) && fn->Name() == dartFn.Name(); });
		const auto selector = app.DispatchTable().SelectorOffset(dartFn);
		return dartSignature(dartFn, onlyExistsAsTearOff, clues, selector ? parametersOfSelector.at({ *selector, dartFn.Name() }) : ParametersInRegisters{},
			!clues.closureName.empty() ? clues.closureName : closureName(dartFn, numberedNameOfClosure), overriddenSignature(dartFn, app, isObfuscated), *app.TypeDb());
	};
#ifndef NO_CODE_ANALYSIS
	auto codeOfFunction = codeWrittenByProcesses(functions, context, declarationOf);
	rewriteCallersOfLostMethods(functions, codeOfFunction, context, declarationOf);
	writeAddedFunctions(functions, codeOfFunction, context, declarationOf);
	// A closure is normally generated recursively with its parent.  When the
	// parent has no writable class/library source, that recursion never runs and
	// the closure is silently reduced to a comment.  Analyze orphan closures on
	// their own so a later strict filter can retain a proven body without
	// inventing a parent declaration.
	std::vector<DartFunction*> orphanClosures;
	for (auto* dartFn : app.AllFunctions())
		if (isNonImplicitClosure(*dartFn) && dartFn->GetAnalyzedData() != nullptr && !codeOfFunction.contains(dartFn))
			orphanClosures.push_back(dartFn);
	if (!orphanClosures.empty()) {
		auto orphanCode = codeWrittenByProcesses(orphanClosures, context, declarationOf);
		codeOfFunction.merge(std::move(orphanCode));
	}
#else
	const std::function<FunctionCode(DartFunction*, std::vector<DartFunction*>)> codeWithoutAnalysis = [&](DartFunction* dartFn, std::vector<DartFunction*> enclosing) {
		FunctionCode code{ .dartFn = dartFn, .declaration = declarationOf(*dartFn, {}) };
		enclosing.push_back(dartFn);
		if (const auto closuresInside = closures.find(dartFn); closuresInside != closures.end())
			for (auto* closure : closuresInside->second)
				if (std::ranges::find(enclosing, closure) == enclosing.end())
					code.closures.push_back(codeWithoutAnalysis(closure, enclosing));
		return code;
	};
	std::unordered_map<const DartFunction*, FunctionCode> codeOfFunction;
	for (auto* dartFn : functions)
		codeOfFunction.emplace(dartFn, codeWithoutAnalysis(dartFn, {}));
#endif

	const auto addAliasedClassesOf = [&](const DartCode& code, const DartLibrary& library) {
		std::ranges::copy_if(code.namedClasses, std::inserter(aliasedClasses, aliasedClasses.end()),
			[&](const DartClass* named) { return &named->Library() != &library && named->NameInOtherLibraries() != named->Name(); });
	};
	std::unordered_map<const DartFunction*, const FunctionCode*> firstCopyOfFunction;
	std::vector<const FunctionCode*> firstCopies;
	std::unordered_map<const DartFunction*, const DartFunction*> inlineClosureParentOf;
	std::unordered_map<const DartFunction*, std::string> inlineClosureDeclarationOf;
	const std::function<void(const FunctionCode&)> addSource = [&](const FunctionCode& code) {
		if (firstCopyOfFunction.emplace(code.dartFn, &code).second)
			firstCopies.push_back(&code);
		const bool isWrittenAsDart = code.declaration && code.decompiledBody;
		for (const auto& call : code.fieldsConstructorCalls)
			classes.constructorCallsOfClass[call.cls].push_back({ .passedFields = call.passedFields, .isInComment = !isWrittenAsDart });
		classes.classesWithInlinedConstructor.insert(code.classesWithInlinedConstructor.begin(), code.classesWithInlinedConstructor.end());
		aliasedClasses.insert(code.classesAliasedInComments.begin(), code.classesAliasedInComments.end());
		declareVariablesWithoutFieldObject(code.staticFieldsInComments);
		if (code.declaration) {
			addAliasedClassesOf(*code.declaration, code.dartFn->Class().Library());
			dartSources.try_emplace(code.dartFn, dartFunctionSource(code, code.decompiledBody));
			if (code.decompiledBody) {
				addFieldUses(*code.decompiledBody, classes);
				aliasedClasses.insert(code.decompiledBody->aliasedClasses.begin(), code.decompiledBody->aliasedClasses.end());
				declareVariablesWithoutFieldObject(code.decompiledBody->namedTopLevelVariables);
			}
		}
		std::ranges::for_each(code.closures, addSource);
	};
	for (auto* dartFn : functions)
		addSource(codeOfFunction.at(dartFn));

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
			dartClasses.push_back({ .declarations = { DartCode{ std::format("// Only part of {}: classes and functions whose names may be obfuscated, and some variables.", dartLib->url) } } });
		for (auto dartCls : classesOfFile) {
			const auto& head = headOfClass.at(dartCls);
			if (head.header && !head.isTopLevel) {
				classes.declaredClasses.insert(dartCls);
				if (!mixins.contains(dartCls) && !classHierarchy(*dartCls, *app.TypeDb()).superclasses.empty())
					classes.superclassOfClass.emplace(dartCls, dartCls->ExtendedClass());
			}
			std::ranges::move(classSources(*dartCls, head, dartSources, isObfuscated), std::back_inserter(dartClasses));
		}

		if (!dartClasses.empty()) {
			fileOfLibrary.emplace(dartLib, out_file);
			dartFiles.push_back({ out_file, dartLib, std::move(dartClasses) });
		}
	}
	// Keep every analyzed retained function visible even when its original
	// library/class has no usable source identity.  These functions cannot be
	// safely rebound to an invented class.  A narrowly proven subset of static
	// functions can still be emitted as top-level Dart in recovered.dart.  The
	// rest stays as assembly/comment evidence instead of being guessed.
	std::unordered_set<const DartFunction*> recoveredSourceFunctions;
	{
		std::vector<DartCode> recoveredDeclarations;
		auto& recovered = app.recoveredLibrary();
		const auto syntheticDeclaration = [&](DartFunction& dartFn) -> std::optional<DartCode> {
			const bool isClosure = isNonImplicitClosure(dartFn);
			if ((!dartFn.IsStatic() && !isClosure) || (!isClosure && dartFn.Kind() != DartFunction::NORMAL) || dartFn.Size() <= 0)
				return std::nullopt;
			const auto selector = app.DispatchTable().SelectorOffset(dartFn);
			const auto selectorParams = selector && parametersOfSelector.contains({ *selector, dartFn.Name() })
				? parametersOfSelector.at({ *selector, dartFn.Name() }) : ParametersInRegisters{};
			const auto localName = isClosure ? closureName(dartFn, numberedNameOfClosure) : "";
			auto declaration = dartSignature(dartFn, false, {}, selectorParams, localName, overriddenSignature(dartFn, app, isObfuscated), *app.TypeDb());
			if (!declaration)
				return std::nullopt;
			if (declaration->text.starts_with("static "))
				declaration->text.erase(0, 7);
			return declaration;
		};
		for (auto* dartFn : app.AllFunctions()) {
			if (dartSources.contains(dartFn))
				continue;
			const auto code = codeOfFunction.find(dartFn);
			if (code != codeOfFunction.end()) {
				const auto& functionCode = code->second;
				const auto& body = functionCode.decompiledBody;
				const bool hasUnknownArguments = body && std::ranges::any_of(body->statements, [](const DartText& statement) { return statement.HasUnknownArguments(); });
				const bool sameClassDependency = body && std::ranges::any_of(body->namedFunctions,
					[&](const DartFunction* dependency) { return dependency != dartFn && &dependency->Class() == &dartFn->Class(); });
				const bool safeBody = body && functionCode.stats.unwrittenKinds.empty() && functionCode.addrsOfFunctionsToAdd.empty()
					&& !hasUnknownArguments && body->fieldAccessors.empty() && body->capturingClosures.empty()
					&& functionCode.closures.empty() && body->namedTopLevelVariables.empty() && !sameClassDependency;
				if (safeBody && (dartFn->IsStatic() || isNonImplicitClosure(*dartFn))) {
					if (auto declaration = syntheticDeclaration(*dartFn)) {
						FunctionCode synthetic = functionCode;
						synthetic.declaration = std::move(*declaration);
						recoveredDeclarations.push_back(sourceWithClosures(dartFunctionSource(synthetic, body), recovered,
							&inlineClosureParentOf, &inlineClosureDeclarationOf));
						recoveredSourceFunctions.insert(dartFn);
						continue;
					}
				}
				recoveredDeclarations.push_back(DartCode{ commentedFunction(*dartFn, functionCode.asmComments) });
			}
			else
				recoveredDeclarations.push_back(DartCode{ std::format("\n// retained function at {:#x} has no emitted Dart body{}\n", dartFn->Address(),
					dartFn->GetAnalyzedData() != nullptr ? "" : " (analysis not available)") });
		}
		if (!recoveredDeclarations.empty()) {
			dartFiles.push_back({ recovered.FilePath(dartDir.string()), &recovered,
				{ DartClassSource{ .declarations = std::move(recoveredDeclarations), .classOfFields = recovered.topClass } } });
		}
	}

	addFieldDeclarations(dartFiles, classes, codeOfFunction, dartSources);
	const auto abstractMembers = AbstractMembers(codeOfFunction, app.classes);
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			if (const auto members = abstractMembers.find(dartClass.classOfFields); members != abstractMembers.end()) {
				dartClass.declarations.push_back(DartCode{ "// Added because code calls these members on this class, where the app has no code for them" });
				std::ranges::copy(members->second, std::back_inserter(dartClass.declarations));
			}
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

	const auto writtenFunctions = functionsWrittenInClasses(dartFiles, firstCopyOfFunction);
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			std::erase_if(dartClass.functionsWithoutDart, [&](DartFunction* dartFn) { return writtenFunctions.contains(wrappedFunction(*dartFn)); });

	const auto sourceOf = [&](DartFunction* dartFn, const DartLibrary& surroundingLibrary) {
		return sourceWithClosures(dartSources.at(dartFn), surroundingLibrary, &inlineClosureParentOf, &inlineClosureDeclarationOf);
	};
	const auto commentsAndClosuresOf = [&](DartFunction* dartFn) {
		const auto& code = *firstCopyOfFunction.at(dartFn);
		DartCode comments{ commentedFunction(*dartFn, code.asmComments) };
		// A closure goes inside the Dart of the function that creates it, so the closures of a function without Dart go after it.
		for (const auto& closure : code.closures)
			if (closure.declaration) {
				const auto closureSource = sourceWithClosures(dartFunctionSource(closure, closure.decompiledBody), dartFn->Class().Library());
				comments.text += closureSource.text;
				comments.AddReferencesOf(closureSource);
			}
		return comments;
	};
	std::set<std::string> importedUris;
	std::set<int64_t> offsetsInDispatchTableText;
	std::set<uint64_t> writtenAddrs;
	for (const auto& [path, library, dartClasses] : dartFiles) {
		std::set<int64_t> offsetsInFile;
		for (const auto& dartClass : dartClasses)
			for (const auto& functionsOfClass : { dartClass.functions, dartClass.functionsWithoutDart })
				for (const auto* dartFn : functionsOfClass)
					for (const auto* code : withWrittenClosures(*firstCopyOfFunction.at(dartFn))) {
						writtenAddrs.insert(code->dartFn->Address());
						offsetsInFile.insert(code->offsetsOfUnknownMethods.begin(), code->offsetsOfUnknownMethods.end());
					}
		const auto code = codeOfClasses(dartClasses, sourceOf, commentsAndClosuresOf);
		const auto namesOfImport = importedNames(path, *library, code.namedClasses, aliasedClasses, code.namedFunctions, code.namedTopLevelVariables, fileOfLibrary, classes.declaredClasses, dartSources, isObfuscated);
		for (const auto& [uri, _] : namesOfImport)
			importedUris.insert(uri);
		std::filesystem::create_directories(path.parent_path());
		std::ofstream(path) << (offsetsInFile.empty() ? "" : "// What `x.method_N()`, or `GDT[cid_x0 + N]` without a single name, runs is in dispatch_table.txt, at N + the class id of x\n")
			<< (code.usesMathLibrary ? "import 'dart:math' as math;\n" : "") << importDirectives(namesOfImport) << commentOnClassesThatCantBeImported(code.namedClasses, isObfuscated) << code.text;
		offsetsInDispatchTableText.merge(offsetsInFile);
	}
	if (!offsetsInDispatchTableText.empty()) {
		std::vector<const DartClass*> classesWithoutWrittenId;
		std::ranges::copy_if(app.classes, std::back_inserter(classesWithoutWrittenId), [&](const DartClass* dartCls) { return dartCls != nullptr && dartCls->Library().ptr != nullptr && !dartCls->IsAbstract() && !headOfClass.contains(dartCls); });
		std::ofstream(dartDir / "dispatch_table.txt") << DispatchTableText(app, offsetsInDispatchTableText, writtenAddrs, classesWithoutWrittenId);
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

	// Keep a stable retained-function denominator beside the generated Dart tree.
	// SDK/internal functions are recorded as dependency candidates and remain
	// unresolved until an explicit matching SDK provenance file is supplied.
	{
		// Build the address/function identity index once.  The same identity is
		// used by the per-function facts and by call edges below, so consumers do
		// not have to guess from a display name or a file path.  A function can be
		// present at more than one taken address.  In that case the first stable
		// occurrence is the canonical target and the duplicate still remains in
		// the retained-function denominator.
		const auto allFunctions = app.AllFunctions();
		std::unordered_map<const DartFunction*, std::string> functionId;
		std::unordered_map<std::string, size_t> idCounts;
		std::vector<std::string> functionIds;
		functionIds.reserve(allFunctions.size());
		for (const auto* function : allFunctions) {
			if (function == nullptr) {
				functionIds.emplace_back();
				continue;
			}
			const auto size = (uint64_t)std::max<int64_t>(0, function->Size());
			const auto idBase = std::format("fn:{:#x}:{:#x}:{}:{}:{}", function->Address(), size, function->Class().Library().url,
				function->Class().Id(), function->Name());
			const auto ordinal = ++idCounts[idBase];
			const auto id = ordinal == 1 ? idBase : std::format("{}#{}", idBase, ordinal);
			functionIds.push_back(id);
			functionId.try_emplace(function, id);
		}
		const auto idOf = [&](const DartFunction* function) -> std::optional<std::string> {
			if (function == nullptr)
				return std::nullopt;
			if (const auto found = functionId.find(function); found != functionId.end())
				return found->second;
			return std::nullopt;
		};
		std::ostringstream facts;
		facts << "{\n  \"format\": \"decomplutter-function-facts-v1\",\n";
		facts << "  \"retained_function_count\": " << allFunctions.size() << ",\n  \"functions\": [\n";
		for (size_t index = 0; index < allFunctions.size(); ++index) {
			const auto* dartFn = allFunctions[index];
			if (dartFn == nullptr)
				continue;
			const auto& library = dartFn->Class().Library();
			const auto size = (uint64_t)std::max<int64_t>(0, dartFn->Size());
			const auto& id = functionIds[index];
			const auto codeIt = codeOfFunction.find(const_cast<DartFunction*>(dartFn));
			const bool inlined = inlineClosureParentOf.contains(dartFn);
			const bool emitted = (codeIt != codeOfFunction.end() && codeIt->second.declaration.has_value()) || inlined;
			const bool decompiled = codeIt != codeOfFunction.end() && codeIt->second.decompiledBody.has_value();
			const bool hasAssembly = codeIt != codeOfFunction.end() && !codeIt->second.asmComments.empty();
			const bool hasUnknownArguments = codeIt != codeOfFunction.end() && decompiled
				&& std::ranges::any_of(codeIt->second.decompiledBody->statements, &DartText::HasUnknownArguments);
			const bool structuredBody = inlined || (decompiled && !hasUnknownArguments && codeIt != codeOfFunction.end()
				&& codeIt->second.stats.unwrittenKinds.empty() && codeIt->second.addrsOfFunctionsToAdd.empty());
			const auto stringArray = [](const auto& values) {
				std::string text = "[";
				for (const auto& value : values)
					text += (text.size() == 1 ? "" : ", ") + jsonQuote(value);
				return text + "]";
			};
			const auto addressArray = [&] {
				std::string text = "[";
				if (codeIt != codeOfFunction.end())
					for (const auto address : codeIt->second.addrsOfFunctionsToAdd)
						text += (text.size() == 1 ? "" : ", ") + std::to_string(address);
				return text + "]";
			}();
			const auto callDependencies = [&] {
				std::vector<std::string> edges;
				if (codeIt != codeOfFunction.end() && codeIt->second.decompiledBody) {
					for (const auto* target : codeIt->second.decompiledBody->namedFunctions)
						if (const auto targetId = idOf(target))
							edges.push_back(std::format("{{\"target\":{},\"status\":\"internal\",\"kind\":\"named\",\"evidence\":\"DartEmitter.namedFunctions\"}}", jsonQuote(*targetId)));
						else
							edges.push_back("{\"target\":\"unknown-function\",\"status\":\"unresolved_gap\",\"kind\":\"named\",\"evidence\":\"DartEmitter.namedFunctions\"}");
				}
				if (codeIt != codeOfFunction.end())
					for (const auto address : codeIt->second.addrsOfFunctionsToAdd) {
						auto* target = app.FunctionStartingAt(address);
						if (target != nullptr && target->AsFunction() != nullptr)
							if (const auto targetId = idOf(target->AsFunction()))
								edges.push_back(std::format("{{\"target\":{},\"status\":\"internal\",\"kind\":\"address\",\"address\":{},\"evidence\":\"FunctionCode.addrsOfFunctionsToAdd\"}}", jsonQuote(*targetId), address));
							else
								edges.push_back(std::format("{{\"target\":{},\"status\":\"unresolved_gap\",\"kind\":\"address\",\"address\":{},\"evidence\":\"FunctionCode.addrsOfFunctionsToAdd\"}}", jsonQuote(std::format("addr:{:#x}", address)), address));
						else
							edges.push_back(std::format("{{\"target\":{},\"status\":\"unresolved_gap\",\"kind\":\"address\",\"address\":{},\"evidence\":\"FunctionCode.addrsOfFunctionsToAdd\"}}", jsonQuote(std::format("addr:{:#x}", address)), address));
					}
				std::sort(edges.begin(), edges.end());
				std::string text = "[";
				for (const auto& edge : edges)
					text += (text.size() == 1 ? "" : ", ") + edge;
				return text + "]";
			}();
			const auto effectFacts = [&] {
				std::string text = "{\"structured_body\":" + std::string(structuredBody ? "true" : "false")
					+ ",\"calls_init_async\":" + std::string(codeIt != codeOfFunction.end() && codeIt->second.dartFn->GetAnalyzedData() && std::ranges::any_of(codeIt->second.dartFn->GetAnalyzedData()->il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; }) ? "true" : "false")
					+ ",\"unwritten_kinds\":" + (codeIt != codeOfFunction.end() ? stringArray(codeIt->second.stats.unwrittenKinds) : "[]")
					+ ",\"named_function_count\":" + std::to_string(codeIt != codeOfFunction.end() && codeIt->second.decompiledBody ? codeIt->second.decompiledBody->namedFunctions.size() : 0)
					+ ",\"unknown_address_count\":" + std::to_string(codeIt != codeOfFunction.end() ? codeIt->second.addrsOfFunctionsToAdd.size() : 0)
					+ "}";
				return text;
			}();
			std::string dartFile;
			if (const auto file = fileOfLibrary.find(&library); file != fileOfLibrary.end()) {
				const auto relative = file->second.lexically_relative(dartDir);
                const auto relativePath = relative.generic_string();
                dartFile = (relative.empty() || relativePath.starts_with("..")) ? file->second.filename().generic_string() : relativePath;
			}
			if (recoveredSourceFunctions.contains(dartFn))
				dartFile = "recovered.dart";
			if (inlined)
				if (const auto parent = inlineClosureParentOf.find(dartFn); parent != inlineClosureParentOf.end())
					if (const auto file = fileOfLibrary.find(&parent->second->Class().Library()); file != fileOfLibrary.end())
						dartFile = file->second.lexically_relative(dartDir).generic_string();
			const auto status = library.isInternal ? "internal_library" : dartFn->Size() == 0 ? "no_code" : decompiled ? "source_emitted" : emitted ? "source_emitted_body_unresolved" : hasAssembly ? "assembly_only" : "unresolved";
			const auto signatureStatus = dartFn->Size() == 0 ? "no_code" : inlined ? "known" : codeIt != codeOfFunction.end() && codeIt->second.declaration ? "known" : "unknown";
			const auto bodyStatus = dartFn->Size() == 0 ? "no_code" : inlined ? "inline_decompiled" : decompiled ? "decompiled" : hasAssembly ? "assembly_only" : "unknown";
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
				<< "      \"signature_text\": " << jsonQuote(inlined ? inlineClosureDeclarationOf.at(dartFn) : codeIt != codeOfFunction.end() && codeIt->second.declaration ? codeIt->second.declaration->text : "") << ",\n"
				<< "      \"body_status\": " << jsonQuote(bodyStatus) << ",\n"
				<< "      \"source_embedded\": " << (inlined ? "true" : "false") << ",\n"
				<< "      \"structured_body\": " << (structuredBody ? "true" : "false") << ",\n"
				<< "      \"unwritten_kinds\": " << (codeIt != codeOfFunction.end() ? stringArray(codeIt->second.stats.unwrittenKinds) : "[]") << ",\n"
				<< "      \"unnamed_call_addresses\": " << addressArray << ",\n"
				<< "      \"call_status\": \"inventoried\",\n"
				<< "      \"effect_status\": \"inventoried\",\n"
				<< "      \"call_dependencies\": " << callDependencies << ",\n"
				<< "      \"effect_facts\": " << effectFacts << ",\n"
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
	for (const auto* code : firstCopies) {
		for (const auto outcome : code->stats.outcomes)
			++countOfOutcome[outcome];
		countUnwrittenCode(code->stats.unwrittenKinds, code->dartFn->Address(), unwrittenCode);
	}
	printDecompilationStats(countOfOutcome, unwrittenCode);
#endif
}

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
#include "DispatchTableText.h"
#include "FunctionCode.h"
#include "FunctionInstructions.h"
#include "MixinMembers.h"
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

std::string lostNameComment(const DartFunction& dartFn)
{
	return dartFn.IsNameCertain() ? "" : "// The app lacks this member's name: the one below is a guess, rarely wrong\n";
}

// Returns `const joined = _joined;` or `get setState2 => _setState;`. Both equal a tear-off of the private function, unlike a function that calls it.
std::string publicNameDeclaration(const DartFunction& dartFn)
{
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const auto prefix = func.is_static() && !dartFn.Class().IsTopClass() ? "static " : "";
	const auto& name = dartFn.NameInOtherLibraries();
	return prefix + (func.is_static() && !func.IsGetterFunction() ? "const " + name + " = " : "get " + name + " => ") + dartFn.Name() + ";";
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
	DartFunctionSource source{
		.dartFn = code.dartFn,
		.creationNumber = code.creationNumber,
		.comments = "\n" + sourceComment(dartFn.NamedFunction()) + lostNameComment(dartFn) + addressComment(dartFn),
		.declaration = signature.text,
		.declarationWithoutReturnType = code.declarationWithoutReturnType.value_or(DartCode{}).text,
		.opening = (marker.empty() ? "" : " " + marker) + opening,
		.declarationsAboveClosures = Util::IndentedByTwo(code.declarationsAboveClosures),
		.body = body + (isFieldInitializer ? "})();\n" : isConstructorWithoutBody ? "" : "}\n"),
		.references = { .namedClasses = signature.namedClasses },
		.nameOfClosure = code.NameOfClosure(),
	};
	if (decompiledBody) {
		source.references.AddReferencesOf({ "", decompiledBody->namedClasses, decompiledBody->namedFunctions, decompiledBody->namedTopLevelVariables, decompiledBody->deferredImports, decompiledBody->usesMathLibrary });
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
	return std::format("\n{}{}// {}\n{}", lostNameComment(dartFn), addressComment(dartFn), head.str(), dedentedByTwo(asmComments(asmBody)));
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
	// For a mixin: the functions of classes made for a `with` that have the same Dart as one in `functions`.
	std::vector<DartFunction*> equalFunctions;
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
	if (!dartFn.HasFunctionObject() || dartFn.MergedWith() != nullptr)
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
		if (dartFn->HasFunctionObject()) {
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

std::unordered_map<const DartClass*, std::vector<FieldDeclaration>> fieldDeclarations(const std::vector<DartFile>& dartFiles, ClassesWithFields& classes, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction,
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
	std::unordered_map<const DartClass*, std::vector<FieldDeclaration>> fieldsOfClass;
	for (const auto& dartFile : dartFiles)
		for (const auto& dartClass : dartFile.classes)
			if (dartClass.classOfFields != nullptr) {
				const auto constructors = generativeConstructors(*dartClass.classOfFields);
				const auto valueOfField = fieldValuesOfAllConstructors(*dartClass.classOfFields, fieldsOfConstructors(constructors, codeOfFunction), classes);
				if (!valueOfField.empty())
					for (auto* constructor : constructors) {
						const auto& code = codeOfFunction.at(constructor);
						dartSources.insert_or_assign(constructor, dartFunctionSource(code, withoutFieldValues(*code.decompiledBody, valueOfField)));
					}
				fieldsOfClass.emplace(dartClass.classOfFields, dartFieldDeclarations(*dartClass.classOfFields, dartClass.initializedFields, valueOfField, classes));
			}
	return fieldsOfClass;
}

void addFieldsAndMixinMembers(DartClassSource& dartClass, const std::vector<FieldDeclaration>& fields, const MixinMembers& mixinMembers)
{
	for (const auto& [code, offset] : fields)
		if (!offset || !mixinMembers.replacedFields.contains({ dartClass.classOfFields, *offset }))
			dartClass.declarations.push_back(code);
	std::erase_if(dartClass.functions, [&](const DartFunction* dartFn) { return mixinMembers.replacedFunctions.contains(dartFn); });
	const auto added = mixinMembers.addedToMixin.find(dartClass.classOfFields);
	if (added == mixinMembers.addedToMixin.end())
		return;
	std::ranges::copy(added->second.declarations, std::back_inserter(dartClass.declarations));
	std::ranges::copy(added->second.functions, std::back_inserter(dartClass.functions));
	dartClass.equalFunctions = added->second.equalFunctions;
}

std::vector<const FunctionCode*> codeWithClosures(const std::vector<DartFunction*>& functions, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction)
{
	std::vector<const FunctionCode*> codes;
	const std::function<void(const FunctionCode&)> add = [&](const FunctionCode& code) {
		codes.push_back(&code);
		std::ranges::for_each(code.closures, add);
	};
	for (const auto* dartFn : functions)
		add(codeOfFunction.at(dartFn));
	return codes;
}

std::vector<DartFile> filesOfLibraries(const std::vector<DartLibrary*>& libs, const std::filesystem::path& dartDir, const std::unordered_map<const DartClass*, ClassHead>& headOfClass,
	const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated)
{
	std::unordered_set<std::string> takenPaths;
	std::vector<DartFile> dartFiles;
	for (auto dartLib : libs) {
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
		for (auto dartCls : classesOfFile)
			std::ranges::move(classSources(*dartCls, headOfClass.at(dartCls), dartSources, isObfuscated), std::back_inserter(dartClasses));

		if (!dartClasses.empty())
			dartFiles.push_back({ out_file, dartLib, std::move(dartClasses) });
	}
	return dartFiles;
}

std::set<const DartClass*> classesNamedByTypedef(const std::vector<const FunctionCode*>& codes, const std::vector<DartFile>& dartFiles)
{
	std::set<const DartClass*> aliasedClasses;
	const auto addClassesNamedIn = [&](const DartCode& code, const DartLibrary& library) {
		std::ranges::copy_if(code.namedClasses, std::inserter(aliasedClasses, aliasedClasses.end()),
			[&](const DartClass* named) { return &named->Library() != &library && named->NameInOtherLibraries() != named->Name(); });
	};
	for (const auto* code : codes) {
		aliasedClasses.insert(code->classesAliasedInComments.begin(), code->classesAliasedInComments.end());
		if (code->declaration)
			addClassesNamedIn(*code->declaration, code->dartFn->Class().Library());
		if (code->declaration && code->decompiledBody)
			aliasedClasses.insert(code->decompiledBody->aliasedClasses.begin(), code->decompiledBody->aliasedClasses.end());
	}
	for (const auto& dartFile : dartFiles)
		for (const auto& dartClass : dartFile.classes) {
			if (dartClass.header)
				addClassesNamedIn(*dartClass.header, *dartFile.library);
			for (const auto& declaration : dartClass.declarations)
				addClassesNamedIn(declaration, *dartFile.library);
		}
	return aliasedClasses;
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
			for (const auto& functions : { dartClass.functions, dartClass.equalFunctions })
				for (const auto* dartFn : functions)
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
		if (dartClass.header)
			code.text += "}\n";
	}
	return code;
}

} // namespace

std::vector<DartFunction*> DartDumper::outermostFunctions(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures)
{
	const bool isObfuscated = app.IsObfuscated();
	std::vector<DartFunction*> functions;
	for (const auto* dartLib : app.libs)
		for (auto* dartCls : dartLib->classes)
			std::ranges::copy_if(dartCls->Functions(), std::back_inserter(functions), [&](const DartFunction* dartFn) { return isWrittenInDartFolder(*dartFn, isObfuscated); });

	std::ranges::copy_if(app.AllFunctions(), std::back_inserter(functions), [&](DartFunction* dartFn) { return !isWrittenInDartFolder(*dartFn, isObfuscated) && dartFn->GetAnalyzedData() != nullptr; });
	std::unordered_set<const DartFunction*> functionsInsideOthers;
	for (const auto& closuresInside : std::views::values(closures))
		functionsInsideOthers.insert(closuresInside.begin(), closuresInside.end());
	std::erase_if(functions, [&](const DartFunction* dartFn) { return functionsInsideOthers.contains(dartFn); });
	return functions;
}

std::unordered_map<const DartClass*, ClassHead> DartDumper::classHeads(const std::unordered_set<const DartClass*>& mixins)
{
	auto enumConstantsByCid = enumConstants();
	std::unordered_map<const DartClass*, ClassHead> headOfClass;
	const bool isObfuscated = app.IsObfuscated();
	const auto fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	for (auto dartLib : app.libs) {
		for (auto dartCls : dartLib->classes) {
			const bool isDeclared = isDeclaredInDartFolder(*dartCls, isObfuscated);
			if (!isDeclared && std::ranges::none_of(dartCls->Functions(), [&](const DartFunction* dartFn) { return dartFn->Size() > 0 && isWrittenInDartFolder(*dartFn, isObfuscated); }))
				continue;
			const bool isTopLevel = dartCls->IsTopClass() || dartCls->Ptr() == dart::Class::null();
			const bool isEnum = dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class();
			auto header = isTopLevel ? std::optional<DartCode>(DartCode{}) : isDeclared ? dartClassHeader(*dartCls, *app.TypeDb(), mixins.contains(dartCls)) : std::nullopt;
			headOfClass.emplace(dartCls, ClassHead{ isTopLevel, isDeclared && isEnum ? enumDeclarations(*dartCls, enumConstantsByCid[dartCls->Id()], fieldsConstructorOfClassId) : std::vector<DartCode>{}, std::move(header) });
		}
	}
	return headOfClass;
}

ClassesWithFields DartDumper::classesWithFields(const std::vector<const FunctionCode*>& codes, const std::unordered_map<const DartClass*, ClassHead>& headOfClass, const std::unordered_set<const DartClass*>& mixins)
{
	ClassesWithFields classes{ .typeDb = *app.TypeDb() };
	for (const DartClass* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->HasConstantObject())
			for (; dartCls != nullptr; dartCls = dartCls->Parent())
				classes.classesWithInlinedConstructor.insert(dartCls);
	for (const auto* code : codes) {
		const bool isWrittenAsDart = code->declaration && code->decompiledBody;
		for (const auto& call : code->fieldsConstructorCalls)
			classes.constructorCallsOfClass[call.cls].push_back({ .passedFields = call.passedFields, .isInComment = !isWrittenAsDart });
		classes.classesWithInlinedConstructor.insert(code->classesWithInlinedConstructor.begin(), code->classesWithInlinedConstructor.end());
		if (isWrittenAsDart) {
			const auto& body = *code->decompiledBody;
			classes.fieldAccessors.insert(body.fieldAccessors.begin(), body.fieldAccessors.end());
			classes.fieldValueClasses.insert(body.fieldValueClasses.begin(), body.fieldValueClasses.end());
		}
	}
	for (const auto* dartLib : app.libs)
		for (const auto* dartCls : dartLib->classes)
			if (const auto head = headOfClass.find(dartCls); head != headOfClass.end() && head->second.header && !head->second.isTopLevel) {
				classes.declaredClasses.insert(dartCls);
				if (!mixins.contains(dartCls) && !classHierarchy(*dartCls, *app.TypeDb()).superclasses.empty())
					classes.superclassOfClass.emplace(dartCls, dartCls->ExtendedClass());
			}
	return classes;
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
	const auto closures = closuresByParent(closureLoaders());
	const auto numberedNameOfClosure = numberedClosureNames(closures);
	const bool isObfuscated = app.IsObfuscated();

#ifndef NO_CODE_ANALYSIS
	auto context = decompilationContext(isObfuscated, closures, numberedNameOfClosure);
#endif
	for (auto* dartCls : app.classes)
		if (dartCls != nullptr)
			dartCls->FindSourceFields();

	const auto parametersOfSelector = parametersOfSelectors();

	std::unordered_set<const DartClass*> mixins;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dart::Class::Handle(dartCls->Mixin()->Ptr()).is_mixin_class())
			mixins.insert(dartCls->Mixin());

	const auto headOfClass = classHeads(mixins);
	auto functions = outermostFunctions(closures);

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
#else
	const std::function<FunctionCode(DartFunction*, std::vector<DartFunction*>)> codeWithoutAnalysis = [&](DartFunction* dartFn, std::vector<DartFunction*> enclosing) {
		FunctionCode code{ .dartFn = dartFn, .declaration = declarationOf(*dartFn, {}), .declarationWithoutReturnType = declarationOf(*dartFn, { .omitsReturnType = true }) };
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

	const auto codes = codeWithClosures(functions, codeOfFunction);
	std::unordered_map<const DartFunction*, const FunctionCode*> firstCopyOfFunction;
	std::unordered_map<DartFunction*, DartFunctionSource> dartSources;
	std::set<const DartFunction*> privateFunctionsOfOtherLibraries;
	for (const auto* code : codes) {
		firstCopyOfFunction.emplace(code->dartFn, code);
		privateFunctionsOfOtherLibraries.insert(code->privateFunctionsOfOtherLibraries.begin(), code->privateFunctionsOfOtherLibraries.end());
		declareVariablesWithoutFieldObject(code->staticFieldsInComments);
		if (code->declaration)
			dartSources.try_emplace(code->dartFn, dartFunctionSource(*code, code->decompiledBody));
		if (code->declaration && code->decompiledBody)
			declareVariablesWithoutFieldObject(code->decompiledBody->namedTopLevelVariables);
	}
	auto classes = classesWithFields(codes, headOfClass, mixins);

	auto dartFiles = filesOfLibraries(app.libs, dartDir, headOfClass, dartSources, isObfuscated);

	const auto fieldsOfClass = fieldDeclarations(dartFiles, classes, codeOfFunction, dartSources);
	const auto mixinMembers = FindMixinMembers(app.classes, fieldsOfClass, codeOfFunction, *app.TypeDb(), dartSources);
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			if (dartClass.classOfFields != nullptr)
				addFieldsAndMixinMembers(dartClass, fieldsOfClass.at(dartClass.classOfFields), mixinMembers);
	const auto abstractMembers = AbstractMembers(codeOfFunction, app.classes, mixinMembers);
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : dartFile.classes)
			if (const auto members = abstractMembers.find(dartClass.classOfFields); members != abstractMembers.end())
				std::ranges::copy(members->second, std::back_inserter(dartClass.declarations));
	const auto aliasedClasses = classesNamedByTypedef(codes, dartFiles);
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
		auto source = sourceWithClosures(dartSources.at(dartFn), surroundingLibrary);
		if (privateFunctionsOfOtherLibraries.contains(dartFn))
			source.text += "\n// Added because code outside this library names this private function\n" + publicNameDeclaration(*dartFn) + "\n";
		return source;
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
	std::unordered_map<const DartLibrary*, std::filesystem::path> fileOfLibrary;
	for (const auto& dartFile : dartFiles)
		fileOfLibrary.emplace(dartFile.library, dartFile.path);
	std::set<std::string> importedUris;
	std::set<int64_t> offsetsInDispatchTableText;
	std::set<uint64_t> writtenAddrs;
	for (const auto& [path, library, dartClasses] : dartFiles) {
		std::set<int64_t> offsetsInFile;
		for (const auto& dartClass : dartClasses)
			for (const auto& functionsOfClass : { dartClass.functions, dartClass.functionsWithoutDart, dartClass.equalFunctions })
				for (const auto* dartFn : functionsOfClass)
					for (const auto* code : withWrittenClosures(*firstCopyOfFunction.at(dartFn))) {
						writtenAddrs.insert(code->dartFn->Address());
						offsetsInFile.insert(code->offsetsOfUnknownMethods.begin(), code->offsetsOfUnknownMethods.end());
					}
		const auto code = codeOfClasses(dartClasses, sourceOf, commentsAndClosuresOf);
		const auto namesOfImport = importedNames(path, *library, code.namedClasses, aliasedClasses, code.namedFunctions, code.namedTopLevelVariables, fileOfLibrary, classes.declaredClasses, dartSources, isObfuscated);
		for (const auto& [uri, _] : namesOfImport)
			importedUris.insert(uri);
		std::string deferredImports;
		for (const auto& [prefix, importedLibrary] : code.deferredImports) {
			const auto uri = uriOfDeferredImport(path, *importedLibrary, fileOfLibrary);
			deferredImports += std::format("import '{}' deferred as {};\n", uri, prefix);
			if (importedLibrary->isInternal)
				importedUris.insert(uri);
		}
		std::filesystem::create_directories(path.parent_path());
		std::ofstream(path) << (offsetsInFile.empty() ? "" : "// What `x.method_N()`, or `GDT[cid_x0 + N]` without a single name, runs is in dispatch_table.txt, at N + the class id of x\n")
			<< (code.usesMathLibrary ? "import 'dart:math' as math;\n" : "") << importDirectives(namesOfImport) << deferredImports << commentOnClassesThatCantBeImported(code.namedClasses, isObfuscated) << code.text;
		offsetsInDispatchTableText.merge(offsetsInFile);
	}
	if (!offsetsInDispatchTableText.empty()) {
		std::vector<const DartClass*> classesWithoutWrittenId;
		std::ranges::copy_if(app.classes, std::back_inserter(classesWithoutWrittenId), [&](const DartClass* dartCls) { return dartCls != nullptr && dartCls->Library().ptr != nullptr && !dartCls->IsAbstract() && !headOfClass.contains(dartCls); });
		std::ofstream(dartDir / "dispatch_table.txt") << DispatchTableText(app, offsetsInDispatchTableText, writtenAddrs, classesWithoutWrittenId);
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

	// Keep a compact protocol-neutral effect inventory for callers that need to
	// inspect binary protocol paths. Product meanings such as command IDs,
	// status enums and byte order remain outside the native emitter.
	{
		const auto allFunctions = app.AllFunctions();
		std::ostringstream facts;
		facts << "{\n  \"format\": \"decomplutter-function-facts-v2\",\n"
			<< "  \"retained_function_count\": " << allFunctions.size() << ",\n  \"functions\": [\n";
		for (size_t index = 0; index < allFunctions.size(); ++index) {
			const auto* dartFn = allFunctions[index];
			const auto* analyzed = dartFn != nullptr ? const_cast<DartFunction*>(dartFn)->GetAnalyzedData() : nullptr;
			std::vector<std::string> effects;
			if (analyzed != nullptr) {
				const auto add = [&](std::string effect) { effects.push_back(std::move(effect)); };
				const auto compareOp = [](CompareInstr::Op op) -> std::string_view {
					switch (op) {
					case CompareInstr::Op::Cmp: return "cmp";
					case CompareInstr::Op::Cmn: return "cmn";
					case CompareInstr::Op::Tst: return "tst";
					case CompareInstr::Op::CompareNullableInts: return "nullable_ints";
					case CompareInstr::Op::Identical: return "identical";
					}
					return "unknown";
				};
				for (const auto& instruction : analyzed->il_insns) {
					const auto address = instruction->Start();
					const auto common = [&](std::string_view kind) {
						return std::format("{{\"kind\":{},\"address\":{},\"end\":{},", jsonQuote(kind), address, instruction->End());
					};
					switch (instruction->Kind()) {
					case ILInstr::Call: {
						auto* target = static_cast<CallInstr*>(instruction.get())->GetFunction();
						if (target != nullptr)
							add(common("direct_call") + "\"target_name\":" + jsonQuote(target->Name()) + "}");
						break;
					}
					case ILInstr::GdtCall:
						add(common("dispatch_call") + std::format("\"selector_offset\":{}}}", static_cast<GdtCallInstr*>(instruction.get())->Offset()));
						break;
					case ILInstr::LoadField: {
						auto* load = static_cast<LoadFieldInstr*>(instruction.get());
						add(common("field_read") + std::format("\"offset\":{},\"size\":{},\"known_smi\":{}}}", load->offset, load->size, load->isKnownSmi ? "true" : "false"));
						break;
					}
					case ILInstr::StoreField: {
						auto* store = static_cast<StoreFieldInstr*>(instruction.get());
						add(common("field_write") + std::format("\"offset\":{},\"size\":{}}}", store->offset, store->size));
						break;
					}
					case ILInstr::Compare: {
						auto* compare = static_cast<CompareInstr*>(instruction.get());
						add(common("compare") + std::format("\"operator\":{},\"width\":{},\"lhs\":{},\"rhs\":{}}}", jsonQuote(compareOp(compare->op)), compare->width, jsonQuote(compare->lhs.Name()), jsonQuote(compare->rhs.Name())));
						break;
					}
					case ILInstr::ConditionalBranch: {
						auto* branch = static_cast<ConditionalBranchInstr*>(instruction.get());
						add(common("conditional_branch") + std::format("\"form\":{},\"true_target\":{},\"false_target\":{}}}", jsonQuote(branch->ToString()), branch->trueTarget, branch->falseTarget));
						break;
					}
					default: break;
					}
				}
			}
			std::sort(effects.begin(), effects.end());
			const auto functionId = dartFn == nullptr ? std::string() : std::format("fn:{:#x}:{:#x}:{}:{}:{}",
				dartFn->Address(), std::max<int64_t>(0, dartFn->Size()), dartFn->Class().Library().url, dartFn->Class().Id(), dartFn->Name());
			facts << (index == 0 ? "    {\n" : ",\n    {")
				<< "\"id\": " << jsonQuote(functionId)
				<< ", \"library_url\": " << jsonQuote(dartFn == nullptr ? "" : dartFn->Class().Library().url)
				<< ", \"class_id\": " << (dartFn == nullptr ? 0 : dartFn->Class().Id())
				<< ", \"class_name\": " << jsonQuote(dartFn == nullptr ? "" : dartFn->Class().Name())
				<< ", \"name\": " << jsonQuote(dartFn == nullptr ? "" : dartFn->Name()) << ", \"protocol_effects\": [";
			for (size_t effect = 0; effect < effects.size(); ++effect)
				facts << (effect == 0 ? "" : ",") << effects[effect];
			facts << "]\n    }";
		}
		facts << "\n  ]\n}\n";
		std::ofstream(dartDir.parent_path() / "aot_function_facts.json") << facts.str();
	}


#ifndef NO_CODE_ANALYSIS
	std::map<EmitterOutcome, int> countOfOutcome;
	UnwrittenCodeCounts unwrittenCode;
	for (const auto* code : codes) {
		if (firstCopyOfFunction.at(code->dartFn) != code)
			continue;
		for (const auto outcome : code->stats.outcomes)
			++countOfOutcome[outcome];
		countUnwrittenCode(code->stats.unwrittenKinds, code->dartFn->Address(), unwrittenCode);
	}
	printDecompilationStats(countOfOutcome, unwrittenCode);
#endif
}

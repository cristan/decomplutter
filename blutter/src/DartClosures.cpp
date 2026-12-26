#include "pch.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartSignature.h"
#include "DartDumper.h"
#include "CodeAnalyzer.h"
#include "Util.h"
#include "DartApp.h"
#include <sstream>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <functional>

namespace {

// Returns the source of the closure with the name as a function expression,
// which starts like `(String arg0, String arg1) {` and has the comments before the closure's signature inside it.
std::string functionExpression(const std::string& name, const std::string& closureSource)
{
	std::istringstream lines(closureSource);
	std::string comments;
	std::string firstLine;
	while (std::getline(lines, firstLine) && (firstLine.empty() || firstLine.starts_with("//")))
		if (!firstLine.empty())
			comments += "\n  " + firstLine;
	std::string expression = firstLine.substr(firstLine.find(" " + name) + 1 + name.size()) + comments;
	for (std::string line; std::getline(lines, line);)
		expression += "\n" + line;
	return expression;
}

}  // namespace

bool isNonImplicitClosure(const DartFunction& dartFn)
{
	return dartFn.Ptr() != dart::Function::null() && dart::Function::Handle(dartFn.Ptr()).IsNonImplicitClosureFunction();
}

// Returns the function that a tear-off tears off or, when only the tear-off has code of its own, the tear-off. Null when neither has.
DartFunction* codeOfTearOff(const DartApp& app, const dart::Function& tearOff)
{
	const auto functionOf = [&](const dart::Function& func) -> DartFunction* {
		auto* fn = !func.IsNull() && func.HasCode() ? app.FunctionOf(func) : nullptr;
		return fn != nullptr && !fn->IsStub() && fn->AsFunction()->Ptr() == func.ptr() ? fn->AsFunction() : nullptr;
	};
	auto* target = functionOf(dart::Function::Handle(tearOff.parent_function()));
	return target != nullptr ? target : functionOf(tearOff);
}

static std::unique_ptr<VarValue> typeArgumentsValue(const DartApp& app, dart::TypeArgumentsPtr typeArguments)
{
	if (typeArguments == dart::TypeArguments::null())
		return std::make_unique<VarNull>();
	return std::make_unique<VarTypeArgument>(*app.TypeDb()->FindOrAdd(typeArguments));
}

VarClosure constantClosure(const DartApp& app, const dart::Closure& closure)
{
	const auto& function = dart::Function::Handle(closure.function());
	const auto typeArguments = closure.delayed_type_arguments();
	const size_t typeArgumentCount = typeArguments == dart::Object::empty_type_arguments().ptr() ? 0 : function.NumTypeParameters();
	return VarClosure(codeOfTearOff(app, function), typeArgumentCount, typeArgumentsValue(app, typeArguments), closure.ToCString());
}

// Returns whether the compiler made the function to get the tear-off of an instance method through the dispatch table.
bool isMethodExtractor(const DartFunction& dartFn)
{
	return dartFn.Ptr() != dart::Function::null() && dart::Function::Handle(dartFn.Ptr()).IsMethodExtractor();
}

// Returns the closures that dart/ writes in the file of another library than their own.
// closures has the closures to write inside each function, which puts them in that function's file.
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures)
{
	std::unordered_set<const DartFunction*> inOtherFiles;
	std::set<std::pair<const DartLibrary*, DartFunction*>> visited;
	const std::function<void(const DartLibrary*, DartFunction*)> visit = [&](const DartLibrary* fileLibrary, DartFunction* dartFn) {
		if (!visited.emplace(fileLibrary, dartFn).second)
			return;
		if (&dartFn->Class().Library() != fileLibrary)
			inOtherFiles.insert(dartFn);
		if (const auto it = closures.find(dartFn); it != closures.end())
			for (auto closure : it->second)
				visit(fileLibrary, closure);
	};
	for (auto parent : std::views::keys(closures))
		if (!isNonImplicitClosure(*parent))
			visit(&parent->Class().Library(), parent);
	return inOtherFiles;
}

// Returns the names of closures that aren't the first one in their function, numbered when an earlier one has the same name, such as `closure_0xda3a00_2`.
std::unordered_map<const DartFunction*, std::string> numberedClosureNames(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures)
{
	const auto inObjectOrder = [](const DartFunction* closure, const DartFunction* other) { return (intptr_t)closure->Ptr() < (intptr_t)other->Ptr(); };
	std::map<const DartFunction*, std::set<const DartFunction*>, decltype(inObjectOrder)> earlierClosuresOf(inObjectOrder);
	for (const auto& closuresInside : std::views::values(closures))
		for (const auto* closure : closuresInside)
			for (const auto* other : closuresInside)
				if (inObjectOrder(other, closure))
					earlierClosuresOf[closure].insert(other);
	std::unordered_map<const DartFunction*, std::string> names;
	for (const auto& [closure, earlierClosures] : earlierClosuresOf) {
		const auto unnumberedName = closureName(*closure, {});
		auto name = unnumberedName;
		for (int number = 2; std::ranges::any_of(earlierClosures, [&](const DartFunction* earlier) { return closureName(*earlier, names) == name; }); ++number)
			name = std::format("{}_{}", unnumberedName, number);
		names.emplace(closure, name);
	}
	return names;
}

// Returns the names of the closures written inside one function.
// Leaves out names that aren't Dart, such as `#ffiClosure9`.
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure)
{
	std::unordered_map<const DartFnBase*, std::string> names;
	for (const auto* closure : closures) {
		const auto name = closureName(*closure, numberedNameOfClosure);
		if (Util::IsDartIdentifier(name))
			names.emplace(closure, name);
	}
	return names;
}

// Returns the Dart source with the source of its closures inside it, and theirs inside them.
// An anonymous or capturing closure that the function's Dart uses once is written where it is used, as a function expression.
// A field initializer whose closures are all written that way, and that only returns a value, is written as the declaration of its field with that value.
// A closure of another library than surroundingLibrary, the library of the code it is written inside,
// starts with a comment with the URL of its library, such as `// from library package:localsend_app/util/send_ignore.dart`.
DartCode sourceWithClosures(const DartFunctionSource& source, const DartLibrary& surroundingLibrary)
{
	const auto& library = source.dartFn->Class().Library();
	DartCode result{ "", source.namedClasses, source.namedFunctions, source.namedTopLevelVariables, source.usesMathLibrary };
	auto dartOfClosure = source.nameOfClosure;
	std::string closuresText;
	for (const auto& closure : source.closures) {
		const CreatedClosure createdClosure{ closure.dartFn, closure.creationNumber };
		const auto closureSource = sourceWithClosures(closure, library);
		if ((isAnonymous(*closure.dartFn) || source.capturingClosures.contains(createdClosure)) && source.body.UseCount(createdClosure) == 1)
			dartOfClosure[createdClosure] = functionExpression(source.nameOfClosure.at(createdClosure), closureSource.text);
		else
			closuresText += Util::IndentedByTwo(closureSource.text);
		result.AddReferencesOf(closureSource);
	}
	result.text = (&library == &surroundingLibrary ? "" : "\n// from library " + source.dartFn->Class().DeclaringClass().Library().url)
		+ (source.declarationWithValue && closuresText.empty() ? source.declarationWithValue->WithClosures(dartOfClosure) : source.head + closuresText + source.body.WithClosures(dartOfClosure));
	return result;
}

std::vector<DartFunction*> closuresLoadedBy(const DartApp& app, const AnalyzedFnData& analyzed)
{
	const auto& pool = app.GetObjectPool();
	auto& obj = dart::Object::Handle();
	std::vector<DartFunction*> closures;
	for (const auto& asmText : analyzed.asmTexts.Data()) {
		if (asmText.dataType != AsmText::PoolOffset)
			continue;
		const auto idx = dart::ObjectPool::IndexFromOffset(asmText.poolOffset);
		if (pool.TypeAt(idx) != dart::ObjectPool::EntryType::kTaggedObject)
			continue;
		obj = pool.ObjectAt(idx);
		if (!obj.IsFunction() || !dart::Function::Cast(obj).IsNonImplicitClosureFunction())
			continue;
		if (auto* closure = app.FunctionOf(dart::Function::Cast(obj)); closure != nullptr && !closure->IsStub())
			closures.push_back(closure->AsFunction());
	}
	return closures;
}

// Returns the functions whose code loads each closure's Function object, which code does to create the closure.
std::unordered_map<DartFunction*, std::set<DartFunction*>> DartDumper::closureLoaders()
{
	std::unordered_map<DartFunction*, std::set<DartFunction*>> loaders;
	for (auto* dartFn : app.AllFunctions())
		if (const auto* analyzed = dartFn->GetAnalyzedData())
			for (auto* closure : closuresLoadedBy(app, *analyzed))
				loaders[closure].insert(dartFn);
	return loaders;
}

// Returns the closures to write inside each function, in address order: the closures whose parent function it is.
// When the parent function isn't known or isn't written, the closure goes inside every other function whose code loads its Function object.
std::unordered_map<DartFunction*, std::vector<DartFunction*>> DartDumper::closuresByParent(const std::unordered_map<DartFunction*, std::set<DartFunction*>>& loaders)
{
	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closures;
	for (auto* dartFn : app.AllFunctions()) {
		if (!isNonImplicitClosure(*dartFn))
			continue;
		if (dartFn->ParentFunction() != nullptr)
			closures[dartFn->ParentFunction()].push_back(dartFn);
		if (const auto it = loaders.find(dartFn); it != loaders.end() && (dartFn->ParentFunction() == nullptr || dartFn->ParentFunction()->GetAnalyzedData() == nullptr))
			for (auto loader : it->second)
				if (loader != dartFn)
					closures[loader].push_back(dartFn);
	}
	for (auto& [_, parentClosures] : closures)
		std::ranges::sort(parentClosures, {}, [](const DartFunction* closure) { return std::pair{ closure->Address(), (intptr_t)closure->Ptr() }; });
	return closures;
}

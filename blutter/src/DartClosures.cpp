#include "pch.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartSignature.h"
#include "DartDumper.h"
#include "CodeAnalyzer.h"
#include "Util.h"
#include "DartApp.h"
#include <sstream>
#include <regex>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <functional>

namespace {

// Returns the Dart with its use of the closure of the name replaced by the closure as a function expression,
// which starts like `(String arg0, String arg1) {` and has the comments before the closure's signature inside it.
std::string withClosureWrittenAtItsUse(const std::string& dart, const std::string& name, const std::string& closureSource)
{
	std::istringstream lines(closureSource);
	std::vector<std::string> comments;
	std::string firstLine;
	while (std::getline(lines, firstLine) && (firstLine.empty() || firstLine.starts_with("//")))
		if (!firstLine.empty())
			comments.push_back("  " + firstLine);
	std::vector<std::string> expressionLines{ firstLine.substr(firstLine.find(name) + name.size()) };
	expressionLines.insert(expressionLines.end(), comments.begin(), comments.end());
	for (std::string line; std::getline(lines, line);)
		expressionLines.push_back(line);
	std::smatch use;
	std::regex_search(dart, use, std::regex("\\b" + name + "\\b"));
	const auto lineStart = dart.rfind('\n', use.position()) + 1;
	const auto indentation = dart.substr(lineStart, dart.find_first_not_of(' ', lineStart) - lineStart);
	std::string expression = expressionLines.front();
	for (const auto& line : expressionLines | std::views::drop(1))
		expression += "\n" + (line.empty() ? "" : indentation + line);
	return use.prefix().str() + expression + use.suffix().str();
}

}  // namespace

bool isNonImplicitClosure(const DartFunction& dartFn)
{
	return dartFn.Ptr() != dart::Function::null() && dart::Function::Handle(dartFn.Ptr()).IsNonImplicitClosureFunction();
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

// Returns the names of closures that share an address with an earlier closure in the same function, numbered when names clash, such as `closure_0xda3a00_2`.
std::unordered_map<const DartFunction*, std::string> numberedClosureNames(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures)
{
	const auto inObjectOrder = [](const DartFunction* closure, const DartFunction* other) { return (intptr_t)closure->Ptr() < (intptr_t)other->Ptr(); };
	std::map<const DartFunction*, std::set<const DartFunction*>, decltype(inObjectOrder)> earlierClosuresAtAddress(inObjectOrder);
	for (const auto& closuresInside : std::views::values(closures))
		for (const auto* closure : closuresInside)
			for (const auto* other : closuresInside)
				if (inObjectOrder(other, closure) && other->Address() == closure->Address())
					earlierClosuresAtAddress[closure].insert(other);
	std::unordered_map<const DartFunction*, std::string> names;
	for (const auto& [closure, earlierClosures] : earlierClosuresAtAddress) {
		const auto unnumberedName = closureName(*closure, {});
		auto name = unnumberedName;
		for (int number = 2; std::ranges::any_of(earlierClosures, [&](const DartFunction* earlier) { return closureName(*earlier, names) == name; }); ++number)
			name = std::format("{}_{}", unnumberedName, number);
		names.emplace(closure, name);
	}
	return names;
}

// Returns the names of the closures written inside one function.
// Leaves out names that aren't Dart, such as `#ffiClosure9`, and names that several of the closures have.
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure)
{
	std::unordered_map<const DartFnBase*, std::string> names;
	for (const auto* closure : closures) {
		const auto name = closureName(*closure, numberedNameOfClosure);
		if (Util::IsDartIdentifier(name) && std::ranges::count(closures, name, [&](const DartFunction* other) { return closureName(*other, numberedNameOfClosure); }) == 1)
			names.emplace(closure, name);
	}
	return names;
}

// Returns the Dart source of dartFn with the source of its closures inside it, and theirs inside them,
// leaving out a closure that dartFn is itself written inside.
// An anonymous closure that the Dart of dartFn names once is written where it is named, as a function expression.
// A field initializer whose closures are all written that way, and that only returns a value, is written as the declaration of its field with that value.
// A closure of another library than surroundingLibrary, the library of the code it is written inside,
// starts with a comment with the URL of its library, such as `// from library package:localsend_app/util/send_ignore.dart`.
DartCode sourceWithClosures(DartFunction* dartFn, const DartLibrary& surroundingLibrary, const std::unordered_map<DartFunction*, DartFunctionSource>& sources,
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures, const std::unordered_map<const DartFunction*, std::string>& numberedNameOfClosure,
	std::vector<DartFunction*> enclosing)
{
	const auto& source = sources.at(dartFn);
	const auto& library = dartFn->Class().Library();
	DartCode result{ "", source.namedClasses, source.namedFunctions, source.namedTopLevelVariables };
	auto body = source.body;
	auto declarationWithValue = source.declarationWithValue;
	std::string closuresText;
	enclosing.push_back(dartFn);
	if (const auto it = closures.find(dartFn); it != closures.end())
		for (auto closure : it->second)
			if (sources.contains(closure) && std::ranges::find(enclosing, closure) == enclosing.end()) {
				auto closureSource = sourceWithClosures(closure, library, sources, closures, numberedNameOfClosure, enclosing);
				const auto name = closureName(*closure, numberedNameOfClosure);
				const auto isUsedOnce = [&] {
					const std::regex use("\\b" + name + "\\b");
					return std::distance(std::sregex_iterator(body.begin(), body.end(), use), std::sregex_iterator()) == 1;
				};
				if (isAnonymous(*closure) && isUsedOnce()) {
					body = withClosureWrittenAtItsUse(body, name, closureSource.text);
					if (declarationWithValue)
						declarationWithValue = withClosureWrittenAtItsUse(*declarationWithValue, name, closureSource.text);
				}
				else
					closuresText += Util::IndentedByTwo(closureSource.text);
				result.namedClasses.merge(closureSource.namedClasses);
				result.namedFunctions.merge(closureSource.namedFunctions);
				result.namedTopLevelVariables.merge(closureSource.namedTopLevelVariables);
			}
	result.text = (&library == &surroundingLibrary ? "" : "\n// from library " + library.url)
		+ (declarationWithValue && closuresText.empty() ? *declarationWithValue : source.head + closuresText + body);
	return result;
}

// Returns the functions whose code loads each closure's Function object, which code does to create the closure.
std::unordered_map<DartFunction*, std::set<DartFunction*>> DartDumper::closureLoaders()
{
	std::unordered_map<DartFunction*, std::set<DartFunction*>> loaders;
	const auto& pool = app.GetObjectPool();
	auto& obj = dart::Object::Handle();
	for (auto* dartFn : app.AllFunctions()) {
		const auto analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr)
			continue;
		for (const auto& asmText : analyzed->asmTexts.Data()) {
			if (asmText.dataType != AsmText::PoolOffset)
				continue;
			const auto idx = dart::ObjectPool::IndexFromOffset(asmText.poolOffset);
			if (pool.TypeAt(idx) != dart::ObjectPool::EntryType::kTaggedObject)
				continue;
			obj = pool.ObjectAt(idx);
			if (!obj.IsFunction() || !dart::Function::Cast(obj).IsNonImplicitClosureFunction())
				continue;
			if (auto* closure = app.FunctionOf(dart::Function::Cast(obj)); closure != nullptr && !closure->IsStub())
				loaders[closure->AsFunction()].insert(dartFn);
		}
	}
	return loaders;
}

// Returns the closures to write inside each function, in address order: the closures whose parent function it is.
// A closure whose parent function isn't known or has no code goes inside every other function whose code loads the closure's Function object.
std::unordered_map<DartFunction*, std::vector<DartFunction*>> DartDumper::closuresByParent(const std::unordered_map<DartFunction*, std::set<DartFunction*>>& loaders)
{
	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closures;
	for (auto* dartFn : app.AllFunctions()) {
		if (!isNonImplicitClosure(*dartFn))
			continue;
		if (dartFn->ParentFunction() != nullptr)
			closures[dartFn->ParentFunction()].push_back(dartFn);
		else if (const auto it = loaders.find(dartFn); it != loaders.end())
			for (auto loader : it->second)
				if (loader != dartFn)
					closures[loader].push_back(dartFn);
	}
	for (auto& [_, parentClosures] : closures)
		std::ranges::sort(parentClosures, {}, [](const DartFunction* closure) { return std::pair{ closure->Address(), (intptr_t)closure->Ptr() }; });
	return closures;
}

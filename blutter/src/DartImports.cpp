#include "pch.h"
#include "DartImports.h"
#include "DartClassHeader.h"
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartApp.h"
#include <regex>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <filesystem>

namespace {

// Returns the URI to import the library at url from: package:flutter/<directory>.dart for a library in a directory of package:flutter/src/,
// such as package:flutter/widgets.dart for package:flutter/src/widgets/framework.dart, and url itself for others.
std::string uriToImport(const std::string& url)
{
	static const std::regex inSourceDirectory(R"(^package:flutter/src/([^/]+)/)");
	std::smatch directory;
	return std::regex_search(url, directory, inSourceDirectory) ? std::format("package:flutter/{}.dart", directory[1].str()) : url;
}

}  // namespace

// Returns the names that the Dart file at path, of library, imports, by the URI it imports them from,
// such as `FavoriteDevice` from `../model/persistence/favorite_device.dart` for LocalSend's favorites.dart.
// The file imports each of namedClasses that is of another library: from the class's file when dart/ declares it,
// or otherwise, when its library is of the Dart or Flutter SDK, from the URI that uriToImport returns for it, unless that is dart:core,
// which every library imports. A directory of package:flutter/src/ is imported from the library Flutter has for it,
// because Flutter moves classes between the files of a directory from one version to the next.
// It also imports each of namedFunctions and namedTopLevelVariables that is of another library and has a public name:
// from its file when dart/ writes it as Dart, such as `fn_0xa55274` from recovered.dart,
// or otherwise, when it is of the SDK or Flutter, from the URI that uriToImport returns for its library.
// It imports none of dart:core, which every library imports, nor of a private library of the SDK.
// In an obfuscated app it imports no function or variable of the SDK, as the obfuscator renamed some of them.
// It doesn't import a name that two declarations among namedClasses, namedFunctions and namedTopLevelVariables have, which the code can't tell apart,
// counting the members of an extension as one, the extension, which their calls name,
// nor the name of a class the file declares,
// nor a class that isNameableOutsideItsLibrary says other libraries can't name, unless it is one of aliasedClasses, which it imports by its typedef,
// nor classes such as void and dynamic,
// which aren't in a library of the snapshot. In an obfuscated app, most of Flutter's libraries got renamed URLs, so dart/ declares their classes.
std::map<std::string, std::set<std::string>> importedNames(const std::filesystem::path& path, const DartLibrary& library,
	const std::set<const DartClass*>& namedClasses, const std::set<const DartClass*>& aliasedClasses, const std::set<DartFunction*>& namedFunctions,
	const std::set<const DartField*>& namedTopLevelVariables, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary,
	const std::unordered_set<const DartClass*>& declaredClasses, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated)
{
	const auto functionName = [](const DartFunction& fn) {
		if (fn.Ptr() == dart::Function::null())
			return std::format("fn_{:#x}", fn.Address());
		const auto member = dart::Function::Handle(fn.Ptr()).is_extension_member() ? extensionMember(fn.Name()) : std::nullopt;
		return member ? member->extension : fn.Name();
	};
	const auto className = [&](const DartClass& dartCls) { return aliasedClasses.contains(&dartCls) && &dartCls.Library() != &library ? dartCls.NameInOtherLibraries() : dartCls.Name(); };
	std::unordered_map<std::string, int> declarationsWithName;
	for (const auto dartCls : namedClasses)
		declarationsWithName[className(*dartCls)]++;
	std::set<std::pair<std::string, const DartLibrary*>> functionDeclarations;
	for (const auto fn : namedFunctions)
		functionDeclarations.emplace(functionName(*fn), &fn->Class().Library());
	for (const auto& name : std::views::keys(functionDeclarations))
		declarationsWithName[name]++;
	for (const auto variable : namedTopLevelVariables)
		declarationsWithName[&variable->cls.Library() == &library ? variable->Name() : variable->NameInOtherLibraries()]++;
	for (const auto dartCls : library.classes)
		if (declaredClasses.contains(dartCls) && !namedClasses.contains(dartCls))
			declarationsWithName[dartCls->Name()]++;

	std::map<std::string, std::set<std::string>> namesOfImport;
	for (const auto dartCls : namedClasses) {
		const auto& classLibrary = dartCls->Library();
		const auto name = className(*dartCls);
		const bool isAliased = aliasedClasses.contains(dartCls);
		if ((&classLibrary == &library && declaredClasses.contains(dartCls)) || declarationsWithName.at(name) > 1 || (!isAliased && !isNameableOutsideItsLibrary(*dartCls, isObfuscated)))
			continue;
		if (const auto file = fileOfLibrary.find(&classLibrary); file != fileOfLibrary.end() && declaredClasses.contains(dartCls))
			namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
		else if (classLibrary.isInternal && classLibrary.ptr != nullptr && classLibrary.url != "dart:core" && hasSourceName(*dartCls, isObfuscated))
			namesOfImport[uriToImport(classLibrary.url)].insert(name);
	}
	const auto importTopLevelName = [&](const std::string& name, const DartLibrary& declaringLibrary, bool isInDartFile) {
		if (&declaringLibrary == &library || name.starts_with('_') || declarationsWithName.at(name) > 1)
			return;
		if (const auto file = fileOfLibrary.find(&declaringLibrary); file != fileOfLibrary.end() && isInDartFile)
			namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
		else if (declaringLibrary.isInternal && declaringLibrary.ptr != nullptr && declaringLibrary.url != "dart:core" && !declaringLibrary.url.starts_with("dart:_") && !isObfuscated)
			namesOfImport[uriToImport(declaringLibrary.url)].insert(name);
	};
	for (const auto fn : namedFunctions)
		importTopLevelName(functionName(*fn), fn->Class().Library(), dartSources.contains(fn));
	for (const auto variable : namedTopLevelVariables)
		importTopLevelName(variable->NameInOtherLibraries(), variable->cls.Library(), true);
	return namesOfImport;
}

// Returns the import directives of the names to import from each URI.
std::string importDirectives(const std::map<std::string, std::set<std::string>>& namesOfImport)
{
	std::string imports;
	for (const auto& [uri, names] : namesOfImport) {
		std::string shown;
		for (const auto& name : names)
			shown += (shown.empty() ? "" : ", ") + name;
		imports += std::format("import '{}' show {};\n", uri, shown);
	}
	return imports;
}

// Returns the pubspec.yaml of dart/. Its SDK constraint starts at the major and minor version of dartVersion, the app's Dart version,
// which makes that the language version of dart/. It depends on the packages of the Flutter SDK that importedUris are of,
// and on package:flutter when they include dart:ui, which comes with it.
std::string pubspec(std::string_view dartVersion, const std::set<std::string>& importedUris)
{
	std::set<std::string> flutterPackages;
	for (const auto& uri : importedUris) {
		if (uri == "dart:ui")
			flutterPackages.insert("flutter");
		else if (uri.starts_with("package:"))
			flutterPackages.insert(uri.substr(8, uri.find('/') - 8));
	}
	const auto minorEnd = dartVersion.find('.', dartVersion.find('.') + 1);
	auto yaml = std::format("name: decompiled\nenvironment:\n  sdk: ^{}.0\n", dartVersion.substr(0, minorEnd));
	if (!flutterPackages.empty())
		yaml += "dependencies:\n";
	for (const auto& package : flutterPackages)
		yaml += std::format("  {}:\n    sdk: flutter\n", package);
	return yaml;
}

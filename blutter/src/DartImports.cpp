#include "pch.h"
#include "DartImports.h"
#include "DartClassHeader.h"
#include "DartCode.h"
#include "DartApp.h"
#include <regex>
#include <ranges>
#include <map>
#include <set>
#include <unordered_set>
#include <filesystem>

namespace {

// Returns the URI to import the library at url from: package:flutter/<directory>.dart for a library in a directory of package:flutter/src/,
// such as package:flutter/widgets.dart for package:flutter/src/widgets/framework.dart, dart:io for dart:_http, and url itself for others.
std::string uriToImport(const std::string& url)
{
	if (url == "dart:_http")
		return "dart:io";
	static const std::regex inSourceDirectory(R"(^package:flutter/src/([^/]+)/)");
	std::smatch directory;
	return std::regex_search(url, directory, inSourceDirectory) ? std::format("package:flutter/{}.dart", directory[1].str()) : url;
}

std::string joined(const std::set<std::string>& names)
{
	std::string text;
	for (const auto& name : names)
		text += (text.empty() ? "" : ", ") + name;
	return text;
}

}  // namespace

// Returns the names that the Dart file at path, of library, imports, by the URI it imports them from,
// such as `FavoriteDevice` from `../model/persistence/favorite_device.dart` for LocalSend's favorites.dart.
// A class of package:flutter/src/ is imported from Flutter's public library, as Flutter moves classes between files from one version to the next.
// Leaves out a name that two declarations have, which the code can't tell apart. The members of an extension count as one, as calls name the extension.
// In an obfuscated app, it imports no function or variable from the SDK itself, as the obfuscator renamed some of them.
// Classes such as void and dynamic aren't in a library of the snapshot.
std::map<std::string, std::set<std::string>> importedNames(const std::filesystem::path& path, const DartLibrary& library,
	const std::set<const DartClass*>& namedClasses, const std::set<const DartClass*>& aliasedClasses, const std::set<DartFunction*>& namedFunctions,
	const std::set<const DartField*>& namedTopLevelVariables, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary,
	const std::unordered_set<const DartClass*>& declaredClasses, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated)
{
	const auto functionName = [&](const DartFunction& fn) {
		if (!fn.HasFunctionObject())
			return fn.NameFromAddress();
		const auto& func = dart::Function::Handle(fn.Ptr());
		const auto member = func.is_extension_member() ? extensionMember(fn.Name()) : std::nullopt;
		const auto& name = &fn.Class().Library() == &library ? fn.Name() : fn.NameInOtherLibraries();
		return member ? member->extension : func.IsSetterFunction() ? name.substr(0, name.size() - 1) : name;
	};
	const auto className = [&](const DartClass& dartCls) { return aliasedClasses.contains(&dartCls) && &dartCls.Library() != &library ? dartCls.NameInOtherLibraries() : dartCls.Name(); };
	const auto variableName = [&](const DartField& variable) {
		const auto member = extensionMember(variable.Name());
		return member ? member->extension : &variable.cls.Library() == &library ? variable.Name() : variable.NameInOtherLibraries();
	};
	std::unordered_map<std::string, int> declarationsWithName;
	for (const auto dartCls : namedClasses)
		declarationsWithName[className(*dartCls)]++;
	std::set<std::pair<std::string, const DartLibrary*>> topLevelDeclarations;
	for (const auto fn : namedFunctions)
		topLevelDeclarations.emplace(functionName(*fn), &fn->Class().Library());
	for (const auto variable : namedTopLevelVariables)
		topLevelDeclarations.emplace(variableName(*variable), &variable->cls.Library());
	for (const auto& name : std::views::keys(topLevelDeclarations))
		declarationsWithName[name]++;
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
		importTopLevelName(variableName(*variable), variable->cls.Library(), true);
	return namesOfImport;
}

std::string uriOfImport(const std::filesystem::path& path, const DartLibrary& importedLibrary, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary)
{
	const auto file = fileOfLibrary.find(&importedLibrary);
	return importedLibrary.isInternal || file == fileOfLibrary.end() ? uriToImport(importedLibrary.url) : file->second.lexically_relative(path.parent_path()).generic_string();
}

std::string importDirectives(const std::map<std::string, std::set<std::string>>& namesOfImport,
	const std::vector<std::pair<std::string, std::string>>& prefixedImports, const std::vector<std::pair<std::string, std::string>>& deferredImports, bool usesMathLibrary, std::string_view dartVersion)
{
	std::vector<std::pair<std::string, std::string>> directives;
	if (usesMathLibrary)
		directives.emplace_back("dart:math", "import 'dart:math' as math;\n");
	for (const auto& [uri, names] : namesOfImport)
		directives.emplace_back(uri, std::format("import '{}' show {};\n", uri, joined(names)));
	for (const auto& [uri, prefix] : prefixedImports) {
		directives.emplace_back(uri, std::format("import '{}' as {};\n", uri, prefix));
		// Importing dart:core with a prefix only would leave names such as `String` undefined.
		if (uri == "dart:core")
			directives.emplace_back(uri, "import 'dart:core';\n");
	}
	std::ranges::sort(directives.begin() + usesMathLibrary, directives.end());
	for (const auto& [uri, prefix] : deferredImports)
		directives.emplace_back(uri, std::format("import '{}' deferred as {};\n", uri, prefix));

	// From language version 3.13, dart format puts a blank line between `dart:`, `package:` and other URIs.
	const auto minor = std::stoi(std::string(dartVersion.substr(dartVersion.find('.') + 1)));
	const auto section = [](const std::string& uri) { return uri.starts_with("dart:") ? 0 : uri.starts_with("package:") ? 1 : 2; };
	std::string imports;
	for (size_t i = 0; i < directives.size(); ++i) {
		if (minor >= 13 && i > 0 && section(directives[i].first) != section(directives[i - 1].first))
			imports += "\n";
		imports += directives[i].second;
	}
	return imports;
}

// Returns comments such as `// Classes of dart:_internal that aren't imported: LateError`.
std::string commentOnClassesThatCantBeImported(const std::set<const DartClass*>& namedClasses, bool isObfuscated)
{
	std::map<std::string, std::set<std::string>> namesOfLibrary;
	for (const auto dartCls : namedClasses)
		if (dartCls->Library().ptr != nullptr && !isDeclaredInDartFolder(*dartCls, isObfuscated) && !isNameableOutsideItsLibrary(*dartCls, isObfuscated))
			namesOfLibrary[dartCls->Library().url].insert(dartCls->Name());
	std::string comment;
	for (const auto& [url, names] : namesOfLibrary)
		comment += std::format("// Classes of {} that aren't imported: {}\n", url, joined(names));
	return comment;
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

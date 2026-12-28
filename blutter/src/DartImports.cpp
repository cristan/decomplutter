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

std::optional<std::pair<std::string, std::string>> publicRuntimeImport(const DartClass& cls)
{
	if (!cls.IsInternal())
		return std::nullopt;
	static const std::unordered_map<std::string, std::pair<std::string, std::string>> imports{
		{ "_AsyncCompleter", { "dart:async", "Completer" } },
		{ "_BroadcastStreamController", { "dart:async", "StreamController" } },
		{ "_StreamController", { "dart:async", "StreamController" } },
		{ "_MultiStreamController", { "dart:async", "MultiStreamController" } },
		{ "_BufferingStreamSubscription", { "dart:async", "StreamSubscription" } },
		{ "_RandomAccessFile", { "dart:io", "RandomAccessFile" } },
		{ "_HttpClient", { "dart:io", "HttpClient" } },
		{ "_WebSocketImpl", { "dart:io", "WebSocket" } },
		{ "_File", { "dart:io", "File" } },
		{ "_Directory", { "dart:io", "Directory" } },
		{ "_CopyingBytesBuilder", { "dart:typed_data", "BytesBuilder" } },
		{ "_BytesBuilder", { "dart:typed_data", "BytesBuilder" } },
		{ "BytesBuilder", { "dart:typed_data", "BytesBuilder" } },
		{ "_ReceivePortImpl", { "dart:isolate", "ReceivePort" } },
	};
	const auto found = imports.find(cls.Name());
	return found == imports.end() ? std::nullopt : std::optional(found->second);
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
	const auto functionName = [](const DartFunction& fn) {
		if (fn.Ptr() == dart::Function::null())
			return fn.NameFromAddress();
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
		if (const auto runtimeImport = publicRuntimeImport(*dartCls)) {
			namesOfImport[runtimeImport->first].insert(runtimeImport->second);
			continue;
		}
		const bool isAliased = aliasedClasses.contains(dartCls);
		if (name == "WebResourceError" && classLibrary.url == "package:webview_flutter_platform_interface/src/types/web_resource_error.dart")
			if (const auto file = fileOfLibrary.find(&classLibrary); file != fileOfLibrary.end()) {
				namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
				continue;
			}
		const bool generatedDuplicate = declarationsWithName.at(name) > 1 && classLibrary.url.ends_with(".g.dart");
		if (generatedDuplicate)
			continue;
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
	if (std::ranges::any_of(namedClasses, [](const DartClass* cls) {
		return cls != nullptr && cls->Parent() != nullptr
			&& cls->Parent()->Library().url == "dart:ffi" && cls->Parent()->Name().ends_with("Struct") && cls->Fields().empty();
	}))
		namesOfImport["dart:ffi"].insert("Opaque");
	return namesOfImport;
}

// Returns the import directives of the names to import from each URI.
std::string importDirectives(const std::map<std::string, std::set<std::string>>& namesOfImport)
{
	std::string imports;
	for (const auto& [uri, names] : namesOfImport)
		imports += std::format("import '{}' show {};\n", uri, joined(names));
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
	static const std::set<std::string> flutterSdkPackages{
		"flutter", "flutter_localizations", "flutter_test", "flutter_web_plugins"
	};
	std::set<std::string> flutterPackages;
	std::set<std::string> nonSdkPackages;
	for (const auto& uri : importedUris) {
		if (uri == "dart:ui")
			flutterPackages.insert("flutter");
		else if (uri.starts_with("package:")) {
			const auto package = uri.substr(8, uri.find('/') - 8);
			if (flutterSdkPackages.contains(package))
				flutterPackages.insert(package);
			else
				nonSdkPackages.insert(package);
		}
	}
	const auto minorEnd = dartVersion.find('.', dartVersion.find('.') + 1);
	auto yaml = std::format("name: decompiled\nenvironment:\n  sdk: ^{}.0\n", dartVersion.substr(0, minorEnd));
	if (!flutterPackages.empty())
		yaml += "dependencies:\n";
	for (const auto& package : flutterPackages)
		yaml += std::format("  {}:\n    sdk: flutter\n", package);
	if (!nonSdkPackages.empty()) {
		yaml += "\n# Unresolved non-SDK package imports require explicit app dependency closure:\n";
		for (const auto& package : nonSdkPackages)
			yaml += std::format("#   - {}\n", package);
	}
	return yaml;
}

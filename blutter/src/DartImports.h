#pragma once
#include "DartCode.h"
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class DartLibrary;

std::map<std::string, std::set<std::string>> importedNames(const std::filesystem::path& path, const DartLibrary& library,
	const std::set<const DartClass*>& namedClasses, const std::set<const DartClass*>& aliasedClasses, const std::set<DartFunction*>& namedFunctions,
	const std::set<const DartField*>& namedTopLevelVariables, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary,
	const std::unordered_set<const DartClass*>& declaredClasses, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated);
// Returns the path of the library's file relative to path, or its URI when it's internal or dart/ has no file for it.
std::string uriOfImport(const std::filesystem::path& path, const DartLibrary& importedLibrary, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary);
std::string importDirectives(const std::map<std::string, std::set<std::string>>& namesOfImport,
	const std::vector<std::pair<std::string, std::string>>& prefixedImports, const std::vector<std::pair<std::string, std::string>>& deferredImports, bool usesMathLibrary, std::string_view dartVersion);
std::string commentOnClassesThatCantBeImported(const std::set<const DartClass*>& namedClasses, bool isObfuscated);
std::string pubspec(std::string_view dartVersion, const std::set<std::string>& importedUris);

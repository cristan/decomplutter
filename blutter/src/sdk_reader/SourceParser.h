#pragma once
#include "SourceDeclarations.h"

namespace source {

// Adds what the file declares to the library, and to the class that a `@patch class` is for.
// Returns the paths after `part`.
std::vector<std::string> addDeclarationsOf(const std::string& file, Library& library);

// Returns the paths of each library that the Dart SDK's libraries.json lists for the VM, such as `async`: its own and those of its patches.
std::map<std::string, std::vector<std::string>> pathsOfVmLibraries(const std::string& json);

}  // namespace source

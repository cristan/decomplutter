#pragma once
#include <filesystem>
#include <string>
#include <unordered_map>

// Gives names that the obfuscator changed their SDK name again, where a native function reveals it.
// Returns the original name by obfuscated name.
std::unordered_map<std::string, std::string> RestoreObfuscatedNames(const std::filesystem::path& sourceClassesFile);

#pragma once
#include <string>
#include <unordered_map>

namespace source { class DartSource; }

// Gives names that the obfuscator changed their SDK name again, where a native function reveals it.
// Returns the original name by obfuscated name.
std::unordered_map<std::string, std::string> RestoreObfuscatedNames(const source::DartSource& source);

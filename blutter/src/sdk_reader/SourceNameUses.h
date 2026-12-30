#pragma once
#include "SourceDeclarations.h"
#include "SyntaxNode.h"

namespace source {

// Returns the names and keywords in a file.
std::unordered_set<std::string> namesIn(const SyntaxNode& file);
// Returns the private names in code outside asserts, except where it declares or assigns them.
std::unordered_set<std::string> privateNamesReadIn(const SyntaxNode& file);

struct NameUses {
	std::unordered_set<std::string> names;
	Destinations destinations;
};

// Returns the names and keywords in a function's initializers and body, except in asserts,
// and where they bring the values of the parameters.
NameUses nameUsesIn(const std::vector<SyntaxNode>& code, const std::vector<Parameter>& parameters);

}  // namespace source

#pragma once
#include "SourceClasses.h"
#include <optional>
#include <set>
#include <string>
#include <vector>

class DartClass;
class DartFunction;

// Returns null when a call of the code can be meant for several functions.
const SourceClass::Method* sourceOfFunctionWithNamedParameters(const DartFunction& calledCode);

struct PassedArgument {
	std::set<const DartClass*> types;
	// The fields that the called code puts it in, or something made from it, in the form of SourceClass::MethodParameter::reachedFields.
	std::set<std::string> reachedFields;
};

// Takes into account that the compiler may have dropped some of the parameters.
bool mayTake(const SourceClass::Method& method, const std::vector<PassedArgument>& arguments);

// A name is empty for an argument that is positional in the source too.
// Returns nothing when the arguments fit the parameters in several ways.
std::optional<std::vector<std::string>> namesOfPositionalArguments(const SourceClass::Method& method, const std::vector<PassedArgument>& arguments);

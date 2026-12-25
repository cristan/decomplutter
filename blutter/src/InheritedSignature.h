#pragma once
#include "DartCode.h"
#include <optional>
#include <string>
#include <vector>

class DartApp;

// The types and parameter names of a member that a method overrides. A type is missing when the member declares none or the method's code can't name it.
struct InheritedSignature {
	struct Parameter {
		std::string name;
		std::optional<DartCode> type;
	};
	std::optional<DartCode> returnType;
	std::vector<Parameter> parameters;
};

// Returns the signature of the member of Flutter or the Dart SDK that a method, operator, getter or setter overrides,
// unless that has type parameters or optional or named parameters.
std::optional<InheritedSignature> overriddenSignature(const DartFunction& method, const DartApp& app, bool isObfuscated);

#pragma once
#include "DartCode.h"
#include <optional>
#include <string>
#include <vector>

class DartApp;

// The types and parameter names of a member that a method overrides. A type is missing when Flutter declares none or the method's code can't name it.
struct InheritedSignature {
	struct Parameter {
		std::string name;
		std::optional<DartCode> type;
	};
	std::optional<DartCode> returnType;
	std::vector<Parameter> parameters;
};

// Returns the signature of the member of Flutter that a method, getter or setter overrides,
// unless that has type parameters or optional or named parameters.
std::optional<InheritedSignature> signatureInFlutter(const DartFunction& method, DartApp& app, bool isObfuscated);

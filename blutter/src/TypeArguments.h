#pragma once
#include "DartExpression.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>

class FunctionContexts;
struct SsaValue;
struct VarTypeArgument;

// The type arguments that a function call takes.
class PassedTypeArguments {
public:
	PassedTypeArguments(const FunctionInstructions& code, FunctionContexts& contexts, const RegisterRead& read, size_t count);

	// Returns such as `<T, List<R>>` with type parameters of the function or of its class, or nothing when the code can't name them.
	std::optional<std::string> Names(const ClassNameWriter& writeClassName, Consumed& consumed) const;
	// Returns where they come from, such as `/* <list.field_8> */`.
	std::optional<DartText> Comment(const ValueWriter& writeValue, Consumed& consumed) const;

private:
	const FunctionInstructions& code;
	FunctionContexts& contexts;
	RegisterRead read;
	size_t count;
	SsaValue* value;
	const VarValue* constant;
};

// Returns whether the value holds the type arguments of the function, or of the one around a closure.
// Adds the instructions that read them to `instructionAddrs`.
bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs);

// Returns the bounds that the function uses when it is called without type arguments, or null when its code has none.
const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code);

// Returns all type arguments of the function, such as `<T, R>`, or `typeArguments` without known names. Returns nothing for other values.
std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed);

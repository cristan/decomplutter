#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>

class FunctionContexts;
class FunctionInstructions;
struct SsaValue;
struct VarTypeArgument;

// Returns the first `count` type arguments when the code can name them, such as `<T, List<R>>` with type parameters of the function or of its class.
std::optional<std::string> NameableTypeArgumentsText(const FunctionInstructions& code, FunctionContexts& contexts, SsaValue* value, size_t count, bool isObfuscated, const ClassNameWriter& writeClassName, Consumed& consumed);

// Returns whether the value holds the type arguments of the function, or of the one around a closure.
// Adds the instructions that read them to `instructionAddrs`.
bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs);

// Returns the bounds that the function uses when it is called without type arguments, or null when its code has none.
const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code);

// Returns all type arguments of the function, such as `<T, R>`, or `typeArguments` without known names. Returns nothing for other values.
std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed);

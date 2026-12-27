#pragma once
#include "DartExpression.h"
#include <cstdint>
#include <optional>
#include <set>
#include <string>

class FunctionInstructions;
struct SsaValue;
struct VarTypeArgument;

// Returns whether the value holds the type arguments of the function, or of the one around a closure.
// Adds the instructions that read them to `instructionAddrs`.
bool HoldsOwnTypeArguments(const FunctionInstructions& code, const SsaValue* value, std::set<uint64_t>& instructionAddrs);

// Returns the bounds that the function uses when it is called without type arguments, or null when its code has none.
const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code);

// Returns the first `count` type arguments of the function, or of the one around a closure, such as `<T>`. Returns nothing for other values.
std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, int count, Consumed& consumed);
// Returns all type arguments of the function, such as `<T, R>`, or `typeArguments` without known names. Returns nothing for other values.
std::optional<std::string> OwnTypeArgumentsText(const FunctionInstructions& code, const SsaValue* value, Consumed& consumed);

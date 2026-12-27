#pragma once

class FunctionInstructions;
struct VarTypeArgument;

// Returns the bounds that the function uses when it is called without type arguments, or null when its code has none.
const VarTypeArgument* DefaultTypeArguments(const FunctionInstructions& code);

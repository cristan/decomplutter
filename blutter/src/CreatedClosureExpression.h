#pragma once
#include "DartExpression.h"
#include <map>
#include <optional>
#include <string>

class DartNames;
class FunctionContexts;
class FunctionInstructions;
class FunctionValues;
struct SsaValue;

// Returns the tear-off of a method, or a reference to a closure that the function creates and that is written inside it.
std::optional<Expression> CreatedClosureExpression(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, FunctionValues& values, const SsaValue* value, Consumed& consumed);

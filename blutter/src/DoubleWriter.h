#pragma once
#include "DartExpression.h"
#include "Operation.h"
#include "il.h"
#include <cstdint>
#include <optional>
#include <utility>

class EvaluationOrder;
class FunctionInstructions;
class ValueTypes;
struct ShownAssembly;
struct SsaValue;

bool IsPartOfDoubleExpression(const FunctionInstructions& code, ILInstr* il);

// Writes calculations with doubles and comparisons of them, such as `arg0 * 0.5`, `math.sin(arg0)` and `arg0.isNaN`.
class DoubleWriter {
public:
	DoubleWriter(const FunctionInstructions& code, const EvaluationOrder& order, const ShownAssembly& shown, ValueTypes& types, ValueWriter writeObject)
		: code(code), order(order), shown(shown), types(types), writeObject(std::move(writeObject)) {}

	std::optional<Expression> DoubleExpression(SsaValue* value, Consumed& consumed);
	std::optional<Condition> ConditionOfDoubles(CompareDoubleInstr* compare, arm64_cc cc, Consumed& consumed);

private:
	const FunctionInstructions& code;
	const EvaluationOrder& order;
	const ShownAssembly& shown;
	ValueTypes& types;
	const ValueWriter writeObject;

	std::optional<Expression> numberBeforeConversion(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Expression> convertedToInt(const DoubleToIntInstr& convert, Consumed& consumed);
	std::optional<Expression> mathCall(const CallMathFunctionInstr& call, Consumed& consumed);
};

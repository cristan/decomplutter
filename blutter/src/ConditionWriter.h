#pragma once
#include "DartExpression.h"
#include "FunctionInstructions.h"
#include "il.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class DartNames;
class DoubleWriter;
class EvaluationOrder;
class FunctionValues;
struct DecompilationContext;
struct SsaValue;

// The value and the constants of a `switch`, as Dart.
struct SwitchedValue {
	Expression value;
	// The constant for each entry of the table that it jumps through, such as `AppLocale.ar`.
	std::vector<std::string> constants;
	bool coversWholeEnum;
};

// Writes what the code tests before it branches or chooses between two values, such as `arg0.isEven`, `arg0 is String` or the value of a `switch`.
class ConditionWriter {
public:
	ConditionWriter(const FunctionInstructions& code, const DecompilationContext& decompilationContext, const DartNames& names, const EvaluationOrder& order, DoubleWriter& doubles, FunctionValues& values)
		: code(code), decompilationContext(decompilationContext), names(names), order(order), doubles(doubles), values(values) {}

	std::optional<Condition> ConditionReadBy(const ILInstr* il, arm64_cc cc, Consumed& consumed);
	std::optional<Condition> BitTest(uint64_t addr, A64::Register reg, int64_t mask, Consumed& consumed);
	std::optional<SwitchedValue> ValueSwitchedOnBy(const JumpThroughTableInstr* jump, Consumed& consumed);

private:
	const FunctionInstructions& code;
	const DecompilationContext& decompilationContext;
	const DartNames& names;
	const EvaluationOrder& order;
	DoubleWriter& doubles;
	FunctionValues& values;

	std::optional<Condition> boolAt(uint64_t addr, A64::Register reg, Consumed& consumed);
	std::optional<Condition> typeTest(const ClassIdTest& test, Consumed& consumed);
	std::optional<Condition> hasClassId(const Expression& object, const SsaValue* value, int64_t firstId, int64_t lastId, Consumed& consumed) const;
	std::optional<Condition> conditionOfSameObject(CompareInstr* compare, Consumed& consumed);
	std::optional<SwitchedValue> enumSwitchedOnBy(const JumpThroughTableInstr* jump, const SwitchedInt& number, Consumed& consumed);
};

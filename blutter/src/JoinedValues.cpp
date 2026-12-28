#include "pch.h"
#include "JoinedValues.h"
#include "AsmWriter.h"
#include "DoubleWriter.h"
#include "EvaluationOrder.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "LateFieldRead.h"
#include "NullChecks.h"
#include "Operation.h"
#include "Ssa.h"
#include "TypeArguments.h"
#include "il.h"
#include <algorithm>
#include <ranges>
#include <utility>

namespace {

// Returns the type a variable needs to hold values of these types:
// their one type, nullable when some are `Null`, or `dynamic` otherwise.
std::string commonType(const std::vector<std::optional<std::string>>& types) {
	std::set<std::string> nonNullTypes;
	bool hasNull = false;
	for (const auto& type : types) {
		if (!type)
			return "dynamic";
		if (*type == "Null")
			hasNull = true;
		else
			nonNullTypes.insert(*type);
	}
	if (nonNullTypes.size() != 1)
		return "dynamic";
	return *nonNullTypes.begin() + (hasNull ? "?" : "");
}

}  // namespace

JoinedValues::JoinedValues(const FunctionInstructions& code, const Operations& operations, const EvaluationOrder& order, const NullChecks& nullChecks, const ShownAssembly& shown, FunctionValues& values,
	std::set<std::string>& takenNames, bool describesUnwritableValues)
	: code(code), cfg(code.Cfg()), operations(operations), order(order), nullChecks(nullChecks), shown(shown), values(values), takenNames(takenNames), describesUnwritableValues(describesUnwritableValues) {}

// Returns the variable for a value that depends on the path the code took, when what every path sets it to can be written as Dart.
std::optional<Expression> JoinedValues::VariableRead(SsaValue* value, Consumed& consumed) {
	if (value->kind != SsaValue::Phi || describesUnwritableValues || cfg.IsCatchBlock(value->block))
		return std::nullopt;
	if (!variables.contains(value)) {
		JoinVariable variable;
		// What a loop sets the variable to can depend on the variable itself, so AssignLoopVariable adds that once it has a name.
		if (!cfg.IsLoopHeader(value->block) && !assignOnEachPath(value, variable))
			return std::nullopt;
		variable.name = takeName(suggestedNameOfJoinedValue(value), takenNames);
		variables.emplace(value, std::move(variable));
	}
	consumed.joinedValues.insert(value);
	const auto& variable = variables.at(value);
	const bool isBool = !variable.assignmentAfterBlock.empty() && std::ranges::all_of(std::views::values(variable.assignmentAfterBlock), [](const auto& assignment) { return assignment.value.text == DartText() || assignment.value.isBool; });
	return Expression{ .text = variable.name, .precedence = kPrimaryPrecedence, .isBool = isBool };
}

std::string JoinedValues::suggestedNameOfJoinedValue(SsaValue* value) const {
	const auto* typeCheck = operations.TypeCheckOf(value);
	const auto addsConstantToVariable = [&](SsaValue* assigned) {
		ILInstr* definition = code.DefinitionOf(finalReplacement(assigned));
		if (definition == nullptr || definition->Kind() != ILInstr::BinaryOp || order.WritableCalculatedInt(definition) == nullptr)
			return false;
		auto* binary = static_cast<BinaryOpInstr*>(definition);
		return (binary->op == BinaryOpInstr::Op::Add || binary->op == BinaryOpInstr::Op::Sub) && binary->lhs.kind == CompareInstr::Operand::Reg && code.ValueReadAt(binary->Start(), binary->lhs.reg) == value && code.ImmediateReadAt(binary->Start(), binary->rhs);
	};
	return cfg.IsLoopHeader(value->block) && std::ranges::any_of(value->operands, addsConstantToVariable) ? "counter" : typeCheck != nullptr ? typeCheck->NameOr("value") : "value";
}

std::optional<JoinVariable::Assignment> JoinedValues::AssignmentAtEndOf(int block, SsaValue* joinedValue, SsaValue* assigned) {
	JoinVariable::Assignment assignment;
	const auto number = values.Types().AssignedInt(joinedValue, assigned);
	auto text = number ? literal(std::to_string(*number)) : values.ObjectValue(assigned, assignment.consumed);
	if (const auto typeArguments = shown.textOf != nullptr && !text ? OwnTypeArgumentsText(code, assigned, assignment.consumed) : std::nullopt)
		text = literal(*typeArguments);
	auto readAtEnd = assignment.consumed.instructions;
	if (const auto read = FindLateFieldRead(code, assigned); read && order.KeepsOrderAtEndOf(block, *read))
		std::erase_if(readAtEnd, [&](uint64_t addr) { return (addr >= read->load->Start() && addr < read->end) || addr == read->stubCall->Start(); });
	if (!text || !canBeReadAtEndOf(block, readAtEnd))
		return std::nullopt;
	assignment.value = *text;
	if (number)
		assignment.consumed.instructions.insert(assigned->defAddr);
	return assignment;
}

bool JoinedValues::AssignLoopVariable(SsaValue* value) {
	auto& variable = variables.at(value);
	return variable.assignmentAfterBlock.empty() ? assignOnEachPath(value, variable) : true;
}

bool JoinedValues::assignOnEachPath(SsaValue* value, JoinVariable& variable) {
	std::vector<std::optional<std::string>> assignedTypes;
	const auto preds = cfg.ReachablePreds(value->block);
	const bool isBool = values.Types().IsKnownBool(value);
	for (size_t i = 0; i < preds.size(); ++i) {
		SsaValue* operand = finalReplacement(value->operands[i]);
		if (operand == value) {
			variable.assignmentAfterBlock[preds[i]];
			continue;
		}
		auto assignment = AssignmentAtEndOf(preds[i], value, operand);
		if (!assignment)
			return false;
		assignment->value.isBool |= assignment->value.text != DartText("null") && (isBool || values.Types().IsKnownBool(operand));
		variable.assignmentAfterBlock[preds[i]] = std::move(*assignment);
		assignedTypes.push_back(!values.Types().IsKnownInt(operand) ? values.CreatedOrLiteralType(operand) : values.Types().StaticTypeOfInt(operand, { value }) == "num" ? std::nullopt : std::optional<std::string>("int"));
	}
	variable.type = A64::Register{ (A64::Register::Value)value->var.reg }.IsDecimal() ? "double" : commonType(assignedTypes);
	return true;
}

bool JoinedValues::canBeReadAtEndOf(int block, const std::set<uint64_t>& instructions) const {
	const uint64_t lastAddr = cfg.BlockEnd(block) - 1;
	return std::ranges::all_of(instructions, [&](uint64_t addr) {
		ILInstr* instruction = code.InstructionAt(addr);
		const auto kind = instruction->Kind();
		return kind == ILInstr::BoxInt64 || kind == ILInstr::LoadInt32 || kind == ILInstr::LoadClassId || kind == ILInstr::Select || kind == ILInstr::Compare || kind == ILInstr::BinaryOp || kind == ILInstr::UnaryOp || IsPartOfDoubleExpression(code, instruction)
			|| allocatesClosure(instruction) || nullChecks.IsPartOfCheck(addr)
			|| (kind == ILInstr::LoadField && values.Types().UnboxesDouble(*static_cast<LoadFieldInstr*>(instruction)))
			|| ((kind == ILInstr::LoadField || kind == ILInstr::LoadStaticField) && !order.MayChangeBefore(lastAddr, instruction));
	});
}

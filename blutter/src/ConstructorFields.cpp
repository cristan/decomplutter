#include "pch.h"
#include "ConstructorFields.h"
#include "CodeAnalyzer.h"
#include "DartStatements.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "il.h"
#include <algorithm>
#include <ranges>

namespace {

const OwnFieldStore* ownFieldStoreOf(const DartStatement& statement, const FunctionStatements& functionStatements) {
	const auto store = functionStatements.OwnFieldStoreAt().find(statement.addr.value());
	return store != functionStatements.OwnFieldStoreAt().end() ? &store->second : nullptr;
}

// Returns how many statements come before the first that branches or can read a field of `this`.
size_t countBeforeUseOfThis(const std::vector<DartStatement>& statements, const FunctionStatements& functionStatements) {
	return std::ranges::find_if(statements, [&](const DartStatement& statement) { return !statement.addr || functionStatements.ReadsThis(*statement.addr) || statement.text.UsesClosures() || statement.value.text.UsesClosures(); }) - statements.begin();
}

bool isOptional(const FnParams& params, int argNumber) {
	return std::ranges::any_of(std::views::iota((int)params.numFixedParam, params.NumParam()), [&](int index) { return params.ArgNumber(index) == argNumber; });
}

bool dependsOnOrder(const DartStatement& statement, const FunctionInstructions& code, const FunctionStatements& functionStatements) {
	return std::ranges::any_of(statement.instructionAddrs, [&](uint64_t addr) {
		if (functionStatements.OwnFieldStoreAt().contains(addr))
			return false;
		ILInstr* il = code.InstructionAt(addr);
		return callsOrStoresField(il) || il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField;
	});
}

std::vector<FieldParameter> takeFieldParameters(std::vector<DartStatement>& statements, const FunctionStatements& functionStatements, const FnParams& params) {
	std::vector<FieldParameter> parameters;
	// The type that a signature gives a parameter can be wider than the field's.
	if (functionStatements.Values().HasSignature())
		return parameters;
	std::set<int32_t> assignedOffsets;
	const auto end = statements.begin() + countBeforeUseOfThis(statements, functionStatements);
	const auto becomesParameter = [&](const DartStatement& statement) {
		const auto* store = ownFieldStoreOf(statement, functionStatements);
		if (store == nullptr || !assignedOffsets.insert(store->offset).second || !store->argNumber || functionStatements.TimesRead(*store->argNumber) != 1 || isOptional(params, *store->argNumber))
			return false;
		parameters.push_back({ *store->argNumber, store->offset, store->assignment.field.WithClosures({}) });
		return true;
	};
	statements.erase(std::remove_if(statements.begin(), end, becomesParameter), end);
	return parameters;
}

std::vector<FixedFieldValue> fixedFieldValues(const std::vector<DartStatement>& statements, const FunctionInstructions& code, const FunctionStatements& functionStatements, const std::vector<FieldParameter>& parameters) {
	std::vector<FixedFieldValue> fixedValues;
	const auto end = statements.begin() + countBeforeUseOfThis(statements, functionStatements);
	bool keepsOrder = true;
	for (auto statement = statements.begin(); statement != end; ++statement) {
		const bool isVariable = statement->kind == DartStatement::Assign;
		const auto setsFieldToIt = [&](const DartStatement& later) {
			const auto* store = ownFieldStoreOf(later, functionStatements);
			return store != nullptr && store->assignment.value == DartText(statement->variables.front());
		};
		const auto storeStatement = isVariable ? std::find_if(statement, end, setsFieldToIt) : statement;
		const auto* store = storeStatement != end ? ownFieldStoreOf(*storeStatement, functionStatements) : nullptr;
		const auto setsSameField = [&](const DartStatement& earlier) {
			const auto* earlierStore = ownFieldStoreOf(earlier, functionStatements);
			return earlierStore != nullptr && earlierStore->offset == store->offset;
		};
		const auto readsVariableElsewhere = [&](const DartStatement& other) { return &other != &*storeStatement && VariablesReadIn({ other }).contains(statement->variables.front()); };
		const auto& value = isVariable ? statement->value.text : store != nullptr ? store->assignment.value : DartText();
		const bool isOrdered = dependsOnOrder(*statement, code, functionStatements);
		if (store == nullptr || functionStatements.ReadsLocals(*statement->addr) || std::ranges::find(parameters, store->offset, &FieldParameter::offset) != parameters.end() || (isOrdered && !keepsOrder)
			|| std::any_of(statements.begin(), storeStatement, setsSameField) || (isVariable && std::ranges::any_of(statements, readsVariableElsewhere))) {
			keepsOrder &= !isOrdered;
			continue;
		}
		std::vector<size_t> statementIndexes{ (size_t)(storeStatement - statements.begin()) };
		if (isVariable)
			statementIndexes.push_back(statement - statements.begin());
		fixedValues.push_back({ store->offset, value.WithClosures({}), isOrdered, std::move(statementIndexes) });
	}
	return fixedValues;
}

}  // namespace

FieldsOfConstructor TakeFieldParameters(std::vector<DartStatement>& statements, const FunctionInstructions& code, const FunctionStatements& functionStatements, const FnParams& params) {
	FieldsOfConstructor fields{ .parameters = takeFieldParameters(statements, functionStatements, params) };
	fields.fixedValues = fixedFieldValues(statements, code, functionStatements, fields.parameters);
	for (const auto& store : std::views::values(functionStatements.OwnFieldStoreAt()))
		fields.assignedOffsets.insert(store.offset);
	return fields;
}

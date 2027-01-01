#include "pch.h"
#include "ConstructorFields.h"
#include "ClassFields.h"
#include "CodeAnalyzer.h"
#include "DartFunction.h"
#include "DartStatements.h"
#include "FunctionInstructions.h"
#include "FunctionStatements.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <map>
#include <ranges>

namespace {

const OwnFieldStore* ownFieldStoreOf(const DartStatement& statement, const FunctionStatements& functionStatements) {
	const auto store = statement.addr ? functionStatements.OwnFieldStoreAt().find(*statement.addr) : functionStatements.OwnFieldStoreAt().end();
	return store != functionStatements.OwnFieldStoreAt().end() ? &store->second : nullptr;
}

// Returns how many statements come before the first that branches or can read a field of `this`.
size_t countBeforeUseOfThis(const std::vector<DartStatement>& statements, const FunctionStatements& functionStatements) {
	return std::ranges::find_if(statements, [&](const DartStatement& statement) { return !statement.addr || functionStatements.ReadsThis(*statement.addr) || statement.text.UsesClosures() || statement.value.text.UsesClosures(); }) - statements.begin();
}

bool isOptional(const FnParams& params, int argNumber) {
	return std::ranges::any_of(std::views::iota((int)params.numFixedParam, params.NumParam()), [&](int index) { return params.ArgNumber(index) == argNumber; });
}

bool readsFieldOrElement(const DartStatement& statement, const FunctionInstructions& code, FunctionStatements& functionStatements) {
	return std::ranges::any_of(statement.instructionAddrs, [&](uint64_t addr) {
		auto* il = code.InstructionAt(addr);
		if (il->Kind() == ILInstr::LoadField)
			return !functionStatements.Values().Types().UnboxesDouble(*static_cast<LoadFieldInstr*>(il));
		return il->Kind() == ILInstr::LoadStaticField || il->Kind() == ILInstr::LoadArrayElement;
	});
}

bool dependsOnOrder(const DartStatement& statement, const FunctionInstructions& code, FunctionStatements& functionStatements) {
	return readsFieldOrElement(statement, code, functionStatements) || std::ranges::any_of(statement.instructionAddrs, [&](uint64_t addr) {
		return !functionStatements.OwnFieldStoreAt().contains(addr) && callsOrStoresField(code.InstructionAt(addr));
	});
}

std::vector<FieldParameter> takeFieldParameters(std::vector<DartStatement>& statements, const FunctionStatements& functionStatements, const FnParams& params) {
	std::vector<FieldParameter> parameters;
	// The type that a signature gives a parameter can be wider than the field's.
	if (functionStatements.Values().Types().HasSignature())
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

std::vector<FixedFieldValue> fixedFieldValues(const std::vector<DartStatement>& statements, const FunctionInstructions& code, FunctionStatements& functionStatements, const std::vector<FieldParameter>& parameters) {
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

bool isSuperConstructorCall(const DartStatement& statement, const FunctionStatements& functionStatements) {
	const auto call = statement.addr ? functionStatements.CallAt().find(*statement.addr) : functionStatements.CallAt().end();
	return call != functionStatements.CallAt().end() && call->second.isSuperConstructorCall;
}

std::string nameOf(const OwnFieldStore& store) {
	return store.assignment.field.WithoutPrefix("this.")->WithClosures({});
}

// Returns the number of statements until the last that Dart only accepts before the constructor's body: a `super(…)` or a value for a final field.
size_t countBeforeBody(const std::vector<DartStatement>& statements, const FunctionStatements& functionStatements, DartClass& cls) {
	size_t count = 0;
	for (size_t i = 0; i < statements.size(); ++i) {
		const auto* store = ownFieldStoreOf(statements[i], functionStatements);
		if ((store != nullptr && isDeclaredFinal(cls, store->offset)) || isSuperConstructorCall(statements[i], functionStatements))
			count = i + 1;
	}
	return count;
}

DartText valueOrSuperCall(const DartStatement& statement, const FunctionStatements& functionStatements) {
	if (const auto* store = ownFieldStoreOf(statement, functionStatements))
		return store->assignment.value;
	return isSuperConstructorCall(statement, functionStatements) ? functionStatements.CallAt().at(*statement.addr).text : statement.value.text;
}

// Returns whether the statements only set fields and variables and call the super constructor, and Dart runs them in the same order as initializers.
bool canBeInitializers(const std::vector<DartStatement>& statements, const FunctionInstructions& code, FunctionStatements& functionStatements) {
	std::vector<size_t> runOrder;
	std::map<std::string, std::vector<size_t>> runOrderOfVariable;
	for (size_t i = 0; i < statements.size(); ++i) {
		const auto& statement = statements[i];
		const bool isVariable = statement.kind == DartStatement::Assign && statement.text == DartText("final");
		const bool isLastSuperCall = isSuperConstructorCall(statement, functionStatements) && i + 1 == statements.size();
		const auto value = valueOrSuperCall(statement, functionStatements);
		const auto variablesRead = value.VariablesRead();
		if ((ownFieldStoreOf(statement, functionStatements) == nullptr && !isVariable && !isLastSuperCall) || value.UsesClosures() || std::ranges::count(variablesRead, "this") != 0)
			return false;
		std::vector<size_t> runOrderOfValue;
		for (const auto& variable : variablesRead) {
			const auto& indexes = runOrderOfVariable[variable];
			if (!indexes.empty() && (value.ReadsConditionally(variable) || readsFieldOrElement(statement, code, functionStatements)))
				return false;
			std::ranges::copy(indexes, std::back_inserter(runOrderOfValue));
		}
		if (dependsOnOrder(statement, code, functionStatements))
			runOrderOfValue.push_back(i);
		std::ranges::copy(runOrderOfValue, std::back_inserter(isVariable ? runOrderOfVariable[statement.variables.front()] : runOrder));
	}
	return std::ranges::is_sorted(runOrder);
}

// A store can still require an initializer even if the VM dropped the Field.
// Consider only a straight-line prefix. Moving a body store across a user
// superclass constructor could change what that constructor observes.
size_t mutableFieldPrefix(const std::vector<DartStatement>& statements, const FunctionStatements& functionStatements,
	const DartClass& cls, const std::vector<FieldParameter>& parameters) {
	if (cls.Parent() == nullptr || cls.Parent()->Id() != dart::kInstanceCid || cls.HasConstConstructor())
		return 0;
	std::set<int32_t> seen;
	for (const auto& parameter : parameters)
		seen.insert(parameter.offset);
	size_t count = 0;
	const auto end = countBeforeUseOfThis(statements, functionStatements);
	for (size_t i = 0; i < end; ++i) {
		const auto& statement = statements[i];
		if (const auto* store = ownFieldStoreOf(statement, functionStatements)) {
			if (!cls.HoldsDroppedField(store->offset) || !seen.insert(store->offset).second || !store->assignment.field.WithoutPrefix("this."))
				break;
			count = i + 1;
		}
		else if (statement.kind != DartStatement::Assign || statement.text != DartText("final") || statement.variables.size() != 1)
			break;
	}
	return count;
}

std::optional<InitializerList> initializerList(const std::vector<DartStatement>& statements, const FunctionInstructions& code,
	FunctionStatements& functionStatements, const std::vector<FieldParameter>& parameters) {
	auto& cls = code.Function().Class();
	InitializerList list{ .replacedStatementCount = countBeforeBody(statements, functionStatements, cls) };
	if (list.replacedStatementCount == 0)
		list.replacedStatementCount = mutableFieldPrefix(statements, functionStatements, cls, parameters);
	std::vector<DartStatement> before(statements.begin(), statements.begin() + list.replacedStatementCount);
	std::vector<DartStatement> body(statements.begin() + list.replacedStatementCount, statements.end());
	if (before.empty() || !canBeInitializers(before, code, functionStatements))
		return std::nullopt;
	for (auto& statement : before) {
		statement.value.text = valueOrSuperCall(statement, functionStatements);
		statement.text = {};
	}
	for (auto statement = before.begin(); statement != before.end(); ++statement) {
		if (isSuperConstructorCall(*statement, functionStatements)) {
			list.superCall = statement->value.text.WithClosures({});
			continue;
		}
		if (const auto* store = ownFieldStoreOf(*statement, functionStatements)) {
			list.fields.push_back({ store->offset, nameOf(*store) + " = " + statement->value.text.WithClosures({}), isDeclaredFinal(cls, store->offset) });
			continue;
		}
		const auto& variable = statement->variables.front();
		std::vector<DartStatement> later(std::next(statement), before.end());
		const size_t readsInBody = CountReads(body, variable);
		if (CountReads(later, variable) != 1 || 1 + readsInBody != statement->timesRead)
			return std::nullopt;
		if (readsInBody != 0) {
			const auto finalField = std::ranges::find_if(later, [&](const DartStatement& other) {
				const auto* store = ownFieldStoreOf(other, functionStatements);
				return store != nullptr && isDeclaredFinal(cls, store->offset) && other.value.text == DartText(variable);
			});
			if (finalField == later.end())
				return std::nullopt;
			body = WithVariableReplaced(std::move(body), variable, { ownFieldStoreOf(*finalField, functionStatements)->assignment.field, kPrimaryPrecedence });
		}
		std::ranges::move(WithVariableReplaced(std::move(later), variable, statement->value), std::next(statement));
	}
	list.statementsOfBody = DartTexts(body);
	return list;
}

}  // namespace

FieldsOfConstructor TakeFieldParameters(std::vector<DartStatement>& statements, const FunctionInstructions& code, FunctionStatements& functionStatements) {
	FieldsOfConstructor fields{ .parameters = takeFieldParameters(statements, functionStatements, code.Params()) };
	fields.fixedValues = fixedFieldValues(statements, code, functionStatements, fields.parameters);
	fields.initializerList = initializerList(statements, code, functionStatements, fields.parameters);
	for (const auto& store : std::views::values(functionStatements.OwnFieldStoreAt()))
		fields.assignedOffsets.insert(store.offset);
	return fields;
}

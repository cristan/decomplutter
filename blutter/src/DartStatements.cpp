#include "pch.h"
#include "DartStatements.h"
#include <algorithm>
#include <format>
#include <iterator>

namespace {

void removeBreaksAtEnd(std::vector<DartStatement>& statements, int block) {
	while (!statements.empty() && statements.back().kind == DartStatement::Break && statements.back().block == block)
		statements.pop_back();
	if (statements.empty())
		return;
	removeBreaksAtEnd(statements.back().body, block);
	removeBreaksAtEnd(statements.back().elseBody, block);
}

bool containsBreak(const std::vector<DartStatement>& statements, int block) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return (statement.kind == DartStatement::Break && statement.block == block) || containsBreak(statement.body, block) || containsBreak(statement.elseBody, block);
	});
}

bool canReachEnd(const std::vector<DartStatement>& statements) {
	if (statements.empty())
		return true;
	const auto& last = statements.back();
	switch (last.kind) {
	case DartStatement::Simple:
	case DartStatement::Labeled:
		return true;
	case DartStatement::If:
		return canReachEnd(last.body) || canReachEnd(last.elseBody);
	case DartStatement::Return:
	case DartStatement::Break:
		return false;
	}
	return true;
}

DartText indentedTexts(const std::vector<DartStatement>& statements) {
	DartText text;
	for (const auto& statement : DartTexts(statements))
		text += statement.IndentedByTwo();
	return text;
}

}  // namespace

std::set<uint64_t> InstructionAddrsOf(const std::vector<DartStatement>& statements) {
	std::set<uint64_t> addrs;
	for (const auto& statement : statements) {
		addrs.insert(statement.instructionAddrs.begin(), statement.instructionAddrs.end());
		addrs.merge(InstructionAddrsOf(statement.body));
		addrs.merge(InstructionAddrsOf(statement.elseBody));
	}
	return addrs;
}

std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block) {
	removeBreaksAtEnd(statements, block);
	if (!containsBreak(statements, block))
		return statements;
	return { DartStatement{ .kind = DartStatement::Labeled, .block = block, .body = std::move(statements) } };
}

std::vector<DartText> DartTexts(const std::vector<DartStatement>& statements) {
	std::vector<DartText> texts;
	for (const auto& statement : statements)
		switch (statement.kind) {
		case DartStatement::Simple:
		case DartStatement::Return:
			texts.push_back(statement.text);
			break;
		case DartStatement::If: {
			if (statement.body.empty()) {
				texts.push_back("if (" + statement.oppositeCondition + ") {\n" + indentedTexts(statement.elseBody) + "}");
				break;
			}
			const auto ifText = "if (" + statement.condition + ") {\n" + indentedTexts(statement.body) + "}";
			if (!canReachEnd(statement.body)) {
				texts.push_back(ifText);
				std::ranges::move(DartTexts(statement.elseBody), std::back_inserter(texts));
			}
			else {
				texts.push_back(statement.elseBody.empty() ? ifText : ifText + " else {\n" + indentedTexts(statement.elseBody) + "}");
			}
			break;
		}
		case DartStatement::Labeled:
			texts.push_back(std::format("block{}: {{\n", statement.block) + indentedTexts(statement.body) + "}");
			break;
		case DartStatement::Break:
			texts.push_back(std::format("break block{};", statement.block));
			break;
		}
	return texts;
}

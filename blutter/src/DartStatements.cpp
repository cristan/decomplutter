#include "pch.h"
#include "DartStatements.h"
#include "Util.h"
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

std::string indentedTexts(const std::vector<DartStatement>& statements) {
	std::string text;
	for (const auto& statement : DartTexts(statements))
		text += Util::IndentedByTwo(statement);
	return text;
}

}  // namespace

std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block) {
	removeBreaksAtEnd(statements, block);
	if (!containsBreak(statements, block))
		return statements;
	return { DartStatement{ .kind = DartStatement::Labeled, .block = block, .body = std::move(statements) } };
}

std::vector<std::string> DartTexts(const std::vector<DartStatement>& statements) {
	std::vector<std::string> texts;
	for (const auto& statement : statements)
		switch (statement.kind) {
		case DartStatement::Simple:
		case DartStatement::Return:
			texts.push_back(statement.text);
			break;
		case DartStatement::If: {
			if (statement.body.empty()) {
				texts.push_back(std::format("if ({}) {{\n{}}}", statement.oppositeCondition, indentedTexts(statement.elseBody)));
				break;
			}
			const auto ifText = std::format("if ({}) {{\n{}}}", statement.condition, indentedTexts(statement.body));
			if (!canReachEnd(statement.body)) {
				texts.push_back(ifText);
				std::ranges::move(DartTexts(statement.elseBody), std::back_inserter(texts));
			}
			else {
				texts.push_back(statement.elseBody.empty() ? ifText : std::format("{} else {{\n{}}}", ifText, indentedTexts(statement.elseBody)));
			}
			break;
		}
		case DartStatement::Labeled:
			texts.push_back(std::format("block{}: {{\n{}}}", statement.block, indentedTexts(statement.body)));
			break;
		case DartStatement::Break:
			texts.push_back(std::format("break block{};", statement.block));
			break;
		}
	return texts;
}

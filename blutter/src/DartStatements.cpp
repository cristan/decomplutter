#include "pch.h"
#include "DartStatements.h"
#include <algorithm>
#include <format>
#include <iterator>

namespace {

bool jumpsTo(const DartStatement& statement, DartStatement::Kind jump, int block) {
	return statement.kind == jump && statement.block == block;
}

void removeJumpsAtEnd(std::vector<DartStatement>& statements, DartStatement::Kind jump, int block) {
	while (!statements.empty() && jumpsTo(statements.back(), jump, block))
		statements.pop_back();
	if (statements.empty() || statements.back().kind == DartStatement::Loop)
		return;
	removeJumpsAtEnd(statements.back().body, jump, block);
	removeJumpsAtEnd(statements.back().elseBody, jump, block);
}

bool containsJump(const std::vector<DartStatement>& statements, DartStatement::Kind jump, int block) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return jumpsTo(statement, jump, block) || containsJump(statement.body, jump, block) || containsJump(statement.elseBody, jump, block);
	});
}

// Returns whether a loop inside the statements has a jump in it that needs the label of the loop around them.
bool needsLabel(const std::vector<DartStatement>& statements, int header, bool isInInnerLoop = false) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		const bool isJump = jumpsTo(statement, DartStatement::BreakLoop, header) || jumpsTo(statement, DartStatement::Continue, header);
		const bool isInner = isInInnerLoop || statement.kind == DartStatement::Loop;
		return (isJump && isInInnerLoop) || needsLabel(statement.body, header, isInner) || needsLabel(statement.elseBody, header, isInner);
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
	case DartStatement::Loop:
		return last.condition != DartText() || containsJump(last.body, DartStatement::BreakLoop, last.block);
	case DartStatement::Return:
	case DartStatement::Break:
	case DartStatement::BreakLoop:
	case DartStatement::Continue:
		return false;
	}
	return true;
}

std::vector<DartText> textsInLoop(const std::vector<DartStatement>& statements, int innermostHeader);

DartText indentedTexts(const std::vector<DartStatement>& statements, int innermostHeader) {
	DartText text;
	for (const auto& statement : textsInLoop(statements, innermostHeader))
		text += statement.IndentedByTwo();
	return text;
}

std::vector<DartText> textsInLoop(const std::vector<DartStatement>& statements, int innermostHeader) {
	std::vector<DartText> texts;
	for (const auto& statement : statements)
		switch (statement.kind) {
		case DartStatement::Simple:
		case DartStatement::Return:
			texts.push_back(statement.text);
			break;
		case DartStatement::If: {
			if (statement.body.empty()) {
				texts.push_back("if (" + statement.oppositeCondition + ") {\n" + indentedTexts(statement.elseBody, innermostHeader) + "}");
				break;
			}
			const auto ifText = "if (" + statement.condition + ") {\n" + indentedTexts(statement.body, innermostHeader) + "}";
			if (!canReachEnd(statement.body)) {
				texts.push_back(ifText);
				std::ranges::move(textsInLoop(statement.elseBody, innermostHeader), std::back_inserter(texts));
			}
			else if (statement.elseBody.size() == 1 && statement.elseBody.front().kind == DartStatement::BreakLoop) {
				texts.push_back("if (" + statement.oppositeCondition + ") {\n" + indentedTexts(statement.elseBody, innermostHeader) + "}");
				std::ranges::move(textsInLoop(statement.body, innermostHeader), std::back_inserter(texts));
			}
			else {
				texts.push_back(statement.elseBody.empty() ? ifText : ifText + " else {\n" + indentedTexts(statement.elseBody, innermostHeader) + "}");
			}
			break;
		}
		case DartStatement::Labeled:
			texts.push_back(std::format("block{}: {{\n", statement.block) + indentedTexts(statement.body, innermostHeader) + "}");
			break;
		case DartStatement::Break:
			texts.push_back(std::format("break block{};", statement.block));
			break;
		case DartStatement::Loop:
			texts.push_back((needsLabel(statement.body, statement.block) ? std::format("loop{}: ", statement.block) : "") + ("while (" + (statement.condition == DartText() ? DartText("true") : statement.condition) + ") {\n")
				+ indentedTexts(statement.body, statement.block) + "}");
			break;
		case DartStatement::BreakLoop:
		case DartStatement::Continue:
			texts.push_back((statement.kind == DartStatement::BreakLoop ? "break" : "continue") + (statement.block == innermostHeader ? "" : std::format(" loop{}", statement.block)) + ";");
			break;
		}
	return texts;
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
	removeJumpsAtEnd(statements, DartStatement::Break, block);
	if (!containsJump(statements, DartStatement::Break, block))
		return statements;
	return { DartStatement{ .kind = DartStatement::Labeled, .block = block, .body = std::move(statements) } };
}

DartStatement LoopOver(std::vector<DartStatement> body, int header) {
	removeJumpsAtEnd(body, DartStatement::Continue, header);
	DartStatement loop{ .kind = DartStatement::Loop, .block = header, .body = std::move(body) };
	const auto onlyBreaks = [&](const std::vector<DartStatement>& statements) { return statements.size() == 1 && jumpsTo(statements.front(), DartStatement::BreakLoop, header); };
	if (loop.body.empty() || loop.body.front().kind != DartStatement::If)
		return loop;
	const auto test = loop.body.front();
	if (!onlyBreaks(test.body) && !onlyBreaks(test.elseBody))
		return loop;
	loop.condition = onlyBreaks(test.body) ? test.oppositeCondition : test.condition;
	loop.instructionAddrs = test.instructionAddrs;
	auto repeated = onlyBreaks(test.body) ? test.elseBody : test.body;
	repeated.insert(repeated.end(), std::make_move_iterator(loop.body.begin() + 1), std::make_move_iterator(loop.body.end()));
	loop.body = std::move(repeated);
	return loop;
}

std::vector<DartText> DartTexts(const std::vector<DartStatement>& statements) {
	return textsInLoop(statements, -1);
}

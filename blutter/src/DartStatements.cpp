#include "pch.h"
#include "DartStatements.h"
#include <algorithm>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <ranges>
#include <span>
#include <tuple>
#include <utility>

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
	if (statements.back().kind == DartStatement::Try)
		for (auto& catchClause : statements.back().elseBody)
			removeJumpsAtEnd(catchClause.body, jump, block);
	else if (statements.back().kind == DartStatement::Switch)
		for (auto& switchCase : statements.back().body)
			removeJumpsAtEnd(switchCase.body, jump, block);
	else
		removeJumpsAtEnd(statements.back().elseBody, jump, block);
}

bool containsJump(const std::vector<DartStatement>& statements, DartStatement::Kind jump, int block) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return jumpsTo(statement, jump, block) || containsJump(statement.body, jump, block) || containsJump(statement.elseBody, jump, block);
	});
}

bool containsBreakOutsideLoopsAndTries(const std::vector<DartStatement>& statements, int block) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return jumpsTo(statement, DartStatement::Break, block) || (statement.kind != DartStatement::Loop && statement.kind != DartStatement::Try && (containsBreakOutsideLoopsAndTries(statement.body, block) || containsBreakOutsideLoopsAndTries(statement.elseBody, block)));
	});
}

int breakCount(const std::vector<DartStatement>& statements, int block) {
	int count = 0;
	for (const auto& statement : statements)
		count += (jumpsTo(statement, DartStatement::Break, block) ? 1 : 0) + breakCount(statement.body, block) + breakCount(statement.elseBody, block);
	return count;
}

bool areSame(const DartText& text, const DartText& other) {
	return text == other && !text.HasUnknownArguments();
}

bool areSame(const std::vector<DartStatement>& statements, const std::vector<DartStatement>& others) {
	return std::ranges::equal(statements, others, [](const DartStatement& statement, const DartStatement& other) {
		return statement.kind == other.kind && areSame(statement.text, other.text) && statement.variables == other.variables && areSame(statement.value.text, other.value.text) && statement.block == other.block
			&& areSame(statement.condition ? statement.condition->text : DartText(), other.condition ? other.condition->text : DartText())
			&& statement.constants == other.constants && statement.isDefault == other.isDefault
			&& areSame(statement.body, other.body) && areSame(statement.elseBody, other.elseBody);
	});
}

bool containsKind(const std::vector<DartStatement>& statements, DartStatement::Kind kind) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return statement.kind == kind || containsKind(statement.body, kind) || containsKind(statement.elseBody, kind);
	});
}

bool jumpsOut(const std::vector<DartStatement>& statements, std::set<int> targetsAround = {}) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		if (statement.kind == DartStatement::Break || statement.kind == DartStatement::BreakLoop || statement.kind == DartStatement::Continue)
			return !targetsAround.contains(statement.block);
		auto targets = targetsAround;
		if (statement.kind == DartStatement::Loop || statement.kind == DartStatement::Labeled || statement.kind == DartStatement::Switch)
			targets.insert(statement.block);
		return jumpsOut(statement.body, targets) || jumpsOut(statement.elseBody, targets);
	});
}

// Each copy of the same code declares its variables under other names.
std::vector<DartStatement> withVariablesNamedAsIn(const std::vector<DartStatement>& others, std::vector<DartStatement> statements) {
	for (size_t i = 0; i < statements.size(); ++i) {
		// Without a type, it declares no variable.
		if (statements[i].text == DartText() || statements[i].variables.size() != others[i].variables.size())
			continue;
		for (size_t j = 0; j < others[i].variables.size(); ++j) {
			const auto name = statements[i].variables[j];
			const auto& otherName = others[i].variables[j];
			if (name == otherName)
				continue;
			statements = WithVariableReplaced(std::move(statements), name, { DartText::Variable(otherName), kPrimaryPrecedence });
			statements[i].variables[j] = otherName;
		}
	}
	return statements;
}

// The statements of a `finally`, which the compiler copied to each way out of the `try`.
struct CopiedCleanup {
	std::vector<DartStatement> statements;
	// The addresses of the instructions of the removed copies.
	std::set<uint64_t> addrsOfCopies = {};

	// Removes the copy that starts at `first`, unless a `try` catches its errors or other code reads its variables.
	bool RemoveCopy(std::vector<DartStatement>& from, size_t first, const DartStatement* tryAround) {
		if (first + statements.size() > from.size())
			return false;
		const auto begin = from.begin() + first;
		const std::vector<DartStatement> copy(begin, begin + statements.size());
		if (!areSame(statements, withVariablesNamedAsIn(statements, copy)))
			return false;
		const auto addrs = InstructionAddrsOf(copy);
		const auto isIn = [&](const std::set<uint64_t>& others) { return std::ranges::any_of(addrs, [&](uint64_t addr) { return others.contains(addr); }); };
		if (tryAround != nullptr && (isIn(tryAround->caughtAddrs) || !isIn(tryAround->uncaughtAddrs)))
			return false;
		for (const auto& statement : copy)
			for (const auto& variable : statement.variables)
				if (statement.text != DartText() && CountReads(from, variable) != CountReads(copy, variable))
					return false;
		from.erase(begin, begin + statements.size());
		addrsOfCopies.insert(addrs.begin(), addrs.end());
		return true;
	}

	// Removes the copy before each `return` in the body of the `try` or of its catch clause.
	bool RemoveCopiesBeforeReturns(std::vector<DartStatement>& from, const DartStatement& tryAround) {
		for (size_t i = 0; i < from.size(); ++i) {
			auto& statement = from[i];
			if (statement.kind == DartStatement::Try) {
				if (containsKind({ statement }, DartStatement::Return))
					return false;
				continue;
			}
			if (!RemoveCopiesBeforeReturns(statement.body, tryAround) || !RemoveCopiesBeforeReturns(statement.elseBody, tryAround))
				return false;
			if (statement.kind != DartStatement::Return)
				continue;
			const bool mayThrow = std::ranges::any_of(statement.instructionAddrs, [&](uint64_t addr) { return tryAround.caughtAddrs.contains(addr) || tryAround.uncaughtAddrs.contains(addr); });
			if (mayThrow || i < statements.size() || !RemoveCopy(from, i - statements.size(), &tryAround))
				return false;
			i -= statements.size();
		}
		return true;
	}
};

void eraseAddrsCaughtInside(std::set<uint64_t>& addrs, const std::vector<DartStatement>& statements) {
	for (const auto& statement : statements) {
		if (statement.kind == DartStatement::Try)
			for (const uint64_t addr : InstructionAddrsOf(statement.body))
				if (!statement.uncaughtAddrs.contains(addr))
					addrs.erase(addr);
		eraseAddrsCaughtInside(addrs, statement.body);
		eraseAddrsCaughtInside(addrs, statement.elseBody);
	}
}

// Removes the copies from the body of a `try` or of its catch clause, unless it has other errors that the `try` doesn't catch.
bool removeCopies(CopiedCleanup& cleanup, std::vector<DartStatement>& body, const DartStatement& tryAround) {
	if (jumpsOut(body) || !cleanup.RemoveCopiesBeforeReturns(body, tryAround))
		return false;
	auto uncaughtAddrs = tryAround.uncaughtAddrs;
	eraseAddrsCaughtInside(uncaughtAddrs, body);
	return std::ranges::all_of(uncaughtAddrs, [&](uint64_t addr) { return cleanup.addrsOfCopies.contains(addr); });
}

// Returns whether the clauses are only a `catch` that runs some code and rethrows.
bool isCleanup(const std::vector<DartStatement>& clauses) {
	return clauses.size() == 1 && clauses.front().text == DartText("catch (_)") && clauses.front().body.size() > 1 && clauses.front().body.back().text == Rethrow;
}

// Returns the `try` that a catch clause starts with, when that only reruns the errors of the clause after some code.
DartStatement* cleanupTryOf(std::vector<DartStatement>& clauses) {
	// Other errors than those of an `on` clause skip the code.
	if (clauses.size() != 1 || clauses.front().text.WithoutPrefix("on ") || clauses.front().body.empty())
		return nullptr;
	DartStatement& first = clauses.front().body.front();
	return first.kind == DartStatement::Try && isCleanup(first.elseBody) ? &first : nullptr;
}

// Removes the copies from a catch clause that starts with such a `try`, whose body it then takes the place of.
bool removeCopiesFromClause(CopiedCleanup& cleanup, std::vector<DartStatement>& clause) {
	DartStatement tryStatement = std::move(clause.front());
	clause.erase(clause.begin());
	if (!removeCopies(cleanup, tryStatement.body, tryStatement))
		return false;
	if (!clause.empty()) {
		if (!CanReachEnd(tryStatement.body) || !cleanup.RemoveCopy(clause, 0, nullptr) || clause.size() != 1 || !clause.front().returnsConstant)
			return false;
		tryStatement.body.push_back(std::move(clause.front()));
	}
	clause = std::move(tryStatement.body);
	return true;
}

// Gives the `try` at `index` a `finally`, when every other way out of it also runs the code of a rethrowing `catch (_)`.
void addFinally(std::vector<DartStatement>& statements, size_t index) {
	DartStatement tryStatement = statements[index];
	auto& clauses = tryStatement.elseBody;
	DartStatement* tryOfClause = cleanupTryOf(clauses);
	if (tryOfClause == nullptr && !isCleanup(clauses))
		return;
	std::vector<DartStatement> rethrowing = (tryOfClause != nullptr ? tryOfClause->elseBody : clauses).front().body;
	const auto rethrowAddrs = std::move(rethrowing.back().instructionAddrs);
	rethrowing.pop_back();
	CopiedCleanup cleanup{ std::move(rethrowing) };

	bool reachesEnd = CanReachEnd(tryStatement.body);
	if (!removeCopies(cleanup, tryStatement.body, tryStatement))
		return;
	if (tryOfClause != nullptr) {
		if (!removeCopiesFromClause(cleanup, clauses.front().body))
			return;
		reachesEnd |= CanReachEnd(clauses.front().body);
	}
	else
		clauses.clear();
	std::vector<DartStatement> statementsAfter(statements.begin() + index + 1, statements.end());
	if (reachesEnd ? !cleanup.RemoveCopy(statementsAfter, 0, nullptr) : cleanup.addrsOfCopies.empty())
		return;

	auto& first = cleanup.statements.front();
	first.instructionAddrs.insert(cleanup.addrsOfCopies.begin(), cleanup.addrsOfCopies.end());
	first.instructionAddrs.insert(rethrowAddrs.begin(), rethrowAddrs.end());
	clauses.push_back({ .kind = DartStatement::Finally, .text = "finally", .body = std::move(cleanup.statements) });
	tryStatement.caughtAddrs.clear();
	tryStatement.uncaughtAddrs.clear();
	statements.erase(statements.begin() + index, statements.end());
	statements.push_back(std::move(tryStatement));
	std::ranges::move(statementsAfter, std::back_inserter(statements));
}

bool replaceBreak(std::vector<DartStatement>& statements, int block, std::vector<DartStatement>&& codeOfBlock) {
	for (auto statement = statements.begin(); statement != statements.end(); ++statement) {
		if (jumpsTo(*statement, DartStatement::Break, block)) {
			statements.insert(statements.erase(statement), std::make_move_iterator(codeOfBlock.begin()), std::make_move_iterator(codeOfBlock.end()));
			return true;
		}
		const bool isWholeBody = statement->body.size() == 1 && jumpsTo(statement->body.front(), DartStatement::Break, block);
		if (!replaceBreak(statement->body, block, std::move(codeOfBlock)) && !replaceBreak(statement->elseBody, block, std::move(codeOfBlock)))
			continue;
		if (statement->kind == DartStatement::If) {
			if (isWholeBody) {
				std::swap(statement->body, statement->elseBody);
				statement->condition = statement->condition->Negated();
			}
			*statement = WithMergedTests(std::move(*statement));
		}
		return true;
	}
	return false;
}

bool assigns(const std::vector<DartStatement>& statements, const std::string& variable) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		return (statement.kind == DartStatement::Assign && std::ranges::count(statement.variables, variable) != 0) || assigns(statement.body, variable) || assigns(statement.elseBody, variable);
	});
}

// The innermost statements around a jump that a `continue` or `break` without a label applies to.
struct Surroundings {
	const DartStatement* loop = nullptr;
	const DartStatement* loopOrSwitch = nullptr;

	Surroundings Inside(const DartStatement& statement) const {
		const bool isLoop = statement.kind == DartStatement::Loop;
		return { isLoop ? &statement : loop, isLoop || statement.kind == DartStatement::Switch ? &statement : loopOrSwitch };
	}
};

bool needsLabel(const DartStatement& jump, const Surroundings& around) {
	const auto* target = jump.kind == DartStatement::Continue ? around.loop : around.loopOrSwitch;
	const auto targetKind = jump.kind == DartStatement::Break ? DartStatement::Switch : DartStatement::Loop;
	return target == nullptr || target->kind != targetKind || target->block != jump.block;
}

// Returns whether the statements have a jump to the loop or switch around them that needs its label.
bool haveJumpWithLabelOf(const DartStatement& target, const std::vector<DartStatement>& statements, const Surroundings& around) {
	return std::ranges::any_of(statements, [&](const DartStatement& statement) {
		const bool isJump = target.kind == DartStatement::Switch ? jumpsTo(statement, DartStatement::Break, target.block)
			: jumpsTo(statement, DartStatement::BreakLoop, target.block) || jumpsTo(statement, DartStatement::Continue, target.block);
		return (isJump && needsLabel(statement, around)) || haveJumpWithLabelOf(target, statement.body, around.Inside(statement)) || haveJumpWithLabelOf(target, statement.elseBody, around.Inside(statement));
	});
}

std::string assignedText(const std::vector<std::string>& variables) {
	std::string names;
	for (const auto& variable : variables)
		names += (names.empty() ? "" : ", ") + variable;
	return variables.size() == 1 ? names : "(" + names + ")";
}

std::vector<DartText> textsInside(const std::vector<DartStatement>& statements, const Surroundings& around);

DartText indented(const std::vector<DartText>& texts) {
	DartText joined;
	for (const auto& text : texts)
		joined += text.IndentedByTwo();
	return joined;
}

DartText indentedTexts(const std::vector<DartStatement>& statements, const Surroundings& around) {
	return indented(textsInside(statements, around));
}

std::vector<DartText> textsInside(const std::vector<DartStatement>& statements, const Surroundings& around) {
	std::vector<DartText> texts;
	for (const auto& statement : statements) {
		if (!statement.note.empty())
			texts.push_back("// " + statement.note);
		switch (statement.kind) {
		case DartStatement::Simple:
			texts.push_back(statement.text);
			break;
		case DartStatement::Return:
			texts.push_back(statement.value.text == DartText() ? statement.text : "return " + statement.value.text + ";");
			break;
		case DartStatement::Declare:
			texts.push_back(statement.text + " " + statement.variables.front() + ";");
			break;
		case DartStatement::Assign:
			texts.push_back((statement.text == DartText() ? "" : statement.text + " ") + assignedText(statement.variables) + " = " + statement.value.text + ";");
			break;
		case DartStatement::If: {
			if (statement.body.empty()) {
				texts.push_back("if (" + statement.condition->opposite + ") {\n" + indentedTexts(statement.elseBody, around) + "}");
				break;
			}
			const auto ifText = "if (" + statement.condition->text + ") {\n" + indentedTexts(statement.body, around) + "}";
			if (!CanReachEnd(statement.body)) {
				texts.push_back(ifText);
				std::ranges::move(textsInside(statement.elseBody, around), std::back_inserter(texts));
			}
			else if (statement.elseBody.size() == 1 && statement.elseBody.front().kind == DartStatement::BreakLoop) {
				texts.push_back("if (" + statement.condition->opposite + ") {\n" + indentedTexts(statement.elseBody, around) + "}");
				std::ranges::move(textsInside(statement.body, around), std::back_inserter(texts));
			}
			else {
				const auto elseTexts = textsInside(statement.elseBody, around);
				const bool isElseIf = elseTexts.size() == 1 && statement.elseBody.front().kind == DartStatement::If;
				texts.push_back(elseTexts.empty() ? ifText : ifText + " else " + (isElseIf ? elseTexts.front() : "{\n" + indented(elseTexts) + "}"));
			}
			break;
		}
		case DartStatement::Switch: {
			const auto aroundCases = around.Inside(statement);
			DartText cases;
			for (const auto& switchCase : statement.body) {
				for (const auto& constant : switchCase.constants)
					cases += "  case " + constant + ":\n";
				if (switchCase.isDefault)
					cases += "  default:\n";
				cases += (switchCase.body.empty() ? "  break;\n" : indentedTexts(switchCase.body, aroundCases)).IndentedByTwo();
			}
			texts.push_back((haveJumpWithLabelOf(statement, statement.body, aroundCases) ? std::format("block{}:\n", statement.block) : "") + ("switch (" + statement.value.text + ") {\n") + cases + "}");
			break;
		}
		case DartStatement::Labeled:
			texts.push_back(std::format("block{}:\n{{\n", statement.block) + indentedTexts(statement.body, around) + "}");
			break;
		case DartStatement::Break:
			texts.push_back(needsLabel(statement, around) ? std::format("break block{};", statement.block) : "break;");
			break;
		case DartStatement::Loop:
			texts.push_back((haveJumpWithLabelOf(statement, statement.body, around.Inside(statement)) ? std::format("loop{}:\n", statement.block) : "") + (statement.value.text != DartText() ? "await for (" + statement.text + " in " + statement.value.text : "while (" + (statement.condition ? statement.condition->text : "true"))
				+ (statement.body.empty() ? DartText(") {}") : ") {\n" + indentedTexts(statement.body, around.Inside(statement)) + "}"));
			break;
		case DartStatement::Try:
			texts.push_back("try {\n" + indentedTexts(statement.body, around) + "}");
			for (const auto& catchClause : statement.elseBody)
				texts.back() += " " + catchClause.text + (catchClause.body.empty() ? DartText(" {}") : " {\n" + indentedTexts(catchClause.body, around) + "}");
			break;
		case DartStatement::Case:
		case DartStatement::Catch:
		case DartStatement::Finally:
			break;
		case DartStatement::BreakLoop:
		case DartStatement::Continue:
			texts.push_back((statement.kind == DartStatement::BreakLoop ? "break" : "continue") + (needsLabel(statement, around) ? std::format(" loop{}", statement.block) : "") + ";");
			break;
		}
	}
	return texts;
}

}  // namespace

bool CanReachEnd(const std::vector<DartStatement>& statements) {
	if (statements.empty())
		return true;
	const auto& last = statements.back();
	switch (last.kind) {
	case DartStatement::Simple:
	case DartStatement::Declare:
	case DartStatement::Assign:
	case DartStatement::Labeled:
		return true;
	case DartStatement::If:
		return CanReachEnd(last.body) || CanReachEnd(last.elseBody);
	case DartStatement::Try:
		return CanReachEnd(last.body) || std::ranges::any_of(last.elseBody, [](const DartStatement& catchClause) { return CanReachEnd({ catchClause }); });
	case DartStatement::Switch:
		return containsJump(last.body, DartStatement::Break, last.block) || std::ranges::any_of(last.body, [](const DartStatement& switchCase) { return CanReachEnd(switchCase.body); });
	case DartStatement::Case:
	case DartStatement::Catch:
		return CanReachEnd(last.body);
	case DartStatement::Loop:
		return last.condition || last.value.text != DartText() || containsJump(last.body, DartStatement::BreakLoop, last.block);
	case DartStatement::Finally:
	case DartStatement::Return:
	case DartStatement::Break:
	case DartStatement::BreakLoop:
	case DartStatement::Continue:
		return false;
	}
	return true;
}

// Turns the if statement at the index into a guard clause without statements that match, if it can. Returns whether it did.
static bool makeGuardClause(std::vector<DartStatement>& statements, size_t index, const std::function<bool(const DartStatement&)>& matches) {
	DartStatement guard = statements[index];
	if (guard.kind != DartStatement::If)
		return false;
	const bool doesBodyLeave = !CanReachEnd(guard.body);
	if (!doesBodyLeave && CanReachEnd(guard.elseBody))
		return false;
	auto leaving = doesBodyLeave ? std::move(guard.body) : std::move(guard.elseBody);
	auto others = doesBodyLeave ? std::move(guard.elseBody) : std::move(guard.body);
	const bool hasOtherBranch = !others.empty();
	others.insert(others.end(), statements.begin() + index + 1, statements.end());
	bool isLeavingGuard = true;
	if (!hasOtherBranch || std::ranges::any_of(leaving, matches)) {
		if (CanReachEnd(others) || std::ranges::any_of(others, matches) || std::ranges::none_of(leaving, matches))
			return false;
		std::swap(leaving, others);
		isLeavingGuard = false;
	}
	if (isLeavingGuard != doesBodyLeave)
		guard.condition = guard.condition->Negated();
	guard.body = std::move(leaving);
	guard.elseBody.clear();
	statements.erase(statements.begin() + index, statements.end());
	statements.push_back(std::move(guard));
	std::ranges::move(others, std::back_inserter(statements));
	return true;
}

std::vector<DartStatement> WithGuardClauses(std::vector<DartStatement> statements, const std::function<bool(const DartStatement&)>& hasCaughtCall, const std::function<bool(const DartStatement&)>& throwsUncaughtError) {
	auto guarded = statements;
	while (true) {
		const auto first = std::ranges::find_if(guarded, hasCaughtCall);
		const auto afterLast = std::ranges::find_if(guarded | std::views::reverse, hasCaughtCall).base();
		if (first == guarded.end() || !std::any_of(first, afterLast, throwsUncaughtError))
			return guarded;
		if (!makeGuardClause(guarded, afterLast - guarded.begin() - 1, throwsUncaughtError))
			return statements;
	}
}

std::set<std::string> VariablesReadIn(const std::vector<DartStatement>& statements) {
	std::set<std::string> variables;
	for (const auto& statement : statements) {
		variables.insert(statement.variablesRead.begin(), statement.variablesRead.end());
		variables.merge(VariablesReadIn(statement.body));
		variables.merge(VariablesReadIn(statement.elseBody));
	}
	return variables;
}

size_t CountReads(const std::vector<DartStatement>& statements, const std::string& variable) {
	const auto readsIn = [&](const DartText& text) { return (size_t)std::ranges::count(text.VariablesRead(), variable); };
	size_t count = 0;
	for (const auto& statement : statements)
		count += readsIn(statement.text) + readsIn(statement.value.text) + (statement.condition ? readsIn(statement.condition->text) : 0) + CountReads(statement.body, variable) + CountReads(statement.elseBody, variable);
	return count;
}

std::vector<DartStatement> WithVariableReplaced(std::vector<DartStatement> statements, const std::string& variable, const Expression& value) {
	const auto putValueIn = [&](DartText& text) { text = text.WithVariableReplaced(variable, value.text, value.precedence); };
	for (auto& statement : statements) {
		putValueIn(statement.text);
		putValueIn(statement.value.text);
		if (statement.condition) {
			putValueIn(statement.condition->text);
			putValueIn(statement.condition->opposite);
		}
		statement.body = WithVariableReplaced(std::move(statement.body), variable, value);
		statement.elseBody = WithVariableReplaced(std::move(statement.elseBody), variable, value);
	}
	return statements;
}

std::set<uint64_t> InstructionAddrsOf(const std::vector<DartStatement>& statements) {
	std::set<uint64_t> addrs;
	for (const auto& statement : statements) {
		addrs.insert(statement.instructionAddrs.begin(), statement.instructionAddrs.end());
		addrs.merge(InstructionAddrsOf(statement.body));
		addrs.merge(InstructionAddrsOf(statement.elseBody));
	}
	return addrs;
}

bool HasUncaughtErrors(const std::vector<DartStatement>& statements) {
	return std::ranges::any_of(statements, [](const DartStatement& statement) {
		return !statement.uncaughtAddrs.empty() || HasUncaughtErrors(statement.body) || HasUncaughtErrors(statement.elseBody);
	});
}

bool MayBecomeFinally(std::vector<DartStatement> catchClauses) {
	return isCleanup(catchClauses) || cleanupTryOf(catchClauses) != nullptr;
}

std::vector<DartStatement> WithFinallyClauses(std::vector<DartStatement> statements) {
	for (size_t i = 0; i < statements.size(); ++i) {
		if (statements[i].kind == DartStatement::Try)
			addFinally(statements, i);
		statements[i].body = WithFinallyClauses(std::move(statements[i].body));
		statements[i].elseBody = WithFinallyClauses(std::move(statements[i].elseBody));
	}
	return statements;
}

static void countReads(const std::vector<DartStatement>& statements, std::map<std::string, int>& readCounts) {
	for (const auto& statement : statements) {
		for (const auto& variable : statement.variablesRead)
			++readCounts[variable];
		countReads(statement.body, readCounts);
		countReads(statement.elseBody, readCounts);
	}
}

// Moves the declarations for which the predicate holds from the statements to `declarations`.
static void takeDeclarations(std::vector<DartStatement>& statements, const std::function<bool(const std::string&)>& predicate, std::vector<DartStatement>& declarations) {
	for (auto& statement : statements) {
		if (statement.kind == DartStatement::Assign && statement.text != DartText() && predicate(statement.variables.front())) {
			declarations.push_back({ .kind = DartStatement::Declare, .text = statement.text == DartText("final") ? "dynamic" : statement.text, .variables = statement.variables, .timesRead = statement.timesRead });
			statement.text = "";
		}
		else if (statement.kind == DartStatement::Declare && predicate(statement.variables.front()))
			declarations.push_back(statement);
		takeDeclarations(statement.body, predicate, declarations);
		takeDeclarations(statement.elseBody, predicate, declarations);
	}
	std::erase_if(statements, [&](const DartStatement& statement) { return statement.kind == DartStatement::Declare && predicate(statement.variables.front()); });
}

static std::vector<DartStatement> withDeclarationsBeforeTry(std::vector<DartStatement> statements, const std::map<std::string, int>& readCounts) {
	std::vector<DartStatement> written;
	for (auto& statement : statements) {
		statement.body = withDeclarationsBeforeTry(std::move(statement.body), readCounts);
		statement.elseBody = withDeclarationsBeforeTry(std::move(statement.elseBody), readCounts);
		if (statement.kind == DartStatement::Try) {
			std::map<std::string, int> readCountsInBody;
			countReads(statement.body, readCountsInBody);
			takeDeclarations(statement.body, [&](const std::string& variable) { return readCounts.contains(variable) && readCounts.at(variable) > readCountsInBody[variable]; }, written);
		}
		written.push_back(std::move(statement));
	}
	return written;
}

std::vector<DartStatement> WithDeclarationsBeforeTry(std::vector<DartStatement> statements) {
	std::map<std::string, int> readCounts;
	countReads(statements, readCounts);
	return withDeclarationsBeforeTry(std::move(statements), readCounts);
}

std::vector<DartStatement> WithLabelIfNeeded(std::vector<DartStatement> statements, int block) {
	removeJumpsAtEnd(statements, DartStatement::Break, block);
	if (!containsJump(statements, DartStatement::Break, block))
		return statements;
	const auto firstWithJump = std::ranges::find_if(statements, [&](const DartStatement& statement) { return containsJump({ statement }, DartStatement::Break, block); });
	if (std::next(firstWithJump) == statements.end() && firstWithJump->kind == DartStatement::Switch && firstWithJump->block == -1) {
		firstWithJump->block = block;
		return statements;
	}
	DartStatement labeled{ .kind = DartStatement::Labeled, .block = block, .body = { std::make_move_iterator(firstWithJump), std::make_move_iterator(statements.end()) } };
	statements.erase(firstWithJump, statements.end());
	statements.push_back(std::move(labeled));
	return statements;
}

DartStatement WithMergedTests(DartStatement ifStatement) {
	auto& condition = ifStatement.condition;
	const auto isTest = [](const std::vector<DartStatement>& statements) { return statements.size() == 1 && statements.front().kind == DartStatement::If; };
	const auto merge = [&](std::vector<DartStatement>& nested, std::vector<DartStatement>& other, bool isInBody) {
		if (!isTest(nested) || other.empty())
			return false;
		DartStatement test = nested.front();
		const bool sharesBody = areSame(test.body, other);
		if (!sharesBody && !areSame(test.elseBody, other))
			return false;
		// The shared code runs when either test leads to it.
		const auto first = isInBody ? condition->Negated() : *condition;
		const auto second = sharesBody ? *test.condition : test.condition->Negated();
		const auto leadsToOther = eitherOf(first, second);
		condition = isInBody ? leadsToOther.Negated() : leadsToOther;
		ifStatement.instructionAddrs.merge(test.instructionAddrs);
		ifStatement.variablesRead.merge(test.variablesRead);
		other.front().instructionAddrs.merge(InstructionAddrsOf(sharesBody ? test.body : test.elseBody));
		nested = sharesBody ? std::move(test.elseBody) : std::move(test.body);
		return true;
	};
	while (merge(ifStatement.body, ifStatement.elseBody, true) || merge(ifStatement.elseBody, ifStatement.body, false)) {}
	return ifStatement;
}

std::vector<DartStatement> WithEqualCasesMerged(std::vector<DartStatement> cases) {
	std::vector<DartStatement> merged;
	for (auto& switchCase : cases) {
		const auto same = std::ranges::find_if(merged, [&](const DartStatement& other) { return areSame(other.body, switchCase.body); });
		if (same == merged.end()) {
			merged.push_back(std::move(switchCase));
			continue;
		}
		if (!same->body.empty())
			same->body.front().instructionAddrs.merge(InstructionAddrsOf(switchCase.body));
		if (switchCase.isDefault) {
			switchCase.body = std::move(same->body);
			merged.erase(same);
			merged.push_back(std::move(switchCase));
		}
		else
			std::ranges::move(switchCase.constants, std::back_inserter(same->constants));
	}
	return merged;
}

bool HasOneNestedBreak(const std::vector<DartStatement>& statements, int block) {
	return breakCount(statements, block) == 1 && !jumpsTo(statements.back(), DartStatement::Break, block) && containsBreakOutsideLoopsAndTries(statements, block);
}

std::vector<DartStatement> WithCodeInPlaceOfBreak(std::vector<DartStatement> statements, int block, std::vector<DartStatement> codeOfBlock) {
	replaceBreak(statements, block, std::move(codeOfBlock));
	return statements;
}

static std::optional<DartStatement> assignmentOfChoice(const DartStatement& ifStatement, const Expression* comparedValue = nullptr) {
	const auto isAssignment = [](const std::vector<DartStatement>& statements) { return statements.size() == 1 && statements.front().kind == DartStatement::Assign && statements.front().text == DartText() && statements.front().value.precedence > kConditionalPrecedence; };
	if (!isAssignment(ifStatement.body) || !isAssignment(ifStatement.elseBody))
		return std::nullopt;
	auto assignment = ifStatement.body.front();
	const auto& otherAssignment = ifStatement.elseBody.front();
	if (assignment.variables != otherAssignment.variables)
		return std::nullopt;
	const auto& condition = *ifStatement.condition;
	const auto value = comparedValue != nullptr ? choiceForNull({ *comparedValue, condition.comparedToNull->value, condition.comparedToNull->holdsForNull }, assignment.value, otherAssignment.value) : choice(condition, assignment.value, otherAssignment.value);
	if (!value)
		return std::nullopt;
	assignment.value = *value;
	assignment.instructionAddrs = InstructionAddrsOf({ ifStatement });
	return assignment;
}

static std::optional<DartStatement> assignmentOfSwitch(const DartStatement& switchStatement) {
	const auto& cases = switchStatement.body;
	const auto assignsSameVariables = [&](const DartStatement& switchCase) {
		return switchCase.body.size() == 1 && switchCase.body.front().kind == DartStatement::Assign && switchCase.body.front().text == DartText() && switchCase.body.front().variables == cases.front().body.front().variables;
	};
	if (cases.front().body.empty() || !std::ranges::all_of(cases, assignsSameVariables))
		return std::nullopt;
	std::vector<DartText> arms;
	for (const auto& switchCase : cases) {
		DartText pattern;
		for (const auto& constant : switchCase.constants)
			pattern += (pattern == DartText() ? "" : " || ") + constant;
		if (switchCase.isDefault)
			pattern += pattern == DartText() ? "_" : " || _";
		arms.push_back(pattern + " => " + switchCase.body.front().value.text.AsConditional() + ",");
	}
	auto assignment = cases.front().body.front();
	assignment.value = { .text = "switch (" + switchStatement.value.text + ") {\n" + indented(arms) + "}", .precedence = kPrimaryPrecedence,
		.isBool = std::ranges::all_of(cases, [](const DartStatement& switchCase) { return switchCase.body.front().value.isBool; }) };
	assignment.instructionAddrs = InstructionAddrsOf({ switchStatement });
	return assignment;
}

static void moveLastValueInto(DartStatement& next, std::vector<DartStatement>& statements) {
	const auto last = std::ranges::find_if(statements.rbegin(), statements.rend(), [](const DartStatement& statement) { return statement.kind != DartStatement::Declare; });
	if (last == statements.rend() || last->kind != DartStatement::Assign || last->text != DartText("final"))
		return;
	const auto& [value, timesRead] = std::tie(last->value, last->timesRead);
	const DartText variable = last->variables.front();
	const bool isIf = next.kind == DartStatement::If;
	if ((timesRead == 1 || next.kind == DartStatement::Return) && next.value.text == variable)
		next.value = value;
	else if (timesRead == 1 && isIf && next.condition->text == variable)
		next.condition = conditionThat(value);
	else if (timesRead == 1 && isIf && next.condition->opposite == variable)
		next.condition = conditionThat(value).Negated();
	else if (auto assignment = timesRead == 2 && value.precedence > kConditionalPrecedence && isIf && next.condition->comparedToNull && next.condition->comparedToNull->operand.text == variable ? assignmentOfChoice(next, &value) : std::nullopt)
		next = std::move(*assignment);
	else
		return;
	next.instructionAddrs.merge(last->instructionAddrs);
	statements.erase(std::next(last).base());
}

static void declareWhereAssigned(DartStatement& assignment, std::vector<DartStatement>& before, std::span<const DartStatement> after) {
	const auto assignsVariable = [&](const DartStatement& statement) { return assigns({ statement }, assignment.variables.front()); };
	const auto declaration = std::ranges::find_if(before, [&](const DartStatement& statement) { return statement.kind == DartStatement::Declare && statement.variables == assignment.variables; });
	if (declaration == before.end() || std::any_of(declaration, before.end(), assignsVariable))
		return;
	assignment.text = std::ranges::any_of(after, assignsVariable) ? declaration->text : "final";
	assignment.timesRead = declaration->timesRead;
	before.erase(declaration);
}

std::vector<DartStatement> WithChoicesAsValues(std::vector<DartStatement> statements) {
	std::vector<DartStatement> written;
	for (size_t i = 0; i < statements.size(); ++i) {
		auto statement = std::move(statements[i]);
		statement.body = WithChoicesAsValues(std::move(statement.body));
		statement.elseBody = WithChoicesAsValues(std::move(statement.elseBody));
		moveLastValueInto(statement, written);
		if (auto assignment = statement.kind == DartStatement::If ? assignmentOfChoice(statement) : std::nullopt)
			statement = std::move(*assignment);
		if (auto assignment = statement.kind == DartStatement::Switch ? assignmentOfSwitch(statement) : std::nullopt)
			statement = std::move(*assignment);
		if (statement.kind == DartStatement::Assign)
			declareWhereAssigned(statement, written, std::span(statements).subspan(i + 1));
		written.push_back(std::move(statement));
	}
	return written;
}

static bool addNotesOnUncaughtErrors(std::vector<DartStatement>& statements, std::vector<const DartStatement*>& triesAround) {
	return std::ranges::all_of(statements, [&](DartStatement& statement) {
		std::set<size_t> skippedTryCounts;
		for (const uint64_t addr : statement.instructionAddrs) {
			const auto innermostFirst = triesAround | std::views::reverse;
			const auto catching = std::ranges::find_if(innermostFirst, [&](const DartStatement* tryStatement) { return !tryStatement->uncaughtAddrs.contains(addr); });
			const bool mayThrow = std::ranges::any_of(triesAround, [&](const DartStatement* tryStatement) { return tryStatement->caughtAddrs.contains(addr) || tryStatement->uncaughtAddrs.contains(addr); });
			if (mayThrow)
				skippedTryCounts.insert(catching - innermostFirst.begin());
		}
		const size_t skippedTries = skippedTryCounts.empty() ? 0 : *skippedTryCounts.begin();
		if (skippedTryCounts.size() > 1 || (statement.kind == DartStatement::Catch && skippedTries != 0))
			return false;
		if (skippedTries != 0)
			statement.note = std::format("The {} around this statement {} catch {}:", skippedTries > 1 ? std::format("{} innermost `try`s", skippedTries) : triesAround.size() > 1 ? "innermost `try`" : "`try`",
				skippedTries > 1 ? "don't" : "doesn't", statement.condition ? "errors of the statement's condition" : statement.kind == DartStatement::Switch ? "errors of the value it switches on" : "its errors");
		if (statement.kind != DartStatement::Try)
			return addNotesOnUncaughtErrors(statement.body, triesAround) && addNotesOnUncaughtErrors(statement.elseBody, triesAround);
		const DartStatement tryAround{ .kind = DartStatement::Try, .caughtAddrs = statement.caughtAddrs, .uncaughtAddrs = statement.uncaughtAddrs };
		triesAround.push_back(&tryAround);
		const bool isNoted = addNotesOnUncaughtErrors(statement.body, triesAround);
		triesAround.pop_back();
		return isNoted && addNotesOnUncaughtErrors(statement.elseBody, triesAround);
	});
}

std::optional<std::vector<DartStatement>> WithNotesOnUncaughtErrors(std::vector<DartStatement> statements) {
	std::vector<const DartStatement*> triesAround;
	return addNotesOnUncaughtErrors(statements, triesAround) ? std::optional(std::move(statements)) : std::nullopt;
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
	loop.condition = onlyBreaks(test.body) ? test.condition->Negated() : test.condition;
	loop.instructionAddrs = test.instructionAddrs;
	loop.variablesRead = test.variablesRead;
	auto repeated = onlyBreaks(test.body) ? test.elseBody : test.body;
	repeated.insert(repeated.end(), std::make_move_iterator(loop.body.begin() + 1), std::make_move_iterator(loop.body.end()));
	loop.body = std::move(repeated);
	return loop;
}

DartStatement AwaitForOver(const Expression& stream, const DartText& eventDeclaration, std::vector<DartStatement> body, int header) {
	removeJumpsAtEnd(body, DartStatement::Continue, header);
	return { .kind = DartStatement::Loop, .text = eventDeclaration, .value = stream, .block = header, .body = std::move(body) };
}

std::vector<DartText> DartTexts(const std::vector<DartStatement>& statements) {
	auto texts = textsInside(statements, {});
	if (!texts.empty() && texts.back() == ReturnWithoutValue)
		texts.pop_back();
	return texts;
}

#include "pch.h"
#include "DartText.h"
#include <algorithm>

DartText::DartText(std::string text)
{
	if (!text.empty())
		pieces.push_back(std::move(text));
}

DartText& DartText::operator+=(const DartText& other)
{
	auto read = other.variableReads.begin();
	for (size_t i = 0; i < other.pieces.size(); ++i) {
		const auto& piece = other.pieces[i];
		const auto* text = std::get_if<std::string>(&piece);
		auto* lastText = pieces.empty() ? nullptr : std::get_if<std::string>(&pieces.back());
		const bool extendsLast = text != nullptr && lastText != nullptr;
		const size_t start = extendsLast ? lastText->size() : 0;
		if (extendsLast)
			*lastText += *text;
		else
			pieces.push_back(piece);
		for (; read != other.variableReads.end() && read->piece == i; ++read)
			variableReads.push_back({ read->name, pieces.size() - 1, start + read->position, read->precedence, read->isConditional });
	}
	return *this;
}

DartText DartText::Variable(std::string name)
{
	DartText text(name);
	text.variableReads.push_back({ std::move(name), 0, 0, 0, false });
	return text;
}

DartText DartText::AsOperand(int precedence) const
{
	DartText operand = *this;
	if (variableReads.size() == 1 && *this == DartText(variableReads.front().name))
		operand.variableReads.front().precedence = std::max(precedence, variableReads.front().precedence);
	return operand;
}

DartText DartText::AsConditional() const
{
	DartText conditional = *this;
	for (auto& read : conditional.variableReads)
		read.isConditional = true;
	return conditional;
}

bool DartText::ReadsConditionally(const std::string& variable) const
{
	return std::ranges::any_of(variableReads, [&](const VariableRead& read) { return read.isConditional && read.name == variable; });
}

std::vector<std::string> DartText::VariablesRead() const
{
	std::vector<std::string> names;
	for (const auto& read : variableReads)
		names.push_back(read.name);
	return names;
}

DartText DartText::WithVariableReplaced(const std::string& name, const DartText& value, int precedenceOfValue) const
{
	DartText result;
	auto read = variableReads.begin();
	for (size_t i = 0; i < pieces.size(); ++i) {
		const auto* text = std::get_if<std::string>(&pieces[i]);
		if (text == nullptr) {
			result.pieces.push_back(pieces[i]);
			continue;
		}
		size_t position = 0;
		for (; read != variableReads.end() && read->piece == i; ++read) {
			result += text->substr(position, read->position - position);
			position = read->position + read->name.size();
			const auto replacement = read->name != name ? Variable(read->name).AsOperand(read->precedence) : precedenceOfValue < read->precedence ? "(" + value + ")" : value;
			result += read->isConditional ? replacement.AsConditional() : replacement;
		}
		result += text->substr(position);
	}
	return result;
}

bool DartText::HasUnknownArguments() const
{
	return std::ranges::any_of(pieces, [](const Piece& piece) { return std::holds_alternative<UnknownPart>(piece); });
}

std::optional<std::string> DartText::String() const
{
	if (UsesClosures() || HasUnknownArguments())
		return std::nullopt;
	return WithClosures({});
}

std::optional<DartText> DartText::WithoutPrefix(std::string_view prefix) const
{
	const auto* start = pieces.empty() ? nullptr : std::get_if<std::string>(&pieces.front());
	if (start == nullptr || !start->starts_with(prefix))
		return std::nullopt;
	DartText rest = start->substr(prefix.size());
	rest.pieces.insert(rest.pieces.end(), pieces.begin() + 1, pieces.end());
	return rest;
}

void DartText::MarkAsDartOf(const SsaValue* value)
{
	const auto* lastText = std::get_if<std::string>(&pieces.back());
	valuesAtStart.push_back({ value, pieces.size(), lastText != nullptr ? lastText->size() : 0 });
}

std::optional<DartText> DartText::AfterDartOf(const SsaValue* value) const
{
	const auto end = std::ranges::find(valuesAtStart, value, &EndOfValue::value);
	if (end == valuesAtStart.end())
		return std::nullopt;
	const auto* lastText = std::get_if<std::string>(&pieces[end->pieceCount - 1]);
	DartText rest = lastText != nullptr ? lastText->substr(end->sizeOfLastPiece) : "";
	const size_t firstPiece = end->pieceCount - rest.pieces.size();
	rest.pieces.insert(rest.pieces.end(), pieces.begin() + end->pieceCount, pieces.end());
	for (auto read : variableReads) {
		const size_t start = read.piece == end->pieceCount - 1 ? end->sizeOfLastPiece : 0;
		if (read.piece < firstPiece || read.position < start)
			continue;
		read.position -= start;
		read.piece -= firstPiece;
		rest.variableReads.push_back(std::move(read));
	}
	return rest;
}

int DartText::UseCount(const CreatedClosure& closure) const
{
	return (int)std::ranges::count(pieces, Piece{ closure });
}

bool DartText::UsesClosures() const
{
	return std::ranges::any_of(pieces, [](const Piece& piece) { return std::holds_alternative<CreatedClosure>(piece); });
}

DartText DartText::IndentedByTwo() const
{
	DartText indented;
	bool atLineStart = true;
	auto read = variableReads.begin();
	for (size_t i = 0; i < pieces.size(); ++i) {
		const auto& piece = pieces[i];
		if (const auto* text = std::get_if<std::string>(&piece)) {
			std::string indentedText;
			std::vector<VariableRead> readsOfText;
			for (size_t position = 0; position < text->size(); ++position) {
				const char ch = (*text)[position];
				if (atLineStart && ch != '\n')
					indentedText += "  ";
				if (read != variableReads.end() && read->piece == i && read->position == position) {
					readsOfText.push_back({ read->name, 0, indentedText.size(), read->precedence, read->isConditional });
					++read;
				}
				indentedText += ch;
				atLineStart = ch == '\n';
			}
			DartText part = std::move(indentedText);
			part.variableReads = std::move(readsOfText);
			indented += part;
		}
		else {
			if (atLineStart)
				indented += "  ";
			indented.pieces.push_back(piece);
			atLineStart = false;
		}
	}
	return atLineStart ? indented : indented + "\n";
}

std::string DartText::WithClosures(const std::map<CreatedClosure, std::string>& dartOfClosure) const
{
	std::string result;
	for (const auto& piece : pieces) {
		if (const auto* text = std::get_if<std::string>(&piece)) {
			result += *text;
			continue;
		}
		if (const auto* part = std::get_if<UnknownPart>(&piece)) {
			result += *part == UnknownPart::Arguments ? "/* unknown arguments */" : " /* unknown type arguments */ ";
			continue;
		}
		const auto lineStart = result.rfind('\n') + 1;
		const std::string indentation(std::min(result.find_first_not_of(' ', lineStart), result.size()) - lineStart, ' ');
		const auto& closure = dartOfClosure.at(std::get<CreatedClosure>(piece));
		for (size_t i = 0; i < closure.size(); ++i) {
			result += closure[i];
			if (closure[i] == '\n' && closure[i + 1] != '\n')
				result += indentation;
		}
	}
	return result;
}

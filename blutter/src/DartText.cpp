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
	for (const auto& piece : other.pieces) {
		const auto* text = std::get_if<std::string>(&piece);
		auto* lastText = pieces.empty() ? nullptr : std::get_if<std::string>(&pieces.back());
		if (text != nullptr && lastText != nullptr)
			*lastText += *text;
		else
			pieces.push_back(piece);
	}
	return *this;
}

bool DartText::Contains(std::string_view text) const
{
	return std::ranges::any_of(pieces, [&](const Piece& piece) {
		const auto* pieceText = std::get_if<std::string>(&piece);
		return pieceText != nullptr && pieceText->find(text) != std::string::npos;
	});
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
	rest.pieces.insert(rest.pieces.end(), pieces.begin() + end->pieceCount, pieces.end());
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
	for (const auto& piece : pieces) {
		if (const auto* text = std::get_if<std::string>(&piece)) {
			std::string indentedText;
			for (const char ch : *text) {
				if (atLineStart && ch != '\n')
					indentedText += "  ";
				indentedText += ch;
				atLineStart = ch == '\n';
			}
			indented += indentedText;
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
			result += *part == UnknownPart::Arguments ? "/* unknown arguments */" : "/* unknown type arguments */";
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

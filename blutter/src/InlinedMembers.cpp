#include "pch.h"
#include "InlinedMembers.h"
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

const InlinedMember::Part* InlinedMember::PrivateCall() const {
	const auto call = object.kind == Part::Operation ? std::ranges::find(object.parts, Part::Call, &Part::kind) : object.parts.end();
	return object.kind == Part::Call ? &object : call != object.parts.end() ? &*call : nullptr;
}

std::vector<InlinedMember> readInlinedMembers(const std::filesystem::path& path) {
	using Kind = InlinedMember::Kind;
	using Part = InlinedMember::Part;
	using Returned = InlinedMember::Returned;
	static const std::map<std::string, Kind> kinds{ { "getter", Kind::Getter }, { "method", Kind::Method }, { "operator", Kind::Operator },
		{ "function", Kind::Function }, { "static getter", Kind::StaticGetter }, { "constructor", Kind::Constructor } };
	static const std::map<std::string, Returned> kindsOfResult{ { "result", Returned::Object }, { "nothing", Returned::Nothing }, { "first argument", Returned::FirstArgument } };
	static const std::map<std::string, Part::Kind> kindsOfPart{ { "argument", Part::Argument }, { "constant", Part::Constant },
		{ "static field", Part::StaticField }, { "call", Part::Call }, { "object", Part::Object },
		{ "operation", Part::Operation }, { "alternatives", Part::Alternatives }, { "named argument", Part::NamedArgument } };
	std::vector<InlinedMember> members;
	Part* root = nullptr;
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		if (!line.starts_with("inlined") && !line.starts_with("part\t") && line != "condition")
			continue;
		std::vector<std::string> columns;
		std::istringstream remaining(line + "\t");
		for (std::string column; std::getline(remaining, column, '\t');)
			columns.push_back(column);
		if (columns[0] == "inlined" || columns[0] == "inlined call") {
			members.push_back({ kinds.at(columns[1]), columns[2], columns[3], columns[4] });
			root = &members.back().object;
			if (columns[0] == "inlined call")
				members.back().returned = kindsOfResult.at(columns[5]);
			else if (!columns[7].empty())
				members.back().nullMember = { columns[5], columns[6], columns[7] };
		}
		else if (columns[0] == "inlined parameter") {
			members.back().parameters.push_back({ columns[1], columns[2] == "named", columns[3] == "required", columns[4], columns[5] == "int" });
		}
		else if (columns[0] == "condition") {
			root = &members.back().conditions.emplace_back();
		}
		else {
			auto* part = root;
			for (int depth = std::stoi(columns[1]); depth > 0; --depth)
				part = depth == 1 ? &part->parts.emplace_back() : &part->parts.back();
			part->kind = kindsOfPart.at(columns[2]);
			if (part->kind == Part::StaticField || part->kind == Part::Call)
				part->member = { columns[3], columns[4], columns[5] };
			else if (part->kind == Part::Object) {
				part->member = { columns[3], columns[4] };
				part->fieldName = columns[5];
			}
			else if (part->kind != Part::Alternatives)
				part->text = columns[3];
		}
	}
	return members;
}

#include "pch.h"
#include "InlinedMembers.h"
#include <fstream>
#include <map>
#include <sstream>

std::vector<InlinedMember> readInlinedMembers(const std::filesystem::path& path) {
	static const std::map<std::string, InlinedMember::Part::Kind> kinds{ { "argument", InlinedMember::Part::Argument }, { "constant", InlinedMember::Part::Constant },
		{ "static field", InlinedMember::Part::StaticField }, { "call", InlinedMember::Part::Call }, { "object", InlinedMember::Part::Object } };
	std::vector<InlinedMember> members;
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		if (!line.starts_with("inlined") && !line.starts_with("part\t"))
			continue;
		std::vector<std::string> columns;
		std::istringstream remaining(line + "\t");
		for (std::string column; std::getline(remaining, column, '\t');)
			columns.push_back(column);
		if (columns[0] == "inlined") {
			members.push_back({ columns[1] == "getter", columns[2], columns[3], columns[4] });
			if (!columns[7].empty())
				members.back().nullMember = { columns[5], columns[6], columns[7] };
		}
		else if (columns[0] == "inlined parameter") {
			members.back().parameters.push_back({ columns[1], columns[2] == "named", columns[3] == "required", columns[4] });
		}
		else {
			auto* part = &members.back().object;
			for (int depth = std::stoi(columns[1]); depth > 0; --depth)
				part = depth == 1 ? &part->parts.emplace_back() : &part->parts.back();
			part->kind = kinds.at(columns[2]);
			if (part->kind == InlinedMember::Part::Argument || part->kind == InlinedMember::Part::Constant)
				part->text = columns[3];
			else if (part->kind == InlinedMember::Part::Object) {
				part->member = { columns[3], columns[4] };
				part->fieldName = columns[5];
			}
			else
				part->member = { columns[3], columns[4], columns[5] };
		}
	}
	return members;
}

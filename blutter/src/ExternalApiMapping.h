#pragma once

#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// A normalized, version-bound public API mapping. The Python entry point
// validates JSON and pubspec.lock before passing this small TSV sidecar to the
// native emitter. No package or product name is hard-coded here.
class ExternalApiMapping {
public:
	struct Binding {
		int aotPosition;
		std::optional<int> publicPosition;
		std::string publicName;
	};
	struct Rule {
		std::string library;
		std::string owner;
		std::string member;
		bool isStatic;
		std::string publicLibrary;
		std::string publicOwner;
		std::string publicMember;
		int typeArguments;
		int positional;
		std::vector<std::string> named;
		int publicPositional;
		std::set<std::string> publicNamed;
		std::vector<Binding> bindings;
	};

	static ExternalApiMapping Load(const std::filesystem::path& path) {
		std::ifstream stream(path);
		if (!stream)
			throw std::runtime_error("cannot open external API mapping");
		ExternalApiMapping map;
		std::string line;
		if (!std::getline(stream, line) || line != "decomplutter-external-api-map\t1")
			throw std::runtime_error("invalid external API mapping header");
		while (std::getline(stream, line)) {
			if (line.empty())
				continue;
			auto fields = split(line);
			if (fields.empty())
				throw std::runtime_error("invalid external API mapping line");
			if (fields[0] == "dependency" && fields.size() == 3) {
				map.dependencies[fields[1]] = fields[2];
				continue;
			}
			if (fields[0] == "external-library" && fields.size() == 3) {
				map.externalLibraries.insert(fields[1]);
				continue;
			}
			if (fields[0] != "call" || fields.size() != 14)
				throw std::runtime_error("invalid external API mapping line");
			Rule rule{ fields[1], fields[2], fields[3], fields[4] == "static", fields[5], fields[6], fields[7],
				std::stoi(fields[8]), std::stoi(fields[9]), splitComma(fields[10]), std::stoi(fields[11]), {}, {} };
			for (const auto& name : splitComma(fields[12]))
				if (!name.empty()) rule.publicNamed.insert(name);
			int index = 0;
			for (const auto& value : splitComma(fields[13])) {
				if (value.starts_with("p:"))
					rule.bindings.push_back({ index++, std::stoi(value.substr(2)), {} });
				else if (value.starts_with("n:"))
					rule.bindings.push_back({ index++, std::nullopt, value.substr(2) });
				else
					throw std::runtime_error("invalid external API mapping argument binding");
			}
			if (!map.rules.emplace(key(rule), std::move(rule)).second)
				throw std::runtime_error("duplicate external API mapping target");
		}
		return map;
	}

	const Rule* Find(std::string_view library, std::string_view owner, std::string_view member, bool isStatic) const {
		const auto it = rules.find(key(library, owner, member, isStatic));
		return it == rules.end() ? nullptr : &it->second;
	}
	bool IsExternalLibrary(std::string_view uri) const {
		if (externalLibraries.contains(std::string(uri)))
			return true;
		for (const auto& library : externalLibraries)
			if (uri.starts_with(library) && uri.size() > library.size() && uri[library.size()] == '/')
				return true;
		return false;
	}
	const std::set<std::string>& ExternalLibraries() const { return externalLibraries; }
	std::set<std::string> ExternalNames(std::string_view uri) const {
		std::set<std::string> names;
		for (const auto& [_, rule] : rules)
			if (rule.publicLibrary == uri)
				names.insert(rule.publicOwner);
		return names;
	}
	const std::map<std::string, std::string>& Dependencies() const { return dependencies; }
	std::map<std::string, std::set<std::string>> Imports() const {
		std::map<std::string, std::set<std::string>> result;
		for (const auto& [_, rule] : rules)
			result[rule.publicLibrary].insert(rule.publicOwner);
		return result;
	}

private:
	static std::vector<std::string> split(std::string_view text) {
		std::vector<std::string> result;
		size_t begin = 0;
		while (true) {
			size_t end = text.find('\t', begin);
			result.emplace_back(text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin));
			if (end == std::string_view::npos)
				return result;
			begin = end + 1;
		}
	}
	static std::vector<std::string> splitComma(std::string_view text) {
		std::vector<std::string> result;
		if (text.empty())
			return result;
		size_t begin = 0;
		while (true) {
			size_t end = text.find(',', begin);
			result.emplace_back(text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin));
			if (end == std::string_view::npos)
				return result;
			begin = end + 1;
		}
	}
	static std::string key(std::string_view library, std::string_view owner, std::string_view member, bool isStatic) {
		return std::string(library) + "\n" + std::string(owner) + "\n" + std::string(member) + "\n" + (isStatic ? "1" : "0");
	}
	static std::string key(const Rule& rule) { return key(rule.library, rule.owner, rule.member, rule.isStatic); }
	std::map<std::string, std::string> dependencies;
	std::set<std::string> externalLibraries;
	std::map<std::string, Rule> rules;
};

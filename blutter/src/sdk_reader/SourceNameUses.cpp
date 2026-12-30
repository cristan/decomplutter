#include "pch.h"
#include "SourceNameUses.h"
#include <algorithm>

namespace source {

namespace {

bool isAssignedAt(const SyntaxNode& name) {
	const auto after = name.TextAfter();
	const auto next = after.substr(std::min(after.find_first_not_of(" \t\r\n"), after.size()));
	return next.starts_with('=') && !next.starts_with("==") && !next.starts_with("=>");
}

bool isDeclaration(const SyntaxNode& parentOfName) {
	return parentOfName.Is("initialized_identifier") || parentOfName.Is("static_final_declaration") || parentOfName.Is("identifier_list");
}

// Such as `ui.Image` for `ui.Image<int>` and `super.named`, or nothing for `a[0]`.
std::optional<std::string> simpleNameOf(const SyntaxNode& node) {
	if (node.Is("identifier") || node.Is("type_identifier") || node.Is("this") || node.Is("super"))
		return std::string(node.Text());
	if (node.Is("instantiation_expression"))
		return simpleNameOf(node.Field("function"));
	if (node.Is("type"))
		return withoutTypeArguments(node.TextOnOneLine());
	const auto owner = node.Is("member_expression") ? simpleNameOf(node.Field("object")) : std::nullopt;
	return owner ? std::optional(*owner + "." + std::string(node.Field("property").Text())) : std::nullopt;
}

std::optional<std::string> calleeOf(const SyntaxNode& call) {
	if (call.Is("call_expression"))
		return simpleNameOf(call.Field("function"));
	if (call.Is("initializer_list_entry") || call.Is("redirection")) {
		const auto name = call.Child("identifier");
		return (call.Has("super") ? "super" : "this") + (name ? "." + std::string(name.Text()) : "");
	}
	const auto cls = call.Field("type") ? simpleNameOf(call.Field("type")) : std::nullopt;
	const auto constructor = cls ? call.Field("constructor") : SyntaxNode{};
	return constructor ? *cls + "." + std::string(constructor.Text()) : cls;
}

// Returns the variable or field of `this` that `name = value`, `this.name = value` or `name[key] = value` changes.
std::optional<std::string> changedBy(const SyntaxNode& assignable) {
	const auto object = assignable.Field("object");
	if (!object)
		return std::string(assignable.Text());
	const auto member = assignable.Field("index") ? object : assignable;
	if (member.Is("identifier"))
		return std::string(member.Text());
	const auto property = member.Field("property");
	return property && member.Field("object").Is("this") ? std::optional(std::string(property.Text())) : std::nullopt;
}

// Returns the variables in the pattern of `if (value case ...)`.
std::vector<std::string> variablesOfPatternIn(const SyntaxNode& ifStatement) {
	std::vector<std::string> variables;
	const auto consequence = ifStatement.Field("consequence");
	bool isPattern = false;
	for (const auto& child : ifStatement.Children()) {
		if (child == consequence || child.Is("when"))
			break;
		if (isPattern)
			child.VisitWordsOutsideAsserts([&](const SyntaxNode::Path& path) {
				if (path.back().Is("identifier") && (path.size() == 1 ? child : path[path.size() - 2]).Is("variable_pattern"))
					variables.emplace_back(path.back().Text());
			});
		isPattern |= child.Is("case");
	}
	return variables;
}

bool usesValue(const SyntaxNode& name, const SyntaxNode& parent) {
	if (parent.Is("label") || parent.Is("static_member_shorthand") || parent.Is("cascade_selector") || (parent.Is("assignable_expression") && !parent.Field("object")))
		return false;
	return std::ranges::none_of(std::initializer_list<std::string_view>{ "name", "property", "constructor" }, [&](auto field) { return parent.Field(field) == name; });
}

// Returns where the code around a name brings its value, or nothing when it can go anywhere.
std::optional<std::set<Destination>> destinationsAt(const SyntaxNode::Path& pathToName) {
	std::set<Destination> destinations;
	std::string argumentName;
	bool isAssigned = false;
	bool isStatementKnown = false;
	for (size_t i = pathToName.size() - 1; i > 0; --i) {
		const auto& child = pathToName[i];
		const auto& parent = pathToName[i - 1];
		const auto kind = parent.Kind();
		const bool isClosure = kind == "function_expression";
		if (kind == "local_function_declaration" || (isClosure && (isStatementKnown || isAssigned)))
			return std::nullopt;
		if (isStatementKnown)
			continue;
		if (kind == "named_argument")
			argumentName = parent.Child("label").Child("identifier").Text();
		else if (kind == "arguments") {
			const auto callee = isAssigned ? std::nullopt : calleeOf(pathToName[i - 2]);
			if (!callee)
				return std::nullopt;
			const auto arguments = parent.Children();
			const auto isPositional = [](const SyntaxNode& argument) { return !argument.Is("(") && !argument.Is(",") && !argument.Is("named_argument"); };
			destinations.insert({ *callee, argumentName, argumentName.empty() ? (size_t)std::ranges::count_if(arguments.begin(), std::ranges::find(arguments, child), isPositional) : 0 });
			argumentName.clear();
		}
		else if (kind == "assignment_expression") {
			const auto changed = parent.Field("right") == child ? changedBy(parent.Field("left")) : std::nullopt;
			if (!changed)
				return std::nullopt;
			destinations.insert({ "", *changed });
			isAssigned = true;
		}
		else if (kind == "initialized_variable_declaration" || kind == "initialized_identifier" || kind == "field_initializer") {
			destinations.insert({ "", std::string(parent.Field("name").Text()) });
			isStatementKnown = true;
		}
		else if (kind == "return_statement" || kind == "while_statement" || kind == "do_statement" || (kind == "for_statement" && parent.Field("condition") == child))
			isStatementKnown = true;
		else if (kind == "if_statement") {
			for (const auto& variable : variablesOfPatternIn(parent))
				destinations.insert({ "", variable });
			isStatementKnown = true;
		}
		else if (kind == "expression_statement") {
			if (!isAssigned && !child.Is("throw_expression"))
				return std::nullopt;
			isStatementKnown = true;
		}
		else if (kind == "cascade_section" || kind.starts_with("pattern_") || kind.ends_with("_statement") || (isAssigned && kind != "function_body"))
			return std::nullopt;
	}
	return destinations;
}

using PathsToName = std::map<std::string, std::vector<SyntaxNode::Path>>;

// Also returns where the code brings the values of the local variables that hold the parameter's value.
std::optional<std::set<Destination>> destinationsOf(const std::string& parameter, const PathsToName& pathsToName) {
	std::set<Destination> destinations;
	std::vector<std::string> names{ parameter };
	for (size_t i = 0; i < names.size(); ++i) {
		const auto paths = pathsToName.find(names[i]);
		if (paths == pathsToName.end())
			continue;
		for (const auto& path : paths->second) {
			if (!usesValue(path.back(), path[path.size() - 2]))
				continue;
			const auto found = destinationsAt(path);
			if (!found)
				return std::nullopt;
			for (const auto& destination : *found)
				if (destinations.insert(destination).second && destination.callee.empty() && std::ranges::find(names, destination.name) == names.end())
					names.push_back(destination.name);
		}
	}
	return destinations;
}

}  // namespace

std::unordered_set<std::string> namesIn(const SyntaxNode& file) {
	std::unordered_set<std::string> names;
	file.VisitWords([&](const SyntaxNode::Path& path) { names.emplace(path.back().Text()); });
	return names;
}

std::unordered_set<std::string> privateNamesReadIn(const SyntaxNode& file) {
	std::unordered_set<std::string> names;
	file.VisitWordsOutsideAsserts([&](const SyntaxNode::Path& path) {
		if (const auto name = path.back().Text(); name.starts_with('_') && !isDeclaration(path[path.size() - 2]) && !isAssignedAt(path.back()))
			names.emplace(name);
	});
	return names;
}

NameUses nameUsesIn(const std::vector<SyntaxNode>& code, const std::vector<Parameter>& parameters) {
	NameUses uses;
	PathsToName pathsToName;
	for (const auto& part : code)
		part.VisitWordsOutsideAsserts([&](const SyntaxNode::Path& path) {
			const auto name = path.back().Text();
			uses.names.emplace(name);
			if (!parameters.empty() && path.size() > 1)
				pathsToName[std::string(name)].push_back(path);
		});
	for (const auto& parameter : parameters)
		uses.destinations[parameter.name] = destinationsOf(parameter.name, pathsToName);
	return uses;
}

}  // namespace source

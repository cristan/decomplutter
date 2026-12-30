#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include <tree_sitter/api.h>

// A part of a Dart file, such as an expression, as tree-sitter parsed it.
class SyntaxNode {
public:
	SyntaxNode() = default;
	SyntaxNode(TSNode node, const std::string& file) : node(node), file(&file) {}

	explicit operator bool() const { return !ts_node_is_null(node); }
	bool operator==(const SyntaxNode& other) const { return ts_node_eq(node, other.node); }

	std::string_view Kind() const { return ts_node_type(node); }
	bool Is(std::string_view kind) const { return *this && Kind() == kind; }
	bool HasError() const { return ts_node_has_error(node); }
	std::string_view Text() const;
	// Such as `Map<String, int>` for a type that takes two lines.
	std::string TextOnOneLine() const;
	// The file's text after it.
	std::string_view TextAfter() const { return std::string_view(*file).substr(ts_node_end_byte(node)); }

	// The names and kinds are those of the grammar, such as `value` and `list_literal`, or `const` for the keyword.
	SyntaxNode Field(std::string_view name) const { return { ts_node_child_by_field_name(node, name.data(), (uint32_t)name.size()), *file }; }
	SyntaxNode Child(std::string_view kind) const;
	bool Has(std::string_view kind) const { return (bool)Child(kind); }
	// Without the comments.
	std::vector<SyntaxNode> Children() const;
	std::vector<SyntaxNode> Children(std::string_view kind) const;
	// The nodes from this one to a name or keyword, which is the last.
	using Path = std::vector<SyntaxNode>;
	// Also visits the names in the `${}` of strings.
	void VisitWords(const std::function<void(const Path&)>& visit) const;
	void VisitWordsOutsideAsserts(const std::function<void(const Path&)>& visit) const;

private:
	TSNode node{};
	const std::string* file = nullptr;
};

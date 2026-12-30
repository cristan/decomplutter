#include "pch.h"
#include "SyntaxNode.h"
#include <algorithm>
#include <cctype>

namespace {

bool isWord(std::string_view text) {
	return !text.empty() && !std::isdigit((unsigned char)text.front())
		&& std::ranges::all_of(text, [](unsigned char character) { return std::isalnum(character) || character == '_' || character == '$'; });
}

void visitWords(TSTreeCursor& cursor, const std::string& file, bool visitsAsserts, SyntaxNode::Path& path, const std::function<void(const SyntaxNode::Path&)>& visit) {
	const SyntaxNode node(ts_tree_cursor_current_node(&cursor), file);
	if (!visitsAsserts && node.Is("assertion"))
		return;
	path.push_back(node);
	if (ts_tree_cursor_goto_first_child(&cursor)) {
		do
			visitWords(cursor, file, visitsAsserts, path, visit);
		while (ts_tree_cursor_goto_next_sibling(&cursor));
		ts_tree_cursor_goto_parent(&cursor);
	}
	else if (!node.Kind().starts_with("template_chars") && isWord(node.Text()))
		visit(path);
	path.pop_back();
}

}  // namespace

std::string_view SyntaxNode::Text() const {
	const auto start = ts_node_start_byte(node);
	return std::string_view(*file).substr(start, ts_node_end_byte(node) - start);
}

std::string SyntaxNode::TextOnOneLine() const {
	std::string text;
	bool isAfterSpace = false;
	for (const char character : Text()) {
		const bool isSpace = std::string_view(" \t\r\n").find(character) != std::string_view::npos;
		if (!isSpace) {
			if (isAfterSpace)
				text += ' ';
			text += character;
		}
		isAfterSpace = isSpace;
	}
	return text;
}

SyntaxNode SyntaxNode::Child(std::string_view kind) const {
	const auto children = Children(kind);
	return children.empty() ? SyntaxNode{} : children.front();
}

std::vector<SyntaxNode> SyntaxNode::Children() const {
	std::vector<SyntaxNode> children;
	auto cursor = ts_tree_cursor_new(node);
	for (bool isFound = ts_tree_cursor_goto_first_child(&cursor); isFound; isFound = ts_tree_cursor_goto_next_sibling(&cursor))
		if (const auto child = ts_tree_cursor_current_node(&cursor); !ts_node_is_extra(child))
			children.emplace_back(child, *file);
	ts_tree_cursor_delete(&cursor);
	return children;
}

std::vector<SyntaxNode> SyntaxNode::Children(std::string_view kind) const {
	auto children = Children();
	std::erase_if(children, [&](const SyntaxNode& child) { return child.Kind() != kind; });
	return children;
}

void SyntaxNode::VisitWords(const std::function<void(const Path&)>& visit) const {
	Path path;
	auto cursor = ts_tree_cursor_new(node);
	visitWords(cursor, *file, true, path, visit);
	ts_tree_cursor_delete(&cursor);
}

void SyntaxNode::VisitWordsOutsideAsserts(const std::function<void(const Path&)>& visit) const {
	Path path;
	auto cursor = ts_tree_cursor_new(node);
	visitWords(cursor, *file, false, path, visit);
	ts_tree_cursor_delete(&cursor);
}

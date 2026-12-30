#pragma once
#include "SourceDeclarations.h"
#include "SyntaxNode.h"

namespace source {

Expression expressionOf(const SyntaxNode& node);
// The call of the callee with the arguments in the node, which has the parentheses.
Expression callOf(Expression callee, const SyntaxNode& arguments);
Expression memberOf(Expression owner, const std::string& name);
Expression nameOf(std::string_view name);

// The statements of a function's body, without asserts and up to the first unsupported one.
// Returns nothing for an asynchronous body.
std::optional<std::vector<Statement>> statementsOf(const SyntaxNode& functionBody);

// Returns nothing when the node isn't a string or when it has escapes, variables or line breaks.
std::optional<std::string> plainStringIn(const SyntaxNode& node);

}  // namespace source

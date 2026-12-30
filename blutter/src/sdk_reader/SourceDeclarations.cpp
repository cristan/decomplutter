#include "pch.h"
#include "SourceDeclarations.h"
#include <algorithm>

namespace source {

const Expression* Function::ReturnedExpression() const {
	const bool onlyReturns = body && body->size() == 1 && body->front().kind == Statement::Kind::Return;
	return onlyReturns && body->front().expression ? &*body->front().expression : nullptr;
}

const Constructor* Class::ConstructorNamed(const std::string& constructorName) const {
	const auto found = std::ranges::find(constructors, constructorName == "new" ? "" : constructorName, &Constructor::name);
	return found != constructors.end() ? &*found : nullptr;
}

const Constructor* Class::ConstructorOrFactoryNamed(const std::string& constructorName) const {
	for (const auto* candidates : { &constructors, &factories })
		if (const auto found = std::ranges::find(*candidates, constructorName, &Constructor::name); found != candidates->end())
			return &*found;
	return nullptr;
}

const Class* Library::ClassNamed(const std::string& className) const {
	const auto found = std::ranges::find(classes, className, &Class::name);
	return found != classes.end() ? &*found : nullptr;
}

bool Library::HasPrefix(const std::string& prefix) const {
	return std::ranges::find(imports, prefix, &Import::prefix) != imports.end();
}

const Field* fieldNamed(const std::vector<Field>& fields, const std::string& name) {
	const auto found = std::ranges::find(fields, name, &Field::name);
	return found != fields.end() ? &*found : nullptr;
}

std::vector<std::string> wordsIn(std::string_view text) {
	std::vector<std::string> words;
	const auto isInWord = [](char character) { return std::isalnum((unsigned char)character) || character == '_' || character == '$'; };
	for (auto start = std::ranges::find_if(text, isInWord); start != text.end();) {
		const auto end = std::find_if_not(start, text.end(), isInWord);
		words.emplace_back(start, end);
		start = std::find_if(end, text.end(), isInWord);
	}
	return words;
}

bool isFunctionType(const std::string& type) {
	int depth = 0;
	for (size_t start = 0; start < type.size();) {
		const auto end = std::min(type.find_first_of("<({[]})>", start), type.size());
		if (depth == 0)
			if (const auto words = wordsIn(std::string_view(type).substr(start, end - start)); std::ranges::find(words, "Function") != words.end())
				return true;
		if (end < type.size())
			depth += std::string_view("<({[").find(type[end]) != std::string_view::npos ? 1 : -1;
		start = end + 1;
	}
	return false;
}

std::string withoutTypeArguments(const std::string& type) {
	const auto name = type.substr(0, type.find('<'));
	return name.ends_with('?') ? name.substr(0, name.size() - 1) : name;
}

}  // namespace source

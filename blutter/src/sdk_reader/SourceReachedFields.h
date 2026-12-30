#pragma once
#include "DartSource.h"

namespace source {

// A field with the class of its object, which is empty for one of `this`.
using ClassAndField = std::pair<std::string, std::string>;
// Has no value when a value can also end up elsewhere.
using ReachedFields = std::optional<std::set<ClassAndField>>;

// Finds the fields that the values of parameters end up in, also through the calls that pass them on.
class ReachedFieldsFinder {
public:
	explicit ReachedFieldsFinder(const DartSource& source) : source(source) {}

	ReachedFields FieldsReachedBy(const Parameter& parameter, const Function& function, const Library& library, const Class* cls);

private:
	struct Callee {
		const Library* library;
		const Class* cls;
		std::string name;

		auto operator<=>(const Callee&) const = default;
	};

	ReachedFields FieldsReached(const std::set<Destination>& destinations, const Library& library, const Class* cls);
	ReachedFields FieldsSetBy(const Callee& callee, const Destination& argument);
	ReachedFields FindFieldsSetBy(const Callee& callee, const Destination& argument);

	const DartSource& source;
	std::map<std::pair<Callee, Destination>, ReachedFields> knownFieldsSetBy;
};

}  // namespace source

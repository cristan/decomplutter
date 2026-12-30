#include "pch.h"
#include "SourceReachedFields.h"
#include <algorithm>

namespace source {

ReachedFields ReachedFieldsFinder::FieldsReachedBy(const Parameter& parameter, const Function& function, const Library& library, const Class* cls) {
	const auto destinations = function.destinations.find(parameter.name);
	return destinations != function.destinations.end() && destinations->second ? FieldsReached(*destinations->second, library, cls) : std::nullopt;
}

ReachedFields ReachedFieldsFinder::FieldsReached(const std::set<Destination>& destinations, const Library& library, const Class* cls) {
	std::set<ClassAndField> reached;
	const auto isSetter = [&](const std::string& name) {
		auto layers = cls != nullptr ? source.LayersOf(*cls) : std::vector<const Class*>{};
		if (cls != nullptr && layers.empty())
			layers.push_back(cls);
		const auto declaresSetter = [&](const Class* layer) { return std::ranges::any_of(layer->functions, [&](const Function& function) { return function.accessor == Function::Accessor::Setter && function.name == name; }); };
		return std::ranges::any_of(layers, declaresSetter);
	};
	for (const auto& destination : destinations) {
		const auto& callee = destination.callee;
		if (callee.empty()) {
			if (isSetter(destination.name))
				return std::nullopt;
			reached.emplace("", destination.name);
			continue;
		}
		const auto firstDot = callee.find('.');
		const auto lastDot = callee.rfind('.');
		const auto firstName = callee.substr(0, firstDot);
		const auto ownerName = lastDot != std::string::npos ? callee.substr(0, lastDot) : "";
		auto name = lastDot != std::string::npos ? callee.substr(lastDot + 1) : callee;
		std::string classOfObject;
		const Class* owner = nullptr;
		if (firstName == "super" || firstName == "this") {
			owner = firstName == "this" ? cls : source.ClassNamed(library, cls->superclass);
			name = firstDot != std::string::npos ? callee.substr(firstDot + 1) : "";
		}
		else if ((owner = source.ClassNamed(library, callee)) != nullptr) {
			name = "";
			classOfObject = owner->name;
		}
		else if ((owner = source.ClassNamed(library, ownerName)) != nullptr)
			classOfObject = owner->name;
		else if (ownerName.empty() && cls != nullptr && std::ranges::find(cls->functions, name, &Function::name) != cls->functions.end())
			owner = cls;
		// A method of an object whose class isn't known.
		else if (!ownerName.empty())
			return std::nullopt;
		const auto further = FieldsSetBy({ owner != nullptr ? owner->library : &library, owner, name }, destination);
		if (!further)
			return std::nullopt;
		for (const auto& [className, field] : *further)
			reached.emplace(className.empty() ? classOfObject : className, field);
	}
	return reached;
}

ReachedFields ReachedFieldsFinder::FieldsSetBy(const Callee& callee, const Destination& argument) {
	const std::pair key{ callee, Destination{ "", argument.name, argument.position } };
	// A function that calls itself finds an unknown result here.
	if (const auto [known, isNew] = knownFieldsSetBy.try_emplace(key); !isNew)
		return known->second;
	return knownFieldsSetBy[key] = FindFieldsSetBy(callee, argument);
}

ReachedFields ReachedFieldsFinder::FindFieldsSetBy(const Callee& callee, const Destination& argument) {
	const auto& [library, cls, name] = callee;
	const Constructor* constructor = cls != nullptr ? cls->ConstructorOrFactoryNamed(name) : nullptr;
	const Function* called = constructor;
	if (called == nullptr)
		for (const auto& function : cls != nullptr ? cls->functions : library->functions)
			if (called == nullptr && function.name == name && !function.isExternal && (function.isStatic || cls == nullptr))
				called = &function;
	if (called == nullptr || (constructor != nullptr && constructor->isExternal))
		return std::nullopt;
	size_t position = 0;
	for (const auto& parameter : called->parameters) {
		if (argument.name.empty() ? parameter.isNamed || position++ != argument.position : parameter.name != argument.name && parameter.NameInCall() != argument.name)
			continue;
		auto reached = FieldsReachedBy(parameter, *called, *library, cls);
		// The fields without a class are local variables of a function.
		if (reached && constructor == nullptr)
			std::erase_if(*reached, [](const ClassAndField& field) { return field.first.empty(); });
		return reached;
	}
	return std::nullopt;
}

}  // namespace source

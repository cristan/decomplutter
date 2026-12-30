#include "pch.h"
#include "SourceClasses.h"
#include "SourceReachedFields.h"
#include "SourceValues.h"
#include <algorithm>
#include <set>

namespace source {

namespace {

using LibraryAndName = std::pair<std::string, std::string>;
using InstanceMember = SourceClass::InstanceMember;

LibraryAndName libraryAndNameOf(const Class& cls) { return { cls.library->url, cls.name }; }

const Expression* returnedVariable(const Function& function) {
	const auto* returned = function.ReturnedExpression();
	if (returned != nullptr && returned->kind == Expression::Kind::NullCheck)
		returned = &returned->parts[0];
	return returned != nullptr && returned->kind == Expression::Kind::Name ? returned : nullptr;
}

bool isBinaryWithName(const Expression* expression, const std::string& symbol) {
	return expression != nullptr && expression->kind == Expression::Kind::Binary && expression->text == symbol && expression->parts[0].kind == Expression::Kind::Name;
}

// Whether the call passes on exactly the parameters.
bool passesOn(const Expression& call, const std::vector<Parameter>& parameters) {
	if (call.argumentNames.size() != parameters.size())
		return false;
	std::vector<std::string> positional;
	std::map<std::string, std::string> named;
	for (size_t i = 0; i < call.argumentNames.size(); ++i) {
		const auto& argument = call.parts[i + 1];
		if (argument.kind != Expression::Kind::Name)
			return false;
		if (call.argumentNames[i].empty())
			positional.push_back(argument.text);
		else
			named[call.argumentNames[i]] = argument.text;
	}
	size_t position = 0;
	return std::ranges::all_of(parameters, [&](const Parameter& parameter) {
		return parameter.isNamed ? named[parameter.name] == parameter.name : position < positional.size() && positional[position++] == parameter.name;
	});
}

struct FieldOrFunction {
	const Function* function;
	const Field* field;

	const std::string& Type() const { return function != nullptr ? function->type : field->type; }
};

// By name, which ends in `=` for a setter.
std::map<std::string, FieldOrFunction> instanceMembersOf(const Class& cls) {
	std::map<std::string, FieldOrFunction> members;
	for (const auto& function : cls.functions)
		if (!function.isStatic)
			members[function.NameOfMember()] = { &function, nullptr };
	for (const auto& field : cls.fields)
		for (const auto& name : { field.name, field.name + "=" })
			members[name] = { nullptr, &field };
	return members;
}

InstanceMember::ResultType resultTypeOf(const std::string& type) {
	using enum InstanceMember::ResultType;
	const auto name = withoutTypeArguments(type);
	return name == "bool" ? Bool : name.empty() || name == "dynamic" || name == "Object" || name == "FutureOr" ? MayBeBool : NotBool;
}

bool onlyThrows(const Class& cls, const Function& function) {
	const auto uses = [&](const std::string& name) { return function.usedNames.contains(name); };
	const bool canThrow = uses("throw") || std::ranges::any_of(cls.functions, [&](const Function& other) { return other.type == "Never" && uses(other.name); });
	return canThrow && std::ranges::none_of(std::initializer_list<std::string>{ "return", "if", "for", "while", "switch", "try", "this" }, uses);
}

class SourceClassReader {
public:
	explicit SourceClassReader(const DartSource& source) : source(source), evaluator(source), reachedFields(source) {}

	std::map<LibraryAndName, SourceClass> Read() {
		for (const auto& [url, library] : source.Libraries()) {
			auto& topLevel = classes[{ url, "" }];
			for (const auto& function : library.functions)
				AddMethod(topLevel, function, library, nullptr);
			AddPublicFactories(library);
			for (const auto& cls : library.classes)
				AddClass(classes[libraryAndNameOf(cls)], cls);
			AddPublicMembers(library);
			AddPublicConstants(library);
		}
		AddInstanceMembers();
		classes[{ "dart:core", "DateTime" }].publicMembers["_getCurrentMicros"] = { "DateTime", "now().microsecondsSinceEpoch", true, 0 };
		// `List.of` runs one of these, depending on the class of the iterable.
		for (const auto* name : { "_ofArray", "_ofGrowableList", "_ofEfficientLengthIterable", "_ofOther" })
			classes[{ "dart:core", "_GrowableList" }].publicFactories[name] = { "List", "of", "" };
		return std::move(classes);
	}

private:
	void AddClass(SourceClass& added, const Class& cls) {
		const auto& library = *cls.library;
		for (const auto& field : cls.fields)
			if (!library.IsDropped(field))
				added.fields.push_back({ field.name, field.type, !field.isLate && source.IsNeverNull(library, field.type), source.IsTypeOfFunctions(library, field.type) });
		AddGetters(added, cls);
		for (const auto& function : cls.functions)
			AddMethod(added, function, library, &cls);
		for (const auto& constructor : cls.constructors)
			AddMethodOfConstructor(added, constructor, cls);
		for (const auto& factory : cls.factories)
			AddMethodOfConstructor(added, factory, cls);
		AddLibrariesOfTypes(added, cls);
		if (cls.kind == Class::Kind::Class)
			AddConstructors(added, cls);
	}

	void AddGetters(SourceClass& added, const Class& cls) const {
		std::set<std::string> fieldNames;
		for (const auto* layer : LayersOrOnly(cls))
			for (const auto& field : layer->fields)
				fieldNames.insert(field.name);
		const auto isPrivateGetter = [&](const std::string& name) { return isPrivate(name) && std::ranges::any_of(cls.functions, [&](const Function& function) { return function.IsGetter() && function.name == name; }); };
		std::set<std::string> returnedNames;
		for (const auto& function : cls.functions) {
			if (!function.IsGetter())
				continue;
			const auto* returned = function.ReturnedExpression();
			// RenderObject declares `parent` before `semanticsParent`, which returns the same field.
			if (const auto* variable = returnedVariable(function); variable != nullptr && returnedNames.insert(variable->text).second) {
				const bool checksNull = returned->kind == Expression::Kind::NullCheck;
				if (fieldNames.contains(variable->text) || (isPrivateGetter(variable->text) && !isPrivate(function.name) && !checksNull))
					added.getterOfField[variable->text] = { function.name, checksNull };
			}
			if (isBinaryWithName(returned, "??") && returned->parts[1].kind == Expression::Kind::Name && fieldNames.contains(returned->parts[0].text))
				added.getterWithFallbackOfField[returned->parts[0].text] = { function.name, false, returned->parts[1].text };
			if (isBinaryWithName(returned, "!=") && returned->parts[1] == Expression{ Expression::Kind::Constant } && !isPrivate(function.name))
				added.notNullGetterOfField[returned->parts[0].text] = { function.name, false };
		}
	}

	std::vector<const Class*> LayersOrOnly(const Class& cls) const {
		const auto layers = source.LayersOf(cls);
		return layers.empty() ? std::vector{ &cls } : layers;
	}

	void AddMethod(SourceClass& added, const Function& function, const Library& library, const Class* cls) {
		auto& method = added.methods[function.NameOfMember()] = { function.isStatic, function.isAbstract,
			!function.isGeneric && std::ranges::all_of(function.parameters, [](const Parameter& parameter) { return parameter.isRequired && !parameter.isNamed; }), function.type };
		for (const auto& parameter : function.parameters)
			AddParameter(method, parameter, function, library, parameter.type, cls);
	}

	void AddMethodOfConstructor(SourceClass& added, const Constructor& constructor, const Class& cls) {
		auto& method = added.methods[cls.name + (constructor.name.empty() ? "" : "." + constructor.name)] = {};
		for (const auto& parameter : constructor.parameters) {
			const auto [library, type] = source.TypeOfParameter({ &cls, &constructor, &parameter });
			AddParameter(method, parameter, constructor, *library, type, &cls);
		}
	}

	void AddParameter(SourceClass::Method& method, const Parameter& parameter, const Function& function, const Library& library, const std::string& type, const Class* cls) {
		const bool isUsed = function.usedNames.contains(parameter.name);
		method.usedRequiredParameterCount += isUsed && parameter.isRequired;
		method.usedParameterCount += isUsed;
		const bool isFunction = source.IsTypeOfFunctions(library, type);
		const auto* classOfType = isFunction ? nullptr : source.ClassNamed(library, type);
		SourceClass::MethodParameter added{ { parameter.NameInCall(), type, source.IsNeverNull(library, type), isFunction }, parameter.isNamed,
			classOfType != nullptr ? classOfType->library->url : "", classOfType != nullptr ? classOfType->name : "" };
		if (const auto reached = reachedFields.FieldsReachedBy(parameter, function, cls != nullptr ? *cls->library : library, cls)) {
			added.reachedFields.emplace();
			for (const auto& [className, field] : *reached)
				added.reachedFields->insert(className + "." + field);
		}
		method.parameters.push_back(std::move(added));
	}

	void AddLibrariesOfTypes(SourceClass& added, const Class& cls) const {
		const auto add = [&](const std::string& type) {
			for (const auto& name : wordsIn(type)) {
				const auto declared = source.Resolve(*cls.library, name);
				added.libraryOfType.emplace(name, declared.cls != nullptr ? declared.library->url : "");
			}
		};
		for (const auto& field : cls.fields)
			add(field.type);
		for (const auto& function : cls.functions) {
			add(function.type);
			for (const auto& parameter : function.parameters)
				add(parameter.type);
		}
	}

	void AddConstructors(SourceClass& added, const Class& cls) const {
		if (source.LayersOf(cls).empty())
			return;
		for (const auto& constructor : cls.constructors) {
			if (isPrivate(constructor.name) && !added.publicFactories.contains(constructor.name))
				continue;
			const auto constructorWithout = [&](const std::set<std::string>& omitted) { return ConstructorWithout(omitted, cls, constructor); };
			const auto hasUnknownField = [](const std::optional<SourceClass::Constructor>& read) { return read && std::ranges::find(read->fieldValues, "") != read->fieldValues.end(); };
			const auto all = constructorWithout({});
			if (!all)
				continue;
			added.constructors.push_back(*all);
			if (!hasUnknownField(all))
				continue;
			std::set<std::string> optional;
			for (const auto& parameter : constructor.parameters)
				if (!parameter.isRequired)
					optional.insert(parameter.name);
			std::set<std::string> usedInCalculations;
			for (const auto& parameter : constructor.parameters) {
				auto others = optional;
				if (parameter.isNamed && others.erase(parameter.name) != 0 && hasUnknownField(constructorWithout(others)))
					usedInCalculations.insert(parameter.name);
			}
			if (const auto known = constructorWithout(usedInCalculations); known && !hasUnknownField(known))
				added.constructors.push_back(*known);
		}
	}

	// Returns the constructor for the calls that don't pass the omitted parameters, or nothing when the source doesn't show what it creates.
	std::optional<SourceClass::Constructor> ConstructorWithout(const std::set<std::string>& omitted, const Class& cls, const Constructor& constructor) const {
		std::map<std::string, Value> arguments;
		for (const auto& parameter : constructor.parameters)
			if (!omitted.contains(parameter.name))
				arguments[parameter.name] = Value::OfArgument(parameter.NameInCall(), source.TypeOfParameter({ &cls, &constructor, &parameter }).second);
		const auto object = evaluator.ObjectWith(cls, constructor, arguments);
		if (object.Is(Value::Kind::Unknown))
			return std::nullopt;
		std::map<std::string, Value> fallbacks;
		SourceClass::Constructor read{ constructor.name, constructor.isConst, !omitted.empty() };
		for (const auto& value : object.parts) {
			read.fieldValues.push_back(value.ConstantText());
			if (!value.Is(Value::Kind::Argument) || std::ranges::find(object.parts, Value::OfArgument(value.text)) != object.parts.end())
				continue;
			const auto [fallback, isNew] = fallbacks.try_emplace(value.text, value.parts[0]);
			if (!isNew && fallback->second != value.parts[0])
				fallback->second = {};
		}
		for (const auto& parameter : constructor.parameters) {
			if (omitted.contains(parameter.name))
				continue;
			const auto name = parameter.NameInCall();
			const auto fallback = fallbacks.find(name);
			const auto defaultValue = fallback != fallbacks.end() ? fallback->second : evaluator.DefaultValueOf({ &cls, &constructor, &parameter });
			read.parameters.push_back({ name, parameter.isNamed, parameter.isRequired, defaultValue.Is(Value::Kind::Argument) ? "" : defaultValue.ConstantText() });
		}
		return read;
	}

	// Adds the static members that a single public one only forwards to, such as `_of` of MediaQuery for `MediaQuery.of`.
	void AddPublicMembers(const Library& library) {
		std::map<std::pair<std::string, std::string>, std::vector<SourceClass::PublicMember>> publicMembers;
		for (const auto& cls : library.classes)
			for (const auto& function : cls.functions) {
				const auto* returned = function.ReturnedExpression();
				if (returned == nullptr || isPrivate(cls.name) || isPrivate(function.name) || !function.isStatic || function.isGeneric || std::ranges::any_of(function.parameters, &Parameter::isNamed))
					continue;
				const bool isCall = returned->kind == Expression::Kind::Call;
				if (isCall ? !passesOn(*returned, function.parameters) : !function.parameters.empty())
					continue;
				const auto& used = isCall ? returned->parts[0] : *returned;
				const bool isOfClass = used.kind == Expression::Kind::Member && used.parts[0].kind == Expression::Kind::Name;
				const auto* declaring = isOfClass ? library.ClassNamed(used.parts[0].text) : used.kind == Expression::Kind::Name ? &cls : nullptr;
				if (declaring == nullptr || (!isPrivate(declaring->name) && !isPrivate(used.text)))
					continue;
				const auto isUsed = [&](const Function& member) { return member.name == used.text && member.isStatic && (member.accessor == Function::Accessor::None) == isCall; };
				if (std::ranges::any_of(declaring->functions, isUsed) || (!isCall && declaring->staticFields.contains(used.text)))
					publicMembers[{ declaring->name, used.text }].push_back({ cls.name, function.name, function.IsGetter(), (int)function.parameters.size() });
			}
		for (const auto& [classAndName, members] : publicMembers)
			if (members.size() == 1)
				classes[{ library.url, classAndName.first }].publicMembers[classAndName.second] = members.front();
	}

	// Adds the private constructors that a public factory only calls, such as `_List.of` for `List.of(elements, growable: false)`.
	void AddPublicFactories(const Library& library) {
		// dart/ can't import the SDK's private libraries.
		if (library.url.starts_with("dart:_"))
			return;
		for (const auto& cls : library.classes)
			for (const auto& factory : cls.factories) {
				const auto* returned = factory.ReturnedExpression();
				if (returned == nullptr || isPrivate(cls.name) || isPrivate(factory.name))
					continue;
				const auto isChooser = [&](const Parameter& parameter) { return returned->kind == Expression::Kind::Conditional && returned->parts[0].IsName(parameter.name); };
				const auto chooser = std::ranges::find_if(factory.parameters, isChooser);
				if (chooser == factory.parameters.end()) {
					AddPublicFactory(*returned, factory.parameters, "", factory, cls);
					continue;
				}
				auto passed = factory.parameters;
				passed.erase(passed.begin() + (chooser - factory.parameters.begin()));
				for (const bool choice : { true, false }) {
					const bool isDefault = chooser->defaultValue == Expression{ Expression::Kind::Constant, "", choice };
					AddPublicFactory(returned->parts[choice ? 1 : 2], passed, isDefault ? "" : chooser->name + ": " + (choice ? "true" : "false"), factory, cls);
				}
			}
	}

	void AddPublicFactory(const Expression& call, const std::vector<Parameter>& passed, const std::string& addedArgument, const Constructor& factory, const Class& cls) {
		if (call.kind != Expression::Kind::Call || !passesOn(call, passed))
			return;
		const auto& callee = call.parts[0];
		const bool isNamed = callee.kind == Expression::Kind::Member && callee.parts[0].kind == Expression::Kind::Name;
		if (!isNamed && callee.kind != Expression::Kind::Name)
			return;
		const auto& className = isNamed ? callee.parts[0].text : callee.text;
		const std::string name = isNamed ? callee.text : "";
		if ((isPrivate(className) || (className == cls.name && isPrivate(name))) && cls.library->ClassNamed(className) != nullptr)
			classes[{ cls.library->url, className }].publicFactories[name] = { cls.name, factory.name, addedArgument };
	}

	// Adds the first public constant for each object of a class that is private or has a private constructor.
	void AddPublicConstants(const Library& library) {
		for (const auto& cls : library.classes)
			for (const auto& constant : cls.constants) {
				if (isPrivate(cls.name) || isPrivate(constant.name))
					continue;
				const auto value = evaluator.ValueOfConstant(library, &cls, constant);
				if (!value.Is(Value::Kind::Object) || value.cls->library != &library)
					continue;
				const auto text = value.ConstantText();
				if (!text.empty() && (isPrivate(value.cls->name) || std::ranges::any_of(value.cls->constructors, [](const Constructor& constructor) { return isPrivate(constructor.name); })))
					classes[libraryAndNameOf(*value.cls)].publicConstants.try_emplace(text, SourceClass::PublicConstant{ cls.name, constant.name });
			}
	}

	void AddInstanceMembers() {
		using Member = std::pair<const Class*, std::string>;
		std::map<const Class*, std::map<std::string, FieldOrFunction>> membersOfClass;
		std::vector<const Class*> sdkClasses;
		for (const auto& [url, library] : source.Libraries())
			for (const auto& cls : library.classes)
				if (url.starts_with("dart:")) {
					sdkClasses.push_back(&cls);
					membersOfClass[&cls] = instanceMembersOf(cls);
				}
		std::map<Member, Member> selectors;
		const auto selectorOf = [&](Member member) {
			for (auto next = selectors.find(member); next != selectors.end() && next->second != member; next = selectors.find(member))
				member = next->second;
			return member;
		};
		for (const auto* cls : sdkClasses) {
			auto& added = classes[libraryAndNameOf(*cls)];
			std::map<std::string, const Class*> furthestDeclaring;
			auto supertypes = source.SupertypesOf(*cls);
			std::erase_if(supertypes, [&](const Class* supertype) { return !membersOfClass.contains(supertype); });
			for (const auto* supertype : supertypes) {
				added.supertypes.push_back(libraryAndNameOf(*supertype));
				for (const auto& [name, member] : membersOfClass.at(supertype))
					furthestDeclaring[name] = supertype;
			}
			for (const auto* supertype : supertypes)
				for (const auto& [name, member] : membersOfClass.at(supertype)) {
					const auto selector = selectorOf({ supertype, name });
					selectors[selector] = selectorOf({ furthestDeclaring.at(name), name });
				}
			for (const auto* layer : source.LayersOf(*cls))
				added.layers.push_back(libraryAndNameOf(*layer));
		}
		const auto& membersOfObject = membersOfClass.at(source.LibraryAt("dart:core")->ClassNamed("Object"));
		for (const auto* cls : sdkClasses)
			for (const auto& [name, member] : membersOfClass.at(cls)) {
				if (membersOfObject.contains(name))
					continue;
				const auto* function = member.function;
				const auto [declaring, selectorName] = selectorOf({ cls, name });
				classes[libraryAndNameOf(*cls)].instanceMembers.push_back({ name, !name.ends_with('=') && (function == nullptr || function->IsGetter()), function != nullptr && function->isGeneric,
					declaring->name + "." + name + " of " + declaring->library->url, function != nullptr && function->isAbstract, function != nullptr && !function->isAbstract && onlyThrows(*cls, *function),
					resultTypeOf(member.Type()) });
			}
	}

	const DartSource& source;
	const SourceEvaluator evaluator;
	ReachedFieldsFinder reachedFields;
	std::map<LibraryAndName, SourceClass> classes;
};

}  // namespace

}  // namespace source

std::map<std::pair<std::string, std::string>, SourceClass> sourceClassesOf(const source::DartSource& source) {
	return source::SourceClassReader(source).Read();
}

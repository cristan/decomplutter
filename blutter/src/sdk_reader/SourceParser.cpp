#include "pch.h"
#include "SourceParser.h"
#include "SourceExpressions.h"
#include "SourceNameUses.h"
#include <algorithm>
#include <memory>

extern "C" const TSLanguage* tree_sitter_dart(void);

namespace source {

namespace {

struct Deleter {
	void operator()(TSParser* parser) const { ts_parser_delete(parser); }
	void operator()(TSTree* tree) const { ts_tree_delete(tree); }
};

std::unique_ptr<TSTree, Deleter> parse(const std::string& file) {
	const std::unique_ptr<TSParser, Deleter> parser(ts_parser_new());
	ts_parser_set_language(parser.get(), tree_sitter_dart());
	return std::unique_ptr<TSTree, Deleter>(ts_parser_parse_string(parser.get(), nullptr, file.data(), (uint32_t)file.size()));
}

std::string typeIn(const SyntaxNode& node) {
	const auto type = node.Child("type");
	return type ? type.TextOnOneLine() : "";
}

std::vector<std::string> typesIn(const SyntaxNode& node) {
	std::vector<std::string> types;
	for (const auto& type : node ? node.Children("type") : std::vector<SyntaxNode>{})
		types.push_back(type.TextOnOneLine());
	return types;
}

std::string nativeNameIn(const std::vector<SyntaxNode>& annotations) {
	for (const auto& annotation : annotations)
		if (const auto arguments = annotation.Child("annotation_arguments"))
			if (const auto strings = arguments.Children("string_literal"); strings.size() == 2 && plainStringIn(strings[0]) == "vm:external-name")
				return plainStringIn(strings[1]).value_or("");
	return "";
}

std::vector<Parameter> parametersOf(const SyntaxNode& list);

// Such as `void Function(int)?` for `void callback(int value)?`.
std::string typeOfFunctionParameter(const SyntaxNode& declaration, const SyntaxNode& list) {
	const auto parameters = parametersOf(list);
	std::string text;
	for (const auto& parameter : parameters)
		text += (text.empty() ? "" : ", ") + (parameter.type.empty() ? "dynamic" : parameter.type);
	const bool hasOnlyPositional = std::ranges::all_of(parameters, [](const Parameter& parameter) { return parameter.isRequired && !parameter.isNamed; });
	const auto returnType = typeIn(declaration);
	return returnType + (returnType.empty() ? "" : " ") + "Function" + (hasOnlyPositional ? "(" + text + ")" : list.TextOnOneLine()) + (declaration.Has("?") ? "?" : "");
}

Parameter parameterOf(const SyntaxNode& node) {
	Parameter parameter;
	auto declaration = node;
	if (const auto field = node.Child("field_formal_parameter")) {
		declaration = field;
		parameter.target = Parameter::Target::Field;
	}
	else if (const auto passedOn = node.Child("super_formal_parameter")) {
		declaration = passedOn;
		parameter.target = Parameter::Target::Super;
	}
	parameter.name = (declaration.Field("name") ? declaration.Field("name") : declaration.Child("identifier")).Text();
	const auto list = declaration.Child("formal_parameter_list");
	parameter.type = list ? typeOfFunctionParameter(declaration, list) : typeIn(declaration);
	return parameter;
}

std::vector<Parameter> parametersOf(const SyntaxNode& list) {
	std::vector<Parameter> parameters;
	for (const auto& child : list.Children()) {
		if (child.Is("formal_parameter"))
			parameters.push_back(parameterOf(child));
		if (!child.Is("optional_formal_parameters"))
			continue;
		const bool isNamed = child.Has("{");
		bool isRequired = false;
		bool isDefaultValue = false;
		for (const auto& part : child.Children()) {
			if (part.Is("formal_parameter")) {
				auto parameter = parameterOf(part);
				parameter.isNamed = isNamed;
				parameter.isRequired = std::exchange(isRequired, false);
				parameters.push_back(std::move(parameter));
			}
			else if (part.Is("required"))
				isRequired = true;
			else if (std::exchange(isDefaultValue, part.Is("=")))
				parameters.back().defaultValue = expressionOf(part);
		}
	}
	return parameters;
}

void addNameUses(Function& function, const std::vector<SyntaxNode>& code, bool needsDestinations) {
	auto uses = nameUsesIn(code, needsDestinations ? function.parameters : std::vector<Parameter>{});
	function.usedNames = std::move(uses.names);
	function.destinations = std::move(uses.destinations);
}

std::string operatorNameOf(const SyntaxNode& signature, const std::vector<Parameter>& parameters) {
	const auto name = std::string(signature.Field("operator").Text());
	return name == "-" && parameters.empty() ? "unary-" : name;
}

struct Member {
	std::string nativeName;
	bool isStatic = false;
	bool isExternal = false;
	SyntaxNode signature;
	SyntaxNode initializers;
	SyntaxNode body;

	std::vector<SyntaxNode> Code() const {
		std::vector<SyntaxNode> code;
		for (const auto& part : { initializers, body })
			if (part)
				code.push_back(part);
		return code;
	}
};

Function functionOf(const Member& member, bool isTopLevel) {
	const auto& signature = member.signature;
	const auto returnType = signature.Field("return_type");
	Function function{ .isStatic = member.isStatic, .isAbstract = !member.body && !member.isExternal, .isGeneric = signature.Has("type_parameters"), .isExternal = member.isExternal,
		.type = returnType ? returnType.TextOnOneLine() : "", .nativeName = member.nativeName };
	if (const auto list = signature.Child("formal_parameter_list"))
		function.parameters = parametersOf(list);
	function.name = signature.Is("operator_signature") ? operatorNameOf(signature, function.parameters) : std::string(signature.Field("name").Text());
	function.accessor = signature.Is("getter_signature") ? Function::Accessor::Getter : signature.Is("setter_signature") ? Function::Accessor::Setter : Function::Accessor::None;
	if (member.body)
		function.body = statementsOf(member.body);
	addNameUses(function, member.Code(), member.isStatic || isTopLevel || std::ranges::any_of(function.parameters, &Parameter::isNamed));
	return function;
}

Constructor constructorOf(const Member& member) {
	Constructor constructor;
	const auto& signature = member.signature;
	// The name after the class's name. The target of a redirecting factory comes after the parameters.
	for (const auto& child : signature.Children()) {
		if (child.Is("formal_parameter_list"))
			break;
		if (child.Is("identifier") && child != signature.Field("name"))
			constructor.name = child.Text();
	}
	constructor.isStatic = signature.Has("factory");
	constructor.isConst = signature.Has("const");
	constructor.isExternal = member.isExternal;
	constructor.nativeName = member.nativeName;
	constructor.parameters = parametersOf(signature.Field("parameters"));
	return constructor;
}

Constructor redirectingFactoryOf(const Member& member) {
	auto constructor = constructorOf(member);
	const auto target = withoutTypeArguments(member.signature.Field("target").TextOnOneLine());
	const auto targetConstructor = member.signature.Field("target_constructor");
	const auto callee = target + (targetConstructor ? "." + std::string(targetConstructor.Text()) : "");
	auto cls = nameOf(target.substr(0, target.find('.')));
	for (size_t dot = callee.find('.'); dot != std::string::npos; dot = callee.find('.', dot + 1))
		cls = memberOf(std::move(cls), callee.substr(dot + 1, callee.find('.', dot + 1) - dot - 1));
	Expression call{ Expression::Kind::Call, "", nullptr, { std::move(cls) } };
	for (size_t i = 0; i < constructor.parameters.size(); ++i) {
		const auto& parameter = constructor.parameters[i];
		constructor.usedNames.insert(parameter.name);
		constructor.destinations[parameter.name] = { { callee, parameter.isNamed ? parameter.name : "", parameter.isNamed ? 0 : i } };
		call.parts.push_back(nameOf(parameter.name));
		call.argumentNames.push_back(parameter.isNamed ? parameter.name : "");
	}
	constructor.body = { { Statement::Kind::Return, "", std::move(call) } };
	return constructor;
}

Constructor factoryOf(const Member& member) {
	if (member.signature.Is("redirecting_factory_constructor_signature"))
		return redirectingFactoryOf(member);
	auto constructor = constructorOf(member);
	if (member.body)
		constructor.body = statementsOf(member.body);
	addNameUses(constructor, member.Code(), true);
	return constructor;
}

void addInitializers(Constructor& constructor, const SyntaxNode& initializers) {
	const auto nameAndCallIn = [](const SyntaxNode& node) {
		const auto name = node.Child("identifier");
		return std::pair{ std::string(name ? name.Text() : ""), callOf({}, node.Child("arguments")) };
	};
	if (initializers.Is("redirection")) {
		std::tie(constructor.redirectionName, constructor.redirection) = nameAndCallIn(initializers);
		return;
	}
	for (const auto& entry : initializers.Children("initializer_list_entry")) {
		if (entry.Has("super"))
			std::tie(constructor.superName, constructor.superCall) = nameAndCallIn(entry);
		else if (const auto initializer = entry.Child("field_initializer"))
			constructor.fieldValues[std::string(initializer.Field("name").Text())] = expressionOf(initializer.Field("value"));
	}
}

Constructor generativeConstructorOf(const Member& member) {
	auto constructor = constructorOf(member);
	constructor.body = member.body ? statementsOf(member.body) : std::vector<Statement>{};
	addNameUses(constructor, member.Code(), true);
	if (member.initializers)
		addInitializers(constructor, member.initializers);
	size_t position = 0;
	for (const auto& parameter : constructor.parameters) {
		if (parameter.target == Parameter::Target::None)
			continue;
		const size_t positionInSuper = parameter.target == Parameter::Target::Super && !parameter.isNamed ? position++ : 0;
		constructor.usedNames.insert(parameter.name);
		auto& destinations = constructor.destinations[parameter.name];
		if (!destinations)
			continue;
		if (parameter.target == Parameter::Target::Field)
			destinations->insert({ "", parameter.name });
		else
			destinations->insert({ constructor.superName.empty() ? "super" : "super." + constructor.superName, parameter.isNamed ? parameter.name : "", positionInSuper });
	}
	return constructor;
}

std::vector<Field> variablesOf(const SyntaxNode& declaration) {
	const auto type = typeIn(declaration);
	std::vector<Field> variables;
	for (const auto& list : declaration.Children()) {
		if (!list.Is("initialized_identifier_list") && !list.Is("static_final_declaration_list") && !list.Is("identifier_list"))
			continue;
		for (const auto& variable : list.Children()) {
			if (variable.Is(","))
				continue;
			const auto value = variable.Field("value");
			variables.push_back({ std::string((variable.Is("identifier") ? variable : variable.Field("name")).Text()), type, value ? std::optional(expressionOf(value)) : std::nullopt,
				declaration.Has("late"), declaration.Has("final") });
		}
	}
	return variables;
}

void addVariables(Class& cls, const SyntaxNode& declaration) {
	const auto variables = variablesOf(declaration);
	if (declaration.Has("const")) {
		cls.constants.insert(cls.constants.end(), variables.begin(), variables.end());
		return;
	}
	const bool isStatic = declaration.Has("static");
	const bool isAbstract = declaration.Has("abstract");
	for (const auto& variable : variables) {
		if (isStatic)
			cls.staticFields.insert(variable.name);
		if (isAbstract)
			cls.abstractFields.insert(variable.name);
		if (!isStatic && !isAbstract && !declaration.Has("external"))
			cls.fields.push_back(variable);
	}
}

void addMembers(Class& cls, const SyntaxNode& body) {
	// The compiler puts a field at the place of an earlier constructor with the same name, such as `FilteringTextInputFormatter.allow`.
	std::map<std::string, size_t> placeOfName;
	for (const auto& declared : body.Children("member_declaration")) {
		const auto method = declared.Child("method_declaration");
		const auto declaration = method ? method : declared.Child("declaration");
		const auto annotations = declared.Children("annotation");
		const auto signatures = method ? method.Field("signature") : declaration;
		Member member{ nativeNameIn(annotations), signatures.Has("static"), declaration.Has("external"), {}, {}, declaration.Field("body") };
		for (const auto& child : signatures.Children())
			if (child.Kind().ends_with("_signature"))
				member.signature = child;
		for (const auto& part : { signatures, declaration })
			for (const auto kind : { "initializers", "redirection" })
				if (const auto initializers = part.Child(kind))
					member.initializers = initializers;
		if (!member.signature)
			addVariables(cls, declaration);
		else if (member.signature.Has("factory"))
			cls.factories.push_back(factoryOf(member));
		// tree-sitter reads a method without a return type as a constructor.
		else if ((member.signature.Is("constructor_signature") || member.signature.Is("constant_constructor_signature")) && member.signature.Field("name").Text() == cls.name)
			cls.constructors.push_back(generativeConstructorOf(member));
		else
			cls.functions.push_back(functionOf(member, false));
		for (const auto* constructors : { &cls.constructors, &cls.factories })
			if (!constructors->empty())
				placeOfName.try_emplace(constructors->back().name, placeOfName.size());
		for (const auto& field : cls.fields)
			placeOfName.try_emplace(field.name, placeOfName.size());
	}
	std::ranges::stable_sort(cls.fields, {}, [&](const Field& field) { return placeOfName.at(field.name); });
}

// Adds what a patch of the Dart SDK declares to the class it is for.
void addPatch(Class& cls, Class patch) {
	const auto append = [](auto& declared, auto& added) { std::ranges::move(added, std::back_inserter(declared)); };
	append(cls.fields, patch.fields);
	append(cls.constants, patch.constants);
	append(cls.functions, patch.functions);
	append(cls.factories, patch.factories);
	cls.staticFields.merge(patch.staticFields);
	for (auto& constructor : patch.constructors) {
		const auto declared = std::ranges::find(cls.constructors, constructor.name, &Constructor::name);
		if (declared != cls.constructors.end())
			*declared = std::move(constructor);
		else
			cls.constructors.push_back(std::move(constructor));
	}
}

Class classOf(const SyntaxNode& node) {
	const auto application = node.Child("mixin_application_class");
	const auto superclass = application ? application.Child("mixin_application") : node.Field("superclass");
	Class cls{ .name = std::string((application ? application.Child("identifier") : node.Field("name")).Text()) };
	cls.kind = node.Is("mixin_declaration") ? Class::Kind::Mixin : node.Is("enum_declaration") ? Class::Kind::Enum : Class::Kind::Class;
	cls.isAbstract = node.Has("abstract") || node.Has("sealed");
	if (superclass)
		cls.superclass = typeIn(superclass);
	cls.mixins = typesIn(superclass && superclass.Has("mixins") ? superclass.Child("mixins") : node.Child("mixins"));
	cls.interfaces = typesIn(node);
	std::ranges::move(typesIn((application ? application : node).Child("interfaces")), std::back_inserter(cls.interfaces));
	if (const auto body = node.Field("body")) {
		for (const auto& entry : body.Children("enum_entry"))
			cls.enumValues.emplace_back(entry.Field("name").Text());
		addMembers(cls, body);
	}
	return cls;
}

void addTypedef(Library& library, const SyntaxNode& node) {
	const std::string name(node.Child("type_identifier").Text());
	if (!node.Has("="))
		return;
	const auto type = typeIn(node);
	if (isFunctionType(type))
		library.functionTypes.insert(name);
	else
		library.namedTypes[name] = type;
}

Import importOf(const SyntaxNode& node) {
	Import import{ .url = plainStringIn(node.Field("uri").Child("uri").Child("string_literal")).value_or("") };
	if (const auto prefix = node.Field("alias"))
		import.prefix = prefix.Text();
	for (const auto& combinator : node.Children("combinator")) {
		std::set<std::string> names;
		for (const auto& name : combinator.Children("identifier"))
			names.emplace(name.Text());
		if (combinator.Has("show"))
			import.shown = std::move(names);
		else
			import.hidden = std::move(names);
	}
	return import;
}

}  // namespace

std::vector<std::string> addDeclarationsOf(const std::string& file, Library& library) {
	const auto tree = parse(file);
	const SyntaxNode root(ts_tree_root_node(tree.get()), file);
	library.names.merge(namesIn(root));
	library.privateNamesRead.merge(privateNamesReadIn(root));
	std::vector<std::string> parts;
	for (const auto& node : root.Children()) {
		const auto kind = node.Kind();
		if (kind == "import_or_export") {
			if (const auto import = node.Child("library_import"))
				library.imports.push_back(importOf(import.Child("import_specification")));
			else
				library.exports.push_back(importOf(node.Child("library_export")));
		}
		else if (kind == "part_directive")
			parts.push_back(plainStringIn(node.Field("uri").Child("string_literal")).value_or(""));
		else if (kind == "type_alias")
			addTypedef(library, node);
		else if (kind == "class_declaration" || kind == "mixin_declaration" || kind == "enum_declaration") {
			// Newer Dart can have syntax that tree-sitter doesn't know.
			if (node.HasError())
				continue;
			auto cls = classOf(node);
			const auto declared = std::ranges::find(library.classes, cls.name, &Class::name);
			if (declared != library.classes.end())
				addPatch(*declared, std::move(cls));
			else {
				if (node.Field("body") && cls.constructors.empty() && cls.factories.empty())
					cls.constructors.emplace_back().body.emplace();
				library.classes.push_back(std::move(cls));
			}
		}
		else if (kind == "top_level_variable_declaration" && node.Has("const"))
			std::ranges::move(variablesOf(node), std::back_inserter(library.constants));
		else if (const auto signature = node.Field("signature"))
			library.functions.push_back(functionOf({ nativeNameIn(node.Children("annotation")), false, node.Has("external"), signature, {}, node.Field("body") }, true));
	}
	return parts;
}

std::map<std::string, std::vector<std::string>> pathsOfVmLibraries(const std::string& json) {
	// JSON is also a Dart expression.
	const auto file = "const json = " + json + ";";
	const auto tree = parse(file);
	const SyntaxNode root(ts_tree_root_node(tree.get()), file);
	const auto valuesOf = [](const SyntaxNode& map) {
		std::map<std::string, SyntaxNode> values;
		for (const auto& element : map.Children("map_element"))
			values[plainStringIn(element.Field("key")).value_or("")] = element.Field("value");
		return values;
	};
	std::map<std::string, std::vector<std::string>> pathsOfLibrary;
	const auto targets = valuesOf(root.Children()[0].Child("static_final_declaration_list").Child("static_final_declaration").Field("value"));
	for (const auto target : { "vm_common", "vm" })
		for (const auto& [name, library] : valuesOf(valuesOf(targets.at(target)).at("libraries"))) {
			const auto values = valuesOf(library);
			auto& paths = pathsOfLibrary[name] = { plainStringIn(values.at("uri")).value() };
			if (const auto patches = values.find("patches"); patches != values.end())
				for (const auto& patch : patches->second.Is("list_literal") ? patches->second.Children("string_literal") : std::vector{ patches->second })
					paths.push_back(plainStringIn(patch).value());
		}
	return pathsOfLibrary;
}

}  // namespace source

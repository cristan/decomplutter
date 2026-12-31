#include "pch.h"
#include "SourcePrivateCalls.h"
#include "SourceInlinedMembers.h"
#include <algorithm>
#include <span>

namespace source {

using Kind = Value::Kind;
using Accessor = Function::Accessor;

namespace {

// The code does something that PrivateCallFinder doesn't follow.
struct NotFollowed {};

bool isConstant(const Value& value) {
	return value.Is(Kind::Null) || value.Is(Kind::Bool) || value.Is(Kind::Int) || value.Is(Kind::String);
}

Value operationOf(const std::string& symbol, std::vector<Value> operands) {
	return { .kind = Kind::Operation, .text = symbol, .parts = std::move(operands) };
}

bool isTypeTest(const Value& value) { return value.Is(Kind::Operation) && value.text.starts_with("is "); }

Value negated(const Value& condition) {
	static const std::map<std::string, std::string> negations{ { "==", "!=" }, { "!=", "==" }, { "<", ">=" }, { ">=", "<" }, { ">", "<=" }, { "<=", ">" } };
	if (condition.Is(Kind::Bool))
		return Value::OfBool(condition.integer == 0);
	if (condition.Is(Kind::Operation)) {
		if (const auto negation = negations.find(condition.text); negation != negations.end())
			return operationOf(negation->second, condition.parts);
		if (condition.text == "&&" || condition.text == "||") {
			std::vector<Value> operands;
			for (const auto& operand : condition.parts)
				operands.push_back(negated(operand));
			return operationOf(condition.text == "&&" ? "||" : "&&", std::move(operands));
		}
	}
	return operationOf("!", { condition });
}

// Adds the conditions that all hold when the condition does.
void addConditionsIn(const Value& condition, std::vector<Value>& conditions) {
	if (condition.Is(Kind::Operation) && condition.text == "&&")
		for (const auto& operand : condition.parts)
			addConditionsIn(operand, conditions);
	else
		conditions.push_back(condition);
}

// Returns the value with the created object in place of NewObject.
Value withObject(Value value, const Value& created) {
	if (value.Is(Kind::NewObject))
		return created;
	if (value.Is(Kind::Call) || value.Is(Kind::Operation) || value.Is(Kind::Alternatives) || value.Is(Kind::NamedArgument))
		for (auto& part : value.parts)
			part = withObject(std::move(part), created);
	return value;
}

// Adds the value and everything it is made from.
void addPartsOf(const Value& value, std::vector<const Value*>& parts) {
	parts.push_back(&value);
	if (value.Is(Kind::Operation) || value.Is(Kind::Call) || value.Is(Kind::Alternatives) || value.Is(Kind::Object) || value.Is(Kind::NamedArgument))
		for (const auto& part : value.parts)
			addPartsOf(part, parts);
}

std::vector<const Value*> partsOf(const Value& value) {
	std::vector<const Value*> parts;
	addPartsOf(value, parts);
	return parts;
}

std::vector<const Value*> partsOf(const std::vector<Value>& values) {
	std::vector<const Value*> parts;
	for (const auto& value : values)
		addPartsOf(value, parts);
	return parts;
}

// Such as `_RegExp`, or `List.of` for a named one.
std::string nameOfCreated(const std::string& className, const std::string& constructorName) {
	return className + (constructorName.empty() ? "" : "." + constructorName);
}

// Returns the value for each alternative of its outermost call.
std::vector<Value> choicesOf(const Value& value) {
	std::vector<Value> choices;
	if (value.Is(Kind::Alternatives)) {
		for (const auto& alternative : value.parts)
			std::ranges::move(choicesOf(alternative), std::back_inserter(choices));
		return choices;
	}
	if (!value.Is(Kind::Operation) || (value.text != "[]" && value.text != "==" && value.text != "!="))
		return { value };
	for (const auto& left : choicesOf(value.parts[0]))
		for (const auto& right : choicesOf(value.parts[1]))
			choices.push_back(operationOf(value.text, { left, right }));
	return choices;
}

// Returns whether the code ends with a private call, apart from what it does with the call's result.
bool endsInPrivateCall(const Value& value) {
	const auto* call = &value;
	if (value.Is(Kind::Operation) && (value.text == "[]" || value.text == "?:"))
		call = &value.parts[0];
	else if (value.Is(Kind::Operation) && (value.text == "==" || value.text == "!="))
		call = value.parts[0].Is(Kind::Call) ? &value.parts[0] : &value.parts[1];
	return call->Is(Kind::Call) && (call->member.libraryUrl.starts_with("dart:_") || isPrivate(call->member.className) || isPrivate(call->member.name));
}

const Function* functionNamed(const std::vector<Function>& functions, const std::string& name, Accessor accessor) {
	const auto found = std::ranges::find_if(functions, [&](const Function& function) { return function.name == name && function.accessor == accessor; });
	return found != functions.end() ? &*found : nullptr;
}

bool hasFactoryNamed(const Class& cls, const std::string& name) {
	return std::ranges::find(cls.factories, name, &Constructor::name) != cls.factories.end();
}

}  // namespace

std::vector<InlinedMember> PrivateCallFinder::MembersEndingInPrivateCalls(const Library& library) {
	using MemberKind = InlinedMember::Kind;
	std::vector<InlinedMember> members;
	const bool isPrivateLibrary = library.url.starts_with("dart:_");
	// decomplutter adds no import for a top-level function, so the Dart it writes can only call those of dart:core.
	if (library.url == "dart:core")
		for (const auto& function : library.functions)
			if (!function.isGeneric && !isPrivate(function.name) && function.accessor != Accessor::Setter)
				AddMembersOf(members, function.IsGetter() ? MemberKind::StaticGetter : MemberKind::Function, library, nullptr, function);
	for (const auto& cls : library.classes) {
		const bool isNameable = !isPrivateLibrary && !isPrivate(cls.name);
		for (const auto& function : cls.functions) {
			const bool isOperator = wordsIn(function.name) != std::vector{ function.name };
			if (function.isGeneric || isPrivate(function.name) || function.accessor == Accessor::Setter || (isOperator && function.name != "[]" && function.name != "[]=")
				|| !(function.isStatic ? isNameable : IsNameable(cls, function.name)))
				continue;
			const auto kind = isOperator ? MemberKind::Operator : function.isStatic ? (function.IsGetter() ? MemberKind::StaticGetter : MemberKind::Function)
				: function.IsGetter() ? MemberKind::Getter : MemberKind::Method;
			AddMembersOf(members, kind, library, &cls, function);
		}
		for (const auto& factory : cls.factories)
			if (isNameable && !isPrivate(factory.name))
				AddMembersOf(members, MemberKind::Constructor, library, &cls, factory);
	}
	return members;
}

bool PrivateCallFinder::IsNameable(const Class& cls, const std::string& instanceMember) {
	const auto [known, isNew] = publicInstanceMembers.try_emplace(cls.library);
	if (isNew)
		for (const auto& user : cls.library->classes) {
			const auto supertypes = source.SupertypesOf(user);
			std::set<std::string> publicNames;
			for (const auto* supertype : supertypes)
				if (!isPrivate(supertype->name) && !supertype->library->url.starts_with("dart:_"))
					for (const auto& function : supertype->functions)
						if (!function.isStatic)
							publicNames.insert(function.name);
			for (const auto* supertype : supertypes)
				if (supertype->library == cls.library)
					known->second[supertype->name].insert(publicNames.begin(), publicNames.end());
		}
	return known->second[cls.name].contains(instanceMember);
}

void PrivateCallFinder::AddMembersOf(std::vector<InlinedMember>& members, InlinedMember::Kind kind, const Library& library, const Class* cls, const Function& function) {
	auto parameters = function.parameters;
	if (InlinedMember{ kind }.HasReceiver())
		parameters.insert(parameters.begin(), { .name = "this", .type = cls->name });
	std::map<std::string, Value> arguments;
	for (const auto& parameter : parameters)
		arguments[parameter.name] = Value::OfArgument(parameter.name, parameter.type);
	for (const auto& path : PathsOf({ &library, cls, &function }, arguments))
		for (const auto& choice : choicesOf(path.CallOrResult())) {
			if (!endsInPrivateCall(choice))
				continue;
			auto followed = path;
			(followed.effect ? *followed.effect : followed.result) = choice;
			if (auto member = MemberFor(followed, kind, library, cls, function, parameters))
				members.push_back(std::move(*member));
		}
}

std::optional<InlinedMember> PrivateCallFinder::MemberFor(const Path& path, InlinedMember::Kind kind, const Library& library, const Class* cls, const Function& function, const std::vector<Parameter>& parameters) const {
	std::vector<std::pair<Value, std::string>> knownTypes;
	for (const auto* part : partsOf(path.CallOrResult()))
		if (part->Is(Kind::Call))
			std::ranges::move(TypesShownBy(*part), std::back_inserter(knownTypes));
	auto conditions = path.conditions;
	std::erase_if(conditions, [&](const Value& condition) {
		if (!isTypeTest(condition))
			return false;
		const auto known = std::ranges::find(knownTypes.rbegin(), knownTypes.rend(), condition.parts[0], &std::pair<Value, std::string>::first);
		return known != knownTypes.rend() && "is " + known->second == condition.text;
	});
	if (std::ranges::any_of(partsOf(conditions), [](const Value* part) { return part->Is(Kind::Call) || isTypeTest(*part); }))
		return std::nullopt;
	auto values = path.effect ? std::vector{ path.result, *path.effect } : std::vector{ path.result };
	values.insert(values.end(), conditions.begin(), conditions.end());
	const auto parts = partsOf(values);
	const auto isUsed = [&](const Parameter& parameter) { return std::ranges::any_of(parts, [&](const Value* part) { return part->Is(Kind::Argument) && part->text == parameter.name; }); };
	if (!std::ranges::all_of(parameters, isUsed))
		return std::nullopt;

	const auto& call = path.CallOrResult();
	InlinedMember member{ kind, library.url, cls != nullptr ? cls->name : "", function.name };
	if (path.effect) {
		if (path.result.Is(Kind::Nothing))
			member.returned = InlinedMember::Returned::Nothing;
		else if (!call.parts.empty() && call.parts[0] == path.result)
			member.returned = InlinedMember::Returned::FirstArgument;
		else
			return std::nullopt;
	}
	// The code around the call can use a result that the member doesn't return.
	if (member.returned == InlinedMember::Returned::Nothing && std::ranges::any_of(FunctionsCalledBy(call), [](const FoundFunction& called) { return called.function->type != "void"; }))
		return std::nullopt;
	auto object = partOf(call);
	if (!object)
		return std::nullopt;
	member.object = std::move(*object);
	for (const auto& condition : conditions) {
		auto part = partOf(condition);
		if (!part)
			return std::nullopt;
		member.conditions.push_back(std::move(*part));
	}
	for (const auto& parameter : parameters)
		member.parameters.push_back(inlinedParameterOf(parameter, parameter.defaultValue ? evaluator.ValueOf(*parameter.defaultValue, { library }) : Value{ .kind = Kind::Null }));
	return member;
}

std::vector<PrivateCallFinder::FoundFunction> PrivateCallFinder::FunctionsCalledBy(const Value& call) const {
	std::vector<FoundFunction> found;
	const auto* library = source.LibraryAt(call.member.libraryUrl);
	if (library == nullptr)
		return found;
	if (call.member.className.empty())
		for (const auto& function : library->functions)
			if (function.name == call.member.name)
				found.push_back({ library, nullptr, &function });
	for (const auto& className : wordsIn(call.member.className)) {
		const auto* cls = library->ClassNamed(className);
		for (const auto& function : cls->functions)
			if (function.name == call.member.name)
				found.push_back({ library, cls, &function });
		for (const auto& factory : cls->factories)
			if (nameOfCreated(cls->name, factory.name) == call.member.name)
				found.push_back({ library, cls, &factory });
	}
	return found;
}

std::vector<std::pair<Value, std::string>> PrivateCallFinder::TypesShownBy(const Value& call) const {
	std::vector<std::pair<Value, std::string>> types;
	for (const auto& called : FunctionsCalledBy(call)) {
		size_t position = called.cls != nullptr && !called.function->isStatic ? 1 : 0;
		for (const auto& parameter : called.function->parameters)
			if (!parameter.isNamed && position < call.parts.size())
				if (const auto& argument = call.parts[position++]; argument.Is(Kind::Argument))
					types.emplace_back(argument, parameter.type);
	}
	return types;
}

std::vector<Value> PrivateCallFinder::BodiesOf(const Value& call) {
	std::vector<Value> bodies;
	for (const auto& called : FunctionsCalledBy(call)) {
		std::vector<Parameter> parameters;
		if (called.cls != nullptr && !called.function->isStatic)
			parameters.push_back({ .name = "this" });
		std::ranges::copy_if(called.function->parameters, std::back_inserter(parameters), [](const Parameter& parameter) { return !parameter.isNamed; });
		if (std::ranges::find(call.parts, Kind::NamedArgument, &Value::kind) != call.parts.end() || parameters.size() != call.parts.size()
			|| std::ranges::find(functionsBeingFollowed, called.function) != functionsBeingFollowed.end())
			continue;
		std::map<std::string, Value> arguments;
		for (size_t i = 0; i < parameters.size(); ++i) {
			auto argument = call.parts[i];
			// The type can be a type parameter of the class that calls the function.
			if (argument.Is(Kind::Argument) && parameters[i].name != "this" && source.ClassNamed(*called.library, argument.type) == nullptr)
				argument.type = parameters[i].type;
			arguments[parameters[i].name] = std::move(argument);
		}
		functionsBeingFollowed.push_back(called.function);
		for (auto& path : PathsOf(called, std::move(arguments)))
			if (path.conditions.empty() && !path.effect && !path.result.Is(Kind::Nothing) && std::ranges::find(bodies, path.result) == bodies.end())
				bodies.push_back(std::move(path.result));
		functionsBeingFollowed.pop_back();
	}
	return bodies;
}

std::vector<PrivateCallFinder::Path> PrivateCallFinder::PathsOf(const FoundFunction& called, std::map<std::string, Value> arguments) {
	return called.function->body ? Paths(*called.function->body, { called.library, called.cls, std::move(arguments) }, {}) : std::vector<Path>{};
}

std::vector<PrivateCallFinder::Path> PrivateCallFinder::Paths(const std::vector<Statement>& statements, Frame frame, const std::vector<Value>& conditions) {
	try {
		return PathsThrough(statements, frame, conditions);
	}
	catch (const NotFollowed&) {
		return {};
	}
}

std::vector<PrivateCallFinder::Path> PrivateCallFinder::PathsThrough(const std::vector<Statement>& statements, Frame& frame, const std::vector<Value>& conditions) {
	const auto pathsThroughBranches = [&](const Value& condition, std::vector<Statement> ifTrue, std::vector<Statement> ifFalse, std::span<const Statement> next) {
		std::vector<Path> paths;
		for (const auto& [holds, branch] : { std::pair{ condition, &ifTrue }, std::pair{ negated(condition), &ifFalse } }) {
			if (holds.IsBool(false))
				continue;
			branch->insert(branch->end(), next.begin(), next.end());
			auto conditionsOfBranch = conditions;
			if (!holds.IsBool(true))
				conditionsOfBranch.push_back(holds);
			std::ranges::move(Paths(*branch, frame, conditionsOfBranch), std::back_inserter(paths));
		}
		return paths;
	};
	for (size_t i = 0; i < statements.size(); ++i) {
		const auto& statement = statements[i];
		switch (statement.kind) {
		case Statement::Kind::Throw:
		case Statement::Kind::Unsupported:
			return {};
		case Statement::Kind::Local:
			frame.variables[statement.name] = ValueOf(*statement.expression, frame);
			frame.valuesOfLocals.push_back(frame.variables[statement.name]);
			break;
		case Statement::Kind::Evaluation:
			// Evaluating it can add an effect too.
			frame.effects.push_back(ValueOf(*statement.expression, frame));
			break;
		case Statement::Kind::If:
			return pathsThroughBranches(ValueOf(*statement.expression, frame), statement.ifTrue, statement.ifFalse, std::span(statements).subspan(i + 1));
		case Statement::Kind::Return: {
			if (!statement.expression)
				return PathsEndingIn({ .kind = Kind::Nothing }, frame, conditions);
			const auto& returned = *statement.expression;
			if (returned.kind != Expression::Kind::Conditional)
				return PathsEndingIn(ValueOf(returned, frame), frame, conditions);
			try {
				auto frameOfConditional = frame;
				auto value = ValueOf(returned, frameOfConditional);
				return PathsEndingIn(std::move(value), frameOfConditional, conditions);
			}
			catch (const NotFollowed&) {
				return pathsThroughBranches(ValueOf(returned.parts[0], frame), { { Statement::Kind::Return, "", returned.parts[1] } }, { { Statement::Kind::Return, "", returned.parts[2] } }, {});
			}
		}
		}
	}
	return PathsEndingIn({ .kind = Kind::Nothing }, frame, conditions);
}

std::vector<PrivateCallFinder::Path> PrivateCallFinder::PathsEndingIn(Value result, const Frame& frame, const std::vector<Value>& conditions) {
	if (frame.effects.size() > 1 || (!frame.effects.empty() && !frame.effects[0].Is(Kind::Call)))
		return {};
	auto known = conditions;
	known.insert(known.end(), frame.effects.begin(), frame.effects.end());
	known.push_back(result);
	const auto used = partsOf(known);
	const auto isUnusedCall = [&](const Value* part) {
		return (part->Is(Kind::Call) || part->Is(Kind::Alternatives)) && std::ranges::none_of(used, [&](const Value* other) { return *other == *part; });
	};
	if (std::ranges::any_of(partsOf(frame.valuesOfLocals), isUnusedCall))
		return {};
	Path path{ {}, std::move(result), frame.effects.empty() ? std::nullopt : std::optional(frame.effects[0]) };
	for (const auto& condition : conditions)
		addConditionsIn(condition, path.conditions);
	return { std::move(path) };
}

Value PrivateCallFinder::ValueOf(const Expression& expression, Frame& frame) {
	const auto& parts = expression.parts;
	switch (expression.kind) {
	case Expression::Kind::Constant: {
		const auto value = evaluator.ValueOf(expression, { *frame.library });
		if (!isConstant(value))
			throw NotFollowed();
		return value;
	}
	case Expression::Kind::Name: return Named(expression.text, frame);
	case Expression::Kind::Member: return Member(expression, frame);
	case Expression::Kind::Call: return Call(expression, frame);
	case Expression::Kind::Element: {
		auto list = ValueOf(parts[0], frame);
		return operationOf("[]", { std::move(list), ValueOf(parts[1], frame) });
	}
	case Expression::Kind::As: return ValueOf(parts[0], frame);
	case Expression::Kind::Is: return operationOf("is " + expression.text, { ValueOf(parts[0], frame) });
	case Expression::Kind::Conditional: return ValueOfConditional(expression, frame);
	case Expression::Kind::Unary: {
		const auto operand = ValueOf(parts[0], frame);
		if (expression.text == "!")
			return negated(operand);
		if (expression.text == "-" && operand.Is(Kind::Int))
			return Value::Of(-operand.integer);
		throw NotFollowed();
	}
	case Expression::Kind::Binary: {
		static const std::set<std::string> symbols{ "==", "!=", "<", "<=", ">", ">=", "&&", "||", "+", "-", "&" };
		if (!symbols.contains(expression.text))
			throw NotFollowed();
		auto left = ValueOf(parts[0], frame);
		return Calculated(expression.text, std::move(left), ValueOf(parts[1], frame));
	}
	default: throw NotFollowed();
	}
}

Value PrivateCallFinder::ValueOfConditional(const Expression& expression, Frame& frame) {
	const auto condition = ValueOf(expression.parts[0], frame);
	if (condition.Is(Kind::Bool))
		return ValueOf(expression.parts[condition.IsBool(true) ? 1 : 2], frame);
	const auto ifTrue = ValueOf(expression.parts[1], frame);
	const auto ifFalse = ValueOf(expression.parts[2], frame);
	if (ifTrue.IsBool(true) && ifFalse.IsBool(false))
		return condition;
	if (ifTrue.IsBool(false) && ifFalse.IsBool(true))
		return negated(condition);
	// Such as `value == null ? value as T : value`.
	if (ifTrue == ifFalse)
		return ifTrue;
	if (condition.Is(Kind::Operation) && (condition.text == "==" || condition.text == "!=")) {
		const auto& whenEqual = condition.text == "==" ? ifTrue : ifFalse;
		const auto& otherwise = condition.text == "==" ? ifFalse : ifTrue;
		const auto& [left, right] = std::tie(condition.parts[0], condition.parts[1]);
		if (isConstant(whenEqual) && otherwise.Is(Kind::Call) && (left == otherwise || right == otherwise))
			return operationOf("?:", { otherwise, left == otherwise ? right : left, whenEqual });
	}
	throw NotFollowed();
}

Value PrivateCallFinder::Calculated(const std::string& symbol, Value left, Value right) const {
	if (left.Is(Kind::Int) && right.Is(Kind::Int) && (symbol == "+" || symbol == "-" || symbol == "&"))
		return operate(symbol, { left, right });
	if (symbol == "==" || symbol == "!=") {
		if (isConstant(left) && isConstant(right))
			return Value::OfBool((left == right) == (symbol == "=="));
		const auto isNeverNull = [&](const Value& value) { return value.Is(Kind::Argument) && source.IsNeverNull(*source.LibraryAt("dart:core"), value.type); };
		if ((left.Is(Kind::Null) && isNeverNull(right)) || (right.Is(Kind::Null) && isNeverNull(left)))
			return Value::OfBool(symbol == "!=");
	}
	if (symbol == "&&" || symbol == "||") {
		const bool decisive = symbol == "||";
		if (left.IsBool(decisive) || right.IsBool(decisive))
			return Value::OfBool(decisive);
		if (left.Is(Kind::Bool) || right.Is(Kind::Bool))
			return left.Is(Kind::Bool) ? right : left;
	}
	return operationOf(symbol, { std::move(left), std::move(right) });
}

std::optional<Value> PrivateCallFinder::ConstantOf(const Expression& expression, const Frame& frame) const {
	auto value = evaluator.ValueOf(expression, { *frame.library, frame.cls });
	return isConstant(value) || value.Is(Kind::StaticMember) ? std::optional(std::move(value)) : std::nullopt;
}

Value PrivateCallFinder::Named(const std::string& name, Frame& frame) {
	if (const auto variable = frame.variables.find(name); variable != frame.variables.end())
		return variable->second;
	const auto constant = ConstantOf({ Expression::Kind::Name, name }, frame);
	return constant ? *constant : CallOf(name, Accessor::Getter, {}, frame);
}

Value PrivateCallFinder::Member(const Expression& expression, Frame& frame) {
	const auto& owner = expression.parts[0];
	const auto& name = expression.text;
	if (owner.IsName("this"))
		return CallOf(name, Accessor::Getter, {}, frame);
	if (owner.kind == Expression::Kind::Name && !frame.variables.contains(owner.text)) {
		if (const auto constant = ConstantOf(expression, frame))
			return *constant;
		if (const auto function = StaticFunctionOf(owner.text, name, Accessor::Getter, frame))
			return CallTo(*function, {});
	}
	return CallOn(ValueOf(owner, frame), name, Accessor::Getter, {}, frame);
}

Value PrivateCallFinder::Call(const Expression& expression, Frame& frame) {
	const auto& callee = expression.parts[0];
	std::vector<Value> arguments, named;
	for (size_t i = 0; i < expression.argumentNames.size(); ++i) {
		auto value = ValueOf(expression.parts[i + 1], frame);
		if (const auto& name = expression.argumentNames[i]; name.empty())
			arguments.push_back(std::move(value));
		else
			named.push_back({ .kind = Kind::NamedArgument, .text = name, .parts = { std::move(value) } });
	}
	std::ranges::move(named, std::back_inserter(arguments));
	if (callee.IsName("identical"))
		return Calculated("==", arguments[0], arguments[1]);
	if (callee.kind == Expression::Kind::Name && !frame.variables.contains(callee.text)) {
		const auto* cls = source.Resolve(*frame.library, callee.text).cls;
		return cls != nullptr ? Created(*cls, "", std::move(arguments), frame) : CallOf(callee.text, Accessor::None, std::move(arguments), frame);
	}
	if (callee.kind != Expression::Kind::Member)
		throw NotFollowed();
	const auto& owner = callee.parts[0];
	if (owner.IsName("this"))
		return CallOf(callee.text, Accessor::None, std::move(arguments), frame);
	if (owner.kind == Expression::Kind::Name && !frame.variables.contains(owner.text)) {
		if (const auto function = StaticFunctionOf(owner.text, callee.text, Accessor::None, frame))
			return CallTo(*function, std::move(arguments));
		if (const auto* cls = source.Resolve(*frame.library, owner.text).cls)
			return Created(*cls, callee.text, std::move(arguments), frame);
	}
	return CallOn(ValueOf(owner, frame), callee.text, Accessor::None, std::move(arguments), frame);
}

// Returns whether the function returns a `dynamic` argument as its own type parameter, such as `external T unsafeCast<T>(dynamic value)`.
bool PrivateCallFinder::IsCast(const FoundFunction& called) const {
	const auto& function = *called.function;
	return function.isExternal && function.isGeneric && function.parameters.size() == 1 && function.parameters[0].type == "dynamic"
		&& source.ClassNamed(*called.library, function.type) == nullptr;
}

std::optional<PrivateCallFinder::FoundFunction> PrivateCallFinder::StaticFunctionOf(const std::string& owner, const std::string& name, Accessor accessor, const Frame& frame) const {
	if (frame.library->HasPrefix(owner)) {
		const auto* library = source.Resolve(*frame.library, name, owner).library;
		const auto* function = library != nullptr ? functionNamed(library->functions, name, accessor) : nullptr;
		return function != nullptr ? std::optional(FoundFunction{ library, nullptr, function }) : std::nullopt;
	}
	if (const auto* cls = source.Resolve(*frame.library, owner).cls)
		for (const auto& function : cls->functions)
			if (function.name == name && function.accessor == accessor && function.isStatic)
				return FoundFunction{ cls->library, cls, &function };
	return std::nullopt;
}

// The name has no owner or is one after `this.`.
Value PrivateCallFinder::CallOf(const std::string& name, Accessor accessor, std::vector<Value> arguments, const Frame& frame) {
	const auto object = frame.variables.find("this");
	const bool hasObject = object != frame.variables.end();
	for (const auto* cls : frame.cls != nullptr ? source.SupertypesOf(*frame.cls) : std::vector<const Class*>{}) {
		if (accessor == Accessor::Getter && hasObject && cls->abstractFields.contains(name))
			return operationOf("field", { object->second });
		for (const auto& function : cls->functions) {
			if (function.name != name || function.accessor != accessor)
				continue;
			if (function.isStatic)
				return CallTo({ cls->library, cls, &function }, std::move(arguments));
			if (hasObject)
				return CallOn(object->second, name, accessor, std::move(arguments), frame, cls);
		}
	}
	const auto* library = source.Resolve(*frame.library, name).library;
	const auto* function = library != nullptr ? functionNamed(library->functions, name, accessor) : nullptr;
	if (function == nullptr)
		throw NotFollowed();
	return CallTo({ library, nullptr, function }, std::move(arguments));
}

Value PrivateCallFinder::CallTo(const FoundFunction& called, std::vector<Value> arguments) {
	if (IsCast(called))
		return arguments[0];
	return WithInlined({ .kind = Kind::Call, .member = { called.library->url, called.cls != nullptr ? called.cls->name : "", called.function->name }, .parts = std::move(arguments) });
}

Value PrivateCallFinder::CallOn(const Value& object, const std::string& name, Accessor accessor, std::vector<Value> arguments, const Frame& frame, const Class* cls) {
	if (name == "length" && accessor == Accessor::Getter)
		return operationOf("length", { object });
	arguments.insert(arguments.begin(), object);
	if (!isPrivate(name))
		return { .kind = Kind::Call, .member = { "", "", name }, .parts = std::move(arguments) };
	const auto isCalled = [&](const Function& function) { return function.name == name && function.accessor == accessor; };
	std::vector<const Class*> declaring;
	for (const auto& other : frame.library->classes)
		if (std::ranges::any_of(other.functions, [&](const Function& function) { return isCalled(function) && !function.isStatic; }))
			declaring.push_back(&other);
	if (cls == nullptr && object.Is(Kind::Argument))
		cls = source.ClassNamed(*frame.library, object.type);
	auto roots = cls != nullptr ? source.SupertypesOf(*cls) : std::vector<const Class*>{};
	std::erase_if(roots, [&](const Class* supertype) { return std::ranges::find(declaring, supertype) == declaring.end(); });
	if (!roots.empty())
		std::erase_if(declaring, [&](const Class* other) {
			const auto supertypes = source.SupertypesOf(*other);
			return std::ranges::find(supertypes, roots.back()) == supertypes.end();
		});
	else if (declaring.size() != 1)
		throw NotFollowed();
	bool isFieldOfVm = accessor == Accessor::Getter;
	std::string classNames;
	for (const auto* other : declaring) {
		classNames += (classNames.empty() ? "" : " ") + other->name;
		for (const auto& function : other->functions)
			if (isCalled(function))
				isFieldOfVm &= function.isAbstract || (function.isExternal && function.nativeName.empty());
	}
	return isFieldOfVm ? operationOf("field", { object }) : WithInlined({ .kind = Kind::Call, .member = { frame.library->url, classNames, name }, .parts = std::move(arguments) });
}

Value PrivateCallFinder::WithInlined(Value call) {
	auto alternatives = BodiesOf(call);
	if (alternatives.empty())
		return call;
	alternatives.insert(alternatives.begin(), std::move(call));
	return { .kind = Kind::Alternatives, .parts = std::move(alternatives) };
}

Value PrivateCallFinder::Created(const Class& cls, const std::string& name, std::vector<Value> arguments, Frame& frame) {
	if (hasFactoryNamed(cls, name))
		return { .kind = Kind::Call, .member = { cls.library->url, cls.name, nameOfCreated(cls.name, name) }, .parts = std::move(arguments) };
	const auto* constructor = cls.ConstructorNamed(name);
	if (constructor == nullptr || !constructor->body || cls.isAbstract)
		throw NotFollowed();
	Arguments passed;
	for (auto& argument : arguments) {
		if (argument.Is(Kind::NamedArgument))
			passed.named[argument.text] = argument.parts[0];
		else
			passed.positional.push_back(argument);
	}
	auto created = evaluator.ObjectOf(cls, name, passed);
	if (!created.Is(Kind::Object) || std::ranges::find(created.parts, Kind::Unknown, &Value::kind) != created.parts.end())
		throw NotFollowed();
	if (constructor->body->empty())
		return created;
	Frame body{ cls.library, &cls, { { "this", { .kind = Kind::NewObject } } } };
	size_t position = 0;
	for (const auto& parameter : constructor->parameters)
		if (!parameter.isNamed && position < passed.positional.size())
			body.variables[parameter.name] = passed.positional[position++];
	const auto paths = Paths(*constructor->body, std::move(body), {});
	if (paths.size() != 1 || !paths[0].conditions.empty() || !paths[0].effect)
		throw NotFollowed();
	frame.effects.push_back(withObject(*paths[0].effect, created));
	return created;
}

}  // namespace source

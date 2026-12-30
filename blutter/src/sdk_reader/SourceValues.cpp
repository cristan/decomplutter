#include "pch.h"
#include "SourceValues.h"
#include "SourceClasses.h"
#include <algorithm>
#include <limits>
#include <tuple>

namespace source {

using Kind = Value::Kind;

namespace {

// Returns the value that a variable of the type holds, which is a double for `double elevation = 0`.
Value asDeclared(Value value, const std::string& type) {
	return value.Is(Kind::Int) && (type == "double" || type == "double?") ? Value::Of((double)value.integer) : value;
}

Value valueOfLiteral(const Expression& expression) {
	const auto& constant = expression.constant;
	if (const auto* value = std::get_if<bool>(&constant))
		return Value::OfBool(*value);
	if (const auto* value = std::get_if<int64_t>(&constant))
		return Value::Of(*value);
	if (const auto* value = std::get_if<double>(&constant))
		return Value::Of(*value);
	if (const auto* value = std::get_if<std::string>(&constant))
		return { .kind = Kind::String, .text = *value };
	return { .kind = Kind::Null };
}

std::optional<double> doubleConstant(const std::string& name) {
	using Limits = std::numeric_limits<double>;
	static const std::map<std::string, double> constants{ { "infinity", Limits::infinity() }, { "negativeInfinity", -Limits::infinity() }, { "nan", Limits::quiet_NaN() }, { "maxFinite", Limits::max() } };
	const auto constant = constants.find(name);
	return constant != constants.end() ? std::optional(constant->second) : std::nullopt;
}

}  // namespace

bool Value::operator==(const Value& other) const {
	const auto identity = [](const Value& value) { return std::tie(value.kind, value.text, value.integer, value.number, value.cls, value.member, value.parts, value.operations); };
	return identity(*this) == identity(other);
}

std::string Value::ConstantText() const {
	switch (kind) {
	case Kind::Null: return "null";
	case Kind::Bool: return integer != 0 ? "true" : "false";
	case Kind::Int: return std::to_string(integer);
	case Kind::Double: return constantText(number);
	case Kind::String: return constantText(text);
	case Kind::EnumValue: return cls->name + "." + text;
	case Kind::TearOff: return "function " + text;
	case Kind::Argument: return kArgumentPrefix + text;
	case Kind::Calculation: {
		auto steps = operations;
		if (steps.front().first != ">>")
			steps.insert(steps.begin(), { ">>", 0 });
		const bool isFromBits = steps.size() == 3 && steps[0].first == ">>" && steps[1].first == "&" && steps[2].first == "/";
		return isFromBits ? std::format("{}{} {} {} {}", kBitsPrefix, text, steps[0].second, steps[1].second, steps[2].second) : "";
	}
	case Kind::List:
	case Kind::Object: {
		std::string texts;
		for (const auto& part : parts) {
			const auto partText = part.ConstantText();
			if (partText.empty() || part.Is(Kind::Argument) || part.Is(Kind::Calculation))
				return "";
			texts += (texts.empty() ? "" : ", ") + partText;
		}
		return Is(Kind::List) ? "[" + texts + "]" : cls->name + "(" + texts + ")";
	}
	default: return "";
	}
}

Value operate(const std::string& symbol, const std::vector<Value>& operands) {
	const auto& left = operands.front();
	const auto& right = operands.back();
	const auto isNumber = [](const Value& value) { return value.Is(Kind::Int) || value.Is(Kind::Double); };
	if (operands.size() == 1) {
		if (symbol == "-" && left.Is(Kind::Int))
			return Value::Of(-left.integer);
		if (symbol == "-" && left.Is(Kind::Double))
			return Value::Of(-left.number);
		return symbol == "!" && left.Is(Kind::Bool) ? Value::OfBool(left.integer == 0) : Value{};
	}
	if (symbol == "+" && left.IsIntArgument() && right == Value::Of((int64_t)0))
		return left;
	if (symbol == "+" && right.IsIntArgument() && left == Value::Of((int64_t)0))
		return right;
	if (right.Is(Kind::Int) && (left.IsIntArgument() || left.Is(Kind::Calculation))) {
		Value calculation{ .kind = Kind::Calculation, .text = left.text, .operations = left.operations };
		calculation.operations.emplace_back(symbol, right.integer);
		return calculation;
	}
	if (symbol == "==" && left.Is(Kind::Null) && right.Is(Kind::Null))
		return Value::OfBool(true);
	if (!isNumber(left) || !isNumber(right))
		return {};
	const auto toDouble = [](const Value& value) { return value.Is(Kind::Int) ? (double)value.integer : value.number; };
	if (symbol == "/")
		return toDouble(right) != 0 ? Value::Of(toDouble(left) / toDouble(right)) : Value{};
	if (left.Is(Kind::Int) && right.Is(Kind::Int)) {
		const auto a = left.integer, b = right.integer;
		const bool isShift = b >= 0 && b < 64;
		return symbol == "+" ? Value::Of(a + b) : symbol == "-" ? Value::Of(a - b) : symbol == "*" ? Value::Of(a * b) : symbol == "&" ? Value::Of(a & b) : symbol == "|" ? Value::Of(a | b)
			: symbol == ">>" && isShift ? Value::Of(a >> b) : symbol == "<<" && isShift ? Value::Of(a << b) : Value{};
	}
	const auto a = toDouble(left), b = toDouble(right);
	return symbol == "+" ? Value::Of(a + b) : symbol == "-" ? Value::Of(a - b) : symbol == "*" ? Value::Of(a * b) : Value{};
}

Value SourceEvaluator::DefaultValueOf(const DartSource::ConstructorParameter& declared) const {
	const auto& [cls, constructor, parameter] = declared;
	if (parameter->defaultValue) {
		const auto type = source.TypeOfParameter(declared).second;
		return asDeclared(ValueOf(*parameter->defaultValue, { *cls->library, cls }, type), type);
	}
	if (parameter->target == Parameter::Target::Super) {
		const auto passedOn = source.ParameterPassedOn(declared);
		return passedOn ? DefaultValueOf(*passedOn) : Value{};
	}
	return { .kind = Kind::Null };
}

Arguments SourceEvaluator::ArgumentsOf(const Expression& call, const Scope& scope) const {
	Arguments arguments;
	for (size_t i = 0; i < call.argumentNames.size(); ++i) {
		auto value = ValueOf(call.parts[i + 1], scope);
		if (call.argumentNames[i].empty())
			arguments.positional.push_back(std::move(value));
		else
			arguments.named[call.argumentNames[i]] = std::move(value);
	}
	return arguments;
}

std::optional<SourceEvaluator::FieldValues> SourceEvaluator::FieldValuesOf(const Class& cls, const Constructor& constructor, const Arguments& arguments) const {
	if (constructor.isExternal)
		return std::nullopt;
	std::map<std::string, Value> variables;
	Arguments passedOn;
	FieldValues values;
	size_t position = 0;
	for (const auto& parameter : constructor.parameters) {
		const DartSource::ConstructorParameter declared{ &cls, &constructor, &parameter };
		const auto named = parameter.isNamed ? arguments.named.find(parameter.NameInCall()) : arguments.named.end();
		const auto value = asDeclared(named != arguments.named.end() ? named->second
			: !parameter.isNamed && position < arguments.positional.size() ? arguments.positional[position++]
			: DefaultValueOf(declared), source.TypeOfParameter(declared).second);
		variables[parameter.name] = value;
		if (parameter.target == Parameter::Target::Field)
			values[{ &cls, parameter.name }] = value;
		else if (parameter.target == Parameter::Target::Super && parameter.isNamed)
			passedOn.named[parameter.name] = value;
		else if (parameter.target == Parameter::Target::Super)
			passedOn.positional.push_back(value);
	}
	const Scope scope{ *cls.library, &cls, &variables };
	if (constructor.redirection) {
		const auto* target = cls.ConstructorNamed(constructor.redirectionName);
		return target != nullptr ? FieldValuesOf(cls, *target, ArgumentsOf(*constructor.redirection, scope)) : std::nullopt;
	}
	for (const auto& field : cls.fields) {
		const auto initializer = constructor.fieldValues.find(field.name);
		const auto* expression = initializer != constructor.fieldValues.end() ? &initializer->second
			: field.value && !values.contains({ &cls, field.name }) ? &*field.value : nullptr;
		if (expression != nullptr)
			values[{ &cls, field.name }] = asDeclared(ValueOf(*expression, scope, field.type), field.type);
	}
	for (const auto& type : cls.mixins)
		if (const auto* mixin = source.ClassNamed(*cls.library, type))
			for (const auto& field : mixin->fields)
				if (field.value)
					values[{ mixin, field.name }] = asDeclared(ValueOf(*field.value, { *mixin->library, mixin }, field.type), field.type);
	if (cls.superclass.empty() || cls.superclass == "Object")
		return values;
	const auto [superclass, above] = source.ConstructorOfSuper(cls, constructor);
	if (above == nullptr)
		return std::nullopt;
	auto superArguments = ArgumentsOf(constructor.superCall, scope);
	superArguments.positional.insert(superArguments.positional.end(), passedOn.positional.begin(), passedOn.positional.end());
	superArguments.named.merge(passedOn.named);
	const auto valuesAbove = FieldValuesOf(*superclass, *above, superArguments);
	if (!valuesAbove)
		return std::nullopt;
	values.insert(valuesAbove->begin(), valuesAbove->end());
	return values;
}

Value SourceEvaluator::ObjectOf(const Class& cls, const std::string& constructorName, const Arguments& arguments) const {
	const auto* constructor = cls.ConstructorNamed(constructorName);
	const auto values = constructor != nullptr && !source.LayersOf(cls).empty() ? FieldValuesOf(cls, *constructor, arguments) : std::nullopt;
	if (!values)
		return {};
	Value object{ .kind = Kind::Object, .cls = &cls };
	for (const auto& [layer, field] : source.FieldsOf(cls)) {
		const auto value = values->find({ layer, field->name });
		object.parts.push_back(value != values->end() ? value->second : Value{ .kind = Kind::Null });
	}
	return object;
}

Value SourceEvaluator::ObjectWith(const Class& cls, const Constructor& constructor, const std::map<std::string, Value>& valueOfParameter) const {
	Arguments arguments;
	for (const auto& parameter : constructor.parameters) {
		const auto value = valueOfParameter.find(parameter.name);
		if (value == valueOfParameter.end())
			continue;
		if (parameter.isNamed)
			arguments.named[parameter.NameInCall()] = value->second;
		else
			arguments.positional.push_back(value->second);
	}
	return ObjectOf(cls, constructor.name, arguments);
}

Value SourceEvaluator::ValueOfConstant(const Library& library, const Class* cls, const Field& constant) const {
	return constant.value ? asDeclared(ValueOf(*constant.value, { library, cls }, constant.type), constant.type) : Value{};
}

Value SourceEvaluator::ValueNamed(const std::string& name, const Library& library, const Class* cls) const {
	if (const auto* constant = fieldNamed(cls != nullptr ? cls->constants : library.constants, name))
		return ValueOfConstant(library, cls, *constant);
	if (cls != nullptr && std::ranges::find(cls->enumValues, name) != cls->enumValues.end())
		return { .kind = Kind::EnumValue, .text = name, .cls = cls };
	if (cls != nullptr && cls->staticFields.contains(name))
		return { .kind = Kind::StaticMember, .member = { library.url, cls->name, name } };
	const auto isFunction = [&](const Function& function) { return function.name == name && function.accessor == Function::Accessor::None && (cls == nullptr || function.isStatic); };
	return std::ranges::any_of(cls != nullptr ? cls->functions : library.functions, isFunction) ? Value{ .kind = Kind::TearOff, .text = (cls != nullptr ? cls->name + "." : "") + name } : Value{};
}

Value SourceEvaluator::ValueOfDeclaration(const std::string& name, const NamedDeclaration& declared) const {
	return declared.cls != nullptr ? Value{ .kind = Kind::Class, .cls = declared.cls } : declared.library != nullptr ? ValueNamed(name, *declared.library, nullptr) : Value{};
}

Value SourceEvaluator::ValueOf(const Expression& expression, const Scope& scope, const std::string& type) const {
	const auto& parts = expression.parts;
	switch (expression.kind) {
	case Expression::Kind::Constant: return valueOfLiteral(expression);
	case Expression::Kind::Name: {
		if (scope.variables != nullptr)
			if (const auto variable = scope.variables->find(expression.text); variable != scope.variables->end())
				return variable->second;
		const auto value = scope.cls != nullptr ? ValueNamed(expression.text, scope.library, scope.cls) : Value{};
		return !value.Is(Kind::Unknown) ? value : ValueOfDeclaration(expression.text, source.Resolve(scope.library, expression.text));
	}
	case Expression::Kind::Shorthand: {
		const auto* cls = source.ClassNamed(scope.library, type);
		return cls != nullptr ? ValueNamed(expression.text, *cls->library, cls) : Value{};
	}
	case Expression::Kind::Member: return ValueOfMember(expression, scope);
	case Expression::Kind::Call: return ValueOfCall(expression, scope, type);
	case Expression::Kind::List: {
		Value list{ .kind = Kind::List };
		for (const auto& element : parts) {
			list.parts.push_back(ValueOf(element, scope));
			if (list.parts.back().Is(Kind::Unknown))
				return {};
		}
		return list;
	}
	case Expression::Kind::Conditional: {
		const auto condition = ValueOf(parts[0], scope);
		return condition.Is(Kind::Bool) ? ValueOf(parts[condition.IsBool(true) ? 1 : 2], scope, type) : Value{};
	}
	case Expression::Kind::Unary: return operate(expression.text, { ValueOf(parts[0], scope) });
	case Expression::Kind::Binary: return ValueOfBinary(expression, scope, type);
	default: return {};
	}
}

Value SourceEvaluator::ValueOfBinary(const Expression& expression, const Scope& scope, const std::string& type) const {
	auto left = ValueOf(expression.parts[0], scope, type);
	auto right = ValueOf(expression.parts[1], scope, type);
	if (expression.text != "??")
		return operate(expression.text, { std::move(left), std::move(right) });
	if (left.Is(Kind::Argument)) {
		if (!left.parts.empty())
			return {};
		return { .kind = Kind::Argument, .text = left.text, .parts = right.Is(Kind::Null) ? std::vector<Value>{} : std::vector{ right } };
	}
	if (left.Is(Kind::StaticMember) || left.Is(Kind::Call))
		return {};
	return left.Is(Kind::Null) ? right : left;
}

Value SourceEvaluator::ValueOfMember(const Expression& expression, const Scope& scope) const {
	const auto& owner = expression.parts[0];
	const auto& name = expression.text;
	if (owner.IsName("double"))
		if (const auto constant = doubleConstant(name))
			return Value::Of(*constant);
	if (owner.kind == Expression::Kind::Name && scope.library.HasPrefix(owner.text))
		return ValueOfDeclaration(name, source.Resolve(scope.library, name, owner.text));
	const auto value = ValueOf(owner, scope);
	if (value.Is(Kind::Class))
		return ValueNamed(name, *value.cls->library, value.cls);
	if (value.Is(Kind::Object)) {
		const auto fields = source.FieldsOf(*value.cls);
		for (size_t i = 0; i < fields.size(); ++i)
			if (fields[i].second->name == name)
				return value.parts[i];
	}
	return {};
}

Value SourceEvaluator::ValueOfCall(const Expression& expression, const Scope& scope, const std::string& type) const {
	const auto& callee = expression.parts[0];
	auto arguments = ArgumentsOf(expression, scope);
	if (auto function = StaticFunctionOf(callee, scope)) {
		const bool isKnown = arguments.positional.size() <= 1 && arguments.named.empty() && std::ranges::find(arguments.positional, Kind::Unknown, &Value::kind) == arguments.positional.end();
		return isKnown ? Value{ .kind = Kind::Call, .member = std::move(*function), .parts = std::move(arguments.positional) } : Value{};
	}
	if (callee.kind == Expression::Kind::Shorthand) {
		const auto* cls = source.ClassNamed(scope.library, type);
		return cls != nullptr ? ObjectOf(*cls, callee.text, arguments) : Value{};
	}
	if (const auto called = ValueOf(callee, scope); called.Is(Kind::Class))
		return ObjectOf(*called.cls, "", arguments);
	const auto owner = callee.kind == Expression::Kind::Member ? ValueOf(callee.parts[0], scope) : Value{};
	return owner.Is(Kind::Class) ? ObjectOf(*owner.cls, callee.text, arguments) : Value{};
}

std::optional<InlinedMember::StaticMember> SourceEvaluator::StaticFunctionOf(const Expression& callee, const Scope& scope) const {
	const auto declares = [&](const Class& cls) { return std::ranges::any_of(cls.functions, [&](const Function& function) { return function.name == callee.text && function.isStatic; }); };
	if (callee.kind == Expression::Kind::Name) {
		if (scope.cls != nullptr && declares(*scope.cls))
			return InlinedMember::StaticMember{ scope.library.url, scope.cls->name, callee.text };
		if (std::ranges::find(scope.library.functions, callee.text, &Function::name) != scope.library.functions.end())
			return InlinedMember::StaticMember{ scope.library.url, "", callee.text };
	}
	const auto owner = callee.kind == Expression::Kind::Member ? ValueOf(callee.parts[0], scope) : Value{};
	if (owner.Is(Kind::Class) && declares(*owner.cls))
		return InlinedMember::StaticMember{ owner.cls->library->url, owner.cls->name, callee.text };
	return std::nullopt;
}

}  // namespace source

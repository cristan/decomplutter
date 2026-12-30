#include "pch.h"
#include "SourceInlinedMembers.h"
#include "SourcePrivateCalls.h"
#include <algorithm>

namespace source {

using Part = InlinedMember::Part;

namespace {

bool usesPrivateCode(const Part& part) {
	return part.member.libraryUrl.starts_with("dart:_") || isPrivate(part.member.className) || isPrivate(part.member.name) || std::ranges::any_of(part.parts, usesPrivateCode);
}

bool usesArgument(const Part& part, const std::string& name) {
	return (part.kind == Part::Argument && part.text == name) || std::ranges::any_of(part.parts, [&](const Part& other) { return usesArgument(other, name); });
}

struct TestForNull {
	const Expression* tested;
	const Expression* returned;
};

// Returns the `y` and `z` of a body like `{ final x = y; if (x == null) return z; return x.f(z); }`.
std::optional<TestForNull> testForNullIn(const Function& function) {
	using Kind = Statement::Kind;
	if (!function.body || function.body->size() != 3)
		return std::nullopt;
	const auto& local = (*function.body)[0];
	const auto& test = (*function.body)[1];
	const auto& last = (*function.body)[2];
	const Expression isNull{ Expression::Kind::Binary, "==", nullptr, { { Expression::Kind::Name, local.name }, { Expression::Kind::Constant } } };
	if (local.kind != Kind::Local || test.kind != Kind::If || *test.expression != isNull || test.ifTrue.size() != 1 || test.ifTrue[0].kind != Kind::Return || !test.ifFalse.empty() || last.kind != Kind::Return)
		return std::nullopt;
	return TestForNull{ &*local.expression, &*test.ifTrue[0].expression };
}

class InlinedMemberFinder {
public:
	explicit InlinedMemberFinder(const DartSource& source) : source(source), evaluator(source) {}

	// Returns the constructors and getters that use private code to create an object, such as `File(path)`, which creates a `_File`.
	std::vector<InlinedMember> MembersCreatingObjects(const Library& library) const {
		// The members that do the same.
		std::vector<std::vector<InlinedMember>> groups;
		const auto add = [&](std::optional<InlinedMember> member) {
			if (!member)
				return;
			const auto group = std::ranges::find_if(groups, [&](const auto& members) { return members.front().object == member->object; });
			if (group == groups.end())
				groups.push_back({ std::move(*member) });
			else
				group->push_back(std::move(*member));
		};
		for (const auto& cls : library.classes) {
			for (const auto& function : cls.functions)
				if (function.IsGetter() && !function.isStatic)
					add(MemberFor(InlinedMember::Kind::Getter, function, nullptr, cls));
			if (cls.name.starts_with('_') || library.url.starts_with("dart:_"))
				continue;
			for (const auto& factory : cls.factories)
				add(MemberFor(InlinedMember::Kind::Constructor, factory, &factory, cls));
			for (const auto& constructor : cls.constructors)
				if (!cls.isAbstract)
					add(MemberFor(InlinedMember::Kind::Constructor, constructor, &constructor, cls));
		}
		std::vector<InlinedMember> members;
		for (auto& group : groups) {
			const auto& first = group.front();
			const auto isFirst = [&](const InlinedMember& member) { return member.kind == first.kind && member.name == first.name && (member.kind == InlinedMember::Kind::Getter || member.className == first.className); };
			if (std::ranges::all_of(group, isFirst))
				std::ranges::move(group, std::back_inserter(members));
		}
		return members;
	}

private:
	std::optional<InlinedMember> MemberFor(InlinedMember::Kind kind, const Function& function, const Constructor* constructor, const Class& cls) const {
		if (function.name.starts_with('_'))
			return std::nullopt;
		auto parameters = function.parameters;
		if (constructor == nullptr)
			parameters = { { .name = "this", .type = cls.name } };
		std::map<std::string, Value> arguments;
		for (const auto& parameter : parameters)
			arguments[parameter.name] = Value::OfArgument(parameter.name);
		InlinedMember member{ kind, cls.library->url, cls.name, function.name };
		const Scope scope{ *cls.library, &cls, &arguments };
		const auto testForNull = constructor != nullptr ? testForNullIn(function) : std::nullopt;
		const auto* returned = testForNull ? testForNull->returned : function.ReturnedExpression();
		if (testForNull) {
			member.nullMember = evaluator.StaticFunctionOf(*testForNull->tested, scope);
			if (!member.nullMember)
				return std::nullopt;
		}
		const bool isGenerative = constructor != nullptr && !constructor->isStatic;
		const auto object = isGenerative ? evaluator.ObjectWith(cls, *constructor, arguments) : returned != nullptr ? evaluator.ValueOf(*returned, scope) : Value{};
		auto part = object.Is(Value::Kind::Object) ? partOf(object) : std::nullopt;
		if (!part || part->kind != Part::Object || !usesPrivateCode(*part) || !std::ranges::all_of(parameters, [&](const Parameter& parameter) { return usesArgument(*part, parameter.name); }))
			return std::nullopt;
		const auto fields = source.FieldsOf(*object.cls);
		for (size_t i = 0; i < fields.size(); ++i)
			if (const auto& field = *fields[i].second; part->parts[i].kind == Part::Object && field.isFinal && !isPrivate(field.name))
				part->parts[i].fieldName = field.name;
		member.object = std::move(*part);
		for (const auto& parameter : parameters)
			member.parameters.push_back(inlinedParameterOf(parameter, constructor != nullptr ? evaluator.DefaultValueOf({ &cls, constructor, &parameter }) : Value{ .kind = Value::Kind::Null }));
		return member;
	}

	const DartSource& source;
	const SourceEvaluator evaluator;
};

}  // namespace

std::optional<Part> partOf(const Value& value) {
	using Kind = Value::Kind;
	static const std::map<Kind, Part::Kind> kindsWithParts{ { Kind::Operation, Part::Operation }, { Kind::Alternatives, Part::Alternatives }, { Kind::NamedArgument, Part::NamedArgument },
		{ Kind::Call, Part::Call }, { Kind::Object, Part::Object } };
	if (value.Is(Kind::Argument))
		return value.parts.empty() ? std::optional(Part{ Part::Argument, value.text }) : std::nullopt;
	if (const auto text = value.ConstantText(); !text.empty())
		return Part{ Part::Constant, text };
	if (value.Is(Kind::StaticMember))
		return Part{ Part::StaticField, "", value.member };
	const auto kind = kindsWithParts.find(value.kind);
	if (kind == kindsWithParts.end())
		return std::nullopt;
	Part part{ kind->second, value.text, value.member };
	if (value.Is(Kind::Object))
		part.member = { value.cls->library->url, value.cls->name };
	for (const auto& partOfValue : value.parts) {
		auto read = partOf(partOfValue);
		if (!read)
			return std::nullopt;
		part.parts.push_back(std::move(*read));
	}
	return part;
}

SourceClass::Parameter inlinedParameterOf(const Parameter& parameter, const Value& defaultValue) {
	return { parameter.name, parameter.isNamed, parameter.isRequired, defaultValue.ConstantText(), parameter.type == "int" };
}

}  // namespace source

std::vector<InlinedMember> inlinedMembersOf(const source::DartSource& source) {
	const source::InlinedMemberFinder finder(source);
	source::PrivateCallFinder privateCallFinder(source);
	std::vector<InlinedMember> members;
	for (const auto& [url, library] : source.Libraries()) {
		std::ranges::move(finder.MembersCreatingObjects(library), std::back_inserter(members));
		if (url.starts_with("dart:"))
			std::ranges::move(privateCallFinder.MembersEndingInPrivateCalls(library), std::back_inserter(members));
	}
	return members;
}

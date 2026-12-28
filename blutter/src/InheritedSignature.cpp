#include "pch.h"
#include "InheritedSignature.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartFunction.h"
#include "DartTypes.h"
#include "SourceClasses.h"
#include <algorithm>
#include <map>
#include <set>

namespace {

// The type argument for each type parameter's name, without those that the method's code can't name.
using TypeArguments = std::map<std::string, DartCode>;

struct SourceMember {
	const SourceClass* cls;
	const SourceClass::Method* method;
	TypeArguments typeArguments;
};

class MemberSearch {
public:
	MemberSearch(const DartClass& start, const std::string& name, DartTypeDb& typeDb) : start(start), name(name), typeDb(typeDb) {}

	std::optional<SourceMember> InSupertypesOf(const DartClass& cls, const TypeArguments& typeArguments, bool sharesTypeParametersWithStart) {
		const auto& vmClass = dart::Class::Handle(cls.Ptr());
		const auto& interfaces = dart::Array::Handle(vmClass.interfaces());
		std::vector<dart::TypePtr> supertypes;
		for (intptr_t i = 0; i < interfaces.Length(); ++i)
			supertypes.push_back(dart::Type::RawCast(interfaces.At(i)));
		// The last interface of a class with a mixin is that mixin, whose members override those of the superclass.
		const auto superclassPosition = cls.Mixin() != nullptr && !supertypes.empty() ? supertypes.end() - 1 : supertypes.end();
		if (cls.Parent() != nullptr)
			supertypes.insert(superclassPosition, vmClass.super_type());
		std::ranges::reverse(supertypes);
		for (const auto supertype : supertypes) {
			const auto& type = dart::Type::Handle(supertype);
			const auto& superclass = typeDb.FindOrAdd(supertype)->Class();
			const bool isMadeForStart = sharesTypeParametersWithStart && superclass.IsMadeForMixin();
			const auto superArguments = isMadeForStart ? typeArguments : typeArgumentsOf(type, superclass, cls, typeArguments, sharesTypeParametersWithStart);
			if (superclass.Source() != nullptr && !superclass.IsMadeForMixin())
				if (const auto method = superclass.Source()->methods.find(name); method != superclass.Source()->methods.end() && !method->second.isStatic)
					return SourceMember{ superclass.Source(), &method->second, superArguments };
			if (auto found = InSupertypesOf(superclass, superArguments, isMadeForStart))
				return found;
		}
		return std::nullopt;
	}

private:
	TypeArguments typeArgumentsOf(const dart::Type& type, const DartClass& superclass, const DartClass& cls, const TypeArguments& typeArguments, bool sharesTypeParametersWithStart) {
		TypeArguments result;
		const auto& names = dart::TypeParameters::Handle(dart::Class::Handle(superclass.Ptr()).type_parameters());
		const auto& arguments = dart::TypeArguments::Handle(type.arguments());
		if (names.IsNull() || arguments.IsNull())
			return result;
		for (intptr_t i = 0; i < names.Length(); ++i) {
			const auto& argument = dart::AbstractType::Handle(arguments.TypeAt(arguments.Length() - names.Length() + i));
			auto code = dartType(argument.ptr(), typeDb, sharesTypeParametersWithStart ? DartTypeScope{ &cls, {}, &start } : DartTypeScope{});
			if (!code && argument.IsTypeParameter())
				if (const auto name = dartType(argument.ptr(), typeDb, DartTypeScope{ &cls }))
					if (const auto known = typeArguments.find(name->text); known != typeArguments.end())
						code = known->second;
			if (code)
				result.emplace(TypeParameterName(names, i), *code);
		}
		return result;
	}

	const DartClass& start;
	const std::string& name;
	DartTypeDb& typeDb;
};

std::optional<DartCode> writtenType(const std::string& type, const SourceMember& member, const std::function<const DartClass*(const std::string&)>& classNamed) {
	static const std::set<std::string> namesWithoutClass{ "void", "dynamic", "Never" };
	const auto isInName = [](char ch) { return std::isalnum((unsigned char)ch) || ch == '_' || ch == '$'; };
	DartCode code;
	for (size_t position = 0; position < type.size();) {
		const auto end = (size_t)(std::find_if_not(type.begin() + position, type.end(), isInName) - type.begin());
		if (end == position) {
			if (type[position] != '?' || !isNullableType(code.text))
				code.text += type[position];
			++position;
			continue;
		}
		const auto name = type.substr(position, end - position);
		position = end;
		if (const auto argument = member.typeArguments.find(name); argument != member.typeArguments.end()) {
			code = dartCodeOf(code.text + argument->second.text, { code, argument->second });
			continue;
		}
		code.text += name;
		if (namesWithoutClass.contains(name))
			continue;
		const auto* dartCls = classNamed(name);
		if (dartCls == nullptr)
			return std::nullopt;
		code.namedClasses.insert(dartCls);
	}
	return code.text.empty() ? std::nullopt : std::optional(code);
}

}  // namespace

std::optional<InheritedSignature> overriddenSignature(const DartFunction& method, const DartApp& app, bool isObfuscated) {
	if (method.Ptr() == dart::Function::null() || method.Name().starts_with('_'))
		return std::nullopt;
	const auto& func = dart::Function::Handle(method.Ptr());
	const auto kind = func.kind();
	if (func.is_static() || (kind != dart::UntaggedFunction::kRegularFunction && kind != dart::UntaggedFunction::kGetterFunction && kind != dart::UntaggedFunction::kSetterFunction))
		return std::nullopt;
	const auto& cls = method.Class();
	const auto member = MemberSearch(cls, method.Name(), *app.TypeDb()).InSupertypesOf(cls, {}, true);
	if (!member || !member->method->hasFixedParameters)
		return std::nullopt;
	const auto typeInSource = [&](const std::string& type) {
		return writtenType(type, *member, [&](const std::string& name) -> const DartClass* {
			const auto* dartCls = app.FindClass(member->cls->libraryOfType.at(name), name);
			return dartCls != nullptr && isNameableIn(cls.Library(), *dartCls, isObfuscated) ? dartCls : nullptr;
		});
	};
	InheritedSignature signature{ typeInSource(member->method->returnType) };
	for (const auto& parameter : member->method->parameters)
		signature.parameters.push_back({ parameter.name, typeInSource(parameter.type) });
	return signature;
}

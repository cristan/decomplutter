#include "pch.h"
#include "MixinMembers.h"
#include "DartClass.h"
#include "DartClosures.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartSignature.h"
#include "DartTypes.h"
#include <algorithm>
#include <format>
#include <optional>
#include <ranges>

namespace {

template <typename Copy>
struct Member {
	std::string name;
	std::vector<Copy> copies;
};

struct FieldCopy {
	const DartClass* cls;
	int32_t offset;
	std::vector<DartCode> declarations;
};

dart::TypeArgumentsPtr typeArgumentsOfMixin(const DartClass& cls) {
	const auto& interfaces = dart::Array::Handle(dart::Class::Handle(cls.Ptr()).interfaces());
	return dart::Type::Handle(dart::Type::RawCast(interfaces.At(interfaces.Length() - 1))).arguments();
}

// Returns whether the class passes each of its type parameters to the mixin's one of the same name.
bool sharesTypeParameters(const DartClass& cls, const DartClass& mixin, DartTypeDb& typeDb) {
	if (&cls == &mixin || cls.NumTypeParameters() == 0)
		return true;
	const auto& ownParameters = dart::TypeParameters::Handle(dart::Class::Handle(cls.Ptr()).type_parameters());
	const auto& mixinParameters = dart::TypeParameters::Handle(dart::Class::Handle(mixin.Ptr()).type_parameters());
	const auto& arguments = dart::TypeArguments::Handle(typeArgumentsOfMixin(cls));
	const auto isOfMixin = [&](const std::string& name) {
		return std::ranges::any_of(std::views::iota(0, (int)mixin.NumTypeParameters()), [&](int i) {
			return TypeParameterName(mixinParameters, i) == name && dartTypeOrDynamic(arguments.TypeAtNullSafe(i), typeDb, DartTypeScope{ &cls }).text == name;
		});
	};
	return std::ranges::all_of(std::views::iota(0, (int)cls.NumTypeParameters()), [&](int i) { return isOfMixin(TypeParameterName(ownParameters, i)); });
}

std::string withNumberedClosures(const DartText& text, const DartFunctionSource& source) {
	auto numberOfClosure = source.nameOfClosure;
	for (size_t i = 0; i < source.closures.size(); ++i)
		numberOfClosure[{ source.closures[i].dartFn, source.closures[i].creationNumber }] = std::to_string(i);
	return text.WithClosures(numberOfClosure);
}

bool isSameDart(const DartFunctionSource& source, const DartFunctionSource& other) {
	const auto declaration = [](const DartFunctionSource& function) { return isAnonymous(*function.dartFn) ? function.declarationWithoutReturnType : function.declaration; };
	return declaration(source) == declaration(other) && source.opening == other.opening && source.fieldComment == other.fieldComment && source.declarationsAboveClosures == other.declarationsAboveClosures
		&& withNumberedClosures(source.body, source) == withNumberedClosures(other.body, other)
		&& std::ranges::equal(source.closures, other.closures, isSameDart);
}

void addAddressesOf(const std::vector<const DartFunctionSource*>& copies, DartFunctionSource& source) {
	std::set<uint64_t> addresses{ source.dartFn->Address() };
	for (const auto* copy : copies)
		if (addresses.insert(copy->dartFn->Address()).second)
			source.comments += addressComment(*copy->dartFn);
	for (size_t i = 0; i < source.closures.size(); ++i) {
		std::vector<const DartFunctionSource*> closureOfCopies;
		std::ranges::transform(copies, std::back_inserter(closureOfCopies), [&](const DartFunctionSource* copy) { return &copy->closures[i]; });
		addAddressesOf(closureOfCopies, source.closures[i]);
	}
}

std::set<int32_t> fieldsOfThis(const FunctionCode& code) {
	auto offsets = code.fieldsOfThis;
	for (const auto& closure : code.closures)
		offsets.merge(fieldsOfThis(closure));
	return offsets;
}

const DartClass* classOf(const DartFunction* dartFn) {
	return &dartFn->Class();
}

std::string namesOf(auto&& classes) {
	std::string names;
	for (const auto* cls : classes)
		names += (names.empty() ? "" : ", ") + cls->Name();
	return names;
}

// A mixin and the classes that have its members, including the mixin itself when it has code of its own or a subclass.
class MixinWithCopies {
public:
	MixinWithCopies(const DartClass& mixin, std::vector<const DartClass*> classes, DartTypeDb& typeDb) : mixin(mixin), classes(std::move(classes)), typeDb(typeDb) {}

	void AddFields(const std::unordered_map<const DartClass*, std::vector<FieldDeclaration>>& fieldsOfClass, MixinMembers& members) {
		std::vector<Member<FieldCopy>> fields;
		for (const auto* cls : classes)
			if (const auto declarations = fieldsOfClass.find(cls); declarations != fieldsOfClass.end())
				for (const auto& [code, offset] : declarations->second)
					if (offset) {
						auto& copies = memberNamed(cls->DeclaredFieldName(*offset).value_or(""), fields).copies;
						if (copies.empty() || copies.back().cls != cls)
							copies.push_back({ cls, *offset, {} });
						copies.back().declarations.push_back(code);
					}
		const auto layoutOf = [](const DartClass* cls) { return std::pair(cls->Parent()->Size(), cls->TypeArgumentsOffset()); };
		const bool fieldsStartAtSameOffset = std::ranges::all_of(classes, [&](const DartClass* cls) { return layoutOf(cls) == layoutOf(classes.front()); });
		for (const auto& [name, copies] : fields) {
			const auto isSame = [&](const FieldCopy& copy) { return std::ranges::equal(copy.declarations, copies.front().declarations, {}, &DartCode::text, &DartCode::text); };
			const bool isNamed = std::ranges::all_of(copies, [](const FieldCopy& copy) { const auto* field = copy.cls->InstanceField(copy.offset); return field != nullptr && field->Ptr() != nullptr; });
			if ((!isNamed && (copies.size() < classes.size() || !fieldsStartAtSameOffset)) || !std::ranges::all_of(copies, isSame) || !anySharesTypeParameters(copies | std::views::transform(&FieldCopy::cls)))
				continue;
			namesOfFields.insert(name);
			if (copies.front().cls != &mixin)
				std::ranges::copy(copies.front().declarations, std::back_inserter(members.addedToMixin[&mixin].declarations));
			for (const auto& copy : copies)
				if (copy.cls != &mixin)
					members.replacedFields.insert({ copy.cls, copy.offset });
		}
	}

	void AddFunctions(const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, MixinMembers& members) {
		std::vector<Member<DartFunction*>> functions;
		std::vector<const DartClass*> classesWithConstructor;
		for (const auto* cls : classes)
			for (auto* dartFn : cls->Functions()) {
				if (!dartSources.contains(dartFn) || isNonImplicitClosure(*dartFn) || dartFn->IsStatic())
					continue;
				if (!isNamedAfterItsClass(*dartFn))
					memberNamed(dartFn->Name(), functions).copies.push_back(dartFn);
				else if (cls != &mixin)
					classesWithConstructor.push_back(cls);
			}
		std::ranges::stable_partition(functions, [](const auto& function) { return initializedField(*function.copies.front()).has_value(); });
		for (const auto& function : functions)
			if (const auto field = initializedField(*function.copies.front()))
				namesOfFields.insert(*field);
		auto& [declarations, addedFunctions, equalFunctions] = members.addedToMixin[&mixin];
		if (!classesWithConstructor.empty())
			declarations.push_back({ "// See also the constructors of: " + namesOf(classesWithConstructor) });
		for (const auto& [name, copies] : functions) {
			const bool isOwn = &copies.front()->Class() == &mixin;
			if (isOwn && copies.size() == 1)
				continue;
			members.declaredMembers.insert({ &mixin, name });
			auto& source = dartSources.at(copies.front());
			std::vector<DartFunction*> written, specialized;
			std::ranges::partition_copy(copies, std::back_inserter(written), std::back_inserter(specialized), [&](DartFunction* copy) { return isSameDart(source, dartSources.at(copy)); });
			const bool isInAllClasses = written.size() == classes.size();
			const bool usesOtherFields = !isOwn && !usesOnlyFieldsOfMixin(codeOfFunction.at(written.front()));
			if (isOwn || (specialized.empty() && anySharesTypeParameters(written | std::views::transform(classOf)) && (isInAllClasses || !usesOtherFields))) {
				std::vector<const DartFunctionSource*> sources;
				std::ranges::transform(written, std::back_inserter(sources), [&](DartFunction* copy) { return &dartSources.at(copy); });
				addAddressesOf(sources, source);
				if (usesOtherFields)
					addComment("// Also uses fields of the classes that have this mixin", source);
				if (!specialized.empty())
					addComment("// The compiler made other code for: " + namesOf(specialized | std::views::transform(classOf)), source);
				else if (copies.size() == 1 && !isInAllClasses)
					addComment("// The app's only copy is from " + classOf(copies.front())->Name(), source);
				if (!isOwn)
					addedFunctions.push_back(written.front());
				equalFunctions.insert(equalFunctions.end(), written.begin() + 1, written.end());
				members.replacedFunctions.insert(written.begin() + isOwn, written.end());
				continue;
			}
			const auto declaration = declarationOfAll(copies, codeOfFunction);
			declarations.push_back({ std::format("// The code{} is in: {}", declaration ? "" : " of " + name, namesOf(copies | std::views::transform(classOf))) });
			if (declaration)
				declarations.push_back(*declaration);
		}
	}

private:
	const DartClass& mixin;
	const std::vector<const DartClass*> classes;
	DartTypeDb& typeDb;
	std::set<std::string> namesOfFields;

	template <typename Copy>
	static Member<Copy>& memberNamed(const std::string& name, std::vector<Member<Copy>>& members) {
		const auto member = std::ranges::find(members, name, &Member<Copy>::name);
		return member != members.end() ? *member : members.emplace_back(name);
	}

	static std::optional<std::string> initializedField(const DartFunction& dartFn) {
		const auto& func = dart::Function::Handle(dartFn.Ptr());
		return !func.IsNull() && func.kind() == dart::UntaggedFunction::kFieldInitializer ? dartFn.Class().DeclaredFieldName((int32_t)dart::Field::Handle(func.accessor_field()).TargetOffset()) : std::nullopt;
	}

	static void addComment(const std::string& comment, DartFunctionSource& source) {
		source.comments.insert(1, comment + "\n");
	}

	bool anySharesTypeParameters(auto&& classesOfCopies) const {
		return std::ranges::any_of(classesOfCopies, [&](const DartClass* cls) { return sharesTypeParameters(*cls, mixin, typeDb); });
	}

	bool isFieldOfMixin(const DartClass& cls, int32_t offset) const {
		const auto* declaring = &cls;
		while (declaring->Parent() != nullptr && offset < declaring->Parent()->Size())
			declaring = declaring->Parent();
		if (declaring != &cls)
			return mixin.IsSubtypeOf(declaring->IsMadeForMixin() ? *declaring->Mixin() : *declaring);
		return offset < cls.Size() && namesOfFields.contains(cls.DeclaredFieldName(offset).value_or(""));
	}

	bool usesOnlyFieldsOfMixin(const FunctionCode& code) const {
		return std::ranges::all_of(fieldsOfThis(code), [&](int32_t offset) { return isFieldOfMixin(code.dartFn->Class(), offset); });
	}

	std::optional<DartCode> declarationOfAll(const std::vector<DartFunction*>& copies, const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction) const {
		if (initializedField(*copies.front()) || !anySharesTypeParameters(copies | std::views::transform(classOf)))
			return std::nullopt;
		for (const auto declaration : { &FunctionCode::declaration, &FunctionCode::declarationWithoutReturnType }) {
			auto code = *(codeOfFunction.at(copies.front()).*declaration);
			if (std::ranges::all_of(copies, [&](const DartFunction* copy) { return (codeOfFunction.at(copy).*declaration)->text == code.text; })) {
				code.text = "external " + code.text + ";";
				return code;
			}
		}
		return std::nullopt;
	}
};

}  // namespace

MixinMembers FindMixinMembers(const std::vector<DartClass*>& classes, const std::unordered_map<const DartClass*, std::vector<FieldDeclaration>>& fieldsOfClass,
	const std::unordered_map<const DartFunction*, FunctionCode>& codeOfFunction, DartTypeDb& typeDb, std::unordered_map<DartFunction*, DartFunctionSource>& dartSources) {
	std::map<uint32_t, std::vector<const DartClass*>> classesOfMixin;
	for (const auto* cls : classes)
		if (cls != nullptr && cls->IsMadeForMixin() && fieldsOfClass.contains(cls->Mixin()))
			classesOfMixin[cls->Mixin()->Id()].push_back(cls);
	MixinMembers members;
	for (auto& [id, classesWithCopies] : classesOfMixin) {
		const auto& mixin = *classes[id];
		const bool hasOwnCode = std::ranges::any_of(mixin.Functions(), [](const DartFunction* dartFn) { return dartFn->Size() > 0 && !dartFn->IsStatic(); });
		if (hasOwnCode || std::ranges::any_of(classes, [&](const DartClass* cls) { return cls != nullptr && cls->Parent() == &mixin && !classesOfMixin.contains(cls->Id()); }))
			classesWithCopies.insert(classesWithCopies.begin(), &mixin);
		MixinWithCopies copies(mixin, std::move(classesWithCopies), typeDb);
		copies.AddFields(fieldsOfClass, members);
		copies.AddFunctions(codeOfFunction, dartSources, members);
	}
	return members;
}

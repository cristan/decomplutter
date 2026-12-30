#include "pch.h"
#include "DartNames.h"
#include "CodeAnalyzer.h"
#include "DartClass.h"
#include "DartClassHeader.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "DartSignature.h"
#include "DeferredLibraryCheck.h"
#include "Util.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <format>

namespace {

bool isDeclaredBelow(const std::string& getter, const DartClass& cls, const DartClass& declaring) {
	const auto isNamedLikeGetter = [&](const auto* member) { return member->Name() == getter; };
	for (const auto* subclass = &cls; subclass != &declaring; subclass = subclass->Parent())
		if (std::ranges::any_of(subclass->Functions(), isNamedLikeGetter) || std::ranges::any_of(subclass->Fields(), isNamedLikeGetter))
			return true;
	return false;
}

bool isOverriddenBySubclass(const std::string& getter, const DartClass& cls) {
	return std::ranges::any_of(cls.ConcreteSubtypes(), [&](const DartClass* subtype) { return subtype->IsSubclassOf(cls) && isDeclaredBelow(getter, *subtype, cls); });
}

using GettersOfFields = std::map<std::string, SourceClass::Getter> SourceClass::*;

// Returns the getter by which another library uses a private field, or null when there is none or an override may return something else.
const SourceClass::Getter* getterUsing(const std::string& fieldName, const DartClass& cls, const DartClass& declaring, GettersOfFields gettersOfFields) {
	if (!fieldName.starts_with('_'))
		return nullptr;
	for (const auto* layer = &cls;; layer = layer->Parent()) {
		if (layer->Source() != nullptr) {
			const auto& getters = layer->Source()->*gettersOfFields;
			if (const auto getter = getters.find(fieldName); getter != getters.end() && !isDeclaredBelow(getter->second.name, cls, *layer) && !isOverriddenBySubclass(getter->second.name, cls))
				return &getter->second;
		}
		if (layer == &declaring)
			return nullptr;
	}
}

const SourceClass::Getter* getterUsingFieldAt(const DartClass* cls, int32_t offset, GettersOfFields gettersOfFields) {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent())
		if (const auto* field = declaring->OwnSourceField(offset))
			return getterUsing(field->name, *cls, *declaring, gettersOfFields);
	return nullptr;
}

}  // namespace

bool DartNames::IsNameable(const DartClass& cls) const {
	return &cls.Library() == libraryOfPrivateNames || cls.IsInternal() || isNameableOutsideItsLibrary(cls, isObfuscated);
}

bool DartNames::HasUsableName(const DartClass& cls) const {
	return IsNameable(cls) || cls.NameInOtherLibraries() != cls.Name();
}

const DartClass* DartNames::TypeWithUsableName(std::vector<const DartClass*> types) const {
	std::erase_if(types, [&](const DartClass* type) { return !HasUsableName(*type); });
	const auto publicType = std::ranges::find_if_not(types, [&](const DartClass* type) { return IsPrivateToOtherLibrary(*type); });
	return publicType != types.end() ? *publicType : types.empty() ? nullptr : types.front();
}

bool DartNames::AreNameable(const std::set<const DartClass*>& classes) const {
	return std::ranges::all_of(classes, [&](const DartClass* dartCls) { return IsNameable(*dartCls); });
}

bool DartNames::IsPrivateToOtherLibrary(const DartClass& cls) const {
	return cls.Name().starts_with('_') && &cls.Library() != libraryOfPrivateNames;
}

bool IsNameableConstructor(const DartClass& cls, const std::string& constructorName) {
	return Util::IsDartIdentifier(cls.Name()) && (constructorName.empty() || Util::IsDartIdentifier(constructorName));
}

DartNames DartNames::After(const DeferredLibraryCheck* checkBefore) const {
	auto names = *this;
	names.check = checkBefore;
	return names;
}

std::string DartNames::prefixOf(const std::string& name, const DartLibrary& library, Consumed& consumed) const {
	if (check == nullptr || check->import.library != &library || name.starts_with('_'))
		return "";
	consumed.deferredImports.insert(check->import);
	consumed.instructions.insert(check->call->Start());
	return check->import.prefix + ".";
}

std::string DartNames::prefixOfHiddenName(const std::string& name, const DartLibrary& importedLibrary, Consumed& consumed) const {
	const auto& library = classWrittenIn.Library();
	if (&importedLibrary == &library || name.starts_with('_'))
		return "";
	const auto setterName = name + "=";
	const auto declaresName = [&](const DartClass& cls) { return std::ranges::any_of(cls.Functions(), [&](const DartFunction* fn) { return fn->IsNamed(name) || fn->IsNamed(setterName); }); };
	if (!params.KnownNames().contains(name) && !declaresName(*library.topClass) && !declaresName(classWrittenIn))
		return "";
	consumed.prefixedLibraries.insert(&importedLibrary);
	return importedLibrary.ImportPrefix() + ".";
}

std::string DartNames::ClassName(const DartClass& cls, Consumed& consumed) const {
	if (const auto prefix = prefixOf(cls.Name(), cls.Library(), consumed); !prefix.empty())
		return prefix + cls.Name();
	if (&cls.Library() == libraryOfPrivateNames || cls.NameInOtherLibraries() == cls.Name()) {
		consumed.namedClasses.insert(&cls);
		return cls.Name();
	}
	consumed.aliasedClasses.insert(&cls);
	return cls.NameInOtherLibraries();
}

std::optional<std::string> DartNames::InstanceFieldName(const DartClass* cls, int32_t offset, FieldAccess access, Consumed& consumed) const {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent()) {
		const auto* field = declaring->InstanceField(offset);
		if (field != nullptr && field->Ptr() == dart::IsolateGroup::Current()->object_store()->enum_name_field() && !isDeclaredBelow("name", *cls, *declaring))
			return "name";
		if (const auto* sourceField = declaring->OwnSourceField(offset)) {
			const auto* getter = access == FieldAccess::Write ? nullptr : getterUsing(sourceField->name, *cls, *declaring, &SourceClass::getterOfField);
			return getter != nullptr && !(access == FieldAccess::NullableRead && getter->checksNull) ? getter->name : sourceField->name;
		}
		if (field != nullptr && field->Ptr() != nullptr && HasUsableName(*field))
			return FieldName(*field, access == FieldAccess::Write, consumed);
	}
	return std::nullopt;
}

bool DartNames::IsReadWithNullCheck(const DartClass* cls, int32_t offset) const {
	const auto* getter = getterUsingFieldAt(cls, offset, &SourceClass::getterOfField);
	return getter != nullptr && getter->checksNull;
}

const SourceClass::Getter* DartNames::GetterWithFallback(const DartClass* cls, int32_t offset) const {
	// In its own library, keep the field: the getter itself reads it.
	return cls != nullptr && &cls->Library() != libraryOfPrivateNames ? getterUsingFieldAt(cls, offset, &SourceClass::getterWithFallbackOfField) : nullptr;
}

std::optional<std::string> DartNames::PublicGetterName(const DartFunction& privateGetter) const {
	const auto& cls = privateGetter.Class();
	const auto* getter = &cls.Library() != libraryOfPrivateNames ? getterUsing(privateGetter.Name(), cls, cls, &SourceClass::getterOfField) : nullptr;
	return getter != nullptr ? std::optional(getter->name) : std::nullopt;
}

std::optional<std::string> DartNames::NotNullGetterName(const DartClass* cls, int32_t offset) const {
	const auto* getter = getterUsingFieldAt(cls, offset, &SourceClass::notNullGetterOfField);
	return getter != nullptr ? std::optional(getter->name) : std::nullopt;
}

bool DartNames::IsWrittenAsLate(const DartClass* cls, int32_t offset) const {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent())
		if (const auto* field = declaring->InstanceField(offset); field != nullptr && field->IsLate())
			return !declaring->IsInternal() && HasUsableName(*field);
	return false;
}

bool DartNames::HasUsableName(const DartField& field) const {
	if (const auto member = extensionMember(field.Name()))
		return Util::IsDartIdentifier(member->extension) && Util::IsDartIdentifier(member->name);
	const bool isHidden = field.cls.IsTopClass() && params.KnownNames().contains(WrittenFieldName(field));
	return !isHidden && Util::IsDartIdentifier(field.Name());
}

std::string DartNames::FieldName(const DartField& field, bool isSetter, Consumed& consumed) const {
	const auto name = WrittenFieldName(field);
	if (name != field.Name())
		consumed.fieldAccessors.insert({ &field, isSetter });
	return name;
}

std::optional<std::string> DartNames::StaticFieldName(const DartField& field, bool isSetter, Consumed& consumed) const {
	if (const auto* member = isSetter ? nullptr : PublicMemberFor(field.Name(), field.cls); member != nullptr && member->isGetter)
		return PublicMemberName(*member, consumed);
	if (!HasUsableName(field))
		return std::nullopt;
	consumed.staticFields.insert(&field);
	if (const auto member = extensionMember(field.Name()))
		return member->extension + "." + member->name;
	const auto name = FieldName(field, isSetter, consumed);
	return field.cls.IsTopClass() ? name : std::format("{}.{}", ClassName(field.cls, consumed), name);
}

std::string DartNames::FunctionName(const DartFunction& fn, Consumed& consumed) const {
	const bool isHidden = fn.Class().IsTopClass() && params.KnownNames().contains(fn.NameInOtherLibraries());
	if (&fn.Class().Library() == libraryOfPrivateNames || isHidden || fn.NameInOtherLibraries() == fn.Name())
		return fn.Name();
	consumed.privateFunctionsOfOtherLibraries.insert(&fn);
	return fn.NameInOtherLibraries();
}

std::optional<std::string> DartNames::StaticFunctionName(DartFunction& fn, Consumed& consumed) const {
	const auto& cls = fn.Class();
	if (!fn.HasFunctionObject()) {
		consumed.namedFunctions.insert(&fn);
		return fn.NameFromAddress();
	}
	if (!Util::IsDartIdentifier(fn.Name()) || (!cls.IsTopClass() && !Util::IsDartIdentifier(cls.Name())))
		return std::nullopt;
	if (cls.IsTopClass()) {
		const auto name = FunctionName(fn, consumed);
		if (const auto prefix = prefixOf(name, cls.Library(), consumed); !prefix.empty())
			return prefix + name;
		if (const auto prefix = prefixOfHiddenName(name, cls.Library(), consumed); !prefix.empty())
			return prefix + name;
		consumed.namedFunctions.insert(&fn);
		return name;
	}
	return ClassName(cls, consumed) + "." + FunctionName(fn, consumed);
}

std::optional<std::string> DartNames::StaticSetterName(DartFunction& setter, Consumed& consumed) const {
	const auto& cls = setter.Class();
	const auto name = setter.Name().substr(0, setter.Name().size() - 1);
	if (!Util::IsDartIdentifier(name) || (name.starts_with('_') && &cls.Library() != libraryOfPrivateNames))
		return std::nullopt;
	if (!cls.IsTopClass())
		return Util::IsDartIdentifier(cls.Name()) ? std::optional(ClassName(cls, consumed) + "." + name) : std::nullopt;
	if (params.KnownNames().contains(name))
		return std::nullopt;
	if (const auto prefix = prefixOf(name, cls.Library(), consumed); !prefix.empty())
		return prefix + name;
	if (const auto prefix = prefixOfHiddenName(name, cls.Library(), consumed); !prefix.empty())
		return prefix + name;
	consumed.namedFunctions.insert(&setter);
	return name;
}

const SourceClass::PublicMember* DartNames::PublicMemberFor(const std::string& name, const DartClass& cls) const {
	if (cls.Source() == nullptr || &cls.Library() == libraryOfPrivateNames)
		return nullptr;
	const auto member = cls.Source()->publicMembers.find(name);
	return member != cls.Source()->publicMembers.end() && member->second.cls != nullptr ? &member->second : nullptr;
}

std::optional<Expression> DartNames::TearOff(const VarValue* constant, Consumed& consumed) const {
	const auto* closure = constant != nullptr && constant->RawTypeId() == dart::kClosureCid ? static_cast<const VarClosure*>(constant) : nullptr;
	auto* tornOff = closure != nullptr ? closure->declaration : nullptr;
	if (tornOff == nullptr)
		return std::nullopt;
	Consumed tearOffConsumed;
	const auto typeArguments = closure->typeArgumentCount == 0 ? "" : TypeArgumentsText(*closure->typeArguments, closure->typeArgumentCount, WriterOfClassNames(), tearOffConsumed);
	const auto name = tornOffName(*tornOff, typeArguments.value_or(""), tearOffConsumed);
	if (!typeArguments || !name || !AreNameable(tearOffConsumed.namedClasses))
		return std::nullopt;
	consumed.merge(tearOffConsumed);
	return literal(*name);
}

std::optional<std::string> DartNames::tornOffName(DartFunction& tornOff, const std::string& typeArguments, Consumed& consumed) const {
	if (!isNamedAfterItsClass(tornOff)) {
		const auto name = StaticFunctionName(tornOff, consumed);
		return name ? std::optional(*name + typeArguments) : std::nullopt;
	}
	const auto& cls = tornOff.Class();
	const auto constructorName = tornOff.ConstructorName();
	if (!IsNameableConstructor(cls, constructorName))
		return std::nullopt;
	return std::format("{}{}.{}", ClassName(cls, consumed), typeArguments, constructorName.empty() ? "new" : constructorName);
}

// Returns the name by which the code reads or sets the field, which is that of an accessor for a private field of another library.
std::string DartNames::WrittenFieldName(const DartField& field) const {
	return &field.cls.Library() == libraryOfPrivateNames ? field.Name() : field.NameInOtherLibraries();
}

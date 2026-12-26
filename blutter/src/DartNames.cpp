#include "pch.h"
#include "DartNames.h"
#include "CodeAnalyzer.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartFunction.h"
#include "DartLibrary.h"
#include "DartSignature.h"
#include "Util.h"
#include "VarValue.h"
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

}  // namespace

bool DartNames::AreNameable(const std::set<const DartClass*>& classes) const {
	return std::ranges::all_of(classes, [&](const DartClass* dartCls) { return isNameable(*dartCls); });
}

bool DartNames::IsPrivateToOtherLibrary(const std::string& name, const DartLibrary& library) const {
	return name.starts_with('_') && &library != libraryOfPrivateNames;
}

std::string DartNames::ClassName(const DartClass& cls, Consumed& consumed) const {
	static const std::unordered_map<std::string, std::string> publicRuntimeTypes{
		{ "_GrowableList", "List" }, { "_HashMap", "Map" }, { "_HashSet", "Set" },
		{ "_StringBase", "String" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" },
		{ "_AsyncCompleter", "Completer" }, { "_BroadcastStreamController", "StreamController" },
		{ "_BufferingStreamSubscription", "StreamSubscription" }, { "_RandomAccessFile", "RandomAccessFile" },
		{ "CompactLinkedCustomHashMap", "Map" }, { "_ReceivePortImpl", "ReceivePort" },
		{ "_CopyingBytesBuilder", "BytesBuilder" }, { "BytesBuilder", "BytesBuilder" }, { "_File", "File" }, { "_Directory", "Directory" },
	};
	if (cls.IsInternal())
		if (const auto publicType = publicRuntimeTypes.find(cls.Name()); publicType != publicRuntimeTypes.end()) {
			const auto publicClass = std::ranges::find(cls.Library().classes, publicType->second, &DartClass::Name);
			consumed.namedClasses.insert(publicClass != cls.Library().classes.end() ? *publicClass : &cls);
			return publicType->second;
		}
	if (&cls.Library() == libraryOfPrivateNames || cls.NameInOtherLibraries() == cls.Name()) {
		consumed.namedClasses.insert(&cls);
		return cls.Name();
	}
	consumed.aliasedClasses.insert(&cls);
	return cls.NameInOtherLibraries();
}

std::optional<std::string> DartNames::InstanceFieldName(const DartClass* cls, int32_t offset, bool isSetter, Consumed& consumed) const {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent()) {
		const auto* field = declaring->InstanceField(offset);
		if (!isSetter && field != nullptr && field->Name() == "_overlayKey" && declaring->Name() == "NavigatorState"
			&& declaring->Library().url == "package:flutter/src/widgets/navigator.dart")
			return "overlay";
		if (field != nullptr && field->Ptr() == dart::IsolateGroup::Current()->object_store()->enum_name_field() && !isDeclaredBelow("name", *cls, *declaring))
			return "name";
		if (const auto* sourceField = declaring->OwnSourceField(offset))
			return !isSetter && IsReadByGetter(*sourceField, *cls, *declaring) ? sourceField->getter : sourceField->name;
		if (!isSetter && declaring->Name() == "_Enum" && declaring->Library().url == "dart:core" && field != nullptr && field->Name() == "_name")
			return "name";
		if (field != nullptr && field->Ptr() != nullptr && HasUsableName(*field))
			return FieldName(*field, isSetter, consumed);
	}
	return std::nullopt;
}

bool DartNames::IsReadByGetter(const SourceClass::Field& field, const DartClass& cls, const DartClass& declaring) const {
	return field.name.starts_with('_') && !field.getter.empty() && !isDeclaredBelow(field.getter, cls, declaring);
}

bool DartNames::IsReadWithNullCheck(const DartClass* cls, int32_t offset) const {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent())
		if (const auto* field = declaring->OwnSourceField(offset))
			return field->getterChecksNull && IsReadByGetter(*field, *cls, *declaring);
	return false;
}

bool DartNames::IsWrittenAsLate(const DartClass* cls, int32_t offset) const {
	for (const auto* declaring = cls; declaring != nullptr; declaring = declaring->Parent())
		if (const auto* field = declaring->InstanceField(offset); field != nullptr && field->IsLate())
			return !declaring->IsInternal() && HasUsableName(*field);
	return false;
}

bool DartNames::HasUsableName(const DartField& field) const {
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
	if (!HasUsableName(field))
		return std::nullopt;
	consumed.staticFields.insert(&field);
	const auto name = FieldName(field, isSetter, consumed);
	return field.cls.IsTopClass() ? name : std::format("{}.{}", ClassName(field.cls, consumed), name);
}

std::optional<std::string> DartNames::StaticFunctionName(DartFunction& fn, Consumed& consumed) const {
	const auto& cls = fn.Class();
	// Flutter's public MediaQuery.of delegates to a private _of helper.  AOT
	// can retain the helper body while the generated app must call the public
	// API from another library.
	if (cls.Name() == "MediaQuery" && cls.Library().url == "package:flutter/src/widgets/media_query.dart" && fn.Name() == "_of") {
		consumed.namedFunctions.insert(&fn);
		consumed.namedClasses.insert(&cls);
		return "MediaQuery.of";
	}
	if (fn.Name() == "__unknown_function__") {
		consumed.namedFunctions.insert(&fn);
		return std::format("fn_{:#x}", fn.Address());
	}
	if (!Util::IsDartIdentifier(fn.Name()) || (!cls.IsTopClass() && !Util::IsDartIdentifier(cls.Name())))
		return std::nullopt;
	if (cls.IsTopClass()) {
		consumed.namedFunctions.insert(&fn);
		return fn.Name();
	}
	return ClassName(cls, consumed) + "." + fn.Name();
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
	const auto constructorName = tornOff.Name().substr(std::min(cls.Name().size() + 1, tornOff.Name().size()));
	if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || IsPrivateToOtherLibrary(constructorName, cls.Library()))
		return std::nullopt;
	return std::format("{}{}.{}", ClassName(cls, consumed), typeArguments, constructorName.empty() ? "new" : constructorName);
}

// Returns the name by which the code reads or sets the field, which is that of an accessor for a private field of another library.
std::string DartNames::WrittenFieldName(const DartField& field) const {
	return &field.cls.Library() == libraryOfPrivateNames ? field.Name() : field.NameInOtherLibraries();
}

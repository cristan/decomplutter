#include "pch.h"
#include "ClassFields.h"
#include "DartClosures.h"
#include "DartCode.h"
#include "DartSignature.h"
#include "DartLiterals.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include "FieldStore.h"
#include "SourceClasses.h"
#include "Util.h"
#include "VarValue.h"
#include "DartTypes.h"
#include "DartApp.h"
#include "DartLibrary.h"
#include "il.h"
#include <ranges>
#include <map>
#include <set>
#include <optional>
#include <bit>

namespace {

// Returns whether dart/ writes a constructor of the class, other than its FieldsConstructor.
bool hasConstructorFunction(DartClass& dartCls)
{
	return std::ranges::any_of(dartCls.Functions(), [](const DartFunction* dartFn) { return dartFn->Size() > 0 && isNamedAfterItsClass(*dartFn); });
}

// Returns the name of a class's FieldsConstructor: `FR.fromFields` when the app kept another constructor `FR`.
std::string fieldsConstructorName(DartClass& dartCls)
{
	const bool isNameTaken = std::ranges::any_of(dartCls.Functions(),
		[&](const DartFunction* dartFn) { return dartFn->Size() > 0 && dartFn->Name() == dartCls.Name(); });
	return dartCls.Name() + (isNameTaken ? ".fromFields" : "");
}

bool isKnownOnlyFromConstants(const DartField* dartField)
{
	return dartField->Ptr() == nullptr && !dartField->IsStatic();
}

DartCode dartFieldType(const DartField& dartField, const std::vector<ClassesWithFields::ConstructorCall>& constructorCalls, DartTypeDb& typeDb)
{
	if (isKnownOnlyFromConstants(&dartField)) {
		auto callsOutsideComments = constructorCalls | std::views::filter([](const auto& call) { return !call.isInComment; });
		const auto passesField = [&](const auto& call) { return call.passedFields.contains((int32_t)dartField.Offset()); };
		// A call outside a comment must also compile when it passes a value of another type than the constants have.
		if (std::ranges::any_of(callsOutsideComments, passesField))
			return DartCode{ "dynamic" };
		auto type = typeOfConstantValues(dartField);
		if (!callsOutsideComments.empty() && !isNullableType(type.text))
			type.text += "?";
		return type;
	}
	if (dartField.Ptr() == nullptr)
		return DartCode{ "dynamic" };
	return dartTypeOrDynamic(dart::Field::Handle(dartField.Ptr()).type(), typeDb, DartTypeScope{ &dartField.cls });
}

bool extendsOrIs(const DartClass& dartCls, const DartClass& ancestor)
{
	for (const auto* cls = &dartCls; cls != nullptr; cls = cls->Parent())
		if (cls == &ancestor)
			return true;
	return false;
}

DartCode droppedFieldType(const DartClass& dartCls, int32_t offset, const ClassesWithFields& classes)
{
	static const std::unordered_map<std::string, std::string> publicRuntimeTypes{
		{ "_GrowableList", "List" }, { "_HashMap", "Map" }, { "_HashSet", "Set" },
		{ "_StringBase", "String" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" },
		{ "_AsyncCompleter", "Completer" }, { "_BroadcastStreamController", "StreamController" },
		{ "_BufferingStreamSubscription", "StreamSubscription" }, { "_RandomAccessFile", "RandomAccessFile" },
		{ "CompactLinkedCustomHashMap", "Map" }, { "_ReceivePortImpl", "ReceivePort" },
		{ "_CopyingBytesBuilder", "BytesBuilder" }, { "BytesBuilder", "BytesBuilder" },
	};
	std::vector<const DartClass*> valueClasses;
	bool isNullable = false;
	for (const auto& [cls, fieldOffset, valueClass, isComparedWithNull] : classes.fieldValueClasses)
		if (cls == &dartCls && fieldOffset == offset) {
			valueClasses.push_back(valueClass);
			isNullable |= isComparedWithNull;
		}
	const auto extendsAll = [&](const DartClass* candidate) {
		return std::ranges::all_of(valueClasses, [&](const DartClass* other) { return extendsOrIs(*candidate, *other); });
	};
	const auto type = std::ranges::find_if(valueClasses, extendsAll);
	if (type == valueClasses.end())
		return DartCode{ "dynamic" };
	const auto* valueClass = *type;
	if (valueClass->IsInternal()) {
		if (const auto publicType = publicRuntimeTypes.find(valueClass->Name()); publicType != publicRuntimeTypes.end()) {
			const auto publicClass = std::ranges::find(valueClass->Library().classes, publicType->second, &DartClass::Name);
			return DartCode{ publicType->second + (isNullable ? "?" : ""),
				publicClass != valueClass->Library().classes.end() ? std::set<const DartClass*>{ *publicClass } : std::set<const DartClass*>{ valueClass } };
		}
		return DartCode{ "dynamic" };
	}
	return DartCode{ valueClass->Name() + (isNullable ? "?" : ""), { valueClass } };
}

// Returns a field's declaration, such as `late Offset _offset; // field_14` for LocalSend's _InitialSlideTransitionState.
// An instance field without a Field object is only known from the values the app's constant objects hold in it,
// so it is final, and named after its offset, like `final bool field_10;`.
// A static field without one is declared with its initial value, like `dynamic static_b34 = false; // offset: 0xb34` for obfuscated LocalSend.
// For now, returns nothing for fields of extensions, whose names, like LocalSend's `ContextRefExt._refCollection`, aren't Dart.
std::optional<DartCode> dartFieldDeclaration(const DartField& dartField, const DartCode& type, const std::string& valueSuffix)
{
	const auto nullable = [](std::string text) {
		return text.ends_with("?") || text == "dynamic" ? text : text + "?";
	};
	if (isKnownOnlyFromConstants(&dartField))
		return DartCode{ std::format("final {} field_{:x};", nullable(type.text), dartField.Offset()) };
	if (dartField.Ptr() == nullptr)
		return dartCodeOf(std::format("{} {} = {}; // offset: {:#x}", type.text, dartField.Name(), dartField.InitialValue(), dartField.Offset()), { type });
	if (!Util::IsDartIdentifier(dartField.Name()))
		return std::nullopt;
	const auto& field = dart::Field::Handle(dartField.Ptr());
const auto assignedInConstructor = [&] {
		if (dartField.IsStatic() || !dartField.IsFinal() || dartField.cls.HasConstConstructor())
			return false;
		return std::ranges::any_of(dartField.cls.Functions(), [&](const DartFunction* function) {
			auto* analyzed = const_cast<DartFunction*>(function)->GetAnalyzedData();
			if (!isNamedAfterItsClass(*function) || analyzed == nullptr)
				return false;
			return std::ranges::any_of(analyzed->il_insns, [&](const auto& il) {
				return il->Kind() == ILInstr::StoreField
					&& (int32_t)static_cast<const StoreFieldInstr*>(il.get())->offset + dart::kHeapObjectTag == (int32_t)dartField.Offset();
			});
		});
	};
	const auto finalPrefix = dartField.IsFinal() ? (assignedInConstructor() && !dartField.IsLate() ? "late final " : "final ") : "";
	return dartCodeOf(std::format("{}{}{}{} {}{}; // {}", dartField.IsStatic() && !dartField.cls.IsTopClass() ? "static " : "", dartField.IsLate() ? "late " : "",
		finalPrefix, type.text, dartField.Name(), valueSuffix, dartFieldComment(field)), { type });
}

struct FieldsConstructorDeclaration {
	struct Parameter {
		// The text before the name: `this.` or `super.`, or a type.
		std::string prefix;
		std::string name;
		bool isRequired;
	};
	bool isConst;
	bool callsSuperFromFields;
	std::vector<Parameter> parameters;
};

// Returns whether a class's fields are final and set by a const constructor that the compiler ran or inlined instead of keeping.
bool lostConstConstructor(DartClass& dartCls)
{
	return std::ranges::any_of(dartCls.Fields(), isKnownOnlyFromConstants) || (dartCls.HasConstConstructor() && generativeConstructors(dartCls).empty());
}

bool isEnumClass(const DartClass& dartCls)
{
	return dartCls.Ptr() != dart::Class::null() && dart::Class::Handle(dartCls.Ptr()).is_enum_class();
}

std::optional<std::string> constantText(const dart::Object& value, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed);

// Dart has no literal for `void` or for a nullable type such as `int?`.
// `dynamic` and `Null` have one, but they are nullable too.
std::optional<std::string> typeLiteral(const DartType& type, const ClassNameWriter& writeClassName, Consumed& consumed)
{
	if (type.IsNullable() || type.Class().Id() == dart::kVoidCid)
		return std::nullopt;
	return type.ToDartSyntax(DartTypeScope{ .className = [&](const DartClass& cls) { return writeClassName(cls, consumed); } });
}

std::optional<std::string> symbolLiteral(const dart::Instance& symbol, uintptr_t heapBase)
{
	const auto name = reinterpret_cast<dart::CompressedObjectPtr*>(dart::UntaggedObject::ToAddr(symbol.ptr()) + dart::Instance::NextFieldOffset());
	const std::string text = dart::String::Handle(static_cast<dart::StringPtr>(name->Decompress(heapBase))).ToCString();
	return Util::IsDartIdentifier(text) ? std::optional("#" + text) : std::nullopt;
}

}  // namespace

dart::ObjectPtr constantFieldValue(const dart::Instance& obj, int32_t offset, uintptr_t heapBase)
{
	const auto slot = reinterpret_cast<dart::CompressedObjectPtr*>(dart::UntaggedObject::ToAddr(obj.ptr()) + offset);
	return slot->IsHeapObject() ? slot->Decompress(heapBase) : slot->DecompressSmi();
}

std::optional<std::string> constantFieldText(const dart::Instance& obj, int32_t offset, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed)
{
	const auto& dartCls = *app.GetClass(obj.GetClassId());
	if (dartCls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize)) {
		const DartField* dartField = nullptr;
		for (const auto* owner = &dartCls; dartField == nullptr && owner != nullptr; owner = owner->Parent())
			dartField = owner->InstanceField(offset);
		const auto bits = dart::LoadUnaligned(reinterpret_cast<uint64_t*>(dart::UntaggedObject::ToAddr(obj.ptr()) + offset));
		const auto type = dartField != nullptr ? typeOfConstantValues(*dartField).text : "";
		if (type == "double")
			return renderDartDouble(std::bit_cast<double>(bits));
		if (type == "num")
			return zeroInUnboxedField(&dartCls, offset);
		return type == "int" ? std::optional(std::to_string((int64_t)bits)) : std::nullopt;
	}
	return constantText(dart::Object::Handle(constantFieldValue(obj, offset, app.heap_base())), app, fieldsConstructorOfClassId, writers, consumed);
}

namespace {

// Returns a constructor call for a constant object.
// A const FieldsConstructor of an app class only takes own fields known only from constants.
std::optional<std::string> constantObjectCreation(const dart::Instance& obj, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed)
{
	auto* dartCls = app.GetClass(obj.GetClassId());
	const auto constructor = fieldsConstructorOfClassId.find(dartCls->Id());
	const bool isOfApp = !dartCls->IsInternal();
	if (isEnumClass(*dartCls) || (isOfApp && !lostConstConstructor(*dartCls)))
		return std::nullopt;
	const auto className = writers.className(*dartCls, consumed);
	std::string typesText;
	if (dartCls->NumTypeParameters() != 0) {
		const auto text = TypeArgumentsText(obj.GetTypeArguments(), dartCls->NumTypeParameters(), *app.TypeDb(), writers.className, consumed, dartCls->FirstTypeParameterIndex());
		if (!text)
			return std::nullopt;
		typesText = *text;
	}
	const auto unboxedDoubleAt = [&](int32_t offset) -> std::optional<double> {
		if (!dartCls->UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize))
			return std::nullopt;
		const auto bits = dart::LoadUnaligned(reinterpret_cast<uint64_t*>(dart::UntaggedObject::ToAddr(obj.ptr()) + offset));
		return std::bit_cast<double>(bits);
	};
	const auto unboxedIntAt = [&](int32_t offset) -> std::optional<int64_t> {
		if (!dartCls->UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize))
			return std::nullopt;
		return static_cast<int64_t>(dart::LoadUnaligned(reinterpret_cast<uint64_t*>(dart::UntaggedObject::ToAddr(obj.ptr()) + offset)));
	};
	const auto valueAt = [&](int32_t offset) { return constantFieldText(obj, offset, app, fieldsConstructorOfClassId, writers, consumed); };
	std::string arguments;
	const auto addArgument = [&](const std::string& name, const std::string& value) { arguments += std::format("{}{}{}{}", arguments.empty() ? "" : ", ", name, name.empty() ? "" : ": ", value); };
	if (dartCls->Name() == "Color") {
		std::map<std::string, std::string> channelText;
		const auto fields = fieldValuesOf(obj, *dartCls, fieldsConstructorOfClassId);
		for (const auto& [offset, field] : fields)
			if (const auto* sourceField = dartCls->SourceField(offset); sourceField != nullptr)
				channelText[sourceField->name] = field.constantText;
		// Older Flutter snapshots may not have a matching source cache. The dart:ui
		// Color layout is still fixed by the public class: a, r, g, b, colorSpace.
		if (dartCls->IsInternal() && channelText.find("a") == channelText.end()) {
			const auto base = (int32_t)dart::Instance::NextFieldOffset();
			const std::array names{ "a", "r", "g", "b", "colorSpace" };
			bool complete = true;
			for (size_t i = 0; i < names.size(); ++i) {
				const auto field = fields.find(base + (int32_t)i * (int32_t)sizeof(uint64_t));
				if (field == fields.end()) {
					complete = false;
					break;
				}
				if (i < 4) {
					const auto value = unboxedDoubleAt(base + (int32_t)i * (int32_t)sizeof(uint64_t));
					if (!value) {
						complete = false;
						break;
					}
					channelText.emplace(names[i], "double " + std::format("{:x}", std::bit_cast<uint64_t>(*value)));
				} else if (field->second.constantText.empty()) {
					complete = false;
					break;
				} else
					channelText.emplace(names[i], field->second.constantText);
			}
			if (!complete)
				channelText.clear();
		}
		const auto doubleText = [&](std::string_view name) -> std::optional<std::string> {
			const auto found = channelText.find(std::string(name));
			if (found == channelText.end() || !found->second.starts_with("double "))
				return std::nullopt;
			try {
				const auto value = std::bit_cast<double>(std::stoull(found->second.substr(7), nullptr, 16));
				return std::format("{:.17g}", value);
			} catch (const std::exception&) {
				return std::nullopt;
			}
		};
		const auto alpha = doubleText("a");
		const auto red = doubleText("r");
		const auto green = doubleText("g");
		const auto blue = doubleText("b");
		const auto colorSpace = channelText.find("colorSpace");
		if (alpha && red && green && blue && colorSpace != channelText.end() && !colorSpace->second.empty()) {
			for (const auto* cls : dartCls->Library().classes)
				if (cls->Name() == "ColorSpace") {
					consumed.namedClasses.insert(cls);
					break;
				}
			return std::format("{}.from(alpha: {}, red: {}, green: {}, blue: {}, colorSpace: {})", className, *alpha, *red, *green, *blue, colorSpace->second);
		}
	}
	// MaterialColor and MaterialAccentColor store their public `primary` int
	// through the inherited Color channels.  The SDK source model describes the
	// channels, while the public constructor requires the packed int.  Rebuild
	// that one public argument from the AOT-proven channel constants instead of
	// falling back to private field names.
	if (dartCls->Name() == "MaterialColor" || dartCls->Name() == "MaterialAccentColor") {
		const auto fields = fieldValuesOf(obj, *dartCls, fieldsConstructorOfClassId);
		auto channel = [&](std::string_view name) -> std::optional<double> {
			for (const auto& [offset, field] : fields)
				if (const auto* sourceField = dartCls->SourceField(offset); sourceField != nullptr && sourceField->name == name
					&& field.constantText.starts_with("double ")) {
					try {
						return std::bit_cast<double>(std::stoull(field.constantText.substr(7), nullptr, 16));
					} catch (const std::exception&) {
						return std::nullopt;
					}
				}
			return std::nullopt;
		};
		auto alpha = channel("a");
		auto red = channel("r");
		auto green = channel("g");
		auto blue = channel("b");
		if ((!alpha || !red || !green || !blue) && dartCls->IsInternal()) {
			const auto base = (int32_t)dart::Instance::NextFieldOffset();
			const auto doubleAt = [&](int32_t offset) -> std::optional<double> {
				const auto field = fields.find(offset);
				if (field == fields.end())
					return std::nullopt;
				if (field->second.constantText.empty())
					return unboxedDoubleAt(offset);
				if (!field->second.constantText.starts_with("double "))
					return std::nullopt;
				try {
					return std::bit_cast<double>(std::stoull(field->second.constantText.substr(7), nullptr, 16));
				} catch (const std::exception&) {
					return std::nullopt;
				}
			};
			alpha = doubleAt(base);
			red = doubleAt(base + (int32_t)sizeof(uint64_t));
			green = doubleAt(base + 2 * (int32_t)sizeof(uint64_t));
			blue = doubleAt(base + 3 * (int32_t)sizeof(uint64_t));
		}
		if (alpha && red && green && blue && !fields.empty()) {
			const auto component = [](double value) { return std::clamp((int)std::lround(value * 255.0), 0, 255); };
			const uint32_t primary = (uint32_t(component(*alpha)) << 24) | (uint32_t(component(*red)) << 16) | (uint32_t(component(*green)) << 8) | uint32_t(component(*blue));
			const auto swatch = valueAt(fields.rbegin()->first);
			if (swatch)
				return std::format("{}({}, {})", className, primary, *swatch);
		}
	}
	// FontWeight is a dart:ui value class with a private constructor. Its public
	// constants are selected by the stored `value` field (w100..w900).
	if (dartCls->Name() == "FontWeight") {
		const auto fields = fieldValuesOf(obj, *dartCls, fieldsConstructorOfClassId);
		for (const auto& [offset, field] : fields)
			if (const auto* sourceField = dartCls->SourceField(offset); sourceField != nullptr && sourceField->name == "value")
				try {
					const auto value = std::stoi(field.constantText);
					if (value >= 100 && value <= 900 && value % 100 == 0)
						return std::format("{}.w{}", className, value);
				} catch (const std::exception&) {
				}
		if (dartCls->IsInternal()) {
			const auto value = fields.find((int32_t)dart::Instance::NextFieldOffset() + (int32_t)sizeof(uint64_t));
			if (value != fields.end())
				try {
					const auto weight = value->second.constantText.empty() ? std::optional<int64_t>(unboxedIntAt(value->first).value_or(-1))
						: std::optional<int64_t>(std::stoll(value->second.constantText));
					if (weight && *weight >= 100 && *weight <= 900 && *weight % 100 == 0)
						return std::format("{}.w{}", className, *weight);
				} catch (const std::exception&) {
				}
	}
	}
	if (const auto sourceCall = sourceConstructorCall(*dartCls, fieldValuesOf(obj, *dartCls, fieldsConstructorOfClassId), true)) {
		for (const auto& [name, offset, calculatedText] : sourceCall->arguments) {
			const auto value = calculatedText.empty() ? valueAt(offset) : calculatedText;
			if (!value)
				return std::nullopt;
			addArgument(name, *value);
		}
		if (const auto comment = sourceCall->UnknownArgumentsComment(); !comment.empty())
			arguments += (arguments.empty() ? "" : " ") + comment;
		return std::format("{}{}{}{}({})", className, typesText, sourceCall->constructorName.empty() ? "" : ".", sourceCall->constructorName, arguments);
	}
	// SDK and Flutter constants can have a fully described public constructor
	// even when no FieldsConstructor was retained for the class.  The source
	// call above is sufficient for those objects.  Keep the raw-field fallback
	// restricted to classes with a retained constructor record.
	if (constructor == fieldsConstructorOfClassId.end())
		return std::nullopt;
	for (int32_t offset = (int32_t)dart::Instance::NextFieldOffset(); offset < dartCls->Size(); offset += dart::kCompressedWordSize) {
		if (offset == dartCls->TypeArgumentsOffset())
			continue;
		const auto* ownField = dartCls->InstanceField(offset);
		const auto name = dartCls->FieldParameterName(offset);
		const auto value = valueAt(offset);
		if (dartCls->UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize))
			offset += (int32_t)sizeof(int64_t) - dart::kCompressedWordSize;
		if (value == "null")
			continue;
		if (!name || !value || (isOfApp && (ownField == nullptr || !isKnownOnlyFromConstants(ownField))))
			return std::nullopt;
		addArgument(*name, *value);
	}
	return std::format("{}({})", constructor->second.WithTypeArguments(className, typesText), arguments);
}

std::optional<std::string> constantText(const dart::Object& value, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed)
{
	const auto elementText = [&](const dart::Object& element) { return constantText(element, app, fieldsConstructorOfClassId, writers, consumed); };
	if (auto collection = ConstantCollection(value, *app.TypeDb(), DartTypeScope{ .className = [&](const DartClass& cls) { return writers.className(cls, consumed); } }, elementText))
		return collection;
	if (value.IsType())
		return typeLiteral(*app.TypeDb()->FindOrAdd(dart::Type::Cast(value).ptr()), writers.className, consumed);
	if (value.IsClosure()) {
		const auto closure = constantClosure(app, dart::Closure::Cast(value));
		const auto name = writers.tearOff ? writers.tearOff(&closure, consumed) : std::nullopt;
		return name ? std::optional(name->text.WithClosures({})) : std::nullopt;
	}
	if (!value.IsInstance() || (value.GetClassId() < dart::kNumPredefinedCids && value.GetClassId() != dart::kInstanceCid))
		return DartLiteral(value);
	auto* dartCls = app.GetClass(value.GetClassId());
	if (isEnumClass(*dartCls)) {
		const auto store = dart::IsolateGroup::Current()->object_store();
		const auto& name = dart::Object::Handle(dart::Instance::Cast(value).GetField(dart::Field::Handle(store->enum_name_field())));
		if (!name.IsString() || !Util::IsDartIdentifier(dartCls->Name()) || !Util::IsDartIdentifier(name.ToCString()))
			return std::nullopt;
		return writers.className(*dartCls, consumed) + "." + name.ToCString();
	}
	if (dartCls->Name() == "Symbol" && dartCls->Library().url == "dart:_internal")
		return symbolLiteral(dart::Instance::Cast(value), app.heap_base());
	return constantObjectCreation(dart::Instance::Cast(value), app, fieldsConstructorOfClassId, writers, consumed);
}

// Returns a class's FieldsConstructor, or nothing when the class needs none.
// It has a parameter for each field that a call passes, for each field that a lost const constructor set,
// and for each parameter of its superclass's FieldsConstructor, which it passes on.
std::optional<FieldsConstructorDeclaration> fieldsConstructorDeclaration(DartClass& dartCls, const ClassesWithFields& classes)
{
	auto* superclass = classes.DeclaredSuperclass(dartCls);
	const auto superConstructor = superclass != nullptr ? fieldsConstructorDeclaration(*superclass, classes) : std::nullopt;

	const auto& constructorCalls = classes.ConstructorCalls(dartCls);
	const bool passesFields = std::ranges::any_of(constructorCalls, [](const auto& call) { return !call.passedFields.empty(); });
	const bool lostConst = lostConstConstructor(dartCls);
	const bool superRequiresArguments = superConstructor && std::ranges::any_of(superConstructor->parameters, &FieldsConstructorDeclaration::Parameter::isRequired);
	// A class with only named constructors doesn't have the constructor without a name that a subclass calls.
	const bool isCalledBySubclass = classes.declaredSuperclasses.contains(&dartCls) && hasUnnamedFieldsConstructor(dartCls);
	if (!lostConst && !passesFields && !(hasConstructorFunction(dartCls) ? !constructorCalls.empty() || isCalledBySubclass : superRequiresArguments))
		return std::nullopt;

	std::set<int32_t> offsets;
	for (const auto& call : constructorCalls)
		offsets.insert(call.passedFields.begin(), call.passedFields.end());
	if (lostConst) {
		for (const auto* dartField : dartCls.Fields())
			if (isKnownOnlyFromConstants(dartField) || (dartCls.IsInternal() && !dartField->IsStatic() && dartCls.FieldParameterName((int32_t)dartField->Offset())))
				offsets.insert((int32_t)dartField->Offset());
		const auto droppedFieldOffsets = dartCls.DroppedFieldOffsets();
		offsets.insert(droppedFieldOffsets.begin(), droppedFieldOffsets.end());
	}
	FieldsConstructorDeclaration constructor{ lostConst && (superclass == nullptr || (superConstructor && superConstructor->isConst)),
		superConstructor && !hasUnnamedFieldsConstructor(*superclass) };
	const auto superParameters = superConstructor ? superConstructor->parameters : std::vector<FieldsConstructorDeclaration::Parameter>{};
	for (const auto offset : offsets) {
		const auto* dartField = dartCls.InstanceField(offset);
		const bool isDroppedField = dartCls.HoldsDroppedField(offset);
		const bool isRequired = dartField != nullptr ? !isNullableType(dartFieldType(*dartField, constructorCalls, classes.typeDb).text)
			: isDroppedField && !isNullableType(droppedFieldType(dartCls, offset, classes).text);
		const bool isOwnField = dartField != nullptr || isDroppedField;
		const auto name = dartCls.FieldParameterName(offset).value();
		const bool isSuperParameter = !isOwnField && std::ranges::find(superParameters, name, &FieldsConstructorDeclaration::Parameter::name) != superParameters.end();
		if (!isSuperParameter)
			constructor.parameters.push_back({ isOwnField ? "this." : "dynamic ", name, isRequired });
	}
	for (const auto& parameter : superParameters)
		constructor.parameters.push_back({ "super.", parameter.name, parameter.isRequired });
	return constructor;
}

}  // namespace

// Returns how the commented asm refers to a field:
// an instance field by its offset in the object, a static field by its offset in the static field table.
std::string dartFieldComment(const dart::Field& field)
{
	return field.is_static() ? std::format("offset: {:#x}", field.TargetOffset()) : std::format("field_{:x}", field.TargetOffset());
}

// Returns the type of a field known only from constant objects:
// the one that code uses an unboxed field as, or that of their values.
// Values of different types make it `double` or `num` when they are ints and doubles, and `dynamic` otherwise.
DartCode typeOfConstantValues(const DartField& dartField)
{
	if (const auto type = dartField.cls.TypeOfUnboxedField((int32_t)dartField.Offset()))
		return DartCode{ type == DartClass::UnboxedType::Double ? "double" : "int" };
	std::map<std::string, DartCode> types;
	for (auto* valueType : dartField.ValueTypes()) {
		auto type = dartTypeOfValue(*valueType->AsType());
		types.emplace(type.text, std::move(type));
	}
	// `num` comes from a zero, which fits an int and a double, so the other values decide.
	if (types.size() > 1)
		types.erase("num");
	// The bits of a small double look like those of an int.
	if (types.size() == 2 && types.contains("int") && types.contains("double"))
		types = { { "", DartCode{ dartField.cls.UnboxedFieldsBitmap().Get(dartField.Offset() / dart::kCompressedWordSize) ? "double" : "num" } } };
	if (types.size() != 1)
		return DartCode{ "dynamic" };
	auto type = types.begin()->second;
	if (dartField.cls.HasNullValue((int32_t)dartField.Offset()) && !isNullableType(type.text))
		type.text += "?";
	return type;
}

// Returns the FieldsConstructor of each class whose name is a Dart identifier, by class id.
std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructors(const std::vector<DartLibrary*>& libs)
{
	std::unordered_map<uint32_t, FieldsConstructor> constructors;
	for (const auto* dartLib : libs) {
		for (auto* dartCls : dartLib->classes)
			if (Util::IsDartIdentifier(dartCls->Name()))
				constructors.emplace(dartCls->Id(), FieldsConstructor{ dartCls, fieldsConstructorName(*dartCls) });
	}
	return constructors;
}

// Moves what constant objects of a class show of its inherited fields to the classes that declare those.
void moveInheritedFields(DartClass& dartCls, const ClassesWithFields& classes)
{
	const auto declaringClass = [&](int32_t offset) {
		auto* declaring = &dartCls;
		for (auto* superclass = classes.DeclaredSuperclass(dartCls); superclass != nullptr && offset < superclass->Size(); superclass = classes.DeclaredSuperclass(*superclass))
			declaring = superclass;
		return declaring;
	};
	std::erase_if(dartCls.Fields(), [&](const DartField* dartField) {
		auto* declaring = declaringClass((int32_t)dartField->Offset());
		if (!isKnownOnlyFromConstants(dartField) || declaring == &dartCls)
			return false;
		for (auto* valueType : dartField->ValueTypes())
			declaring->AddField(dartField->Offset(), valueType);
		return true;
	});
	for (const auto offset : dartCls.NullValueOffsets())
		declaringClass(offset)->AddNullValue(offset);
}

// Returns whether a class's FieldsConstructor is the constructor without a name that its subclasses call.
bool hasUnnamedFieldsConstructor(DartClass& dartCls)
{
	return fieldsConstructorName(dartCls) == dartCls.Name();
}

std::optional<Expression> ConstantExpression(const VarValue& constant, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed)
{
	if (constant.RawTypeId() == dart::kTypeCid) {
		const auto type = typeLiteral(static_cast<const VarType&>(constant).type, writers.className, consumed);
		// Dart reads the `<` of `List<int> as T` as a comparison.
		return type ? std::optional(Expression{ *type, type->ends_with('>') ? kAssignmentPrecedence : kPrefixPrecedence }) : std::nullopt;
	}
	const auto* instance = constant.RawTypeId() == dart::kInstanceCid ? &static_cast<const VarInstance&>(constant) : nullptr;
	const auto object = constant.Instance();
	if (object == dart::Instance::null())
		return std::nullopt;
	const auto text = constantText(dart::Instance::Handle(object), app, fieldsConstructorOfClassId, writers, consumed);
	const bool isEnumValue = instance != nullptr && !instance->enumValueName.empty();
	const bool isStaticApiConstant = text && (text->starts_with("FontWeight.w") || text->starts_with("FontWeight.normal") || text->starts_with("FontWeight.bold"));
	return text ? std::optional(Expression{ (isEnumValue || isStaticApiConstant || text->starts_with('#') ? "" : "const ") + *text, kPrimaryPrecedence, isEnumValue || isStaticApiConstant }) : std::nullopt;
}

std::vector<DartFunction*> generativeConstructors(DartClass& dartCls)
{
	std::vector<DartFunction*> constructors;
	std::ranges::copy_if(dartCls.Functions(), std::back_inserter(constructors),
		[](const DartFunction* dartFn) { return dartFn->Size() > 0 && isNamedAfterItsClass(*dartFn) && !dart::Function::Handle(dartFn->Ptr()).IsFactory(); });
	return constructors;
}

std::map<int32_t, std::string> fieldValuesOfAllConstructors(DartClass& dartCls, const std::vector<FieldsOfConstructor>& constructors, const ClassesWithFields& classes)
{
	// An object whose constructor was inlined can hold other values.
	if (constructors.empty() || classes.classesWithInlinedConstructor.contains(&dartCls))
		return {};
	std::vector<int32_t> offsetsAsDeclared;
	for (const auto* dartField : dartCls.Fields())
		if (!dartField->IsStatic())
			offsetsAsDeclared.push_back((int32_t)dartField->Offset());
	std::ranges::copy(dartCls.DroppedFieldOffsets(), std::back_inserter(offsetsAsDeclared));

	std::map<int32_t, std::string> valueOfField;
	auto lastInOrder = offsetsAsDeclared.begin();
	bool keepsOrder = constructors.size() == 1;
	for (const auto& fixedValue : constructors.front().fixedValues) {
		const auto isSetToSameValue = [&](const FieldsOfConstructor& constructor) {
			return std::ranges::any_of(constructor.fixedValues, [&](const FixedFieldValue& other) { return other.offset == fixedValue.offset && other.text == fixedValue.text; });
		};
		if (!std::ranges::all_of(constructors, isSetToSameValue))
			continue;
		if (fixedValue.dependsOnOrder) {
			const auto declared = std::find(lastInOrder, offsetsAsDeclared.end(), fixedValue.offset);
			keepsOrder &= declared != offsetsAsDeclared.end();
			if (!keepsOrder)
				continue;
			lastInOrder = declared;
		}
		valueOfField.emplace(fixedValue.offset, fixedValue.text);
	}
	for (const auto* dartField : dartCls.Fields()) {
		const auto offset = (int32_t)dartField->Offset();
		const bool isSet = std::ranges::any_of(constructors, [&](const FieldsOfConstructor& constructor) { return constructor.assignedOffsets.contains(offset); });
		if (!dartField->IsStatic() && dartField->IsFinal() && !dartField->IsLate() && !isSet && isNullableType(dartFieldType(*dartField, {}, classes.typeDb).text))
			valueOfField.emplace(offset, "null");
	}
	return valueOfField;
}

// Returns the declarations of a class's fields and of the FieldsConstructor it may need, but for an enum only those of its static fields.
std::vector<DartCode> dartFieldDeclarations(DartClass& dartCls, const std::vector<dart::FieldPtr>& initializedFields, const std::map<int32_t, std::string>& valueOfField, const ClassesWithFields& classes)
{
	const auto valueSuffix = [&](int32_t offset) { return valueOfField.contains(offset) ? " = " + valueOfField.at(offset) : ""; };
	const auto& constructorCalls = classes.ConstructorCalls(dartCls);
	const bool isEnum = isEnumClass(dartCls);
	std::vector<DartCode> declarations;
	for (auto dartField : dartCls.Fields()) {
		if (isEnum && !dartField->IsStatic())
			continue;
		// A field whose initializer is written is already declared by it.
		if (std::ranges::find(initializedFields, dartField->Ptr()) == initializedFields.end())
			if (const auto declaration = dartFieldDeclaration(*dartField, dartFieldType(*dartField, constructorCalls, classes.typeDb), dartField->IsStatic() ? "" : valueSuffix((int32_t)dartField->Offset())))
				declarations.push_back(*declaration);
	}
	for (auto dartField : dartCls.Fields()) {
		const bool hasGetter = classes.fieldAccessors.contains({ dartField, false });
		const bool hasSetter = classes.fieldAccessors.contains({ dartField, true });
		if (!hasGetter && !hasSetter)
			continue;
		const auto type = dartFieldType(*dartField, constructorCalls, classes.typeDb);
		const auto prefix = dartField->IsStatic() && !dartCls.IsTopClass() ? "static " : "";
		const auto name = dartField->NameInOtherLibraries();
		if (hasGetter) {
			declarations.push_back(DartCode{ "// Added because code outside this library reads this private field directly" });
			declarations.push_back(dartCodeOf(std::format("{}{} get {} => {};", prefix, type.text, name, dartField->Name()), { type }));
		}
		if (hasSetter) {
			declarations.push_back(DartCode{ "// Added because code outside this library sets this private field directly" });
			declarations.push_back(dartCodeOf(std::format("{}set {}({} value) => {} = value;", prefix, name, type.text, dartField->Name()), { type }));
		}
	}
	if (isEnum)
		return declarations;
	const bool fieldsAreFinal = lostConstConstructor(dartCls);
	for (const auto offset : dartCls.DroppedFieldOffsets()) {
		const auto type = droppedFieldType(dartCls, offset, classes);
		const auto fieldType = type.text.ends_with("?") || type.text == "dynamic" ? type.text : type.text + "?";
		declarations.push_back(DartCode{ std::format("{}{} field_{:x}{};", fieldsAreFinal ? "final " : "", fieldType, offset, valueSuffix(offset)) });
	}
	if (const auto constructor = fieldsConstructorDeclaration(dartCls, classes)) {
		std::string parameters;
		for (const auto& [prefix, name, isRequired] : constructor->parameters)
			parameters += std::format("{}{}{}{}", parameters.empty() ? "" : ", ", isRequired ? "required " : "", prefix, name);
		declarations.push_back(DartCode{ std::format("{}{}({}){};", constructor->isConst ? "const " : "", fieldsConstructorName(dartCls), parameters.empty() ? "" : "{" + parameters + "}",
			constructor->callsSuperFromFields ? " : super.fromFields()" : "") });
	}
	return declarations;
}

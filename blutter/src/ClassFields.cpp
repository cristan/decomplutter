#include "pch.h"
#include "ClassFields.h"
#include "DartClassHeader.h"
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

// Returns the public class that a private class is named after, such as `List` for `_GrowableList`, or null.
const DartClass* publicClassNamedIn(const DartClass& privateClass, const DartLibrary& library, bool isObfuscated)
{
	const DartClass* publicClass = nullptr;
	for (const auto* type : privateClass.TypesOfObjects())
		if (isNameableIn(library, *type, isObfuscated) && privateClass.Name().find(type->Name()) != std::string::npos
			&& (publicClass == nullptr || type->Name().size() > publicClass->Name().size()))
			publicClass = type;
	return publicClass;
}

struct DroppedFieldType {
	DartCode code;
	// Names the private class that `code` replaces with a public one.
	std::string comment;
};

DroppedFieldType droppedFieldType(const DartClass& dartCls, int32_t offset, const ClassesWithFields& classes)
{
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
		return { DartCode{ "dynamic" } };
	const auto& valueClass = **type;
	const std::string suffix = isNullable ? "?" : "";
	if (valueClass.Name().starts_with('_') && &valueClass.Library() != &dartCls.Library()) {
		const std::string comment = " // " + valueClass.Name();
		if (const auto* publicName = publicTypeNameOfClass(valueClass))
			return { DartCode{ *publicName + suffix }, comment };
		if (const auto* publicClass = publicClassNamedIn(valueClass, dartCls.Library(), classes.isObfuscated))
			return { DartCode{ publicClass->Name() + suffix, { publicClass } }, comment };
	}
	return { DartCode{ valueClass.Name() + suffix, { &valueClass } } };
}

// Returns a field's declaration, such as `late Offset _offset; // field_14` for LocalSend's _InitialSlideTransitionState.
// An instance field without a Field object is only known from the values the app's constant objects hold in it,
// so it is final, and named after its offset, like `final bool field_10;`.
// A static field without one is declared with its initial value, like `dynamic static_b34 = false; // offset: 0xb34` for obfuscated LocalSend.
// For now, returns nothing for fields of extensions, whose names, like LocalSend's `ContextRefExt._refCollection`, aren't Dart.
std::optional<DartCode> dartFieldDeclaration(const DartField& dartField, const DartCode& type, const std::string& valueSuffix)
{
	if (isKnownOnlyFromConstants(&dartField))
		return dartCodeOf(std::format("final {} field_{:x};", type.text, dartField.Offset()), { type });
	if (dartField.Ptr() == nullptr)
		return dartCodeOf(std::format("{} {} = {}; // offset: {:#x}", type.text, dartField.Name(), dartField.InitialValue(), dartField.Offset()), { type });
	if (!Util::IsDartIdentifier(dartField.Name()))
		return std::nullopt;
	const auto& field = dart::Field::Handle(dartField.Ptr());
	return dartCodeOf(std::format("{}{}{}{} {}{}; // {}", dartField.IsStatic() && !dartField.cls.IsTopClass() ? "static " : "", dartField.IsLate() ? "late " : "",
		dartField.IsFinal() ? "final " : "", type.text, dartField.Name(), valueSuffix, dartFieldComment(field)), { type });
}

struct FieldsConstructorDeclaration {
	struct Parameter {
		// The text before the name: `this.` or `super.`, or a type.
		std::string prefix;
		std::string name;
		bool isRequired;
		bool isPositional = false;
	};
	bool isConst;
	// Such as `super(child: field_c)`, or empty.
	std::string superCall;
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

// Returns the public constant that holds the object, or null when there is none or when a public const constructor creates the same object.
const SourceClass::PublicConstant* publicConstantFor(const dart::Instance& obj, const DartClass& dartCls, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId)
{
	if (dartCls.Source() == nullptr || dartCls.Source()->publicConstants.empty() || dartCls.NumTypeParameters() != 0)
		return nullptr;
	const auto constant = dartCls.Source()->publicConstants.find(sourceConstantText(obj, fieldsConstructorOfClassId));
	if (constant == dartCls.Source()->publicConstants.end() || constant->second.cls == nullptr)
		return nullptr;
	const auto sourceCall = dartCls.Name().starts_with('_') ? std::nullopt : sourceConstructorCall(dartCls, fieldValuesOf(obj, dartCls, fieldsConstructorOfClassId), true);
	return sourceCall && sourceCall->isExact ? nullptr : &constant->second;
}

// Returns a constructor call for a constant object.
// A const FieldsConstructor of an app class only takes own fields known only from constants.
std::optional<std::string> constantObjectCreation(const dart::Instance& obj, const DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const ConstantNameWriters& writers, Consumed& consumed)
{
	auto* dartCls = app.GetClass(obj.GetClassId());
	const auto constructor = fieldsConstructorOfClassId.find(dartCls->Id());
	const bool isOfApp = !dartCls->IsInternal();
	if (constructor == fieldsConstructorOfClassId.end() || isEnumClass(*dartCls) || (isOfApp && !lostConstConstructor(*dartCls)))
		return std::nullopt;
	const auto className = writers.className(*dartCls, consumed);
	std::string typesText;
	if (dartCls->NumTypeParameters() != 0) {
		const auto text = TypeArgumentsText(obj.GetTypeArguments(), dartCls->NumTypeParameters(), *app.TypeDb(), writers.className, consumed, dartCls->FirstTypeParameterIndex());
		if (!text)
			return std::nullopt;
		typesText = *text;
	}
	const auto valueAt = [&](int32_t offset) { return constantFieldText(obj, offset, app, fieldsConstructorOfClassId, writers, consumed); };
	std::string arguments;
	const auto addArgument = [&](const std::string& name, const std::string& value) { arguments += std::format("{}{}{}{}", arguments.empty() ? "" : ", ", name, name.empty() ? "" : ": ", value); };
	if (const auto sourceCall = sourceConstructorCall(*dartCls, fieldValuesOf(obj, *dartCls, fieldsConstructorOfClassId), true)) {
		for (const auto& [name, offset, calculatedText] : sourceCall->arguments) {
			const auto value = calculatedText.empty() ? valueAt(offset) : calculatedText;
			if (!value)
				return std::nullopt;
			addArgument(name, *value);
		}
		if (const auto comment = sourceCall->UnknownArgumentsComment(); !comment.empty())
			arguments += (arguments.empty() ? "" : " ") + comment;
		const auto* publicFactory = dartCls->PublicFactoryFor(sourceCall->constructorName);
		const auto& constructorName = publicFactory != nullptr && publicFactory->cls == dartCls ? publicFactory->name : sourceCall->constructorName;
		return std::format("{}{}{}{}({})", className, typesText, constructorName.empty() ? "" : ".", constructorName, arguments);
	}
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
	if (const auto* constant = publicConstantFor(dart::Instance::Cast(value), *dartCls, fieldsConstructorOfClassId))
		return writers.className(*constant->cls, consumed) + "." + constant->name;
	return constantObjectCreation(dart::Instance::Cast(value), app, fieldsConstructorOfClassId, writers, consumed);
}

bool callsNamedSuperConstructor(const ClassesWithFields::ConstructorCall& call)
{
	return call.superArguments && !call.superArguments->constructor->ConstructorName().empty();
}

const DartFunction* constructorTakingSuperArguments(const std::vector<ClassesWithFields::ConstructorCall>& constructorCalls)
{
	const auto call = std::ranges::find_if(constructorCalls, [](const auto& call) { return call.superArguments.has_value(); });
	return call != constructorCalls.end() ? call->superArguments->constructor : nullptr;
}

std::vector<FieldsConstructorDeclaration::Parameter> parametersForSuperArguments(const std::vector<ClassesWithFields::ConstructorCall>& constructorCalls)
{
	int positionalCount = 0;
	std::set<std::string> names;
	for (const auto& call : constructorCalls)
		if (call.superArguments) {
			positionalCount = std::max(positionalCount, call.superArguments->positionalCount);
			names.insert(call.superArguments->names.begin(), call.superArguments->names.end());
		}
	std::vector<FieldsConstructorDeclaration::Parameter> parameters;
	for (int i = 0; i < positionalCount; ++i)
		parameters.push_back({ "super.", std::format("arg{}", i), true, true });
	for (const auto& name : names)
		parameters.push_back({ "super.", name, std::ranges::all_of(constructorCalls, [&](const auto& call) { return call.superArguments && call.superArguments->names.contains(name); }) });
	return parameters;
}

std::string parametersText(const std::vector<FieldsConstructorDeclaration::Parameter>& parameters)
{
	std::string positional, named;
	for (const auto& [prefix, name, isRequired, isPositional] : parameters) {
		auto& text = isPositional ? positional : named;
		text += std::format("{}{}{}{}", text.empty() ? "" : ", ", isRequired && !isPositional ? "required " : "", prefix, name);
	}
	return positional + (positional.empty() || named.empty() ? "" : ", ") + (named.empty() ? "" : "{" + named + "}");
}

// Returns a class's FieldsConstructor, or nothing when the class needs none.
// It has a parameter for each field that a call passes, for each field that a lost const constructor set,
// and for each parameter of its superclass's FieldsConstructor, which it passes on.
std::optional<FieldsConstructorDeclaration> fieldsConstructorDeclaration(DartClass& dartCls, const ClassesWithFields& classes)
{
	auto* superclass = classes.DeclaredSuperclass(dartCls);
	const auto superConstructor = superclass != nullptr ? fieldsConstructorDeclaration(*superclass, classes) : std::nullopt;

	auto constructorCalls = classes.ConstructorCalls(dartCls);
	std::erase_if(constructorCalls, callsNamedSuperConstructor);
	const bool passesFields = std::ranges::any_of(constructorCalls, [](const auto& call) { return !call.passedFields.empty(); });
	const bool lostConst = lostConstConstructor(dartCls);
	const bool superRequiresArguments = superConstructor && std::ranges::any_of(superConstructor->parameters, &FieldsConstructorDeclaration::Parameter::isRequired);
	// A class with only named constructors doesn't have the constructor without a name that a subclass calls.
	const bool isCalledBySubclass = classes.declaredSuperclasses.contains(&dartCls) && hasUnnamedFieldsConstructor(dartCls);
	const auto* calledSuperConstructor = constructorTakingSuperArguments(constructorCalls);
	if (!lostConst && !passesFields && calledSuperConstructor == nullptr && !(hasConstructorFunction(dartCls) ? !constructorCalls.empty() || isCalledBySubclass : superRequiresArguments))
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
	const bool callsItDirectly = calledSuperConstructor != nullptr && (superclass == nullptr || superclass == &calledSuperConstructor->Class());
	FieldsConstructorDeclaration constructor{ lostConst && calledSuperConstructor == nullptr && (superclass == nullptr || (superConstructor && superConstructor->isConst)),
		!callsItDirectly && superConstructor && !hasUnnamedFieldsConstructor(*superclass) ? "super.fromFields()" : "" };
	const auto superParameters = callsItDirectly ? parametersForSuperArguments(constructorCalls)
		: superConstructor ? superConstructor->parameters : std::vector<FieldsConstructorDeclaration::Parameter>{};
	std::map<int32_t, std::string> dynamicParameters;
	for (const auto offset : offsets) {
		const auto* dartField = dartCls.InstanceField(offset);
		const bool isDroppedField = dartCls.HoldsDroppedField(offset);
		const bool isRequired = dartField != nullptr ? !isNullableType(dartFieldType(*dartField, constructorCalls, classes.typeDb).text)
			: isDroppedField && !isNullableType(droppedFieldType(dartCls, offset, classes).code.text);
		const bool isOwnField = dartField != nullptr || isDroppedField;
		const auto name = dartCls.FieldParameterName(offset).value();
		const bool isSuperParameter = !isOwnField && std::ranges::find(superParameters, name, &FieldsConstructorDeclaration::Parameter::name) != superParameters.end();
		if (!isSuperParameter)
			constructor.parameters.push_back({ isOwnField ? "this." : "dynamic ", name, isRequired });
		if (!isSuperParameter && !isOwnField)
			dynamicParameters.emplace(offset, name);
	}
	for (const auto& parameter : superParameters)
		constructor.parameters.push_back({ "super.", parameter.name, parameter.isRequired, parameter.isPositional });
	// A superclass that dart/ doesn't declare, such as one of Flutter.
	const auto writtenSuperclass = classes.superclassOfClass.find(&dartCls);
	if (superclass == nullptr && calledSuperConstructor == nullptr && writtenSuperclass != classes.superclassOfClass.end())
		if (const auto arguments = superArgumentsFromFields(*writtenSuperclass->second, dynamicParameters, constructor.isConst))
			constructor.superCall = "super(" + *arguments + ")";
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

bool isDeclaredFinal(DartClass& dartCls, int32_t offset)
{
	const auto* dartField = dartCls.InstanceField(offset);
	return dartField != nullptr ? dartField->IsFinal() || isKnownOnlyFromConstants(dartField) : lostConstConstructor(dartCls);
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
	if (constant.RawTypeId() == dart::kLibraryPrefixCid) {
		const auto& import = static_cast<const VarDeferredImport&>(constant).import;
		consumed.deferredImports.insert(import);
		return literal(import.prefix);
	}
	const auto* instance = constant.RawTypeId() == dart::kInstanceCid ? &static_cast<const VarInstance&>(constant) : nullptr;
	const auto object = constant.Instance();
	if (object == dart::Instance::null())
		return std::nullopt;
	const auto text = constantText(dart::Instance::Handle(object), app, fieldsConstructorOfClassId, writers, consumed);
	const bool isEnumValue = instance != nullptr && !instance->enumValueName.empty();
	const bool isPublicConstant = instance != nullptr && publicConstantFor(dart::Instance::Handle(object), *instance->cls, fieldsConstructorOfClassId) != nullptr;
	return text ? std::optional(Expression{ (isEnumValue || isPublicConstant || text->starts_with('#') ? "" : "const ") + *text, kPrimaryPrecedence, isEnumValue }) : std::nullopt;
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
std::vector<FieldDeclaration> dartFieldDeclarations(DartClass& dartCls, const std::vector<dart::FieldPtr>& initializedFields, const std::map<int32_t, std::string>& valueOfField, const ClassesWithFields& classes, std::set<int32_t>& nonNullableFields)
{
	const auto valueSuffix = [&](int32_t offset) { return valueOfField.contains(offset) ? " = " + valueOfField.at(offset) : ""; };
	const auto& constructorCalls = classes.ConstructorCalls(dartCls);
	const bool isEnum = isEnumClass(dartCls);
	std::vector<FieldDeclaration> declarations;
	const auto offsetOf = [](const DartField& field) { return field.IsStatic() ? std::nullopt : std::optional((int32_t)field.Offset()); };
	for (auto dartField : dartCls.Fields()) {
		if (isEnum && !dartField->IsStatic())
			continue;
		// A field whose initializer is written is already declared by it.
		if (std::ranges::find(initializedFields, dartField->Ptr()) == initializedFields.end())
			if (const auto declaration = dartFieldDeclaration(*dartField, dartFieldType(*dartField, constructorCalls, classes.typeDb), dartField->IsStatic() ? "" : valueSuffix((int32_t)dartField->Offset())))
				declarations.push_back({ *declaration, offsetOf(*dartField) });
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
			declarations.push_back({ DartCode{ "// Added because code outside this library reads this private field directly" }, offsetOf(*dartField) });
			declarations.push_back({ dartCodeOf(std::format("{}{} get {} => {};", prefix, type.text, name, dartField->Name()), { type }), offsetOf(*dartField) });
		}
		if (hasSetter) {
			declarations.push_back({ DartCode{ "// Added because code outside this library sets this private field directly" }, offsetOf(*dartField) });
			declarations.push_back({ dartCodeOf(std::format("{}set {}({} value) => {} = value;", prefix, name, type.text, dartField->Name()), { type }), offsetOf(*dartField) });
		}
	}
	if (isEnum)
		return declarations;
	const bool fieldsAreFinal = lostConstConstructor(dartCls);
	for (const auto offset : dartCls.DroppedFieldOffsets()) {
		const auto [type, comment] = droppedFieldType(dartCls, offset, classes);
		if (!isNullableType(type.text))
			nonNullableFields.insert(offset);
		declarations.push_back({ dartCodeOf(std::format("{}{} field_{:x}{};{}", fieldsAreFinal ? "final " : "", type.text, offset, valueSuffix(offset), comment), { type }), offset });
	}
	if (const auto constructor = fieldsConstructorDeclaration(dartCls, classes)) {
		declarations.push_back({ DartCode{ std::format("{}{}({}){};", constructor->isConst ? "const " : "", fieldsConstructorName(dartCls), parametersText(constructor->parameters),
			constructor->superCall.empty() ? "" : " : " + constructor->superCall) }, std::nullopt });
	}
	std::map<std::string, std::vector<ClassesWithFields::ConstructorCall>> callsOfNamedConstructor;
	for (const auto& call : constructorCalls | std::views::filter(callsNamedSuperConstructor))
		callsOfNamedConstructor[call.superArguments->constructor->ConstructorName()].push_back(call);
	for (const auto& [name, calls] : callsOfNamedConstructor)
		declarations.push_back({ DartCode{ std::format("{}.{}({}) : super.{}();", dartCls.Name(), name, parametersText(parametersForSuperArguments(calls)), name) }, std::nullopt });
	return declarations;
}

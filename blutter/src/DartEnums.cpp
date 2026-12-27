#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "DartApp.h"
#include "DartCode.h"
#include "DartEmitter.h"
#include "DartExpression.h"
#include <map>
#include <ranges>
#include <unordered_set>

class EnumConstantsVisitor : public dart::ObjectVisitor {
public:
	EnumConstantsVisitor(const std::unordered_set<intptr_t>& enumCids, std::unordered_map<intptr_t, std::vector<dart::InstancePtr>>& constants)
		: enumCids(enumCids), constants(constants) {}

	virtual void VisitObject(dart::ObjectPtr obj) {
		if (enumCids.contains(obj->GetClassId()))
			constants[obj->GetClassId()].push_back(dart::Instance::RawCast(obj));
	}

private:
	const std::unordered_set<intptr_t>& enumCids;
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>>& constants;
};

// Returns the constant objects of each enum class, by class id: its values, as far as the compiler kept them.
std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> DartDumper::enumConstants()
{
	std::unordered_set<intptr_t> enumCids;
	for (const auto dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class())
			enumCids.insert(dartCls->Id());
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> constants;
	dart::HeapIterationScope heapIteration(dart::Thread::Current());
	EnumConstantsVisitor visitor(enumCids, constants);
	heapIteration.IterateOldObjects(&visitor);
	return constants;
}

static int64_t enumIndex(const dart::Instance& enumValue)
{
	const auto& field = dart::Field::Handle(dart::IsolateGroup::Current()->object_store()->enum_index_field());
	return dart::Smi::Cast(dart::Object::Handle(enumValue.GetField(field))).Value();
}

static std::string enumName(const dart::Instance& enumValue)
{
	const auto& field = dart::Field::Handle(dart::IsolateGroup::Current()->object_store()->enum_name_field());
	return dart::String::Cast(dart::Object::Handle(enumValue.GetField(field))).ToCString();
}

std::unordered_map<intptr_t, std::map<int64_t, std::string>> DartDumper::enumValueNames()
{
	std::unordered_map<intptr_t, std::map<int64_t, std::string>> nameAtIndex;
	auto& instance = dart::Instance::Handle();
	for (const auto& [classId, constants] : enumConstants())
		for (const auto constant : constants) {
			instance = constant;
			nameAtIndex[classId].emplace(enumIndex(instance), enumName(instance));
		}
	return nameAtIndex;
}

DartCode DartDumper::enumFieldValue(const dart::Instance& enumValue, int32_t offset, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId)
{
	const DartTypeScope scope{ app.GetClass(enumValue.GetClassId()) };
	Consumed consumed;
	const auto text = constantFieldText(enumValue, offset, app, fieldsConstructorOfClassId, { [&](const DartClass& cls, Consumed& consumed) {
		consumed.namedClasses.insert(&cls);
		return scope.NameOf(cls);
	} }, consumed);
	if (text)
		return { *text, consumed.namedClasses };
	return { std::format("/* {} */", ObjectToString(dart::Object::Handle(constantFieldValue(enumValue, offset, app.heap_base())))) };
}

// Returns the declarations of an enum's values, and of its own fields and constructor if it has any.
std::vector<DartCode> DartDumper::enumDeclarations(const DartClass& dartCls, const std::vector<dart::InstancePtr>& constants, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId)
{
	std::map<int32_t, DartCode> typeOfField;
	for (const auto* dartField : dartCls.Fields())
		if (!dartField->IsStatic() && (int32_t)dartField->Offset() >= dartCls.Parent()->Size())
			typeOfField.emplace((int32_t)dartField->Offset(), typeOfConstantValues(*dartField));
	for (const auto offset : dartCls.DroppedFieldOffsets())
		typeOfField.emplace(offset, DartCode{ "dynamic" });

	std::map<int64_t, DartCode> valueAtIndex;
	auto& instance = dart::Instance::Handle();
	for (const auto constant : constants) {
		instance = constant;
		DartCode value{ enumName(instance) };
		std::string arguments;
		for (const auto offset : std::views::keys(typeOfField)) {
			const auto argument = enumFieldValue(instance, offset, fieldsConstructorOfClassId);
			arguments += (arguments.empty() ? "" : ", ") + argument.text;
			value.AddReferencesOf(argument);
		}
		if (!typeOfField.empty())
			value.text += "(" + arguments + ")";
		valueAtIndex.emplace(enumIndex(instance), std::move(value));
	}

	std::vector<DartCode> declarations;
	const auto lastIndex = valueAtIndex.empty() ? 0 : valueAtIndex.rbegin()->first;
	if ((int64_t)valueAtIndex.size() != lastIndex + 1)
		declarations.push_back({ "// The app lacks the values that are named after their index here. More may be missing after the last value." });
	for (int64_t index = 0; index <= lastIndex; index++) {
		const DartCode lostValue{ std::format("_value{}{}", index, typeOfField.empty() ? "" : std::format("({})", UnknownArguments)) };
		auto value = valueAtIndex.try_emplace(index, lostValue).first->second;
		value.text += index == lastIndex ? ";" : ",";
		declarations.push_back(std::move(value));
	}
	std::string parameters;
	for (const auto& [offset, type] : typeOfField) {
		declarations.push_back(dartCodeOf(std::format("final {} field_{:x};", type.text, offset), { type }));
		parameters += std::format("{}this.field_{:x}", parameters.empty() ? "" : ", ", offset);
	}
	if (!typeOfField.empty())
		declarations.push_back({ std::format("const {}({});", dartCls.Name(), parameters) });
	return declarations;
}

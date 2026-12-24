#include "pch.h"
#include "DartDumper.h"
#include "ClassFields.h"
#include "DartLiterals.h"
#include "DartApp.h"
#include <map>
#include <unordered_set>
#include <optional>

namespace {

// Returns the Dart literal of the value an object holds at a field's offset, when the value is an int, a string, a bool or null.
// For now, returns nothing for a string with a zero character, whose text ToCString() ends at that character,
// and for a string that encodeDartString can't encode.
std::optional<std::string> fieldValueLiteral(dart::InstancePtr instance, const DartField& dartField, uintptr_t heapBase)
{
	const auto address = reinterpret_cast<uintptr_t>(instance.untag()) + dartField.Offset();
	if (dartField.cls.UnboxedFieldsBitmap().Get(dartField.Offset() / dart::kCompressedWordSize)) {
		if (typeOfConstantValues(dartField).text != "int")
			return std::nullopt;
		return std::to_string(dart::LoadUnaligned(reinterpret_cast<int64_t*>(address)));
	}
	const auto slot = *reinterpret_cast<dart::CompressedObjectPtr*>(address);
	const auto& value = dart::Object::Handle(slot.IsHeapObject() ? slot.Decompress(heapBase) : slot.DecompressSmi());
	return DartLiteral(value);
}

}  // namespace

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

// Returns the lines of an enum's Dart source that come before its functions: its values, and its own fields and constructor if it has any.
// The values come from the enum's constant objects, such as `queue,` up to `finished;` for LocalSend's FileStatus.
// A value the compiler dropped before the last value it kept is named after its index, like `_value2`; one after it is left out.
// The enum's own fields are written with types that fit the values their constant objects hold, and a const constructor takes them,
// so each value passes what its constant object holds in them, like `zhTw("zh", null, "TW")`.
// For now, returns nothing for an enum with fields that has a value named after its index, and for an enum with a field value that fieldValueLiteral can't write.
std::optional<std::vector<std::string>> DartDumper::dartEnumLines(DartClass& dartCls, const std::vector<dart::InstancePtr>& constants)
{
	const auto store = dart::IsolateGroup::Current()->object_store();
	const auto& indexField = dart::Field::Handle(store->enum_index_field());
	const auto& nameField = dart::Field::Handle(store->enum_name_field());
	std::vector<DartField*> ownFields;
	for (const auto dartField : dartCls.Fields())
		if (!dartField->IsStatic() && dartField->Offset() != indexField.TargetOffset() && dartField->Offset() != nameField.TargetOffset())
			ownFields.push_back(dartField);
	std::ranges::sort(ownFields, {}, &DartField::Offset);

	std::map<int64_t, std::string> valueDeclarations;
	auto& instance = dart::Instance::Handle();
	for (const auto constant : constants) {
		instance = constant;
		const auto index = dart::Smi::Cast(dart::Object::Handle(instance.GetField(indexField))).Value();
		std::string declaration = dart::String::Cast(dart::Object::Handle(instance.GetField(nameField))).ToCString();
		std::string arguments;
		for (const auto dartField : ownFields) {
			const auto literal = fieldValueLiteral(constant, *dartField, app.heap_base());
			if (!literal)
				return std::nullopt;
			arguments += (arguments.empty() ? "" : ", ") + *literal;
		}
		if (!ownFields.empty())
			declaration += "(" + arguments + ")";
		valueDeclarations.emplace(index, declaration);
	}
	const auto lastIndex = valueDeclarations.rbegin()->first;
	if (!ownFields.empty() && valueDeclarations.size() != (size_t)lastIndex + 1)
		return std::nullopt;

	std::vector<std::string> lines;
	for (int64_t index = 0; index <= lastIndex; index++) {
		const auto it = valueDeclarations.find(index);
		lines.push_back((it != valueDeclarations.end() ? it->second : std::format("_value{}", index)) + (index == lastIndex ? ";" : ","));
	}
	std::string parameters;
	for (const auto dartField : ownFields) {
		lines.push_back(std::format("final {} field_{:x};", typeOfConstantValues(*dartField).text, dartField->Offset()));
		parameters += std::format("{}this.field_{:x}", parameters.empty() ? "" : ", ", dartField->Offset());
	}
	if (!ownFields.empty())
		lines.push_back(std::format("const {}({});", dartCls.Name(), parameters));
	return lines;
}

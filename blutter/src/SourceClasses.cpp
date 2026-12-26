#include "pch.h"
#include "SourceClasses.h"
#include "DartClass.h"
#include "DartEmitter.h"
#include "DartFunction.h"
#include "VarValue.h"
#include <algorithm>
#include <bit>
#include <format>
#include <fstream>
#include <limits>
#include <ranges>
#include <set>
#include <sstream>

namespace {

const std::string kNull = "null";
const std::string kArgumentPrefix = "argument ";

std::string constantText(double value) { return std::format("double {:016x}", std::bit_cast<uint64_t>(value)); }
std::string constantText(const std::string& value) { return value.find_first_of("\\$'\"\n\t") == std::string::npos ? "\"" + value + "\"" : ""; }

std::string joined(const std::vector<std::string>& parts) {
	std::string text;
	for (const auto& part : parts) {
		if (part.empty())
			return "";
		text += (text.empty() ? "" : ", ") + part;
	}
	return text;
}

// The highest superclass comes first, and Object is left out.
std::vector<const DartClass*> withSuperclasses(const DartClass& cls) {
	std::vector<const DartClass*> classes;
	for (const auto* layer = &cls; layer->Parent() != nullptr; layer = layer->Parent())
		classes.insert(classes.begin(), layer);
	return classes;
}

struct ConstructorFit {
	SourceConstructorCall call;
	int parametersWithValue = 0;
};

std::optional<ConstructorFit> fitOf(const SourceClass::Constructor& constructor, const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField) {
	const FieldValue null{ kNull, nullptr };
	ConstructorFit fit{ { constructor.name } };
	std::map<std::string, std::pair<int32_t, const FieldValue*>> fieldOfParameter;
	std::set<int32_t> explainedOffsets;
	size_t index = 0;
	for (const auto* layer : withSuperclasses(cls)) {
		if (layer->Source() == nullptr)
			return std::nullopt;
		const auto offsets = layer->OffsetsOfSourceFields();
		const auto layoutOffsets = offsets.empty() ? layer->DroppedFieldOffsets() : offsets;
		std::vector<std::optional<int32_t>> mappedOffsets;
		if (layoutOffsets.size() == layer->Source()->fields.size())
			mappedOffsets.assign(layoutOffsets.begin(), layoutOffsets.end());
		else if (layer->Source()->fields.size() == layoutOffsets.size() + 1) {
			int bestSkip = 0;
			int bestScore = std::numeric_limits<int>::min();
			for (size_t skip = 0; skip < layer->Source()->fields.size(); ++skip) {
				int score = 0;
				size_t offsetIndex = 0;
				for (size_t fieldIndex = 0; fieldIndex < layer->Source()->fields.size(); ++fieldIndex) {
					if (index + fieldIndex >= constructor.fieldValues.size()) {
						score -= 4;
						continue;
					}
					const auto& expected = constructor.fieldValues[index + fieldIndex];
					if (fieldIndex == skip) {
						if (expected.starts_with(kArgumentPrefix)) {
							const auto parameter = std::ranges::find(constructor.parameters, expected.substr(kArgumentPrefix.size()), &SourceClass::Parameter::name);
							if (parameter != constructor.parameters.end() && parameter->isRequired)
								score -= 2;
						}
						continue;
					}
					const auto found = valueOfField.find(layoutOffsets[offsetIndex++]);
					const auto& value = found != valueOfField.end() ? found->second : null;
					if (expected.starts_with(kArgumentPrefix)) {
						const auto parameter = std::ranges::find(constructor.parameters, expected.substr(kArgumentPrefix.size()), &SourceClass::Parameter::name);
						if (parameter != constructor.parameters.end() && !parameter->defaultValue.empty() && parameter->defaultValue == value.constantText)
							score += 3;
						else if (value.constantText != kNull)
							score += 1;
						else if (parameter != constructor.parameters.end() && parameter->isRequired)
							score -= 2;
					}
					else if (!expected.empty() && expected == value.constantText)
						score += 3;
				}
				if (score > bestScore) {
					bestScore = score;
					bestSkip = (int)skip;
				}
			}
			for (size_t fieldIndex = 0, offsetIndex = 0; fieldIndex < layer->Source()->fields.size(); ++fieldIndex)
				mappedOffsets.push_back(fieldIndex == (size_t)bestSkip ? std::nullopt : std::optional(layoutOffsets[offsetIndex++]));
			fit.call.isExact = false;
		}
		else {
			fit.call.isExact = false;
			for (const auto& field : layer->Source()->fields) {
				const auto found = std::ranges::find(layer->Fields(), field.name, &DartField::Name);
				mappedOffsets.push_back(found == layer->Fields().end() ? std::nullopt : std::optional((*found)->Offset()));
			}
		}
		for (size_t i = 0; i < layer->Source()->fields.size(); ++i, ++index) {
			if (index >= constructor.fieldValues.size())
				return std::nullopt;
			if (!mappedOffsets[i])
				continue;
			const auto offset = *mappedOffsets[i];
			const auto found = valueOfField.find(offset);
			const auto& value = found != valueOfField.end() ? found->second : null;
			if (value.constantText == kNull && layer->Source()->fields[i].alwaysHoldsObject)
				return std::nullopt;
			const auto& expected = constructor.fieldValues[index];
			const bool isFromParameter = expected.starts_with(kArgumentPrefix);
			if (isFromParameter ? fieldOfParameter.try_emplace(expected.substr(kArgumentPrefix.size()), offset, &value).first->second.second->Equals(value)
				: !expected.empty() && expected == value.constantText)
				explainedOffsets.insert(offset);
			else
				fit.call.isExact &= value.constantText != kNull;
		}
	}
	if (index != constructor.fieldValues.size() || explainedOffsets.empty())
		return std::nullopt;

	std::vector<SourceConstructorCall::Argument> omittedPositional;
	for (const auto& parameter : constructor.parameters) {
		const auto field = fieldOfParameter.find(parameter.name);
		if (field == fieldOfParameter.end()) {
			if (parameter.isRequired && !parameter.isNamed)
				return std::nullopt;
			fit.call.isExact &= !parameter.isRequired;
			continue;
		}
		const auto& [offset, value] = field->second;
		fit.parametersWithValue += value->constantText != kNull;
		const SourceConstructorCall::Argument argument{ parameter.isNamed ? parameter.name : "", offset };
		if (!parameter.isRequired && !parameter.defaultValue.empty() && value->constantText == parameter.defaultValue) {
			if (!parameter.isNamed)
				omittedPositional.push_back(argument);
			continue;
		}
		if (!parameter.isNamed)
			std::ranges::move(std::exchange(omittedPositional, {}), std::back_inserter(fit.call.arguments));
		fit.call.arguments.push_back(argument);
	}
	for (const auto& [offset, value] : valueOfField)
		if (!explainedOffsets.contains(offset) && value.constantText != kNull) {
			fit.call.isExact = false;
			fit.call.arguments.push_back({ std::format("field_{:x}", offset), offset });
		}
	return fit;
}

}  // namespace

std::map<std::pair<std::string, std::string>, SourceClass> readSourceClasses(const std::filesystem::path& path) {
	std::map<std::pair<std::string, std::string>, SourceClass> classes;
	SourceClass* cls = nullptr;
	SourceClass::Method* method = nullptr;
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		std::vector<std::string> parts;
		std::istringstream columns(line + "\t");
		for (std::string part; std::getline(columns, part, '\t');)
			parts.push_back(part);
		if (parts[0] == "class")
			cls = &classes[{ parts[1], parts[2] }];
		else if (parts[0] == "field")
			cls->fields.push_back({ parts[1], parts[2], !parts[3].empty(), parts[4], !parts[5].empty() });
		else if (parts[0] == "method")
method = &(cls->methods[parts[1]] = {
				!parts[3].empty(),
				parts.size() > 7 && parts[7] == "generic",
				!parts[4].empty(),
				parts[2],
				std::stoi(parts[5]),
				std::stoi(parts[6])
			});
		else if (parts[0] == "argument")
			method->parameters.push_back({ parts[1], parts[2], parts.size() > 3 && parts[3] == "named", parts.size() > 4 && parts[4] == "required" });
		else if (parts[0] == "type")
			cls->libraryOfType.emplace(parts[1], parts[2]);
		else if (parts[0] == "constructor")
			cls->constructors.push_back({ parts[1], parts[2] == "const", !parts[3].empty() });
		else if (parts[0] == "parameter")
			cls->constructors.back().parameters.push_back({ parts[1], parts[2] == "named", parts[3] == "required", parts[4] });
		else if (parts[0] == "value")
			cls->constructors.back().fieldValues.push_back(parts[1]);
	}
	return classes;
}

std::unordered_map<std::string, std::unordered_set<std::string>> readSourceNames(const std::filesystem::path& path) {
	std::unordered_map<std::string, std::unordered_set<std::string>> namesOfLibrary;
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		std::istringstream columns(line);
		std::string kind, library;
		if (std::getline(columns, kind, '\t') && kind == "names" && std::getline(columns, library, '\t'))
			for (std::string name; columns >> name;)
				namesOfLibrary[library].insert(name);
	}
	return namesOfLibrary;
}

std::map<int32_t, FieldValue> fieldValuesOf(const dart::Instance& instance, const DartClass& cls, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	std::map<int32_t, FieldValue> valueOfField;
	const auto address = dart::UntaggedObject::ToAddr(instance.ptr());
	for (int32_t offset = (int32_t)dart::Instance::NextFieldOffset(); offset < cls.Size(); offset += dart::kCompressedWordSize) {
		if (offset == cls.TypeArgumentsOffset())
			continue;
		if (cls.UnboxedFieldsBitmap().Get(offset / dart::kCompressedWordSize)) {
			const auto bits = dart::LoadUnaligned(reinterpret_cast<uint64_t*>(address + offset));
			const auto* field = cls.SourceField(offset);
			valueOfField.emplace(offset, FieldValue{ field == nullptr ? "" : field->type == "double" ? constantText(std::bit_cast<double>(bits)) : std::to_string((int64_t)bits), nullptr });
			offset += (int32_t)sizeof(int64_t) - dart::kCompressedWordSize;
			continue;
		}
		const auto slot = reinterpret_cast<dart::CompressedObjectPtr*>(address + offset);
		const auto& value = dart::Object::Handle(slot->IsHeapObject() ? slot->Decompress(dart::Thread::Current()->heap_base()) : slot->DecompressSmi());
		valueOfField.emplace(offset, FieldValue{ sourceConstantText(value, fieldsConstructorOfClassId), (const void*)(intptr_t)value.ptr() });
	}
	return valueOfField;
}

std::string sourceConstantText(const dart::Object& value, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	if (value.IsNull())
		return kNull;
	if (value.IsBool())
		return dart::Bool::Cast(value).value() ? "true" : "false";
	if (value.IsDouble())
		return constantText(dart::Double::Cast(value).value());
	if (value.IsString())
		return constantText(Util::Utf8(dart::String::Cast(value)));
	if (value.IsSmi() || value.IsMint())
		return value.ToCString();
	if (value.IsArray()) {
		std::vector<std::string> elements;
		const auto& array = dart::Array::Cast(value);
		for (intptr_t i = 0; i < array.Length(); i++)
			elements.push_back(sourceConstantText(dart::Object::Handle(array.At(i)), fieldsConstructorOfClassId));
		const auto text = joined(elements);
		return text.empty() && array.Length() != 0 ? "" : "[" + text + "]";
	}
	const auto constructor = value.IsInstance() ? fieldsConstructorOfClassId.find((uint32_t)value.GetClassId()) : fieldsConstructorOfClassId.end();
	if (constructor == fieldsConstructorOfClassId.end())
		return "";
	const auto& cls = *constructor->second.cls;
	if (dart::Class::Handle(cls.Ptr()).is_enum_class()) {
		const auto store = dart::IsolateGroup::Current()->object_store();
		const auto& name = dart::Object::Handle(dart::Instance::Cast(value).GetField(dart::Field::Handle(store->enum_name_field())));
		return name.IsString() ? cls.Name() + "." + name.ToCString() : "";
	}
	const auto layers = withSuperclasses(cls);
	if (std::ranges::any_of(layers, [](const DartClass* layer) { return layer->Source() == nullptr || layer->OffsetsOfSourceFields().size() != layer->Source()->fields.size(); }))
		return "";
	std::vector<std::string> values;
	for (const auto& fieldValue : std::views::values(fieldValuesOf(dart::Instance::Cast(value), cls, fieldsConstructorOfClassId)))
		values.push_back(fieldValue.constantText);
	const auto text = joined(values);
	return text.empty() && !values.empty() ? "" : cls.Name() + "(" + text + ")";
}

std::string sourceConstantText(const VarValue* value, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	if (value == nullptr)
		return "";
	switch (value->RawTypeId()) {
	case dart::kNullCid: return kNull;
	case dart::kBoolCid: return static_cast<const VarBoolean*>(value)->val ? "true" : "false";
	case dart::kIntegerCid: return std::to_string(static_cast<const VarInteger*>(value)->Value());
	case dart::kDoubleCid: return constantText(static_cast<const VarDouble*>(value)->val);
	case dart::kStringCid: return constantText(static_cast<const VarString*>(value)->str);
	case dart::kClosureCid: {
		const auto* closure = static_cast<const VarClosure*>(value);
		if (closure->declaration == nullptr || closure->typeArgumentCount != 0)
			return "";
		const auto& owner = closure->declaration->Class();
		return "function " + (owner.IsTopClass() ? "" : owner.Name() + ".") + closure->declaration->Name();
	}
	case dart::kInstanceCid: {
		const auto* instance = static_cast<const VarInstance*>(value);
		return !instance->enumValueName.empty() ? instance->cls->Name() + "." + instance->enumValueName
			: sourceConstantText(dart::Instance::Handle(instance->instance), fieldsConstructorOfClassId);
	}
	}
	return "";
}

std::optional<SourceConstructorCall> sourceConstructorCall(const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField, bool isConstant) {
	if (cls.Source() == nullptr)
		return std::nullopt;
	std::optional<ConstructorFit> best;
	const auto simplicity = [](const ConstructorFit& fit) { return std::pair{ fit.parametersWithValue, fit.call.arguments.size() }; };
	for (const auto& constructor : cls.Source()->constructors) {
		if (isConstant && !constructor.isConst)
			continue;
		auto fit = fitOf(constructor, cls, valueOfField);
		if (!fit || (!fit->call.isExact && (!constructor.name.empty() || constructor.hasOnlySomeParameters)))
			continue;
		if (!best || (fit->call.isExact && !best->call.isExact) || (fit->call.isExact == best->call.isExact && simplicity(*fit) < simplicity(*best)))
			best = std::move(fit);
	}
	return best ? std::optional(std::move(best->call)) : std::nullopt;
}

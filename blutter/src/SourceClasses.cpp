#include "pch.h"
#include "SourceClasses.h"
#include "DartClass.h"
#include "DartEmitter.h"
#include "DartFunction.h"
#include "VarValue.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <fstream>
#include <ranges>
#include <set>
#include <sstream>

namespace {

const std::string kNull = "null";
const std::string kArgumentPrefix = "argument ";
const std::string kBitsPrefix = "bits ";
const std::string kDoublePrefix = "double ";

std::string constantText(double value) { return std::format("{}{:016x}", kDoublePrefix, std::bit_cast<uint64_t>(value)); }
std::string constantText(const std::string& value) { return value.find_first_of("\\$'\"\n\t") == std::string::npos ? "\"" + value + "\"" : ""; }

std::string joinedIfNoneEmpty(const std::vector<std::string>& parts) {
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

// A field that holds `(argument >> shift & mask) / divisor`.
struct FieldFromBits {
	int32_t offset;
	std::string fieldText;
	std::string parameter;
	int shift = 0;
	int64_t mask = 0;
	int64_t divisor = 0;

	FieldFromBits(int32_t offset, const std::string& fieldText, const std::string& expected) : offset(offset), fieldText(fieldText) {
		std::istringstream(expected.substr(kBitsPrefix.size())) >> parameter >> shift >> mask >> divisor;
	}

	int64_t BitsOfArgument() const {
		const auto fieldValue = std::bit_cast<double>(std::stoull(fieldText.substr(kDoublePrefix.size()), nullptr, 16));
		return (std::llround(fieldValue * divisor) & mask) << shift;
	}
	bool Fits(int64_t argument) const { return constantText((double)(argument >> shift & mask) / divisor) == fieldText; }
};

struct KnownArgument {
	int32_t offset;
	FieldValue value;
	std::string calculatedText;
};

// Returns nothing when a field isn't a known double, or when no ints give the fields their values.
std::optional<std::map<std::string, KnownArgument>> argumentsFromBits(const std::vector<FieldFromBits>& fields) {
	std::map<std::string, int64_t> ints;
	for (const auto& field : fields) {
		if (!field.fieldText.starts_with(kDoublePrefix))
			return std::nullopt;
		ints[field.parameter] |= field.BitsOfArgument();
	}
	std::map<std::string, KnownArgument> arguments;
	for (const auto& field : fields) {
		const auto argument = ints.at(field.parameter);
		if (!field.Fits(argument))
			return std::nullopt;
		arguments.try_emplace(field.parameter, KnownArgument{ field.offset, { std::to_string(argument), nullptr }, std::format("{:#x}", argument) });
	}
	return arguments;
}

struct MatchedFields {
	std::map<std::string, KnownArgument> argumentOfParameter;
	bool hasCalculatedArgument = false;
	// The offsets of fields that aren't null and whose value the constructor doesn't explain.
	std::vector<int32_t> unexplainedOffsets;
	// The parameters of fields that are only set later, or that have no known offset, such as those that the compiler dropped.
	std::set<std::string> parametersOfFieldsWithoutValue;
	// The parameters whose argument may be written as `field_c: value`.
	std::set<std::string> parametersInUnexplainedFields;
	bool isExact = true;
};

// Whether a field that is never null has no known value, because a constructor that the app kept sets it.
bool lacksValueOfFieldWithObject(const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField) {
	const auto& offsets = cls.OffsetsOfSourceFields();
	for (size_t i = 0; i < offsets.size(); ++i)
		if (cls.Source()->fields[i].alwaysHoldsObject && offsets[i] && !valueOfField.contains(*offsets[i]))
			return true;
	return false;
}

// Returns nothing when the constructor doesn't fit the class or explains none of the values.
std::optional<MatchedFields> matchFields(const SourceClass::Constructor& constructor, const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField) {
	const FieldValue null{ kNull, nullptr };
	const bool isFieldSetByKeptConstructor = std::ranges::any_of(withSuperclasses(cls), [&](const DartClass* layer) { return lacksValueOfFieldWithObject(*layer, valueOfField); });
	MatchedFields matched;
	std::vector<FieldFromBits> fieldsFromBits;
	std::set<int32_t> explainedOffsets;
	size_t index = 0;
	for (const auto* layer : withSuperclasses(cls)) {
		if (layer->Source() == nullptr)
			return std::nullopt;
		const auto offsets = layer->OffsetsOfSourceFields();
		for (size_t i = 0; i < layer->Source()->fields.size(); ++i, ++index) {
			if (index >= constructor.fieldValues.size())
				return std::nullopt;
			const auto& expected = constructor.fieldValues[index];
			const bool isFromParameter = expected.starts_with(kArgumentPrefix);
			const auto found = offsets[i] ? valueOfField.find(*offsets[i]) : valueOfField.end();
			const bool isSetLater = found != valueOfField.end() && found->second.isSetLater;
			if (!offsets[i] || isSetLater || (found == valueOfField.end() && isFieldSetByKeptConstructor)) {
				if ((!offsets[i] || isSetLater) && isFromParameter) {
					const auto parameter = expected.substr(kArgumentPrefix.size());
					matched.parametersOfFieldsWithoutValue.insert(parameter);
					const auto mayBeArgument = [&](const auto& offsetAndValue) {
						return !offsetAndValue.second.isSetLater && offsetAndValue.second.constantText != kNull && layer->MayBeUnfoundSourceField(offsetAndValue.first, layer->Source()->fields[i]);
					};
					if (!offsets[i] && std::ranges::any_of(valueOfField, mayBeArgument))
						matched.parametersInUnexplainedFields.insert(parameter);
				}
				matched.isExact = false;
				continue;
			}
			const auto offset = *offsets[i];
			const auto& value = found != valueOfField.end() ? found->second : null;
			if (value.constantText == kNull && layer->Source()->fields[i].alwaysHoldsObject)
				return std::nullopt;
			if (expected.starts_with(kBitsPrefix)) {
				fieldsFromBits.emplace_back(offset, value.constantText, expected);
				explainedOffsets.insert(offset);
				continue;
			}
			if (isFromParameter ? matched.argumentOfParameter.try_emplace(expected.substr(kArgumentPrefix.size()), KnownArgument{ offset, value }).first->second.value.Equals(value)
				: !expected.empty() && expected == value.constantText)
				explainedOffsets.insert(offset);
			else
				matched.isExact &= value.constantText != kNull;
		}
	}
	if (index != constructor.fieldValues.size() || explainedOffsets.empty())
		return std::nullopt;
	const auto calculatedArguments = argumentsFromBits(fieldsFromBits);
	if (!calculatedArguments)
		return std::nullopt;
	matched.hasCalculatedArgument = !calculatedArguments->empty();
	for (const auto& argument : *calculatedArguments)
		matched.isExact &= matched.argumentOfParameter.insert(argument).second;
	for (const auto& [offset, value] : valueOfField)
		if (!explainedOffsets.contains(offset) && !value.isSetLater && value.constantText != kNull)
			matched.unexplainedOffsets.push_back(offset);
	matched.isExact &= matched.unexplainedOffsets.empty();
	return matched;
}

struct ConstructorFit {
	SourceConstructorCall call;
	int parametersWithValue = 0;
};

std::optional<ConstructorFit> fitOf(const SourceClass::Constructor& constructor, const DartClass& cls, const std::map<int32_t, FieldValue>& valueOfField) {
	const auto matched = matchFields(constructor, cls, valueOfField);
	if (!matched)
		return std::nullopt;
	ConstructorFit fit{ { .constructorName = constructor.name, .isExact = matched->isExact } };
	std::vector<SourceConstructorCall::Argument> omittedPositional;
	bool isPositionKnown = true;
	for (const auto& parameter : constructor.parameters) {
		const auto known = matched->argumentOfParameter.find(parameter.name);
		if (known == matched->argumentOfParameter.end()) {
			if (parameter.isRequired && !parameter.isNamed && !matched->parametersOfFieldsWithoutValue.contains(parameter.name))
				return std::nullopt;
			if (parameter.isRequired && !matched->parametersInUnexplainedFields.contains(parameter.name))
				fit.call.unknownRequiredArguments.push_back(parameter.name);
			fit.call.isExact &= !parameter.isRequired;
			isPositionKnown &= parameter.isNamed;
			continue;
		}
		const auto& [offset, value, calculatedText] = known->second;
		fit.parametersWithValue += value.constantText != kNull;
		const SourceConstructorCall::Argument argument{ parameter.isNamed || !isPositionKnown ? parameter.name : "", offset, calculatedText };
		if (!parameter.isRequired && !parameter.defaultValue.empty() && value.constantText == parameter.defaultValue) {
			if (!parameter.isNamed)
				omittedPositional.push_back(argument);
			continue;
		}
		if (!parameter.isNamed)
			std::ranges::move(std::exchange(omittedPositional, {}), std::back_inserter(fit.call.arguments));
		fit.call.arguments.push_back(argument);
	}
	// A field without an explanation can hold bits that are missing from a calculated argument.
	if (matched->hasCalculatedArgument && !fit.call.isExact)
		return std::nullopt;
	for (const auto offset : matched->unexplainedOffsets)
		fit.call.arguments.push_back({ std::format("field_{:x}", offset), offset });
	return fit;
}

}  // namespace

bool SourceClass::Variable::MayHoldObjectOf(const DartClass& valueClass) const {
	if (valueClass.Id() == dart::kNullCid)
		return !alwaysHoldsObject;
	if (holdsFunction)
		return valueClass.Id() == dart::kClosureCid;
	return !isOfMissingClass && (cls == nullptr || valueClass.IsSubtypeOf(*cls));
}

bool SourceClass::Variable::MayHoldValueOf(const DartClass& type) const {
	return type.ConcreteSubtypes().empty() || std::ranges::any_of(type.ConcreteSubtypes(), [&](const DartClass* subtype) { return MayHoldObjectOf(*subtype); });
}

bool isDoubleInSource(const std::string& type) {
	return type == "double" || type == "double?";
}

std::map<std::pair<std::string, std::string>, SourceClass> readSourceClasses(const std::filesystem::path& path) {
	std::map<std::pair<std::string, std::string>, SourceClass> classes;
	SourceClass* cls = nullptr;
	SourceClass::Method* method = nullptr;
	using enum SourceClass::InstanceMember::ResultType;
	const std::map<std::string, SourceClass::InstanceMember::ResultType> resultTypes{ { "bool", Bool }, { "maybe bool", MayBeBool }, { "", NotBool } };
	std::ifstream file(path);
	for (std::string line; std::getline(file, line);) {
		std::vector<std::string> parts;
		std::istringstream columns(line + "\t");
		for (std::string part; std::getline(columns, part, '\t');)
			parts.push_back(part);
		if (parts[0] == "class")
			cls = &classes[{ parts[1], parts[2] }];
		else if (parts[0] == "field")
			cls->fields.push_back({ parts[1], parts[2], !parts[3].empty(), !parts[4].empty() });
		else if (parts[0] == "member")
			cls->instanceMembers.push_back({ parts[1], !parts[2].empty(), !parts[3].empty(), parts[4], parts[5] == "none", parts[5] == "throws", resultTypes.at(parts[6]) });
		else if (parts[0] == "supertype")
			cls->supertypes.emplace_back(parts[1], parts[2]);
		else if (parts[0] == "layer")
			cls->layers.emplace_back(parts[1], parts[2]);
		else if (parts[0] == "getter")
			cls->getterOfField[parts[1]] = { parts[2], !parts[3].empty() };
		else if (parts[0] == "getter with fallback")
			cls->getterWithFallbackOfField[parts[1]] = { parts[2], false, parts[3] };
		else if (parts[0] == "not null getter")
			cls->notNullGetterOfField[parts[1]] = { parts[2], false };
		else if (parts[0] == "method")
			method = &(cls->methods[parts[1]] = { parts[3] == "static", parts[3] == "abstract", !parts[4].empty(), parts[2], std::stoi(parts[5]), std::stoi(parts[6]) });
		else if (parts[0] == "public")
			cls->publicMembers[parts[1]] = { parts[2], parts[3], !parts[4].empty(), std::stoi(parts[5]) };
		else if (parts[0] == "public factory")
			cls->publicFactories[parts[1]] = { parts[2], parts[3], parts[4] };
		else if (parts[0] == "public constant")
			cls->publicConstants[parts[1]] = { parts[2], parts[3] };
		else if (parts[0] == "argument") {
			std::istringstream fields(parts[8]);
			method->parameters.push_back({ { parts[1], parts[2], !parts[3].empty(), !parts[4].empty() }, !parts[5].empty(), parts[6], parts[7],
				parts[8] != "unknown" ? std::optional(std::set<std::string>(std::istream_iterator<std::string>(fields), {})) : std::nullopt });
		}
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
			const auto type = cls.TypeOfUnboxedField(offset);
			valueOfField.emplace(offset, FieldValue{ !type ? "" : type == DartClass::UnboxedType::Double ? constantText(std::bit_cast<double>(bits)) : std::to_string((int64_t)bits), nullptr });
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
		const auto text = joinedIfNoneEmpty(elements);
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
	if (std::ranges::any_of(layers, [](const DartClass* layer) { return layer->Source() == nullptr || std::ranges::count(layer->OffsetsOfSourceFields(), std::optional<int32_t>{}) != 0; }))
		return "";
	std::vector<std::string> values;
	for (const auto& fieldValue : std::views::values(fieldValuesOf(dart::Instance::Cast(value), cls, fieldsConstructorOfClassId)))
		values.push_back(fieldValue.constantText);
	const auto text = joinedIfNoneEmpty(values);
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
		if (closure->typeArgumentCount != 0)
			return "";
		// The compiler can merge the function with another one that has the same code.
		if (closure->declaration == nullptr)
			return closure->topLevelName.empty() ? "" : "function " + closure->topLevelName;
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

std::string SourceConstructorCall::UnknownArgumentsComment() const {
	return unknownRequiredArguments.empty() ? "" : "/* unknown arguments: " + joinedIfNoneEmpty(unknownRequiredArguments) + " */";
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

std::optional<std::string> superArgumentsFromFields(const DartClass& superclass, const std::map<int32_t, std::string>& valueOfField, bool isConst) {
	if (superclass.Source() == nullptr)
		return std::nullopt;
	const auto& constructors = superclass.Source()->constructors;
	const auto constructor = std::ranges::find_if(constructors, [](const auto& candidate) { return candidate.name.empty(); });
	if (constructor == constructors.end() || (isConst && !constructor->isConst))
		return std::nullopt;
	std::map<std::string, std::string> valueOfParameter;
	size_t index = 0;
	for (const auto* layer : withSuperclasses(superclass)) {
		if (layer->Source() == nullptr)
			return std::nullopt;
		for (const auto offset : layer->OffsetsOfSourceFields()) {
			if (index >= constructor->fieldValues.size())
				return std::nullopt;
			const auto& expected = constructor->fieldValues[index++];
			if (offset && expected.starts_with(kArgumentPrefix) && valueOfField.contains(*offset))
				valueOfParameter.try_emplace(expected.substr(kArgumentPrefix.size()), valueOfField.at(*offset));
		}
	}
	std::string arguments;
	bool isPositionKnown = true;
	for (const auto& parameter : constructor->parameters) {
		const auto value = valueOfParameter.find(parameter.name);
		const bool isPassed = value != valueOfParameter.end() && (parameter.isNamed || isPositionKnown);
		if (parameter.isRequired && !isPassed)
			return std::nullopt;
		isPositionKnown &= parameter.isNamed || isPassed;
		if (isPassed)
			arguments += (arguments.empty() ? "" : ", ") + (parameter.isNamed ? parameter.name + ": " : "") + value->second;
	}
	return arguments.empty() ? std::nullopt : std::optional(arguments);
}

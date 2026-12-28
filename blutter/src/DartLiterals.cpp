#include "pch.h"
#include "DartLiterals.h"
#include "CodeAnalyzer.h"
#include "DartClass.h"
#include "DartTypes.h"
#include "DartFunction.h"
#include "FunctionInstructions.h"
#include "Util.h"
#include "il.h"
#include <array>
#include <charconv>
#include <cmath>
#include <format>

namespace {

std::optional<std::string> constantRecord(const dart::Record& record, const std::function<std::optional<std::string>(const dart::Object&)>& fieldText) {
	std::vector<DartText> fields;
	for (intptr_t i = 0; i < record.num_fields(); i++) {
		const auto value = fieldText(dart::Object::Handle(record.FieldAt(i)));
		if (!value)
			return std::nullopt;
		fields.push_back(*value);
	}
	return RecordText(RecordFieldNames(record.shape()), fields).String();
}

}  // namespace

ReturnValueRender RenderParam(const AnalyzedFnData& analyzed, int index) {
	const auto& params = analyzed.params;
	if (const auto name = analyzed.OwnNameOfParam(index))
		return { *name, true, ReturnValueKind::Param };
	if (analyzed.dartFn.HasFunctionObject() && params.isNamedParam && index >= params.numFixedParam && index < params.NumParam())
		return { params.ArgName(index), false, ReturnValueKind::Unwritable };
	return { .text = params.ArgName(index), .grounded = true, .kind = ReturnValueKind::Param, .argNumber = params.ArgNumber(index) };
}

std::string renderDartDouble(double val) {
	if (std::isnan(val))
		return "double.nan";
	if (std::isinf(val))
		return val < 0 ? "-double.infinity" : "double.infinity";
	// Dart's toString writes an exponent for the same numbers.
	const bool hasExponent = val != 0 && (std::abs(val) < 1e-6 || std::abs(val) >= 1e21);
	std::array<char, 32> digits;
	const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), val, hasExponent ? std::chars_format::scientific : std::chars_format::fixed).ptr;
	const std::string text(digits.data(), end);
	return hasExponent || text.find('.') != std::string::npos ? text : text + ".0";
}

std::string bitMaskText(int64_t mask) {
	return mask > -10 && mask < 10 ? std::to_string(mask) : std::format("{:#x}", mask);
}

std::string encodeDartString(const std::string& bytes) {
	std::string out = "\"";
	for (unsigned char ch : bytes) {
		switch (ch) {
		case '\\': out += "\\\\"; break;
		case '"':  out += "\\\""; break;
		case '$':  out += "\\$"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (ch < 0x20 || ch == 0x7f)
				out += std::format("\\x{:02x}", ch);
			else
				out += (char)ch;   // printable ASCII, or a UTF-8 byte
		}
	}
	out += "\"";
	return out;
}

std::optional<std::string> DartLiteral(const dart::Object& value) {
	if (value.IsNull())
		return "null";
	if (value.IsInteger())
		return value.ToCString();
	if (value.IsBool())
		return dart::Bool::Cast(value).value() ? "true" : "false";
	if (value.IsDouble())
		return renderDartDouble(dart::Double::Cast(value).value());
	if (!value.IsString())
		return std::nullopt;
	return encodeDartString(Util::Utf8(dart::String::Cast(value)));
}

std::vector<std::string> RecordFieldNames(dart::RecordShape shape) {
	const auto& names = dart::Array::Handle(shape.GetFieldNames(dart::Thread::Current()));
	const intptr_t positionalCount = shape.num_fields() - names.Length();
	std::vector<std::string> fieldNames;
	for (intptr_t i = 0; i < shape.num_fields(); ++i)
		fieldNames.push_back(i < positionalCount ? std::format("${}", i + 1) : Util::Utf8(dart::String::Handle(dart::String::RawCast(names.At(i - positionalCount)))));
	return fieldNames;
}

DartText RecordText(const std::vector<std::string>& fieldNames, const std::vector<DartText>& fields) {
	DartText text;
	for (size_t i = 0; i < fields.size(); ++i) {
		const bool isPositional = fieldNames[i] == std::format("${}", i + 1);
		text += (i > 0 ? ", " : "") + (isPositional ? "" : fieldNames[i] + ": ") + fields[i];
	}
	return "(" + text + (fields.size() == 1 ? ",)" : ")");
}

std::optional<std::string> ConstantCollection(const dart::Object& collection, DartTypeDb& typeDb, const DartTypeScope& scope, const std::function<std::optional<std::string>(const dart::Object&)>& elementText) {
	if (collection.IsRecord())
		return constantRecord(dart::Record::Cast(collection), elementText);
	std::vector<dart::ObjectPtr> keys, values;
	auto typeArguments = dart::TypeArguments::null();
	switch (collection.GetClassId()) {
	case dart::kImmutableArrayCid: {
		const auto& array = dart::Array::Cast(collection);
		typeArguments = array.GetTypeArguments();
		for (intptr_t i = 0; i < array.Length(); i++)
			values.push_back(array.At(i));
		break;
	}
	case dart::kConstMapCid: {
		const auto& map = dart::Map::Cast(collection);
		typeArguments = map.GetTypeArguments();
		for (dart::Map::Iterator iterator(map); iterator.MoveNext(); ) {
			keys.push_back(iterator.CurrentKey());
			values.push_back(iterator.CurrentValue());
		}
		break;
	}
	case dart::kConstSetCid: {
		const auto& set = dart::Set::Cast(collection);
		typeArguments = set.GetTypeArguments();
		for (dart::Set::Iterator iterator(set); iterator.MoveNext(); )
			values.push_back(iterator.CurrentKey());
		break;
	}
	}
	if (typeArguments == dart::TypeArguments::null())
		return std::nullopt;
	const auto typesText = typeDb.FindOrAdd(typeArguments)->ToDartSyntax(scope);
	if (!typesText)
		return std::nullopt;
	std::string elements;
	for (size_t i = 0; i < values.size(); i++) {
		const auto key = keys.empty() ? "" : elementText(dart::Object::Handle(keys[i]));
		const auto value = elementText(dart::Object::Handle(values[i]));
		if (!key || !value)
			return std::nullopt;
		elements += (i == 0 ? "" : ", ") + *key + (keys.empty() ? "" : ": ") + *value;
	}
	const bool isList = collection.GetClassId() == dart::kImmutableArrayCid;
	return *typesText + (isList ? "[" : "{") + elements + (isList ? "]" : "}");
}

ReturnValueRender RenderConstant(VarValue* value) {
	if (!value || !value->HasValue())
		return { "", false, ReturnValueKind::Unwritable };
	switch (value->RawTypeId()) {
	case dart::kNullCid:
		return { "null", true, ReturnValueKind::Literal };   // VarNull renders "Null"
	case dart::kBoolCid:
		return { value->ToString(), true, ReturnValueKind::Literal, true };
	case dart::kIntegerCid:
		// A NativeInt is an immediate the code loads. A function returning an unboxed int loads the int itself,
		// and one returning a boxed int loads its tagged form, twice its value, so the immediate alone doesn't give the int.
		if (static_cast<VarInteger*>(value)->intTypeId == VarValue::NativeInt)
			return { "", false, ReturnValueKind::Unwritable };
		return { value->ToString(), true, ReturnValueKind::Literal };
	case dart::kDoubleCid:
		return { renderDartDouble(static_cast<VarDouble*>(value)->val), true, ReturnValueKind::Double };
	case dart::kStringCid:
		return { encodeDartString(static_cast<VarString*>(value)->str), true, ReturnValueKind::StringLiteral };
	default:
		return { "", false, ReturnValueKind::Unwritable };
	}
}

ReturnValueRender RenderReturnValue(const FunctionInstructions& code, SsaValue* returnValue) {
	if (returnValue->kind == SsaValue::Param)
		return RenderParam(code.AnalyzedData(), returnValue->paramIndex);
	ILInstr* il = code.DefinitionOf(returnValue);
	if (il == nullptr)
		return { "", false, ReturnValueKind::Unwritable };   // Clobbered, LiveIn or an unresolved Phi
	if (il->Kind() == ILInstr::LoadValue)
		return RenderConstant(static_cast<LoadValueInstr*>(il)->GetValue().Value());
	return { "", false, ReturnValueKind::Unwritable };   // a field read, cast, array load or arithmetic value
}

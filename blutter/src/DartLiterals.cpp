#include "pch.h"
#include "DartLiterals.h"
#include "CodeAnalyzer.h"
#include "DartClass.h"
#include "DartTypes.h"
#include "FunctionInstructions.h"
#include "Util.h"
#include "il.h"
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace {

// Dart source is UTF-8 and dart::String::ToCString() already hands back UTF-8, so a valid multi-byte
// sequence reproduces its code units when passed through verbatim. A malformed sequence has no
// certain code units; false then gates the string to the fallback.
bool isValidUtf8(const std::string& bytes) {
	size_t i = 0;
	const size_t size = bytes.size();
	while (i < size) {
		const unsigned char lead = bytes[i];
		if (lead < 0x80) {
			++i;
			continue;
		}
		int length;
		uint32_t codepoint, lowest;
		if ((lead & 0xE0) == 0xC0) { length = 2; codepoint = lead & 0x1F; lowest = 0x80; }
		else if ((lead & 0xF0) == 0xE0) { length = 3; codepoint = lead & 0x0F; lowest = 0x800; }
		else if ((lead & 0xF8) == 0xF0) { length = 4; codepoint = lead & 0x07; lowest = 0x10000; }
		else return false;
		if (i + length > size)
			return false;
		for (int k = 1; k < length; ++k) {
			const unsigned char cont = bytes[i + k];
			if ((cont & 0xC0) != 0x80)
				return false;
			codepoint = (codepoint << 6) | (cont & 0x3F);
		}
		if (codepoint < lowest || codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF))
			return false;
		i += length;
	}
	return true;
}

}  // namespace

ReturnValueRender RenderParam(FnParams& params, bool isRecovered, int index) {
	if (const auto name = params.OwnName(index, isRecovered))
		return { *name, true, ReturnValueKind::Param };
	if (!isRecovered && params.isNamedParam && index >= params.numFixedParam && index < params.NumParam())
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

bool encodeDartString(const std::string& bytes, std::string& out) {
	if (!isValidUtf8(bytes))
		return false;
	out = "\"";
	for (unsigned char ch : bytes) {
		switch (ch) {
		case '\\': out += "\\\\"; break;
		case '"':  out += "\\\""; break;
		case '$':  out += "\\$"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (ch < 0x20 || ch == 0x7f) {
				char esc[8];
				std::snprintf(esc, sizeof(esc), "\\x%02x", ch);
				out += esc;
			}
			else
				out += (char)ch;   // printable ASCII, or a verified UTF-8 byte
		}
	}
	out += "\"";
	return true;
}

std::optional<std::string> DartLiteral(const dart::Object& value) {
	if (value.IsNull())
		return "null";
	if (value.IsInteger())
		return value.ToCString();
	if (value.IsBool())
		return dart::Bool::Cast(value).value() ? "true" : "false";
	if (!value.IsString())
		return std::nullopt;
	const auto& text = dart::String::Cast(value);
	for (intptr_t i = 0; i < text.Length(); i++)
		if (text.CharAt(i) == 0)
			return std::nullopt;
	std::string literal;
	if (!encodeDartString(text.ToCString(), literal))
		return std::nullopt;
	return literal;
}

std::optional<DartCode> ConstantCollection(const dart::Object& collection, DartTypeDb& typeDb, const std::function<std::optional<std::string>(const dart::Object&)>& elementText) {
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
	const auto* types = typeDb.FindOrAdd(typeArguments);
	const auto typesText = types->ToDartSyntax(DartTypeScope{});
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
	return DartCode{ *typesText + (isList ? "[" : "{") + elements + (isList ? "]" : "}"), types->NamedClasses() };
}

ReturnValueRender RenderConstant(VarValue* value) {
	if (!value || !value->HasValue())
		return { "", false, ReturnValueKind::Unwritable };
	switch (value->RawTypeId()) {
	case dart::kNullCid:
		return { "null", true, ReturnValueKind::Literal };   // VarNull renders "Null"
	case dart::kBoolCid:
		return { value->ToString(), true, ReturnValueKind::Literal, {}, true };
	case dart::kIntegerCid:
		// A NativeInt is an immediate the code loads. A function returning an unboxed int loads the int itself,
		// and one returning a boxed int loads its tagged form, twice its value, so the immediate alone doesn't give the int.
		if (static_cast<VarInteger*>(value)->intTypeId == VarValue::NativeInt)
			return { "", false, ReturnValueKind::Unwritable };
		return { value->ToString(), true, ReturnValueKind::Literal };
	case dart::kDoubleCid:
		return { renderDartDouble(static_cast<VarDouble*>(value)->val), true, ReturnValueKind::Double };
	case dart::kInstanceCid: {
		auto* instance = static_cast<VarInstance*>(value);
		const bool isDartEnumValue = !instance->enumValueName.empty() && Util::IsDartIdentifier(instance->cls->Name())
			&& Util::IsDartIdentifier(instance->enumValueName);
		return isDartEnumValue ? ReturnValueRender{ value->ToString(), true, ReturnValueKind::Literal, { instance->cls }, true }
			: ReturnValueRender{ "", false, ReturnValueKind::Unwritable };
	}
	case dart::kStringCid: {
		auto* str = static_cast<VarString*>(value);
		std::string text;
		const bool grounded = !str->truncated && encodeDartString(str->str, text);
		return { grounded ? std::move(text) : std::string(), grounded, ReturnValueKind::StringLiteral };
	}
	default:
		return { "", false, ReturnValueKind::Unwritable };
	}
}

ReturnValueRender RenderReturnValue(const FunctionInstructions& code, FnParams& params, bool isRecovered, SsaValue* returnValue) {
	if (returnValue->kind == SsaValue::Param)
		return RenderParam(params, isRecovered, returnValue->paramIndex);
	ILInstr* il = code.DefinitionOf(returnValue);
	if (il == nullptr)
		return { "", false, ReturnValueKind::Unwritable };   // Clobbered, LiveIn or an unresolved Phi
	if (il->Kind() == ILInstr::LoadValue)
		return RenderConstant(static_cast<LoadValueInstr*>(il)->GetValue().Value());
	return { "", false, ReturnValueKind::Unwritable };   // a field read, cast, array load or arithmetic value
}

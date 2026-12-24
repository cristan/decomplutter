#include "pch.h"
#include "DartLiterals.h"
#include "CodeAnalyzer.h"
#include "DartClass.h"
#include "FunctionInstructions.h"
#include "Util.h"
#include "il.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

// Returns how Dart names the parameter at index, ungrounded for a named parameter whose name isn't known.
ReturnValueRender renderParam(FnParams& params, bool isRecovered, int index) {
	if (index >= 0 && index < params.NumParam() && !(isRecovered && index < params.numFixedParam)) {
		const auto& name = params[index].name;
		if (!name.empty() && name != "_")
			return { name, true, ReturnValueKind::Param };
		if (!isRecovered && params.isNamedParam && index >= params.numFixedParam)
			return { params.ArgName(index), false, ReturnValueKind::Unwritable };
	}
	return { .text = params.ArgName(index), .grounded = true, .kind = ReturnValueKind::Param, .argNumber = params.ArgNumber(index) };
}

}  // namespace

std::string renderDartDouble(double val, bool& grounded) {
	grounded = true;
	if (std::isnan(val))
		return "double.nan";
	if (std::isinf(val))
		return val < 0 ? "-double.infinity" : "double.infinity";
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.17g", val);
	std::string text(buf);
	if (text.find_first_of(".eE") == std::string::npos)
		text += ".0";
	const double back = std::strtod(text.c_str(), nullptr);
	if (std::memcmp(&back, &val, sizeof(double)) != 0)
		grounded = false;
	return text;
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
		return std::to_string(dart::Integer::Cast(value).Value());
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
	case dart::kDoubleCid: {
		bool grounded;
		std::string text = renderDartDouble(static_cast<VarDouble*>(value)->val, grounded);
		return { grounded ? std::move(text) : std::string(), grounded, ReturnValueKind::Double };
	}
	case dart::kInstanceCid: {
		auto* instance = static_cast<VarInstance*>(value);
		const bool isDartEnumValue = !instance->enumValueName.empty() && Util::IsDartIdentifier(instance->cls->Name())
			&& Util::IsDartIdentifier(instance->enumValueName);
		return isDartEnumValue ? ReturnValueRender{ value->ToString(), true, ReturnValueKind::Literal, { instance->cls }, true }
			: ReturnValueRender{ "", false, ReturnValueKind::Unwritable };
	}
	case VarValue::DartConstant: {
		auto* constant = static_cast<VarConstant*>(value);
		return { constant->text, true, ReturnValueKind::Literal, constant->namedClasses };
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
		return renderParam(params, isRecovered, returnValue->paramIndex);
	ILInstr* il = code.DefinitionOf(returnValue);
	if (il == nullptr)
		return { "", false, ReturnValueKind::Unwritable };   // Clobbered, LiveIn or an unresolved Phi
	if (il->Kind() == ILInstr::LoadValue)
		return RenderConstant(static_cast<LoadValueInstr*>(il)->GetValue().Value());
	return { "", false, ReturnValueKind::Unwritable };   // a field read, cast, array load or arithmetic value
}

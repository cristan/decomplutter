#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"

namespace {

// The app passes an array of an interpolation's parts to `_interpolate`, or its only part to `_interpolateSingle`.
class StringInterpolation : public Operation {
public:
	StringInterpolation(SsaValue* string, const std::set<uint64_t>& instructionAddrs, uint64_t callAddr, std::vector<FilledArray::Element> parts)
		: Operation(instructionAddrs, callAddr, string, "text"), parts(std::move(parts)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		DartText text;
		for (const auto& part : parts) {
			const auto partText = ElementText(part, writeValue, consumed);
			if (!partText)
				return std::nullopt;
			const bool isStringLiteral = part.render.grounded && part.render.kind == ReturnValueKind::StringLiteral;
			text += isStringLiteral ? part.render.text.substr(1, part.render.text.size() - 2) : "${" + *partText + "}";
		}
		return DartCall{ .text = "\"" + text + "\"", .createdType = "String" };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto& part : parts)
			if (part.value != nullptr)
				values.push_back(part.value);
		return values;
	}

private:
	std::vector<FilledArray::Element> parts;
};

}  // namespace

std::unique_ptr<Operation> FindStringInterpolation(const FunctionInstructions& code, FnParams& params, bool isRecovered, CallInstr* call) {
	if (IsCallTo(call, kInterpolateSingle)) {
		const auto& storeOfArgument = code.Reaching().stackArgumentAtCall;
		const auto store = storeOfArgument.find({ call->Start(), 0 });
		if (store == storeOfArgument.end())
			return nullptr;
		const uint64_t storeAddr = store->second.first;
		const A64::Register reg = A64::Register::Value{ store->second.second };
		SsaValue* part = code.ValueReadAt(storeAddr, reg);
		if (part == nullptr)
			return nullptr;
		return std::make_unique<StringInterpolation>(code.ResultOfCallAt(call->Start()), std::set{ storeAddr, call->Start() }, call->Start(),
			std::vector{ FilledArray::Element{ storeAddr, reg, part, RenderReturnValue(code.All(), code.Reaching(), params, isRecovered, part) } });
	}
	auto array = IsCallTo(call, kInterpolate) ? FilledArrayPassedTo(code.All(), code.Reaching(), params, isRecovered, call) : std::nullopt;
	if (!array)
		return nullptr;
	array->instructionAddrs.insert(call->Start());
	return std::make_unique<StringInterpolation>(code.ResultOfCallAt(call->Start()), array->instructionAddrs, call->Start(), std::move(array->elements));
}

#include "pch.h"
#include "CreatedClosureExpression.h"
#include "DartClass.h"
#include "DartFunction.h"
#include "DartNames.h"
#include "DartSignature.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "TypeArguments.h"
#include "Util.h"
#include "il.h"

namespace {

// Returns an empty text when the closure needs no comment, and nothing when the type arguments can't be written.
std::optional<DartText> classTypeArgumentsComment(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names, FunctionValues& values, ILInstr* closureAllocation, Consumed& consumed) {
	const auto* store = code.StoreOfClassTypeArguments(closureAllocation);
	if (store == nullptr)
		return DartText();
	consumed.instructions.insert(store->Start());
	const auto& cls = const_cast<DartFnBase*>(code.FunctionOfClosure(closureAllocation)->fn)->AsFunction()->Class();
	const auto* value = code.ValueReadAt(store->Start(), store->valReg);
	const auto* load = value != nullptr ? code.FieldLoadOf(value) : nullptr;
	if (SsaValue* object = load != nullptr ? code.ValueReadAt(load->Start(), load->objReg) : nullptr) {
		consumed.instructions.insert(load->Start());
		if (values.IsThis(object) && values.ThisClass() == &cls)
			return DartText();
		if (const auto objectText = values.ObjectValue(object, consumed))
			return " /* of " + cls.Name() + ", with the type arguments of " + objectText->text + " */";
	}
	const PassedTypeArguments typeArguments(code, contexts, { (uint64_t)store->Start(), store->valReg }, cls.FirstTypeParameterIndex(), cls.NumTypeParameters());
	Consumed namesConsumed;
	std::optional<DartText> types = typeArguments.Names(names.WriterOfClassNames(), namesConsumed);
	if (types)
		consumed.merge(namesConsumed);
	else
		types = typeArguments.Origin(values.ObjectValueWriter(), names.WriterOfClassNames(), consumed);
	return types ? std::optional(" /* of " + cls.Name() + *types + " */") : std::nullopt;
}

std::optional<Expression> tearOff(const FunctionInstructions& code, FunctionValues& values, ILInstr* allocation, const DartFunction& method, Consumed& consumed) {
	const A64::Register receiverReg{ dart::AllocateClosureABI::kContextReg };
	auto receiver = Util::IsDartIdentifier(method.Name()) ? values.ObjectAt(allocation->Start(), receiverReg, consumed) : std::nullopt;
	if (!receiver)
		return std::nullopt;
	if (values.HoldsThis(allocation->Start(), receiverReg) && values.ThisClass()->HasOwnVersionOf(method))
		receiver = literal("super");
	consumed.instructions.insert(allocation->Start());
	if (const auto* store = code.StoreOfClassTypeArguments(allocation)) {
		consumed.instructions.insert(store->Start());
		const auto* typeArguments = code.ValueReadAt(store->Start(), store->valReg);
		if (const auto* load = typeArguments != nullptr ? code.FieldLoadOf(typeArguments) : nullptr)
			consumed.instructions.insert(load->Start());
	}
	const auto classComment = !code.Function().HasFunctionObject() ? " /* " + nameWithClass(method) + " */" : values.OverriddenMethodComment(code.ValueReadAt(allocation->Start(), receiverReg), method);
	return Expression{ operandText(*receiver, kPrimaryPrecedence) + "." + method.Name() + classComment, kPrimaryPrecedence };
}

}  // namespace

std::optional<Expression> CreatedClosureExpression(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, FunctionValues& values, const SsaValue* value, Consumed& consumed) {
	ILInstr* allocation = code.DefinitionOf(value);
	if (allocation == nullptr || !allocatesClosure(allocation) || value != code.ResultOfCallAt(allocation->Start()))
		return std::nullopt;
	if (const auto* method = code.MethodTornOffBy(allocation))
		return tearOff(code, values, allocation, *method, consumed);
	const auto closure = code.ClosureCreatedBy(allocation);
	if (!closure || !nameOfClosure.contains(*closure))
		return std::nullopt;
	if (code.CapturesContext(allocation)) {
		if (const_cast<DartFnBase*>(closure->closure)->AsFunction()->GetAnalyzedData() == nullptr || !contexts.IsContext(code.ValueReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg })))
			return std::nullopt;
		consumed.capturingClosures.insert(*closure);
	}
	consumed.instructions.insert(allocation->Start());
	Consumed typesConsumed;
	const auto typeArguments = classTypeArgumentsComment(code, contexts, names, values, allocation, typesConsumed);
	if (!typeArguments)
		return Expression{ *closure, kPrimaryPrecedence };
	consumed.merge(typesConsumed);
	return Expression{ *closure + *typeArguments, kPrimaryPrecedence };
}

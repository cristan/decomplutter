#include "pch.h"
#include "CreatedClosureExpression.h"
#include "ClosureLayout.h"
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

// Returns where the function passes a new closure the type arguments of the class around the closure, or nothing when it doesn't.
std::optional<RegisterRead> readOfClassTypeArguments(const FunctionInstructions& code, ILInstr* closureAllocation) {
	const auto& closure = dart::Function::Handle(const_cast<DartFnBase*>(code.FunctionOfClosure(closureAllocation)->fn)->AsFunction()->Ptr());
	if (closure.HasInstantiatedSignature(dart::kCurrentClass))
		return std::nullopt;
#if defined(BLUTTER_DART_SINGLE_SNAPSHOT) || defined(NO_REGISTER_ARGUMENTS)
	for (const auto& il : code.InstructionsIn(code.BlockOf(closureAllocation->Start())))
		if (const auto* store = code.InstructionOfKindAt<StoreFieldInstr>(il->Start(), ILInstr::StoreField);
			store != nullptr && (int32_t)store->offset + dart::kHeapObjectTag == ClassTypeArgumentsOffset(closure) && code.ValueReadAt(store->Start(), store->objReg) == code.ResultOfCallAt(closureAllocation->Start()))
			return RegisterRead{ (uint64_t)store->Start(), store->valReg };
	return std::nullopt;
#else
	return RegisterRead{ (uint64_t)closureAllocation->Start(), A64::Register{ dart::AllocateClosureABI::kInstantiatorTypeArgsReg } };
#endif
}

// Consumes the instructions that pass the type arguments, and returns the object they are loaded from, or null.
SsaValue* objectWithTypeArguments(const FunctionInstructions& code, const RegisterRead& typeArguments, Consumed& consumed) {
	consumed.instructions.insert(typeArguments.addr);
	const auto* value = code.ValueOf(typeArguments);
	const auto* load = value != nullptr ? code.FieldLoadOf(value) : nullptr;
	if (load == nullptr)
		return nullptr;
	consumed.instructions.insert(load->Start());
	return code.ValueReadAt(load->Start(), load->objReg);
}

// A factory constructor gets the type arguments of its class as a parameter.
// Only factory constructors keep them in a context.
bool areTypeArgumentsOfFactory(const FunctionInstructions& code, FunctionContexts& contexts, const RegisterRead& typeArguments, SsaValue* loadedFrom) {
	const auto* value = code.ValueOf(typeArguments);
	return contexts.IsContext(loadedFrom) || (value != nullptr && value->kind == SsaValue::Param && code.Params().implicitParamName == "typeArguments");
}

// Returns an empty text when the closure needs no comment.
DartText classTypeArgumentsComment(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names, FunctionValues& values, ILInstr* closureAllocation, Consumed& consumed) {
	const auto read = readOfClassTypeArguments(code, closureAllocation);
	if (!read)
		return "";
	const auto& cls = const_cast<DartFnBase*>(code.FunctionOfClosure(closureAllocation)->fn)->AsFunction()->Class();
	Consumed objectConsumed;
	SsaValue* object = objectWithTypeArguments(code, *read, objectConsumed);
	const bool isOwnObject = contexts.IsThis(object) && contexts.ThisClass() == &cls;
	if (isOwnObject || (&code.Function().Class() == &cls && areTypeArgumentsOfFactory(code, contexts, *read, object))) {
		consumed.merge(objectConsumed);
		return "";
	}
	if (const auto objectText = object != nullptr ? values.ObjectValue(object, objectConsumed) : std::nullopt) {
		consumed.merge(objectConsumed);
		return " /* of " + cls.Name() + ", with the type arguments of " + objectText->text + " */";
	}
	const PassedTypeArguments typeArguments(code, contexts, *read, cls.FirstTypeParameterIndex(), cls.NumTypeParameters());
	Consumed typesConsumed;
	std::optional<DartText> types = typeArguments.Names(names.WriterOfClassNames(), typesConsumed);
	if (!types) {
		typesConsumed = {};
		types = typeArguments.Origin(values.ObjectValueWriter(), names.WriterOfClassNames(), typesConsumed);
	}
	if (!types)
		return " /* of " + cls.Name() + " with unknown type arguments */";
	consumed.merge(typesConsumed);
	consumed.instructions.insert(read->addr);
	return " /* of " + cls.Name() + *types + " */";
}

std::optional<Expression> tearOff(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names, FunctionValues& values, ILInstr* allocation, const DartFunction& method, Consumed& consumed) {
	const A64::Register receiverReg{ dart::AllocateClosureABI::kContextReg };
	auto receiver = Util::IsDartIdentifier(method.Name()) ? values.ObjectAt(allocation->Start(), receiverReg, consumed) : std::nullopt;
	if (!receiver)
		return std::nullopt;
	if (contexts.IsThis(code.ValueReadAt(allocation->Start(), receiverReg)) && contexts.ThisClass()->HasOwnVersionOf(method))
		receiver = literal("super");
	consumed.instructions.insert(allocation->Start());
	if (const auto typeArguments = readOfClassTypeArguments(code, allocation))
		objectWithTypeArguments(code, *typeArguments, consumed);
	const auto classComment = !code.Function().HasFunctionObject() ? " /* " + nameWithClass(method) + " */" : values.OverriddenMethodComment(code.ValueReadAt(allocation->Start(), receiverReg), method);
	return Expression{ operandText(*receiver, kPrimaryPrecedence) + "." + names.FunctionName(method, consumed) + classComment, kPrimaryPrecedence };
}

}  // namespace

std::optional<Expression> CreatedClosureExpression(const FunctionInstructions& code, FunctionContexts& contexts, const DartNames& names,
	const std::map<CreatedClosure, std::string>& nameOfClosure, FunctionValues& values, const SsaValue* value, Consumed& consumed) {
	ILInstr* allocation = code.DefinitionOf(value);
	if (allocation == nullptr || !allocatesClosure(allocation) || value != code.ResultOfCallAt(allocation->Start()))
		return std::nullopt;
	if (const auto* method = code.MethodTornOffBy(allocation))
		return tearOff(code, contexts, names, values, allocation, *method, consumed);
	const auto closure = code.ClosureCreatedBy(allocation);
	if (!closure || !nameOfClosure.contains(*closure))
		return std::nullopt;
	if (code.CapturesContext(allocation)) {
		if (const_cast<DartFnBase*>(closure->closure)->AsFunction()->GetAnalyzedData() == nullptr || !contexts.IsContext(code.ValueReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg })))
			return std::nullopt;
		consumed.capturingClosures.insert(*closure);
	}
	consumed.instructions.insert(allocation->Start());
	return Expression{ *closure + classTypeArgumentsComment(code, contexts, names, values, allocation, consumed), kPrimaryPrecedence };
}

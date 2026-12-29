#include "pch.h"
#include "StoreWriter.h"
#include "DartApp.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartNames.h"
#include "FieldStore.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "FunctionValues.h"
#include "LateFinalAssignment.h"
#include "Ssa.h"
#include "ValueTypes.h"

namespace {

// The bits of 0.0 are those of the int 0.
bool storesZeroDouble(intptr_t listClassId, A64::Register valReg) {
	return valReg == A64::Register::ZR && (listClassId == dart::kTypedDataFloat32ArrayCid || listClassId == dart::kTypedDataFloat64ArrayCid);
}

}  // namespace

std::optional<DartText> StoreWriter::ArrayStore(StoreArrayElementInstr* store, Consumed& consumed) {
	const auto element = values.ArrayElement(store->Start(), store->arrReg, store->idx, store->arrayOp, consumed);
	const auto value = element ? storedValue(store->Start(), store->valReg, consumed) : std::nullopt;
	return value ? std::optional(element->text + " = " + *value) : std::nullopt;
}

std::optional<DartText> StoreWriter::CreatedListStore(StoreArrayElementInstr* store, Consumed& consumed) {
	const auto* list = code.ValueReadAt(store->Start(), store->arrReg);
	const auto cid = list != nullptr ? code.ClassIdOfCreatedList(list) : dart::kIllegalCid;
	if (cid == dart::kIllegalCid || store->arrayOp.arrType == ArrayOp::Unknown || store->arrayOp.size != listElementSize(cid))
		return std::nullopt;
	const auto element = values.ArrayElement(store->Start(), store->arrReg, store->idx, store->arrayOp, consumed);
	const auto constantInt = code.ConstantIntStoredBy(*store);
	const auto value = storesZeroDouble(cid, store->valReg) ? std::optional<DartText>("0.0") : constantInt ? std::to_string(*constantInt) : storedValue(store->Start(), store->valReg, consumed);
	return element && value ? std::optional(element->text + " = " + *value) : std::nullopt;
}

std::optional<FieldAssignment> StoreWriter::FieldStore(StoreFieldInstr* store, Consumed& consumed) {
	// A field holds a number as an object or as 64 bits, so 32 bits of it go to an element of typed data.
	const auto* stored = code.ValueReadAt(store->Start(), store->valReg);
	if (const auto* definition = stored != nullptr ? code.DefinitionOf(stored) : nullptr; store->size == 4 && (store->valReg.IsDecimal() || (definition != nullptr && definition->Kind() == ILInstr::LoadInt32)))
		return std::nullopt;
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (object != nullptr && store->size == 4 && (int32_t)store->offset + dart::kHeapObjectTag >= dart::UntaggedTypedData::payload_offset() && (store->valReg == A64::Register::ZR || code.ConstantIntStoredBy(*store)) && mayBeTypedData(object))
		return std::nullopt;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	const auto field = object != nullptr ? values.FieldAccessText(object, offset, store->size, store->Start(), FieldAccess::Write, consumed) : std::nullopt;
	if (!field)
		return std::nullopt;
	const auto cid = code.ClassIdOfCreatedList(object);
	if (storesZeroDouble(cid, store->valReg))
		return FieldAssignment{ *field, "0.0" };
	if (store->valReg == A64::Register::ZR && store->size > dart::kCompressedWordSize && !dart::IsTypedDataClassId(cid))
		return FieldAssignment{ *field, zeroInUnboxedField(values.Types().ClassWithFieldsOf(object), offset) };
	const auto value = storedValue(*store, consumed);
	return value ? std::optional(FieldAssignment{ *field, *value }) : std::nullopt;
}

bool StoreWriter::SetsOwnField(StoreFieldInstr* store) {
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (object == nullptr || !contexts.IsThis(object))
		return false;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	const auto* field = contexts.ThisClass()->InstanceField(offset);
	return field != nullptr ? !field->IsLate() : contexts.ThisClass()->HoldsDroppedField(offset);
}

bool StoreWriter::mayBeTypedData(SsaValue* object) {
	const auto* cls = values.Types().ClassWithFieldsOf(object);
	const auto isTypedData = [](const DartClass* subtype) { return dart::IsTypedDataClassId(subtype->Id()); };
	return code.ClassIdOfCreatedList(object) == dart::kIllegalCid && (cls == nullptr || std::ranges::any_of(cls->ConcreteSubtypes(), isTypedData)) && code.ReadsLengthOfTypedData(object);
}

std::optional<DartText> StoreWriter::UnsetLateFieldComment(StoreFieldInstr* store, Consumed& consumed) {
	SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
	if (!code.MarksLateFieldAsNotSet(*store) || object == nullptr)
		return std::nullopt;
	if (const auto variable = contexts.VariableAt(store))
		return capturedVariableDeclarations == CapturedVariableDeclarations::AboveClosures ? std::optional("/* " + variable->name + ": late, not set */") : std::nullopt;
	const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
	if (names.IsWrittenAsLate(values.Types().ClassWithFieldsOf(object), offset) || code.IsFieldAlwaysSetAfter(*store))
		return DartText();
	const auto field = values.FieldAccessText(object, offset, store->size, store->Start(), FieldAccess::Read, consumed);
	return field ? std::optional("/* " + *field + ": late, not set */") : std::nullopt;
}

std::string StoreWriter::LateFinalComment(const LateFinalAssignment& assignment) {
	const auto* store = assignment.store;
	const bool needsNoComment = names.IsWrittenAsLate(values.Types().ClassWithFieldsOf(code.ValueReadAt(store->Start(), store->objReg)), (int32_t)store->offset + dart::kHeapObjectTag);
	return needsNoComment ? "" : " /* late final " + assignment.fieldName + " */";
}

std::optional<DartText> StoreWriter::CapturedVariableStore(StoreFieldInstr* store, Consumed& consumed) {
	const auto variable = contexts.VariableAt(store);
	const auto value = variable ? storedValue(*store, consumed) : std::nullopt;
	if (!value)
		return std::nullopt;
	if (*value == DartText(variable->name))
		return DartText();
	const std::string declaration = capturedVariableDeclarations == CapturedVariableDeclarations::AboveClosures || !contexts.IsDeclaration(store) ? "" : variable->isFinal ? "final " : "dynamic ";
	return declaration + variable->name + " = " + *value;
}

std::optional<DartText> StoreWriter::VariablesStartingAsNull(ILInstr* il) const {
	if (!allocatesContext(il))
		return std::nullopt;
	SsaValue* allocation = code.ResultOfCallAt(il->Start());
	const auto variables = contexts.UndeclaredVariables(allocation);
	DartText text;
	if (capturedVariableDeclarations == CapturedVariableDeclarations::InBody)
		for (const auto& variable : variables)
			text += (text == "" ? "dynamic " : ", ") + variable;
	else if (!variables.empty() && contexts.IsAllocatedInLoop(allocation)) {
		for (const auto& variable : variables)
			text += variable + " = ";
		text += "null";
	}
	return text;
}

std::optional<DartText> StoreWriter::StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed) {
	const auto* field = code.App().StaticFieldAt(store->fieldOffset);
	const auto name = field != nullptr && !field->IsFinal() ? names.StaticFieldName(*field, true, consumed) : std::nullopt;
	const auto value = storedValue(store->Start(), store->valReg, consumed);
	return name && value ? std::optional(*name + " = " + *value) : std::nullopt;
}

std::optional<DartText> StoreWriter::storedValue(const StoreFieldInstr& store, Consumed& consumed) {
	const auto constantInt = code.ConstantIntStoredBy(store);
	return constantInt ? std::to_string(*constantInt) : storedValue(store.Start(), store.valReg, consumed);
}

// Returns the Dart of the value that the instruction at the address stores from the register.
std::optional<DartText> StoreWriter::storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed) {
	const auto value = values.ObjectAt(storeAddr, valReg, consumed);
	return value ? std::optional(value->text) : std::nullopt;
}

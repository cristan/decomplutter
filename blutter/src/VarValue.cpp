#include "pch.h"
#include "VarValue.h"
#include "DartLiterals.h"
#include <sstream>

static_assert(sizeof(bool) == 1, "bool size is not 1 byte");

std::string VarStorage::Name()
{
	switch (kind) {
	case Register:
		return reg.Name();
	case Pool:
		return std::format("PP_{:x}", offset);
	case SmallImm:
		return std::to_string(offset);
	default:
		// Immediate has no storage type
		FATAL("Unknown storage type");
	}
}

std::optional<int64_t> Immediate(const VarValue* constant)
{
	const auto* integer = constant != nullptr && constant->RawTypeId() == dart::kIntegerCid ? static_cast<const VarInteger*>(constant) : nullptr;
	return integer != nullptr && integer->intTypeId == VarValue::NativeInt ? std::optional(integer->val) : std::nullopt;
}

std::optional<int64_t> LengthOfConstantList(const VarValue* constant)
{
	if (constant == nullptr)
		return std::nullopt;
	if (constant->RawTypeId() == dart::kArrayCid)
		return dart::Array::Handle(static_cast<const VarArray*>(constant)->ptr).Length();
	return constant->RawTypeId() == VarValue::Collection ? static_cast<const VarCollection*>(constant)->ListLength() : std::nullopt;
}

std::string VarDouble::ToString() const
{
	return renderDartDouble(val);
}

std::string VarArray::ToString() const
{
	const auto& arr = dart::Array::Handle(ptr);
	const auto arr_len = arr.Length();
	//const auto& type_args = dart::TypeArguments::Handle(arr.GetTypeArguments());
	std::ostringstream ss;
	ss << "const [";
	if (arr_len > 0) {
		// in ImmutableList, only Dart type (native type is not used)
		const auto heap_base = dart::Thread::Current()->heap_base();
		auto& obj = dart::Object::Handle();
		auto arrPtr = dart::Array::DataOf(arr.ptr());
		for (intptr_t i = 0; i < arr_len; i++) {
			if (i != 0)
				ss << ", ";

			if (arrPtr->IsHeapObject()) {
				obj = arrPtr->Decompress(heap_base);
				// TODO: better string representation
				ss << obj.ToCString();
			}
			else {
				obj = arrPtr->DecompressSmi();
				ss << std::hex << std::showbase << dart::Smi::Cast(obj).Value();
			}
			arrPtr++;
		}
	}
	ss << "]";
	return ss.str();
}

const DartAbstractType* TypeIn(const VarValue& value)
{
	switch (value.RawTypeId()) {
	case dart::kTypeCid: return &static_cast<const VarType&>(value).type;
	case dart::kRecordTypeCid: return &static_cast<const VarRecordType&>(value).recordType;
	case dart::kFunctionTypeCid: return &static_cast<const VarFunctionType&>(value).fnType;
	case dart::kTypeParameterCid: return &static_cast<const VarTypeParameter&>(value).typeParam;
	default: return nullptr;
	}
}

std::string VarItem::Name()
{
	switch (storage.kind) {
	case VarStorage::Immediate:
	case VarStorage::Pool:
		return val->ToString();
	default:
		return storage.Name();
	}
}

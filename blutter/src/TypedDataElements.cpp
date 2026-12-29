#include "pch.h"
#include "TypedDataElements.h"
#include <algorithm>
#include <string>

namespace {

struct TypedDataElement {
	// Holds the typed data itself or the address of its elements.
	A64::Register arrReg;
	RegisterRead typedData;
	VarStorage index;
	bool hasSmiIndex;
	// The register that the element is loaded in or stored from.
	A64::Register reg;
	uint32_t size;
};

// Returns whether code calculates with the loaded 32 bits as they are, so they aren't those of a small int, which are twice its value.
bool isCalculatedWith(const FunctionInstructions& code, const LoadFieldInstr& load) {
	return std::ranges::any_of(code.Reaching().useOf, [&](const auto& read) {
		const auto* calculation = code.FieldLoadOf(read.second) == &load ? code.InstructionOfKindAt<BinaryOpInstr>(read.first.first, ILInstr::BinaryOp) : nullptr;
		return calculation != nullptr && calculation->op != BinaryOpInstr::Op::AShr;
	});
}

// Returns the element of typed data that the instruction loads or stores if its object is typed data, which the caller has to check.
std::optional<TypedDataElement> typedDataElement(const FunctionInstructions& code, ILInstr* il) {
	// The 16 bytes of an element of a list such as Float32x4List aren't a number.
	constexpr uint32_t maxNumberSize = sizeof(double);
	const auto atOffset = [&](A64::Register arrReg, intptr_t offset, uint32_t size, A64::Register reg) {
		const intptr_t offsetInElements = offset - dart::UntaggedTypedData::payload_offset();
		return offsetInElements >= 0 && offsetInElements % size == 0 && size <= maxNumberSize ? std::optional(TypedDataElement{ arrReg, { il->Start(), arrReg }, VarStorage::NewSmallImm(offsetInElements / size), false, reg, size }) : std::nullopt;
	};
	const auto atIndex = [&](A64::Register arrReg, const VarStorage& index, const ArrayOp& arrayOp, A64::Register reg) {
		RegisterRead typedData{ il->Start(), arrReg };
		if (arrayOp.isAtDataPointer) {
			const auto* dataPointerLoad = code.FieldLoadOf(code.ValueOf(typedData));
			typedData = { dataPointerLoad->Start(), dataPointerLoad->objReg };
		}
		const bool isElement = arrayOp.arrType == ArrayOp::Unknown ? index.kind == VarStorage::Register || arrayOp.size < dart::kCompressedWordSize
			: arrayOp.arrType != ArrayOp::List && arrayOp.arrType != ArrayOp::String;
		return isElement && !arrayOp.hasUnscaledIndex && arrayOp.size <= maxNumberSize ? std::optional(TypedDataElement{ arrReg, typedData, index, arrayOp.hasSmiIndex, reg, arrayOp.size }) : std::nullopt;
	};
	switch (il->Kind()) {
	case ILInstr::LoadArrayElement: {
		auto* load = static_cast<LoadArrayElementInstr*>(il);
		return atIndex(load->arrReg, load->idx, load->arrayOp, load->dstReg);
	}
	case ILInstr::StoreArrayElement: {
		auto* store = static_cast<StoreArrayElementInstr*>(il);
		return atIndex(store->arrReg, store->idx, store->arrayOp, store->valReg);
	}
	case ILInstr::LoadField: {
		auto* load = static_cast<LoadFieldInstr*>(il);
		// A view keeps the object with its elements and their offset where a list like `Uint32List` has its first elements.
		const bool mayBeField = load->size == dart::kCompressedWordSize && !load->dstReg.IsDecimal()
			&& (!load->isKnownSmi || (OffsetInObject(load->offset) == dart::TypedDataView::offset_in_bytes_offset() && !isCalculatedWith(code, *load)));
		return mayBeField ? std::nullopt : atOffset(load->objReg, OffsetInObject(load->offset), load->size, load->dstReg);
	}
	case ILInstr::StoreField: {
		auto* store = static_cast<StoreFieldInstr*>(il);
		const auto* object = code.ValueReadAt(il->Start(), store->objReg);
		const bool mayBeField = object != nullptr && code.ClassOfObjectCreatedBy(code.DefinitionOf(object)) != nullptr;
		return mayBeField ? std::nullopt : atOffset(store->objReg, OffsetInObject(store->offset), store->size, store->valReg);
	}
	default:
		return std::nullopt;
	}
}

}  // namespace

TypedDataElements::TypedDataElements(const FunctionInstructions& code) : code(code) {
	for (int block = 0; block < (int)code.Cfg().Blocks().size(); ++block)
		if (const auto check = IndexCheckAtEndOf(code, block))
			if (const auto* load = check->length != nullptr ? LengthLoadOf(code, check->length, dart::TypedDataBase::length_offset()) : nullptr) {
				auto& checkedIndexes = checkedIndexesOfTypedData[code.ValueReadAt(load->Start(), load->objReg)];
				if (check->index.constant)
					checkedIndexes.insert(*check->index.constant);
			}
	for (const auto& il : code.All())
		if (const auto element = code.IsReachable(il->Start()) ? typedDataElement(code, il) : std::nullopt) {
			const auto* typedData = code.ValueOf(element->typedData);
			if (const auto index = IndexOfElement(code, il, element->index, element->hasSmiIndex).constant) {
				auto& largestIndex = largestIndexPerSize[typedData][element->size];
				largestIndex = std::max(largestIndex, *index);
			}
			if (element->reg != A64::Register::ZR)
				holdsDoubles.emplace(typedData, element->reg.IsDecimal());
		}
}

std::optional<ListAccess> TypedDataElements::AccessBy(ILInstr* il) const {
	const auto element = typedDataElement(code, il);
	SsaValue* typedData = element ? code.ValueOf(element->typedData) : nullptr;
	if (!checkedIndexesOfTypedData.contains(typedData) || (element->reg == A64::Register::ZR && !holdsDoubles.contains(typedData)))
		return std::nullopt;
	const auto index = IndexOfElement(code, il, element->index, element->hasSmiIndex);
	if (index.constant && isAccessedAsBytes(typedData, element->size))
		return std::nullopt;
	const List list{ typedData, element->typedData, nullptr, List::Kind::TypedData };
	return index.constant || index.value != nullptr ? std::optional(ListAccess{ il, code.ValueReadAt(il->Start(), element->arrReg), list, index, IndexCheckBefore(code, il, list, index) }) : std::nullopt;
}

FilledArray::Element TypedDataElements::ElementStoredBy(const SsaValue* typedData, ILInstr* store, A64::Register valReg) const {
	const uint64_t storeAddr = store->Start();
	SsaValue* value = code.ValueReadAt(storeAddr, valReg);
	const uint32_t size = store->Kind() == ILInstr::StoreArrayElement ? static_cast<StoreArrayElementInstr*>(store)->arrayOp.size : static_cast<StoreFieldInstr*>(store)->size;
	const auto number = code.ConstantIntStoredInTypedData(storeAddr, valReg, size, code.ClassIdOfCreatedList(typedData));
	if (!number && valReg != A64::Register::ZR)
		return StoredElement(code, storeAddr, valReg);
	return { storeAddr, valReg, value, { number ? std::to_string(*number) : holdsDoubles.at(typedData) ? "0.0" : "0", true, ReturnValueKind::Literal } };
}

bool TypedDataElements::isAccessedAsBytes(const SsaValue* typedData, uint32_t size) const {
	const int64_t lastByte = (largestIndexPerSize.at(typedData).at(size) + 1) * size - 1;
	return size > 1 && checkedIndexesOfTypedData.at(typedData).contains(lastByte);
}

#include "pch.h"
#include "FunctionAnalyzer_arm64.h"

#ifndef NO_CODE_ANALYSIS

// Offsets from a tagged pointer to element 0.
static const int32_t kListDataOffset = dart::Array::data_offset() - dart::kHeapObjectTag;
static const int32_t kStringDataOffset = dart::OneByteString::data_offset() - dart::kHeapObjectTag; // also of a TwoByteString
static const int32_t kTypedDataOffset = dart::UntaggedTypedData::payload_offset() - dart::kHeapObjectTag;

static ArrayOp getArrayOp(AsmIterator& insn, int32_t arr_data_offset)
{
	if (insn.writeback())
		return ArrayOp();
	const bool isListData = arr_data_offset == kListDataOffset;
	// A compressed build puts an Array's data and a String's at the same offset,
	// so that offset alone cannot say which is being read. The width can: a List
	// element is a tagged pointer, so a one or two byte read from there is a
	// character, never an element. Where the two offsets differ this is simply
	// the String answer.
	const bool isStringData = arr_data_offset == kStringDataOffset;
	switch (insn.id()) {
	case ARM64_INS_LDUR:
		// for 64 bit integer, LDUR is used too
		return ArrayOp(GetCsRegSize(insn.ops(0).reg), true, isListData ? ArrayOp::List : ArrayOp::Unknown);
	case ARM64_INS_LDURSW:
		return ArrayOp(4, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRB:
		return ArrayOp(1, true, isStringData ? ArrayOp::String : ArrayOp::TypedUnsigned);
	case ARM64_INS_LDRSB:
		return ArrayOp(1, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRH:
	case ARM64_INS_LDURH:
		return ArrayOp(2, true, isStringData ? ArrayOp::String : ArrayOp::TypedUnsigned);
	case ARM64_INS_LDURSH:
		return ArrayOp(2, true, ArrayOp::TypedSigned);
	case ARM64_INS_STUR:
		return ArrayOp(GetCsRegSize(insn.ops(0).reg), false, isListData ? ArrayOp::List : ArrayOp::Unknown);
	case ARM64_INS_STRB:
		return ArrayOp(1, false, isStringData ? ArrayOp::String : ArrayOp::TypedUnknown);
	case ARM64_INS_STURH:
		// no signed/unsigned info
		return ArrayOp(2, false, isStringData ? ArrayOp::String : ArrayOp::TypedUnknown);
	}
	return ArrayOp();
}

std::unique_ptr<StoreArrayElementInstr> FunctionAnalyzer::processStoreConstantInListInstr(AsmIterator& insn)
{
	// From StoreIndexedInstr::EmitNativeCode(), for a constant
	// 0x8b9d94: add  x2, x0, w1, sxtw #1
	// 0x8b9d98: add  x16, PP, #0x64, lsl #12
	// 0x8b9d9c: ldr  x16, [x16, #0x358]
	// 0x8b9da0: stur  w16, [x2, #0xf]
	if (insn.id() != ARM64_INS_ADD || insn.ops(2).type != ARM64_OP_REG)
		return nullptr;
	InsnMarker marker(insn);
	const auto addressReg = insn.ops(0).reg;
	const auto arrReg = A64::Register{ insn.ops(1).reg };
	const auto idx = VarStorage(A64::Register{ insn.ops(2).reg });
	ArrayOp arrayOp(dart::kCompressedWordSize, false, ArrayOp::List);
	arrayOp.hasSmiIndex = insn.ops(2).shift.value + 1 == arrayOp.SizeLog2();
	++insn;
	if (A64::Register{ insn.ops(0).reg } != A64::TMP_REG)
		return nullptr;
	auto constantLoad = processLoadValueInstr(insn);
	if (constantLoad == nullptr || insn.id() != ARM64_INS_STUR || A64::Register{ insn.ops(0).reg } != constantLoad->dstReg || GetCsRegSize(insn.ops(0).reg) != dart::kCompressedWordSize
		|| insn.ops(1).mem.base != addressReg || insn.ops(1).mem.disp != kListDataOffset)
		return nullptr;
	if (Immediate(constantLoad->val.Value()))
		constantLoad->val.Get<VarInteger>()->intTypeId = dart::kSmiCid;
	++insn;
	return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), A64::TMP_REG, arrReg, idx, arrayOp, std::move(constantLoad), A64::Register{ addressReg });
}

static ArrayOp getDataPointerOp(AsmIterator& insn)
{
	const auto reg = insn.ops(0).reg;
	switch (insn.id()) {
	case ARM64_INS_LDRSH: return ArrayOp(2, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDRSW: return ArrayOp(4, true, ArrayOp::TypedSigned);
	case ARM64_INS_LDR: {
		const auto size = GetCsRegSize(reg);
		return ArrayOp(size, true, A64::Register{ reg }.IsDecimal() ? ArrayOp::TypedUnknown : size == 4 ? ArrayOp::TypedUnsigned : ArrayOp::TypedSigned);
	}
	case ARM64_INS_STRH: return ArrayOp(2, false, ArrayOp::TypedUnknown);
	case ARM64_INS_STR: return ArrayOp(GetCsRegSize(reg), false, ArrayOp::TypedUnknown);
	}
	return getArrayOp(insn, 0);
}

// When the compiler doesn't know which class of typed data an object has, the code first loads the address of its elements.
// 0x106d174: ldur  x0, [x3, #7]
// 0x106d178: add  x16, x0, x2, lsl #1
// 0x106d17c: ldrsh  x5, [x16]
//  ===
// 0x1083e48: ldur  x0, [x2, #7]
// 0x1083e4c: strb  w5, [x0, x7]
std::unique_ptr<ILInstr> FunctionAnalyzer::processElementAtDataPointer(AsmIterator& insn)
{
	InsnMarker marker(insn);
	const auto elementAt = [&](A64::Register dataReg, VarStorage idx, ArrayOp arrayOp, A64::Register addressReg) -> std::unique_ptr<ILInstr> {
		if (!isDataPointer(insn, marker.Insn()->address, dataReg))
			return nullptr;
		arrayOp.isAtDataPointer = true;
		const auto valReg = A64::Register{ insn.ops(0).reg };
		++insn;
		if (arrayOp.isLoad)
			return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, dataReg, idx, arrayOp);
		return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, dataReg, idx, arrayOp, nullptr, addressReg);
	};
	if (insn.id() == ARM64_INS_ADD) {
		const auto addressReg = insn.ops(0).reg;
		const auto dataReg = A64::Register{ insn.ops(1).reg };
		const auto index = insn.ops(2);
		if (index.type != ARM64_OP_REG || (index.shift.type != ARM64_SFT_INVALID && index.shift.type != ARM64_SFT_LSL))
			return nullptr;
		++insn;
		auto arrayOp = getDataPointerOp(insn);
		const auto mem = insn.ops(1).mem;
		if (!arrayOp.IsArrayOp() || (arrayOp.isLoad && addressReg != CSREG_DART_TMP) || mem.base != addressReg || mem.index != ARM64_REG_INVALID || mem.disp != 0)
			return nullptr;
		arrayOp.hasSmiIndex = index.ext == ARM64_EXT_SXTW && index.shift.value + 1 == arrayOp.SizeLog2();
		return arrayOp.hasSmiIndex || index.shift.value == arrayOp.SizeLog2() ? elementAt(dataReg, VarStorage(A64::Register{ index.reg }), arrayOp, A64::Register{ addressReg }) : nullptr;
	}
	const auto arrayOp = getDataPointerOp(insn);
	const auto address = insn.ops(1);
	if (!arrayOp.IsArrayOp() || address.type != ARM64_OP_MEM || insn.writeback())
		return nullptr;
	const auto dataReg = A64::Register{ address.mem.base };
	if (address.mem.index != ARM64_REG_INVALID)
		return arrayOp.size == 1 && address.ext == ARM64_EXT_INVALID ? elementAt(dataReg, VarStorage(A64::Register{ address.mem.index }), arrayOp, {}) : nullptr;
	return address.mem.disp >= 0 && address.mem.disp % arrayOp.size == 0 ? elementAt(dataReg, VarStorage::NewSmallImm(address.mem.disp / arrayOp.size), arrayOp, {}) : nullptr;
}

std::unique_ptr<StoreArrayElementInstr> FunctionAnalyzer::processStoreInListInstr(AsmIterator& insn)
{
	InsnMarker marker(insn);
	// StoreIndexedInstr::EmitNativeCode()
	//   class_id() == kArrayCid && ShouldEmitStoreBarrier()
	// - immediate as index
	// 0x2a7664: add  x25, x1, #0x13
	// 0x2a7668: str  w0, [x25]
	// 0x2a766c: tbz  w0, #0, #0x2a7688
	// 0x2a7670: ldurb  w16, [x1, #-1]
	// 0x2a7674: ldurb  w17, [x0, #-1]
	// 0x2a7678: and  x16, x17, x16, lsr #2
	// 0x2a767c: tst  x16, x28, lsr #32
	// 0x2a7680: b.eq  #0x2a7688
	// 0x2a7684: bl  #0x44bdf0  # ArrayWriteBarrierStub
	// - register as index
	// 0x16ce18: add  x25, x1, x3, lsl #2
	// 0x16ce1c: add  x25, x25, #0xf
	// 0x16ce20: str  w0, [x25]
	if (insn.ops(1).reg != CSREG_DART_WB_OBJECT)
		return nullptr; // not array load/store

	const auto objReg = A64::Register{ dart::kWriteBarrierObjectReg };
	const auto valReg = A64::Register{ dart::kWriteBarrierValueReg };
	// TODO: objReg type MUST be Dart array
	auto idx = VarStorage::NewSmallImm(0);
	ArrayOp arrayOp(dart::kCompressedWordSize, false, ArrayOp::List);
	if (insn.ops(2).type == ARM64_OP_IMM) {
		// const int64_t offset = index * index_scale + HeapDataOffset(is_external, cid);
		const auto arr_idx = (insn.ops(2).imm - kListDataOffset) / dart::kCompressedWordSize;
		if (arr_idx < 0)
			return nullptr;
		idx = VarStorage::NewSmallImm(arr_idx);
		++insn;
	}
	else {
		// register as index
		const auto shift = insn.ops(2).shift;
		if (shift.type != ARM64_SFT_LSL)
			return nullptr;
		idx = VarStorage(A64::Register{ insn.ops(2).reg });
		arrayOp.hasSmiIndex = shift.value + 1 == arrayOp.SizeLog2();
		++insn;

		if (insn.id() != ARM64_INS_ADD || insn.ops(0).reg != CSREG_DART_WB_SLOT || insn.ops(1).reg != CSREG_DART_WB_SLOT
			|| insn.ops(2).imm != kListDataOffset)
			return nullptr;
		++insn;
	}

	if (insn.id() != ARM64_INS_STR || A64::Register{ insn.ops(0).reg } != valReg || insn.ops(1).mem.base != CSREG_DART_WB_SLOT || insn.ops(1).mem.disp != 0)
		return nullptr;
	++insn;

	const auto il_wb = processWriteBarrierInstr(insn);
	INSN_ASSERT(il_wb);
	INSN_ASSERT(il_wb->isArray);
	INSN_ASSERT(il_wb->objReg == objReg && il_wb->valReg == valReg);

	return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, arrayOp);
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processElementAtRegisterIndex(AsmIterator& insn)
{
	InsnMarker marker(insn);
	// calculating memory offset (array index) should be from register only
	// tmp register size is always 8 (for 64 bits)
	if (insn.ops(2).type != ARM64_OP_REG || insn.ops(1).reg == CSREG_DART_FP || GetCsRegSize(insn.ops(0).reg) != 8)
		return nullptr;
	const auto tmpReg = insn.ops(0).reg;
	// LoadIndexedInstr::EmitNativeCode() or StoreIndexedInstr::EmitNativeCode() non barrier path
	// 0x220460: add  x16, x3, x5, lsl #2
	// 0x220464: ldur  w1, [x16, #0xf]
	//  ===
	// 0x2c3958: add  x16, x2, x5
	// 0x2c395c: ldrb  w7, [x16, #0x17]  ; Uint8List
	//  ===
	// 0x40b868: add     x16, x1, w0, sxtw #1 ; w0 is Smi, so shift only 1 instead of 2
	// 0x40b86c: ldursw  x1, [x16, #0x17]  ; Int32List
	const auto arrReg = A64::Register{ insn.ops(1).reg };
	const auto idx = VarStorage(A64::Register{ insn.ops(2).reg });
	const auto shift = insn.ops(2).shift;
	const bool isSmiExtended = dart::kCompressedWordSize == dart::kWordSize || insn.ops(2).ext == ARM64_EXT_SXTW;
	if (shift.type != ARM64_SFT_INVALID && shift.type != ARM64_SFT_LSL)
		return nullptr;
	++insn;

	// array offset for index as register always be start of payload
	const auto arr_data_offset = insn.ops(1).mem.disp;
	if (insn.ops(1).mem.base != tmpReg || arr_data_offset < 8)
		return nullptr;
	auto arrayOp = getArrayOp(insn, arr_data_offset);
	if (!arrayOp.IsArrayOp())
		return nullptr;
	const auto idxShiftVal = arrayOp.SizeLog2();
	arrayOp.hasSmiIndex = isSmiExtended && shift.value + 1 == idxShiftVal;
	arrayOp.hasUnscaledIndex = !arrayOp.hasSmiIndex && shift.value != idxShiftVal;
	INSN_ASSERT(!arrayOp.hasUnscaledIndex || shift.value == 0);
	INSN_ASSERT(arr_data_offset == kListDataOffset || arr_data_offset == kStringDataOffset || arr_data_offset == kTypedDataOffset);
	const auto op0Reg = A64::Register{ insn.ops(0).reg };
	++insn;
	if (arrayOp.isLoad) {
		// load always uses TMP register
		INSN_ASSERT(tmpReg == CSREG_DART_TMP);
		return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), op0Reg, arrReg, idx, arrayOp);
	}
	else {
		// store operation
		return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), op0Reg, arrReg, idx, arrayOp);
	}
}

// The list, string or typed data of which an instruction loads or stores an element.
struct AccessedArray {
	ArrayOp::ArrayType arrType;
	int32_t dataOffset;
};

// Returns std::nullopt when the access is of a field, or may be.
// newListCid is the class id of the object if it's a new list, testedCid the one that a check before the access proves.
static std::optional<AccessedArray> accessedArray(const ArrayOp& access, int32_t offset, intptr_t newListCid, intptr_t testedCid)
{
	// The stub that allocated this Array wrote its type arguments and length,
	// so everything the caller stores at a fixed offset is an element.
	if (newListCid == dart::kArrayCid && offset >= kListDataOffset)
		return AccessedArray{ ArrayOp::List, kListDataOffset };
	if (dart::IsTypedDataClassId(newListCid) && offset >= kTypedDataOffset) {
		const bool hasKnownType = access.arrType != ArrayOp::Unknown && access.arrType != ArrayOp::List;
		return AccessedArray{ hasKnownType ? access.arrType : ArrayOp::TypedUnknown, kTypedDataOffset };
	}
	// A GrowableObjectArray has no elements of its own: its payload is
	// the separate array its data field points at, so its own fixed
	// offsets are fields however much one of them looks like a payload.
	if (newListCid == dart::kGrowableObjectArrayCid || access.arrType == ArrayOp::Unknown)
		return std::nullopt;

	// What the code itself proved about this object outranks anything
	// the displacement suggests, and is the only thing that can tell a
	// String read from a TypedData one where their payloads overlap.
	if (testedCid == dart::kOneByteStringCid || testedCid == dart::kTwoByteStringCid)
		return AccessedArray{ ArrayOp::String, kStringDataOffset };
	if (testedCid == dart::kArrayCid || testedCid == dart::kImmutableArrayCid)
		return AccessedArray{ ArrayOp::List, kListDataOffset };
	if (dart::IsTypedDataClassId(testedCid))
		return AccessedArray{ access.arrType, kTypedDataOffset };

	// A compressed build puts a plain field at the offset of an Array's payload,
	// and nothing here proves this object is an Array.
	if (access.arrType == ArrayOp::List)
		return std::nullopt;
	// This can also be a later character of a string.
	if (offset >= kTypedDataOffset)
		return AccessedArray{ access.size <= 2 ? ArrayOp::Unknown : access.arrType, kTypedDataOffset };
	// Typed data has no elements before kTypedDataOffset, so this is a character of a string.
	if (offset >= kStringDataOffset && access.size <= 2)
		return AccessedArray{ ArrayOp::String, kStringDataOffset };
	return std::nullopt;
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processAccessAtFixedOffset(AsmIterator& insn)
{
	InsnMarker marker(insn);
	int32_t offset = insn.ops(1).mem.disp;
	// The immediate of `stur` and `ldur` is at most 255, so the code loads a larger offset in a register:
	// mov  x17, #0x103
	// str  w16, [x0, x17]
	const bool isFar = (insn.id() == ARM64_INS_LDR || insn.id() == ARM64_INS_STR) && insn.ops(1).mem.index == CSREG_DART_TMP2 && GetCsRegSize(insn.ops(0).reg) == dart::kCompressedWordSize && !A64::Register{ insn.ops(0).reg }.IsDecimal();
	if (isFar) {
		const auto offsetLoad = fnInfo->LastIL()->GetRegisterLoad();
		const auto farOffset = offsetLoad.reg == A64::TMP2_REG ? Immediate(offsetLoad.value) : std::nullopt;
		if (!farOffset)
			return nullptr;
		offset = (int32_t)*farOffset;
	}

	if (insn.ops(1).mem.base == CSREG_DART_FP || offset == 0)
		return nullptr;
	auto arrayOp = isFar ? ArrayOp(dart::kCompressedWordSize, insn.id() == ARM64_INS_LDR, ArrayOp::Unknown) : getArrayOp(insn, offset);
	if (!arrayOp.IsArrayOp())
		return nullptr;
	const auto valReg = A64::Register{ insn.ops(0).reg };
	const auto objReg = A64::Register{ insn.ops(1).mem.base };
	const auto newListCid = classIdOfNewList(insn, insn.address(), objReg);
	if (dart::IsTypedDataClassId(newListCid) && offset >= kTypedDataOffset && dart::TypedDataBase::ElementSizeInBytes(newListCid) != arrayOp.size)
		return nullptr;
	const auto array = accessedArray(arrayOp, offset, newListCid, guardedClassId(insn, insn.address(), objReg));
	// Not a Dart object access at all — no field or element of one
	// lives before its header. FFI trampolines read their arguments
	// this way. Leave the instruction as it is rather than describe
	// it wrongly.
	if (!array && offset < 0 && arrayOp.arrType != ArrayOp::Unknown)
		return nullptr;
	++insn;

	if (!arrayOp.isLoad) {
		// This fails when the code added a part of a large offset to the object first:
		// add  x17, x1, #1, lsl #12
		// stur  w0, [x17, #0x6f]
		const auto il_wb = processWriteBarrierInstr(insn);
		INSN_ASSERT(!il_wb || (il_wb->objReg == objReg && il_wb->valReg == valReg));
	}
	if (array) {
		const auto idx = VarStorage::NewSmallImm((offset - array->dataOffset) / arrayOp.size);
		arrayOp.arrType = array->arrType;
		if (arrayOp.isLoad)
			return std::make_unique<LoadArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, arrayOp);
		return std::make_unique<StoreArrayElementInstr>(insn.Wrap(marker.Take()), valReg, objReg, idx, arrayOp);
	}
	if (arrayOp.isLoad) {
		const bool isKnownSmi = arrayOp.size == dart::kCompressedWordSize && !valReg.IsDecimal() && !decompressesPointer(insn);
		return std::make_unique<LoadFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size, isKnownSmi);
	}
	return std::make_unique<StoreFieldInstr>(insn.Wrap(marker.Take()), valReg, objReg, offset, arrayOp.size);
}

std::unique_ptr<ILInstr> FunctionAnalyzer::processLoadStore(AsmIterator& insn)
{
	if (auto element = processElementAtDataPointer(insn))
		return element;
	// Dart use only ADD instruction for calculating memory offset
	if (insn.id() != ARM64_INS_ADD)
		return processAccessAtFixedOffset(insn);
	// tmp register for storing memory offset is TMP or R25 as kWriteBarrierSlotReg (in case of StoreBerrier is needed)
	if (insn.ops(0).reg == CSREG_DART_WB_SLOT)
		return processStoreInListInstr(insn);
	return processElementAtRegisterIndex(insn);
}

#endif // NO_CODE_ANALYSIS

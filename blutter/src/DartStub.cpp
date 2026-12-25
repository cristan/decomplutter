#include "pch.h"
#include "DartStub.h"
#include <unordered_map>

std::optional<std::vector<A64::Register>> DartStub::ArgumentRegisters() const {
	using A64::Register;
	static const std::unordered_map<std::string, std::vector<Register>> registersOfStub{
		{ "AllocateArray", { Register::R1, Register::R2 } },
		{ "AllocateGrowableArray", { Register::R1 } },
		{ "AllocateContext", { Register::R1 } },
		{ "CloneContext", { Register::R5 } },
		{ "AllocateClosure", { Register::R1, Register::R2 } },
		{ "AllocateClosureGeneric", { Register::R1, Register::R2 } },
		{ "AllocateClosureTA", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateClosureTAGeneric", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateClosure1", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateClosure2", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateClosure3", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateClosure4", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateRecord", { Register::R1 } },
		{ "AllocateRecord2", { Register::R2, Register::R3 } },
		{ "AllocateRecord2Named", { Register::R1, Register::R2, Register::R3 } },
		{ "AllocateRecord3", { Register::R2, Register::R3, Register::R4 } },
		{ "AllocateRecord3Named", { Register::R1, Register::R2, Register::R3, Register::R4 } },
		{ "AllocateMint", {} },
		{ "AllocateDouble", {} },
		{ "AllocateFloat32x4", {} },
		{ "AllocateFloat64x2", {} },
		{ "AllocateInt32x4", {} },
		{ "Throw", { Register::R0 } },
		{ "ReThrow", { Register::R0, Register::R1 } },
		{ "RangeErrorSharedWithFPURegs", { Register::R0, Register::R1 } },
		{ "RangeErrorSharedWithoutFPURegs", { Register::R0, Register::R1 } },
		{ "LateInitializationErrorSharedWithFPURegs", { Register::R9 } },
		{ "LateInitializationErrorSharedWithoutFPURegs", { Register::R9 } },
		{ "NullErrorSharedWithFPURegs", {} },
		{ "NullErrorSharedWithoutFPURegs", {} },
		{ "NullCastErrorSharedWithFPURegs", {} },
		{ "NullCastErrorSharedWithoutFPURegs", {} },
		{ "StackOverflowSharedWithFPURegs", {} },
		{ "StackOverflowSharedWithoutFPURegs", {} },
		{ "DoubleToInteger", { Register::R0, Register::V0 } },
		{ "InitLateStaticField", { Register::R2 } },
		{ "InitLateFinalStaticField", { Register::R2 } },
		{ "InitSharedLateStaticField", { Register::R2 } },
		{ "InitLateInstanceField", { Register::R1, Register::R2 } },
		{ "InitLateFinalInstanceField", { Register::R1, Register::R2 } },
		{ "InstantiateType", { Register::R1, Register::R2, Register::R3 } },
		{ "InstantiateTypeNonNullableClassTypeParameter", { Register::R2, Register::R3 } },
		{ "InstantiateTypeNonNullableFunctionTypeParameter", { Register::R1, Register::R3 } },
		{ "InstantiateTypeArguments", { Register::R1, Register::R2, Register::R3 } },
		{ "InstantiateTypeArgumentsMayShareInstantiatorTA", { Register::R1, Register::R2, Register::R3 } },
		{ "InstantiateTypeArgumentsMayShareFunctionTA", { Register::R1, Register::R2, Register::R3 } },
		{ "InstanceOf", { Register::R0, Register::R1, Register::R2, Register::R3, Register::R8 } },
		{ "Subtype1TestCache", { Register::R0, Register::R3 } },
		{ "Subtype2TestCache", { Register::R0, Register::R3 } },
		{ "Subtype3TestCache", { Register::R0, Register::R2, Register::R3 } },
		{ "Subtype4TestCache", { Register::R0, Register::R1, Register::R2, Register::R3 } },
		{ "Subtype6TestCache", { Register::R0, Register::R1, Register::R2, Register::R3 } },
		{ "Subtype7TestCache", { Register::R0, Register::R1, Register::R2, Register::R3, Register::R8 } },
		{ "Await", { Register::R0 } },
		{ "AwaitWithTypeCheck", { Register::R0, Register::R1 } },
		{ "InitAsync", { Register::R0 } },
		{ "InitAsyncStar", { Register::R0 } },
		{ "InitSyncStar", { Register::R0 } },
		{ "YieldAsyncStar", { Register::R0 } },
		{ "SuspendSyncStarAtStart", { Register::R0 } },
		{ "SuspendSyncStarAtYield", { Register::R0 } },
		{ "ReturnAsync", { Register::R0 } },
		{ "ReturnAsyncNotFuture", { Register::R0 } },
		{ "ReturnAsyncStar", { Register::R0 } },
	};
	if (name.starts_with("Allocate") && name.ends_with("Array") && !registersOfStub.contains(name))
		return std::vector<Register>{ Register::R4 };
	const auto known = registersOfStub.find(name);
	return known != registersOfStub.end() ? std::optional(known->second) : std::nullopt;
}

intptr_t DartStub::CreatedListClassId() const {
	switch (kind) {
	case AllocateArrayStub:
		return dart::kArrayCid;
	case AllocateGrowableArrayStub:
		return dart::kGrowableObjectArrayCid;
#define TYPED_DATA_CASE(name) case Allocate##name##Stub: return dart::kTypedData##name##Cid;
	CLASS_LIST_TYPED_DATA(TYPED_DATA_CASE)
#undef TYPED_DATA_CASE
	default:
		return dart::kIllegalCid;
	}
}

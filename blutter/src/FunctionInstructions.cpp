#include "pch.h"
#include "FunctionInstructions.h"
#include "DartApp.h"
#include "DartEmitter.h"
#include "DartFunction.h"
#include "DartStub.h"
#include "IntCalculation.h"
#include <algorithm>
#include <iterator>
#include <limits>
#include <ranges>

static bool isCall(ILInstr* il) {
	return il->Kind() == ILInstr::Call || il->Kind() == ILInstr::GdtCall || il->Kind() == ILInstr::ClosureCall || il->Kind() == ILInstr::DynamicCall || il->Kind() == ILInstr::ThrowRuntimeError
		|| (il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il)->machineInstr.id == ARM64_INS_BLR);
}

bool allocatesObject(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() && callee->AsStub()->kind == DartStub::AllocateUserObjectStub;
}

DartFunction* calledFunction(ILInstr* il) {
	auto* callee = il != nullptr && il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && !callee->IsStub() ? callee->AsFunction() : nullptr;
}

bool allocatesClosure(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() && callee->Name().starts_with("AllocateClosure");
}

bool allocatesContext(ILInstr* il) {
	// The allocation stub of a class called Context, such as the one in package:path, has the same name as that of a closure's context.
	return IsCallTo(il, "AllocateContextStub") && !allocatesObject(il);
}

bool allocatesRecord(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() && callee->Name().starts_with("AllocateRecord") && !allocatesObject(il);
}

bool clonesContext(ILInstr* il) {
	return IsCallTo(il, "CloneContextStub");
}

intptr_t classIdOfListCreatedBy(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() ? callee->AsStub()->CreatedListClassId() : dart::kIllegalCid;
}

int64_t listElementSize(intptr_t classId) {
	return dart::IsTypedDataClassId(classId) ? dart::TypedDataBase::ElementSizeInBytes(classId) : dart::kCompressedWordSize;
}

bool callsOrStoresField(ILInstr* il) {
	if (allocatesObject(il) || allocatesClosure(il) || allocatesContext(il) || allocatesRecord(il) || classIdOfListCreatedBy(il) != dart::kIllegalCid)
		return false;
	return isCall(il) || il->Kind() == ILInstr::CallLeafRuntime || il->Kind() == ILInstr::StoreField || il->Kind() == ILInstr::StoreStaticField
		|| (il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il)->machineInstr.mayStoreToMemory);
}

static constexpr uint32_t kFieldOffsetOfDoubleValue = AOT_Double_value_offset - dart::kHeapObjectTag;

FunctionInstructions::FunctionInstructions(const FunctionCfg& cfg, const AnalyzedFnData& analyzed, const SsaReachingDefs& reaching)
	: analyzed(analyzed), cfg(cfg), blocks(cfg.Blocks()), il_insns(analyzed.il_insns), machineInstrs(analyzed.machineInstrs), reaching(reaching), loops(cfg) {
	for (const auto& il : il_insns) {
		ilAt[il->Start()] = il.get();
		if (!cfg.NeedsNoDart(BlockOf(il->Start())))
			instructionsWithDart.push_back(il.get());
	}
	for (const auto& block : blocks)
		firstIndexOfBlock.push_back(indexOf(block.startAddr));
	firstIndexOfBlock.push_back(machineInstrs.size());
	findBoxedDoubles();
	findLengthLoadsInIndexChecks();
}

DartFunction& FunctionInstructions::Function() const {
	return analyzed.dartFn;
}

const FnParams& FunctionInstructions::Params() const {
	return analyzed.params;
}

const DartApp& FunctionInstructions::App() const {
	return analyzed.app;
}

A64::Register FunctionInstructions::ArgumentRegisterOf(const SsaValue& value) const {
	if (value.kind == SsaValue::Param && value.paramIndex < Params().NumParam())
		return Params()[value.paramIndex].paramReg;
	return value.kind == SsaValue::LiveIn && !value.var.slot ? A64::Register{ (A64::Register::Value)value.var.reg } : A64::Register{};
}

bool FunctionInstructions::IsTypeArgumentCount(const SsaValue* value) const {
	if (value->kind != SsaValue::LiveIn || !Params().typeArgumentCountLoadAddr)
		return false;
	const auto& [isSlot, reg, offset] = value->var;
	if (isSlot)
		return offset == Params().typeArgumentCountLocalOffset;
	const auto writers = MachineInstructionsOf(InstructionContaining(*Params().typeArgumentCountLoadAddr)) | std::views::reverse;
	const auto lastWriter = std::ranges::find_if(writers, [&](const MachineInstr& instr) { return instr.writes[reg]; });
	return lastWriter != writers.end() && lastWriter->addr == Params().typeArgumentCountLoadAddr;
}

ILInstr* FunctionInstructions::InstructionAt(uint64_t addr) const {
	const auto il = ilAt.find(addr);
	return il != ilAt.end() ? il->second : nullptr;
}

ILInstr* FunctionInstructions::DefinitionOf(const SsaValue* value) const {
	return value->kind == SsaValue::Def ? InstructionAt(value->defAddr) : nullptr;
}

ILInstr* FunctionInstructions::InstructionContaining(uint64_t addr) const {
	return std::prev(std::ranges::upper_bound(il_insns, addr, {}, &ILInstr::Start))->get();
}

bool FunctionInstructions::MayThrow(ILInstr* il) const {
	switch (il->Kind()) {
	case ILInstr::AllocateObject:
	case ILInstr::AssertBoolean:
	case ILInstr::BoxInt64:
	case ILInstr::CheckStackOverflow:
	case ILInstr::Compare:
	case ILInstr::InitAsync:
	case ILInstr::StoreArrayElement:
	case ILInstr::StoreField:
	case ILInstr::WriteBarrier:
		return false;
	case ILInstr::ToInt:
		return true;
	case ILInstr::Call:
		if (allocatesObject(il) || allocatesClosure(il) || allocatesContext(il) || clonesContext(il) || allocatesRecord(il) || classIdOfListCreatedBy(il) != dart::kIllegalCid)
			return false;
		break;
	default:
		break;
	}
	return std::ranges::any_of(MachineInstructionsOf(il), [](const MachineInstr& instr) { return instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR; });
}

LoadFieldInstr* FunctionInstructions::FieldLoadOf(const SsaValue* value) const {
	auto* load = value->kind == SsaValue::Def ? InstructionOfKindAt<LoadFieldInstr>(value->defAddr, ILInstr::LoadField) : nullptr;
	return load != nullptr && (int)load->dstReg == value->var.reg ? load : nullptr;
}

LoadStaticFieldInstr* FunctionInstructions::StaticFieldLoadOf(const SsaValue* value) const {
	return value->kind == SsaValue::Def ? InstructionOfKindAt<LoadStaticFieldInstr>(value->defAddr, ILInstr::LoadStaticField) : nullptr;
}

// A hash table keeps other small ints where lists and typed data keep their length,
// but code mostly reads several of its fields.
bool FunctionInstructions::ReadsLength(const LoadFieldInstr& load) const {
	const auto offset = [](const LoadFieldInstr& read) -> intptr_t { return (int32_t)read.offset + dart::kHeapObjectTag; };
	const SsaValue* object = ValueReadAt(load.Start(), load.objReg);
	const bool isTypedDataLength = offset(load) == dart::TypedDataBase::length_offset();
	const bool isArgumentsDescriptor = object == nullptr || object->kind == SsaValue::LiveIn;
	if (!load.isKnownSmi || (offset(load) != dart::String::length_offset() && offset(load) != dart::Array::length_offset() && (!isTypedDataLength || isArgumentsDescriptor)))
		return false;
	if (addrsOfLengthLoadsInIndexChecks.contains(load.Start()))
		return true;
	return std::ranges::none_of(All(), [&](const auto& il) {
		auto* other = il->Kind() == ILInstr::LoadField ? static_cast<LoadFieldInstr*>(il) : nullptr;
		if (other == nullptr || offset(*other) == offset(load) || ValueReadAt(other->Start(), other->objReg) != object)
			return false;
		static const std::set<intptr_t> smiFields{ dart::LinkedHashBase::hash_mask_offset(), dart::LinkedHashBase::used_data_offset(), dart::LinkedHashBase::deleted_keys_offset() };
		return (other->isKnownSmi && smiFields.contains(offset(*other))) || (isTypedDataLength && offset(*other) == dart::LinkedHashBase::data_offset());
	});
}

bool FunctionInstructions::MayUnboxDouble(const LoadFieldInstr& load) {
	return load.dstReg.IsDecimal() && load.offset == kFieldOffsetOfDoubleValue;
}

StoreFieldInstr* FunctionInstructions::StoreInBoxedDouble(const SsaValue* value) const {
	const auto store = storeInBoxedDouble.find(value);
	return store != storeInBoxedDouble.end() ? store->second : nullptr;
}

bool FunctionInstructions::IsUnreadBoxedDouble(const SsaValue* value) const {
	const auto* store = StoreInBoxedDouble(value);
	const auto isRead = [&](const auto& read) { return read.second == value && read.first.first != store->Start(); };
	return Function().HasOnlyReturnsWithoutValue() && store != nullptr && value->users.empty()
		&& std::ranges::none_of(reaching.useOf, isRead) && std::ranges::none_of(reaching.registerAtCall, isRead);
}

bool FunctionInstructions::IsBoxedDouble(const SsaValue* value) const {
	const auto* constant = LoadedConstant(value);
	return StoreInBoxedDouble(value) != nullptr || (constant != nullptr && constant->RawTypeId() == dart::kDoubleCid);
}

bool FunctionInstructions::IsBoxedDoubleAt(uint64_t addr, A64::Register reg) const {
	const SsaValue* value = ValueReadAt(addr, reg);
	return value != nullptr && IsBoxedDouble(value);
}

SsaValue* FunctionInstructions::ObjectWithClassReadBy(const ILInstr* il) const {
	switch (il->Kind()) {
	case ILInstr::LoadClassId: return ValueReadAt(il->Start(), static_cast<const LoadClassIdInstr*>(il)->objReg);
	case ILInstr::TestType: return ValueReadAt(il->Start(), TestTypeInstr::instanceReg);
	case ILInstr::InstanceOf: return ValueReadAt(il->Start(), InstanceOfInstr::instanceReg);
	default: return nullptr;
	}
}

bool FunctionInstructions::ReadsClassOf(const SsaValue* object) const {
	return std::ranges::any_of(All(), [&](const auto& il) { return ObjectWithClassReadBy(il) == object; });
}

// The function allocates a boxed double inline, and the one store to it sets its number before anything else reads it.
void FunctionInstructions::findBoxedDoubles() {
	std::set<const SsaValue*> objectsUsedOtherwise;
	for (const auto& il : All()) {
		if (il->Kind() != ILInstr::StoreField)
			continue;
		auto* store = static_cast<StoreFieldInstr*>(il);
		const SsaValue* object = ValueReadAt(store->Start(), store->objReg);
		ILInstr* allocation = object != nullptr ? DefinitionOf(object) : nullptr;
		if (allocation == nullptr || allocation->Kind() != ILInstr::AllocateObject || static_cast<AllocateObjectInstr*>(allocation)->dartCls.Id() != dart::kDoubleCid)
			continue;
		if (!storeInBoxedDouble.emplace(object, store).second || store->offset != kFieldOffsetOfDoubleValue || !store->valReg.IsDecimal())
			objectsUsedOtherwise.insert(object);
	}
	for (const auto& [read, value] : reaching.useOf)
		if (const auto* store = StoreInBoxedDouble(value); store != nullptr && read.first != store->Start() && !AlwaysRunsBefore(store->Start(), read.first))
			objectsUsedOtherwise.insert(value);
	for (const SsaValue* object : objectsUsedOtherwise)
		storeInBoxedDouble.erase(object);
}

SsaValue* FunctionInstructions::ValueReadAt(uint64_t addr, A64::Register reg) const {
	const auto use = reaching.useOf.find({ addr, (int)reg });
	return use != reaching.useOf.end() ? use->second : nullptr;
}

SsaValue* FunctionInstructions::ResultOfCallAt(uint64_t addr) const {
	return reaching.defOf.at({ addr, (int)A64::Register{ dart::CallingConventions::kReturnReg } });
}

const VarValue* FunctionInstructions::LoadedConstant(const SsaValue* value) const {
	ILInstr* load = DefinitionOf(value);
	return load != nullptr && (int)load->GetRegisterLoad().reg == value->var.reg ? load->GetRegisterLoad().value : nullptr;
}

SsaValue* FunctionInstructions::WithoutIntConversion(SsaValue* value) const {
	ILInstr* definition = DefinitionOf(value);
	const auto kind = definition != nullptr ? definition->Kind() : ILInstr::Unknown;
	SsaValue* source = kind == ILInstr::BoxInt64 ? ValueReadAt(definition->Start(), static_cast<BoxInt64Instr*>(definition)->srcReg)
		: kind == ILInstr::LoadInt32 ? ValueReadAt(definition->Start(), static_cast<LoadInt32Instr*>(definition)->srcObjReg)
		: nullptr;
	return source != nullptr ? source : value;
}

std::set<SsaValue*> PossibleValuesOf(std::vector<SsaValue*> pending) {
	std::set<SsaValue*> possible;
	while (!pending.empty()) {
		SsaValue* value = finalReplacement(pending.back());
		pending.pop_back();
		if (possible.insert(value).second && value->kind == SsaValue::Phi)
			std::ranges::copy(value->operands, std::back_inserter(pending));
	}
	return possible;
}

std::set<SsaValue*> FunctionInstructions::ReturnedValues() const {
	const auto returned = reaching.returnOf | std::views::values;
	return PossibleValuesOf({ returned.begin(), returned.end() });
}

DartClass* FunctionInstructions::ClassOfObjectCreatedBy(ILInstr* il) const {
	return il != nullptr && allocatesObject(il) ? App().GetClass(static_cast<CallInstr*>(il)->GetFunction()->ReturnType()) : nullptr;
}

DartClass* FunctionInstructions::ClassOfObjectConstructedBy(CallInstr* call) const {
	const SsaValue* object = FirstArgument(call);
	return object != nullptr ? ClassOfObjectCreatedBy(DefinitionOf(object)) : nullptr;
}

intptr_t FunctionInstructions::ClassIdOfCreatedList(const SsaValue* object) const {
	ILInstr* definition = DefinitionOf(object);
	return definition != nullptr ? classIdOfListCreatedBy(definition) : dart::kIllegalCid;
}

std::optional<dart::RecordShape> FunctionInstructions::ShapeOfRecord(SsaValue* value) const {
	std::optional<dart::RecordShape> shape;
	for (const SsaValue* possible : PossibleValuesOf({ value })) {
		const auto* constant = LoadedConstant(possible);
		if (possible->kind == SsaValue::Phi || (constant != nullptr && constant->RawTypeId() == dart::kNullCid))
			continue;
		std::optional<dart::RecordShape> possibleShape;
		if (const auto& object = dart::Object::Handle(constant != nullptr ? constant->Instance() : dart::Instance::null()); object.IsRecord())
			possibleShape = dart::Record::Cast(object).shape();
		else if (ILInstr* definition = DefinitionOf(possible); definition != nullptr && allocatesRecord(definition))
			possibleShape = ShapeOfRecordCreatedBy(static_cast<CallInstr*>(definition));
		if (!possibleShape || (shape && *shape != *possibleShape))
			return std::nullopt;
		shape = possibleShape;
	}
	return shape;
}

dart::RecordShape FunctionInstructions::ShapeOfRecordCreatedBy(CallInstr* allocation) const {
	const auto registers = *allocation->GetFunction()->AsStub()->ArgumentRegisters();
	if (registers.front() != A64::Register{ dart::AllocateRecordABI::kShapeReg })
		return dart::RecordShape::ForUnnamed(registers.size());
	return dart::RecordShape(static_cast<const VarInteger*>(ConstantReadAt(allocation->Start(), registers.front()))->val >> dart::kSmiTagSize);
}

std::optional<ListLength> FunctionInstructions::LengthOfListCreatedBy(ILInstr* il) const {
	const auto classId = classIdOfListCreatedBy(il);
	const bool isTypedData = dart::IsTypedDataClassId(classId);
	const A64::Register reg = isTypedData ? A64::Register::R4 : A64::Register::R2;
	SsaValue* object = isTypedData || classId == dart::kArrayCid ? ValueReadAt(il->Start(), reg) : nullptr;
	if (object == nullptr)
		return std::nullopt;
	if (const auto immediate = Immediate(LoadedConstant(object)))
		return ListLength{ *immediate >> dart::kSmiTagSize, reg, nullptr };
	return ListLength{ std::nullopt, reg, object };
}

bool FunctionInstructions::StoresObject(const StoreFieldInstr& store) const {
	const SsaValue* object = ValueReadAt(store.Start(), store.objReg);
	const auto offset = (int32_t)store.offset + dart::kHeapObjectTag;
	if (object == nullptr || store.size != dart::kCompressedWordSize || dart::kCompressedWordSize == sizeof(int64_t) || offset % dart::kCompressedWordSize != 0 || dart::IsTypedDataClassId(ClassIdOfCreatedList(object)) || IsReadFromUnboxedField(object))
		return false;
	return offset < dart::UntaggedTypedData::payload_offset() || !ReadsLengthOfTypedData(object);
}

bool FunctionInstructions::IsReadFromUnboxedField(const SsaValue* value) const {
	const auto* load = FieldLoadOf(value);
	// A stack frame, which code reads at negative offsets, holds objects as 64 bits too.
	return load != nullptr && load->size != dart::kCompressedWordSize && (int32_t)load->offset >= 0;
}

// Code reads the length of typed data from elsewhere before it stores an element.
// Other classes can have a field at that offset.
bool FunctionInstructions::ReadsLengthOfTypedData(const SsaValue* object) const {
	return std::ranges::any_of(All(), [&](const auto& il) {
		const auto* load = il->Kind() == ILInstr::LoadField ? static_cast<LoadFieldInstr*>(il) : nullptr;
		return load != nullptr && load->isKnownSmi && (int32_t)load->offset + dart::kHeapObjectTag == dart::TypedDataBase::length_offset() && ValueReadAt(load->Start(), load->objReg) == object;
	});
}

std::optional<int64_t> FunctionInstructions::ConstantIntStoredBy(const StoreFieldInstr& store) const {
	return constantIntStoredAt(store.Start(), store.objReg, store.valReg, store.size);
}

std::optional<int64_t> FunctionInstructions::ConstantIntStoredBy(const StoreArrayElementInstr& store) const {
	return constantIntStoredAt(store.Start(), store.arrReg, store.valReg, store.arrayOp.size);
}

std::optional<int64_t> FunctionInstructions::ConstantIntStoredInTypedData(uint64_t storeAddr, A64::Register valReg, uint32_t size, intptr_t classId) const {
	const auto* value = ValueReadAt(storeAddr, valReg);
	const auto number = Immediate(value != nullptr ? LoadedConstant(value) : ConstantReadAt(storeAddr, valReg));
	// The compiler can store the byte 255 as -1, which a Uint8ClampedList would turn into 0.
	return number && size == 1 && classId != dart::kTypedDataInt8ArrayCid ? (uint8_t)*number : number;
}

std::optional<int64_t> FunctionInstructions::constantIntStoredAt(uint64_t storeAddr, A64::Register objReg, A64::Register valReg, uint32_t size) const {
	const auto* object = ValueReadAt(storeAddr, objReg);
	if (const auto classId = object != nullptr ? ClassIdOfCreatedList(object) : dart::kIllegalCid; dart::IsTypedDataClassId(classId))
		return ConstantIntStoredInTypedData(storeAddr, valReg, size, classId);
	// Without compressed pointers, a field takes 8 bytes whichever way it holds the int.
	if (dart::kCompressedWordSize == sizeof(int64_t))
		return std::nullopt;
	const auto* value = ValueReadAt(storeAddr, valReg);
	const auto immediate = Immediate(value != nullptr ? LoadedConstant(value) : ConstantReadAt(storeAddr, valReg));
	return immediate && size == dart::kCompressedWordSize ? *immediate >> dart::kSmiTagSize : immediate;
}

const VarFunctionObject* FunctionInstructions::FunctionOfClosure(ILInstr* il) const {
	return allocatesClosure(il) ? static_cast<const VarFunctionObject*>(ConstantReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg })) : nullptr;
}

const DartFunction* FunctionInstructions::MethodTornOffBy(ILInstr* il) const {
	const auto* function = FunctionOfClosure(il);
	return function != nullptr ? function->tornOffCode : nullptr;
}

bool FunctionInstructions::CapturesContext(ILInstr* closureAllocation) const {
	const auto* context = ConstantReadAt(closureAllocation->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
	return context == nullptr || context->RawTypeId() != dart::kNullCid;
}

std::optional<CreatedClosure> FunctionInstructions::ClosureCreatedBy(ILInstr* il) const {
	const auto createdBy = [&](ILInstr* allocation) {
		const auto* function = FunctionOfClosure(allocation);
		return function != nullptr ? function->fn : nullptr;
	};
	const auto* closure = createdBy(il);
	if (closure == nullptr)
		return std::nullopt;
	if (!CapturesContext(il))
		return CreatedClosure{ closure, 0 };
	const auto createsItEarlier = [&](const auto& other) { return other->Start() < il->Start() && createdBy(other) == closure && CapturesContext(other); };
	return CreatedClosure{ closure, (int)std::ranges::count_if(All(), createsItEarlier) };
}

SsaValue* FunctionInstructions::ValueOf(const RegisterRead& read) const {
	if (SsaValue* value = ValueReadAt(read.addr, read.reg))
		return value;
	const auto held = reaching.registerAtCall.find({ read.addr, (int)read.reg });
	return held != reaching.registerAtCall.end() ? held->second : nullptr;
}

SsaValue* FunctionInstructions::FirstArgument(ILInstr* call) const {
	const auto& descriptor = dart::Array::Handle(ArgumentsDescriptor(call));
	const bool areAllOnStack = !descriptor.IsNull() && dart::ArgumentsDescriptor(descriptor).Count() == dart::ArgumentsDescriptor(descriptor).Size();
	if (kPassesArgumentsInRegisters && call->Kind() != ILInstr::DynamicCall && !areAllOnStack)
		return ArgumentIn(call, A64::Register::R1);
	const auto slot = SlotOfFirstStackArgument(call);
	if (!slot)
		return nullptr;
	const auto [storeAddr, reg] = reaching.stackArgumentAtCall.at({ call->Start(), *slot });
	return ValueReadAt(storeAddr, A64::Register::Value{ reg });
}

bool FunctionInstructions::IsOnlyUsedBy(const SsaValue* value, const std::set<uint64_t>& instructionAddrs) const {
	const auto isOtherUse = [&](const auto& use) { return use.second == value && !instructionAddrs.contains(use.first.first); };
	const auto isReturned = [&](const auto& returned) { return returned.second == value || (returned.second->kind == SsaValue::Record && std::ranges::count(returned.second->operands, value) != 0); };
	return std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) == 0 && std::ranges::none_of(reaching.useOf, isOtherUse) && std::ranges::none_of(reaching.registerAtCall, isOtherUse)
		&& std::ranges::none_of(reaching.returnOf, isReturned);
}

bool FunctionInstructions::RunsNothingElseBetween(const std::set<uint64_t>& instructionAddrs) const {
	const uint64_t first = *instructionAddrs.begin(), last = *instructionAddrs.rbegin();
	return AlwaysRunTogether(BlockOf(first), BlockOf(last))
		&& !AnyInstructionBetween(first, last, [&](ILInstr* il) { return !instructionAddrs.contains(il->Start()) && callsOrStoresField(il); });
}

std::optional<RegisterRead> FunctionInstructions::ReadOfFactoryTypeArguments(const ILInstr* call) const {
	if (const auto slot = SlotOfTypeArguments(call))
		return ReadOfStackArgument(call, *slot);
	if (kPassesArgumentsInRegisters)
		return RegisterRead{ (uint64_t)call->Start(), A64::Register::R1 };
	const auto slot = SlotOfFirstStackArgument(call);
	return slot ? ReadOfStackArgument(call, *slot) : std::nullopt;
}

bool FunctionInstructions::isReadDirectlyOrThroughPhis(const SsaValue* value) const {
	std::vector<const SsaValue*> holders{ value };
	for (size_t i = 0; i < holders.size(); ++i)
		for (const SsaValue* joined : holders[i]->users)
			if (std::ranges::find(holders, joined) == holders.end())
				holders.push_back(joined);
	const auto readsHolder = [&](const auto& read) { return std::ranges::find(holders, read.second) != holders.end(); };
	return std::ranges::any_of(reaching.useOf, readsHolder) || std::ranges::any_of(reaching.registerAtCall, readsHolder) || std::ranges::any_of(reaching.returnOf, readsHolder);
}

bool FunctionInstructions::AlwaysRunTogether(int earlierBlock, int laterBlock) const {
	int block = earlierBlock;
	while (block != laterBlock && block != -1)
		block = cfg.Ipdom()[block];
	return block == laterBlock && cfg.Dominates(earlierBlock, laterBlock) && loops.InnermostAround(earlierBlock) == loops.InnermostAround(laterBlock);
}

bool FunctionInstructions::MarksLateFieldAsNotSet(const StoreFieldInstr& store) const {
	const auto* value = ValueReadAt(store.Start(), store.valReg);
	const auto* constant = value != nullptr ? LoadedConstant(value) : nullptr;
	return constant != nullptr && constant->RawTypeId() == dart::kSentinelCid;
}

bool FunctionInstructions::ComparesWithSentinel(const CompareInstr& compare) const {
	const auto* constant = compare.rhs.kind == CompareInstr::Operand::Reg ? ConstantReadAt(compare.Start(), compare.rhs.reg) : nullptr;
	return constant != nullptr && constant->RawTypeId() == dart::kSentinelCid;
}

std::optional<int> FunctionInstructions::CatchBlockAfterErrorIn(const ILInstr* il) const {
	const auto caught = std::ranges::find_if(cfg.ReachableCallsInTry(), [&](const ReachableCallInTry& call) { return il->Range().Has(call.addr); });
	return caught != cfg.ReachableCallsInTry().end() ? std::optional(caught->catchBlock) : std::nullopt;
}

bool FunctionInstructions::IsFieldAlwaysSetAfter(const StoreFieldInstr& store) const {
	const auto mayJumpToCatchBlock = [&](ILInstr* il) { return CatchBlockAfterErrorIn(il).has_value(); };
	return std::ranges::any_of(InstructionsBetween(store.End(), il_insns.back()->End()), [&](const auto& il) {
		const auto* laterStore = InstructionOfKindAt<StoreFieldInstr>(il->Start(), ILInstr::StoreField);
		return laterStore != nullptr && laterStore->offset == store.offset && ValueReadAt(laterStore->Start(), laterStore->objReg) == ValueReadAt(store.Start(), store.objReg)
			&& !MarksLateFieldAsNotSet(*laterStore) && AlwaysRunTogether(BlockOf(store.Start()), BlockOf(laterStore->Start())) && !AnyInstructionBetween(store.Start(), laterStore->Start(), mayJumpToCatchBlock);
	});
}

InitializedObject FunctionInstructions::ObjectAllocatedBy(const CallInstr* allocation, const std::function<bool(uint64_t)>& isInOperation) const {
	InitializedObject initialized{ ResultOfCallAt(allocation->Start()), {}, { allocation->Start() } };
	std::set<std::pair<uint64_t, int>> storeTargets;
	for (const auto& il : All()) {
		if ((il->Kind() != ILInstr::StoreField && il->Kind() != ILInstr::WriteBarrier) || isInOperation(il->Start()))
			continue;
		const auto objReg = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il)->objReg : static_cast<WriteBarrierInstr*>(il)->objReg;
		if (ValueReadAt(il->Start(), objReg) == initialized.object)
			storeTargets.insert({ il->Start(), (int)objReg });
	}
	std::set<uint64_t> otherUseAddrs;
	for (const auto* uses : { &reaching.useOf, &reaching.registerAtCall })
		for (const auto& [use, value] : *uses)
			if (value == initialized.object && !storeTargets.contains(use))
				otherUseAddrs.insert(use.first);
	const int firstBlock = BlockOf(allocation->Start());
	for (const SsaValue* joined : initialized.object->users)
		if (joined->block != firstBlock && cfg.Dominates(firstBlock, joined->block) && isReadDirectlyOrThroughPhis(joined))
			otherUseAddrs.insert(blocks[joined->block].startAddr);
	for (const uint64_t addr : storeTargets | std::views::keys)
		if (!AlwaysRunTogether(firstBlock, BlockOf(addr)))
			otherUseAddrs.insert(addr);
	for (const uint64_t addr : storeTargets | std::views::keys) {
		const bool isInCreation = std::ranges::all_of(otherUseAddrs, [&](uint64_t useAddr) { return AlwaysRunsBefore(addr, useAddr); });
		if (isInCreation)
			initialized.instructionAddrs.insert(addr);
		auto* store = InstructionOfKindAt<StoreFieldInstr>(addr, ILInstr::StoreField);
		if (store == nullptr)
			continue;
		const int32_t fieldOffset = (int32_t)store->offset + dart::kHeapObjectTag;
		if (isInCreation)
			initialized.storeOfField[fieldOffset] = store;
		else
			initialized.offsetsSetLater.insert(fieldOffset);
	}
	return initialized;
}

VarValue* FunctionInstructions::ConstantReadAt(uint64_t addr, A64::Register reg) const {
	const auto* store = InstructionOfKindAt<StoreArrayElementInstr>(addr, ILInstr::StoreArrayElement);
	if (store != nullptr && store->constantLoad && store->valReg == reg)
		return store->constantLoad->val.Value();
	const MachineInstr* write = LastWriteOfRegister(reg, addr);
	if (write == nullptr)
		return nullptr;
	// The range of SetupParameters can include the load of a constant.
	const auto il = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Kind() != ILInstr::SetupParameters && il->Range().Has(write->addr); });
	if (il == il_insns.end())
		return nullptr;
	const auto load = (*il)->GetRegisterLoad();
	return load.reg == reg ? load.value : nullptr;
}

const VarValue* FunctionInstructions::ConstantOf(const RegisterRead& read) const {
	static const VarNull null;
	static const VarInteger zero(0, VarValue::NativeInt);
	if (read.reg == A64::Register::ZR)
		return &zero;
	return read.reg == A64::NULL_REG ? &null : ConstantReadAt(read.addr, read.reg);
}

std::optional<RegisterRead> FunctionInstructions::ReadOfStackArgument(const ILInstr* call, int slot) const {
	const auto store = reaching.stackArgumentAtCall.find({ call->Start(), slot });
	return store != reaching.stackArgumentAtCall.end() ? std::optional(RegisterRead{ store->second.first, A64::Register::Value{ store->second.second } }) : std::nullopt;
}

std::optional<RegisterRead> FunctionInstructions::ReadOfArgument(const ILInstr* call, int index) const {
	if (const auto& descriptor = dart::Array::Handle(ArgumentsDescriptor(call)); !descriptor.IsNull()) {
		const dart::ArgumentsDescriptor arguments(descriptor);
		if (index >= arguments.Count() - arguments.Size())
			return ReadOfStackArgument(call, (int)arguments.Count() - 1 - index);
	}
	else if (const auto slot = SlotOfFirstStackArgument(call))
		return ReadOfStackArgument(call, *slot - index);
	return index < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs) ? std::optional(RegisterRead{ (uint64_t)call->Start(), A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[index] } }) : std::nullopt;
}

const VarValue* FunctionInstructions::ArgumentConstant(const ILInstr* call, int index) const {
	const auto read = ReadOfArgument(call, index);
	return read ? ConstantOf(*read) : nullptr;
}

const VarValue* FunctionInstructions::StackArgumentConstant(const ILInstr* call, int slot) const {
	const auto read = ReadOfStackArgument(call, slot);
	return read ? ConstantOf(*read) : nullptr;
}

std::span<const std::unique_ptr<ILInstr>> FunctionInstructions::InstructionsBetween(uint64_t start, uint64_t end) const {
	const auto firstFrom = [&](uint64_t addr) { return std::ranges::lower_bound(il_insns, addr, {}, [](const auto& il) { return il->Start(); }); };
	return { firstFrom(start), firstFrom(end) };
}

std::vector<ILInstr*> FunctionInstructions::InExecutionOrder() const {
	std::vector<int> positionOf(blocks.size());
	for (int position = 0; const int block : cfg.PostOrder() | std::views::reverse)
		positionOf[block] = position++;
	std::map<int, int> unvisitedPreds;
	for (const int block : cfg.PostOrder())
		for (const int pred : cfg.ReachablePredsAndThrowingBlocks(block))
			unvisitedPreds[block] += positionOf[pred] < positionOf[block];
	std::vector<ILInstr*> instructions;
	for (std::set<int> ready{ 0 }; !ready.empty(); ) {
		const int block = ready.extract(ready.begin()).value();
		for (const auto& il : InstructionsIn(block))
			instructions.push_back(il.get());
		for (const int succ : blocks[block].SuccsAndCatchBlocks())
			if (positionOf[block] < positionOf[succ] && --unvisitedPreds[succ] == 0)
				ready.insert(succ);
	}
	return instructions;
}

std::span<const MachineInstr> FunctionInstructions::MachineInstructionsOf(const ILInstr* il) const {
	const auto fromStart = std::span(machineInstrs).subspan(indexOf(il->Start()));
	return { fromStart.begin(), std::ranges::find_if(fromStart, [&](const MachineInstr& instr) { return instr.addr >= il->End(); }) };
}

bool FunctionInstructions::ReadsFlags(const ILInstr* il) const {
	const auto cc = MachineInstructionsOf(il).front().cc;
	return cc != ARM64_CC_INVALID && cc != ARM64_CC_AL;
}

bool FunctionInstructions::MayReturnValue(ILInstr* il) const {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return il->Kind() == ILInstr::GdtCall || il->Kind() == ILInstr::ClosureCall || il->Kind() == ILInstr::DynamicCall || il->Kind() == ILInstr::InstanceOf || il->Kind() == ILInstr::CallLeafRuntime || il->Kind() == ILInstr::FfiCall
		|| (il->Kind() == ILInstr::CallMathFunction && static_cast<CallMathFunctionInstr*>(il)->clobbersRegisters)
		|| (il->Kind() == ILInstr::Call && (callee == nullptr || !callee->IsStub()));
}

bool FunctionInstructions::WritesRegister(ILInstr* il, A64::Register reg) const {
	return reaching.defOf.contains({ il->Start(), (int)reg }) || std::ranges::any_of(MachineInstructionsOf(il), [&](const MachineInstr& instr) { return instr.writes[reg]; });
}

std::set<ILInstr*> FunctionInstructions::LastWritersBefore(uint64_t addr, const std::function<bool(ILInstr*)>& writes) const {
	std::set<ILInstr*> writers;
	std::set<int> visited;
	for (std::vector<std::pair<int, uint64_t>> pending{ { BlockOf(addr), addr } }; !pending.empty(); ) {
		const auto [block, end] = pending.back();
		pending.pop_back();
		const auto instructions = InstructionsBetween(blocks[block].startAddr, end) | std::views::reverse;
		const auto writer = std::ranges::find_if(instructions, [&](const auto& il) { return MayReturnValue(il.get()) || writes(il.get()); });
		if (writer != instructions.end())
			writers.insert(writer->get());
		else if (block == 0 || cfg.IsCatchBlock(block))
			writers.insert(nullptr);
		else
			for (const int pred : cfg.ReachablePreds(block))
				if (visited.insert(pred).second)
					pending.push_back({ pred, cfg.BlockEnd(pred) });
	}
	return writers;
}

std::set<ILInstr*> FunctionInstructions::LastWritersOf(A64::Register reg, uint64_t addr) const {
	return LastWritersBefore(addr, [&](ILInstr* il) { return WritesRegister(il, reg); });
}

// Returns which blocks the block leads to, itself included.
const std::vector<bool>& FunctionInstructions::blocksAfter(int start) const {
	const auto [known, isNew] = knownBlocksAfter.try_emplace(start, blocks.size());
	auto& reached = known->second;
	if (!isNew)
		return reached;
	reached[start] = true;
	for (std::vector<int> pending{ start }; !pending.empty(); ) {
		const int block = pending.back();
		pending.pop_back();
		for (int next : blocks[block].SuccsAndCatchBlocks())
			if (!reached[next]) {
				reached[next] = true;
				pending.push_back(next);
			}
	}
	return reached;
}

// Returns which blocks lead to the block, itself included,
// without going past stopBlock when that is in a loop.
const std::vector<bool>& FunctionInstructions::blocksBefore(int end, int stopBlock) const {
	const bool canRepeatStopBlock = loops.InnermostAround(stopBlock) != nullptr;
	const auto [known, isNew] = knownBlocksBefore.try_emplace({ end, canRepeatStopBlock ? stopBlock : -1 }, blocks.size());
	auto& reached = known->second;
	if (!isNew)
		return reached;
	reached[end] = true;
	for (std::vector<int> pending{ end }; !pending.empty(); ) {
		const int block = pending.back();
		pending.pop_back();
		for (int previous : blocks[block].PredsAndThrowingBlocks())
			if (!reached[previous]) {
				reached[previous] = true;
				if (!canRepeatStopBlock || previous != stopBlock)
					pending.push_back(previous);
			}
	}
	return reached;
}

// Returns whether the function can run the block again without running the other one in between.
bool FunctionInstructions::canRepeatWithout(int block, int other) const {
	const auto [known, isNew] = knownCanRepeatWithout.try_emplace({ block, other });
	if (!isNew)
		return known->second;
	std::vector<bool> reached(blocks.size());
	for (std::vector<int> pending{ block }; !pending.empty() && !reached[block]; ) {
		const int current = pending.back();
		pending.pop_back();
		for (int next : blocks[current].SuccsAndCatchBlocks())
			if (next != other && !reached[next]) {
				reached[next] = true;
				pending.push_back(next);
			}
	}
	return known->second = reached[block];
}

bool FunctionInstructions::AnyInstructionBetween(uint64_t from, uint64_t to, const std::function<bool(ILInstr*)>& predicate) const {
	const int fromBlock = BlockOf(from);
	const int toBlock = BlockOf(to);
	if (fromBlock == toBlock && from < to)
		return std::ranges::any_of(InstructionsBetween(from + 1, to), [&](const auto& il) { return predicate(il.get()); });
	const auto& isAfterFrom = blocksAfter(fromBlock);
	const auto& isBeforeTo = blocksBefore(toBlock, fromBlock);
	const bool toBlockRepeats = canRepeatWithout(toBlock, fromBlock);
	return std::ranges::any_of(std::views::iota(0, (int)blocks.size()), [&](int block) {
		return isAfterFrom[block] && isBeforeTo[block] && std::ranges::any_of(InstructionsIn(block), [&](const auto& il) {
			return (block != fromBlock || il->Start() > from) && (block != toBlock || toBlockRepeats || il->Start() < to) && predicate(il.get());
		});
	});
}

bool FunctionInstructions::AlwaysRunsBefore(uint64_t addr, uint64_t laterAddr) const {
	const int block = BlockOf(addr);
	const int laterBlock = BlockOf(laterAddr);
	if (block == laterBlock)
		return addr < laterAddr;
	return IsReachable(laterAddr) && cfg.Dominates(block, laterBlock)
		&& std::ranges::none_of(cfg.ReachableCallsInTry(), [&](const ReachableCallInTry& call) { return call.block == block && call.addr < addr && blocksBefore(laterBlock, block)[call.catchBlock]; });
}

bool FunctionInstructions::HasStackArguments(const ILInstr* call) const {
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> storesArgumentBefore = [&](int block, uint64_t addr) {
		for (const auto& il : InstructionsBetween(blocks[block].startAddr, addr) | std::views::reverse) {
			if (il->Kind() == ILInstr::MoveArgument)
				return true;
			auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il.get())->GetFunction() : nullptr;
			if (isCall(il.get()) && !(callee != nullptr && callee->IsStub()))
				return false;
		}
		// The stack arguments of a call can be stored in the blocks before its own, when a value among the arguments depends on a condition.
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return visited.insert(pred).second && storesArgumentBefore(pred, cfg.BlockEnd(pred)); });
	};
	return storesArgumentBefore(BlockOf(call->Start()), call->Start());
}

std::optional<int> FunctionInstructions::SlotOfReceiver(const GdtCallInstr* call) const {
	const auto slot = SlotOfFirstStackArgument(call);
	const auto* load = ClassIdLoadReadAt(call->Start(), A64::Register::R0);
	if (!slot || load == nullptr)
		return std::nullopt;
	const auto [storeAddr, reg] = reaching.stackArgumentAtCall.at({ call->Start(), *slot });
	return ValueReadAt(storeAddr, A64::Register::Value{ reg }) == ValueReadAt(load->Start(), load->objReg) ? slot : std::nullopt;
}

std::optional<int> FunctionInstructions::SlotOfFirstStackArgument(const ILInstr* call) const {
	const auto afterLast = reaching.stackArgumentAtCall.lower_bound({ call->Start() + 1, 0 });
	if (afterLast == reaching.stackArgumentAtCall.begin() || std::prev(afterLast)->first.first != call->Start())
		return std::nullopt;
	const int slot = std::prev(afterLast)->first.second - (SlotOfTypeArguments(call) ? 1 : 0);
	return reaching.stackArgumentAtCall.contains({ call->Start(), slot }) ? std::optional(slot) : std::nullopt;
}

dart::ArrayPtr FunctionInstructions::ArgumentsDescriptor(const ILInstr* call) const {
	switch (call->Kind()) {
	case ILInstr::ClosureCall: return static_cast<const ClosureCallInstr*>(call)->argumentsDescriptor;
	case ILInstr::DynamicCall: return static_cast<const DynamicCallInstr*>(call)->argumentsDescriptor;
	default: return ArgumentsDescriptorIn(ConstantReadAt(call->Start(), A64::Register::R4));
	}
}

std::optional<int> FunctionInstructions::SlotOfTypeArguments(const ILInstr* call) const {
	const auto& descriptor = dart::Array::Handle(ArgumentsDescriptor(call));
	if (descriptor.IsNull() || dart::ArgumentsDescriptor(descriptor).TypeArgsLen() == 0)
		return std::nullopt;
	return (int)dart::ArgumentsDescriptor(descriptor).Size();
}

size_t FunctionInstructions::indexOf(uint64_t addr) const {
	return std::ranges::lower_bound(machineInstrs, addr, {}, &MachineInstr::addr) - machineInstrs.begin();
}

const MachineInstr* FunctionInstructions::LastWriteOfRegister(A64::Register reg, uint64_t addr) const {
	if (reg == A64::Register::ZR)
		return nullptr;
	std::map<int, const MachineInstr*> writeReachingBlock;
	return lastWriteOfRegister(reg, BlockOf(addr), indexOf(addr), writeReachingBlock);
}

// writeReachingBlock holds what this returned for the start of each block it went through,
// and nothing while it is still working that out, which a path that returns to the block gets.
const MachineInstr* FunctionInstructions::lastWriteOfRegister(A64::Register reg, int block, size_t endIndex, std::map<int, const MachineInstr*>& writeReachingBlock) const {
	const auto isOfKind = [&](size_t index, ILInstr::ILKind kind) {
		const ILInstr* il = InstructionAt(machineInstrs[index].addr);
		return il != nullptr && il->Kind() == kind;
	};
	for (size_t index = endIndex; index > firstIndexOfBlock[block]; ) {
		const auto& instr = machineInstrs[--index];
		if (instr.writes[reg] && isOfKind(index, ILInstr::RestoreRegister)) {
			const auto saves = [&] { return machineInstrs[index].reads[reg] && isOfKind(index, ILInstr::SaveRegister); };
			while (index > firstIndexOfBlock[block] && !saves())
				--index;
			if (!saves())
				return nullptr;
			continue;
		}
		if (instr.writes[reg])
			return &instr;
		if (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
			return nullptr;
	}
	if (block == 0)
		return nullptr;
	if (const auto known = writeReachingBlock.find(block); known != writeReachingBlock.end())
		return known->second;
	writeReachingBlock[block] = nullptr;
	const MachineInstr* found = nullptr;
	for (int pred : blocks[block].preds) {
		if (cfg.Idom()[pred] == -1)
			continue;
		const MachineInstr* write = lastWriteOfRegister(reg, pred, firstIndexOfBlock[pred + 1], writeReachingBlock);
		if (write == nullptr || (found != nullptr && write != found))
			return nullptr;
		found = write;
	}
	writeReachingBlock[block] = found;
	return found;
}

// Moves, constants and loads from the frame, for example, can write a value that nothing reads.
static bool onlyWritesValuesThatAreRead(const ILInstr* il) {
	if (il == nullptr)
		return false;
	switch (il->Kind()) {
	case ILInstr::LoadField:
	case ILInstr::DecompressPointer:
	case ILInstr::LoadInt32:
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp:
	case ILInstr::BinaryDoubleOp:
		return true;
	default:
		return false;
	}
}

bool FunctionInstructions::IsLeftoverOfCopiedArgument(const ILInstr* call, A64::Register reg) const {
	const auto isArgumentRegister = [](A64::Register candidate) {
		return std::ranges::any_of(dart::DartCallingConvention::kCpuRegistersForArgs, [&](auto argumentReg) { return candidate == A64::Register{ argumentReg }; });
	};
	const auto onlyPredecessor = [&](int block) {
		auto preds = cfg.ReachablePreds(block);
		std::erase_if(preds, [&](int pred) { return cfg.NeedsNoDart(pred) || pred >= block; });
		return preds.size() == 1 ? std::optional(preds.front()) : std::nullopt;
	};
	std::set<int> laterWritten;
	bool isCopied = false;
	bool isReadOtherwise = false;
	size_t endIndex = indexOf(call->Start());
	for (std::optional<int> block = BlockOf(call->Start()); block; block = onlyPredecessor(*block), endIndex = block ? firstIndexOfBlock[*block + 1] : 0)
		for (size_t index = endIndex; index > firstIndexOfBlock[*block]; ) {
			const auto& instr = machineInstrs[--index];
			const auto* move = InstructionOfKindAt<MoveRegInstr>(instr.addr, ILInstr::MoveReg);
			// A move from another argument register can itself be how the compiler passes the value.
			if (instr.writes[reg])
				return isReadOtherwise && (move == nullptr || !isArgumentRegister(move->srcReg));
			if (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return isReadOtherwise;
			isCopied |= move != nullptr && move->srcReg == reg && isArgumentRegister(move->dstReg) && !laterWritten.contains((int)move->dstReg);
			// A copy alone proves nothing: `view.layout(bounds, bounds)` also copies the value.
			isReadOtherwise |= isCopied && move == nullptr && instr.reads[reg] && instr.id != ARM64_INS_CMP && InstructionOfKindAt<StoreFrameSlotInstr>(instr.addr, ILInstr::StoreFrameSlot) == nullptr;
			for (const auto argumentReg : dart::DartCallingConvention::kCpuRegistersForArgs)
				if (instr.writes[A64::Register{ argumentReg }])
					laterWritten.insert((int)A64::Register{ argumentReg });
		}
	return isReadOtherwise;
}

bool FunctionInstructions::IsWrittenOnlyFor(const ILInstr* call, A64::Register reg) const {
	const bool isDispatchCall = call->Kind() == ILInstr::GdtCall;
	bool isBeforeClassIdLoad = false;
	const int block = BlockOf(call->Start());
	const size_t blockStart = firstIndexOfBlock[block];
	// A catch block also moves an exception or stack trace that it doesn't read, so such a move doesn't show that the call takes it.
	const auto movesCaughtObject = [&](size_t index) {
		const auto* move = InstructionOfKindAt<MoveRegInstr>(machineInstrs[index].addr, ILInstr::MoveReg);
		return cfg.IsCatchBlock(block) && move != nullptr && std::ranges::none_of(std::views::iota(blockStart, index), [&](size_t earlier) {
			return machineInstrs[earlier].writes[move->srcReg] || machineInstrs[earlier].id == ARM64_INS_BL || machineInstrs[earlier].id == ARM64_INS_BLR;
		});
	};
	for (size_t index = indexOf(call->Start()); index > blockStart; ) {
		const auto& instr = machineInstrs[--index];
		const auto* il = InstructionAt(instr.addr);
		isBeforeClassIdLoad |= isDispatchCall && il != nullptr && (il->Kind() == ILInstr::LoadClassId || il->Kind() == ILInstr::LoadTaggedClassIdMayBeSmi);
		if (instr.writes[reg])
			return (!movesCaughtObject(index) && (isBeforeClassIdLoad ? onlyWritesValuesThatAreRead(il) : isDispatchCall || (!instr.reads[A64::Register{ CSREG_DART_FP }] && !instr.reads[A64::SP_REG]))) || HoldsValueMadeFor(call, reg);
		if (instr.reads[reg] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
			return false;
	}
	return HoldsValueMadeFor(call, reg);
}

bool FunctionInstructions::canOnlyBeReadBy(const ILInstr* call, A64::Register reg, const ILInstr* writer) const {
	std::set<int> visited;
	for (std::vector<std::pair<int, size_t>> pending{ { BlockOf(writer->Start()), indexOf(writer->End()) } }; !pending.empty(); ) {
		const auto [block, start] = pending.back();
		pending.pop_back();
		const auto rest = std::span(machineInstrs).subspan(start, firstIndexOfBlock[block + 1] - start);
		const auto end = std::ranges::find_if(rest, [&](const MachineInstr& instr) {
			return instr.addr == call->Start() || instr.reads[reg] || instr.writes[reg] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR || instr.id == ARM64_INS_RET;
		});
		if (end == rest.end()) {
			for (const int succ : blocks[block].succs)
				if (visited.insert(succ).second)
					pending.push_back({ succ, firstIndexOfBlock[succ] });
		}
		else if (end->addr != call->Start() && (end->reads[reg] || !end->writes[reg]))
			return false;
	}
	return true;
}

bool FunctionInstructions::HoldsValueMadeFor(const ILInstr* call, A64::Register reg) const {
	const auto writers = LastWritersBefore(call->Start(), [&](ILInstr* il) { return il->Kind() == ILInstr::Call || WritesRegister(il, reg); });
	if (!std::ranges::all_of(writers, [&](const ILInstr* writer) { return writer != nullptr && canOnlyBeReadBy(call, reg, writer); }))
		return false;
	const auto isOnlyLoadOfItsSlot = [&](const ILInstr* writer) {
		return writer->Kind() == ILInstr::LoadFrameSlot && std::ranges::count_if(All(), [&](const auto& il) {
			return il->Kind() == ILInstr::LoadFrameSlot && static_cast<const LoadFrameSlotInstr*>(il)->fpOffset == static_cast<const LoadFrameSlotInstr*>(writer)->fpOffset;
		}) == 1;
	};
	const auto constantIn = [](ILInstr* writer) { return writer->Kind() == ILInstr::LoadValue ? writer->GetRegisterLoad().value : nullptr; };
	const auto isChosenConstant = [&](ILInstr* writer) {
		const auto* constant = constantIn(writer);
		return constant != nullptr && std::ranges::any_of(writers, [&](ILInstr* other) { return constantIn(other) == nullptr || constantIn(other)->ToString() != constant->ToString(); });
	};
	return std::ranges::all_of(writers, [&](ILInstr* writer) { return onlyWritesValuesThatAreRead(writer) || isOnlyLoadOfItsSlot(writer) || isChosenConstant(writer); });
}

// Compiled code doesn't set r0 for nothing, so a value that it leaves there without reading it is the result.
bool ReturnsInR0(const std::vector<MachineInstr>& code) {
	bool maySetV0 = false;
	bool isR0Unread = false;
	for (const auto& instr : code) {
		if (instr.id == ARM64_INS_RET && isR0Unread)
			return true;
		const bool mayJumpOrCall = instr.branchTarget != 0 || instr.id == ARM64_INS_BR || instr.id == ARM64_INS_BLR;
		maySetV0 |= instr.writes[A64::Register::V0] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR;
		if (instr.writes[A64::Register::R0])
			isR0Unread = true;
		else if (instr.reads[A64::Register::R0] || mayJumpOrCall)
			isR0Unread = false;
	}
	return !maySetV0;
}

bool FunctionInstructions::MayHoldValueWrittenSinceCall(A64::Register reg, uint64_t addr, bool heldAtEntry) const {
	const auto returnsInR0 = [](DartFunction& callee) { return callee.GetAnalyzedData() != nullptr && ReturnsInR0(callee.GetAnalyzedData()->machineInstrs); };
	// A type test against several class ids keeps no values in registers, even when it makes no call.
	const auto callAt = [&](const MachineInstr& instr) -> ILInstr* {
		const auto next = std::ranges::upper_bound(il_insns, instr.addr, {}, &ILInstr::Start);
		ILInstr* il = next != il_insns.begin() ? std::prev(next)->get() : nullptr;
		if (il == nullptr || !il->Range().Has(instr.addr))
			return nullptr;
		const bool isBranchWithLink = instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR;
		return il->Kind() == ILInstr::InstanceOf || (isBranchWithLink && (isCall(il) || il->Kind() == ILInstr::InitAsync || il->Kind() == ILInstr::TestType)) ? il : nullptr;
	};
	const auto readsR0After = [&](size_t callIndex) {
		const size_t blockEnd = firstIndexOfBlock[BlockOf(machineInstrs[callIndex].addr) + 1];
		for (size_t index = callIndex + 1; index < blockEnd; ++index) {
			const auto& instr = machineInstrs[index];
			if (instr.reads[A64::Register::R0])
				return true;
			if (instr.writes[A64::Register::R0] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return false;
		}
		return false;
	};
	std::set<int> visited;
	bool isClobberedOnSomePath = false;
	const std::function<bool(int, size_t)> mayHoldValue = [&](int block, size_t endIndex) {
		for (size_t index = endIndex; index > firstIndexOfBlock[block]; ) {
			const auto& instr = machineInstrs[--index];
			if (instr.writes[reg])
				return true;
			auto* call = callAt(instr);
			if (call == nullptr || (cfg.IsSkippable(instr.addr) && call->Kind() != ILInstr::InstanceOf))
				continue;
			auto* callee = call->Kind() == ILInstr::Call ? static_cast<CallInstr*>(call)->GetFunction() : nullptr;
			if (callee != nullptr && callee->IsStub() && callee->AsStub()->KeepsRegisters())
				continue;
			const bool mayReturnDouble = reg == A64::Register::V0 && isCall(call) && !(callee != nullptr && (callee->IsStub() || returnsInR0(*callee->AsFunction()))) && !readsR0After(index);
			isClobberedOnSomePath |= !mayReturnDouble;
			return mayReturnDouble;
		}
		if (block == 0) {
			isClobberedOnSomePath |= !heldAtEntry;
			return heldAtEntry;
		}
		if (!visited.insert(block).second)
			return false;
		if (cfg.IsCatchBlock(block)) {
			const bool holdsStackTrace = reg == A64::Register{ dart::kStackTraceObjectReg };
			isClobberedOnSomePath |= !holdsStackTrace;
			return holdsStackTrace;
		}
		bool mayHoldAfterAnyPred = false;
		for (const int pred : blocks[block].preds)
			if (cfg.Idom()[pred] != -1)
				mayHoldAfterAnyPred |= mayHoldValue(pred, firstIndexOfBlock[pred + 1]);
		return mayHoldAfterAnyPred;
	};
	const bool mayHoldOnSomePath = mayHoldValue(BlockOf(addr), indexOf(addr));
	return mayHoldOnSomePath && !isClobberedOnSomePath;
}

ILInstr* FunctionInstructions::flagsSetterReadBy(const ILInstr* il) const {
	const auto before = std::span(machineInstrs).subspan(0, indexOf(il->Start())).subspan(firstIndexOfBlock[BlockOf(il->Start())]) | std::views::reverse;
	const auto setsFlags = std::ranges::find_if(before, &MachineInstr::writesFlags);
	if (setsFlags == before.end())
		return nullptr;
	const auto next = std::ranges::upper_bound(il_insns, setsFlags->addr, {}, [](const auto& instruction) { return instruction->Start(); });
	return std::prev(next)->get();
}

CompareInstr* FunctionInstructions::CompareReadBy(const ILInstr* il) const {
	ILInstr* compare = flagsSetterReadBy(il);
	return compare != nullptr && compare->Kind() == ILInstr::Compare ? static_cast<CompareInstr*>(compare) : nullptr;
}

CompareDoubleInstr* FunctionInstructions::DoubleCompareReadBy(const ILInstr* il) const {
	ILInstr* compare = flagsSetterReadBy(il);
	return compare != nullptr && compare->Kind() == ILInstr::CompareDouble ? static_cast<CompareDoubleInstr*>(compare) : nullptr;
}

std::optional<int64_t> FunctionInstructions::ImmediateReadAt(uint64_t addr, const CompareInstr::Operand& operand) const {
	if (operand.kind == CompareInstr::Operand::Imm)
		return operand.imm;
	return Immediate(ConstantReadAt(addr, operand.reg));
}

LoadClassIdInstr* FunctionInstructions::ClassIdLoadReadAt(uint64_t addr, A64::Register reg) const {
	const SsaValue* value = ValueReadAt(addr, reg);
	ILInstr* load = value != nullptr ? DefinitionOf(value) : nullptr;
	return load != nullptr && load->Kind() == ILInstr::LoadClassId ? static_cast<LoadClassIdInstr*>(load) : nullptr;
}

std::optional<ClassIdTest> FunctionInstructions::ClassIdTestReadBy(const ILInstr* il, arm64_cc cc) const {
	const CompareInstr* compare = CompareReadBy(il);
	if (compare == nullptr || compare->op != CompareInstr::Op::Cmp || compare->width != 8)
		return std::nullopt;
	if (cc == ARM64_CC_EQ || cc == ARM64_CC_NE) {
		const auto* load = ClassIdLoadReadAt(compare->Start(), compare->lhs.reg);
		const auto classId = load != nullptr ? ImmediateReadAt(compare->Start(), compare->rhs) : std::nullopt;
		return classId ? std::optional(ClassIdTest{ load, compare, *classId, *classId, cc == ARM64_CC_NE }) : std::nullopt;
	}
	if (cc != ARM64_CC_LS && cc != ARM64_CC_HI)
		return std::nullopt;
	// An unsigned comparison after subtracting the first class id of a range tests both its ends.
	const MachineInstr* write = LastWriteOfRegister(compare->lhs.reg, compare->Start());
	const auto* subtraction = write != nullptr ? InstructionOfKindAt<BinaryOpInstr>(write->addr, ILInstr::BinaryOp) : nullptr;
	if (subtraction == nullptr || (subtraction->op != BinaryOpInstr::Op::Sub && subtraction->op != BinaryOpInstr::Op::Add))
		return std::nullopt;
	const auto* load = ClassIdLoadReadAt(subtraction->Start(), subtraction->lhs.reg);
	const auto offset = load != nullptr ? ImmediateReadAt(subtraction->Start(), subtraction->rhs) : std::nullopt;
	const auto lastOffset = offset ? ImmediateReadAt(compare->Start(), compare->rhs) : std::nullopt;
	if (!lastOffset)
		return std::nullopt;
	const int64_t firstId = subtraction->op == BinaryOpInstr::Op::Sub ? *offset : -*offset;
	return ClassIdTest{ load, subtraction, firstId, firstId + *lastOffset, cc == ARM64_CC_HI };
}

SwitchedInt FunctionInstructions::IntSwitchedOnBy(const JumpThroughTableInstr* jump) const {
	SsaValue* index = ValueReadAt(jump->Start(), jump->indexReg);
	SsaValue* number = WithoutIntConversion(index);
	if (number == index)
		return { index, 0, {} };
	const auto* definition = DefinitionOf(number);
	const auto* calculation = definition != nullptr && definition->Kind() == ILInstr::BinaryOp ? static_cast<const BinaryOpInstr*>(definition) : nullptr;
	const bool isAddition = calculation != nullptr && calculation->op == BinaryOpInstr::Op::Add;
	const bool isCalculated = (isAddition || (calculation != nullptr && calculation->op == BinaryOpInstr::Op::Sub)) && calculation->width == sizeof(int64_t) && calculation->lhs.kind == CompareInstr::Operand::Reg;
	const auto constant = isCalculated ? ImmediateReadAt(calculation->Start(), calculation->rhs) : std::nullopt;
	SsaValue* value = constant ? ValueReadAt(calculation->Start(), calculation->lhs.reg) : nullptr;
	if (value == nullptr)
		return { number, 0, { index->defAddr } };
	return { value, isAddition ? -*constant : *constant, { index->defAddr, calculation->Start() } };
}

std::optional<RangeCheck> FunctionInstructions::RangeCheckAtEndOf(int block, int next, SsaValue* number) const {
	if (!blocks[block].branch || blocks[block].succs[0] == next)
		return std::nullopt;
	const auto* branch = static_cast<const ConditionalBranchInstr*>(InstructionAt(blocks[block].branch->terminatorAddr));
	const auto isNumber = [&](SsaValue* value) { return value != nullptr && WithoutIntConversion(value) == WithoutIntConversion(number); };
	constexpr int64_t lowest = std::numeric_limits<int64_t>::min();
	constexpr int64_t highest = std::numeric_limits<int64_t>::max();
	if (branch->form == ConditionalBranchInstr::Form::Tbnz && branch->bit == 63)
		return isNumber(ValueReadAt(branch->Start(), branch->reg)) ? std::optional(RangeCheck{ 0, highest, { branch->Start() } }) : std::nullopt;
	const auto* compare = CompareReadBy(branch);
	const bool comparesWithNegative = compare != nullptr && compare->op == CompareInstr::Op::Cmn;
	const auto immediate = comparesWithNegative || (compare != nullptr && compare->op == CompareInstr::Op::Cmp) ? ImmediateReadAt(compare->Start(), compare->rhs) : std::nullopt;
	if (!immediate || !isNumber(ValueReadAt(compare->Start(), compare->lhs.reg)))
		return std::nullopt;
	const bool isSmi = compare->width != sizeof(int64_t);
	if (isSmi && IsSetAsUnboxedInt(*this, ValueReadAt(compare->Start(), compare->lhs.reg)))
		return std::nullopt;
	const int64_t constant = comparesWithNegative ? -*immediate : *immediate;
	const int64_t limit = isSmi ? constant >> dart::kSmiTagSize : constant;
	switch (branch->cc) {
	case ARM64_CC_LT: return RangeCheck{ limit, highest, { compare->Start(), branch->Start() } };
	case ARM64_CC_GT: return RangeCheck{ lowest, limit, { compare->Start(), branch->Start() } };
	default: return std::nullopt;
	}
}

std::optional<bool> FunctionInstructions::IsCheckedToBeNumber(const SsaValue* object, uint64_t addr) const {
	for (const auto& il : All()) {
		if (il->Kind() != ILInstr::ConditionalBranch)
			continue;
		const auto* branch = static_cast<const ConditionalBranchInstr*>(il);
		const auto test = ClassIdTestReadBy(branch, branch->cc);
		if (!test || ValueReadAt(test->load->Start(), test->load->objReg) != object)
			continue;
		const bool isForNumber = test->firstId >= dart::kSmiCid && test->lastId == dart::kDoubleCid;
		const bool isForOtherClass = test->lastId < dart::kSmiCid || test->firstId > dart::kDoubleCid;
		const int blockAfterCheck = BlockOf(test->holdsOutsideRange ? branch->falseTarget : branch->trueTarget);
		if ((isForNumber || isForOtherClass) && blocks[blockAfterCheck].preds.size() == 1 && cfg.Dominates(blockAfterCheck, BlockOf(addr)))
			return isForNumber;
	}
	return std::nullopt;
}

bool FunctionInstructions::IsNestedSelect(const SelectInstr* select) const {
	const auto readsSelect = [&](uint64_t addr, A64::Register reg) {
		const SsaValue* value = ValueReadAt(addr, reg);
		const ILInstr* definition = value != nullptr ? DefinitionOf(value) : nullptr;
		return definition != nullptr && definition->Kind() == ILInstr::Select;
	};
	const CompareInstr* compare = CompareReadBy(select);
	return readsSelect(select->Start(), select->trueVal.reg) || readsSelect(select->Start(), select->falseVal.reg)
		|| (compare != nullptr && (readsSelect(compare->Start(), compare->lhs.reg) || readsSelect(compare->Start(), compare->rhs.reg)));
}

std::vector<SsaValue*> FunctionInstructions::ValuesInFirstOperand(const ConditionalBranchInstr* branch) const {
	const auto* compare = CompareReadBy(branch);
	const auto* compareDouble = DoubleCompareReadBy(branch);
	const bool readsRegister = branch->form != ConditionalBranchInstr::Form::Flags;
	if (!readsRegister && compare == nullptr && compareDouble == nullptr)
		return {};
	std::vector<SsaValue*> values;
	SsaValue* value = readsRegister ? ValueReadAt(branch->Start(), branch->reg) : compare != nullptr ? ValueReadAt(compare->Start(), compare->lhs.reg) : ValueReadAt(compareDouble->Start(), compareDouble->lhsReg);
	while (value != nullptr) {
		values.push_back(value);
		const ILInstr* definition = DefinitionOf(value);
		A64::Register operand;
		switch (definition != nullptr ? definition->Kind() : ILInstr::Unknown) {
		case ILInstr::BoxInt64: operand = static_cast<const BoxInt64Instr*>(definition)->srcReg; break;
		case ILInstr::LoadInt32: operand = static_cast<const LoadInt32Instr*>(definition)->srcObjReg; break;
		case ILInstr::LoadClassId: operand = static_cast<const LoadClassIdInstr*>(definition)->objReg; break;
		case ILInstr::LoadField: operand = static_cast<const LoadFieldInstr*>(definition)->objReg; break;
		case ILInstr::BinaryOp: operand = static_cast<const BinaryOpInstr*>(definition)->lhs.reg; break;
		default: return values;
		}
		value = ValueReadAt(definition->Start(), operand);
	}
	return values;
}

std::optional<IndexComparison> FunctionInstructions::IndexComparisonAtEndOf(int block) const {
	auto* branch = InstructionOfKindAt<ConditionalBranchInstr>(InstructionsIn(block).back()->Start(), ILInstr::ConditionalBranch);
	if (branch == nullptr || branch->form != ConditionalBranchInstr::Form::Flags || branch->cc != ARM64_CC_HS)
		return std::nullopt;
	const auto* compare = CompareReadBy(branch);
	if (compare == nullptr || compare->op != CompareInstr::Op::Cmp || compare->width != sizeof(int64_t) || compare->rhs.kind != CompareInstr::Operand::Reg)
		return std::nullopt;
	const auto errorInstructions = InstructionsIn(BlockOf(branch->trueTarget));
	const auto throwingCall = std::ranges::find_if(errorInstructions, [](const auto& il) {
		return IsCallTo(il.get(), "RangeErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "RangeErrorSharedWithFPURegsStub");
	});
	return throwingCall != errorInstructions.end() ? std::optional(IndexComparison{ compare, branch, throwingCall->get() }) : std::nullopt;
}

std::optional<WritableCheck> FunctionInstructions::WritableCheckAtEndOf(int block) const {
	const auto* branch = InstructionOfKindAt<ConditionalBranchInstr>(InstructionsIn(block).back()->Start(), ILInstr::ConditionalBranch);
	const auto errorInstructions = branch != nullptr ? InstructionsIn(BlockOf(branch->trueTarget)) : std::span<const std::unique_ptr<ILInstr>>{};
	if (errorInstructions.empty() || errorInstructions.back()->Kind() != ILInstr::ThrowRuntimeError || static_cast<const ThrowRuntimeErrorInstr*>(errorInstructions.back().get())->runtimeEntry != "WriteError")
		return std::nullopt;
	const auto* test = branch->form == ConditionalBranchInstr::Form::Flags ? CompareReadBy(branch) : nullptr;
	const auto* tagsLoad = test != nullptr ? LastWriteOfRegister(test->lhs.reg, test->Start()) : LastWriteOfRegister(branch->reg, branch->Start());
	std::set<uint64_t> addrs{ tagsLoad->addr, branch->Start() };
	if (test != nullptr)
		addrs.insert(test->Start());
	for (const auto& il : errorInstructions)
		addrs.insert(il->Start());
	const auto [pushAddr, objectReg] = reaching.stackArgumentAtCall.at({ errorInstructions.back()->Start(), 1 });
	return WritableCheck{ ValueReadAt(pushAddr, A64::Register::Value(objectReg)), addrs };
}

void FunctionInstructions::findLengthLoadsInIndexChecks() {
	for (int block = 0; block < (int)blocks.size(); ++block) {
		const auto comparison = IndexComparisonAtEndOf(block);
		SsaValue* length = comparison ? ValueReadAt(comparison->compare->Start(), comparison->compare->rhs.reg) : nullptr;
		if (const auto* load = length != nullptr ? FieldLoadOf(WithoutIntConversion(length)) : nullptr)
			addrsOfLengthLoadsInIndexChecks.insert(load->Start());
	}
}

std::optional<EqualityBranch> FunctionInstructions::EqualityBranchAtEndOf(int block) const {
	const auto& condition = blocks[block].branch;
	if (!condition || !condition->resolved)
		return std::nullopt;
	auto* branch = static_cast<ConditionalBranchInstr*>(InstructionAt(condition->terminatorAddr));
	if (branch->form != ConditionalBranchInstr::Form::Flags || (branch->cc != ARM64_CC_EQ && branch->cc != ARM64_CC_NE))
		return std::nullopt;
	CompareInstr* compare = CompareReadBy(branch);
	if (compare->op != CompareInstr::Op::Cmp)
		return std::nullopt;
	return EqualityBranch{ compare, branch->cc == ARM64_CC_EQ ? branch->trueTarget : branch->falseTarget };
}

std::vector<uint64_t> FunctionInstructions::NullComparisonsOf(const SsaValue* value) const {
	std::vector<uint64_t> addrs;
	for (const auto& il : All()) {
		auto* compare = il->Kind() == ILInstr::Compare ? static_cast<CompareInstr*>(il) : nullptr;
		if (compare != nullptr && compare->op == CompareInstr::Op::Cmp && compare->rhs.IsNull() && ValueReadAt(compare->Start(), compare->lhs.reg) == value)
			addrs.push_back(compare->Start());
	}
	return addrs;
}

std::optional<NullCheck> FunctionInstructions::NullCheckAtEndOf(int block) const {
	const auto branch = EqualityBranchAtEndOf(block);
	if (!branch || !branch->compare->rhs.IsNull())
		return std::nullopt;
	SsaValue* value = ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg);
	const int errorBlock = BlockOf(branch->targetWhereEqual);
	if (value == nullptr || blocks[errorBlock].preds != std::vector{ block })
		return std::nullopt;
	const auto errorInstructions = InstructionsIn(errorBlock);
	const auto throwingCall = std::ranges::find_if(errorInstructions, [](const auto& il) {
		return IsCallTo(il.get(), "NullCastErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "NullCastErrorSharedWithFPURegsStub")
			|| IsCallTo(il.get(), "NullErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "NullErrorSharedWithFPURegsStub");
	});
	if (throwingCall == errorInstructions.end())
		return std::nullopt;
	return NullCheck{ value, branch->compare->Start(), { branch->compare->Start(), blocks[block].branch->terminatorAddr, (*throwingCall)->Start() } };
}

#include "pch.h"
#include "EvaluationOrder.h"
#include "AsmWriter.h"
#include "DartFnBase.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "Operation.h"
#include <algorithm>
#include <iterator>
#include <ranges>

static size_t timesInDartOf(const Operation& operation, const SsaValue* value) {
	return std::ranges::count(operation.ReadValues(), value);
}

static void addMissing(std::vector<const Operation*>& operations, const std::vector<const Operation*>& added) {
	std::ranges::copy_if(added, std::back_inserter(operations), [&](const Operation* operation) { return std::ranges::find(operations, operation) == operations.end(); });
}

EvaluationOrder::EvaluationOrder(const FunctionInstructions& code, const Operations& operations, FunctionContexts& contexts, const ShownAssembly& shown, bool writesIntCalculations)
	: code(code), operations(operations), contexts(contexts), shown(shown), writesIntCalculations(writesIntCalculations), uint32Calculations(code) {
	for (const auto& [read, value] : code.Reaching().useOf)
		readAddrsOfValue[value].push_back(read.first);
}

SsaValue* EvaluationOrder::CalculationResult(const ILInstr* il) const {
	A64::Register dstReg;
	switch (il->Kind()) {
	case ILInstr::BinaryDoubleOp:
		dstReg = static_cast<const BinaryDoubleOpInstr*>(il)->dstReg;
		break;
	case ILInstr::CallMathFunction:
		dstReg = static_cast<const CallMathFunctionInstr*>(il)->dstReg;
		break;
	case ILInstr::ToInt:
		dstReg = static_cast<const ToIntInstr*>(il)->dstReg;
		break;
	default:
		return isWrittenAsOperand(il) ? nullptr : WritableCalculatedInt(il);
	}
	const auto result = code.Reaching().defOf.find({ il->Start(), (int)dstReg });
	return result != code.Reaching().defOf.end() ? result->second : nullptr;
}

bool EvaluationOrder::isWrittenAsOperand(const ILInstr* il) const {
	if (il->Kind() == ILInstr::UnaryOp && static_cast<const UnaryOpInstr*>(il)->op == UnaryOpInstr::Op::SignExtendInt32)
		return WritableCalculatedInt(il) != nullptr;
	const auto* calculation = il->Kind() == ILInstr::BinaryOp && WritableCalculatedInt(il) != nullptr ? static_cast<const BinaryOpInstr*>(il) : nullptr;
	return calculation != nullptr && uint32Calculations.OnlyClearsHigherBits(calculation) && !uint32Calculations.NeedsMask(calculation);
}

std::vector<uint64_t> EvaluationOrder::ReadAddrs(const SsaValue* value) const {
	const auto readAddrs = readAddrsOfValue.find(value);
	return readAddrs != readAddrsOfValue.end() ? readAddrs->second : std::vector<uint64_t>{};
}

std::vector<uint64_t> EvaluationOrder::UseAddrs(const SsaValue* value, bool includesPossibleLeftovers) const {
	std::vector<uint64_t> addrs;
	std::vector<const Operation*> readingOperations;
	const auto& reaching = code.Reaching();
	if (const auto readAddrs = readAddrsOfValue.find(value); readAddrs != readAddrsOfValue.end())
		for (const uint64_t readAddr : readAddrs->second) {
			const auto computed = valuesComputedFromReadAt(readAddr);
			for (const SsaValue* computedValue : computed) {
				if (computedValue == value)
					continue;
				std::ranges::copy(UseAddrs(computedValue, includesPossibleLeftovers), std::back_inserter(addrs));
				if (std::ranges::count(computedValue->users, nullptr, &SsaValue::replacedBy) != 0)
					addrs.push_back(readAddr);
			}
			if (!computed.empty() && !shown.addrs.contains(readAddr))
				continue;
			if (RunsLateFieldInitializer(code.InstructionAt(readAddr)))
				continue;
			const auto containing = operations.AllContaining(readAddr);
			addMissing(readingOperations, containing);
			if (containing.empty())
				addrs.push_back(readAddr);
		}
	for (const auto* operation : readingOperations)
		addrs.insert(addrs.end(), std::max<size_t>(1, timesInDartOf(*operation, value)), operation->StatementAddr());
	for (const auto& [use, usedValue] : reaching.registerAtCall)
		if (usedValue == value && (includesPossibleLeftovers || !reaching.possibleLeftovers.contains(use)))
			addrs.push_back(use.first);
	for (const auto& [use, usedValue] : reaching.possiblyReadRegisterAt)
		if (usedValue == value && shown.addrs.contains(use.first))
			addrs.push_back(use.first);
	for (const auto& [returnAddr, returnedValue] : reaching.returnOf)
		if (returnedValue == value || (returnedValue->kind == SsaValue::Record && std::ranges::count(returnedValue->operands, value) != 0))
			addrs.push_back(returnAddr);
	for (const SsaValue* held : operations.ValuesHeldBy(value))
		std::ranges::copy(UseAddrs(held, includesPossibleLeftovers), std::back_inserter(addrs));
	return addrs;
}

std::vector<uint64_t> EvaluationOrder::EndsOfPathsJoining(const SsaValue* value) const {
	std::vector<uint64_t> addrs;
	for (const auto* user : value->users)
		if (user->kind == SsaValue::Phi && user->replacedBy == nullptr) {
			const auto ends = code.Cfg().EndsOfPathsInto(user->block);
			for (size_t i = 0; i < ends.size(); ++i)
				if (finalReplacement(user->operands[i]) == value)
					addrs.push_back(ends[i]);
		}
	// A field that is read from the value is checked by itself.
	for (const uint64_t readAddr : ReadAddrs(value))
		if (code.InstructionAt(readAddr)->Kind() != ILInstr::LoadField)
			for (const SsaValue* computedValue : valuesComputedFromReadAt(readAddr))
				if (computedValue != value)
					std::ranges::copy(EndsOfPathsJoining(computedValue), std::back_inserter(addrs));
	return addrs;
}

bool EvaluationOrder::IsUsedOnceInItsLoop(const SsaValue* value) const {
	const auto useAddrs = UseAddrs(value);
	const auto isInOtherLoop = [&](uint64_t addr) { return code.AllLoops().InnermostAround(code.BlockOf(addr)) != code.AllLoops().InnermostAround(code.BlockOf(value->defAddr)); };
	return useAddrs.size() + std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) == 1 && std::ranges::none_of(useAddrs, isInOtherLoop);
}

bool EvaluationOrder::isReceiverOfCall(const std::pair<uint64_t, int>& callAndRegister) const {
	const auto& [addr, reg] = callAndRegister;
	auto* call = code.InstructionOfKindAt<CallInstr>(addr, ILInstr::Call);
	return call != nullptr && reg == A64::Register::R1 && !call->GetFunction()->AsFunction()->IsStatic() && ConstructedObject(code, call) == nullptr && !code.HasStackArguments(call);
}

size_t EvaluationOrder::TimesRead(const SsaValue* value) const {
	size_t readCount = std::ranges::count(value->users, nullptr, &SsaValue::replacedBy);
	std::vector<const Operation*> readingOperations;
	if (const auto readAddrs = readAddrsOfValue.find(value); readAddrs != readAddrsOfValue.end())
		for (const uint64_t readAddr : readAddrs->second) {
			ILInstr* reader = code.InstructionAt(readAddr);
			const bool isConversion = ConvertsInt(reader) || reader->Kind() == ILInstr::Int64ToDouble;
			if (const auto containing = operations.AllContaining(readAddr); !containing.empty() && !isConversion) {
				addMissing(readingOperations, containing);
				continue;
			}
			const auto* binary = code.InstructionOfKindAt<BinaryDoubleOpInstr>(readAddr, ILInstr::BinaryDoubleOp);
			const size_t timesInExpression = binary != nullptr && binary->lhsReg == binary->rhsReg ? 2 : 1;
			auto computed = CalculationResult(reader) == nullptr ? valuesComputedFromReadAt(readAddr) : std::vector<const SsaValue*>{};
			const auto loaded = reader->Kind() == ILInstr::LoadField ? code.Reaching().defOf.find({ readAddr, (int)static_cast<LoadFieldInstr*>(reader)->dstReg }) : code.Reaching().defOf.end();
			if (loaded != code.Reaching().defOf.end())
				computed = { loaded->second };
			if (std::ranges::count(computed, value) != 0)
				continue;
			size_t timesExpressionRead = 0;
			for (const SsaValue* computedValue : computed)
				timesExpressionRead += TimesRead(computedValue);
			readCount += timesInExpression * std::max<size_t>(1, timesExpressionRead);
		}
	for (const auto* operation : readingOperations)
		readCount += timesInDartOf(*operation, value);
	readCount += std::ranges::count(std::views::values(code.Reaching().returnOf), value);
	readCount += std::ranges::count_if(code.Reaching().registerAtCall, [&](const auto& held) { return held.second == value && (code.Reaching().possibleLeftovers.contains(held.first) || isReceiverOfCall(held.first)); });
	readCount += std::ranges::count_if(code.Reaching().possiblyReadRegisterAt, [&](const auto& held) { return held.second == value && shown.addrs.contains(held.first.first); });
	for (const SsaValue* held : operations.ValuesHeldBy(value))
		readCount += TimesRead(held);
	return readCount;
}

// A conversion to int throws for NaN and infinity, so it doesn't move into a branch or past a call or store.
// Calls and stores can change the length of a map or set, so it doesn't move past them.
bool EvaluationOrder::IsWrittenWhereRead(ILInstr* calculation) const {
	const auto* result = CalculationResult(calculation);
	const bool staysInPlace = calculation->Kind() == ILInstr::ToInt || MapOrSetWithLengthFrom(code, calculation) != nullptr;
	return result != nullptr && IsReadOnce(result) && (!staysInPlace || ReachesAnyBeforeFieldChange(calculation->Start(), UseAddrs(result)));
}

std::vector<const SsaValue*> EvaluationOrder::valuesComputedFromReadAt(uint64_t readAddr) const {
	std::vector<const SsaValue*> computed;
	const auto add = [&](uint64_t addr, A64::Register reg) {
		if (const auto def = code.Reaching().defOf.find({ addr, (int)reg }); def != code.Reaching().defOf.end())
			computed.push_back(def->second);
	};
	ILInstr* il = code.InstructionAt(readAddr);
	// The result of an assembly line gets a variable,
	// except an int conversion, which is written as `unboxed(…)` or `boxed(…)` at each use.
	if (shown.addrs.contains(readAddr) && !ConvertsInt(il))
		return computed;
	if (const SsaValue* result = CalculationResult(il)) {
		if (IsWrittenWhereRead(il))
			computed.push_back(result);
		return computed;
	}
	switch (il->Kind()) {
	case ILInstr::Call:
		if (code.MethodTornOffBy(il) != nullptr && IsUsedOnceInItsLoop(code.ResultOfCallAt(readAddr)))
			computed.push_back(code.ResultOfCallAt(readAddr));
		break;
	case ILInstr::BoxInt64:
		add(readAddr, static_cast<BoxInt64Instr*>(il)->objReg);
		break;
	case ILInstr::LoadInt32:
		add(readAddr, static_cast<LoadInt32Instr*>(il)->dstReg);
		break;
	case ILInstr::LoadClassId:
		add(readAddr, static_cast<LoadClassIdInstr*>(il)->cidReg);
		break;
	case ILInstr::NegateDouble:
		add(readAddr, static_cast<NegateDoubleInstr*>(il)->dstReg);
		break;
	case ILInstr::Int64ToDouble:
		add(readAddr, static_cast<Int64ToDoubleInstr*>(il)->dstReg);
		break;
	case ILInstr::ConvertFloat32:
		add(readAddr, static_cast<ConvertFloat32Instr*>(il)->dstReg);
		break;
	case ILInstr::LoadField:
		if (FunctionInstructions::MayUnboxDouble(*static_cast<LoadFieldInstr*>(il)))
			add(readAddr, static_cast<LoadFieldInstr*>(il)->dstReg);
		break;
	case ILInstr::StoreField:
		if (const SsaValue* object = code.ValueReadAt(readAddr, static_cast<StoreFieldInstr*>(il)->objReg); object != nullptr && code.StoreInBoxedDouble(object) == il)
			computed.push_back(object);
		break;
	case ILInstr::UnaryOp:
		if (isWrittenAsOperand(il))
			add(readAddr, static_cast<UnaryOpInstr*>(il)->dstReg);
		break;
	case ILInstr::BinaryOp:
		if (NegatesBool(code, static_cast<BinaryOpInstr*>(il)) || SelectedSmiFrom(code, il) || isWrittenAsOperand(il)) {
			add(readAddr, static_cast<BinaryOpInstr*>(il)->dstReg);
			break;
		}
		[[fallthrough]];
	case ILInstr::Select:
	case ILInstr::Compare:
	case ILInstr::CompareDouble:
		for (const auto& reader : code.InstructionsBetween(readAddr, code.Cfg().BlockEnd(code.BlockOf(readAddr)))) {
			auto* select = reader->Kind() == ILInstr::Select ? static_cast<SelectInstr*>(reader.get()) : nullptr;
			if (select == nullptr || code.IsNestedSelect(select))
				continue;
			const auto classIdTest = code.ClassIdTestReadBy(select, select->cc);
			if (select == il || code.CompareReadBy(select) == il || code.DoubleCompareReadBy(select) == il || (classIdTest && classIdTest->classIdReader == il))
				add(select->Start(), select->dstReg);
		}
		break;
	default:
		break;
	}
	return computed;
}

bool EvaluationOrder::MayChangeFieldsBetween(uint64_t from, uint64_t to) const {
	const auto* operation = operations.WrittenAt(to);
	return code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
		return mayChangeFields(il) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start()));
	});
}

bool EvaluationOrder::ReachesAnyBeforeFieldChange(uint64_t from, const std::vector<uint64_t>& addrs) const {
	std::set<int> visited;
	for (std::optional<int> block = code.BlockOf(from); block && visited.insert(*block).second; ) {
		if (std::ranges::any_of(addrs, [&](uint64_t addr) { return code.BlockOf(addr) == *block && !MayChangeFieldsBetween(from, addr); }))
			return true;
		auto next = code.Cfg().Blocks()[*block].succs;
		std::erase_if(next, [&](int succ) { return code.Cfg().EndsInThrowingStubCall(succ); });
		const int join = code.Cfg().Ipdom()[*block];
		block = next.size() == 1 ? std::optional(next.front()) : join != -1 ? std::optional(join) : std::nullopt;
	}
	return false;
}

bool EvaluationOrder::MayChangeBefore(uint64_t addr, ILInstr* load) const {
	return mayChangeBetween(load->Start(), addr, load);
}

bool EvaluationOrder::mayChangeBetween(uint64_t from, uint64_t to, ILInstr* load) const {
	if (from == to)
		return false;
	return load->Kind() == ILInstr::LoadStaticField ? mayChangeBetween(from, to, static_cast<LoadStaticFieldInstr*>(load)) : mayChangeBetween(from, to, static_cast<LoadFieldInstr*>(load));
}

bool EvaluationOrder::mayChangeBetween(uint64_t from, uint64_t to, const LoadStaticFieldInstr* load) const {
	return code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
		if (il->Kind() == ILInstr::StoreStaticField)
			return static_cast<StoreStaticFieldInstr*>(il)->fieldOffset == load->fieldOffset;
		return il->Kind() != ILInstr::StoreField && callsOrStoresField(il);
	});
}

// Stores to contexts only change captured variables.
bool EvaluationOrder::mayChangeBetween(uint64_t from, uint64_t to, LoadFieldInstr* load) const {
	const auto variable = contexts.VariableAt(load);
	if (variable && variable->isFinal)
		return false;
	const SsaValue* readObject = code.ValueReadAt(load->Start(), load->objReg);
	const intptr_t createdListCid = readObject != nullptr ? code.ClassIdOfCreatedList(readObject) : dart::kIllegalCid;
	const bool readsElement = createdListCid != dart::kIllegalCid && createdListCid != dart::kGrowableObjectArrayCid;
	return code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
		if (il->Kind() == ILInstr::StoreArrayElement)
			return readsElement && mayChangeFields(il);
		if (il->Kind() != ILInstr::StoreField)
			return callsOrStoresField(il);
		auto* store = static_cast<StoreFieldInstr*>(il);
		SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
		return variable ? store->offset == load->offset && contexts.MayBeContext(object) : mayChangeFields(il) && !contexts.IsContext(object);
	});
}

bool EvaluationOrder::MayChangeBeforeRead(const SsaValue* value, ILInstr* load, std::optional<uint64_t> readAddr) const {
	auto readAddrs = readAddr ? std::vector{ *readAddr } : UseAddrs(value);
	if (!readAddr)
		std::ranges::copy(EndsOfPathsJoining(value), std::back_inserter(readAddrs));
	return std::ranges::any_of(readAddrs, [&](uint64_t addr) { return mayChangeBetween(value->defAddr, addr, load); });
}

bool EvaluationOrder::IsComparedWithSentinel(const SsaValue* value) const {
	return std::ranges::any_of(ReadAddrs(value), [&](uint64_t addr) {
		const auto* compare = code.InstructionOfKindAt<CompareInstr>(addr, ILInstr::Compare);
		return compare != nullptr && code.ComparesWithSentinel(*compare);
	});
}

bool EvaluationOrder::IsJoinedOrUsedAfter(uint64_t addr, const SsaValue* value) const {
	return std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0 || std::ranges::any_of(UseAddrs(value), [&](uint64_t use) { return use >= addr; });
}

bool EvaluationOrder::KeepsOrderWhereUsed(const LateFieldRead& read, const SsaValue* value, const std::set<uint64_t>& loadsOfValue) const {
	// Don't move the read into a try whose catch would then handle its error.
	const auto movesIntoTry = [&](uint64_t use) {
		const auto& callsInTry = code.Cfg().ReachableCallsInTry();
		return std::ranges::any_of(callsInTry, [&](const auto& call) {
			return call.addr >= read.end && call.addr < code.InstructionContaining(use)->End() && std::ranges::none_of(callsInTry, [&](const auto& readCall) {
				return readCall.addr == (uint64_t)read.stubCall->Start() && readCall.catchBlock == call.catchBlock;
			});
		});
	};
	const auto wouldChangeOrderAt = [&](uint64_t use) {
		const auto* operation = operations.WrittenAt(use);
		return movesIntoTry(use) || std::ranges::any_of(code.InstructionsBetween(read.end, use), [&](const auto& il) {
			const bool isOtherFieldLoad = (il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField) && !loadsOfValue.contains(il->Start());
			return (isOtherFieldLoad && !isEvaluatedFirst(value, use))
				|| (mayChangeFields(il.get()) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start())));
		});
	};
	const auto checksFieldForNull = [&](int block) {
		const auto check = code.NullCheckAtEndOf(block);
		return check && loadsOfValue.contains(check->value->defAddr);
	};
	int lastBlock = code.BlockOf(read.end);
	while (checksFieldForNull(lastBlock))
		++lastBlock;
	const bool keepsOrderAtUses = std::ranges::none_of(UseAddrs(value), [&](uint64_t use) {
		return use >= read.end && (code.BlockOf(use) > lastBlock || wouldChangeOrderAt(use));
	});
	const bool keepsOrderAtJoins = std::ranges::all_of(EndsOfPathsJoining(value), [&](uint64_t end) {
		return code.BlockOf(end) <= lastBlock && code.Cfg().Blocks()[code.BlockOf(end)].succs.size() == 1 && !wouldChangeOrderAt(end);
	});
	return keepsOrderAtUses && keepsOrderAtJoins && std::ranges::all_of(ReadAddrs(value), [&](uint64_t readAddr) {
		auto* load = code.InstructionOfKindAt<LoadFieldInstr>(readAddr, ILInstr::LoadField);
		const auto field = load != nullptr ? code.Reaching().defOf.find({ readAddr, (int)load->dstReg }) : code.Reaching().defOf.end();
		if (field == code.Reaching().defOf.end() || operations.Containing(readAddr) != nullptr || IsComparedWithSentinel(field->second) || MayChangeBeforeRead(field->second, load, std::nullopt))
			return true;
		auto loadsOfField = loadsOfValue;
		loadsOfField.insert(readAddr);
		return KeepsOrderWhereUsed(read, field->second, loadsOfField);
	});
}

// Returns whether il may change what the function reads.
// Stores in a boxed double or by an operation with a result fill a new object.
bool EvaluationOrder::mayChangeFields(ILInstr* il) const {
	const auto* operation = operations.Containing(il->Start());
	if (il->Kind() == ILInstr::StoreArrayElement)
		return operation == nullptr || operation->Result() == nullptr;
	if (il->Kind() == ILInstr::StoreField && ((operation != nullptr && operation->Result() != nullptr) || code.StoreInBoxedDouble(code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg)) == il))
		return false;
	return callsOrStoresField(il);
}

// Returns whether Dart evaluates the value before the other values that the operation or call at the address reads.
bool EvaluationOrder::isEvaluatedFirst(const SsaValue* value, uint64_t addr) const {
	if (const auto* operation = operations.WrittenAt(addr)) {
		const auto readValues = operation->ReadValues();
		return !readValues.empty() && readValues.front() == value;
	}
	auto* call = code.InstructionOfKindAt<CallInstr>(addr, ILInstr::Call);
	return call != nullptr && call->GetFunction() != nullptr && !call->GetFunction()->IsStub() && code.FirstArgument(call) == value;
}

#include "pch.h"
#include "EvaluationOrder.h"
#include "CapturedThis.h"
#include "DartFnBase.h"
#include "FunctionInstructions.h"
#include "LateFieldRead.h"
#include "Operation.h"
#include <algorithm>
#include <iterator>

std::vector<uint64_t> EvaluationOrder::UseAddrs(const SsaValue* value) const {
	std::vector<uint64_t> addrs;
	const auto& reaching = code.Reaching();
	for (const auto& [use, usedValue] : reaching.useOf)
		if (usedValue == value) {
			if (auto* box = code.InstructionOfKindAt<BoxInt64Instr>(use.first, ILInstr::BoxInt64)) {
				std::ranges::copy(UseAddrs(reaching.defOf.at({ box->Start(), (int)box->objReg })), std::back_inserter(addrs));
				continue;
			}
			auto* unbox = code.InstructionOfKindAt<LoadInt32Instr>(use.first, ILInstr::LoadInt32);
			const auto unboxed = unbox != nullptr ? reaching.defOf.find({ unbox->Start(), (int)unbox->dstReg }) : reaching.defOf.end();
			if (unboxed != reaching.defOf.end()) {
				std::ranges::copy(UseAddrs(unboxed->second), std::back_inserter(addrs));
				continue;
			}
			const auto* operation = operations.Containing(use.first);
			addrs.push_back(operation != nullptr ? operation->StatementAddr() : use.first);
		}
	for (const auto& [use, usedValue] : reaching.registerAtCall)
		if (usedValue == value)
			addrs.push_back(use.first);
	for (const auto& [returnAddr, returnedValue] : reaching.returnOf)
		if (returnedValue == value || (returnedValue->kind == SsaValue::Record && std::ranges::count(returnedValue->operands, value) != 0))
			addrs.push_back(returnAddr);
	return addrs;
}

bool EvaluationOrder::MayChangeFieldsBetween(uint64_t from, uint64_t to) const {
	const auto* operation = operations.WrittenAt(to);
	return code.AnyInstructionBetween(from, to, [&](ILInstr* il) {
		return mayChangeFields(il) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start()));
	});
}

// Stores to contexts only change captured variables.
bool EvaluationOrder::MayChangeBefore(uint64_t addr, LoadFieldInstr* load) const {
	const auto variable = contexts.VariableAt(load);
	if (variable && variable->isFinal)
		return false;
	return code.AnyInstructionBetween(load->Start(), addr, [&](ILInstr* il) {
		if (il->Kind() != ILInstr::StoreField)
			return callsOrStoresField(il);
		SsaValue* object = code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg);
		return variable ? contexts.MayBeContext(object) : mayChangeFields(il) && !contexts.IsContext(object);
	});
}

bool EvaluationOrder::MayChangeBeforeRead(const SsaValue* value, LoadFieldInstr* load, std::optional<uint64_t> readAddr) const {
	return std::ranges::any_of(readAddr ? std::vector{ *readAddr } : UseAddrs(value), [&](uint64_t addr) { return MayChangeBefore(addr, load); });
}

bool EvaluationOrder::RunsInOrder(const std::set<uint64_t>& interpolationAddrs, const std::set<uint64_t>& elementsConsumed, uint64_t returnAddr) const {
	auto consumed = interpolationAddrs;
	consumed.insert(elementsConsumed.begin(), elementsConsumed.end());
	const uint64_t interpolateCallAddr = *interpolationAddrs.rbegin();
	const int returnBlock = code.BlockOf(returnAddr);
	return std::ranges::none_of(code.All(), [&](const auto& il) {
		const bool fillsArray = il->Start() != interpolateCallAddr && interpolationAddrs.contains(il->Start());
		return il->Start() >= *consumed.begin() && il->Start() < returnAddr && mayChangeFields(il.get()) && !fillsArray
			&& !(consumed.contains(il->Start()) && code.BlockOf(il->Start()) == returnBlock);
	});
}

bool EvaluationOrder::KeepsOrderWhereUsed(const LateFieldRead& read, SsaValue* value) const {
	const auto wouldChangeOrderAt = [&](uint64_t use) {
		const auto* operation = operations.WrittenAt(use);
		return std::ranges::any_of(code.All(), [&](const auto& il) {
			if (il->Start() < read.end || il->Start() >= use)
				return false;
			const bool isFieldLoad = il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField;
			return (isFieldLoad && !isEvaluatedFirst(value, use))
				|| (callsOrStoresField(il.get()) && !(operation != nullptr && operation->InstructionAddrs().contains(il->Start())));
		});
	};
	const int blockAfterRead = code.BlockOf(read.end);
	return std::ranges::none_of(UseAddrs(value), [&](uint64_t use) {
		return use >= read.end && (code.BlockOf(use) != blockAfterRead || wouldChangeOrderAt(use));
	});
}

// Returns whether the instruction may change a field that the function reads. The field stores of an operation go to an object that it creates.
bool EvaluationOrder::mayChangeFields(ILInstr* il) const {
	return callsOrStoresField(il) && !(il->Kind() == ILInstr::StoreField && operations.Containing(il->Start()) != nullptr);
}

// Returns whether Dart evaluates the value before the other values that the operation or call at the address reads.
bool EvaluationOrder::isEvaluatedFirst(const SsaValue* value, uint64_t addr) const {
	if (const auto* operation = operations.WrittenAt(addr)) {
		const auto readValues = operation->ReadValues();
		return !readValues.empty() && readValues.front() == value;
	}
	auto* call = code.InstructionOfKindAt<CallInstr>(addr, ILInstr::Call);
	return call != nullptr && call->GetFunction() != nullptr && !call->GetFunction()->IsStub() && code.ArgumentIn(call, A64::Register::R1) == value;
}

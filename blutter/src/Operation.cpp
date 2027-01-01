#include "pch.h"
#include "Operation.h"
#include "FunctionInstructions.h"
#include <ranges>

std::optional<DartText> ElementText(const FilledArray::Element& element, const ValueWriter& writeValue, Consumed& consumed) {
	if (element.render.grounded) {
		consumed.add(element.render);
		return element.render.text;
	}
	const auto value = writeValue(element.storeAddr, element.reg, consumed);
	return value ? std::optional(value->text) : std::nullopt;
}

void Operations::Add(std::unique_ptr<Operation> operation) {
	const std::shared_ptr<const Operation> added = std::move(operation);
	for (const uint64_t addr : added->InstructionAddrs())
		operationsOfInstruction.emplace(addr, added);
	for (const auto& [value, fieldName] : added->FieldsOfResult())
		operationCreatingObjectHolding.emplace(value, added);
	if (const auto* check = added->WrittenTypeCheck())
		operationCheckingValue.emplace(check->Value(), added);
}

Operations Operations::Without(const std::set<uint64_t>& instructionAddrs) const {
	const auto isPartOf = [&](const Operation* operation) { return std::ranges::any_of(operation->InstructionAddrs(), [&](uint64_t addr) { return instructionAddrs.contains(addr); }); };
	Operations others = *this;
	std::erase_if(others.operationCheckingValue, [&](const auto& entry) { return isPartOf(entry.second.get()); });
	std::erase_if(others.operationsOfInstruction, [&](const auto& entry) { return isPartOf(entry.second.get()); });
	std::erase_if(others.operationCreatingObjectHolding, [&](const auto& entry) { return isPartOf(entry.second.get()); });
	return others;
}

const Operation* Operations::WrittenAt(uint64_t addr) const {
	const auto containing = AllContaining(addr);
	const auto written = std::ranges::find(containing, addr, &Operation::StatementAddr);
	return written != containing.end() ? *written : nullptr;
}

const Operation* Operations::Containing(uint64_t addr) const {
	const auto operation = operationsOfInstruction.find(addr);
	return operation != operationsOfInstruction.end() ? operation->second.get() : nullptr;
}

std::vector<const Operation*> Operations::AllContaining(uint64_t addr) const {
	const auto [first, last] = operationsOfInstruction.equal_range(addr);
	std::vector<const Operation*> containing;
	std::ranges::transform(std::ranges::subrange(first, last), std::back_inserter(containing), [](const auto& entry) { return entry.second.get(); });
	return containing;
}

const TypeCheck* Operations::TypeCheckOf(const SsaValue* value) const {
	const auto operation = operationCheckingValue.find(value);
	return operation != operationCheckingValue.end() ? operation->second->WrittenTypeCheck() : nullptr;
}

const Operation* Operations::CreatingObjectHolding(const SsaValue* value) const {
	const auto operation = operationCreatingObjectHolding.find(value);
	return operation != operationCreatingObjectHolding.end() ? operation->second.get() : nullptr;
}

std::vector<const SsaValue*> Operations::ValuesHeldBy(const SsaValue* result) const {
	std::vector<const SsaValue*> values;
	for (const auto& [value, operation] : operationCreatingObjectHolding)
		if (operation->Result() == result)
			values.push_back(value);
	return values;
}

std::vector<FieldsConstructorCall> Operations::FieldsConstructorCalls() const {
	std::vector<FieldsConstructorCall> calls;
	for (const auto& [addr, operation] : operationsOfInstruction)
		if (const auto call = addr == operation->StatementAddr() ? operation->CallOfFieldsConstructor() : std::nullopt)
			calls.push_back(*call);
	return calls;
}

Operations FindOperations(const FunctionInstructions& code, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId, FunctionContexts& contexts) {
	Operations operations;
	auto reachable = code.All() | std::views::filter([&](const auto& il) { return code.IsReachable(il->Start()); });
	std::set<uint64_t> constructedAllocations;
	for (const auto& loop : code.Cfg().AwaitForLoops())
		operations.Add(FindStreamOf(loop, code, contexts));
	for (const auto& yield : code.Cfg().Yields())
		operations.Add(OperationOf(yield, code));
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (SsaValue* object = ConstructedObject(code, call))
				constructedAllocations.insert(object->defAddr);
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (auto emptyMapOrSet = FindEmptyMapOrSet(code, call, contexts)) {
				constructedAllocations.insert(call->Start());
				operations.Add(std::move(emptyMapOrSet));
			}
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (auto inlined = !constructedAllocations.contains(call->Start()) ? FindInlinedMemberCall(code, call, fieldsConstructorOfClassId, contexts) : nullptr)
				operations.Add(std::move(inlined));
	// Goes backwards, because a private call can get the results of earlier ones as arguments.
	for (const auto& il : code.All() | std::views::reverse)
		if (auto* call = code.IsReachable(il->Start()) && operations.Containing(il->Start()) == nullptr ? code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call) : nullptr)
			if (auto inlined = FindInlinedMemberEndingIn(code, call, fieldsConstructorOfClassId, contexts))
				operations.Add(std::move(inlined));
	for (const auto& il : code.All() | std::views::reverse)
		if (auto* call = code.IsReachable(il->Start()) && operations.Containing(il->Start()) == nullptr ? code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call) : nullptr)
			if (auto map = FindMapLookup(code, call))
				operations.Add(std::move(map));
	for (const auto& il : reachable)
		if (auto creation = !constructedAllocations.contains(il->Start()) && operations.Containing(il->Start()) == nullptr ? FindObjectCreation(code, il, fieldsConstructorOfClassId, contexts) : nullptr)
			operations.Add(std::move(creation));
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call)) {
			if (auto interpolation = FindStringInterpolation(code, call))
				operations.Add(std::move(interpolation));
			if (auto map = FindMapLiteral(code, call, contexts))
				operations.Add(std::move(map));
			if (auto record = FindRecordCreation(code, call))
				operations.Add(std::move(record));
			if (auto type = FindTypeValue(code, call, contexts))
				operations.Add(std::move(type));
		}
	for (const auto& il : reachable)
		if (const auto* test = code.InstructionOfKindAt<InstanceOfInstr>(il->Start(), ILInstr::InstanceOf))
			if (auto instanceOf = FindInstanceOf(code, test, contexts))
				operations.Add(std::move(instanceOf));
	for (const auto& il : reachable)
		if (const auto* calculation = code.InstructionOfKindAt<BinaryOpInstr>(il->Start(), ILInstr::BinaryOp))
			if (auto divisionOrShift = FindIntDivisionOrShift(code, calculation))
				operations.Add(std::move(divisionOrShift));
	std::vector<std::unique_ptr<TypeCheck>> typeChecks;
	for (const auto& il : reachable)
		if (const auto* test = code.InstructionOfKindAt<TestTypeInstr>(il->Start(), ILInstr::TestType))
			if (auto check = FindTypeCheck(code, test, contexts))
				typeChecks.push_back(std::move(check));
	AddListOperations(operations, code, fieldsConstructorOfClassId, contexts, typeChecks);
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (auto list = FindListLiteral(code, call, operations, contexts))
				operations.Add(std::move(list));
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call); call != nullptr && operations.Containing(call->Start()) == nullptr)
			if (auto list = FindListCreation(code, call, fieldsConstructorOfClassId, contexts))
				operations.Add(std::move(list));
	for (auto& check : typeChecks)
		if (operations.Containing(check->Test()->Start()) == nullptr)
			operations.Add(std::move(check));
	return operations;
}

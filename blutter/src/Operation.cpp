#include "pch.h"
#include "Operation.h"
#include "FunctionInstructions.h"

std::optional<DartText> ElementText(const FilledArray::Element& element, const ValueWriter& writeValue, Consumed& consumed) {
	if (element.render.grounded) {
		consumed.add(element.render);
		return element.render.text;
	}
	const auto value = element.value != nullptr ? writeValue(element.value, consumed) : std::nullopt;
	return value ? std::optional(value->text) : std::nullopt;
}

void Operations::Add(std::unique_ptr<Operation> operation) {
	const std::shared_ptr<const Operation> added = std::move(operation);
	for (const uint64_t addr : added->InstructionAddrs())
		operationOfInstruction.emplace(addr, added);
}

const Operation* Operations::WrittenAt(uint64_t addr) const {
	const auto* operation = Containing(addr);
	return operation != nullptr && operation->StatementAddr() == addr ? operation : nullptr;
}

const Operation* Operations::Containing(uint64_t addr) const {
	const auto operation = operationOfInstruction.find(addr);
	return operation != operationOfInstruction.end() ? operation->second.get() : nullptr;
}

Operations FindOperations(const FunctionInstructions& code, FnParams& params, bool isRecovered, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	Operations operations;
	std::set<uint64_t> constructedAllocations;
	for (const auto& il : code.All())
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (SsaValue* object = ConstructedObject(code, call))
				constructedAllocations.insert(object->defAddr);
	for (const auto& il : code.All())
		if (auto creation = !constructedAllocations.contains(il->Start()) ? FindObjectCreation(code, il.get(), fieldsConstructorOfClassId) : nullptr)
			operations.Add(std::move(creation));
	for (const auto& il : code.All())
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call)) {
			if (auto lookup = FindMapLookup(code, call))
				operations.Add(std::move(lookup));
			if (auto list = FindListLiteral(code, params, isRecovered, call))
				operations.Add(std::move(list));
			if (auto interpolation = FindStringInterpolation(code, params, isRecovered, call))
				operations.Add(std::move(interpolation));
		}
	return operations;
}

#include "pch.h"
#include "Operation.h"

std::optional<std::string> ElementText(const FilledArray::Element& element, const ValueWriter& writeValue, Consumed& consumed) {
	if (element.render.grounded) {
		consumed.namedClasses.insert(element.render.namedClasses.begin(), element.render.namedClasses.end());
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

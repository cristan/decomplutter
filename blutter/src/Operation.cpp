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
		operationOfInstruction.emplace(addr, added);
}

Operations Operations::Without(const std::set<uint64_t>& instructionAddrs) const {
	const auto isPartOf = [&](const Operation* operation) { return std::ranges::any_of(operation->InstructionAddrs(), [&](uint64_t addr) { return instructionAddrs.contains(addr); }); };
	Operations others = *this;
	std::erase_if(others.typeCheckOfValue, [&](const auto& entry) { return isPartOf(entry.second); });
	std::erase_if(others.operationOfInstruction, [&](const auto& entry) { return isPartOf(entry.second.get()); });
	return others;
}

const Operation* Operations::WrittenAt(uint64_t addr) const {
	const auto* operation = Containing(addr);
	return operation != nullptr && operation->StatementAddr() == addr ? operation : nullptr;
}

const Operation* Operations::Containing(uint64_t addr) const {
	const auto operation = operationOfInstruction.find(addr);
	return operation != operationOfInstruction.end() ? operation->second.get() : nullptr;
}

void Operations::AddTypeCheck(std::unique_ptr<TypeCheck> check) {
	typeCheckOfValue.emplace(check->ReadValues().front(), check.get());
	Add(std::move(check));
}

const TypeCheck* Operations::TypeCheckOf(const SsaValue* value) const {
	const auto check = typeCheckOfValue.find(value);
	return check != typeCheckOfValue.end() ? check->second : nullptr;
}

Operations FindOperations(const FunctionInstructions& code, FnParams& params, bool isRecovered, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const DartClass* thisClass, FunctionContexts& contexts) {
	Operations operations;
	const auto isReachable = [&](const auto& il) {
		const int block = code.BlockOf(il->Start());
		return block >= 0 && code.Cfg().Idom()[block] != -1;
	};
	auto reachable = code.All() | std::views::filter(isReachable);
	std::set<uint64_t> constructedAllocations;
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call))
			if (SsaValue* object = ConstructedObject(code, call))
				constructedAllocations.insert(object->defAddr);
	for (const auto& il : reachable)
		if (auto creation = !constructedAllocations.contains(il->Start()) ? FindObjectCreation(code, il.get(), fieldsConstructorOfClassId) : nullptr)
			operations.Add(std::move(creation));
	for (const auto& il : reachable)
		if (auto* call = code.InstructionOfKindAt<CallInstr>(il->Start(), ILInstr::Call)) {
			if (auto lookup = FindMapLookup(code, call))
				operations.Add(std::move(lookup));
			if (auto list = FindListLiteral(code, params, isRecovered, call))
				operations.Add(std::move(list));
			if (auto interpolation = FindStringInterpolation(code, params, isRecovered, call))
				operations.Add(std::move(interpolation));
		}
	for (const auto& il : reachable)
		if (const auto* test = code.InstructionOfKindAt<TestTypeInstr>(il->Start(), ILInstr::TestType))
			if (auto check = FindTypeCheck(code, test, thisClass, contexts))
				operations.AddTypeCheck(std::move(check));
	return operations;
}

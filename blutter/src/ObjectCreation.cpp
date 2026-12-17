#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "DartFnBase.h"
#include "il.h"
#include <algorithm>
#include <format>
#include <ranges>

namespace {

// An object the function creates, written as a call of its FieldsConstructor: the call that allocates it, and the stores that set its fields.
// The object is complete after its last store, and nothing uses it before.
class ObjectCreation : public Operation {
public:
	struct FieldStore {
		A64::Register reg;
		// Null when the SSA doesn't track the register.
		SsaValue* value;
	};

	ObjectCreation(SsaValue* object, const FieldsConstructor& constructor, std::map<int32_t, FieldStore> storeOfField, const std::set<uint64_t>& instructionAddrs)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), object, newObjectName(constructor.cls->Name())), constructor(constructor), storeOfField(std::move(storeOfField)) {}

	// Fields that are null are left out, as the compiler doesn't store most of them: the allocation fills the object with null.
	std::optional<DartCall> Write(const ValueWriter& writeValue, Consumed& consumed) const override {
		std::string arguments;
		std::set<int32_t> passedFields;
		for (const auto& [offset, store] : storeOfField) {
			if (store.reg == A64::NULL_REG)
				continue;
			const auto name = constructor.cls->FieldParameterName(offset);
			const auto value = store.reg == A64::Register::ZR ? literal("0") : store.value != nullptr ? writeValue(store.value, consumed) : std::nullopt;
			if (!name || !value)
				return std::nullopt;
			arguments += std::format("{}{}: {}", arguments.empty() ? "" : ", ", *name, value->text);
			passedFields.insert(offset);
		}
		return DartCall{ .text = std::format("{}({})", constructor.name, arguments), .namedClass = constructor.cls,
			.fieldsConstructorCall = FieldsConstructorCall{ constructor.cls, std::move(passedFields) } };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		for (const auto& store : std::views::values(storeOfField))
			if (store.value != nullptr)
				values.push_back(store.value);
		return values;
	}

private:
	const FieldsConstructor& constructor;
	// The stores that set the fields, by the fields' offsets.
	std::map<int32_t, FieldStore> storeOfField;
};

}  // namespace

std::unique_ptr<Operation> FindObjectCreation(const FunctionInstructions& code, ILInstr* il, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) {
	const auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	const auto constructor = callee != nullptr ? fieldsConstructorOfClassId.find(callee->ReturnType()) : fieldsConstructorOfClassId.end();
	if (constructor == fieldsConstructorOfClassId.end())
		return nullptr;
	SsaValue* object = code.ResultOfCallAt(il->Start());
	std::map<int32_t, ObjectCreation::FieldStore> storeOfField;
	std::set<uint64_t> instructionAddrs{ il->Start() };
	std::set<std::pair<uint64_t, int>> storeTargets;
	for (const auto& access : code.All()) {
		if (access->Kind() != ILInstr::StoreField && access->Kind() != ILInstr::WriteBarrier)
			continue;
		const auto objReg = access->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(access.get())->objReg : static_cast<WriteBarrierInstr*>(access.get())->objReg;
		if (code.ValueReadAt(access->Start(), objReg) != object)
			continue;
		if (code.BlockOf(access->Start()) != code.BlockOf(il->Start()))
			return nullptr;
		storeTargets.insert({ access->Start(), (int)objReg });
		instructionAddrs.insert(access->Start());
		if (access->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(access.get());
			storeOfField[(int32_t)store->offset + dart::kHeapObjectTag] = { store->valReg, code.ValueReadAt(store->Start(), store->valReg) };
		}
	}
	const auto usesObjectBeforeComplete = [&](const auto& use) {
		return use.second == object && use.first.first <= *instructionAddrs.rbegin() && !storeTargets.contains(use.first);
	};
	if (std::ranges::any_of(code.Reaching().useOf, usesObjectBeforeComplete) || std::ranges::any_of(code.Reaching().registerAtCall, usesObjectBeforeComplete))
		return nullptr;
	return std::make_unique<ObjectCreation>(object, constructor->second, std::move(storeOfField), instructionAddrs);
}

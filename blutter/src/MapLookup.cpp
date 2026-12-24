#include "pch.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartFunction.h"
#include "il.h"
#include <algorithm>

namespace {

// A read of a map by a key, such as `AppConfig.config["theme"]`.
// When Dart inlines it, the code calls `_getValueOrData`, which returns the key's value, or the map's `_data` when the map doesn't have the key.
// Then it compares the result with `_data`, which dataLoad loads, and replaces it with null when they are equal.
// Its instructions leave out the compare, the branch and the load of null, none of which reads the map or the key.
class MapLookup : public Operation {
public:
	MapLookup(CallInstr* call, LoadFieldInstr* dataLoad, A64::Register mapReg, A64::Register keyReg, SsaValue* map, SsaValue* key, SsaValue* value)
		: Operation({ call->Start(), dataLoad->Start() }, call->Start(), value, "mapValue"), mapReg(mapReg), keyReg(keyReg), map(map), key(key) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		const auto mapText = writeValue(StatementAddr(), mapReg, consumed);
		const auto keyText = writeValue(StatementAddr(), keyReg, consumed);
		if (!mapText || !keyText)
			return std::nullopt;
		return DartCall{ operandText(*mapText, kPrimaryPrecedence) + "[" + keyText->text + "]" };
	}

	std::vector<SsaValue*> ReadValues() const override { return { map, key }; }

private:
	A64::Register mapReg;
	A64::Register keyReg;
	SsaValue* map;
	SsaValue* key;
};

}  // namespace

std::unique_ptr<Operation> FindMapLookup(const FunctionInstructions& code, CallInstr* call) {
	if (call->GetFunction() == nullptr || !IsGetValueOrData(call->GetFunction()->FullName()))
		return nullptr;
	const auto argumentRegisters = *ArgumentRegistersOf(*call->GetFunction()->AsFunction());
	SsaValue* map = code.ValueReadAt(call->Start(), argumentRegisters[0]);
	SsaValue* key = code.ValueReadAt(call->Start(), argumentRegisters[1]);
	SsaValue* valueOrData = code.ResultOfCallAt(call->Start());
	const auto& blocks = code.Cfg().Blocks();
	const int block = code.BlockOf(call->Start());
	const auto branch = code.EqualityBranchAtEndOf(block);
	if (!branch)
		return nullptr;
	LoadFieldInstr* dataLoad = nullptr;
	bool comparesResult = false;
	for (const auto& operand : { branch->compare->lhs, branch->compare->rhs }) {
		const SsaValue* compared = code.ValueReadAt(branch->compare->Start(), operand.reg);
		if (compared == nullptr || compared->kind != SsaValue::Def)
			return nullptr;
		if (compared == valueOrData)
			comparesResult = true;
		else
			dataLoad = code.InstructionOfKindAt<LoadFieldInstr>(compared->defAddr, ILInstr::LoadField);
	}
	if (!comparesResult || dataLoad == nullptr || dataLoad->offset != dart::LinkedHashBase::data_offset() - dart::kHeapObjectTag
		|| code.ValueReadAt(dataLoad->Start(), dataLoad->objReg) != map)
		return nullptr;
	const int missingBlock = code.BlockOf(branch->targetWhereEqual);
	if (blocks[missingBlock].preds != std::vector{ block } || blocks[missingBlock].succs.size() != 1)
		return nullptr;
	const auto isNullOfMissingBlock = [&](SsaValue* value) {
		if (value->kind != SsaValue::Def || code.BlockOf(value->defAddr) != missingBlock)
			return false;
		const auto load = code.InstructionAt(value->defAddr)->GetRegisterLoad();
		return load.value != nullptr && load.value->RawTypeId() == dart::kNullCid;
	};
	for (SsaValue* value : valueOrData->users)
		if (value->replacedBy == nullptr && value->operands.size() == 2 && value->block == blocks[missingBlock].succs[0]
			&& std::ranges::any_of(value->operands, isNullOfMissingBlock))
			return std::make_unique<MapLookup>(call, dataLoad, argumentRegisters[0], argumentRegisters[1], map, key, value);
	return nullptr;
}

#include "pch.h"
#include "DartLiterals.h"
#include "DartStub.h"
#include "FilledArray.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "il.h"
#include <algorithm>
#include <iterator>
#include <ranges>

namespace {

// A record that the function creates, such as `(arg1, name: arg0)`.
class RecordCreation : public Operation {
public:
	RecordCreation(SsaValue* record, const std::set<uint64_t>& instructionAddrs, std::vector<std::string> fieldNames, std::vector<FilledArray::Element> fields)
		: Operation(instructionAddrs, *instructionAddrs.rbegin(), record, newObjectName("Record")), fieldNames(std::move(fieldNames)), fields(std::move(fields)) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const override {
		std::vector<DartText> fieldTexts;
		for (const auto& field : fields) {
			const auto text = ElementText(field, writeValue, consumed);
			if (!text)
				return std::nullopt;
			fieldTexts.push_back(*text);
		}
		return DartCall{ RecordText(fieldNames, fieldTexts) };
	}

	std::vector<SsaValue*> ReadValues() const override {
		std::vector<SsaValue*> values;
		std::ranges::copy_if(fields | std::views::transform(&FilledArray::Element::value), std::back_inserter(values), [](const SsaValue* value) { return value != nullptr; });
		return values;
	}

private:
	std::vector<std::string> fieldNames;
	std::vector<FilledArray::Element> fields;
};

}  // namespace

std::unique_ptr<Operation> FindRecordCreation(const FunctionInstructions& code, CallInstr* call) {
	if (!allocatesRecord(call))
		return nullptr;
	const auto registers = *call->GetFunction()->AsStub()->ArgumentRegisters();
	const bool takesShape = registers.front() == A64::Register{ dart::AllocateRecordABI::kShapeReg };
	const auto shape = code.ShapeOfRecordCreatedBy(call);

	std::vector<FilledArray::Element> fields;
	for (const auto reg : registers | std::views::drop(takesShape ? 1 : 0))
		fields.push_back(StoredElement(code, call->Start(), reg));
	if (!fields.empty())
		return std::make_unique<RecordCreation>(code.ResultOfCallAt(call->Start()), std::set{ call->Start() }, RecordFieldNames(shape), std::move(fields));

	const auto record = code.ObjectAllocatedBy(call);
	for (intptr_t i = 0; i < shape.num_fields(); ++i) {
		const auto offset = (int32_t)dart::Record::field_offset(i);
		if (record.offsetsSetLater.contains(offset))
			return nullptr;
		// The compiler leaves out stores of null, as the allocation fills the record with it.
		const auto store = record.storeOfField.find(offset);
		fields.push_back(store != record.storeOfField.end() ? StoredElement(code, store->second->Start(), store->second->valReg) : StoredElement(code, call->Start(), A64::NULL_REG));
	}
	return std::make_unique<RecordCreation>(record.object, record.instructionAddrs, RecordFieldNames(shape), std::move(fields));
}

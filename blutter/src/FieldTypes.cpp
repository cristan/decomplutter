#include "pch.h"
#include "FieldTypes.h"
#include "ArgumentNames.h"
#include "CodeAnalyzer.h"
#include "DartApp.h"
#include "DartLiterals.h"
#include "FunctionAnalysis.h"
#include "FunctionInstructions.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <optional>

struct UnboxedFieldAccess {
	A64::Register objReg;
	int32_t offset;
	DartClass::UnboxedType type;
};

static std::optional<UnboxedFieldAccess> unboxedFieldAccess(ILInstr* il)
{
	const auto accessOf = [](const auto& instr, A64::Register reg) {
		return instr.size == sizeof(int64_t) && reg != A64::Register::ZR
			? std::optional(UnboxedFieldAccess{ instr.objReg, (int32_t)instr.offset + dart::kHeapObjectTag, reg.IsDecimal() ? DartClass::UnboxedType::Double : DartClass::UnboxedType::Int }) : std::nullopt;
	};
	switch (il->Kind()) {
	case ILInstr::LoadField: {
		const auto* load = static_cast<LoadFieldInstr*>(il);
		return accessOf(*load, load->dstReg);
	}
	case ILInstr::StoreField: {
		const auto* store = static_cast<StoreFieldInstr*>(il);
		return accessOf(*store, store->valReg);
	}
	default: return std::nullopt;
	}
}

intptr_t classIdOf(const FunctionInstructions& code, const SsaValue* value)
{
	if (const auto* constant = code.LoadedConstant(value))
		switch (constant->RawTypeId()) {
		case dart::kIntegerCid: return dart::kMintCid;
		case dart::kStringCid: return dart::kOneByteStringCid;
		case dart::kSentinelCid: return dart::kIllegalCid;
		case dart::kInstanceCid: return static_cast<const VarInstance*>(constant)->cls->Id();
		case VarValue::Collection: return dart::Instance::Handle(static_cast<const VarCollection*>(constant)->collection).GetClassId();
		default: return std::max(constant->RawTypeId(), (int)dart::kIllegalCid);
		}
	if (value->kind == SsaValue::SetByRuntime && !value->var.slot && value->var.reg == dart::kStackTraceObjectReg)
		return dart::kStackTraceCid;
	ILInstr* definition = code.DefinitionOf(value);
	const bool isClosure = definition != nullptr && code.ClosureCreatedBy(definition);
	return isClosure ? dart::kClosureCid : code.ClassIdOfCreatedList(value);
}

static bool mayPassArgumentWithoutItsName(ILInstr* il)
{
	const auto* callee = calledFunction(il);
	return callee != nullptr && sourceOfFunctionWithNamedParameters(*callee) != nullptr;
}

void FieldAndArgumentTypes::AddFunction(DartFunction& dartFn, const FunctionInstructions& code)
{
	const auto& il_insns = dartFn.GetAnalyzedData()->il_insns;
	const auto mayShowType = [](const auto& il) { return il->Kind() == ILInstr::StoreField || allocatesObject(il.get()) || unboxedFieldAccess(il.get()) || mayPassArgumentWithoutItsName(il.get()); };
	if (std::ranges::none_of(il_insns, mayShowType))
		return;
	const auto classOf = [&](SsaValue* value) -> DartClass* {
		if (value == nullptr || value->kind != SsaValue::Param)
			return value != nullptr ? code.ClassOfObjectCreatedBy(code.DefinitionOf(value)) : nullptr;
		return RenderReturnValue(code, value).text == "this" ? dartFn.ClassOfReceiver() : nullptr;
	};
	const bool isSuspendable = !dartFn.AsyncMarker().empty();
	for (const auto* returned : code.ReturnedValues())
		if (const auto* created = isSuspendable ? nullptr : code.ClassOfObjectCreatedBy(code.DefinitionOf(returned)))
			createdClassesReturnedBy[&dartFn].insert(created);
	const auto typeOf = [&](SsaValue* value) -> const DartClass* {
		if (const auto* known = app.GetClass(classIdOf(code, value)))
			return known;
		if (const auto* cls = classOf(value))
			return cls;
		if (value->kind == SsaValue::Param) {
			const auto number = code.Params().ArgNumber(value->paramIndex);
			const auto declared = number ? code.Params().classOfArg.find(*number) : code.Params().classOfArg.end();
			return declared != code.Params().classOfArg.end() ? declared->second : nullptr;
		}
		const auto* callee = calledFunction(code.DefinitionOf(value));
		return callee != nullptr ? callee->DeclaredClassOfResult() : nullptr;
	};
	for (const auto& il : il_insns) {
		if (mayPassArgumentWithoutItsName(il.get())) {
			const auto addType = [&](const ArgumentPlace& place, SsaValue* passed) {
				if (const auto* type = passed != nullptr ? typeOf(passed) : nullptr)
					calledFunction(il.get())->AddTypePassedIn(place, *type);
			};
			for (const auto reg : dart::DartCallingConvention::kCpuRegistersForArgs)
				addType({ false, (int)reg }, code.ArgumentIn(il.get(), A64::Register{ reg }));
			const int firstSlot = code.SlotOfFirstStackArgument(il.get()).value_or(-1);
			for (int slot = firstSlot; slot >= 0; --slot)
				if (const auto read = code.ReadOfStackArgument(il.get(), slot))
					addType({ true, firstSlot - slot }, code.ValueReadAt(read->addr, read->reg));
		}
		else if (const auto access = unboxedFieldAccess(il.get())) {
			auto* cls = classOf(code.ValueReadAt(il->Start(), access->objReg));
			if (cls != nullptr && access->offset < cls->Size() && cls->UnboxedFieldsBitmap().Get(access->offset / dart::kCompressedWordSize))
				cls->AddUnboxedFieldAccess(access->offset, access->type);
		}
		else if (il->Kind() == ILInstr::StoreField) {
			const auto* store = static_cast<StoreFieldInstr*>(il.get());
			SsaValue* stored = code.ValueReadAt(store->Start(), store->valReg);
			auto* cls = stored != nullptr ? classOf(code.ValueReadAt(store->Start(), store->objReg)) : nullptr;
			if (cls == nullptr)
				continue;
			const int32_t offset = (int32_t)store->offset + dart::kHeapObjectTag;
			if (const auto* valueClass = app.GetClass(classIdOf(code, stored)))
				cls->AddClassOfFieldValue(offset, *valueClass);
			for (const SsaValue* possible : PossibleValuesOf({ stored })) {
				ILInstr* definition = code.DefinitionOf(possible);
				if (const auto* created = code.ClassOfObjectCreatedBy(definition))
					cls->AddTypeStoredInField(offset, *created);
				else if (const auto* callee = calledFunction(definition))
					fieldsHoldingResultOf[callee].insert({ cls, offset });
			}
		}
	}
}

void FieldAndArgumentTypes::RecordTypesOfCallResults()
{
	for (const auto& [callee, fields] : fieldsHoldingResultOf) {
		auto types = createdClassesReturnedBy[callee];
		if (const auto* declared = callee->DeclaredClassOfResult())
			types.insert(declared);
		for (const auto& [cls, offset] : fields)
			for (const auto* type : types)
				cls->AddTypeStoredInField(offset, *type);
	}
}

#ifndef NO_CODE_ANALYSIS
// Returns the values that the instruction reads, null for those that aren't known.
static std::vector<SsaValue*> valuesReadBy(ILInstr* il, const FunctionInstructions& code, CodeAnalyzer& analyzer)
{
	std::vector<SsaValue*> values;
	const auto& uses = code.Reaching().useOf;
	for (auto use = uses.lower_bound({ il->Start(), 0 }); use != uses.end() && use->first.first < il->End(); ++use)
		values.push_back(use->second);
	if (const auto* callee = calledFunction(il))
		for (const auto reg : ArgumentRegistersReadBy(analyzer.MachineCodeOf(*callee), code.App()))
			values.push_back(code.ArgumentIn(il, reg));
	for (int slot = code.SlotOfFirstStackArgument(il).value_or(-1); slot >= 0; --slot)
		if (const auto read = code.ReadOfStackArgument(il, slot))
			values.push_back(code.ValueReadAt(read->addr, read->reg));
	return values;
}

// Returns, by register, the fields in which the function puts the argument it gets there, or something made from it.
static std::map<int, std::set<std::string>> fieldsReachedByArguments(const FunctionInstructions& code, CodeAnalyzer& analyzer)
{
	std::vector<std::pair<std::string, SsaValue*>> valuesOfFields;
	std::map<SsaValue*, std::vector<SsaValue*>> contentsOfObject;
	for (const auto& il : code.AnalyzedData().il_insns) {
		if (il->Kind() == ILInstr::StoreArrayElement) {
			const auto* store = static_cast<StoreArrayElementInstr*>(il.get());
			contentsOfObject[code.ValueReadAt(store->Start(), store->arrReg)].push_back(code.ValueReadAt(store->Start(), store->valReg));
		}
		if (il->Kind() != ILInstr::StoreField)
			continue;
		const auto* store = static_cast<StoreFieldInstr*>(il.get());
		SsaValue* value = code.ValueReadAt(store->Start(), store->valReg);
		SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
		const bool isThis = object != nullptr && code.Function().IsGenerativeConstructor() && code.ArgumentRegisterOf(*object) == A64::Register::R1;
		const auto* cls = isThis ? &code.Function().Class() : object != nullptr ? code.ClassOfObjectCreatedBy(code.DefinitionOf(object)) : nullptr;
		if (!isThis)
			contentsOfObject[object].push_back(value);
		if (const auto* field = cls != nullptr ? cls->SourceField((int32_t)store->offset + dart::kHeapObjectTag) : nullptr)
			valuesOfFields.emplace_back((isThis ? "" : cls->Name()) + "." + field->name, value);
	}
	std::map<ILInstr*, std::vector<SsaValue*>> valuesReadByInstruction;
	std::map<int, std::set<std::string>> fieldsOfRegister;
	for (const auto& [field, stored] : valuesOfFields) {
		std::set<SsaValue*> madeFrom{ nullptr };
		for (std::vector<SsaValue*> pending{ stored }; !pending.empty();) {
			SsaValue* value = pending.back() != nullptr ? finalReplacement(pending.back()) : nullptr;
			pending.pop_back();
			if (!madeFrom.insert(value).second)
				continue;
			if (const auto reg = code.ArgumentRegisterOf(*value); reg.IsSet())
				fieldsOfRegister[(int)reg].insert(field);
			std::ranges::copy(value->operands, std::back_inserter(pending));
			std::ranges::copy(contentsOfObject[value], std::back_inserter(pending));
			if (auto* definition = code.DefinitionOf(value)) {
				const auto [known, isNew] = valuesReadByInstruction.try_emplace(definition);
				if (isNew)
					known->second = valuesReadBy(definition, code, analyzer);
				std::ranges::copy(known->second, std::back_inserter(pending));
			}
		}
	}
	return fieldsOfRegister;
}

void recordFieldsReachedByArguments(DartApp& app, DecompilationContext& context)
{
	std::set<DartFunction*> functionsCalledInDartFolder;
	for (auto* fn : app.AllFunctions())
		if (fn->GetAnalyzedData() != nullptr)
			for (const auto& il : fn->GetAnalyzedData()->il_insns)
				if (auto* callee = calledFunction(il.get()))
					functionsCalledInDartFolder.insert(callee);
	CodeAnalyzer analyzer(app);
	for (auto* fn : functionsCalledInDartFolder) {
		if (sourceOfFunctionWithNamedParameters(*fn) == nullptr)
			continue;
		const bool isInDartFolder = fn->GetAnalyzedData() != nullptr;
		analyzer.Analyze(*fn);
		if (fn->GetAnalyzedData() == nullptr)
			continue;
		for (const auto& il : fn->GetAnalyzedData()->il_insns)
			if (il->Kind() == ILInstr::GdtCall)
				context.argumentsOfDispatchCall.try_emplace(il->Start());
		fn->SetFieldsReachedByArguments(fieldsReachedByArguments(FunctionAnalysis(*fn->GetAnalyzedData(), context).code, analyzer));
		if (!isInDartFolder)
			fn->SetAnalyzedData(nullptr);
	}
}
#endif // NO_CODE_ANALYSIS

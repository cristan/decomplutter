#include "pch.h"
#include "FieldTypes.h"
#include "DartApp.h"
#include "DartLiterals.h"
#include "FunctionAnalysis.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>
#include <optional>
#include <set>
#include <unordered_map>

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

// Returns kIllegalCid when the class isn't known. All strings get the class of one-byte strings, and all integers that of Mint.
static intptr_t classIdOf(const FunctionInstructions& code, const SsaValue* value)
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

void findWhatFieldsHold(const DartApp& app, const DecompilationContext& context)
{
	using Field = std::pair<DartClass*, int32_t>;
	std::unordered_map<const DartFunction*, std::set<const DartClass*>> createdClassesReturnedBy;
	std::unordered_map<const DartFunction*, std::set<Field>> fieldsHoldingResultOf;
	for (auto* dartFn : app.AllFunctions()) {
		auto* analyzed = dartFn->GetAnalyzedData();
		const auto mayShowFieldType = [](const auto& il) { return il->Kind() == ILInstr::StoreField || allocatesObject(il.get()) || unboxedFieldAccess(il.get()); };
		if (analyzed == nullptr || std::ranges::none_of(analyzed->il_insns, mayShowFieldType))
			continue;
		const FunctionAnalysis analysis(*analyzed, context);
		const auto& code = analysis.code;
		const auto classOfCreatedObject = [&](const SsaValue* value) -> DartClass* {
			ILInstr* definition = code.DefinitionOf(value);
			return definition != nullptr && allocatesObject(definition) ? app.GetClass(static_cast<CallInstr*>(definition)->GetFunction()->ReturnType()) : nullptr;
		};
		const auto classOf = [&](SsaValue* value) -> DartClass* {
			if (value == nullptr || value->kind != SsaValue::Param)
				return value != nullptr ? classOfCreatedObject(value) : nullptr;
			return RenderReturnValue(code, value).text == "this" ? dartFn->ClassOfReceiver() : nullptr;
		};
		const bool isAsync = std::ranges::any_of(analyzed->il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		for (const auto* returned : code.ReturnedValues())
			if (const auto* created = isAsync ? nullptr : classOfCreatedObject(returned))
				createdClassesReturnedBy[dartFn].insert(created);
		for (const auto& il : analyzed->il_insns) {
			if (const auto access = unboxedFieldAccess(il.get())) {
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
					if (const auto* created = classOfCreatedObject(possible))
						cls->AddTypeStoredInField(offset, *created);
					else if (const auto* callee = calledFunction(code.DefinitionOf(possible)))
						fieldsHoldingResultOf[callee].insert({ cls, offset });
				}
			}
		}
	}
	for (const auto& [callee, fields] : fieldsHoldingResultOf) {
		auto types = createdClassesReturnedBy[callee];
		if (const auto* declared = callee->DeclaredClassOfResult())
			types.insert(declared);
		for (const auto& [cls, offset] : fields)
			for (const auto* type : types)
				cls->AddTypeStoredInField(offset, *type);
	}
}

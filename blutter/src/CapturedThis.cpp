#include "pch.h"
#include "CapturedThis.h"
#include "CodeAnalyzer.h"
#include "ExprDag.h"
#include "VarValue.h"
#include "il.h"
#include <algorithm>

namespace {

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
// A closure can hold up to three type argument vectors before its context.
constexpr int32_t ClosureContextOffset = AOT_Closure_elements_start_offset;
constexpr int32_t LastClosureContextOffset = ClosureContextOffset + 3 * AOT_Closure_element_size;
#else
constexpr int32_t ClosureContextOffset = AOT_Closure_context_offset;
constexpr int32_t LastClosureContextOffset = ClosureContextOffset;
#endif
constexpr int32_t ContextParentOffset = AOT_Context_parent_offset;

FieldPath variablePath(int parents, int32_t offset) {
	FieldPath path(parents, ContextParentOffset);
	path.push_back(offset);
	return path;
}

int32_t fieldOffset(uint32_t untaggedOffset) {
	return (int32_t)untaggedOffset + dart::kHeapObjectTag;
}

}  // namespace

bool HasContextAtFixedOffset(const FunctionInstructions& code, const ILInstr* allocation) {
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	const auto* lengthAndFlags = code.ConstantReadAt(allocation->Start(), A64::Register{ dart::AllocateClosureABI::kLengthAndFlagsReg });
	if (lengthAndFlags == nullptr)
		return false;
	const auto flags = static_cast<const VarInteger*>(lengthAndFlags)->val >> dart::kSmiTagSize;
	return !dart::UntaggedClosure::HasDelayedTypeArgumentsBit::decode(flags) && !dart::UntaggedClosure::HasInstantiatorTypeArgumentsBit::decode(flags)
		&& !dart::UntaggedClosure::HasFunctionTypeArgumentsBit::decode(flags);
#else
	return true;
#endif
}

FunctionContexts::FunctionContexts(const FunctionInstructions& code, AnalyzedFnData& analyzed, bool isRecovered, const std::set<FieldPath>& pathsToCapturedThis,
	const std::function<ContextWrites(const DartFnBase*)>& writesOfClosure)
	: code(code), analyzed(analyzed), isRecovered(isRecovered), pathsToCapturedThis(pathsToCapturedThis) {
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(il.get());
			SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
			const int32_t offset = fieldOffset(store->offset);
			if (const auto context = contextOf(object); context && context->allocation != nullptr)
				storesOfAllocation[context->allocation][offset].push_back(store);
			else if (context)
				writes.ofOwnContext.insert(variablePath(context->parents, offset));
			else if (mayBeContext(object))
				writes.offsetsInUnknownContexts.insert(offset);
		}
		else if (allocatesClosure(il.get())) {
			SsaValue* passedContext = code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
			// A closure without captures gets null, and a method's tear-off gets the method's receiver.
			if (!mayBeContext(passedContext))
				continue;
			const auto* function = code.ConstantReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kFunctionReg });
			const auto closureWrites = function != nullptr ? writesOfClosure(static_cast<const VarFunctionObject*>(function)->fn) : ContextWrites{ .createsUnknownClosure = true };
			writes.createsUnknownClosure = writes.createsUnknownClosure || closureWrites.createsUnknownClosure;
			writes.offsetsInUnknownContexts.insert(closureWrites.offsetsInUnknownContexts.begin(), closureWrites.offsetsInUnknownContexts.end());
			const auto context = contextOf(passedContext);
			for (const auto& path : closureWrites.ofOwnContext)
				addClosureWrite(context, path);
		}
	}
}

std::set<FieldPath> FunctionContexts::PathsToThis(SsaValue* value) {
	if (value == nullptr)
		return {};
	if (const auto known = pathsOfValue.find(value); known != pathsOfValue.end())
		return known->second;
	pathsOfValue.emplace(value, std::set<FieldPath>{});
	std::set<FieldPath> paths;
	if (isParam("this", value))
		paths.insert(FieldPath{});
	else if (const auto context = contextOf(value))
		paths = pathsToThisFrom(*context);
	else if (auto* load = code.FieldLoadOf(value))
		for (const auto& path : PathsToThis(code.ValueReadAt(load->Start(), load->objReg)))
			if (!path.empty() && path.front() == fieldOffset(load->offset))
				paths.emplace(std::next(path.begin()), path.end());
	pathsOfValue[value] = paths;
	return paths;
}

std::optional<FunctionContexts::ContextRef> FunctionContexts::contextOf(SsaValue* value) {
	if (value == nullptr)
		return std::nullopt;
	if (const auto known = contextOfValue.find(value); known != contextOfValue.end())
		return known->second;
	contextOfValue.emplace(value, std::nullopt);
	std::optional<ContextRef> context;
	ILInstr* def = value->kind == SsaValue::Def ? code.InstructionAt(value->defAddr) : nullptr;
	if (isOwnContext(value))
		context = ContextRef{ nullptr, 0 };
	else if (def != nullptr && IsCallTo(def, "AllocateContextStub") && value == code.ResultOfCallAt(def->Start()))
		context = ContextRef{ value, 0 };
	else if (auto* load = code.FieldLoadOf(value); load != nullptr && fieldOffset(load->offset) == ContextParentOffset)
		if (const auto child = contextOf(code.ValueReadAt(load->Start(), load->objReg)))
			context = child->allocation == nullptr ? std::optional(ContextRef{ nullptr, child->parents + 1 }) : parentOf(child->allocation);
	contextOfValue[value] = context;
	return context;
}

std::optional<FunctionContexts::ContextRef> FunctionContexts::parentOf(SsaValue* allocation) {
	std::optional<ContextRef> parent;
	for (const auto& il : code.All()) {
		auto* store = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get()) : nullptr;
		if (store == nullptr || fieldOffset(store->offset) != ContextParentOffset)
			continue;
		const auto context = contextOf(code.ValueReadAt(store->Start(), store->objReg));
		if (!context || context->allocation != allocation)
			continue;
		const auto stored = contextOf(code.ValueReadAt(store->Start(), store->valReg));
		if (!stored || (parent && (stored->allocation != parent->allocation || stored->parents != parent->parents)))
			return std::nullopt;
		parent = stored;
	}
	return parent;
}

bool FunctionContexts::isOwnContext(SsaValue* value) const {
	if (value->kind == SsaValue::LiveIn)
		return value->var.slot ? analyzed.closureContextLocalOffset != 0 && value->var.offset == analyzed.closureContextLocalOffset
			: analyzed.closureContextReg.IsSet() && value->var.reg == (int)analyzed.closureContextReg;
	auto* load = code.FieldLoadOf(value);
	return load != nullptr && fieldOffset(load->offset) == ClosureContextOffset && isParam("closure", code.ValueReadAt(load->Start(), load->objReg));
}

bool FunctionContexts::isParam(const std::string& name, SsaValue* value) const {
	if (value == nullptr || value->kind != SsaValue::Param)
		return false;
	const auto render = RenderReturnValue(code.All(), code.Reaching(), analyzed.params, isRecovered, value);
	return render.kind == ReturnValueKind::Param && render.text == name;
}

// Code gets a context from a closure, from another context's parent field, or by allocating or cloning one.
bool FunctionContexts::mayBeContext(SsaValue* value) {
	std::set<SsaValue*> visited;
	const std::function<bool(SsaValue*)> mayBe = [&](SsaValue* candidate) {
		if (candidate == nullptr)
			return true;
		candidate = finalReplacement(candidate);
		if (candidate->kind == SsaValue::Param || !visited.insert(candidate).second)
			return false;
		if (candidate->kind == SsaValue::Phi)
			return std::ranges::any_of(candidate->operands, mayBe);
		ILInstr* def = candidate->kind == SsaValue::Def ? code.InstructionAt(candidate->defAddr) : nullptr;
		if (def == nullptr)
			return true;
		if (def->Kind() != ILInstr::LoadField)
			return IsCallTo(def, "AllocateContextStub") || IsCallTo(def, "CloneContextStub");
		auto* load = static_cast<LoadFieldInstr*>(def);
		const int32_t offset = fieldOffset(load->offset);
		return (offset >= ClosureContextOffset && offset <= LastClosureContextOffset) || (offset == ContextParentOffset && mayBe(code.ValueReadAt(load->Start(), load->objReg)));
	};
	return mayBe(value);
}

void FunctionContexts::addClosureWrite(std::optional<ContextRef> context, const FieldPath& path) {
	int parents = (int)path.size() - 1;
	for (; parents > 0 && context && context->allocation != nullptr; --parents)
		context = parentOf(context->allocation);
	if (!context)
		writes.offsetsInUnknownContexts.insert(path.back());
	else if (context->allocation == nullptr)
		writes.ofOwnContext.insert(variablePath(context->parents + parents, path.back()));
	else
		closureWritesOfAllocation[context->allocation].insert(path.back());
}

std::set<FieldPath> FunctionContexts::pathsToThisFrom(ContextRef context) {
	std::set<FieldPath> paths;
	if (context.allocation == nullptr) {
		const FieldPath parents(context.parents, ContextParentOffset);
		for (const auto& path : pathsToCapturedThis)
			if (path.size() >= parents.size() && std::equal(parents.begin(), parents.end(), path.begin()))
				paths.emplace(std::next(path.begin(), context.parents), path.end());
		return paths;
	}
	if (writes.createsUnknownClosure)
		return paths;
	const auto& closureWrites = closureWritesOfAllocation[context.allocation];
	const auto runsCode = [](ILInstr* il) { return callsOrStoresField(il) && il->Kind() != ILInstr::StoreField; };
	// The field is null until its first store, and a closure that runs before that reads null.
	const auto isSetFromTheStart = [&](const StoreFieldInstr* store) {
		const uint64_t allocationAddr = context.allocation->defAddr;
		return code.BlockOf(store->Start()) == code.BlockOf(allocationAddr) && !code.AnyInstructionBetween(allocationAddr, store->Start(), runsCode);
	};
	for (const auto& [offset, stores] : storesOfAllocation[context.allocation])
		if (!closureWrites.contains(offset) && !writes.offsetsInUnknownContexts.contains(offset) && isSetFromTheStart(stores.front()) && std::ranges::all_of(stores, [&](StoreFieldInstr* store) {
				return PathsToThis(code.ValueReadAt(store->Start(), store->valReg)).contains(FieldPath{});
			}))
			paths.insert(FieldPath{ offset });
	if (const auto parent = parentOf(context.allocation))
		for (auto path : pathsToThisFrom(*parent)) {
			path.insert(path.begin(), ContextParentOffset);
			paths.insert(std::move(path));
		}
	return paths;
}

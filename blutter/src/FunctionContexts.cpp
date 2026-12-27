#include "pch.h"
#include "FunctionContexts.h"
#include "CodeAnalyzer.h"
#include "DartExpression.h"
#include "DartFunction.h"
#include "VarValue.h"
#include "Util.h"
#include "il.h"
#include <algorithm>
#include <ranges>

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

FieldPath fromParent(FieldPath path) {
	path.insert(path.begin(), ContextParentOffset);
	return path;
}

std::optional<FieldPath> pathFromAncestor(const FieldPath& path, int parents) {
	if ((int)path.size() < parents || !std::all_of(path.begin(), path.begin() + parents, [](int32_t offset) { return offset == ContextParentOffset; }))
		return std::nullopt;
	return FieldPath(path.begin() + parents, path.end());
}

int32_t fieldOffset(uint32_t untaggedOffset) {
	return (int32_t)untaggedOffset + dart::kHeapObjectTag;
}

int32_t contextOffset(const dart::Function& closure) {
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	return (int32_t)dart::Closure::element_offset(dart::UntaggedClosure::ContextIndex(dart::Closure::HasDelayedTypeArgumentsField(closure),
		dart::Closure::HasInstantiatorTypeArgumentsField(closure), dart::Closure::HasFunctionTypeArgumentsField(closure)));
#else
	return AOT_Closure_context_offset;
#endif
}

}  // namespace

FunctionContexts::FunctionContexts(const FunctionInstructions& code, const Captures& captures,
	const std::set<std::string>& namesInClosures, const std::function<ContextWrites(const DartFnBase*)>& writesOfClosure)
	: code(code), captures(captures), thisClass(captures.cls != nullptr ? captures.cls : code.Function().ClassOfReceiver()) {
	for (const auto& il : code.All()) {
		if (il->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(il.get());
			SsaValue* object = code.ValueReadAt(store->Start(), store->objReg);
			const int32_t offset = fieldOffset(store->offset);
			if (const auto context = contextOf(object); context && context->allocation != nullptr)
				storesOfAllocation[context->allocation][offset].push_back(store);
			else if (context)
				writes.ofOwnContext.insert(variablePath(context->parents, offset));
			else if (MayBeContext(object))
				writes.offsetsInUnknownContexts.insert(offset);
		}
		else if (allocatesClosure(il.get())) {
			SsaValue* passedContext = code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg });
			// A closure without captures gets null, and a method's tear-off gets the method's receiver.
			if (!MayBeContext(passedContext))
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
	nameVariables(namesInClosures);
}

std::optional<std::string> FunctionContexts::TextOf(SsaValue* value) {
	const auto context = contextOf(value);
	if (!context)
		return std::nullopt;
	if (context->allocation != nullptr) {
		std::map<FieldPath, std::string> nameAtPath;
		for (const auto& path : pathsToThisFrom(*context))
			nameAtPath.emplace(path, "this");
		for (const auto& [path, variable] : variablesFrom(*context))
			nameAtPath.emplace(path, variable.name);
		std::string names;
		for (const auto& name : std::views::values(nameAtPath))
			names += (names.empty() ? "" : ", ") + name;
		return "contextWith(" + names + ")";
	}
	std::string text = "closureContext";
	for (int parent = 0; parent < context->parents; ++parent)
		text += "." + std::format("field_{:x}", ContextParentOffset);
	return text;
}

bool FunctionContexts::IsThis(SsaValue* value) {
	return thisClass != nullptr && pathsToThis(value).contains(FieldPath{});
}

Captures FunctionContexts::CapturesIn(SsaValue* context) {
	return { thisClass, thisClass != nullptr ? pathsToThis(context) : std::set<FieldPath>{}, variablesIn(context) };
}

std::set<FieldPath> FunctionContexts::pathsToThis(SsaValue* value) {
	if (value == nullptr)
		return {};
	if (const auto known = pathsOfValue.find(value); known != pathsOfValue.end())
		return known->second;
	pathsOfValue.emplace(value, std::set<FieldPath>{});
	std::set<FieldPath> paths;
	if (isParam("this", value) || (isTearOff() && isInClosureContextField(value)))
		paths.insert(FieldPath{});
	else if (const auto context = contextOf(value))
		paths = pathsToThisFrom(*context);
	else if (auto* load = code.FieldLoadOf(value))
		for (const auto& path : pathsToThis(code.ValueReadAt(load->Start(), load->objReg)))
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
	if (!isTearOff() && isInClosureContextField(value))
		context = ContextRef{ nullptr, 0 };
	else if (isResultOf(allocatesContext, value))
		context = ContextRef{ value, 0 };
	else if (value->kind == SsaValue::Phi || isResultOf(clonesContext, value))
		context = originalContextOf(value);
	else if (auto* load = code.FieldLoadOf(value); load != nullptr && fieldOffset(load->offset) == ContextParentOffset)
		if (const auto child = contextOf(code.ValueReadAt(load->Start(), load->objReg)))
			context = child->allocation == nullptr ? std::optional(ContextRef{ nullptr, child->parents + 1 }) : parentOf(child->allocation);
	contextOfValue[value] = context;
	return context;
}

bool FunctionContexts::isResultOf(bool (*isWantedCall)(ILInstr*), const SsaValue* value) const {
	ILInstr* def = code.DefinitionOf(value);
	return def != nullptr && isWantedCall(def) && value == code.ResultOfCallAt(def->Start());
}

std::optional<FunctionContexts::ContextRef> FunctionContexts::originalContextOf(SsaValue* value) {
	std::set<SsaValue*> visited;
	std::vector<SsaValue*> pending{ value };
	std::optional<ContextRef> copied;
	while (!pending.empty()) {
		SsaValue* candidate = pending.back();
		pending.pop_back();
		if (candidate == nullptr)
			return std::nullopt;
		candidate = finalReplacement(candidate);
		if (!visited.insert(candidate).second)
			continue;
		if (candidate->kind == SsaValue::Phi)
			pending.insert(pending.end(), candidate->operands.begin(), candidate->operands.end());
		else if (isResultOf(clonesContext, candidate))
			pending.push_back(code.ValueReadAt(candidate->defAddr, A64::Register::R5));
		else if (const auto context = contextOf(candidate); context && (!copied || copied == context))
			copied = context;
		else
			return std::nullopt;
	}
	return copied;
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
		if (!stored || (parent && parent != stored))
			return std::nullopt;
		parent = stored;
	}
	return parent;
}

bool FunctionContexts::isTearOff() const {
	return code.Function().HasFunctionObject() && dart::Function::Handle(code.Function().Ptr()).IsImplicitClosureFunction();
}

bool FunctionContexts::isInClosureContextField(SsaValue* value) const {
	const auto& analyzed = code.AnalyzedData();
	if (value->kind == SsaValue::LiveIn)
		return value->var.slot ? analyzed.closureContextLocalOffset != 0 && value->var.offset == analyzed.closureContextLocalOffset
			: analyzed.closureContextReg.IsSet() && value->var.reg == (int)analyzed.closureContextReg;
	auto* load = code.FieldLoadOf(value);
	return load != nullptr && isParam("closure", code.ValueReadAt(load->Start(), load->objReg))
		&& fieldOffset(load->offset) == contextOffset(dart::Function::Handle(analyzed.dartFn.Ptr()));
}

bool FunctionContexts::isParam(const std::string& name, SsaValue* value) const {
	if (value == nullptr || value->kind != SsaValue::Param)
		return false;
	const auto render = RenderReturnValue(code, value);
	return render.kind == ReturnValueKind::Param && render.text == name;
}

bool FunctionContexts::MayBeContext(SsaValue* value) const {
	std::set<SsaValue*> visited;
	const std::function<bool(SsaValue*)> mayBe = [&](SsaValue* candidate) {
		if (candidate == nullptr)
			return true;
		candidate = finalReplacement(candidate);
		if (candidate->kind == SsaValue::Param || !visited.insert(candidate).second)
			return false;
		if (candidate->kind == SsaValue::Phi)
			return std::ranges::any_of(candidate->operands, mayBe);
		ILInstr* def = code.DefinitionOf(candidate);
		if (def == nullptr)
			return true;
		if (def->Kind() != ILInstr::LoadField)
			return allocatesContext(def) || clonesContext(def);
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
		for (const auto& path : captures.pathsToThis)
			if (auto shorterPath = pathFromAncestor(path, context.parents))
				paths.insert(std::move(*shorterPath));
		return paths;
	}
	if (writes.createsUnknownClosure)
		return paths;
	const auto& closureWrites = closureWritesOfAllocation[context.allocation];
	const auto runsCode = [](ILInstr* il) { return callsOrStoresField(il) && il->Kind() != ILInstr::StoreField; };
	// The field is null until its first store, and a closure that runs before that reads null.
	const auto isSetFromTheStart = [&](const StoreFieldInstr* store) { return !runsBetween(context.allocation, store, runsCode); };
	for (const auto& [offset, stores] : storesOfAllocation[context.allocation])
		if (!closureWrites.contains(offset) && !writes.offsetsInUnknownContexts.contains(offset) && isSetFromTheStart(stores.front()) && std::ranges::all_of(stores, [&](StoreFieldInstr* store) {
				return pathsToThis(code.ValueReadAt(store->Start(), store->valReg)).contains(FieldPath{});
			}))
			paths.insert(FieldPath{ offset });
	if (const auto parent = parentOf(context.allocation))
		for (const auto& path : pathsToThisFrom(*parent))
			paths.insert(fromParent(path));
	return paths;
}

std::map<FieldPath, CapturedVariable> FunctionContexts::variablesIn(SsaValue* context) {
	const auto ref = contextOf(context);
	return ref ? variablesFrom(*ref) : std::map<FieldPath, CapturedVariable>{};
}

std::map<FieldPath, CapturedVariable> FunctionContexts::variablesFrom(ContextRef context) {
	std::map<FieldPath, CapturedVariable> variables;
	if (context.allocation == nullptr) {
		for (const auto& [path, variable] : captures.variables)
			if (auto shorterPath = pathFromAncestor(path, context.parents))
				variables.emplace(std::move(*shorterPath), variable);
		return variables;
	}
	for (const auto& [offset, variable] : newVariables[context.allocation])
		variables.emplace(FieldPath{ offset }, variable);
	if (const auto parent = parentOf(context.allocation))
		for (const auto& [path, variable] : variablesFrom(*parent))
			variables.emplace(fromParent(path), variable);
	return variables;
}

std::optional<CapturedVariable> FunctionContexts::VariableAt(ILInstr* il) {
	SsaValue* object = nullptr;
	int32_t offset = 0;
	if (il->Kind() == ILInstr::LoadField) {
		object = code.ValueReadAt(il->Start(), static_cast<LoadFieldInstr*>(il)->objReg);
		offset = fieldOffset(static_cast<LoadFieldInstr*>(il)->offset);
	}
	else if (il->Kind() == ILInstr::StoreField) {
		object = code.ValueReadAt(il->Start(), static_cast<StoreFieldInstr*>(il)->objReg);
		offset = fieldOffset(static_cast<StoreFieldInstr*>(il)->offset);
	}
	const auto variables = variablesIn(object);
	const auto variable = variables.find(FieldPath{ offset });
	return variable != variables.end() ? std::optional(variable->second) : std::nullopt;
}

bool FunctionContexts::StoresParentOrThis(StoreFieldInstr* store) {
	const auto context = contextOf(code.ValueReadAt(store->Start(), store->objReg));
	if (!context || context->allocation == nullptr)
		return false;
	const int32_t offset = fieldOffset(store->offset);
	return offset == ContextParentOffset ? parentOf(context->allocation).has_value() : pathsToThisFrom(*context).contains(FieldPath{ offset });
}

bool FunctionContexts::IsDeclaration(const StoreFieldInstr* store) const {
	return std::ranges::any_of(newVariables | std::views::values, [&](const auto& variables) {
		return std::ranges::any_of(variables | std::views::values, [&](const NewVariable& variable) { return variable.declaration == store; });
	});
}

std::vector<std::string> FunctionContexts::UndeclaredVariables(SsaValue* allocation) const {
	std::vector<std::string> names;
	if (const auto variables = newVariables.find(allocation); variables != newVariables.end())
		for (const auto& variable : std::views::values(variables->second))
			if (variable.declaration == nullptr)
				names.push_back(variable.name);
	return names;
}

std::string FunctionContexts::DeclarationsOfNewVariables() {
	std::map<std::string, std::string> declarationOfVariable;
	for (const auto& [allocation, variables] : newVariables) {
		const std::string comment = isPerIteration(allocation) ? " // each loop iteration has its own" : "";
		for (const auto& variable : std::views::values(variables))
			if (!variable.isParameter)
				declarationOfVariable.emplace(variable.name, std::format("dynamic {};{}\n", variable.name, comment));
	}
	std::string declarations;
	for (const auto& declaration : std::views::values(declarationOfVariable))
		declarations += declaration;
	return declarations;
}

bool FunctionContexts::isPerIteration(const SsaValue* allocation) {
	return IsAllocatedInLoop(allocation) || std::ranges::any_of(code.All(), [&](const auto& il) {
		SsaValue* clone = clonesContext(il.get()) && code.IsReachable(il->Start()) ? code.ResultOfCallAt(il->Start()) : nullptr;
		const auto context = contextOf(clone);
		return context && context->allocation == allocation && IsAllocatedInLoop(clone);
	});
}

bool FunctionContexts::IsAllocatedInLoop(const SsaValue* allocation) const {
	return code.AllLoops().InnermostAround(code.BlockOf(allocation->defAddr)) != nullptr;
}

std::set<int> FunctionContexts::CapturedArgNumbers() const {
	std::set<int> argNumbers;
	for (const auto& variables : std::views::values(newVariables))
		for (const auto& variable : std::views::values(variables))
			if (variable.argNumber)
				argNumbers.insert(*variable.argNumber);
	return argNumbers;
}

std::set<std::string> FunctionContexts::VariableNames() const {
	std::set<std::string> names;
	for (const auto& variables : std::views::values(newVariables))
		for (const auto& variable : std::views::values(variables))
			if (!variable.isParameter)
				names.insert(variable.name);
	for (const auto& variable : std::views::values(captures.variables))
		names.insert(variable.name);
	return names;
}

bool FunctionContexts::runsBetween(const SsaValue* allocation, const StoreFieldInstr* store, const std::function<bool(ILInstr*)>& predicate) const {
	return code.BlockOf(store->Start()) != code.BlockOf(allocation->defAddr) || code.AnyInstructionBetween(allocation->defAddr, store->Start(), predicate);
}

bool FunctionContexts::isFinal(SsaValue* allocation, int32_t offset, const std::vector<StoreFieldInstr*>& stores) {
	if (stores.size() != 1 || writes.createsUnknownClosure || closureWritesOfAllocation[allocation].contains(offset) || writes.offsetsInUnknownContexts.contains(offset))
		return false;
	const uint64_t storeAddr = stores.front()->Start();
	const int storeBlock = code.BlockOf(storeAddr);
	if (code.AllLoops().InnermostAround(storeBlock) != code.AllLoops().InnermostAround(code.BlockOf(allocation->defAddr)))
		return false;
	const auto isAfterStore = [&](uint64_t addr) { return code.AlwaysRunsBefore(storeAddr, addr); };
	return std::ranges::all_of(code.All(), [&](const auto& il) {
		if (il->Kind() == ILInstr::LoadField) {
			auto* load = static_cast<LoadFieldInstr*>(il.get());
			const auto context = contextOf(code.ValueReadAt(load->Start(), load->objReg));
			return !context || context->allocation != allocation || fieldOffset(load->offset) != offset || isAfterStore(load->Start());
		}
		if (!allocatesClosure(il.get()) || !mayLeadTo(code.ValueReadAt(il->Start(), A64::Register{ dart::AllocateClosureABI::kContextReg }), allocation))
			return true;
		return isAfterStore(il->Start()) && !code.AnyInstructionBetween(allocation->defAddr, storeAddr, [&](ILInstr* between) { return between == il.get(); });
	});
}

bool FunctionContexts::mayLeadTo(SsaValue* context, SsaValue* allocation) {
	if (!MayBeContext(context))
		return false;
	for (auto ref = contextOf(context); ref; ref = parentOf(ref->allocation))
		if (ref->allocation == nullptr || ref->allocation == allocation || !storesOfAllocation[ref->allocation].contains(ContextParentOffset))
			return ref->allocation == allocation;
	return true;
}

void FunctionContexts::nameVariables(const std::set<std::string>& namesInClosures) {
	auto takenNames = namesInClosures;
	takenNames.merge(code.Params().KnownNames());
	for (const auto& variable : std::views::values(captures.variables))
		takenNames.insert(variable.name);
	for (const auto& il : code.All()) {
		if (!allocatesContext(il.get()) || code.Cfg().Idom()[code.BlockOf(il->Start())] == -1)
			continue;
		SsaValue* allocation = code.ResultOfCallAt(il->Start());
		auto storesOfVariable = storesOfAllocation[allocation];
		storesOfVariable.erase(ContextParentOffset);
		const int64_t variableCount = Immediate(code.ConstantReadAt(il->Start(), A64::Register::R1)).value();
		for (int64_t i = 0; i < variableCount; ++i)
			storesOfVariable.try_emplace((int32_t)dart::Context::variable_offset(i));
		const auto pathsToThisFromAllocation = pathsToThisFrom({ allocation, 0 });
		for (const auto& [offset, stores] : storesOfVariable) {
			if (pathsToThisFromAllocation.contains(FieldPath{ offset }))
				continue;
			const bool hasOneValue = isFinal(allocation, offset, stores);
			const auto isDeclaration = [&](const StoreFieldInstr* store) {
				return hasOneValue || !runsBetween(allocation, store, [](ILInstr* between) { return between->Kind() != ILInstr::StoreField && (callsOrStoresField(between) || allocatesClosure(between)); });
			};
			const bool isDouble = !stores.empty() && std::ranges::all_of(stores, [&](const StoreFieldInstr* store) { return code.IsBoxedDoubleAt(store->Start(), store->valReg); });
			NewVariable variable{ { "", hasOneValue, isDouble }, false, std::nullopt, !stores.empty() && isDeclaration(stores.front()) ? stores.front() : nullptr };
			if (!stores.empty())
				if (const auto param = parameter(code.ValueReadAt(stores.front()->Start(), stores.front()->valReg))) {
					const bool isImplicit = !param->argNumber && param->text == code.Params().implicitParamName;
					variable.isParameter = hasOneValue && !isImplicit && !namesInClosures.contains(param->text);
					if (variable.isParameter)
						variable.argNumber = param->argNumber;
					variable.name = variable.isParameter ? param->text : "captured" + capitalized(param->text);
				}
			for (const auto* store : stores)
				if (variable.name.empty())
					variable.name = nameOfValue(code.ValueReadAt(store->Start(), store->valReg));
			if (variable.name.empty())
				variable.name = "capturedValue";
			if (!variable.isParameter)
				variable.name = takeName(variable.name, takenNames);
			newVariables[allocation].emplace(offset, std::move(variable));
		}
	}
}

std::optional<ReturnValueRender> FunctionContexts::parameter(SsaValue* value) const {
	if (value == nullptr)
		return std::nullopt;
	auto render = RenderReturnValue(code, code.WithoutIntConversion(value));
	return render.kind == ReturnValueKind::Param ? std::optional(std::move(render)) : std::nullopt;
}

std::string FunctionContexts::nameOfValue(SsaValue* value) const {
	ILInstr* def = value != nullptr ? code.DefinitionOf(value) : nullptr;
	if (def == nullptr || def->Kind() != ILInstr::Call)
		return "";
	if (IsAwait(def))
		return nameOfValue(code.ValueReadAt(def->Start(), A64::Register::R0));
	auto* callee = static_cast<CallInstr*>(def)->GetFunction();
	if (allocatesObject(def))
		return newObjectName(callee->Name());
	if (IsCallTo(def, "AllocateGrowableArrayStub"))
		return newObjectName("List");
	const bool hasName = !callee->IsStub() && !fromFirstLetter(callee->Name()).empty();
	const auto name = hasName ? callResultName(*callee->AsFunction()) : "";
	return Util::IsDartIdentifier(name) ? name : "";
}

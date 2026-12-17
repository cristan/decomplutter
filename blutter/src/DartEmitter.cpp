#include "pch.h"
#include "DartEmitter.h"
#include "ExprDag.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "il.h"
#include "DartFunction.h"
#include "DartClass.h"
#include "DartField.h"
#include "DartStatements.h"
#include "DartStub.h"
#include "Util.h"
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

enum class IlClass { Allowed, Call, SpStore, Unmodeled, Effectful };

IlClass classifyIl(ILInstr* il) {
	switch (il->Kind()) {
	// Frame scaffolding that produces no statement, and pure value defs that fold into an expression.
	case ILInstr::EnterFrame:
	case ILInstr::LeaveFrame:
	case ILInstr::AllocateStack:
	case ILInstr::CheckStackOverflow:
	case ILInstr::SaveRegister:
	case ILInstr::RestoreRegister:
	case ILInstr::SetupParameters:
	case ILInstr::InitAsync:
	case ILInstr::DecompressPointer:
	case ILInstr::Return:
	case ILInstr::MoveReg:
	case ILInstr::BinaryDoubleOp:
	case ILInstr::NegateDouble:
	case ILInstr::Int64ToDouble:
	case ILInstr::LoadStackSlot:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
	case ILInstr::LoadArrayElement:
	case ILInstr::LoadClassId:
	case ILInstr::LoadTaggedClassIdMayBeSmi:
	case ILInstr::LoadInt32:
	case ILInstr::Compare:
	case ILInstr::Select:
	case ILInstr::BinaryOp:
	case ILInstr::UnaryOp:
	// A branch becomes an if statement, is part of an expression or makes no difference, or the function isn't written as Dart.
	case ILInstr::ConditionalBranch:
		return IlClass::Allowed;
	case ILInstr::LoadValue:
		// A real LoadValueInstr defines a register; StoreObjectPoolInstr shares this kind but writes
		// into the pool, so it defines no register and its write would be dropped.
		return il->GetRegisterLoad().reg.IsSet() ? IlClass::Allowed : IlClass::Effectful;
	case ILInstr::Call:
	case ILInstr::GdtCall:
	case ILInstr::ClosureCall:
		return IlClass::Call;
	case ILInstr::MoveArgument:
		return IlClass::SpStore;
	case ILInstr::Unknown: {
		// A jump only moves along the control flow the statements write,
		// and a store barrier (dmb ishst) only orders the stores to an allocated object.
		const auto id = static_cast<UnknownInstr*>(il)->machineInstr.id;
		return id == ARM64_INS_B || id == ARM64_INS_DMB ? IlClass::Allowed : IlClass::Unmodeled;
	}
	default:
		// Stores, barriers, static-field reads and writes, runtime calls, casts, allocations, boxes,
		// branches and any kind not modelled above: a side effect or value the emitter would drop.
		return IlClass::Effectful;
	}
}

// Returns whether the instruction calls the stub that allocates an object of a class that the VM doesn't predefine, which only fills it with null.
bool allocatesObject(ILInstr* il) {
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	return callee != nullptr && callee->IsStub() && callee->AsStub()->kind == DartStub::AllocateUserObjectStub;
}

bool callsOrStoresField(ILInstr* il) {
	if (allocatesObject(il))
		return false;
	return classifyIl(il) == IlClass::Call || il->Kind() == ILInstr::CallLeafRuntime || il->Kind() == ILInstr::StoreField || il->Kind() == ILInstr::StoreStaticField;
}

// The block whose address range holds addr: the block with the greatest start not past addr.
int blockContaining(const std::vector<CfgBlock>& blocks, uint64_t addr) {
	int found = -1;
	uint64_t best = 0;
	for (int i = 0; i < (int)blocks.size(); ++i)
		if (blocks[i].startAddr <= addr && (found == -1 || blocks[i].startAddr > best)) {
			found = i;
			best = blocks[i].startAddr;
		}
	return found;
}

// Returns which blocks the block reaches, itself included, following the edges to its successors, or to its predecessors when not forward.
std::vector<bool> reachedBlocks(const std::vector<CfgBlock>& blocks, int start, bool forward) {
	std::vector<bool> reached(blocks.size());
	reached[start] = true;
	for (std::vector<int> pending{ start }; !pending.empty(); ) {
		const int block = pending.back();
		pending.pop_back();
		for (int next : forward ? blocks[block].succs : blocks[block].preds)
			if (!reached[next]) {
				reached[next] = true;
				pending.push_back(next);
			}
	}
	return reached;
}

// Returns whether an instruction for which the predicate holds can run between the two addresses.
bool anyInstructionBetween(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns, uint64_t from, uint64_t to, const std::function<bool(ILInstr*)>& predicate) {
	const int fromBlock = blockContaining(cfg.Blocks(), from);
	const int toBlock = blockContaining(cfg.Blocks(), to);
	const auto isAfterFrom = reachedBlocks(cfg.Blocks(), fromBlock, true);
	const auto isBeforeTo = reachedBlocks(cfg.Blocks(), toBlock, false);
	return std::ranges::any_of(il_insns, [&](const auto& il) {
		if (!predicate(il.get()))
			return false;
		const int block = blockContaining(cfg.Blocks(), il->Start());
		return isAfterFrom[block] && isBeforeTo[block] && (block != fromBlock || il->Start() > from) && (block != toBlock || il->Start() < to);
	});
}

constexpr std::string_view ReturnWithoutValue = "return;";

std::string returnStatement(const std::string& value) {
	return std::format("return {};", value);
}

// Returns whether a block is the slow path of the stack-overflow check:
// only the call to a StackOverflow stub and the jump back.
bool isStackOverflowSlowPath(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns, int block) {
	for (const auto& il : il_insns) {
		if (blockContaining(cfg.Blocks(), il->Start()) != block)
			continue;
		if (il->Kind() == ILInstr::Call) {
			auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
			if (callee != nullptr && callee->IsStub() && callee->Name().find("StackOverflow") != std::string::npos)
				continue;
		}
		if (il->Kind() == ILInstr::Unknown && static_cast<UnknownInstr*>(il.get())->machineInstr.id == ARM64_INS_B)
			continue;
		return false;
	}
	return true;
}

// The Dart text of a call, the class or top-level function it names, if any,
// and the variable it declares for its result, when a later statement or return reads that result.
struct DartCall {
	std::string text;
	const DartClass* namedClass = nullptr;
	DartFunction* namedFunction = nullptr;
	std::optional<std::string> resultVariable;
	// Follows text when the result is kept in a variable or returned, such as ` ?? "light"`.
	std::string ifNullSuffix;
};

std::string fromFirstLetter(const std::string& name) {
	return { std::ranges::find_if(name, [](unsigned char ch) { return std::isalpha(ch); }), name.end() };
}

std::string callResultName(const std::string& calleeName) {
	return fromFirstLetter(calleeName) + "Result";
}

std::string newObjectName(const std::string& className) {
	auto name = fromFirstLetter(className);
	name[0] = (char)std::toupper((unsigned char)name[0]);
	return "new" + name;
}

// An object the function creates: the call that allocates it, and the stores that set its fields, by the fields' offsets.
struct ObjectCreation {
	SsaValue* object;
	const FieldsConstructor* constructor;
	std::map<int32_t, StoreFieldInstr*> storeOfField;
	std::set<uint64_t> instructions;

	// The object is complete after its last store, and nothing uses it before.
	uint64_t LastAddr() const { return *instructions.rbegin(); }
};

// A read of a map by a key, such as `AppConfig.config["theme"]`.
// When Dart inlines it, the code calls `_getValueOrData`, which returns the key's value, or the map's `_data` when the map doesn't have the key.
// Then it compares the result with `_data`, which dataLoad loads, and replaces it with null when they are equal.
struct MapLookup {
	SsaValue* map;
	SsaValue* key;
	SsaValue* value;
	LoadFieldInstr* dataLoad;
};

SsaValue* finalReplacement(SsaValue* value) {
	while (value->replacedBy != nullptr)
		value = value->replacedBy;
	return value;
}

// The result of `value ?? fallback`, and the Dart after the value, such as ` ?? "light"`.
struct NullReplacement {
	SsaValue* result;
	std::string ifNullSuffix;
};

// The compare whose two values the branch at the end of a block tests for equality, and the address where the code goes on when they are equal.
struct EqualityBranch {
	CompareInstr* compare;
	uint64_t targetWhereEqual;
};

// Returns nothing when the block doesn't end in a branch on whether two values are equal.
std::optional<EqualityBranch> equalityBranch(const std::vector<CfgBlock>& blocks, const std::vector<std::unique_ptr<ILInstr>>& il_insns, int block) {
	const auto& condition = blocks[block].branch;
	if (!condition || !condition->resolved)
		return std::nullopt;
	const auto branchIt = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Start() == condition->terminatorAddr; });
	auto* branch = static_cast<ConditionalBranchInstr*>(branchIt->get());
	if (branch->form != ConditionalBranchInstr::Form::Flags || (branch->cc != ARM64_CC_EQ && branch->cc != ARM64_CC_NE))
		return std::nullopt;
	// A resolved condition reads the flags of the block's last compare.
	const auto compareIt = std::find_if(std::make_reverse_iterator(branchIt), il_insns.rend(), [](const auto& il) { return il->Kind() == ILInstr::Compare; });
	auto* compare = static_cast<CompareInstr*>(compareIt->get());
	if (compare->op != CompareInstr::Op::Cmp)
		return std::nullopt;
	return EqualityBranch{ compare, branch->cc == ARM64_CC_EQ ? branch->trueTarget : branch->falseTarget };
}

// A Dart expression, and how tightly it binds, numbered as Dart's precedence levels are:
// an operand of an operator that binds tighter needs parentheses.
struct Expression {
	std::string text;
	int precedence;
	// Whether it is an int that a double is computed from: Dart's int / takes it as it is, and the other operators after toDouble().
	bool isInt = false;
	bool equalsOnlyItself = false;
};

constexpr int kEqualityPrecedence = 7;
constexpr int kAdditivePrecedence = 13;
constexpr int kMultiplicativePrecedence = 14;
constexpr int kPrefixPrecedence = 15;
constexpr int kPrimaryPrecedence = 17;

struct BinaryOperator {
	int precedence;
	std::string resultNamePrefix;
};

const std::map<std::string, BinaryOperator> kBinaryOperators = {
	{ "==", { kEqualityPrecedence, "equals" } },
};

std::string operandText(const Expression& operand, int precedence) {
	return operand.precedence >= precedence ? operand.text : "(" + operand.text + ")";
}

Expression asDouble(const Expression& value) {
	if (!value.isInt)
		return value;
	return { operandText(value, kPrimaryPrecedence) + ".toDouble()", kPrimaryPrecedence };
}

Expression literal(std::string text) {
	const int precedence = text.starts_with('-') ? kPrefixPrecedence : kPrimaryPrecedence;
	return { std::move(text), precedence };
}

// The machine instructions of a function, read by block.
class MachineCode {
public:
	MachineCode(const FunctionCfg& cfg, const std::vector<MachineInstr>& instrs, const std::unordered_map<uint64_t, ILInstr*>& ilAt)
		: cfg(cfg), blocks(cfg.Blocks()), instrs(instrs), ilAt(ilAt) {
		for (const auto& block : blocks)
			firstIndexOfBlock.push_back(indexOf(block.startAddr));
		firstIndexOfBlock.push_back(instrs.size());
	}

	// Returns the instruction that last wrote the register before the address, on every path to it,
	// or nothing when paths differ or a call may have changed the register.
	// A register a block saves on the stack and restores keeps its value across what runs in between.
	const MachineInstr* LastWriteOfRegister(A64::Register reg, uint64_t addr) const {
		std::map<int, const MachineInstr*> writeReachingBlock;
		return lastWriteOfRegister(reg, blockContaining(blocks, addr), indexOf(addr), writeReachingBlock);
	}

	// Returns whether the block makes a call before the address and doesn't write the register after the last one.
	bool IsUnwrittenSinceCall(A64::Register reg, uint64_t addr) const {
		for (size_t index = indexOf(addr); index > firstIndexOfBlock[blockContaining(blocks, addr)]; ) {
			const auto& instr = instrs[--index];
			if (instr.writes[reg])
				return false;
			if (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return true;
		}
		return false;
	}

private:
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<MachineInstr>& instrs;
	const std::unordered_map<uint64_t, ILInstr*>& ilAt;
	std::vector<size_t> firstIndexOfBlock;

	size_t indexOf(uint64_t addr) const {
		return std::ranges::lower_bound(instrs, addr, {}, &MachineInstr::addr) - instrs.begin();
	}

	bool isOfKind(size_t index, ILInstr::ILKind kind) const {
		const auto il = ilAt.find(instrs[index].addr);
		return il != ilAt.end() && il->second->Kind() == kind;
	}

	// writeReachingBlock holds what this returned for the start of each block it went through,
	// and nothing while it is still working that out, which a path that returns to the block gets.
	const MachineInstr* lastWriteOfRegister(A64::Register reg, int block, size_t endIndex, std::map<int, const MachineInstr*>& writeReachingBlock) const {
		for (size_t index = endIndex; index > firstIndexOfBlock[block]; ) {
			const auto& instr = instrs[--index];
			if (instr.writes[reg] && isOfKind(index, ILInstr::RestoreRegister)) {
				const auto saves = [&] { return instrs[index].reads[reg] && isOfKind(index, ILInstr::SaveRegister); };
				while (index > firstIndexOfBlock[block] && !saves())
					--index;
				if (!saves())
					return nullptr;
				continue;
			}
			if (instr.writes[reg])
				return &instr;
			if (instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return nullptr;
		}
		if (block == 0)
			return nullptr;
		if (const auto known = writeReachingBlock.find(block); known != writeReachingBlock.end())
			return known->second;
		writeReachingBlock[block] = nullptr;
		const MachineInstr* found = nullptr;
		for (int pred : blocks[block].preds) {
			if (cfg.Idom()[pred] == -1)
				continue;
			const MachineInstr* write = lastWriteOfRegister(reg, pred, firstIndexOfBlock[pred + 1], writeReachingBlock);
			if (write == nullptr || (found != nullptr && write != found))
				return nullptr;
			found = write;
		}
		writeReachingBlock[block] = found;
		return found;
	}
};

// What the expressions written as Dart take from a function's code:
// the instructions they stand for, the results of calls they read from variables,
// the joined values they read, which are those that depend on the path the code took, and the static fields, top-level variables and classes they name.
struct Consumed {
	std::set<uint64_t> instructions;
	std::set<SsaValue*> results;
	std::set<SsaValue*> joinedValues;
	std::set<const DartField*> staticFields;
	std::set<const DartClass*> namedClasses;

	void merge(Consumed& other) {
		instructions.merge(other.instructions);
		results.merge(other.results);
		joinedValues.merge(other.joinedValues);
		staticFields.merge(other.staticFields);
		namedClasses.merge(other.namedClasses);
	}
};

// A variable for a value that depends on the path by which the code reached its block.
struct JoinVariable {
	struct Assignment {
		std::string text;
		Consumed consumed;
	};
	std::string name;
	std::map<int, Assignment> assignmentAfterBlock;
};

// A result of a call or map lookup written as Dart, which can be read from a variable.
struct NamedResult {
	std::string suggestedName;
	uint64_t statementAddr;
	// The variable's name, once something reads it.
	std::optional<std::string> variable;
};

// Returns whether a parameter of the type may hold a double, which Dart may pass unboxed in a floating-point register.
bool mayHoldDouble(const dart::AbstractType& type) {
	return !type.HasTypeClass() || dart::Type::Handle(dart::Type::Double()).IsSubtypeOf(type, dart::Heap::kNew);
}

// Writes values a function computes as Dart expressions,
// collecting the addresses of the instructions that an expression stands for in its place.
class FunctionValues {
public:
	FunctionValues(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs,
		const SsaReachingDefs& reaching, FnParams& params, bool isRecovered, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass,
		const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
		const std::function<const DartField*(uint32_t offset)>& staticFieldAt, const std::function<bool(const DartClass&)>& isNameable)
		: cfg(cfg), il_insns(il_insns), machineCode(cfg, machineInstrs, ilAt), reaching(reaching), params(params), isRecovered(isRecovered), libraryOfPrivateNames(libraryOfPrivateNames), thisClass(thisClass),
		getterOrOperatorNameOfSelector(getterOrOperatorNameOfSelector), staticFieldAt(staticFieldAt), isNameable(isNameable) {
		for (const auto& param : params.params)
			takenNames.insert(param.name);
		for (const auto& il : il_insns)
			if (const auto* field = il->Kind() == ILInstr::StoreStaticField ? staticFieldAt(static_cast<StoreStaticFieldInstr*>(il.get())->fieldOffset) : nullptr;
				field != nullptr && field->cls.IsTopClass())
				takenNames.insert(field->Name());
		for (const auto& il : il_insns)
			ilAt[il->Start()] = il.get();
		// The code of a late field read loads the field's Field object.
		for (const auto& il : il_insns)
			if (const auto load = il->GetRegisterLoad(); load.value != nullptr && load.value->RawTypeId() == dart::kFieldCid)
				if (const auto& field = static_cast<VarField*>(load.value)->field; field.cls.IsTopClass())
					takenNames.insert(field.Name());
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::Int64ToDouble)
				if (const auto use = reaching.useOf.find({ il->Start(), (int)static_cast<Int64ToDoubleInstr*>(il.get())->srcReg }); use != reaching.useOf.end())
					unboxedInts.insert(use->second);
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::BoxInt64)
				if (const auto use = reaching.useOf.find({ il->Start(), (int)static_cast<BoxInt64Instr*>(il.get())->srcReg }); use != reaching.useOf.end())
					unboxedInts.insert(use->second);
		std::set<uint64_t> constructedAllocations;
		for (const auto& il : il_insns)
			if (auto* call = ilOfKind<CallInstr>(il->Start(), ILInstr::Call))
				if (SsaValue* object = constructedObject(call))
					constructedAllocations.insert(object->defAddr);
		for (const auto& il : il_insns)
			if (auto creation = !constructedAllocations.contains(il->Start()) ? objectCreation(il.get(), fieldsConstructorOfClassId) : std::nullopt)
				creations.emplace(creation->LastAddr(), std::move(*creation));
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::Call)
				if (const auto lookup = mapLookup(static_cast<CallInstr*>(il.get())))
					lookups.emplace(il->Start(), *lookup);
	}

	// Returns the creation that the instruction at the address completes.
	const ObjectCreation* CreationCompletedAt(uint64_t addr) const {
		const auto creation = creations.find(addr);
		return creation != creations.end() ? &creation->second : nullptr;
	}

	// Returns the Dart of an object's creation, such as `AnyhowException(field_8: sse_decode_StringResult)`, and adds the offsets of the fields it passes to passedFields.
	// Fields that are null are left out, as the compiler doesn't store most of them: the allocation fills the object with null.
	std::optional<DartCall> Creation(const ObjectCreation& creation, std::set<int32_t>& passedFields, Consumed& consumed) {
		std::string arguments;
		for (const auto& [offset, store] : creation.storeOfField) {
			if (store->valReg == A64::NULL_REG)
				continue;
			const auto name = creation.constructor->cls->FieldParameterName(offset);
			const auto stored = reaching.useOf.find({ store->Start(), (int)store->valReg });
			const auto value = store->valReg == A64::Register::ZR ? literal("0") : stored != reaching.useOf.end() ? ObjectValue(stored->second, consumed) : std::nullopt;
			if (!name || !value)
				return std::nullopt;
			arguments += std::format("{}{}: {}", arguments.empty() ? "" : ", ", *name, value->text);
			passedFields.insert(offset);
		}
		return DartCall{ std::format("{}({})", creation.constructor->name, arguments), creation.constructor->cls };
	}

	// Returns the lookup that makes the call at the address.
	const MapLookup* LookupAt(uint64_t callAddr) const {
		const auto lookup = lookups.find(callAddr);
		return lookup != lookups.end() ? &lookup->second : nullptr;
	}

	// Returns the Dart of a lookup, such as `AppConfig.config["theme"]`.
	std::optional<std::string> Lookup(const MapLookup& lookup, Consumed& consumed) {
		const auto map = ObjectValue(lookup.map, consumed);
		const auto key = ObjectValue(lookup.key, consumed);
		if (!map || !key)
			return std::nullopt;
		return std::format("{}[{}]", operandText(*map, kPrimaryPrecedence), key->text);
	}

	uint64_t StatementAddr(SsaValue* value) const { return namedResults.at(value).statementAddr; }

	// Returns the Dart of the int that an unboxed value holds: a parameter that the function unboxes,
	// or one that it gets unboxed, as the function's boxing or conversion of it to a double shows.
	std::optional<std::string> IntValue(SsaValue* value) {
		if (value->kind == SsaValue::Def)
			if (auto* unbox = ilOfKind<LoadInt32Instr>(value->defAddr, ILInstr::LoadInt32); unbox != nullptr && (int)unbox->dstReg == value->var.reg) {
				const auto source = reaching.useOf.find({ unbox->Start(), (int)unbox->srcObjReg });
				return source != reaching.useOf.end() ? paramText(source->second) : std::nullopt;
			}
		return unboxedInts.contains(value) ? paramText(value) : std::nullopt;
	}

	// Returns the Dart of the int that the instruction right before the compare, in its block, loads into the register as an immediate,
	// such as r17 in `r17 = 1000000; cmp r2, r17`.
	std::optional<std::string> IntLoadedBefore(CompareInstr* compare, A64::Register reg) {
		const auto it = std::ranges::find_if(il_insns, [&](const auto& il) { return il.get() == compare; });
		if (it == il_insns.begin() || blockContaining(cfg.Blocks(), (*std::prev(it))->Start()) != blockContaining(cfg.Blocks(), compare->Start()))
			return std::nullopt;
		const auto load = (*std::prev(it))->GetRegisterLoad();
		if (load.reg != reg || load.value == nullptr || load.value->RawTypeId() != dart::kIntegerCid
			|| static_cast<VarInteger*>(load.value)->intTypeId != VarValue::NativeInt)
			return std::nullopt;
		return std::to_string(static_cast<VarInteger*>(load.value)->val);
	}

	// Returns the Dart of an object: a parameter, a constant, a double or int the function boxes, a field of `this`,
	// a late field, the variable that holds the result of a call or map lookup written as Dart,
	// or the variable for a value that depends on the path the code took.
	std::optional<Expression> ObjectValue(SsaValue* value, Consumed& consumed) {
		if (const auto variable = ResultVariable(value)) {
			consumed.results.insert(value);
			return Expression{ *variable, kPrimaryPrecedence };
		}
		if (auto expression = constantOrParameter(value, consumed))
			return expression;
		if (value->kind == SsaValue::Def)
			if (auto* box = ilOfKind<BoxInt64Instr>(value->defAddr, ILInstr::BoxInt64); box != nullptr && (int)box->objReg == value->var.reg) {
				const auto source = reaching.useOf.find({ box->Start(), (int)box->srcReg });
				const auto text = source != reaching.useOf.end() ? IntValue(source->second) : std::nullopt;
				if (!text)
					return std::nullopt;
				consumed.instructions.insert(box->Start());
				return Expression{ *text, kPrimaryPrecedence };
			}
		if (auto field = lateField(value, consumed))
			return field;
		if (auto field = thisField(value, consumed))
			return field;
		if (auto number = boxedDouble(value, consumed))
			return number;
		return joinedValue(value, consumed);
	}

	// Returns the Dart of a call to a top-level function, a static method, a factory or a function without a name,
	// such as `TaskbarHelper.clearProgressBar()` or `fn_0x4c7068(arg0)`, with the class of a static method or factory, or the function of the others.
	std::optional<DartCall> StaticCall(CallInstr* call, Consumed& consumed) {
		if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
			return std::nullopt;
		auto* fn = static_cast<DartFunction*>(call->GetFunction());
		const auto arguments = [&] { return callArguments(*fn, call, consumed).value_or(std::string(UnknownArguments)); };
		if (fn->Name() == "__unknown_function__")
			return DartCall{ std::format("fn_{:#x}({})", fn->Address(), arguments()), nullptr, fn };
		const auto& func = dart::Function::Handle(fn->Ptr());
		if (func.IsFactory())
			return constructorCall(*fn, call, constantIn(A64::Register::R1, call->Start()), consumed);
		if (func.kind() != dart::UntaggedFunction::kRegularFunction || !func.is_static() || func.is_extension_member())
			return std::nullopt;
		const auto& cls = fn->Class();
		if (!Util::IsDartIdentifier(fn->Name()) || (!cls.IsTopClass() && !Util::IsDartIdentifier(cls.Name())))
			return std::nullopt;
		if (cls.IsTopClass())
			return DartCall{ std::format("{}({})", fn->Name(), arguments()), nullptr, fn };
		return DartCall{ std::format("{}.{}({})", cls.Name(), fn->Name(), arguments()), &cls };
	}

	// Returns the object that the call initializes, when the function allocated it as an object of the constructor's class.
	// The classes differ when the compiler inlined the constructor of a subclass, which leaves the call of the superclass's constructor.
	SsaValue* constructedObject(CallInstr* call) const {
		if (call->GetFunction() == nullptr || call->GetFunction()->IsStub())
			return nullptr;
		auto* fn = static_cast<DartFunction*>(call->GetFunction());
		if (fn->Ptr() == dart::Function::null() || !dart::Function::Handle(fn->Ptr()).IsGenerativeConstructor())
			return nullptr;
		SsaValue* object = argumentIn(*fn, call, A64::Register::R1);
		ILInstr* allocation = object != nullptr && object->kind == SsaValue::Def ? IlAt(object->defAddr) : nullptr;
		if (allocation == nullptr || !allocatesObject(allocation) || static_cast<CallInstr*>(allocation)->GetFunction()->ReturnType() != fn->Class().Id())
			return nullptr;
		return object;
	}

	// Returns the Dart of a constructor call that initializes the object, such as `UnwatchManager(this)`.
	std::optional<DartCall> GenerativeConstructorCall(CallInstr* call, SsaValue* object, Consumed& consumed) {
		return constructorCall(*call->GetFunction()->AsFunction(), call, constantIn(A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg }, object->defAddr), consumed);
	}

	// Returns the Dart of a call of a constructor, such as `UnwatchManager(this)` or `List<WindowListener>.from(arg0)`.
	// typeArguments is the constant with the type arguments of the object, or null when they aren't constant.
	std::optional<DartCall> constructorCall(DartFunction& fn, CallInstr* call, const VarValue* typeArguments, Consumed& consumed) {
		const auto& cls = fn.Class();
		const auto constructorName = fn.Name().substr(std::min(cls.Name().size() + 1, fn.Name().size()));
		const bool isPrivateToOtherLibrary = constructorName.starts_with('_') && &cls.Library() != libraryOfPrivateNames;
		if (!Util::IsDartIdentifier(cls.Name()) || (!constructorName.empty() && !Util::IsDartIdentifier(constructorName)) || isPrivateToOtherLibrary)
			return std::nullopt;
		std::string typesText;
		if (cls.NumTypeParameters() != 0) {
			if (typeArguments == nullptr || cls.NumTypeArguments() != cls.NumTypeParameters())
				return std::nullopt;
			if (typeArguments->RawTypeId() == dart::kTypeArgumentsCid) {
				const auto& types = static_cast<const VarTypeArgument*>(typeArguments)->typeArgs;
				const auto text = types.ToDartSyntax(DartTypeScope{});
				if (!text)
					return std::nullopt;
				typesText = *text;
				consumed.namedClasses.merge(types.NamedClasses());
			}
			else if (typeArguments->RawTypeId() == dart::kNullCid) {
				for (uint32_t i = 0; i < cls.NumTypeParameters(); ++i)
					typesText += i == 0 ? "<dynamic" : ", dynamic";
				typesText += ">";
			}
			else
				return std::nullopt;
		}
		const auto arguments = callArguments(fn, call, consumed).value_or(std::string(UnknownArguments));
		return DartCall{ std::format("{}{}{}({})", cls.Name(), typesText, constructorName.empty() ? "" : "." + constructorName, arguments), &cls };
	}

	// Returns the Dart of a direct call to an instance method, such as `arg0.toJson()` or `(arg0 / 1000.0).toStringAsFixed(1)`.
	// The receiver comes in r1.
	std::optional<DartCall> InstanceCall(CallInstr* call, Consumed& consumed) {
		auto* callee = call->GetFunction();
		if (callee == nullptr || callee->IsStub())
			return std::nullopt;
		auto* fn = static_cast<DartFunction*>(callee);
		const auto& func = dart::Function::Handle(fn->Ptr());
		if (func.kind() != dart::UntaggedFunction::kRegularFunction || func.is_static() || func.is_extension_member() || !Util::IsDartIdentifier(fn->Name()))
			return std::nullopt;
		// A function that wasn't analyzed is of a library with a dart: URL or of Flutter, which dart/ doesn't write, so a call can't name a private one.
		if (fn->GetAnalyzedData() == nullptr && (fn->Name().starts_with('_') || storesArgumentOnPathTo(call->Start())))
			return std::nullopt;
		SsaValue* receiverValue = argumentIn(*fn, call, A64::Register::R1);
		Consumed receiverConsumed;
		const auto receiver = receiverValue != nullptr ? ObjectValue(receiverValue, receiverConsumed) : std::nullopt;
		if (!receiver)
			return std::nullopt;
		const auto arguments = callArguments(*fn, call, consumed);
		consumed.merge(receiverConsumed);
		return DartCall{ std::format("{}.{}({})", operandText(*receiver, kPrimaryPrecedence), fn->Name(), arguments.value_or(std::string(UnknownArguments))) };
	}

	// Returns the Dart of a call through the dispatch table to a getter or a binary operator, such as `arg0.hashCode` or `arg0 == arg1`,
	// on the object the call's class id was loaded from.
	// A binary operator's second operand is the last argument, which is in the stack slot at SP.
	std::optional<std::string> DispatchCall(GdtCallInstr* call, Consumed& consumed) {
		const auto name = getterOrOperatorNameOfSelector.find(call->Offset());
		SsaValue* classId = reaching.useOf.at({ call->Start(), 0 });
		if (name == getterOrOperatorNameOfSelector.end() || classId->kind != SsaValue::Def)
			return std::nullopt;
		auto* load = ilOfKind<LoadClassIdInstr>(classId->defAddr, ILInstr::LoadClassId);
		if (load == nullptr || (int)load->cidReg != classId->var.reg)
			return std::nullopt;
		const auto receiver = ObjectValue(reaching.useOf.at({ load->Start(), (int)load->objReg }), consumed);
		if (!receiver)
			return std::nullopt;
		if (Util::IsDartIdentifier(name->second))
			return std::format("{}.{}", operandText(*receiver, kPrimaryPrecedence), name->second);
		const auto binaryOperator = kBinaryOperators.find(name->second);
		const auto argumentStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
		if (binaryOperator == kBinaryOperators.end() || argumentStore == reaching.stackArgumentAtCall.end())
			return std::nullopt;
		const auto argument = reaching.useOf.find(argumentStore->second);
		if (argument == reaching.useOf.end())
			return std::nullopt;
		const auto operand = ObjectValue(argument->second, consumed);
		if (!operand)
			return std::nullopt;
		const int operandPrecedence = binaryOperator->second.precedence + 1;
		return std::format("{} {} {}", operandText(*receiver, operandPrecedence), name->second, operandText(*operand, operandPrecedence));
	}

	// Returns the Dart of a map literal when the call creates one.
	// Dart passes Map._fromLiteral the type arguments and an array of the keys and values on the stack.
	std::optional<std::string> MapLiteral(CallInstr* call, Consumed& consumed) {
		if (!IsCallTo(call, kMapFromLiteral))
			return std::nullopt;
		const auto* typeArguments = stackArgumentConstant(call, 1);
		if (typeArguments == nullptr || typeArguments->RawTypeId() != dart::kTypeArgumentsCid)
			return std::nullopt;
		const auto& types = static_cast<const VarTypeArgument*>(typeArguments)->typeArgs;
		const auto typesText = types.ToDartSyntax(DartTypeScope{});
		if (!typesText)
			return std::nullopt;
		const auto entries = mapEntries(call, consumed);
		if (!entries)
			return std::nullopt;
		consumed.namedClasses.merge(types.NamedClasses());
		return *typesText + "{" + *entries + "}";
	}

	// Returns the Dart of a store to a field of `this`, such as `this._offset = arg0`, when the value stored can be written.
	std::optional<std::string> ThisFieldStore(StoreFieldInstr* store, Consumed& consumed) {
		const auto name = thisFieldName(store->Start(), store->objReg, store->offset);
		if (!name)
			return std::nullopt;
		const auto value = storedValue(store->Start(), store->valReg, consumed);
		return value ? std::optional(std::format("this.{} = {}", *name, *value)) : std::nullopt;
	}

	// Returns the Dart of a store to a static field or top-level variable, such as `AppConfig.config = newMap`, when both the field and the value can be written.
	// Final fields are left out, because the code that initializes one also checks that it isn't set yet.
	std::optional<std::string> StaticFieldStore(StoreStaticFieldInstr* store, Consumed& consumed) {
		const auto* field = staticFieldAt(store->fieldOffset);
		const auto name = field != nullptr && !field->IsFinal() ? staticFieldName(*field, consumed) : std::nullopt;
		const auto value = storedValue(store->Start(), store->valReg, consumed);
		return name && value ? std::optional(std::format("{} = {}", *name, *value)) : std::nullopt;
	}

	// Returns the Dart of the result of a call to an instance method that a string interpolation reads, when the interpolation is its only use.
	std::optional<std::string> CallResult(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Def || value->var.reg != 0)
			return std::nullopt;
		auto* call = ilOfKind<CallInstr>(value->defAddr, ILInstr::Call);
		if (call == nullptr || useAddrs(value).size() != 1)
			return std::nullopt;
		Consumed callConsumed;
		const auto instanceCall = InstanceCall(call, callConsumed);
		if (!instanceCall || instanceCall->text.find(UnknownArguments) != std::string::npos)
			return std::nullopt;
		consumed.merge(callConsumed);
		consumed.instructions.insert(call->Start());
		return instanceCall->text;
	}

	// Returns whether every call and field store from the first instruction that an interpolation or its elements stand for up to the return at returnAddr
	// is also one they stand for, and in the same block as the return.
	bool RunsInOrder(const std::set<uint64_t>& interpolationAddrs, const std::set<uint64_t>& elementsConsumed, uint64_t returnAddr) const {
		auto consumed = interpolationAddrs;
		consumed.insert(elementsConsumed.begin(), elementsConsumed.end());
		const int returnBlock = blockContaining(cfg.Blocks(), returnAddr);
		return std::ranges::none_of(il_insns, [&](const auto& il) {
			return il->Start() >= *consumed.begin() && il->Start() < returnAddr && mayChangeFields(il.get())
				&& !(consumed.contains(il->Start()) && blockContaining(cfg.Blocks(), il->Start()) == returnBlock);
		});
	}

	// Returns the addresses of the instructions of the null check that `!` after the call stands for:
	// the compare of the call's result with null right after the call, the branch on that compare, and the call of the stub that throws.
	std::optional<std::set<uint64_t>> NullCheckOfResult(CallInstr* call) {
		const auto it = std::ranges::find_if(il_insns, [&](const auto& il) { return il.get() == call; });
		if (std::distance(it, il_insns.end()) < 3 || (*std::next(it))->Kind() != ILInstr::Compare || (*std::next(it, 2))->Kind() != ILInstr::ConditionalBranch)
			return std::nullopt;
		auto* compare = static_cast<CompareInstr*>(std::next(it)->get());
		auto* branch = static_cast<ConditionalBranchInstr*>(std::next(it, 2)->get());
		const auto compared = reaching.useOf.find({ compare->Start(), (int)compare->lhs.reg });
		const auto result = reaching.defOf.find({ call->Start(), 0 });
		if (compare->op != CompareInstr::Op::Cmp || !compare->rhs.IsNull() || compared == reaching.useOf.end() || result == reaching.defOf.end()
			|| compared->second != result->second || branch->form != ConditionalBranchInstr::Form::Flags || branch->cc != ARM64_CC_EQ)
			return std::nullopt;
		const auto stubCall = nullCastErrorCall(blockContaining(cfg.Blocks(), branch->trueTarget));
		if (!stubCall)
			return std::nullopt;
		return std::set{ compare->Start(), branch->Start(), *stubCall };
	}

	// Lets the expressions written after this read the value from a variable, which the statement at the address sets.
	void AddNamedResult(SsaValue* value, uint64_t statementAddr, const std::string& name) {
		namedResults.insert_or_assign(value, NamedResult{ name, statementAddr, std::nullopt });
	}

	// Returns the awaited value when it is the result of a call that `await` can be written in front of, as in `await this.stopServer()`, or null:
	// nothing else uses the result, and no other call or field store runs in between.
	SsaValue* CallResultOnlyAwaited(const ILInstr* await) const {
		SsaValue* value = reaching.useOf.at({ await->Start(), 0 });
		const auto result = namedResults.find(value);
		if (result == namedResults.end() || useAddrs(value).size() != 1 || std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 0
			|| blockContaining(cfg.Blocks(), result->second.statementAddr) != blockContaining(cfg.Blocks(), await->Start())
			|| anyInstructionBetween(cfg, il_insns, result->second.statementAddr, await->Start(), callsOrStoresField))
			return nullptr;
		return value;
	}

	const std::string& SuggestedName(SsaValue* value) const { return namedResults.at(value).suggestedName; }

	// Returns the replacement when the code only uses the value as `value ?? fallback`, and the fallback can be written as Dart.
	std::optional<NullReplacement> ReplacementOfNull(const SsaValue* value, Consumed& consumed) const {
		const auto& blocks = cfg.Blocks();
		const int block = blockContaining(blocks, value->defAddr);
		const auto branch = equalityBranch(blocks, il_insns, block);
		if (!branch || !branch->compare->rhs.IsNull() || useAddrs(value) != std::vector{ branch->compare->Start() }
			|| std::ranges::count(value->users, nullptr, &SsaValue::replacedBy) != 1)
			return std::nullopt;
		const int nullBlock = blockContaining(blocks, branch->targetWhereEqual);
		if (blocks[nullBlock].preds != std::vector{ block } || blocks[nullBlock].succs.size() != 1)
			return std::nullopt;
		const int joinBlock = blocks[nullBlock].succs[0];
		const auto& preds = blocks[joinBlock].preds;
		if (preds.size() != 2)
			return std::nullopt;
		// A phi has its operands in the order of the predecessors of its block.
		const int nullIndex = preds[0] == nullBlock ? 0 : 1;
		SsaValue* result = *std::ranges::find(value->users, nullptr, &SsaValue::replacedBy);
		if (result->block != joinBlock || finalReplacement(result->operands[1 - nullIndex]) != value)
			return std::nullopt;
		const auto fallback = constantOrParameter(finalReplacement(result->operands[nullIndex]), consumed);
		return fallback ? std::optional(NullReplacement{ result, " ?? " + fallback->text }) : std::nullopt;
	}

	// Returns the name of the variable that holds the result of a call or map lookup written as Dart.
	std::optional<std::string> ResultVariable(SsaValue* value) {
		const auto result = namedResults.find(value);
		if (result == namedResults.end())
			return std::nullopt;
		auto& variable = result->second.variable;
		if (!variable)
			variable = takeName(result->second.suggestedName);
		return variable;
	}

	// Returns the Dart of the object the register holds where the instruction at the address reads it.
	std::optional<Expression> ObjectAt(uint64_t addr, A64::Register reg, Consumed& consumed) {
		if (const auto use = reaching.useOf.find({ addr, (int)reg }); use != reaching.useOf.end())
			return ObjectValue(use->second, consumed);
		// The code often loads a constant into a scratch register, which the SSA doesn't track.
		return expressionOf(RenderConstant(constantIn(reg, addr)), consumed);
	}

	const JoinVariable& VariableOfJoinedValue(SsaValue* value) const { return joinVariables.at(value); }

	ILInstr* IlAt(uint64_t addr) const {
		const auto it = ilAt.find(addr);
		return it != ilAt.end() ? it->second : nullptr;
	}

private:
	std::optional<Expression> constantOrParameter(SsaValue* value, Consumed& consumed) const {
		return expressionOf(RenderReturnValue(il_insns, reaching, params, isRecovered, value), consumed);
	}

	std::optional<Expression> expressionOf(const ReturnValueRender& render, Consumed& consumed) const {
		if (!render.grounded || !std::ranges::all_of(render.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); }))
			return std::nullopt;
		consumed.namedClasses.insert(render.namedClasses.begin(), render.namedClasses.end());
		auto expression = literal(render.text);
		expression.equalsOnlyItself = render.equalsOnlyItself;
		return expression;
	}

	// Returns the Dart of the value that the instruction at the address stores from the register.
	std::optional<std::string> storedValue(uint64_t storeAddr, A64::Register valReg, Consumed& consumed) {
		if (valReg == A64::NULL_REG)
			return "null";
		const auto value = ObjectAt(storeAddr, valReg, consumed);
		return value ? std::optional(value->text) : std::nullopt;
	}

	// Returns the creation of an object that the instruction allocates, when its fields are all stored in the same block
	// and nothing uses the object before the last of those stores.
	std::optional<ObjectCreation> objectCreation(ILInstr* allocation, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId) const {
		const auto* callee = allocation->Kind() == ILInstr::Call ? static_cast<CallInstr*>(allocation)->GetFunction() : nullptr;
		const auto constructor = callee != nullptr ? fieldsConstructorOfClassId.find(callee->ReturnType()) : fieldsConstructorOfClassId.end();
		const auto object = reaching.defOf.find({ allocation->Start(), 0 });
		if (constructor == fieldsConstructorOfClassId.end() || object == reaching.defOf.end())
			return std::nullopt;
		ObjectCreation creation{ object->second, &constructor->second, {}, { allocation->Start() } };
		std::set<std::pair<uint64_t, int>> storeTargets;
		for (const auto& il : il_insns) {
			if (il->Kind() != ILInstr::StoreField && il->Kind() != ILInstr::WriteBarrier)
				continue;
			const auto objReg = il->Kind() == ILInstr::StoreField ? static_cast<StoreFieldInstr*>(il.get())->objReg : static_cast<WriteBarrierInstr*>(il.get())->objReg;
			const auto target = reaching.useOf.find({ il->Start(), (int)objReg });
			if (target == reaching.useOf.end() || target->second != creation.object)
				continue;
			if (blockContaining(cfg.Blocks(), il->Start()) != blockContaining(cfg.Blocks(), allocation->Start()))
				return std::nullopt;
			storeTargets.insert(target->first);
			creation.instructions.insert(il->Start());
			if (il->Kind() == ILInstr::StoreField) {
				auto* store = static_cast<StoreFieldInstr*>(il.get());
				creation.storeOfField[(int32_t)store->offset + dart::kHeapObjectTag] = store;
			}
		}
		const auto usesObjectBeforeComplete = [&](const auto& use) {
			return use.second == creation.object && use.first.first <= creation.LastAddr() && !storeTargets.contains(use.first);
		};
		if (std::ranges::any_of(reaching.useOf, usesObjectBeforeComplete) || std::ranges::any_of(reaching.registerAtCall, usesObjectBeforeComplete))
			return std::nullopt;
		return creation;
	}

	// Returns the lookup that the call is part of, when the code after the call turns `_data` into null.
	std::optional<MapLookup> mapLookup(CallInstr* call) const {
		if (call->GetFunction() == nullptr || !IsGetValueOrData(call->GetFunction()->FullName()))
			return std::nullopt;
		const auto argumentRegisters = *ArgumentRegistersOf(*call->GetFunction()->AsFunction());
		SsaValue* map = reaching.useOf.at({ call->Start(), (int)argumentRegisters[0] });
		SsaValue* key = reaching.useOf.at({ call->Start(), (int)argumentRegisters[1] });
		SsaValue* valueOrData = reaching.defOf.at({ call->Start(), 0 });
		const auto& blocks = cfg.Blocks();
		const int block = blockContaining(blocks, call->Start());
		const auto branch = equalityBranch(blocks, il_insns, block);
		if (!branch)
			return std::nullopt;
		LoadFieldInstr* dataLoad = nullptr;
		bool comparesResult = false;
		for (const auto& operand : { branch->compare->lhs, branch->compare->rhs }) {
			const auto compared = reaching.useOf.find({ branch->compare->Start(), (int)operand.reg });
			if (compared == reaching.useOf.end() || compared->second->kind != SsaValue::Def)
				return std::nullopt;
			if (compared->second == valueOrData)
				comparesResult = true;
			else
				dataLoad = ilOfKind<LoadFieldInstr>(compared->second->defAddr, ILInstr::LoadField);
		}
		if (!comparesResult || dataLoad == nullptr || dataLoad->offset != dart::LinkedHashBase::data_offset() - dart::kHeapObjectTag
			|| reaching.useOf.at({ dataLoad->Start(), (int)dataLoad->objReg }) != map)
			return std::nullopt;
		const int missingBlock = blockContaining(blocks, branch->targetWhereEqual);
		if (blocks[missingBlock].preds != std::vector{ block } || blocks[missingBlock].succs.size() != 1)
			return std::nullopt;
		const auto isNullOfMissingBlock = [&](SsaValue* value) {
			if (value->kind != SsaValue::Def || blockContaining(blocks, value->defAddr) != missingBlock)
				return false;
			const auto load = IlAt(value->defAddr)->GetRegisterLoad();
			return load.value != nullptr && load.value->RawTypeId() == dart::kNullCid;
		};
		for (SsaValue* value : valueOrData->users)
			if (value->replacedBy == nullptr && value->operands.size() == 2 && value->block == blocks[missingBlock].succs[0]
				&& std::ranges::any_of(value->operands, isNullOfMissingBlock))
				return MapLookup{ map, key, value, dataLoad };
		return std::nullopt;
	}

	// Returns whether the instruction may change a field that the function reads, which creating an object doesn't.
	bool mayChangeFields(ILInstr* il) const {
		return callsOrStoresField(il)
			&& std::ranges::none_of(creations, [&](const auto& creation) { return creation.second.instructions.contains(il->Start()); });
	}

	// Returns whether an instruction on a path from the function's entry to the address passes an argument on the stack.
	bool storesArgumentOnPathTo(uint64_t addr) const {
		const int addrBlock = blockContaining(cfg.Blocks(), addr);
		const auto isBeforeAddr = reachedBlocks(cfg.Blocks(), addrBlock, false);
		return std::ranges::any_of(il_insns, [&](const auto& il) {
			if (il->Kind() != ILInstr::MoveArgument)
				return false;
			const int block = blockContaining(cfg.Blocks(), il->Start());
			return isBeforeAddr[block] && (block != addrBlock || il->Start() < addr);
		});
	}

	const FunctionCfg& cfg;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	std::unordered_map<uint64_t, ILInstr*> ilAt;
	MachineCode machineCode;
	const SsaReachingDefs& reaching;
	FnParams& params;
	bool isRecovered;
	const DartLibrary* libraryOfPrivateNames;
	const DartClass* thisClass;
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector;
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt;
	const std::function<bool(const DartClass&)>& isNameable;
	std::set<SsaValue*> unboxedInts;
	std::map<uint64_t, ObjectCreation> creations;
	std::map<uint64_t, MapLookup> lookups;
	std::map<SsaValue*, NamedResult> namedResults;
	std::map<SsaValue*, JoinVariable> joinVariables;
	std::set<std::string> takenNames;

	std::string takeName(const std::string& name) {
		auto taken = name;
		for (int number = 2; !takenNames.insert(taken).second; ++number)
			taken = name + std::to_string(number);
		return taken;
	}

	// Returns the variable for a value that depends on the path the code took, when what every path sets it to can be written as Dart.
	std::optional<Expression> joinedValue(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Phi)
			return std::nullopt;
		if (!joinVariables.contains(value)) {
			JoinVariable variable;
			const auto preds = cfg.ReachablePreds(value->block);
			for (size_t i = 0; i < preds.size(); ++i) {
				JoinVariable::Assignment assignment;
				const auto assigned = ObjectValue(finalReplacement(value->operands[i]), assignment.consumed);
				if (!assigned || !canBeReadAtEndOf(preds[i], assignment.consumed))
					return std::nullopt;
				assignment.text = assigned->text;
				variable.assignmentAfterBlock.emplace(preds[i], std::move(assignment));
			}
			variable.name = takeName("value");
			joinVariables.emplace(value, std::move(variable));
		}
		consumed.joinedValues.insert(value);
		return Expression{ joinVariables.at(value).name, kPrimaryPrecedence };
	}

	// Returns whether the expression only boxes ints and loads fields that can't change before the end of the block.
	bool canBeReadAtEndOf(int block, const Consumed& expression) const {
		const uint64_t lastAddr = cfg.BlockEnd(block) - 1;
		return std::ranges::all_of(expression.instructions, [&](uint64_t addr) {
			const auto kind = IlAt(addr)->Kind();
			return kind == ILInstr::BoxInt64
				|| (kind == ILInstr::LoadField && !anyInstructionBetween(cfg, il_insns, addr, lastAddr, [&](ILInstr* il) { return mayChangeFields(il); }));
		});
	}

	template <typename T>
	T* ilOfKind(uint64_t addr, ILInstr::ILKind kind) const {
		ILInstr* il = IlAt(addr);
		return il != nullptr && il->Kind() == kind ? static_cast<T*>(il) : nullptr;
	}

	// Returns the address of the call that the block makes to a stub that throws a null cast error, when the block does nothing else.
	std::optional<uint64_t> nullCastErrorCall(int block) const {
		std::optional<uint64_t> stubCall;
		for (const auto& il : il_insns) {
			if (blockContaining(cfg.Blocks(), il->Start()) != block)
				continue;
			if (!IsCallTo(il.get(), "NullCastErrorSharedWithoutFPURegsStub") && !IsCallTo(il.get(), "NullCastErrorSharedWithFPURegsStub"))
				return std::nullopt;
			stubCall = il->Start();
		}
		return stubCall;
	}

	// Returns the Dart of a field of `this` that the value was read from, such as `this._offset`, named as dart/ declares it.
	std::optional<Expression> thisField(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		auto* load = ilOfKind<LoadFieldInstr>(value->defAddr, ILInstr::LoadField);
		if (load == nullptr || (int)load->dstReg != value->var.reg)
			return std::nullopt;
		const auto name = thisFieldName(load->Start(), load->objReg, load->offset);
		const auto mayChange = [&](ILInstr* il) { return mayChangeFields(il); };
		if (!name || std::ranges::any_of(useAddrs(value), [&](uint64_t use) { return anyInstructionBetween(cfg, il_insns, load->Start(), use, mayChange); }))
			return std::nullopt;
		consumed.instructions.insert(load->Start());
		return Expression{ "this." + *name, kPrimaryPrecedence };
	}

	// A read of a late field: the load of the field, the call to a stub for when the field isn't set,
	// and the address where the code goes on with the field's value.
	struct LateFieldRead {
		ILInstr* load;
		ILInstr* stubCall;
		uint64_t end;
	};

	// Returns the read that the value comes from, when it reads a late field with an initializer.
	// The stub sets the field and returns its value, which meets the loaded value in a phi.
	std::optional<LateFieldRead> lateFieldReadWithInitializer(SsaValue* value) const {
		if (value->kind != SsaValue::Phi || value->operands.size() != 2)
			return std::nullopt;
		ILInstr* load = nullptr;
		ILInstr* stubCall = nullptr;
		for (SsaValue* operand : value->operands) {
			operand = finalReplacement(operand);
			if (operand->kind != SsaValue::Def)
				return std::nullopt;
			if (ILInstr* il = IlAt(operand->defAddr); il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField)
				load = il;
			else if (IsCallTo(il, "InitLateFinalInstanceFieldStub") || IsCallTo(il, "InitLateInstanceFieldStub")
				|| IsCallTo(il, "InitLateFinalStaticFieldStub") || IsCallTo(il, "InitLateStaticFieldStub"))
				stubCall = il;
		}
		if (load == nullptr || stubCall == nullptr)
			return std::nullopt;
		return LateFieldRead{ load, stubCall, value->defAddr };
	}

	// Returns the read that the value comes from, when it reads a late field without an initializer.
	// The stub throws, and the code jumps to its call when the loaded value shows that the field isn't set.
	std::optional<LateFieldRead> lateFieldReadWithoutInitializer(SsaValue* value) const {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		ILInstr* load = IlAt(value->defAddr);
		if (load->Kind() != ILInstr::LoadField && load->Kind() != ILInstr::LoadStaticField)
			return std::nullopt;
		const auto branchIt = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Start() > load->Start() && il->Kind() == ILInstr::ConditionalBranch; });
		if (branchIt == il_insns.end() || (*std::prev(branchIt))->Kind() != ILInstr::Compare)
			return std::nullopt;
		auto* compare = static_cast<CompareInstr*>(std::prev(branchIt)->get());
		const auto compared = reaching.useOf.find({ compare->Start(), (int)compare->lhs.reg });
		if (compared == reaching.useOf.end() || compared->second != value)
			return std::nullopt;
		auto* branch = static_cast<ConditionalBranchInstr*>(branchIt->get());
		const int errorBlock = blockContaining(cfg.Blocks(), branch->trueTarget);
		const auto stubCall = std::ranges::find_if(il_insns, [&](const auto& il) {
			return blockContaining(cfg.Blocks(), il->Start()) == errorBlock
				&& (IsCallTo(il.get(), "LateInitializationErrorSharedWithoutFPURegsStub") || IsCallTo(il.get(), "LateInitializationErrorSharedWithFPURegsStub"));
		});
		if (stubCall == il_insns.end())
			return std::nullopt;
		return LateFieldRead{ load, stubCall->get(), branch->falseTarget };
	}

	// Returns whether code of libraryOfPrivateNames can name the field. A parameter hides a top-level variable of the same name.
	bool isNameableField(const DartField& field) const {
		const bool isPrivateToOtherLibrary = field.Name().starts_with('_') && &field.cls.Library() != libraryOfPrivateNames;
		const bool isHidden = field.cls.IsTopClass() && std::ranges::any_of(params.params, [&](const FnParamInfo& param) { return param.name == field.Name(); });
		return !isPrivateToOtherLibrary && !isHidden && Util::IsDartIdentifier(field.Name());
	}

	// Returns how Dart names a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	std::optional<std::string> staticFieldName(const DartField& field, Consumed& consumed) const {
		if (!isNameableField(field))
			return std::nullopt;
		consumed.staticFields.insert(&field);
		return field.cls.IsTopClass() ? field.Name() : std::format("{}.{}", field.cls.Name(), field.Name());
	}

	// Returns the Dart of a read of a late field: a field of an object, such as `this._unwatchManager`,
	// a static field, such as `WindowManager.instance`, or a top-level variable, such as `trayManager`.
	// Dart makes a static field or top-level variable late when its initializer isn't a constant.
	// Right before the call to the stub, the code loads the field's Field object.
	// Reading the field can run its initializer or throw, so the read isn't written when its value is used after a later call or field store,
	// or in a later block than the one that starts where the read ends, as a branch may skip that later block.
	std::optional<Expression> lateField(SsaValue* value, Consumed& consumed) {
		auto read = lateFieldReadWithInitializer(value);
		if (!read)
			read = lateFieldReadWithoutInitializer(value);
		if (!read)
			return std::nullopt;
		const auto stubCallIt = std::ranges::find_if(il_insns, [&](const auto& il) { return il.get() == read->stubCall; });
		const auto& field = static_cast<VarField*>((*std::prev(stubCallIt))->GetRegisterLoad().value)->field;
		if (!isNameableField(field))
			return std::nullopt;
		const auto wouldChangeOrderAt = [&](uint64_t use) {
			const auto* creation = CreationCompletedAt(use);
			const auto* lookup = LookupAt(use);
			// A constructor call takes its arguments in the order of the fields, and a lookup reads the map before the key,
			// so a field read after this one can come before it.
			const bool laterReadCanComeFirst = creation != nullptr || (lookup != nullptr && lookup->key == value);
			return std::ranges::any_of(il_insns, [&](const auto& il) {
				if (il->Start() < read->end || il->Start() >= use)
					return false;
				const bool isFieldLoad = il->Kind() == ILInstr::LoadField || il->Kind() == ILInstr::LoadStaticField;
				return (isFieldLoad && laterReadCanComeFirst)
					|| (callsOrStoresField(il.get()) && !(creation != nullptr && creation->instructions.contains(il->Start())));
			});
		};
		const int blockAfterRead = blockContaining(cfg.Blocks(), read->end);
		if (std::ranges::any_of(useAddrs(value), [&](uint64_t use) {
			return use >= read->end && (blockContaining(cfg.Blocks(), use) != blockAfterRead || wouldChangeOrderAt(use));
		}))
			return std::nullopt;
		std::string text;
		if (read->load->Kind() == ILInstr::LoadField) {
			const auto object = ObjectValue(reaching.useOf.at({ read->load->Start(), (int)static_cast<LoadFieldInstr*>(read->load)->objReg }), consumed);
			if (!object)
				return std::nullopt;
			text = std::format("{}.{}", operandText(*object, kPrimaryPrecedence), field.Name());
		}
		else {
			text = *staticFieldName(field, consumed);
		}
		for (const auto& il : il_insns)
			if (il->Start() >= read->load->Start() && il->Start() < read->end)
				consumed.instructions.insert(il->Start());
		consumed.instructions.insert(read->stubCall->Start());
		return Expression{ std::move(text), kPrimaryPrecedence };
	}

	// Returns the name dart/ declares for the field at the untagged offset in the object that objReg holds at addr, when that object is `this`.
	std::optional<std::string> thisFieldName(uint64_t addr, A64::Register objReg, uint32_t offset) {
		if (thisClass == nullptr)
			return std::nullopt;
		const auto object = reaching.useOf.find({ addr, (int)objReg });
		if (object == reaching.useOf.end() || object->second->kind != SsaValue::Param || paramText(object->second) != "this")
			return std::nullopt;
		return thisClass->DeclaredFieldName((int32_t)offset + dart::kHeapObjectTag);
	}

	// Returns the addresses of the instructions that use the value: as an operand, as an argument of a call, or to return it.
	// A value stored in an object the function creates is used where the creation is complete, as that is where the constructor call is written.
	// For the same reason, a map that a lookup loads `_data` from is used at the lookup's call.
	std::vector<uint64_t> useAddrs(const SsaValue* value) const {
		std::vector<uint64_t> addrs;
		for (const auto& [use, usedValue] : reaching.useOf)
			if (usedValue == value) {
				const auto creation = std::ranges::find_if(creations, [&](const auto& entry) { return entry.second.instructions.contains(use.first); });
				const auto lookup = std::ranges::find_if(lookups, [&](const auto& entry) { return entry.second.dataLoad->Start() == use.first; });
				addrs.push_back(creation != creations.end() ? creation->first : lookup != lookups.end() ? lookup->first : use.first);
			}
		for (const auto& [use, usedValue] : reaching.registerAtCall)
			if (usedValue == value)
				addrs.push_back(use.first);
		for (const auto& [returnAddr, returnedValue] : reaching.returnOf)
			if (returnedValue == value)
				addrs.push_back(returnAddr);
		return addrs;
	}

	std::optional<std::string> paramText(SsaValue* value) {
		const auto render = RenderReturnValue(il_insns, reaching, params, isRecovered, value);
		return render.kind == ReturnValueKind::Param ? std::optional(render.text) : std::nullopt;
	}

	bool hasStackArguments(const CallInstr* call) const {
		const auto store = reaching.stackArgumentAtCall.lower_bound({ call->Start(), 0 });
		if (store != reaching.stackArgumentAtCall.end() && store->first.first == call->Start())
			return true;
		// The stack arguments of a call can be stored in the blocks before its own, when a value among the arguments depends on a condition.
		const uint64_t blockStart = cfg.Blocks()[blockContaining(cfg.Blocks(), call->Start())].startAddr;
		const bool followsCallInBlock = std::ranges::any_of(il_insns, [&](const auto& il) { return il->Start() >= blockStart && il->Start() < call->Start() && classifyIl(il.get()) == IlClass::Call; });
		return !followsCallInBlock && storesArgumentOnPathTo(call->Start());
	}

	// Returns the value that the register has when the function is called.
	SsaValue* argumentIn(DartFunction& fn, const CallInstr* call, A64::Register reg) const {
		const auto& values = fn.GetAnalyzedData() != nullptr ? reaching.useOf : reaching.registerAtCall;
		const auto it = values.find({ call->Start(), (int)reg });
		return it != values.end() ? it->second : nullptr;
	}

	// Returns the registers of the explicit arguments of a call to the function, or nothing when they aren't known:
	// when it has optional or type parameters, when a parameter may hold a double and the function doesn't show which register it comes in,
	// or when the app lost the function's type and the call may pass more arguments than the function is known to read from registers.
	// The registers of a function that wasn't analyzed are those Dart passes arguments in, in order.
	std::optional<std::vector<A64::Register>> explicitArgumentRegisters(DartFunction& fn, const CallInstr* call) const {
		const auto* analyzed = fn.GetAnalyzedData();
		const auto& func = dart::Function::Handle(fn.Ptr());
		const auto& sig = dart::FunctionType::Handle(func.IsNull() ? dart::FunctionType::null() : dart::Function::Handle(functionWithType(func)).signature());
		if (sig.IsNull()) {
			const auto registers = ExplicitParameterRegisters(fn);
			if (!registers || analyzed->params.empty() || hasStackArguments(call))
				return std::nullopt;
			const bool mayPassMore = std::ranges::any_of(PossibleFurtherArgumentRegisters(fn), [&](A64::Register reg) { return !machineCode.IsUnwrittenSinceCall(reg, call->Start()); });
			return mayPassMore ? std::nullopt : registers;
		}
		if (sig.IsGeneric() || sig.NumOptionalParameters() != 0)
			return std::nullopt;
		if (sig.NumParameters() == sig.num_implicit_parameters())
			return std::vector<A64::Register>{};
		bool anyParameterMayHoldDouble = false;
		for (int i = sig.num_implicit_parameters(); i < sig.NumParameters(); ++i)
			anyParameterMayHoldDouble = anyParameterMayHoldDouble || mayHoldDouble(dart::AbstractType::Handle(sig.ParameterTypeAt(i)));
		std::vector<A64::Register> registers;
		if (analyzed != nullptr && !anyParameterMayHoldDouble)
			registers = analyzed->params.ArgumentRegisters();
		else if (analyzed != nullptr)
			for (const auto& param : analyzed->params.params)
				registers.push_back(param.paramReg);
		else if (!anyParameterMayHoldDouble && !storesArgumentOnPathTo(call->Start()))
			for (int i = 0; i < sig.NumParameters() && i < (int)std::size(dart::DartCallingConvention::kCpuRegistersForArgs); ++i)
				registers.push_back(A64::Register{ dart::DartCallingConvention::kCpuRegistersForArgs[i] });
		if ((int)registers.size() != sig.NumParameters() || !std::ranges::all_of(registers, &A64::Register::IsSet))
			return std::nullopt;
		registers.erase(registers.begin(), registers.begin() + sig.num_implicit_parameters());
		return registers;
	}

	// Returns the Dart of the explicit arguments of a call to the function, such as `arg0, "light"`,
	// when each of them is an object expression, an unboxed int, or an odd immediate, which only an unboxed int can be.
	std::optional<std::string> callArguments(DartFunction& fn, const CallInstr* call, Consumed& consumed) {
		const auto registers = explicitArgumentRegisters(fn, call);
		if (!registers)
			return std::nullopt;
		Consumed argumentsConsumed;
		std::string text;
		for (const auto reg : *registers) {
			SsaValue* value = argumentIn(fn, call, reg);
			if (value == nullptr)
				return std::nullopt;
			auto argument = ObjectValue(value, argumentsConsumed);
			if (!argument)
				if (const auto intText = IntValue(value).value_or(oddImmediate(value).value_or("")); !intText.empty())
					argument = literal(intText);
			if (!argument)
				return std::nullopt;
			text += (text.empty() ? "" : ", ") + argument->text;
		}
		consumed.merge(argumentsConsumed);
		return text;
	}

	// Returns an odd immediate the value was loaded as: a Smi is even, so only an unboxed int can be odd.
	std::optional<std::string> oddImmediate(SsaValue* value) {
		if (value->kind != SsaValue::Def)
			return std::nullopt;
		ILInstr* il = IlAt(value->defAddr);
		if (il == nullptr || il->Kind() != ILInstr::LoadValue)
			return std::nullopt;
		const auto load = il->GetRegisterLoad();
		if ((int)load.reg != value->var.reg || load.value == nullptr || load.value->RawTypeId() != dart::kIntegerCid
			|| static_cast<VarInteger*>(load.value)->intTypeId != VarValue::NativeInt || (static_cast<VarInteger*>(load.value)->val & 1) == 0)
			return std::nullopt;
		return std::to_string(static_cast<VarInteger*>(load.value)->val);
	}

	// Returns the Dart of a double the function boxes: its inline allocation and the allocation stub its slow path calls
	// meet in a phi, and the one store to the new object sets its value before anything else reads it.
	std::optional<Expression> boxedDouble(SsaValue* value, Consumed& consumed) {
		if (value->kind != SsaValue::Phi || value->operands.size() != 2)
			return std::nullopt;
		ILInstr* allocation = nullptr;
		ILInstr* stubCall = nullptr;
		for (SsaValue* operand : value->operands) {
			operand = finalReplacement(operand);
			if (operand->kind != SsaValue::Def)
				return std::nullopt;
			if (auto* allocate = ilOfKind<AllocateObjectInstr>(operand->defAddr, ILInstr::AllocateObject);
				allocate != nullptr && allocate->dartCls.Id() == dart::kDoubleCid && (int)allocate->dstReg == operand->var.reg)
				allocation = allocate;
			else if (ILInstr* il = IlAt(operand->defAddr); il != nullptr && IsCallTo(il, "AllocateDoubleStub") && operand->var.reg == 0)
				stubCall = il;
		}
		if (allocation == nullptr || stubCall == nullptr)
			return std::nullopt;
		std::vector<StoreFieldInstr*> stores;
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::StoreField)
				if (const auto use = reaching.useOf.find({ il->Start(), (int)static_cast<StoreFieldInstr*>(il.get())->objReg }); use != reaching.useOf.end() && use->second == value)
					stores.push_back(static_cast<StoreFieldInstr*>(il.get()));
		if (stores.size() != 1 || stores[0]->offset != dart::Double::value_offset() - dart::kHeapObjectTag || !stores[0]->valReg.IsDecimal())
			return std::nullopt;
		auto* store = stores[0];
		const int storeBlock = blockContaining(cfg.Blocks(), store->Start());
		for (const auto& [use, usedValue] : reaching.useOf)
			if (usedValue == value && use.first != store->Start() && (use.first < store->Start() || blockContaining(cfg.Blocks(), use.first) != storeBlock))
				return std::nullopt;
		const auto stored = doubleIn(store->valReg, store->Start());
		if (!stored)
			return std::nullopt;
		consumed.instructions.insert({ allocation->Start(), stubCall->Start(), store->Start() });
		return asDouble(*stored);
	}

	// Returns the Dart of the entries of the map that the call creates, each on its own line, such as `"vue": Ghl,`.
	// Dart evaluates them where the map is written, which is after the code did. So this returns nothing when the code
	// may change a field between reading it for an entry and creating the map. Instructions that the entries stand for don't count.
	std::optional<std::string> mapEntries(CallInstr* call, Consumed& consumed) {
		if (const auto* array = stackArgumentConstant(call, 0); array != nullptr && array->RawTypeId() == dart::kArrayCid
			&& static_cast<const VarArray*>(array)->ptr == dart::Object::empty_array().ptr())
			return "";
		const auto array = FilledArrayPassedTo(il_insns, reaching, params, isRecovered, call);
		if (!array || !std::ranges::is_sorted(array->elements, {}, &FilledArray::Element::storeAddr))
			return std::nullopt;
		std::string text = "\n";
		Consumed entriesConsumed;
		std::optional<uint64_t> firstStoreOfReadValue;
		for (size_t i = 0; i < array->elements.size(); ++i) {
			const auto& element = array->elements[i];
			Consumed elementConsumed;
			const auto elementText = mapElement(element, elementConsumed);
			if (!elementText)
				return std::nullopt;
			if (!firstStoreOfReadValue && !elementConsumed.instructions.empty())
				firstStoreOfReadValue = element.storeAddr;
			entriesConsumed.merge(elementConsumed);
			text += i % 2 == 0 ? "  " + *elementText + ": " : *elementText + ",\n";
		}
		entriesConsumed.instructions.insert(array->instructionAddrs.begin(), array->instructionAddrs.end());
		const auto mayChangeEntry = [&](ILInstr* il) { return callsOrStoresField(il) && !entriesConsumed.instructions.contains(il->Start()); };
		if (firstStoreOfReadValue && anyInstructionBetween(cfg, il_insns, *firstStoreOfReadValue, call->Start(), mayChangeEntry))
			return std::nullopt;
		consumed.merge(entriesConsumed);
		return text;
	}

	std::optional<std::string> mapElement(const FilledArray::Element& element, Consumed& consumed) {
		if (element.render.grounded) {
			consumed.namedClasses.insert(element.render.namedClasses.begin(), element.render.namedClasses.end());
			return element.render.text;
		}
		const auto value = element.value != nullptr ? ObjectValue(element.value, consumed) : std::nullopt;
		return value ? std::optional(value->text) : std::nullopt;
	}

	// Returns the constant the call takes as the stack argument in the slot, counted in words above SP.
	const VarValue* stackArgumentConstant(const CallInstr* call, int slot) const {
		const auto store = reaching.stackArgumentAtCall.find({ call->Start(), slot });
		return store != reaching.stackArgumentAtCall.end() ? constantIn(A64::Register::Value{ store->second.second }, store->second.first) : nullptr;
	}

	// Returns the constant that the register holds at the address, when the instruction that last wrote the register loaded one.
	VarValue* constantIn(A64::Register reg, uint64_t addr) const {
		const MachineInstr* write = machineCode.LastWriteOfRegister(reg, addr);
		if (write == nullptr)
			return nullptr;
		const auto il = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Range().Has(write->addr); });
		if (il == il_insns.end())
			return nullptr;
		const auto load = (*il)->GetRegisterLoad();
		return load.reg == reg ? load.value : nullptr;
	}

	// Returns the Dart of the double in a floating-point register at the address,
	// computed from double constants and ints converted to doubles with addition, subtraction, multiplication, division and negation.
	std::optional<Expression> doubleIn(A64::Register reg, uint64_t addr) {
		const MachineInstr* write = machineCode.LastWriteOfRegister(reg, addr);
		if (write == nullptr)
			return std::nullopt;
		if (auto* binary = ilOfKind<BinaryDoubleOpInstr>(write->addr, ILInstr::BinaryDoubleOp)) {
			const auto lhs = doubleIn(binary->lhsReg, write->addr);
			const auto rhs = doubleIn(binary->rhsReg, write->addr);
			if (!lhs || !rhs)
				return std::nullopt;
			const int precedence = binary->op == '+' || binary->op == '-' ? kAdditivePrecedence : kMultiplicativePrecedence;
			const auto lhsText = binary->op == '/' ? operandText(*lhs, precedence) : operandText(asDouble(*lhs), precedence);
			return Expression{ std::format("{} {} {}", lhsText, binary->op, operandText(*rhs, precedence + 1)), precedence };
		}
		if (auto* negate = ilOfKind<NegateDoubleInstr>(write->addr, ILInstr::NegateDouble)) {
			const auto operand = doubleIn(negate->srcReg, write->addr);
			if (!operand)
				return std::nullopt;
			return Expression{ "-" + operandText(asDouble(*operand), kPrimaryPrecedence), kPrefixPrecedence };
		}
		if (auto* move = ilOfKind<MoveRegInstr>(write->addr, ILInstr::MoveReg))
			return doubleIn(move->srcReg, write->addr);
		if (auto* convert = ilOfKind<Int64ToDoubleInstr>(write->addr, ILInstr::Int64ToDouble)) {
			const auto use = reaching.useOf.find({ convert->Start(), (int)convert->srcReg });
			const auto intValue = use != reaching.useOf.end() ? IntValue(use->second) : std::nullopt;
			if (!intValue)
				return std::nullopt;
			return Expression{ *intValue, kPrimaryPrecedence, true };
		}
		const VarValue* constant = constantIn(reg, addr);
		if (constant == nullptr || constant->RawTypeId() != dart::kDoubleCid)
			return std::nullopt;
		bool grounded;
		auto text = renderDartDouble(static_cast<const VarDouble*>(constant)->val, grounded);
		if (!grounded)
			return std::nullopt;
		return literal(std::move(text));
	}
};


// A Dart condition and its opposite, such as `arg0 < 0` and `arg0 >= 0`.
struct Condition {
	std::string text;
	std::string opposite;

	Condition Negated() const { return { opposite, text }; }
};

Condition comparison(const std::string& lhs, const std::string& op, const std::string& rhs) {
	static const std::unordered_map<std::string, std::string> opposite{
		{ "==", "!=" }, { "!=", "==" }, { "<", ">=" }, { ">=", "<" }, { ">", "<=" }, { "<=", ">" } };
	return { std::format("{} {} {}", lhs, op, rhs), std::format("{} {} {}", lhs, opposite.at(op), rhs) };
}

// The Dart of a value a function returns that it computes, and the tally of EmitterStats that counts it.
struct ComputedReturn {
	std::string text;
	int* tally;
};

// Writes a block's code before that of the blocks it dominates, so every variable is declared before its uses and in their scope.
// It follows Norman Ramsey, "Beyond Relooper: recursive translation of unstructured control flow to structured control flow" (2022).
class BodyEmitter {
public:
	BodyEmitter(const FunctionCfg& cfg, const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching, FnParams& params,
		bool isRecovered, bool isGenerativeConstructor, const std::function<bool(const DartClass&)>& isNameable,
		const std::map<uint64_t, DartCall>& callAt, const std::map<uint64_t, std::string>& storeAt, const std::unordered_map<int, uint64_t>& retAddrOfBlock,
		const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock, Consumed& consumed, FunctionValues& values, EmitterStats& stats)
		: cfg(cfg), blocks(cfg.Blocks()), il_insns(il_insns), reaching(reaching), params(params), isRecovered(isRecovered),
		isGenerativeConstructor(isGenerativeConstructor), isNameable(isNameable), callAt(callAt), storeAt(storeAt), retAddrOfBlock(retAddrOfBlock),
		computedReturnOfBlock(computedReturnOfBlock), consumed(consumed), values(values), stats(stats), immediatelyDominatedBlocks(blocks.size()) {
		for (const int block : cfg.PostOrder() | std::views::reverse)
			if (block != 0)
				immediatelyDominatedBlocks[cfg.Idom()[block]].push_back(block);
	}

	// The classes the written return values name.
	std::set<const DartClass*> namedClasses;

	// Writes the conditions of the branches that need an if statement, or returns false when one of them can't be written as Dart.
	// Adds to consumed what the conditions and the assignments to join variables use.
	bool writeConditions() {
		// A condition can read a joined value, which makes the branches that choose that value need an if statement too.
		for (size_t written = SIZE_MAX; written != conditionOfBlock.size(); ) {
			written = conditionOfBlock.size();
			addJoinedValuesOfAssignments();
			for (const int block : cfg.PostOrder()) {
				if (blocks[block].succs.size() != 2 || conditionOfBlock.contains(block) || !needsIfStatement(block))
					continue;
				const auto condition = blocks[block].branch ? takenCondition(block) : std::nullopt;
				if (!condition)
					return false;
				conditionOfBlock.emplace(block, *condition);
			}
		}
		return true;
	}

	std::optional<std::vector<DartStatement>> Statements() {
		std::vector<DartStatement> statements;
		writeFrom(0, statements);
		return allReturnsWritten ? std::optional(std::move(statements)) : std::nullopt;
	}

	bool WroteBranch() const { return !conditionOfBlock.empty(); }

private:
	const FunctionCfg& cfg;
	const std::vector<CfgBlock>& blocks;
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	FnParams& params;
	bool isRecovered;
	bool isGenerativeConstructor;
	const std::function<bool(const DartClass&)>& isNameable;
	const std::map<uint64_t, DartCall>& callAt;
	const std::map<uint64_t, std::string>& storeAt;
	const std::unordered_map<int, uint64_t>& retAddrOfBlock;
	const std::unordered_map<int, ComputedReturn>& computedReturnOfBlock;
	Consumed& consumed;
	FunctionValues& values;
	EmitterStats& stats;
	// The blocks that each block is the immediate dominator of, in reverse postorder.
	std::vector<std::vector<int>> immediatelyDominatedBlocks;
	std::map<int, Condition> conditionOfBlock;
	bool allReturnsWritten = true;

	void addJoinedValuesOfAssignments() {
		std::set<SsaValue*> added;
		while (added.size() != consumed.joinedValues.size())
			for (SsaValue* value : std::vector(consumed.joinedValues.begin(), consumed.joinedValues.end()))
				if (added.insert(value).second)
					for (auto assignment : std::views::values(values.VariableOfJoinedValue(value).assignmentAfterBlock))
						consumed.merge(assignment.consumed);
	}

	// Returns the joined values that the function reads of the blocks for which the predicate holds, in the order of their variables' names.
	std::vector<SsaValue*> joinedValuesWhere(const std::function<bool(int block)>& predicate) const {
		std::vector<SsaValue*> found;
		std::ranges::copy_if(consumed.joinedValues, std::back_inserter(found), [&](const SsaValue* value) { return predicate(value->block); });
		std::ranges::sort(found, {}, [&](SsaValue* value) { return values.VariableOfJoinedValue(value).name; });
		return found;
	}

	// Returns whether the branch that ends the block has to be written: its paths never meet, or a statement or joined value depends on it.
	// That isn't the case for a branch that is part of an expression or of one instruction,
	// such as the Smi test of an unboxing that skips its Mint load, or the slow path of an allocation.
	bool needsIfStatement(int block) const {
		const int join = cfg.Ipdom()[block];
		if (join == -1)
			return !isConsumedBranch(block);
		const auto choosesJoinedValue = [&](int target) {
			return std::ranges::any_of(consumed.joinedValues, [&](const SsaValue* value) { return value->block == target; });
		};
		if (choosesJoinedValue(join))
			return true;
		std::set<int> visited{ join };
		for (std::vector<int> pending = blocks[block].succs; !pending.empty(); ) {
			const int between = pending.back();
			pending.pop_back();
			if (!visited.insert(between).second)
				continue;
			if (!statementsOf(between).empty() || choosesJoinedValue(between))
				return true;
			pending.insert(pending.end(), blocks[between].succs.begin(), blocks[between].succs.end());
		}
		return false;
	}

	bool isConsumedBranch(int block) const {
		return blocks[block].branch && consumed.instructions.contains(blocks[block].branch->terminatorAddr);
	}

	bool isJoin(int block) const { return cfg.ReachablePreds(block).size() > 1; }

	// Appends the code of the block and of those it dominates.
	// A block that several paths reach is written after the statements that lead to it. Those get there by a `break`, or by simply ending.
	void writeFrom(int block, std::vector<DartStatement>& out) {
		std::ranges::move(statementsOf(block), std::back_inserter(out));
		for (SsaValue* value : joinedValuesWhere([&](int join) { return cfg.Idom()[join] == block; }))
			out.push_back({ .kind = DartStatement::Simple, .text = std::format("dynamic {};", values.VariableOfJoinedValue(value).name) });
		const auto firstAfterBlock = out.size();
		writeReturnOrBranch(block, out);
		for (const int dominated : immediatelyDominatedBlocks[block]) {
			if (!isJoin(dominated))
				continue;
			const auto start = out.begin() + firstAfterBlock;
			auto leadingToJoin = WithLabelIfNeeded({ std::make_move_iterator(start), std::make_move_iterator(out.end()) }, dominated);
			out.erase(start, out.end());
			std::ranges::move(leadingToJoin, std::back_inserter(out));
			writeFrom(dominated, out);
		}
	}

	void writeReturnOrBranch(int block, std::vector<DartStatement>& out) {
		const auto& succs = blocks[block].succs;
		if (succs.empty()) {
			writeReturn(block, out);
			return;
		}
		if (succs.size() == 1) {
			writeJump(block, succs[0], out);
			return;
		}
		const int taken = succs[0];
		const int notTaken = succs[1];
		if (const auto condition = conditionOfBlock.find(block); condition != conditionOfBlock.end()) {
			// What runs when the branch isn't taken goes first, as that is the order in which the code lays them out.
			DartStatement ifStatement{ .kind = DartStatement::If, .condition = condition->second.opposite, .oppositeCondition = condition->second.text };
			writeJump(block, notTaken, ifStatement.body);
			writeJump(block, taken, ifStatement.elseBody);
			out.push_back(std::move(ifStatement));
			return;
		}
		// The branch of a check that throws, such as the null check of `!`, jumps to the code that throws.
		writeJump(block, cfg.Ipdom()[block] != -1 ? cfg.Ipdom()[block] : notTaken, out);
	}

	void writeJump(int from, int to, std::vector<DartStatement>& out) {
		for (SsaValue* value : joinedValuesWhere([&](int join) { return join == to; })) {
			const auto& variable = values.VariableOfJoinedValue(value);
			out.push_back({ .kind = DartStatement::Simple, .text = std::format("{} = {};", variable.name, variable.assignmentAfterBlock.at(from).text) });
		}
		if (isJoin(to))
			out.push_back({ .kind = DartStatement::Break, .block = to });
		else
			writeFrom(to, out);
	}

	static std::string callStatement(const DartCall& call) {
		return call.resultVariable ? std::format("final {} = {}{};", *call.resultVariable, call.text, call.ifNullSuffix) : call.text + ";";
	}

	std::vector<DartStatement> statementsOf(int block) const {
		const auto inBlock = [&](const auto& statementAt) {
			return std::ranges::subrange(statementAt.lower_bound(blocks[block].startAddr), statementAt.lower_bound(cfg.BlockEnd(block)));
		};
		std::map<uint64_t, std::string> textAt;
		for (const auto& [addr, call] : inBlock(callAt))
			textAt.emplace(addr, callStatement(call));
		for (const auto& [addr, store] : inBlock(storeAt))
			textAt.emplace(addr, store + ";");
		std::vector<DartStatement> statements;
		for (auto& text : std::views::values(textAt))
			statements.push_back({ .kind = DartStatement::Simple, .text = std::move(text) });
		return statements;
	}

	// Returns the condition under which the branch that ends the block is taken:
	// a comparison of ints, a bool, whether an object is null, or whether two objects are the same. Returns nothing when it is something else or can't be written as Dart.
	std::optional<Condition> takenCondition(int block) {
		const auto& condition = *blocks[block].branch;
		auto* branch = static_cast<ConditionalBranchInstr*>(values.IlAt(condition.terminatorAddr));
		using Form = ConditionalBranchInstr::Form;
		switch (branch->form) {
		case Form::Cbz:
		case Form::Cbnz: {
			const auto value = intAt(branch->Start(), branch->reg);
			if (branch->width != 8 || !value)
				return std::nullopt;
			return comparison(*value, branch->form == Form::Cbz ? "==" : "!=", "0");
		}
		case Form::Tbz:
		case Form::Tbnz: {
			// The bit in which the addresses of `true` and `false` differ, which is set for `false`.
			if (branch->bit == dart::kBoolValueBitPosition) {
				const auto value = values.ObjectAt(branch->Start(), branch->reg, consumed);
				if (!value)
					return std::nullopt;
				const Condition isTrue{ value->text, "!" + operandText(*value, kPrefixPrecedence) };
				return branch->form == Form::Tbz ? isTrue : isTrue.Negated();
			}
			// Bit 63 is the sign of a 64-bit int.
			const auto value = intAt(branch->Start(), branch->reg);
			if (branch->width != 8 || branch->bit != 63 || !value)
				return std::nullopt;
			return comparison(*value, branch->form == Form::Tbz ? ">=" : "<", "0");
		}
		case Form::Flags:
			// A resolved condition reads the flags of the block's last compare.
			if (!condition.resolved)
				return std::nullopt;
			return conditionOfLastCompare(block, branch->cc);
		}
		return std::nullopt;
	}

	std::optional<Condition> conditionOfLastCompare(int block, arm64_cc cc) {
		static const std::unordered_map<arm64_cc, std::string> signedOperators{
			{ ARM64_CC_EQ, "==" }, { ARM64_CC_NE, "!=" }, { ARM64_CC_LT, "<" }, { ARM64_CC_LE, "<=" }, { ARM64_CC_GT, ">" }, { ARM64_CC_GE, ">=" } };
		CompareInstr* compare = nullptr;
		for (const auto& il : il_insns)
			if (il->Kind() == ILInstr::Compare && il->Start() >= blocks[block].startAddr && il->Start() < cfg.BlockEnd(block))
				compare = static_cast<CompareInstr*>(il.get());
		const auto op = signedOperators.find(cc);
		if (compare->op != CompareInstr::Op::Cmp || op == signedOperators.end())
			return std::nullopt;
		if (compare->rhs.IsNull()) {
			const auto value = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
			return value ? std::optional(comparison(operandText(*value, kEqualityPrecedence + 1), op->second, "null")) : std::nullopt;
		}
		if (compare->width != 8) {
			if (compare->rhs.kind != CompareInstr::Operand::Reg || (cc != ARM64_CC_EQ && cc != ARM64_CC_NE))
				return std::nullopt;
			const auto isSame = conditionOfSameObject(compare);
			return isSame && cc == ARM64_CC_NE ? std::optional(isSame->Negated()) : isSame;
		}
		const auto lhs = intAt(compare->Start(), compare->lhs.reg);
		auto rhs = compare->rhs.kind == CompareInstr::Operand::Imm ? std::optional(std::to_string(compare->rhs.imm)) : intAt(compare->Start(), compare->rhs.reg);
		if (!rhs && compare->rhs.kind == CompareInstr::Operand::Reg)
			rhs = values.IntLoadedBefore(compare, compare->rhs.reg);
		if (!lhs || !rhs)
			return std::nullopt;
		return comparison(*lhs, op->second, *rhs);
	}

	// Returns the condition under which the compared registers hold the same object, such as `arg0 == QuickSaveMode.on`.
	std::optional<Condition> conditionOfSameObject(CompareInstr* compare) {
		const auto lhs = values.ObjectAt(compare->Start(), compare->lhs.reg, consumed);
		const auto rhs = values.ObjectAt(compare->Start(), compare->rhs.reg, consumed);
		if (!lhs || !rhs)
			return std::nullopt;
		if (lhs->equalsOnlyItself || rhs->equalsOnlyItself)
			return comparison(operandText(*lhs, kEqualityPrecedence + 1), "==", operandText(*rhs, kEqualityPrecedence + 1));
		const auto identical = std::format("identical({}, {})", lhs->text, rhs->text);
		return Condition{ identical, "!" + identical };
	}

	// Returns the Dart of the unboxed int the register holds at the address.
	std::optional<std::string> intAt(uint64_t addr, A64::Register reg) {
		const auto use = reaching.useOf.find({ addr, (int)reg });
		return use != reaching.useOf.end() ? values.IntValue(use->second) : std::nullopt;
	}

	void writeReturn(int block, std::vector<DartStatement>& out) {
		const auto appendReturn = [&](std::string text) { out.push_back({ .kind = DartStatement::Return, .text = std::move(text) }); };
		const auto reject = [&](int& tally) {
			++tally;
			allReturnsWritten = false;
		};
		const auto retAddr = retAddrOfBlock.find(block);
		if (retAddr == retAddrOfBlock.end()) {
			reject(stats.rejectReturnUnrecovered);   // trap or indirect tail, not a ReturnInstr
			return;
		}
		if (isGenerativeConstructor) {
			appendReturn(std::string(ReturnWithoutValue));
			return;
		}
		SsaValue* returnValue = reaching.returnOf.at(retAddr->second);
		if (const auto resultVariable = values.ResultVariable(returnValue)) {
			const auto& returnedCall = callAt.at(values.StatementAddr(returnValue));
			++stats.emittedReturnedCall;
			if (out.empty() || out.back().text != callStatement(returnedCall)) {
				appendReturn(returnStatement(*resultVariable));
				return;
			}
			out.pop_back();
			appendReturn(returnStatement(returnedCall.text + returnedCall.ifNullSuffix));
			return;
		}
		if (const auto computed = computedReturnOfBlock.find(block); computed != computedReturnOfBlock.end()) {
			++*computed->second.tally;
			appendReturn(returnStatement(computed->second.text));
			return;
		}

		const ReturnValueRender value = RenderReturnValue(il_insns, reaching, params, isRecovered, returnValue);
		switch (value.kind) {
		case ReturnValueKind::Literal:
			if (!std::ranges::all_of(value.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); })) {
				reject(stats.rejectUnnameableClass);
				return;
			}
			++stats.emittedLiteral;
			namedClasses.insert(value.namedClasses.begin(), value.namedClasses.end());
			break;
		case ReturnValueKind::Param:
			++stats.emittedParam;
			break;
		case ReturnValueKind::Double:
			if (!value.grounded) {
				reject(stats.rejectDoubleNonRoundtrip);
				return;
			}
			++stats.emittedDouble;
			break;
		case ReturnValueKind::StringLiteral:
			if (!value.grounded) {
				reject(stats.rejectStringUnencodable);
				return;
			}
			++stats.emittedString;
			break;
		case ReturnValueKind::Computed:
		case ReturnValueKind::ConstObject:
			reject(stats.rejectReturnUnexpressible);
			return;
		case ReturnValueKind::Unrecovered:
			reject(stats.rejectReturnUnrecovered);
			return;
		}
		appendReturn(returnStatement(value.text));
	}
};

}  // namespace

std::string UnimplementedStatement(uint64_t fnAddr) {
	return std::format("throw UnimplementedError('decompiled: {:#x}');", fnAddr);
}

dart::FunctionPtr functionWithType(const dart::Function& func) {
	return func.signature() == dart::FunctionType::null() && func.HasImplicitClosureFunction() ? func.ImplicitClosureFunction() : func.ptr();
}

bool D0WrittenLast(const FunctionCfg& cfg, const std::vector<MachineInstr>& machineInstrs, uint64_t retAddr) {
	const auto& blocks = cfg.Blocks();
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> lastWriteIsD0 = [&](int block, uint64_t before) {
		for (auto it = std::ranges::lower_bound(machineInstrs, before, {}, &MachineInstr::addr);
			it != machineInstrs.begin() && std::prev(it)->addr >= blocks[block].startAddr; --it) {
			const auto& instr = *std::prev(it);
			if (instr.writes[A64::Register::V0])
				return true;
			if (instr.writes[A64::Register::R0] || instr.id == ARM64_INS_BL || instr.id == ARM64_INS_BLR)
				return false;
		}
		if (!visited.insert(block).second)
			return false;
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return lastWriteIsD0(pred, cfg.BlockEnd(pred)); });
	};
	return lastWriteIsD0(blockContaining(blocks, retAddr), retAddr);
}

std::optional<DecompiledBody> EmitFunctionDart(const FunctionCfg& cfg,
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<MachineInstr>& machineInstrs, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, bool isGenerativeConstructor, const DartLibrary* libraryOfPrivateNames, const DartClass* thisClass, const std::function<bool(const DartClass&)>& isNameable,
	const std::unordered_map<int64_t, std::string>& getterOrOperatorNameOfSelector, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	const std::function<const DartField*(uint32_t offset)>& staticFieldAt, EmitterStats& stats) {
	if (cfg.IsIrreducible()) {
		++stats.rejectIrreducible;
		return std::nullopt;
	}
	if (cfg.LoopCount() != 0) {
		++stats.rejectLoop;
		return std::nullopt;
	}
	for (int block = 0; block < (int)cfg.Blocks().size(); ++block)
		if (cfg.Idom()[block] == -1 && !isStackOverflowSlowPath(cfg, il_insns, block)) {
			++stats.rejectUnreachableCode;
			return std::nullopt;
		}

	FunctionValues values(cfg, il_insns, machineInstrs, reaching, params, isRecovered, libraryOfPrivateNames, thisClass, getterOrOperatorNameOfSelector, fieldsConstructorOfClassId, staticFieldAt, isNameable);
	Consumed consumed;

	std::unordered_map<int, uint64_t> retAddrOfBlock;
	for (const auto& il : il_insns)
		if (il->Kind() == ILInstr::Return) {
			const int block = blockContaining(cfg.Blocks(), il->Start());
			if (block >= 0)
				retAddrOfBlock[block] = il->Start();
		}
	std::unordered_map<int, ComputedReturn> computedReturnOfBlock;
	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || returnValue->second == nullptr)
			continue;
		Consumed elementsConsumed;
		const auto element = [&](SsaValue* value) -> std::optional<std::string> {
			if (const auto object = values.ObjectValue(value, elementsConsumed))
				return object->text;
			return values.CallResult(value, elementsConsumed);
		};
		if (auto interpolation = RenderStringInterpolation(il_insns, reaching, params, isRecovered, returnValue->second, element);
			interpolation && values.RunsInOrder(interpolation->instructionAddrs, elementsConsumed.instructions, retAddr)) {
			consumed.instructions.insert(interpolation->instructionAddrs.begin(), interpolation->instructionAddrs.end());
			consumed.merge(elementsConsumed);
			computedReturnOfBlock.emplace(block, ComputedReturn{ std::move(interpolation->text), &stats.emittedInterpolation });
		}
	}

	std::map<uint64_t, DartCall> callAt;
	std::vector<FieldsConstructorCall> fieldsConstructorCalls;
	for (const auto& il : il_insns) {
		const int block = blockContaining(cfg.Blocks(), il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		if (const auto* creation = values.CreationCompletedAt(il->Start())) {
			Consumed creationConsumed;
			std::set<int32_t> passedFields;
			if (const auto created = values.Creation(*creation, passedFields, creationConsumed)) {
				callAt.emplace(il->Start(), *created);
				consumed.merge(creationConsumed);
				consumed.instructions.insert(creation->instructions.begin(), creation->instructions.end());
				values.AddNamedResult(creation->object, il->Start(), newObjectName(created->namedClass->Name()));
				fieldsConstructorCalls.push_back({ created->namedClass, std::move(passedFields) });
			}
			continue;
		}
		if (il->Kind() == ILInstr::GdtCall) {
			auto* call = static_cast<GdtCallInstr*>(il.get());
			Consumed callConsumed;
			if (const auto dispatchCall = values.DispatchCall(call, callConsumed)) {
				callAt.emplace(il->Start(), DartCall{ *dispatchCall });
				consumed.merge(callConsumed);
				const auto& name = getterOrOperatorNameOfSelector.at(call->Offset());
				const auto binaryOperator = kBinaryOperators.find(name);
				values.AddNamedResult(reaching.defOf.at({ call->Start(), 0 }), call->Start(), callResultName(binaryOperator != kBinaryOperators.end() ? binaryOperator->second.resultNamePrefix : name));
			}
			continue;
		}
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* call = static_cast<CallInstr*>(il.get());
		Consumed callConsumed;
		if (IsAwait(call)) {
			SsaValue* result = reaching.defOf.at({ call->Start(), 0 });
			if (SsaValue* awaited = values.CallResultOnlyAwaited(call)) {
				auto awaitedCall = callAt.extract(values.StatementAddr(awaited)).mapped();
				consumed.instructions.insert(values.StatementAddr(awaited));
				awaitedCall.text = "await " + awaitedCall.text;
				callAt.emplace(il->Start(), std::move(awaitedCall));
				values.AddNamedResult(result, il->Start(), values.SuggestedName(awaited));
			}
			else if (const auto future = values.ObjectAt(call->Start(), A64::Register::R0, callConsumed)) {
				callAt.emplace(il->Start(), DartCall{ "await " + operandText(*future, kPrefixPrecedence) });
				consumed.merge(callConsumed);
				values.AddNamedResult(result, il->Start(), "awaitedValue");
			}
			continue;
		}
		if (SsaValue* object = values.constructedObject(call)) {
			if (const auto constructed = values.GenerativeConstructorCall(call, object, callConsumed)) {
				callAt.emplace(il->Start(), *constructed);
				consumed.merge(callConsumed);
				consumed.instructions.insert(object->defAddr);
				values.AddNamedResult(object, il->Start(), newObjectName(constructed->namedClass->Name()));
			}
			continue;
		}
		if (const auto map = values.MapLiteral(call, callConsumed)) {
			callAt.emplace(il->Start(), DartCall{ *map });
			consumed.merge(callConsumed);
			values.AddNamedResult(reaching.defOf.at({ call->Start(), 0 }), call->Start(), newObjectName("Map"));
			continue;
		}
		if (const auto* lookup = values.LookupAt(il->Start())) {
			if (const auto value = values.Lookup(*lookup, callConsumed)) {
				const auto replacement = values.ReplacementOfNull(lookup->value, callConsumed);
				callAt.emplace(il->Start(), DartCall{ .text = *value, .ifNullSuffix = replacement ? replacement->ifNullSuffix : "" });
				consumed.merge(callConsumed);
				values.AddNamedResult(replacement ? replacement->result : lookup->value, il->Start(), "mapValue");
			}
			continue;
		}
		auto dart = values.StaticCall(call, callConsumed);
		if (!dart)
			dart = values.InstanceCall(call, callConsumed);
		if (dart) {
			if (const auto nullCheck = values.NullCheckOfResult(call)) {
				dart->text += "!";
				consumed.instructions.insert(nullCheck->begin(), nullCheck->end());
			}
			SsaValue* result = reaching.defOf.at({ call->Start(), 0 });
			if (const auto replacement = values.ReplacementOfNull(result, callConsumed)) {
				dart->ifNullSuffix = replacement->ifNullSuffix;
				result = replacement->result;
			}
			callAt.emplace(il->Start(), *dart);
			consumed.merge(callConsumed);
			auto* callee = static_cast<DartFunction*>(call->GetFunction());
			const auto name = callee->Name() == "__unknown_function__" ? callResultName(std::format("fn_{:#x}", callee->Address()))
				: dart::Function::Handle(callee->Ptr()).IsFactory() ? newObjectName(callee->Class().Name()) : callResultName(callee->Name());
			values.AddNamedResult(result, call->Start(), name);
		}
	}

	std::map<uint64_t, std::string> storeAt;
	for (const auto& il : il_insns) {
		const int block = blockContaining(cfg.Blocks(), il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()))
			continue;
		Consumed storeConsumed;
		const auto store = il->Kind() == ILInstr::StoreField ? values.ThisFieldStore(static_cast<StoreFieldInstr*>(il.get()), storeConsumed)
			: il->Kind() == ILInstr::StoreStaticField ? values.StaticFieldStore(static_cast<StoreStaticFieldInstr*>(il.get()), storeConsumed)
			: std::nullopt;
		if (store) {
			storeAt.emplace(il->Start(), *store);
			consumed.merge(storeConsumed);
		}
	}

	for (const auto& [block, retAddr] : retAddrOfBlock) {
		const auto returnValue = reaching.returnOf.find(retAddr);
		if (returnValue == reaching.returnOf.end() || computedReturnOfBlock.contains(block) || values.ResultVariable(returnValue->second))
			continue;
		Consumed objectConsumed;
		const auto object = values.ObjectValue(returnValue->second, objectConsumed);
		if (!object || (objectConsumed.instructions.empty() && objectConsumed.joinedValues.empty()))
			continue;
		const bool isField = std::ranges::any_of(objectConsumed.instructions, [&](uint64_t addr) {
			return values.IlAt(addr)->Kind() == ILInstr::LoadField || values.IlAt(addr)->Kind() == ILInstr::LoadStaticField;
		});
		int& tally = isField ? stats.emittedField : objectConsumed.joinedValues.empty() ? stats.emittedBoxed : stats.emittedJoinedValue;
		consumed.merge(objectConsumed);
		computedReturnOfBlock.emplace(block, ComputedReturn{ object->text, &tally });
	}

	BodyEmitter emitter(cfg, il_insns, reaching, params, isRecovered, isGenerativeConstructor, isNameable, callAt, storeAt, retAddrOfBlock,
		computedReturnOfBlock, consumed, values, stats);
	const bool conditionsAreWritable = emitter.writeConditions();

	std::set<SsaValue*> declaredResults = consumed.results;
	for (const auto& [retAddr, returnValue] : reaching.returnOf)
		if (values.ResultVariable(returnValue))
			declaredResults.insert(returnValue);
	for (SsaValue* result : declaredResults)
		callAt.at(values.StatementAddr(result)).resultVariable = values.ResultVariable(result);

	bool hasCall = false, hasSpStore = false, hasUnmodeled = false, hasEffect = false;
	for (const auto& il : il_insns) {
		const int block = blockContaining(cfg.Blocks(), il->Start());
		if (block < 0 || cfg.Idom()[block] == -1 || consumed.instructions.contains(il->Start()) || callAt.contains(il->Start()) || storeAt.contains(il->Start()))
			continue;
		switch (classifyIl(il.get())) {
		case IlClass::Call:
			hasCall = true;
			break;
		case IlClass::SpStore:
			hasSpStore = true;
			break;
		case IlClass::Unmodeled:
			hasUnmodeled = true;
			break;
		case IlClass::Effectful:
			hasEffect = true;
			break;
		default:
			break;
		}
	}
	if (hasCall) {
		++stats.rejectCall;
		return std::nullopt;
	}
	if (hasUnmodeled || (hasSpStore && callAt.empty())) {
		++stats.rejectUnmodeled;
		return std::nullopt;
	}
	if (hasEffect) {
		++stats.rejectEffectful;
		return std::nullopt;
	}

	for (const auto& retAddr : std::views::keys(reaching.returnOf))
		if (!isGenerativeConstructor && D0WrittenLast(cfg, machineInstrs, retAddr)) {
			++stats.rejectReturnUnexpressible;
			return std::nullopt;
		}

	if (!conditionsAreWritable) {
		++stats.rejectBranch;
		return std::nullopt;
	}

	DecompiledBody body{ .fieldsConstructorCalls = std::move(fieldsConstructorCalls) };
	for (const auto& [addr, call] : callAt) {
		if (call.namedClass != nullptr)
			body.namedClasses.insert(call.namedClass);
		if (call.namedFunction != nullptr)
			body.namedFunctions.insert(call.namedFunction);
	}
	body.namedClasses.merge(consumed.namedClasses);
	for (const auto* field : consumed.staticFields) {
		if (field->cls.IsTopClass())
			body.namedTopLevelVariables.insert(field);
		else
			body.namedClasses.insert(&field->cls);
	}
	if (!std::ranges::all_of(body.namedClasses, [&](const DartClass* dartCls) { return isNameable(*dartCls); })) {
		++stats.rejectUnnameableClass;
		return std::nullopt;
	}

	const auto statements = emitter.Statements();
	if (!statements)
		return std::nullopt;
	body.statements = DartTexts(*statements);
	if (body.statements.back() == ReturnWithoutValue)
		body.statements.pop_back();
	body.namedClasses.insert(emitter.namedClasses.begin(), emitter.namedClasses.end());
	++stats.emittedReal;
	if (!callAt.empty())
		++stats.emittedWithCalls;
	if (!storeAt.empty())
		++stats.emittedWithStores;
	if (emitter.WroteBranch())
		++stats.emittedWithBranches;
	return body;
}

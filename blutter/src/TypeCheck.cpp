#include "pch.h"
#include "FunctionContexts.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "TypeArguments.h"
#include "Util.h"
#include "il.h"
#include <algorithm>

std::optional<CheckedType> CheckedType::At(const FunctionInstructions& code, uint64_t checkAddr, const DartAbstractType& type, FunctionContexts& contexts) {
	SsaValue* typeArguments = code.ValueReadAt(checkAddr, A64::Register{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg });
	const auto* parameter = type.IsTypeParameter() ? type.AsTypeParameter() : nullptr;
	// A nullable parameter such as `X0?` would lose its `?`.
	if (parameter != nullptr && parameter->IsOfClass() && !parameter->IsNullable()) {
		if (const auto argument = TypeArgumentInstantiatedAt(code, typeArguments, parameter->Index())) {
			if (auto checked = At(code, argument->callAddr, argument->type, contexts)) {
				checked->typeArgumentAddrs.insert(argument->instructionAddrs.begin(), argument->instructionAddrs.end());
				return checked;
			}
		}
	}
	auto* typeArgumentsLoad = typeArguments != nullptr ? code.FieldLoadOf(typeArguments) : nullptr;
	const auto* thisClass = contexts.ThisClass();
	const bool usesTypeArgumentsOfThis = thisClass != nullptr && typeArgumentsLoad != nullptr && (int32_t)typeArgumentsLoad->offset + dart::kHeapObjectTag == thisClass->TypeArgumentsOffset()
		&& contexts.IsThis(code.ValueReadAt(typeArgumentsLoad->Start(), typeArgumentsLoad->objReg));
	DartTypeScope scope;
	if (usesTypeArgumentsOfThis) {
		scope.cls = thisClass;
		scope.classTypeArguments = TypeArgumentsOfThis(code, contexts);
	}
	std::set<uint64_t> functionTypeArgumentAddrs;
	AddTypeParametersOfFunction(scope, code, code.ValueReadAt(checkAddr, A64::Register{ dart::TypeTestABI::kFunctionTypeArgumentsReg }), functionTypeArgumentAddrs);
	if (type.ToDartSyntax(scope))
		return CheckedType(code, type, scope, functionTypeArgumentAddrs, nullptr, std::nullopt);
	scope.namesByIndex = true;
	scope.positionsCountSuperclasses = typeArgumentsLoad == nullptr;
	if (typeArguments == nullptr || usesTypeArgumentsOfThis || !type.ToDartSyntax(scope))
		return std::nullopt;
	const TypeArgumentsHolder holder = typeArgumentsLoad != nullptr ? TypeArgumentsHolder{ { (uint64_t)typeArgumentsLoad->Start(), typeArgumentsLoad->objReg }, true }
		: TypeArgumentsHolder{ { checkAddr, A64::Register{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg } }, false };
	return code.ValueOf(holder.read) != nullptr ? std::optional(CheckedType(code, type, scope, functionTypeArgumentAddrs, typeArgumentsLoad != nullptr ? typeArguments : nullptr, holder)) : std::nullopt;
}

std::optional<DartText> CheckedType::Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	const auto holderText = holder ? holder->Text(code, writeValue, consumed) : std::nullopt;
	if (holder && !holderText)
		return std::nullopt;
	const DartText text = textIn(scope, writeClassName, consumed);
	return holderText ? text + " /* of " + *holderText + " */" : text;
}

std::optional<DartText> CheckedType::WriteSupertype(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	if (!holder)
		return Write(writeValue, writeClassName, consumed);
	const auto holderText = holder->Text(code, writeValue, consumed);
	if (!holderText)
		return std::nullopt;
	const DartText checkedText = textIn(scope, writeClassName, consumed);
	auto supertypeScope = scope;
	supertypeScope.writesSupertype = true;
	supertypeScope.namesByIndex = false;
	return textIn(supertypeScope, writeClassName, consumed) + " /* " + checkedText + " of " + *holderText + " */";
}

std::string CheckedType::textIn(DartTypeScope typeScope, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	consumed.instructions.insert(typeArgumentAddrs.begin(), typeArgumentAddrs.end());
	typeScope.className = [&](const DartClass& cls) { return writeClassName(cls, consumed); };
	return type.ToDartSyntax(typeScope).value();
}

static std::vector<SsaValue*> valueAndReadsOf(SsaValue* value, const CheckedType& type) {
	auto values = type.ReadValues();
	values.insert(values.begin(), value);
	return values;
}

TypeCheck::TypeCheck(const TestTypeInstr* test, SsaValue* value, const CheckedType& type, const std::set<uint64_t>& instructionAddrs, uint64_t statementAddr)
	: Operation(instructionAddrs, statementAddr, nullptr, ""), test(test), value(value), type(type) {}

std::optional<DartCall> TypeCheck::Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	const auto valueText = writeValue(test->Start(), TestTypeInstr::instanceReg, consumed);
	auto cast = valueText ? Cast(*valueText, writeValue, writeClassName, consumed) : std::nullopt;
	return cast ? std::optional(DartCall{ std::move(*cast) }) : std::nullopt;
}

std::vector<SsaValue*> TypeCheck::ReadValues() const {
	return valueAndReadsOf(value, type);
}

std::string TypeCheck::NameOr(const std::string& otherName) const {
	return Util::IsDartIdentifier(test->valueName) ? test->valueName : otherName;
}

bool TypeCheck::ChecksElementTypeOf(const SsaValue* list) const {
	return type.ObjectWithTypeArguments() == list && type.Type().ToDartSyntax(DartTypeScope{ .namesByIndex = true }) == "X0";
}

bool TypeCheck::ChecksTypeArgumentOfCallThatReturned(const FunctionInstructions& code, const SsaValue* list) const {
	auto* call = code.InstructionOfKindAt<CallInstr>(list->defAddr, ILInstr::Call);
	const auto* callee = call != nullptr ? call->GetFunction() : nullptr;
	if (callee == nullptr || test->type.ToDartSyntax(DartTypeScope{ .namesByIndex = true, .positionsCountSuperclasses = true }) != "X0")
		return false;
	const auto read = callee->IsStub() ? RegisterRead{ list->defAddr, A64::Register{ dart::AllocateObjectABI::kTypeArgumentsReg } } : code.ReadOfFactoryTypeArguments(call);
	const auto* typeArguments = read ? code.ValueOf(*read) : nullptr;
	const auto* checkedTypeArguments = code.ValueReadAt(test->Start(), A64::Register{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg });
	std::set<uint64_t> ignoredAddrs;
	return typeArguments != nullptr && (typeArguments == checkedTypeArguments || (HoldsOwnTypeArguments(code, typeArguments, ignoredAddrs) && HoldsOwnTypeArguments(code, checkedTypeArguments, ignoredAddrs)));
}

std::optional<DartText> TypeCheck::Cast(const Expression& valueText, const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const {
	const auto typeText = TypeText(writeValue, writeClassName, consumed);
	return typeText ? std::optional(operandText(valueText, kRelationalPrecedence + 1) + " as " + *typeText) : std::nullopt;
}

bool TypeCheck::IsForDouble() const {
	return type.Type().IsType() && static_cast<const DartType&>(type.Type()).Class().Id() == dart::Type::Handle(dart::Type::Double()).type_class_id();
}

static bool canBePartOfTypeCheck(ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::LoadValue:
	case ILInstr::MoveReg:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
	case ILInstr::LoadStaticField:
	case ILInstr::DecompressPointer:
	case ILInstr::LoadClassId:
	case ILInstr::BranchIfSmi:
	case ILInstr::BinaryOp:
	case ILInstr::Compare:
	case ILInstr::ConditionalBranch:
		return true;
	default:
		return false;
	}
}

// Returns the addresses of the instructions from startAddr up to and including the test,
// or nothing when they do more than check the type.
static std::optional<std::set<uint64_t>> instructionsOfCheck(const FunctionInstructions& code, const TestTypeInstr* test, uint64_t startAddr) {
	const auto& blocks = code.Cfg().Blocks();
	const int startBlock = code.BlockOf(startAddr);
	std::set<int> checkBlocks{ startBlock };
	for (std::vector<int> pending{ code.BlockOf(test->Start()) }; !pending.empty(); ) {
		const int block = pending.back();
		pending.pop_back();
		if (checkBlocks.insert(block).second)
			std::ranges::copy(code.Cfg().ReachablePreds(block), std::back_inserter(pending));
	}
	const auto staysInCheck = [&](int succ) { return checkBlocks.contains(succ) || blocks[succ].startAddr == (uint64_t)test->End(); };
	for (const int block : checkBlocks)
		if (!code.Cfg().Dominates(startBlock, block) || (block != code.BlockOf(test->Start()) && !std::ranges::all_of(blocks[block].succs, staysInCheck)))
			return std::nullopt;
	std::set<uint64_t> addrs;
	for (const auto& il : code.All()) {
		if (!checkBlocks.contains(code.BlockOf(il->Start())) || il->Start() < startAddr || il->Start() > test->Start())
			continue;
		if (il != test && !canBePartOfTypeCheck(il))
			return std::nullopt;
		addrs.insert(il->Start());
	}
	return addrs;
}

// Returns the addresses of a branch that skips the check of values other than null,
// which the compiler knows to be of the type.
static std::optional<std::set<uint64_t>> addrsOfNullTestBeforeCheck(const FunctionInstructions& code, const SsaValue* value, const std::set<uint64_t>& instructionAddrs, const TestTypeInstr* test) {
	const auto& cfg = code.Cfg();
	const int startBlock = code.BlockOf(*instructionAddrs.begin());
	const auto preds = cfg.ReachablePreds(startBlock);
	const auto branch = preds.size() == 1 ? code.EqualityBranchAtEndOf(preds.front()) : std::nullopt;
	if (!branch || !branch->compare->rhs.IsNull() || code.BlockOf(branch->targetWhereEqual) != startBlock || code.ValueReadAt(branch->compare->Start(), branch->compare->lhs.reg) != value)
		return std::nullopt;
	const auto& succs = cfg.Blocks()[preds.front()].succs;
	const auto beforeCheck = code.InstructionsBetween(cfg.Blocks()[startBlock].startAddr, *instructionAddrs.begin());
	const bool skipsOnlyCheck = succs.size() == 2 && std::ranges::all_of(succs, [&](int succ) { return succ == startBlock || cfg.Blocks()[succ].startAddr == (uint64_t)test->End(); });
	if (!skipsOnlyCheck || !std::ranges::all_of(beforeCheck, [](const auto& il) { return canBePartOfTypeCheck(il.get()); }))
		return std::nullopt;
	return std::set{ (uint64_t)branch->compare->Start(), cfg.Blocks()[preds.front()].branch->terminatorAddr };
}

static bool isReadOnlyBy(const FunctionInstructions& code, const SsaValue* value, const std::set<uint64_t>& instructionAddrs) {
	const auto isOtherRead = [&](const auto& read) { return read.second == value && !instructionAddrs.contains(read.first.first); };
	return std::ranges::none_of(code.Reaching().useOf, isOtherRead) && std::ranges::none_of(code.Reaching().registerAtCall, isOtherRead) && value->users.empty();
}

static std::set<uint64_t> withLoadOfTypeArguments(const FunctionInstructions& code, std::set<uint64_t> instructionAddrs, const CheckedType& type) {
	if (const auto* loaded = type.LoadedTypeArguments()) {
		auto readerAddrs = type.TypeArgumentAddrs();
		readerAddrs.insert(instructionAddrs.begin(), instructionAddrs.end());
		if (isReadOnlyBy(code, loaded, readerAddrs))
			instructionAddrs.insert(loaded->defAddr);
	}
	return instructionAddrs;
}

std::unique_ptr<TypeCheck> FindTypeCheck(const FunctionInstructions& code, const TestTypeInstr* test, FunctionContexts& contexts) {
	SsaValue* value = code.ValueReadAt(test->Start(), TestTypeInstr::instanceReg);
	const auto type = CheckedType::At(code, test->Start(), test->type, contexts);
	if (value == nullptr || !type)
		return nullptr;
	uint64_t startAddr = 0;
	for (const auto reg : { dart::TypeTestABI::kInstantiatorTypeArgumentsReg, dart::TypeTestABI::kFunctionTypeArgumentsReg }) {
		const auto* write = code.LastWriteOfRegister(A64::Register{ reg }, test->Start());
		if (write == nullptr)
			return nullptr;
		startAddr = std::max(startAddr, write->addr);
	}
	auto instructionAddrs = instructionsOfCheck(code, test, startAddr);
	if (!instructionAddrs || !instructionAddrs->contains(startAddr) || instructionAddrs->contains(value->defAddr))
		return nullptr;
	if (const auto addrs = addrsOfNullTestBeforeCheck(code, value, *instructionAddrs, test))
		instructionAddrs->insert(addrs->begin(), addrs->end());
	const uint64_t statementAddr = *instructionAddrs->begin();
	return std::make_unique<TypeCheck>(test, value, *type, withLoadOfTypeArguments(code, *instructionAddrs, *type), statementAddr);
}

namespace {

class InstanceOfTest : public Operation {
public:
	InstanceOfTest(const std::set<uint64_t>& instructionAddrs, uint64_t testAddr, SsaValue* value, const CheckedType& type, SsaValue* result)
		: Operation(instructionAddrs, testAddr, result, nameOfResult(type.Type())), value(value), type(type) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto valueText = writeValue(StatementAddr(), InstanceOfInstr::instanceReg, consumed);
		const auto typeText = valueText ? type.Write(writeValue, writeClassName, consumed) : std::nullopt;
		if (!typeText)
			return std::nullopt;
		const auto operand = operandText(*valueText, kRelationalPrecedence + 1);
		const auto isInstance = isInstanceOf(operand, value, *typeText);
		return DartCall{ .text = isInstance.text, .precedence = isInstance.precedence, .condition = isInstance };
	}

	std::vector<SsaValue*> ReadValues() const override { return valueAndReadsOf(value, type); }

private:
	SsaValue* value;
	CheckedType type;

	static std::string nameOfResult(const DartAbstractType& type) {
		return type.IsType() ? "is" + capitalized(fromFirstLetter(static_cast<const DartType&>(type).Class().Name())) : "isInstance";
	}
};

// A type that the code uses as a value, such as `T` in `"Result<$T>"`.
class TypeValue : public Operation {
public:
	TypeValue(const std::set<uint64_t>& instructionAddrs, uint64_t callAddr, const CheckedType& type, SsaValue* result)
		: Operation(instructionAddrs, callAddr, result, "type"), type(type) {}

	std::optional<DartCall> Write(const ValueWriter& writeValue, const ClassNameWriter& writeClassName, Consumed& consumed) const override {
		const auto text = type.Write(writeValue, writeClassName, consumed);
		return text ? std::optional(DartCall{ *text }) : std::nullopt;
	}

	std::vector<SsaValue*> ReadValues() const override { return type.ReadValues(); }

private:
	CheckedType type;
};

}  // namespace

std::unique_ptr<Operation> FindTypeValue(const FunctionInstructions& code, CallInstr* call, FunctionContexts& contexts) {
	const auto* stub = call->GetFunction();
	const bool isInstantiation = stub != nullptr && stub->IsStub() && stub->Name().starts_with("InstantiateType") && !stub->Name().starts_with("InstantiateTypeArguments");
	const auto* constant = isInstantiation ? code.ConstantReadAt(call->Start(), A64::Register{ dart::InstantiationABI::kUninstantiatedTypeArgumentsReg }) : nullptr;
	// As a value, a record type such as `(T, T)` would read as a record.
	const auto type = constant != nullptr ? CheckedType::At(code, call->Start(), *TypeIn(*constant), contexts) : std::nullopt;
	if (!type || type->Type().IsRecordType())
		return nullptr;
	return std::make_unique<TypeValue>(withLoadOfTypeArguments(code, { (uint64_t)call->Start() }, *type), call->Start(), *type, code.ResultOfCallAt(call->Start()));
}

std::unique_ptr<Operation> FindInstanceOf(const FunctionInstructions& code, const InstanceOfInstr* test, FunctionContexts& contexts) {
	SsaValue* value = code.ValueReadAt(test->Start(), InstanceOfInstr::instanceReg);
	const auto type = CheckedType::At(code, test->Start(), test->type, contexts);
	if (value == nullptr || !type)
		return nullptr;
	return std::make_unique<InstanceOfTest>(withLoadOfTypeArguments(code, { test->Start() }, *type), test->Start(), value, *type, code.ResultOfCallAt(test->Start()));
}

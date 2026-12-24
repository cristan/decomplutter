#include "pch.h"
#include "CapturedThis.h"
#include "FunctionInstructions.h"
#include "Operation.h"
#include "DartClass.h"
#include "DartTypes.h"
#include "Util.h"
#include "il.h"
#include <algorithm>

TypeCheck::TypeCheck(const TestTypeInstr* test, SsaValue* value, std::string typeText, std::set<const DartClass*> namedClasses, const std::set<uint64_t>& instructionAddrs)
	: Operation(instructionAddrs, *instructionAddrs.begin(), nullptr, ""), test(test), value(value), typeText(std::move(typeText)), namedClasses(std::move(namedClasses)) {}

std::optional<DartCall> TypeCheck::Write(const ValueWriter& writeValue, const ClassNameWriter&, Consumed& consumed) const {
	const auto valueText = writeValue(test->Start(), TestTypeInstr::instanceReg, consumed);
	return valueText ? std::optional(DartCall{ Cast(*valueText, consumed) }) : std::nullopt;
}

std::string TypeCheck::NameOr(const std::string& otherName) const {
	return Util::IsDartIdentifier(test->valueName) ? test->valueName : otherName;
}

DartText TypeCheck::Cast(const Expression& valueText, Consumed& consumed) const {
	consumed.namedClasses.insert(namedClasses.begin(), namedClasses.end());
	return operandText(valueText, kRelationalPrecedence + 1) + " as " + typeText;
}

static bool canBePartOfTypeCheck(ILInstr* il) {
	switch (il->Kind()) {
	case ILInstr::LoadValue:
	case ILInstr::MoveReg:
	case ILInstr::LoadFrameSlot:
	case ILInstr::StoreFrameSlot:
	case ILInstr::LoadField:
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
		if (il.get() != test && !canBePartOfTypeCheck(il.get()))
			return std::nullopt;
		addrs.insert(il->Start());
	}
	return addrs;
}

std::unique_ptr<TypeCheck> FindTypeCheck(const FunctionInstructions& code, const TestTypeInstr* test, const DartClass* thisClass, FunctionContexts& contexts) {
	SsaValue* value = code.ValueReadAt(test->Start(), TestTypeInstr::instanceReg);
	SsaValue* typeArguments = code.ValueReadAt(test->Start(), A64::Register{ dart::TypeTestABI::kInstantiatorTypeArgumentsReg });
	if (value == nullptr || typeArguments == nullptr)
		return nullptr;
	auto* typeArgumentsLoad = code.FieldLoadOf(typeArguments);
	const bool usesTypeArgumentsOfThis = thisClass != nullptr && typeArgumentsLoad != nullptr && (int32_t)typeArgumentsLoad->offset + dart::kHeapObjectTag == thisClass->TypeArgumentsOffset()
		&& contexts.PathsToThis(code.ValueReadAt(typeArgumentsLoad->Start(), typeArgumentsLoad->objReg)).contains(FieldPath{});
	const auto typeText = test->type.ToDartSyntax(DartTypeScope{ usesTypeArgumentsOfThis ? thisClass : nullptr });
	if (!typeText)
		return nullptr;
	uint64_t startAddr = 0;
	for (const auto reg : { dart::TypeTestABI::kInstantiatorTypeArgumentsReg, dart::TypeTestABI::kFunctionTypeArgumentsReg }) {
		const auto* write = code.LastWriteOfRegister(A64::Register{ reg }, test->Start());
		if (write == nullptr)
			return nullptr;
		startAddr = std::max(startAddr, write->addr);
	}
	const auto instructionAddrs = instructionsOfCheck(code, test, startAddr);
	if (!instructionAddrs || !instructionAddrs->contains(startAddr) || instructionAddrs->contains(value->defAddr))
		return nullptr;
	return std::make_unique<TypeCheck>(test, value, *typeText, test->type.NamedClasses(), *instructionAddrs);
}

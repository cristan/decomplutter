#include "pch.h"
#include "ExprDag.h"
#include "CodeAnalyzer.h"
#include "Ssa.h"
#include "il.h"
#include "Util.h"
#include "DartClass.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// The representation a value carries at the machine level: a Dart Smi is n<<1, a native int is n,
// an object is a tagged pointer. Which Dart operator an ALU opcode means depends on this, not on
// the opcode: lsl#1 on a tagged value is *2, add#1 on a native value is +1.
enum class Repr { Unknown, TaggedSmi, Native, Object };

struct ExprNode {
	enum Kind { Leaf, Cast, Bin, Un, Field, Index, Select, Intrinsic, Phi, Opaque } kind;
	ExprNode* a = nullptr;
	ExprNode* b = nullptr;
	std::string sym;           // operator, field name, condition name, or intrinsic name
	std::string imm;           // immediate / index / select-arm text when there is no node for it
	std::string text;          // leaf and opaque rendering (a phi renders from its temp name)
	Repr repr = Repr::Unknown;
	DartClass* cls = nullptr;  // the class an allocation or instance leaf pins, for field lookup
	SsaValue* def = nullptr;
	bool hasTemp = false;
	std::string tempName;
	bool renderedSet = false;
	std::string rendered;
};

std::string fmtImm(int64_t value) {
	return value == 0 ? "0" : std::format("{:#x}", value);
}

std::string regName(int reg) {
	return A64::Register{ (A64::Register::Value)reg }.Name();
}


// Dart source is UTF-8 and dart::String::ToCString() already hands back UTF-8, so a valid multi-byte
// sequence reproduces its code units when passed through verbatim. A malformed sequence has no
// certain code units; false then gates the string to the fallback.
bool isValidUtf8(const std::string& bytes) {
	size_t i = 0;
	const size_t size = bytes.size();
	while (i < size) {
		const unsigned char lead = bytes[i];
		if (lead < 0x80) {
			++i;
			continue;
		}
		int length;
		uint32_t codepoint, lowest;
		if ((lead & 0xE0) == 0xC0) { length = 2; codepoint = lead & 0x1F; lowest = 0x80; }
		else if ((lead & 0xF0) == 0xE0) { length = 3; codepoint = lead & 0x0F; lowest = 0x800; }
		else if ((lead & 0xF8) == 0xF0) { length = 4; codepoint = lead & 0x07; lowest = 0x10000; }
		else return false;
		if (i + length > size)
			return false;
		for (int k = 1; k < length; ++k) {
			const unsigned char cont = bytes[i + k];
			if ((cont & 0xC0) != 0x80)
				return false;
			codepoint = (codepoint << 6) | (cont & 0x3F);
		}
		if (codepoint < lowest || codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF))
			return false;
		i += length;
	}
	return true;
}

}  // namespace

std::string renderDartDouble(double val, bool& grounded) {
	grounded = true;
	if (std::isnan(val))
		return "double.nan";
	if (std::isinf(val))
		return val < 0 ? "-double.infinity" : "double.infinity";
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.17g", val);
	std::string text(buf);
	if (text.find_first_of(".eE") == std::string::npos)
		text += ".0";
	const double back = std::strtod(text.c_str(), nullptr);
	if (std::memcmp(&back, &val, sizeof(double)) != 0)
		grounded = false;
	return text;
}

bool encodeDartString(const std::string& bytes, std::string& out) {
	if (!isValidUtf8(bytes))
		return false;
	out = "\"";
	for (unsigned char ch : bytes) {
		switch (ch) {
		case '\\': out += "\\\\"; break;
		case '"':  out += "\\\""; break;
		case '$':  out += "\\$"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (ch < 0x20 || ch == 0x7f) {
				char esc[8];
				std::snprintf(esc, sizeof(esc), "\\x%02x", ch);
				out += esc;
			}
			else
				out += (char)ch;   // printable ASCII, or a verified UTF-8 byte
		}
	}
	out += "\"";
	return true;
}

std::optional<std::string> DartLiteral(const dart::Object& value) {
	if (value.IsNull())
		return "null";
	if (value.IsInteger())
		return std::to_string(dart::Integer::Cast(value).Value());
	if (value.IsBool())
		return dart::Bool::Cast(value).value() ? "true" : "false";
	if (!value.IsString())
		return std::nullopt;
	const auto& text = dart::String::Cast(value);
	for (intptr_t i = 0; i < text.Length(); i++)
		if (text.CharAt(i) == 0)
			return std::nullopt;
	std::string literal;
	if (!encodeDartString(text.ToCString(), literal))
		return std::nullopt;
	return literal;
}

namespace {

bool isCompound(const ExprNode* node) {
	switch (node->kind) {
	case ExprNode::Bin:
	case ExprNode::Un:
	case ExprNode::Field:
	case ExprNode::Index:
	case ExprNode::Select:
	case ExprNode::Intrinsic:
		return true;
	default:
		return false;
	}
}

DartClass* pinnedClassOf(ExprNode* node) {
	return node ? node->cls : nullptr;
}

class ExprDag {
public:
	ExprDag(const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
		FnParams& params, bool isRecovered, uint64_t fnAddr, std::vector<std::string>& contradictions)
		: il_insns(il_insns), reaching(reaching), params(params), isRecovered(isRecovered),
		fnAddr(fnAddr), contradictions(contradictions) {}

	std::unordered_map<uint64_t, std::string> Run() {
		std::unordered_map<uint64_t, std::string> out;
		if (reaching.defOf.empty() && reaching.useOf.empty())
			return out;   // SSA declined: nothing to fold

		// useOf values are already resolved through replacedBy by the SSA pass, and defOf holds only
		// Def values, so these use counts line up with the keys nodeOf later interns.
		for (const auto& [key, value] : reaching.useOf)
			++useCount[value];
		indexDefInstrs();
		for (const auto& [key, value] : reaching.useOf)
			if (value && value->kind == SsaValue::Phi)
				nodeForValue(value);            // record each phi's operand defs as assignments into its temp
		for (const auto& ilp : il_insns)
			buildPass(ilp.get());
		assignTemps();
		for (const auto& ilp : il_insns)
			annotate(ilp.get(), out);
		return out;
	}

	ReturnValueRender renderReturn(SsaValue* value) {
		indexDefInstrs();
		value = resolve(value);
		if (!value)
			return { "", false, ReturnValueKind::Unrecovered };
		if (value->kind == SsaValue::Param) {
			const auto name = paramName(value->paramIndex);
			if (!name)
				return { "", false, ReturnValueKind::Unrecovered };
			return { *name, true, ReturnValueKind::Param };
		}
		if (value->kind != SsaValue::Def)
			return { "", false, ReturnValueKind::Unrecovered };   // Clobbered, LiveIn or an unresolved Phi
		const auto it = defInstrOf.find(value);
		if (it == defInstrOf.end())
			return { "", false, ReturnValueKind::Unrecovered };
		ILInstr* il = it->second;
		if (il->Kind() == ILInstr::LoadValue)
			return renderLiteral(static_cast<LoadValueInstr*>(il)->GetValue().Value());
		return { "", false, ReturnValueKind::Computed };   // a field read, cast, array load or arithmetic value
	}

	void collectReturnedValues(SsaValue* value, std::set<SsaValue*>& seen, std::vector<ReturnedValue>& out) {
		value = resolve(value);
		if (!seen.insert(value).second)
			return;
		if (value->kind == SsaValue::Phi) {
			for (SsaValue* operand : value->operands)
				collectReturnedValues(operand, seen, out);
			return;
		}
		ILInstr* il = defInstrOfValue(value);
		if (il == nullptr) {
			out.push_back({ ReturnedValue::Unknown });
			return;
		}
		switch (il->Kind()) {
		case ILInstr::LoadValue:
			out.push_back({ ReturnedValue::Constant, static_cast<LoadValueInstr*>(il)->GetValue().Value() });
			return;
		case ILInstr::Call:
			out.push_back({ ReturnedValue::CallResult, nullptr, static_cast<CallInstr*>(il)->GetFunction() });
			return;
		case ILInstr::BoxInt64:
			out.push_back({ ReturnedValue::BoxedOrTaggedInt });
			return;
		case ILInstr::Select: {
			auto* select = static_cast<SelectInstr*>(il);
			if (select->form != SelectInstr::Form::Csel) {
				out.push_back({ ReturnedValue::Unknown });
				return;
			}
			for (const auto& operand : { select->trueVal, select->falseVal })
				collectSelectedValues(select, operand, seen, out);
			return;
		}
		case ILInstr::BinaryOp: {
			// Shifting left by the tag size is how an untagged int becomes a Smi.
			auto* op = static_cast<BinaryOpInstr*>(il);
			const bool tagsSmi = op->op == BinaryOpInstr::Op::Shl && op->rhs.kind == CompareInstr::Operand::Imm && op->rhs.imm == dart::kSmiTagSize;
			out.push_back({ tagsSmi ? ReturnedValue::BoxedOrTaggedInt : ReturnedValue::Unknown });
			return;
		}
		default:
			out.push_back({ ReturnedValue::Unknown });
		}
	}

	// A select often chooses between constants loaded into scratch registers right before it,
	// such as `r16 = true; r17 = false; r1 = (eq) ? r16 : r17`, which SSA doesn't track.
	void collectSelectedValues(SelectInstr* select, const CompareInstr::Operand& operand, std::set<SsaValue*>& seen,
		std::vector<ReturnedValue>& out) {
		if (operand.kind != CompareInstr::Operand::Reg) {
			out.push_back({ ReturnedValue::Unknown });
			return;
		}
		if (const auto use = reaching.useOf.find({ select->Start(), (int)operand.reg }); use != reaching.useOf.end()) {
			collectReturnedValues(use->second, seen, out);
			return;
		}
		auto it = std::find_if(il_insns.begin(), il_insns.end(), [&](const auto& il) { return il.get() == select; });
		while (it != il_insns.begin() && (*std::prev(it))->Kind() == ILInstr::LoadValue) {
			--it;
			const auto load = (*it)->GetRegisterLoad();
			if (load.reg == operand.reg) {
				out.push_back({ ReturnedValue::Constant, load.value });
				return;
			}
		}
		out.push_back({ ReturnedValue::Unknown });
	}

	std::vector<ReturnedValue> returnedValues(SsaValue* value) {
		indexDefInstrs();
		std::set<SsaValue*> seen;
		std::vector<ReturnedValue> out;
		collectReturnedValues(value, seen, out);
		return out;
	}

	std::optional<StringInterpolation> renderInterpolation(SsaValue* value, const std::function<std::optional<std::string>(SsaValue*)>& otherElement) {
		indexDefInstrs();
		ILInstr* call = defInstrOfValue(value);
		if (call == nullptr || !IsCallTo(call, "[dart:core] _StringBase::_interpolate"))
			return std::nullopt;

		const auto array = filledArrayPassedTo(call);
		if (!array)
			return std::nullopt;

		StringInterpolation interpolation{ "\"", array->instructionAddrs };
		interpolation.instructionAddrs.insert(call->Start());
		for (const auto& element : array->elements) {
			const auto piece = interpolationPiece(element, otherElement);
			if (!piece)
				return std::nullopt;
			interpolation.text += *piece;
		}
		interpolation.text += "\"";
		return interpolation;
	}

	std::optional<FilledArray> filledArrayPassedTo(const ILInstr* call) {
		const auto argStore = reaching.stackArgumentAtCall.find({ call->Start(), 0 });
		if (argStore == reaching.stackArgumentAtCall.end())
			return std::nullopt;
		const auto argUse = reaching.useOf.find(argStore->second);
		if (argUse == reaching.useOf.end())
			return std::nullopt;
		return filledArrayUsedAt(argUse->second, argStore->second.first);
	}

	std::optional<FilledArray> filledArrayUsedAt(SsaValue* array, uint64_t useAddr) {
		indexDefInstrs();
		ILInstr* alloc = defInstrOfValue(array);
		if (alloc == nullptr || !IsCallTo(alloc, "AllocateArrayStub"))
			return std::nullopt;
		const auto length = allocatedLength(alloc);
		if (!length)
			return std::nullopt;

		FilledArray filled{ .instructionAddrs = { alloc->Start(), useAddr } };
		std::map<int, FilledArray::Element> elementAt;
		for (size_t i = 1; il_insns[i]->Start() != useAddr; ++i) {
			const auto store = elementStore(il_insns[i].get());
			if (!store)
				continue;
			const uint64_t storeAddr = il_insns[i]->Start();
			const auto target = reaching.useOf.find({ storeAddr, (int)store->arrReg });
			if (target == reaching.useOf.end() || target->second != array)
				continue;
			if (!elementAt.emplace(store->index, storedElement(storeAddr, store->valReg, il_insns[i - 1].get())).second)
				return std::nullopt;
			filled.instructionAddrs.insert(storeAddr);
		}
		for (const auto& [use, usedValue] : reaching.useOf)
			if (usedValue == array && !filled.instructionAddrs.contains(use.first))
				return std::nullopt;
		if ((int64_t)elementAt.size() != *length || elementAt.begin()->first != 0 || elementAt.rbegin()->first != *length - 1)
			return std::nullopt;
		for (auto& element : elementAt | std::views::values)
			filled.elements.push_back(std::move(element));
		return filled;
	}

private:
	ILInstr* defInstrOfValue(SsaValue* value) {
		value = resolve(value);
		if (!value || value->kind != SsaValue::Def)
			return nullptr;
		const auto it = defInstrOf.find(value);
		return it != defInstrOf.end() ? it->second : nullptr;
	}

	// The element count AllocateArray is called with: a Smi constant in r2.
	std::optional<int64_t> allocatedLength(ILInstr* alloc) {
		const auto lengthUse = reaching.useOf.find({ alloc->Start(), 2 });
		if (lengthUse == reaching.useOf.end())
			return std::nullopt;
		ILInstr* load = defInstrOfValue(lengthUse->second);
		if (load == nullptr || load->Kind() != ILInstr::LoadValue)
			return std::nullopt;
		VarValue* smi = static_cast<LoadValueInstr*>(load)->GetValue().Value();
		if (smi == nullptr || !smi->HasValue() || smi->RawTypeId() != dart::kIntegerCid)
			return std::nullopt;
		const int64_t raw = static_cast<VarInteger*>(smi)->val;
		if (raw <= 0 || (raw & ((int64_t{ 1 } << dart::kSmiTagSize) - 1)) != 0)
			return std::nullopt;
		return raw >> dart::kSmiTagSize;
	}

	struct ElementStore {
		A64::Register arrReg;
		int64_t index;
		A64::Register valReg;
	};

	// Returns the array element that the instruction stores in if its object is an array, which the caller has to check.
	// A store at a constant index is often analyzed as one to a field.
	static std::optional<ElementStore> elementStore(ILInstr* il) {
		if (il->Kind() == ILInstr::StoreArrayElement) {
			auto* store = static_cast<StoreArrayElementInstr*>(il);
			if (store->idx.kind == VarStorage::SmallImm)
				return ElementStore{ store->arrReg, store->idx.offset, store->valReg };
		}
		if (il->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(il);
			const int64_t dataOffset = (int64_t)store->offset + dart::kHeapObjectTag - dart::Array::data_offset();
			if (dataOffset >= 0)
				return ElementStore{ store->objReg, dataOffset / dart::kCompressedWordSize, store->valReg };
		}
		return std::nullopt;
	}

	// A value in a scratch register the SSA does not track is known only when precedingInstr, the
	// instruction right before the store, loaded it.
	FilledArray::Element storedElement(uint64_t storeAddr, A64::Register valReg, ILInstr* precedingInstr) {
		if (valReg == A64::NULL_REG)
			return { storeAddr, nullptr, { "null", true, ReturnValueKind::Literal } };
		if (valReg == A64::Register::ZR)
			return { storeAddr, nullptr, { "0", true, ReturnValueKind::Literal } };
		if (const auto use = reaching.useOf.find({ storeAddr, (int)valReg }); use != reaching.useOf.end()) {
			const auto* def = defInstrOfValue(use->second);
			const auto smi = def != nullptr ? smiLiteral(def->GetRegisterLoad().value) : std::nullopt;
			return { storeAddr, use->second, smi ? *smi : renderReturn(use->second) };
		}
		const auto load = precedingInstr->GetRegisterLoad();
		VarValue* constant = load.reg.IsSet() && load.reg == valReg ? load.value : nullptr;
		const auto smi = smiLiteral(constant);
		return { storeAddr, nullptr, smi ? *smi : renderLiteral(constant) };
	}

	// Returns the Dart of an int that the code loads as an immediate in its tagged form, which is twice its value.
	static std::optional<ReturnValueRender> smiLiteral(VarValue* value) {
		if (value == nullptr || value->RawTypeId() != dart::kIntegerCid || static_cast<VarInteger*>(value)->intTypeId != VarValue::NativeInt)
			return std::nullopt;
		return ReturnValueRender{ std::to_string(static_cast<VarInteger*>(value)->val >> dart::kSmiTagSize), true, ReturnValueKind::Literal };
	}

	// One element of an interpolation's array as Dart: a string constant's text, ${parameter}, or ${expression} with what otherElement returns for it.
	std::optional<std::string> interpolationPiece(const FilledArray::Element& element, const std::function<std::optional<std::string>(SsaValue*)>& otherElement) {
		if (element.render.grounded && element.render.kind == ReturnValueKind::StringLiteral)
			return element.render.text.substr(1, element.render.text.size() - 2);
		if (element.render.grounded && element.render.kind == ReturnValueKind::Param)
			return "${" + element.render.text + "}";
		if (element.value != nullptr)
			if (const auto text = otherElement(element.value))
				return "${" + *text + "}";
		return std::nullopt;
	}

public:
	static ReturnValueRender renderLiteral(VarValue* value) {
		if (!value || !value->HasValue())
			return { "", false, ReturnValueKind::Unrecovered };
		switch (value->RawTypeId()) {
		case dart::kNullCid:
			return { "null", true, ReturnValueKind::Literal };   // VarNull renders "Null"
		case dart::kBoolCid:
			return { value->ToString(), true, ReturnValueKind::Literal, {}, true };
		case dart::kIntegerCid:
			// A NativeInt is an immediate the code loads. A function returning an unboxed int loads the int itself,
			// and one returning a boxed int loads its tagged form, twice its value, so the immediate alone doesn't give the int.
			if (static_cast<VarInteger*>(value)->intTypeId == VarValue::NativeInt)
				return { "", false, ReturnValueKind::Unrecovered };
			return { value->ToString(), true, ReturnValueKind::Literal };
		case dart::kDoubleCid: {
			bool grounded;
			std::string text = renderDartDouble(static_cast<VarDouble*>(value)->val, grounded);
			return { grounded ? std::move(text) : std::string(), grounded, ReturnValueKind::Double };
		}
		case dart::kInstanceCid: {
			auto* instance = static_cast<VarInstance*>(value);
			const bool isDartEnumValue = !instance->enumValueName.empty() && Util::IsDartIdentifier(instance->cls->Name())
				&& Util::IsDartIdentifier(instance->enumValueName);
			return isDartEnumValue ? ReturnValueRender{ value->ToString(), true, ReturnValueKind::Literal, { instance->cls }, true }
				: ReturnValueRender{ "", false, ReturnValueKind::ConstObject };
		}
		case VarValue::DartConstant: {
			auto* constant = static_cast<VarConstant*>(value);
			return { constant->text, true, ReturnValueKind::Literal, constant->namedClasses };
		}
		case dart::kStringCid: {
			auto* str = static_cast<VarString*>(value);
			std::string text;
			const bool grounded = !str->truncated && encodeDartString(str->str, text);
			return { grounded ? std::move(text) : std::string(), grounded, ReturnValueKind::StringLiteral };
		}
		default:
			return { "", false, ReturnValueKind::ConstObject };
		}
	}

private:
	const std::vector<std::unique_ptr<ILInstr>>& il_insns;
	const SsaReachingDefs& reaching;
	FnParams& params;
	bool isRecovered;
	uint64_t fnAddr;
	std::vector<std::string>& contradictions;

	std::vector<std::unique_ptr<ExprNode>> pool;
	std::unordered_map<SsaValue*, ExprNode*> nodeOf;
	std::unordered_map<SsaValue*, ILInstr*> defInstrOf;
	std::unordered_map<SsaValue*, ExprNode*> phiAssignOf;
	std::unordered_set<SsaValue*> foldedAsOperand;
	std::unordered_set<SsaValue*> building;
	std::unordered_map<SsaValue*, int> useCount;
	int tempCounter = 0;

	ExprNode* alloc(ExprNode::Kind kind) {
		pool.push_back(std::make_unique<ExprNode>());
		ExprNode* node = pool.back().get();
		node->kind = kind;
		return node;
	}

	SsaValue* resolve(SsaValue* value) {
		int guard = (int)reaching.pool.size() + 1;
		while (value && value->replacedBy && guard-- > 0)
			value = value->replacedBy;
		return value;
	}

	// A call leaves its result in R0.
	static constexpr int kCallResultReg = 0;
	// The register an instruction defines, or -1 when it defines none the DAG tracks.
	int defReg(ILInstr* il) {
		switch (il->Kind()) {
		case ILInstr::BinaryOp: return (int)static_cast<BinaryOpInstr*>(il)->dstReg;
		case ILInstr::UnaryOp: return (int)static_cast<UnaryOpInstr*>(il)->dstReg;
		case ILInstr::Select: return (int)static_cast<SelectInstr*>(il)->dstReg;
		case ILInstr::LoadField: return (int)static_cast<LoadFieldInstr*>(il)->dstReg;
		case ILInstr::LoadArrayElement: return (int)static_cast<LoadArrayElementInstr*>(il)->dstReg;
		case ILInstr::LoadInt32: return (int)static_cast<LoadInt32Instr*>(il)->dstReg;
		case ILInstr::BoxInt64: return (int)static_cast<BoxInt64Instr*>(il)->objReg;
		case ILInstr::AllocateObject: return (int)static_cast<AllocateObjectInstr*>(il)->dstReg;
		case ILInstr::LoadValue: {
			const auto load = il->GetRegisterLoad();
			return load.reg.IsSet() ? (int)load.reg : -1;
		}
		case ILInstr::Call:
		case ILInstr::GdtCall:
		case ILInstr::ClosureCall:
			return kCallResultReg;
		default:
			return -1;
		}
	}

	void indexDefInstrs() {
		for (const auto& ilp : il_insns) {
			const int reg = defReg(ilp.get());
			if (reg < 0)
				continue;
			const auto it = reaching.defOf.find({ ilp->Start(), reg });
			if (it != reaching.defOf.end())
				defInstrOf[it->second] = ilp.get();
		}
	}

	ExprNode* terminalForValue(SsaValue* value) {
		ExprNode* node = alloc(ExprNode::Opaque);
		node->def = value;
		switch (value->kind) {
		case SsaValue::Param:
			node->kind = ExprNode::Leaf;
			node->text = paramName(value->paramIndex).value_or(params.ArgName(value->paramIndex));
			break;
		case SsaValue::Clobbered:
			node->text = std::format("clob@{:#x}", value->defAddr);
			break;
		case SsaValue::LiveIn:
			node->text = value->var.slot ? std::format("in[fp,{:#x}]", value->var.offset)
				: "in@" + regName(value->var.reg);
			break;
		default:
			node->text = std::format("v@{:#x}", value->defAddr);
			break;
		}
		return node;
	}

	// Returns how Dart names the parameter at index, or nothing for a named parameter whose name isn't known.
	std::optional<std::string> paramName(int index) {
		if (index >= 0 && index < params.NumParam() && !isRecovered) {
			const auto& name = params[index].name;
			if (!name.empty() && name != "_")
				return name;
			if (params.isNamedParam && index >= params.numFixedParam)
				return std::nullopt;
		}
		return params.ArgName(index);
	}

	ExprNode* nodeForValue(SsaValue* value) {
		value = resolve(value);
		if (!value)
			return opaqueUnknown();
		const auto it = nodeOf.find(value);
		if (it != nodeOf.end())
			return it->second;
		if (building.count(value))
			return terminalForValue(value);   // a cycle outside the phi join: never-wrong leaf
		ExprNode* node;
		if (value->kind == SsaValue::Phi) {
			node = makePhi(value);
		}
		else {
			const auto di = defInstrOf.find(value);
			if (di != defInstrOf.end()) {
				building.insert(value);
				node = build(di->second);
				building.erase(value);
			}
			else {
				node = terminalForValue(value);
			}
		}
		node->def = value;
		nodeOf[value] = node;
		return node;
	}

	// The text a terminal node carries when the SSA pass tracks no value for its register.
	static constexpr const char* kUnknownText = "?";
	static bool isUnknown(const std::string& text) { return text == kUnknownText; }

	ExprNode* opaqueUnknown() {
		ExprNode* node = alloc(ExprNode::Opaque);
		node->text = kUnknownText;
		return node;
	}

	ExprNode* makePhi(SsaValue* phi) {
		ExprNode* node = alloc(ExprNode::Phi);
		node->def = phi;
		node->hasTemp = true;
		nodeOf[phi] = node;   // memoise before recording, so a self-referential operand resolves here
		// Each operand's own definition renders as an assignment to this phi's temp (its initialiser
		// or its loop update). A value feeding two phis keeps the first; the second assignment is
		// simply not shown.
		for (SsaValue* operand : phi->operands) {
			SsaValue* resolved = resolve(operand);
			if (resolved && resolved != phi && !phiAssignOf.count(resolved))
				phiAssignOf[resolved] = node;
		}
		return node;
	}

	ExprNode* operandReg(uint64_t addr, int reg, bool folding) {
		const auto it = reaching.useOf.find({ addr, reg });
		if (it == reaching.useOf.end())
			return opaqueUnknown();
		if (folding)
			foldedAsOperand.insert(it->second);
		return nodeForValue(it->second);
	}

	ExprNode* operandFrom(uint64_t addr, const CompareInstr::Operand& op, bool folding) {
		if (op.kind == CompareInstr::Operand::Reg) {
			if (op.IsNull()) {
				ExprNode* node = alloc(ExprNode::Leaf);
				node->text = "null";
				node->repr = Repr::Object;
				return node;
			}
			return operandReg(addr, (int)op.reg, folding);
		}
		ExprNode* node = alloc(ExprNode::Leaf);
		node->text = fmtImm(op.imm);
		return node;
	}

	ExprNode* mkBinReg(ExprNode* a, const char* sym, ExprNode* b, Repr repr) {
		ExprNode* node = alloc(ExprNode::Bin);
		node->a = a; node->b = b; node->sym = sym; node->repr = repr;
		return node;
	}
	ExprNode* mkBinImm(ExprNode* a, const char* sym, std::string imm, Repr repr) {
		ExprNode* node = alloc(ExprNode::Bin);
		node->a = a; node->sym = sym; node->imm = std::move(imm); node->repr = repr;
		return node;
	}
	ExprNode* mkIntrinsicReg(const char* name, ExprNode* a, ExprNode* b) {
		ExprNode* node = alloc(ExprNode::Intrinsic);
		node->a = a; node->b = b; node->sym = name;
		return node;
	}
	ExprNode* mkIntrinsicImm(const char* name, ExprNode* a, std::string imm) {
		ExprNode* node = alloc(ExprNode::Intrinsic);
		node->a = a; node->sym = name; node->imm = std::move(imm);
		return node;
	}

	// A RawSmi immediate is k<<1, hence even, so a corroborated TaggedSmi operand can never meet an
	// odd immediate; that combination is a mis-derived tag, flagged and left as the raw machine op
	// rather than a guessed Dart operator.
	ExprNode* buildImmOp(ExprNode* a, const char* sym, const char* mnem, int64_t imm) {
		if (a->repr == Repr::TaggedSmi) {
			if (imm & 1) {
				contradictions.push_back(std::format("{:#x}: tagged-Smi operand with odd immediate {:#x}", fnAddr, imm));
				return mkIntrinsicImm(mnem, a, fmtImm(imm));
			}
			return mkBinImm(a, sym, fmtImm(imm >> 1), Repr::TaggedSmi);
		}
		if ((imm & 1) || a->repr == Repr::Native)
			return mkBinImm(a, sym, fmtImm(imm), Repr::Native);
		return mkIntrinsicImm(mnem, a, fmtImm(imm));
	}

	ExprNode* buildBinary(BinaryOpInstr* binop) {
		const uint64_t addr = binop->Start();
		ExprNode* lhsNode = operandFrom(addr, binop->lhs, true);
		const bool rhsImm = binop->rhs.kind == CompareInstr::Operand::Imm;
		const int64_t imm = binop->rhs.imm;
		ExprNode* rhsNode = rhsImm ? nullptr : operandFrom(addr, binop->rhs, true);
		// asr and lsr claim their Dart operator only over a full 64-bit op; a w-form could overclaim
		// the top 32 bits.
		const bool is64Bit = binop->width == 8;

		using Op = BinaryOpInstr::Op;
		switch (binop->op) {
		case Op::Add:
			return rhsImm ? buildImmOp(lhsNode, "+", "add", imm) : mkBinReg(lhsNode, "+", rhsNode, reprPair(lhsNode, rhsNode));
		case Op::Sub:
			return rhsImm ? buildImmOp(lhsNode, "-", "sub", imm) : mkBinReg(lhsNode, "-", rhsNode, reprPair(lhsNode, rhsNode));
		case Op::And:
			return rhsImm ? buildImmOp(lhsNode, "&", "and", imm) : mkBinReg(lhsNode, "&", rhsNode, reprPair(lhsNode, rhsNode));
		case Op::Or:
			return rhsImm ? buildImmOp(lhsNode, "|", "orr", imm) : mkBinReg(lhsNode, "|", rhsNode, reprPair(lhsNode, rhsNode));
		case Op::Xor:
			return rhsImm ? buildImmOp(lhsNode, "^", "eor", imm) : mkBinReg(lhsNode, "^", rhsNode, reprPair(lhsNode, rhsNode));
		case Op::Mul:
			return rhsImm ? mkBinImm(lhsNode, "*", fmtImm(imm), Repr::Native) : mkBinReg(lhsNode, "*", rhsNode, Repr::Native);
		case Op::SDiv:
			return rhsImm ? mkBinImm(lhsNode, "~/", fmtImm(imm), Repr::Native) : mkBinReg(lhsNode, "~/", rhsNode, Repr::Native);
		case Op::UDiv:
			return rhsImm ? mkIntrinsicImm("unsignedDivide", lhsNode, fmtImm(imm)) : mkIntrinsicReg("unsignedDivide", lhsNode, rhsNode);
		case Op::Shl:
			if (rhsImm)
				return imm == 1 ? mkBinImm(lhsNode, "*", "2", lhsNode->repr) : mkBinImm(lhsNode, "<<", fmtImm(imm), lhsNode->repr);
			return rhsNode->repr == Repr::Native ? mkBinReg(lhsNode, "<<", rhsNode, lhsNode->repr) : mkIntrinsicReg("lsl", lhsNode, rhsNode);
		case Op::LShr:
			if (rhsImm)
				return (lhsNode->repr == Repr::Native && is64Bit) ? mkBinImm(lhsNode, ">>>", fmtImm(imm), Repr::Native)
					: mkIntrinsicImm("lsr", lhsNode, fmtImm(imm));
			return (lhsNode->repr == Repr::Native && rhsNode->repr == Repr::Native && is64Bit) ? mkBinReg(lhsNode, ">>>", rhsNode, Repr::Native)
				: mkIntrinsicReg("lsr", lhsNode, rhsNode);
		case Op::AShr:
			if (rhsImm)
				return (lhsNode->repr == Repr::Native && is64Bit) ? mkBinImm(lhsNode, ">>", fmtImm(imm), Repr::Native)
					: mkIntrinsicImm("asr", lhsNode, fmtImm(imm));
			return (lhsNode->repr == Repr::Native && rhsNode->repr == Repr::Native && is64Bit) ? mkBinReg(lhsNode, ">>", rhsNode, Repr::Native)
				: mkIntrinsicReg("asr", lhsNode, rhsNode);
		}
		return opaqueUnknown();
	}

	Repr reprPair(ExprNode* a, ExprNode* b) {
		if (a->repr == Repr::TaggedSmi && b->repr == Repr::TaggedSmi)
			return Repr::TaggedSmi;
		if (a->repr == Repr::Native && b->repr == Repr::Native)
			return Repr::Native;
		return Repr::Unknown;
	}

	ExprNode* buildUnary(UnaryOpInstr* unop) {
		ExprNode* operand = operandReg(unop->Start(), (int)unop->srcReg, true);
		// A w-form negate or complement zero-extends into the 64-bit register, so (-x)/(~x) is only
		// the Dart value when the op itself is 64-bit; otherwise it stays an opaque 32-bit intrinsic.
		const bool is64Bit = unop->width == 8;
		if (unop->op == UnaryOpInstr::Op::Neg)
			return is64Bit ? mkUn("-", operand, operand->repr) : mkIntrinsicImm("neg32", operand, "");
		return is64Bit ? mkUn("~", operand, operand->repr) : mkIntrinsicImm("not32", operand, "");
	}

	ExprNode* mkUn(const char* sym, ExprNode* a, Repr repr) {
		ExprNode* node = alloc(ExprNode::Un);
		node->a = a; node->sym = sym; node->repr = repr;
		return node;
	}

	ExprNode* buildSelect(SelectInstr* sel) {
		ExprNode* node = alloc(ExprNode::Select);
		node->sym = conditionCodeName(sel->cc);
		switch (sel->form) {
		case SelectInstr::Form::Cset:
			node->imm = "1 : 0";
			break;
		case SelectInstr::Form::Csetm:
			node->imm = "-1 : 0";
			break;
		default:
			node->a = operandFrom(sel->Start(), sel->trueVal, true);
			node->b = operandFrom(sel->Start(), sel->falseVal, true);
			break;
		}
		return node;
	}

	// An unbox (LoadInt32) or box (BoxInt64) changes a value's representation but not its Dart text,
	// so a Cast node renders as its child and only carries the new representation forward.
	ExprNode* buildCast(ExprNode* child, Repr repr) {
		ExprNode* node = alloc(ExprNode::Cast);
		node->a = child; node->repr = repr;
		return node;
	}

	ExprNode* buildField(LoadFieldInstr* load) {
		ExprNode* recv = operandReg(load->Start(), (int)load->objReg, true);
		return mkField(recv, load->offset);
	}

	ExprNode* mkField(ExprNode* recv, uint32_t offset) {
		ExprNode* node = alloc(ExprNode::Field);
		node->a = recv;
		const uint32_t fullOffset = offset + dart::kHeapObjectTag;
		DartClass* recvCls = pinnedClassOf(recv);
		if (recvCls) {
			// FindField searches one class, so climbing to a parent resolves an inherited field; the
			// one fullOffset keys both the name lookup and the unboxed-fields read, which the leaf
			// class's bitmap covers for inherited fields too. A field resolving past the receiver's
			// own size means the receiver was pinned to the wrong class.
			for (DartClass* ancestor = recvCls; ancestor; ancestor = ancestor->Parent()) {
				DartField* field = ancestor->FindField(fullOffset);
				if (!field)
					continue;
				if (fullOffset >= (uint32_t)recvCls->Size())
					contradictions.push_back(std::format(
						"{:#x}: field at {:#x} is past {}'s size {:#x}", fnAddr, fullOffset, recvCls->Name(), recvCls->Size()));
				node->sym = field->Name();
				node->repr = recvCls->UnboxedFieldsBitmap().Get(fullOffset / dart::kCompressedWordSize)
					? Repr::Native : Repr::Object;
				return node;
			}
		}
		node->sym = std::format("field_{:x}", fullOffset);
		node->repr = Repr::Unknown;
		return node;
	}

	ExprNode* buildIndex(LoadArrayElementInstr* load) {
		ExprNode* node = alloc(ExprNode::Index);
		node->a = operandReg(load->Start(), (int)load->arrReg, true);
		if (load->idx.kind == VarStorage::Register)
			node->b = operandReg(load->Start(), (int)load->idx.reg, true);
		else
			node->imm = fmtImm(load->idx.offset);
		node->repr = reprOfArray(load->arrayOp.arrType);
		return node;
	}

	Repr reprOfArray(ArrayOp::ArrayType arrType) {
		switch (arrType) {
		case ArrayOp::TypedSigned:
		case ArrayOp::TypedUnsigned:
		case ArrayOp::String:
			return Repr::Native;
		case ArrayOp::List:
			return Repr::Object;
		default:
			return Repr::Unknown;   // TypedUnknown / Unknown: do not guess
		}
	}

	ExprNode* loadValueLeaf(LoadValueInstr* load) {
		ExprNode* node = alloc(ExprNode::Leaf);
		VarValue* value = load->GetValue().Value();
		node->text = value ? value->ToString() : std::format("v@{:#x}", load->Start());
		node->repr = reprOfValue(value);
		if (value && value->RawTypeId() == dart::kInstanceCid)
			node->cls = static_cast<VarInstance*>(value)->cls;
		return node;
	}

	Repr reprOfValue(VarValue* value) {
		if (!value)
			return Repr::Unknown;
		if (value->RawTypeId() == dart::kIntegerCid) {
			const auto intType = static_cast<VarInteger*>(value)->intTypeId;
			if (intType == dart::kSmiCid)
				return Repr::TaggedSmi;
			if (intType == VarValue::NativeInt)
				return Repr::Native;
			return Repr::Unknown;
		}
		return Repr::Object;
	}

	ExprNode* build(ILInstr* il) {
		switch (il->Kind()) {
		case ILInstr::BinaryOp:
			return buildBinary(static_cast<BinaryOpInstr*>(il));
		case ILInstr::UnaryOp:
			return buildUnary(static_cast<UnaryOpInstr*>(il));
		case ILInstr::Select:
			return buildSelect(static_cast<SelectInstr*>(il));
		case ILInstr::LoadField:
			return buildField(static_cast<LoadFieldInstr*>(il));
		case ILInstr::LoadArrayElement:
			return buildIndex(static_cast<LoadArrayElementInstr*>(il));
		case ILInstr::LoadInt32:
			return buildCast(operandReg(il->Start(), (int)static_cast<LoadInt32Instr*>(il)->srcObjReg, true), Repr::Native);
		case ILInstr::BoxInt64:
			return buildCast(operandReg(il->Start(), (int)static_cast<BoxInt64Instr*>(il)->srcReg, true), Repr::Object);
		case ILInstr::LoadValue:
			// StoreObjectPoolInstr shares this kind but defines no register, so defReg filters it out
			// before build runs; only a real LoadValueInstr reaches this cast.
			return loadValueLeaf(static_cast<LoadValueInstr*>(il));
		case ILInstr::AllocateObject: {
			auto* allocate = static_cast<AllocateObjectInstr*>(il);
			ExprNode* node = alloc(ExprNode::Opaque);
			node->text = std::format("v@{:#x}", il->Start());
			node->cls = &allocate->dartCls;
			node->repr = Repr::Object;
			return node;
		}
		default: {
			ExprNode* node = alloc(ExprNode::Opaque);
			node->text = std::format("v@{:#x}", il->Start());
			return node;
		}
		}
	}

	void buildPass(ILInstr* il) {
		const int reg = defReg(il);
		if (reg >= 0) {
			const auto it = reaching.defOf.find({ il->Start(), reg });
			if (it != reaching.defOf.end())
				nodeForValue(it->second);
		}
		if (il->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(il);
			operandReg(il->Start(), (int)store->objReg, true);
			operandReg(il->Start(), (int)store->valReg, true);
		}
		else if (il->Kind() == ILInstr::StoreArrayElement) {
			auto* store = static_cast<StoreArrayElementInstr*>(il);
			operandReg(il->Start(), (int)store->arrReg, true);
			operandReg(il->Start(), (int)store->valReg, true);
			if (store->idx.kind == VarStorage::Register)
				operandReg(il->Start(), (int)store->idx.reg, true);
		}
	}

	void assignTemps() {
		std::vector<ExprNode*> eligible;
		for (const auto& [value, node] : nodeOf) {
			if (node->kind == ExprNode::Phi) {
				eligible.push_back(node);
				continue;
			}
			const auto uc = useCount.find(value);
			if (isCompound(node) && uc != useCount.end() && uc->second >= 2 && !phiAssignOf.count(value))
				eligible.push_back(node);
		}
		// A phi and the instruction that redefines its register at the join-block leader share one
		// (defAddr, register) key, so ordering phis before the rest keeps the numbering total.
		std::sort(eligible.begin(), eligible.end(), [](const ExprNode* lhs, const ExprNode* rhs) {
			if (lhs->def->defAddr != rhs->def->defAddr)
				return lhs->def->defAddr < rhs->def->defAddr;
			if (lhs->def->var.slot != rhs->def->var.slot)
				return lhs->def->var.slot < rhs->def->var.slot;
			if (lhs->def->var.reg != rhs->def->var.reg)
				return lhs->def->var.reg < rhs->def->var.reg;
			if (lhs->def->var.offset != rhs->def->var.offset)
				return lhs->def->var.offset < rhs->def->var.offset;
			return (lhs->kind == ExprNode::Phi ? 0 : 1) < (rhs->kind == ExprNode::Phi ? 0 : 1);
		});
		for (ExprNode* node : eligible) {
			node->hasTemp = true;
			node->tempName = "e" + std::to_string(tempCounter++);
		}
	}

	std::string operandText(ExprNode* node) {
		if (node->hasTemp)
			return node->tempName;
		return render(node);
	}

	std::string render(ExprNode* node) {
		if (node->renderedSet)
			return node->rendered;
		std::string out;
		switch (node->kind) {
		case ExprNode::Leaf:
		case ExprNode::Opaque:
			out = node->text;
			break;
		case ExprNode::Phi:
			out = node->tempName;
			break;
		case ExprNode::Cast:
			out = operandText(node->a);
			break;
		case ExprNode::Bin:
			out = node->b
				? "(" + operandText(node->a) + " " + node->sym + " " + operandText(node->b) + ")"
				: "(" + operandText(node->a) + " " + node->sym + " " + node->imm + ")";
			break;
		case ExprNode::Un:
			out = "(" + node->sym + operandText(node->a) + ")";
			break;
		case ExprNode::Field:
			out = operandText(node->a) + "." + node->sym;
			break;
		case ExprNode::Index:
			out = operandText(node->a) + "[" + (node->b ? operandText(node->b) : node->imm) + "]";
			break;
		case ExprNode::Select:
			out = node->a
				? "((" + node->sym + ") ? " + operandText(node->a) + " : " + operandText(node->b) + ")"
				: "((" + node->sym + ") ? " + node->imm + ")";
			break;
		case ExprNode::Intrinsic:
			out = node->b ? node->sym + "(" + operandText(node->a) + ", " + operandText(node->b) + ")"
				: node->imm.empty() ? node->sym + "(" + operandText(node->a) + ")"
				: node->sym + "(" + operandText(node->a) + ", " + node->imm + ")";
			break;
		}
		node->rendered = out;
		node->renderedSet = true;
		return out;
	}

	std::string fieldText(ExprNode* recv, uint32_t offset) {
		ExprNode* field = mkField(recv, offset);
		return field->sym;
	}

	void annotate(ILInstr* il, std::unordered_map<uint64_t, std::string>& out) {
		// A store is annotated only when every operand resolved to readable text, never when one is
		// the unknown-value sentinel for a register the SSA pass does not track.
		if (il->Kind() == ILInstr::StoreField) {
			auto* store = static_cast<StoreFieldInstr*>(il);
			ExprNode* recv = operandReg(il->Start(), (int)store->objReg, false);
			ExprNode* value = operandReg(il->Start(), (int)store->valReg, false);
			const std::string recvText = operandText(recv);
			const std::string valueText = operandText(value);
			if (!isUnknown(recvText) && !isUnknown(valueText))
				out[il->Start()] = recvText + "." + fieldText(recv, store->offset) + " = " + valueText;
			return;
		}
		if (il->Kind() == ILInstr::StoreArrayElement) {
			auto* store = static_cast<StoreArrayElementInstr*>(il);
			ExprNode* arr = operandReg(il->Start(), (int)store->arrReg, false);
			ExprNode* value = operandReg(il->Start(), (int)store->valReg, false);
			const std::string arrText = operandText(arr);
			const std::string valueText = operandText(value);
			std::string idx = store->idx.kind == VarStorage::Register
				? operandText(operandReg(il->Start(), (int)store->idx.reg, false)) : fmtImm(store->idx.offset);
			if (!isUnknown(arrText) && !isUnknown(valueText) && !isUnknown(idx))
				out[il->Start()] = arrText + "[" + idx + "] = " + valueText;
			return;
		}

		const int reg = defReg(il);
		if (reg < 0)
			return;
		const auto it = reaching.defOf.find({ il->Start(), reg });
		if (it == reaching.defOf.end())
			return;
		SsaValue* defVal = it->second;
		const auto ni = nodeOf.find(defVal);
		if (ni == nodeOf.end())
			return;
		ExprNode* node = ni->second;

		const auto pit = phiAssignOf.find(defVal);
		if (pit != phiAssignOf.end()) {
			out[il->Start()] = pit->second->tempName + " = " + render(node);
			return;
		}
		if (node->hasTemp) {
			out[il->Start()] = node->tempName + " = " + render(node);
			return;
		}
		const auto uc = useCount.find(defVal);
		const bool folded = uc != useCount.end() && uc->second == 1 && foldedAsOperand.count(defVal);
		if (isCompound(node) && !folded)
			out[il->Start()] = render(node);
	}
};

}  // namespace

std::unordered_map<uint64_t, std::string> BuildExpressions(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, uint64_t fnAddr, std::vector<std::string>& contradictions) {
	return ExprDag(il_insns, reaching, params, isRecovered, fnAddr, contradictions).Run();
}

ReturnValueRender RenderConstant(VarValue* constant) {
	return ExprDag::renderLiteral(constant);
}

ReturnValueRender RenderReturnValue(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* returnValue) {
	std::vector<std::string> contradictions;
	return ExprDag(il_insns, reaching, params, isRecovered, 0, contradictions).renderReturn(returnValue);
}

std::vector<ReturnedValue> ReturnedValues(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, SsaValue* value) {
	std::vector<std::string> contradictions;
	return ExprDag(il_insns, reaching, params, false, 0, contradictions).returnedValues(value);
}

std::optional<FilledArray> FilledArrayPassedTo(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, const ILInstr* call) {
	std::vector<std::string> contradictions;
	return ExprDag(il_insns, reaching, params, isRecovered, 0, contradictions).filledArrayPassedTo(call);
}

std::optional<FilledArray> FilledArrayUsedAt(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* array, uint64_t useAddr) {
	std::vector<std::string> contradictions;
	return ExprDag(il_insns, reaching, params, isRecovered, 0, contradictions).filledArrayUsedAt(array, useAddr);
}

std::optional<StringInterpolation> RenderStringInterpolation(
	const std::vector<std::unique_ptr<ILInstr>>& il_insns, const SsaReachingDefs& reaching,
	FnParams& params, bool isRecovered, SsaValue* value, const std::function<std::optional<std::string>(SsaValue*)>& otherElement) {
	std::vector<std::string> contradictions;
	return ExprDag(il_insns, reaching, params, isRecovered, 0, contradictions).renderInterpolation(value, otherElement);
}

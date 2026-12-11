#include "pch.h"
#include "DartDumper.h"
#include <fstream>
#include <format>
#include <set>
#include <map>
#include <ranges>
#include <iostream>
#include <sstream>
#include <numeric>
#include <unordered_set>
#include <unordered_map>
#include <optional>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <regex>
#include <algorithm>
#include <functional>
#include <vm/symbols.h>
#include <vm/version.h>
#include "Disassembler.h"
#include "DartThreadInfo.h"
#include "CodeAnalyzer.h"
#include "FunctionCfg.h"
#include "Ssa.h"
#include "ExprDag.h"
#include "Structure.h"
#include "DartEmitter.h"
#include "il.h"
#include "Util.h"

// TODO: move arm64 specific code to *_arm64 file

static std::unordered_map<std::string, std::string> OP_MAP {
	{ "==", "eq" },
	{ "<", "lt" }, { ">", "gt" },
	{ "<=", "lte" }, { ">=", "gte" },
	{ "=", "assign" },
	{ "[]", "at" }, { "[]=", "at_assign" },
	{ "++", "increment" }, { "--", "decrement" },
	{ "+", "add" }, { "-", "sub" }, { "*", "mul" }, { "~/", "div" }, { "/", "divf" },
	{ "%", "mod" },
	{ "&", "LAnd" }, { "|", "LOr" }, { "^", "xor" }, { "~", "not" }, {">>", "shar"}, {"<<", "shal"}, {">>", "shr"}
};

std::string DartDumper::getFunctionName4Ida(const DartFunction& dartFn, const std::string& cls_prefix)
{
	auto fnName = dartFn.Name();
	if (dartFn.IsClosure() && fnName == "<anonymous closure>") {
		return "_anon_closure";
	}

	auto periodPos = fnName.find('.');
	std::string prefix;
	if (dartFn.IsStatic() && dartFn.Kind() == DartFunction::NORMAL && periodPos != std::string::npos) {
		// this one is extension
		prefix = fnName.substr(0, periodPos + 1);
		if (prefix.starts_with("_extension#")) {
			// anonymous extension. '#' is invalid name in IDA.
			std::replace(prefix.begin(), prefix.end(), '#', '@');
		}
		fnName = fnName.substr(periodPos + 1);
	}

	if (OP_MAP.contains(fnName)) {
		return prefix + "op_" + OP_MAP[fnName];
	}
	const auto last = fnName.back();
	if (last == '=') {
		fnName.pop_back();
		return prefix + fnName + "_assign";
	}
	else if (last == '-') {
		fnName.pop_back();
		return prefix + fnName + "_neg";
	}
	else if (last == '!') {
		fnName.pop_back();
		return prefix + fnName + "_not";
	}

	switch (dartFn.Kind()) {
	case DartFunction::CONSTRUCTOR: {
		std::string name = dartFn.IsStatic() ? "factory_ctor" : "ctor";
		ASSERT(fnName.starts_with(cls_prefix));
		if (fnName[cls_prefix.length()] == '.') {
			name += '_';
			name += &fnName[cls_prefix.length() + 1];
		}
		return name;
	}
	case DartFunction::SETTER:
		return "set_" + fnName;
	case DartFunction::GETTER:
		return "get_" + fnName;
	default:
		break;
	}

	return prefix + fnName;
}

void DartDumper::Dump4Ida(std::filesystem::path outDir)
{
	std::filesystem::create_directory(outDir);
	std::ofstream of((outDir / "addNames.py").string());
	of << "import ida_funcs\n";
	of << "import idaapi\n\n";

	for (auto lib : app.libs) {
		std::string lib_prefix = lib->GetName();
		for (auto cls : lib->classes) {
			std::string cls_prefix = cls->Name();
			for (auto dartFn : cls->Functions()) {
				const auto ep = dartFn->Address();
				auto name = getFunctionName4Ida(*dartFn, cls_prefix);
				const auto fnSize = dartFn->Size();
				if (fnSize > 0) {
					of << std::format("ida_funcs.add_func({:#x}, {:#x})\n", ep, ep + fnSize);
				}
				of << std::format("idaapi.set_name({:#x}, \"{}\")\n", ep, Util::EscapePython(std::format("{}_{}::{}_{:x}", lib_prefix, cls_prefix, name, ep)));
				if (dartFn->HasMorphicCode()) {
					const auto payloadAddr = dartFn->PayloadAddress();
					const auto morphicAddr = dartFn->MonomorphicAddress();
					if (payloadAddr != 0 && payloadAddr != ep) {
						of << std::format("idaapi.set_name({:#x}, \"{}\")\n", payloadAddr, Util::EscapePython(std::format("{}_{}::{}_{:x}_miss", lib_prefix, cls_prefix, name, ep)));
					}
					if (morphicAddr != 0 && morphicAddr != ep && morphicAddr != payloadAddr) {
						of << std::format("idaapi.set_name({:#x}, \"{}\")\n", morphicAddr, Util::EscapePython(std::format("{}_{}::{}_{:x}_check", lib_prefix, cls_prefix, name, ep)));
					}
				}
			}
		}
	}

	for (auto& item : app.stubs) {
		auto stub = item.second;
		const auto ep = stub->Address();
		auto name = stub->FullName();
		std::replace(name.begin(), name.end(), '<', '@');
		std::replace(name.begin(), name.end(), '>', '@');
		std::replace(name.begin(), name.end(), ',', '&');
		std::replace(name.begin(), name.end(), ' ', '_');
		of << std::format("idaapi.set_name({:#x}, \"{}_{:x}\")\n", ep, Util::EscapePython(name), ep);
		if (stub->Size() == 0)
			continue;
		of << std::format("ida_funcs.add_func({:#x}, {:#x})\n", ep, ep + stub->Size());
	}


	// Note: create struct with a lot of member by ida script is very slow
	//   use header file then adding comment is much faster
	auto comments = DumpStructHeaderFile((outDir / "ida_dart_struct.h").string());
	of << R"CBLOCK(
import os
def create_Dart_structs():
	sid1 = idc.get_struc_id("DartThread")
	if sid1 != idc.BADADDR:
		return sid1, idc.get_struc_id("DartObjectPool")
	hdr_file = os.path.join(os.path.dirname(__file__), 'ida_dart_struct.h')
	idaapi.idc_parse_types(hdr_file, idc.PT_FILE)
	sid1 = idc.import_type(-1, "DartThread")
	sid2 = idc.import_type(-1, "DartObjectPool")
)CBLOCK";
	for (const auto& [offset, comment] : comments) {
		of << "\tidc.set_member_cmt(sid2, " << offset << ", '''" << Util::EscapePython(comment) << "''', True)\n";
	}
	of << "\treturn sid1, sid2\n";
	of << "thrs, pps = create_Dart_structs()\n";

	of << "print('Applying Thread and Object Pool struct')\n";
	applyStruct4Ida(of);

	of << "print('Script finished!')\n";
}

std::vector<std::pair<intptr_t, std::string>> DartDumper::DumpStructHeaderFile(std::string outFile)
{
	std::ofstream of(outFile);

	const auto max_offset = GetThreadMaxOffset();
	auto padNo = 0;
	of << "typedef struct DartThread {\n";
	for (intptr_t i = 0; i <= max_offset; i += 8) {
		auto& name = GetThreadOffsetName((int)i);
		if (name.empty()) {
			of << "\t__int64 pad" << std::hex << padNo << ";\n";
			padNo++;
		}
		else {
			of << "\t__int64 " << name << ";\n";
		}
	}
	of << "} DartThread;\n";

	of << "typedef struct DartObjectPool {\n";
	of << "\t__int64 pad0;\n";
	of << "\t__int64 pad1;\n";

	std::vector<std::pair<intptr_t, std::string>> comments;
	const auto& pool = app.GetObjectPool();
	intptr_t num = pool.Length();

	auto& obj = dart::Object::Handle();
	for (intptr_t i = num - 1; i >= 0; i--) {
		// the Dart Code access ObjectPool with offset that is not subtract by kHeapObjectTag (1)
		//   so we have to add 1 to make the offset same as offset in the code
		intptr_t offset = dart::ObjectPool::OffsetFromIndex(i) + 1;
		std::string name;

		auto objType = pool.TypeAt(i);
		if (objType == dart::ObjectPool::EntryType::kTaggedObject) {
			obj = pool.ObjectAt(i);
			if (obj.IsUnlinkedCall()) {
				// since Dart 3.10, target type might be kTaggedObject
				auto unlinkTargetType = pool.TypeAt(i + 1);
				if (unlinkTargetType == dart::ObjectPool::EntryType::kImmediate) {
					const auto imm = pool.RawValueAt(i + 1);
					auto dartFn = app.GetFunction(imm - app.base());
					if (dartFn != nullptr) {
						name = std::format("UnlinkedCall_{:#x}_{:#x}", offset, dartFn->Address(), offset);
					}
					else {
						name = std::format("UnlinkedCall_{:#x}_unknown", offset);
					}
				}
				else {
					ASSERT(unlinkTargetType == dart::ObjectPool::EntryType::kTaggedObject);
					const auto imm = pool.RawValueAt(i + 1);
					name = std::format("UnlinkedCall_{:#x}_tagged_{:#x}", offset, imm - app.base());
				}
			}
			else {
				// TODO: more meaningful variable name
				name = std::format("Obj_{:#x}", offset);
				auto comment = ObjectToString(obj);
				comments.push_back(std::make_pair(offset, comment));
			}
		}
		else if (objType == dart::ObjectPool::EntryType::kImmediate) {
			const auto imm = pool.RawValueAt(i);
			auto dartFn = app.FunctionStartingAt(imm - app.base());
			name = std::format("IMM_{:#x}_{:#x}", dartFn != nullptr ? dartFn->Address() : imm, offset);
		}
		else if (objType == dart::ObjectPool::EntryType::kNativeFunction) {
			// the name of NativeFunction can be retrieved from dart::NativeSymbolResolver::LookupSymbolName
			//   but normally flutter code never access it
			// if we use the name, we should cache it because many Pool Objects reference same NativeFunction
			name = std::format("NativeFn_{:#x}_{:#x}", pool.RawValueAt(i), offset);
		}
		else {
			name = std::format("RAW_{:#x}_{:#x}", pool.RawValueAt(i), offset);
		}

		of << "\t__int64 " << name << ";\n";
	}

	of << "} DartObjectPool;\n";

	return comments;
}

void DartDumper::applyStruct4Ida(std::ostream& of)
{
	Disassembler disasmer;

	of << "import ida_ua\n";
	of << "insn = ida_ua.insn_t()\n";

	for (auto lib : app.libs) {
		if (lib->isInternal)
			continue;

		for (auto dartCls : lib->classes) {
			for (auto dartFn : dartCls->Functions()) {
				if (dartFn->PayloadSize() == 0)
					continue;

				auto insns = disasmer.Disasm((uint8_t*)dartFn->PayloadAddress() + app.base(), dartFn->PayloadSize(), dartFn->Address());

				for (uint32_t i = 0; i < insns.Count(); i++) {
					auto insn = insns.At(i);
					const auto op_count = insn.op_count();

					for (uint8_t j = 0; j < op_count; j++) {
						auto reg = ARM64_REG_INVALID;
						if (insn.ops[j].type == ARM64_OP_REG)
							reg = insn.ops[j].reg;
						else if (insn.ops[j].type == ARM64_OP_MEM)
							reg = insn.ops[j].mem.base;
						if (reg == CSREG_DART_THR) {
							of << "ida_ua.decode_insn(insn, " << insn.address() << ")\n";
							of << "idc.op_stroff(insn, " << (int)j << ", thrs, 0)\n";
							break;
						}
						else if (reg == CSREG_DART_PP) {
							// TODO: if it is not MEM operand, reg cannot be struct offset
							of << "ida_ua.decode_insn(insn, " << insn.address() << ")\n";
							of << "idc.op_stroff(insn, " << (int)j << ", pps, 0)\n";
							break;
						}
					}
				}
			}
		}
	}
}

const std::string& DartDumper::getQuoteString(dart::Object& obj)
{
	const auto ptr = (intptr_t)obj.ptr();
	auto& txt = quoteStringCache[ptr];
	// because string is always quotes, empty string means inserting a new one
	if (txt.empty()) {
		txt = Util::UnescapeWithQuote(obj.ToCString());
	}
	return txt;
}

static std::string toLower(std::string text)
{
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return std::tolower(ch); });
	return text;
}

static std::string casePattern(const std::string& text)
{
	std::string pattern;
	for (unsigned char ch : text) {
		if (std::isupper(ch))
			pattern.push_back('U');
		else if (std::islower(ch))
			pattern.push_back('l');
	}
	return pattern;
}

namespace {

// Forward a compile-time constant from where it is loaded into a register to where
// that register is read, so a use site shows the value instead of a bare register
// name. Keyed by A64::Register's integer value; reset per function.
using RegConstMap = std::unordered_map<int, std::string>;

// Only genuine compile-time constants are forwarded. A runtime value (parameter,
// computed expression, instance) is left as its register name and is never shown as
// if it were fixed.
bool IsForwardableConstant(VarValue* value)
{
	if (value == nullptr || !value->HasValue())
		return false;
	switch (value->RawTypeId()) {
	case dart::kStringCid:
	case dart::kBoolCid:
	case dart::kNullCid:
	case dart::kIntegerCid:
	case dart::kDoubleCid:
	case dart::kTypeCid:
		return true;
	default:
		return false;
	}
}

void AppendKnownValue(const RegConstMap& regConst, A64::Register reg, std::string& hint)
{
	if (!reg.IsSet())
		return;
	const auto it = regConst.find((int)reg);
	if (it == regConst.end())
		return;
	if (!hint.empty())
		hint += ", ";
	hint += std::format("{} = {}", reg.Name(), it->second);
}

void Forget(RegConstMap& regConst, A64::Register reg)
{
	if (reg.IsSet())
		regConst.erase((int)reg);
}

// Advance the register-constant tracking by one instruction and return the value
// hint for a use that reads a tracked register (empty otherwise). A read is resolved
// against the state before this instruction, so an instruction that both reads and
// writes a register shows the incoming value.
std::string TrackAndHint(ILInstr* il, RegConstMap& regConst)
{
	std::string hint;

	const auto loaded = il->GetRegisterLoad();
	if (loaded.reg.IsSet()) {
		Forget(regConst, loaded.reg);
		if (IsForwardableConstant(loaded.value))
			regConst[(int)loaded.reg] = loaded.value->ToString();
		return hint;
	}

	if (il->Kind() == ILInstr::MoveReg) {
		auto* ins = static_cast<MoveRegInstr*>(il);
		const auto it = regConst.find((int)ins->srcReg);
		if (it != regConst.end())
			regConst[(int)ins->dstReg] = it->second;
		else
			Forget(regConst, ins->dstReg);
		return hint;
	}

	const auto effect = il->ForwardingEffect();
	AppendKnownValue(regConst, effect.read, hint);
	if (effect.clobbersAll)
		regConst.clear();
	else {
		Forget(regConst, effect.written);
		Forget(regConst, effect.clobbered);
	}

	return hint.empty() ? hint : "  ; " + hint;
}

struct FpMemOp {
	bool isLoad;
	int reg;
	int offset;
};

// Read a frame load or store out of a disassembly line: "ldur x1, [fp, #-0x20]" or
// "stur w0, [fp, #-8]". The register number ignores the x/w width, and the offset is
// signed. Anything whose base is not the frame pointer, or that is not a plain
// load/store, returns nothing.
static std::optional<FpMemOp> parseFpMemOp(const char* asmLine)
{
	std::string text(asmLine);
	const auto firstSpace = text.find(' ');
	if (firstSpace == std::string::npos)
		return std::nullopt;
	const auto mnem = text.substr(0, firstSpace);
	bool isLoad;
	if (mnem == "ldr" || mnem == "ldur")
		isLoad = true;
	else if (mnem == "str" || mnem == "stur")
		isLoad = false;
	else
		return std::nullopt;

	auto i = text.find_first_not_of(' ', firstSpace);
	if (i == std::string::npos || (text[i] != 'x' && text[i] != 'w'))
		return std::nullopt;
	++i;
	int reg = 0;
	bool hasReg = false;
	while (i < text.size() && std::isdigit((unsigned char)text[i])) {
		reg = reg * 10 + (text[i] - '0');
		++i;
		hasReg = true;
	}
	if (!hasReg)
		return std::nullopt;

	const auto lbracket = text.find('[', i);
	if (lbracket == std::string::npos)
		return std::nullopt;
	const auto base = lbracket + 1;
	if (text.compare(base, 3, "fp,") != 0 && text.compare(base, 3, "fp]") != 0)
		return std::nullopt;

	const auto close = text.find(']', lbracket);
	const auto hash = text.find('#', lbracket);
	if (hash == std::string::npos || close == std::string::npos || hash > close)
		return FpMemOp{ isLoad, reg, 0 };
	return FpMemOp{ isLoad, reg, (int)std::strtol(text.c_str() + hash + 1, nullptr, 0) };
}

// Fold an AllocateArray + its element stores back into the literal it builds, keyed by
// the call address of what consumes the array: a _StringBase::_interpolate call for a
// string interpolation 'a${v1}b', a Map._fromLiteral call for a map literal {'a': v1},
// or the AllocateArray itself for a list literal ['a', v1, 'b']. A string element keeps
// its text; an int, bool, double or null element, or a const list, map or set, keeps its Dart literal in a list or map;
// a literal folded here that is stored as an element is shown in place, inside ${} in an interpolation;
// another runtime element is vN in a list or map. An interpolation shows every other element
// that isn't a string as ${vN}. The vN of a literal shown inside another are numbered on from those before it.
//
// A constant is tracked per register and dropped when another value overwrites that
// register, so a register reused after its load is not read as the constant it no longer
// holds. Arrays being built form a stack, as a literal's element can itself be a literal,
// and a consumer takes the innermost. A store is to the array the SSA shows its register holds,
// as it does after the array was spilled around the call that computes an element;
// without that, a store is to the innermost array when its register is the one that array's
// first element store writes. Stores are collected, both the array-element stores and
// the field stores at an element offset that the element naming did not recognise as array accesses.
// A literal is emitted only when the captured count matches the allocated length,
// so a literal with an element written twice, or stored through a register neither rule
// ties to the array, is left out rather than shown truncated or doubled.
// A complete array is a list literal when it is stored as an element,
// when any direct call but a consumer follows it, or when the function ends.
// A list literal also needs at least one element that isn't a runtime value, so an array of only runtime values
// is not labelled with a row of placeholders.
static std::unordered_map<uint64_t, std::string> reconstructArrayLiterals(const std::vector<std::unique_ptr<ILInstr>>& il_insns, const std::vector<AsmText>& asmTexts, bool isRecovered, const SsaReachingDefs& reaching)
{
	auto escape = [](const std::string& s) {
		std::string out;
		for (char c : s) {
			if (c == '\n') { out += "\\n"; continue; }
			if (c == '\\' || c == '\'' || c == '$') out += '\\';
			out += c;
		}
		return out;
	};

	const int64_t arrDataOffset = dart::Array::data_offset() - dart::kHeapObjectTag;
	const int elemStride = dart::kCompressedWordSize;
	const int arrLengthReg = (int)A64::Register{ dart::Register::R2 };

	std::unordered_map<uint64_t, std::string> result;
	std::unordered_map<int, std::string> regStr;
	std::unordered_map<int, std::string> regConst;
	int64_t pendingLenSmi = -1;

	// A literal's text, in which each placeholder is numbered where the literal is shown,
	// so a literal shown inside another numbers its runtime elements on from those before it.
	// A placeholder's text is the name of what it holds, when that is known, and it takes up a number either way.
	struct Segment {
		std::string text;
		bool isPlaceholder = false;
	};
	using Literal = std::vector<Segment>;
	const auto render = [](const Literal& literal) {
		std::string out;
		int placeholdersSeen = 0;
		for (const auto& segment : literal) {
			if (!segment.isPlaceholder) {
				out += segment.text;
				continue;
			}
			const int position = ++placeholdersSeen;
			out += !segment.text.empty() ? segment.text : "v" + std::to_string(position);
		}
		return out;
	};

	struct ArrayBeingBuilt {
		uint64_t allocAddr;
		int arrLen;
		// The value AllocateArray defines in r0, or null where the SSA was declined.
		const SsaValue* arrayValue;
		int arrReg = -1;
		bool dirty = false;
		std::map<int, std::string> elems;
		std::set<int> stringIdx;
		std::set<int> runtimeIdx;
		std::map<int, Literal> literalElems;
		std::map<int, std::string> runtimeNames;
	};
	std::vector<ArrayBeingBuilt> arraysBeingBuilt;
	// Each literal folded so far, by the value that holds it.
	std::unordered_map<const SsaValue*, Literal> literalOfValue;
	const auto valueUsedAt = [&](uint64_t addr, int reg) -> const SsaValue* {
		const auto it = reaching.useOf.find({ addr, reg });
		return it != reaching.useOf.end() ? it->second : nullptr;
	};
	const auto valueDefinedAt = [&](uint64_t addr, int reg) -> const SsaValue* {
		const auto it = reaching.defOf.find({ addr, reg });
		return it != reaching.defOf.end() ? it->second : nullptr;
	};

	// Name a runtime slot after the parameter it provably holds. SetupParameters records
	// where each parameter is spilled. A recovered function's parameter names are not
	// reliable, so its parameters fall back to argN.
	std::unordered_map<int, std::string> slotLabel;
	std::map<int, std::vector<uint64_t>> slotStoreAddrs;
	for (const auto& at : asmTexts)
		if (const auto op = parseFpMemOp(at.text); op && !op->isLoad)
			slotStoreAddrs[op->offset].push_back(at.addr);
	for (const auto& ilp : il_insns) {
		if (ilp->Kind() != ILInstr::SetupParameters)
			continue;
		auto* params = static_cast<SetupParametersInstr*>(ilp.get())->params;
		for (int i = 0; i < params->NumParam(); i++) {
			const auto& param = (*params)[i];
			if (param.localOffset == 0)
				continue;
			slotLabel[param.localOffset] = (!isRecovered && !param.name.empty() && param.name != "_")
				? param.name
				: params->ArgName(i);
		}
		break;
	}

	// A runtime element is named only when the instruction right before its store reloaded
	// the stored register straight from a parameter's frame slot: with nothing in between,
	// the register still holds whatever that slot holds. The slot still holds the parameter
	// as long as nothing has overwritten it since the prologue spilled it, so the spill
	// must be the only store to it that precedes the reload.
	auto nameRuntimeElement = [&](uint64_t storeAddr, int valReg) -> std::string {
		if (slotLabel.empty())
			return {};
		const auto after = std::lower_bound(asmTexts.begin(), asmTexts.end(), storeAddr,
			[](const AsmText& at, uint64_t addr) { return at.addr < addr; });
		if (after == asmTexts.begin())
			return {};
		const auto& reload = *(after - 1);
		const auto op = parseFpMemOp(reload.text);
		if (!op || !op->isLoad || op->reg != valReg)
			return {};
		const auto label = slotLabel.find(op->offset);
		const auto stores = slotStoreAddrs.find(op->offset);
		if (label == slotLabel.end() || stores == slotStoreAddrs.end())
			return {};
		const auto priorStores = std::lower_bound(stores->second.begin(), stores->second.end(), reload.addr) - stores->second.begin();
		return priorStores == 1 ? label->second : std::string();
	};

	// Split each element into a literal folded here, a string constant (kept raw for interpolation),
	// another compile-time constant (an int, bool, double or null, kept as its Dart literal), or
	// a runtime value.
	auto record = [&](ArrayBeingBuilt& array, int idx, int valReg, uint64_t storeAddr) {
		if (idx < 0 || (array.arrLen >= 0 && idx >= array.arrLen) || array.elems.contains(idx)) {
			array.dirty = true;
			return;
		}
		const auto* value = valueUsedAt(storeAddr, valReg);
		if (const auto it = value != nullptr ? literalOfValue.find(value) : literalOfValue.end(); it != literalOfValue.end()) {
			array.elems[idx] = std::string();
			array.literalElems[idx] = it->second;
		}
		else if (const auto it = regStr.find(valReg); it != regStr.end()) {
			array.elems[idx] = it->second;
			array.stringIdx.insert(idx);
		}
		else if (const auto it = regConst.find(valReg); it != regConst.end())
			array.elems[idx] = it->second;
		else {
			array.elems[idx] = std::string();
			array.runtimeIdx.insert(idx);
			if (auto name = nameRuntimeElement(storeAddr, valReg); !name.empty())
				array.runtimeNames[idx] = std::move(name);
		}
	};

	auto isComplete = [&](const ArrayBeingBuilt& array) {
		return !array.dirty && array.arrLen > 0 && (int)array.elems.size() == array.arrLen;
	};
	auto allRuntime = [&](const ArrayBeingBuilt& array) { return array.runtimeIdx.size() == array.elems.size(); };
	// Appends element idx of array as a list or map shows it, or inside an interpolation,
	// where every element but a string is a ${} and a string keeps its text.
	auto appendElement = [&](Literal& to, const ArrayBeingBuilt& array, int idx, bool inInterpolation) {
		const bool isString = array.stringIdx.contains(idx);
		const auto nested = array.literalElems.find(idx);
		const bool isPlaceholder = array.runtimeIdx.contains(idx) || (inInterpolation && !isString && nested == array.literalElems.end());
		if (inInterpolation && !isString)
			to.push_back({ "${" });
		if (nested != array.literalElems.end())
			to.insert(to.end(), nested->second.begin(), nested->second.end());
		else if (isPlaceholder) {
			const auto name = array.runtimeNames.find(idx);
			to.push_back({ name != array.runtimeNames.end() ? name->second : std::string(), true });
		}
		else
			to.push_back({ isString && !inInterpolation ? "'" + array.elems.at(idx) + "'" : array.elems.at(idx) });
		if (inInterpolation && !isString)
			to.push_back({ "}" });
	};
	// Shows literal at addr, and, when value holds it, keeps it to show in place where value is stored as an element.
	auto fold = [&](uint64_t addr, const SsaValue* value, Literal literal) {
		result[addr] = render(literal);
		if (value != nullptr)
			literalOfValue[value] = std::move(literal);
	};

	auto emitListLiteral = [&](const ArrayBeingBuilt& array) {
		if (!isComplete(array) || allRuntime(array))
			return;
		Literal literal{ { "[" } };
		for (const int idx : array.elems | std::views::keys) {
			if (idx != array.elems.begin()->first)
				literal.push_back({ ", " });
			appendElement(literal, array, idx, false);
		}
		literal.push_back({ "]" });
		fold(array.allocAddr, array.arrayValue, std::move(literal));
	};
	// Takes the complete array that the store at storeAddr stores as an element of another off the stack,
	// folding it as a list literal unless all its elements are runtime values.
	auto foldStoredArray = [&](uint64_t storeAddr, int valReg) {
		const auto* value = valueUsedAt(storeAddr, valReg);
		const auto stored = std::ranges::find_if(arraysBeingBuilt, [&](const ArrayBeingBuilt& array) { return value != nullptr && array.arrayValue == value; });
		if (stored != arraysBeingBuilt.end() && isComplete(*stored)) {
			emitListLiteral(*stored);
			arraysBeingBuilt.erase(stored);
		}
	};
	// Returns the array that a store through reg writes to: the one the SSA shows reg holds,
	// or otherwise the innermost one when reg is its array register,
	// which the first store to it that the SSA doesn't tie to an array sets. A store to neither marks the innermost array as dirty.
	auto storeTarget = [&](uint64_t storeAddr, int reg) -> ArrayBeingBuilt* {
		if (arraysBeingBuilt.empty())
			return nullptr;
		const auto* target = valueUsedAt(storeAddr, reg);
		for (auto& array : arraysBeingBuilt | std::views::reverse)
			if (target != nullptr && array.arrayValue == target)
				return &array;
		ArrayBeingBuilt& innermost = arraysBeingBuilt.back();
		if (innermost.arrReg == -1)
			innermost.arrReg = reg;
		if (reg == innermost.arrReg)
			return &innermost;
		innermost.dirty = true;
		return nullptr;
	};

	for (const auto& ilp : il_insns) {
		ILInstr* il = ilp.get();
		const auto kind = il->Kind();

		if (!arraysBeingBuilt.empty()) {
			if (kind == ILInstr::StoreArrayElement) {
				auto* sa = static_cast<StoreArrayElementInstr*>(il);
				foldStoredArray(sa->Start(), (int)sa->valReg);
				if (ArrayBeingBuilt* array = storeTarget(sa->Start(), (int)sa->arrReg)) {
					if (sa->idx.kind == VarStorage::SmallImm)
						record(*array, sa->idx.offset, (int)sa->valReg, sa->Start());
					else
						array->dirty = true;
				}
			}
			else if (kind == ILInstr::StoreField) {
				auto* sf = static_cast<StoreFieldInstr*>(il);
				const auto* object = valueUsedAt(sf->Start(), (int)sf->objReg);
				const bool toArray = std::ranges::any_of(arraysBeingBuilt, [&](const ArrayBeingBuilt& array) { return object != nullptr && array.arrayValue == object; })
					|| (arraysBeingBuilt.back().arrReg != -1 && (int)sf->objReg == arraysBeingBuilt.back().arrReg);
				if (toArray && sf->offset >= arrDataOffset && (sf->offset - arrDataOffset) % elemStride == 0) {
					foldStoredArray(sf->Start(), (int)sf->valReg);
					if (ArrayBeingBuilt* array = storeTarget(sf->Start(), (int)sf->objReg))
						record(*array, (int)((sf->offset - arrDataOffset) / elemStride), (int)sf->valReg, sf->Start());
				}
			}
		}

		if (kind == ILInstr::Call) {
			auto* fn = static_cast<CallInstr*>(il)->GetFunction();
			const auto name = fn != nullptr ? fn->Name() : std::string();
			if (name == "AllocateArray") {
				if (!arraysBeingBuilt.empty() && isComplete(arraysBeingBuilt.back())) {
					emitListLiteral(arraysBeingBuilt.back());
					arraysBeingBuilt.pop_back();
				}
				// AllocateArray takes the element count in R2 as a tagged Smi.
				const bool lengthKnown = pendingLenSmi > 0 && (pendingLenSmi & ((int64_t{ 1 } << dart::kSmiTagSize) - 1)) == 0;
				arraysBeingBuilt.push_back(ArrayBeingBuilt{ il->Start(), lengthKnown ? (int)(pendingLenSmi >> dart::kSmiTagSize) : -1, valueDefinedAt(il->Start(), 0) });
				pendingLenSmi = -1;
				regStr.clear();
				regConst.clear();
				continue;
			}
			if (name == "_interpolate") {
				if (!arraysBeingBuilt.empty() && isComplete(arraysBeingBuilt.back())) {
					const ArrayBeingBuilt& array = arraysBeingBuilt.back();
					Literal literal{ { "'" } };
					for (const int idx : array.elems | std::views::keys)
						appendElement(literal, array, idx, true);
					literal.push_back({ "'" });
					fold(il->Start(), valueDefinedAt(il->Start(), 0), std::move(literal));
				}
				if (!arraysBeingBuilt.empty())
					arraysBeingBuilt.pop_back();
				regStr.clear();
				regConst.clear();
				continue;
			}
			// A map literal passes the array of alternating key, value elements to this.
			if (name == "Map._fromLiteral") {
				if (!arraysBeingBuilt.empty() && isComplete(arraysBeingBuilt.back()) && arraysBeingBuilt.back().arrLen % 2 == 0 && !allRuntime(arraysBeingBuilt.back())) {
					const ArrayBeingBuilt& array = arraysBeingBuilt.back();
					Literal literal{ { "{" } };
					for (int i = 0; i < array.arrLen; i += 2) {
						if (i != 0)
							literal.push_back({ ", " });
						appendElement(literal, array, i, false);
						literal.push_back({ ": " });
						appendElement(literal, array, i + 1, false);
					}
					literal.push_back({ "}" });
					fold(il->Start(), valueDefinedAt(il->Start(), 0), std::move(literal));
				}
				if (!arraysBeingBuilt.empty())
					arraysBeingBuilt.pop_back();
				regStr.clear();
				regConst.clear();
				continue;
			}
			if (!arraysBeingBuilt.empty() && isComplete(arraysBeingBuilt.back())) {
				emitListLiteral(arraysBeingBuilt.back());
				arraysBeingBuilt.pop_back();
			}
		}

		const auto loaded = il->GetRegisterLoad();
		if (loaded.reg.IsSet()) {
			const int reg = (int)loaded.reg;
			regStr.erase(reg);
			regConst.erase(reg);
			const auto cid = loaded.value != nullptr ? loaded.value->RawTypeId() : dart::kIllegalCid;
			if (cid == dart::kStringCid)
				regStr[reg] = escape(reinterpret_cast<VarString*>(loaded.value)->str);
			else if (cid == dart::kNullCid)
				regConst[reg] = "null";
			else if (cid == dart::kBoolCid || cid == dart::kIntegerCid)
				regConst[reg] = loaded.value->ToString();
			else if (cid == VarValue::DartConstant)
				regConst[reg] = loaded.value->ToString();
			else if (cid == dart::kDoubleCid) {
				auto text = std::format("{}", reinterpret_cast<VarDouble*>(loaded.value)->val);
				if (text.find_first_of(".eE") == std::string::npos && !text.empty() && text.back() >= '0' && text.back() <= '9')
					text += ".0";
				regConst[reg] = text;
			}
			if (reg == arrLengthReg)
				pendingLenSmi = cid == dart::kIntegerCid ? reinterpret_cast<VarInteger*>(loaded.value)->val : -1;
			continue;
		}
		if (kind == ILInstr::MoveReg) {
			auto* mv = static_cast<MoveRegInstr*>(il);
			const int src = (int)mv->srcReg, dst = (int)mv->dstReg;
			if (const auto it = regStr.find(src); it != regStr.end()) regStr[dst] = it->second; else regStr.erase(dst);
			if (const auto it = regConst.find(src); it != regConst.end()) regConst[dst] = it->second; else regConst.erase(dst);
			if (dst == arrLengthReg)
				pendingLenSmi = -1;
			continue;
		}
		const auto effect = il->ForwardingEffect();
		if (effect.clobbersAll) {
			regStr.clear();
			regConst.clear();
		}
		else {
			for (const auto reg : { effect.written, effect.clobbered }) {
				if (!reg.IsSet())
					continue;
				regStr.erase((int)reg);
				regConst.erase((int)reg);
				if ((int)reg == arrLengthReg)
					pendingLenSmi = -1;
			}
		}
	}
	for (const auto& array : arraysBeingBuilt)
		emitListLiteral(array);
	return result;
}

// A function recovered from the instructions table has no name; the string literals it
// loads and the named functions it calls are what is left to recognise it by. A called
// stub names only shared boilerplate and a called recovered function names nothing, so
// neither is listed. A snapshot string or an obfuscated name can hold any byte, so each
// is kept to one printable line.
static std::string recoveredFunctionAnchors(const std::vector<std::unique_ptr<ILInstr>>& il_insns)
{
	auto oneLine = [](const std::string& text) {
		std::string out;
		for (unsigned char ch : text) {
			if (ch == '\\') out += "\\\\";
			else if (ch == '"') out += "\\\"";
			else if (ch == '\n') out += "\\n";
			else if (ch == '\r') out += "\\r";
			else if (ch == '\t') out += "\\t";
			else if (ch >= 0x20) out += (char)ch;
		}
		return out;
	};

	std::vector<std::string> strings;
	std::vector<std::string> calls;
	std::unordered_set<std::string> seenStr;
	std::unordered_set<std::string> seenCall;
	for (const auto& ilp : il_insns) {
		ILInstr* il = ilp.get();
		if (const auto loaded = il->GetRegisterLoad(); loaded.value != nullptr && loaded.value->RawTypeId() == dart::kStringCid) {
			const auto& text = reinterpret_cast<VarString*>(loaded.value)->str;
			if (!text.empty() && text.size() <= 40) {
				auto line = oneLine(text);
				if (strings.size() < 6 && seenStr.insert(line).second)
					strings.push_back(std::move(line));
			}
		}
		else if (il->Kind() == ILInstr::Call) {
			if (auto* fn = static_cast<CallInstr*>(il)->GetFunction(); fn != nullptr && !fn->IsStub() && fn->Name() != "__unknown_function__") {
				auto line = oneLine(fn->FullName());
				if (line.size() <= 60 && calls.size() < 4 && seenCall.insert(line).second)
					calls.push_back(std::move(line));
			}
		}
	}
	if (strings.empty() && calls.empty())
		return {};

	std::string out;
	for (size_t i = 0; i < strings.size(); i++)
		out += (i == 0 ? " \"" : ", \"") + strings[i] + "\"";
	for (size_t i = 0; i < calls.size(); i++)
		out += (i == 0 ? (strings.empty() ? " calls " : "; calls ") : ", ") + calls[i];
	return out;
}

// The bl target of a call to a recovered function (one with no name of its own), or
// nothing otherwise. The target is the callee's entry address.
static std::optional<uint64_t> recoveredCallTarget(ILInstr* il)
{
	if (il->Kind() != ILInstr::Call)
		return std::nullopt;
	auto* call = static_cast<CallInstr*>(il);
	auto* fn = call->GetFunction();
	if (fn == nullptr || fn->Name() != "__unknown_function__")
		return std::nullopt;
	return call->GetCallAddress();
}

// Returns whether a type's printed form is also Dart syntax, such as `Map<String, int>?` but not `(int) => void`.
bool isDartType(const std::string& type)
{
	int depth = 0;
	char previous = 0;
	for (unsigned char ch : type) {
		if (ch == '<')
			depth++;
		else if (ch == '>' && --depth < 0)
			return false;
		else if (ch == ' ' && previous != ',')
			return false;
		else if (!std::isalnum(ch) && !std::strchr("_$?,<> ", ch))
			return false;
		previous = ch;
	}
	return depth == 0 && Util::IsDartIdentifier(type.substr(0, type.find_first_of("<?")));
}

// Dart code, and the classes of the types it was written from.
struct DartCode {
	std::string text;
	std::set<const DartClass*> namedClasses;
};

// Returns a type in Dart's syntax for code with scope, or nothing when ToDartSyntax returns nothing for it.
std::optional<DartCode> dartType(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope)
{
	const auto* abstractType = typeDb.FindOrAdd(type);
	const auto text = abstractType->ToDartSyntax(scope);
	if (!text)
		return std::nullopt;
	return DartCode{ *text, abstractType->NamedClasses() };
}

// Returns a type the way dart/ writes it in code with scope: in Dart's syntax, or `dynamic` when ToDartSyntax returns nothing for it.
// Code that can go in any class has an empty scope.
DartCode dartTypeOrDynamic(dart::AbstractTypePtr type, DartTypeDb& typeDb, const DartTypeScope& scope)
{
	return dartType(type, typeDb, scope).value_or(DartCode{ "dynamic" });
}

// Returns Dart code of text, which was formatted from parts, and the classes of those parts.
DartCode dartCodeOf(std::string text, std::initializer_list<DartCode> parts)
{
	DartCode code{ std::move(text) };
	for (auto part : parts)
		code.namedClasses.merge(part.namedClasses);
	return code;
}

// Returns whether any class in a type is private, such as dart:core's `_RegExp`, which can't be named outside its library.
bool hasPrivateName(const std::string& type)
{
	static const std::regex privateName(R"((^|[^\w$])_)");
	return std::regex_search(type, privateName);
}

// Returns the function itself, or its tear-off when the app lost the function's type,
// which an AOT app keeps for every closure, like `Frame Function(String)` for qlango's `Frame.parseVM`.
dart::FunctionPtr functionWithType(const dart::Function& func)
{
	return func.signature() == dart::FunctionType::null() && func.HasImplicitClosureFunction() ? func.ImplicitClosureFunction() : func.ptr();
}

// Returns the Dart type of what produced a returned value, such as `String` for a string literal,
// or nothing when that doesn't show a type.
std::optional<DartCode> returnedValueType(const ReturnedValue& returned, DartTypeDb& typeDb)
{
	switch (returned.kind) {
	case ReturnedValue::Constant:
		if (returned.constant == nullptr)
			return std::nullopt;
		switch (returned.constant->RawTypeId()) {
		case dart::kNullCid: return DartCode{ "Null" };
		case dart::kBoolCid: return DartCode{ "bool" };
		case dart::kIntegerCid: return DartCode{ "int" };
		case dart::kDoubleCid: return DartCode{ "double" };
		case dart::kStringCid: return DartCode{ "String" };
		}
		return std::nullopt;
	case ReturnedValue::BoxedOrTaggedInt:
		return DartCode{ "int" };
	case ReturnedValue::CallResult: {
		if (returned.callee == nullptr || returned.callee->IsStub())
			return std::nullopt;
		auto* callee = returned.callee->AsFunction();
		if (callee->Ptr() == dart::Function::null())
			return std::nullopt;
		const auto& sig = dart::FunctionType::Handle(dart::Function::Handle(functionWithType(dart::Function::Handle(callee->Ptr()))).signature());
		if (sig.IsNull())
			return std::nullopt;
		// A type parameter in the callee's return type stands for a type argument of the object it is called on or of the call,
		// which the caller's code can't name.
		const auto type = dartTypeOrDynamic(sig.result_type(), typeDb, DartTypeScope{});
		return type.text == "dynamic" || hasPrivateName(type.text) ? std::nullopt : std::optional<DartCode>(type);
	}
	case ReturnedValue::Unknown:
		break;
	}
	return std::nullopt;
}

// Returns whether d0 rather than r0 was written last on some path to the return at retAddr.
bool d0WrittenLast(const FunctionCfg& cfg, const std::vector<AsmText>& asmTexts, uint64_t retAddr)
{
	static const std::regex writesD0(R"(^(?!st|fcmp)\w+ +[dsvq]0\b)");
	static const std::regex writesR0(R"(^((?!st|cmp|cmn|ccm|tst|cb|tb)\w+ +[xw]0\b|bl |blr ))");
	const auto& blocks = cfg.Blocks();
	const auto blockEnd = [&](int block) { return block + 1 < (int)blocks.size() ? blocks[block + 1].startAddr : UINT64_MAX; };
	std::set<int> visited;
	const std::function<bool(int, uint64_t)> lastWriteIsD0 = [&](int block, uint64_t before) {
		for (auto it = std::lower_bound(asmTexts.begin(), asmTexts.end(), before, [](const AsmText& text, uint64_t addr) { return text.addr < addr; });
			it != asmTexts.begin() && std::prev(it)->addr >= blocks[block].startAddr; --it) {
			if (std::regex_search(std::prev(it)->text, writesD0))
				return true;
			if (std::regex_search(std::prev(it)->text, writesR0))
				return false;
		}
		if (!visited.insert(block).second)
			return false;
		return std::ranges::any_of(blocks[block].preds, [&](int pred) { return lastWriteIsD0(pred, blockEnd(pred)); });
	};
	const auto after = std::upper_bound(blocks.begin(), blocks.end(), retAddr, [](uint64_t addr, const CfgBlock& block) { return addr < block.startAddr; });
	return after != blocks.begin() && lastWriteIsD0((int)(after - blocks.begin()) - 1, retAddr);
}

// Returns the Dart type a function returns, read from what produces the value at each of its returns.
// A null among the values makes the type nullable.
// Returns nothing when a returned value shows no type, or the values show more than one,
// or only null, or when the function has no return.
// Also nothing for a function with a jump to another function, whose result it returns without a return of its own.
// Nor for an async or generator function, whose returns hand values to its suspension instead of its caller:
// such a function calls one of the Init stubs that set up its suspension.
// Nor when d0 was written after r0 on the way to a return: a function that returns an unboxed double returns it in d0,
// so r0 then holds something else. Such a write may also just be scratch work after r0 got the value.
std::optional<DartCode> inferredReturnType(const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	const std::vector<AsmText>& asmTexts, const FunctionCfg& cfg, const SsaReachingDefs& reaching, FnParams& params, DartTypeDb& typeDb)
{
	static const std::set<std::string> suspensionInits{ "InitAsync", "InitAsyncStar", "InitSyncStar" };
	std::set<uint64_t> callAddrs;
	for (const auto& il : il_insns) {
		if (il->Kind() != ILInstr::Call)
			continue;
		auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
		if (callee != nullptr && callee->IsStub() && suspensionInits.contains(callee->Name()))
			return std::nullopt;
		callAddrs.insert(il->Start());
	}
	for (const auto& asmText : asmTexts)
		if (callAddrs.contains(asmText.addr) && std::string_view(asmText.text).starts_with("b "))
			return std::nullopt;

	std::map<std::string, std::set<const DartClass*>> classesOfType;
	bool returnsNull = false;
	for (const auto& il : il_insns) {
		if (il->Kind() != ILInstr::Return)
			continue;
		if (d0WrittenLast(cfg, asmTexts, il->Start()))
			return std::nullopt;
		const auto returnValue = reaching.returnOf.find(il->Start());
		if (returnValue == reaching.returnOf.end())
			return std::nullopt;
		for (const auto& returned : ReturnedValues(il_insns, reaching, params, returnValue->second)) {
			auto type = returnedValueType(returned, typeDb);
			if (!type)
				return std::nullopt;
			if (type->text == "Null")
				returnsNull = true;
			else
				classesOfType[type->text].merge(type->namedClasses);
		}
	}
	if (classesOfType.size() != 1)
		return std::nullopt;
	const auto& [type, classes] = *classesOfType.begin();
	return DartCode{ returnsNull && !type.ends_with('?') && type != "void" ? type + "?" : type, classes };
}

std::optional<std::string> dartOperator(const std::string& name)
{
	static const std::set<std::string> operators{ "==", "[]", "[]=", "+", "-", "*", "/", "%", "~/",
		"<", ">", "<=", ">=", "<<", ">>", ">>>", "&", "|", "^", "~" };
	if (name == "unary-")
		return "-";
	if (operators.contains(name))
		return name;
	return std::nullopt;
}

// The two parts of an extension member's name, such as `FavoriteDevicesExt` and `findDevice`.
struct ExtensionMember {
	std::string extension;
	std::string name;
};

// Returns the parts of an extension member's name, like LocalSend's `FavoriteDevicesExt.findDevice`,
// or nothing when the name has no extension, as in obfuscated apps.
// An extension without a name, which the compiler calls `_extension#0`, `_extension#1` and so on, is named `_Extension0`, `_Extension1`.
std::optional<ExtensionMember> extensionMember(const std::string& name)
{
	const auto dot = name.find('.');
	if (dot == std::string::npos)
		return std::nullopt;
	static const std::regex unnamed(R"(_extension#(\d+))");
	std::smatch match;
	auto extension = name.substr(0, dot);
	if (std::regex_match(extension, match, unnamed))
		extension = "_Extension" + match[1].str();
	return ExtensionMember{ extension, name.substr(dot + 1) };
}

// Returns whether a function is an extension type's constructor,
// which the compiler names like `JStaticMethodId|constructor#_`, or `_AxisSize|constructor#` without a name of its own.
bool isExtensionTypeConstructor(const dart::Function& func)
{
	return func.is_extension_type_member() && std::string(dart::String::Handle(func.name()).ToCString()).find("|constructor#") != std::string::npos;
}

// Returns whether a function is named after its class, like OOCL's `Zxb` or `Zxb.jNf`, which only a constructor is.
bool isNamedAfterItsClass(const DartFunction& dartFn)
{
	const auto& name = dartFn.Name();
	const auto& className = dartFn.Class().Name();
	return name == className || name.starts_with(className + ".");
}

// Returns whether the first line that dartSignature writes for a function can declare type parameters:
// that of a closure, or of a regular function or its tear-off,
// other than an extension type's constructor, an operator or a constructor's tear-off, which is written as a factory.
// The compiler gives a member of a generic extension or extension type the extension's type parameters as its own,
// so the jni package's operator `[]` of the extension type `JArray<E>` has an `E` that its Dart can't declare.
bool canDeclareTypeParameters(const DartFunction& dartFn)
{
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	if (func.kind() == dart::UntaggedFunction::kClosureFunction)
		return true;
	if (func.kind() == dart::UntaggedFunction::kImplicitClosureFunction)
		return !isNamedAfterItsClass(dartFn);
	if (func.kind() != dart::UntaggedFunction::kRegularFunction || isExtensionTypeConstructor(func))
		return false;
	const auto member = func.is_extension_member() || func.is_extension_type_member() ? extensionMember(dartFn.Name()) : std::nullopt;
	return !dartOperator(member ? member->name : dartFn.Name());
}

// Returns the parameter list of a function whose parameters the compiled app lost,
// naming the ones its decompiled body uses, such as `/* unknown parameters, including arg0 */`.
std::string unknownParameters(const std::optional<DecompiledBody>& decompiledBody)
{
	std::set<std::string> used;
	static const std::regex param(R"(\barg\d+\b)");
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			for (std::sregex_iterator it(statement.begin(), statement.end(), param), end; it != end; ++it)
				used.insert(it->str());
	if (used.empty())
		return "/* unknown parameters */";
	std::string names;
	for (const auto& name : used)
		names += (names.empty() ? "" : ", ") + name;
	return std::format("/* unknown parameters, including {} */", names);
}

// Returns the first line of a function's Dart source,
// such as `int area(int arg0, int arg1)` for the test app's area function.
// A return type the compiled app lost is inferredType, the type the function's code shows it returns, when it shows one.
// Other types the app lost, and types that ToDartSyntax returns nothing for, such as type parameters the code can't name, become `dynamic`.
// The first line of a generic function declares its type parameters when canDeclareTypeParameters says it can,
// like `static Iterable<R> mapIndexed<E, R>(List<E> arg0, R Function(int, E) arg1)` for package:collection's mapIndexed.
// When the app lost all of a function's types, and its tear-off doesn't have them either, its parameters are marked unknown,
// except for setters and operators, whose number of parameters Dart fixes.
// A function without a Function object is named after its address, like `fn_0x451e94`.
// A closure's first line is that of a local function, named after its address when the closure is anonymous, like LocalSend's `closure_0xb79f78`.
// A field initializer's first line declares its field, with a value that a function called in place computes,
// like LocalSend's `late final StateProvider<bool> sleepProvider = (()`.
// Returns nothing for code without Dart source of its own, such as tear-offs, field accessors and the compiler's dispatchers,
// with the exception of a function that only exists as its tear-off, whose first line is that function's,
// and a constructor's that of a factory, like OOCL's `factory Zxb()`.
// An extension or extension type member is the static function the compiler makes of it,
// so an instance getter such as LocalSend's `IterableDoubleExtension.sum` is a static method of its extension,
// and the type parameters of a generic extension are among those of the method, like `E` of mapIndexed's `ListExtensions<E>`.
// For now, it returns nothing for names that aren't Dart, for extension members whose names lost their extension, as in obfuscated apps,
// and for a function declaring type parameters with a bound that ToDartSyntax returns nothing for.
std::optional<DartCode> dartSignature(const DartFunction& dartFn, bool onlyExistsAsTearOff,
	const std::optional<DecompiledBody>& decompiledBody, const std::optional<DartCode>& inferredType, DartTypeDb& typeDb)
{
	DartCode returnType = inferredType.value_or(DartCode{ "dynamic" });
	if (dartFn.Ptr() == dart::Function::null())
		return dartCodeOf(std::format("{} fn_{:#x}({})", returnType.text, dartFn.Address(), unknownParameters(decompiledBody)), { returnType });
	auto zone = dart::Thread::Current()->zone();
	const auto& func = dart::Function::Handle(zone, dartFn.Ptr());
	const auto kind = func.kind();
	const bool hasSource = kind == dart::UntaggedFunction::kRegularFunction || kind == dart::UntaggedFunction::kGetterFunction
		|| kind == dart::UntaggedFunction::kSetterFunction || kind == dart::UntaggedFunction::kConstructor
		|| kind == dart::UntaggedFunction::kClosureFunction || kind == dart::UntaggedFunction::kFieldInitializer;
	if (!(hasSource || onlyExistsAsTearOff))
		return std::nullopt;
	// A closure is written with its parent function, and one without a known parent inside every function creating it,
	// which can be of any class.
	const DartFunction* outermost = &dartFn;
	while (outermost->ParentFunction() != nullptr)
		outermost = outermost->ParentFunction();
	const bool isWrittenInCreators = dart::Function::Handle(zone, outermost->Ptr()).kind() == dart::UntaggedFunction::kClosureFunction;
	const auto member = func.is_extension_member() || func.is_extension_type_member() ? extensionMember(dartFn.Name()) : std::nullopt;
	if (func.is_extension_member() && !member)
		return std::nullopt;
	DartTypeScope scope{ isWrittenInCreators ? nullptr : &dartFn.Class() };
	// The type parameters that the function and the functions it is written in declare,
	// and those of a constructor's tear-off, which are its class's.
	for (const DartFunction* fn = &dartFn; fn != nullptr; fn = fn->ParentFunction()) {
		const bool isConstructorTearOff = dart::Function::Handle(zone, fn->Ptr()).kind() == dart::UntaggedFunction::kImplicitClosureFunction
			&& isNamedAfterItsClass(*fn);
		if (!canDeclareTypeParameters(*fn) && !isConstructorTearOff)
			continue;
		const auto& fnSig = dart::FunctionType::Handle(zone, dart::Function::Handle(zone, functionWithType(dart::Function::Handle(zone, fn->Ptr()))).signature());
		if (fnSig.IsNull() || fnSig.NumTypeParameters() == 0)
			continue;
		const auto& typeParams = dart::TypeParameters::Handle(zone, fnSig.type_parameters());
		const intptr_t base = fnSig.NumParentTypeArguments();
		scope.functionTypeParams.resize(std::max<size_t>(scope.functionTypeParams.size(), base + typeParams.Length()));
		for (intptr_t i = 0; i < typeParams.Length(); i++)
			scope.functionTypeParams[base + i] = dart::String::Handle(zone, typeParams.NameAt(i)).ToCString();
	}

	const auto& signatureFunc = dart::Function::Handle(zone, functionWithType(func));
	const auto& sig = dart::FunctionType::Handle(zone, signatureFunc.signature());
	DartCode typeParamList;
	if (canDeclareTypeParameters(dartFn) && !sig.IsNull() && sig.NumTypeParameters() > 0) {
		const auto& typeParams = dart::TypeParameters::Handle(zone, sig.type_parameters());
		for (intptr_t i = 0; i < typeParams.Length(); i++) {
			auto bound = dartType(typeParams.BoundAt(i), typeDb, scope);
			if (!bound)
				return std::nullopt;
			typeParamList.text += std::format("{}{}{}", i == 0 ? "<" : ", ", dart::String::Handle(zone, typeParams.NameAt(i)).ToCString(),
				bound->text == "Object?" ? "" : " extends " + bound->text);
			typeParamList.namedClasses.merge(bound->namedClasses);
		}
		typeParamList.text += ">";
	}
	DartCode params{ kind == dart::UntaggedFunction::kSetterFunction ? "dynamic arg0" : unknownParameters(decompiledBody) };
	if (!sig.IsNull()) {
		returnType = dartTypeOrDynamic(sig.result_type(), typeDb, scope);
		const auto numImplicit = sig.num_implicit_parameters();
		const auto numFixed = sig.num_fixed_parameters();
		// The tear-off of an instance method has `Object?` for each covariant parameter,
		// like for the `Map<K, V>?` parameters of package:collection's `MapEquality<K, V>.equals`,
		// so there `Object?` can stand for any type.
		const bool isInstanceTearOff = signatureFunc.IsImplicitInstanceClosureFunction();
		std::string required, optional;
		std::set<const DartClass*> paramClasses;
		for (intptr_t i = numImplicit; i < sig.NumParameters(); i++) {
			const auto& paramType = dart::AbstractType::Handle(zone, sig.ParameterTypeAt(i));
			auto type = isInstanceTearOff && paramType.IsNullableObjectType() ? DartCode{ "dynamic" } : dartTypeOrDynamic(paramType.ptr(), typeDb, scope);
			if (i < numFixed || sig.HasOptionalPositionalParameters()) {
				auto& part = i < numFixed ? required : optional;
				part += std::format("{}{} arg{}", part.empty() ? "" : ", ", type.text, i - numImplicit);
			}
			else {
				const auto& paramName = dart::String::Handle(zone, sig.ParameterNameAt(i));
				optional += std::format("{}{}{} {}", optional.empty() ? "" : ", ", sig.IsRequiredAt(i) ? "required " : "", type.text, paramName.ToCString());
			}
			paramClasses.merge(type.namedClasses);
		}
		params = DartCode{ required, paramClasses };
		if (!optional.empty()) {
			const auto brackets = sig.HasOptionalPositionalParameters() ? "[]" : "{}";
			params.text += std::format("{}{}{}{}", required.empty() ? "" : ", ", brackets[0], optional, brackets[1]);
		}
	}

	if (member && isExtensionTypeConstructor(func)) {
		if (member->name.empty())
			return dartCodeOf(std::format("{}({})", member->extension, params.text), { params });
		if (!Util::IsDartIdentifier(member->name))
			return std::nullopt;
		return dartCodeOf(std::format("{}.{}({})", member->extension, member->name, params.text), { params });
	}

	const auto name = member ? member->name : dartFn.Name();
	const auto staticPrefix = member || (func.is_static() && !dartFn.Class().IsTopClass()) ? "static " : "";
	if (kind == dart::UntaggedFunction::kConstructor || (onlyExistsAsTearOff && isNamedAfterItsClass(dartFn))) {
		const auto dot = name.find('.');
		if (!Util::IsDartIdentifier(name.substr(0, dot)) || (dot != std::string::npos && !Util::IsDartIdentifier(name.substr(dot + 1))))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}({})", func.is_static() ? "factory " : "", name, params.text), { params });
	}
	switch (kind) {
	case dart::UntaggedFunction::kGetterFunction:
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{} get {}", staticPrefix, returnType.text, name), { returnType });
	case dart::UntaggedFunction::kSetterFunction:
		if (!name.ends_with('=') || !Util::IsDartIdentifier(name.substr(0, name.size() - 1)))
			return std::nullopt;
		return dartCodeOf(std::format("{}set {}({})", staticPrefix, name.substr(0, name.size() - 1), params.text), { params });
	case dart::UntaggedFunction::kClosureFunction:
		if (name == "<anonymous closure>")
			return dartCodeOf(std::format("{} closure_{:#x}{}({})", returnType.text, dartFn.Address(), typeParamList.text, params.text), { returnType, typeParamList, params });
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{} {}{}({})", returnType.text, name, typeParamList.text, params.text), { returnType, typeParamList, params });
	case dart::UntaggedFunction::kFieldInitializer: {
		const auto& field = dart::Field::Handle(zone, func.accessor_field());
		const std::string fieldName = member ? member->name : field.UserVisibleNameCString();
		if (!Util::IsDartIdentifier(fieldName))
			return std::nullopt;
		const auto fieldType = dartTypeOrDynamic(field.type(), typeDb, scope);
		return dartCodeOf(std::format("{}{}{}{} {} = (()", staticPrefix, field.is_late() ? "late " : "", field.is_final() ? "final " : "",
			fieldType.text, fieldName), { fieldType });
	}
	default:
		if (const auto op = dartOperator(name)) {
			// Dart fixes each operator's number of parameters, and requires `[]=` to return void.
			if (sig.IsNull() && name == "[]=")
				return DartCode{ "void operator []=(dynamic arg0, dynamic arg1)" };
			if (sig.IsNull())
				params = DartCode{ name == "unary-" || name == "~" ? "" : "dynamic arg0" };
			return dartCodeOf(std::format("{} operator {}({})", returnType.text, *op, params.text), { returnType, params });
		}
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{} {}{}({})", staticPrefix, returnType.text, name, typeParamList.text, params.text), { returnType, typeParamList, params });
	}
}

// Returns the Dart type of a value's class, such as `int` for `_Mint` or `List<String>` for `_ImmutableList<String>`,
// or `dynamic` when Dart can't name the class.
DartCode dartTypeOfValue(const DartAbstractType& type)
{
	static const std::unordered_map<std::string, std::string> publicTypeOfClass{
		{ "_Mint", "int" }, { "_Double", "double" }, { "_OneByteString", "String" }, { "_TwoByteString", "String" }, { "_Closure", "Function" },
		{ "_ImmutableList", "List" }, { "_ConstSet", "Set" }, { "_ConstMap", "Map" },
	};
	auto name = type.ToString();
	const auto className = name.substr(0, name.find('<'));
	if (const auto it = publicTypeOfClass.find(className); it != publicTypeOfClass.end())
		name.replace(0, className.size(), it->second);
	if (!isDartType(name) || hasPrivateName(name))
		return DartCode{ "dynamic" };
	return DartCode{ name, type.NamedClasses() };
}

// Returns how the commented asm refers to a field:
// an instance field by its offset in the object, a static field by its offset in the static field table.
std::string dartFieldComment(const dart::Field& field)
{
	return field.is_static() ? std::format("offset: {:#x}", field.TargetOffset()) : std::format("field_{:x}", field.TargetOffset());
}

// Returns a field's declaration, such as `late Offset _offset; // field_14` for LocalSend's _InitialSlideTransitionState.
// A field without a Field object is only known from the values the app's constant objects hold in it,
// so it is final, has the type of those values, and is named after its offset, like `final bool field_10;`.
// For now, returns nothing for fields of extensions, whose names, like LocalSend's `ContextRefExt._refCollection`, aren't Dart.
std::optional<DartCode> dartFieldDeclaration(const DartField& dartField, bool isTopLevel, DartTypeDb& typeDb)
{
	if (dartField.Ptr() == nullptr) {
		const auto type = dartTypeOfValue(*dartField.Type());
		return dartCodeOf(std::format("final {} field_{:x};", type.text, dartField.Offset()), { type });
	}
	if (!Util::IsDartIdentifier(dartField.Name()))
		return std::nullopt;
	const auto& field = dart::Field::Handle(dartField.Ptr());
	const auto type = dartTypeOrDynamic(field.type(), typeDb, DartTypeScope{ &dartField.cls });
	return dartCodeOf(std::format("{}{}{}{} {}; // {}", dartField.IsStatic() && !isTopLevel ? "static " : "", dartField.IsLate() ? "late " : "",
		dartField.IsFinal() ? "final " : "", type.text, dartField.Name(), dartFieldComment(field)), { type });
}

// Returns a class's head as Dart comments:
// its class id, size and where its fields start, then its declaration, which can take more than one line,
// such as `// class SimpleDelimiter extends Object` and `//     implements Delimiter` for the markdown package's SimpleDelimiter.
std::string classHeadComment(DartClass& dartCls)
{
	std::ostringstream head;
	dartCls.PrintHead(head);
	std::istringstream lines(head.str());
	std::string comment;
	for (std::string line; std::getline(lines, line);) {
		if (line.empty())
			continue;
		comment += (comment.empty() ? "" : "\n") + (line.starts_with("//") ? line : "// " + line);
	}
	return comment;
}

// Returns the opening lines of a class's Dart source: the class's head as comments,
// then a header such as `class MainApp {` for the test app's MainApp, or `enum FileStatus {` for LocalSend's FileStatus.
// A generic class's header has its type parameters, like `abstract class _UnorderedEquality<E, T extends Iterable<E>> {` in package:collection.
// For now, returns nothing for the classes the compiler makes for mixins, whose names aren't Dart.
std::optional<DartCode> dartClassHeader(DartClass& dartCls, DartTypeDb& typeDb)
{
	if (dartCls.Ptr() == dart::Class::null() || !Util::IsDartIdentifier(dartCls.Name()))
		return std::nullopt;
	const auto& cls = dart::Class::Handle(dartCls.Ptr());
	const auto keyword = cls.is_enum_class() ? "enum" : cls.is_abstract() ? "abstract class" : "class";
	DartCode typeParams;
	const auto& params = dart::TypeParameters::Handle(cls.type_parameters());
	for (intptr_t i = 0; !params.IsNull() && i < params.Length(); i++) {
		auto bound = dartType(params.BoundAt(i), typeDb, DartTypeScope{ &dartCls });
		typeParams.text += std::format("{}{}{}", i == 0 ? "<" : ", ", dart::String::Handle(params.NameAt(i)).ToCString(),
			bound && bound->text != "Object?" ? " extends " + bound->text : "");
		if (bound)
			typeParams.namedClasses.merge(bound->namedClasses);
	}
	if (!typeParams.text.empty())
		typeParams.text += ">";
	return dartCodeOf(std::format("{}\n{} {}{} {{\n", classHeadComment(dartCls), keyword, dartCls.Name(), typeParams.text), { typeParams });
}

// Returns the Dart literal of the value an object holds at a field's offset, when the value is an int, a string, a bool or null.
// For now, returns nothing for a string with a zero character, whose text ToCString() ends at that character,
// and for a string that encodeDartString can't encode.
std::optional<std::string> fieldValueLiteral(dart::InstancePtr instance, const DartField& dartField, uintptr_t heapBase)
{
	const auto address = reinterpret_cast<uintptr_t>(instance.untag()) + dartField.Offset();
	if (dartField.cls.UnboxedFieldsBitmap().Get(dartField.Offset() / dart::kCompressedWordSize)) {
		if (dartField.Type()->ToString() != "_Mint")
			return std::nullopt;
		return std::to_string(*reinterpret_cast<int64_t*>(address));
	}
	const auto slot = *reinterpret_cast<dart::CompressedObjectPtr*>(address);
	const auto& value = dart::Object::Handle(slot.IsHeapObject() ? slot.Decompress(heapBase) : slot.DecompressSmi());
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

std::string dedentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += line.substr(2) + "\n";
	return result;
}

std::string indentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += (line.empty() ? "" : "  ") + line + "\n";
	return result;
}

// A function's Dart source without indentation, split where the source of the closures written inside it goes.
struct DartFunctionSource {
	std::string head;
	std::string body;
	std::set<const DartClass*> namedClasses;
};

// Returns a function's assembly as Dart comments, indented two less.
std::string asmComments(const std::string& asmBody)
{
	// Dart ends a comment at a carriage return, and the assembly shows some string literals with raw ones.
	auto comments = dedentedByTwo(asmBody);
	for (auto pos = comments.find('\r'); pos != std::string::npos; pos = comments.find('\r', pos))
		comments.replace(pos, 1, "\\r");
	return comments;
}

DartFunctionSource dartFunctionSource(const DartCode& signature, const DartFunction& dartFn,
	const std::optional<DecompiledBody>& decompiledBody, const std::string& asmBody)
{
	const auto commentedAsm = asmComments(asmBody);
	std::string statements;
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			statements += std::format("  {}\n", statement);
	// Dart with calls whose arguments it can't write keeps the assembly, which shows those arguments.
	const auto body = !decompiledBody ? std::format("{}  {}\n", commentedAsm, UnimplementedStatement(dartFn.Address()))
		: statements.find(UnknownArguments) != std::string::npos ? commentedAsm + statements
		: statements;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isFieldInitializer = !func.IsNull() && func.kind() == dart::UntaggedFunction::kFieldInitializer;
	const auto opening = isFieldInitializer ? "{ // " + dartFieldComment(dart::Field::Handle(func.accessor_field())) : "{";
	const auto marker = func.IsNull() ? "" : func.IsAsyncFunction() ? " async" : func.IsAsyncGenerator() ? " async*" : func.IsSyncGenerator() ? " sync*" : "";
	auto namedClasses = signature.namedClasses;
	if (decompiledBody)
		namedClasses.insert(decompiledBody->namedClasses.begin(), decompiledBody->namedClasses.end());
	return { std::format("\n// {:#x} bytes at {:#x}\n{}{} {}\n", dartFn.PayloadSize(), dartFn.Address(), signature.text, marker, opening),
		body + (isFieldInitializer ? "})();\n" : "}\n"), namedClasses };
}

// Returns the comment block of a function without Dart: its size and address, its head, then its assembly,
// such as `// const get _ canClose(/* No info */)` for the getter of the markdown package's SimpleDelimiter.canClose.
std::string commentedFunction(const DartFunction& dartFn, const std::string& asmBody)
{
	std::ostringstream head;
	dartFn.PrintHead(head);
	return std::format("\n// {:#x} bytes at {:#x}\n// {}\n{}", dartFn.PayloadSize(), dartFn.Address(), head.str(), dedentedByTwo(asmComments(asmBody)));
}

// Returns the opening line of the block that a member of an extension or extension type goes in,
// such as `extension FavoriteDevicesExt on dynamic {` for LocalSend's `FavoriteDevicesExt.findDevice`
// or `extension type JniFlutterPlugin(dynamic representation) {` for the jni_flutter package's `JniFlutterPlugin._class`,
// or nothing for other functions and for members whose names lost their extension, as in obfuscated apps.
std::optional<std::string> extensionHeader(const DartFunction& dartFn)
{
	if (dartFn.Ptr() == dart::Function::null())
		return std::nullopt;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	if (!func.is_extension_member() && !func.is_extension_type_member())
		return std::nullopt;
	const auto member = extensionMember(dartFn.Name());
	if (!member)
		return std::nullopt;
	return func.is_extension_member() ? std::format("extension {} on dynamic {{\n", member->extension)
		: std::format("extension type {}(dynamic representation) {{\n", member->extension);
}

bool isNonImplicitClosure(const DartFunction& dartFn)
{
	return dartFn.Ptr() != dart::Function::null() && dart::Function::Handle(dartFn.Ptr()).IsNonImplicitClosureFunction();
}

// Returns the Dart source of dartFn with the source of its closures inside it, and theirs inside them,
// leaving out a closure that dartFn is itself written inside.
// A closure of another library than surroundingLibrary, the library of the code it is written inside,
// starts with a comment with the URL of its library, such as `// from library package:localsend_app/util/send_ignore.dart`.
DartCode sourceWithClosures(DartFunction* dartFn, const DartLibrary& surroundingLibrary, const std::unordered_map<DartFunction*, DartFunctionSource>& sources,
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures, std::vector<DartFunction*> enclosing = {})
{
	const auto& source = sources.at(dartFn);
	const auto& library = dartFn->Class().Library();
	DartCode result{ (&library == &surroundingLibrary ? "" : "\n// from library " + library.url) + source.head, source.namedClasses };
	enclosing.push_back(dartFn);
	if (const auto it = closures.find(dartFn); it != closures.end())
		for (auto closure : it->second)
			if (sources.contains(closure) && std::ranges::find(enclosing, closure) == enclosing.end()) {
				auto closureSource = sourceWithClosures(closure, library, sources, closures, enclosing);
				result.text += indentedByTwo(closureSource.text);
				result.namedClasses.merge(closureSource.namedClasses);
			}
	result.text += source.body;
	return result;
}

// What to write of a class, enum or extension to its library's Dart file: the lines that declare its fields, constructor or enum values,
// then its functions, except its closures, which go inside other functions,
// then its functions without Dart, except those that only wrap a function written as Dart,
// as comments with their assembly, each followed by the Dart of its closures.
// When they are members, header holds the opening lines of the class, enum or extension, and they go after it, indented.
// A class other than a library's top-level class that has no header declares nothing:
// its declarations are its head and fields, as comments.
struct DartClassSource {
	std::optional<DartCode> header;
	std::vector<DartCode> declarations;
	std::vector<DartFunction*> functions;
	std::vector<DartFunction*> functionsWithoutDart;
};

// Returns the URI to import the library at url from: package:flutter/<directory>.dart for a library in a directory of package:flutter/src/,
// such as package:flutter/widgets.dart for package:flutter/src/widgets/framework.dart, and url itself for others.
std::string uriToImport(const std::string& url)
{
	static const std::regex inSourceDirectory(R"(^package:flutter/src/([^/]+)/)");
	std::smatch directory;
	return std::regex_search(url, directory, inSourceDirectory) ? std::format("package:flutter/{}.dart", directory[1].str()) : url;
}

// Returns whether dart/ can import a class into the files of other libraries:
// not when its name is private, which only its own library can use,
// nor when it is of the SDK's private libraries, such as dart:_http, which nothing is imported from for now,
// nor in an obfuscated app when it is of the SDK or of Flutter and the VM has no symbol for its name, such as Future has:
// the obfuscator renamed the others too.
bool isNameableOutsideItsLibrary(const DartClass& dartCls, bool isObfuscated)
{
	static const std::unordered_set<std::string_view> vmSymbols{
#define SYMBOL_LITERAL(symbol, literal) literal,
		PREDEFINED_SYMBOLS_LIST(SYMBOL_LITERAL)
#undef SYMBOL_LITERAL
	};
	const auto& library = dartCls.Library();
	if (dartCls.Name().starts_with('_'))
		return false;
	if (!library.isInternal)
		return true;
	return !library.url.starts_with("dart:_") && (!isObfuscated || vmSymbols.contains(dartCls.Name()));
}

// Returns the names that the Dart file at path, of library, imports, by the URI it imports them from,
// such as `ConfigService` from `../app/config_service.dart` for Maersk's service_initializer.dart.
// The file imports each of namedClasses that is of another library: from the class's file when dart/ declares it,
// or otherwise, when its library is of the Dart or Flutter SDK, from the URI that uriToImport returns for it, unless that is dart:core,
// which every library imports. A directory of package:flutter/src/ is imported from the library Flutter has for it,
// because Flutter moves classes between the files of a directory from one version to the next.
// It doesn't import a name that two of namedClasses have, which the code can't tell apart, nor the name of a class the file declares,
// nor a class that isNameableOutsideItsLibrary says other libraries can't name, nor classes such as void and dynamic,
// which aren't in a library of the snapshot. In an obfuscated app, most of Flutter's libraries got renamed URLs, so dart/ declares their classes.
std::map<std::string, std::set<std::string>> importedNames(const std::filesystem::path& path, const DartLibrary& library,
	const std::set<const DartClass*>& namedClasses, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary,
	const std::unordered_set<const DartClass*>& declaredClasses, bool isObfuscated)
{
	std::unordered_map<std::string, int> classesWithName;
	for (const auto dartCls : namedClasses)
		classesWithName[dartCls->Name()]++;
	for (const auto dartCls : library.classes)
		if (declaredClasses.contains(dartCls) && !namedClasses.contains(dartCls))
			classesWithName[dartCls->Name()]++;

	std::map<std::string, std::set<std::string>> namesOfImport;
	for (const auto dartCls : namedClasses) {
		const auto& classLibrary = dartCls->Library();
		const auto& name = dartCls->Name();
		if (&classLibrary == &library || classesWithName.at(name) > 1 || !isNameableOutsideItsLibrary(*dartCls, isObfuscated))
			continue;
		if (const auto file = fileOfLibrary.find(&classLibrary); file != fileOfLibrary.end() && declaredClasses.contains(dartCls))
			namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
		else if (classLibrary.isInternal && classLibrary.ptr != nullptr && classLibrary.url != "dart:core")
			namesOfImport[uriToImport(classLibrary.url)].insert(name);
	}
	return namesOfImport;
}

// Returns the import directives of the names to import from each URI.
std::string importDirectives(const std::map<std::string, std::set<std::string>>& namesOfImport)
{
	std::string imports;
	for (const auto& [uri, names] : namesOfImport) {
		std::string shown;
		for (const auto& name : names)
			shown += (shown.empty() ? "" : ", ") + name;
		imports += std::format("import '{}' show {};\n", uri, shown);
	}
	return imports;
}

// Returns the pubspec.yaml of dart/. Its SDK constraint starts at the major and minor version of dartVersion, the app's Dart version,
// which makes that the language version of dart/. It depends on the packages of the Flutter SDK that importedUris are of,
// and on package:flutter when they include dart:ui, which comes with it.
std::string pubspec(std::string_view dartVersion, const std::set<std::string>& importedUris)
{
	std::set<std::string> flutterPackages;
	for (const auto& uri : importedUris) {
		if (uri == "dart:ui")
			flutterPackages.insert("flutter");
		else if (uri.starts_with("package:"))
			flutterPackages.insert(uri.substr(8, uri.find('/') - 8));
	}
	const auto minorEnd = dartVersion.find('.', dartVersion.find('.') + 1);
	auto yaml = std::format("name: decompiled\nenvironment:\n  sdk: ^{}.0\n", dartVersion.substr(0, minorEnd));
	if (!flutterPackages.empty())
		yaml += "dependencies:\n";
	for (const auto& package : flutterPackages)
		yaml += std::format("  {}:\n    sdk: flutter\n", package);
	return yaml;
}

} // namespace

// Returns the closures to write inside each function, in address order: the closures whose parent function it is.
// A closure whose parent function isn't known or has no code goes inside every other function whose code loads the closure's Function object,
// which code does to create the closure.
std::unordered_map<DartFunction*, std::vector<DartFunction*>> DartDumper::closuresByParent()
{
	std::unordered_map<DartFunction*, std::set<DartFunction*>> loaders;
	const auto& pool = app.GetObjectPool();
	auto& obj = dart::Object::Handle();
	for (const auto& [_, dartFn] : app.functions) {
		const auto analyzed = dartFn->GetAnalyzedData();
		if (analyzed == nullptr)
			continue;
		for (const auto& asmText : analyzed->asmTexts.Data()) {
			if (asmText.dataType != AsmText::PoolOffset)
				continue;
			const auto idx = dart::ObjectPool::IndexFromOffset(asmText.poolOffset);
			if (pool.TypeAt(idx) != dart::ObjectPool::EntryType::kTaggedObject)
				continue;
			obj = pool.ObjectAt(idx);
			if (!obj.IsFunction() || !dart::Function::Cast(obj).IsNonImplicitClosureFunction())
				continue;
			const auto entry = app.functions.find(dart::Function::Cast(obj).entry_point() - app.base());
			if (entry != app.functions.end())
				loaders[entry->second].insert(dartFn);
		}
	}

	std::unordered_map<DartFunction*, std::vector<DartFunction*>> closures;
	for (const auto& [_, dartFn] : app.functions) {
		if (!isNonImplicitClosure(*dartFn))
			continue;
		if (dartFn->ParentFunction() != nullptr)
			closures[dartFn->ParentFunction()].push_back(dartFn);
		else if (const auto it = loaders.find(dartFn); it != loaders.end())
			for (auto loader : it->second)
				if (loader != dartFn)
					closures[loader].push_back(dartFn);
	}
	for (auto& [_, parentClosures] : closures)
		std::ranges::sort(parentClosures, {}, &DartFunction::Address);
	return closures;
}

class EnumConstantsVisitor : public dart::ObjectVisitor {
public:
	EnumConstantsVisitor(const std::unordered_set<intptr_t>& enumCids, std::unordered_map<intptr_t, std::vector<dart::InstancePtr>>& constants)
		: enumCids(enumCids), constants(constants) {}

	virtual void VisitObject(dart::ObjectPtr obj) {
		if (enumCids.contains(obj->GetClassId()))
			constants[obj->GetClassId()].push_back(dart::Instance::RawCast(obj));
	}

private:
	const std::unordered_set<intptr_t>& enumCids;
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>>& constants;
};

// Returns the constant objects of each enum class, by class id: its values, as far as the compiler kept them.
std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> DartDumper::enumConstants()
{
	std::unordered_set<intptr_t> enumCids;
	for (const auto dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class())
			enumCids.insert(dartCls->Id());
	std::unordered_map<intptr_t, std::vector<dart::InstancePtr>> constants;
	dart::HeapIterationScope heapIteration(dart::Thread::Current());
	EnumConstantsVisitor visitor(enumCids, constants);
	heapIteration.IterateOldObjects(&visitor);
	return constants;
}

// Returns the lines of an enum's Dart source that come before its functions: its values, and its own fields and constructor if it has any.
// The values come from the enum's constant objects, such as `queue,` up to `finished;` for LocalSend's FileStatus.
// A value the compiler dropped before the last value it kept is named after its index, like `_value2`; one after it is left out.
// The enum's own fields are written with types that fit the values their constant objects hold, and a const constructor takes them,
// so each value passes what its constant object holds in them, like `zhTw("zh", null, "TW")`.
// For now, returns nothing for an enum with fields that has a value named after its index, and for an enum with a field value that fieldValueLiteral can't write.
std::optional<std::vector<std::string>> DartDumper::dartEnumLines(DartClass& dartCls, const std::vector<dart::InstancePtr>& constants)
{
	const auto store = dart::IsolateGroup::Current()->object_store();
	const auto& indexField = dart::Field::Handle(store->enum_index_field());
	const auto& nameField = dart::Field::Handle(store->enum_name_field());
	std::vector<DartField*> ownFields;
	for (const auto dartField : dartCls.Fields())
		if (!dartField->IsStatic() && dartField->Offset() != indexField.TargetOffset() && dartField->Offset() != nameField.TargetOffset())
			ownFields.push_back(dartField);
	std::ranges::sort(ownFields, {}, &DartField::Offset);

	std::map<int64_t, std::string> valueDeclarations;
	std::set<DartField*> nullableFields;
	auto& instance = dart::Instance::Handle();
	for (const auto constant : constants) {
		instance = constant;
		const auto index = dart::Integer::Cast(dart::Object::Handle(instance.GetField(indexField))).Value();
		std::string declaration = dart::String::Cast(dart::Object::Handle(instance.GetField(nameField))).ToCString();
		std::string arguments;
		for (const auto dartField : ownFields) {
			const auto literal = fieldValueLiteral(constant, *dartField, app.heap_base());
			if (!literal)
				return std::nullopt;
			if (*literal == "null")
				nullableFields.insert(dartField);
			arguments += (arguments.empty() ? "" : ", ") + *literal;
		}
		if (!ownFields.empty())
			declaration += "(" + arguments + ")";
		valueDeclarations.emplace(index, declaration);
	}
	const auto lastIndex = valueDeclarations.rbegin()->first;
	if (!ownFields.empty() && valueDeclarations.size() != (size_t)lastIndex + 1)
		return std::nullopt;

	std::vector<std::string> lines;
	for (int64_t index = 0; index <= lastIndex; index++) {
		const auto it = valueDeclarations.find(index);
		lines.push_back((it != valueDeclarations.end() ? it->second : std::format("_value{}", index)) + (index == lastIndex ? ";" : ","));
	}
	std::string parameters;
	for (const auto dartField : ownFields) {
		const auto type = dartTypeOfValue(*dartField->Type());
		const auto nullable = nullableFields.contains(dartField) ? "?" : "";
		lines.push_back(std::format("final {}{} field_{:x};", type.text, nullable, dartField->Offset()));
		parameters += std::format("{}this.field_{:x}", parameters.empty() ? "" : ", ", dartField->Offset());
	}
	if (!ownFields.empty())
		lines.push_back(std::format("const {}({});", dartCls.Name(), parameters));
	return lines;
}

// Returns the function a compiler-generated function wraps: the function a tear-off or a dynamic-invocation forwarder calls,
// the method a method extractor tears off, or the initializer the getter of a field with one calls.
// Returns nothing for other functions, such as the getter of a field without an initializer and code without a Function object,
// and when the wrapped function has no code or shares it with another function.
DartFunction* DartDumper::wrappedFunction(const DartFunction& dartFn)
{
	if (dartFn.Ptr() == dart::Function::null())
		return nullptr;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	auto& target = dart::Function::Handle();
	switch (func.kind()) {
	case dart::UntaggedFunction::kImplicitClosureFunction:
		target = func.parent_function();
		break;
	case dart::UntaggedFunction::kDynamicInvocationForwarder:
		target = func.ForwardingTarget();
		break;
	case dart::UntaggedFunction::kMethodExtractor:
		target = dart::Function::Handle(func.extracted_method_closure()).parent_function();
		break;
	case dart::UntaggedFunction::kImplicitGetter:
		target = dart::Field::Handle(func.accessor_field()).InitializerFunction();
		break;
	default:
		return nullptr;
	}
	if (target.IsNull() || !target.HasCode())
		return nullptr;
	const auto it = app.functions.find(target.entry_point() - app.base());
	return it != app.functions.end() && it->second->Ptr() == target.ptr() ? it->second : nullptr;
}

// Returns whether the caller reads r1 after the call that ends at callEnd, before writing r1 or reaching a call or branch.
static bool readsR1AfterCall(const std::vector<AsmText>& asmTexts, uint64_t callEnd)
{
	static const std::regex readsR1(R"(^(st\w*|cmp|cmn|ccm\w*|tst|cbn?z|tbn?z) +[xw]1\b|^(?!ldp)[\w.]+ +[^,]+,.*\b[xw]1\b|^ldp +[^,]+,[^,]+,.*\b[xw]1\b)");
	static const std::regex writesR1(R"(^\w+ +[xw]1\b|^ldp +[^,]+, +[xw]1\b)");
	static const std::regex callOrBranch(R"(^(b|b\.\w+|bl|blr|br|ret|cbn?z|tbn?z) )");
	for (auto it = std::lower_bound(asmTexts.begin(), asmTexts.end(), callEnd, [](const AsmText& text, uint64_t addr) { return text.addr < addr; });
		it != asmTexts.end(); ++it) {
		if (std::regex_search(it->text, readsR1))
			return true;
		if (std::regex_search(it->text, writesR1) || std::regex_search(it->text, callOrBranch))
			return false;
	}
	return false;
}

// Returns the Dart functions whose callers read r1 after calling them, before writing r1 or reaching a call or branch.
// A call to a Dart function leaves something to read in r1 only when the function returns an unboxed record
// of two fields, which it returns in r0 and r1.
std::unordered_set<DartFnBase*> DartDumper::functionsWithUnboxedRecordReturn()
{
	std::unordered_set<DartFnBase*> functions;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		const auto& asmTexts = data->asmTexts.Data();
		for (const auto& il : data->il_insns) {
			if (il->Kind() != ILInstr::Call)
				continue;
			auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
			if (callee == nullptr || callee->IsStub() || functions.contains(callee))
				continue;
			if (readsR1AfterCall(asmTexts, il->End()))
				functions.insert(callee);
		}
	}
	return functions;
}

// Returns the offsets that dispatch table calls add to the class id, for each selector that some caller reads r1 after
// calling through, before writing r1 or reaching a call or branch. The functions a call through such a selector
// reaches return an unboxed record of two fields in r0 and r1.
std::unordered_set<int64_t> DartDumper::dispatchSelectorsWithUnboxedRecordReturn()
{
	std::unordered_set<int64_t> selectors;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		const auto& asmTexts = data->asmTexts.Data();
		for (const auto& il : data->il_insns) {
			if (il->Kind() == ILInstr::GdtCall && readsR1AfterCall(asmTexts, il->End()))
				selectors.insert(static_cast<GdtCallInstr*>(il.get())->Offset());
		}
	}
	return selectors;
}

void DartDumper::DumpCode(const std::filesystem::path& dartDir)
{
	std::unordered_set<std::string> takenPaths;
	const auto closures = closuresByParent();
	const auto enumConstantsByCid = enumConstants();
	std::unordered_map<DartFunction*, DartFunctionSource> dartSources;
	std::unordered_map<DartFunction*, std::string> asmOfFunctionWithoutDart;
	std::vector<std::tuple<std::filesystem::path, const DartLibrary*, std::vector<DartClassSource>>> dartFiles;
	std::unordered_map<const DartLibrary*, std::filesystem::path> fileOfLibrary;
	std::unordered_set<const DartClass*> declaredClasses;
	// The obfuscator renames the URLs of most of an app's libraries to names without a scheme, like LocalSend's `AJk`.
	// The library of recovered functions, which isn't in the snapshot, has none either.
	const bool isObfuscated = std::ranges::any_of(app.libs,
		[](const DartLibrary* dartLib) { return dartLib->ptr != nullptr && dartLib->url.find(':') == std::string::npos; });

#ifndef NO_CODE_ANALYSIS
	std::unordered_map<uint64_t, std::string> anchorsByAddress;
	for (const auto& [entryAddr, dartFn] : app.functions) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto anchors = recoveredFunctionAnchors(dartFn->GetAnalyzedData()->il_insns);
		if (!anchors.empty())
			anchorsByAddress.emplace(entryAddr, std::move(anchors));
	}
	const auto withUnboxedRecordReturn = functionsWithUnboxedRecordReturn();
	const auto selectorsWithUnboxedRecordReturn = dispatchSelectorsWithUnboxedRecordReturn();
	std::vector<std::string> exprContradictions;
	StructureStats structStats;
	EmitterStats emitStats;
#endif

	for (auto dartLib : app.libs) {
		if (dartLib->isInternal)
			continue;

		auto out_file = dartLib->FilePath(dartDir.string());
		if (takenPaths.contains(toLower(out_file)))
			out_file.insert(out_file.length() - 5, "_" + casePattern(dartLib->url));
		takenPaths.insert(toLower(out_file));

		std::vector<DartClassSource> dartClasses;

		for (auto dartCls : dartLib->classes) {
			const bool isTopLevel = dartCls->IsTopClass() || dartCls->Ptr() == dart::Class::null();
			const bool isEnum = dartCls->Ptr() != dart::Class::null() && dart::Class::Handle(dartCls->Ptr()).is_enum_class();
			const auto enumLines = isEnum && enumConstantsByCid.contains(dartCls->Id())
				? dartEnumLines(*dartCls, enumConstantsByCid.at(dartCls->Id())) : std::nullopt;
			const auto classHeader = isTopLevel ? std::optional<DartCode>(DartCode{})
				: isEnum && !enumLines ? std::nullopt : dartClassHeader(*dartCls, *app.TypeDb());
			DartClassSource dartClass{ isTopLevel ? std::nullopt : classHeader };
			if (dartClass.header)
				declaredClasses.insert(dartCls);
			if (enumLines)
				for (const auto& line : *enumLines)
					dartClass.declarations.push_back(DartCode{ line });
			std::vector<DartClassSource> extensions;
			std::unordered_map<std::string, size_t> extensionIndex;
			const auto extensionSource = [&](const std::string& header) -> DartClassSource& {
				const auto [it, added] = extensionIndex.try_emplace(header, extensions.size());
				if (added)
					extensions.push_back({ DartCode{ header } });
				return extensions[it->second];
			};
			std::vector<dart::FieldPtr> initializedFields;

			for (auto dartFn : dartCls->Functions()) {
				std::ostringstream asmBody;
				std::optional<DecompiledBody> decompiledBody;
				std::optional<DartCode> inferredType;

#ifndef NO_CODE_ANALYSIS
				// use as app is loaded at zero
				if (dartFn->Size() > 0) {
					auto& asmTexts = dartFn->GetAnalyzedData()->asmTexts.Data();
					auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
					const bool isRecovered = dartFn->Name() == "__unknown_function__";
					const auto cfg = FunctionCfg::Build(*dartFn->GetAnalyzedData());
					std::map<int, int> stackParamOffsets;
					if (dartFn->NumOptionalParam() == 0)
						for (int i = dartFn->NumImplicitParam(); i < dartFn->NumParam(); i++)
							stackParamOffsets[i] = dartFn->FirstParamOffset() - i * (int)sizeof(void*);
					const auto ssa = BuildSsaAnnotations(cfg, asmTexts, il_insns, dartFn->GetAnalyzedData()->params, stackParamOffsets, isRecovered, withUnboxedRecordReturn, selectorsWithUnboxedRecordReturn);
					const auto literals = reconstructArrayLiterals(il_insns, asmTexts, isRecovered, ssa.reaching);
					const uint64_t fnAddr = asmTexts.empty() ? 0 : asmTexts.front().addr;
					const auto expressions = BuildExpressions(il_insns, ssa.reaching, dartFn->GetAnalyzedData()->params, isRecovered, fnAddr, exprContradictions);
					const auto structure = BuildStructure(cfg, il_insns, structStats);
					const auto structMarks = RenderStructureComments(structure, cfg, asmTexts, structStats);
					const auto isNameable = [&](const DartClass& dartCls) {
						return &dartCls.Library() == &dartFn->Class().Library() || isNameableOutsideItsLibrary(dartCls, isObfuscated);
					};
					decompiledBody = EmitFunctionDart(structure, cfg, il_insns, ssa.reaching, dartFn->GetAnalyzedData()->params, isRecovered, isNameable, emitStats);
					if (!withUnboxedRecordReturn.contains(dartFn))
						inferredType = inferredReturnType(il_insns, asmTexts, cfg, ssa.reaching, dartFn->GetAnalyzedData()->params, *app.TypeDb());
					const auto branchConds = cfg.RecoveredConditions();
					const auto literalOf = [&](uint64_t a) -> std::string {
						const auto it = literals.find(a);
						return it != literals.end() ? "  // => " + it->second : std::string();
					};
					const auto condOf = [&](uint64_t a) -> std::string {
						const auto it = branchConds.find(a);
						return it != branchConds.end() ? "  ; " + it->second : std::string();
					};
					const auto exprOf = [&](uint64_t a) -> std::string {
						const auto it = expressions.find(a);
						return it != expressions.end() ? "  ;; " + it->second : std::string();
					};
					const auto ssaIlOf = [&](uint64_t a) -> std::string {
						const auto it = ssa.ilHint.find(a);
						return it != ssa.ilHint.end() ? it->second : std::string();
					};
					const auto ssaAsmOf = [&](uint64_t a) -> std::string {
						const auto it = ssa.asmHint.find(a);
						return it != ssa.asmHint.end() ? it->second : std::string();
					};
					const auto ilBodyOf = [](ILInstr* il) -> std::string {
						if (const auto target = recoveredCallTarget(il))
							return std::format("r0 = fn_{:#x}()", *target);
						return il->ToString();
					};
					const auto calleeAnchorOf = [&](ILInstr* il) -> std::string {
						const auto target = recoveredCallTarget(il);
						if (!target)
							return {};
						const auto it = anchorsByAddress.find(*target);
						return it != anchorsByAddress.end() ? "  // callee anchors:" + it->second : std::string();
					};
					auto il_itr = il_insns.begin();
					AddrRange range;
					RegConstMap regConst;
					ASSERT(!asmTexts.empty());
					for (auto& asmText : asmTexts) {
						std::string extra;
						switch (asmText.dataType) {
						case AsmText::ThreadOffset:
							extra = "THR::" + GetThreadOffsetName(asmText.threadOffset);
							break;
						case AsmText::PoolOffset:
							extra = getPoolObjectDescription(asmText.poolOffset);
							break;
						case AsmText::Boolean:
							extra = asmText.boolVal ? "true" : "false";
							break;
						case AsmText::Call: {
							auto* fn = app.GetFunction(asmText.callAddress);
							if (fn) {
								extra = fn->FullName();
								auto retCid = fn->ReturnType();
								if (retCid != dart::kIllegalCid) {
									auto retCls = app.classes.at(retCid);
									extra += std::format(" -> {} (size={:#x})", retCls->FullName(), retCls->Size());
								}
							}
							break;
						}
						}

						if (const auto om = structMarks.openMarker.find(asmText.addr); om != structMarks.openMarker.end())
							asmBody << om->second;

						if (const auto ph = ssa.phiHeader.find(asmText.addr); ph != ssa.phiHeader.end())
							asmBody << ph->second;

						asmBody << "    // ";

						if (range.Has(asmText.addr)) {
							asmBody << "    ";
						}
						else {
							while ((*il_itr)->Start() < asmText.addr) {
								const auto hint = TrackAndHint((*il_itr).get(), regConst);
								if ((*il_itr)->Kind() != ILInstr::Unknown) {
									asmBody << std::format("{:#x}: {}{}{}{}{}{}{}\n", (*il_itr)->Start(), ilBodyOf((*il_itr).get()), condOf((*il_itr)->Start()), hint, literalOf((*il_itr)->Start()), ssaIlOf((*il_itr)->Start()), calleeAnchorOf((*il_itr).get()), exprOf((*il_itr)->Start()));
									asmBody << "    // ";
								}
								++il_itr;
							}
							if ((*il_itr)->Start() == asmText.addr) {
								const auto hint = TrackAndHint((*il_itr).get(), regConst);
								if ((*il_itr)->Kind() != ILInstr::Unknown) {
									asmBody << std::format("{:#x}: {}{}{}{}{}{}{}\n", asmText.addr, ilBodyOf((*il_itr).get()), condOf(asmText.addr), hint, literalOf(asmText.addr), ssaIlOf(asmText.addr), calleeAnchorOf((*il_itr).get()), exprOf(asmText.addr));
									asmBody << "    //     ";
									range = (*il_itr)->Range();
								}
								++il_itr;
							}
						}

						if (extra.empty())
							asmBody << std::format("{:#x}: {}{}\n", asmText.addr, &asmText.text[0], ssaAsmOf(asmText.addr));
						else
							asmBody << std::format("{:#x}: {}  ; {}{}\n", asmText.addr, &asmText.text[0], extra, ssaAsmOf(asmText.addr));

						if (const auto cm = structMarks.closeMarker.find(asmText.addr); cm != structMarks.closeMarker.end())
							asmBody << cm->second;
					}
				}
#endif // NO_CODE_ANALYSIS

				const bool isClosure = isNonImplicitClosure(*dartFn);
				const bool onlyExistsAsTearOff = dartFn->IsClosure() && !isClosure && dartFn->ParentFunction() == nullptr
					&& std::ranges::none_of(dartCls->Functions(),
						[&](DartFunction* fn) { return !fn->IsClosure() && fn->Name() == dartFn->Name(); });
				const auto signature = (classHeader || isClosure) && dartFn->Size() > 0
					? dartSignature(*dartFn, onlyExistsAsTearOff, decompiledBody, inferredType, *app.TypeDb()) : std::nullopt;
				if (!signature && dartFn->Size() > 0) {
					dartClass.functionsWithoutDart.push_back(dartFn);
					asmOfFunctionWithoutDart.emplace(dartFn, asmBody.str());
				}
				if (signature) {
					dartSources.emplace(dartFn, dartFunctionSource(*signature, *dartFn, decompiledBody, asmBody.str()));
					if (!isClosure) {
						const auto header = extensionHeader(*dartFn);
						(header ? extensionSource(*header) : dartClass).functions.push_back(dartFn);
					}
					if (dartFn->Ptr() != dart::Function::null()) {
						const auto& func = dart::Function::Handle(dartFn->Ptr());
						if (func.kind() == dart::UntaggedFunction::kFieldInitializer)
							initializedFields.push_back(func.accessor_field());
					}
				}
			}

			// A field whose initializer is written is already declared by it.
			if (classHeader && !isEnum) {
				std::string constantFieldParameters;
				for (auto dartField : dartCls->Fields()) {
					if (std::ranges::find(initializedFields, dartField->Ptr()) == initializedFields.end())
						if (const auto declaration = dartFieldDeclaration(*dartField, isTopLevel, *app.TypeDb()))
							dartClass.declarations.push_back(*declaration);
					if (dartField->Ptr() == nullptr)
						constantFieldParameters += std::format("{}this.field_{:x}", constantFieldParameters.empty() ? "" : ", ", dartField->Offset());
				}
				// Fields known only from constant objects are set by the const constructor that made those objects,
				// which the compiler ran instead of keeping. Declaring one lets the final fields compile.
				if (!constantFieldParameters.empty())
					dartClass.declarations.push_back(DartCode{ std::format("const {}({});", dartCls->Name(), constantFieldParameters) });
			}
			if (!classHeader) {
				dartClass.declarations.push_back(DartCode{ classHeadComment(*dartCls) });
				for (auto dartField : dartCls->Fields()) {
					std::ostringstream field;
					dartField->Print(field);
					dartClass.declarations.push_back(DartCode{ "// " + field.str() });
				}
			}
			if (dartClass.header || !dartClass.declarations.empty() || !dartClass.functions.empty() || !dartClass.functionsWithoutDart.empty())
				dartClasses.push_back(std::move(dartClass));
			for (auto& extension : extensions)
				dartClasses.push_back(std::move(extension));
		}

		if (!dartClasses.empty()) {
			fileOfLibrary.emplace(dartLib, out_file);
			dartFiles.emplace_back(out_file, dartLib, std::move(dartClasses));
		}
	}

	// The functions written as Dart inside a class: its functions, with the closures written inside them.
	// A closure can be written inside more than one function, and closures can create each other, so each is added once.
	std::unordered_set<DartFunction*> functionsWithDart;
	const std::function<void(DartFunction*)> addWithClosures = [&](DartFunction* dartFn) {
		if (!functionsWithDart.insert(dartFn).second)
			return;
		if (const auto it = closures.find(dartFn); it != closures.end())
			for (const auto closure : it->second)
				if (dartSources.contains(closure))
					addWithClosures(closure);
	};
	for (const auto& [dartFile, dartLib, dartClasses] : dartFiles)
		for (const auto& dartClass : dartClasses)
			for (const auto dartFn : dartClass.functions)
				addWithClosures(dartFn);

	std::set<std::string> importedUris;
	for (const auto& [dartFile, dartLib, dartClasses] : dartFiles) {
		std::ostringstream file;
		std::set<const DartClass*> namedClasses;
		for (const auto& dartClass : dartClasses) {
			std::string declarations;
			for (const auto& declaration : dartClass.declarations) {
				declarations += declaration.text + "\n";
				namedClasses.insert(declaration.namedClasses.begin(), declaration.namedClasses.end());
			}
			if (dartClass.header) {
				file << "\n" << dartClass.header->text << indentedByTwo(declarations);
				namedClasses.insert(dartClass.header->namedClasses.begin(), dartClass.header->namedClasses.end());
			}
			else if (!declarations.empty())
				file << "\n" << declarations;
			for (const auto dartFn : dartClass.functions) {
				auto source = sourceWithClosures(dartFn, dartFn->Class().Library(), dartSources, closures);
				file << (dartClass.header ? indentedByTwo(source.text) : source.text);
				namedClasses.merge(source.namedClasses);
			}
			for (const auto dartFn : dartClass.functionsWithoutDart) {
				if (const auto wrapped = wrappedFunction(*dartFn); wrapped != nullptr && functionsWithDart.contains(wrapped))
					continue;
				auto source = commentedFunction(*dartFn, asmOfFunctionWithoutDart.at(dartFn));
				// A closure goes inside the Dart of the function that creates it, so the closures of a function without Dart go after it.
				if (const auto it = closures.find(dartFn); it != closures.end())
					for (const auto closure : it->second)
						if (dartSources.contains(closure)) {
							auto closureSource = sourceWithClosures(closure, dartFn->Class().Library(), dartSources, closures);
							source += closureSource.text;
							namedClasses.merge(closureSource.namedClasses);
						}
				file << (dartClass.header ? indentedByTwo(source) : source);
			}
			if (dartClass.header)
				file << "}\n";
		}
		std::filesystem::create_directories(dartFile.parent_path());
		const auto namesOfImport = importedNames(dartFile, *dartLib, namedClasses, fileOfLibrary, declaredClasses, isObfuscated);
		for (const auto& [uri, _] : namesOfImport)
			importedUris.insert(uri);
		std::ofstream(dartFile) << importDirectives(namesOfImport) << file.str();
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

#ifndef NO_CODE_ANALYSIS
	std::cerr << std::format("expression invariants: {} contradictions\n", exprContradictions.size());
	for (const auto& contradiction : exprContradictions)
		std::cerr << "  " << contradiction << "\n";

	const double declineRate = structStats.functions ? 100.0 * structStats.declined / structStats.functions : 0.0;
	std::cerr << std::format("structuring: {} functions, {} structured, {} declined ({:.1f}%)\n",
		structStats.functions, structStats.structured, structStats.declined, declineRate);
	std::cerr << std::format("  decline reasons: irreducible={} async={} generator={} non-terminal-reentry={} outer-break={} too-deep={}\n",
		structStats.declineIrreducible, structStats.declineAsync, structStats.declineGenerator,
		structStats.declineReentry, structStats.declineOuterBreak, structStats.declineTooDeep);
	std::cerr << std::format("  follow shapes: join={} no-rejoin={} successor={}\n",
		structStats.joinFollow, structStats.noFollow, structStats.successorFollow);
	std::cerr << std::format("  breaks={} continues={}\n",
		structStats.breakRegions, structStats.continueRegions);
	std::cerr << std::format("  async-detected={} generator-detected={}\n", structStats.asyncSeen, structStats.generatorsSeen);
	std::cerr << std::format("  braces: {} regions braced, {} balance-violations\n",
		structStats.bracedRegions, structStats.braceBalanceViolations);

	const int gatePass = emitStats.emittedReal + emitStats.rejectReturnUnrecovered
		+ emitStats.rejectReturnUnexpressible + emitStats.rejectDoubleNonRoundtrip + emitStats.rejectStringUnencodable
		+ emitStats.rejectUnnameableClass;
	std::cerr << std::format("dart emitter: {} emitted-real ({} with calls), {} gate-pass\n",
		emitStats.emittedReal, emitStats.emittedWithCalls, gatePass);
	std::cerr << std::format("  emitted-real kinds: literal={} double={} string={} param={} interpolation={} returned-call={}\n",
		emitStats.emittedLiteral, emitStats.emittedDouble, emitStats.emittedString, emitStats.emittedParam,
		emitStats.emittedInterpolation, emitStats.emittedReturnedCall);
	std::cerr << std::format("  rejects: branch={} call={} loop={} effectful={} unmodeled={} return-unrecovered={} return-unexpressible={} double-nonroundtrip={} string-unencodable={} unreachable-code={} unnameable-class={}\n",
		emitStats.rejectBranch, emitStats.rejectCall, emitStats.rejectLoop, emitStats.rejectEffectful, emitStats.rejectUnmodeled,
		emitStats.rejectReturnUnrecovered, emitStats.rejectReturnUnexpressible, emitStats.rejectDoubleNonRoundtrip, emitStats.rejectStringUnencodable,
		emitStats.rejectUnreachableCode, emitStats.rejectUnnameableClass);
	std::cerr << std::format("  tree-declined: {}\n", emitStats.treeDeclined);
#endif
}

// collect instance ptr to dump the full contents in DumpObjects()
static std::set<intptr_t> knownObjectPtrs;

std::string DartDumper::ObjectToString(dart::Object& obj, bool simpleForm, bool nestedObj, int depth)
{
	const auto cid = obj.GetClassId();
	//auto dartCls = app_.classes[obj.GetClassId()];

	if (obj.IsString()) {
		auto& val = getQuoteString(obj);
		if (simpleForm || depth > 0)
			return val;
		return "String: " + val;
	}

	// use TypedData or TypedDataBase ?
	if (obj.IsTypedData()) {
		//dart::kTypedDataInt32ArrayCid;
		auto& arr = dart::TypedData::Cast(obj);
		const auto arr_len = arr.Length();
		auto ptr = arr.DataAddr(0);
		std::string txt;
		if (arr_len > 0) {
			switch (arr.ElementType()) {
#define ACCUMLATE(type) { \
	auto data = (type*)ptr; \
	txt = std::accumulate(data + 1, data + arr_len, std::format("[{:#x}", data[0]), [](std::string x, type y) { return x + ", " + std::format("{:#x}", y); } ); \
}
			case dart::kInt8ArrayElement:
				ACCUMLATE(int8_t);
				break;
			case dart::kUint8ArrayElement:
			case dart::kUint8ClampedArrayElement:
				ACCUMLATE(uint8_t);
				break;
			case dart::kInt16ArrayElement:
				ACCUMLATE(int16_t);
				break;
			case dart::kUint16ArrayElement:
				ACCUMLATE(uint16_t);
				break;
			case dart::kInt32ArrayElement:
				ACCUMLATE(int32_t);
				break;
			case dart::kUint32ArrayElement:
				ACCUMLATE(uint32_t);
				break;
			case dart::kInt64ArrayElement:
				ACCUMLATE(int64_t);
				break;
			case dart::kUint64ArrayElement:
				ACCUMLATE(uint64_t);
				break;
#undef ACCUMLATE
#define ACCUMLATE(type) { \
	auto data = (type*)ptr; \
	txt = std::accumulate(data + 1, data + arr_len, std::format("[{}", data[0]), [](std::string x, type y) { return x + ", " + std::format("{}", y); } ); \
}
			case dart::kFloat32ArrayElement:
				ACCUMLATE(float);
				break;
			case dart::kFloat64ArrayElement:
				ACCUMLATE(double);
				break;
#undef ACCUMLATE
			case dart::kFloat32x4ArrayElement:
			case dart::kInt32x4ArrayElement:
			case dart::kFloat64x2ArrayElement:
				FATAL("TODO: simd array");
			}

			txt += ']';
		}
		//arr.ElementSizeInBytes();
		return std::format("{}({}) {}", app.GetClass(cid)->Name(), arr_len, txt);
	}

	switch (cid) {
	case dart::kSmiCid:
		if (simpleForm || depth > 0)
			return std::format("{:#x}", dart::Smi::Cast(obj).Value());
		return std::format("Smi: {:#x}", dart::Smi::Cast(obj).Value());
	case dart::kMintCid:
		if (simpleForm || depth > 0)
			return std::format("{:#x}", MintValue(dart::Mint::Cast(obj)));
		return std::format("Mint: {:#x}", MintValue(dart::Mint::Cast(obj)));
	case dart::kDoubleCid:
		if (simpleForm || depth > 0)
			return std::format("{}", dart::Double::Cast(obj).value());
		return std::format("Double: {}", dart::Double::Cast(obj).value());
	case dart::kBoolCid:
		return dart::Bool::Cast(obj).value() ? "true" : "false";
	case dart::kNullCid:
		return "Null";
	case dart::kSentinelCid:
		return "Sentinel";
	case dart::kSubtypeTestCacheCid:
		return "SubtypeTestCache";
	case dart::kFunctionCid: {
		// stub never be in Object Pool
		auto fnBase = app.GetFunction(dart::Function::Cast(obj).entry_point() - app.base());
		if (fnBase == nullptr || fnBase->IsStub()) {
			return std::format("Function: [unknown] ({:#x})", dart::Function::Cast(obj).entry_point() - app.base());
		}
		auto dartFn = fnBase->AsFunction();
		if (dartFn->IsClosure()) {
			auto parentFn = dartFn->GetOutermostFunction();
			if (parentFn) {
				// AOT anonymous closure contains only static information
				return std::format("AnonymousClosure: {}({:#x}), in {} ({:#x})",
					dartFn->IsStatic() ? "static " : "", dartFn->Address(),
					parentFn->FullName(), parentFn->Address());
			}
			else {
				return std::format("AnonymousClosure: {}({:#x}), of {}",
					dartFn->IsStatic() ? "static " : "", dartFn->Address(),
					dartFn->Class().FullNameWithPackage());
			}
		}
		return std::format("Function: {} ({:#x})", dartFn->FullName(), dartFn->Address());
	}
	case dart::kClosureCid: {
		// TODO: show owner
		const auto& closure = dart::Closure::Cast(obj);
		if (!app.functions.contains(closure.entry_point() - app.base())) {
			std::cout << std::format("[!] missing closure at {:#x}\n", closure.entry_point() - app.base());
		}
		//RELEASE_ASSERT(app.functions.contains(closure.entry_point() - app.base()));
		return std::format("{} ({:#x})", closure.ToCString(), closure.entry_point() - app.base());
	}
	case dart::kCodeCid: {
		const auto& code = dart::Code::Cast(obj);
		const auto ep = code.EntryPoint() - app.base();
		if (app.stubs.contains(ep)) {
			const auto stub = app.stubs[ep];
			return std::format("Stub: {} ({:#x})", stub->Name().c_str(), ep);
		}
		return std::format("Code: {} ({:#x})", code.ToCString(), ep);
	}
	case dart::kArrayCid:
	case dart::kImmutableArrayCid: {
		// Note: since Dart 3.7, Ojbect Pool is mutable. so, Array is used too
		// Objects in Object Pool immutable, so only immutable array is used for array
		// Most of no type arguments in Object Pool are Argument Descriptor
		const auto& arr = dart::Array::Cast(obj);
		const auto arr_len = arr.Length();
		const auto typeArg = app.typeDb->FindOrAdd(arr.GetTypeArguments());
		// without type arguments, assume it is argument descriptor. show it even simple form is true.
		if (simpleForm && typeArg->Length() > 0)
			return std::format("List{}({})", typeArg->ToString(), arr_len);

		std::ostringstream ss;
		if (arr_len > 0) {
			// in ImmutableList here, only Dart type (native type is not used)
			auto arrPtr = dart::Array::DataOf(arr.ptr());
			for (intptr_t i = 0; i < arr_len; i++) {
				if (i != 0)
					ss << ", ";

				if (arrPtr->IsHeapObject()) {
					obj = arrPtr->Decompress(app.heap_base());
					ss << ObjectToString(obj, simpleForm, nestedObj, depth + 1);
				}
				else {
					obj = arrPtr->DecompressSmi();
					ss << std::hex << std::showbase << dart::Smi::Cast(obj).Value();
				}
				arrPtr++;
			}
		}
		return std::format("List{}({}) [{}]", typeArg->ToString(), arr_len, ss.str());
	}
#ifdef HAS_RECORD_TYPE
	case dart::kRecordCid: {
		const auto& record = dart::Record::Cast(obj);
		std::ostringstream ss;
		const auto type = app.typeDb->FindOrAdd(DartGetRecordType(record));
		ss << "Record" << type->ToString() << " = (";
		auto& field = dart::Object::Handle();
		const auto num_fields = record.num_fields();
		for (intptr_t i = 0; i < num_fields; i++) {
			if (i != 0) ss << ", ";
			field = record.FieldAt(i);
			ss << ObjectToString(field, simpleForm, nestedObj, depth + 1);
		}
		ss << ")";
		return ss.str();
	}
#endif
	case dart::kTypeArgumentsCid:
		return "TypeArguments: " + app.typeDb->FindOrAdd(dart::TypeArguments::RawCast(obj.ptr()))->ToString();
	case dart::kTypeCid:
		return "Type: " + app.typeDb->FindOrAdd(dart::Type::RawCast(obj.ptr()))->ToString();
#ifdef HAS_RECORD_TYPE
	case dart::kRecordTypeCid:
		return "RecordType: " + app.typeDb->FindOrAdd(dart::RecordType::RawCast(obj.ptr()))->ToString();
#endif
	case dart::kTypeParameterCid:
		return "TypeParameter: " + app.typeDb->FindOrAdd(dart::TypeParameter::RawCast(obj.ptr()))->ToString();
	case dart::kFunctionTypeCid:
		return "FunctionType: " + app.typeDb->FindOrAdd(dart::FunctionType::RawCast(obj.ptr()))->ToString();
#ifdef HAS_TYPE_REF
	case dart::kTypeRefCid:
#endif
	case dart::kTypeParametersCid:
		// might be in a Type but not in Object Pool directly
		return std::format("{} (ptr: {:#x})", obj.ToCString(), (uint64_t)obj.ptr());
	case dart::kFieldCid: {
		const auto& field = dart::Field::Cast(obj);
		return std::format("{} (offset: {:#x})", field.ToCString(), field.TargetOffset());
	}
	case dart::kConstMapCid: {
		auto& map = dart::Map::Cast(obj);
		const auto typeArg = app.typeDb->FindOrAdd(map.GetTypeArguments());
		if (simpleForm)
			return std::format("Map{}({})", typeArg->ToString(), map.Length());

		std::ostringstream ss;
		std::string indent(depth * 2 + 2, ' ');
		ss << std::format("Map{}({}) {{\n", typeArg->ToString(), map.Length());
		dart::Map::Iterator iter(map);
		auto& key = dart::Object::Handle();
		auto& val = dart::Object::Handle();
		int cnt = 0;
		while (iter.MoveNext()) {
			if (cnt++) ss << ",\n";
			key = iter.CurrentKey();
			val = iter.CurrentValue();
			// key always be simple form
			ss << indent << ObjectToString(key, true, false, depth + 1) << ": " << ObjectToString(val, simpleForm, nestedObj, depth + 1);
		}
		if (cnt) ss << "\n";
		ss << std::string(depth * 2, ' ') << "}";
		return ss.str();
	}
	case dart::kConstSetCid: {
		auto& set = dart::Set::Cast(obj);
		const auto typeArg = app.typeDb->FindOrAdd(set.GetTypeArguments());
		if (simpleForm)
			return std::format("Set{}({})", typeArg->ToString(), set.Length());

		std::ostringstream ss;
		ss << std::format("Set{}({}) {{ ", typeArg->ToString(), set.Length());
		dart::Set::Iterator iter(set);
		auto& key = dart::Object::Handle();
		int cnt = 0;
		while (iter.MoveNext()) {
			if (cnt++)
				ss << ", ";
			key = iter.CurrentKey();
			ss << ObjectToString(key, simpleForm, nestedObj, depth + 1);
		}
		ss << " }";
		return ss.str();
	}
	case dart::kLibraryPrefixCid: {
		const auto& libPrefix = dart::LibraryPrefix::Cast(obj);
		const auto& name = dart::String::Handle(libPrefix.name());
		RELEASE_ASSERT(libPrefix.num_imports() == 1);
		// don't know what importer is
		//const auto& importer = dart::Library::Handle(libPrefix.importer());
		const auto& imports = dart::Array::Handle(libPrefix.imports());
		const auto& importObj = dart::Object::Handle(imports.At(0));
		RELEASE_ASSERT(importObj.GetClassId() == dart::kNamespaceCid);
		const auto& ns = dart::Namespace::Cast(importObj);
		const auto& lib = dart::Library::Handle(ns.target());
		const auto& libName = dart::String::Handle(lib.url());
		return std::format("LibraryPrefix: {}, target lib: {} ({})", name.ToCString(), libName.ToCString(), lib.toplevel_class().untag()->id());
	}
	case dart::kInt32x4Cid: {
		const auto& simd = dart::Int32x4::Cast(obj);
		return std::format("Int32x4: ({}, {}, {}, {})", simd.x(), simd.y(), simd.z(), simd.w());
	}
	case dart::kFloat32x4Cid: {
		const auto& simd = dart::Float32x4::Cast(obj);
		return std::format("Float32x4: ({}, {}, {}, {})", simd.x(), simd.y(), simd.z(), simd.w());
	}
	case dart::kFloat64x2Cid: {
		const auto& simd = dart::Float64x2::Cast(obj);
		return std::format("Float64x2: ({}, {})", simd.x(), simd.y());
	}
	case dart::kInstanceCid:
		return std::format("Obj!Object@{:x}", (uint32_t)(intptr_t)obj.ptr());
	// TODO: enum subclass
	}

	// many cids are instance. handling them after special classes.
	ASSERT(obj.IsInstance());

	if (cid < dart::kNumPredefinedCids) {
		FATAL("Unhandle internal class %s (%ld)", app.GetClass(cid)->Name().c_str(), cid);
	}

	// TODO: print library and package prefix
	knownObjectPtrs.insert((intptr_t)obj.ptr());
	return dumpInstance(obj, simpleForm, nestedObj, depth);
}

std::string DartDumper::dumpInstance(dart::Object& obj, bool simpleForm, bool nestedObj, int depth)
{
	auto dartCls = app.classes[obj.GetClassId()];
	ASSERT(dartCls->Id() >= dart::kNumPredefinedCids);

	std::string closeIndent(depth * 2, ' ');
	std::string indent(closeIndent.length() + 2, ' ');

	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	DartType* dtype = app.typeDb->FindOrAdd(*dartCls, dart::Instance::Cast(obj));
	if (simpleForm || (!nestedObj && depth > 0)) {
		return std::format("Obj!{}@{:x}", dtype->ToString(), (uint32_t)(intptr_t)obj.ptr());
	}

	std::vector<DartClass*> parents;
	auto superCls = dartCls->Parent();
	while (superCls->Id() != dart::kInstanceCid) {
		parents.push_back(superCls);
		superCls = superCls->Parent();
	}

	std::ostringstream ss;
	int fieldCnt = 0;
	ss << std::format("Obj!{}@{:x} : {{\n", dtype->ToString(), (uint32_t)(intptr_t)obj.ptr());
	auto offset = dart::Instance::NextFieldOffset();
	for (auto parent : parents | std::views::reverse) {
		if (offset < parent->Size()) {
			// parent fields depth MUST increment by 2 because 1 is for "Super!..."
			auto txt = dumpInstanceFields(obj, *parent, ptr, offset, simpleForm, nestedObj, depth + 2);
			offset = parent->Size();
			if (!txt.empty()) {
				if (fieldCnt++)
					ss << ",\n";
				ss << indent << "Super!" << parent->FullName() << " : {\n";
				ss << txt << "\n";
				ss << indent << "}";
			}
		}
	}

	auto fieldTxt = dumpInstanceFields(obj, *dartCls, ptr, offset, simpleForm, nestedObj, depth + 1);
	if (!fieldTxt.empty()) {
		if (fieldCnt++)
			ss << ",\n";
		ss << fieldTxt;
	}
	if (fieldCnt)
		ss << "\n";
	ss << closeIndent << "}";

	return ss.str();
}

std::string DartDumper::dumpInstanceFields(dart::Object& obj, DartClass& dartCls, intptr_t ptr, intptr_t offset, bool simpleForm, bool nestedObj, int depth)
{
	std::stringstream ss;
	std::string indent(depth * 2, ' ');

	const auto bitmap = dartCls.UnboxedFieldsBitmap();
	while (offset < dartCls.Size()) {
		std::string txtField;
		// TODO: match the offset to field name if possible
		if (bitmap.Get(offset / dart::kCompressedWordSize)) {
			// AOT uses native integer if it is less than 31 bits (compressed pointer)
			// integer (4/8 bytes) or double (8 bytes)
			if (dart::kCompressedWordSize == 4)
				RELEASE_ASSERT(bitmap.Get((offset + dart::kCompressedWordSize) / dart::kCompressedWordSize));
			auto p = reinterpret_cast<uint64_t*>(ptr + offset);
			// it is rare to find integer that larger than 0x1000_0000_0000_0000
			if (*p <= 0x1000000000000000 || *p >= 0xffffffffffff0000) {
				txtField = std::format("off_{:x}: int({:#x})", offset, *p);
			}
			else {
				txtField = std::format("off_{:x}: double({})", offset, *((double*)p));
			}
			offset += dart::kCompressedWordSize;
		}
		else if (offset != dartCls.TypeArgumentsOffset()) {
			// compressed object ptr
			auto p = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
			if (*p != dart::CompressedObjectPtr(nullptr)) {
				if (p->IsHeapObject()) {
					auto objPtr2 = p->Decompress(app.heap_base());
					if (objPtr2 != nullptr && objPtr2.GetClassId() != dart::kNullCid) {
						obj = objPtr2;
						if (simpleForm || objPtr2.GetClassId() < dart::kNumPredefinedCids)
							txtField = std::format("off_{:x}: {}", offset, ObjectToString(obj, simpleForm, nestedObj, depth));
						else
							txtField = std::format("off_{:x}_{}", offset, ObjectToString(obj, simpleForm, nestedObj, depth));
					}
				}
				else {
					obj = p->DecompressSmi();
					txtField = std::format("off_{:x}_Smi: {:#x}", offset, dart::Smi::Cast(obj).Value());
				}
			}
		}
		offset += dart::kCompressedWordSize;

		if (!txtField.empty()) {
			if (ss.tellp() != 0)
				ss << ",\n";
			ss << indent << txtField;
		}
	}

	return ss.str();
}

std::string DartDumper::getPoolObjectDescription(intptr_t offset, bool simpleForm, bool nestedObj)
{
	const auto& pool = app.GetObjectPool();
	intptr_t idx = dart::ObjectPool::IndexFromOffset(offset);
	auto objType = pool.TypeAt(idx);
	// see how the EntryType is handled from vm/object_service.cc - ObjectPool::PrintJSONImpl()
	if (objType == dart::ObjectPool::EntryType::kTaggedObject) {
		auto& obj = dart::Object::Handle(pool.ObjectAt(idx));
		if (obj.IsUnlinkedCall()) {
			// since Dart 3.10, target type might be kTaggedObject
			auto unlinkTargetType = pool.TypeAt(idx + 1);
			if (unlinkTargetType == dart::ObjectPool::EntryType::kImmediate) {
				const auto imm = pool.RawValueAt(idx + 1);
				auto dartFn = app.GetFunction(imm - app.base());
				if (dartFn != nullptr) {
					return std::format("[pp+{:#x}] UnlinkedCall: {:#x} - {}", offset, dartFn->Address(), dartFn->FullName().c_str());
				}
				else {
					return std::format("[pp+{:#x}] UnlinkedCall: {:#x} - [unknown function]", offset, imm - app.base());
				}
			}
			else {
				ASSERT(unlinkTargetType == dart::ObjectPool::EntryType::kTaggedObject);
				auto& obj2 = dart::Object::Handle(pool.ObjectAt(idx + 1));
				return std::format("[pp+{:#x}] UnlinkedCall: {}", offset, ObjectToString(obj2, simpleForm, nestedObj));
			}
		}
		return std::format("[pp+{:#x}] {}", offset, ObjectToString(obj, simpleForm, nestedObj));
	}
	else if (objType == dart::ObjectPool::EntryType::kImmediate) {
		dart::uword imm = pool.RawValueAt(idx);
		if (auto dartFn = app.FunctionStartingAt(imm - app.base())) {
			return std::format("[pp+{:#x}] IMM: {:#x} - {}", offset, dartFn->Address(), dartFn->FullName().c_str());
		}
		if (imm <= 0x1000000000000000 || imm >= 0xffffffffffff0000) {
			return std::format("[pp+{:#x}] IMM: {:#x}", offset, imm);
		}
		else {
			return std::format("[pp+{:#x}] IMM: double({}) from {:#x}", offset, *((double*)&imm), imm);
		}
	}
	else if (objType == dart::ObjectPool::EntryType::kNativeFunction) {
		auto pc = pool.RawValueAt(idx);
		uintptr_t start = 0;
		auto name = dart::NativeSymbolResolver::LookupSymbolName(pc, &start);
		if (name != NULL) {
			auto txt = std::format("[pp+{:#x}] NativeFn: {} at {:#x}", offset, name, pc);
			dart::NativeSymbolResolver::FreeSymbolName(name);
			return txt;
		}
		else {
			return std::format("[pp+{:#x}] NativeFn: [no name] at {:#x}", offset, pc);
		}
	}
	else {
		throw std::runtime_error(std::format("unknown pool object type: {}", (int)objType).c_str());
	}
}

void DartDumper::DumpObjectPool(const char* filename)
{
	std::ofstream of(filename);
	const auto& pool = app.GetObjectPool();
	intptr_t num = pool.Length();

	const auto& rawObj = pool.ptr()->untag();
	const auto raw_addr = dart::UntaggedObject::ToAddr(rawObj);
	of << std::format("pool heap offset: {:#x}\n", raw_addr - app.heap_base());

	for (intptr_t i = 0; i < num; i++) {
		// offset here is from ObjectPool pointer subtracted by kHeapObjectTag
		// add 1 to make the offset value same as offset in compiled code
		intptr_t offset = dart::ObjectPool::OffsetFromIndex(i);
		auto txt = getPoolObjectDescription(offset + 1, false, true);
		of << txt << "\n";
		if (txt.compare(txt.find(']'), 15, "] UnlinkedCall:") == 0)
			i++;
	}
}

void DartDumper::DumpObjectPoolXref(const char* filename)
{
	// pool slot offset (same value as in the code) -> loads, contiguous per function
	std::map<intptr_t, std::vector<std::pair<DartFunction*, uint64_t>>> xrefs;

	for (auto dartLib : app.libs) {
		for (auto dartCls : dartLib->classes) {
			for (auto dartFn : dartCls->Functions()) {
				auto analyzed = dartFn->GetAnalyzedData();
				if (analyzed == nullptr)
					continue;
				for (auto& asmText : analyzed->asmTexts.Data()) {
					if (asmText.dataType == AsmText::PoolOffset)
						xrefs[asmText.poolOffset].emplace_back(dartFn, asmText.addr);
				}
			}
		}
	}

	std::ofstream of(filename);
	of << "object pool cross-reference: each slot is followed by the functions that load it\n";
	of << "only slots loaded by at least one analyzed function are listed\n";
	of << "a string assembled at runtime is not a single slot and does not appear here\n\n";

	for (const auto& [offset, refs] : xrefs) {
		auto preview = getPoolObjectDescription(offset, true);
		constexpr size_t kMaxPreview = 120;
		if (preview.length() > kMaxPreview)
			preview = preview.substr(0, kMaxPreview) + "...";
		of << preview << "\n";

		DartFunction* lastFn = nullptr;
		for (const auto& [fn, codeAddr] : refs) {
			if (fn != lastFn) {
				if (lastFn != nullptr)
					of << "\n";
				of << std::format("    {} (fn={:#x}) at {:#x}", fn->FullName(), fn->Address(), codeAddr);
				lastFn = fn;
			}
			else {
				of << std::format(", {:#x}", codeAddr);
			}
		}
		of << "\n\n";
	}
}

void DartDumper::DumpObjects(const char* filename)
{
	std::ofstream of(filename);

	auto& obj = dart::Object::Handle();
	for (auto objPtr : knownObjectPtrs) {
		obj = dart::ObjectPtr(objPtr);
		const bool simpleForm = false;
		const bool nestedObj = true;
		of << dumpInstance(obj, simpleForm, nestedObj, 0);
		of << "\n\n";
	}
}

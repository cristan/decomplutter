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
#include "ArrayLiterals.h"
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

ReturnValueRender constantObjectRender(const VarInstance& constant, DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId);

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

// Dart code, the classes of the types it was written from, the top-level functions it calls, and the top-level variables it reads.
struct DartCode {
	std::string text;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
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

// Returns the Dart type a function returns, read from what produces the value at each of its returns.
// A null among the values makes the type nullable.
// Returns nothing when a returned value shows no type, or the values show more than one,
// or only null, or when the function has no return.
// Also nothing for a function with a jump to another function, whose result it returns without a return of its own.
// Nor for an async or generator function, whose returns hand values to its suspension instead of its caller:
// such a function calls one of the Init stubs that set up its suspension.
// Nor when d0 was written after r0 on the way to a return, which may also just be scratch work after r0 got the value.
std::optional<DartCode> inferredReturnType(const std::vector<std::unique_ptr<ILInstr>>& il_insns,
	const std::vector<MachineInstr>& machineInstrs, const FunctionCfg& cfg, const SsaReachingDefs& reaching, FnParams& params, DartTypeDb& typeDb)
{
	static const std::set<std::string> suspensionInits{ "InitAsync", "InitAsyncStar", "InitSyncStar" };
	std::set<uint64_t> callAddrs;
	for (const auto& il : il_insns) {
		auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il.get())->GetFunction() : nullptr;
		if (il->Kind() == ILInstr::InitAsync || (callee != nullptr && callee->IsStub() && suspensionInits.contains(callee->Name())))
			return std::nullopt;
		if (il->Kind() == ILInstr::Call)
			callAddrs.insert(il->Start());
	}
	for (const auto& instr : machineInstrs)
		if (instr.id == ARM64_INS_B && callAddrs.contains(instr.addr))
			return std::nullopt;

	std::map<std::string, std::set<const DartClass*>> classesOfType;
	bool returnsNull = false;
	for (const auto& il : il_insns) {
		if (il->Kind() != ILInstr::Return)
			continue;
		if (D0WrittenLast(cfg, machineInstrs, il->Start()))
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

// Returns whether a function is an extension type's constructor,
// which the compiler names like `JStaticMethodId|constructor#_`, or `_AxisSize|constructor#` without a name of its own.
bool isExtensionTypeConstructor(const dart::Function& func)
{
	return func.is_extension_type_member() && std::string(dart::String::Handle(func.name()).ToCString()).find("|constructor#") != std::string::npos;
}

// Returns whether a function is named after its class, like obfuscated Aves's `tT` or `tgc.prk`, which only a constructor is.
bool isNamedAfterItsClass(const DartFunction& dartFn)
{
	const auto& name = dartFn.Name();
	const auto& className = dartFn.Class().Name();
	return name == className || name.starts_with(className + ".");
}

// Returns whether dart/ writes a constructor of the class, other than its FieldsConstructor.
bool hasConstructorFunction(DartClass& dartCls)
{
	return std::ranges::any_of(dartCls.Functions(), [](const DartFunction* dartFn) { return dartFn->Size() > 0 && isNamedAfterItsClass(*dartFn); });
}

// Returns the name of a class's FieldsConstructor: `FR.fromFields` when dart/ writes another constructor `FR`.
std::string fieldsConstructorName(DartClass& dartCls)
{
	const bool isNameTaken = std::ranges::any_of(dartCls.Functions(),
		[&](const DartFunction* dartFn) { return dartFn->Size() > 0 && dartFn->Name() == dartCls.Name(); });
	return dartCls.Name() + (isNameTaken ? ".fromFields" : "");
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

bool isAnonymous(const DartFunction& closure)
{
	return closure.Name() == "<anonymous closure>";
}

std::string closureName(const DartFunction& closure)
{
	return isAnonymous(closure) ? std::format("closure_{:#x}", closure.Address()) : closure.Name();
}

std::string dynamicParameters(int count)
{
	std::string params;
	for (int i = 0; i < count; ++i)
		params += std::format("{}dynamic arg{}", i == 0 ? "" : ", ", i);
	return params;
}

// What a function whose type the app lost shows of its explicit parameters.
struct ParametersInRegisters {
	int count;
	bool mayHaveMore;
};

ParametersInRegisters explicitParameters(DartFunction& dartFn)
{
	const auto registers = ExplicitParameterRegisters(dartFn);
	return registers ? ParametersInRegisters{ (int)registers->size(), !PossibleFurtherArgumentRegisters(dartFn).empty() } : ParametersInRegisters{ 0, true };
}

// Returns the parameters of a function whose type the app lost: those it reads from registers, and those that its decompiled body names.
std::string parametersWithoutType(int registerParamCount, const std::optional<DecompiledBody>& decompiledBody, bool mayHaveMoreParameters)
{
	int paramCount = registerParamCount;
	static const std::regex argReference(R"(\barg(\d+)\b)");
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			for (std::sregex_iterator it(statement.begin(), statement.end(), argReference), end; it != end; ++it)
				paramCount = std::max(paramCount, std::stoi((*it)[1].str()) + 1);
	if (paramCount == 0)
		return "/* unknown parameters */";
	return std::format("[{}]{}", dynamicParameters(paramCount), mayHaveMoreParameters ? " /* other parameters unknown */" : "");
}

bool isNameableOutsideItsLibrary(const DartClass& dartCls, bool isObfuscated);

std::optional<DartCode> parametersWithOptionalOnes(DartFunction& dartFn, bool isObfuscated)
{
	const auto fixedCount = DeclaredFixedParameterCount(dartFn);
	if (!fixedCount)
		return std::nullopt;
	const auto& params = dartFn.GetAnalyzedData()->params;
	const auto isNameable = [&](const DartClass* dartCls) { return &dartCls->Library() == &dartFn.Class().Library() || isNameableOutsideItsLibrary(*dartCls, isObfuscated); };
	std::string fixed;
	for (int i = 0; i < *fixedCount; ++i)
		fixed += std::format("{}dynamic arg{}", fixed.empty() ? "" : ", ", i);
	DartCode optional;
	for (int i = params.numFixedParam; i < params.NumParam(); ++i) {
		const auto& param = params.params[i];
		optional.text += std::format("{}{}dynamic {}", optional.text.empty() ? "" : ", ", param.isRequired ? "required " : "", params.isNamedParam ? param.name : params.ArgName(i));
		if (!param.val)
			continue;
		const auto defaultValue = RenderConstant(param.val.get());
		if (defaultValue.grounded && std::ranges::all_of(defaultValue.namedClasses, isNameable)) {
			optional.text += " = " + defaultValue.text;
			optional.namedClasses.insert(defaultValue.namedClasses.begin(), defaultValue.namedClasses.end());
		}
		else
			optional.text += std::format(" /* = {} */", param.val->ToString());
	}
	if (!params.isNamedParam)
		return dartCodeOf(std::format("[{}{}{}]", fixed, fixed.empty() ? "" : ", ", optional.text), { optional });
	return dartCodeOf(std::format("{}{}{{{}}}", fixed, fixed.empty() ? "" : ", ", optional.text), { optional });
}

// Returns the first line of a function's Dart source,
// such as `int area(int arg0, int arg1)` for the test app's area function.
// A return type the compiled app lost is inferredType, the type the function's code shows it returns, when it shows one.
// Other types the app lost, and types that ToDartSyntax returns nothing for, such as type parameters the code can't name, become `dynamic`.
// An instance method, getter or operator is written without that `dynamic` return type,
// so that Dart gives it the return type of the member it overrides, if any, like `bool` for an operator `==`.
// The first line of a generic function declares its type parameters when canDeclareTypeParameters says it can,
// like `static Iterable<R> mapIndexed<E, R>(List<E> arg0, R Function(int, E) arg1)` for package:collection's mapIndexed.
// When the app lost all of a function's types, and its tear-off doesn't have them either, its parameters are dynamic:
// as many as numStackParamsFromCallers gives, without the implicit one, and otherwise those parametersWithoutType writes,
// but at least numParamsOfSelector, except for setters and operators, whose number of parameters Dart fixes.
// A function without a Function object is named after its address, like `fn_0x451e94`.
// A closure's first line is that of a local function, named after its address when the closure is anonymous, like LocalSend's `closure_0xb79f78`.
// A field initializer's first line declares its field, like LocalSend's `late final StateProvider<bool> sleepProvider`.
// Returns nothing for code without Dart source of its own, such as tear-offs, field accessors and the compiler's dispatchers,
// with the exception of a function that only exists as its tear-off, whose first line is that function's,
// and a constructor's that of a factory, like obfuscated Aves's `factory tT()`.
// An extension or extension type member is the static function the compiler makes of it,
// except that an extension's instance getter, such as LocalSend's `IterableDoubleExtension.sum`, is a getter,
// and the type parameters of a generic extension are among those of the method, like `E` of mapIndexed's `ListExtensions<E>`,
// which keeps a generic extension's getter a static method.
// For now, it returns nothing for names that aren't Dart, for extension members whose names lost their extension, as in obfuscated apps,
// and for a function declaring type parameters with a bound that ToDartSyntax returns nothing for.
std::optional<DartCode> dartSignature(DartFunction& dartFn, bool onlyExistsAsTearOff, const std::optional<DecompiledBody>& decompiledBody,
	const std::optional<DartCode>& inferredType, std::optional<int> numStackParamsFromCallers, int numParamsOfSelector, DartTypeDb& typeDb, bool isObfuscated)
{
	DartCode returnType = inferredType.value_or(DartCode{ "dynamic" });
	if (dartFn.Ptr() == dart::Function::null()) {
		const auto params = parametersWithOptionalOnes(dartFn, isObfuscated).value_or(DartCode{ parametersWithoutType(explicitParameters(dartFn).count, decompiledBody, true) });
		return dartCodeOf(std::format("{} fn_{:#x}({})", returnType.text, dartFn.Address(), params.text), { returnType, params });
	}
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
			scope.functionTypeParams[base + i] = TypeParameterName(typeParams, i);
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
			typeParamList.text += std::format("{}{}{}", i == 0 ? "<" : ", ", TypeParameterName(typeParams, i),
				bound->text == "Object?" ? "" : " extends " + bound->text);
			typeParamList.namedClasses.merge(bound->namedClasses);
		}
		typeParamList.text += ">";
	}
	auto inRegisters = sig.IsNull() ? explicitParameters(dartFn) : ParametersInRegisters{};
	inRegisters.count = std::max(inRegisters.count, numParamsOfSelector);
	const auto withOptionalOnes = sig.IsNull() && kind != dart::UntaggedFunction::kSetterFunction ? parametersWithOptionalOnes(dartFn, isObfuscated) : std::nullopt;
	DartCode params = withOptionalOnes ? *withOptionalOnes : DartCode{ kind == dart::UntaggedFunction::kSetterFunction ? "dynamic arg0"
		: numStackParamsFromCallers ? dynamicParameters(*numStackParamsFromCallers - (int)func.NumImplicitParameters())
		: parametersWithoutType(inRegisters.count, decompiledBody, inRegisters.mayHaveMore || !(kind == dart::UntaggedFunction::kRegularFunction && func.is_static())) };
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
	const auto returnTypePrefix = !func.is_static() && returnType.text == "dynamic" ? "" : returnType.text + " ";
	switch (kind) {
	case dart::UntaggedFunction::kGetterFunction:
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}get {}", staticPrefix, returnTypePrefix, name), { returnType });
	case dart::UntaggedFunction::kSetterFunction:
		if (!name.ends_with('=') || !Util::IsDartIdentifier(name.substr(0, name.size() - 1)))
			return std::nullopt;
		return dartCodeOf(std::format("{}set {}({})", staticPrefix, name.substr(0, name.size() - 1), params.text), { params });
	case dart::UntaggedFunction::kClosureFunction: {
		const auto localName = closureName(dartFn);
		if (!Util::IsDartIdentifier(localName))
			return std::nullopt;
		return dartCodeOf(std::format("{} {}{}({})", returnType.text, localName, typeParamList.text, params.text), { returnType, typeParamList, params });
	}
	case dart::UntaggedFunction::kFieldInitializer: {
		const auto& field = dart::Field::Handle(zone, func.accessor_field());
		const std::string fieldName = member ? member->name : field.UserVisibleNameCString();
		if (!Util::IsDartIdentifier(fieldName))
			return std::nullopt;
		const auto fieldType = dartTypeOrDynamic(field.type(), typeDb, scope);
		return dartCodeOf(std::format("{}{}{}{} {}", staticPrefix, field.is_late() ? "late " : "", field.is_final() ? "final " : "",
			fieldType.text, fieldName), { fieldType });
	}
	default:
		if (isDeclaredAsExtensionGetter(dartFn)) {
			if (!Util::IsDartIdentifier(name))
				return std::nullopt;
			return dartCodeOf(std::format("{} get {}", returnType.text, name), { returnType });
		}
		if (const auto op = dartOperator(name)) {
			// Dart fixes each operator's number of parameters, and requires `[]=` to return void.
			if (sig.IsNull() && name == "[]=")
				return DartCode{ "void operator []=(dynamic arg0, dynamic arg1)" };
			if (sig.IsNull())
				params = DartCode{ name == "unary-" || name == "~" ? "" : "dynamic arg0" };
			return dartCodeOf(std::format("{}operator {}({})", returnTypePrefix, *op, params.text), { returnType, params });
		}
		if (!Util::IsDartIdentifier(name))
			return std::nullopt;
		return dartCodeOf(std::format("{}{}{}{}({})", staticPrefix, returnTypePrefix, name, typeParamList.text, params.text), { returnType, typeParamList, params });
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

bool isNullableType(const std::string& typeText)
{
	return typeText == "dynamic" || typeText.ends_with('?');
}

// Returns how the commented asm refers to a field:
// an instance field by its offset in the object, a static field by its offset in the static field table.
std::string dartFieldComment(const dart::Field& field)
{
	return field.is_static() ? std::format("offset: {:#x}", field.TargetOffset()) : std::format("field_{:x}", field.TargetOffset());
}

bool isKnownOnlyFromConstants(const DartField* dartField)
{
	return dartField->Ptr() == nullptr && !dartField->IsStatic();
}

// Returns the type of a field known only from constant objects: that of their values, nullable when one is null.
// Values of different types make it `double` or `num` when they are ints and doubles, and `dynamic` otherwise.
DartCode typeOfConstantValues(const DartField& dartField)
{
	std::map<std::string, DartCode> types;
	for (const auto* valueType : dartField.ValueTypes()) {
		auto type = dartTypeOfValue(*valueType);
		types.emplace(type.text, std::move(type));
	}
	// The bits of a small double, such as 0.0, look like those of an int.
	if (types.size() == 2 && types.contains("int") && types.contains("double"))
		types = { { "", DartCode{ dartField.cls.UnboxedFieldsBitmap().Get(dartField.Offset() / dart::kCompressedWordSize) ? "double" : "num" } } };
	if (types.size() != 1)
		return DartCode{ "dynamic" };
	auto type = types.begin()->second;
	if (dartField.cls.HasNullValue((int32_t)dartField.Offset()) && !isNullableType(type.text))
		type.text += "?";
	return type;
}

// Returns a field's type. That of a field known only from constant objects is the type of their values,
// or `dynamic` when one of constructorCalls passes the field, as it can pass a value of another type.
DartCode dartFieldType(const DartField& dartField, const std::vector<std::set<int32_t>>& constructorCalls, DartTypeDb& typeDb)
{
	if (isKnownOnlyFromConstants(&dartField)) {
		const auto passesField = [&](const auto& passedFields) { return passedFields.contains((int32_t)dartField.Offset()); };
		if (std::ranges::any_of(constructorCalls, passesField))
			return DartCode{ "dynamic" };
		auto type = typeOfConstantValues(dartField);
		if (!constructorCalls.empty() && !isNullableType(type.text))
			type.text += "?";
		return type;
	}
	if (dartField.Ptr() == nullptr)
		return DartCode{ "dynamic" };
	return dartTypeOrDynamic(dart::Field::Handle(dartField.Ptr()).type(), typeDb, DartTypeScope{ &dartField.cls });
}

// Returns a field's declaration, such as `late Offset _offset; // field_14` for LocalSend's _InitialSlideTransitionState.
// An instance field without a Field object is only known from the values the app's constant objects hold in it,
// so it is final, and named after its offset, like `final bool field_10;`.
// A static field without one is declared with its initial value, like `dynamic static_b34 = false; // offset: 0xb34` for obfuscated LocalSend.
// For now, returns nothing for fields of extensions, whose names, like LocalSend's `ContextRefExt._refCollection`, aren't Dart.
std::optional<DartCode> dartFieldDeclaration(const DartField& dartField, const DartCode& type)
{
	if (isKnownOnlyFromConstants(&dartField))
		return dartCodeOf(std::format("final {} field_{:x};", type.text, dartField.Offset()), { type });
	if (dartField.Ptr() == nullptr)
		return dartCodeOf(std::format("{} {} = {}; // offset: {:#x}", type.text, dartField.Name(), dartField.InitialValue(), dartField.Offset()), { type });
	if (!Util::IsDartIdentifier(dartField.Name()))
		return std::nullopt;
	const auto& field = dart::Field::Handle(dartField.Ptr());
	return dartCodeOf(std::format("{}{}{}{} {}; // {}", dartField.IsStatic() && !dartField.cls.IsTopClass() ? "static " : "", dartField.IsLate() ? "late " : "",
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

// The types after `extends` or `on`, after `with` and after `implements` in a class's header.
struct ClassHierarchy {
	std::optional<DartCode> superclass;
	std::vector<DartCode> mixins;
	std::vector<DartCode> interfaces;
};

// Returns what a class extends, mixes in and implements, such as `ScrollPositionWithSingleContext`, nothing and `PageMetrics`
// for the extended_image package's _PagePosition.
// Leaves out Object, what the class's library can't name, and the type arguments when the library can't name one of them.
// For now, also leaves out the classes after `on` when a mixin has more than one.
ClassHierarchy classHierarchy(const DartClass& dartCls, DartTypeDb& typeDb, bool isObfuscated)
{
	// An obfuscated app can have classes with the same name in different libraries.
	const auto hasNameOfOwnClass = [&](const DartClass& named) { return std::ranges::find(dartCls.Library().classes, named.Name(), &DartClass::Name) != dartCls.Library().classes.end(); };
	const auto isNameable = [&](const DartClass* named) {
		return &named->Library() == &dartCls.Library() || (isNameableOutsideItsLibrary(*named, isObfuscated) && !hasNameOfOwnClass(*named));
	};
	// For `extends A with B, C` the compiler makes a class that extends A and adds B, and one that extends that and adds C.
	// Those have the same type parameters as the class they are made for, or none.
	const auto* cls = &dartCls;
	const auto nameableType = [&](dart::TypePtr typePtr) -> std::optional<DartCode> {
		const auto& named = typeDb.FindOrAdd(typePtr)->Class();
		if (named.Id() == dart::kInstanceCid || !Util::IsDartIdentifier(named.Name()) || !isNameable(&named))
			return std::nullopt;
		const auto type = dartType(typePtr, typeDb, DartTypeScope{ cls, {}, &dartCls });
		return type && std::ranges::all_of(type->namedClasses, isNameable) ? *type : DartCode{ named.Name(), { &named } };
	};

	ClassHierarchy hierarchy;
	auto& interfaces = dart::Array::Handle();
	const auto interfaceAt = [&](intptr_t i) { return nameableType(dart::Type::RawCast(interfaces.At(i))); };
	for (;; cls = cls->Parent()) {
		interfaces = dart::Class::Handle(cls->Ptr()).interfaces();
		// The last interface of a class with a mixin is that mixin.
		const intptr_t numInterfaces = interfaces.Length() - (cls->Mixin() != nullptr);
		for (intptr_t i = 0; cls == &dartCls && i < numInterfaces; ++i)
			if (const auto interface = interfaceAt(i))
				hierarchy.interfaces.push_back(*interface);
		if (const auto mixin = cls->Mixin() != nullptr ? interfaceAt(numInterfaces) : std::nullopt)
			hierarchy.mixins.insert(hierarchy.mixins.begin(), *mixin);
		if (cls->Parent() == nullptr || !cls->Parent()->IsMadeForMixin())
			break;
	}
	if (cls->Parent() != nullptr)
		hierarchy.superclass = nameableType(dart::Class::Handle(cls->Ptr()).super_type());
	return hierarchy;
}

// Returns the opening lines of a class's Dart source: the class's head as comments,
// then a header such as `class MainApp {` for the test app's MainApp, `enum FileStatus {` for LocalSend's FileStatus
// or `abstract interface class Ref {` for the refena package's Ref.
// A generic class's header has its type parameters, like `abstract class _UnorderedEquality<E, T extends Iterable<E>> {` in package:collection.
// For now, returns nothing for the classes the compiler makes for mixins, whose names aren't Dart.
std::optional<DartCode> dartClassHeader(DartClass& dartCls, DartTypeDb& typeDb, bool isMixin, bool isObfuscated)
{
	if (dartCls.Ptr() == dart::Class::null() || !Util::IsDartIdentifier(dartCls.Name()))
		return std::nullopt;
	const auto& cls = dart::Class::Handle(dartCls.Ptr());
	const auto keyword = cls.is_enum_class() ? "enum" : isMixin ? std::string(cls.is_base_class() ? "base mixin" : "mixin") : std::format("{}{}{}class", cls.is_sealed() ? "sealed " : cls.is_abstract() ? "abstract " : "",
		cls.is_base_class() ? "base " : cls.is_interface_class() ? "interface " : cls.is_final() ? "final " : "", cls.is_mixin_class() ? "mixin " : "");
	DartCode typeParams;
	const auto& params = dart::TypeParameters::Handle(cls.type_parameters());
	for (intptr_t i = 0; !params.IsNull() && i < params.Length(); i++) {
		auto bound = dartType(params.BoundAt(i), typeDb, DartTypeScope{ &dartCls });
		typeParams.text += std::format("{}{}{}", i == 0 ? "<" : ", ", TypeParameterName(params, i),
			bound && bound->text != "Object?" ? " extends " + bound->text : "");
		if (bound)
			typeParams.namedClasses.merge(bound->namedClasses);
	}
	if (!typeParams.text.empty())
		typeParams.text += ">";
	auto header = typeParams;
	header.text = std::format("{}\n{} {}{}", classHeadComment(dartCls), keyword, dartCls.Name(), typeParams.text);
	const auto append = [&](std::string_view clause, const DartCode& type) {
		header.text += std::format("{}{}", clause, type.text);
		header.namedClasses.insert(type.namedClasses.begin(), type.namedClasses.end());
	};
	const auto hierarchy = classHierarchy(dartCls, typeDb, isObfuscated);
	if (hierarchy.superclass)
		append(isMixin ? " on " : " extends ", *hierarchy.superclass);
	for (const auto& mixin : hierarchy.mixins)
		append(&mixin == &hierarchy.mixins.front() ? " with " : ", ", mixin);
	for (const auto& interface : hierarchy.interfaces)
		append(&interface == &hierarchy.interfaces.front() ? " implements " : ", ", interface);
	header.text += " {\n";
	return header;
}

// Returns the Dart literal of the value an object holds at a field's offset, when the value is an int, a string, a bool or null.
// For now, returns nothing for a string with a zero character, whose text ToCString() ends at that character,
// and for a string that encodeDartString can't encode.
std::optional<std::string> fieldValueLiteral(dart::InstancePtr instance, const DartField& dartField, uintptr_t heapBase)
{
	const auto address = reinterpret_cast<uintptr_t>(instance.untag()) + dartField.Offset();
	if (dartField.cls.UnboxedFieldsBitmap().Get(dartField.Offset() / dart::kCompressedWordSize)) {
		if (typeOfConstantValues(dartField).text != "int")
			return std::nullopt;
		return std::to_string(*reinterpret_cast<int64_t*>(address));
	}
	const auto slot = *reinterpret_cast<dart::CompressedObjectPtr*>(address);
	const auto& value = dart::Object::Handle(slot.IsHeapObject() ? slot.Decompress(heapBase) : slot.DecompressSmi());
	return DartLiteral(value);
}

std::string dedentedByTwo(const std::string& text)
{
	std::istringstream lines(text);
	std::string result;
	for (std::string line; std::getline(lines, line);)
		result += line.substr(2) + "\n";
	return result;
}

// A function's Dart source without indentation, split where the source of the closures written inside it goes.
struct DartFunctionSource {
	std::string head;
	std::string body;
	std::set<const DartClass*> namedClasses;
	std::set<DartFunction*> namedFunctions;
	std::set<const DartField*> namedTopLevelVariables;
	// For a field initializer whose Dart only returns a value: its size and address, then the declaration of the field with that value,
	// such as `static late DateTimeEncoding encodingMode = DateTimeEncoding.utcIso8601String; // offset: 0xbb8`.
	std::optional<std::string> declarationWithValue;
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
	const std::optional<DecompiledBody>& decompiledBody, const std::string& asmBody, bool callsInitAsync)
{
	const auto commentedAsm = asmComments(asmBody);
	std::string statements;
	if (decompiledBody)
		for (const auto& statement : decompiledBody->statements)
			statements += Util::IndentedByTwo(statement);
	// Dart with calls whose arguments it can't write keeps the assembly, which shows those arguments.
	const auto body = !decompiledBody ? std::format("{}  {}\n", commentedAsm, UnimplementedStatement(dartFn.Address()))
		: statements.find(UnknownArguments) != std::string::npos ? commentedAsm + statements
		: statements;
	const auto& func = dart::Function::Handle(dartFn.Ptr());
	const bool isFieldInitializer = !func.IsNull() && func.kind() == dart::UntaggedFunction::kFieldInitializer;
	const auto fieldComment = isFieldInitializer ? dartFieldComment(dart::Field::Handle(func.accessor_field())) : "";
	const auto opening = isFieldInitializer ? "= (() { // " + fieldComment : "{";
	const auto marker = func.IsNull() ? (callsInitAsync ? " async" : "") : func.IsAsyncFunction() ? " async" : func.IsAsyncGenerator() ? " async*" : func.IsSyncGenerator() ? " sync*" : "";
	auto namedClasses = signature.namedClasses;
	if (decompiledBody)
		namedClasses.insert(decompiledBody->namedClasses.begin(), decompiledBody->namedClasses.end());
	const auto sizeAndAddress = std::format("\n// {:#x} bytes at {:#x}\n", dartFn.PayloadSize(), dartFn.Address());
	std::optional<std::string> declarationWithValue;
	if (isFieldInitializer && decompiledBody && statements.find(UnknownArguments) == std::string::npos
		&& decompiledBody->statements.size() == 1 && decompiledBody->statements[0].starts_with("return "))
		declarationWithValue = std::format("{}{} = {} // {}\n", sizeAndAddress, signature.text, decompiledBody->statements[0].substr(std::string_view("return ").size()), fieldComment);
	return { std::format("{}{}{} {}\n", sizeAndAddress, signature.text, marker, opening),
		body + (isFieldInitializer ? "})();\n" : "}\n"), namedClasses,
		decompiledBody ? decompiledBody->namedFunctions : std::set<DartFunction*>(),
		decompiledBody ? decompiledBody->namedTopLevelVariables : std::set<const DartField*>(), std::move(declarationWithValue) };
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

// Returns the closures that dart/ writes in the file of another library than their own.
// closures has the closures to write inside each function, which puts them in that function's file.
std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries(const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures)
{
	std::unordered_set<const DartFunction*> inOtherFiles;
	std::set<std::pair<const DartLibrary*, DartFunction*>> visited;
	const std::function<void(const DartLibrary*, DartFunction*)> visit = [&](const DartLibrary* fileLibrary, DartFunction* dartFn) {
		if (!visited.emplace(fileLibrary, dartFn).second)
			return;
		if (&dartFn->Class().Library() != fileLibrary)
			inOtherFiles.insert(dartFn);
		if (const auto it = closures.find(dartFn); it != closures.end())
			for (auto closure : it->second)
				visit(fileLibrary, closure);
	};
	for (auto parent : std::views::keys(closures))
		if (!isNonImplicitClosure(*parent))
			visit(&parent->Class().Library(), parent);
	return inOtherFiles;
}

// Returns the names of the closures written inside one function.
// Leaves out names that aren't Dart, such as `#ffiClosure9`, and names that several of the closures have.
std::unordered_map<const DartFnBase*, std::string> namesOfClosures(const std::vector<DartFunction*>& closures)
{
	std::unordered_map<const DartFnBase*, std::string> names;
	for (const auto* closure : closures) {
		const auto name = closureName(*closure);
		if (Util::IsDartIdentifier(name) && std::ranges::count(closures, name, [](const DartFunction* other) { return closureName(*other); }) == 1)
			names.emplace(closure, name);
	}
	return names;
}

// Returns the Dart with its use of the closure of the name replaced by the closure as a function expression,
// which starts like `(String arg0, String arg1) {` and has the comments before the closure's signature inside it.
std::string withClosureWrittenAtItsUse(const std::string& dart, const std::string& name, const std::string& closureSource)
{
	std::istringstream lines(closureSource);
	std::vector<std::string> comments;
	std::string firstLine;
	while (std::getline(lines, firstLine) && (firstLine.empty() || firstLine.starts_with("//")))
		if (!firstLine.empty())
			comments.push_back("  " + firstLine);
	std::vector<std::string> expressionLines{ firstLine.substr(firstLine.find(name) + name.size()) };
	expressionLines.insert(expressionLines.end(), comments.begin(), comments.end());
	for (std::string line; std::getline(lines, line);)
		expressionLines.push_back(line);
	std::smatch use;
	std::regex_search(dart, use, std::regex("\\b" + name + "\\b"));
	const auto lineStart = dart.rfind('\n', use.position()) + 1;
	const auto indentation = dart.substr(lineStart, dart.find_first_not_of(' ', lineStart) - lineStart);
	std::string expression = expressionLines.front();
	for (const auto& line : expressionLines | std::views::drop(1))
		expression += "\n" + (line.empty() ? "" : indentation + line);
	return use.prefix().str() + expression + use.suffix().str();
}

// Returns the Dart source of dartFn with the source of its closures inside it, and theirs inside them,
// leaving out a closure that dartFn is itself written inside.
// An anonymous closure that the Dart of dartFn names once is written where it is named, as a function expression.
// A field initializer whose closures are all written that way, and that only returns a value, is written as the declaration of its field with that value.
// A closure of another library than surroundingLibrary, the library of the code it is written inside,
// starts with a comment with the URL of its library, such as `// from library package:localsend_app/util/send_ignore.dart`.
DartCode sourceWithClosures(DartFunction* dartFn, const DartLibrary& surroundingLibrary, const std::unordered_map<DartFunction*, DartFunctionSource>& sources,
	const std::unordered_map<DartFunction*, std::vector<DartFunction*>>& closures, std::vector<DartFunction*> enclosing = {})
{
	const auto& source = sources.at(dartFn);
	const auto& library = dartFn->Class().Library();
	DartCode result{ "", source.namedClasses, source.namedFunctions, source.namedTopLevelVariables };
	auto body = source.body;
	auto declarationWithValue = source.declarationWithValue;
	std::string closuresText;
	enclosing.push_back(dartFn);
	if (const auto it = closures.find(dartFn); it != closures.end())
		for (auto closure : it->second)
			if (sources.contains(closure) && std::ranges::find(enclosing, closure) == enclosing.end()) {
				auto closureSource = sourceWithClosures(closure, library, sources, closures, enclosing);
				const auto name = closureName(*closure);
				const auto isUsedOnce = [&] {
					const std::regex use("\\b" + name + "\\b");
					return std::distance(std::sregex_iterator(body.begin(), body.end(), use), std::sregex_iterator()) == 1;
				};
				if (isAnonymous(*closure) && isUsedOnce()) {
					body = withClosureWrittenAtItsUse(body, name, closureSource.text);
					if (declarationWithValue)
						declarationWithValue = withClosureWrittenAtItsUse(*declarationWithValue, name, closureSource.text);
				}
				else
					closuresText += Util::IndentedByTwo(closureSource.text);
				result.namedClasses.merge(closureSource.namedClasses);
				result.namedFunctions.merge(closureSource.namedFunctions);
				result.namedTopLevelVariables.merge(closureSource.namedTopLevelVariables);
			}
	result.text = (&library == &surroundingLibrary ? "" : "\n// from library " + library.url)
		+ (declarationWithValue && closuresText.empty() ? *declarationWithValue : source.head + closuresText + body);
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
	// The class whose fields it declares, or null when it declares none.
	DartClass* classOfFields = nullptr;
	// The fields that a written initializer already declares.
	std::vector<dart::FieldPtr> initializedFields;
};

// Returns the URI to import the library at url from: package:flutter/<directory>.dart for a library in a directory of package:flutter/src/,
// such as package:flutter/widgets.dart for package:flutter/src/widgets/framework.dart, and url itself for others.
std::string uriToImport(const std::string& url)
{
	static const std::regex inSourceDirectory(R"(^package:flutter/src/([^/]+)/)");
	std::smatch directory;
	return std::regex_search(url, directory, inSourceDirectory) ? std::format("package:flutter/{}.dart", directory[1].str()) : url;
}

// Returns the names that the Dart file at path, of library, imports, by the URI it imports them from,
// such as `FavoriteDevice` from `../model/persistence/favorite_device.dart` for LocalSend's favorites.dart.
// The file imports each of namedClasses that is of another library: from the class's file when dart/ declares it,
// or otherwise, when its library is of the Dart or Flutter SDK, from the URI that uriToImport returns for it, unless that is dart:core,
// which every library imports. A directory of package:flutter/src/ is imported from the library Flutter has for it,
// because Flutter moves classes between the files of a directory from one version to the next.
// It also imports each of namedFunctions and namedTopLevelVariables that is of another library and has a public name:
// from its file when dart/ writes it as Dart, such as `fn_0xa55274` from recovered.dart,
// or otherwise, when it is of the SDK or Flutter, from the URI that uriToImport returns for its library.
// It imports none of dart:core, which every library imports, nor of a private library of the SDK.
// In an obfuscated app it imports no function or variable of the SDK, as the obfuscator renamed some of them.
// It doesn't import a name that two declarations among namedClasses, namedFunctions and namedTopLevelVariables have, which the code can't tell apart,
// counting the members of an extension as one, the extension, which their calls name,
// nor the name of a class the file declares,
// nor a class that isNameableOutsideItsLibrary says other libraries can't name, nor classes such as void and dynamic,
// which aren't in a library of the snapshot. In an obfuscated app, most of Flutter's libraries got renamed URLs, so dart/ declares their classes.
std::map<std::string, std::set<std::string>> importedNames(const std::filesystem::path& path, const DartLibrary& library,
	const std::set<const DartClass*>& namedClasses, const std::set<DartFunction*>& namedFunctions,
	const std::set<const DartField*>& namedTopLevelVariables, const std::unordered_map<const DartLibrary*, std::filesystem::path>& fileOfLibrary,
	const std::unordered_set<const DartClass*>& declaredClasses, const std::unordered_map<DartFunction*, DartFunctionSource>& dartSources, bool isObfuscated)
{
	const auto functionName = [](const DartFunction& fn) {
		if (fn.Ptr() == dart::Function::null())
			return std::format("fn_{:#x}", fn.Address());
		const auto member = dart::Function::Handle(fn.Ptr()).is_extension_member() ? extensionMember(fn.Name()) : std::nullopt;
		return member ? member->extension : fn.Name();
	};
	std::unordered_map<std::string, int> declarationsWithName;
	for (const auto dartCls : namedClasses)
		declarationsWithName[dartCls->Name()]++;
	std::set<std::pair<std::string, const DartLibrary*>> functionDeclarations;
	for (const auto fn : namedFunctions)
		functionDeclarations.emplace(functionName(*fn), &fn->Class().Library());
	for (const auto& name : std::views::keys(functionDeclarations))
		declarationsWithName[name]++;
	for (const auto variable : namedTopLevelVariables)
		declarationsWithName[variable->Name()]++;
	for (const auto dartCls : library.classes)
		if (declaredClasses.contains(dartCls) && !namedClasses.contains(dartCls))
			declarationsWithName[dartCls->Name()]++;

	std::map<std::string, std::set<std::string>> namesOfImport;
	for (const auto dartCls : namedClasses) {
		const auto& classLibrary = dartCls->Library();
		const auto& name = dartCls->Name();
		if (&classLibrary == &library || declarationsWithName.at(name) > 1 || !isNameableOutsideItsLibrary(*dartCls, isObfuscated))
			continue;
		if (const auto file = fileOfLibrary.find(&classLibrary); file != fileOfLibrary.end() && declaredClasses.contains(dartCls))
			namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
		else if (classLibrary.isInternal && classLibrary.ptr != nullptr && classLibrary.url != "dart:core")
			namesOfImport[uriToImport(classLibrary.url)].insert(name);
	}
	const auto importTopLevelName = [&](const std::string& name, const DartLibrary& declaringLibrary, bool isInDartFile) {
		if (&declaringLibrary == &library || name.starts_with('_') || declarationsWithName.at(name) > 1)
			return;
		if (const auto file = fileOfLibrary.find(&declaringLibrary); file != fileOfLibrary.end() && isInDartFile)
			namesOfImport[file->second.lexically_relative(path.parent_path()).generic_string()].insert(name);
		else if (declaringLibrary.isInternal && declaringLibrary.ptr != nullptr && declaringLibrary.url != "dart:core" && !declaringLibrary.url.starts_with("dart:_") && !isObfuscated)
			namesOfImport[uriToImport(declaringLibrary.url)].insert(name);
	};
	for (const auto fn : namedFunctions)
		importTopLevelName(functionName(*fn), fn->Class().Library(), dartSources.contains(fn));
	for (const auto variable : namedTopLevelVariables)
		importTopLevelName(variable->Name(), variable->cls.Library(), true);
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
		lines.push_back(std::format("final {} field_{:x};", typeOfConstantValues(*dartField).text, dartField->Offset()));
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
static bool readsR1AfterCall(const std::vector<MachineInstr>& machineInstrs, uint64_t callEnd)
{
	static const std::set<unsigned int> callsAndBranches{ ARM64_INS_B, ARM64_INS_BL, ARM64_INS_BLR, ARM64_INS_BR, ARM64_INS_RET,
		ARM64_INS_CBZ, ARM64_INS_CBNZ, ARM64_INS_TBZ, ARM64_INS_TBNZ };
	for (auto instr = std::ranges::lower_bound(machineInstrs, callEnd, {}, &MachineInstr::addr); instr != machineInstrs.end(); ++instr) {
		if (instr->reads[A64::Register::R1])
			return true;
		if (instr->writes[A64::Register::R1] || callsAndBranches.contains(instr->id))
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
		for (const auto& il : data->il_insns) {
			if (il->Kind() != ILInstr::Call)
				continue;
			auto* callee = static_cast<CallInstr*>(il.get())->GetFunction();
			if (callee == nullptr || callee->IsStub() || functions.contains(callee))
				continue;
			if (readsR1AfterCall(data->machineInstrs, il->End()))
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
		for (const auto& il : data->il_insns) {
			if (il->Kind() == ILInstr::GdtCall && readsR1AfterCall(data->machineInstrs, il->End()))
				selectors.insert(static_cast<GdtCallInstr*>(il.get())->Offset());
		}
	}
	return selectors;
}

// Returns whether an array has the shape of an arguments descriptor: four counts first and null last.
static bool isArgumentsDescriptor(const dart::Array& array)
{
	if (array.Length() < 5 || array.At(array.Length() - 1) != dart::Object::null())
		return false;
	for (intptr_t i = 0; i < 4; i++)
		if (!array.At(i).IsSmi())
			return false;
	return true;
}

// Returns how many arguments each function's callers pass on the stack, for the functions whose direct calls
// and calls through their dispatch table selector all pass the same number, and at least one.
// The type arguments that a call to a generic function passes in the stack slot above them don't count.
// A call that loads an arguments descriptor into r4 passes the number of arguments it gives.
// Another passes one for each stack slot up to the highest that it stores at SP after the previous call in address order,
// which leaves out those it passes in registers.
std::unordered_map<const DartFunction*, int> DartDumper::stackArgumentCounts()
{
	const auto& pool = app.GetObjectPool();
	std::unordered_map<int64_t, std::set<int>> countsOfSelector;
	std::unordered_map<const DartFnBase*, std::set<int>> countsOfCallee;
	for (auto* dartFn : std::views::values(app.functions)) {
		auto* data = dartFn->GetAnalyzedData();
		if (data == nullptr)
			continue;
		auto instr = data->machineInstrs.begin();
		int slotsStored = 0;
		auto& r4Descriptor = dart::Array::Handle();
		for (const auto& il : data->il_insns) {
			if (il->Kind() == ILInstr::GdtCall || il->Kind() == ILInstr::Call) {
				const int count = r4Descriptor.IsNull() ? slotsStored : (int)dart::ArgumentsDescriptor(r4Descriptor).Size();
				auto& counts = il->Kind() == ILInstr::GdtCall ? countsOfSelector[static_cast<GdtCallInstr*>(il.get())->Offset()]
					: countsOfCallee[static_cast<CallInstr*>(il.get())->GetFunction()];
				counts.insert(count);
			}
			else if (il->Kind() == ILInstr::LoadValue && il->GetRegisterLoad().reg == A64::Register::R4) {
				const auto storage = static_cast<LoadValueInstr*>(il.get())->GetValue().Storage();
				const auto& object = dart::Object::Handle(storage.kind == VarStorage::Pool ? pool.ObjectAt(dart::ObjectPool::IndexFromOffset(storage.offset)) : dart::Object::null());
				r4Descriptor = object.IsArray() && isArgumentsDescriptor(dart::Array::Cast(object)) ? dart::Array::Cast(object).ptr() : dart::Array::null();
			}
			else if (il->Kind() == ILInstr::MoveArgument) {
				auto* store = static_cast<MoveArgumentInstr*>(il.get());
				slotsStored = std::max(slotsStored, store->firstSlot + (int)store->srcRegs.size());
			}
			for (; instr != data->machineInstrs.end() && instr->addr < il->End(); ++instr)
				if (instr->id == ARM64_INS_BL || instr->id == ARM64_INS_BLR) {
					slotsStored = 0;
					r4Descriptor = dart::Array::null();
				}
		}
	}
	std::unordered_map<const DartFunction*, int> stackArgumentCountOfFunction;
	for (const auto* dartFn : std::views::values(app.functions)) {
		auto counts = countsOfCallee[dartFn];
		if (const auto selector = app.SelectorOffset(*dartFn)) {
			const auto& selectorCounts = countsOfSelector[*selector];
			counts.insert(selectorCounts.begin(), selectorCounts.end());
		}
		if (counts.size() == 1 && *counts.begin() != 0)
			stackArgumentCountOfFunction.emplace(dartFn, *counts.begin());
	}
	return stackArgumentCountOfFunction;
}

// Returns, by the offset that dispatch table calls add to the class id, the name of the getters or operators at that offset,
// for each offset where every method is a getter or an operator, and all have one name.
std::unordered_map<int64_t, std::string> DartDumper::dispatchGetterAndOperatorNames()
{
	std::unordered_map<int64_t, std::optional<std::string>> sharedNameOfSelector;
	for (auto* dartFn : std::views::values(app.functions)) {
		const auto selector = app.SelectorOffset(*dartFn);
		if (!selector)
			continue;
		const auto kind = dart::Function::Handle(dartFn->Ptr()).kind();
		const bool isGetter = kind == dart::UntaggedFunction::kGetterFunction || kind == dart::UntaggedFunction::kImplicitGetter;
		const bool isOperator = kind == dart::UntaggedFunction::kRegularFunction && !Util::IsDartIdentifier(dartFn->Name());
		const auto name = isGetter || isOperator ? std::optional(dartFn->Name()) : std::nullopt;
		if (const auto [known, isNew] = sharedNameOfSelector.try_emplace(*selector, name); !isNew && known->second != name)
			known->second = std::nullopt;
	}
	std::unordered_map<int64_t, std::string> names;
	for (const auto& [selector, name] : sharedNameOfSelector)
		if (name)
			names.emplace(selector, *name);
	return names;
}

struct FunctionCode {
	std::string asmComments;
	std::optional<DecompiledBody> decompiledBody;
	std::optional<DartCode> inferredType;
	// The number of parameters that the callers of a function whose type the app lost pass it on the stack, its implicit one included.
	std::optional<int> numStackParamsFromCallers;
	bool callsInitAsync = false;
};

// Returns the highest number of explicit parameters that any method is seen to take in registers,
// by the offset of its selector in the dispatch table and its name.
// Methods with the same selector override each other or the same method, like the `build` of two widgets,
// so their callers pass them the same arguments in registers, also when one of them doesn't read them.
// Selectors of unrelated classes can have the same offset, so the name is part of the key. Unrelated methods that share both are counted together.
std::map<std::pair<int64_t, std::string>, int> DartDumper::dispatchParameterCounts()
{
	std::map<std::pair<int64_t, std::string>, int> counts;
	for (auto* dartFn : std::views::values(app.functions))
		if (const auto selector = app.SelectorOffset(*dartFn)) {
			auto& count = counts[{ *selector, dartFn->Name() }];
			count = std::max(count, explicitParameters(*dartFn).count);
		}
	return counts;
}

#ifndef NO_CODE_ANALYSIS
// What decompiling a function reads about the whole app, and what decompiling every function collects.
struct DecompilationContext {
	bool isObfuscated;
	std::unordered_map<uint64_t, std::string> anchorsByAddress;
	std::unordered_set<DartFnBase*> withUnboxedRecordReturn;
	std::unordered_set<int64_t> selectorsWithUnboxedRecordReturn;
	std::unordered_map<const DartFunction*, int> stackArgumentCountOfFunction;
	std::unordered_map<int64_t, std::string> getterOrOperatorNameOfSelector;
	std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructorOfClassId;
	std::unordered_set<const DartFunction*> closuresInFilesOfOtherLibraries;
	std::unordered_map<const DartFunction*, std::unordered_map<const DartFnBase*, std::string>> closureNamesOfFunction;
	std::vector<std::string> exprContradictions;
	StructureStats structStats;
	EmitterStats emitStats;
};

// Returns the FieldsConstructor of each class whose name is a Dart identifier, by class id.
// For now, leaves out generic classes, whose type arguments aren't written.
std::unordered_map<uint32_t, FieldsConstructor> fieldsConstructors(const std::vector<DartLibrary*>& libs)
{
	std::unordered_map<uint32_t, FieldsConstructor> constructors;
	for (const auto* dartLib : libs) {
		for (auto* dartCls : dartLib->classes)
			if (dartCls->NumTypeParameters() == 0 && Util::IsDartIdentifier(dartCls->Name()))
				constructors.emplace(dartCls->Id(), FieldsConstructor{ dartCls, fieldsConstructorName(*dartCls) });
	}
	return constructors;
}

void printDecompilationStats(const std::vector<std::string>& exprContradictions, const StructureStats& structStats, const EmitterStats& emitStats)
{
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
	std::cerr << std::format("dart emitter: {} emitted-real ({} with calls, {} with stores, {} with branches), {} gate-pass\n",
		emitStats.emittedReal, emitStats.emittedWithCalls, emitStats.emittedWithStores, emitStats.emittedWithBranches, gatePass);
	std::cerr << std::format("  emitted-real kinds: literal={} double={} string={} param={} interpolation={} boxed={} field={} returned-call={} joined-value={} closure={}\n",
		emitStats.emittedLiteral, emitStats.emittedDouble, emitStats.emittedString, emitStats.emittedParam,
		emitStats.emittedInterpolation, emitStats.emittedBoxed, emitStats.emittedField, emitStats.emittedReturnedCall, emitStats.emittedJoinedValue, emitStats.emittedClosure);
	std::cerr << std::format("  rejects: branch={} call={} loop={} effectful={} unmodeled={} return-unrecovered={} return-unexpressible={} double-nonroundtrip={} string-unencodable={} unreachable-code={} unnameable-class={} irreducible={}\n",
		emitStats.rejectBranch, emitStats.rejectCall, emitStats.rejectLoop, emitStats.rejectEffectful, emitStats.rejectUnmodeled,
		emitStats.rejectReturnUnrecovered, emitStats.rejectReturnUnexpressible, emitStats.rejectDoubleNonRoundtrip, emitStats.rejectStringUnencodable,
		emitStats.rejectUnreachableCode, emitStats.rejectUnnameableClass, emitStats.rejectIrreducible);
}

FunctionCode DartDumper::functionCode(DartFunction* dartFn, DecompilationContext& context)
{
	std::ostringstream asmBody;
	std::optional<DecompiledBody> decompiledBody;
	std::optional<DartCode> inferredType;
	std::optional<int> numStackParamsFromCallers;
	bool callsInitAsync = false;
	// use as app is loaded at zero
	if (dartFn->Size() > 0) {
		auto& asmTexts = dartFn->GetAnalyzedData()->asmTexts.Data();
		const auto& machineInstrs = dartFn->GetAnalyzedData()->machineInstrs;
		auto& il_insns = dartFn->GetAnalyzedData()->il_insns;
		callsInitAsync = std::ranges::any_of(il_insns, [](const auto& il) { return il->Kind() == ILInstr::InitAsync; });
		const bool isRecovered = dartFn->Name() == "__unknown_function__";
		const auto cfg = FunctionCfg::Build(*dartFn->GetAnalyzedData());
		int numStackParams = 0;
		if (dartFn->NumParam() != 0) {
			if (dartFn->NumOptionalParam() == 0)
				numStackParams = dartFn->NumParam();
		}
		// The arguments its callers put on the stack leave out those in registers and can leave out optional ones,
		// so they are all its parameters only for a function that reads neither.
		else if (auto& params = dartFn->GetAnalyzedData()->params;
			params.NumOptionalParam() == 0 && std::ranges::none_of(params.params, [](const FnParamInfo& param) { return param.paramReg.IsSet(); }))
			if (const auto count = context.stackArgumentCountOfFunction.find(dartFn); count != context.stackArgumentCountOfFunction.end()) {
				numStackParams = count->second;
				numStackParamsFromCallers = count->second;
			}
		std::map<int, int> stackParamOffsets;
		for (int i = 0; i < numStackParams; i++)
			stackParamOffsets[i] = (numStackParams + 1 - i) * (int)sizeof(void*);
		const auto ssa = BuildSsaAnnotations(cfg, machineInstrs, il_insns, dartFn->GetAnalyzedData()->params, stackParamOffsets, isRecovered, context.withUnboxedRecordReturn, context.selectorsWithUnboxedRecordReturn);
		const auto literals = ReconstructArrayLiterals(il_insns, isRecovered, ssa.reaching);
		const uint64_t fnAddr = asmTexts.empty() ? 0 : asmTexts.front().addr;
		const auto expressions = BuildExpressions(il_insns, ssa.reaching, dartFn->GetAnalyzedData()->params, isRecovered, fnAddr, context.exprContradictions);
		const auto structure = BuildStructure(cfg, il_insns, context.structStats);
		const auto structMarks = RenderStructureComments(structure, cfg, machineInstrs, context.structStats);
		const DartLibrary* libraryOfPrivateNames = context.closuresInFilesOfOtherLibraries.contains(dartFn) ? nullptr : &dartFn->Class().Library();
		const auto isNameable = [&](const DartClass& dartCls) {
			return &dartCls.Library() == libraryOfPrivateNames || isNameableOutsideItsLibrary(dartCls, context.isObfuscated);
		};
		const DartClass* thisClass = !isRecovered && !dartFn->IsStatic() && !dartFn->IsClosure() && !dartFn->IsFfi() ? &dartFn->Class() : nullptr;
		const bool isGenerativeConstructor = !isRecovered && dart::Function::Handle(dartFn->Ptr()).IsGenerativeConstructor();
		decompiledBody = EmitFunctionDart(cfg, il_insns, machineInstrs, ssa.reaching, dartFn->GetAnalyzedData()->params, isRecovered,
			isGenerativeConstructor, libraryOfPrivateNames, thisClass, isNameable, context.getterOrOperatorNameOfSelector, context.fieldsConstructorOfClassId,
			[&](uint32_t offset) { return app.StaticFieldAt(offset); },
			[&](const VarInstance& constant) { return constantObjectRender(constant, app, context.fieldsConstructorOfClassId); },
			context.closureNamesOfFunction[dartFn], context.emitStats);
		if (!context.withUnboxedRecordReturn.contains(dartFn))
			inferredType = inferredReturnType(il_insns, machineInstrs, cfg, ssa.reaching, dartFn->GetAnalyzedData()->params, *app.TypeDb());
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
			const auto it = context.anchorsByAddress.find(*target);
			return it != context.anchorsByAddress.end() ? "  // callee anchors:" + it->second : std::string();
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
					if ((*il_itr)->HasOwnLine()) {
						asmBody << std::format("{:#x}: {}{}{}{}{}{}{}\n", (*il_itr)->Start(), ilBodyOf((*il_itr).get()), condOf((*il_itr)->Start()), hint, literalOf((*il_itr)->Start()), ssaIlOf((*il_itr)->Start()), calleeAnchorOf((*il_itr).get()), exprOf((*il_itr)->Start()));
						asmBody << "    // ";
					}
					++il_itr;
				}
				if ((*il_itr)->Start() == asmText.addr) {
					const auto hint = TrackAndHint((*il_itr).get(), regConst);
					if ((*il_itr)->HasOwnLine()) {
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
	return { asmBody.str(), std::move(decompiledBody), std::move(inferredType), numStackParamsFromCallers, callsInitAsync };
}
#endif

// What the FieldsConstructors and fields of the classes of dart/ are written from.
struct ClassesWithFields {
	// For each class, the fields that each call of its FieldsConstructor passes.
	std::unordered_map<const DartClass*, std::vector<std::set<int32_t>>> constructorCallsOfClass;
	std::unordered_set<const DartClass*> declaredClasses;
	// The superclass of each class whose header has it after `extends`.
	std::unordered_map<const DartClass*, DartClass*> superclassOfClass;
	// The classes of declaredClasses that another of them extends.
	std::unordered_set<const DartClass*> declaredSuperclasses;
	DartTypeDb& typeDb;

	// Returns the superclass that the class's header names, or null when dart/ doesn't declare it.
	DartClass* DeclaredSuperclass(const DartClass& dartCls) const {
		const auto superclass = superclassOfClass.find(&dartCls);
		return superclass != superclassOfClass.end() && declaredClasses.contains(superclass->second) ? superclass->second : nullptr;
	}
	const std::vector<std::set<int32_t>>& ConstructorCalls(const DartClass& dartCls) const {
		static const std::vector<std::set<int32_t>> none;
		const auto calls = constructorCallsOfClass.find(&dartCls);
		return calls != constructorCallsOfClass.end() ? calls->second : none;
	}
};

// Moves what constant objects of a class show of its inherited fields to the classes that declare those.
void moveInheritedFields(DartClass& dartCls, const ClassesWithFields& classes)
{
	const auto declaringClass = [&](int32_t offset) {
		auto* declaring = &dartCls;
		for (auto* superclass = classes.DeclaredSuperclass(dartCls); superclass != nullptr && offset < superclass->Size(); superclass = classes.DeclaredSuperclass(*superclass))
			declaring = superclass;
		return declaring;
	};
	std::erase_if(dartCls.Fields(), [&](const DartField* dartField) {
		auto* declaring = declaringClass((int32_t)dartField->Offset());
		if (!isKnownOnlyFromConstants(dartField) || declaring == &dartCls)
			return false;
		for (auto* valueType : dartField->ValueTypes())
			declaring->AddField(dartField->Offset(), valueType);
		return true;
	});
	for (const auto offset : dartCls.NullValueOffsets())
		declaringClass(offset)->AddNullValue(offset);
}

struct FieldsConstructorDeclaration {
	struct Parameter {
		// The text before the name: `this.` or `super.`, or a type.
		std::string prefix;
		std::string name;
		bool isRequired;
	};
	bool isConst;
	std::vector<Parameter> parameters;
};

// Returns whether a class's FieldsConstructor is the constructor without a name that its subclasses call.
bool hasUnnamedFieldsConstructor(DartClass& dartCls)
{
	return fieldsConstructorName(dartCls) == dartCls.Name();
}

// Returns whether a class's fields are final and set by a const constructor that the compiler ran or inlined instead of keeping.
bool lostConstConstructor(DartClass& dartCls)
{
	const bool keptConstructor = std::ranges::any_of(dartCls.Functions(),
		[](const DartFunction* dartFn) { return dartFn->Size() > 0 && isNamedAfterItsClass(*dartFn) && !dart::Function::Handle(dartFn->Ptr()).IsFactory(); });
	return std::ranges::any_of(dartCls.Fields(), isKnownOnlyFromConstants) || (dartCls.HasConstConstructor() && !keptConstructor);
}

bool isEnumClass(const DartClass& dartCls)
{
	return dartCls.Ptr() != dart::Class::null() && dart::Class::Handle(dartCls.Ptr()).is_enum_class();
}

std::optional<std::string> constantFieldValue(const dart::Object& value, DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	std::set<const DartClass*>& namedClasses);

// Returns a constant object as a call of its class's FieldsConstructor, such as `const EdgeInsets(field_8: 8.0, field_10: 16.0, field_18: 8.0, field_20: 16.0)`.
// The declared const FieldsConstructor of a class of the app takes only the class's own fields that are known only from constant objects.
std::optional<DartCode> constantObjectCreation(const dart::Instance& obj, bool isInsideConstant, DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId)
{
	auto* dartCls = app.GetClass(obj.GetClassId());
	const auto constructor = fieldsConstructorOfClassId.find(dartCls->Id());
	const bool isOfApp = !dartCls->Library().isInternal;
	if (constructor == fieldsConstructorOfClassId.end() || isEnumClass(*dartCls) || (isOfApp && !lostConstConstructor(*dartCls)))
		return std::nullopt;
	DartCode creation{ .namedClasses = { dartCls } };
	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	const auto bitmap = dartCls->UnboxedFieldsBitmap();
	std::string arguments;
	for (int32_t offset = (int32_t)dart::Instance::NextFieldOffset(); offset < dartCls->Size(); offset += dart::kCompressedWordSize) {
		if (offset == dartCls->TypeArgumentsOffset())
			continue;
		const auto* ownField = dartCls->InstanceField(offset);
		const auto name = dartCls->FieldParameterName(offset);
		std::optional<std::string> value;
		if (bitmap.Get(offset / dart::kCompressedWordSize)) {
			const DartField* dartField = ownField;
			for (const auto* owner = dartCls->Parent(); dartField == nullptr && owner != nullptr; owner = owner->Parent())
				dartField = owner->InstanceField(offset);
			const auto bits = *reinterpret_cast<uint64_t*>(ptr + offset);
			const auto type = dartField != nullptr ? typeOfConstantValues(*dartField).text : "";
			bool grounded = type == "int";
			value = type == "double" ? renderDartDouble(std::bit_cast<double>(bits), grounded) : std::to_string((int64_t)bits);
			if (!grounded)
				return std::nullopt;
			offset += (int32_t)sizeof(int64_t) - dart::kCompressedWordSize;
		}
		else {
			const auto slot = reinterpret_cast<dart::CompressedObjectPtr*>(ptr + offset);
			const auto& fieldValue = dart::Object::Handle(slot->IsHeapObject() ? slot->Decompress(app.heap_base()) : slot->DecompressSmi());
			if (fieldValue.IsNull())
				continue;
			value = constantFieldValue(fieldValue, app, fieldsConstructorOfClassId, creation.namedClasses);
		}
		if (!name || !value || (isOfApp && (ownField == nullptr || !isKnownOnlyFromConstants(ownField))))
			return std::nullopt;
		arguments += std::format("{}{}: {}", arguments.empty() ? "" : ", ", *name, *value);
	}
	creation.text = std::format("{}{}({})", isInsideConstant ? "" : "const ", constructor->second.name, arguments);
	return creation;
}

std::optional<std::string> constantFieldValue(const dart::Object& value, DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId,
	std::set<const DartClass*>& namedClasses)
{
	if (value.IsDouble()) {
		bool grounded;
		auto text = renderDartDouble(dart::Double::Cast(value).value(), grounded);
		return grounded ? std::optional(std::move(text)) : std::nullopt;
	}
	if (!value.IsInstance() || value.GetClassId() < dart::kNumPredefinedCids)
		return DartLiteral(value);
	auto* dartCls = app.GetClass(value.GetClassId());
	if (isEnumClass(*dartCls)) {
		const auto store = dart::IsolateGroup::Current()->object_store();
		const auto& name = dart::Object::Handle(dart::Instance::Cast(value).GetField(dart::Field::Handle(store->enum_name_field())));
		if (!name.IsString() || !Util::IsDartIdentifier(dartCls->Name()) || !Util::IsDartIdentifier(name.ToCString()))
			return std::nullopt;
		namedClasses.insert(dartCls);
		return dartCls->Name() + "." + name.ToCString();
	}
	auto creation = constantObjectCreation(dart::Instance::Cast(value), true, app, fieldsConstructorOfClassId);
	if (!creation)
		return std::nullopt;
	namedClasses.merge(creation->namedClasses);
	return creation->text;
}

ReturnValueRender constantObjectRender(const VarInstance& constant, DartApp& app, const std::unordered_map<uint32_t, FieldsConstructor>& fieldsConstructorOfClassId)
{
	const auto creation = constant.instance != dart::Instance::null() && constant.enumValueName.empty()
		? constantObjectCreation(dart::Instance::Handle(constant.instance), false, app, fieldsConstructorOfClassId) : std::nullopt;
	return creation ? ReturnValueRender{ creation->text, true, ReturnValueKind::Literal, creation->namedClasses }
		: ReturnValueRender{ "", false, ReturnValueKind::ConstObject };
}

// Returns a class's FieldsConstructor, or nothing when the class needs none.
// It has a parameter for each field that a call passes, for each field that a lost const constructor set,
// and for each parameter of its superclass's FieldsConstructor, which it passes on.
std::optional<FieldsConstructorDeclaration> fieldsConstructorDeclaration(DartClass& dartCls, const ClassesWithFields& classes)
{
	auto* superclass = classes.DeclaredSuperclass(dartCls);
	const auto superConstructor = superclass != nullptr && hasUnnamedFieldsConstructor(*superclass) ? fieldsConstructorDeclaration(*superclass, classes) : std::nullopt;

	const auto& constructorCalls = classes.ConstructorCalls(dartCls);
	const bool passesFields = std::ranges::any_of(constructorCalls, [](const auto& passedFields) { return !passedFields.empty(); });
	const bool lostConst = lostConstConstructor(dartCls);
	const bool superRequiresArguments = superConstructor && std::ranges::any_of(superConstructor->parameters, &FieldsConstructorDeclaration::Parameter::isRequired);
	// A class with only named constructors doesn't have the constructor without a name that a subclass calls.
	const bool isCalledBySubclass = classes.declaredSuperclasses.contains(&dartCls) && hasUnnamedFieldsConstructor(dartCls);
	if (!lostConst && !passesFields && !(hasConstructorFunction(dartCls) ? !constructorCalls.empty() || isCalledBySubclass : superRequiresArguments))
		return std::nullopt;

	std::set<int32_t> offsets;
	for (const auto& passedFields : constructorCalls)
		offsets.insert(passedFields.begin(), passedFields.end());
	if (lostConst) {
		for (const auto* dartField : dartCls.Fields() | std::views::filter(isKnownOnlyFromConstants))
			offsets.insert((int32_t)dartField->Offset());
		const auto droppedFieldOffsets = dartCls.DroppedFieldOffsets();
		offsets.insert(droppedFieldOffsets.begin(), droppedFieldOffsets.end());
	}
	FieldsConstructorDeclaration constructor{ lostConst && (superclass == nullptr || (superConstructor && superConstructor->isConst)) };
	const auto superParameters = superConstructor ? superConstructor->parameters : std::vector<FieldsConstructorDeclaration::Parameter>{};
	for (const auto offset : offsets) {
		const auto* dartField = dartCls.InstanceField(offset);
		const bool isRequired = dartField != nullptr && !isNullableType(dartFieldType(*dartField, constructorCalls, classes.typeDb).text);
		const bool isOwnField = dartField != nullptr || dartCls.HoldsDroppedField(offset);
		const auto name = dartCls.FieldParameterName(offset).value();
		const bool isSuperParameter = !isOwnField && std::ranges::find(superParameters, name, &FieldsConstructorDeclaration::Parameter::name) != superParameters.end();
		if (!isSuperParameter)
			constructor.parameters.push_back({ isOwnField ? "this." : "dynamic ", name, isRequired });
	}
	for (const auto& parameter : superParameters)
		constructor.parameters.push_back({ "super.", parameter.name, parameter.isRequired });
	return constructor;
}

// Returns the declarations of a class's fields, and of its FieldsConstructor when it needs one, such as `AnyhowException({this.field_8});`.
std::vector<DartCode> dartFieldDeclarations(DartClass& dartCls, const std::vector<dart::FieldPtr>& initializedFields, const ClassesWithFields& classes)
{
	const auto& constructorCalls = classes.ConstructorCalls(dartCls);
	std::vector<DartCode> declarations;
	for (auto dartField : dartCls.Fields()) {
		// A field whose initializer is written is already declared by it.
		if (std::ranges::find(initializedFields, dartField->Ptr()) == initializedFields.end())
			if (const auto declaration = dartFieldDeclaration(*dartField, dartFieldType(*dartField, constructorCalls, classes.typeDb)))
				declarations.push_back(*declaration);
	}
	const bool fieldsAreFinal = lostConstConstructor(dartCls);
	for (const auto offset : dartCls.DroppedFieldOffsets())
		declarations.push_back(DartCode{ std::format("{}dynamic field_{:x};", fieldsAreFinal ? "final " : "", offset) });
	if (const auto constructor = fieldsConstructorDeclaration(dartCls, classes)) {
		std::string parameters;
		for (const auto& [prefix, name, isRequired] : constructor->parameters)
			parameters += std::format("{}{}{}{}", parameters.empty() ? "" : ", ", isRequired ? "required " : "", prefix, name);
		declarations.push_back(DartCode{ std::format("{}{}({});", constructor->isConst ? "const " : "", fieldsConstructorName(dartCls), parameters.empty() ? "" : "{" + parameters + "}") });
	}
	return declarations;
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
	ClassesWithFields classes{ .typeDb = *app.TypeDb() };
	// The obfuscator renames the URLs of most of an app's libraries to names without a scheme, like LocalSend's `AJk`.
	// The library of recovered functions, which isn't in the snapshot, has none either.
	const bool isObfuscated = std::ranges::any_of(app.libs,
		[](const DartLibrary* dartLib) { return dartLib->ptr != nullptr && dartLib->url.find(':') == std::string::npos; });

#ifndef NO_CODE_ANALYSIS
	DecompilationContext context{ .isObfuscated = isObfuscated };
	for (const auto& [entryAddr, dartFn] : app.functions) {
		if (dartFn->GetAnalyzedData() == nullptr)
			continue;
		auto anchors = recoveredFunctionAnchors(dartFn->GetAnalyzedData()->il_insns);
		if (!anchors.empty())
			context.anchorsByAddress.emplace(entryAddr, std::move(anchors));
	}
	context.withUnboxedRecordReturn = functionsWithUnboxedRecordReturn();
	context.selectorsWithUnboxedRecordReturn = dispatchSelectorsWithUnboxedRecordReturn();
	context.stackArgumentCountOfFunction = stackArgumentCounts();
	context.getterOrOperatorNameOfSelector = dispatchGetterAndOperatorNames();
	context.fieldsConstructorOfClassId = fieldsConstructors(app.libs);
	context.closuresInFilesOfOtherLibraries = closuresInFilesOfOtherLibraries(closures);
	for (const auto& [dartFn, closuresInside] : closures)
		context.closureNamesOfFunction.emplace(dartFn, namesOfClosures(closuresInside));
#endif

	const auto paramCountOfSelector = dispatchParameterCounts();

	std::unordered_set<const DartClass*> mixins;
	for (const auto* dartCls : app.classes)
		if (dartCls != nullptr && dartCls->Mixin() != nullptr && !dart::Class::Handle(dartCls->Mixin()->Ptr()).is_mixin_class())
			mixins.insert(dartCls->Mixin());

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
				: isEnum && !enumLines ? std::nullopt : dartClassHeader(*dartCls, *app.TypeDb(), mixins.contains(dartCls), isObfuscated);
			DartClassSource dartClass{ isTopLevel ? std::nullopt : classHeader };
			if (dartClass.header) {
				classes.declaredClasses.insert(dartCls);
				if (!mixins.contains(dartCls) && classHierarchy(*dartCls, *app.TypeDb(), isObfuscated).superclass)
					classes.superclassOfClass.emplace(dartCls, dartCls->ExtendedClass());
			}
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
#ifndef NO_CODE_ANALYSIS
				const auto code = functionCode(dartFn, context);
#else
				const FunctionCode code;
#endif

				const bool isClosure = isNonImplicitClosure(*dartFn);
				const bool onlyExistsAsTearOff = dartFn->IsClosure() && !isClosure && dartFn->ParentFunction() == nullptr
					&& std::ranges::none_of(dartCls->Functions(),
						[&](DartFunction* fn) { return !fn->IsClosure() && fn->Name() == dartFn->Name(); });
				const auto selector = app.SelectorOffset(*dartFn);
				const auto signature = (classHeader || isClosure) && dartFn->Size() > 0
					? dartSignature(*dartFn, onlyExistsAsTearOff, code.decompiledBody, code.inferredType, code.numStackParamsFromCallers,
						selector ? paramCountOfSelector.at({ *selector, dartFn->Name() }) : 0, *app.TypeDb(), isObfuscated) : std::nullopt;
				if (!signature && dartFn->Size() > 0) {
					dartClass.functionsWithoutDart.push_back(dartFn);
					asmOfFunctionWithoutDart.emplace(dartFn, code.asmComments);
				}
				if (signature) {
					if (code.decompiledBody) {
						for (const auto& call : code.decompiledBody->fieldsConstructorCalls)
							classes.constructorCallsOfClass[call.cls].push_back(call.passedFields);
						for (const auto* variable : code.decompiledBody->namedTopLevelVariables)
							if (auto& recoveredClass = *app.recoveredLibrary().topClass; variable->Ptr() == nullptr && recoveredClass.FindField(variable->Offset()) == nullptr) {
								auto& variables = recoveredClass.Fields();
								variables.insert(std::ranges::upper_bound(variables, variable->Offset(), {}, &DartField::Offset), app.StaticFieldAt(variable->Offset()));
							}
					}
					dartSources.emplace(dartFn, dartFunctionSource(*signature, *dartFn, code.decompiledBody, code.asmComments, code.callsInitAsync));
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

			if (classHeader && !isEnum) {
				dartClass.classOfFields = dartCls;
				dartClass.initializedFields = std::move(initializedFields);
			}
			if (!classHeader) {
				dartClass.declarations.push_back(DartCode{ classHeadComment(*dartCls) });
				for (auto dartField : dartCls->Fields()) {
					std::ostringstream field;
					dartField->Print(field);
					dartClass.declarations.push_back(DartCode{ "// " + field.str() });
				}
			}
			if (dartClass.header || !dartCls->Fields().empty() || !dartClass.declarations.empty() || !dartClass.functions.empty() || !dartClass.functionsWithoutDart.empty())
				dartClasses.push_back(std::move(dartClass));
			for (auto& extension : extensions)
				dartClasses.push_back(std::move(extension));
		}

		if (!dartClasses.empty()) {
			fileOfLibrary.emplace(dartLib, out_file);
			dartFiles.emplace_back(out_file, dartLib, std::move(dartClasses));
		}
	}

	const auto directConstructorCalls = classes.constructorCallsOfClass;
	for (const auto& dartFile : dartFiles)
		for (auto* dartCls : std::get<const DartLibrary*>(dartFile)->classes)
			if (auto* superclass = classes.DeclaredSuperclass(*dartCls); superclass != nullptr && classes.declaredClasses.contains(dartCls)) {
				classes.declaredSuperclasses.insert(superclass);
				moveInheritedFields(*dartCls, classes);
				// A call of a class's FieldsConstructor passes on the fields of its superclass to that one's.
				if (const auto calls = directConstructorCalls.find(dartCls); calls != directConstructorCalls.end())
					for (; superclass != nullptr && hasUnnamedFieldsConstructor(*superclass); superclass = classes.DeclaredSuperclass(*superclass))
						for (const auto& passedFields : calls->second)
							classes.constructorCallsOfClass[superclass].push_back({ passedFields.begin(), passedFields.lower_bound(superclass->Size()) });
			}
	for (auto& dartFile : dartFiles)
		for (auto& dartClass : std::get<std::vector<DartClassSource>>(dartFile))
			if (dartClass.classOfFields != nullptr)
				std::ranges::move(dartFieldDeclarations(*dartClass.classOfFields, dartClass.initializedFields, classes),
					std::back_inserter(dartClass.declarations));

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
		std::set<DartFunction*> namedFunctions;
		std::set<const DartField*> namedTopLevelVariables;
		for (const auto& dartClass : dartClasses) {
			std::string declarations;
			for (const auto& declaration : dartClass.declarations) {
				declarations += declaration.text + "\n";
				namedClasses.insert(declaration.namedClasses.begin(), declaration.namedClasses.end());
			}
			if (dartClass.header) {
				file << "\n" << dartClass.header->text << Util::IndentedByTwo(declarations);
				namedClasses.insert(dartClass.header->namedClasses.begin(), dartClass.header->namedClasses.end());
			}
			else if (!declarations.empty())
				file << "\n" << declarations;
			for (const auto dartFn : dartClass.functions) {
				auto source = sourceWithClosures(dartFn, dartFn->Class().Library(), dartSources, closures);
				file << (dartClass.header ? Util::IndentedByTwo(source.text) : source.text);
				namedClasses.merge(source.namedClasses);
				namedFunctions.merge(source.namedFunctions);
				namedTopLevelVariables.merge(source.namedTopLevelVariables);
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
							namedFunctions.merge(closureSource.namedFunctions);
							namedTopLevelVariables.merge(closureSource.namedTopLevelVariables);
						}
				file << (dartClass.header ? Util::IndentedByTwo(source) : source);
			}
			if (dartClass.header)
				file << "}\n";
		}
		std::filesystem::create_directories(dartFile.parent_path());
		const auto namesOfImport = importedNames(dartFile, *dartLib, namedClasses, namedFunctions, namedTopLevelVariables, fileOfLibrary, classes.declaredClasses, dartSources, isObfuscated);
		for (const auto& [uri, _] : namesOfImport)
			importedUris.insert(uri);
		std::ofstream(dartFile) << importDirectives(namesOfImport) << file.str();
	}
	const std::string_view version = dart::Version::String();
	std::ofstream(dartDir / "pubspec.yaml") << pubspec(version.substr(0, version.find(' ')), importedUris);

#ifndef NO_CODE_ANALYSIS
	printDecompilationStats(context.exprContradictions, context.structStats, context.emitStats);
#endif
}

std::string DartDumper::ObjectToString(dart::Object& obj, bool simpleForm, int depth)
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
					ss << ObjectToString(obj, simpleForm, depth + 1);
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
			ss << ObjectToString(field, simpleForm, depth + 1);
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
			ss << indent << ObjectToString(key, true, depth + 1) << ": " << ObjectToString(val, simpleForm, depth + 1);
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
			ss << ObjectToString(key, simpleForm, depth + 1);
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
	return dumpInstance(obj, simpleForm, depth);
}

std::string DartDumper::dumpInstance(dart::Object& obj, bool simpleForm, int depth)
{
	auto dartCls = app.classes[obj.GetClassId()];
	ASSERT(dartCls->Id() >= dart::kNumPredefinedCids);

	std::string closeIndent(depth * 2, ' ');
	std::string indent(closeIndent.length() + 2, ' ');

	const auto ptr = dart::UntaggedObject::ToAddr(obj.ptr());
	DartType* dtype = app.typeDb->FindOrAdd(*dartCls, dart::Instance::Cast(obj));
	if (simpleForm || depth > 0) {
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
			auto txt = dumpInstanceFields(obj, *parent, ptr, offset, simpleForm, depth + 2);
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

	auto fieldTxt = dumpInstanceFields(obj, *dartCls, ptr, offset, simpleForm, depth + 1);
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

std::string DartDumper::dumpInstanceFields(dart::Object& obj, DartClass& dartCls, intptr_t ptr, intptr_t offset, bool simpleForm, int depth)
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
							txtField = std::format("off_{:x}: {}", offset, ObjectToString(obj, simpleForm, depth));
						else
							txtField = std::format("off_{:x}_{}", offset, ObjectToString(obj, simpleForm, depth));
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

std::string DartDumper::getPoolObjectDescription(intptr_t offset)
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
				return std::format("[pp+{:#x}] UnlinkedCall: {}", offset, ObjectToString(obj2, true));
			}
		}
		return std::format("[pp+{:#x}] {}", offset, ObjectToString(obj, true));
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

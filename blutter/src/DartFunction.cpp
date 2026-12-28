#include "pch.h"
#include "DartFunction.h"
#include "DartClass.h"
#include "DartLibrary.h"
#include "DartStub.h"
#include "CodeAnalyzer.h"
#include "il.h"
#include <regex>

// place static member because no DartFnBase source file
intptr_t DartFnBase::lib_base;

DartFunction::DartFunction(DartClass& cls, const dart::FunctionPtr ptr) : DartFnBase(), cls(cls), parent(nullptr), ptr(ptr), kind(NORMAL)
{
	auto* zone = dart::Thread::Current()->zone();

	const auto& func = dart::Function::Handle(zone, ptr);

	// might need internal name for complete getter and setter name
	name = func.UserVisibleNameCString();

	//is_closure = name == "<anonymous closure>";
	is_closure = func.IsClosureFunction(); //func.IsNonImplicitClosureFunction();
	//ASSERT(is_closure == (name == "<anonymous closure>"));
	// Note: https://github.com/dart-lang/sdk/commit/dcdfcc2b8decc8bf47881f2e93ee5503ea98b7cf#diff-fba8499e9b9e86f518a0ad80eeda6a4309ac5a82c5e9e0b0bf962505e1ecddba
	//   IsFfiTrampoline() is changed to IsFfiCallbackTrampoline()
	is_ffi = func.kind() == dart::UntaggedFunction::kFfiTrampoline;
	if (!is_ffi) {
		//is_static = func.IsStaticFunction();
		is_static = func.is_static();
		is_const = func.is_const();
		is_abstract = func.is_abstract();
		is_extension_instance_getter = func.is_extension_member() && std::string(dart::String::Handle(zone, func.name()).ToCString()).find("|get#") != std::string::npos;

		// function attributes
		switch (func.kind()) {
		case dart::UntaggedFunction::kConstructor:
			kind = CONSTRUCTOR;
			break;
		case dart::UntaggedFunction::kSetterFunction:
		case dart::UntaggedFunction::kImplicitSetter:
			kind = SETTER;
			break;
		case dart::UntaggedFunction::kGetterFunction:
		case dart::UntaggedFunction::kImplicitGetter:
		case dart::UntaggedFunction::kImplicitStaticGetter:
		//case dart::UntaggedFunction::kRecordFieldGetter:
			kind = GETTER;
			break;
		default:
			kind = NORMAL;
		}
	}
	else {
		is_static = false;
		is_const = false;
		is_abstract = false;
		//auto fnType = func.FfiCSignature();
		//if (!fnType.IsRawNull()) {
		//	auto& sig = dart::FunctionType::Handle(zone, fnType);
		//	std::cout << "FFI: " << name << ", sig: " << sig.ToCString() << "\n";
		//}
	}

	// the generated code can be checked from Assembler::MonomorphicCheckedEntryAOT()
	// Code.EntryPoint() in obfuscated app might be pointed at start of snapshot (wrong)
	const auto ep = func.entry_point() - lib_base;
	const auto& code = dart::Code::Handle(zone, func.CurrentCode());
	codePtr = code.ptr();
	payload_addr = code.PayloadStart();
	if (payload_addr > 0)
		payload_addr -= lib_base;
	morphic_addr = code.MonomorphicEntryPoint();
	if (morphic_addr > 0)
		morphic_addr -= lib_base;
	size = code.Size();
#ifdef UNKNOWN_DART_CODE_HAS_PAYLOAD
	if (code.IsUnknownDartCode()) {
		payload_addr = 0;
		size = 0;
	}
#endif
	ep_addr = code.EntryPoint() - lib_base;
	if (ep != ep_addr) {
		ep_addr = ep;
		//std::cout << std::format("Fn: {}, payload: {:#x}, ep_addr: {:#x}, ep: {:#x}\n", name.c_str(), payload_addr, ep_addr, ep);
	}

	//if (ep_addr != payload_addr) {
	//	std::cout << std::format("Fn: {}, payload: {:#x}, morphic: {:#x}, ep: {:#x}\n", name.c_str(), payload_addr, morphic_addr, ep_addr);
	//}

	// closure parent (what function use this closure)
	if (is_closure) {
		is_static = func.is_static();
		auto parentPtr = func.parent_function();
		if ((intptr_t)parentPtr != (intptr_t)dart::Function::null()) {
			//auto outmost_parent = func.GetOutermostFunction();
			//auto& parentFn = dart::Function::Handle(zone, parentPtr);
			// Now, the parent function might be missing.
			//   store parent as entry point first. it will be changed to pointer later.
			//parent = (DartFunction*)(parentFn.entry_point() - lib_base);
			parent = (DartFunction*)(intptr_t)parentPtr;
		}
		else {
			//std::cout << std::format("[?] closure {} ({:#x}) has null parent\n", name, ep_addr);
		}
	}
}

// kind should be raw code
DartFunction::DartFunction(DartClass& cls, const dart::Code& code)
	: DartFnBase(), cls(cls), parent(nullptr), ptr(dart::Function::null()), codePtr(code.ptr()), kind(NORMAL),
	is_closure(false), is_ffi(false), is_static(false), is_const(false), is_abstract(false)
{
	payload_addr = code.PayloadStart();
	if (payload_addr > 0)
		payload_addr -= lib_base;
	morphic_addr = code.MonomorphicEntryPoint();
	if (morphic_addr > 0)
		morphic_addr -= lib_base;
	size = code.Size();
	ep_addr = code.EntryPoint() - lib_base;
	name = "__unknown_function__";
}

DartFunction::DartFunction(DartClass& cls, uint64_t epOffset, uint64_t sz)
	: DartFnBase(), cls(cls), parent(nullptr), ptr(dart::Function::null()), kind(NORMAL),
	is_closure(false), is_ffi(false), is_static(false), is_const(false), is_abstract(false)
{
	payload_addr = epOffset;
	morphic_addr = epOffset;
	size = sz;
	ep_addr = epOffset;
	name = "__unknown_function__";
}

DartClass* DartFunction::ClassOfReceiver() const
{
	return HasFunctionObject() && !is_static && !is_ffi && !dart::Function::Handle(ptr).IsNonImplicitClosureFunction() ? &cls : nullptr;
}

std::string DartFunction::FullName() const
{
	const auto& declaringClass = cls.DeclaringClass();
	return "[" + declaringClass.Library().url + "] " + declaringClass.Name() + "::" + name;
}

DartFunction* DartFunction::GetOutermostFunction() const
{
	// Only closure should call this method
	if (!parent)
		return nullptr;

	DartFunction* topFn = parent;
	while (topFn->parent) {
		ASSERT(topFn->IsClosure());
		topFn = topFn->parent;
	}
	return topFn;
}

void DartFunction::SetAnalyzedData(std::unique_ptr<AnalyzedFnData> data)
{
	// must never be called more than once
	ASSERT(!analyzedData);
	
	analyzedData = std::move(data);
}

std::string DartFunction::ConstructorName() const
{
	return name.substr(std::min(cls.Name().size() + 1, name.size()));
}

std::string DartFunction::NameFromAddress() const
{
	return std::format("fn_{:#x}", ep_addr);
}

std::optional<std::string> DartFunction::OnlyReturnedLiteral() const
{
	constexpr uint32_t moveNullToR0 = 0xaa0003e0 | (dart::NULL_REG << 16);
	constexpr auto addToNullInR0 = [](uint32_t offset) { return 0x91000000 | (offset << 10) | (dart::NULL_REG << 5); };
	constexpr uint32_t returnToCaller = 0xd65f03c0;
	static const std::unordered_map<uint32_t, std::string> literalOfInstruction{
		{ moveNullToR0, "null" }, { addToNullInR0(dart::kTrueOffsetFromNull), "true" }, { addToNullInR0(dart::kFalseOffsetFromNull), "false" } };
	const auto* instructions = reinterpret_cast<const uint32_t*>(MemAddress());
	if (instructions[1] != returnToCaller)
		return std::nullopt;
	if (const auto literal = literalOfInstruction.find(instructions[0]); literal != literalOfInstruction.end())
		return literal->second;
	const uint32_t instruction = instructions[0];
	const uint32_t opcode = instruction & 0x7f80001f;
	const uint32_t shift = (instruction >> 21) & 0x3;
	const uint64_t immediate = ((uint64_t)(instruction >> 5) & 0xffff) << (shift * 16);
	if (opcode == 0x52800000) // mov w0, #imm
		return std::to_string((uint32_t)immediate);
	if (opcode == 0xd2800000) // mov x0, #imm
		return std::to_string(immediate);
	if (opcode == 0x12800000) // mov w0, #-imm
		return std::to_string((int32_t)~(uint32_t)immediate);
	if (opcode == 0x92800000) // mov x0, #-imm
		return std::to_string((int64_t)~immediate);
	return std::nullopt;
}

void DartFunction::PrintHead(std::ostream& of) const
{
	//of << std::format("    {} /* addr: {:#x}, size: {:#x} */\n", func.ToCString(), ep, code_size);
	auto zone = dart::Thread::Current()->zone();
	auto& func = dart::Function::Handle(zone, ptr);

	// Note: Signature is not dropped in aot when any named parameter is required. (from Function::IsRequiredAt() body)
	// Code recovered from the instructions table has no Function object to read a signature from.
	auto& sig = dart::FunctionType::Handle(zone);
	if (ptr != dart::Function::null())
		sig = func.signature();

	if (is_closure)
		of << "[closure] ";

	if (is_ffi) {
		of << "[ffi] ";
	}
	else {
		if (is_const)
			of << "const ";
		else if (is_abstract)
			of << "abstract ";

		switch (kind) {
		case CONSTRUCTOR:
			if (is_static)
				of << "factory ";
			break;
		case SETTER:
			of << "set ";
			break;
		case GETTER:
			if (sig.IsNull())
				of << "get ";
			break;
		default:
			if (is_static)
				of << "static ";
			break;
		}
	}

	if (sig.IsNull()) {
		of << "_ " << name << "(/* No info */)";
	}
	else {
		dart::ZoneTextBuffer buffer(zone);
		const auto& result_type = dart::AbstractType::Handle(sig.result_type());
		result_type.PrintName(dart::Object::kScrubbedName, &buffer);
		of << buffer.buffer() << " " << name;
		// function type paramaters
		const auto& type_params = dart::TypeParameters::Handle(zone, sig.type_parameters());
		if (!type_params.IsNull()) {
			buffer.Clear();
			type_params.Print(dart::Thread::Current(), zone, false, 0, dart::Object::kScrubbedName, &buffer);
			of << "<" << buffer.buffer() << ">";
		}
		buffer.Clear();
		sig.PrintParameters(dart::Thread::Current(), zone, dart::Object::kScrubbedName, &buffer);
		of << "(" << buffer.buffer() << ")";
	}

	if (const auto marker = AsyncMarker(); !marker.empty())
		of << " " << marker;
}

const DartClass* DartFunction::DeclaredClassOfResult() const
{
	const auto returnsSameClass = [&](const DartFunction* fn) { return fn->classOfReturnType == classOfReturnType; };
	return std::ranges::all_of(callableFunctionsWithItsCode, returnsSameClass) ? classOfReturnType : nullptr;
}

bool DartFunction::IsKnownToReturnNothing() const
{
	const auto returnsNothing = [](const DartFunction* fn) {
		const auto& signature = signatureOf(*fn);
		return fn->IsGenerativeConstructor() || fn->kind == SETTER || (!signature.IsNull() && dart::AbstractType::Handle(signature.result_type()).IsVoidType());
	};
	return returnsNothing(this) && std::ranges::all_of(callableFunctionsWithItsCode, returnsNothing);
}

static std::string asyncMarkerShownBy(ILInstr* il)
{
	if (il->Kind() == ILInstr::InitAsync)
		return "async";
	// A call of InitAsync stays a Call when the type of the Future isn't a constant.
	auto* callee = il->Kind() == ILInstr::Call ? static_cast<CallInstr*>(il)->GetFunction() : nullptr;
	if (callee == nullptr || !callee->IsStub())
		return "";
	switch (callee->AsStub()->kind) {
	case DartStub::InitAsyncStub: return "async";
	case DartStub::InitAsyncStarStub: return "async*";
	case DartStub::InitSyncStarStub: return "sync*";
	default: return "";
	}
}

std::string DartFunction::AsyncMarker() const
{
	if (HasFunctionObject()) {
		const auto& func = dart::Function::Handle(ptr);
		return func.IsAsyncFunction() ? "async" : func.IsAsyncGenerator() ? "async*" : func.IsSyncGenerator() ? "sync*" : "";
	}
	if (analyzedData != nullptr)
		for (const auto& il : analyzedData->il_insns)
			if (const auto marker = asyncMarkerShownBy(il.get()); !marker.empty())
				return marker;
	return "";
}

dart::FunctionPtr functionWithType(const dart::Function& func) {
	return func.signature() == dart::FunctionType::null() && func.HasImplicitClosureFunction() ? func.ImplicitClosureFunction() : func.ptr();
}

const dart::FunctionType& signatureOf(const DartFunction& fn) {
	const auto& func = dart::Function::Handle(fn.Ptr());
	return dart::FunctionType::Handle(func.IsNull() ? dart::FunctionType::null() : dart::Function::Handle(functionWithType(func)).signature());
}

std::optional<ExtensionMember> extensionMember(const std::string& name) {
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

bool isDeclaredAsExtensionGetter(DartFunction& fn, int typeArgumentCountFromCallers) {
	if (!fn.IsExtensionInstanceGetter())
		return false;
	const auto& sig = signatureOf(fn);
	return (sig.IsNull() ? typeArgumentCountFromCallers : sig.NumTypeParameters()) == 0;
}

#include "pch.h"
#include "ArrayLiterals.h"
#include "CodeAnalyzer.h"
#include "Ssa.h"
#include "il.h"
#include <ranges>
#include <string>

std::unordered_map<uint64_t, std::string> ReconstructArrayLiterals(const std::vector<std::unique_ptr<ILInstr>>& il_insns, bool isRecovered, const SsaReachingDefs& reaching)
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
	// as long as nothing has overwritten it since the prologue spilled it.
	auto nameRuntimeElement = [&](uint64_t storeAddr, int valReg) -> std::string {
		if (slotLabel.empty())
			return {};
		const auto store = std::ranges::find_if(il_insns, [&](const auto& il) { return il->Start() >= storeAddr; });
		if (store == il_insns.begin() || (*std::prev(store))->Kind() != ILInstr::LoadFrameSlot)
			return {};
		auto* reload = static_cast<LoadFrameSlotInstr*>(std::prev(store)->get());
		const auto label = slotLabel.find(reload->fpOffset);
		if ((int)reload->dstReg != valReg || label == slotLabel.end())
			return {};
		const bool isOverwritten = std::any_of(il_insns.begin(), store, [&](const auto& il) {
			return il->Kind() == ILInstr::StoreFrameSlot && static_cast<StoreFrameSlotInstr*>(il.get())->fpOffset == reload->fpOffset;
		});
		return isOverwritten ? std::string() : label->second;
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

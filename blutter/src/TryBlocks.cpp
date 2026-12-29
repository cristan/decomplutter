#include "pch.h"
#include "TryBlocks.h"
#include "DartFunction.h"
#include "FunctionAnalyzer_arm64.h"
#include <vm/exceptions.h>
#include <vm/stack_frame.h>
#include <memory>
#include <set>

#ifndef NO_CODE_ANALYSIS

namespace {

int offsetFromFp(intptr_t stackSlot) {
	return (int)(dart::runtime_frame_layout.FrameSlotForVariableIndex(-stackSlot) * dart::kWordSize);
}

CatchBlockInput inputOf(const dart::CatchEntryMove& move, DartApp& app) {
	using Kind = dart::CatchEntryMove::SourceKind;
	const int offset = offsetFromFp(move.dest_slot());
	if (move.source_kind() == Kind::kConstant)
		return { offset, 0, false, ObjectInPool(app, move.src_slot()) };
	return { offset, offsetFromFp(move.src_slot()), move.source_kind() != Kind::kTaggedSlot, nullptr };
}

// CatchEntryMovesMapReader ends the process for a call that the map lacks, so this finds its calls first.
// CatchEntryMovesMapBuilder::EndMapping writes the map.
std::set<intptr_t> returnOffsetsIn(const dart::TypedData& map) {
	using Reader = dart::ReadStream::Raw<sizeof(intptr_t), intptr_t>;
	std::set<intptr_t> returnOffsets;
	dart::ReadStream stream(static_cast<uint8_t*>(map.DataAddr(0)), map.Length());
	while (stream.PendingBytes() > 0) {
		returnOffsets.insert(Reader::Read(&stream));
		const auto ownMoveCount = Reader::Read(&stream);
		[[maybe_unused]] const auto sharedMoveCount = Reader::Read(&stream);
		[[maybe_unused]] const auto sharedMovesPosition = Reader::Read(&stream);
		for (intptr_t i = 0; i < ownMoveCount; ++i)
			dart::CatchEntryMove::ReadFrom(&stream);
	}
	return returnOffsets;
}

const dart::ExceptionHandlers& exceptionHandlersOf(const dart::Code& code) {
	return dart::ExceptionHandlers::Handle(code.IsNull() ? dart::ExceptionHandlers::null() : code.exception_handlers());
}

} // namespace

std::vector<uint64_t> CatchAddrsOfTriesWithoutCalls(const DartFunction& fn) {
	const auto& code = dart::Code::Handle(fn.Code());
	const auto& catchBlocks = exceptionHandlersOf(code);
	if (catchBlocks.IsNull() || catchBlocks.num_entries() == 0)
		return {};
	std::set<intptr_t> triesWithCalls;
	dart::PcDescriptors::Iterator descriptor(dart::PcDescriptors::Handle(code.pc_descriptors()), dart::UntaggedPcDescriptors::kAnyKind);
	while (descriptor.MoveNext())
		triesWithCalls.insert(descriptor.TryIndex());
	std::vector<uint64_t> catchAddrs;
	for (intptr_t tryIndex = 0; tryIndex < catchBlocks.num_entries(); ++tryIndex)
		if (catchBlocks.HandlerPCOffset(tryIndex) != dart::ExceptionHandlers::kInvalidPcOffset && !triesWithCalls.contains(tryIndex))
			catchAddrs.push_back(fn.PayloadAddress() + catchBlocks.HandlerPCOffset(tryIndex));
	return catchAddrs;
}

std::vector<CallInTry> CallsInTry(const DartFunction& fn, DartApp& app) {
	std::vector<CallInTry> calls;
	const auto& code = dart::Code::Handle(fn.Code());
	const auto& catchBlocks = exceptionHandlersOf(code);
	if (catchBlocks.IsNull() || catchBlocks.num_entries() == 0)
		return calls;
	const auto& map = dart::TypedData::Handle(code.catch_entry_moves_maps());
	const auto returnOffsets = returnOffsetsIn(map);
	dart::CatchEntryMovesMapReader reader(map);
	dart::PcDescriptors::Iterator descriptor(dart::PcDescriptors::Handle(code.pc_descriptors()), dart::UntaggedPcDescriptors::kAnyKind);
	while (descriptor.MoveNext()) {
		const intptr_t returnOffset = descriptor.PcOffset();
		if (descriptor.TryIndex() == -1 || descriptor.YieldIndex() != dart::UntaggedPcDescriptors::kInvalidYieldIndex || !returnOffsets.contains(returnOffset))
			continue;
		CallInTry call{ fn.PayloadAddress() + returnOffset - dart::Instr::kInstrSize, fn.PayloadAddress() + catchBlocks.HandlerPCOffset(descriptor.TryIndex()), {} };
		const std::unique_ptr<const dart::CatchEntryMoves, decltype(&dart::CatchEntryMoves::Free)> moves(reader.ReadMovesForPcOffset(returnOffset), dart::CatchEntryMoves::Free);
		for (intptr_t i = 0; i < moves->count(); ++i)
			call.inputs.push_back(inputOf(moves->At(i), app));
		calls.push_back(std::move(call));
	}
	std::ranges::sort(calls, {}, &CallInTry::addr);
	return calls;
}

#endif // NO_CODE_ANALYSIS

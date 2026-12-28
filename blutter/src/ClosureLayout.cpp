#include "pch.h"
#include "ClosureLayout.h"

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
using dart::Closure;
using dart::UntaggedClosure;

int32_t ContextOffset(const dart::Function& closure) {
	return (int32_t)Closure::element_offset(UntaggedClosure::ContextIndex(Closure::HasDelayedTypeArgumentsField(closure), Closure::HasInstantiatorTypeArgumentsField(closure), Closure::HasFunctionTypeArgumentsField(closure)));
}

// A closure can hold up to three type argument vectors before its context.
bool MayBeContextOffset(int32_t offset) {
	return offset >= AOT_Closure_elements_start_offset && offset <= AOT_Closure_elements_start_offset + 3 * AOT_Closure_element_size;
}

int32_t OuterTypeArgumentsOffset(const dart::Function& closure) {
	return (int32_t)Closure::element_offset(UntaggedClosure::FunctionTypeArgumentsIndex(Closure::HasDelayedTypeArgumentsField(closure), Closure::HasInstantiatorTypeArgumentsField(closure)));
}

std::optional<int32_t> ClassTypeArgumentsOffset(const dart::Function& closure) {
	if (!Closure::HasInstantiatorTypeArgumentsField(closure))
		return std::nullopt;
	return (int32_t)Closure::element_offset(UntaggedClosure::InstantiatorTypeArgumentsIndex(Closure::HasDelayedTypeArgumentsField(closure)));
}
#else
int32_t ContextOffset(const dart::Function&) {
	return AOT_Closure_context_offset;
}

bool MayBeContextOffset(int32_t offset) {
	return offset == AOT_Closure_context_offset;
}

int32_t OuterTypeArgumentsOffset(const dart::Function&) {
	return (int32_t)dart::Closure::function_type_arguments_offset();
}

std::optional<int32_t> ClassTypeArgumentsOffset(const dart::Function&) {
	return std::nullopt;
}
#endif

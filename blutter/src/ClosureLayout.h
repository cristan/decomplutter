#pragma once
#include <cstdint>

int32_t ContextOffset(const dart::Function& closure);
bool MayBeContextOffset(int32_t offset);
// The offset in the closure object of the type arguments of the function around the closure.
int32_t OuterTypeArgumentsOffset(const dart::Function& closure);
// The offset in the closure object of the type arguments of the class around the closure.
int32_t ClassTypeArgumentsOffset(const dart::Function& closure);

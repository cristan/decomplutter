#pragma once
#include <cstdint>
#include <optional>

int32_t ContextOffset(const dart::Function& closure);
bool MayBeContextOffset(int32_t offset);
// The offset in the closure object of the type arguments of the function around the closure.
int32_t OuterTypeArgumentsOffset(const dart::Function& closure);
// The offset in the closure object of the surrounding class's type arguments,
// or nothing when it has no such field, or before Dart 3.13.
std::optional<int32_t> ClassTypeArgumentsOffset(const dart::Function& closure);

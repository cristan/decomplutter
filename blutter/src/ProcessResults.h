#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Returns resultOf(0) up to resultOf(count - 1),
// each worked out by its own copy of this process, except on Windows.
std::vector<std::string> resultsOfProcesses(size_t count, const std::function<std::string(size_t index)>& resultOf);

#ifdef __APPLE__
uint64_t cpuInstructionsIncludingCopies();
#endif

// For classes whose pointers are sent between processes.
// Making an object in a copy throws, as its address means nothing in the first process.
struct MadeInFirstProcess {
	MadeInFirstProcess();
};

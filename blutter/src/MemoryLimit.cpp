#include "pch.h"
#include "MemoryLimit.h"
#include <chrono>
#include <cstdlib>
#include <thread>
#ifdef _WIN32
#include <psapi.h>
#else
#include <csignal>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#else
#include <fstream>
#include <iterator>
#endif
#endif

static uint64_t computerMemory()
{
#ifdef _WIN32
	MEMORYSTATUSEX status{ .dwLength = sizeof(status) };
	GlobalMemoryStatusEx(&status);
	return status.ullTotalPhys;
#else
	return static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * sysconf(_SC_PAGE_SIZE);
#endif
}

#ifndef _WIN32
static std::vector<pid_t> childProcesses()
{
#ifdef __APPLE__
	std::vector<pid_t> processes(100);
	const int count = proc_listchildpids(getpid(), processes.data(), static_cast<int>(processes.size() * sizeof(pid_t)));
	processes.resize(std::max(count, 0));
	return processes;
#else
	std::ifstream children(std::format("/proc/{0}/task/{0}/children", getpid()));
	return { std::istream_iterator<pid_t>(children), {} };
#endif
}

static uint64_t memoryOf(pid_t process)
{
#ifdef __APPLE__
	rusage_info_v0 usage{};
	proc_pid_rusage(process, RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t*>(&usage));
	// Includes compressed and swapped memory.
	return usage.ri_phys_footprint;
#else
	// Memory that processes share is divided between them in Pss.
	std::ifstream usage(std::format("/proc/{}/smaps_rollup", process));
	uint64_t kilobytes = 0;
	for (std::string word; usage >> word;) {
		uint64_t size;
		if ((word == "Pss:" || word == "SwapPss:") && usage >> size)
			kilobytes += size;
	}
	return kilobytes * 1024;
#endif
}
#endif

static uint64_t usedMemory()
{
#ifdef _WIN32
	PROCESS_MEMORY_COUNTERS counters{};
	GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
	return counters.PagefileUsage;
#else
	uint64_t used = memoryOf(getpid());
	for (const auto child : childProcesses())
		used += memoryOf(child);
	return used;
#endif
}

void startLimitingMemory()
{
	// macOS doesn't enforce the memory limits of setrlimit.
	std::thread([limit = computerMemory() / 2] {
		while (usedMemory() <= limit)
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		std::cerr << std::format("Stopped decomplutter, because it used more than {:.0f} GB, half of this computer's memory\n", limit / double(1 << 30));
#ifndef _WIN32
		for (const auto child : childProcesses())
			kill(child, SIGKILL);
#endif
		std::_Exit(1);
	}).detach();
}

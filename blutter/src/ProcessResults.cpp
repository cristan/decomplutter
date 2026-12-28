#include "pch.h"
#include "ProcessResults.h"
#include <stdexcept>

static bool isCopy = false;

MadeInFirstProcess::MadeInFirstProcess()
{
	if (isCopy)
		throw std::logic_error("only the first process can make classes, functions, stubs and fields");
}

#ifdef _WIN32

std::vector<std::string> resultsOfProcesses(size_t count, const std::function<std::string(size_t index)>& resultOf)
{
	std::vector<std::string> results;
	for (size_t index = 0; index < count; ++index)
		results.push_back(resultOf(index));
	return results;
}

#else

#include <csignal>
#include <cstdio>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif

#ifdef __APPLE__
static uint64_t instructionsOfCopies = 0;

static uint64_t cpuInstructionsOf(pid_t process)
{
	rusage_info_v4 usage{};
	proc_pid_rusage(process, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&usage));
	return usage.ri_instructions;
}

uint64_t cpuInstructionsIncludingCopies()
{
	return cpuInstructionsOf(getpid()) + instructionsOfCopies;
}
#endif

[[noreturn]] static void runCopy(size_t index, const std::function<std::string(size_t index)>& resultOf, FILE* output)
{
	isCopy = true;
	try {
		const auto result = resultOf(index);
		if (std::fwrite(result.data(), 1, result.size(), output) != result.size() || std::fclose(output) != 0)
			throw std::system_error(errno, std::generic_category(), "can't send the result of a process");
		_exit(0);
	}
	catch (const std::exception& error) {
		std::cerr << "exception: " << error.what() << "\n";
		_exit(1);
	}
}

std::vector<std::string> resultsOfProcesses(size_t count, const std::function<std::string(size_t index)>& resultOf)
{
	std::cout.flush();
	// When SIGCHLD is ignored, which a process can inherit, waitpid gets no status.
	std::signal(SIGCHLD, SIG_DFL);
	std::vector<std::pair<pid_t, FILE*>> processes;
	for (size_t index = 0; index < count; ++index) {
		int pipeEnds[2];
		pid_t id;
		if (pipe(pipeEnds) == -1 || (id = fork()) == -1)
			throw std::system_error(errno, std::generic_category(), "can't start a process");
		if (id == 0) {
			// With this end open, sending would wait forever after the first process is killed.
			close(pipeEnds[0]);
			runCopy(index, resultOf, fdopen(pipeEnds[1], "w"));
		}
		close(pipeEnds[1]);
		processes.emplace_back(id, fdopen(pipeEnds[0], "r"));
	}

	std::vector<std::string> results;
	std::string failure;
	for (const auto& [id, output] : processes) {
		auto& result = results.emplace_back();
		std::array<char, 65536> buffer;
		while (const auto size = std::fread(buffer.data(), 1, buffer.size(), output))
			result.append(buffer.data(), size);
		std::fclose(output);
#ifdef __APPLE__
		siginfo_t ended;
		waitid(P_PID, id, &ended, WEXITED | WNOWAIT);
		instructionsOfCopies += cpuInstructionsOf(id);
#endif
		int status;
		waitpid(id, &status, 0);
		if (status != 0)
			failure = WIFSIGNALED(status) ? std::format("signal {} stopped one of the processes", WTERMSIG(status)) : "one of the processes failed";
	}
	if (!failure.empty())
		throw std::runtime_error(failure);
	return results;
}

#endif

#include "pch.h"
#include "DartApp.h"
#include "DartDumper.h"
#include "sdk_reader/DartSource.h"
#include "CodeAnalyzer.h"
#include "FridaWriter.h"
#include "MemoryLimit.h"
#include "ProcessResults.h"
#include "args.hxx"
#include <filesystem>

int main(int argc, char** argv)
{
	args::ArgumentParser parser("B(l)utter - Reversing flutter application", "");
	args::HelpFlag help(parser, "help", "Display this help menu", { 'h', "help" });
	args::Group reqGrp(parser, "Required arguments", args::Group::Validators::All);
	args::ValueFlag<std::string> infile(reqGrp, "infile", "libapp file", { 'i', "in" });
	args::ValueFlag<std::string> outdir(reqGrp, "outdir", "out path", { 'o', "out"});
	args::ValueFlag<std::string> dartSdkLib(parser, "directory", "sdk/lib in the source of the Dart SDK", { "dart-sdk-lib" });
	args::ValueFlag<std::string> flutter(parser, "directory", "the source of Flutter, for which --dart-sdk-lib is needed too", { "flutter" });
#if defined(_WIN32) || defined(NO_CODE_ANALYSIS)
	constexpr int defaultProcessCount = 1;
#else
	constexpr int defaultProcessCount = 4;
#endif
	args::ValueFlag<int> jobs(parser, "count", "worker processes for generating Dart (1-64)", { "jobs" }, defaultProcessCount);

	try {
		parser.ParseCLI(argc, argv);
		const auto processCount = args::get(jobs);
		if (processCount < 1 || processCount > 64)
			throw args::ValidationError("--jobs must be between 1 and 64");
#if defined(_WIN32) || defined(NO_CODE_ANALYSIS)
		if (processCount != 1)
			throw args::ValidationError("--jobs must be 1 on Windows or without code analysis");
#endif
		startLimitingMemory();

		auto& libappPath = args::get(infile);

		std::filesystem::path outDir{ args::get(outdir) };
		std::error_code ec;
		if (!std::filesystem::create_directories(outDir, ec) && ec.value() != 0) {
			std::cerr << "Failed to create output directory: " << ec.message() << "\n";
			return 1;
		}

		DartApp app{ libappPath.c_str() };
		std::cout << std::format("libapp is loaded at {:#x}\n", app.base());
		std::cout << std::format("Dart heap at {:#x}\n", app.heap_base());

		std::optional<source::DartSource> source;
		if (dartSdkLib)
			source.emplace(args::get(dartSdkLib), flutter ? std::optional<std::filesystem::path>(args::get(flutter)) : std::nullopt);
		app.EnterScope();
		if (source)
			app.RestoreNames(*source);
		app.LoadInfo();
		if (source) {
			app.LoadSourceClasses(*source);
			app.LoadInlinedMembers(*source);
			source.reset();
		}
		app.PickClassNames();
		app.AddMergedMembers();
		app.PickPublicNamesOfFunctions();
		app.FindOverridingClasses();
		app.ExitScope();

		app.EnterScope();
#ifndef NO_CODE_ANALYSIS
		std::cout << "Analyzing the application\n";
		CodeAnalyzer analyzer{ app };
		analyzer.AnalyzeAll();
#endif

		DartDumper dumper{ app, static_cast<size_t>(processCount) };
		std::cout << "Generating Dart files\n";
		dumper.Dump4Ida(outDir / "ida_script");
		dumper.DumpCode(outDir / "dart");

		std::cout << "Generating Frida script\n";
		FridaWriter fwriter{ app };
		fwriter.Create((outDir / "blutter_frida.js").string().c_str());

		app.ExitScope();
#ifdef __APPLE__
		std::cout << std::format("Executed {:.1f} billion CPU instructions\n", cpuInstructionsIncludingCopies() / 1e9);
#endif
	}
	catch (args::Help&) {
		std::cout << parser;
		return 0;
	}
	catch (args::ParseError& e) {
		std::cerr << e.what() << "\n";
		std::cerr << parser;
		return 1;
	}
	catch (args::ValidationError& e) {
		std::cerr << e.what() << "\n";
		std::cerr << parser;
		return 1;
	}
	catch (std::exception& e) {
		std::cerr << "exception: " << e.what() << "\n";
		return 1;
	}

	return 0;
}

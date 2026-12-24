#include "pch.h"
#include "DartLoader.h"
#include <stdexcept>

// Note: most running dart VM code from runtime/bin/main.cc

static void init_vm_flags()
{
	// From flutter/engine/runtime/dart_vm.cc
	const char* options[] = {
		//"--ignore-unrecognized-flags",
		//"--enable_mirrors=false",
		"--precompilation",
	};
	char* error = Dart_SetVMFlags(sizeof(options) / sizeof(*options), options);
	if (error)
		throw std::runtime_error(error);
}

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
static void init_dart()
{
	char* error = NULL;

	Dart_InitializeParams init_params;
	memset(&init_params, 0, sizeof(init_params));
	init_params.version = DART_INITIALIZE_PARAMS_CURRENT_VERSION;
	init_params.start_kernel_isolate = false;
	// Dart 3.13 removed the VM isolate, so there is no VM snapshot to pass here
	error = Dart_Initialize(&init_params);
	if (error) {
		throw std::runtime_error(error);
	}
}
#else
static void init_dart(const uint8_t* vm_snapshot_data, const uint8_t* vm_snapshot_instructions)
{
	char* error = NULL;

	Dart_InitializeParams init_params;
	memset(&init_params, 0, sizeof(init_params));
	init_params.version = DART_INITIALIZE_PARAMS_CURRENT_VERSION;
	init_params.vm_snapshot_data = vm_snapshot_data;
	init_params.vm_snapshot_instructions = vm_snapshot_instructions;
	init_params.start_kernel_isolate = false;
	// other params are no needed if snapshot is not run
	error = Dart_Initialize(&init_params);
	if (error) {
		throw std::runtime_error(error);
	}
}
#endif

static Dart_Isolate load_isolate(const uint8_t* isolate_snapshot_data, const uint8_t* isolate_snapshot_instructions)
{
	char* error = NULL;

	Dart_IsolateFlags flags;
	Dart_IsolateFlagsInitialize(&flags);
	flags.is_system_isolate = false;
	flags.null_safety = true;

	auto isolate = Dart_CreateIsolateGroup(nullptr, nullptr, isolate_snapshot_data,
		isolate_snapshot_instructions, &flags,
		nullptr, nullptr, &error);
	if (isolate == NULL) {
		throw std::runtime_error(error);
	}

	return isolate;
}

Dart_Isolate DartLoader::Load(LibAppInfo& libInfo)
{
	init_vm_flags();

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	init_dart();
#else
	init_dart(libInfo.vm_snapshot_data, libInfo.vm_snapshot_instructions);
#endif

	auto isolate = load_isolate(libInfo.isolate_snapshot_data, libInfo.isolate_snapshot_instructions);

	return isolate;
}

template<typename T>
inline void ignore_result(const T& /* unused result */) {}

void DartLoader::Unload()
{
	if (Dart_CurrentIsolate() != nullptr) {
		Dart_ShutdownIsolate();
	}
	ignore_result(Dart_Cleanup());
}

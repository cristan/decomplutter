cmake_minimum_required (VERSION 3.24)

project(blutter)
if (NOT DEFINED DARTLIB)
	message(FATAL_ERROR "Please define DARTLIB to build the Blutter project")
endif()
if (NOT ${DARTLIB} MATCHES "^dartvm")
	message(FATAL_ERROR "DARTLIB name should start with 'dartvm'")
endif()

set(BINNAME "${PROJECT_NAME}_${DARTLIB}${NAME_SUFFIX}")

set(CMAKE_INSTALL_PREFIX "${PROJECT_SOURCE_DIR}/../bin" CACHE PATH "" FORCE)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED True)
set(CMAKE_CXX_EXTENSIONS OFF)
if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
	# for macOS only
	cmake_path(GET CMAKE_CXX_COMPILER PARENT_PATH LLVM_BIN_DIR)
	# <format> library is experimental in clang 15 and 16
	add_compile_options(-fexperimental-library)
	# need an extra lib for experimental library
	add_link_options(-fexperimental-library -L${LLVM_BIN_DIR}/../lib/c++ -dead_strip)
endif()

find_package(${DARTLIB} REQUIRED PATHS "${PROJECT_SOURCE_DIR}/../packages")
include(FetchContent)
set(CAPSTONE_ARCHITECTURE_DEFAULT OFF)
set(CAPSTONE_ARM64_SUPPORT ON)
FetchContent_Declare(capstone
	URL https://github.com/capstone-engine/capstone/archive/refs/tags/5.0.9.tar.gz
	URL_HASH SHA256=0619da31af08152600af95c481527ef6d756c0a8404fca7544a4fdf6dfc2c0f9
)
# Both have a CMakeLists.txt that builds more than the parser, so SOURCE_SUBDIR names a folder without one.
FetchContent_Declare(tree_sitter
	URL https://github.com/tree-sitter/tree-sitter/archive/refs/tags/v0.27.3.tar.gz
	URL_HASH SHA256=4aa0c32f52ea3088a26e96caded6c663ff8f10069a0e11011f15f320c0e0e0d7
	SOURCE_SUBDIR lib
)
FetchContent_Declare(tree_sitter_dart
	URL https://github.com/nielsenko/tree-sitter-dart/archive/refs/tags/v0.3.0.tar.gz
	URL_HASH SHA256=de1929255e0d8782fe7c638f78e83c231c4ad0703b844ce60b105c058bd7e75d
	SOURCE_SUBDIR src
)
FetchContent_MakeAvailable(capstone tree_sitter tree_sitter_dart)
add_library(dart_parser STATIC ${tree_sitter_SOURCE_DIR}/lib/src/lib.c ${tree_sitter_dart_SOURCE_DIR}/src/parser.c ${tree_sitter_dart_SOURCE_DIR}/src/scanner.c)
set_target_properties(dart_parser PROPERTIES C_STANDARD 11)
target_include_directories(dart_parser PUBLIC ${tree_sitter_SOURCE_DIR}/lib/include PRIVATE ${tree_sitter_SOURCE_DIR}/lib/src)

# Add source to this project's executable.
set(SRCDIR "src")
include(sourcelist.cmake)
list(TRANSFORM SRCS PREPEND "${SRCDIR}/")
add_executable(${BINNAME} ${SRCS})
target_include_directories(${BINNAME} PRIVATE ${SRCDIR})

target_link_libraries(${BINNAME} PRIVATE ${DARTLIB} capstone_static dart_parser)

if (MSVC)
	# Dart 3.13's regexp references ICU (UnicodeSet/UnicodeString and u_* property APIs).
	# The Dart VM static lib is compiled against external/icu-windows (ICU 73), but
	# find_package(ICU) in scripts/CMakeLists.txt resolves the library to the Windows SDK
	# copy (wrong version, without the _73 symbols), so link the matching ICU 73 libs here.
	set(BLUTTER_ICU_LIB_DIR "${PROJECT_SOURCE_DIR}/../external/icu-windows/lib64")
	target_link_libraries(${BINNAME} PRIVATE
		"${BLUTTER_ICU_LIB_DIR}/icuuc.lib"
		"${BLUTTER_ICU_LIB_DIR}/icuin.lib"
		"${BLUTTER_ICU_LIB_DIR}/icudt.lib")
endif()

target_precompile_headers(${BINNAME} PRIVATE "${SRCDIR}/pch.h")
set_target_properties(${BINNAME} PROPERTIES UNITY_BUILD ON)

if (MSVC)
	# for dynamic function (exception) table
	target_link_libraries(${BINNAME} PRIVATE ntdll)
	# remove compiler exception handler options
	#string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})
	# remove compiler RTTI option
	string(REPLACE "/GR" "" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})
	#set(cc_opts /Oy /GR- /EHs-c-)
	if (CMAKE_GENERATOR MATCHES "Visual Studio")
		# use SEMIDBG for enabling ASSERT macro while linking against release build of Dart VM
		set(cc_opts /GR- /MD /D SEMIDBG)
		set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT ${BINNAME})
		set_target_properties(${BINNAME} PROPERTIES VS_DEBUGGER_COMMAND_ARGUMENTS "${DBG_CMD}")
	else()
		# assume Ninja
		set(cc_opts /Oy /GR- /sdl- /Oi /GL /Gy /Zc:wchar_t /Zc:inline)
		target_link_options(${BINNAME} PRIVATE /LTCG /OPT:REF /OPT:ICF)
	endif()
else()
	# TODO: gcc options to remove dead code in static dartvm library
	set(cc_opts
		-O3 -fno-rtti
		-fvisibility=hidden -fvisibility-inlines-hidden -fno-omit-frame-pointer
		#-Wl,--gc-sections
		#-fno-exceptions -Wall
	)
endif()

get_filename_component(FRIDA_TEMPLATE_DIR "${PROJECT_SOURCE_DIR}/../scripts/" ABSOLUTE)
set(defines NDEBUG FRIDA_TEMPLATE_DIR="${FRIDA_TEMPLATE_DIR}")
if (NO_CODE_ANALYSIS)
	set(defines ${defines} NO_CODE_ANALYSIS)
endif()
if (NO_REGISTER_ARGUMENTS)
	set(defines ${defines} NO_REGISTER_ARGUMENTS)
endif()
if (NO_METHOD_EXTRACTOR_STUB)
	set(defines ${defines} NO_METHOD_EXTRACTOR_STUB)
endif()
if (NO_SHARED_FIELD_TABLE)
	set(defines ${defines} NO_SHARED_FIELD_TABLE)
endif()
if (UNIFORM_INTEGER_ACCESS)
	set(defines ${defines} UNIFORM_INTEGER_ACCESS)
endif()
if (UNKNOWN_DART_CODE_HAS_PAYLOAD)
	set(defines ${defines} UNKNOWN_DART_CODE_HAS_PAYLOAD)
endif()
if (BLUTTER_DART_SINGLE_SNAPSHOT)
	set(defines ${defines} BLUTTER_DART_SINGLE_SNAPSHOT)
endif()
target_compile_definitions(${BINNAME} PRIVATE ${defines})

target_compile_options(${BINNAME} PRIVATE ${cc_opts})

cmake_path(SET DST_DIR NORMALIZE "${PROJECT_SOURCE_DIR}/../bin")
install (TARGETS ${BINNAME} RUNTIME DESTINATION ${DST_DIR})

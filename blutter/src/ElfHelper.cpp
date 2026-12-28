#include "pch.h"
#include "ElfHelper.h"
#include "MachOImageReader.h"

PRAGMA_WARNING(push, 0)
#include <platform/elf.h>
PRAGMA_WARNING(pop)

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#if defined(_WIN32) || defined(WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace dart::elf;

namespace {

constexpr uint8_t kElfMagic[4] = {0x7f, 'E', 'L', 'F'};

void require_range(size_t size, uint64_t offset, uint64_t length, const char* label) {
	if (offset > size || length > static_cast<uint64_t>(size) - offset)
		throw std::invalid_argument(std::string("ELF: ") + label + " out of file range");
}

std::shared_ptr<MappedFile> map_file(const char* path) {
	if (path == nullptr || *path == '\0')
		throw std::invalid_argument("input path is empty");

#if defined(_WIN32) || defined(WIN32)
	HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		throw std::runtime_error(std::string("cannot open input file: ") + path);

	LARGE_INTEGER length{};
	if (!GetFileSizeEx(file, &length) || length.QuadPart <= 0 ||
		static_cast<unsigned long long>(length.QuadPart) > std::numeric_limits<size_t>::max()) {
		CloseHandle(file);
		throw std::runtime_error("input file size is invalid");
	}

	HANDLE map = CreateFileMappingA(file, nullptr, PAGE_WRITECOPY, 0, 0, nullptr);
	CloseHandle(file);
	if (map == nullptr)
		throw std::runtime_error("failed to create a read-only input mapping");
	void* address = MapViewOfFile(map, FILE_MAP_COPY, 0, 0, 0);
	CloseHandle(map);
	if (address == nullptr)
		throw std::runtime_error("failed to map input file");
	return std::make_shared<MappedFile>(static_cast<const uint8_t*>(address),
		static_cast<size_t>(length.QuadPart), address);
#else
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		throw std::runtime_error(std::string("cannot open input file: ") + path);
	struct stat status{};
	if (fstat(fd, &status) != 0 || status.st_size <= 0 ||
		static_cast<uintmax_t>(status.st_size) > std::numeric_limits<size_t>::max()) {
		close(fd);
		throw std::runtime_error("input file size is invalid");
	}
	const size_t size = static_cast<size_t>(status.st_size);
	void* address = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	close(fd);
	if (address == MAP_FAILED)
		throw std::runtime_error("failed to map input file");
	return std::make_shared<MappedFile>(static_cast<const uint8_t*>(address), size, address);
#endif
}

bool has_elf_magic(const uint8_t* data, size_t size) {
	return data != nullptr && size >= sizeof(kElfMagic) && std::memcmp(data, kElfMagic, sizeof(kElfMagic)) == 0;
}

uint64_t elf_symbol_file_offset(const uint8_t* elf, size_t size, const ElfHeader& header,
	uint64_t value, uint64_t symbol_size) {
	if (header.program_table_entry_size == sizeof(ProgramHeader) && header.num_program_headers != 0) {
		const uint64_t table_size = static_cast<uint64_t>(header.num_program_headers) * sizeof(ProgramHeader);
		require_range(size, header.program_table_offset, table_size, "program header table");
		const auto* programs = reinterpret_cast<const ProgramHeader*>(elf + header.program_table_offset);
		for (uint16_t index = 0; index < header.num_program_headers; ++index) {
			const auto& program = programs[index];
			if (program.type != ProgramHeaderType::PT_LOAD || value < program.memory_offset)
				continue;
			const uint64_t delta = value - program.memory_offset;
			if (delta > program.file_size || symbol_size > program.file_size - delta)
				continue;
			if (program.file_offset > std::numeric_limits<uint64_t>::max() - delta)
				throw std::invalid_argument("ELF: symbol file offset overflows");
			const uint64_t file_offset = program.file_offset + delta;
			require_range(size, file_offset, std::max<uint64_t>(symbol_size, 1), "symbol");
			return file_offset;
		}
		throw std::invalid_argument("ELF: snapshot symbol is not mapped to a file-backed PT_LOAD segment");
	}

	// Some older AOT containers store p_vaddr == p_offset and omit a program
	// header table. Preserve that layout while still checking the whole range.
	require_range(size, value, std::max<uint64_t>(symbol_size, 1), "symbol");
	return value;
}

const uint8_t* macho_snapshot_pointer(const macho::Image& image, std::string_view name) {
	const auto symbol = image.FindSymbol(name);
	if (!symbol)
		throw std::invalid_argument("Mach-O: missing Dart snapshot symbol " + std::string(name));
	const auto file_offset = image.FileOffsetForVMAddress(symbol->value);
	if (!file_offset)
		throw std::invalid_argument("Mach-O: snapshot symbol is not in a file-backed segment:" + std::string(name));
	return image.bytes() + *file_offset;
}

}  // namespace

MappedFile::MappedFile(const uint8_t* data, size_t size, void* mapping)
	: data_(data), size_(size), mapping_(mapping) {}

MappedFile::~MappedFile() {
	if (mapping_ == nullptr) return;
#if defined(_WIN32) || defined(WIN32)
	UnmapViewOfFile(mapping_);
#else
	munmap(mapping_, size_);
#endif
}

LibAppInfo ElfHelper::findSnapshots(const uint8_t* elf, size_t size)
{
	if (!has_elf_magic(elf, size))
		throw std::invalid_argument("ELF: input magic is invalid or incomplete");
	require_range(size, 0, sizeof(ElfHeader), "ELF header");
	const auto* header = reinterpret_cast<const ElfHeader*>(elf);
	if (header->ident[4] != 2)
		throw std::invalid_argument("ELF: only 64-bit inputs are supported");
	if (header->ident[5] != 1)
		throw std::invalid_argument("ELF: only little-endian inputs are supported");
	if (header->machine != 183)
		throw std::invalid_argument("ELF: only AArch64 snapshot inputs are supported");
	if (header->num_program_headers != 0 && header->program_table_entry_size != sizeof(ProgramHeader))
		throw std::invalid_argument("ELF: program header entry size does not match");
	if (header->section_table_entry_size != sizeof(SectionHeader))
		throw std::invalid_argument("ELF: section header entry size does not match");
	if (header->num_section_headers == 0)
		throw std::invalid_argument("ELF: section table is missing");
	const uint64_t section_table_size = static_cast<uint64_t>(header->num_section_headers) * sizeof(SectionHeader);
	require_range(size, header->section_table_offset, section_table_size, "section table");
	const auto* sections = reinterpret_cast<const SectionHeader*>(elf + header->section_table_offset);

	const SectionHeader* dynamic_symbols = nullptr;
	const SectionHeader* dynamic_strings = nullptr;
	for (uint16_t index = 0; index < header->num_section_headers; ++index) {
		const auto& section = sections[index];
		if (section.type != SectionHeaderType::SHT_DYNSYM) continue;
		if (section.entry_size != sizeof(Symbol) || section.file_size % sizeof(Symbol) != 0)
			throw std::invalid_argument("ELF: invalid DYNSYM entry size");
		if (section.link >= header->num_section_headers)
			throw std::invalid_argument("ELF: DYNSYM string table index exceeds the section table");
		const auto& strings = sections[section.link];
		if (strings.type != SectionHeaderType::SHT_STRTAB)
			throw std::invalid_argument("ELF: DYNSYM link does not point to a string table");
		require_range(size, section.file_offset, section.file_size, "DYNSYM");
		require_range(size, strings.file_offset, strings.file_size, "DYNSYM string table");
		if (dynamic_symbols != nullptr)
			throw std::invalid_argument("ELF: multiple DYNSYM sections make the snapshot table ambiguous");
		dynamic_symbols = &section;
		dynamic_strings = &strings;
	}
	if (dynamic_symbols == nullptr || dynamic_strings == nullptr)
		throw std::invalid_argument("ELF: dynamic symbol table or its string table is missing");

	const auto* symbols = reinterpret_cast<const Symbol*>(elf + dynamic_symbols->file_offset);
	const auto* strings = reinterpret_cast<const char*>(elf + dynamic_strings->file_offset);
	const size_t strings_size = static_cast<size_t>(dynamic_strings->file_size);
	LibAppInfo result{
		.mapping = nullptr,
		.lib = elf,
		.lib_size = size,
		.vm_snapshot_data = nullptr,
		.vm_snapshot_instructions = nullptr,
		.isolate_snapshot_data = nullptr,
		.isolate_snapshot_instructions = nullptr,
	};

	for (uint64_t index = 0; index < dynamic_symbols->file_size / sizeof(Symbol); ++index) {
		const auto& symbol = symbols[index];
		if (symbol.info == 0) continue;
		if (symbol.name >= strings_size)
			throw std::invalid_argument("ELF: symbol name offset exceeds the string table");
		const char* name = strings + symbol.name;
		const size_t remaining = strings_size - symbol.name;
		const void* terminator = std::memchr(name, '\0', remaining);
		if (terminator == nullptr)
			throw std::invalid_argument("ELF: symbol name is not NUL terminated");
		const uint64_t symbol_size = symbol.size;
		const uint64_t file_offset = elf_symbol_file_offset(elf, size, *header, symbol.value, symbol_size);
		const uint8_t* address = elf + file_offset;

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
		if (std::strcmp(name, kSnapshotDataAsmSymbol) == 0) result.isolate_snapshot_data = address;
		else if (std::strcmp(name, kSnapshotTextAsmSymbol) == 0) result.isolate_snapshot_instructions = address;
#else
		if (std::strcmp(name, kVmSnapshotDataAsmSymbol) == 0) result.vm_snapshot_data = address;
		else if (std::strcmp(name, kVmSnapshotInstructionsAsmSymbol) == 0) result.vm_snapshot_instructions = address;
		else if (std::strcmp(name, kIsolateSnapshotDataAsmSymbol) == 0) result.isolate_snapshot_data = address;
		else if (std::strcmp(name, kIsolateSnapshotInstructionsAsmSymbol) == 0) result.isolate_snapshot_instructions = address;
#endif
	}

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	if (result.isolate_snapshot_data == nullptr || result.isolate_snapshot_instructions == nullptr)
		throw std::invalid_argument("ELF: Dart single-snapshot data/text symbol is missing");
#else
	if (result.vm_snapshot_data == nullptr || result.vm_snapshot_instructions == nullptr ||
		result.isolate_snapshot_data == nullptr || result.isolate_snapshot_instructions == nullptr)
		throw std::invalid_argument("ELF: Dart VM/isolate snapshot symbol is missing");
#endif
	return result;
}

LibAppInfo ElfHelper::MapLibAppSo(const char* path)
{
	auto mapping = map_file(path);
	const uint8_t* bytes = mapping->data();
	const size_t size = mapping->size();

	if (has_elf_magic(bytes, size)) {
		auto result = findSnapshots(bytes, size);
		result.mapping = std::move(mapping);
		return result;
	}

#if defined(DART_TARGET_OS_MACOS) || defined(DART_TARGET_OS_MACOS_IOS)
	try {
		const auto outer = macho::Image::Parse(bytes, size);
		outer.RequireUnencrypted();

		// Flutter iOS AOT framework binaries commonly expose the snapshot
		// symbols directly. Older layouts can instead carry an ELF or Mach-O
		// snapshot container in the __dart_app_snap LC_NOTE payload below.
		LibAppInfo direct{
			.mapping = mapping,
			.lib = bytes,
			.lib_size = size,
			.vm_snapshot_data = nullptr,
			.vm_snapshot_instructions = nullptr,
			.isolate_snapshot_data = nullptr,
			.isolate_snapshot_instructions = nullptr,
		};
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
		const auto direct_data = outer.FindSymbol(kSnapshotDataAsmSymbol);
		const auto direct_text = outer.FindSymbol(kSnapshotTextAsmSymbol);
		if (direct_data && direct_text) {
			direct.isolate_snapshot_data = macho_snapshot_pointer(outer, kSnapshotDataAsmSymbol);
			direct.isolate_snapshot_instructions = macho_snapshot_pointer(outer, kSnapshotTextAsmSymbol);
			return direct;
		}
		const bool has_direct_snapshot_symbol = direct_data || direct_text;
#else
		const auto direct_vm_data = outer.FindSymbol(kVmSnapshotDataAsmSymbol);
		const auto direct_vm_text = outer.FindSymbol(kVmSnapshotInstructionsAsmSymbol);
		const auto direct_isolate_data = outer.FindSymbol(kIsolateSnapshotDataAsmSymbol);
		const auto direct_isolate_text = outer.FindSymbol(kIsolateSnapshotInstructionsAsmSymbol);
		if (direct_vm_data && direct_vm_text && direct_isolate_data && direct_isolate_text) {
			direct.vm_snapshot_data = macho_snapshot_pointer(outer, kVmSnapshotDataAsmSymbol);
			direct.vm_snapshot_instructions = macho_snapshot_pointer(outer, kVmSnapshotInstructionsAsmSymbol);
			direct.isolate_snapshot_data = macho_snapshot_pointer(outer, kIsolateSnapshotDataAsmSymbol);
			direct.isolate_snapshot_instructions = macho_snapshot_pointer(outer, kIsolateSnapshotInstructionsAsmSymbol);
			return direct;
		}
		const bool has_direct_snapshot_symbol =
			direct_vm_data || direct_vm_text || direct_isolate_data || direct_isolate_text;
#endif
		if (has_direct_snapshot_symbol && !outer.FindNote("__dart_app_snap"))
			throw std::invalid_argument("Mach-O: direct Dart snapshot symbols are incomplete and no __dart_app_snap note exists");

		const auto payload = outer.NotePayload("__dart_app_snap");
		if (payload.size() >= sizeof(kElfMagic) && std::memcmp(payload.data(), kElfMagic, sizeof(kElfMagic)) == 0) {
			auto result = findSnapshots(payload.data(), payload.size());
			result.mapping = std::move(mapping);
			result.lib = bytes;
			result.lib_size = size;
			return result;
		}

		const auto snapshot = outer.ParseMachOAtNote("__dart_app_snap");
		snapshot.RequireUnencrypted();
		LibAppInfo result{
			.mapping = std::move(mapping),
			.lib = bytes,
			.lib_size = size,
			.vm_snapshot_data = nullptr,
			.vm_snapshot_instructions = nullptr,
			.isolate_snapshot_data = nullptr,
			.isolate_snapshot_instructions = nullptr,
		};

#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
		result.isolate_snapshot_data = macho_snapshot_pointer(snapshot, kSnapshotDataAsmSymbol);
		result.isolate_snapshot_instructions = macho_snapshot_pointer(snapshot, kSnapshotTextAsmSymbol);
#else
		result.vm_snapshot_data = macho_snapshot_pointer(snapshot, kVmSnapshotDataAsmSymbol);
		result.vm_snapshot_instructions = macho_snapshot_pointer(snapshot, kVmSnapshotInstructionsAsmSymbol);
		result.isolate_snapshot_data = macho_snapshot_pointer(snapshot, kIsolateSnapshotDataAsmSymbol);
		result.isolate_snapshot_instructions = macho_snapshot_pointer(snapshot, kIsolateSnapshotInstructionsAsmSymbol);
#endif
		return result;
	}
	catch (const std::invalid_argument&) {
		throw;
	}
#else
	throw std::invalid_argument("Mach-O: the current Dart VM analyzer was not built for the iOS/macOS arm64 target");
#endif
}

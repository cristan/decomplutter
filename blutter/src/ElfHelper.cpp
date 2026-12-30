#include "pch.h"
#include "ElfHelper.h"
PRAGMA_WARNING(push, 0)
#include <platform/elf.h>
#if defined(DART_TARGET_OS_MACOS)
// old dart version has no mach_o.h
//#include <platform/mach_o.h>
#endif
PRAGMA_WARNING(pop)
#include <algorithm>
#include <stdexcept>
#if defined(_WIN32) || defined(WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
//#include <dlfcn.h>
#include <sys/mman.h>
#endif // #if defined(_WIN32) || defined(WIN32)

struct ElfIdent {
	uint8_t ei_magic[4];
	uint8_t ei_class;
	uint8_t ei_data;
	uint8_t ei_version;
	uint8_t ei_osabi;
	uint8_t ei_abiversion;
	uint8_t pad1[7];
};

using namespace dart::elf;

#ifdef _WIN32
static void* load_map_file(const char* path, uint64_t& size)
{
	HANDLE hFile = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile == INVALID_HANDLE_VALUE) {
		printf("\nCannot find %s\n", path);
		return NULL;
	}

	LARGE_INTEGER length;
	if (!GetFileSizeEx(hFile, &length)) {
		CloseHandle(hFile);
		return nullptr;
	}
	size = length.QuadPart;

	// because Dart API requires only snapshot buffer addresses (no relative access across snapshot),
	//   so we can just mapping a whole file and find address of snapshots
	HANDLE hMapFile = CreateFileMapping(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
	if (!hMapFile) {
		CloseHandle(hFile);
		return nullptr;
	}

	// need RW because dart initialization need writing data in BSS
	void* mem = MapViewOfFile(hMapFile, FILE_MAP_COPY, 0, 0, 0);
	CloseHandle(hMapFile);

	CloseHandle(hFile);
	return mem;
}
#else
static void* load_map_file(const char* path, uint64_t& size)
{
	// need RW because dart initialization need writing data in BSS
	int fd = open(path, O_RDONLY);
	struct stat st;

	if (fd < 0)
		return nullptr;
	if (fstat(fd, &st) != 0) {
		close(fd);
		return nullptr;
	}
	size = st.st_size;
	void* mem = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);

	close(fd);
	return mem == MAP_FAILED ? nullptr : mem;
}
#endif

static const uint8_t* snapshotAddress(const uint8_t* elf, uint64_t size, const Symbol& symbol)
{
	const auto* header = reinterpret_cast<const ElfHeader*>(elf);
	if (header->program_table_entry_size != sizeof(ProgramHeader) || header->program_table_offset > size
		|| header->num_program_headers > (size - header->program_table_offset) / sizeof(ProgramHeader))
		throw std::invalid_argument("ELF: Invalid program entry size");
	const auto* programs = reinterpret_cast<const ProgramHeader*>(elf + header->program_table_offset);
	const uint8_t* result = nullptr;
	for (uint16_t i = 0; i < header->num_program_headers; ++i) {
		const auto& program = programs[i];
		if (program.type != ProgramHeaderType::PT_LOAD || symbol.value < program.memory_offset)
			continue;
		const auto delta = symbol.value - program.memory_offset;
		if (delta >= program.file_size)
			continue;
		if (program.file_offset > size || program.file_size > size - program.file_offset || symbol.size > program.file_size - delta)
			throw std::invalid_argument("ELF: Snapshot extends past its file-backed segment");
		const auto* candidate = elf + program.file_offset + delta;
		if (result != nullptr && result != candidate)
			throw std::invalid_argument("ELF: Virtual address maps to multiple file offsets");
		result = candidate;
	}
	if (result == nullptr)
		throw std::invalid_argument("ELF: Virtual address is not file-backed");
	return result;
}

LibAppInfo ElfHelper::findSnapshots(const uint8_t* elf, uint64_t size)
{
	const auto* hdr = (const ElfHeader*)elf;
	if (hdr->section_table_entry_size != sizeof(SectionHeader) || hdr->section_table_offset > size
		|| hdr->num_section_headers > (size - hdr->section_table_offset) / sizeof(SectionHeader))
		throw std::invalid_argument("ELF: Invalid section entry size");

	const auto* section = (SectionHeader*)(elf + hdr->section_table_offset);
	const auto sh_num = hdr->num_section_headers;

	// find .dynstr and .dynsym sections, so we can map the section names
	const char* dynstr = nullptr;
	const Symbol* dynsym = nullptr;
	const Symbol* dynsym_end = nullptr;
	for (uint16_t i = 0; i < sh_num; i++, section++) {
		if ((section->type == SectionHeaderType::SHT_STRTAB || section->type == SectionHeaderType::SHT_DYNSYM)
			&& (section->file_offset > size || section->file_size > size - section->file_offset))
			throw std::invalid_argument("ELF: Symbol or string table extends past the file");
		if (section->type == SectionHeaderType::SHT_STRTAB && dynstr == nullptr) {
			// we want only .dynstr for .dynsym
			const char* strtab = (const char*)elf + section->file_offset;
			const char* last = strtab + section->file_size;
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
			const char* s_first = kSnapshotDataAsmSymbol;
			const char* s_last = s_first + strlen(kSnapshotDataAsmSymbol) + 1;
#else
			const char* s_first = kVmSnapshotDataAsmSymbol;
			const char* s_last = s_first + strlen(kVmSnapshotDataAsmSymbol) + 1;
#endif
			//if (memmem(strtab, section->s_size, kVmSnapshotDataAsmSymbol, strlen(kVmSnapshotDataAsmSymbol))) {
			if (std::search(strtab, last, s_first, s_last) != last) {
				// found it
				dynstr = strtab;
			}
		}
		if (section->type == SectionHeaderType::SHT_DYNSYM) {
			if (section->entry_size != sizeof(Symbol))
				throw std::invalid_argument("ELF: Invalid DYNSYM entry size");
			dynsym = (Symbol*)(elf + section->file_offset);
			dynsym_end = (Symbol*)(elf + section->file_offset + section->file_size);
		}
		if (dynsym != nullptr && dynstr != nullptr)
			break;
	}

	// find the required symbol addresses
#ifdef BLUTTER_DART_SINGLE_SNAPSHOT
	// Dart 3.13 merged the VM and isolate snapshots into a single data/text pair
	const uint8_t* snapshot_data = nullptr;
	const uint8_t* snapshot_text = nullptr;
	for (; dynsym < dynsym_end; dynsym++) {
		if (dynsym->info == 0)
			continue;

		const char* name = dynstr + dynsym->name;
		if (strcmp(name, kSnapshotDataAsmSymbol) == 0) {
			snapshot_data = snapshotAddress(elf, size, *dynsym);
		}
		else if (strcmp(name, kSnapshotTextAsmSymbol) == 0) {
			snapshot_text = snapshotAddress(elf, size, *dynsym);
		}
	}

	if (snapshot_data == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart Snapshot Data");
	if (snapshot_text == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart Snapshot Text");

	return LibAppInfo{
		.lib = elf,
		// no separate VM snapshot in this Dart version
		.vm_snapshot_data = nullptr,
		.vm_snapshot_instructions = nullptr,
		// keep the old field names, the single snapshot is the isolate one
		.isolate_snapshot_data = snapshot_data,
		.isolate_snapshot_instructions = snapshot_text,
	};
#else
	const uint8_t* vm_snapshot_data = nullptr;
	const uint8_t* vm_snapshot_instructions = nullptr;
	const uint8_t* isolate_snapshot_data = nullptr;
	const uint8_t* isolate_snapshot_instructions = nullptr;
	for (; dynsym < dynsym_end; dynsym++) {
		if (dynsym->info == 0)
			continue;

		const char* name = dynstr + dynsym->name;
		// Note: sym_size is no needed for dart VM (its blob contains size)
		if (strcmp(name, kVmSnapshotDataAsmSymbol) == 0) {
			vm_snapshot_data = snapshotAddress(elf, size, *dynsym);
		}
		else if (strcmp(name, kVmSnapshotInstructionsAsmSymbol) == 0) {
			vm_snapshot_instructions = snapshotAddress(elf, size, *dynsym);
		}
		else if (strcmp(name, kIsolateSnapshotDataAsmSymbol) == 0) {
			isolate_snapshot_data = snapshotAddress(elf, size, *dynsym);
		}
		else if (strcmp(name, kIsolateSnapshotInstructionsAsmSymbol) == 0) {
			isolate_snapshot_instructions = snapshotAddress(elf, size, *dynsym);
		}
	}

	if (vm_snapshot_data == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart VM Snapshot Data");
	if (vm_snapshot_instructions == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart VM Snapshot Instructions");
	if (isolate_snapshot_data == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart Isolate Snapshot Data");
	if (isolate_snapshot_instructions == nullptr)
		throw std::invalid_argument("ELF: Cannot find Dart Isolate Snapshot Instructions");

	return LibAppInfo{
		.lib = elf,
		.vm_snapshot_data = vm_snapshot_data,
		.vm_snapshot_instructions = vm_snapshot_instructions,
		.isolate_snapshot_data = isolate_snapshot_data,
		.isolate_snapshot_instructions = isolate_snapshot_instructions,
	};
#endif
}

LibAppInfo ElfHelper::MapLibAppSo(const char* path)
{
	uint64_t size = 0;
	void* lib = load_map_file(path, size);
	if (!lib || size < sizeof(ElfHeader))
		throw std::invalid_argument("Cannot read the ELF header");
	// quick and dirty parsing ELF to get symbol addresses
	uint8_t* elf = (uint8_t*)(lib);
#if defined(DART_TARGET_OS_MACOS)
	// Note: only new dart version getting snapshots from load command
	// <=2.17, use EXPORT name
	// <= v2.18,  load from sub SEGMENT_64, named "__CUSTOM" and section named "__dart_app_snap"
	// >= 2.19, LC_NOTE command is used
	auto header = (dart::mach_o::mach_header_64*)lib;
	switch (header->magic) {
	case dart::mach_o::MH_MAGIC:
	case dart::mach_o::MH_CIGAM:
		throw std::invalid_argument("Mach-O: Support only 64 bits");
	case dart::mach_o::MH_CIGAM_64:
		throw std::invalid_argument("Mach-O: Expected a host endian header");
	case dart::mach_o::MH_MAGIC_64:
		return size >= sizeof(mach_o::mach_header_64);
	default:
		throw std::invalid_argument("Mach-O: Invalid magic header");
	}
#else
	const auto* hdr = (ElfHeader*)elf;
	const auto* ident = (ElfIdent*)hdr->ident;
	if (memcmp(ident->ei_magic, "\x7f" "ELF", 4) != 0)
		throw std::invalid_argument("ELF: Invalid magic header"); // need ELF file
	if (ident->ei_data != 1)
		throw std::invalid_argument("ELF: Support only little endian"); // expect little-endian

	if (ident->ei_class != ELFCLASS64) { // 1 is 32 bits, 2 is 64 bits
		throw std::invalid_argument("ELF: Support only 64 bits"); // support only 64 bits
	}
	// expected e_machine
	//   3: x86, 0x28: ARM
	//   0x3e: x86-64, 0xB7: Aarch64
	// EM_386, EM_ARM, EM_X86_64, EM_AARCH64
	//hdr->e_machine;
#endif

	return findSnapshots(elf, size);
}

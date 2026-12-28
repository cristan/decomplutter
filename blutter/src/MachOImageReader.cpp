#include "MachOImageReader.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>

namespace macho {
namespace {

constexpr uint32_t kCpuTypeArm64 = 0x0100000c;
constexpr uint32_t kFatMagic = 0xcafebabe;
constexpr uint32_t kFatMagic64 = 0xcafebabf;
constexpr uint32_t kFatCigam = 0xbebafeca;
constexpr uint32_t kFatCigam64 = 0xbfbafeca;
constexpr uint32_t kMachMagic64 = 0xfeedfacf;
constexpr uint32_t kMachCigam64 = 0xcffaedfe;
constexpr uint32_t kLcSegment64 = 0x19;
constexpr uint32_t kLcSymtab = 0x02;
constexpr uint32_t kLcNote = 0x31;
constexpr uint32_t kLcEncryptionInfo = 0x21;
constexpr uint32_t kLcEncryptionInfo64 = 0x2c;
constexpr uint8_t kNStab = 0xe0;
constexpr uint8_t kNType = 0x0e;
constexpr uint8_t kNSection = 0x0e;
constexpr uint8_t kSZeroFill = 0x01;
constexpr uint8_t kSGbZeroFill = 0x0c;

struct Reader {
	const uint8_t* data;
	size_t size;
	bool little_endian;

	void range(uint64_t offset, uint64_t length, const char* what) const {
		if (offset > size || length > static_cast<uint64_t>(size) - offset)
			throw std::invalid_argument(std::string("Mach-O: ") + what + " out of file range");
	}

	uint16_t u16(uint64_t offset, const char* what) const {
		range(offset, 2, what);
		if (little_endian)
			return static_cast<uint16_t>(data[offset]) | (static_cast<uint16_t>(data[offset + 1]) << 8);
		return (static_cast<uint16_t>(data[offset]) << 8) | static_cast<uint16_t>(data[offset + 1]);
	}

	uint32_t u32(uint64_t offset, const char* what) const {
		range(offset, 4, what);
		uint32_t result = 0;
		if (little_endian) {
			for (int i = 3; i >= 0; --i) result = (result << 8) | data[offset + i];
		} else {
			for (int i = 0; i < 4; ++i) result = (result << 8) | data[offset + i];
		}
		return result;
	}

	uint64_t u64(uint64_t offset, const char* what) const {
		range(offset, 8, what);
		uint64_t result = 0;
		if (little_endian) {
			for (int i = 7; i >= 0; --i) result = (result << 8) | data[offset + i];
		} else {
			for (int i = 0; i < 8; ++i) result = (result << 8) | data[offset + i];
		}
		return result;
	}

	std::string fixed_string(uint64_t offset, size_t length, const char* what) const {
		range(offset, length, what);
		const char* begin = reinterpret_cast<const char*>(data + offset);
		const void* terminator = std::memchr(begin, '\0', length);
		const size_t count = terminator ? static_cast<const char*>(terminator) - begin : length;
		return std::string(begin, count);
	}
};

bool add_overflows(uint64_t left, uint64_t right) {
	return right > std::numeric_limits<uint64_t>::max() - left;
}

struct SliceRecord {
	uint32_t cpu_type;
	uint64_t offset;
	uint64_t size;
	uint32_t alignment;
};

std::vector<std::pair<uint64_t, uint64_t>> sorted_ranges(
	const std::vector<Segment>& segments, bool vm_ranges) {
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	for (const auto& segment : segments) {
		const uint64_t start = vm_ranges ? segment.vmaddr : segment.fileoff;
		const uint64_t length = vm_ranges ? segment.vmsize : segment.filesize;
		if (length == 0) continue;
		if (add_overflows(start, length))
			throw std::invalid_argument("Mach-O: segment range overflow");
		ranges.emplace_back(start, start + length);
	}
	std::sort(ranges.begin(), ranges.end());
	for (size_t i = 1; i < ranges.size(); ++i) {
		if (ranges[i].first < ranges[i - 1].second)
			throw std::invalid_argument(vm_ranges
				? "Mach-O: segment virtual address range overlaps"
				: "Mach-O: segment file range overlaps");
	}
	return ranges;
}

}  // namespace

Image Image::Parse(const uint8_t* data, size_t size) {
	if (data == nullptr || size < 4)
		throw std::invalid_argument("Mach-O: empty or truncated header");

	Reader big{data, size, false};
	const uint32_t magic = big.u32(0, "magic");
	if (magic == kMachMagic64 || magic == kMachCigam64) {
		Reader probe{data, size, magic == kMachCigam64};
		if (probe.u32(4, "CPU type") != kCpuTypeArm64)
			throw std::invalid_argument("Mach-O: thin input is not arm64");
		return ParseThin(data, size, 0);
	}

	bool fat64 = false;
	bool fat_little_endian = false;
	if (magic == kFatMagic64) {
		fat64 = true;
	} else if (magic == kFatCigam64) {
		fat64 = true;
		fat_little_endian = true;
	} else if (magic == kFatMagic) {
		fat64 = false;
	} else if (magic == kFatCigam) {
		fat64 = false;
		fat_little_endian = true;
	} else {
		throw std::invalid_argument("Mach-O: unsupported magic or not Mach-O");
	}

	Reader fat{data, size, fat_little_endian};
	const uint32_t count = fat.u32(4, "FAT architecture count");
	if (count == 0 || count > 4096)
		throw std::invalid_argument("Mach-O: FAT architecture count is empty or exceeds the limit");
	const uint64_t record_size = fat64 ? 32 : 20;
	if (count > (std::numeric_limits<uint64_t>::max() - 8) / record_size)
		throw std::invalid_argument("Mach-O: FAT architecture table length overflow");
	const uint64_t table_end = 8 + static_cast<uint64_t>(count) * record_size;
	fat.range(8, static_cast<uint64_t>(count) * record_size, "FAT architecture table");

	std::vector<SliceRecord> records;
	records.reserve(count);
	std::optional<SliceRecord> arm64;
	for (uint32_t i = 0; i < count; ++i) {
		const uint64_t at = 8 + static_cast<uint64_t>(i) * record_size;
		const uint32_t cpu = fat.u32(at, "FAT CPU type");
		uint64_t offset = 0;
		uint64_t slice_size = 0;
		uint32_t alignment = 0;
		if (fat64) {
			offset = fat.u64(at + 8, "FAT64 slice offset");
			slice_size = fat.u64(at + 16, "FAT64 slice size");
			alignment = fat.u32(at + 24, "FAT64 slice alignment");
			if (fat.u32(at + 28, "FAT64 reserved field") != 0)
				throw std::invalid_argument("Mach-O: FAT64 reserved field is nonzero");
		} else {
			offset = fat.u32(at + 8, "FAT slice offset");
			slice_size = fat.u32(at + 12, "FAT slice size");
			alignment = fat.u32(at + 16, "FAT slice alignment");
		}
		if (slice_size == 0 || offset < table_end || add_overflows(offset, slice_size) || offset + slice_size > size)
			throw std::invalid_argument("Mach-O: FAT slice is empty, overlaps the table, or is out of range");
		if (alignment >= 63 || (offset & ((uint64_t{1} << alignment) - 1)) != 0)
			throw std::invalid_argument("Mach-O: FAT slice offset is not aligned");
		SliceRecord record{cpu, offset, slice_size, alignment};
		records.push_back(record);
		if (cpu == kCpuTypeArm64) {
			if (arm64)
				throw std::invalid_argument("Mach-O: duplicate arm64 slice in FAT");
			arm64 = record;
		}
	}

	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	for (const auto& record : records)
		ranges.emplace_back(record.offset, record.offset + record.size);
	std::sort(ranges.begin(), ranges.end());
	for (size_t i = 1; i < ranges.size(); ++i)
		if (ranges[i].first < ranges[i - 1].second)
			throw std::invalid_argument("Mach-O: FAT slice ranges overlap");
	if (!arm64)
		throw std::invalid_argument("Mach-O: FAT has no arm64 slice");
	return ParseThin(data + arm64->offset, static_cast<size_t>(arm64->size), arm64->offset);
}

Image Image::ParseThin(const uint8_t* slice, size_t size, uint64_t slice_offset) {
	if (slice == nullptr || size < 32)
		throw std::invalid_argument("Mach-O: incomplete 64-bit header");
	const bool little = slice[0] == 0xcf && slice[1] == 0xfa && slice[2] == 0xed && slice[3] == 0xfe;
	const bool big = slice[0] == 0xfe && slice[1] == 0xed && slice[2] == 0xfa && slice[3] == 0xcf;
	if (!little && !big)
		throw std::invalid_argument("Mach-O: unsupported 64-bit Mach-O slice");
	Reader reader{slice, size, little};
	if (reader.u32(4, "CPU type") != kCpuTypeArm64)
		throw std::invalid_argument("Mach-O: slice CPU type is not arm64");

	const uint32_t command_count = reader.u32(16, "load command count");
	const uint32_t command_bytes = reader.u32(20, "load command bytes");
	reader.range(32, command_bytes, "load commands");
	const uint64_t command_end = 32 + static_cast<uint64_t>(command_bytes);
	if (command_count > command_bytes / 8)
		throw std::invalid_argument("Mach-O: load command count and size do not match");

	Image image;
	image.slice_data_ = slice;
	image.slice_size_ = size;
	image.slice_offset_ = slice_offset;
	image.architecture_ = "arm64";

	struct Symtab { uint32_t symoff, nsyms, stroff, strsize; };
	std::optional<Symtab> symtab;
	uint64_t command_offset = 32;
	for (uint32_t index = 0; index < command_count; ++index) {
		if (command_offset > command_end || command_end - command_offset < 8)
			throw std::invalid_argument("Mach-O: load command header is truncated");
		const uint32_t command = reader.u32(command_offset, "load command");
		const uint32_t command_size = reader.u32(command_offset + 4, "load command size");
		if (command_size < 8 || (command_size & 3) != 0 || command_size > command_end - command_offset)
			throw std::invalid_argument("Mach-O: load command has an invalid or truncated size");

		if (command == kLcSegment64) {
			if (command_size < 72)
				throw std::invalid_argument("Mach-O: LC_SEGMENT_64 header is incomplete");
			const std::string name = reader.fixed_string(command_offset + 8, 16, "segment name");
			const uint64_t vmaddr = reader.u64(command_offset + 24, "segment vmaddr");
			const uint64_t vmsize = reader.u64(command_offset + 32, "segment vmsize");
			const uint64_t fileoff = reader.u64(command_offset + 40, "segment fileoff");
			const uint64_t filesize = reader.u64(command_offset + 48, "segment filesize");
			const uint32_t section_count = reader.u32(command_offset + 64, "segment section count");
			if (filesize > vmsize || add_overflows(fileoff, filesize) || fileoff + filesize > size || add_overflows(vmaddr, vmsize))
				throw std::invalid_argument("Mach-O: segment range is invalid");
			if (section_count > (command_size - 72) / 80 || 72 + static_cast<uint64_t>(section_count) * 80 > command_size)
				throw std::invalid_argument("Mach-O: LC_SEGMENT_64 section table is truncated");
			image.segments_.push_back({name, vmaddr, vmsize, fileoff, filesize});
			for (uint32_t section_index = 0; section_index < section_count; ++section_index) {
				const uint64_t section_at = command_offset + 72 + static_cast<uint64_t>(section_index) * 80;
				const auto section_name = reader.fixed_string(section_at, 16, "section name");
				const auto section_segment = reader.fixed_string(section_at + 16, 16, "section segment name");
				const uint64_t address = reader.u64(section_at + 32, "section address");
				const uint64_t section_size = reader.u64(section_at + 40, "section size");
				const uint32_t section_offset = reader.u32(section_at + 48, "section file offset");
				const uint32_t flags = reader.u32(section_at + 64, "section flags");
				if (address < vmaddr || add_overflows(address, section_size) || address + section_size > vmaddr + vmsize)
					throw std::invalid_argument("Mach-O: section virtual range is outside its segment");
				const uint8_t section_type = static_cast<uint8_t>(flags & 0xff);
				const bool zero_fill = section_type == kSZeroFill || section_type == kSGbZeroFill;
				if (!zero_fill && section_size != 0) {
					if (section_offset < fileoff || add_overflows(section_offset, section_size) ||
						section_offset + section_size > fileoff + filesize || section_offset + section_size > size)
						throw std::invalid_argument("Mach-O: section file range is outside its segment");
				}
				image.sections_.push_back({section_segment, section_name, address, section_size, section_offset, flags});
			}
		} else if (command == kLcSymtab) {
			if (command_size < 24)
				throw std::invalid_argument("Mach-O: LC_SYMTAB header is incomplete");
			if (symtab)
				throw std::invalid_argument("Mach-O: multiple LC_SYMTAB commands are present");
			symtab = Symtab{
				reader.u32(command_offset + 8, "symbol table offset"),
				reader.u32(command_offset + 12, "symbol count"),
				reader.u32(command_offset + 16, "string table offset"),
				reader.u32(command_offset + 20, "string table size"),
			};
		} else if (command == kLcNote) {
			if (command_size < 40)
				throw std::invalid_argument("Mach-O: LC_NOTE header is incomplete");
			const std::string owner = reader.fixed_string(command_offset + 8, 16, "LC_NOTE owner");
			const uint64_t note_offset = reader.u64(command_offset + 24, "LC_NOTE offset");
			const uint64_t note_size = reader.u64(command_offset + 32, "LC_NOTE size");
			reader.range(note_offset, note_size, "LC_NOTE payload");
			if (std::any_of(image.notes_.begin(), image.notes_.end(), [&owner](const Note& existing) {
				return existing.owner == owner;
			}))
				throw std::invalid_argument("Mach-O: duplicate LC_NOTE owner is ambiguous: " + owner);
			image.notes_.push_back({owner, note_offset, note_size});
		} else if (command == kLcEncryptionInfo || command == kLcEncryptionInfo64) {
			if (command_size < 24)
				throw std::invalid_argument("Mach-O: encryption command header is incomplete");
			const uint32_t crypt_offset = reader.u32(command_offset + 8, "encryption offset");
			const uint32_t crypt_size = reader.u32(command_offset + 12, "encryption size");
			const uint32_t crypt_id = reader.u32(command_offset + 16, "encryption cryptid");
			if (crypt_size != 0) reader.range(crypt_offset, crypt_size, "encrypted range");
			if (image.encryption_cryptid_ != 0 && crypt_id != 0 && image.encryption_cryptid_ != crypt_id)
				throw std::invalid_argument("Mach-O: encryption cryptid conflicts");
			if (crypt_id != 0) image.encryption_cryptid_ = crypt_id;
		}
		command_offset += command_size;
	}
	if (command_offset > command_end)
		throw std::invalid_argument("Mach-O: load commands exceed the declared range");
	if (image.segments_.empty())
		throw std::invalid_argument("Mach-O: LC_SEGMENT_64 was not found");
	(void)sorted_ranges(image.segments_, false);
	(void)sorted_ranges(image.segments_, true);

	if (symtab) {
		const uint64_t symbol_bytes = static_cast<uint64_t>(symtab->nsyms) * 16;
		reader.range(symtab->symoff, symbol_bytes, "symbol table");
		reader.range(symtab->stroff, symtab->strsize, "symbol string table");
		std::map<std::string, Symbol> unique;
		for (uint32_t i = 0; i < symtab->nsyms; ++i) {
			const uint64_t at = symtab->symoff + static_cast<uint64_t>(i) * 16;
			const uint32_t string_index = reader.u32(at, "symbol string index");
			const uint8_t type = slice[at + 4];
			const uint8_t section_index = slice[at + 5];
			const uint16_t description = reader.u16(at + 6, "symbol description");
			const uint64_t value = reader.u64(at + 8, "symbol value");
			if ((type & kNStab) != 0 || string_index == 0) continue;
			if (string_index >= symtab->strsize)
				throw std::invalid_argument("Mach-O: symbol string index exceeds the string table");
			const uint64_t string_at = static_cast<uint64_t>(symtab->stroff) + string_index;
			const uint64_t remaining = symtab->strsize - string_index;
			const void* terminator = std::memchr(slice + string_at, '\0', static_cast<size_t>(remaining));
			if (!terminator)
				throw std::invalid_argument("Mach-O: symbol name is not NUL terminated");
			const size_t name_size = static_cast<const uint8_t*>(terminator) - (slice + string_at);
			if (name_size == 0) continue;
			Symbol symbol{
				std::string(reinterpret_cast<const char*>(slice + string_at), name_size),
				value, type, section_index, description,
			};
			auto [iter, inserted] = unique.emplace(symbol.name, symbol);
			if (!inserted && (iter->second.value != symbol.value || iter->second.type != symbol.type ||
				iter->second.section_index != symbol.section_index || iter->second.description != symbol.description))
				throw std::invalid_argument("Mach-O: duplicate symbol has conflicting definitions: " + symbol.name);
		}
		for (auto& [name, symbol] : unique) image.symbols_.push_back(std::move(symbol));
	}

	return image;
}

std::optional<Symbol> Image::FindSymbol(std::string_view name) const {
	const auto found = std::find_if(symbols_.begin(), symbols_.end(), [name](const Symbol& symbol) {
		return symbol.name == name;
	});
	if (found == symbols_.end()) return std::nullopt;
	return *found;
}

std::optional<Note> Image::FindNote(std::string_view owner) const {
	const auto found = std::find_if(notes_.begin(), notes_.end(), [owner](const Note& note) {
		return note.owner == owner;
	});
	if (found == notes_.end()) return std::nullopt;
	return *found;
}

std::span<const uint8_t> Image::NotePayload(std::string_view owner) const {
	const auto note = FindNote(owner);
	if (!note) throw std::invalid_argument("Mach-O: the requested LC_NOTE owner was not found");
	return std::span<const uint8_t>(slice_data_ + note->file_offset, static_cast<size_t>(note->size));
}

Image Image::ParseMachOAtNote(std::string_view owner) const {
	const auto note = FindNote(owner);
	if (!note) throw std::invalid_argument("Mach-O: the requested LC_NOTE owner was not found");
	if (note->size > std::numeric_limits<size_t>::max())
		throw std::invalid_argument("Mach-O: LC_NOTE payload exceeds host address range");
	const auto payload = NotePayload(owner);
	return ParseThin(payload.data(), payload.size(), slice_offset_ + note->file_offset);
}

std::optional<uint64_t> Image::FileOffsetForVMAddress(uint64_t address, uint64_t length) const {
	if (length == 0) return std::nullopt;
	for (const auto& segment : segments_) {
		if (address < segment.vmaddr || add_overflows(address, length)) continue;
		const uint64_t delta = address - segment.vmaddr;
		if (delta > segment.filesize || length > segment.filesize - delta) continue;
		if (add_overflows(segment.fileoff, delta)) return std::nullopt;
		return segment.fileoff + delta;
	}
	return std::nullopt;
}

void Image::RequireUnencrypted() const {
	if (encrypted())
		throw std::invalid_argument("Mach-O: selected arm64 slice has cryptid=" + std::to_string(encryption_cryptid_) + "; encrypted input is unsupported");
}

}  // namespace macho

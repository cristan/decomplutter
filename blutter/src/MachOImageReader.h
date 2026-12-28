#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace macho {

struct Segment {
	std::string name;
	uint64_t vmaddr = 0;
	uint64_t vmsize = 0;
	uint64_t fileoff = 0;
	uint64_t filesize = 0;
};

struct Section {
	std::string segment_name;
	std::string name;
	uint64_t address = 0;
	uint64_t size = 0;
	uint32_t file_offset = 0;
	uint32_t flags = 0;
};

struct Symbol {
	std::string name;
	uint64_t value = 0;
	uint8_t type = 0;
	uint8_t section_index = 0;
	uint16_t description = 0;
};

struct Note {
	std::string owner;
	uint64_t file_offset = 0;
	uint64_t size = 0;
};

// A bounds-checked view of the arm64 slice in one thin or universal Mach-O.
// The caller owns the backing bytes and must keep them alive for the lifetime
// of this object and any pointers derived from bytes().
class Image final {
public:
	static Image Parse(const uint8_t* data, size_t size);

	const uint8_t* bytes() const { return slice_data_; }
	size_t size() const { return slice_size_; }
	uint64_t slice_offset() const { return slice_offset_; }
	const std::string& architecture() const { return architecture_; }
	const std::vector<Segment>& segments() const { return segments_; }
	const std::vector<Section>& sections() const { return sections_; }
	const std::vector<Symbol>& symbols() const { return symbols_; }
	const std::vector<Note>& notes() const { return notes_; }
	uint32_t encryption_cryptid() const { return encryption_cryptid_; }
	bool encrypted() const { return encryption_cryptid_ != 0; }

	std::optional<Symbol> FindSymbol(std::string_view name) const;
	std::optional<Note> FindNote(std::string_view owner) const;
	std::span<const uint8_t> NotePayload(std::string_view owner) const;
	// Parses a Mach-O image stored in an LC_NOTE payload. The returned view
	// points into this image's backing bytes. ELF payloads remain the caller's
	// responsibility and are not interpreted by this Mach-O-only reader.
	Image ParseMachOAtNote(std::string_view owner) const;
	// Returns an offset relative to the selected thin slice. Only file-backed
	// segment bytes are mapped. BSS/zerofill and ranges beyond filesize return
	// no value even when they lie within vmsize.
	std::optional<uint64_t> FileOffsetForVMAddress(uint64_t address, uint64_t length = 1) const;
	void RequireUnencrypted() const;

private:
	Image() = default;
	static Image ParseThin(const uint8_t* slice, size_t size, uint64_t slice_offset);

	const uint8_t* slice_data_ = nullptr;
	size_t slice_size_ = 0;
	uint64_t slice_offset_ = 0;
	std::string architecture_;
	std::vector<Segment> segments_;
	std::vector<Section> sections_;
	std::vector<Symbol> symbols_;
	std::vector<Note> notes_;
	uint32_t encryption_cryptid_ = 0;
};

}  // namespace macho

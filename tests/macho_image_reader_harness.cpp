#include "MachOImageReader.h"

#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

int main(int argc, char** argv) {
	if (argc < 3) return 64;
	std::ifstream file(argv[1], std::ios::binary);
	if (!file) return 65;
	std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	try {
		auto image = macho::Image::Parse(bytes.data(), bytes.size());
		const std::string operation = argv[2];
		if (operation == "info") {
			std::cout << "architecture=" << image.architecture() << '\n';
			std::cout << "slice_offset=" << image.slice_offset() << '\n';
			std::cout << "encrypted=" << (image.encrypted() ? 1 : 0) << '\n';
			std::cout << "segments=" << image.segments().size() << '\n';
			std::cout << "sections=" << image.sections().size() << '\n';
			std::cout << "symbols=" << image.symbols().size() << '\n';
			std::cout << "notes=" << image.notes().size() << '\n';
			return 0;
		}
		if (operation == "require-clear") {
			image.RequireUnencrypted();
			std::cout << "unencrypted=1\n";
			return 0;
		}
		if (operation == "symbol-map" && argc == 4) {
			auto symbol = image.FindSymbol(argv[3]);
			if (!symbol) return 66;
			auto file_offset = image.FileOffsetForVMAddress(symbol->value);
			if (!file_offset) return 67;
			std::cout << "value=" << symbol->value << '\n';
			std::cout << "file_offset=" << *file_offset << '\n';
			return 0;
		}
		if (operation == "note-macho" && argc == 4) {
			auto nested = image.ParseMachOAtNote(argv[3]);
			std::cout << "slice_offset=" << nested.slice_offset() << '\n';
			std::cout << "architecture=" << nested.architecture() << '\n';
			std::cout << "encrypted=" << (nested.encrypted() ? 1 : 0) << '\n';
			return 0;
		}
		if (operation == "note-info" && argc == 4) {
			auto note = image.FindNote(argv[3]);
			if (!note) return 69;
			auto payload = image.NotePayload(argv[3]);
			std::cout << "offset=" << note->file_offset << '\n';
			std::cout << "size=" << note->size << '\n';
			std::cout << "payload_size=" << payload.size() << '\n';
			return 0;
		}
		if (operation == "note-require-clear" && argc == 4) {
			auto nested = image.ParseMachOAtNote(argv[3]);
			nested.RequireUnencrypted();
			std::cout << "unencrypted=1\n";
			return 0;
		}
		return 68;
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}

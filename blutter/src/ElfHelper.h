#pragma once
#include <cstddef>
#include <stdint.h>
#include <memory>

class MappedFile final {
public:
	MappedFile(const uint8_t* data, size_t size, void* mapping);
	~MappedFile();
	MappedFile(const MappedFile&) = delete;
	MappedFile& operator=(const MappedFile&) = delete;

	const uint8_t* data() const { return data_; }
	size_t size() const { return size_; }

private:
	const uint8_t* data_;
	size_t size_;
	void* mapping_;
};

struct LibAppInfo {
	std::shared_ptr<MappedFile> mapping;
	const uint8_t* lib;
	size_t lib_size;
	const uint8_t* vm_snapshot_data;
	const uint8_t* vm_snapshot_instructions;
	const uint8_t* isolate_snapshot_data;
	const uint8_t* isolate_snapshot_instructions;
};

class ElfHelper final
{
public:
	static LibAppInfo findSnapshots(const uint8_t* elf, size_t size);
	static LibAppInfo MapLibAppSo(const char* path);

private:
	ElfHelper() = delete;
};

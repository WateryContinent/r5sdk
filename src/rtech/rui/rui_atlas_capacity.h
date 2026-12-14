#pragma once
#include "rui_atlas_capacity_pins.h"
#include <array>
#include <cstring>
#include <limits>

namespace rui_atlas_capacity
{
inline constexpr std::size_t capacity = 126, stride = 72, storageSize = 256 * stride;
inline constexpr std::uint32_t poolRva = 0x270f4d00;
struct Pool
{
	std::int32_t head, tail, stride, capacity;
	void* storage;
	std::int32_t used, padding;
};
static_assert(sizeof(Pool) == 32 && offsetof(Pool, storage) == 16 && offsetof(Pool, used) == 24);
struct Edit
{
	std::uint32_t rva;
	std::array<unsigned char, 0x153> bytes{};
	std::size_t size;
};
using Edits = std::array<Edit, 3 + sizeof(readers) / sizeof(readers[0])>;
inline bool VerifyImage(const unsigned char* image, std::size_t size) noexcept
{
	if (!image || size != imageSize || image[0] != 'M' || image[1] != 'Z')
		return false;
	std::uint32_t nt = 0;
	std::memcpy(&nt, image + 0x3c, 4);
	if (nt > size || size - nt < 0x88)
		return false;
	std::uint32_t magic = 0, time = 0;
	std::memcpy(&magic, image + nt, 4);
	std::memcpy(&time, image + nt + 8, 4);
	if (magic != 0x4550 || time != timestamp)
		return false;
	for (const auto& pin : pins)
		if (pin.rva > size || pin.size > size - pin.rva || std::memcmp(image + pin.rva, pin.bytes, pin.size))
			return false;
	return true;
}
inline bool BuildEdits(const unsigned char* image, unsigned char* storage, Edits& edits) noexcept
{
	if (!image || !storage)
		return false;
	for (std::size_t i = 0; i < 2; ++i)
	{
		auto& e = edits[i];
		e.rva = pins[i].rva;
		e.size = 7;
		std::memcpy(e.bytes.data(), pins[i].bytes, 7);
		const auto distance =
			reinterpret_cast<std::intptr_t>(storage) - reinterpret_cast<std::intptr_t>(image + e.rva + 7);
		if (distance < INT32_MIN || distance > INT32_MAX)
			return false;
		const auto displacement = static_cast<std::int32_t>(distance);
		std::memcpy(e.bytes.data() + 3, &displacement, 4);
	}
	auto& e = edits[2];
	e.rva = pins[2].rva;
	e.size = pins[2].size;
	e.bytes.fill(0x90);
	// Preserve the native five scalar assignments and their RIP addresses.
	std::memcpy(e.bytes.data(), pin2, 0x2a);
	const std::uint32_t last = capacity - 1, count = capacity;
	std::memcpy(e.bytes.data() + 12, &last, 4);
	std::memcpy(e.bytes.data() + 32, &count, 4);
	// Replace the native unrolled 30-entry free list with the same 126 links.
	// Save both scratch registers; no call or pointer into SDK code survives.
	const unsigned char loop[] = {0x50, 0x52, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xba, 1, 0, 0, 0, 0x89, 0x10, 0x83,
		0xc2, 1, 0x48, 0x83, 0xc0, 0x48, 0x81, 0xfa, 0x7f, 0, 0, 0, 0x75, 0xef, 0x5a, 0x58};
	std::memcpy(e.bytes.data() + 0x2a, loop, sizeof(loop));
	const auto pointer = reinterpret_cast<std::uintptr_t>(storage);
	std::memcpy(e.bytes.data() + 0x2a + 4, &pointer, 8);
	for (std::size_t i = 0; i < sizeof(readers) / sizeof(readers[0]); ++i)
	{
		const auto& reader = readers[i];
		const auto& pin = pins[reader.pin];
		auto& patch = edits[3 + i];
		patch.rva = pin.rva;
		patch.size = pin.size;
		std::memcpy(patch.bytes.data(), pin.bytes, pin.size);
		const auto offset =
			reinterpret_cast<std::intptr_t>(storage) - reinterpret_cast<std::intptr_t>(image) + reader.field;
		if (offset < 0 || offset > INT32_MAX)
			return false;
		const auto displacement = static_cast<std::int32_t>(offset);
		std::memcpy(patch.bytes.data() + reader.offset, &displacement, 4);
	}
	return true;
}
inline bool CanAllocate(const Pool& pool) noexcept
{
	return pool.capacity == static_cast<std::int32_t>(capacity) && pool.stride == static_cast<std::int32_t>(stride) &&
		   pool.storage && pool.used >= 0 && pool.used < pool.capacity && pool.head >= 0 && pool.head < pool.capacity;
}
}

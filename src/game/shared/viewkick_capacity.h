#pragma once
#include "viewkick_capacity_pins.h"
#include <array>
#include <cstring>
#include <limits>

// S3 viewkick settings are local weapon data. The native parser and recoil
// algorithms remain in the executable; only their shared storage and bound move.
namespace viewkick_capacity
{
inline constexpr std::size_t kCapacity = 128;
inline constexpr std::size_t kOriginalCapacity = 32;
inline constexpr std::size_t kStride = 0x42c;
inline constexpr std::size_t kStorageSize = kCapacity * kStride;
inline constexpr std::uint32_t kStorageRva = 0x23950c0;
inline constexpr std::uint32_t kCountRva = 0xd4e6f5c;
inline constexpr std::uint32_t kLoadedRva = 0xd4e6f58;
struct Reference
{
	std::uint32_t rva, offset;
};
inline constexpr Reference kReferences[] = {{0x8dfee9, 0}, {0x8e0a9b, 0}, {0xa45d1d, 0}, {0xa56494, 0}, {0xa5667e, 0},
	{0xa566b5, 0x28}, {0x100a4d8, 0}, {0x1019484, 0}, {0x1019682, 0x28}, {0x101972b, 0}};
struct Edit
{
	std::uint32_t rva;
	std::array<unsigned char, 9> bytes{};
	std::size_t size;
};
inline constexpr std::size_t kEditCount = 12;
using Edits = std::array<Edit, kEditCount>;

inline bool VerifyImage(const unsigned char* image, std::size_t mappedSize) noexcept
{
	if (!image || mappedSize < 0x100 || image[0] != 'M' || image[1] != 'Z')
		return false;
	std::uint32_t nt = 0;
	std::memcpy(&nt, image + 0x3c, 4);
	if (nt > mappedSize || mappedSize - nt < 0x88)
		return false;
	auto u16 = [image](std::size_t n) {
		std::uint16_t v;
		std::memcpy(&v, image + n, 2);
		return v;
	};
	auto u32 = [image](std::size_t n) {
		std::uint32_t v;
		std::memcpy(&v, image + n, 4);
		return v;
	};
	if (u32(nt) != 0x4550 || u16(nt + 4) != 0x8664 || u16(nt + 24) != 0x20b)
		return false;
	bool known = false;
	for (const auto& id : kImageIds)
		if (u32(nt + 8) == id.timestamp && u32(nt + 24 + 56) == id.size && mappedSize == id.size)
			known = true;
	if (!known)
		return false;
	for (const auto& pin : kPins)
		if (pin.rva > mappedSize || pin.size > mappedSize - pin.rva ||
			std::memcmp(image + pin.rva, pin.bytes, pin.size))
			return false;
	return true;
}

inline bool IsPristine(const unsigned char* image) noexcept
{
	std::int32_t count;
	std::memcpy(&count, image + kCountRva, 4);
	if (count || image[kLoadedRva])
		return false;
	// Each original static record is zero except reset-after-shot = -1.
	std::array<unsigned char, kStride> original{};
	std::memset(original.data() + 0x28, 0xff, 4);
	for (std::size_t i = 0; i < kOriginalCapacity; ++i)
		if (std::memcmp(image + kStorageRva + i * kStride, original.data(), kStride))
			return false;
	return true;
}

inline void InitializeStorage(unsigned char* storage, const unsigned char* image) noexcept
{
	for (std::size_t i = 0; i < kCapacity; ++i)
		std::memcpy(storage + i * kStride, image + kStorageRva, kStride);
}

inline bool BuildEdits(const unsigned char* image, unsigned char* storage, Edits& edits) noexcept
{
	std::size_t n = 0;
	for (const auto& ref : kReferences)
	{
		auto& edit = edits[n++];
		edit.rva = ref.rva;
		edit.size = 7;
		std::memcpy(edit.bytes.data(), image + ref.rva, edit.size);
		const auto displacement =
			static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(storage) + ref.offset) -
			static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(image) + ref.rva + edit.size);
		if (displacement < (std::numeric_limits<std::int32_t>::min)() ||
			displacement > (std::numeric_limits<std::int32_t>::max)())
			return false;
		const auto relative = static_cast<std::int32_t>(displacement);
		std::memcpy(edit.bytes.data() + 3, &relative, 4);
	}
	// Count is zero-based and increments after selecting the record. Unsigned
	// count > 127 rejects the 129th entry and negative/corrupt counts, while
	// preserving every native branch and the complete native record parser.
	auto& bound = edits[n++];
	bound.rva = 0x8e0aa2;
	bound.size = 9;
	std::memcpy(bound.bytes.data(), image + bound.rva, bound.size);
	bound.bytes[2] = 0x7f;
	bound.bytes[4] = 0x87; // cmp ecx,127; ja original_error
	auto& message = edits[n++];
	message.rva = 0x8e0db5;
	message.size = 6;
	std::memcpy(message.bytes.data(), image + message.rva, message.size);
	const std::uint32_t maximum = static_cast<std::uint32_t>(kCapacity);
	std::memcpy(message.bytes.data() + 2, &maximum, 4);
	return n == edits.size();
}
}

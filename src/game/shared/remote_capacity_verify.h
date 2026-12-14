#pragma once
#include "remote_capacity_pins.h"
#include <cstring>
namespace remote_capacity
{
inline bool VerifyImage(const unsigned char* image, std::size_t mappedSize) noexcept
{
	if (!image || mappedSize < 0x100 || image[0] != 'M' || image[1] != 'Z')
		return false;
	std::uint32_t nt = 0;
	std::memcpy(&nt, image + 0x3c, sizeof(nt));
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
	bool id = false;
	for (const auto& known : kImageIds)
		if (u32(nt + 8) == known.timestamp && u32(nt + 24 + 56) == known.size && mappedSize == known.size)
			id = true;
	if (!id)
		return false;
	for (const auto& pin : kPins)
		if (pin.rva > mappedSize || pin.size > mappedSize - pin.rva ||
			std::memcmp(image + pin.rva, pin.bytes, pin.size))
			return false;
	return true;
}
}

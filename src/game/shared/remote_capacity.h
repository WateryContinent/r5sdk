#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace remote_capacity
{
// This is the S3 wire registry layout, not a replacement ABI.
struct Entry
{
	void* closure;
	const unsigned char* signature;
	unsigned char isUi, found;
	signed char length;
	unsigned char padding[5];
};
struct Registry
{
	Entry entries[256];
	unsigned char originalPool[2048];
	std::int32_t count, used;
};
static_assert(sizeof(Entry) == 24);
static_assert(offsetof(Entry, signature) == 8 && offsetof(Entry, length) == 18);
static_assert(offsetof(Registry, originalPool) == 0x1800);
static_assert(offsetof(Registry, count) == 0x2000 && offsetof(Registry, used) == 0x2004);
static_assert(sizeof(Registry) == 0x2008);
inline constexpr std::size_t kPoolSize = 32768; // 256 * signed-byte maximum 127 < 32768.
inline constexpr std::uint32_t kRegistryRva = 0x256037d0;
inline constexpr std::uint32_t kAppendRva = 0x98f880;
using AppendFn = bool (*)(Registry*, void*, unsigned char, unsigned char, signed char, const unsigned char*);

// No retained VM/entity/closure ownership. The caller owns a process-lifetime pool.
// Native initialization resets count/used; entries outside count are never live.
inline bool Append(Registry* reg, unsigned char* pool, std::size_t capacity, void* closure, unsigned char isUi,
	unsigned char found, signed char length, const unsigned char* source) noexcept
{
	const int len = length;
	if (!reg || !pool || len < 0 || (len && !source) || reg->count < 0 || reg->count >= 256 || reg->used < 0 ||
		static_cast<std::size_t>(reg->used) > capacity ||
		static_cast<std::size_t>(len) > capacity - static_cast<std::size_t>(reg->used))
		return false;
	// Keep the native entry fields and padding behavior; only its payload address differs.
	Entry& entry = reg->entries[reg->count];
	entry.closure = closure;
	entry.signature = pool + reg->used;
	entry.isUi = isUi;
	entry.found = found;
	entry.length = length;
	if (len)
		std::memcpy(pool + reg->used, source, static_cast<std::size_t>(len));
	++reg->count;
	reg->used += len;
	return true;
}
}

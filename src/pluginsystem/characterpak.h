#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ModCharacters
{
inline uint16_t PakU16(const uint8_t* data, const size_t offset)
{
    return static_cast<uint16_t>(data[offset] | (data[offset + 1] << 8));
}
inline uint32_t PakU32(const uint8_t* data, const size_t offset)
{
    return static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1]) << 8) |
        (static_cast<uint32_t>(data[offset + 2]) << 16) | (static_cast<uint32_t>(data[offset + 3]) << 24);
}
inline uint64_t PakU64(const uint8_t* data, const size_t offset)
{
    return PakU32(data, offset) | (static_cast<uint64_t>(PakU32(data, offset + 4)) << 32);
}

// Read only the saved STGS uniqueId. No assets are loaded, relocated or invoked.
// The caller uses the SDK's existing decoder for compressed RPaks first.
inline bool ReadPackedSettingsIds(const uint8_t* data, const size_t size,
    std::vector<std::pair<uint64_t, uint32_t>>& ids, std::string& error)
{
    ids.clear();
    auto fail = [&error](const char* message) { error = message; return false; };
    if (!data || size < 0x80 || PakU32(data, 0) != 0x6b615052 || PakU16(data, 4) != 8 ||
        (PakU16(data, 6) & 0x8700) != 0)
        return fail("expected a decoded RPak v8");
    if (PakU16(data, 0x50) != 0)
        return fail("character ID lookup requires a standalone RPak, not a patch-only RPak");
    const uint64_t pageCount = PakU16(data, 0x4e);
    const uint64_t assetCount = PakU32(data, 0x58);
    const uint64_t pages = 0x80ULL + PakU16(data, 0x48) + PakU16(data, 0x4a) + PakU16(data, 0x4c) * 16ULL;
    const uint64_t assets = pages + pageCount * 12 + PakU32(data, 0x54) * 8ULL;
    uint64_t cursor = assets + assetCount * 0x50 + PakU32(data, 0x5c) * 8ULL +
        PakU32(data, 0x60) * 4ULL + PakU32(data, 0x64) * 4ULL + PakU32(data, 0x68) +
        PakU32(data, 0x74) + PakU32(data, 0x78);
    if (cursor > size)
        return fail("RPak metadata tables extend past the file");
    std::vector<uint64_t> offsets;
    for (uint64_t i = 0; i < pageCount; ++i)
    {
        offsets.push_back(cursor);
        cursor += PakU32(data, static_cast<size_t>(pages + i * 12 + 8));
        if (cursor > size)
            return fail("RPak page extends past the file");
    }
    for (uint64_t i = 0; i < assetCount; ++i)
    {
        const size_t asset = static_cast<size_t>(assets + i * 0x50);
        if (PakU32(data, asset + 0x4c) != 0x73677473) // 'stgs'
            continue;
        if (PakU32(data, asset + 0x48) != 1)
            return fail("unsupported settings asset version");
        const uint32_t page = PakU32(data, asset + 0x10);
        const uint32_t offset = PakU32(data, asset + 0x14);
        const uint32_t headerSize = PakU32(data, asset + 0x44);
        if (page >= pageCount || headerSize < 36)
            return fail("invalid settings header page or size");
        const uint32_t pageSize = PakU32(data, static_cast<size_t>(pages + page * 12ULL + 8));
        if (offset > pageSize || pageSize - offset < headerSize)
            return fail("settings uniqueId extends past its page");
        ids.emplace_back(PakU64(data, asset), PakU32(data, static_cast<size_t>(offsets[page] + offset + 32)));
    }
    return true;
}
}

#pragma once
#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace ModCharacters
{
inline std::string PdefPath(std::string path)
{
    for (char& c : path)
    {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    while (path.compare(0, 2, "./") == 0)
        path.erase(0, 2);
    return path;
}

// ReadFile uses zero maxBytes for the rest of the file. Invalid ranges must
// fail without returning a partial schema or consulting the unextended file.
inline bool PdefReadRange(size_t size, ptrdiff_t maxBytes, ptrdiff_t startingByte, size_t& count)
{
    count = 0;
    if (maxBytes < 0 || startingByte < 0 || static_cast<size_t>(startingByte) >= size)
        return false;
    const size_t remaining = size - static_cast<size_t>(startingByte);
    count = maxBytes ? (std::min)(static_cast<size_t>(maxBytes), remaining) : remaining;
    return true;
}

// Own the generated schema for the life of the mod system. Access is guarded
// by CModSystem's mutex; readers receive a copy, never a borrowed engine buffer.
struct PdefCache
{
    std::string relativePath;
    std::string absolutePath;
    std::string content;

    void Clear() { relativePath.clear(); absolutePath.clear(); content.clear(); }
    void Set(const std::string& relative, const std::string& absolute, std::string text)
    {
        relativePath = PdefPath(relative);
        absolutePath = PdefPath(absolute);
        content = std::move(text);
    }
    bool Matches(const char* path) const
    {
        if (!path || content.empty()) return false;
        const std::string normalized = PdefPath(path);
        return normalized == relativePath || (!absolutePath.empty() && normalized == absolutePath);
    }
};
}

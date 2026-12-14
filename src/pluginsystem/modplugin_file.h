#pragma once
// Physical local files only.
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace R5RModPlugin
{
constexpr uint64_t ContentLimit = 64ull * 1024 * 1024;
constexpr size_t FileLimit = 4096;
constexpr uint8_t TargetClient = 1, TargetDedicated = 2, TargetAll = 3;

inline std::string LowerName(std::string name)
{
    for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return name;
}

inline bool ParseTarget(const std::string& when, uint8_t& target)
{
    const auto value = LowerName(when);
    if (value == "any") target = TargetAll;
    else if (value == "client") target = TargetClient;
    else if (value == "dedicated") target = TargetDedicated;
    else return false;
    return true;
}

inline bool BareDllName(const std::string& name)
{
    if (name.size() < 5 || name.size() >= 128) return false;
    for (const unsigned char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
    const auto lower = LowerName(name);
    if (lower.substr(lower.size() - 4) != ".dll" || lower.front() == '.') return false;
    const auto stem = lower.substr(0, lower.find('.'));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
        (stem.size() == 4 && (stem.substr(0, 3) == "com" || stem.substr(0, 3) == "lpt") &&
            stem[3] >= '1' && stem[3] <= '9')) return false;
    return true;
}

inline bool FitsBudget(uint64_t used, uint64_t add)
{
    return used <= ContentLimit && add <= ContentLimit - used;
}

inline std::wstring FinalPath(HANDLE handle)
{
    const DWORD count = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!count || count >= 32768) return {};
    std::vector<wchar_t> path(count + 1);
    const DWORD actual = GetFinalPathNameByHandleW(handle, path.data(), static_cast<DWORD>(path.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!actual || actual >= path.size()) return {};
    std::wstring result(path.data(), actual);
    while (result.size() > 4 && result.back() == L'\\') result.pop_back();
    return result;
}

inline bool SamePath(const std::wstring& a, const std::wstring& b)
{
    return !a.empty() && !b.empty() && CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline bool PathWithin(const std::wstring& root, const std::wstring& path)
{
    return path.size() > root.size() && path[root.size()] == L'\\' &&
        CompareStringOrdinal(root.c_str(), static_cast<int>(root.size()),
            path.c_str(), static_cast<int>(root.size()), TRUE) == CSTR_EQUAL;
}

struct PhysicalIdentity
{
    ~PhysicalIdentity() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    static std::shared_ptr<PhysicalIdentity> FromModule(HMODULE module)
    {
        std::vector<wchar_t> path(32768);
        const DWORD count = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (!count || count >= path.size()) return {};
        auto identity = std::make_shared<PhysicalIdentity>();
        identity->handle = CreateFileW(path.data(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (identity->handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(identity->handle, &info)
            || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return {};
        identity->canonical = FinalPath(identity->handle);
        if (identity->canonical.empty()) return {};
        identity->volume = info.dwVolumeSerialNumber;
        identity->fileId = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        return identity;
    }
    bool Matches(const std::wstring& path, DWORD disk, uint64_t id) const
    {
        return SamePath(canonical, path) || (volume == disk && fileId == id);
    }
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::wstring canonical;
    DWORD volume = 0;
    uint64_t fileId = 0;
};

class File
{
public:
    explicit File(std::string name, uint8_t target = TargetAll) : name(std::move(name)), target(target) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File()
    {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (bin != INVALID_HANDLE_VALUE) CloseHandle(bin);
        if (root != INVALID_HANDLE_VALUE) CloseHandle(root);
    }

    bool Open(const char* rootUtf8)
    {
        if (root != INVALID_HANDLE_VALUE || bin != INVALID_HANDLE_VALUE || file != INVALID_HANDLE_VALUE) return false;
        if (!BareDllName(name) || !rootUtf8 || !*rootUtf8 ||
            (target != TargetClient && target != TargetDedicated && target != TargetAll)) return false;
        const int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rootUtf8, -1, nullptr, 0);
        if (chars < 2 || chars >= 32768) return false;
        std::vector<wchar_t> wide(chars);
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rootUtf8, -1, wide.data(), chars)) return false;
        // Root aliases may resolve to a real directory; all subsequent opens
        // use that pinned physical path. Bin/file reparse points are rejected.
        root = CreateFileW(wide.data(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (root == INVALID_HANDLE_VALUE) return false;
        const auto rootPath = FinalPath(root);
        BY_HANDLE_FILE_INFORMATION rootInfo{};
        if (rootPath.empty() || !GetFileInformationByHandle(root, &rootInfo) ||
            !(rootInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        const auto binPath = rootPath + L"\\bin";
        bin = CreateFileW(binPath.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION binInfo{};
        if (bin == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(bin, &binInfo) ||
            !(binInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (binInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !SamePath(FinalPath(bin), binPath)) return false;
        std::wstring path = binPath + L"\\" + std::wstring(name.begin(), name.end());
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER bytes{};
        if (file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK ||
            !GetFileInformationByHandle(file, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
            !GetFileSizeEx(file, &bytes) || bytes.QuadPart <= 0 ||
            static_cast<uint64_t>(bytes.QuadPart) > ContentLimit) return false;
        canonical = FinalPath(file);
        if (!SamePath(canonical, path) || !PathWithin(rootPath, canonical)) return false;
        size = static_cast<uint64_t>(bytes.QuadPart);
        volume = info.dwVolumeSerialNumber;
        fileId = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        return true;
    }

    bool Read(const std::function<bool(const void*, size_t)>& consume) const
    {
        LARGE_INTEGER zero{}, currentSize{};
        if (file == INVALID_HANDLE_VALUE || !size || !GetFileSizeEx(file, &currentSize) ||
            static_cast<uint64_t>(currentSize.QuadPart) != size ||
            !SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) return false;
        unsigned char chunk[65536];
        uint64_t remaining = size;
        while (remaining)
        {
            const DWORD wanted = static_cast<DWORD>(remaining < sizeof(chunk) ? remaining : sizeof(chunk));
            DWORD actual = 0;
            if (!ReadFile(file, chunk, wanted, &actual, nullptr) || actual != wanted || !consume(chunk, actual))
                return false;
            remaining -= actual;
        }
        return true;
    }

    bool Fingerprint(const std::function<bool(const void*, size_t)>& append, uint64_t& used) const
    {
        if (!FitsBudget(used, size)) return false;
        const std::string relative = "bin/" + LowerName(name);
        if (!append(&target, sizeof(target)) || !append(relative.c_str(), relative.size() + 1) ||
            !append(&size, sizeof(size)) || !Read(append))
            return false;
        used += size;
        return true;
    }

    std::string name;
    bool RunsOnHost(bool dedicated) const { return (target & (dedicated ? TargetDedicated : TargetClient)) != 0; }
    const uint8_t target;
    std::wstring canonical;
    uint64_t size = 0, fileId = 0;
    DWORD volume = 0;
    bool loaded = false;
private:
    HANDLE root = INVALID_HANDLE_VALUE, bin = INVALID_HANDLE_VALUE, file = INVALID_HANDLE_VALUE;
};
}

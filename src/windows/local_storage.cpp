#include "local_storage.h"
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace nskkzime::windows {
std::string sha256_hex(std::string_view bytes) {
    unsigned char digest[32]{};
    if (bytes.size() > MAXDWORD || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), digest, sizeof(digest)) < 0)
        throw std::runtime_error("SHA-256 failed");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto byte : digest) { result += hex[byte >> 4]; result += hex[byte & 15]; }
    return result;
}
void validate_storage_path(const std::filesystem::path& path) {
    const auto& value = path.native();
    if (!path.is_absolute() || std::any_of(value.begin(), value.end(), [](wchar_t ch) { return ch < 0x20 || ch == 0x7f; }) ||
        value.back() == L' ') throw std::invalid_argument("path must be absolute, without control characters or trailing spaces");
}
namespace {
struct TemporaryFile {
    std::filesystem::path path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    bool created = false;
    ~TemporaryFile() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (created) DeleteFileW(path.c_str()); // Only the file created by this save.
    }
};
}
void write_file_atomic(const std::filesystem::path& path, std::string_view bytes, bool replace_existing, std::size_t max_bytes) {
    validate_storage_path(path);
    if (bytes.size() > max_bytes || bytes.size() > MAXDWORD) throw std::invalid_argument("file exceeds size limit");
    std::filesystem::create_directories(path.parent_path());
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) throw std::runtime_error("cannot allocate temporary settings name");
    wchar_t suffix[40]{}; StringFromGUID2(guid, suffix, ARRAYSIZE(suffix));
    TemporaryFile temporary;
    temporary.path = path.native() + L"." + suffix + L".tmp";
    // Readers may open the published name while this handle still flushes the rename.
    temporary.handle = CreateFileW(temporary.path.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (temporary.handle == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot create temporary settings file");
    temporary.created = true;
    DWORD written = 0;
    if (!WriteFile(temporary.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) || written != bytes.size() ||
        !FlushFileBuffers(temporary.handle)) throw std::runtime_error("cannot write settings; previous file was kept");
    // POSIX semantics replace the name even while a reader holds the old file
    // with FILE_SHARE_DELETE (e.g. IMEs reading the user dictionary); the reader
    // keeps its complete old generation. Other file systems use MoveFileEx.
    bool renamed = false;
    if (replace_existing) {
        const auto& target = path.native();
        std::vector<unsigned char> buffer(sizeof(FILE_RENAME_INFO) + target.size() * sizeof(wchar_t));
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
        info->FileNameLength = static_cast<DWORD>(target.size() * sizeof(wchar_t));
        std::memcpy(info->FileName, target.c_str(), info->FileNameLength);
        renamed = SetFileInformationByHandle(temporary.handle, FileRenameInfoEx, info, static_cast<DWORD>(buffer.size())) != FALSE;
        if (renamed) { temporary.created = false; FlushFileBuffers(temporary.handle); }
    }
    CloseHandle(temporary.handle); temporary.handle = INVALID_HANDLE_VALUE;
    if (!renamed && !MoveFileExW(temporary.path.c_str(), path.c_str(), (replace_existing ? MOVEFILE_REPLACE_EXISTING : 0) | MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("cannot replace settings; previous file was kept");
    temporary.created = false;
}
} // namespace nskkzime::windows

#include "dictionary_cache.h"
#include "nskkzime/compiled_dictionary.h"
#include "learning_ipc.h"
#include "local_storage.h"
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <optional>
#include <stdexcept>
namespace nskkzime::windows {
namespace {
// Envelope: magic[8], identity SHA-256[32], payload SHA-256[32], payload bytes(u64 LE).
constexpr std::size_t envelope = 80, source_limit = 128 * 1024 * 1024;
using Digest = std::array<unsigned char, 32>;
void need(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
Digest hash(std::string_view bytes) {
    need(bytes.size() <= ULONG_MAX, "cache hash input too large");
    Digest result{};
    need(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char *>(bytes.data())),
                    static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size())) >= 0,
         "cache hash failed");
    return result;
}
std::wstring hex(const Digest &bytes) {
    std::wstring text;
    constexpr wchar_t digits[] = L"0123456789abcdef";
    for (auto ch : bytes) {
        text += digits[ch >> 4];
        text += digits[ch & 15];
    }
    return text;
}
struct DiskFile {
    NativeHandle handle;
    std::size_t size;
    const char* view = nullptr;
    DiskFile(const std::filesystem::path& path, std::size_t maximum)
        : handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {
        need(handle.valid() && GetFileType(handle.get()) == FILE_TYPE_DISK, "cannot open dictionary/cache file");
        LARGE_INTEGER length{};
        need(GetFileSizeEx(handle.get(), &length) && length.QuadPart >= 0 && static_cast<ULONGLONG>(length.QuadPart) <= maximum,
             "dictionary/cache file exceeds limit");
        size = static_cast<std::size_t>(length.QuadPart);
    }
    void read_next(void* destination, std::size_t length) const {
        auto* bytes = static_cast<unsigned char*>(destination);
        while (length) {
            DWORD done = 0;
            const auto amount = static_cast<DWORD>((std::min)(length, std::size_t{1024 * 1024}));
            need(ReadFile(handle.get(), bytes, amount, &done, nullptr) && done, "dictionary/cache file read failed");
            bytes += done;
            length -= done;
        }
    }
    std::string read_all() const {
        need(SetFilePointerEx(handle.get(), {}, nullptr, FILE_BEGIN) != 0, "cannot rewind dictionary/cache file");
        std::string bytes(size, '\0');
        read_next(bytes.data(), bytes.size());
        return bytes;
    }
    ~DiskFile() { if (view) UnmapViewOfFile(view); }
};
#ifdef _MSC_VER
bool on_fixed_volume(HANDLE file) {
    // Identify the volume of the opened file, including through junctions.
    const auto flags = FILE_NAME_OPENED | VOLUME_NAME_GUID;
    const auto length = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (!length || length > 32768) return false;
    std::wstring path(length, L'\0');
    const auto used = GetFinalPathNameByHandleW(file, path.data(), length, flags);
    if (!used || used >= length || !path.starts_with(L"\\\\?\\Volume{")) return false;
    const auto end = path.find(L"}\\");
    if (end == path.npos) return false;
    path.resize(end + 2);
    return GetDriveTypeW(path.c_str()) == DRIVE_FIXED;
}
int page_error(EXCEPTION_POINTERS* exception, const void* source, std::size_t size) noexcept {
    const auto& record = *exception->ExceptionRecord;
    if (record.ExceptionCode == EXCEPTION_IN_PAGE_ERROR && record.NumberParameters >= 3 && record.ExceptionInformation[0] == 0) {
        const auto address = record.ExceptionInformation[1], start = reinterpret_cast<ULONG_PTR>(source);
        if (address >= start && address - start < size) return EXCEPTION_EXECUTE_HANDLER;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
bool copy_mapped_bytes(void* destination, const void* source, std::size_t size) noexcept {
    // Catch only a paging failure on this read, before it enters C++ code.
    __try { std::memcpy(destination, source, size); return true; }
    __except (page_error(GetExceptionInformation(), source, size)) { return false; }
}
#endif
struct BuildLock {
    NativeHandle file;
    OVERLAPPED position{};
    bool held = false;
    explicit BuildLock(const std::filesystem::path &root)
        : file(CreateFileW((root / L"build.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) {
        need(file.valid(), "cache build lock unavailable");
        const auto deadline = GetTickCount64() + 5000;
        for (;;) {
            if (LockFileEx(file.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &position)) {
                held = true;
                break;
            }
            need(GetLastError() == ERROR_LOCK_VIOLATION && GetTickCount64() < deadline, "cache build lock timed out");
            Sleep(10);
        }
    }
    ~BuildLock() {
        if (held)
            UnlockFileEx(file.get(), 0, 1, 0, &position);
    }
};
template<class Reader> Digest hash_chunks(std::size_t size, Reader read) {
    struct HashHandle {
        BCRYPT_HASH_HANDLE handle = nullptr;
        ~HashHandle() { if (handle) BCryptDestroyHash(handle); }
    } hash;
    need(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash.handle, nullptr, 0, nullptr, 0, 0) >= 0, "cache hash failed");
    std::array<unsigned char, 32768> buffer;
    for (std::size_t offset = 0; offset < size;) {
        const auto count = (std::min)(size - offset, buffer.size());
        read(offset, buffer.data(), count);
        need(BCryptHashData(hash.handle, buffer.data(), static_cast<ULONG>(count), 0) >= 0, "cache hash failed");
        offset += count;
    }
    Digest result{};
    need(BCryptFinishHash(hash.handle, result.data(), static_cast<ULONG>(result.size()), 0) >= 0, "cache hash failed");
    return result;
}
auto checked_image(DictionaryImageView image, const Digest& source, std::shared_ptr<const void> owner) {
    std::array<unsigned char, envelope> header;
    image.read(0, header.data(), header.size());
    need(!std::memcmp(header.data(), "NSKKCF01", 8) && !std::memcmp(header.data() + 8, source.data(), 32),
         "cache identity mismatch");
    std::uint64_t length = 0;
    for (unsigned i = 0; i < 8; ++i)
        length |= static_cast<std::uint64_t>(header[72 + i]) << (i * 8);
    const auto payload = image.substr(envelope);
    need(length <= compiled_dictionary_limit && length == payload.size(), "cache length mismatch");
    const auto digest = hash_chunks(payload.size(), [&](std::size_t offset, void* buffer, std::size_t count) {
        payload.read(offset, buffer, count);
    });
    need(!std::memcmp(header.data() + 40, digest.data(), 32), "cache checksum mismatch");
    return std::make_shared<CompiledDictionary>(payload, std::move(owner));
}
auto open_image(const std::filesystem::path& path, const Digest& digest) {
    auto file = std::make_shared<DiskFile>(path, compiled_dictionary_limit + envelope);
#ifdef _MSC_VER
    if (file->size && on_fixed_volume(file->handle.get())) {
        NativeHandle section(CreateFileMappingW(file->handle.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
        if (section.valid())
            file->view = static_cast<const char*>(MapViewOfFile(section.get(), FILE_MAP_READ, 0, 0, 0));
        // The dictionary retains the deny-write handle as well as the unnamed view.
        if (file->view)
            return checked_image(DictionaryImageView({file->view, file->size}, copy_mapped_bytes), digest, file);
    }
#endif
    auto bytes = std::make_shared<const std::string>(file->read_all());
    return checked_image(DictionaryImageView(*bytes), digest, bytes);
}
bool owned_file(std::wstring_view name) {
    return name.size() == 73 && name[64] == L'-' && name[65] >= L'0' && name[65] <= L'2' &&
           name.substr(66) == L"-v1.bin" && std::all_of(name.begin(), name.begin() + 64, [](wchar_t ch) {
               return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
           });
}
void prune(const std::filesystem::path &root, const std::filesystem::path &keep) noexcept {
    try {
        struct Item {
            std::filesystem::path file;
            std::uintmax_t size;
            std::filesystem::file_time_type time;
        };
        std::vector<Item> items;
        std::uintmax_t total = 0;
        for (const auto &entry : std::filesystem::directory_iterator(root))
            if (entry.is_regular_file() && owned_file(entry.path().filename().native())) {
                const auto size = entry.file_size();
                total += size;
                items.push_back({entry.path(), size, entry.last_write_time()});
            }
        std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.time < b.time; });
        auto count = items.size();
        for (const auto &item : items) {
            if (count <= 64 && total <= 1024ull * 1024 * 1024)
                break;
            if (item.file == keep)
                continue;
            std::error_code error;
            if (std::filesystem::remove(item.file, error)) {
                --count;
                total -= item.size;
            }
        }
    } catch (...) {
    }
}
} // namespace
CachedDictionary load_cached_dictionary(const std::filesystem::path &source, const std::filesystem::path &root,
                                        DictionaryEncoding encoding) {
    // Keep this deny-write handle through lookup and any parse. Replacing the
    // source path during a cache build must not pair a new file with the old digest.
    const DiskFile source_file(source, source_limit);
    std::shared_ptr<const SkkDictionary> parsed;
    std::exception_ptr parse_error;
    auto parse = [&] {
        if (parse_error)
            std::rethrow_exception(parse_error);
        if (!parsed)
            try {
                parsed = SkkDictionary::parse_bytes(source_file.read_all(), encoding);
            } catch (...) {
                parse_error = std::current_exception();
                throw;
            }
        return parsed;
    };
    std::filesystem::path destination;
    try {
        const auto source_digest = hash_chunks(source_file.size, [&](std::size_t, void* buffer, std::size_t count) {
            source_file.read_next(buffer, count);
        });
        std::string identity(reinterpret_cast<const char *>(source_digest.data()), source_digest.size());
        identity += static_cast<char>(encoding);
        identity += "nskkzime-cache-v1";
        const auto digest = hash(identity);
        need(root.is_absolute() && !root.filename().empty(), "cache path must be absolute");
        destination = root / (hex(digest) + L"-" + std::to_wstring(static_cast<unsigned>(encoding)) + L"-v1.bin");
        const auto existing = [&]() -> std::optional<CachedDictionary> {
            try {
                const auto dictionary = open_image(destination, digest);
                return CachedDictionary{dictionary, dictionary->report(), DictionaryCacheUse::Disk, destination};
            } catch (...) { return {}; }
        };
        if (auto hit = existing()) return std::move(*hit);
        std::filesystem::create_directories(root);
        BuildLock lock(root);
        // A concurrent builder may have published the file while we waited.
        if (auto hit = existing()) return std::move(*hit);
        {
            std::string image(envelope, '\0');
            const auto packed = CompiledDictionary::compile(*parse());
            const auto checksum = hash(packed);
            image.replace(0, 8, "NSKKCF01");
            std::memcpy(image.data() + 8, digest.data(), 32);
            std::memcpy(image.data() + 40, checksum.data(), 32);
            for (unsigned i = 0; i < 8; ++i)
                image[72 + i] = static_cast<char>((static_cast<std::uint64_t>(packed.size()) >> (i * 8)) & 0xff);
            image += packed;
            write_file_atomic(destination, image, true, compiled_dictionary_limit + envelope);
        }
        const auto dictionary = open_image(destination, digest);
        prune(root, destination);
        return {dictionary, dictionary->report(), DictionaryCacheUse::Created, destination};
    } catch (...) {
        const auto dictionary = parse();
        return {dictionary, dictionary->report(), DictionaryCacheUse::Fallback, destination};
    }
}
} // namespace nskkzime::windows

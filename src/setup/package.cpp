#include "package.h"
#include <bcrypt.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <regex>
#include <set>
#include <stdexcept>

namespace nskkzime::setup {
void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
void win_check(bool condition, const std::string& operation) {
    if (!condition) throw std::runtime_error(operation + " (Win32 " + std::to_string(GetLastError()) + ")");
}
std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    win_check(size > 0, "Invalid Unicode path");
    std::string result(static_cast<size_t>(size), '\0');
    win_check(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr) == size, "Encode path");
    return result;
}
std::wstring wide(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    win_check(size > 0, "Invalid UTF-8");
    std::wstring result(static_cast<size_t>(size), L'\0');
    win_check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), size) == size, "Decode path");
    return result;
}
bool same_path(const fs::path& a, const fs::path& b) {
    const auto left = a.lexically_normal().make_preferred(), right = b.lexically_normal().make_preferred();
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}
fs::path extended_path(const fs::path& path) {
    // A short directory can contain files over MAX_PATH. Use extended local
    // drive paths only for I/O, keeping ordinary paths for parent checks and
    // registration. The extended syntax requires normalized backslashes.
    if (!path.is_absolute() || path.native()[1] != L':') return path;
    return LR"(\\?\)" + path.lexically_normal().make_preferred().native();
}
void no_reparse(const fs::path& path) {
    for (auto current = fs::absolute(path).lexically_normal(); !current.empty();) {
        const auto file = extended_path(current);
        const auto attributes = GetFileAttributesW(file.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            require(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND, "Cannot inspect path: " + utf8(current.native()));
        } else require(!(attributes & FILE_ATTRIBUTE_REPARSE_POINT), "Reparse point is not allowed: " + utf8(current.native()));
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
}
std::string read_file(const fs::path& path, size_t limit) {
    no_reparse(path);
    const auto file_path = extended_path(path);
    Handle file(CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    win_check(file.value != INVALID_HANDLE_VALUE, "Open " + utf8(path.native()));
    BY_HANDLE_FILE_INFORMATION info{};
    win_check(GetFileInformationByHandle(file.value, &info), "Inspect file");
    require(!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)), "Expected ordinary file");
    const auto length = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    require(length <= limit, "File size limit exceeded");
    std::string bytes(static_cast<size_t>(length), '\0');
    DWORD read = 0;
    win_check(ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr), "Read file");
    require(read == bytes.size(), "File length changed");
    return bytes;
}
void write_new(const fs::path& path, const std::string& data) {
    no_reparse(path);
    const auto file_path = extended_path(path);
    Handle file(CreateFileW(file_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    win_check(file.value != INVALID_HANDLE_VALUE, "Create " + utf8(path.native()));
    DWORD written = 0;
    win_check(WriteFile(file.value, data.data(), static_cast<DWORD>(data.size()), &written, nullptr), "Write file");
    require(written == data.size(), "Incomplete file write");
    win_check(FlushFileBuffers(file.value), "Flush file");
}
std::string sha256(const std::string& bytes) {
    unsigned char digest[32]{};
    require(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), digest, sizeof(digest)) >= 0, "SHA-256 failed");
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto byte : digest) { result += hex[byte >> 4]; result += hex[byte & 15]; }
    return result;
}
Json parse_json(const std::string& bytes) {
    require(bytes.size() <= 1024 * 1024, "JSON size limit exceeded");
    std::vector<std::set<std::wstring>> keys;
    // Reject ambiguous properties, including case variants, before DOM construction.
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
        require(depth <= 64, "JSON nesting limit exceeded");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::key) {
            auto key = wide(value.get<std::string>());
            for (auto& c : key) if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
            require(keys.back().insert(key).second, "Duplicate JSON property");
        }
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        return true;
    });
}
bool version_id(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
bool package_directory(std::string_view relative) {
    return relative == "bin" || relative == "bin/x86" || relative == "tools" || relative == "licenses";
}
std::vector<std::string> package_names(int format) {
    require((format >= 2 && format <= 6) || format == 8 || format == 9, "Unsupported package format");
    std::vector<std::string> names{"bin/nskkzime_tsf.dll", "bin/nskkzime_settings.exe", "bin/nskkzime_dictionary_gui.exe",
        "bin/nskkzime_config.exe", "bin/nskkzime_user_dictionary.exe", "bin/nkkz-ime-server.exe",
        "licenses/nlohmann-MIT.txt", "licenses/Unicode-3.0.txt", "licenses/skk-zenz-MIT.txt", "licenses/llama-MIT.txt",
        "README.md", "tools/package.ps1", "tools/install.ps1", "tools/installation.psm1"};
    if (format >= 3) names.emplace_back("bin/nskkzime_broker.exe");
    if (format >= 4) { names.emplace_back("bin/x86/nskkzime_tsf.dll"); names.emplace_back("bin/x86/ime_probe.exe"); }
    if (format <= 4) names.emplace_back("bin/nskkzime_dictionary_server.exe");
    if (format >= 6) { names.emplace_back("LICENSE"); names.emplace_back("tools/scoop.ps1"); }
    names.emplace_back(format == 9 ? "bin/ime_probe-arm64.exe" : "bin/ime_probe.exe");
    if (format >= 8) names.emplace_back("bin/nskkzime_setup.exe");
    if (format == 9) names.emplace_back("tools/arm64-package.psm1");
    std::sort(names.begin(), names.end());
    return names;
}
namespace {
uint32_t number(const std::string& bytes, size_t offset, size_t count) {
    require(offset <= bytes.size() && count <= bytes.size() - offset, "Truncated PE image");
    uint32_t result = 0;
    for (size_t i = 0; i < count; ++i) result |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return result;
}
bool matches(const Json& value, const char* pattern) { return value.is_string() && std::regex_match(value.get<std::string>(), std::regex(pattern)); }
bool metadata_equal(const Json& left, const Json& right) {
    if (!left.is_object() || !right.is_object() || left.size() != right.size()) return false;
    for (auto it = left.begin(); it != left.end(); ++it) {
        if (!right.contains(it.key())) return false;
        const auto& value = right.at(it.key());
        if (it->is_number_integer() ? !value.is_number_integer() : it->type() != value.type()) return false;
        if (*it != value) return false;
    }
    return true;
}
// AA64 is also used for ordinary ARM64 DLLs. Require both the hybrid metadata
// and the ARM64X dynamic relocation table, as in arm64-package.psm1.
void check_arm64x(const std::string& bytes, size_t pe, size_t table, size_t count) {
    const auto opt = pe + 24;
    auto u32 = [&](size_t offset) { return number(bytes, offset, 4); };
    auto u64 = [&](size_t offset) { return u32(offset) | (static_cast<uint64_t>(u32(offset + 4)) << 32); };
    auto map_rva = [&](uint64_t rva, size_t length) {
        size_t result = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto section = table + i * 40;
            const auto start = u32(section + 12);
            if (rva < start || rva - start + length > u32(section + 16)) continue;
            require(!result, "Ambiguous ARM64X RVA");
            result = static_cast<size_t>(u32(section + 20) + rva - start);
        }
        require(result != 0, "Invalid ARM64X RVA");
        return result;
    };
    require(table - opt >= 200 && u32(opt + 108) >= 11, "Missing ARM64X load configuration");
    const auto size = u32(opt + 196);
    const auto load = map_rva(u32(opt + 192), size);
    require(size >= 232 && u32(load) >= 232 && u32(load) <= size, "Invalid ARM64X load configuration");
    const auto base = u64(opt + 24), hybrid = u64(load + 200);
    require(hybrid >= base && hybrid - base <= UINT32_MAX && u32(map_rva(hybrid - base, 4)) == 2, "Invalid hybrid metadata");
    const auto index = number(bytes, load + 228, 2);
    require(index && index <= count, "Invalid ARM64X relocation section");
    const auto section = table + (index - 1) * 40;
    const size_t offset = u32(load + 224), available = u32(section + 16);
    require(offset + 8 <= available, "Truncated ARM64X relocation table");
    const auto reloc = u32(section + 20) + offset;
    const auto end = reloc + 8 + u32(reloc + 4);
    require(u32(reloc) == 1 && end <= u32(section + 20) + available, "Invalid ARM64X relocation table");
    bool found = false;
    for (size_t cursor = reloc + 8; cursor < end;) {
        require(end - cursor >= 12, "Truncated relocation record");
        const auto length = u32(cursor + 8);
        require(length <= end - cursor - 12, "Truncated relocation data");
        if (u64(cursor) == 6 && length) found = true;
        cursor += 12 + length;
    }
    require(found, "Missing ARM64X relocations");
}
void check_arm_backend(const Json& info) {
    const auto& backend = info.at("llama_backend");
    require(info.at("llama_revision") == "8345f333951c661d166b00e6f9362e553768f292" &&
        backend.is_object() && backend.size() == 5 && matches(backend.at("compiler"), "Clang [0-9]+\\.[0-9]+\\.[0-9]+") &&
        backend.at("configuration") == "Release" && backend.at("cpu_contract") == "zenz-arm64-armv8a-v1" &&
        matches(backend.at("cmake_cache_sha256"), "[a-f0-9]{64}"), "Invalid ARM64 backend");
    const auto& libraries = backend.at("libraries_sha256");
    require(libraries.is_object() && libraries.size() == 4, "Invalid ARM64 library inventory");
    for (const auto* key : {"llama", "ggml", "ggml-base", "ggml-cpu"})
        require(matches(libraries.at(key), "[a-f0-9]{64}"), "Invalid ARM64 library hash");
}
Json metadata(const std::string& bytes, const std::string& name, bool arm) {
    const bool x86 = name.starts_with("bin/x86/");
    const bool hybrid = arm && name == "bin/nskkzime_tsf.dll";
    const bool probe = arm && name == "bin/ime_probe-arm64.exe";
    const bool service = !x86 && !hybrid && !probe;
    require(number(bytes, 0, 2) == 0x5a4d, "Invalid DOS image: " + name);
    const auto pe = static_cast<size_t>(number(bytes, 60, 4));
    require(number(bytes, pe, 4) == 0x4550 && number(bytes, pe + 4, 2) == (x86 ? 0x14cu : arm ? 0xaa64u : 0x8664u) &&
        number(bytes, pe + 24, 2) == (x86 ? 0x10bu : 0x20bu), "Wrong PE architecture: " + name);
    const auto count = number(bytes, pe + 6, 2);
    const auto table = pe + 24 + number(bytes, pe + 20, 2);
    require(count >= 1 && count <= 96 && table <= bytes.size() && count * 40 <= bytes.size() - table, "Invalid PE sections");
    Json records = Json::object();
    bool has_section = false;
    for (size_t i = 0; i < count; ++i) {
        const auto section = table + i * 40;
        const auto size = static_cast<size_t>(number(bytes, section + 16, 4));
        const auto offset = static_cast<size_t>(number(bytes, section + 20, 4));
        require(!arm || !size || (offset >= table + count * 40 && offset <= bytes.size() && size <= bytes.size() - offset), "Invalid PE section");
        if (bytes.substr(section, 8) != std::string(".nskkz\0\0", 8)) continue;
        require(!has_section && size >= 2 && size <= (arm ? 16384u : 8192u) &&
            offset >= table + count * 40 && offset <= bytes.size() && size <= bytes.size() - offset &&
            (number(bytes, section + 36, 4) & 0xe0000000u) == 0x40000000u, "Invalid build metadata section");
        has_section = true;
        for (size_t cursor = offset; cursor < offset + size;) {
            if (!bytes[cursor]) { ++cursor; continue; }
            const auto end = bytes.find('\0', cursor);
            require(end != std::string::npos && end < offset + size && end - cursor <= 4096, "Invalid build metadata length");
            auto record = parse_json(bytes.substr(cursor, end - cursor));
            const auto variant = record.at("variant").get<std::string>();
            require(!records.contains(variant), "Duplicate build metadata variant");
            records[variant] = std::move(record);
            cursor = end + 1;
        }
    }
    if (hybrid) check_arm64x(bytes, pe, table, count);
    require(records.size() == (hybrid ? 2u : 1u), "Missing or extra build metadata");
    if (hybrid) require(records.contains("arm64x-native") && records.contains("arm64x-ec"), "Missing ARM64X view");
    else require(records.contains(x86 ? "x86-companion" : probe ? "arm64x-native" : "zenz-cpu"), "Wrong binary variant");
    const std::vector<std::string> fields{"format_version", "source_revision", "source_sha256", "source_modified", "configuration", "compiler",
        "variant", "cmake_cache_sha256", "llama_revision", "llama_source_sha256", "binary"};
    for (auto& found : records) {
        require(found.is_object() && found.size() == fields.size() + (arm && service ? 1 : 0), "Missing build metadata");
        for (const auto& key : fields) require(found.contains(key), "Missing metadata property: " + key);
        require(found["format_version"].is_number_integer() && found["format_version"] == 1 &&
            matches(found["source_revision"], "([a-f0-9]{40}|[a-f0-9]{64})") && matches(found["source_sha256"], "[a-f0-9]{64}") &&
            matches(found["cmake_cache_sha256"], "[a-f0-9]{64}") && found["source_modified"].is_boolean() && found["configuration"] == "Release" &&
            matches(found["compiler"], "MSVC [0-9]+\\.[0-9]+\\.[0-9]+(\\.[0-9]+)?") &&
            found["binary"] == utf8(fs::path(wide(name)).filename().native()), "Invalid build metadata");
        require(!service ? (found["llama_revision"].is_null() && found["llama_source_sha256"].is_null()) :
            (matches(found["llama_revision"], "[a-f0-9]{40}") && matches(found["llama_source_sha256"], "[a-f0-9]{64}")), "Invalid backend provenance");
        if (arm && service) check_arm_backend(found);
        found.erase("binary");
    }
    return hybrid ? records : records.begin().value();
}
Bundle verify_release(const fs::path& directory, bool arm) {
    Bundle bundle;
    bundle.directory = fs::absolute(directory).lexically_normal();
    no_reparse(bundle.directory);
    const auto manifest_bytes = read_file(bundle.directory / L"manifest.json", 1024 * 1024);
    const auto manifest = parse_json(manifest_bytes);
    require(manifest.at("format_version").is_number_integer(), "Invalid format version");
    bundle.format = manifest.at("format_version").get<int>();
    bundle.files = package_names(bundle.format);
    require((bundle.format == 9) == arm && manifest.at("product") == "nskkzime" &&
        manifest.at("architecture") == (arm ? "arm64" : "x64") && manifest.at("variant") == "zenz-cpu" &&
        manifest.at("configuration") == "Release", "Wrong release architecture or format");
    if (arm) require(manifest.at("channel") == "release" && manifest.at("installation_profile") == "arm64-release",
        "Invalid ARM64 release policy");
    if (bundle.format >= 6) require(matches(manifest.at("version"), "[0-9]+\\.[0-9]+\\.[0-9]+") && manifest.at("first_party_license") == "MIT", "Invalid release identity");
    auto expected = std::set<std::string>(bundle.files.begin(), bundle.files.end());
    expected.insert("manifest.json");
    size_t total = manifest_bytes.size();
    std::set<std::string> seen;
    const auto& files = manifest.at("files");
    require(files.is_array() && files.size() == bundle.files.size(), "Invalid package inventory");
    std::map<std::string, Json> identities;
    for (const auto& entry : files) {
        const auto name = entry.at("path").get<std::string>();
        require(name != "manifest.json" && expected.contains(name) && seen.insert(name).second, "Unexpected or duplicate package file: " + name);
        const auto bytes = read_file(bundle.directory / wide(name));
        total += bytes.size();
        require(total <= 256 * 1024 * 1024, "Package size limit exceeded");
        require(entry.at("size").is_number_integer() && entry.at("size") == bytes.size() && entry.at("sha256") == sha256(bytes), "File hash or size mismatch: " + name);
        if (name.starts_with("bin/") && (bundle.format >= 4 || manifest.contains("binary_build_metadata"))) {
            const auto info = metadata(bytes, name, arm);
            const std::string group = name.starts_with("bin/x86/") ? "x86" :
                arm && name == "bin/nskkzime_tsf.dll" ? "arm64x" : arm && name == "bin/ime_probe-arm64.exe" ? "probe" : "native";
            require(!identities.contains(group) || metadata_equal(identities[group], info), "Mixed binary builds");
            identities[group] = info;
        }
    }
    const auto scan_root = extended_path(bundle.directory);
    for (const auto& item : fs::recursive_directory_iterator(scan_root)) {
        const auto entry = item.path().lexically_relative(scan_root);
        no_reparse(bundle.directory / entry);
        const auto relative = utf8(entry.generic_wstring());
        if (item.is_directory()) require(package_directory(relative), "Unexpected package directory");
        else require(item.is_regular_file() && expected.contains(relative), "Unexpected package file: " + relative);
    }
    if (!identities.empty()) {
        const auto& primary = identities.at("native");
        require(metadata_equal(primary, manifest.at("binary_build_metadata")) &&
            manifest.at("binary_build_revision") == primary.at("source_revision"), "Manifest build metadata mismatch");
        auto check_source = [&](const Json& info) {
            for (const auto* key : {"source_revision", "source_sha256", "source_modified", "configuration", "compiler"})
                require(primary.at(key) == info.at(key), "Companion source mismatch");
        };
        if (bundle.format >= 4) {
            require(metadata_equal(identities.at("x86"), manifest.at("x86_build_metadata")), "Companion metadata mismatch");
            check_source(identities.at("x86"));
        }
        if (arm) {
            const auto& views = identities.at("arm64x");
            require(metadata_equal(views, manifest.at("arm64x_build_metadata")) &&
                metadata_equal(identities.at("probe"), manifest.at("probe_build_metadata")) &&
                metadata_equal(identities.at("probe"), views.at("arm64x-native")), "ARM64X metadata mismatch");
            for (const auto& view : views) check_source(view);
        }
    }
    bundle.files.emplace_back("manifest.json");
    bundle.version = sha256(manifest_bytes);
    return bundle;
}
}
Bundle verify_arm64_package(const fs::path& directory) { return verify_release(directory, true); }
Bundle verify_x64_package(const fs::path& directory) { return verify_release(directory, false); }
Bundle verify_package(const fs::path& directory) {
#if defined(_M_ARM64)
    return verify_arm64_package(directory);
#else
    return verify_x64_package(directory);
#endif
}
}

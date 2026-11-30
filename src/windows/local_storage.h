#pragma once
#include <filesystem>
#include <string>
#include <string_view>
namespace nskkzime::windows {
void validate_storage_path(const std::filesystem::path&);
std::string sha256_hex(std::string_view bytes);
// Prepare, flush, then replace a file in the same directory. Failed replacement
// preserves the previous destination. Caller serializes concurrent writers.
void write_file_atomic(const std::filesystem::path&, std::string_view, bool replace_existing = true,
    std::size_t max_bytes = 64 * 1024 * 1024);
}

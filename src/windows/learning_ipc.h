#pragma once
#include "pipe_ipc.h"
#include "nskkzime/learning.h"
#include <filesystem>
#include <functional>
#include <optional>

namespace nskkzime::windows {
std::filesystem::path learning_file_path();
std::filesystem::path learning_file_path(const std::filesystem::path& settings_file);
// Throws unless the path can name a user dictionary (absolute, no quotes or controls).
void validate_learning_file(const std::filesystem::path&);
std::string learning_client_id();
UserDictionary read_user_dictionary(const std::filesystem::path&);
// Header-only read: lets readers skip unchanged generations.
std::uint64_t user_dictionary_revision(const std::filesystem::path&);
// Two readings, each with an exact and generic scope of up to 32 candidates.
// Each serialized event has at most four 4096-byte strings plus fixed fields.
inline constexpr std::size_t learning_lookup_limit = 2 * 1024 * 1024 + 64 * 1024;
std::string learning_lookup_request(std::span<const LookupKey> keys, std::u32string_view okuri);
std::string learning_lookup_response(const UserDictionary&, std::string_view request);
// Writers of every version share these rules, so processes running different
// versions can update one file:
// - Hold "<file>.lock" open without sharing while reading, changing and
//   replacing the file. Earlier builds wrote through a helper process that
//   kept it open for its whole lifetime; later writers wait for it to exit.
// - Re-read the saved file under the lock. A file that does not parse (corrupt
//   or written by a newer version) is never replaced.
// - Replace the file atomically, then signal the replaced revision's event.
// These run off the input thread. Each throws without writing when the lock
// stays busy past timeout_ms or the save fails; retry with the same
// client/sequence. The result is the saved dictionary.
UserDictionary commit_learning(const std::filesystem::path&, const LearningRequest&, DWORD timeout_ms = 1500);
UserDictionary commit_import(const std::filesystem::path&, const ImportRequest&, DWORD timeout_ms = 1500);
// SAME/DATA answer for a GET1 request, read directly from the saved file. The
// broker answers these for AppContainers, which cannot read the file.
std::string learning_snapshot_response(const std::filesystem::path&, std::string_view request);
std::string snapshot_request(std::uint64_t revision);
// WAT1 is GET1 that waits up to learning_wait_ms for a newer revision, for
// readers that cannot open the change events. nullopt once cancelled() is true.
inline constexpr DWORD learning_wait_ms = 20000;
std::string learning_wait_request(std::uint64_t revision);
std::optional<std::string> learning_wait_response(const std::filesystem::path&, std::string_view request,
    const std::function<bool()>& cancelled, DWORD timeout_ms = learning_wait_ms);
// Signaled once a writer replaces this revision. Open it before re-reading the file.
NativeHandle learning_change_event(const std::filesystem::path&, std::uint64_t revision);
} // namespace nskkzime::windows

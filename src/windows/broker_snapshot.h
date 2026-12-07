#pragma once
#include "settings_file.h"
#include <vector>

namespace nskkzime::windows {
// The broker's answer to an AppContainer bootstrap ("INI3").
struct BrokerBootstrap {
    std::string settings; // serialize_settings
    std::string file; // UTF-8 settings path
    bool demo = false;
    std::string generation; // dictionary_configuration_id
    std::string romaji; // Validated rules; empty means the built-in rules.
    std::string status; // UTF-8 load report
    bool learning = false, complete = false;
    std::shared_ptr<const std::string> frame; // Owns the decoded image views.
    std::vector<std::string_view> images; // Compiled dictionaries, in priority order.
    AppSettings client_settings(bool privileged) const;
};
BrokerBootstrap decode_broker_bootstrap(std::string);
struct BrokerSnapshot {
    std::string bytes;
    bool learning_allowed = false;
    int sources = 0, failed_sources = 0;
    bool romaji_fallback = false;
};
std::string dictionary_configuration_id(const SettingsConfiguration&);
// Worker-only: uses the same source loading, fallback and diagnostics as desktop.
BrokerSnapshot build_broker_snapshot(const SettingsConfiguration&, std::string_view generation,
    const std::optional<std::filesystem::path>& cache_root = {});
} // namespace nskkzime::windows

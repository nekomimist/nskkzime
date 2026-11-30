#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nskkzime::windows::settings_ui {
enum class DownloadAsset { Dictionary, Model };
enum class DownloadPhase { Receiving, Finishing, Cancelled };

struct DownloadProgress {
    std::atomic<std::uint64_t> received{0}, total{0};
    // Only one of cancellation and publication can win after the last read.
    std::atomic<DownloadPhase> phase{DownloadPhase::Receiving};
};

std::filesystem::path downloaded_asset_path(DownloadAsset, const std::filesystem::path& root);
// Run on a worker thread. Only complete, verified files are published.
std::filesystem::path download_asset(DownloadAsset, const std::filesystem::path& root,
    DownloadProgress&, std::stop_token);
std::filesystem::path install_asset_payload(DownloadAsset, const std::filesystem::path& root,
    std::string payload, std::stop_token);
}

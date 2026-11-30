#pragma once
#include "settings_download.h"
#include <windows.h>
#include <optional>

namespace nskkzime::windows::settings_ui {
std::optional<std::filesystem::path> show_asset_download(HWND owner, DownloadAsset, const std::filesystem::path& root);
}

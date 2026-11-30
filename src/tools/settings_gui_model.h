#pragma once
#include "app_settings.h"
#include "windows_text.h"
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace nskkzime::windows::settings_ui {

enum class SettingsCategory : std::size_t {
    Appearance = 0,
    Dictionaries = 1,
    Input = 2,
    Inference = 3,
    Diagnostics = 4,
    Count = 5
};

enum class InfoSeverity { Info, Success, Warning, Error };

struct InfoBanner {
    InfoSeverity severity = InfoSeverity::Info;
    std::wstring summary;
    std::wstring details;
    bool auto_expand = false;
};

inline std::wstring first_non_empty_line(std::wstring_view text) {
    while (!text.empty()) {
        const auto pos = text.find_first_of(L"\r\n");
        const auto line = pos == std::wstring_view::npos ? text : text.substr(0, pos);
        const auto start = line.find_first_not_of(L" \t");
        if (start != std::wstring_view::npos) {
            const auto end = line.find_last_not_of(L" \t");
            return std::wstring(line.substr(start, end - start + 1));
        }
        if (pos == std::wstring_view::npos) break;
        text.remove_prefix(pos + 1);
    }
    return {};
}

inline InfoBanner make_info_banner(InfoSeverity severity, std::wstring summary, std::wstring details = {},
    bool auto_expand = false) {
    if (summary.empty()) summary = first_non_empty_line(details);
    if (details.size() > 60000) details.resize(60000);
    return {severity, std::move(summary), std::move(details), auto_expand};
}

inline InfoBanner make_check_result_banner(bool saved, bool valid, bool has_warnings, std::wstring report) {
    if (!valid) {
        return make_info_banner(InfoSeverity::Error,
            L"設定に問題が見つかりました（詳細を確認してください）。", std::move(report), true);
    }
    if (saved) {
        const std::wstring details =
            L"保存しました。IME を使うアプリを終了して起動し直すと反映されます。\r\n\r\n" + report;
        if (has_warnings) {
            return make_info_banner(InfoSeverity::Warning,
                L"設定を保存しました（警告あり・詳細を確認してください）。反映には IME を使うアプリを再起動してください。",
                details, true);
        }
        return make_info_banner(InfoSeverity::Success,
            L"設定を保存しました。反映には IME を使うアプリを再起動してください。", details, false);
    }
    if (has_warnings) {
        return make_info_banner(InfoSeverity::Warning,
            L"検査が完了しました（警告あり・詳細を確認してください）。", std::move(report), true);
    }
    return make_info_banner(InfoSeverity::Success,
        L"検査が完了しました（問題ありません）。", std::move(report), false);
}

inline bool has_unsaved_editor_input(bool dirty, std::wstring_view pending_off_key_name) noexcept {
    return dirty || !pending_off_key_name.empty();
}

template <class T>
T parse_setting_number(std::wstring_view raw, std::wstring_view label, T minimum, T maximum) {
    const auto text = utf8_message(raw);
    T result{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        !(result >= minimum && result <= maximum)) {
        throw std::invalid_argument(utf8_message(std::wstring(label) + L"を表示された範囲の数値で入力してください。"));
    }
    return result;
}

struct DictionaryMergeResult {
    std::vector<std::filesystem::path> paths;
    std::size_t added = 0;
    int selected = -1;
};

inline auto find_dictionary_path(const std::vector<std::filesystem::path>& paths, const std::filesystem::path& path) {
    return std::find_if(paths.begin(), paths.end(), [&](const auto& existing) {
        return CompareStringOrdinal(existing.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL;
    });
}

inline DictionaryMergeResult merge_dictionary_paths(const std::vector<std::filesystem::path>& existing,
    const std::vector<std::filesystem::path>& incoming, std::size_t max_count = 32) {
    DictionaryMergeResult result{existing, 0, existing.empty() ? -1 : static_cast<int>(existing.size()) - 1};
    for (const auto& path : incoming) {
        if (path.empty()) continue;
        const auto it = find_dictionary_path(result.paths, path);
        if (it == result.paths.end()) {
            result.paths.push_back(path);
            ++result.added;
            result.selected = static_cast<int>(result.paths.size()) - 1;
        } else {
            result.selected = static_cast<int>(it - result.paths.begin());
        }
    }
    if (result.paths.size() > max_count) {
        throw std::invalid_argument("辞書は32個までです。選択を減らしてください。");
    }
    return result;
}

struct ExclusionMergeResult {
    std::vector<std::wstring> names;
    bool changed = false;
    int selected = -1;
};

inline ExclusionMergeResult merge_off_key_exclusions(const std::vector<std::wstring>& existing,
    const std::vector<std::wstring>& incoming) {
    ExclusionMergeResult result{existing, false, -1};
    for (const auto& name : incoming) {
        const auto it = std::find_if(result.names.begin(), result.names.end(), [&](const auto& value) {
            return CompareStringOrdinal(value.c_str(), -1, name.c_str(), -1, TRUE) == CSTR_EQUAL;
        });
        if (it == result.names.end()) {
            result.names.push_back(name);
            result.selected = static_cast<int>(result.names.size()) - 1;
        } else {
            result.selected = static_cast<int>(it - result.names.begin());
        }
    }
    try {
        validate_off_key_exclusions(result.names);
    } catch (const std::invalid_argument&) {
        throw std::invalid_argument(
            "除外は.exeで終わる実行ファイル名だけを最大32個まで指定できます。パスやワイルドカードは使えません。");
    }
    result.changed = result.names != existing;
    return result;
}

} // namespace nskkzime::windows::settings_ui

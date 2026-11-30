#include "settings_download_dialog.h"
#include <commctrl.h>
#include <cwchar>
#include <exception>
#include <thread>

namespace nskkzime::windows::settings_ui {
namespace {
struct DialogState {
    DownloadProgress progress;
    std::stop_source cancel;
    std::atomic<bool> done{false};
    bool determinate = false;
};

HRESULT CALLBACK progress_callback(HWND window, UINT message, WPARAM, LPARAM, LONG_PTR context) {
    auto& state = *reinterpret_cast<DialogState*>(context);
    if (message == TDN_CREATED) {
        SendMessageW(window, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
    } else if (message == TDN_BUTTON_CLICKED && !state.done.load()) {
        auto receiving = DownloadPhase::Receiving;
        if (state.progress.phase.compare_exchange_strong(receiving, DownloadPhase::Cancelled)) {
            state.cancel.request_stop();
            SendMessageW(window, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(L"キャンセルしています…"));
        }
        SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
        return S_FALSE; // Keep the owner disabled until the worker has stopped.
    } else if (message == TDN_TIMER) {
        if (state.done.load()) {
            SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, TRUE);
            SendMessageW(window, TDM_CLICK_BUTTON, IDCANCEL, 0);
        } else if (!state.cancel.stop_requested()) {
            const auto total = state.progress.total.load();
            const auto received = state.progress.received.load();
            if (total) {
                if (!state.determinate) {
                    SendMessageW(window, TDM_SET_MARQUEE_PROGRESS_BAR, FALSE, 0);
                    state.determinate = true;
                }
                SendMessageW(window, TDM_SET_PROGRESS_BAR_POS, static_cast<WPARAM>(100 * received / total), 0);
            }
            wchar_t text[80]{};
            if (state.progress.phase.load() == DownloadPhase::Finishing) {
                SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
                wcscpy_s(text, L"ファイルを検査して保存しています…");
            } else if (total) {
                swprintf_s(text, L"%llu / %llu KiB", received / 1024, total / 1024);
            } else if (received) {
                swprintf_s(text, L"%llu KiB を受信しました", received / 1024);
            }
            if (*text) SendMessageW(window, TDM_UPDATE_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text));
        }
    }
    return S_OK;
}
}

std::optional<std::filesystem::path> show_asset_download(HWND owner, DownloadAsset asset, const std::filesystem::path& root) {
    DialogState state;
    std::filesystem::path result;
    std::exception_ptr failure;
    std::jthread worker([&](std::stop_token stop) {
        try {
            result = download_asset(asset, root, state.progress, stop);
        } catch (...) {
            failure = std::current_exception();
        }
        state.done = true;
    });
    state.cancel = worker.get_stop_source();
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_CALLBACK_TIMER | TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.pszWindowTitle = L"nskkzime ダウンロード";
    dialog.pszMainInstruction = asset == DownloadAsset::Dictionary
        ? L"標準辞書を取得中（skk-dev.github.io）" : L"推奨モデルを取得中（Hugging Face）";
    dialog.pszContent = L"配布元に接続しています…";
    dialog.pfCallback = progress_callback;
    dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(&state);
    const HRESULT hr = TaskDialogIndirect(&dialog, nullptr, nullptr, nullptr);
    if (FAILED(hr)) throw std::runtime_error("ダウンロードの進捗画面を開けませんでした。");
    worker.join();
    if (failure) {
        if (state.cancel.stop_requested()) return std::nullopt;
        std::rethrow_exception(failure);
    }
    return result;
}
}

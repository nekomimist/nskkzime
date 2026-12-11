#include "registration_clipboard.h"
#include "nskkzime/engine.h"
#include <windows.h>
#include <algorithm>

namespace nskkzime::windows {
const wchar_t* read_registration_clipboard(std::wstring& text) {
    if (!OpenClipboard(nullptr)) return L"クリップボードを開けません";
    struct Close { ~Close() { CloseClipboard(); } } close;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return L"貼り付けるテキストがありません";
    const auto handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) return L"クリップボードを読み取れません";
    const std::size_t units = GlobalSize(handle) / sizeof(wchar_t);
    const auto data = static_cast<const wchar_t*>(GlobalLock(handle));
    if (!data) return L"クリップボードを読み取れません";
    struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{handle};
    // At most two UTF-16 units per scalar, one trailing CRLF and the terminator.
    constexpr auto limit = 2 * max_composition_chars + 3;
    const auto end = data + std::min(units, limit);
    const auto nul = std::find(data, end, L'\0');
    if (nul == end) return units >= limit ? L"登録できるのは1024文字までです" : L"テキストの形式を読み取れません";
    text.assign(data, nul);
    return nullptr;
}
}

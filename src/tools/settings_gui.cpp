#include "app_icon.h"
#include "learning_ipc.h"
#include "mode_label.h"
#include "settings_download_dialog.h"
#include "settings_editor.h"
#include "settings_gui_ids.h"
#include "settings_gui_model.h"
#include "tool_launcher.h"
#include "ui_theme.h"
#include "windows_text.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <oleacc.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uiautomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nskkzime::windows;
using namespace nskkzime::windows::settings_ui;
using nskkzime::AzikKeyboard;
using nskkzime::InputMethod;
using nskkzime::Mode;

namespace {

constexpr wchar_t main_window_class[] = L"nskkzime.SettingsWindow";
constexpr wchar_t nav_window_class[] = L"nskkzime.SettingsNav";
constexpr wchar_t viewport_window_class[] = L"nskkzime.SettingsViewport";
constexpr wchar_t page_window_class[] = L"nskkzime.SettingsPage";
constexpr wchar_t preview_window_class[] = L"nskkzime.SettingsPreview";
constexpr wchar_t infobar_window_class[] = L"nskkzime.SettingsInfoBar";

constexpr UINT_PTR validation_timer_id = 1;
constexpr UINT_PTR button_subclass_id = 101;
constexpr UINT_PTR drop_subclass_id = 102;
constexpr UINT_PTR spin_subclass_id = 103;
constexpr UINT_PTR nav_list_subclass_id = 104;
constexpr LONG_PTR static_role_secondary = 1;
constexpr MSAAPROPID acc_name_prop = {0x608d3df8, 0x8128, 0x4aa7, {0xa4, 0x28, 0xf5, 0x5e, 0x49, 0x26, 0x72, 0x91}};

class InfoBarProvider final : public IRawElementProviderSimple {
public:
    explicit InfoBarProvider(HWND hwnd) noexcept : hwnd_(hwnd) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IRawElementProviderSimple)) {
            *out = static_cast<IRawElementProviderSimple*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override { return refs_.fetch_add(1, std::memory_order_relaxed) + 1; }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG next = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) delete this;
        return next;
    }

    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* options) override {
        if (!options) return E_POINTER;
        *options = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    IFACEMETHODIMP GetPatternProvider(PATTERNID, IUnknown** pattern) override {
        if (!pattern) return E_POINTER;
        *pattern = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP GetPropertyValue(PROPERTYID property_id, VARIANT* value) override {
        if (!value) return E_POINTER;
        VariantInit(value);
        if (disconnected_) return S_OK;
        if (property_id == UIA_ControlTypePropertyId) {
            value->vt = VT_I4;
            value->lVal = UIA_StatusBarControlTypeId;
        } else if (property_id == UIA_NamePropertyId) {
            value->vt = VT_BSTR;
            value->bstrVal = SysAllocString(text_.c_str());
        } else if (property_id == UIA_AutomationIdPropertyId) {
            value->vt = VT_BSTR;
            value->bstrVal = SysAllocString(L"SettingsInfoBar");
        } else if (property_id == UIA_LiveSettingPropertyId) {
            value->vt = VT_I4;
            value->lVal = live_setting_;
        } else if (property_id == UIA_IsContentElementPropertyId || property_id == UIA_IsControlElementPropertyId) {
            value->vt = VT_BOOL;
            value->boolVal = VARIANT_TRUE;
        }
        return S_OK;
    }

    IFACEMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** host) override {
        if (!host) return E_POINTER;
        *host = nullptr;
        if (disconnected_ || !hwnd_) return S_OK;
        return UiaHostProviderFromHwnd(hwnd_, host);
    }

    void update_text(const std::wstring& next_text, InfoSeverity severity, bool announce) {
        if (disconnected_) return;
        const std::wstring old_text = text_;
        text_ = next_text;
        live_setting_ = (severity == InfoSeverity::Error) ? Assertive : Polite;
        if (hwnd_) SetWindowTextW(hwnd_, text_.c_str());
        if (old_text != next_text) {
            if (hwnd_) NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, hwnd_, OBJID_CLIENT, CHILDID_SELF);
            if (UiaClientsAreListening()) {
                VARIANT old_var{};
                VARIANT new_var{};
                old_var.vt = VT_BSTR;
                old_var.bstrVal = SysAllocString(old_text.c_str());
                new_var.vt = VT_BSTR;
                new_var.bstrVal = SysAllocString(next_text.c_str());
                UiaRaiseAutomationPropertyChangedEvent(this, UIA_NamePropertyId, old_var, new_var);
                VariantClear(&old_var);
                VariantClear(&new_var);
            }
        }
        if (announce && !next_text.empty() && UiaClientsAreListening()) {
            UiaRaiseAutomationEvent(this, UIA_LiveRegionChangedEventId);
        }
    }

    void disconnect() noexcept {
        disconnected_ = true;
        hwnd_ = nullptr;
    }

private:
    ~InfoBarProvider() = default;
    std::atomic<ULONG> refs_{1};
    HWND hwnd_ = nullptr;
    std::wstring text_;
    LiveSetting live_setting_ = Polite;
    bool disconnected_ = false;
};

enum class ButtonKind { Primary, Secondary, Checkbox, Expander };

struct PageHandles {
    // Appearance
    HWND lbl_show_after = nullptr, lbl_show_after_unit = nullptr, lbl_show_after_desc = nullptr;
    HWND lbl_cand_keys = nullptr, lbl_cand_keys_desc = nullptr;
    HWND lbl_completion_desc = nullptr;
    HWND lbl_font = nullptr, lbl_duration = nullptr, lbl_duration_unit = nullptr, lbl_mode_desc = nullptr;
    // Dictionaries
    HWND lbl_dict_desc = nullptr, lbl_learn_desc = nullptr;
    // Input & Keys
    HWND lbl_method = nullptr, lbl_azik = nullptr, lbl_azik_kana_key = nullptr;
    HWND lbl_romaji_file = nullptr, lbl_romaji_desc = nullptr;
    HWND lbl_scope = nullptr, lbl_scope_desc = nullptr;
    HWND lbl_startup_desc = nullptr, lbl_off_desc = nullptr, lbl_off_name = nullptr, lbl_off_note = nullptr;
    // Inference
    HWND lbl_model = nullptr, lbl_server_note = nullptr, lbl_zenz_note = nullptr;
    HWND btn_adv_toggle = nullptr;
    std::array<HWND, 9> adv_labels{};
    std::array<HWND, 9> adv_units{};
    // Diagnostics
    HWND lbl_file_desc = nullptr;
    HWND lbl_tsf_desc = nullptr, lbl_tsf_dir = nullptr;
    HWND lbl_log_desc = nullptr, lbl_log_dir = nullptr, lbl_log_note = nullptr;
};

struct CardBox {
    RECT rect{};
    std::wstring title;
};

struct SpinPair {
    int edit_id = 0;
    int spin_id = 0;
    int min_value = 0;
    int max_value = 0;
};

struct Work {
    AppSettings draft;
    SettingsCheck check;
    std::atomic<bool> done{false};
    bool save = false;
};

struct Editor;

struct ButtonData {
    Editor* editor = nullptr;
    ButtonKind kind = ButtonKind::Secondary;
    bool hovered = false;
    bool tracking = false;
    bool expanded = false;
};

struct Editor {
    HINSTANCE instance = nullptr;
    std::filesystem::path file;
    SettingsDocument document;
    std::vector<std::filesystem::path> dictionaries;
    std::vector<std::wstring> off_key_exclusions;

    HWND window = nullptr;
    HWND nav = nullptr;
    HWND nav_list = nullptr;
    HWND viewport = nullptr;
    HWND infobar = nullptr;
    HWND details_toggle = nullptr;
    HWND report_edit = nullptr;
    HWND preview = nullptr;
    HWND btn_check = nullptr;
    HWND btn_reload = nullptr;
    HWND btn_save = nullptr;
    HWND btn_close = nullptr;
    ComPtr<InfoBarProvider> infobar_provider;
    ComPtr<IAccPropServices> acc_props;
    std::array<HWND, static_cast<std::size_t>(SettingsCategory::Count)> pages{};
    std::array<std::vector<CardBox>, static_cast<std::size_t>(SettingsCategory::Count)> page_cards{};
    std::array<int, static_cast<std::size_t>(SettingsCategory::Count)> page_heights{};
    std::array<int, static_cast<std::size_t>(SettingsCategory::Count)> page_scroll{};
    PageHandles handles{};
    int wheel_remainder = 0;

    SettingsCategory active_category = SettingsCategory::Appearance;
    int nav_hover = -1;
    bool nav_tracking = false;
    bool advanced_expanded = false;
    bool details_expanded = false;
    InfoBanner banner{InfoSeverity::Info, L"設定を読み込んでいます…", {}, false};

    UINT dpi = 96;
    UiTheme theme{};
    COLORREF page_bg = RGB(243, 243, 243);
    COLORREF card_bg = RGB(255, 255, 255);
    COLORREF input_bg = RGB(255, 255, 255);

    HFONT font_body = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_sub = nullptr;
    HFONT font_title = nullptr;
    HFONT font_section = nullptr;
    HBRUSH br_sidebar = nullptr;
    HBRUSH br_page = nullptr;
    HBRUSH br_card = nullptr;
    HBRUSH br_input = nullptr;
    HICON small_icon = nullptr;
    HICON large_icon = nullptr;

    bool valid = false;
    bool loading = false;
    bool dirty = false;
    bool confirming_close = false;
    std::shared_ptr<Work> work;

    ~Editor() {
        release_gdi();
        if (small_icon) DestroyIcon(small_icon);
        if (large_icon) DestroyIcon(large_icon);
    }

    int scale(int px) const noexcept { return MulDiv(px, static_cast<int>(dpi ? dpi : 96), 96); }

    void release_gdi() noexcept {
        for (HFONT* f : {&font_body, &font_bold, &font_sub, &font_title, &font_section}) {
            if (*f) { DeleteObject(*f); *f = nullptr; }
        }
        for (HBRUSH* b : {&br_sidebar, &br_page, &br_card, &br_input}) {
            if (*b) { DeleteObject(*b); *b = nullptr; }
        }
    }

    void rebuild_resources() noexcept {
        release_gdi();
        theme = current_ui_theme();
        if (theme.high_contrast) {
            page_bg = theme.surface;
            card_bg = theme.surface;
            input_bg = theme.input_surface;
        } else if (theme.dark) {
            page_bg = RGB(32, 32, 32);
            card_bg = RGB(43, 43, 43);
            input_bg = RGB(35, 35, 35);
        } else {
            page_bg = RGB(243, 243, 243);
            card_bg = RGB(255, 255, 255);
            input_bg = RGB(255, 255, 255);
        }

        const auto make_font = [&](int px, int weight) {
            return CreateFontW(-scale(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Yu Gothic UI");
        };
        font_body = make_font(13, FW_NORMAL);
        font_bold = make_font(13, FW_SEMIBOLD);
        font_sub = make_font(12, FW_NORMAL);
        font_title = make_font(20, FW_SEMIBOLD);
        font_section = make_font(14, FW_SEMIBOLD);

        br_sidebar = CreateSolidBrush(page_bg);
        br_page = CreateSolidBrush(page_bg);
        br_card = CreateSolidBrush(card_bg);
        br_input = CreateSolidBrush(input_bg);
    }

    HWND page(SettingsCategory category) const noexcept {
        return pages[static_cast<std::size_t>(category)];
    }
};

constexpr std::array<const wchar_t*, 5> category_titles = {
    L"表示・外観",
    L"辞書",
    L"入力・キー操作",
    L"AI推論 (zenz)",
    L"診断・ログ",
};

constexpr std::array<const wchar_t*, 5> category_subtitles = {
    L"候補一覧・フォント・キャレット付近の入力モード表示を設定します。",
    L"優先順で参照する SKK 辞書と、確定候補の学習を管理します。",
    L"ローマ字方式（SKK / AZIK）や起動時の IME 状態、除外アプリを設定します。",
    L"ローカルの zenz モデルによる AI 変換・文脈採点と詳細パラメーターを設定します。",
    L"設定ファイルの保存先と、問題調査用の診断ログ出力を設定します。",
};

std::wstring get_text(HWND control) {
    if (!control) return {};
    const int length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<std::size_t>(length) + 1, L'\0');
    value.resize(static_cast<std::size_t>(GetWindowTextW(control, value.data(), length + 1)));
    return value;
}

std::wstring get_item_text(HWND parent, int id) { return get_text(GetDlgItem(parent, id)); }

void set_item_text(HWND parent, int id, std::wstring_view value) {
    if (const HWND ctrl = GetDlgItem(parent, id)) {
        SetWindowTextW(ctrl, std::wstring(value).c_str());
    }
}

bool is_checked(HWND parent, int id) {
    return SendDlgItemMessageW(parent, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

void set_checked(HWND parent, int id, bool value) {
    SendDlgItemMessageW(parent, id, BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0);
    if (const HWND ctrl = GetDlgItem(parent, id)) InvalidateRect(ctrl, nullptr, FALSE);
}

void set_enabled(HWND parent, int id, bool value) {
    if (const HWND ctrl = GetDlgItem(parent, id)) {
        EnableWindow(ctrl, value ? TRUE : FALSE);
        InvalidateRect(ctrl, nullptr, FALSE);
    }
}

void set_cue(HWND parent, int id, const wchar_t* hint) {
    if (const HWND ctrl = GetDlgItem(parent, id)) {
        SendMessageW(ctrl, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(hint));
    }
}

bool is_combobox_class(HWND hwnd) noexcept {
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && CompareStringOrdinal(cls, -1, L"ComboBox", -1, TRUE) == CSTR_EQUAL;
}

bool is_edit_class(HWND hwnd) noexcept {
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && CompareStringOrdinal(cls, -1, L"Edit", -1, TRUE) == CSTR_EQUAL;
}

bool is_listbox_class(HWND hwnd) noexcept {
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && CompareStringOrdinal(cls, -1, L"ListBox", -1, TRUE) == CSTR_EQUAL;
}

bool is_static_class(HWND hwnd) noexcept {
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && CompareStringOrdinal(cls, -1, L"Static", -1, TRUE) == CSTR_EQUAL;
}

bool is_combolbox_class(HWND hwnd) noexcept {
    wchar_t cls[32]{};
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && CompareStringOrdinal(cls, -1, L"ComboLBox", -1, TRUE) == CSTR_EQUAL;
}

bool is_effectively_enabled(HWND hwnd) noexcept {
    if (!hwnd || !IsWindowEnabled(hwnd)) return false;
    const HWND parent = GetParent(hwnd);
    return !parent || IsWindowEnabled(parent);
}

void ensure_control_visible(Editor& editor, HWND control);

LRESULT CALLBACK drop_forward_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
    UINT_PTR subclass_id, DWORD_PTR ref_data) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, drop_forward_proc, subclass_id);
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    if (msg == WM_DROPFILES) {
        const auto target = reinterpret_cast<HWND>(ref_data);
        if (target) return SendMessageW(target, msg, wparam, lparam);
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK fluent_button_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
    UINT_PTR subclass_id, DWORD_PTR ref_data) {
    auto* data = reinterpret_cast<ButtonData*>(ref_data);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, fluent_button_proc, subclass_id);
        delete data;
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    if (!data || !data->editor) return DefSubclassProc(hwnd, msg, wparam, lparam);

    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEMOVE) {
        if (!data->tracking) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            data->tracking = TrackMouseEvent(&track) != FALSE;
        }
        if (!data->hovered) {
            data->hovered = true;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (msg == WM_MOUSELEAVE) {
        data->tracking = false;
        if (data->hovered) {
            data->hovered = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (msg == WM_ENABLE || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
               msg == BM_SETCHECK || msg == BM_SETSTATE || msg == WM_UPDATEUISTATE) {
        const auto res = DefSubclassProc(hwnd, msg, wparam, lparam);
        if (msg == WM_SETFOCUS) ensure_control_visible(*data->editor, hwnd);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        return res;
    } else if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            const auto& ed = *data->editor;
            const auto& th = ed.theme;
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            const bool enabled = is_effectively_enabled(hwnd);
            const LRESULT state = SendMessageW(hwnd, BM_GETSTATE, 0, 0);
            const bool pressed = (state & BST_PUSHED) != 0;
            const bool focused = (state & BST_FOCUS) != 0;
            const bool checked = SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
            const LRESULT ui_state = SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0);
            const UINT prefix_flag = (ui_state & UISF_HIDEACCEL) ? DT_HIDEPREFIX : 0;
            const std::wstring text = get_text(hwnd);

            SurfaceCanvas canvas(target, w, h);
            if (canvas.valid()) {
                const bool on_action_bar = GetParent(hwnd) == ed.window;
                const bool on_infobar = GetParent(hwnd) == ed.infobar;
                COLORREF parent_bg = on_action_bar ? ed.page_bg : ed.card_bg;
                if (on_infobar) {
                    switch (ed.banner.severity) {
                    case InfoSeverity::Success: parent_bg = th.success_bg; break;
                    case InfoSeverity::Warning: parent_bg = th.caution_bg; break;
                    case InfoSeverity::Error: parent_bg = th.warning_bg; break;
                    default: parent_bg = ed.card_bg; break;
                    }
                }
                canvas.clear(parent_bg);
                const HDC dc = canvas.dc();
                SetBkMode(dc, TRANSPARENT);
                const float radius = static_cast<float>(ed.scale(4));

                if (data->kind == ButtonKind::Checkbox) {
                    const int box_sz = ed.scale(18);
                    const int box_top = (h - box_sz) / 2;
                    const RECT box{ed.scale(1), box_top, ed.scale(1) + box_sz, box_top + box_sz};
                    COLORREF box_fill = ed.input_bg;
                    COLORREF box_border = th.border;
                    if (!enabled) {
                        box_fill = th.high_contrast ? th.surface : blend_color(ed.card_bg, th.border, 40);
                        box_border = th.high_contrast ? th.text_muted : blend_color(ed.card_bg, th.border, 120);
                    } else if (checked) {
                        if (th.high_contrast) {
                            box_fill = th.selection_bg;
                            box_border = th.border;
                        } else {
                            box_fill = pressed ? blend_color(th.accent, RGB(0, 0, 0), 40)
                                     : data->hovered ? blend_color(th.accent, th.dark ? RGB(255, 255, 255) : RGB(0, 0, 0), 24)
                                                     : th.accent;
                            box_border = box_fill;
                        }
                    } else if (data->hovered || pressed) {
                        box_fill = th.high_contrast ? th.selection_bg : th.hover_bg;
                        box_border = th.high_contrast ? th.border : th.text_secondary;
                    }
                    canvas.fill_rounded_rect(box, static_cast<float>(ed.scale(3)), box_fill);
                    canvas.stroke_rounded_rect(box, static_cast<float>(ed.scale(3)), 1.0f, box_border);
                    if (checked) {
                        const COLORREF mark = !enabled ? th.text_muted
                                            : th.high_contrast ? th.selection_text : th.accent_text;
                        const float thick = std::max(1.6f, static_cast<float>(ed.scale(2)) * 0.9f);
                        const float x1 = static_cast<float>(box.left) + static_cast<float>(box_sz) * 0.24f;
                        const float y1 = static_cast<float>(box.top) + static_cast<float>(box_sz) * 0.52f;
                        const float x2 = static_cast<float>(box.left) + static_cast<float>(box_sz) * 0.44f;
                        const float y2 = static_cast<float>(box.top) + static_cast<float>(box_sz) * 0.72f;
                        const float x3 = static_cast<float>(box.left) + static_cast<float>(box_sz) * 0.78f;
                        const float y3 = static_cast<float>(box.top) + static_cast<float>(box_sz) * 0.30f;
                        canvas.draw_line(x1, y1, x2, y2, thick, mark);
                        canvas.draw_line(x2, y2, x3, y3, thick, mark);
                    }
                    const HGDIOBJ old_font = SelectObject(dc, ed.font_body);
                    SetTextColor(dc, enabled ? th.text : th.text_muted);
                    RECT text_rc{box.right + ed.scale(8), 0, w - ed.scale(2), h};
                    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &text_rc,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | prefix_flag);
                    SelectObject(dc, old_font);
                    if (focused && !(ui_state & UISF_HIDEFOCUS)) {
                        canvas.stroke_rounded_rect({0, 0, w, h}, radius, 1.0f, th.accent);
                    }
                } else if (data->kind == ButtonKind::Expander) {
                    const RECT box{0, 0, w, h};
                    const bool highlight = enabled && (data->hovered || pressed);
                    if (highlight) {
                        const COLORREF fill = th.high_contrast ? th.selection_bg
                                            : (pressed ? th.selection_bg : th.hover_bg);
                        canvas.fill_rounded_rect(box, radius, fill);
                    }
                    const int chev = ed.scale(10);
                    const float cx = static_cast<float>(ed.scale(10));
                    const float cy = static_cast<float>(h) * 0.5f;
                    const COLORREF fg = !enabled ? th.text_muted
                                      : (th.high_contrast && highlight) ? th.selection_text
                                                                        : th.text;
                    const float thick = std::max(1.5f, static_cast<float>(ed.scale(15)) / 10.0f);
                    if (data->expanded) {
                        canvas.draw_line(cx - chev * 0.35f, cy - chev * 0.18f, cx, cy + chev * 0.22f, thick, fg);
                        canvas.draw_line(cx, cy + chev * 0.22f, cx + chev * 0.35f, cy - chev * 0.18f, thick, fg);
                    } else {
                        canvas.draw_line(cx - chev * 0.18f, cy - chev * 0.35f, cx + chev * 0.22f, cy, thick, fg);
                        canvas.draw_line(cx + chev * 0.22f, cy, cx - chev * 0.18f, cy + chev * 0.35f, thick, fg);
                    }
                    const HGDIOBJ old_font = SelectObject(dc, ed.font_bold);
                    SetTextColor(dc, fg);
                    RECT text_rc{ed.scale(24), 0, w - ed.scale(8), h};
                    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &text_rc,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | prefix_flag);
                    SelectObject(dc, old_font);
                    if (focused && !(ui_state & UISF_HIDEFOCUS)) {
                        canvas.stroke_rounded_rect({0, 0, w, h}, radius, 1.0f, th.accent);
                    }
                } else {
                    const RECT box{1, 1, w - 1, h - 1};
                    COLORREF bg = ed.card_bg;
                    COLORREF border = th.border;
                    COLORREF fg = th.text;
                    if (data->kind == ButtonKind::Primary) {
                        if (!enabled) {
                            bg = th.high_contrast ? parent_bg : blend_color(parent_bg, th.border, 90);
                            border = th.high_contrast ? th.text_muted : bg;
                            fg = th.text_muted;
                        } else if (th.high_contrast) {
                            bg = th.selection_bg;
                            border = th.border;
                            fg = th.selection_text;
                        } else {
                            bg = pressed ? blend_color(th.accent, RGB(0, 0, 0), 42)
                               : data->hovered ? blend_color(th.accent, th.dark ? RGB(255, 255, 255) : RGB(0, 0, 0), 24)
                                               : th.accent;
                            border = bg;
                            fg = th.accent_text;
                        }
                    } else {
                        if (!enabled) {
                            bg = th.high_contrast ? parent_bg : blend_color(parent_bg, th.border, 36);
                            border = th.high_contrast ? th.text_muted : blend_color(parent_bg, th.border, 110);
                            fg = th.text_muted;
                        } else if (th.high_contrast) {
                            const bool hi = pressed || data->hovered;
                            bg = hi ? th.selection_bg : th.surface;
                            border = th.border;
                            fg = hi ? th.selection_text : th.text;
                        } else {
                            bg = pressed ? th.selection_bg
                               : data->hovered ? th.hover_bg
                                               : (th.dark ? RGB(54, 54, 54) : RGB(251, 251, 251));
                            border = th.border;
                            fg = th.text;
                        }
                    }
                    canvas.fill_rounded_rect(box, radius, bg);
                    if (border != bg) canvas.stroke_rounded_rect(box, radius, 1.0f, border);
                    if (focused && !(ui_state & UISF_HIDEFOCUS)) {
                        canvas.stroke_rounded_rect({0, 0, w, h}, radius + 1.0f, 1.0f,
                            data->kind == ButtonKind::Primary ? th.text : th.accent);
                    }
                    const HGDIOBJ old_font = SelectObject(dc, data->kind == ButtonKind::Primary ? ed.font_bold : ed.font_body);
                    SetTextColor(dc, fg);
                    RECT text_rc{ed.scale(8), 0, w - ed.scale(8), h};
                    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &text_rc,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | prefix_flag);
                    SelectObject(dc, old_font);
                }
                canvas.present();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

struct SpinData {
    Editor* editor = nullptr;
    int hover_half = 0;   // 0 = none, 1 = up, 2 = down
    int pressed_half = 0; // 0 = none, 1 = up, 2 = down
    bool tracking = false;
};

LRESULT CALLBACK fluent_spin_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
    UINT_PTR subclass_id, DWORD_PTR ref_data) {
    auto* data = reinterpret_cast<SpinData*>(ref_data);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, fluent_spin_proc, subclass_id);
        delete data;
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    if (!data || !data->editor) return DefSubclassProc(hwnd, msg, wparam, lparam);

    auto hit_half = [&](LPARAM lp) -> int {
        RECT rc{};
        if (!GetClientRect(hwnd, &rc) || rc.bottom <= rc.top) return 0;
        const int y = GET_Y_LPARAM(lp);
        return y < (rc.bottom / 2) ? 1 : 2;
    };

    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEMOVE) {
        if (!data->tracking) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
            data->tracking = TrackMouseEvent(&t) != FALSE;
        }
        const int next = hit_half(lparam);
        if (next != data->hover_half) {
            data->hover_half = next;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        const auto res = DefSubclassProc(hwnd, msg, wparam, lparam);
        return res;
    }
    if (msg == WM_MOUSELEAVE) {
        data->tracking = false;
        data->hover_half = 0;
        data->pressed_half = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    if (msg == WM_LBUTTONDOWN) {
        data->pressed_half = hit_half(lparam);
        const auto res = DefSubclassProc(hwnd, msg, wparam, lparam);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        return res;
    }
    if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED || msg == WM_ENABLE) {
        data->pressed_half = 0;
        const auto res = DefSubclassProc(hwnd, msg, wparam, lparam);
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        return res;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            const auto& ed = *data->editor;
            const auto& th = ed.theme;
            const bool enabled = is_effectively_enabled(hwnd);
            const int w = rc.right;
            const int h = rc.bottom;
            const int mid = h / 2;
            SurfaceCanvas canvas(target, w, h);
            if (canvas.valid()) {
                canvas.clear(ed.card_bg);
                const auto draw_half = [&](int half, RECT box, bool up) {
                    const bool hot = enabled && data->hover_half == half;
                    const bool down = enabled && data->pressed_half == half;
                    COLORREF bg = th.high_contrast ? th.surface
                                : (th.dark ? RGB(50, 50, 50) : RGB(248, 248, 248));
                    COLORREF fg = enabled ? th.text : th.text_muted;
                    if (!enabled) {
                        bg = th.high_contrast ? th.surface : ed.input_bg;
                    } else if (down) {
                        bg = th.selection_bg;
                        if (th.high_contrast) fg = th.selection_text;
                    } else if (hot) {
                        bg = th.high_contrast ? th.selection_bg : th.hover_bg;
                        if (th.high_contrast) fg = th.selection_text;
                    }
                    canvas.fill_rect(box, bg);
                    const float cx = static_cast<float>(box.left + box.right) * 0.5f;
                    const float cy = static_cast<float>(box.top + box.bottom) * 0.5f;
                    const float sz = static_cast<float>(ed.scale(3));
                    const float thick = std::max(1.2f, static_cast<float>(ed.scale(12)) / 10.0f);
                    if (up) {
                        canvas.draw_line(cx - sz, cy + sz * 0.45f, cx, cy - sz * 0.55f, thick, fg);
                        canvas.draw_line(cx, cy - sz * 0.55f, cx + sz, cy + sz * 0.45f, thick, fg);
                    } else {
                        canvas.draw_line(cx - sz, cy - sz * 0.45f, cx, cy + sz * 0.55f, thick, fg);
                        canvas.draw_line(cx, cy + sz * 0.55f, cx + sz, cy - sz * 0.45f, thick, fg);
                    }
                };
                draw_half(1, {0, 0, w, mid}, true);
                draw_half(2, {0, mid, w, h}, false);
                const COLORREF bdr = enabled ? th.border : (th.high_contrast ? th.text_muted : th.separator);
                canvas.fill_rect({0, mid, w, mid + 1}, bdr);
                canvas.stroke_rounded_rect({0, 0, w, h}, static_cast<float>(ed.scale(2)), 1.0f, bdr);
                canvas.present();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

void attach_fluent_button(HWND button, Editor& editor, ButtonKind kind, bool expanded = false) {
    auto* data = new ButtonData{&editor, kind, false, false, expanded};
    if (!SetWindowSubclass(button, fluent_button_proc, button_subclass_id, reinterpret_cast<DWORD_PTR>(data))) {
        delete data;
    }
}

void update_expander_state(HWND button, bool expanded) {
    DWORD_PTR raw = 0;
    if (GetWindowSubclass(button, fluent_button_proc, button_subclass_id, &raw) && raw) {
        reinterpret_cast<ButtonData*>(raw)->expanded = expanded;
        InvalidateRect(button, nullptr, FALSE);
    }
}

void apply_fonts_and_themes(HWND parent, const Editor& editor) {
    EnumChildWindows(parent, [](HWND child, LPARAM param) -> BOOL {
        const auto& ed = *reinterpret_cast<const Editor*>(param);
        const auto role = GetWindowLongPtrW(child, GWLP_USERDATA);
        HFONT font = ed.font_body;
        if (is_static_class(child) && role == static_role_secondary) {
            font = ed.font_sub;
        }
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        if (child == ed.nav_list) {
            InvalidateRect(child, nullptr, TRUE);
            return TRUE;
        }
        if (is_combobox_class(child)) apply_control_theme(child, ed.theme, true);
        else if (is_edit_class(child) || is_listbox_class(child)) apply_control_theme(child, ed.theme, false);
        InvalidateRect(child, nullptr, TRUE);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&editor));
}

HWND make_static(HWND parent, const wchar_t* text, LONG_PTR role = 0, int id = -1) {
    const HWND ctrl = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    SetWindowLongPtrW(ctrl, GWLP_USERDATA, role);
    return ctrl;
}

HWND make_checkbox(HWND parent, const wchar_t* text, int id, Editor& editor) {
    const HWND ctrl = CreateWindowExW(0, L"BUTTON", text,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    attach_fluent_button(ctrl, editor, ButtonKind::Checkbox);
    return ctrl;
}

HWND make_button(HWND parent, const wchar_t* text, int id, Editor& editor, ButtonKind kind = ButtonKind::Secondary) {
    const DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP |
        (kind == ButtonKind::Primary ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON);
    const HWND ctrl = CreateWindowExW(0, L"BUTTON", text, style,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    attach_fluent_button(ctrl, editor, kind);
    return ctrl;
}

HWND make_edit(HWND parent, int id, DWORD extra_style = 0, bool multiline = false) {
    const DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER |
        (multiline ? (ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL) : ES_AUTOHSCROLL) | extra_style;
    return CreateWindowExW(0, L"EDIT", L"", style,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
}

HWND make_spin(HWND parent, int id, HWND buddy, int min_v, int max_v, Editor& editor) {
    const HWND spin = CreateWindowExW(0, UPDOWN_CLASSW, nullptr,
        WS_CHILD | WS_VISIBLE | UDS_SETBUDDYINT | UDS_ARROWKEYS | UDS_NOTHOUSANDS,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    SendMessageW(spin, UDM_SETBUDDY, reinterpret_cast<WPARAM>(buddy), 0);
    SendMessageW(spin, UDM_SETRANGE32, static_cast<WPARAM>(min_v), static_cast<LPARAM>(max_v));
    auto* data = new SpinData{&editor};
    if (!SetWindowSubclass(spin, fluent_spin_proc, spin_subclass_id, reinterpret_cast<DWORD_PTR>(data))) {
        delete data;
    }
    return spin;
}

HWND make_combo(HWND parent, int id, DWORD extra_style = 0) {
    return CreateWindowExW(0, L"COMBOBOX", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | extra_style,
        0, 0, 10, 200, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
}

HWND make_listbox(HWND parent, int id) {
    return CreateWindowExW(0, L"LISTBOX", nullptr,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
}

void fill_list(HWND control, const std::vector<std::wstring>& names, int selected) {
    SendMessageW(control, LB_RESETCONTENT, 0, 0);
    int extent = 0;
    if (const HDC dc = GetDC(control)) {
        const auto previous = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0)));
        for (const auto& name : names) {
            SendMessageW(control, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
            SIZE size{};
            GetTextExtentPoint32W(dc, name.c_str(), static_cast<int>(name.size()), &size);
            extent = (std::max)(extent, static_cast<int>(size.cx) + 20);
        }
        SelectObject(dc, previous);
        ReleaseDC(control, dc);
    } else {
        for (const auto& name : names) {
            SendMessageW(control, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
        }
    }
    SendMessageW(control, LB_SETHORIZONTALEXTENT, extent, 0);
    SendMessageW(control, LB_SETCURSEL, selected, 0);
}

void update_layout(Editor& editor);
void update_enabled(Editor& editor);

void set_banner(Editor& editor, InfoBanner banner, bool announce = false) {
    editor.banner = std::move(banner);
    if (editor.report_edit) {
        SetWindowTextW(editor.report_edit, editor.banner.details.c_str());
    }
    const bool has_details = !editor.banner.details.empty();
    if (!has_details) {
        editor.details_expanded = false;
    } else if (editor.banner.auto_expand) {
        editor.details_expanded = true;
    }
    if (editor.details_toggle) {
        ShowWindow(editor.details_toggle, has_details ? SW_SHOW : SW_HIDE);
        SetWindowTextW(editor.details_toggle, editor.details_expanded ? L"詳細を隠す" : L"詳細を表示");
        update_expander_state(editor.details_toggle, editor.details_expanded);
    }
    if (editor.infobar_provider) {
        editor.infobar_provider->update_text(editor.banner.summary, editor.banner.severity, announce);
    } else if (editor.infobar) {
        SetWindowTextW(editor.infobar, editor.banner.summary.c_str());
    }
    if (editor.infobar) InvalidateRect(editor.infobar, nullptr, FALSE);
    update_layout(editor);
}

bool has_pending_changes(const Editor& editor) {
    return has_unsaved_editor_input(editor.dirty, get_item_text(editor.page(SettingsCategory::Input), IDC_OFF_KEY_NAME));
}

void refresh_preview(Editor& editor) {
    if (editor.preview) InvalidateRect(editor.preview, nullptr, FALSE);
}

void update_enabled(Editor& editor) {
    SetWindowTextW(editor.window, has_pending_changes(editor) ? L"nskkzime 設定（未保存）" : L"nskkzime 設定");
    const bool ready = editor.valid && !editor.work;
    for (std::size_t i = 0; i < editor.pages.size(); ++i) {
        if (!editor.pages[i]) continue;
        // Keep the Diagnostics page container enabled when not busy so the user can
        // inspect settings.ini path and open its folder even after a parse failure.
        const bool enable_page = (i == static_cast<std::size_t>(SettingsCategory::Diagnostics)) ? !editor.work : ready;
        EnableWindow(editor.pages[i], enable_page ? TRUE : FALSE);
    }
    EnableWindow(editor.btn_save, ready ? TRUE : FALSE);
    EnableWindow(editor.btn_check, ready ? TRUE : FALSE);
    EnableWindow(editor.btn_reload, !editor.work ? TRUE : FALSE);
    InvalidateRect(editor.btn_save, nullptr, FALSE);
    InvalidateRect(editor.btn_check, nullptr, FALSE);
    InvalidateRect(editor.btn_reload, nullptr, FALSE);

    const HWND p_appear = editor.page(SettingsCategory::Appearance);
    const HWND p_dict = editor.page(SettingsCategory::Dictionaries);
    const HWND p_input = editor.page(SettingsCategory::Input);
    const HWND p_infer = editor.page(SettingsCategory::Inference);
    const HWND p_diag = editor.page(SettingsCategory::Diagnostics);

    const bool show_mode = is_checked(p_appear, IDC_SHOW_INPUT_MODE);
    set_enabled(p_appear, IDC_COMPLETION_PERIOD, is_checked(p_appear, IDC_DYNAMIC_COMPLETION));
    set_enabled(p_appear, IDC_INPUT_MODE_DURATION, show_mode);
    set_enabled(p_appear, IDC_INPUT_MODE_DURATION_SPIN, show_mode);

    const auto dict_sel = SendDlgItemMessageW(p_dict, IDC_DICTIONARIES, LB_GETCURSEL, 0, 0);
    set_enabled(p_dict, IDC_REMOVE, dict_sel != LB_ERR);
    set_enabled(p_dict, IDC_UP, dict_sel > 0);
    set_enabled(p_dict, IDC_DOWN,
        dict_sel != LB_ERR && static_cast<std::size_t>(dict_sel + 1) < editor.dictionaries.size());
    set_enabled(p_dict, IDC_ADD, editor.dictionaries.size() < 32);
    set_enabled(p_dict, IDC_DOWNLOAD_DICTIONARY, editor.dictionaries.size() < 32 ||
        find_dictionary_path(editor.dictionaries, downloaded_asset_path(DownloadAsset::Dictionary,
            editor.file.parent_path())) != editor.dictionaries.end());

    const bool azik = SendDlgItemMessageW(p_input, IDC_INPUT_METHOD, CB_GETCURSEL, 0, 0) == 1;
    set_enabled(p_input, IDC_AZIK_KEYBOARD, azik);
    set_enabled(p_input, IDC_AZIK_KANA_KEY, azik);
    set_enabled(p_input, IDC_AZIK_INITIAL_SHIFT, azik);
    const bool custom_romaji = is_checked(p_input, IDC_CUSTOM_ROMAJI);
    set_enabled(p_input, IDC_ROMAJI_PATH, custom_romaji);
    set_enabled(p_input, IDC_ROMAJI_BROWSE, custom_romaji);

    const auto off_sel = SendDlgItemMessageW(p_input, IDC_OFF_KEY_EXCLUSIONS, LB_GETCURSEL, 0, 0);
    set_enabled(p_input, IDC_OFF_KEY_REMOVE, off_sel != LB_ERR);
    set_enabled(p_input, IDC_OFF_KEY_ADD,
        !get_item_text(p_input, IDC_OFF_KEY_NAME).empty() && editor.off_key_exclusions.size() < 32);
    set_enabled(p_input, IDC_OFF_KEY_BROWSE, editor.off_key_exclusions.size() < 32);

    const bool zenz_on = is_checked(p_infer, IDC_ZENZ);
    for (const int id : {IDC_MODEL, IDC_MODEL_BROWSE, IDC_RERANK, IDC_RERANK_LEARN, IDC_LEARN_GENERATED}) {
        set_enabled(p_infer, id, zenz_on);
    }

    const bool tsf_on = ready && is_checked(p_diag, IDC_TSF_LOG);
    set_enabled(p_diag, IDC_TSF_LOG, ready);
    set_enabled(p_diag, IDC_TSF_LOG_DIRECTORY, tsf_on);
    set_enabled(p_diag, IDC_TSF_LOG_BROWSE, tsf_on);
    const bool log_on = ready && is_checked(p_diag, IDC_INPUT_LOG);
    set_enabled(p_diag, IDC_INPUT_LOG, ready);
    set_enabled(p_diag, IDC_LOG_DIRECTORY, log_on);
    set_enabled(p_diag, IDC_LOG_BROWSE, log_on);
    set_enabled(p_diag, IDC_FILE_PATH, !editor.work);
    set_enabled(p_diag, IDC_OPEN_CONFIG_FOLDER, !editor.work);

    refresh_preview(editor);
}

void refresh_dictionary_list(Editor& editor, int selected = -1) {
    std::vector<std::wstring> names;
    names.reserve(editor.dictionaries.size());
    for (const auto& path : editor.dictionaries) names.push_back(path.native());
    fill_list(GetDlgItem(editor.page(SettingsCategory::Dictionaries), IDC_DICTIONARIES), names, selected);
    update_enabled(editor);
}

void refresh_off_key_list(Editor& editor, int selected = -1) {
    fill_list(GetDlgItem(editor.page(SettingsCategory::Input), IDC_OFF_KEY_EXCLUSIONS), editor.off_key_exclusions, selected);
    update_enabled(editor);
}

int CALLBACK add_ui_font(const LOGFONTW* font, const TEXTMETRICW*, DWORD, LPARAM target) {
    const auto combo = reinterpret_cast<HWND>(target);
    if (!font->lfFaceName[0] || font->lfFaceName[0] == L'@') return 1;
    const auto name = reinterpret_cast<LPARAM>(font->lfFaceName);
    if (SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), name) == CB_ERR) {
        return SendMessageW(combo, CB_ADDSTRING, 0, name) >= 0;
    }
    return 1;
}

void select_ui_font(HWND page, const std::wstring& font) {
    const HWND combo = GetDlgItem(page, IDC_UI_FONT);
    const auto name = reinterpret_cast<LPARAM>(font.c_str());
    auto index = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), name);
    // Preserve a saved font even when it is no longer installed on this PC.
    if (index == CB_ERR) index = SendMessageW(combo, CB_ADDSTRING, 0, name);
    if (index < 0 || SendMessageW(combo, CB_SETCURSEL, index, 0) == CB_ERR) {
        throw std::runtime_error("cannot select UI font");
    }
}

void set_spin_number(HWND page, int edit_id, int spin_id, unsigned int value) {
    set_item_text(page, edit_id, std::to_wstring(value));
    if (const HWND spin = GetDlgItem(page, spin_id)) {
        SendMessageW(spin, UDM_SETPOS32, 0, static_cast<LPARAM>(value));
    }
}

void reload(Editor& editor) {
    editor.valid = false;
    editor.loading = true;
    set_item_text(editor.page(SettingsCategory::Diagnostics), IDC_FILE_PATH, editor.file.native());
    try {
        auto loaded = open_settings_document(editor.file);
        editor.document = std::move(loaded);
        const auto& settings = editor.document.settings;

        const HWND p_appear = editor.page(SettingsCategory::Appearance);
        const HWND p_dict = editor.page(SettingsCategory::Dictionaries);
        const HWND p_input = editor.page(SettingsCategory::Input);
        const HWND p_infer = editor.page(SettingsCategory::Inference);
        const HWND p_diag = editor.page(SettingsCategory::Diagnostics);

        set_spin_number(p_appear, IDC_CANDIDATE_SHOW_AFTER, IDC_CANDIDATE_SHOW_AFTER_SPIN, settings.candidates.show_after);
        SendDlgItemMessageW(p_appear, IDC_CANDIDATE_KEYS, CB_SETCURSEL,
            settings.candidates.keys == CandidateKeys::Asdfjkl ? 1 : 0, 0);
        select_ui_font(p_appear, settings.ui.font);
        set_checked(p_appear, IDC_SHOW_INPUT_MODE, settings.ui.show_input_mode);
        set_checked(p_appear, IDC_DYNAMIC_COMPLETION, settings.ui.dynamic_completion);
        set_checked(p_appear, IDC_COMPLETION_PERIOD, settings.ui.completion_period);
        set_spin_number(p_appear, IDC_INPUT_MODE_DURATION, IDC_INPUT_MODE_DURATION_SPIN, settings.ui.input_mode_duration_ms);

        editor.dictionaries = settings.dictionaries;
        refresh_dictionary_list(editor);
        set_checked(p_dict, IDC_LEARNING, settings.learning);

        SendDlgItemMessageW(p_input, IDC_INPUT_METHOD, CB_SETCURSEL,
            settings.input_method == InputMethod::Azik ? 1 : 0, 0);
        SendDlgItemMessageW(p_input, IDC_AZIK_KEYBOARD, CB_SETCURSEL,
            settings.azik_keyboard == AzikKeyboard::Us101 ? 1 : 0, 0);
        SendDlgItemMessageW(p_input, IDC_AZIK_KANA_KEY, CB_SETCURSEL,
            settings.azik_options.apostrophe_kana_key ? 1 : 0, 0);
        set_checked(p_input, IDC_AZIK_INITIAL_SHIFT, settings.azik_options.correct_initial_shift);
        set_checked(p_input, IDC_CUSTOM_ROMAJI, !settings.romaji_rules.empty());
        set_item_text(p_input, IDC_ROMAJI_PATH, settings.romaji_rules.native());
        set_checked(p_input, IDC_STARTUP_IME_OFF, settings.startup_ime_off);
        SendDlgItemMessageW(p_input, IDC_INPUT_SCOPE_POLICY, CB_SETCURSEL,
            static_cast<WPARAM>(settings.input_scope_policy), 0);
        editor.off_key_exclusions = settings.off_key_exclusions;
        set_item_text(p_input, IDC_OFF_KEY_NAME, L"");
        refresh_off_key_list(editor);

        const auto& zenz = settings.zenz;
        set_checked(p_infer, IDC_ZENZ, zenz.enabled);
        set_item_text(p_infer, IDC_MODEL, zenz.model.native());
        set_checked(p_infer, IDC_RERANK, zenz.policy.rerank);
        set_checked(p_infer, IDC_RERANK_LEARN, zenz.policy.rerank_learn);
        set_checked(p_infer, IDC_LEARN_GENERATED, zenz.policy.learn_fallback);
        set_spin_number(p_infer, IDC_THREADS, IDC_THREADS_SPIN, zenz.threads);
        set_spin_number(p_infer, IDC_TIMEOUT, IDC_TIMEOUT_SPIN, zenz.timeout_ms);
        set_spin_number(p_infer, IDC_IDLE_SECONDS, IDC_IDLE_SECONDS_SPIN, zenz.idle_seconds);
        set_spin_number(p_infer, IDC_MIN_LENGTH, IDC_MIN_LENGTH_SPIN, zenz.policy.long_min_length);
        set_spin_number(p_infer, IDC_RERANK_LIMIT, IDC_RERANK_LIMIT_SPIN, zenz.policy.rerank_limit);
        set_spin_number(p_infer, IDC_SCORE_TIMEOUT, IDC_SCORE_TIMEOUT_SPIN, zenz.policy.score_timeout_ms);
        set_spin_number(p_infer, IDC_RERANK_WAIT, IDC_RERANK_WAIT_SPIN, zenz.policy.rerank_wait_ms);
        set_item_text(p_infer, IDC_PROMOTE_THRESHOLD, std::to_wstring(zenz.policy.promote_threshold));
        set_item_text(p_infer, IDC_MAX_GAP, std::to_wstring(zenz.policy.max_score_gap));

        set_item_text(p_diag, IDC_FILE_PATH, editor.file.native());
        set_checked(p_diag, IDC_TSF_LOG, settings.tsf_log.enabled);
        set_item_text(p_diag, IDC_TSF_LOG_DIRECTORY, settings.tsf_log.directory.native());
        set_checked(p_diag, IDC_INPUT_LOG, zenz.log_input);
        set_item_text(p_diag, IDC_LOG_DIRECTORY, zenz.log_directory.native());

        editor.valid = true;
        editor.dirty = false;
        if (editor.document.original) {
            set_banner(editor, make_info_banner(InfoSeverity::Info,
                L"設定を読み込みました。保存後、IME を使うアプリを再起動すると反映されます。"));
        } else {
            set_banner(editor, make_info_banner(InfoSeverity::Warning,
                L"まだ設定は保存されていません。辞書を追加して保存してください（空のまま保存するとかな入力のみ）。"));
        }
    } catch (const std::exception& error) {
        const std::wstring details =
            L"設定を読み込めません。元ファイルは変更しません。ファイルを修正して「再読込」を押してください。\r\n" +
            wide_message(error.what());
        set_banner(editor, make_info_banner(InfoSeverity::Error, L"設定を読み込めません（詳細を確認してください）", details, true), true);
    }
    editor.loading = false;
    update_enabled(editor);
}

AppSettings build_draft(Editor& editor) {
    const HWND p_appear = editor.page(SettingsCategory::Appearance);
    const HWND p_dict = editor.page(SettingsCategory::Dictionaries);
    const HWND p_input = editor.page(SettingsCategory::Input);
    const HWND p_infer = editor.page(SettingsCategory::Inference);
    const HWND p_diag = editor.page(SettingsCategory::Diagnostics);

    auto result = editor.document.settings;
    result.dictionaries = editor.dictionaries;
    if (!get_item_text(p_input, IDC_OFF_KEY_NAME).empty()) {
        throw std::invalid_argument("実行ファイル名を「追加」で除外一覧へ追加してください。");
    }
    result.off_key_exclusions = editor.off_key_exclusions;
    result.learning = is_checked(p_dict, IDC_LEARNING);
    result.startup_ime_off = is_checked(p_input, IDC_STARTUP_IME_OFF);
    const auto scope = SendDlgItemMessageW(p_input, IDC_INPUT_SCOPE_POLICY, CB_GETCURSEL, 0, 0);
    if (scope < 0 || scope > static_cast<LRESULT>(InputScopePolicy::AllowEFail))
        throw std::invalid_argument("入力属性を取得できない場合の動作を選んでください。");
    result.input_scope_policy = static_cast<InputScopePolicy>(scope);

    result.candidates.show_after = parse_setting_number<unsigned>(
        get_item_text(p_appear, IDC_CANDIDATE_SHOW_AFTER), L"候補一覧のSpace回数", 1, 99);
    const auto keys = SendDlgItemMessageW(p_appear, IDC_CANDIDATE_KEYS, CB_GETCURSEL, 0, 0);
    if (keys != 0 && keys != 1) throw std::invalid_argument("候補一覧の選択キーを選んでください。");
    result.candidates.keys = keys == 1 ? CandidateKeys::Asdfjkl : CandidateKeys::Numbers;
    result.ui.font = get_item_text(p_appear, IDC_UI_FONT);
    result.ui.show_input_mode = is_checked(p_appear, IDC_SHOW_INPUT_MODE);
    result.ui.dynamic_completion = is_checked(p_appear, IDC_DYNAMIC_COMPLETION);
    result.ui.completion_period = is_checked(p_appear, IDC_COMPLETION_PERIOD);
    result.ui.input_mode_duration_ms = parse_setting_number<unsigned>(
        get_item_text(p_appear, IDC_INPUT_MODE_DURATION), L"入力モードの表示時間", 1, 60000);
    validate_ui_settings(result.ui);

    result.romaji_rules = is_checked(p_input, IDC_CUSTOM_ROMAJI) ? get_item_text(p_input, IDC_ROMAJI_PATH) : L"";
    const auto method = SendDlgItemMessageW(p_input, IDC_INPUT_METHOD, CB_GETCURSEL, 0, 0);
    const auto keyboard = SendDlgItemMessageW(p_input, IDC_AZIK_KEYBOARD, CB_GETCURSEL, 0, 0);
    const auto kana_key = SendDlgItemMessageW(p_input, IDC_AZIK_KANA_KEY, CB_GETCURSEL, 0, 0);
    if ((method != 0 && method != 1) || (keyboard != 0 && keyboard != 1) || (kana_key != 0 && kana_key != 1)) {
        throw std::invalid_argument("入力方式、AZIKの配列とカナ変換キーを選んでください。");
    }
    result.input_method = method == 1 ? InputMethod::Azik : InputMethod::Skk;
    result.azik_keyboard = keyboard == 1 ? AzikKeyboard::Us101 : AzikKeyboard::Jp106;
    result.azik_options.apostrophe_kana_key = kana_key == 1;
    result.azik_options.correct_initial_shift = is_checked(p_input, IDC_AZIK_INITIAL_SHIFT);
    if (is_checked(p_input, IDC_CUSTOM_ROMAJI) && result.romaji_rules.empty()) {
        throw std::invalid_argument("ローマ字ルールのファイルを指定してください。");
    }

    auto& zenz = result.zenz;
    zenz.enabled = is_checked(p_infer, IDC_ZENZ);
    zenz.model = get_item_text(p_infer, IDC_MODEL);
    zenz.server.clear(); // Always the bundled server; an override is development-only (settings file).
    zenz.policy.rerank = is_checked(p_infer, IDC_RERANK);
    zenz.policy.rerank_learn = is_checked(p_infer, IDC_RERANK_LEARN);
    zenz.policy.learn_fallback = is_checked(p_infer, IDC_LEARN_GENERATED);

    zenz.threads = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_THREADS), L"スレッド数", 1, 64);
    zenz.timeout_ms = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_TIMEOUT), L"生成の期限", 1, 10000);
    zenz.idle_seconds = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_IDLE_SECONDS), L"サーバーの待機秒数", 1, 86400);
    zenz.policy.long_min_length = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_MIN_LENGTH), L"文字数", 0, 1024);
    zenz.policy.rerank_limit = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_RERANK_LIMIT), L"候補数", 2, 64);
    zenz.policy.score_timeout_ms = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_SCORE_TIMEOUT), L"採点の期限", 1, 10000);
    zenz.policy.rerank_wait_ms = parse_setting_number<unsigned>(get_item_text(p_infer, IDC_RERANK_WAIT), L"採点の待ち時間", 0, 1000);
    zenz.policy.promote_threshold = parse_setting_number<float>(get_item_text(p_infer, IDC_PROMOTE_THRESHOLD), L"必要なスコア差", 0, 100);
    zenz.policy.max_score_gap = parse_setting_number<float>(get_item_text(p_infer, IDC_MAX_GAP), L"スコア差の上限", 0, 100);

    zenz.log_input = is_checked(p_diag, IDC_INPUT_LOG);
    zenz.log_directory = get_item_text(p_diag, IDC_LOG_DIRECTORY);
    result.tsf_log.enabled = is_checked(p_diag, IDC_TSF_LOG);
    result.tsf_log.directory = get_item_text(p_diag, IDC_TSF_LOG_DIRECTORY);
    return result;
}

void start_validation(Editor& editor, bool save) {
    if (!editor.valid || editor.work) return;
    auto work = std::make_shared<Work>();
    work->draft = build_draft(editor);
    work->save = save;
    if (!SetTimer(editor.window, validation_timer_id, 75, nullptr)) {
        throw std::runtime_error("cannot start validation timer");
    }
    try {
        std::thread([work] {
            try {
                work->check = check_settings_draft(work->draft);
            } catch (...) {
                work->check.valid = false;
            }
            work->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        KillTimer(editor.window, validation_timer_id);
        throw;
    }
    editor.work = std::move(work);
    update_enabled(editor);
    set_banner(editor, make_info_banner(InfoSeverity::Warning,
        save ? L"保存する前に辞書と設定を検査しています…" : L"辞書と設定を検査しています…（保存はしません）"));
}

void finish_validation(Editor& editor) {
    // MessageBox runs a nested message loop. Do not save behind the discard prompt.
    if (editor.confirming_close || !editor.work || !editor.work->done.load(std::memory_order_acquire)) return;
    KillTimer(editor.window, validation_timer_id);
    auto work = std::move(editor.work);
    update_enabled(editor);
    if (work->check.report.empty()) {
        work->check.report = L"検査を完了できませんでした。設定は保存していません。";
    }
    if (work->save && work->check.valid) {
        try {
            save_settings_document(editor.document, work->draft);
            editor.dirty = false;
            set_banner(editor, make_check_result_banner(true, true, work->check.has_warnings, work->check.report), true);
        } catch (const std::exception& error) {
            const std::wstring details = L"保存できませんでした。編集内容は残っています。\r\n" +
                wide_message(error.what()) + L"\r\n\r\n" + work->check.report;
            set_banner(editor, make_info_banner(InfoSeverity::Error, L"設定を保存できませんでした。", details, true), true);
        }
    } else {
        set_banner(editor, make_check_result_banner(false, work->check.valid, work->check.has_warnings, work->check.report), true);
    }
    update_enabled(editor);
}

std::vector<std::filesystem::path> choose_paths(HWND window, bool multiple, const COMDLG_FILTERSPEC* filters, UINT count,
    bool folder = false) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        throw std::runtime_error("cannot open file picker");
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT |
        (multiple ? FOS_ALLOWMULTISELECT : 0) | (folder ? FOS_PICKFOLDERS : 0));
    if (!folder) dialog->SetFileTypes(count, filters);
    const auto shown = dialog->Show(window);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    if (FAILED(shown)) throw std::runtime_error("file picker failed");
    ComPtr<IShellItemArray> items;
    if (FAILED(dialog->GetResults(&items))) throw std::runtime_error("cannot read selected files");
    DWORD size = 0;
    items->GetCount(&size);
    if (size > 32) throw std::invalid_argument("一度に指定できるファイルは32個までです。");
    std::vector<std::filesystem::path> paths;
    for (DWORD i = 0; i < size; ++i) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (FAILED(items->GetItemAt(i, &item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            throw std::runtime_error("cannot read selected path");
        }
        try {
            paths.emplace_back(path);
        } catch (...) {
            CoTaskMemFree(path);
            throw;
        }
        CoTaskMemFree(path);
    }
    return paths;
}

void mark_dirty(Editor& editor) {
    if (!editor.dirty || editor.banner.severity == InfoSeverity::Success) {
        editor.dirty = true;
        set_banner(editor, make_info_banner(InfoSeverity::Warning,
            L"未保存の変更があります。「保存」を押して確定してください。", editor.banner.details, false));
    }
    update_enabled(editor);
}

void add_dictionaries(Editor& editor, const std::vector<std::filesystem::path>& incoming) {
    auto merged = merge_dictionary_paths(editor.dictionaries, incoming);
    editor.dictionaries = std::move(merged.paths);
    refresh_dictionary_list(editor, merged.selected);
    if (merged.added > 0) {
        editor.dirty = true;
        set_banner(editor, make_info_banner(InfoSeverity::Warning,
            std::to_wstring(merged.added) + L" 件の辞書を追加しました。「保存」を押して反映してください。"), true);
        update_enabled(editor);
    }
}

void add_off_keys(Editor& editor, const std::vector<std::wstring>& names) {
    auto merged = merge_off_key_exclusions(editor.off_key_exclusions, names);
    editor.off_key_exclusions = std::move(merged.names);
    set_item_text(editor.page(SettingsCategory::Input), IDC_OFF_KEY_NAME, L"");
    refresh_off_key_list(editor, merged.selected);
    if (merged.changed) mark_dirty(editor);
}

void download_to_editor(Editor& editor, DownloadAsset asset) {
    const auto path = show_asset_download(editor.window, asset, editor.file.parent_path());
    if (!path) {
        set_banner(editor, make_info_banner(InfoSeverity::Info, L"ダウンロードをキャンセルしました。"), true);
        return;
    }
    if (asset == DownloadAsset::Dictionary) {
        add_dictionaries(editor, {*path});
    } else {
        const HWND page = editor.page(SettingsCategory::Inference);
        if (get_item_text(page, IDC_MODEL) != path->native()) {
            set_item_text(page, IDC_MODEL, path->native());
            mark_dirty(editor);
        }
    }
    set_banner(editor, make_info_banner(InfoSeverity::Success,
        editor.dirty ? L"取得しました。「保存」を押して設定を反映してください。" : L"取得しました。このファイルは設定済みです。",
        path->native()), true);
}

void browse(Editor& editor, int id) {
    const COMDLG_FILTERSPEC all[] = {{L"すべてのファイル", L"*.*"}};
    const COMDLG_FILTERSPEC model[] = {{L"GGUFモデル", L"*.gguf"}, {L"すべてのファイル", L"*.*"}};
    const COMDLG_FILTERSPEC executable[] = {{L"実行ファイル", L"*.exe"}};
    const auto paths = choose_paths(editor.window, id == IDC_ADD || id == IDC_OFF_KEY_BROWSE,
        id == IDC_MODEL_BROWSE ? model : id == IDC_OFF_KEY_BROWSE ? executable : all,
        id == IDC_MODEL_BROWSE ? 2 : 1, id == IDC_LOG_BROWSE || id == IDC_TSF_LOG_BROWSE);
    if (paths.empty()) return;
    if (id == IDC_OFF_KEY_BROWSE) {
        std::vector<std::wstring> names;
        for (const auto& path : paths) names.push_back(path.filename().native());
        add_off_keys(editor, names);
        return;
    }
    if (id == IDC_ADD) {
        add_dictionaries(editor, paths);
        return;
    }
    if (id == IDC_ROMAJI_BROWSE) set_item_text(editor.page(SettingsCategory::Input), IDC_ROMAJI_PATH, paths[0].native());
    else if (id == IDC_LOG_BROWSE) set_item_text(editor.page(SettingsCategory::Diagnostics), IDC_LOG_DIRECTORY, paths[0].native());
    else if (id == IDC_TSF_LOG_BROWSE) set_item_text(editor.page(SettingsCategory::Diagnostics), IDC_TSF_LOG_DIRECTORY, paths[0].native());
    else set_item_text(editor.page(SettingsCategory::Inference), IDC_MODEL, paths[0].native());
    mark_dirty(editor);
}

void reorder_dictionary(Editor& editor, int id) {
    const HWND list = GetDlgItem(editor.page(SettingsCategory::Dictionaries), IDC_DICTIONARIES);
    const auto selected = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR || static_cast<std::size_t>(selected) >= editor.dictionaries.size()) return;
    auto next = static_cast<int>(selected);
    if (id == IDC_REMOVE) {
        editor.dictionaries.erase(editor.dictionaries.begin() + next);
        next = (std::min)(next, static_cast<int>(editor.dictionaries.size()) - 1);
    } else {
        const auto target = next + (id == IDC_UP ? -1 : 1);
        if (target < 0 || static_cast<std::size_t>(target) >= editor.dictionaries.size()) return;
        std::swap(editor.dictionaries[static_cast<std::size_t>(next)], editor.dictionaries[static_cast<std::size_t>(target)]);
        next = target;
    }
    refresh_dictionary_list(editor, next);
    mark_dirty(editor);
}

void remove_off_key(Editor& editor) {
    const HWND list = GetDlgItem(editor.page(SettingsCategory::Input), IDC_OFF_KEY_EXCLUSIONS);
    const auto selected = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR || static_cast<std::size_t>(selected) >= editor.off_key_exclusions.size()) return;
    editor.off_key_exclusions.erase(editor.off_key_exclusions.begin() + selected);
    refresh_off_key_list(editor, (std::min)(static_cast<int>(selected), static_cast<int>(editor.off_key_exclusions.size()) - 1));
    mark_dirty(editor);
}

void open_dictionary_gui(Editor& editor) {
    const auto commands = tool_commands(editor.file, learning_file_path(editor.file));
    const DWORD error = launch_tool_process(commands[1]);
    if (error != ERROR_SUCCESS) {
        set_banner(editor, make_info_banner(InfoSeverity::Error,
            L"学習辞書の管理画面を起動できませんでした（Windows エラー " + std::to_wstring(error) + L"）。",
            L"nskkzime_dictionary_gui.exe が同じフォルダーにあるか確認してください。", true), true);
    }
}

void open_config_folder(Editor& editor) {
    const auto folder = editor.file.parent_path();
    std::error_code ec;
    if (folder.empty() || !std::filesystem::is_directory(folder, ec)) {
        set_banner(editor, make_info_banner(InfoSeverity::Warning,
            L"設定フォルダーがまだ作成されていません。設定を保存すると作成されます。"), true);
        return;
    }
    const auto launched = reinterpret_cast<INT_PTR>(
        ShellExecuteW(editor.window, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (launched <= 32) {
        set_banner(editor, make_info_banner(InfoSeverity::Error, L"設定フォルダーを開けませんでした。"), true);
    }
}

void handle_drop_files(Editor& editor, HDROP drop) {
    struct DropGuard { HDROP h; ~DropGuard() { DragFinish(h); } } guard{drop};
    if (!editor.valid || editor.work) return;
    const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
    std::vector<std::filesystem::path> files;
    std::size_t skipped_dirs = 0;
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (!len) continue;
        std::wstring path(len + 1, L'\0');
        if (DragQueryFileW(drop, i, path.data(), len + 1)) {
            path.resize(len);
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec)) files.emplace_back(std::move(path));
            else ++skipped_dirs;
        }
    }
    if (files.empty()) {
        if (skipped_dirs > 0) {
            set_banner(editor, make_info_banner(InfoSeverity::Warning,
                L"フォルダーは追加できません。SKK 辞書ファイルをドロップしてください。"));
        }
        return;
    }
    add_dictionaries(editor, files);
}

void select_category(Editor& editor, SettingsCategory category) {
    if (editor.active_category == category) return;
    editor.active_category = category;
    editor.wheel_remainder = 0;
    if (editor.nav_list) {
        const auto target = static_cast<LRESULT>(category);
        if (SendMessageW(editor.nav_list, LB_GETCURSEL, 0, 0) != target) {
            SendMessageW(editor.nav_list, LB_SETCURSEL, static_cast<WPARAM>(target), 0);
        }
    }
    for (std::size_t i = 0; i < editor.pages.size(); ++i) {
        ShowWindow(editor.pages[i], i == static_cast<std::size_t>(category) ? SW_SHOW : SW_HIDE);
    }
    if (editor.nav_list) InvalidateRect(editor.nav_list, nullptr, FALSE);
    update_layout(editor);
}

// ============================================================================
// Page creation & responsive layout
// ============================================================================

void create_pages(Editor& editor) {
    auto& handles = editor.handles;
    const auto make_page = [&](SettingsCategory cat) {
        const HWND p = CreateWindowExW(WS_EX_CONTROLPARENT, page_window_class, nullptr,
            WS_CHILD | WS_CLIPCHILDREN | (cat == editor.active_category ? WS_VISIBLE : 0),
            0, 0, 100, 100, editor.viewport, nullptr, editor.instance, &editor);
        editor.pages[static_cast<std::size_t>(cat)] = p;
        return p;
    };

    // Page 0: Appearance
    {
        const HWND p = make_page(SettingsCategory::Appearance);
        editor.preview = CreateWindowExW(0, preview_window_class, nullptr, WS_CHILD | WS_VISIBLE,
            0, 0, 100, 100, p, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREVIEW)), editor.instance, &editor);

        handles.lbl_show_after = make_static(p, L"候補一覧を表示するまでの Space 回数（1〜99）(&N)");
        const HWND ed_after = make_edit(p, IDC_CANDIDATE_SHOW_AFTER, ES_NUMBER | ES_RIGHT);
        make_spin(p, IDC_CANDIDATE_SHOW_AFTER_SPIN, ed_after, 1, 99, editor);
        handles.lbl_show_after_unit = make_static(p, L"回目", static_role_secondary);
        handles.lbl_show_after_desc = make_static(p,
            L"変換開始を 1 回目として数えます（送り仮名の自動変換を含む）。1 で最初から一覧を表示します。",
            static_role_secondary);

        handles.lbl_cand_keys = make_static(p, L"一覧の選択キー(&K)");
        const HWND cb_keys = make_combo(p, IDC_CANDIDATE_KEYS);
        SendMessageW(cb_keys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1–7"));
        SendMessageW(cb_keys, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"ASDFJKL"));
        handles.lbl_cand_keys_desc = make_static(p,
            L"ASDFJKL は Shift なしで選択。Space/x: 次/前、Enter: 確定、PgDn/PgUp: 7件移動。",
            static_role_secondary);

        make_checkbox(p, L"読みの入力中に補完候補を表示する(&C)", IDC_DYNAMIC_COMPLETION, editor);
        make_checkbox(p, L"ピリオド（.）でも補完候補を確定する(&P)", IDC_COMPLETION_PERIOD, editor);
        handles.lbl_completion_desc = make_static(p,
            L"学習が有効なとき、ユーザー辞書と最近のカタカナ語から補完します。\n"
            L"Tab で次へ、Shift+Tab で前へ、Ctrl+N で確定します。", static_role_secondary);

        handles.lbl_font = make_static(p, L"入力 UI 共通フォント(&F)");
        const HWND cb_font = make_combo(p, IDC_UI_FONT, CBS_SORT);
        if (const HDC dc = GetDC(editor.window)) {
            LOGFONTW lf{};
            lf.lfCharSet = DEFAULT_CHARSET;
            EnumFontFamiliesExW(dc, &lf, add_ui_font, reinterpret_cast<LPARAM>(cb_font), 0);
            ReleaseDC(editor.window, dc);
        }
        select_ui_font(p, default_ui_font);
        SendMessageW(cb_font, CB_SETMINVISIBLE, 12, 0);

        make_checkbox(p, L"キャレット付近に入力モードを表示する(&M)", IDC_SHOW_INPUT_MODE, editor);
        handles.lbl_duration = make_static(p, L"表示時間（1〜60000）(&T)");
        const HWND ed_dur = make_edit(p, IDC_INPUT_MODE_DURATION, ES_NUMBER | ES_RIGHT);
        make_spin(p, IDC_INPUT_MODE_DURATION_SPIN, ed_dur, 1, 60000, editor);
        handles.lbl_duration_unit = make_static(p, L"ms", static_role_secondary);
        handles.lbl_mode_desc = make_static(p,
            L"次の打鍵で消えます。単語登録中は登録カードのヘッダーに常時表示します。", static_role_secondary);
    }

    // Page 1: Dictionaries
    {
        const HWND p = make_page(SettingsCategory::Dictionaries);
        DragAcceptFiles(p, TRUE);
        handles.lbl_dict_desc = make_static(p,
            L"読み取り専用の SKK 辞書（最大 32 個）。上にある辞書を優先します。ファイルをここへドラッグ＆ドロップしても追加できます。",
            static_role_secondary);
        const HWND lb = make_listbox(p, IDC_DICTIONARIES);
        DragAcceptFiles(lb, TRUE);
        SetWindowSubclass(lb, drop_forward_proc, drop_subclass_id, reinterpret_cast<DWORD_PTR>(editor.window));
        make_button(p, L"追加(&A)…", IDC_ADD, editor);
        make_button(p, L"外す(&D)", IDC_REMOVE, editor);
        make_button(p, L"上へ(&U)", IDC_UP, editor);
        make_button(p, L"下へ(&N)", IDC_DOWN, editor);
        make_button(p, L"標準辞書をダウンロード", IDC_DOWNLOAD_DICTIONARY, editor);

        make_checkbox(p, L"確定した候補・登録した語を学習する(&L)", IDC_LEARNING, editor);
        handles.lbl_learn_desc = make_static(p,
            L"元の辞書ファイル自体は変更しません。学習した語は別のユーザー辞書に保存します。辞書が 0 個で推論もオフの場合はかな入力のみになります。",
            static_role_secondary);
        make_button(p, L"学習辞書の管理を開く…", IDC_OPEN_DICT_GUI, editor);
    }

    // Page 2: Input & Keys
    {
        const HWND p = make_page(SettingsCategory::Input);
        handles.lbl_method = make_static(p, L"入力方式(&M)");
        const HWND cb_method = make_combo(p, IDC_INPUT_METHOD);
        SendMessageW(cb_method, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"SKK標準"));
        SendMessageW(cb_method, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AZIK（DDSKK方式）"));

        handles.lbl_azik = make_static(p, L"AZIK の配列(&K)");
        const HWND cb_azik = make_combo(p, IDC_AZIK_KEYBOARD);
        SendMessageW(cb_azik, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"日本語JIS（106/109）"));
        SendMessageW(cb_azik, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"英語US（101/104）"));

        handles.lbl_azik_kana_key = make_static(p, L"カナ変換キー(&T)");
        const HWND cb_kana_key = make_combo(p, IDC_AZIK_KANA_KEY);
        SendMessageW(cb_kana_key, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"配列標準（JIS は @、US は [）"));
        SendMessageW(cb_kana_key, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"'（アポストロフィ）"));
        make_checkbox(p, L"読み・送り仮名の先頭で KA・KE・WA を「か・け・わ」にする(&S)", IDC_AZIK_INITIAL_SHIFT, editor);

        make_checkbox(p, L"独自のローマ字ルールを使う(&C)", IDC_CUSTOM_ROMAJI, editor);
        handles.lbl_romaji_file = make_static(p, L"ルールファイル（UTF-8 TSV）(&F)");
        make_edit(p, IDC_ROMAJI_PATH);
        set_cue(p, IDC_ROMAJI_PATH, L"例: C:\\path\\to\\romaji.tsv");
        make_button(p, L"参照(&B)…", IDC_ROMAJI_BROWSE, editor);
        handles.lbl_romaji_desc = make_static(p,
            L"独自ルールは選んだ入力方式への追加・上書きです。読み込めないルールは保存しません。", static_role_secondary);

        handles.lbl_scope = make_static(p, L"入力属性を取得できない場合の動作(&U)");
        const HWND cb_scope = make_combo(p, IDC_INPUT_SCOPE_POLICY);
        for (const auto label : {L"標準（既定）", L"属性非対応の欄でも周辺本文を zenz に渡す",
                                 L"周辺本文を zenz に渡し、E_FAIL の欄を通常扱いにする"})
            SendMessageW(cb_scope, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
        handles.lbl_scope_desc = make_static(p,
            L"Word や Outlook などで GetValue が E_FAIL を返すと、標準では学習や候補一覧を制限します。\n"
            L"通常扱いにすると、すべてのアプリでこのエラーが出た欄も学習・推論・入力ログの対象になります。"
            L"各機能のオン／オフは変わりません。パスワード・private・PIN と判明した欄は引き続き保護します。",
            static_role_secondary);

        make_checkbox(p, L"アプリ起動時に IME をオフにする(&I)", IDC_STARTUP_IME_OFF, editor);
        handles.lbl_startup_desc = make_static(p,
            L"起動後は半角／全角キーまたは IME ON キーで IME をオンにできます。", static_role_secondary);

        handles.lbl_off_desc = make_static(p, L"IME オフ中の Ctrl+J・Ctrl+Q を処理しないアプリ（最大 32 個）");
        make_listbox(p, IDC_OFF_KEY_EXCLUSIONS);
        make_button(p, L"外す(&R)", IDC_OFF_KEY_REMOVE, editor);
        make_button(p, L"参照(&P)…", IDC_OFF_KEY_BROWSE, editor);
        handles.lbl_off_name = make_static(p, L"実行ファイル名(&E)");
        const HWND ed_name = make_edit(p, IDC_OFF_KEY_NAME);
        SendMessageW(ed_name, EM_SETLIMITTEXT, 32767, 0);
        set_cue(p, IDC_OFF_KEY_NAME, L"例: Code.exe（Enter で追加）");
        make_button(p, L"追加(&A)", IDC_OFF_KEY_ADD, editor);
        handles.lbl_off_note = make_static(p,
            L".exe 名の完全一致（大文字小文字を区別なし）。対象アプリの再起動後に反映されます。", static_role_secondary);
    }

    // Page 3: AI Inference (zenz)
    {
        const HWND p = make_page(SettingsCategory::Inference);
        make_checkbox(p, L"zenz による変換を使う(&Z)", IDC_ZENZ, editor);
        handles.lbl_model = make_static(p, L"モデルファイル（GGUF）(&M)");
        make_edit(p, IDC_MODEL);
        set_cue(p, IDC_MODEL, L"ggml-model-Q5_K_M.gguf 等を選択…");
        make_button(p, L"参照…", IDC_MODEL_BROWSE, editor);
        make_button(p, L"推奨モデルをダウンロード（約74 MB）", IDC_DOWNLOAD_MODEL, editor);
        handles.lbl_server_note = make_static(p,
            L"推論サーバーは、この IME と同じ版に同梱されたものを使います。", static_role_secondary);

        make_checkbox(p, L"辞書候補を採点し、確かな候補を先頭へ移す(&R)", IDC_RERANK, editor);
        make_checkbox(p, L"採点後に選び直した語のスコア差を覚える(&C)", IDC_RERANK_LEARN, editor);
        make_checkbox(p, L"短い読みの追加生成候補を学習する(&L)", IDC_LEARN_GENERATED, editor);
        handles.lbl_zenz_note = make_static(p,
            L"長い読みの生成候補は学習しません。推論が使えなくても辞書入力は継続できます。", static_role_secondary);

        handles.btn_adv_toggle = make_button(p, L"詳細パラメーター（スレッド数・期限・採点しきい値）",
            IDC_ADVANCED_TOGGLE, editor, ButtonKind::Expander);

        constexpr std::array<const wchar_t*, 9> adv_names = {
            L"推論スレッド数（1〜64）(&T)",
            L"生成の期限（1〜10000）(&G)",
            L"サーバー終了までの待機時間（1〜86400）(&I)",
            L"長い読みの生成を優先する文字数（0〜1024、0は無効）(&N)",
            L"採点する候補の上限（2〜64）(&K)",
            L"採点の期限（1〜10000）(&Q)",
            L"採点を待ってから候補を表示（0〜1000、0は待たない）(&W)",
            L"先頭へ移すために必要なスコア差（0〜100）(&P)",
            L"採点に採用するスコア差の上限（0〜100）(&D)",
        };
        constexpr std::array<const wchar_t*, 9> adv_unit_texts = {
            L"スレッド", L"ms", L"秒", L"文字", L"件", L"ms", L"ms", L"pt", L"pt"
        };
        constexpr std::array<SpinPair, 7> adv_spins = {{
            {IDC_THREADS, IDC_THREADS_SPIN, 1, 64},
            {IDC_TIMEOUT, IDC_TIMEOUT_SPIN, 1, 10000},
            {IDC_IDLE_SECONDS, IDC_IDLE_SECONDS_SPIN, 1, 86400},
            {IDC_MIN_LENGTH, IDC_MIN_LENGTH_SPIN, 0, 1024},
            {IDC_RERANK_LIMIT, IDC_RERANK_LIMIT_SPIN, 2, 64},
            {IDC_SCORE_TIMEOUT, IDC_SCORE_TIMEOUT_SPIN, 1, 10000},
            {IDC_RERANK_WAIT, IDC_RERANK_WAIT_SPIN, 0, 1000},
        }};
        for (std::size_t i = 0; i < adv_names.size(); ++i) {
            handles.adv_labels[i] = make_static(p, adv_names[i]);
            handles.adv_units[i] = make_static(p, adv_unit_texts[i], static_role_secondary);
            if (i < adv_spins.size()) {
                const HWND ed = make_edit(p, adv_spins[i].edit_id, ES_NUMBER | ES_RIGHT);
                make_spin(p, adv_spins[i].spin_id, ed, adv_spins[i].min_value, adv_spins[i].max_value, editor);
            } else {
                const int id = i == 7 ? IDC_PROMOTE_THRESHOLD : IDC_MAX_GAP;
                make_edit(p, id, ES_RIGHT);
            }
        }
    }

    // Page 4: Diagnostics & Logs
    {
        const HWND p = make_page(SettingsCategory::Diagnostics);
        handles.lbl_file_desc = make_static(p, L"保存先ファイル（settings.ini）");
        make_edit(p, IDC_FILE_PATH, ES_READONLY);
        set_item_text(p, IDC_FILE_PATH, editor.file.native());
        make_button(p, L"フォルダーを開く", IDC_OPEN_CONFIG_FOLDER, editor);

        make_checkbox(p, L"TSF 診断ログを保存する（本文・打鍵内容なし）(&T)", IDC_TSF_LOG, editor);
        handles.lbl_tsf_desc = make_static(p,
            L"未確定入力の終了理由・通知・API の成否を記録します（推論オフでも利用可・AppContainer は未対応）。通常はオフのまま使います。",
            static_role_secondary);
        handles.lbl_tsf_dir = make_static(p, L"TSF ログの保存先（作成済みのローカルフォルダー）(&D)");
        make_edit(p, IDC_TSF_LOG_DIRECTORY);
        set_cue(p, IDC_TSF_LOG_DIRECTORY, L"ローカルフォルダーを選択…");
        make_button(p, L"参照(&R)…", IDC_TSF_LOG_BROWSE, editor);

        make_checkbox(p, L"推論の入力ログを保存する（本文・候補を含む）(&L)", IDC_INPUT_LOG, editor);
        handles.lbl_log_desc = make_static(p,
            L"読み・前後の本文・候補を平文で保存します（推論オフでは記録しません）。「入力・キー操作」で E_FAIL を通常扱いにした欄も対象です。",
            static_role_secondary);
        handles.lbl_log_dir = make_static(p, L"入力ログの保存先（作成済みのローカルフォルダー）(&F)");
        make_edit(p, IDC_LOG_DIRECTORY);
        set_cue(p, IDC_LOG_DIRECTORY, L"ローカルフォルダーを選択…");
        make_button(p, L"参照(&B)…", IDC_LOG_BROWSE, editor);
        handles.lbl_log_note = make_static(p,
            L"各ログは 1 MiB × 64 ファイルで停止します（既存ログは自動削除しません）。保存後は利用アプリを再起動してください。",
            static_role_secondary);
    }
}

void move(HWND ctrl, int x, int y, int w, int h) {
    if (ctrl) MoveWindow(ctrl, x, y, (std::max)(1, w), (std::max)(1, h), TRUE);
}

void move_item(HWND parent, int id, int x, int y, int w, int h) {
    move(GetDlgItem(parent, id), x, y, w, h);
}

void show_item(HWND parent, int id, bool visible) {
    if (const HWND ctrl = GetDlgItem(parent, id)) ShowWindow(ctrl, visible ? SW_SHOW : SW_HIDE);
}

int measure_label_height(HWND page, HFONT font, HWND ctrl, int width, int min_h) {
    if (!ctrl || width <= 0) return min_h;
    const std::wstring text = get_text(ctrl);
    if (text.empty()) return min_h;
    const HDC dc = GetDC(page);
    if (!dc) return min_h;
    const HGDIOBJ old_f = SelectObject(dc, font);
    RECT rc{0, 0, width, 0};
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rc, DT_LEFT | DT_WORDBREAK | DT_CALCRECT);
    SelectObject(dc, old_f);
    ReleaseDC(page, dc);
    return (std::max)(min_h, static_cast<int>(rc.bottom) + 2);
}

int layout_page(Editor& editor, SettingsCategory cat, int width) {
    const HWND p = editor.page(cat);
    auto& handles = editor.handles;
    auto& cards = editor.page_cards[static_cast<std::size_t>(cat)];
    cards.clear();

    const auto s = [&](int px) { return editor.scale(px); };
    const auto body_h = [&](HWND ctrl, int w, int min_h) {
        return measure_label_height(p, editor.font_body, ctrl, w, min_h);
    };
    const auto sub_h = [&](HWND ctrl, int w, int min_h) {
        return measure_label_height(p, editor.font_sub, ctrl, w, min_h);
    };

    const int margin = s(22);
    const int card_w = (std::max)(s(320), width - margin * 2);
    const int card_pad = s(16);
    const int inner_x = margin + card_pad;
    const int inner_w = card_w - card_pad * 2;
    const int header_h = s(64);
    const int card_title_h = s(28);
    const int ctrl_h = s(26);
    const int btn_h = s(28);
    const int chk_h = s(24);
    const int lbl_h = s(18);
    const int spin_w = s(18);
    const int gap = s(10);
    const int card_gap = s(14);
    int y = header_h;

    auto begin_card = [&](std::wstring title) -> int {
        const int top = y;
        cards.push_back({{margin, top, margin + card_w, top}, std::move(title)});
        y += card_pad + card_title_h;
        return top;
    };
    auto end_card = [&]() {
        y += card_pad;
        cards.back().rect.bottom = y;
        y += card_gap;
    };

    if (cat == SettingsCategory::Appearance) {
        begin_card(L"ライブプレビュー");
        move(editor.preview, inner_x, y, inner_w, s(148));
        y += s(148);
        end_card();

        begin_card(L"候補一覧");
        const int num_w = s(72);
        const int unit_w = s(44);
        const int combo_w = s(180);
        const int show_lbl_w = (std::max)(s(120), inner_w - num_w - spin_w - unit_w - s(16));
        const int show_lbl_h = body_h(handles.lbl_show_after, show_lbl_w, lbl_h);
        const int show_row_h = (std::max)(ctrl_h, show_lbl_h);
        move(handles.lbl_show_after, inner_x, y + (show_row_h - show_lbl_h) / 2, show_lbl_w, show_lbl_h);
        const int num_x = inner_x + inner_w - unit_w - spin_w - num_w - s(6);
        const int show_ctrl_y = y + (show_row_h - ctrl_h) / 2;
        move_item(p, IDC_CANDIDATE_SHOW_AFTER, num_x, show_ctrl_y, num_w, ctrl_h);
        move_item(p, IDC_CANDIDATE_SHOW_AFTER_SPIN, num_x + num_w, show_ctrl_y, spin_w, ctrl_h);
        move(handles.lbl_show_after_unit, num_x + num_w + spin_w + s(6), show_ctrl_y + s(4), unit_w, lbl_h);
        y += show_row_h + s(4);
        const int h_show_desc = sub_h(handles.lbl_show_after_desc, inner_w, s(18));
        move(handles.lbl_show_after_desc, inner_x, y, inner_w, h_show_desc);
        y += h_show_desc + gap;

        move(handles.lbl_cand_keys, inner_x, y + s(4), inner_w - combo_w - s(12), lbl_h);
        move_item(p, IDC_CANDIDATE_KEYS, inner_x + inner_w - combo_w, y, combo_w, s(120));
        y += ctrl_h + s(6);
        const int h_keys_desc = sub_h(handles.lbl_cand_keys_desc, inner_w, s(18));
        move(handles.lbl_cand_keys_desc, inner_x, y, inner_w, h_keys_desc);
        y += h_keys_desc;
        end_card();

        begin_card(L"動的補完");
        move_item(p, IDC_DYNAMIC_COMPLETION, inner_x, y, inner_w, chk_h);
        y += chk_h + s(4);
        move_item(p, IDC_COMPLETION_PERIOD, inner_x, y, inner_w, chk_h);
        y += chk_h + s(6);
        const int h_completion = sub_h(handles.lbl_completion_desc, inner_w, s(36));
        move(handles.lbl_completion_desc, inner_x, y, inner_w, h_completion);
        y += h_completion;
        end_card();

        begin_card(L"フォントと入力モード表示");
        const int font_combo_w = (std::min)(s(240), inner_w / 2);
        move(handles.lbl_font, inner_x, y + s(4), inner_w - font_combo_w - s(12), lbl_h);
        move_item(p, IDC_UI_FONT, inner_x + inner_w - font_combo_w, y, font_combo_w, s(220));
        y += ctrl_h + gap;

        move_item(p, IDC_SHOW_INPUT_MODE, inner_x, y, inner_w, chk_h);
        y += chk_h + gap;

        const int dur_lbl_w = (std::max)(s(120), inner_w - num_w - spin_w - unit_w - s(16));
        const int dur_lbl_h = body_h(handles.lbl_duration, dur_lbl_w, lbl_h);
        const int dur_row_h = (std::max)(ctrl_h, dur_lbl_h);
        move(handles.lbl_duration, inner_x, y + (dur_row_h - dur_lbl_h) / 2, dur_lbl_w, dur_lbl_h);
        const int dur_x = inner_x + inner_w - unit_w - spin_w - num_w - s(6);
        const int dur_ctrl_y = y + (dur_row_h - ctrl_h) / 2;
        move_item(p, IDC_INPUT_MODE_DURATION, dur_x, dur_ctrl_y, num_w, ctrl_h);
        move_item(p, IDC_INPUT_MODE_DURATION_SPIN, dur_x + num_w, dur_ctrl_y, spin_w, ctrl_h);
        move(handles.lbl_duration_unit, dur_x + num_w + spin_w + s(6), dur_ctrl_y + s(4), unit_w, lbl_h);
        y += dur_row_h + s(6);
        const int h_mode_desc = sub_h(handles.lbl_mode_desc, inner_w, s(18));
        move(handles.lbl_mode_desc, inner_x, y, inner_w, h_mode_desc);
        y += h_mode_desc;
        end_card();
    } else if (cat == SettingsCategory::Dictionaries) {
        begin_card(L"読み取り専用 SKK 辞書（優先順）");
        const int h_dict_desc = sub_h(handles.lbl_dict_desc, inner_w, s(18));
        move(handles.lbl_dict_desc, inner_x, y, inner_w, h_dict_desc);
        y += h_dict_desc + s(8);
        const int side_btn_w = s(96);
        const int list_w = inner_w - side_btn_w - s(10);
        const int list_h = s(172);
        move_item(p, IDC_DICTIONARIES, inner_x, y, list_w, list_h);
        const int bx = inner_x + list_w + s(10);
        move_item(p, IDC_ADD, bx, y, side_btn_w, btn_h);
        move_item(p, IDC_REMOVE, bx, y + btn_h + s(8), side_btn_w, btn_h);
        move_item(p, IDC_UP, bx, y + (btn_h + s(8)) * 2, side_btn_w, btn_h);
        move_item(p, IDC_DOWN, bx, y + (btn_h + s(8)) * 3, side_btn_w, btn_h);
        y += list_h + s(8);
        move_item(p, IDC_DOWNLOAD_DICTIONARY, inner_x, y, (std::min)(inner_w, s(204)), btn_h);
        y += btn_h;
        end_card();

        begin_card(L"ユーザー辞書と学習");
        move_item(p, IDC_LEARNING, inner_x, y, inner_w, chk_h);
        y += chk_h + s(6);
        const int h_learn_desc = sub_h(handles.lbl_learn_desc, inner_w, s(18));
        move(handles.lbl_learn_desc, inner_x, y, inner_w, h_learn_desc);
        y += h_learn_desc + s(10);
        move_item(p, IDC_OPEN_DICT_GUI, inner_x, y, s(188), btn_h);
        y += btn_h;
        end_card();
    } else if (cat == SettingsCategory::Input) {
        begin_card(L"入力方式とローマ字ルール");
        const int combo_w = (std::min)(s(240), inner_w / 2);
        move(handles.lbl_method, inner_x, y + s(4), inner_w - combo_w - s(12), lbl_h);
        move_item(p, IDC_INPUT_METHOD, inner_x + inner_w - combo_w, y, combo_w, s(120));
        y += ctrl_h + gap;
        move(handles.lbl_azik, inner_x, y + s(4), inner_w - combo_w - s(12), lbl_h);
        move_item(p, IDC_AZIK_KEYBOARD, inner_x + inner_w - combo_w, y, combo_w, s(120));
        y += ctrl_h + gap;
        move(handles.lbl_azik_kana_key, inner_x, y + s(4), inner_w - combo_w - s(12), lbl_h);
        move_item(p, IDC_AZIK_KANA_KEY, inner_x + inner_w - combo_w, y, combo_w, s(120));
        y += ctrl_h + gap;
        move_item(p, IDC_AZIK_INITIAL_SHIFT, inner_x, y, inner_w, chk_h);
        y += chk_h + s(12);

        move_item(p, IDC_CUSTOM_ROMAJI, inner_x, y, inner_w, chk_h);
        y += chk_h + s(8);
        move(handles.lbl_romaji_file, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        const int browse_w = s(92);
        move_item(p, IDC_ROMAJI_PATH, inner_x, y, inner_w - browse_w - s(8), ctrl_h);
        move_item(p, IDC_ROMAJI_BROWSE, inner_x + inner_w - browse_w, y - s(1), browse_w, btn_h);
        y += btn_h + s(6);
        const int h_romaji_desc = sub_h(handles.lbl_romaji_desc, inner_w, s(18));
        move(handles.lbl_romaji_desc, inner_x, y, inner_w, h_romaji_desc);
        y += h_romaji_desc;
        end_card();

        begin_card(L"入力属性とプライバシー");
        move(handles.lbl_scope, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        move_item(p, IDC_INPUT_SCOPE_POLICY, inner_x, y, inner_w, s(128));
        y += ctrl_h + gap;
        const int h_scope_desc = sub_h(handles.lbl_scope_desc, inner_w, s(32));
        move(handles.lbl_scope_desc, inner_x, y, inner_w, h_scope_desc);
        y += h_scope_desc;
        end_card();

        begin_card(L"IME のオン／オフとアプリ別除外");
        move_item(p, IDC_STARTUP_IME_OFF, inner_x, y, inner_w, chk_h);
        y += chk_h + s(4);
        const int h_startup_desc = sub_h(handles.lbl_startup_desc, inner_w, s(18));
        move(handles.lbl_startup_desc, inner_x, y, inner_w, h_startup_desc);
        y += h_startup_desc + s(10);

        const int h_off_desc = body_h(handles.lbl_off_desc, inner_w, lbl_h);
        move(handles.lbl_off_desc, inner_x, y, inner_w, h_off_desc);
        y += h_off_desc + s(6);
        const int side_btn_w = s(92);
        const int list_w = inner_w - side_btn_w - s(10);
        const int list_h = s(96);
        move_item(p, IDC_OFF_KEY_EXCLUSIONS, inner_x, y, list_w, list_h);
        const int bx = inner_x + list_w + s(10);
        move_item(p, IDC_OFF_KEY_REMOVE, bx, y, side_btn_w, btn_h);
        move_item(p, IDC_OFF_KEY_BROWSE, bx, y + btn_h + s(8), side_btn_w, btn_h);
        y += list_h + gap;

        move(handles.lbl_off_name, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        move_item(p, IDC_OFF_KEY_NAME, inner_x, y, list_w, ctrl_h);
        move_item(p, IDC_OFF_KEY_ADD, bx, y - s(1), side_btn_w, btn_h);
        y += btn_h + s(6);
        const int h_off_note = sub_h(handles.lbl_off_note, inner_w, s(18));
        move(handles.lbl_off_note, inner_x, y, inner_w, h_off_note);
        y += h_off_note;
        end_card();
    } else if (cat == SettingsCategory::Inference) {
        begin_card(L"zenz 推論の基本設定");
        move_item(p, IDC_ZENZ, inner_x, y, inner_w, chk_h);
        y += chk_h + gap;
        move(handles.lbl_model, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        const int browse_w = s(92);
        move_item(p, IDC_MODEL, inner_x, y, inner_w - browse_w - s(8), ctrl_h);
        move_item(p, IDC_MODEL_BROWSE, inner_x + inner_w - browse_w, y - s(1), browse_w, btn_h);
        y += btn_h + s(8);
        move_item(p, IDC_DOWNLOAD_MODEL, inner_x, y, (std::min)(inner_w, s(276)), btn_h);
        y += btn_h + s(4);
        const int h_srv_note = sub_h(handles.lbl_server_note, inner_w, s(18));
        move(handles.lbl_server_note, inner_x, y, inner_w, h_srv_note);
        y += h_srv_note + s(8);

        move_item(p, IDC_RERANK, inner_x, y, inner_w, chk_h);
        y += chk_h + s(6);
        move_item(p, IDC_RERANK_LEARN, inner_x, y, inner_w, chk_h);
        y += chk_h + s(6);
        move_item(p, IDC_LEARN_GENERATED, inner_x, y, inner_w, chk_h);
        y += chk_h + s(6);
        const int h_zenz_note = sub_h(handles.lbl_zenz_note, inner_w, s(18));
        move(handles.lbl_zenz_note, inner_x, y, inner_w, h_zenz_note);
        y += h_zenz_note;
        end_card();

        // Collapsible advanced parameters card
        const int adv_top = y;
        cards.push_back({{margin, adv_top, margin + card_w, adv_top}, {}});
        y += s(10);
        move(handles.btn_adv_toggle, inner_x - s(4), y, inner_w + s(8), btn_h);
        y += btn_h + (editor.advanced_expanded ? s(10) : s(0));

        constexpr std::array<int, 9> adv_edit_ids = {
            IDC_THREADS, IDC_TIMEOUT, IDC_IDLE_SECONDS, IDC_MIN_LENGTH, IDC_RERANK_LIMIT,
            IDC_SCORE_TIMEOUT, IDC_RERANK_WAIT, IDC_PROMOTE_THRESHOLD, IDC_MAX_GAP
        };
        constexpr std::array<int, 7> adv_spin_ids = {
            IDC_THREADS_SPIN, IDC_TIMEOUT_SPIN, IDC_IDLE_SECONDS_SPIN, IDC_MIN_LENGTH_SPIN,
            IDC_RERANK_LIMIT_SPIN, IDC_SCORE_TIMEOUT_SPIN, IDC_RERANK_WAIT_SPIN
        };
        const int num_w = s(84);
        const int unit_w = s(56);
        for (std::size_t i = 0; i < adv_edit_ids.size(); ++i) {
            ShowWindow(handles.adv_labels[i], editor.advanced_expanded ? SW_SHOW : SW_HIDE);
            ShowWindow(handles.adv_units[i], editor.advanced_expanded ? SW_SHOW : SW_HIDE);
            show_item(p, adv_edit_ids[i], editor.advanced_expanded);
            if (i < adv_spin_ids.size()) show_item(p, adv_spin_ids[i], editor.advanced_expanded);
            if (!editor.advanced_expanded) continue;

            const bool has_spin = i < adv_spin_ids.size();
            const int edit_w = has_spin ? num_w : num_w + spin_w;
            const int edit_x = inner_x + inner_w - unit_w - (has_spin ? spin_w : 0) - edit_w - s(6);
            const int adv_lbl_w = (std::max)(s(120), edit_x - inner_x - s(10));
            const int adv_lbl_h = body_h(handles.adv_labels[i], adv_lbl_w, lbl_h);
            const int row_h = (std::max)(ctrl_h, adv_lbl_h);
            const int ctrl_y = y + (row_h - ctrl_h) / 2;
            move(handles.adv_labels[i], inner_x, y + (row_h - adv_lbl_h) / 2, adv_lbl_w, adv_lbl_h);
            move_item(p, adv_edit_ids[i], edit_x, ctrl_y, edit_w, ctrl_h);
            if (has_spin) move_item(p, adv_spin_ids[i], edit_x + edit_w, ctrl_y, spin_w, ctrl_h);
            move(handles.adv_units[i], inner_x + inner_w - unit_w, ctrl_y + s(4), unit_w, lbl_h);
            y += row_h + s(8);
        }
        y += s(10);
        cards.back().rect.bottom = y;
        y += card_gap;
    } else {
        begin_card(L"設定ファイル");
        move(handles.lbl_file_desc, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        const int open_w = s(128);
        move_item(p, IDC_FILE_PATH, inner_x, y, inner_w - open_w - s(8), ctrl_h);
        move_item(p, IDC_OPEN_CONFIG_FOLDER, inner_x + inner_w - open_w, y - s(1), open_w, btn_h);
        y += btn_h;
        end_card();

        begin_card(L"TSF 診断ログ");
        move_item(p, IDC_TSF_LOG, inner_x, y, inner_w, chk_h);
        y += chk_h + s(4);
        const int h_tsf_desc = sub_h(handles.lbl_tsf_desc, inner_w, s(18));
        move(handles.lbl_tsf_desc, inner_x, y, inner_w, h_tsf_desc);
        y += h_tsf_desc + s(8);
        move(handles.lbl_tsf_dir, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        const int browse_w = s(92);
        move_item(p, IDC_TSF_LOG_DIRECTORY, inner_x, y, inner_w - browse_w - s(8), ctrl_h);
        move_item(p, IDC_TSF_LOG_BROWSE, inner_x + inner_w - browse_w, y - s(1), browse_w, btn_h);
        y += btn_h;
        end_card();

        begin_card(L"推論の入力ログ");
        move_item(p, IDC_INPUT_LOG, inner_x, y, inner_w, chk_h);
        y += chk_h + s(4);
        const int h_log_desc = sub_h(handles.lbl_log_desc, inner_w, s(18));
        move(handles.lbl_log_desc, inner_x, y, inner_w, h_log_desc);
        y += h_log_desc + s(8);
        move(handles.lbl_log_dir, inner_x, y, inner_w, lbl_h);
        y += lbl_h + s(4);
        move_item(p, IDC_LOG_DIRECTORY, inner_x, y, inner_w - browse_w - s(8), ctrl_h);
        move_item(p, IDC_LOG_BROWSE, inner_x + inner_w - browse_w, y - s(1), browse_w, btn_h);
        y += btn_h + s(8);
        const int h_log_note = sub_h(handles.lbl_log_note, inner_w, s(18));
        move(handles.lbl_log_note, inner_x, y, inner_w, h_log_note);
        y += h_log_note;
        end_card();
    }

    return y + s(8);
}

void sync_scroll(Editor& editor) {
    RECT vp{};
    if (!editor.viewport || !GetClientRect(editor.viewport, &vp)) return;
    const auto idx = static_cast<std::size_t>(editor.active_category);
    int vp_h = vp.bottom - vp.top;
    int content_h = editor.page_heights[idx];

    const bool need_scroll = content_h > vp_h;
    ShowScrollBar(editor.viewport, SB_VERT, need_scroll ? TRUE : FALSE);
    GetClientRect(editor.viewport, &vp);
    const int vp_w = vp.right - vp.left;
    vp_h = vp.bottom - vp.top;

    // Re-layout the active page to the exact post-scrollbar client width so
    // non-scrolling pages use the full width and scrolling pages stay flush.
    content_h = layout_page(editor, editor.active_category, vp_w);
    editor.page_heights[idx] = content_h;
    const bool final_scroll = content_h > vp_h;
    if (final_scroll != need_scroll) {
        ShowScrollBar(editor.viewport, SB_VERT, final_scroll ? TRUE : FALSE);
        GetClientRect(editor.viewport, &vp);
        content_h = layout_page(editor, editor.active_category, vp.right - vp.left);
        editor.page_heights[idx] = content_h;
    }

    const int max_scroll = (std::max)(0, content_h - vp_h);
    editor.page_scroll[idx] = std::clamp(editor.page_scroll[idx], 0, max_scroll);
    SCROLLINFO si{sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS, 0, (std::max)(0, content_h - 1),
        static_cast<UINT>((std::max)(1, vp_h)), editor.page_scroll[idx], 0};
    SetScrollInfo(editor.viewport, SB_VERT, &si, TRUE);

    const HWND page = editor.pages[idx];
    if (page) {
        MoveWindow(page, 0, -editor.page_scroll[idx], vp.right - vp.left, (std::max)(vp_h, content_h), TRUE);
        InvalidateRect(page, nullptr, FALSE);
    }
}

void scroll_viewport_to(Editor& editor, int next_y) {
    RECT vp{};
    if (!editor.viewport || !GetClientRect(editor.viewport, &vp)) return;
    const auto idx = static_cast<std::size_t>(editor.active_category);
    const int vp_h = vp.bottom - vp.top;
    const int max_scroll = (std::max)(0, editor.page_heights[idx] - vp_h);
    const int clamped = std::clamp(next_y, 0, max_scroll);
    if (clamped == editor.page_scroll[idx]) return;
    editor.page_scroll[idx] = clamped;
    sync_scroll(editor);
}

void ensure_control_visible(Editor& editor, HWND control) {
    if (!control || !editor.viewport) return;
    const HWND page = editor.page(editor.active_category);
    if (!page || GetParent(control) != page) return;
    RECT vp{}, ctrl_rc{};
    if (!GetWindowRect(editor.viewport, &vp) || !GetWindowRect(control, &ctrl_rc)) return;
    const int pad = editor.scale(16);
    const auto idx = static_cast<std::size_t>(editor.active_category);
    if (ctrl_rc.top < vp.top + pad) {
        scroll_viewport_to(editor, editor.page_scroll[idx] - (vp.top + pad - ctrl_rc.top));
    } else if (ctrl_rc.bottom > vp.bottom - pad) {
        scroll_viewport_to(editor, editor.page_scroll[idx] + (ctrl_rc.bottom - (vp.bottom - pad)));
    }
}

void update_layout(Editor& editor) {
    RECT rc{};
    if (!editor.window || !GetClientRect(editor.window, &rc)) return;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    const auto s = [&](int px) { return editor.scale(px); };
    const int nav_w = s(200);
    const int action_h = s(54);
    const int infobar_h = s(42);
    const int report_h = editor.details_expanded && !editor.banner.details.empty() ? s(112) : 0;
    const int body_h = (std::max)(s(120), h - action_h - infobar_h - report_h);

    move(editor.nav, 0, 0, nav_w, body_h);
    if (editor.nav_list) {
        const int nav_top = s(68);
        const int row_h = s(42);
        SendMessageW(editor.nav_list, LB_SETITEMHEIGHT, 0, row_h);
        move(editor.nav_list, 0, nav_top, (std::max)(1, nav_w - 1), (std::max)(row_h, body_h - nav_top));
    }
    move(editor.viewport, nav_w, 0, w - nav_w, body_h);

    const int vp_content_w = (std::max)(s(360), w - nav_w - GetSystemMetricsForDpi(SM_CXVSCROLL, editor.dpi));
    for (std::size_t i = 0; i < editor.pages.size(); ++i) {
        editor.page_heights[i] = layout_page(editor, static_cast<SettingsCategory>(i), vp_content_w);
    }
    sync_scroll(editor);

    const int info_y = body_h;
    move(editor.infobar, 0, info_y, w, infobar_h);
    const int toggle_w = s(108);
    move(editor.details_toggle, w - toggle_w - s(12), (infobar_h - s(26)) / 2, toggle_w, s(26));

    if (report_h > 0) {
        move(editor.report_edit, s(12), info_y + infobar_h + s(4), w - s(24), report_h - s(8));
        ShowWindow(editor.report_edit, SW_SHOW);
    } else {
        ShowWindow(editor.report_edit, SW_HIDE);
    }

    const int act_y = h - action_h;
    const int btn_h = s(30);
    const int btn_y = act_y + (action_h - btn_h) / 2;
    const int btn_w = s(100);
    move(editor.btn_check, s(16), btn_y, btn_w, btn_h);
    move(editor.btn_reload, s(16) + btn_w + s(8), btn_y, btn_w, btn_h);
    move(editor.btn_close, w - s(16) - btn_w, btn_y, btn_w, btn_h);
    move(editor.btn_save, w - s(16) - btn_w * 2 - s(8), btn_y, btn_w, btn_h);

    InvalidateRect(editor.window, nullptr, FALSE);
    InvalidateRect(editor.nav, nullptr, FALSE);
    InvalidateRect(editor.infobar, nullptr, FALSE);
}

// ============================================================================
// Custom window procedures: Nav, Viewport, Page, Preview, InfoBar, Main
// ============================================================================

int nav_list_item_at(HWND hwnd, POINT pt) noexcept {
    const LRESULT hit = SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, MAKELPARAM(pt.x, pt.y));
    if (HIWORD(hit) != 0) return -1;
    const int index = LOWORD(hit);
    return (index >= 0 && index < static_cast<int>(category_titles.size())) ? index : -1;
}

LRESULT CALLBACK nav_list_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
    UINT_PTR subclass_id, DWORD_PTR ref_data) {
    auto* editor = reinterpret_cast<Editor*>(ref_data);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, nav_list_proc, subclass_id);
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }
    if (!editor) return DefSubclassProc(hwnd, msg, wparam, lparam);

    if (msg == WM_ERASEBKGND) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) FillRect(reinterpret_cast<HDC>(wparam), &rc, editor->br_page);
        return 1;
    }
    if (msg == WM_MOUSEMOVE) {
        if (!editor->nav_tracking) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
            editor->nav_tracking = TrackMouseEvent(&t) != FALSE;
        }
        const int hit = nav_list_item_at(hwnd, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
        if (hit != editor->nav_hover) {
            const int prev = editor->nav_hover;
            editor->nav_hover = hit;
            RECT r{};
            if (prev >= 0 && SendMessageW(hwnd, LB_GETITEMRECT, static_cast<WPARAM>(prev), reinterpret_cast<LPARAM>(&r)) != LB_ERR) {
                InvalidateRect(hwnd, &r, FALSE);
            }
            if (hit >= 0 && SendMessageW(hwnd, LB_GETITEMRECT, static_cast<WPARAM>(hit), reinterpret_cast<LPARAM>(&r)) != LB_ERR) {
                InvalidateRect(hwnd, &r, FALSE);
            }
        }
    } else if (msg == WM_MOUSELEAVE) {
        editor->nav_tracking = false;
        if (editor->nav_hover != -1) {
            RECT r{};
            const int prev = editor->nav_hover;
            editor->nav_hover = -1;
            if (SendMessageW(hwnd, LB_GETITEMRECT, static_cast<WPARAM>(prev), reinterpret_cast<LPARAM>(&r)) != LB_ERR) {
                InvalidateRect(hwnd, &r, FALSE);
            }
        }
    } else if (msg == WM_SETCURSOR) {
        POINT pt{};
        const bool over = GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && nav_list_item_at(hwnd, pt) >= 0;
        SetCursor(LoadCursorW(nullptr, over ? IDC_HAND : IDC_ARROW));
        return TRUE;
    } else if (msg == LB_SETCURSEL) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wparam, lparam);
        if (wparam < category_titles.size()) {
            select_category(*editor, static_cast<SettingsCategory>(wparam));
        }
        return res;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK nav_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
        return TRUE;
    }
    if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_CTLCOLORLISTBOX) {
        return reinterpret_cast<LRESULT>(editor->br_page);
    }
    if (msg == WM_MEASUREITEM) {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
        if (mis && mis->CtlID == IDC_NAV_LIST) {
            mis->itemHeight = static_cast<UINT>(editor->scale(42));
            return TRUE;
        }
    }
    if (msg == WM_DRAWITEM) {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (dis && dis->CtlID == IDC_NAV_LIST && dis->itemID < category_titles.size()) {
            const RECT& rc = dis->rcItem;
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (w > 0 && h > 0) {
                const auto& th = editor->theme;
                const auto s = [&](int px) { return editor->scale(px); };
                const bool active = (dis->itemState & ODS_SELECTED) != 0;
                const bool focused = (dis->itemState & ODS_FOCUS) != 0 && !(dis->itemState & ODS_NOFOCUSRECT);
                const bool hover = static_cast<int>(dis->itemID) == editor->nav_hover;
                SurfaceCanvas canvas(dis->hDC, w, h);
                if (canvas.valid()) {
                    canvas.clear(editor->page_bg);
                    const int gap_y = (std::max)(1, s(2));
                    const RECT item_rc{s(10), gap_y, w - s(10), h - gap_y};
                    if (active) {
                        canvas.fill_rounded_rect(item_rc, static_cast<float>(s(5)), th.selection_bg);
                        const int pill_h = s(18);
                        const int pill_top = (h - pill_h) / 2;
                        canvas.fill_rounded_rect({item_rc.left + s(2), pill_top, item_rc.left + s(5), pill_top + pill_h},
                            static_cast<float>(s(2)), th.high_contrast ? th.selection_text : th.accent);
                    } else if (hover) {
                        canvas.fill_rounded_rect(item_rc, static_cast<float>(s(5)), th.hover_bg);
                    }
                    if (focused) {
                        canvas.stroke_rounded_rect(item_rc, static_cast<float>(s(5)), 1.0f, th.accent);
                    }
                    const HDC dc = canvas.dc();
                    SetBkMode(dc, TRANSPARENT);
                    const HGDIOBJ old_f = SelectObject(dc, active ? editor->font_bold : editor->font_body);
                    SetTextColor(dc, active ? th.selection_text : th.text);
                    RECT text_rc{item_rc.left + s(16), item_rc.top, item_rc.right - s(10), item_rc.bottom};
                    DrawTextW(dc, category_titles[dis->itemID], -1, &text_rc,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                    canvas.present(rc.left, rc.top);
                }
            }
            return TRUE;
        }
    }
    if (msg == WM_COMMAND) {
        if (LOWORD(wparam) == IDC_NAV_LIST && HIWORD(wparam) == LBN_SELCHANGE) {
            const auto sel = SendMessageW(editor->nav_list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < static_cast<LRESULT>(category_titles.size())) {
                select_category(*editor, static_cast<SettingsCategory>(sel));
            }
            return 0;
        }
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            const auto& th = editor->theme;
            const auto s = [&](int px) { return editor->scale(px); };
            SurfaceCanvas canvas(target, rc.right, rc.bottom);
            if (canvas.valid()) {
                canvas.clear(editor->page_bg);
                canvas.fill_rect({rc.right - 1, 0, rc.right, rc.bottom}, th.separator);
                const HDC dc = canvas.dc();
                SetBkMode(dc, TRANSPARENT);

                // Brand header with app icon
                const int icon_sz = s(28);
                if (editor->large_icon) {
                    DrawIconEx(dc, s(16), s(18), editor->large_icon, icon_sz, icon_sz, 0, nullptr, DI_NORMAL);
                }
                {
                    const HGDIOBJ old_f = SelectObject(dc, editor->font_section);
                    SetTextColor(dc, th.text);
                    RECT r{s(52), s(16), rc.right - s(10), s(34)};
                    DrawTextW(dc, L"nskkzime", -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                }
                {
                    const HGDIOBJ old_f = SelectObject(dc, editor->font_sub);
                    SetTextColor(dc, th.text_muted);
                    RECT r{s(52), s(33), rc.right - s(10), s(50)};
                    DrawTextW(dc, L"設定", -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                }
                canvas.present();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK viewport_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
        return TRUE;
    }
    if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == WM_ERASEBKGND) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) FillRect(reinterpret_cast<HDC>(wparam), &rc, editor->br_page);
        return 1;
    }
    if (msg == WM_VSCROLL) {
        const auto idx = static_cast<std::size_t>(editor->active_category);
        SCROLLINFO si{sizeof(si), SIF_ALL};
        GetScrollInfo(hwnd, SB_VERT, &si);
        int y = editor->page_scroll[idx];
        switch (LOWORD(wparam)) {
        case SB_LINEUP: y -= editor->scale(32); break;
        case SB_LINEDOWN: y += editor->scale(32); break;
        case SB_PAGEUP: y -= static_cast<int>(si.nPage); break;
        case SB_PAGEDOWN: y += static_cast<int>(si.nPage); break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: y = si.nTrackPos; break;
        case SB_TOP: y = 0; break;
        case SB_BOTTOM: y = editor->page_heights[idx]; break;
        default: break;
        }
        scroll_viewport_to(*editor, y);
        return 0;
    }
    if (msg == WM_COMMAND || msg == WM_DROPFILES) {
        return SendMessageW(editor->window, msg, wparam, lparam);
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK page_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
        return TRUE;
    }
    if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_COMMAND || msg == WM_DROPFILES) {
        return SendMessageW(editor->window, msg, wparam, lparam);
    }
    if (msg == WM_CTLCOLORSTATIC) {
        const HDC dc = reinterpret_cast<HDC>(wparam);
        const HWND ctrl = reinterpret_cast<HWND>(lparam);
        const auto& th = editor->theme;
        const bool enabled = is_effectively_enabled(ctrl);
        if (is_edit_class(ctrl)) {
            SetTextColor(dc, enabled ? th.text : th.text_muted);
            SetBkColor(dc, editor->input_bg);
            return reinterpret_cast<LRESULT>(editor->br_input);
        }
        const auto role = GetWindowLongPtrW(ctrl, GWLP_USERDATA);
        SetTextColor(dc, !enabled ? th.text_muted
                       : (!th.high_contrast && role == static_role_secondary) ? th.text_secondary
                                                                              : th.text);
        SetBkColor(dc, editor->card_bg);
        return reinterpret_cast<LRESULT>(editor->br_card);
    }
    if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
        const HDC dc = reinterpret_cast<HDC>(wparam);
        const HWND ctrl = reinterpret_cast<HWND>(lparam);
        SetTextColor(dc, is_effectively_enabled(ctrl) ? editor->theme.text : editor->theme.text_muted);
        SetBkColor(dc, editor->input_bg);
        return reinterpret_cast<LRESULT>(editor->br_input);
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            std::size_t cat_idx = 0;
            for (std::size_t i = 0; i < editor->pages.size(); ++i) {
                if (editor->pages[i] == hwnd) { cat_idx = i; break; }
            }
            const auto& th = editor->theme;
            const auto s = [&](int px) { return editor->scale(px); };
            SurfaceCanvas canvas(target, rc.right, rc.bottom);
            if (canvas.valid()) {
                canvas.clear(editor->page_bg);
                const HDC dc = canvas.dc();
                SetBkMode(dc, TRANSPARENT);
                const int margin = s(22);

                // Page header
                {
                    const HGDIOBJ old_f = SelectObject(dc, editor->font_title);
                    SetTextColor(dc, th.text);
                    RECT r{margin, s(14), rc.right - margin, s(42)};
                    DrawTextW(dc, category_titles[cat_idx], -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                }
                {
                    const HGDIOBJ old_f = SelectObject(dc, editor->font_sub);
                    SetTextColor(dc, th.text_secondary);
                    RECT r{margin, s(42), rc.right - margin, s(60)};
                    DrawTextW(dc, category_subtitles[cat_idx], -1, &r,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                }

                // Section cards
                for (const auto& card : editor->page_cards[cat_idx]) {
                    const float radius = static_cast<float>(s(6));
                    canvas.fill_rounded_rect(card.rect, radius, editor->card_bg);
                    canvas.stroke_rounded_rect(card.rect, radius, 1.0f, th.border);
                    if (!card.title.empty()) {
                        const HGDIOBJ old_f = SelectObject(dc, editor->font_section);
                        SetTextColor(dc, th.text);
                        RECT r{card.rect.left + s(16), card.rect.top + s(12), card.rect.right - s(16), card.rect.top + s(34)};
                        DrawTextW(dc, card.title.c_str(), static_cast<int>(card.title.size()), &r,
                            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                }
                canvas.present();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK preview_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
        return TRUE;
    }
    if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            const auto& th = editor->theme;
            const auto s = [&](int px) { return editor->scale(px); };
            const HWND p_appear = editor->page(SettingsCategory::Appearance);
            std::wstring font_face = get_item_text(p_appear, IDC_UI_FONT);
            if (font_face.empty()) font_face = default_ui_font;
            const bool asdf = SendDlgItemMessageW(p_appear, IDC_CANDIDATE_KEYS, CB_GETCURSEL, 0, 0) == 1;
            const bool show_mode = is_checked(p_appear, IDC_SHOW_INPUT_MODE);
            const auto labels = candidate_labels(asdf ? CandidateKeys::Asdfjkl : CandidateKeys::Numbers);

            const auto make_preview_font = [&](int px, int weight) {
                return CreateFontW(-s(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, font_face.c_str());
            };
            const HFONT f_main = make_preview_font(16, FW_NORMAL);
            const HFONT f_sub = make_preview_font(12, FW_NORMAL);
            const HFONT f_badge = make_preview_font(11, FW_SEMIBOLD);
            const HFONT f_mode = make_preview_font(15, FW_SEMIBOLD);

            SurfaceCanvas canvas(target, rc.right, rc.bottom);
            if (canvas.valid()) {
                canvas.clear(editor->page_bg);
                canvas.stroke_rounded_rect(rc, static_cast<float>(s(6)), 1.0f, th.separator);
                const HDC dc = canvas.dc();
                SetBkMode(dc, TRANSPARENT);

                // Left pane: mini candidate popup matching TSF Fluent design
                const int pad = s(12);
                const int mode_area_w = s(168);
                const int avail_cand_w = static_cast<int>(rc.right) - mode_area_w - pad * 3;
                const int cand_w = std::clamp(avail_cand_w, s(210), s(420));
                const RECT popup{pad, pad, pad + cand_w, rc.bottom - pad};
                canvas.fill_rounded_rect(popup, static_cast<float>(s(8)), th.surface);
                canvas.stroke_rounded_rect(popup, static_cast<float>(s(8)), 1.0f, th.border);

                struct SampleRow { const wchar_t* text; const wchar_t* ann; bool ai; };
                constexpr std::array<SampleRow, 2> samples = {{
                    {L"漢字", L"文字", false},
                    {L"幹事", L"予測候補", true},
                }};
                const int row_h = s(34);
                const int kc_sz = s(22);
                int row_y = popup.top + s(6);
                for (std::size_t i = 0; i < samples.size(); ++i, row_y += row_h) {
                    const bool selected = i == 0;
                    const RECT rbox{popup.left + s(6), row_y + s(2), popup.right - s(6), row_y + row_h - s(2)};
                    if (selected) {
                        canvas.fill_rounded_rect(rbox, static_cast<float>(s(5)), th.selection_bg);
                        const int pill_h = s(16);
                        const int pt = row_y + (row_h - pill_h) / 2;
                        canvas.fill_rounded_rect({rbox.left + s(2), pt, rbox.left + s(5), pt + pill_h},
                            static_cast<float>(s(2)), th.high_contrast ? th.selection_text : th.accent);
                    }
                    const int kc_top = row_y + (row_h - kc_sz) / 2;
                    const RECT kc{rbox.left + s(9), kc_top, rbox.left + s(9) + kc_sz, kc_top + kc_sz};
                    canvas.fill_rounded_rect(kc, static_cast<float>(s(4)),
                        selected && !th.high_contrast ? blend_color(th.selection_bg, th.accent, 34) : th.keycap_bg);
                    canvas.stroke_rounded_rect(kc, static_cast<float>(s(4)), 1.0f,
                        selected && !th.high_contrast ? blend_color(th.selection_bg, th.accent, 110) : th.keycap_border);
                    {
                        const HGDIOBJ old_f = SelectObject(dc, f_badge ? f_badge : editor->font_bold);
                        SetTextColor(dc, selected && !th.high_contrast ? th.text : th.keycap_text);
                        wchar_t ch[2]{labels[i], 0};
                        RECT kr = kc;
                        DrawTextW(dc, ch, 1, &kr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                    int right_x = rbox.right - s(10);
                    if (samples[i].ai) {
                        const int bw = s(26), bh = s(18);
                        const int bt = row_y + (row_h - bh) / 2;
                        const RECT badge{right_x - bw, bt, right_x, bt + bh};
                        canvas.fill_rounded_rect(badge, static_cast<float>(bh) * 0.5f, th.ai_badge_bg);
                        canvas.stroke_rounded_rect(badge, static_cast<float>(bh) * 0.5f, 1.0f, th.ai_badge_border);
                        const HGDIOBJ old_f = SelectObject(dc, f_badge ? f_badge : editor->font_bold);
                        SetTextColor(dc, th.ai_badge_text);
                        RECT br = badge;
                        DrawTextW(dc, L"AI", 2, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                        right_x = badge.left - s(8);
                    }
                    const int tx = kc.right + s(10);
                    {
                        const HGDIOBJ old_f = SelectObject(dc, f_main ? f_main : editor->font_body);
                        SetTextColor(dc, selected ? th.selection_text : th.text);
                        RECT tr{tx, row_y, tx + s(56), row_y + row_h};
                        DrawTextW(dc, samples[i].text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                    if (tx + s(60) < right_x) {
                        const HGDIOBJ old_f = SelectObject(dc, f_sub ? f_sub : editor->font_sub);
                        SetTextColor(dc, selected && th.high_contrast ? th.selection_text : th.text_secondary);
                        RECT ar{tx + s(60), row_y, right_x, row_y + row_h};
                        DrawTextW(dc, samples[i].ann, -1, &ar, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                }
                // Mini footer
                const int fy = popup.bottom - s(24);
                canvas.fill_rect({popup.left + s(8), fy, popup.right - s(8), fy + 1}, th.separator);
                {
                    const HGDIOBJ old_f = SelectObject(dc, f_sub ? f_sub : editor->font_sub);
                    SetTextColor(dc, th.text_secondary);
                    RECT fl{popup.left + s(10), fy + 1, popup.left + s(64), popup.bottom};
                    DrawTextW(dc, L"1 / 2", -1, &fl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SetTextColor(dc, th.text_muted);
                    RECT fr{popup.left + s(64), fy + 1, popup.right - s(10), popup.bottom};
                    DrawTextW(dc, L"Space 次   PgDn 頁", -1, &fr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(dc, old_f);
                }

                // Right pane: mode badges & font caption
                const int mx = popup.right + pad;
                const int mw = rc.right - mx - pad;
                if (mw > s(80)) {
                    {
                        const HGDIOBJ old_f = SelectObject(dc, editor->font_sub);
                        SetTextColor(dc, th.text_secondary);
                        RECT r{mx, pad + s(4), mx + mw, pad + s(24)};
                        DrawTextW(dc, show_mode ? L"入力モード表示（オン）" : L"入力モード表示（オフ）", -1, &r,
                            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                    constexpr std::array<Mode, 4> modes = {
                        Mode::Hiragana, Mode::Katakana, Mode::FullWidthLatin, Mode::Latin
                    };
                    const int bsz = s(30);
                    const int bgap = s(8);
                    const int by = pad + s(32);
                    const std::uint8_t alpha = show_mode ? 255 : 95;
                    for (std::size_t i = 0; i < modes.size(); ++i) {
                        const int bx = mx + static_cast<int>(i) * (bsz + bgap);
                        if (bx + bsz > rc.right - pad) break;
                        const auto pal = mode_palette(th, modes[i]);
                        const RECT br{bx, by, bx + bsz, by + bsz};
                        canvas.fill_rounded_rect(br, static_cast<float>(s(5)), pal.background, alpha);
                        canvas.stroke_rounded_rect(br, static_cast<float>(s(5)), 1.0f, pal.border, alpha);
                        const HGDIOBJ old_f = SelectObject(dc, f_mode ? f_mode : editor->font_bold);
                        SetTextColor(dc, show_mode ? pal.text : th.text_muted);
                        RECT tr = br;
                        DrawTextW(dc, mode_label(modes[i]), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                    {
                        const HGDIOBJ old_f = SelectObject(dc, editor->font_sub);
                        SetTextColor(dc, th.text_muted);
                        const std::wstring cap = L"フォント: " + font_face;
                        RECT r{mx, by + bsz + s(16), mx + mw, rc.bottom - pad};
                        DrawTextW(dc, cap.c_str(), static_cast<int>(cap.size()), &r,
                            DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        SelectObject(dc, old_f);
                    }
                }
                canvas.present();
            }

            if (f_main) DeleteObject(f_main);
            if (f_sub) DeleteObject(f_sub);
            if (f_badge) DeleteObject(f_badge);
            if (f_mode) DeleteObject(f_mode);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK infobar_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
        return TRUE;
    }
    if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_COMMAND) return SendMessageW(editor->window, msg, wparam, lparam);
    if (msg == WM_GETOBJECT && static_cast<long>(lparam) == UiaRootObjectId && editor->infobar_provider) {
        return UiaReturnRawElementProvider(hwnd, wparam, lparam, editor->infobar_provider.Get());
    }
    if (msg == WM_DESTROY) {
        if (editor->infobar_provider) {
            editor->infobar_provider->disconnect();
            UiaDisconnectProvider(editor->infobar_provider.Get());
            editor->infobar_provider.Reset();
        }
        UiaReturnRawElementProvider(hwnd, 0, 0, nullptr);
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC target = BeginPaint(hwnd, &ps);
        RECT rc{};
        if (target && GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
            const auto& th = editor->theme;
            const auto s = [&](int px) { return editor->scale(px); };
            COLORREF bg = editor->card_bg;
            COLORREF accent = th.notice_accent;
            switch (editor->banner.severity) {
            case InfoSeverity::Success: bg = th.success_bg; accent = th.success_accent; break;
            case InfoSeverity::Warning: bg = th.caution_bg; accent = th.caution_accent; break;
            case InfoSeverity::Error: bg = th.warning_bg; accent = th.warning_accent; break;
            default: break;
            }
            SurfaceCanvas canvas(target, rc.right, rc.bottom);
            if (canvas.valid()) {
                canvas.clear(bg);
                canvas.fill_rect({0, 0, rc.right, 1}, th.separator);
                canvas.fill_rect({0, rc.bottom - 1, rc.right, rc.bottom}, th.separator);
                canvas.fill_rect({0, 1, s(4), rc.bottom - 1}, accent);

                // Status badge dot
                const int dot_sz = s(10);
                const int dot_y = (rc.bottom - dot_sz) / 2;
                canvas.fill_rounded_rect({s(16), dot_y, s(16) + dot_sz, dot_y + dot_sz},
                    static_cast<float>(dot_sz) * 0.5f, accent);

                const HDC dc = canvas.dc();
                SetBkMode(dc, TRANSPARENT);
                const HGDIOBJ old_f = SelectObject(dc, editor->font_body);
                SetTextColor(dc, th.text);
                const int right_pad = !editor->banner.details.empty() ? s(128) : s(16);
                RECT text_rc{s(34), 0, rc.right - right_pad, rc.bottom};
                DrawTextW(dc, editor->banner.summary.c_str(), static_cast<int>(editor->banner.summary.size()),
                    &text_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(dc, old_f);
                canvas.present();
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool confirm_close(Editor& editor) {
    if (!has_pending_changes(editor) && !editor.work) return true;
    editor.confirming_close = true;
    const auto answer = MessageBoxW(editor.window, L"保存していない変更と検査を破棄して閉じますか？",
        L"nskkzime 設定", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    editor.confirming_close = false;
    return answer == IDYES;
}

bool is_setting_control_id(int id) noexcept {
    switch (id) {
    case IDC_CANDIDATE_SHOW_AFTER:
    case IDC_CANDIDATE_KEYS:
    case IDC_UI_FONT:
    case IDC_SHOW_INPUT_MODE:
    case IDC_DYNAMIC_COMPLETION:
    case IDC_COMPLETION_PERIOD:
    case IDC_INPUT_MODE_DURATION:
    case IDC_LEARNING:
    case IDC_INPUT_METHOD:
    case IDC_AZIK_KEYBOARD:
    case IDC_AZIK_KANA_KEY:
    case IDC_AZIK_INITIAL_SHIFT:
    case IDC_CUSTOM_ROMAJI:
    case IDC_ROMAJI_PATH:
    case IDC_STARTUP_IME_OFF:
    case IDC_ZENZ:
    case IDC_MODEL:
    case IDC_RERANK:
    case IDC_RERANK_LEARN:
    case IDC_LEARN_GENERATED:
    case IDC_INPUT_SCOPE_POLICY:
    case IDC_THREADS:
    case IDC_TIMEOUT:
    case IDC_IDLE_SECONDS:
    case IDC_MIN_LENGTH:
    case IDC_RERANK_LIMIT:
    case IDC_SCORE_TIMEOUT:
    case IDC_RERANK_WAIT:
    case IDC_PROMOTE_THRESHOLD:
    case IDC_MAX_GAP:
    case IDC_TSF_LOG:
    case IDC_TSF_LOG_DIRECTORY:
    case IDC_INPUT_LOG:
    case IDC_LOG_DIRECTORY:
        return true;
    default:
        return false;
    }
}

void apply_all_themes(Editor& editor) {
    editor.rebuild_resources();
    apply_window_theme(editor.window, editor.theme);
    apply_control_theme(editor.viewport, editor.theme, false);
    // EnumChildWindows enumerates all descendant controls recursively.
    apply_fonts_and_themes(editor.window, editor);
    update_layout(editor);
}

LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* editor = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    try {
        if (msg == WM_NCCREATE) {
            editor = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            editor->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(editor));
            return TRUE;
        }
        if (!editor) return DefWindowProcW(hwnd, msg, wparam, lparam);

        if (msg == WM_CREATE) {
            editor->dpi = GetDpiForWindow(hwnd);
            if (!editor->dpi) editor->dpi = 96;
            editor->rebuild_resources();
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(editor->small_icon));
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(editor->large_icon));
            apply_window_theme(hwnd, editor->theme);

            editor->nav = CreateWindowExW(WS_EX_CONTROLPARENT, nav_window_class, nullptr,
                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NAV)), editor->instance, editor);
            editor->nav_list = CreateWindowExW(0, L"LISTBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                0, 0, 100, 100, editor->nav, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NAV_LIST)), editor->instance, nullptr);
            for (const wchar_t* title : category_titles) {
                SendMessageW(editor->nav_list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(title));
            }
            SendMessageW(editor->nav_list, LB_SETCURSEL, 0, 0);
            SetWindowSubclass(editor->nav_list, nav_list_proc, nav_list_subclass_id, reinterpret_cast<DWORD_PTR>(editor));
            if (SUCCEEDED(CoCreateInstance(__uuidof(CAccPropServices), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&editor->acc_props)))) {
                editor->acc_props->SetHwndPropStr(editor->nav_list, static_cast<DWORD>(OBJID_CLIENT), CHILDID_SELF, acc_name_prop, L"設定カテゴリ");
            }
            editor->viewport = CreateWindowExW(WS_EX_CONTROLPARENT, viewport_window_class, nullptr,
                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_VSCROLL,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_VIEWPORT)), editor->instance, editor);
            editor->infobar = CreateWindowExW(WS_EX_CONTROLPARENT, infobar_window_class, nullptr,
                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_INFOBAR)), editor->instance, editor);
            editor->infobar_provider.Attach(new InfoBarProvider(editor->infobar));
            editor->details_toggle = make_button(editor->infobar, L"詳細を表示", IDC_DETAILS_TOGGLE, *editor, ButtonKind::Expander);
            ShowWindow(editor->details_toggle, SW_HIDE);

            editor->report_edit = make_edit(hwnd, IDC_REPORT, ES_READONLY, true);
            SendMessageW(editor->report_edit, EM_SETLIMITTEXT, 65535, 0);
            ShowWindow(editor->report_edit, SW_HIDE);

            editor->btn_check = make_button(hwnd, L"検査する(&V)", IDC_CHECK, *editor, ButtonKind::Secondary);
            editor->btn_reload = make_button(hwnd, L"再読込(&O)", IDC_RELOAD, *editor, ButtonKind::Secondary);
            editor->btn_save = make_button(hwnd, L"保存(&S)", IDOK, *editor, ButtonKind::Primary);
            editor->btn_close = make_button(hwnd, L"閉じる", IDCANCEL, *editor, ButtonKind::Secondary);

            create_pages(*editor);
            apply_all_themes(*editor);
            reload(*editor);
            SendMessageW(hwnd, WM_CHANGEUISTATE, MAKEWPARAM(UIS_INITIALIZE, 0), 0);
            return 0;
        }
        if (msg == WM_GETMINMAXINFO) {
            auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
            info->ptMinTrackSize.x = editor->scale(720);
            info->ptMinTrackSize.y = editor->scale(500);
            return 0;
        }
        if (msg == WM_SIZE) {
            update_layout(*editor);
            return 0;
        }
        if (msg == WM_ERASEBKGND) {
            RECT rc{};
            if (GetClientRect(hwnd, &rc)) FillRect(reinterpret_cast<HDC>(wparam), &rc, editor->br_page);
            return 1;
        }
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            const HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            if (dc && GetClientRect(hwnd, &rc)) {
                FillRect(dc, &rc, editor->br_page);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        if (msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLOREDIT) {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc, editor->theme.text);
            SetBkColor(dc, editor->input_bg);
            return reinterpret_cast<LRESULT>(editor->br_input);
        }
        if (msg == WM_SETTINGCHANGE || msg == WM_THEMECHANGED || msg == WM_SYSCOLORCHANGE) {
            apply_all_themes(*editor);
            return 0;
        }
        if (msg == WM_DPICHANGED) {
            editor->dpi = HIWORD(wparam);
            if (!editor->dpi) editor->dpi = 96;
            const auto* suggested = reinterpret_cast<const RECT*>(lparam);
            if (suggested) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                    suggested->right - suggested->left, suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            apply_all_themes(*editor);
            refresh_dictionary_list(*editor, static_cast<int>(SendDlgItemMessageW(
                editor->page(SettingsCategory::Dictionaries), IDC_DICTIONARIES, LB_GETCURSEL, 0, 0)));
            refresh_off_key_list(*editor, static_cast<int>(SendDlgItemMessageW(
                editor->page(SettingsCategory::Input), IDC_OFF_KEY_EXCLUSIONS, LB_GETCURSEL, 0, 0)));
            return 0;
        }
        if (msg == WM_TIMER && wparam == validation_timer_id) {
            finish_validation(*editor);
            return 0;
        }
        if (msg == WM_DROPFILES) {
            handle_drop_files(*editor, reinterpret_cast<HDROP>(wparam));
            return 0;
        }
        if (msg == WM_CLOSE) {
            if (confirm_close(*editor)) {
                KillTimer(hwnd, validation_timer_id);
                DestroyWindow(hwnd);
            }
            return 0;
        }
        if (msg == WM_DESTROY) {
            KillTimer(hwnd, validation_timer_id);
            if (editor->acc_props && editor->nav_list) {
                const MSAAPROPID prop = acc_name_prop;
                editor->acc_props->ClearHwndProps(editor->nav_list, static_cast<DWORD>(OBJID_CLIENT), CHILDID_SELF, &prop, 1);
            }
            editor->acc_props.Reset();
            PostQuitMessage(0);
            return 0;
        }
        if (msg == WM_COMMAND) {
            const int id = LOWORD(wparam);
            const int code = HIWORD(wparam);
            if (id == IDCANCEL && code == BN_CLICKED) {
                SendMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            if (id == IDC_DETAILS_TOGGLE && code == BN_CLICKED) {
                if (!editor->banner.details.empty()) {
                    editor->details_expanded = !editor->details_expanded;
                    SetWindowTextW(editor->details_toggle, editor->details_expanded ? L"詳細を隠す" : L"詳細を表示");
                    update_expander_state(editor->details_toggle, editor->details_expanded);
                    update_layout(*editor);
                }
                return 0;
            }
            if (id == IDC_ADVANCED_TOGGLE && code == BN_CLICKED) {
                editor->advanced_expanded = !editor->advanced_expanded;
                update_expander_state(editor->handles.btn_adv_toggle, editor->advanced_expanded);
                update_layout(*editor);
                return 0;
            }
            if (id == IDC_OPEN_DICT_GUI && code == BN_CLICKED) {
                open_dictionary_gui(*editor);
                return 0;
            }
            if (id == IDC_OPEN_CONFIG_FOLDER && code == BN_CLICKED) {
                open_config_folder(*editor);
                return 0;
            }
            if (id == IDC_RELOAD && code == BN_CLICKED) {
                if (editor->work) return 0;
                bool proceed = !has_pending_changes(*editor);
                if (!proceed) {
                    editor->confirming_close = true;
                    proceed = MessageBoxW(hwnd, L"編集中の変更を破棄して読み込み直しますか？", L"nskkzime 設定",
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
                    editor->confirming_close = false;
                }
                if (proceed) reload(*editor);
                return 0;
            }
            if (id == IDOK && code == BN_CLICKED) {
                start_validation(*editor, true);
                return 0;
            }
            if (id == IDC_CHECK && code == BN_CLICKED) {
                start_validation(*editor, false);
                return 0;
            }
            if (code == EN_SETFOCUS || code == CBN_SETFOCUS || code == LBN_SETFOCUS) {
                ensure_control_visible(*editor, reinterpret_cast<HWND>(lparam));
                return 0;
            }
            if (!editor->work && editor->valid && !editor->loading) {
                if (code == BN_CLICKED &&
                    (id == IDC_ADD || id == IDC_ROMAJI_BROWSE || id == IDC_MODEL_BROWSE ||
                     id == IDC_LOG_BROWSE || id == IDC_TSF_LOG_BROWSE || id == IDC_OFF_KEY_BROWSE)) {
                    browse(*editor, id);
                } else if ((id == IDC_DOWNLOAD_DICTIONARY || id == IDC_DOWNLOAD_MODEL) && code == BN_CLICKED) {
                    download_to_editor(*editor, id == IDC_DOWNLOAD_DICTIONARY ? DownloadAsset::Dictionary : DownloadAsset::Model);
                } else if (id == IDC_OFF_KEY_ADD && code == BN_CLICKED) {
                    add_off_keys(*editor, {get_item_text(editor->page(SettingsCategory::Input), IDC_OFF_KEY_NAME)});
                } else if (id == IDC_OFF_KEY_REMOVE && code == BN_CLICKED) {
                    remove_off_key(*editor);
                } else if ((id == IDC_REMOVE || id == IDC_UP || id == IDC_DOWN) && code == BN_CLICKED) {
                    reorder_dictionary(*editor, id);
                } else if (id == IDC_OFF_KEY_NAME && code == EN_CHANGE) {
                    update_enabled(*editor);
                } else if ((id == IDC_DICTIONARIES || id == IDC_OFF_KEY_EXCLUSIONS) && code == LBN_SELCHANGE) {
                    update_enabled(*editor);
                } else if (is_setting_control_id(id) &&
                           (code == BN_CLICKED || code == EN_CHANGE || code == CBN_SELCHANGE)) {
                    mark_dirty(*editor);
                }
            }
            return 0;
        }
    } catch (const std::exception& error) {
        if (msg == WM_CREATE) return -1;
        if (editor) {
            set_banner(*editor, make_info_banner(InfoSeverity::Error, L"操作を完了できませんでした。",
                wide_message(error.what()), true), true);
            update_enabled(*editor);
        }
    } catch (...) {
        if (msg == WM_CREATE) return -1;
        if (editor) {
            set_banner(*editor, make_info_banner(InfoSeverity::Error, L"操作を完了できませんでした。"), true);
        }
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool register_classes(HINSTANCE instance) {
    const auto reg = [&](const wchar_t* name, WNDPROC proc) {
        WNDCLASSW cls{};
        cls.style = CS_HREDRAW | CS_VREDRAW;
        cls.lpfnWndProc = proc;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.lpszClassName = name;
        return RegisterClassW(&cls) != 0;
    };
    return reg(main_window_class, main_proc) &&
           reg(nav_window_class, nav_proc) &&
           reg(viewport_window_class, viewport_proc) &&
           reg(page_window_class, page_proc) &&
           reg(preview_window_class, preview_proc) &&
           reg(infobar_window_class, infobar_proc);
}

bool should_scroll_viewport_on_wheel(const Editor& editor, HWND target, POINT screen_pt) noexcept {
    if (!editor.viewport || !IsWindowVisible(editor.viewport)) return false;
    RECT vp{};
    if (!GetWindowRect(editor.viewport, &vp) || !PtInRect(&vp, screen_pt)) return false;
    if (target) {
        if (is_combolbox_class(target)) return false;
        if (is_listbox_class(target)) {
            SCROLLINFO si{sizeof(si), SIF_RANGE | SIF_PAGE};
            if (GetScrollInfo(target, SB_VERT, &si) && si.nPage > 0 && static_cast<int>(si.nPage) <= si.nMax) return false;
        }
        if (is_combobox_class(target) && SendMessageW(target, CB_GETDROPPEDSTATE, 0, 0)) return false;
        const HWND parent = GetParent(target);
        if (parent && is_combobox_class(parent) && SendMessageW(parent, CB_GETDROPPEDSTATE, 0, 0)) return false;
    }
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_cmd) {
    int count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments) return 2;

    Editor editor;
    editor.instance = instance;
    try {
        if (count == 1) {
            editor.file = settings_file_path();
        } else if (count == 3 && std::wstring_view(arguments[1]) == L"--config" &&
                   std::filesystem::path(arguments[2]).is_absolute()) {
            editor.file = arguments[2];
        } else {
            throw std::invalid_argument("nskkzime_settings.exe [--config 絶対パス]");
        }
    } catch (const std::exception& error) {
        LocalFree(arguments);
        MessageBoxW(nullptr, wide_message(error.what()).c_str(), L"nskkzime 設定", MB_OK | MB_ICONERROR);
        return 2;
    }
    LocalFree(arguments);

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_UPDOWN_CLASS};
    InitCommonControlsEx(&controls);

    if (FAILED(LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_NSKKZIME), LIM_SMALL, &editor.small_icon)) ||
        FAILED(LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_NSKKZIME), LIM_LARGE, &editor.large_icon)) ||
        !register_classes(instance)) {
        CoUninitialize();
        return 2;
    }

    const UINT sys_dpi = GetDpiForSystem();
    const int init_w = MulDiv(900, static_cast<int>(sys_dpi ? sys_dpi : 96), 96);
    const int init_h = MulDiv(680, static_cast<int>(sys_dpi ? sys_dpi : 96), 96);
    const HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, main_window_class, L"nskkzime 設定",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, init_w, init_h,
        nullptr, nullptr, instance, &editor);
    if (!window) {
        CoUninitialize();
        return 2;
    }

    ShowWindow(window, show_cmd ? show_cmd : SW_SHOWNORMAL);
    UpdateWindow(window);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_MOUSEWHEEL) {
            const POINT pt{GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
            if (should_scroll_viewport_on_wheel(editor, msg.hwnd, pt)) {
                const int delta = GET_WHEEL_DELTA_WPARAM(msg.wParam);
                const int scaled = delta * editor.scale(48) + editor.wheel_remainder;
                const int px = scaled / WHEEL_DELTA;
                editor.wheel_remainder = scaled % WHEEL_DELTA;
                if (px != 0) {
                    const auto idx = static_cast<std::size_t>(editor.active_category);
                    scroll_viewport_to(editor, editor.page_scroll[idx] - px);
                }
                continue;
            }
        }
        if (msg.message == WM_KEYDOWN) {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if (ctrl && !shift && !alt && msg.wParam == 'S') {
                if (editor.valid && !editor.work) {
                    SendMessageW(window, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                }
                continue;
            }
            if (!ctrl && !shift && !alt && msg.wParam == VK_F5) {
                if (!editor.work) {
                    SendMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_RELOAD, BN_CLICKED), 0);
                }
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                const HWND focus = GetFocus();
                const HWND focus_parent = focus ? GetParent(focus) : nullptr;
                const bool combo_open = (focus && is_combobox_class(focus) && SendMessageW(focus, CB_GETDROPPEDSTATE, 0, 0)) ||
                    (focus_parent && is_combobox_class(focus_parent) && SendMessageW(focus_parent, CB_GETDROPPEDSTATE, 0, 0));
                if (!combo_open) {
                    SendMessageW(window, WM_CLOSE, 0, 0);
                    continue;
                }
            }
            if (msg.wParam == VK_RETURN) {
                const HWND off_edit = GetDlgItem(editor.page(SettingsCategory::Input), IDC_OFF_KEY_NAME);
                if (GetFocus() == off_edit && editor.valid && !editor.work && !get_text(off_edit).empty()) {
                    SendMessageW(window, WM_COMMAND, MAKEWPARAM(IDC_OFF_KEY_ADD, BN_CLICKED), 0);
                    continue;
                }
            }
        }
        if (!IsDialogMessageW(window, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CoUninitialize();
    return 0;
}

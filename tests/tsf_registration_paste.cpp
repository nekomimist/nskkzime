#include "candidate_ui.h"
#include "dictionary_wait.h"
#include "isolated_settings.h"
#include "learning_ipc.h"
#include "registration_clipboard.h"
#include "runtime_dictionary.h"
#include "tsf_test_host.h"
#include <iostream>

namespace nskkzime::windows {
HINSTANCE module_instance = GetModuleHandleW(nullptr);
std::atomic<long> module_objects{0}, server_locks{0};
// Substitute only the OS clipboard. Key routing, UTF-16 decoding and edits use the product code.
std::wstring clipboard_text;
const wchar_t* clipboard_error = nullptr;
std::function<void()> on_read;
unsigned clipboard_reads = 0;
const wchar_t* read_registration_clipboard(std::wstring& text) {
    ++clipboard_reads;
    if (on_read) on_read();
    text = clipboard_text;
    return clipboard_error;
}
}
using namespace nskkzime::windows;
using Microsoft::WRL::ComPtr;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

void exercise() {
    ComPtr<ITfTextInputProcessorEx> ime;
    check(create_text_service(IID_PPV_ARGS(&ime)) == S_OK, "create service");
    ComPtr<test_host::Manager> host; host.Attach(new test_host::Manager);
    ComPtr<test_host::Context> field; field.Attach(new test_host::Context);
    field->active_view.Attach(new test_host::ContextView); host->focused_document = field->document_manager;
    check(ime->ActivateEx(host.Get(), 1, 0) == S_OK, "activate");
    wait_for_dictionary(runtime_dictionary_ready);
    ComPtr<ITfKeyEventSink> keys; ime.As(&keys);
    const auto key = [&](WPARAM code, bool shift = false, bool ctrl = false) {
        BYTE keyboard[256]{};
        if (shift) keyboard[VK_SHIFT] = keyboard[VK_LSHIFT] = 0x80;
        if (ctrl) keyboard[VK_CONTROL] = keyboard[VK_LCONTROL] = 0x80;
        SetKeyboardState(keyboard);
        const auto scan = static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(code), MAPVK_VK_TO_VSC)) << 16;
        BOOL first = FALSE, eaten = FALSE;
        const auto reads = clipboard_reads;
        keys->OnTestKeyDown(field.Get(), code, scan, &first);
        keys->OnTestKeyDown(field.Get(), code, scan, &eaten);
        check(first == eaten && clipboard_reads == reads, "preflight changed key ownership or read clipboard");
        if (eaten) {
            keys->OnKeyDown(field.Get(), code, scan, &eaten);
            BOOL up = FALSE; keys->OnKeyUp(field.Get(), code, scan, &up);
            check(eaten && up, "registration key escaped to application");
        }
        return eaten != FALSE;
    };
    const auto type = [&](std::string_view text) {
        for (const auto ch : text) {
            const auto vk = VkKeyScanExW(ch, GetKeyboardLayout(0));
            check(key(LOBYTE(vk), (HIBYTE(vk) & 1) != 0), "typing");
        }
    };
    const auto shown = [&](std::wstring_view text) {
        BSTR description = nullptr;
        check(host->ui && host->ui->GetDescription(&description) == S_OK, "missing registration UI");
        const bool found = std::wstring_view(description, SysStringLen(description)).find(text) != std::wstring_view::npos;
        SysFreeString(description); return found;
    };
    const auto paste = [&] { check(key('V', false, true), "registration declined Ctrl+V"); };
    type("/draft"); key(VK_SPACE); type("Nihon"); key(VK_SPACE);
    const auto writes = field->doc->writes;
    clipboard_text = L"a\tb"; paste();
    check(shown(L"改行や制御文字") && shown(L"▼日本"), "invalid paste changed candidate or omitted reason");
    field->reject_session = true; paste(); field->reject_session = false;
    check(shown(L"貼り付けできません") && shown(L"▼日本"), "refused edit discarded draft");
    clipboard_error = L"クリップボードを開けません"; paste();
    check(shown(clipboard_error) && shown(L"▼日本"), "unavailable clipboard discarded draft");
    clipboard_error = nullptr;
    clipboard_text.assign(1, static_cast<wchar_t>(0xd800)); paste();
    check(shown(L"テキストの形式") && shown(L"▼日本"), "invalid UTF-16 changed selection");
    clipboard_text = L"OpenAI😀\r\n"; paste();
    check(shown(L"日本OpenAI😀") && field->doc->text == L"draft" && field->doc->writes == writes, "paste edited host or reran conversion");
    key(VK_RETURN);
    check(field->doc->text == L"日本OpenAI😀" && !host->ui, "Enter did not commit pasted draft");
    check(!key('V', false, true), "ordinary Ctrl+V intercepted");

    type("/private"); key(VK_SPACE);
    const auto reads = clipboard_reads;
    field->input_scope = IS_PRIVATE; paste();
    check(shown(L"単語登録を中止しました") && field->doc->text == L"日本OpenAI😀private", "paste into protected field");
    check(clipboard_reads == reads, "protected field read clipboard");
    field->input_scope = IS_DEFAULT; key(VK_ESCAPE);
    type("/late"); key(VK_SPACE);
    on_read = [&] { field->input_scope = IS_PASSWORD; };
    paste(); on_read = {};
    check(shown(L"単語登録を中止しました") && !shown(L"OpenAI"), "scope change during clipboard read leaked paste");
    field->input_scope = IS_DEFAULT; key(VK_ESCAPE);
    type("/focus"); key(VK_SPACE);
    on_read = [&] { keys->OnSetFocus(FALSE); };
    paste(); on_read = {}; field->pump();
    check(!host->ui && field->doc->text.ends_with(L"focus"), "focus loss during clipboard read redirected paste");
    ime->Deactivate(); field->pump();
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto root = std::filesystem::current_path() / ("tsf-paste-" + learning_client_id());
    int result = 1;
    try {
        use_isolated_settings(root, "learning=on\ndictionary=" + settings_path(argv[1]) + "\n");
        check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM initialization");
        exercise();
        CoUninitialize();
        result = 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
    std::error_code ignored; std::filesystem::remove_all(root, ignored);
    return result;
}

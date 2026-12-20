#include "dictionary_wait.h"
#include "runtime_dictionary.h"
#include "candidate_ui.h"
#include "learning_ipc.h"
#include "tsf_test_host.h"
#include "settings_file.h"
#include "isolated_settings.h"
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace nskkzime::windows {
HINSTANCE module_instance = nullptr;
std::atomic<long> module_objects{0};
std::atomic<long> server_locks{0};
}
using namespace nskkzime::windows;
using Microsoft::WRL::ComPtr;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Session {
    ComPtr<ITfTextInputProcessorEx> service;
    ComPtr<ITfKeyEventSink> keys;
    ComPtr<test_host::Manager> host;
    ComPtr<test_host::Context> context;
    Session() {
        check(SUCCEEDED(create_text_service(IID_PPV_ARGS(&service))), "create service failed");
        service.As(&keys); host.Attach(new test_host::Manager); context.Attach(new test_host::Context);
        check(SUCCEEDED(service->ActivateEx(host.Get(), 1, 0)), "activation failed"); wait_for_dictionary(nskkzime::windows::runtime_dictionary_ready);
    }
    ~Session() { service->Deactivate(); context->pump(); }
    bool send_key(WPARAM code, bool shift = false, bool control = false) {
        BYTE state[256]{};
        if (shift) state[VK_SHIFT] = state[VK_LSHIFT] = 0x80;
        if (control) state[VK_CONTROL] = state[VK_LCONTROL] = 0x80;
        SetKeyboardState(state);
        const auto scan = static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(code), MAPVK_VK_TO_VSC)) << 16;
        BOOL eaten = FALSE; keys->OnTestKeyDown(context.Get(), code, scan, &eaten);
        if (eaten) keys->OnKeyDown(context.Get(), code, scan, &eaten);
        BOOL up = FALSE; keys->OnKeyUp(context.Get(), code, scan, &up);
        return eaten != FALSE;
    }
    void key(WPARAM code, bool shift = false) {
        check(send_key(code, shift), "test key was not consumed");
    }
    void type(std::string_view text) {
        for (const char ch : text) {
            const auto vk = VkKeyScanExW(static_cast<wchar_t>(ch), GetKeyboardLayout(0));
            check(vk != -1 && !(HIBYTE(vk) & 6), "test character unavailable");
            key(LOBYTE(vk), (HIBYTE(vk) & 1) != 0);
        }
    }
    ComPtr<CandidateList> snapshot() {
        check(host->ui != nullptr, "candidate snapshot missing");
        // This test links the concrete adapter, so both normal/registration UI
        // snapshots have a known type without exposing a test COM interface.
        return ComPtr<CandidateList>(static_cast<CandidateList*>(host->ui.Get()));
    }
    void convert() { type("Kanji"); key(VK_SPACE); }
    void expect_completion(std::wstring_view expected) {
        const auto list = snapshot();
        BOOL shown = FALSE;
        check(list->kind() == PopupKind::Completion && list->IsShown(&shown) == S_OK && shown, "preview not visible");
        BSTR description = nullptr;
        check(list->GetDescription(&description) == S_OK, "preview missing description");
        const bool match = expected == description;
        SysFreeString(description);
        check(match, "wrong completion or reading");
    }
};
template<class F> void until(F predicate) {
    const auto end = GetTickCount64() + 7000;
    do { try { if (predicate()) return; } catch (...) {} Sleep(25); } while (GetTickCount64() < end);
    throw std::runtime_error("click learning did not reach the helper");
}
void completion_tests(const std::filesystem::path& root) {
    const auto dict = root / L"words.skk";
    const auto config = use_isolated_settings(root, "dictionary=" + settings_path(dict) + "\ndynamic-completion=on\n");
    std::ofstream(dict, std::ios::binary) << "かぎ /鍵/鉤/\nけち /吝/\nけつい /決意/\nけもの /獣/\n";
    const auto file = root / L"user-dictionary.nskkdb";
    {
        Session s;
        s.context->active_view.Attach(new test_host::ContextView);
        s.host->show_ui = TRUE;
        s.type("K");
        check(!s.host->ui, "read-only dictionary leaked into previews");
        s.key(VK_ESCAPE);
        for (const auto word : {"Keti", "Ketui", "Kemono", "Kagi"}) {
            s.type(word); s.key(VK_SPACE); s.key(VK_RETURN);
        }
        s.type("K"); s.expect_completion(L"鍵　かぎ");
        s.type("e"); s.expect_completion(L"獣　けもの");
        s.type("t"); s.expect_completion(L"決意　けつい");
        const auto writes = s.context->doc->writes;
        s.key(VK_TAB); s.expect_completion(L"吝　けち");
        check(s.context->doc->writes == writes && s.context->doc->text.ends_with(L"けt"), "cycling rewrote preedit");
        s.key(VK_TAB, true); s.expect_completion(L"決意　けつい");
        s.context->doc->reject_write = true;
        check(!s.send_key('N', false, true), "failed preview confirmation consumed Ctrl+N");
        s.context->doc->reject_write = false;
        check(s.send_key('N', false, true) && !s.host->ui && s.context->composition->ended &&
            s.context->doc->text.ends_with(L"鍵決意"), "Ctrl+N did not confirm preview");
        s.type("K."); check(s.context->doc->text.ends_with(L"決意決意"), "period did not use recent reading");
        s.type("Konpyu-ta-qK"); s.expect_completion(L"コンピューター　こんぴゅーたー");
        s.type("."); check(s.context->doc->text.ends_with(L"コンピューターコンピューター"), "katakana preview failed");
        s.type("K"); s.context->input_scope = IS_PRIVATE; s.context->notify();
        check(!s.host->ui, "private scope retained preview");
        s.type("e"); check(!s.host->ui, "private field exposed history");
        s.type("imemoq");
        s.context->input_scope = IS_DEFAULT;
        s.type("K"); s.expect_completion(L"コンピューター　こんぴゅーたー");
        s.key(VK_ESCAPE);
        s.host->show_ui = FALSE;
        s.type("Ke"); s.type(".");
        check(s.context->doc->text.ends_with(L"け。"), "hidden preview consumed punctuation");
        s.key(VK_ESCAPE);
        s.type("K"); check(!s.send_key(VK_TAB), "hidden preview consumed Tab");
        s.context->pump();
        s.type("K"); check(!s.send_key('N', false, true), "hidden preview consumed Ctrl+N");
        s.context->pump();
        until([&] { return read_user_dictionary(file).revision() == 6; });
        check(read_user_dictionary(file).lookup({U"こんぴゅーたー"}).empty(), "kana history changed conversions");
    }
    auto settings = read_settings(config);
    settings.ui.completion_period = false;
    save_settings(config, settings);
    {
        Session s;
        s.context->active_view.Attach(new test_host::ContextView);
        s.host->show_ui = TRUE;
        // The saved dictionary loads asynchronously in a new service. Only
        // persisted words should return, without any new conversion or learning.
        until([&] {
            s.type("Ka");
            if (s.host->ui) return true;
            s.key(VK_ESCAPE);
            return false;
        });
        s.expect_completion(L"鍵　かぎ");
        s.key(VK_ESCAPE);
        s.type("Ko"); check(!s.host->ui, "katakana history survived a new session");
        s.key(VK_ESCAPE);
        s.type("NyuuryokuqN"); s.expect_completion(L"ニュウリョク　にゅうりょく");
        s.type("."); check(s.context->doc->text.ends_with(L"ん。"), "disabled period committed preview");
        s.key(VK_ESCAPE);
        // Resolve recent readings against the current first candidate, including
        // a pending deletion that may not have reached the file yet.
        s.type("Kagi"); s.key(VK_SPACE); s.key('2');
        s.type("K"); s.expect_completion(L"鉤　かぎ");
        s.type("agi"); s.key(VK_SPACE); s.type("Xyes"); s.key(VK_RETURN);
        s.key(VK_ESCAPE);
        s.type("K"); s.expect_completion(L"鍵　かぎ");
        s.context->input_scope = IS_NUMERIC_PIN;
        check(!s.send_key('N', false, true) && !s.host->ui && s.context->doc->text.ends_with(L"k"),
              "scope change before confirmation leaked preview");
        until([&] { return read_user_dictionary(file).revision() == 8; });
    }
    settings.learning = false;
    save_settings(config, settings);
    {
        Session s;
        s.context->active_view.Attach(new test_host::ContextView);
        s.host->show_ui = TRUE;
        s.type("Konpyu-ta-qK");
        check(!s.host->ui, "learning off exposed a saved word or collected kana history");
    }
}
void candidate_settings_tests(const std::filesystem::path& root) {
    const auto dictionary = root / L"candidate-settings.skk", config = root / L"candidate-settings.ini";
    { std::ofstream file(dictionary, std::ios::binary);
      file << "こうほ /候補一/候補二/候補三/候補四/候補五/候補六/候補七/候補八/候補九/\nかk /書/描/掻/\n"; }
    AppSettings settings{{dictionary}, false}; settings.candidates = {3, CandidateKeys::Asdfjkl};
    settings.ui.font = L"Meiryo";
    save_settings(config, settings);
    SetEnvironmentVariableW(L"NSKKZIME_CONFIG", config.c_str());
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE);
        check(!s.host->ui && s.context->doc->text == L"候補一", "first conversion showed delayed list");
        for (int i = 0; i < 4; ++i) { BOOL eaten = FALSE; s.keys->OnTestKeyDown(s.context.Get(), VK_SPACE, 0, &eaten); check(eaten && !s.host->ui, "preflight advanced candidate display"); }
        s.key(VK_SPACE); check(!s.host->ui && s.context->doc->text == L"候補二", "second conversion showed delayed list");
        s.context->doc->reject_write = true;
        BOOL eaten = TRUE; s.keys->OnKeyDown(s.context.Get(), VK_SPACE, 0, &eaten);
        check(!eaten && !s.host->ui && s.context->doc->text == L"候補二", "failed edit advanced list count");
        s.context->doc->reject_write = false; s.key(VK_SPACE);
        check(s.host->ui && s.context->doc->text == L"候補三" && s.snapshot()->keys() == CandidateKeys::Asdfjkl, "third conversion did not show letter list");
        check(s.snapshot()->font_face() == settings.ui.font, "saved UI font did not reach the TSF candidate popup");
        s.type("x"); check(s.host->ui && s.context->doc->text == L"候補二", "previous candidate hid opened list");
        s.type("a"); check(s.context->doc->text == L"候補一" && !s.host->ui && s.context->composition->ended, "A row was not selected");
        s.type("Kouho"); s.key(VK_SPACE); check(!s.host->ui, "new conversion inherited list count");
        s.type("desu"); check(s.context->doc->text == L"候補一候補一です", "hidden letter shortcuts intercepted continuation");
    }
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE); s.key(VK_SPACE); s.key(VK_SPACE); s.type("1");
        check(s.context->doc->text == L"候補三1" && !s.host->ui, "letter mode still selected with digits");
    }
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE); s.key(VK_NEXT);
        check(s.host->ui && s.context->doc->text == L"候補八", "PageDown did not reveal delayed list");
        s.type("l"); check(s.context->doc->text == L"候補八" && !s.context->composition->ended, "missing last-page letter committed or leaked");
        s.type("s"); check(s.context->doc->text == L"候補九" && s.context->composition->ended, "letter selection ignored page offset");
    }
    {
        Session s; s.type("KaKu"); check(!s.host->ui && s.context->doc->text == L"書く", "automatic okuri displayed early");
        s.key(VK_SPACE); check(!s.host->ui, "okuri second conversion displayed early"); s.key(VK_SPACE);
        check(s.host->ui && s.context->doc->text == L"掻く", "okuri count did not include automatic conversion");
        s.type("s"); check(s.context->doc->text == L"描く", "letter shortcut lost okuri");
    }
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE); s.key(VK_SPACE); s.key(VK_SPACE); s.key(VK_ESCAPE); s.key(VK_SPACE);
        check(!s.host->ui && s.context->doc->text == L"候補一", "cancel did not reset list delay");
        s.key(VK_RETURN); check(!s.host->ui && s.context->composition->ended, "hidden candidate could not commit with Enter");
    }
    settings.candidates.keys = CandidateKeys::Numbers; save_settings(config, settings);
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE); s.type("2");
        check(s.context->doc->text == L"候補一2", "hidden number selected an invisible row");
    }
    settings.candidates = {}; save_settings(config, settings);
    {
        Session s; s.type("Kouho"); s.key(VK_SPACE); check(s.host->ui != nullptr, "default stopped showing first list");
        s.type("2"); check(s.context->doc->text == L"候補二", "default numeric shortcut changed");
    }
    {
        // Pending wheel steps accumulate while TSF edit execution is queued,
        // and discard cleanly on cancel, field switch, or click confirmation.
        Session s; s.type("Kouho");
        for (int i = 0; i < 6; ++i) s.key(VK_SPACE); // Reach 6th candidate ("候補六", index 5).
        check(s.context->doc->text == L"候補六" && s.host->ui, "setup did not reach 6th candidate");
        auto list = s.snapshot();
        list->request_step(1);
        list->request_step(1);
        check(s.context->queued.size() == 1, "back-to-back wheel scrolls queued multiple edits");
        s.context->pump();
        check(s.context->doc->text == L"候補八" && s.host->ui, "pending wheel scroll lost second step before edit");

        s.snapshot()->request_step(-2); s.context->pump();
        check(s.context->doc->text == L"候補六" && s.host->ui, "multi-notch wheel scroll did not move 2 rows");

        // Opposite pending scrolls cancel out without changing selection.
        list = s.snapshot();
        list->request_step(1); list->request_step(-1); s.context->pump();
        check(s.context->doc->text == L"候補六" && s.host->ui, "canceling pending wheel scrolls changed selection");

        // Click confirmation overrides a pending wheel step.
        list = s.snapshot();
        list->request_step(1);
        list->request_selection(0);
        s.context->pump();
        check(s.context->doc->text == L"候補一" && !s.host->ui && s.context->composition->ended,
            "click confirmation did not override pending wheel step");
    }
    {
        // Field switch discards pending wheel scroll without touching old or new field.
        Session s; s.type("Kouho"); s.key(VK_SPACE);
        auto old = s.context;
        s.snapshot()->request_step(2);
        s.context.Attach(new test_host::Context);
        s.type("KaKu");
        old->pump();
        check(old->doc->text == L"候補一" && s.context->doc->text == L"書く",
            "pending wheel scroll survived field switch");
    }
    {
        // Canceling conversion discards pending wheel scroll.
        Session s; s.type("Kouho"); s.key(VK_SPACE);
        s.snapshot()->request_step(2);
        s.key(VK_ESCAPE); s.key(VK_ESCAPE);
        s.context->pump();
        check(s.context->doc->text.empty() && !s.host->ui, "pending wheel scroll survived cancel");
    }
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto root = std::filesystem::current_path() / ("tsf-click-" + learning_client_id());
    use_isolated_settings(root, "learning=on\ndictionary=" + settings_path(argv[1]) + "\n");
    const auto file = root / L"user-dictionary.nskkdb";
    BYTE previous[256]{}; GetKeyboardState(previous); CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int result = 1;
    try {
        {
            Session s; s.convert(); auto list = s.snapshot();
            list->request_selection(99); check(s.context->queued.empty(), "invalid click queued an edit");
            list->request_selection(1); list->request_selection(1);
            check(s.context->queued.size() == 1 && s.context->doc->text == L"漢字", "click edited early or queued twice");
            s.key(VK_SPACE); s.context->pump();
            check(s.context->doc->text == L"感じ" && !s.context->composition->ended, "stale click committed after key input");
        }
        {
            Session s; s.convert(); s.snapshot()->request_selection(1);
            s.key(VK_ESCAPE); s.key(VK_ESCAPE); s.context->pump();
            check(s.context->doc->text.empty() && !s.host->ui, "canceled click reappeared");
        }
        {
            Session s; s.convert(); auto old = s.context; auto list = s.snapshot(); list->request_selection(1);
            s.context.Attach(new test_host::Context); s.type("KaKu"); old->pump();
            check(old->doc->text == L"漢字" && s.context->doc->text == L"書く" && !s.context->composition->ended,
                "delayed click changed another field");
            list->request_selection(0); check(old->queued.empty(), "closed snapshot queued work");
        }
        {
            Session s; s.convert(); s.snapshot()->request_selection(1);
            s.context->doc->replace(0, 2, L"外部編集"); s.context->pump();
            check(s.context->doc->text == L"外部編集" && !s.host->ui, "click overwrote external edit");
        }
        {
            Session s; s.convert(); s.snapshot()->request_selection(1); s.context->readonly = true; s.context->pump();
            check(s.context->doc->text == L"漢字" && !s.context->composition->ended, "click edited a readonly field");
        }
        {
            Session s; s.convert(); auto list = s.snapshot(); list->request_selection(1);
            s.context->layout->OnLayoutChange(s.context.Get(), TF_LC_DESTROY, nullptr); s.context->pump();
            check(s.context->doc->text == L"漢字" && !s.context->composition->ended, "destroyed layout accepted old click");
        }
        {
            Session s; s.convert(); auto list = s.snapshot(); list->request_selection(1);
            s.service->Deactivate(); s.context->pump(); list->request_selection(1);
            check(s.context->doc->text == L"漢字" && !s.host->ui && s.context->queued.empty(), "deactivated service received click");
            check(SUCCEEDED(s.service->ActivateEx(s.host.Get(), 1, 0)), "reactivation failed"); wait_for_dictionary(nskkzime::windows::runtime_dictionary_ready);
            s.convert(); list->request_selection(1); check(s.context->queued.empty(), "old endpoint affected new activation");
        }
        {
            Session s; s.convert(); auto list = s.snapshot();
            s.context->reject_session = true; list->request_selection(1); check(s.context->queued.empty(), "refused click queued");
            s.context->reject_session = false; s.context->doc->reject_write = true;
            list->request_selection(1); s.context->pump();
            check(s.context->doc->text == L"漢字" && !s.context->composition->ended, "failed click changed selection");
            s.context->doc->reject_write = false; s.context->input_scope = IS_PRIVATE;
            list->request_selection(1); s.context->pump();
            check(s.context->doc->text == L"感じ" && s.context->composition->ended && !s.host->ui, "click retry failed");
        }
        {
            Session s; s.type("/draft"); s.key(VK_SPACE); s.type("Nihon"); s.key(VK_SPACE);
            s.snapshot()->request_selection(0); s.context->pump();
            BSTR text = nullptr; s.host->ui->GetDescription(&text);
            const bool settled = text && std::wstring_view(text).find(L"日本") != std::wstring_view::npos &&
                std::wstring_view(text).find(L"▼") == std::wstring_view::npos;
            SysFreeString(text);
            check(settled && s.context->doc->text == L"draft", "inner click committed registration or leaked draft");
            s.type("a"); s.key(VK_ESCAPE); s.key(VK_ESCAPE);
        }
        Sleep(600);
        check(!std::filesystem::exists(file) || read_user_dictionary(file).revision() == 0, "failed/private/canceled click leaked learning");
        {
            Session s; s.convert(); s.snapshot()->request_selection(1); s.context->pump();
            check(s.context->doc->text == L"感じ" && !s.host->ui, "click did not confirm");
            until([&] { return read_user_dictionary(file).revision() == 1; });
            check(read_user_dictionary(file).lookup({U"かんじ"})[0].text == U"感じ", "wrong click learned");
        }
        {
            // Wheel scrolling moves within bounds without triggering registration or canceling conversion.
            // The previous test learned "感じ" as the top candidate for "かんじ".
            Session s; s.convert();
            auto list = s.snapshot();
            list->request_step(-1); s.context->pump();
            check(s.context->doc->text == L"感じ" && s.host->ui, "wheel up at first candidate left selection");
            list->request_step(1); s.context->pump();
            check(s.context->doc->text == L"漢字" && s.host->ui, "wheel down did not advance candidate");
            s.snapshot()->request_step(1); s.context->pump();
            check(s.context->doc->text == L"漢字" && s.host->ui, "wheel down at last candidate entered registration");
            s.snapshot()->request_step(-1); s.context->pump();
            check(s.context->doc->text == L"感じ" && s.host->ui, "wheel up did not return to previous candidate");
        }
        candidate_settings_tests(root);
        completion_tests(root / L"completion");
        check(module_objects == 0, "click sessions or UI retained the service");
        std::cout << "PASS deferred clicks, stale requests, retries, private scopes, registration draft, persistence and lifetime\n";
        result = 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; }
    SetKeyboardState(previous); CoUninitialize();
    Sleep(300); // Let background saves release the writer lock on these test files.
    std::error_code ignored; std::filesystem::remove_all(root, ignored);
    return result;
}

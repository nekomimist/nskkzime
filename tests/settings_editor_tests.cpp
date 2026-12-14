#include "settings_editor.h"
#include "settings_gui_model.h"
#include "local_storage.h"
#include "learning_ipc.h"
#include <fstream>
#include <iostream>
using namespace nskkzime::windows;
namespace {
void check(bool value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
template <class F> void rejects(F action) {
    bool caught = false;
    try {
        action();
    } catch (const std::exception&) {
        caught = true;
    }
    check(caught, "operation unexpectedly succeeded");
}
struct Files {
    std::filesystem::path root = std::filesystem::current_path() / ("settings-editor-test-" + learning_client_id());
    std::vector<std::filesystem::path> files;
    Files() { std::filesystem::create_directory(root); }
    std::filesystem::path path(const wchar_t* name) {
        auto file = root / name;
        files.push_back(file);
        return file;
    }
    ~Files() {
        std::error_code error;
        for (const auto& file : files)
            std::filesystem::remove(file, error);
        std::filesystem::remove(root, error);
    }
};
} // namespace
int wmain(int argc, wchar_t** argv) {
    if (argc != 3)
        return 2;
    Files files;
    const std::filesystem::path dictionary = argv[1], romaji = argv[2];
    int failed = 0;
    const std::vector<std::pair<const char*, std::function<void()>>> cases = {
        {"new-document-no-write-before-save",
         [&] {
             const auto path = files.path(L"新しい 設定.ini");
             auto document = open_settings_document(path);
             check(!document.original && document.settings.learning && !std::filesystem::exists(path),
                   "opening created settings");
             auto settings = document.settings;
             settings.dictionaries = {dictionary};
             settings.learning = false;
             settings.startup_ime_off = true;
             settings.romaji_rules = romaji;
             settings.input_method = nskkzime::InputMethod::Azik;
             settings.azik_keyboard = nskkzime::AzikKeyboard::Us101;
             settings.candidates = {5, CandidateKeys::Asdfjkl};
             settings.ui.font = L"ＭＳ ゴシック";
             settings.ui.show_input_mode = true; settings.ui.input_mode_duration_ms = 1250;
             settings.tsf_log = {true, files.root};
             settings.off_key_exclusions = {L"Code.exe", L"WindowsTerminal.exe"};
             check(check_settings_draft(settings).valid, "valid configuration rejected");
             save_settings_document(document, settings);
             const auto loaded = open_settings_document(path);
             check(loaded.original == document.original && loaded.settings.dictionaries == settings.dictionaries &&
                       !loaded.settings.learning && loaded.settings.startup_ime_off && loaded.settings.romaji_rules == romaji &&
                       loaded.settings.input_method == settings.input_method && loaded.settings.azik_keyboard == settings.azik_keyboard &&
                       loaded.settings.candidates.show_after == 5 && loaded.settings.candidates.keys == CandidateKeys::Asdfjkl &&
                       loaded.settings.ui.font == settings.ui.font &&
                       loaded.settings.ui.show_input_mode && loaded.settings.ui.input_mode_duration_ms == 1250 &&
                       loaded.settings.tsf_log.enabled && loaded.settings.tsf_log.directory == files.root &&
                       loaded.settings.off_key_exclusions == settings.off_key_exclusions,
                   "saved configuration changed");
         }},
        {"startup-ime-off-preservation-and-disable",
         [&] {
             const auto path = files.path(L"startup-ime.ini");
             auto document = open_settings_document(path);
             auto settings = document.settings;
             settings.startup_ime_off = true;
             save_settings_document(document, settings);
             document = open_settings_document(path);
             settings = document.settings;
             settings.learning = false;
             save_settings_document(document, settings);
             check(open_settings_document(path).settings.startup_ime_off, "other edits lost startup mode");
             settings.startup_ime_off = false;
             save_settings_document(document, settings);
             check(!open_settings_document(path).settings.startup_ime_off, "startup mode stayed enabled");
         }},
        {"off-key-exclusions-validation-preservation-and-clear",
         [&] {
             const auto path = files.path(L"off-keys.ini");
             auto document = open_settings_document(path);
             auto settings = document.settings;
             settings.off_key_exclusions = {L"Code.exe"};
             save_settings_document(document, settings);
             const auto before = document.original;
             for (const auto& names : std::vector<std::vector<std::wstring>>{{L"Code.exe", L"CODE.EXE"}, {L"C:\\Code.exe"}, {L"*.exe"}}) {
                 settings.off_key_exclusions = names;
                 check(!check_settings_draft(settings).valid, "invalid OFF key exclusions accepted");
                 rejects([&] { save_settings_document(document, settings); });
                 check(document.original == before && open_settings_document(path).original == before,
                       "invalid OFF key exclusions changed settings");
             }
             settings = document.settings;
             settings.learning = false;
             save_settings_document(document, settings);
             check(open_settings_document(path).settings.off_key_exclusions == std::vector<std::wstring>{L"Code.exe"},
                   "other GUI settings update lost OFF key exclusions");
             settings.off_key_exclusions.clear();
             save_settings_document(document, settings);
             check(open_settings_document(path).settings.off_key_exclusions.empty(), "GUI could not clear OFF key exclusions");
         }},
        {"all-inference-options-survive-disabled-save",
         [&] {
             const auto path = files.path(L"disabled.ini");
             auto document = open_settings_document(path);
             auto settings = document.settings;
             settings.zenz.model = files.root / L"not-present.gguf";
             settings.zenz.server = files.root / L"not-present.exe";
             settings.zenz.threads = 7;
             settings.zenz.timeout_ms = 42;
             settings.zenz.log_input = true;
             settings.zenz.log_directory = files.root;
             settings.input_scope_policy = InputScopePolicy::AllowEFail;
             auto& policy = settings.zenz.policy;
             policy.long_min_length = 15;
             policy.rerank = true;
             policy.learn_fallback = true;
             policy.rerank_limit = 3;
             policy.score_timeout_ms = 17;
             policy.promote_threshold = 2.5f;
             policy.max_score_gap = 9.5f;
             check(check_settings_draft(settings).valid, "disabled paths required existing files");
             save_settings_document(document, settings);
             check(serialize_settings(open_settings_document(path).settings) ==
                       serialize_settings(settings),
                   "inference option lost");
         }},
        {"fatal-source-failures-do-not-change-settings",
         [&] {
             const auto path = files.path(L"validation.ini");
             auto document = open_settings_document(path);
             save_settings_document(document, {});
             const auto before = document.original;
             AppSettings settings;
             settings.dictionaries = {files.root / L"missing.skk"};
             check(!check_settings_draft(settings).valid, "missing dictionary accepted");
             settings.dictionaries.clear();
             settings.romaji_rules = files.root / L"missing.tsv";
             check(!check_settings_draft(settings).valid, "missing rules accepted");
             settings.romaji_rules.clear();
             settings.zenz.enabled = true;
             settings.zenz.model = dictionary;
             settings.zenz.server = files.root / L"missing.exe";
             check(!check_settings_draft(settings).valid && open_settings_document(path).original == before,
                   "validation wrote settings");
         }},
        {"invalid-settings-and-nonfatal-dictionary-diagnostics",
         [&] {
             AppSettings settings;
             settings.dictionaries = {L"relative.skk"};
             check(!check_settings_draft(settings).valid, "relative path accepted");
             settings.dictionaries.clear();
             settings.zenz.policy.rerank_limit = 1;
             check(!check_settings_draft(settings).valid, "invalid policy accepted");
             settings.zenz = {};
             const auto source = files.path(L"partial.skk");
             write_file_atomic(source, "かな /仮名/\nbroken\n");
             settings.dictionaries = {source};
             const auto checked = check_settings_draft(settings);
             check(checked.valid && checked.has_warnings && checked.report.find(L"不正行 1") != std::wstring::npos,
                   "partial dictionary warning lost");
             settings.dictionaries = {dictionary};
             const auto clean = check_settings_draft(settings);
             check(clean.valid && !clean.has_warnings, "clean dictionary falsely marked with warnings");
         }},
        {"outside-update-create-delete-conflicts",
         [&] {
             const auto path = files.path(L"conflict.ini");
             auto document = open_settings_document(path);
             AppSettings external;
             external.learning = false;
             save_settings(path, external);
             rejects([&] { save_settings_document(document, {}); });
             check(!read_settings(path).learning, "outside creation overwritten");
             document = open_settings_document(path);
             save_settings(path, {});
             rejects([&] { save_settings_document(document, external); });
             check(read_settings(path).learning, "outside update overwritten");
             document = open_settings_document(path);
             std::filesystem::remove(path);
             rejects([&] { save_settings_document(document, {}); });
             check(!std::filesystem::exists(path), "outside deletion ignored");
         }},
        {"failed-write-keeps-document-and-file",
         [&] {
             const auto path = files.path(L"locked.ini");
             auto document = open_settings_document(path);
             save_settings_document(document, {});
             const auto before = document.original;
             NativeHandle lock(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL, nullptr));
             check(lock.valid(), "cannot lock settings");
             auto next = document.settings;
             next.learning = false;
             rejects([&] { save_settings_document(document, next); });
             check(document.original == before && document.settings.learning && read_settings(path).learning,
                   "failed write changed state");
         }},
        {"malformed-original-is-not-replaced",
         [&] {
             const auto path = files.path(L"broken.ini");
             write_file_atomic(path, "version=unknown\n");
             rejects([&] { open_settings_document(path); });
             std::ifstream input(path);
             std::string text;
             std::getline(input, text);
             check(text == "version=unknown", "bad settings overwritten");
         }},
        {"settings-gui-model-helpers",
         [&] {
             using namespace nskkzime::windows::settings_ui;
             check(first_non_empty_line(L"\r\n  \t \r\n  先頭行 \t\r\n2行目") == L"先頭行",
                   "first_non_empty_line did not trim blank lines");
             check(first_non_empty_line(L"   \r\n\t").empty(), "blank text returned non-empty line");

             const auto auto_banner = make_info_banner(InfoSeverity::Error, L"", L"\n詳細1\r\n詳細2", true);
             check(auto_banner.summary == L"詳細1" && auto_banner.auto_expand, "banner fallback summary failed");
             const std::wstring huge(70000, L'a');
             check(make_info_banner(InfoSeverity::Info, L"ok", huge).details.size() == 60000,
                   "banner details not capped");

             const auto check_warn = make_check_result_banner(false, true, true, L"不正行 1");
             check(check_warn.severity == InfoSeverity::Warning && check_warn.auto_expand &&
                       check_warn.summary.find(L"警告あり") != std::wstring::npos &&
                       check_warn.summary.find(L"問題ありません") == std::wstring::npos,
                   "check warning banner misreported status");
             const auto save_warn = make_check_result_banner(true, true, true, L"不正行 1");
             check(save_warn.severity == InfoSeverity::Warning && save_warn.auto_expand &&
                       save_warn.summary.find(L"警告あり") != std::wstring::npos,
                   "save warning banner misreported status");
             const auto check_ok = make_check_result_banner(false, true, false, L"ok");
             check(check_ok.severity == InfoSeverity::Success && !check_ok.auto_expand &&
                       check_ok.summary.find(L"問題ありません") != std::wstring::npos,
                   "clean check banner incorrect");
             check(!has_unsaved_editor_input(false, L"") && has_unsaved_editor_input(false, L"MyEditor.exe") &&
                       has_unsaved_editor_input(true, L""),
                   "unsaved editor input detection incorrect");

             check(parse_setting_number<unsigned>(L"1", L"回数", 1, 99) == 1 &&
                       parse_setting_number<unsigned>(L"99", L"回数", 1, 99) == 99,
                   "unsigned boundary parsing failed");
             rejects([] { (void)parse_setting_number<unsigned>(L"0", L"回数", 1, 99); });
             rejects([] { (void)parse_setting_number<unsigned>(L"-1", L"回数", 1, 99); });
             rejects([] { (void)parse_setting_number<unsigned>(L" 10 ", L"回数", 1, 99); });
             rejects([] { (void)parse_setting_number<unsigned>(L"12abc", L"回数", 1, 99); });
             check(parse_setting_number<float>(L"2.5", L"差", 0.0f, 100.0f) == 2.5f, "float parsing failed");
             check(parse_setting_number<float>(L"1e2", L"差", 0.0f, 100.0f) == 100.0f, "scientific float parsing failed");
             rejects([] { (void)parse_setting_number<float>(L"100.5", L"差", 0.0f, 100.0f); });
             rejects([] { (void)parse_setting_number<float>(L"nan", L"差", 0.0f, 100.0f); });
             rejects([] { (void)parse_setting_number<float>(L"inf", L"差", 0.0f, 100.0f); });

             const std::vector<std::filesystem::path> existing = {L"C:\\a.skk"};
             const auto merged_dicts = merge_dictionary_paths(existing, {L"C:\\a.skk", L"c:\\A.SKK", L"C:\\b.skk", L""});
             check(merged_dicts.paths.size() == 2 && merged_dicts.added == 1 && merged_dicts.selected == 1,
                   "dictionary merge deduplication failed");
             std::vector<std::filesystem::path> too_many;
             for (int i = 0; i < 33; ++i) too_many.emplace_back(L"C:\\d" + std::to_wstring(i) + L".skk");
             rejects([&] { (void)merge_dictionary_paths({}, too_many); });

             const auto merged_excl = merge_off_key_exclusions({L"Code.exe"}, {L"CODE.EXE", L"wt.exe"});
             check(merged_excl.names == std::vector<std::wstring>{L"Code.exe", L"wt.exe"} &&
                       merged_excl.changed && merged_excl.selected == 1,
                   "off-key merge case-insensitive deduplication failed");
             const auto unchanged_excl = merge_off_key_exclusions({L"Code.exe"}, {L"code.exe"});
             check(!unchanged_excl.changed && unchanged_excl.selected == 0,
                   "off-key duplicate unexpectedly marked changed");
             rejects([] { (void)merge_off_key_exclusions({}, {L"C:\\Code.exe"}); });
             rejects([] { (void)merge_off_key_exclusions({}, {L"*.exe"}); });
         }}};
    for (const auto& [name, run] : cases)
        try {
            run();
            std::cout << "PASS " << name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cerr << "FAIL " << name << ": " << error.what() << '\n';
        }
    return failed ? 1 : 0;
}

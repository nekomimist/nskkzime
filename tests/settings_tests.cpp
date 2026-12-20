#include "dictionary_loader.h"
#include "windows_text.h"
#include "settings_file.h"
#include "runtime_dictionary.h"
#include "romaji_settings.h"
#include "dictionary_wait.h"
#include <windows.h>
#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>

using namespace nskkzime;
using namespace nskkzime::windows;
namespace {
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<typename Action> void rejects(Action action) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, "invalid input was accepted");
}
struct Files {
    std::filesystem::path root = std::filesystem::current_path() /
        ("settings-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::vector<std::filesystem::path> paths;
    Files() { std::filesystem::create_directory(root); }
    ~Files() {
        std::error_code ignored;
        for (const auto& path : paths) std::filesystem::remove(path, ignored);
        std::filesystem::remove(root, ignored); // Never recursively remove an unexpected file.
    }
    std::filesystem::path path(const std::filesystem::path& name) {
        auto result = root / name; paths.push_back(result); return result;
    }
    std::filesystem::path write(const std::filesystem::path& name, std::string_view bytes) {
        const auto result = path(name);
        std::ofstream output(result, std::ios::binary);
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) throw std::runtime_error("cannot write test file");
        return result;
    }
};
struct Environment {
    const wchar_t* name;
    std::optional<std::wstring> previous;
    Environment(const wchar_t* key, const wchar_t* value) : name(key), previous(environment_value(key)) {
        require(SetEnvironmentVariableW(name, value) != 0, "cannot set test environment");
    }
    ~Environment() { SetEnvironmentVariableW(name, previous ? previous->c_str() : nullptr); }
};
}
int main() {
    Files files;
    const auto first = files.write(L"優先 = # 辞書.skk", "かな /仮名;優先/カナ/\n");
    const auto second = files.write(L"共通辞書.skk", "かな /仮名;共通/かな/\n");
    const auto missing = files.root / L"missing.skk";
    const std::vector<std::pair<const char*, std::function<void()>>> cases = {
        {"settings/ui-font-default-roundtrip-and-validation", [&] {
            const auto defaults = parse_settings("version=1\n");
            require(defaults.ui.font == L"Yu Gothic UI", "old settings changed UI font");
            require(serialize_settings(defaults).find("ui-font=") == std::string::npos, "default font changed old settings representation");
            for (const auto& font : {std::wstring(L"Meiryo"), std::wstring(L"ＭＳ ゴシック"), std::wstring(31, L'a')}) {
                auto settings = defaults; settings.ui.font = font;
                const auto file = files.path(L"font-" + std::to_wstring(font.size()) + L".ini");
                save_settings(file, settings);
                require(read_settings(file).ui.font == font, "UI font lost on save");
            }
            for (const auto invalid : {"ui-font=", "ui-font=Meiryo\nui-font=Yu Gothic UI", "ui-font=bad\tfont"})
                rejects([&] { parse_settings(std::string("version=1\n") + invalid); });
            rejects([&] { parse_settings("version=1\nui-font=" + std::string(32, 'a')); });
            for (const auto& font : {std::wstring{}, std::wstring(32, L'a'), std::wstring(L" Meiryo"), std::wstring(L"Meiryo "),
                    std::wstring(L"Meiryo\nlearning=off"), std::wstring(L"bad\tfont"), std::wstring(1, L'\0'), std::wstring(1, wchar_t{0xd800})}) {
                auto settings = defaults; settings.ui.font = font;
                rejects([&] { serialize_settings(settings); });
            }
        }},
        {"settings/dynamic-completion-opt-in", [&] {
            const auto defaults = parse_settings("version=1\n");
            require(!defaults.ui.dynamic_completion && defaults.ui.completion_period &&
                    serialize_settings(defaults).find("completion") == std::string::npos, "old settings changed");
            const auto custom = parse_settings("version=1\ndynamic-completion=on\ncompletion-period=off\n");
            const auto saved = parse_settings(serialize_settings(custom));
            require(saved.ui.dynamic_completion && !saved.ui.completion_period, "completion preferences lost");
            for (const auto key : {"dynamic-completion", "completion-period"}) {
                const auto prefix = std::string("version=1\n") + key;
                rejects([&] { parse_settings(prefix + "=yes\n"); });
                rejects([&] { parse_settings(prefix + "=off\n" + key + "=on\n"); });
            }
        }},
        {"settings/input-mode-opt-in-roundtrip-and-validation", [&] {
            const auto defaults = parse_settings("version=1\n");
            require(!defaults.ui.show_input_mode && defaults.ui.input_mode_duration_ms == 3000, "old settings enabled input mode UI");
            require(serialize_settings(defaults).find("input-mode") == std::string::npos, "default mode settings changed representation");
            for (const auto duration : {1U, 3000U, 60000U}) {
                auto settings = defaults;
                settings.ui.show_input_mode = true; settings.ui.input_mode_duration_ms = duration;
                const auto loaded = parse_settings(serialize_settings(settings));
                require(loaded.ui.show_input_mode && loaded.ui.input_mode_duration_ms == duration, "mode settings lost on roundtrip");
                settings.ui.show_input_mode = false;
                require(!parse_settings(serialize_settings(settings)).ui.show_input_mode, "mode opt-out lost");
            }
            require(!parse_settings("version=1\nshow-input-mode=off\n").ui.show_input_mode, "explicit off ignored");
            for (const auto invalid : {"show-input-mode=yes", "show-input-mode=", "show-input-mode=on\nshow-input-mode=off",
                    "input-mode-duration-ms=0", "input-mode-duration-ms=60001", "input-mode-duration-ms=-1",
                    "input-mode-duration-ms=", "input-mode-duration-ms=1x", "input-mode-duration-ms=4294967296",
                    "input-mode-duration-ms=1\ninput-mode-duration-ms=2"})
                rejects([&] { parse_settings(std::string("version=1\n") + invalid); });
            for (const auto invalid : {0U, 60001U}) {
                auto settings = defaults; settings.ui.input_mode_duration_ms = invalid;
                rejects([&] { serialize_settings(settings); });
            }
        }},
        {"settings/startup-ime-off-opt-in-roundtrip-and-validation", [&] {
            require(!parse_settings("version=1\n").startup_ime_off, "old settings forced IME off");
            for (const bool enabled : {true, false}) {
                const auto settings = parse_settings(std::string("version=1\nstartup-ime-off=") + (enabled ? "on\n" : "off\n"));
                const auto file = files.path(enabled ? L"startup-on.ini" : L"startup-off.ini");
                save_settings(file, settings);
                require(read_settings(file).startup_ime_off == enabled, "startup mode lost on save");
            }
            for (const auto invalid : {"", "ON", "true", "1", "on\nstartup-ime-off=off"})
                rejects([&] { parse_settings(std::string("version=1\nstartup-ime-off=") + invalid + "\n"); });
        }},
        {"settings/off-key-exclusions-roundtrip-and-exact-case-insensitive-match", [&] {
            const auto settings = parse_settings("version=1\noff-key-exclude=Code.EXE\noff-key-exclude=WindowsTerminal.exe\n");
            const auto loaded = parse_settings(serialize_settings(settings));
            require(loaded.off_key_exclusions == settings.off_key_exclusions, "off-key exclusions lost");
            require(off_keys_excluded(loaded, L"code.exe") && off_keys_excluded(loaded, L"WINDOWSTERMINAL.EXE"), "case-insensitive exclusion failed");
            require(!off_keys_excluded(loaded, L"xcode.exe") && !off_keys_excluded(loaded, L"Code.exe.bak") &&
                !off_keys_excluded(loaded, L"C:\\Code.exe"), "exclusion was not an exact filename match");
            require(parse_settings("version=1\n").off_key_exclusions.empty(), "default exclusions not empty");
            for (const auto invalid : {"", ".exe", "Code", "*.exe", "C:\\Code.exe", "folder/Code.exe", "Code.exe\noff-key-exclude=code.EXE"})
                rejects([&] { parse_settings(std::string("version=1\noff-key-exclude=") + invalid + "\n"); });
            auto invalid = settings;
            invalid.off_key_exclusions = {L" Code.exe"}; rejects([&] { serialize_settings(invalid); });
            invalid.off_key_exclusions = {L"Code\n.exe"}; rejects([&] { serialize_settings(invalid); });
            invalid.off_key_exclusions.clear();
            for (int i = 0; i < 33; ++i) invalid.off_key_exclusions.push_back(L"app" + std::to_wstring(i) + L".exe");
            rejects([&] { serialize_settings(invalid); });
        }},
        {"settings/candidate-options-defaults-roundtrip-and-bounds", [&] {
            const auto defaults = parse_settings("version=1\n").candidates;
            require(defaults.show_after == 1 && defaults.keys == CandidateKeys::Numbers, "old settings changed candidate behavior");
            auto settings = parse_settings("version=1\ncandidate-show-after=3\ncandidate-keys=asdfjkl\n");
            const auto file = files.path(L"candidates.ini"); save_settings(file, settings);
            const auto loaded = read_settings(file).candidates;
            require(loaded.show_after == 3 && loaded.keys == CandidateKeys::Asdfjkl, "candidate settings lost");
            settings.candidates = {}; save_settings(file, settings);
            require(read_settings(file).candidates.show_after == 1 && read_settings(file).candidates.keys == CandidateKeys::Numbers, "candidate defaults not restored");
            require(parse_settings("version=1\ncandidate-show-after=99\ncandidate-keys=numbers\n").candidates.show_after == 99, "upper bound rejected");
            for (const auto invalid : {"candidate-show-after=0", "candidate-show-after=100", "candidate-show-after=-1", "candidate-show-after=", "candidate-show-after=3x",
                 "candidate-show-after=2\ncandidate-show-after=3", "candidate-keys=ASDFJKL", "candidate-keys=qwerty", "candidate-keys=numbers\ncandidate-keys=asdfjkl"})
                rejects([&] { parse_settings(std::string("version=1\n") + invalid); });
            settings.candidates.show_after = 0; rejects([&] { serialize_settings(settings); });
        }},
        {"settings/tsf-log-independent-opt-in-and-validation", [&] {
            auto settings = parse_settings("version=1\n");
            require(!settings.tsf_log.enabled && settings.tsf_log.directory.empty(), "default TSF log enabled");
            settings.tsf_log = {true, files.root};
            const auto loaded = parse_settings(serialize_settings(settings));
            require(loaded.tsf_log.enabled && loaded.tsf_log.directory == files.root && !loaded.zenz.enabled && !loaded.zenz.log_input, "TSF log coupled to inference");
            validate_tsf_log_settings(loaded.tsf_log, true);
            settings.tsf_log.enabled = false;
            require(!parse_settings(serialize_settings(settings)).tsf_log.enabled, "TSF opt-out lost");
            for (const auto invalid : {"tsf-log=on", "tsf-log=yes", "tsf-log=off\ntsf-log=on", "tsf-log-directory=relative", "tsf-log-directory=\\\\server\\share",
                 "tsf-log-directory=C:\\a\ntsf-log-directory=C:\\b"})
                rejects([&] { parse_settings(std::string("version=1\n") + invalid); });
            rejects([&] { validate_tsf_log_settings({true, missing}, true); });
        }},
        {"settings/input-log-explicit-opt-in-and-path", [&] {
            auto settings = parse_settings("version=1\n");
            require(!settings.zenz.log_input && settings.zenz.log_directory.empty(), "old settings enabled input log");
            settings.zenz.log_directory = files.root;
            const auto file = files.path(L"input-log.ini");
            save_settings(file, settings);
            require(!read_settings(file).zenz.log_input, "path alone enabled input log");
            settings.zenz.log_input = true; save_settings(file, settings);
            const auto loaded = read_settings(file);
            require(loaded.zenz.log_input && loaded.zenz.log_directory == files.root, "log settings lost");
            validate_zenz_settings(loaded.zenz, true);
            settings.zenz.log_directory = missing;
            rejects([&] { validate_zenz_settings(settings.zenz, true); });
            for (const auto invalid : {"input-log=yes", "input-log=on", "input-log=off\ninput-log=off",
                 "input-log-directory=relative", "input-log-directory=\\\\server\\share", "input-log-directory=C:\\a\ninput-log-directory=C:\\b"})
                rejects([&] { parse_settings(std::string("version=1\n") + invalid); });
        }},
        {"settings/input-scope-policy-and-legacy-consent", [&] {
            for (const auto line : {"", "zenz-unknown-context=off", "input-scope-policy=standard"})
                require(parse_settings(std::string("version=1\n") + line).input_scope_policy == InputScopePolicy::Standard,
                        "default input scope policy changed");
            auto settings = parse_settings("version=1\nlearning=off\nzenz-unknown-context=on\n");
            require(settings.input_scope_policy == InputScopePolicy::Context, "legacy consent widened");
            const auto file = files.path(L"unknown-context.ini");
            for (auto policy : {InputScopePolicy::Context, InputScopePolicy::AllowEFail, InputScopePolicy::Standard}) {
                settings.input_scope_policy = policy;
                save_settings(file, settings);
                const auto loaded = read_settings(file);
                require(loaded.input_scope_policy == policy && !loaded.learning && !loaded.zenz.enabled && !loaded.zenz.log_input,
                        "input scope policy or independent settings changed");
            }
            for (const auto invalid : {"zenz-unknown-context=yes", "zenz-unknown-context=on\nzenz-unknown-context=off",
                     "input-scope-policy=on", "input-scope-policy=context\ninput-scope-policy=standard",
                     "input-scope-policy=allow-e-fail\nzenz-unknown-context=off",
                     "zenz-unknown-context=on\ninput-scope-policy=allow-e-fail"})
                rejects([&]{parse_settings(std::string("version=1\n")+invalid);});
        }},
        {"settings/zenz-policy-roundtrip-and-bounds", [&] {
            const auto text = "version=1\nzenz-min-length=12\nzenz-rerank=on\nzenz-learn-fallback=on\nzenz-rerank-limit=8\nzenz-score-timeout-ms=250\nzenz-promote-threshold=1.5\nzenz-max-score-gap=7.5\n";
            const auto settings=parse_settings(text); const auto file=files.path(L"zenz-policy.ini"); save_settings(file,settings);
            const auto policy=read_settings(file).zenz.policy;
            require(policy.rerank_learn && serialize_settings(settings).find("zenz-rerank-learn")==std::string::npos, "default rerank learning disabled or written");
            const auto no_rerank_learning = parse_settings("version=1\nzenz-rerank-learn=off\n");
            require(!parse_settings(serialize_settings(no_rerank_learning)).zenz.policy.rerank_learn, "rerank learning off roundtrip");
            require(policy.long_min_length==12&&policy.rerank&&policy.learn_fallback&&policy.rerank_limit==8&&policy.score_timeout_ms==250&&policy.promote_threshold==1.5f&&policy.max_score_gap==7.5f,"policy roundtrip");
            // The wait key is written only when changed, so older IMEs keep reading default files.
            require(policy.rerank_wait_ms==InferencePolicy{}.rerank_wait_ms&&serialize_settings(settings).find("zenz-rerank-wait-ms")==std::string::npos,"default wait was written");
            const auto waiting=parse_settings(std::string(text)+"zenz-rerank-wait-ms=0\n"); save_settings(file,waiting);
            require(read_settings(file).zenz.policy.rerank_wait_ms==0,"rerank wait roundtrip");
            require(serialize_settings(settings).find("zenz-idle-seconds")==std::string::npos,"default idle time was written");
            save_settings(file,parse_settings(std::string(text)+"zenz-idle-seconds=86400\n"));
            require(read_settings(file).zenz.idle_seconds==86400,"idle time roundtrip");
            for(const auto invalid:{"zenz-idle-seconds=0","zenz-idle-seconds=86401"})
                rejects([&]{parse_settings(std::string("version=1\n")+invalid);});
            for(const auto invalid:{"zenz-min-length=1025","zenz-rerank=yes","zenz-rerank-learn=yes","zenz-rerank-learn=off\nzenz-rerank-learn=off","zenz-learn-fallback=yes","zenz-rerank-limit=1","zenz-rerank-limit=65",
                "zenz-rerank-wait-ms=1001","zenz-rerank-wait-ms=-1","zenz-rerank-wait-ms=0\nzenz-rerank-wait-ms=0",
                "zenz-score-timeout-ms=0","zenz-score-timeout-ms=10001","zenz-promote-threshold=nan","zenz-promote-threshold=-1",
                "zenz-max-score-gap=inf","zenz-max-score-gap=101","zenz-min-length=0\nzenz-min-length=10"})
                rejects([&]{parse_settings(std::string("version=1\n")+invalid);});
        }},
        {"settings/zenz-roundtrip-and-files", [&] {
            const auto model = files.write(L"モデル 検証.gguf","test"), server = files.write(L"サーバー.exe","test");
            AppSettings settings{{first},false,{}, {true,model,server,2,800}};
            const auto file = files.path(L"zenz.ini"); save_settings(file,settings);
            const auto loaded = read_settings(file);
            require(loaded.zenz.enabled && loaded.zenz.model==model && loaded.zenz.server==server && loaded.zenz.threads==2 &&
                loaded.zenz.timeout_ms==800 && !loaded.learning && loaded.dictionaries==settings.dictionaries,"zenz settings roundtrip");
            validate_zenz_settings(loaded.zenz,true);
            settings.zenz.model=missing; rejects([&]{validate_zenz_settings(settings.zenz,true);});
            require(!parse_settings("version=1").zenz.enabled,"old config enabled inference");
        }},
        {"settings/zenz-invalid-preserves-file", [&] {
            const auto file = files.path(L"zenz-preserve.ini"); save_settings(file,{{first}});
            AppSettings invalid{{second}}; invalid.zenz.enabled=true;
            rejects([&]{save_settings(file,invalid);});
            require(read_settings(file).dictionaries==std::vector<std::filesystem::path>{first},"invalid zenz update changed settings");
            for (const auto text : {"inference=unknown", "inference=zenz", "inference=off\ninference=off",
                "zenz-model=relative.gguf", "zenz-server=", "zenz-server=C:\\a.exe\nzenz-server=C:\\b.exe",
                "inference-threads=0", "inference-threads=65", "inference-threads=-1", "inference-threads=+4",
                "inference-timeout-ms=0", "inference-timeout-ms=10001", "inference-timeout-ms=10x", "zenz-model=C:\\a\"b.gguf"})
                rejects([&]{parse_settings(std::string("version=1\n")+text);});
        }},
        {"settings/romaji-roundtrip-invalid-and-fallback", [&] {
            const auto rules = files.write(L"ローマ字.tsv","version=1\nwi\tゐ\n");
            const auto file = files.path(L"romaji.ini"); AppSettings proposed{{first},false,rules};
            save_settings(file,proposed); const auto loaded = read_settings(file);
            require(loaded.romaji_rules==rules&&!loaded.learning&&loaded.dictionaries==proposed.dictionaries,"romaji roundtrip damaged settings");
            auto config=resolve_settings_configuration(file,false);
            const auto custom=load_romaji_rules(config); require(!custom.failed&&custom.rules->find("wi")->output==U"ゐ","romaji file not loaded");
            config.settings.romaji_rules=files.write(L"broken-romaji.tsv","version=1\nwi\t私的な出力\nwi\t別の値");
            const auto failed=load_romaji_rules(config);
            require(failed.failed&&failed.rules->find("wi")->output==U"うぃ","invalid rules did not fall back");
            require(failed.status.find(L"私的な出力")==std::wstring::npos,"diagnostic leaked output");
            for(const auto text:{"version=1\nromaji=relative.tsv","version=1\nromaji=","version=1\nromaji=C:\\a\nromaji=C:\\b"})
                rejects([&]{parse_settings(text);});
        }},
        {"settings/azik-profile-roundtrip-overlay-and-fallback", [&] {
            AppSettings settings;
            const auto standard = serialize_settings(settings);
            require(standard.find("input-method=") == std::string::npos && standard.find("azik-keyboard=") == std::string::npos, "default profile changed old settings");
            settings.input_method = InputMethod::Azik; settings.azik_keyboard = AzikKeyboard::Us101;
            auto parsed = parse_settings(serialize_settings(settings));
            require(parsed.input_method == InputMethod::Azik && parsed.azik_keyboard == AzikKeyboard::Us101, "profile roundtrip");
            SettingsConfiguration config; config.settings = parsed;
            auto loaded = load_romaji_rules(config);
            require(!loaded.failed && loaded.profile.method() == InputMethod::Azik && loaded.rules->find("'")->output == U"ー", "US built-in rules missing");
            config.settings.romaji_rules = files.write(L"azik.tsv", "version=1\nq\tんん\n");
            loaded = load_romaji_rules(config);
            require(!loaded.failed && loaded.rules->find("q")->output == U"んん", "AZIK overlay rejected");
            config.settings.romaji_rules = files.path(L"missing-azik.tsv");
            loaded = load_romaji_rules(config);
            require(loaded.failed && loaded.profile.method() == InputMethod::Azik && loaded.rules->find("q")->output == U"ん", "fallback switched AZIK to SKK");
            for (const auto text : {"input-method=other", "input-method=azik\ninput-method=skk", "azik-keyboard=auto", "azik-keyboard=us101\nazik-keyboard=jp106"})
                rejects([&] { parse_settings(std::string("version=1\n") + text); });
        }},
        {"runtime/romaji-independent-snapshots", [&] {
            const auto rules = files.write(L"snapshot.tsv","version=1\nwi\tゐ\n");
            const auto file = files.path(L"snapshot.ini"); save_settings(file,{{first},false,rules});
            Environment config_env(L"NSKKZIME_CONFIG",file.c_str());
            const auto old=runtime_romaji_rules(); require(old->find("wi")->output==U"ゐ","saved romaji ignored");
            {std::ofstream output(rules,std::ios::binary|std::ios::trunc); output<<"version=1\nwi\tうぃー\n";}
            require(runtime_romaji_rules()->find("wi")->output==U"うぃー"&&old->find("wi")->output==U"ゐ","existing romaji snapshot changed");
        }},
        {"settings/utf8-bom-priority-and-literal-path", [&] {
            const auto config = parse_settings("\xef\xbb\xbf# comment\r\n; another\r\n version = 1\r\n dictionary = " +
                utf8_message(first.native()) + "\r\ndictionary=" + utf8_message(second.native()));
            require(config.dictionaries == std::vector<std::filesystem::path>{first, second}, "paths or priority changed");
        }},
        {"settings/reject-invalid-version-and-keys", [] {
            for (const auto bytes : {"", "dictionary=C:\\x", "version=2", "version=1\nversion=1", "version=1\nunknown=x", "version=1\ngarbage"})
                rejects([&] { parse_settings(bytes); });
        }},
        {"settings/duplicate-diagnostics-precede-value-validation", [] {
            const std::pair<const char*, const char*> cases[] = {
                {"version=1\nversion=bad", "settings version must appear once and equal 1"},
                {"learning=on\nlearning=bad", "learning must appear at most once and equal on or off"},
                {"startup-ime-off=on\nstartup-ime-off=bad", "startup-ime-off must appear at most once and equal on or off"},
                {"ui-font=Meiryo\nui-font=", "ui-font must appear at most once"},
                {"show-input-mode=off\nshow-input-mode=bad", "duplicate input mode setting"},
                {"candidate-show-after=3\ncandidate-show-after=bad", "duplicate candidate setting"},
                {"tsf-log=off\ntsf-log=bad", "duplicate TSF log setting"},
                {"input-method=azik\ninput-method=bad", "duplicate input profile setting"},
                {"romaji=C:\\rules.tsv\nromaji=relative", "romaji must appear at most once"},
                {"inference-threads=4\ninference-threads=bad", "duplicate inference setting"},
                {"zenz-promote-threshold=1\nzenz-promote-threshold=bad", "duplicate inference setting"},
                {"zenz-rerank=on\nzenz-rerank=bad", "duplicate inference setting"}
            };
            for (const auto& [text, expected] : cases) {
                try { parse_settings(text); throw std::runtime_error("duplicate was accepted"); }
                catch (const std::invalid_argument& error) {
                    require(std::string_view(error.what()) == expected, "duplicate diagnostic or validation order changed");
                }
            }
        }},
        {"settings/numeric-tokens-require-complete-conversion", [] {
            for (const auto key : {"input-mode-duration-ms", "candidate-show-after", "inference-threads", "inference-timeout-ms",
                    "zenz-min-length", "zenz-rerank-limit", "zenz-rerank-wait-ms", "zenz-idle-seconds", "zenz-score-timeout-ms"})
                for (const auto value : {"", "+1", "-1", "1x", "1.5", "4294967296"})
                    rejects([&] { parse_settings(std::string("version=1\n") + key + "=" + value); });
            for (const auto key : {"zenz-promote-threshold", "zenz-max-score-gap"})
                for (const auto value : {"", "+1", "1.5x", "1e9999", "nan", "inf"})
                    rejects([&] { parse_settings(std::string("version=1\n") + key + "=" + value); });
        }},
        {"settings/version-position-and-repeatable-key-order", [] {
            const auto settings = parse_settings("dictionary=C:\\first.skk\noff-key-exclude=Code.exe\nlearning=off\n"
                "dictionary=C:\\second.skk\noff-key-exclude=Terminal.exe\ndictionary=C:\\first.skk\nversion=1");
            require(!settings.learning, "setting before version ignored");
            require(settings.dictionaries == std::vector<std::filesystem::path>{L"C:\\first.skk", L"C:\\second.skk", L"C:\\first.skk"},
                "repeatable dictionary keys reordered or deduplicated");
            require(settings.off_key_exclusions == std::vector<std::wstring>{L"Code.exe", L"Terminal.exe"}, "repeatable exclusions lost");
            require(parse_settings("version=1\ntsf-log-directory=").tsf_log.directory.empty(), "empty disabled TSF log path rejected");
        }},
        {"settings/learning-default-toggle-and-invalid-values", [&] {
            require(parse_settings("version=1").learning, "old settings did not enable learning");
            require(parse_settings("version=1\nlearning=on").learning, "learning on ignored");
            const auto disabled = parse_settings("version=1\nlearning=off");
            const auto path = files.path(L"learning-off.ini"); save_settings(path, disabled);
            require(!read_settings(path).learning, "learning off lost on round trip");
            for (const auto bytes : {"version=1\nlearning=yes", "version=1\nlearning=", "version=1\nlearning=on\nlearning=off"})
                rejects([&] { parse_settings(bytes); });
        }},
        {"settings/reject-invalid-text-and-path", [] {
            for (const auto bytes : {"version=1\ndictionary=relative.skk", "version=1\ndictionary=C:x", "version=1\ndictionary=",
                "version=1\ndictionary=C:\\x\tfile", "version=1\ndictionary=C:\\x\x01", "version=1\n#\xff"})
                rejects([&] { parse_settings(bytes); });
            rejects([] { parse_settings(std::string("version=1\n#\0", 12)); });
        }},
        {"settings/limits", [] {
            rejects([] { parse_settings(std::string(65537, ' ')); });
            std::string too_many = "version=1\n";
            for (int i = 0; i < 33; ++i) too_many += "dictionary=C:\\x\n";
            rejects([&] { parse_settings(too_many); });
        }},
        {"settings/save-replace-roundtrip", [&] {
            const auto path = files.path(L"保存設定.ini");
            save_settings(path, {{first, second}});
            require(read_settings(path).dictionaries == std::vector<std::filesystem::path>{first, second}, "save lost dictionary order");
            save_settings(path, {{second, first}});
            require(read_settings(path).dictionaries == std::vector<std::filesystem::path>{second, first}, "replace did not update order");
        }},
        {"settings/invalid-save-keeps-previous", [&] {
            const auto path = files.path(L"preserve.ini"); save_settings(path, {{first}});
            rejects([&] { save_settings(path, {{L"relative.skk"}}); });
            rejects([&] { save_settings(path, {{first.native() + L" "}}); });
            require(read_settings(path).dictionaries == std::vector<std::filesystem::path>{first}, "invalid save damaged previous file");
        }},
        {"settings/locked-replacement-keeps-previous-and-cleans-temp", [&] {
            const auto path = files.path(L"locked.ini"); save_settings(path, {{first}});
            const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            require(handle != INVALID_HANDLE_VALUE, "cannot lock settings fixture");
            bool rejected = false;
            try { save_settings(path, {{second}}); } catch (const std::exception&) { rejected = true; }
            CloseHandle(handle);
            require(rejected, "locked settings replaced");
            require(read_settings(path).dictionaries == std::vector<std::filesystem::path>{first}, "failed replacement damaged previous file");
            for (const auto& entry : std::filesystem::directory_iterator(files.root)) require(entry.path().extension() != L".tmp", "temporary file leaked");
        }},
        {"settings/default-missing-vs-explicit-missing", [&] {
            auto config = resolve_settings_configuration(missing, true);
            require(config.demo && !load_dictionaries(config).dictionary->lookup({U"かんじ"}).empty(), "default demo missing");
            rejects([&] { resolve_settings_configuration(missing, false); });
        }},
        {"settings/explicit-empty-disables-demo", [&] {
            const auto path = files.path(L"empty.ini"); save_settings(path, {});
            const auto loaded = load_dictionaries(resolve_settings_configuration(path, false));
            require(!loaded.failed && loaded.dictionary->lookup({U"かんじ"}).empty(), "disabled dictionary used demo");
        }},
        {"runtime/partial-load-priority-dedup-and-diagnostics", [&] {
            SettingsConfiguration config; config.settings.dictionaries = {missing, first, second};
            const auto loaded = load_dictionaries(config); const auto list = loaded.dictionary->lookup({U"かな"});
            require(loaded.failed && list.size() == 3 && list[0].text == U"仮名" && list[0].annotation == U"優先" &&
                list[1].text == U"カナ" && list[2].text == U"かな", "partial load or priority failed");
            require(loaded.status.find(L"2. " + first.native()) != loaded.status.npos && loaded.status.find(L"3. " + second.native()) != loaded.status.npos,
                "diagnostics lost configured order");
            require(loaded.status.find(L"読み込み失敗") != loaded.status.npos && loaded.status.find(L"1見出し / 2候補") != loaded.status.npos, "missing diagnostics");
            require(loaded.status.find(L"仮名") == loaded.status.npos, "diagnostic leaked candidate text");
        }},
        {"runtime/live-snapshot-sharing-and-file-change", [&] {
            const auto path = files.path(L"cache.ini"); save_settings(path, {{first}});
            Environment config_env(L"NSKKZIME_CONFIG", path.c_str());
            auto initial = runtime_dictionary(); auto same = runtime_dictionary();
            wait_for_dictionary([&] { return initial->ready(); });
            require(initial == same, "snapshot not reused");
            save_settings(path, {{second}});
            const auto changed = runtime_dictionary();
            wait_for_dictionary([&] { return changed->ready(); });
            require(initial != changed && changed->lookup({U"かな"})[0].annotation == U"共通", "new configuration used stale snapshot");
            require(initial->lookup({U"かな"})[0].annotation == U"優先", "existing snapshot changed");
            require(runtime_dictionary_status().find(second.native()) != std::wstring::npos, "status did not reflect loaded configuration");
        }},
        {"runtime/invalid-config-kana-fallback-with-status", [&] {
            const auto path = files.write(L"invalid-runtime.ini", "version=7");
            Environment config_env(L"NSKKZIME_CONFIG", path.c_str());
            const auto dictionary = runtime_dictionary();
            wait_for_dictionary([&] { return dictionary->ready(); });
            require(dictionary->lookup({U"かんじ"}).empty(), "broken configuration fell back to demo");
            require(runtime_dictionary_status().find(L"読み込めません") != std::wstring::npos, "configuration failure invisible");
        }}
    };
    std::size_t passed = 0;
    for (const auto& [name, test] : cases) {
        try { test(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& error) { std::cerr << "FAIL " << name << ": " << error.what() << '\n'; }
    }
    std::cout << passed << '/' << cases.size() << " passed\n";
    return passed == cases.size() ? 0 : 1;
}

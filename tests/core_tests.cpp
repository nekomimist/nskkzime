#include "nskkzime/engine.h"
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace nskkzime;
namespace {
void require(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
void equal(std::u32string_view actual, std::u32string_view expected) {
    if (actual != expected) throw std::runtime_error("expected " + utf8(expected) + ", got " + utf8(actual));
}
struct Session {
    Engine engine{demo_dictionary(), false}; // Existing conversion contract with registration disabled.
    std::u32string committed;
    Result key(Key key) { auto result = engine.handle(key); committed += result.committed; return result; }
    void type(std::string_view text) { for (char ch : text) key({KeyCode::Character, ch}); }
};
std::u32string roman(std::string_view input) {
    Romaji parser; std::u32string result;
    for (char ch : input) result += parser.push(ch);
    return result + parser.flush();
}
}
int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> cases = {
        {"romaji/basic", [] { equal(roman("nihongo"), U"にほんご"); }},
        {"romaji/digraph", [] { equal(roman("kyoushitsu"), U"きょうしつ"); }},
        {"romaji/sokuon", [] { equal(roman("gakkou"), U"がっこう"); }},
        {"romaji/n-apostrophe", [] { equal(roman("kan'i"), U"かんい"); }},
        {"romaji/double-n", [] { equal(roman("konnichiha"), U"こんにちは"); equal(roman("nn"), U"ん"); }},
        {"romaji/n-before-consonant", [] { equal(roman("konnbanha"), U"こんばんは"); }},
        {"romaji/n-before-y", [] { equal(roman("nyanko"), U"にゃんこ"); }},
        {"romaji/punctuation", [] { equal(roman("[a-i]."), U"「あーい」。"); }},
        {"romaji/incomplete", [] { equal(roman("k"), U"k"); equal(roman("n"), U"ん"); }},
        {"romaji/failed-prefix-retries-last-key", [] { equal(roman("fka"), U"か"); equal(roman("kyka"), U"か"); equal(roman("k!"), U"!"); }},
        {"input/direct-commit", [] { Session s; s.type("kana"); equal(s.committed, U"かな"); equal(s.engine.preedit(), U""); }},
        {"input/pending-backspace", [] {
            for (const auto mode : {Mode::Hiragana, Mode::Katakana}) {
                Session s; s.engine.set_mode(mode); s.type("ky");
                const auto result = s.key({KeyCode::Backspace});
                require(result.consumed && result.committed.empty() && !result.learning, "prefix deletion committed text");
                equal(s.engine.preedit(), U"");
                require(!s.engine.would_handle({KeyCode::Backspace}), "empty prefix still consumes Backspace");
                s.type("a"); equal(s.committed, mode == Mode::Hiragana ? U"あ" : U"ア");
            }
        }},
        {"conversion/pending-backspace-preserves-reading", [] {
            Session s; s.type("Kaky"); s.key({KeyCode::Backspace}); equal(s.engine.preedit(), U"▽か");
            s.type("a"); equal(s.engine.preedit(), U"▽かあ");
            s.key({KeyCode::Backspace}); equal(s.engine.preedit(), U"▽か");
        }},
        {"conversion/pending-backspace-removes-okuri-boundary", [] {
            for (const auto input : {"KaKy", "KaNn"}) {
                Session s; s.type(input); s.key({KeyCode::Backspace});
                equal(s.engine.preedit(), std::string_view(input) == "KaKy" ? U"▽か" : U"▽かん");
                require(s.engine.stage() == Stage::Reading, "prefix deletion retained okuri mode");
                s.type("a"); equal(s.engine.preedit(), std::string_view(input) == "KaKy" ? U"▽かあ" : U"▽かんあ");
            }
        }},
        {"conversion/bounded-reading-okuri-and-abbrev", [] {
            Session s; s.type("Q"); s.type(std::string(max_composition_chars, 'a'));
            s.type("aK");
            require(s.engine.stage() == Stage::Reading && s.engine.reading_length() == max_composition_chars &&
                    s.engine.pending_romaji_length() == 0, "full reading accepted extra kana or began okuri");
            s.key({KeyCode::Backspace}); s.type("Ku");
            require(s.engine.reading_length() + s.engine.okuri_length() == max_composition_chars, "okuri lost at limit");
            s.type("a");
            require(s.engine.composition_text().size() == max_composition_chars, "okuri exceeded limit");
            s.key({KeyCode::Cancel}); s.type("/"); s.type(std::string(max_composition_chars + 1, 'a'));
            s.key({KeyCode::Backspace}); s.type("b"); s.key({KeyCode::Enter});
            equal(s.committed, std::u32string(max_composition_chars - 1, U'a') + U"b");
        }},
        {"conversion/bounded-custom-romaji-expansion", [] {
            const auto rules = RomajiRules::parse("version=1\nwi\tWIDE\n");
            Engine engine(demo_dictionary(), false, rules);
            engine.handle({KeyCode::Character, 'Q'});
            for (std::size_t i = 0; i < max_composition_chars - 1; ++i) engine.handle({KeyCode::Character, 'a'});
            engine.handle({KeyCode::Character, 'w'}); engine.handle({KeyCode::Character, 'i'});
            require(engine.pending_romaji_length() == 1 && engine.composition_text().size() == max_composition_chars,
                    "oversized custom expansion changed the pending prefix");
            engine.handle({KeyCode::Cancel});
            require(engine.composition_text().empty(), "cancel failed at limit");
        }},
        {"conversion/numeric-budget-after-expansion", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            std::vector<Candidate> templates;
            const std::size_t digits = 512;
            const auto expected = SkkCandidateBudget::max_characters / (digits + digits + 1);
            for (std::size_t i = 0; i <= expected; ++i)
                templates.push_back({std::to_string(i), U"#0" + std::u32string(1, static_cast<char32_t>(U'一' + i)), {}});
            dictionary->add({U"#"}, templates);
            Engine engine(dictionary);
            engine.handle({KeyCode::Character, '/'});
            for (std::size_t i = 0; i < digits; ++i) engine.handle({KeyCode::Character, '9'});
            engine.handle({KeyCode::Space});
            require(engine.candidates().size() == expected, "expanded candidates exceeded the per-reading budget");
            require(engine.candidates().back().id == templates[expected - 1].id, "priority changed at budget boundary");
            const auto chosen = engine.handle({KeyCode::SelectCandidate, 0, expected - 1});
            require(chosen.learning && chosen.learning->key == LookupKey{U"#"} &&
                    chosen.learning->candidate.text == templates[expected - 1].text, "bounded selection lost raw numeric provenance");
        }},
        {"input/idle-special-keys-pass-through", [] {
            Session s; for (auto key : {KeyCode::Enter, KeyCode::Backspace, KeyCode::Cancel, KeyCode::Space})
                require(!s.key({key}).consumed, "idle key must pass through");
        }},
        {"input/terminal-n", [] { Session s; s.type("n"); s.key({KeyCode::Enter}); equal(s.committed, U"ん"); }},
        {"input/native-composition-does-not-flush-pending-romaji", [] {
            Session s; s.type("Nihon"); equal(s.engine.composition_text(), U"にほn");
            equal(s.engine.literal_text(), U"にほん"); s.key({KeyCode::Space}); equal(s.engine.composition_text(), U"日本");
        }},
        {"input/native-composition-omits-okuri-marker", [] {
            Session s; s.type("KaK"); equal(s.engine.composition_text(), U"かk");
            equal(s.engine.preedit(), U"▽か*k"); s.type("u"); equal(s.engine.composition_text(), U"書く");
        }},
        {"input/katakana-mode", [] { Session s; s.type("qkanaqkana"); equal(s.committed, U"カナかな"); }},
        {"input/latin-mode", [] { Session s; s.type("l"); require(!s.key({KeyCode::Character, 'A'}).consumed, "Latin must pass through"); s.key({KeyCode::Hiragana}); s.type("a"); equal(s.committed, U"あ"); }},
        {"input/fullwidth-latin-printable-ascii", [] {
            Session s; s.type("L");
            require(s.engine.mode() == Mode::FullWidthLatin, "L did not select fullwidth Latin");
            for (char ch = ' '; ch <= '~'; ++ch) {
                char32_t expected = static_cast<char32_t>(ch) + 0xfee0;
                switch (ch) {
                case ' ': expected = U'　'; break;
                case '"': expected = U'”'; break;
                case '\'': expected = U'’'; break;
                case '-': expected = U'−'; break;
                case '`': expected = U'‘'; break;
                case '~': expected = U'〜'; break;
                default: break;
                }
                const auto result = s.key({KeyCode::Character, ch});
                require(result.consumed && !result.learning && !result.conversion_started, "fullwidth character triggered conversion or learning");
                equal(result.committed, std::u32string(1, expected));
                require(s.engine.stage() == Stage::Direct && s.engine.preedit().empty() && s.engine.composition_text().empty(),
                    "fullwidth Latin retained composition");
            }
            equal(s.key({KeyCode::Space}).committed, U"　");
            for (const auto code : {KeyCode::Enter, KeyCode::Backspace, KeyCode::Cancel, KeyCode::PageDown, KeyCode::PageUp, KeyCode::SelectCandidate})
                require(!s.key({code}).consumed, "fullwidth Latin captured an application editing key");
            for (const auto ch : {'\x1f', '\x7f', static_cast<char>(0x80)})
                require(!s.key({KeyCode::Character, ch}).consumed, "fullwidth Latin accepted non-ASCII input");
        }},
        {"input/fullwidth-latin-return-and-reset", [] {
            for (const auto mode : {Mode::Hiragana, Mode::Katakana}) {
                Session s; s.engine.set_mode(mode); s.type("LqlQL/");
                equal(s.committed, U"ｑｌＱＬ／");
                s.engine.reset();
                require(s.engine.mode() == Mode::FullWidthLatin, "reset changed fullwidth mode");
                s.key({KeyCode::Hiragana}); s.type("kana"); equal(s.committed, U"ｑｌＱＬ／かな");
                s.engine.set_mode(Mode::FullWidthLatin); s.type("a"); equal(s.committed, U"ｑｌＱＬ／かなａ");
                s.engine.set_mode(Mode::Latin);
                require(!s.key({KeyCode::Character, 'L'}).consumed, "ASCII Latin L switched to fullwidth");
            }
            Session abbrev; abbrev.type("/AbL"); equal(abbrev.engine.preedit(), U"▽AbL");
            require(abbrev.engine.abbrev() && abbrev.engine.mode() == Mode::Hiragana, "abbrev L changed mode");
        }},
        {"input/fullwidth-latin-prefix-and-trial", [] {
            for (const auto mode : {Mode::Hiragana, Mode::Katakana}) {
                for (const auto prefix : {"d", "ky", "n", "nn"}) {
                    Session s; s.engine.set_mode(mode); s.type(prefix);
                    const auto revision = s.engine.revision();
                    require(s.engine.would_handle({KeyCode::Character, 'L'}) && s.engine.revision() == revision, "fullwidth probe mutated input");
                    auto trial = s.engine; trial.handle({KeyCode::Character, 'L'});
                    require(s.engine.mode() == mode && !s.engine.preedit().empty(), "fullwidth trial changed original");
                    s.type("Labc");
                    const auto kana = std::string_view(prefix).starts_with('n') ? (mode == Mode::Hiragana ? U"ん" : U"ン") : U"";
                    equal(s.committed, std::u32string(kana) + U"ａｂｃ");
                    require(s.engine.mode() == Mode::FullWidthLatin && s.engine.preedit().empty(), "failed prefix blocked fullwidth mode");
                }
            }
        }},
        {"conversion/fullwidth-latin-commits-reading-and-selection", [] {
            for (const auto input : {"Kanji", "Kad", "KaK", "Kan"}) {
                Session s; s.type(input); s.type("Labc");
                const auto kana = std::string_view(input) == "Kanji" ? U"かんじ" : std::string_view(input) == "Kan" ? U"かん" : U"か";
                equal(s.committed, std::u32string(kana) + U"ａｂｃ");
                require(s.engine.mode() == Mode::FullWidthLatin && s.engine.stage() == Stage::Direct, "fullwidth mode retained reading/okuri");
            }
            Session s; s.type("Kanji"); s.key({KeyCode::Space});
            const auto result = s.key({KeyCode::Character, 'L'});
            require(result.learning && result.learning->candidate.text == U"漢字", "L lost candidate learning");
            s.type("abc"); equal(s.committed, U"漢字ａｂｃ");
        }},
        {"input/shifted-symbol-before-fullwidth-command", [] {
            Session s; s.type("zlzL"); equal(s.committed, U"→⇒");
            require(s.engine.mode() == Mode::Hiragana && s.engine.preedit().empty(), "zL entered fullwidth mode");
            s.type("KazL"); equal(s.engine.preedit(), U"▽か⇒");
        }},
        {"input/failed-prefix-mode-commands", [] {
            for (const auto mode : {Mode::Hiragana, Mode::Katakana}) {
                for (const auto prefix : {"d", "ky", "n", "nn"}) {
                    const auto expected = std::string_view(prefix).starts_with('n') ? (mode == Mode::Hiragana ? U"ん" : U"ン") : U"";
                    Session latin; latin.engine.set_mode(mode); latin.type(prefix);
                    const auto revision = latin.engine.revision();
                    require(latin.engine.would_handle({KeyCode::Character, 'l'}) && latin.engine.revision() == revision, "mode probe changed prefix");
                    auto trial = latin.engine; trial.handle({KeyCode::Character, 'l'});
                    require(latin.engine.mode() == mode && !latin.engine.preedit().empty(), "trial changed original prefix");
                    latin.type("l"); equal(latin.committed, expected); equal(latin.engine.preedit(), U"");
                    require(latin.engine.mode() == Mode::Latin && !latin.key({KeyCode::Character, 's'}).consumed, "failed prefix blocked Latin");
                    Session kana; kana.engine.set_mode(mode); kana.type(std::string(prefix) + "q"); equal(kana.committed, expected);
                    require(kana.engine.mode() != mode && kana.engine.mode() != Mode::Latin, "failed prefix blocked kana toggle");
                }
            }
        }},
        {"input/failed-prefix-abbrev-and-symbols", [] {
            for (const auto prefix : {"d", "n", "nn"}) {
                Session s; s.type(std::string(prefix) + "/dlq");
                require(s.engine.abbrev(), "failed prefix blocked abbrev"); equal(s.engine.preedit(), U"▽dlq");
                equal(s.committed, std::string_view(prefix).starts_with('n') ? U"ん" : U"");
            }
            Session symbols; symbols.type("zlz/"); equal(symbols.committed, U"→・");
            require(symbols.engine.mode() == Mode::Hiragana && !symbols.engine.abbrev(), "valid rule dispatched a command");
        }},
        {"conversion/failed-prefix-reading-and-okuri-commands", [] {
            for (const auto input : {"Kadl", "KaKl", "Kal", "Kanl"}) {
                Session s; s.type(input); equal(s.committed, std::string_view(input) == "Kanl" ? U"かん" : U"か");
                require(s.engine.mode() == Mode::Latin && s.engine.stage() == Stage::Direct && s.engine.preedit().empty(), "Latin retained reading or okuri");
            }
            Session kana; kana.type("Kanq"); equal(kana.committed, U"カン"); equal(kana.engine.preedit(), U"");
        }},
        {"input/host-mode-switch", [] {
            Session s; s.type("Kanji"); s.key({KeyCode::Space}); const auto revision = s.engine.revision();
            s.engine.set_mode(Mode::Katakana); equal(s.engine.preedit(), U"");
            require(s.engine.revision() > revision && s.engine.stage() == Stage::Direct, "host switch retained conversion");
            s.type("a"); equal(s.committed, U"ア");
            s.type("/unknown"); s.key({KeyCode::Space}); s.type("ka");
            s.engine.set_mode(Mode::Latin);
            require(!s.engine.registering() && !s.key({KeyCode::Character, 'A'}).consumed, "host switch retained registration");
            s.engine.set_mode(Mode::Hiragana); s.type("a"); equal(s.committed, U"アあ");
        }},
        {"conversion/reading-and-first-candidate", [] { Session s; s.type("Kanji"); equal(s.engine.preedit(), U"▽かんじ"); s.key({KeyCode::Space}); equal(s.engine.preedit(), U"▼漢字"); s.key({KeyCode::Enter}); equal(s.committed, U"漢字"); equal(s.engine.preedit(), U""); }},
        {"conversion/next-previous", [] { Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.key({KeyCode::Space}); equal(s.engine.preedit(), U"▼感じ"); s.type("x"); equal(s.engine.preedit(), U"▼漢字"); s.type("x"); equal(s.engine.preedit(), U"▽かんじ"); }},
        {"conversion/exhaustion-retains-selection", [] { Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.key({KeyCode::Space}); require(s.key({KeyCode::Space}).candidates_exhausted, "exhaustion must be signalled"); equal(s.engine.preedit(), U"▼感じ"); }},
        {"conversion/page-keys-clamp-without-confirming-or-registering", [] {
            auto dictionary = std::make_shared<MemoryDictionary>(); std::vector<Candidate> candidates;
            for (int i = 0; i < 16; ++i) candidates.push_back({std::to_string(i), U"候補" + ascii(std::to_string(i)), {}});
            dictionary->add({U"かんじ"}, candidates);
            Session s{Engine(dictionary)}; s.type("Kanji"); s.key({KeyCode::Space});
            for (const auto expected : {7u, 14u, 15u, 15u}) {
                const auto revision = s.engine.revision();
                require(s.engine.would_handle({KeyCode::PageDown}) && s.engine.revision() == revision, "page probe mutated engine");
                const auto result = s.key({KeyCode::PageDown});
                require(result.consumed && !result.learning && !result.registration && s.engine.candidate_index() == expected, "page down changed selection incorrectly");
            }
            for (const auto expected : {8u, 1u, 0u, 0u}) {
                s.key({KeyCode::PageUp}); require(s.engine.candidate_index() == expected, "page up did not clamp");
            }
            s.key({KeyCode::PageDown}); const auto selected = s.key({KeyCode::Enter});
            equal(s.committed, U"候補7"); require(selected.learning && selected.learning->candidate.text == U"候補7", "page selected wrong learning event");
        }},
        {"conversion/numeric-selection-on-every-page-with-okuri", [] {
            auto dictionary = std::make_shared<MemoryDictionary>(); std::vector<Candidate> candidates;
            for (int i = 0; i < 16; ++i) candidates.push_back({std::to_string(i), U"候補" + ascii(std::to_string(i)), U"注釈"});
            dictionary->add({U"か", 'k'}, candidates);
            for (std::size_t index = 0; index < candidates.size(); ++index) {
                Session s{Engine(dictionary)}; s.type("KaKu");
                for (std::size_t page = 0; page < index / candidate_page_size; ++page) s.key({KeyCode::PageDown});
                const Key select{KeyCode::Character, static_cast<char>('1' + index % candidate_page_size)};
                const auto revision = s.engine.revision();
                require(s.engine.would_handle(select) && s.engine.revision() == revision, "numeric probe changed state");
                const auto result = s.key(select);
                equal(s.committed, candidates[index].text + U"く");
                require(result.consumed && result.learning && result.learning->candidate.id == candidates[index].id &&
                    result.learning->okuri == U"く" && s.engine.stage() == Stage::Direct, "numeric selection learned wrong candidate");
            }
        }},
        {"conversion/missing-shortcut-and-host-index", [] {
            Session s; s.type("Kanji"); s.key({KeyCode::Space});
            for (const auto select : {Key{KeyCode::Character, '7'}, Key{KeyCode::SelectCandidate, 0, 2},
                                      Key{KeyCode::SelectCandidate, 0, std::numeric_limits<std::size_t>::max()}}) {
                const auto result = s.key(select);
                require(result.consumed && !result.learning && !result.registration && result.committed.empty(), "missing row confirmed or leaked key");
                equal(s.engine.preedit(), U"▼漢字");
            }
            const auto result = s.key({KeyCode::SelectCandidate, 0, 1});
            equal(result.committed, U"感じ"); require(result.learning && result.learning->candidate.id == "kanji-2", "host index ignored");
        }},
        {"conversion/numbers-outside-selection-and-after-confirmation", [] {
            for (const auto input : {"", "k", "Kanji", "KaK", "/abbrev", "l"}) {
                Session s; s.type(input); const auto before = s.engine.preedit(); const auto revision = s.engine.revision();
                require(!s.engine.would_handle({KeyCode::SelectCandidate}) && !s.key({KeyCode::SelectCandidate}).consumed &&
                    s.engine.revision() == revision, "host selection claimed outside selection");
                equal(s.engine.preedit(), before);
            }
            Session direct; direct.type("1234567890"); equal(direct.committed, U"1234567890");
            Session abbrev; abbrev.type("/123"); abbrev.key({KeyCode::Enter}); equal(abbrev.committed, U"123");
            Session after; after.type("Kanji"); after.key({KeyCode::Space}); after.key({KeyCode::Enter}); after.type("2");
            equal(after.committed, U"漢字2");
            for (const char ch : std::string("890")) {
                Session other; other.type("Kanji"); other.key({KeyCode::Space}); other.key({KeyCode::Character, ch});
                equal(other.committed, U"漢字" + ascii(std::string(1, ch)));
            }
        }},
        {"conversion/direct-selection-trial-and-learning-policy", [] {
            for (const auto source : {CandidateSource::Dictionary, CandidateSource::GeneratedLong}) {
                for (const auto policy : {LearningPolicy::Learn, LearningPolicy::DoNotLearn}) {
                    auto dictionary = std::make_shared<MemoryDictionary>();
                    dictionary->add({U"かな"}, {{"one", U"仮名", {}, source, policy}});
                    Session s{Engine(dictionary)}; s.type("Kana"); s.key({KeyCode::Space});
                    const auto revision = s.engine.revision(); auto trial = s.engine;
                    const auto result = trial.handle({KeyCode::Character, '1'});
                    equal(result.committed, U"仮名"); equal(s.engine.preedit(), U"▼仮名");
                    require(s.engine.revision() == revision && result.learning.has_value() ==
                        (source != CandidateSource::GeneratedLong && policy == LearningPolicy::Learn), "trial state or policy changed");
                    s.key({KeyCode::Character, '1'}); equal(s.committed, U"仮名");
                }
            }
        }},
        {"conversion/page-keys-pass-through-outside-selection", [] {
            for (const auto input : {"", "k", "Kanji", "KaK", "/abbrev", "l"}) {
                Session s; s.type(input); const auto before = s.engine.preedit(), committed = s.committed; const auto revision = s.engine.revision();
                for (const auto key : {KeyCode::PageUp, KeyCode::PageDown})
                    require(!s.engine.would_handle({key}) && !s.key({key}).consumed, "page claimed outside candidate selection");
                equal(s.engine.preedit(), before); equal(s.committed, committed);
                require(s.engine.revision() == revision, "unhandled page changed revision");
            }
        }},
        {"conversion/page-keys-preserve-okuri-and-abbrev", [] {
            for (const auto input : {"KaKu", "/AI"}) {
                auto dictionary = std::make_shared<MemoryDictionary>();
                dictionary->add({U"か", 'k'}, {{"one", U"書", {}}, {"two", U"描", {}}});
                dictionary->add({U"AI"}, {{"one", U"人工知能", {}}, {"two", U"知能", {}}});
                Session s{Engine(dictionary)}; s.type(input); if (s.engine.abbrev()) s.key({KeyCode::Space});
                auto trial = s.engine; trial.handle({KeyCode::PageDown}); require(s.engine.candidate_index() == 0, "page trial changed original");
                s.key({KeyCode::PageDown}); const auto result = s.key({KeyCode::Enter});
                equal(s.committed, std::string_view(input) == "KaKu" ? U"描く" : U"知能");
                require(result.learning.has_value(), "page confirmed candidate did not learn");
            }
        }},
        {"conversion/cancel-twice", [] { Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.key({KeyCode::Cancel}); equal(s.engine.preedit(), U"▽かんじ"); s.key({KeyCode::Cancel}); equal(s.engine.preedit(), U""); equal(s.committed, U""); }},
        {"conversion/continue-typing", [] { Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.type("desu"); equal(s.committed, U"漢字です"); }},
        {"conversion/okuri", [] { Session s; s.type("KaKu"); equal(s.engine.preedit(), U"▼書く"); s.key({KeyCode::Space}); equal(s.engine.preedit(), U"▼描く"); s.key({KeyCode::Enter}); equal(s.committed, U"描く"); }},
        {"conversion/shift-release-during-first-kana", [] {
            for (const auto input : {"Kanji", "KAnji"}) {
                Session s; s.type(input); equal(s.engine.preedit(), U"▽かんじ");
                s.key({KeyCode::Space}); s.key({KeyCode::Enter}); equal(s.committed, U"漢字");
            }
            for (const auto input : {"Kyou", "KYou", "KYOu"}) {
                Session s; s.type(input); equal(s.engine.preedit(), U"▽きょう");
                require(s.engine.stage() == Stage::Reading, "extra Shift started okuri inside the first kana");
            }
            Session s; s.type("NEko"); equal(s.engine.preedit(), U"▽ねこ");
        }},
        {"conversion/shift-release-with-okuri", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"ころ", 'n'}, {{"korobu", U"転", U""}});
            for (const auto input : {"KoroNde", "KOroNde", "KOroNDe", "KOroNDE"}) {
                Session s{Engine(dictionary)}; s.type(input);
                equal(s.engine.preedit(), U"▼転んで");
                s.key({KeyCode::Enter}); equal(s.committed, U"転んで");
            }
            for (const auto input : {"KaKu", "KAKu", "KaKU", "KAKU"}) {
                Session s; s.type(input); equal(s.engine.preedit(), U"▼書く");
            }
        }},
        {"conversion/shift-keeps-okuri-boundary-and-terminal-n", [] {
            Session s; s.type("KAnJ"); equal(s.engine.preedit(), U"▽かん*j");
            s.type("I"); equal(s.engine.preedit(), U"▽かん*じ");
            Session vowel; vowel.type("AI"); equal(vowel.engine.preedit(), U"▽あ*い");
        }},
        {"conversion/shift-release-after-backspace-and-cancel", [] {
            Session s; s.type("KY"); s.key({KeyCode::Backspace}); equal(s.engine.preedit(), U"▽"); s.type("KAnji");
            equal(s.engine.preedit(), U"▽かんじ");
            s.key({KeyCode::Cancel}); s.type("KAKU"); equal(s.engine.preedit(), U"▼書く");
            s.key({KeyCode::Cancel}); equal(s.engine.preedit(), U"▽か*く");
        }},
        {"conversion/shift-release-in-katakana-mode", [] {
            Session s; s.type("qKAnji"); equal(s.engine.preedit(), U"▽カンジ");
            s.key({KeyCode::Space}); equal(s.engine.preedit(), U"▼漢字");
            s.key({KeyCode::Cancel}); s.key({KeyCode::Cancel}); s.type("KAKU");
            equal(s.engine.preedit(), U"▼書ク");
        }},
        {"conversion/okuri-continued", [] { Session s; s.type("TaBeru"); equal(s.committed, U"食べる"); }},
        {"conversion/okuri-cancel", [] { Session s; s.type("KaKu"); s.key({KeyCode::Cancel}); equal(s.engine.preedit(), U"▽か*く"); s.key({KeyCode::Backspace}); equal(s.engine.preedit(), U"▽か*"); s.key({KeyCode::Backspace}); equal(s.engine.preedit(), U"▽か"); }},
        {"conversion/missing-word-preserves-reading", [] { Session s; s.type("Michi"); require(s.key({KeyCode::Space}).dictionary_miss, "missing lookup must be signalled"); equal(s.engine.preedit(), U"▽みち"); s.key({KeyCode::Enter}); equal(s.committed, U"みち"); }},
        {"conversion/kana-confirmation", [] { Session s; s.type("Kanjiq"); equal(s.committed, U"カンジ"); }},
        {"conversion/terminal-n-lookup", [] { Session s; s.type("Nihon"); s.key({KeyCode::Space}); equal(s.engine.preedit(), U"▼日本"); }},
        {"conversion/reset-does-not-reuse-candidates", [] { Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.engine.reset(); s.type("a"); equal(s.committed, U"あ"); require(s.engine.candidates().empty(), "candidates survived reset"); }},
        {"conversion/backspace-confirms-selected-candidate-minus-last-character", [] {
            Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.key({KeyCode::Space});
            const auto result = s.key({KeyCode::Backspace}); equal(result.committed, U"感");
            require(result.consumed && result.learning.has_value(), "Backspace did not confirm the selection");
            equal(result.learning->candidate.text, U"感じ"); equal(result.learning->candidate.annotation, U"感覚");
            require(result.learning->candidate.id == "kanji-2" && result.learning->key == LookupKey{U"かんじ"}, "wrong candidate learned");
            require(s.engine.stage() == Stage::Direct && s.engine.candidates().empty(), "Backspace retained conversion state");
            equal(s.engine.preedit(), U""); require(!s.key({KeyCode::Enter}).learning, "Backspace learned twice");
            s.type("a"); equal(s.committed, U"感あ");
        }},
        {"conversion/backspace-deletes-one-unicode-character-without-touching-prefix", [] {
            for (const auto text : {U"漢", U"𠮷", U"漢𠮷", U"𠮷字"}) {
                auto dictionary = std::make_shared<MemoryDictionary>(); dictionary->add({U"かな"}, {{"word", text, U""}});
                Session s{Engine(dictionary)}; s.type("aKana"); s.key({KeyCode::Space});
                const auto result = s.key({KeyCode::Backspace}); auto expected = std::u32string(text); expected.pop_back();
                equal(result.committed, expected); equal(s.committed, U"あ" + expected);
                require(result.learning.has_value(), "deleted single-character candidate lost learning");
                equal(result.learning->candidate.text, text); equal(s.engine.preedit(), U"");
                require(!s.engine.would_handle({KeyCode::Backspace}), "confirmed deletion consumes the next Backspace");
            }
        }},
        {"conversion/backspace-okuri-preserves-learning-identity-and-navigation", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"ころ", 'n'}, {{"first", U"転", U""}, {"second", U"頃", U""}});
            for (const auto mode : {Mode::Hiragana, Mode::Katakana}) {
                Session s{Engine(dictionary)}; s.engine.set_mode(mode); s.type("KoroNde");
                const auto partial = s.key({KeyCode::Backspace});
                require(partial.consumed && partial.committed.empty() && !partial.learning, "partial okuri deletion confirmed");
                equal(s.engine.preedit(), mode == Mode::Hiragana ? U"▼転ん" : U"▼転ン");
                equal(s.engine.scoring_text(0), U"転ん"); equal(s.engine.inference_reading(true), U"ころん");
                require(!s.engine.can_reorder_candidates(), "deleted okuri allowed reordering");
                s.key({KeyCode::Space}); equal(s.engine.candidate_text(1), mode == Mode::Hiragana ? U"頃ん" : U"頃ン");
                s.type("x"); s.key({KeyCode::PageDown});
                const auto result = s.key({KeyCode::Backspace}); equal(result.committed, U"頃");
                require(result.learning && result.learning->key == LookupKey{U"ころ", 'n'}, "okuri deletion lost learning key");
                equal(result.learning->candidate.text, U"頃"); equal(result.learning->okuri, U"んで");
                equal(s.engine.preedit(), U"");
            }
        }},
        {"conversion/backspace-okuri-cancel-keeps-deletion", [] {
            auto dictionary = std::make_shared<MemoryDictionary>(); dictionary->add({U"ころ", 'n'}, {{"word", U"転", U""}});
            for (const auto cancel : {Key{KeyCode::Cancel}, Key{KeyCode::Character, 'x'}}) {
                Session s{Engine(dictionary)}; s.type("KoroNde"); s.key({KeyCode::Backspace}); s.key(cancel);
                equal(s.engine.preedit(), U"▽ころん"); require(s.engine.stage() == Stage::Reading, "deleted okuri kept old lookup boundary");
                s.type("a"); equal(s.engine.preedit(), U"▽ころんあ");
            }
        }},
        {"conversion/probe-is-pure", [] { Session s; s.type("Kanji"); const auto revision = s.engine.revision(); for (int i = 0; i < 5; ++i) require(s.engine.would_handle({KeyCode::Space}), "expected handled key"); require(s.engine.revision() == revision, "probe changed revision"); equal(s.engine.preedit(), U"▽かんじ"); }},
        {"conversion/copy-is-independent", [] { Session s; s.type("Kanji"); auto trial = s.engine; trial.handle({KeyCode::Space}); equal(s.engine.preedit(), U"▽かんじ"); equal(trial.preedit(), U"▼漢字"); }},
        {"abbrev/entry-and-literal-spelling", [] {
            Session s; s.type("/"); require(s.engine.abbrev(), "slash did not enter abbrev");
            equal(s.engine.preedit(), U"▽"); equal(s.engine.composition_text(), U"");
            s.type("SKKqlx-1.,/"); equal(s.engine.preedit(), U"▽SKKqlx-1.,/");
            s.key({KeyCode::Enter}); equal(s.committed, U"SKKqlx-1.,/");
            require(!s.engine.abbrev(), "confirm retained abbrev");
            s.type("a"); equal(s.committed, U"SKKqlx-1.,/あ");
        }},
        {"abbrev/case-sensitive-lookup-and-candidates", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"skk"}, {{"lower", U"かな漢字変換", U"注釈"}, {"second", U"日本語入力", U""}});
            dictionary->add({U"SKK"}, {{"upper", U"大文字", U""}});
            Session s{Engine(dictionary)}; s.type("/skk"); s.key({KeyCode::Space});
            equal(s.engine.preedit(), U"▼かな漢字変換"); s.key({KeyCode::Space});
            equal(s.engine.preedit(), U"▼日本語入力"); s.type("x");
            equal(s.engine.preedit(), U"▼かな漢字変換"); s.key({KeyCode::Enter});
            s.type("/SKK"); s.key({KeyCode::Space}); s.type("desu");
            equal(s.committed, U"かな漢字変換大文字です");
        }},
        {"abbrev/cancel-candidate-keeps-ascii-editing", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"q"}, {{"q", U"候補", U""}});
            for (const auto cancel : {Key{KeyCode::Cancel}, Key{KeyCode::Character, 'x'}}) {
                Session s{Engine(dictionary)}; s.type("/q"); s.key({KeyCode::Space}); s.key(cancel);
                equal(s.engine.preedit(), U"▽q"); require(s.engine.abbrev(), "candidate cancel lost abbrev");
                s.type("l"); equal(s.engine.preedit(), U"▽ql");
                s.key({KeyCode::Cancel}); s.type("a"); equal(s.committed, U"あ");
            }
        }},
        {"abbrev/backspace-to-empty-and-exit", [] {
            Session s; s.type("/a"); s.key({KeyCode::Backspace});
            equal(s.engine.preedit(), U"▽"); require(s.engine.abbrev(), "last deletion prematurely exited abbrev");
            require(!s.key({KeyCode::Space}).dictionary_miss, "empty abbrev requested a lookup");
            s.key({KeyCode::Backspace}); require(!s.engine.abbrev(), "empty backspace did not exit abbrev");
            s.type("a"); equal(s.committed, U"あ");
        }},
        {"abbrev/missing-word-and-control-j", [] {
            Session s; s.type("/Missing"); require(s.key({KeyCode::Space}).dictionary_miss, "abbrev miss not signalled");
            equal(s.engine.preedit(), U"▽Missing"); s.key({KeyCode::Hiragana});
            require(!s.engine.abbrev(), "C-j retained abbrev"); s.type("a"); equal(s.committed, U"Missingあ");
        }},
        {"abbrev/katakana-return-and-latin-pass-through", [] {
            Session s; s.type("q/Test"); equal(s.engine.preedit(), U"▽Test");
            s.key({KeyCode::Enter}); s.type("a"); equal(s.committed, U"Testア");
            s.type("l"); require(!s.key({KeyCode::Character, '/'}).consumed, "Latin slash entered abbrev");
            require(!s.engine.abbrev(), "Latin slash changed mode");
        }},
        {"abbrev/copy-probe-and-reset", [] {
            Session s; s.type("/SK"); const auto revision = s.engine.revision();
            require(s.engine.would_handle({KeyCode::Character, 'K'}), "abbrev key not claimed");
            require(s.engine.revision() == revision, "abbrev probe mutated state");
            auto copy = s.engine; copy.handle({KeyCode::Character, 'K'});
            equal(s.engine.preedit(), U"▽SK"); equal(copy.preedit(), U"▽SKK");
            s.engine.reset(); s.type("a"); equal(s.committed, U"あ");
        }},
        {"learning/explicit-confirm-once-with-selected-metadata", [] {
            for (const auto confirm : {KeyCode::Enter, KeyCode::Hiragana}) {
                Session s; s.type("Kanji");
                require(!s.key({KeyCode::Space}).learning, "lookup learned before confirmation");
                require(!s.key({KeyCode::Space}).learning, "navigation learned before confirmation");
                require(!s.key({KeyCode::Space}).learning, "candidate exhaustion learned before confirmation");
                const auto result = s.key({confirm});
                require(result.learning.has_value(), "selected candidate was not emitted");
                const auto& event = *result.learning;
                require(event.key == LookupKey{U"かんじ"} && event.okuri.empty(), "wrong learning key");
                equal(event.candidate.text, U"感じ"); equal(event.candidate.annotation, U"感覚");
                require(event.candidate.id == "kanji-2" && event.candidate.source == CandidateSource::Dictionary, "candidate metadata lost");
                require(!s.key({KeyCode::Enter}).learning && !s.key({KeyCode::Hiragana}).learning, "duplicate learning event");
            }
        }},
        {"learning/implicit-confirm-separates-following-input", [] {
            Session s; s.type("Kanji"); s.key({KeyCode::Space});
            const auto result = s.key({KeyCode::Character, 'a'});
            equal(result.committed, U"漢字あ"); require(result.learning.has_value(), "implicit confirmation missing");
            equal(result.learning->candidate.text, U"漢字"); equal(result.learning->key.reading, U"かんじ");
            s.type("Kanji"); s.key({KeyCode::Space});
            const auto next = s.key({KeyCode::Character, 'N'});
            require(next.learning.has_value() && s.engine.stage() == Stage::Reading, "new conversion lost old event");
            s.type("ihon"); s.key({KeyCode::Space});
            const auto japanese = s.key({KeyCode::Enter});
            require(japanese.learning.has_value(), "new conversion missing event"); equal(japanese.learning->key.reading, U"にほん");
            equal(next.learning->candidate.text, U"漢字");
        }},
        {"learning/okuri-stem-and-normalized-reading", [] {
            for (const auto sequence : {"KaKU", "qKaKU"}) {
                Session s; s.type(sequence); s.key({KeyCode::Space});
                const auto result = s.key({KeyCode::Enter}); require(result.learning.has_value(), "okuri event missing");
                require(result.learning->key == LookupKey{U"か", 'k'}, "okuri key changed with display mode");
                equal(result.learning->okuri, U"く"); equal(result.learning->candidate.text, U"描");
            }
        }},
        {"learning/abbrev-preserves-case", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"SKK"}, {{"upper", U"日本語入力", U""}});
            Session s{Engine(dictionary)}; s.type("/SKK"); s.key({KeyCode::Space});
            const auto result = s.key({KeyCode::Enter}); require(result.learning.has_value(), "abbrev event missing");
            require(result.learning->key == LookupKey{U"SKK"}, "abbrev learning case changed");
        }},
        {"learning/cancel-edit-and-reset-do-not-learn", [] {
            for (const auto cancel : {Key{KeyCode::Cancel}, Key{KeyCode::Character, 'x'}}) {
                Session s; s.type("Kanji"); s.key({KeyCode::Space});
                require(!s.key(cancel).learning && !s.key({KeyCode::Enter}).learning, "canceled candidate was learned");
            }
            Session s; s.type("Kanji"); s.key({KeyCode::Space}); s.engine.reset();
            require(!s.key({KeyCode::Enter}).learning, "reset retained learning");
        }},
        {"learning/literal-and-missing-words-do-not-learn", [] {
            for (const auto sequence : {"kana", "n", "Kanji", "/literal"}) {
                Session s; s.type(sequence); require(!s.key({KeyCode::Enter}).learning, "literal input learned");
            }
            Session s; s.type("Michi"); require(!s.key({KeyCode::Space}).learning, "dictionary miss learned");
            require(!s.key({KeyCode::Enter}).learning, "missing word learned without registration");
        }},
        {"learning/policy-controls-generated-and-dictionary-candidates", [] {
            for (const auto source : {CandidateSource::Dictionary, CandidateSource::GeneratedLong, CandidateSource::GeneratedFallback}) {
                for (const auto policy : {LearningPolicy::Learn, LearningPolicy::DoNotLearn}) {
                    auto dictionary = std::make_shared<MemoryDictionary>();
                    dictionary->add({U"かな"}, {{"candidate", U"仮名", U"注釈", source, policy}});
                    for (const auto confirm : {KeyCode::Enter, KeyCode::Backspace}) {
                        Session s{Engine(dictionary)}; s.type("Kana"); s.key({KeyCode::Space});
                        const auto result = s.key({confirm}); equal(result.committed, confirm == KeyCode::Enter ? U"仮名" : U"仮");
                        require(result.learning.has_value() == (policy == LearningPolicy::Learn && source != CandidateSource::GeneratedLong),
                            "learning policy or long-generation exclusion ignored");
                        if (result.learning) require(result.learning->candidate.source == source, "candidate source changed");
                    }
                }
            }
        }},
        {"learning/trial-does-not-mutate-shared-dictionary", [] {
            auto dictionary = demo_dictionary(); Session s{Engine(dictionary)}; s.type("Kanji"); s.key({KeyCode::Space}); s.key({KeyCode::Space});
            auto trial = s.engine; const auto revision = s.engine.revision();
            const auto proposed = trial.handle({KeyCode::Enter}); require(proposed.learning.has_value(), "trial event missing");
            equal(s.engine.preedit(), U"▼感じ"); require(s.engine.revision() == revision, "trial modified original state");
            equal(dictionary->lookup({U"かんじ"})[0].text, U"漢字");
            const auto retried = s.key({KeyCode::Enter}); require(retried.learning.has_value(), "retry event missing");
            equal(retried.learning->candidate.text, proposed.learning->candidate.text);
            require(!s.key({KeyCode::Enter}).learning, "applied confirmation emitted twice");
        }},
        {"unicode/non-bmp", [] { require(utf8(U"𠮷") == "\xf0\xa0\xae\xb7", "non-BMP UTF-8 failed"); equal(katakana(U"かな𠮷"), U"カナ𠮷"); }},
        {"state/random-key-invariants", [] {
            Session s; std::mt19937 random(12345);
            const std::string alphabet = "KanjiTaBeruqxlL'-,/127890";
            for (int i = 0; i < 10000; ++i) {
                const auto choice = random() % (alphabet.size() + 7);
                const Key key = choice < alphabet.size() ? Key{KeyCode::Character, alphabet[choice]} : Key{static_cast<KeyCode>(1 + random() % 8), 0, random() % 20};
                const bool expected = s.engine.would_handle(key);
                const auto result = s.key(key);
                require(result.consumed == expected, "probe disagrees with handler");
                if (result.learning) require(result.consumed && (!result.committed.empty() || key.code == KeyCode::Backspace) && result.learning->candidate.learning == LearningPolicy::Learn &&
                    result.learning->candidate.source != CandidateSource::GeneratedLong,
                    "invalid learning event");
                require(result.committed.find(U'▽') == std::u32string::npos && result.committed.find(U'▼') == std::u32string::npos, "marker committed");
                if (s.engine.stage() == Stage::Selecting) require(s.engine.candidate_index() < s.engine.candidates().size(), "invalid candidate index");
                if (i % 50 == 0) s.engine.reset();
            }
        }}
    };
    int failed = 0;
    for (const auto& [name, run] : cases) {
        try { run(); std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& error) { ++failed; std::cerr << "FAIL " << name << ": " << error.what() << '\n'; }
    }
    std::cout << cases.size() - failed << '/' << cases.size() << " passed\n";
    return failed ? 1 : 0;
}

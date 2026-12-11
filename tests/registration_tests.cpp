#include "nskkzime/engine.h"
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>

using namespace nskkzime;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void equal(std::u32string_view actual, std::u32string_view expected) {
    if (actual != expected) throw std::runtime_error("expected " + utf8(expected) + ", got " + utf8(actual));
}
struct Session {
    Engine engine{demo_dictionary()};
    std::u32string document;
    std::vector<LearningEvent> saved;
    Result key(Key k) {
        const auto result = engine.handle(k); document += result.committed;
        if (result.learning) saved.push_back(*result.learning);
        if (result.registration && result.learning) engine.remember_registration(*result.learning);
        return result;
    }
    void type(std::string_view keys) { for (const auto ch : keys) key({KeyCode::Character, ch}); }
    void space() { key({KeyCode::Space}); }
    void enter() { key({KeyCode::Enter}); }
    void cancel() { key({KeyCode::Cancel}); }
    void start(std::string_view reading = "Michi") { type(reading); space(); check(engine.registering(), "registration did not start"); }
};
}
int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests{
        {"paste-settles-only-the-current-draft", [] {
            Session s;
            check(s.engine.paste_registration(U"x") == RegistrationPaste::Inactive, "paste outside registration");
            s.start("/outer"); s.type("n");
            check(s.engine.paste_registration(U"OpenAI😀\r\n") == RegistrationPaste::Appended, "literal paste failed");
            equal(s.engine.registration_text(), U"んOpenAI😀");
            s.start("/inner"); s.type("Kanji"); s.space();
            check(s.engine.paste_registration(U"X/1\n") == RegistrationPaste::Appended, "candidate paste failed");
            equal(s.engine.registration_text(), U"漢字X/1"); equal(s.engine.composition_text(), U"outer");
            check(s.saved.empty(), "paste registered a word");
            s.cancel(); s.cancel(); equal(s.engine.registration_text(), U"んOpenAI😀");
            s.key({KeyCode::Backspace}); s.enter();
            equal(s.document, U"んOpenAI"); check(s.saved.size() == 1, "explicit registration did not save exactly once");
        }},
        {"invalid-paste-preserves-selection-and-draft", [] {
            Session s; s.start(); s.type("Kanji"); s.space();
            const auto revision = s.engine.revision();
            for (const auto value : {U"a\nb", U"a\tb", U"a\r\n\r\n", U"a\u2028b"})
                check(s.engine.paste_registration(value) == RegistrationPaste::InvalidText, "invalid paste accepted");
            check(s.engine.paste_registration(U"\r\n") == RegistrationPaste::Empty, "empty paste accepted");
            check(s.engine.paste_registration(std::u32string(1023, U'😀')) == RegistrationPaste::TooLong, "oversize paste truncated");
            check(s.engine.revision() == revision && s.engine.input_stage() == Stage::Selecting, "failed paste settled selection");
            equal(s.engine.registration_text(), U"▼漢字");
            check(s.engine.paste_registration(std::u32string(1022, U'😀')) == RegistrationPaste::Appended, "exact scalar limit rejected");
            s.cancel(); check(s.saved.empty() && s.document.empty(), "cancel after paste saved text");
        }},
        {"miss-draft-conversion-and-separate-registration-enter", [] {
            Session s; s.start(); equal(s.engine.composition_text(), U"みち");
            s.type("Nihon"); s.space(); s.type("Kanji"); s.space();
            equal(s.engine.registration_text(), U"日本▼漢字"); equal(s.document, U"");
            equal(s.engine.composition_text(), U"みち"); check(s.saved.empty(), "tentative inner conversion learned");
            const auto selected = s.key({KeyCode::Enter});
            check(selected.consumed && !selected.registration && !selected.learning && selected.committed.empty(), "candidate Enter registered tentative draft");
            equal(s.engine.registration_text(), U"日本漢字");
            check(s.engine.registering() && s.saved.empty(), "candidate Enter ended registration or learned");
            const auto result = s.key({KeyCode::Enter});
            equal(s.document, U"日本漢字"); check(result.registration && result.learning.has_value(), "registration event missing");
            equal(result.learning->key.reading, U"みち"); equal(result.learning->candidate.text, U"日本漢字");
            check(!s.engine.registering() && s.saved.size() == 1, "inner conversion leaked a learning event");
            s.type("Michi"); s.space(); equal(s.engine.preedit(), U"▼日本漢字");
        }},
        {"candidate-enter-allows-completing-or-canceling-kaini", [] {
            auto dictionary = std::make_shared<MemoryDictionary>();
            dictionary->add({U"かい"}, {{"kai-1", U"海", {}}, {"kai-2", U"改", {}}});
            dictionary->add({U"に"}, {{"ni-1", U"二", {}}});
            for (const auto confirm : {Key{KeyCode::Enter}, Key{KeyCode::SelectCandidate, 0, 1}}) {
                for (const bool cancel : {false, true}) {
                    Session s{Engine(dictionary)}; s.start("Kaini");
                    s.type("Kai"); s.space(); s.key({KeyCode::PageDown});
                    equal(s.engine.registration_text(), U"▼改");
                    const auto selected = s.key(confirm);
                    check(selected.consumed && selected.committed.empty() && !selected.registration && !selected.learning,
                        "inner candidate confirmation registered kaini");
                    check(s.engine.registering() && s.engine.input_stage() == Stage::Direct && s.saved.empty(),
                        "inner candidate confirmation ended draft editing");
                    equal(s.engine.registration_text(), U"改"); equal(s.engine.composition_text(), U"かいに"); equal(s.document, U"");
                    s.type("Ni"); s.space(); s.enter();
                    equal(s.engine.registration_text(), U"改二"); equal(s.document, U"");
                    check(s.engine.registering() && s.saved.empty(), "second candidate Enter registered draft");
                    if (cancel) { s.cancel(); equal(s.engine.preedit(), U"▽かいに"); equal(s.document, U""); check(s.saved.empty(), "canceled draft learned"); }
                    else {
                        const auto registered = s.key({KeyCode::Enter});
                        check(registered.registration && registered.learning && s.saved.size() == 1, "completed draft not registered exactly once");
                        equal(s.document, U"改二"); equal(s.saved[0].key.reading, U"かいに"); equal(s.saved[0].candidate.text, U"改二");
                    }
                }
            }
        }},
        {"exhaustion-and-cancel-back-to-reading", [] {
            Session s; s.type("Kanji"); s.space(); s.space();
            check(s.key({KeyCode::Space}).candidates_exhausted && s.engine.registering(), "exhaustion did not register");
            equal(s.engine.composition_text(), U"かんじ"); s.type("kana"); s.cancel();
            equal(s.engine.preedit(), U"▽かんじ"); check(s.saved.empty(), "canceled draft learned");
            s.enter(); equal(s.document, U"かんじ");
        }},
        {"page-keys-only-change-inner-candidate", [] {
            Session s; s.start();
            check(!s.key({KeyCode::PageDown}).consumed && !s.key({KeyCode::PageUp}).consumed, "empty registration claimed page");
            s.type("Kanji"); s.space(); s.key({KeyCode::PageDown});
            equal(s.engine.registration_text(), U"▼感じ"); equal(s.engine.composition_text(), U"みち");
            check(s.saved.empty(), "paging in a registration learned tentative text");
            s.key({KeyCode::PageUp}); equal(s.engine.registration_text(), U"▼漢字");
            s.key({KeyCode::PageDown}); s.enter(); equal(s.engine.registration_text(), U"感じ"); equal(s.document, U"");
            check(s.engine.registering() && s.saved.empty(), "paged candidate Enter registered draft");
            s.enter(); equal(s.document, U"感じ");
            check(s.saved.size() == 1 && s.saved[0].key.reading == U"みち", "inner paging changed registration key");
        }},
        {"numeric-selection-appends-to-draft-without-registering", [] {
            for (const bool cancel : {false, true}) {
                Session s; s.start(); s.type("Kanji"); s.space();
                const auto invalid = s.key({KeyCode::Character, '7'});
                check(invalid.consumed && !invalid.learning, "missing row learned");
                equal(s.engine.registration_text(), U"▼漢字");
                const auto selected = s.key({KeyCode::Character, '2'});
                check(selected.committed.empty() && !selected.learning && !selected.registration && s.saved.empty(), "shortcut registered too early");
                equal(s.engine.registration_text(), U"感じ"); equal(s.engine.composition_text(), U"みち");
                s.type("desu"); equal(s.engine.registration_text(), U"感じです");
                if (cancel) { s.cancel(); check(s.saved.empty(), "canceled numeric choice learned"); equal(s.document, U""); }
                else { s.enter(); equal(s.document, U"感じです"); check(s.saved.size() == 1 && s.saved[0].key.reading == U"みち", "wrong registered key"); }
            }
        }},
        {"empty-enter-and-reading-cancel", [] {
            Session s; s.start(); s.enter(); equal(s.engine.preedit(), U"▽みち");
            s.space(); s.type("Kanji"); s.space(); s.cancel();
            check(s.engine.registering(), "candidate cancel abandoned whole registration");
            equal(s.engine.registration_text(), U"▽かんじ"); s.cancel(); equal(s.engine.registration_text(), U"");
            s.cancel(); equal(s.engine.preedit(), U"▽みち"); check(s.saved.empty(), "cancel emitted learning");
        }},
        {"okuri-register-stem-only", [] {
            Session s; s.type("MiRu"); check(s.engine.registering(), "unknown okuri did not register");
            equal(s.engine.registration_reading(), U"み*る"); s.type("Kanji"); s.space(); s.enter();
            equal(s.engine.registration_text(), U"漢字"); check(s.engine.registering() && s.saved.empty(), "candidate Enter registered okuri stem"); s.enter();
            equal(s.document, U"漢字る"); check(s.saved[0].key == LookupKey{U"み", 'r'}, "wrong okuri key");
            equal(s.saved[0].okuri, U"る"); equal(s.saved[0].candidate.text, U"漢字");
            s.type("MiRu"); equal(s.engine.preedit(), U"▼漢字る");
            s.cancel(); s.cancel(); s.type("MiRe"); check(s.engine.registering(), "okuri preference crossed to another suffix");
        }},
        {"abbrev-latin-spaces-and-mode-return", [] {
            Session s; s.start("q/SKK"); equal(s.engine.registration_reading(), U"SKK");
            s.type("lAb/C;"); s.space(); s.type("X"); s.key({KeyCode::Hiragana}); s.type("kana"); s.enter();
            equal(s.document, U"Ab/C; Xかな"); check(s.saved[0].key == LookupKey{U"SKK"}, "abbrev case lost");
            check(s.engine.mode() == Mode::Katakana, "original input mode not restored");
            s.type("a"); equal(s.document, U"Ab/C; Xかなア");
        }},
        {"backspace-pending-and-terminal-n", [] {
            Session s; s.start(); s.type("kanaky"); s.key({KeyCode::Backspace}); equal(s.engine.registration_text(), U"かな"); s.key({KeyCode::Backspace});
            equal(s.engine.registration_text(), U"か"); s.type("n"); s.enter(); equal(s.document, U"かん");
            equal(s.saved[0].candidate.text, U"かん");
        }},
        {"backspace-confirms-inner-candidate-without-learning-it", [] {
            Session s; s.start(); s.type("Kanji"); s.space();
            const auto result = s.key({KeyCode::Backspace});
            check(result.consumed && result.committed.empty() && !result.learning && s.saved.empty(), "tentative deletion escaped registration");
            check(s.engine.registering() && s.engine.input_stage() == Stage::Direct, "Backspace ended registration");
            equal(s.engine.registration_text(), U"漢"); s.type("a"); s.enter();
            equal(s.document, U"漢あ"); check(s.saved.size() == 1, "wrong learning count");
            equal(s.saved[0].key.reading, U"みち"); equal(s.saved[0].candidate.text, U"漢あ");
        }},
        {"backspace-okuri-registration-keeps-deletion-and-original-learning", [] {
            auto dictionary = std::make_shared<MemoryDictionary>(); dictionary->add({U"ころ", 'n'}, {{"word", U"転", U""}});
            Session s{Engine(dictionary)}; s.type("KoroNde"); s.key({KeyCode::Backspace}); s.space();
            check(s.engine.registering(), "candidate exhaustion did not register"); equal(s.engine.composition_text(), U"ころん");
            s.enter(); equal(s.engine.preedit(), U"▼転ん");
            s.space(); s.type("lword"); s.enter(); equal(s.document, U"wordん");
            check(s.saved.size() == 1 && s.saved[0].key == LookupKey{U"ころ", 'n'}, "registration changed lookup identity");
            equal(s.saved[0].okuri, U"んで");
        }},
        {"recursive-registration-and-immediate-reuse", [] {
            Session s; s.start("/outer"); s.start("/inner"); check(s.engine.registration_depth() == 2, "wrong recursive depth");
            s.type("Nihon"); s.space(); s.enter();
            check(s.engine.registration_depth() == 2 && s.saved.empty(), "candidate Enter ended nested registration");
            const auto inner = s.key({KeyCode::Enter});
            check(inner.registration && inner.committed.empty() && s.saved.size() == 1, "inner registration did not remain in draft");
            equal(s.engine.registration_text(), U"日本"); equal(s.engine.composition_text(), U"outer");
            s.type("/inner"); s.space(); equal(s.engine.registration_text(), U"日本▼日本"); s.enter();
            check(s.engine.registration_depth() == 1 && s.saved.size() == 1, "reused candidate Enter registered outer draft"); s.enter();
            equal(s.document, U"日本日本"); check(s.saved.size() == 2, "recursive events missing or duplicated");
            equal(s.saved[0].key.reading, U"inner"); equal(s.saved[1].key.reading, U"outer");
        }},
        {"recursive-cancel-keeps-only-already-registered-inner", [] {
            Session s; s.start("/outer"); s.start("/inner"); s.type("kana"); s.enter(); s.cancel();
            check(s.saved.size() == 1 && s.engine.stage() == Stage::Reading, "outer cancel undid or added registration");
            equal(s.document, U""); equal(s.saved[0].key.reading, U"inner");
        }},
        {"temporary-cache-yields-to-shared-ranking", [] {
            auto dictionary = std::make_shared<MemoryDictionary>(); Session s{Engine(dictionary)};
            s.start(); s.type("kana"); s.enter();
            dictionary->add({U"みち"}, {{"newer", U"新候補", {}}, {"registered", U"かな", {}}});
            s.type("Michi"); s.space(); equal(s.engine.preedit(), U"▼新候補");
            s.cancel(); s.cancel(); dictionary->add({U"みち"}, {{"other", U"別候補", {}}});
            s.type("Michi"); s.space(); equal(s.engine.preedit(), U"▼別候補");
            check(s.engine.candidates().size() == 1, "retired temporary cache resurrected a spelling");
        }},
        {"trial-copy-pure-probe-and-reset", [] {
            Session s; s.start(); s.type("kana"); const auto revision = s.engine.revision();
            for (int i = 0; i < 3; ++i) check(s.engine.would_handle({KeyCode::Enter}), "register key unclaimed");
            check(s.engine.revision() == revision, "probe mutated registration");
            auto trial = s.engine; const auto proposed = trial.handle({KeyCode::Enter}); check(proposed.registration, "trial did not produce event");
            equal(s.engine.registration_text(), U"かな"); equal(s.engine.composition_text(), U"みち");
            check(demo_dictionary()->lookup({U"みち"}).empty(), "trial mutated dictionary");
            s.engine.reset(); equal(s.engine.preedit(), U""); s.type("a"); equal(s.document, U"あ"); check(s.saved.empty(), "reset saved draft");
        }},
        {"failed-prefix-mode-switch-in-draft", [] {
            Session s; s.start(); s.type("dlsite");
            equal(s.engine.registration_text(), U"site"); equal(s.document, U"");
            check(s.engine.mode() == Mode::Latin && s.saved.empty(), "draft switch leaked text or learning");
            s.enter(); equal(s.document, U"site"); check(s.saved.size() == 1 && s.engine.mode() == Mode::Hiragana, "draft mode was not restored");
        }},
        {"fullwidth-draft-edit-return-and-mode-restoration", [] {
            Session s; s.engine.set_mode(Mode::Katakana); s.start(); s.type("LAb"); s.space(); s.type("12");
            s.key({KeyCode::Backspace}); equal(s.engine.registration_text(), U"Ａｂ　１");
            check(s.document.empty() && s.saved.empty() && s.engine.mode() == Mode::FullWidthLatin, "fullwidth draft leaked into document");
            s.key({KeyCode::Hiragana}); s.type("kana"); s.enter(); equal(s.document, U"Ａｂ　１かな");
            check(s.saved.size() == 1 && s.saved[0].candidate.text == s.document && s.engine.mode() == Mode::Katakana,
                "fullwidth registration lost text or outer mode");
            Session cancelled; cancelled.start(); cancelled.type("Labc"); cancelled.cancel();
            equal(cancelled.engine.preedit(), U"▽みち");
            check(cancelled.document.empty() && cancelled.saved.empty() && cancelled.engine.mode() == Mode::Hiragana,
                "cancelled fullwidth registration leaked text or mode");
        }},
        {"draft-and-recursion-limits-are-transactional", [] {
            for (const auto mode_key : {'l', 'L'}) {
                Session s; s.start(); s.type(std::string(1, mode_key) + std::string(1024, 'a'));
                check(s.key({KeyCode::Character, 'b'}).registration_limit, "oversized draft accepted");
                equal(s.engine.registration_text(), std::u32string(1024, mode_key == 'L' ? U'ａ' : U'a'));
                s.enter(); check(s.saved.size() == 1, "bounded draft not accepted");
            }
            Session nested; for (int i = 0; i < 8; ++i) nested.start("/x");
            nested.type("/y"); check(nested.key({KeyCode::Space}).registration_limit && nested.engine.registration_depth() == 8, "recursion limit ignored");
            nested.engine.reset(); check(!nested.engine.registering(), "reset retained nested state");
        }},
        {"oversized-nested-accept-does-not-learn", [] {
            Session s; s.start("/outer"); s.type("l" + std::string(1020, 'a')); s.key({KeyCode::Hiragana}); s.start("/inner");
            s.type("l12345"); const auto result = s.key({KeyCode::Enter});
            check(result.registration_limit && !result.learning && !result.registration && s.saved.empty(), "failed nested accept learned");
            check(s.engine.registration_depth() == 2, "failed nested accept lost draft");
        }},
        {"random-registration-copy-and-output-invariants", [] {
            Session s; std::mt19937 random(54321); const std::string keys = "KanjiMichi/qlxa";
            for (int i = 0; i < 10000; ++i) {
                if (i % 100 == 0) { s.engine.reset(); s.key({KeyCode::Hiragana}); s.start(); }
                const auto choice = random() % 20;
                const Key key = choice < keys.size() ? Key{KeyCode::Character, keys[choice]} : Key{static_cast<KeyCode>(1 + random() % 7)};
                const bool handled = s.engine.would_handle(key); const auto result = s.key(key);
                check(result.consumed == handled, "probe and handle disagree");
                check(s.engine.registration_depth() <= 8, "unbounded registration depth");
                check(!result.registration || result.learning.has_value(), "registered without an event");
                if (s.engine.registering()) check(result.committed.empty(), "tentative draft reached host");
                if (s.engine.input_stage() == Stage::Selecting) check(s.engine.candidate_index() < s.engine.candidates().size(), "invalid nested selection");
            }
        }}
    };
    unsigned passed = 0;
    for (const auto& [name, test] : tests) {
        try { test(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& error) { std::cerr << "FAIL " << name << ": " << error.what() << '\n'; }
    }
    std::cout << passed << '/' << tests.size() << " passed\n"; return passed == tests.size() ? 0 : 1;
}

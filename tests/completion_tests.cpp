#include "nskkzime/learning.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace nskkzime;
namespace {
void check(bool value, const char* reason) { if (!value) throw std::runtime_error(reason); }
void type(Engine& engine, std::string_view text) {
    for (const auto ch : text) engine.handle({KeyCode::Character, ch});
}
std::shared_ptr<UserDictionary> fixture() {
    auto data = std::make_shared<UserDictionary>();
    data->apply(ImportRequest{std::string(32, 'a'), 1, {
        {{U"か", 'k'}, U"く", {"", U"書", {}}},
        {{U"か#"}, {}, {"", U"課#1", {}}},
        {{U"かぎ"}, {}, {"", U"鍵", U"key"}},
        {{U"かぎ"}, {}, {"", U"鉤", {}}},
        {{U"けもの"}, {}, {"", U"獣", {}}},
        {{U"けつい"}, {}, {"", U"決意", {}}},
        {{U"けち"}, {}, {"", U"吝", {}}},
        {{U"にゅうりょく"}, {}, {"", U"入力", {}}},
        {{U"こっか"}, {}, {"", U"国家", {}}},
        {{U"こんや"}, {}, {"", U"今夜", {}}},
    }});
    return data;
}
void expect(Engine& engine, std::u32string_view word) {
    engine.refresh_completion();
    check(engine.completion() && engine.completion()->candidate.text == word, "missing first choice");
}
void preview_and_confirm() {
    auto data = fixture();
    Engine engine(data);
    type(engine, "K");
    check(!engine.would_handle({KeyCode::NextCompletion}), "invisible preview captured Tab");
    expect(engine, U"鍵");
    type(engine, "et");
    check(!engine.completion() && engine.composition_text() == U"けt", "typing adopted preview");
    expect(engine, U"吝");
    const auto next = engine.handle({KeyCode::NextCompletion});
    check(next.consumed && !next.learning && next.committed.empty() && engine.composition_text() == U"けt" &&
        engine.completion()->candidate.text == U"決意", "cycle changed input or included unrelated readings");
    engine.handle({KeyCode::NextCompletion});
    check(engine.completion()->reading == U"けち", "duplicate tsu/tu or missing wrap");
    engine.handle({KeyCode::PreviousCompletion});
    auto trial = engine;
    auto accepted = trial.handle({KeyCode::AcceptCompletion});
    check(accepted.committed == U"決意" && accepted.learning && accepted.learning->key.reading == U"けつい" &&
        trial.stage() == Stage::Direct && !trial.completion() && !trial.would_handle({KeyCode::AcceptCompletion}),
        "acceptance lost the full reading or remained active");
    check(engine.completion() && data->revision() == 1, "trial edited live state");
    type(engine, "u");
    check(engine.composition_text() == U"けつ", "cycled reading replaced original");
    engine.handle({KeyCode::Backspace});
    check(engine.composition_text() == U"け", "backspace edited preview");
    engine.refresh_completion();
    check(engine.handle({KeyCode::Enter}).committed == U"け", "Enter confirmed prediction");
    type(engine, "Ka"); expect(engine, U"鍵");
    engine.handle({KeyCode::NextCompletion});
    check(engine.completion()->reading == U"かぎ", "okuri, numeric or duplicate reading offered");
    check(engine.handle({KeyCode::Space}).dictionary_miss && engine.registering(), "Space converted prediction");
    type(engine, "Ka"); engine.refresh_completion();
    check(!engine.completion(), "registration editor offered prediction");
}
void prefixes_and_modes() {
    auto data = fixture();
    Engine engine(data);
    for (const auto keys : {"N", "Ny", "Nyu"}) {
        engine.reset(); type(engine, keys); expect(engine, U"入力");
        check(engine.handle({KeyCode::Cancel}).committed.empty() && !engine.completion(), "cancel accepted preview");
    }
    type(engine, "Kok"); expect(engine, U"国家");
    engine.reset(); type(engine, "Konn"); expect(engine, U"今夜");
    for (const auto keys : {"k", "Q", "/ka", "KaK", "Q1"}) {
        engine.reset(); type(engine, keys); engine.refresh_completion();
        check(!engine.completion(), "non-kana mode or empty reading predicted");
    }
    engine.reset(); type(engine, "Z"); check(engine.period_continues_romaji(), "z. shadowed");
    Engine custom(data, true, RomajiRules::parse("version=1\nkvj\tにゅ\nk.\tか\n"));
    type(custom, "K"); check(custom.period_continues_romaji(), "custom period continuation shadowed");
    type(custom, "v"); expect(custom, U"入力");
    Engine azik(data, true, InputProfile::built_in(InputMethod::Azik));
    type(azik, "Kl"); expect(azik, U"今夜");
}
void bounded_ranges() {
    auto data = fixture();
    ImportRequest more{std::string(32, 'a'), 2, {}};
    for (std::size_t i = 0; i < max_completions + 5; ++i)
        more.entries.push_back({{U"かあ" + std::u32string(i + 1, U'い')}, {}, {"", U"語", {}}});
    data->apply(more);
    Romaji roma;
    roma.push('k');
    const auto rows = data->complete(roma.completion_prefixes({}));
    check(rows.size() == max_completions && std::ranges::any_of(rows, [](const Completion& row) {
        return row.reading == U"けつい";
    }), "first prefix starved another range");
}
}
int main() {
    try {
        preview_and_confirm();
        prefixes_and_modes();
        bounded_ranges();
        std::cout << "PASS completion\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}

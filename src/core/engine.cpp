#include "nskkzime/engine.h"
#include "nskkzime/numeric.h"
#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <utility>
#include <unordered_set>

namespace nskkzime {
namespace {
// DDSKK's default skk-jisx0208-latin-vector, indexed by printable ASCII.
constexpr std::u32string_view fullwidth_latin_table =
    U"　！”＃＄％＆’（）＊＋，−．／"
    U"０１２３４５６７８９：；＜＝＞？"
    U"＠ＡＢＣＤＥＦＧＨＩＪＫＬＭＮＯ"
    U"ＰＱＲＳＴＵＶＷＸＹＺ［＼］＾＿"
    U"‘ａｂｃｄｅｆｇｈｉｊｋｌｍｎｏ"
    U"ｐｑｒｓｔｕｖｗｘｙｚ｛｜｝〜";
static_assert(fullwidth_latin_table.size() == 95);
char okuri_prefix(std::u32string_view text, char fallback) {
    if (text.empty()) return fallback;
    const auto head = text.front() == U'っ' && text.size() > 1 ? text[1] : text.front();
    constexpr auto groups = std::to_array<std::pair<std::u32string_view, char>>({
        {U"あ", 'a'}, {U"い", 'i'}, {U"う", 'u'}, {U"え", 'e'}, {U"お", 'o'},
        {U"かきくけこ", 'k'}, {U"がぎぐげご", 'g'}, {U"さしすせそ", 's'}, {U"ざずぜぞ", 'z'}, {U"じ", 'j'},
        {U"たちっつてと", 't'}, {U"だぢづでど", 'd'}, {U"なにぬねのん", 'n'},
        {U"はひふへほ", 'h'}, {U"ばびぶべぼ", 'b'}, {U"ぱぴぷぺぽ", 'p'}, {U"まみむめも", 'm'},
        {U"やゆよ", 'y'}, {U"らりるれろ", 'r'}, {U"わを", 'w'}, {U"ぁぃぅぇぉゃゅょゎゐゑ", 'x'}
    });
    for (const auto& [kana, prefix] : groups) if (kana.find(head) != kana.npos) return prefix;
    return fallback;
}
}
std::vector<LookupCandidate> Dictionary::lookup_many(std::span<const LookupKey> keys, std::u32string_view okuri) const {
    std::vector<LookupCandidate> result;
    for (const auto& key : keys)
        for (auto& candidate : lookup(key, okuri)) result.push_back({key, std::move(candidate)});
    return result;
}
void MemoryDictionary::add(LookupKey key, std::vector<Candidate> candidates) {
    entries_.insert_or_assign(std::move(key), std::move(candidates));
}
std::vector<Candidate> MemoryDictionary::lookup(const LookupKey& key, std::u32string_view) const {
    const auto it = entries_.find(key);
    return it == entries_.end() ? std::vector<Candidate>{} : it->second;
}
std::shared_ptr<const Dictionary> demo_dictionary() {
    auto dictionary = std::make_shared<MemoryDictionary>();
    dictionary->add({U"かんじ"}, {{"kanji-1", U"漢字", U"文字"}, {"kanji-2", U"感じ", U"感覚"}});
    dictionary->add({U"にほん"}, {{"nihon-1", U"日本", U""}});
    dictionary->add({U"かいとう"}, {{"kaitou-1", U"回答", U""}, {"kaitou-2", U"解答", U""}, {"kaitou-3", U"解凍", U""}});
    dictionary->add({U"か", 'k'}, {{"kaku-1", U"書", U""}, {"kaku-2", U"描", U""}});
    dictionary->add({U"た", 'b'}, {{"taberu-1", U"食", U""}});
    return dictionary;
}
Engine::Engine(std::shared_ptr<const Dictionary> dictionary, bool registration_enabled, std::shared_ptr<const RomajiRules> rules)
    : Engine(std::move(dictionary), registration_enabled, InputProfile(std::move(rules))) {}
Engine::Engine(std::shared_ptr<const Dictionary> dictionary, bool registration_enabled, InputProfile profile)
    : dictionary_(std::move(dictionary)), profile_(std::move(profile)), registration_enabled_(registration_enabled) {
    if (!dictionary_) throw std::invalid_argument("dictionary must not be null");
    input_.romaji = Romaji(profile_.rules());
}
const std::vector<Candidate>& Engine::candidates() const {
    static const std::vector<Candidate> empty;
    return input_.candidates ? *input_.candidates : empty;
}
void Engine::clear_composition() {
    completions_.reset();
    forget_.reset();
    input_.stage = Stage::Direct;
    input_.abbrev = false;
    input_.shifted_kana_start = false;
    input_.romaji.clear(); input_.reading.clear(); input_.okuri.clear(); input_.okuri_letter = 0; input_.deleted_okuri = 0;
    input_.candidates.reset(); input_.candidate_index = 0;
    input_.candidates_touched = input_.generation_attempted = false;
    input_.rerank.reset();
}
void Engine::restore_reading() {
    input_.rerank.reset();
    if (input_.deleted_okuri) {
        input_.reading += input_.visible_okuri();
        input_.okuri.clear(); input_.okuri_letter = 0; input_.deleted_okuri = 0;
    }
    input_.stage = input_.okuri_letter ? Stage::Okuri : Stage::Reading;
    input_.candidates.reset(); input_.candidate_index = 0;
}
void Engine::reset() {
    if (registering()) input_.mode = registrations_.front().original.mode;
    registrations_.clear(); registered_.clear(); registration_limit_ = false;
    clear_composition(); ++revision_;
}
void Engine::set_mode(Mode mode) { reset(); input_.mode = mode; }
std::u32string Engine::inference_reading(bool include_okuri) const {
    if (forgetting()) return {};
    if (registrations_.size() > 1) return {};
    const auto& input = registering() ? registrations_.front().original : input_;
    if (input.abbrev || (input.okuri_letter && !include_okuri) || !input.romaji.pending().empty() ||
        (input.stage != Stage::Reading && input.stage != Stage::Selecting)) return {};
    return input.reading + (include_okuri ? std::u32string(input.visible_okuri()) : U"");
}
std::u32string Engine::scoring_text(std::size_t index) const {
    return !registering() && index < candidates().size() ? candidates()[index].text + std::u32string(input_.visible_okuri()) : std::u32string{};
}
bool Engine::can_reorder_candidates() const {
    return !forgetting() && !registering() && input_.stage == Stage::Selecting && !input_.candidates_touched && input_.candidate_index == 0;
}
bool Engine::generation_attempted() const {
    return registering() ? registrations_.front().original.generation_attempted : input_.generation_attempted;
}
void Engine::note_generation_attempt() {
    auto& input = registering() ? registrations_.front().original : input_;
    if (!input.generation_attempted) { input.generation_attempted = true; ++revision_; }
}
bool Engine::promote_candidate(std::size_t index) {
    if (!can_reorder_candidates() || index == 0 || index >= candidates().size()) return false;
    auto reordered = std::make_shared<std::vector<Candidate>>(candidates());
    std::rotate(reordered->begin(), reordered->begin() + index, reordered->begin() + index + 1);
    input_.candidates = std::move(reordered);
    ++revision_; return true;
}
std::optional<RerankBoost> Engine::rerank_boost() const {
    return dictionary_->rerank_boost({input_.reading, input_.okuri_letter});
}
void Engine::record_rerank(std::span<const float> scores) {
    auto recorded = std::make_shared<Input::Rerank::Scores>();
    recorded->reserve(scores.size());
    for (std::size_t i = 0; i < scores.size(); ++i)
        recorded->emplace_back(candidates().at(i).text, scores[i]);
    input_.rerank = Input::Rerank{{}, std::move(recorded)};
    ++revision_;
}
void Engine::finish_rerank() {
    if (input_.rerank) input_.rerank->top = candidates().front().text;
}
bool Engine::prepend_generated(std::vector<Candidate> candidates) {
    return insert_generated(std::move(candidates), true);
}
void Engine::defer_registration() {
    if (registrations_.size() != 1 || !registrations_.front().draft.empty() || !input_literal().empty()) return;
    input_ = std::move(registrations_.front().original); registrations_.clear(); ++revision_;
}
bool Engine::append_generated(std::vector<Candidate> candidates) {
    return insert_generated(std::move(candidates), false);
}
bool Engine::insert_generated(std::vector<Candidate> generated, bool prepend) {
    if (registering() || inference_reading().empty() || generated.empty() || generated.size() > 8) return false;
    if (prepend && input_.stage == Stage::Selecting && !can_reorder_candidates()) return false;
    for (const auto& candidate : generated) {
        if (candidate.source == CandidateSource::Dictionary || (prepend && candidate.source != CandidateSource::GeneratedLong) ||
            candidate.text.empty() || candidate.text.size() > 1024) return false;
        for (const auto ch : candidate.text) if (ch < 0x20 || ch == 0x7f || ch > 0x10ffff || (ch >= 0xd800 && ch <= 0xdfff) || ch == 0xfffc) return false;
    }
    const auto& original = candidates();
    auto merged = std::make_shared<std::vector<Candidate>>();
    merged->reserve(original.size() + generated.size());
    if (!prepend) merged->assign(original.begin(), original.end());
    const auto first = merged->size();
    for (auto& candidate : generated) {
        candidate.origin.reset();
        if (std::none_of(merged->begin(), merged->end(), [&](const Candidate& item) { return item.text == candidate.text; }))
            merged->push_back(std::move(candidate));
    }
    if (merged->size() == first) return false;
    if (prepend) {
        // Reserved capacity keeps views into generated rows stable until the merge finishes.
        std::unordered_set<std::u32string_view> known;
        for (const auto& item : *merged) known.insert(item.text);
        for (const auto& item : original) if (known.insert(item.text).second) merged->push_back(item);
    }
    input_.candidates = std::move(merged);
    input_.candidate_index = first;
    input_.stage = Stage::Selecting;
    ++revision_;
    return true;
}
bool Engine::resume_registration() {
    if (registering() || inference_reading().empty()) return false;
    Result result; begin_registration(result); if (!registering()) return false;
    ++revision_; return true;
}
std::u32string Engine::display(std::u32string_view text) const {
    return input_.mode == Mode::Katakana ? katakana(text) : std::u32string(text);
}
std::u32string Engine::input_literal() const {
    if (input_.stage == Stage::Selecting) return candidate_text(input_.candidate_index);
    // Flushing a copy also resolves terminal n, without changing the engine.
    auto roman = input_.romaji;
    return display(input_.reading + input_.okuri + roman.flush());
}
std::u32string Engine::literal_text() const {
    return registering() ? registrations_.front().anchor : input_literal();
}
std::u32string Engine::candidate_text(std::size_t index) const {
    return index < candidates().size() ? candidates()[index].text + display(input_.visible_okuri()) : std::u32string{};
}
std::u32string Engine::input_preedit() const {
    if (input_.stage == Stage::Direct) return ascii(input_.romaji.pending());
    if (input_.stage == Stage::Selecting) return U"▼" + input_literal();
    auto text = U"▽" + display(input_.reading);
    if (input_.okuri_letter) text += U"*" + display(input_.okuri);
    return text + ascii(input_.romaji.pending());
}
std::u32string Engine::registration_reading() const {
    if (!registering()) return {};
    const auto& original = registrations_.back().original;
    auto text = original.reading;
    if (original.okuri_letter) text += U"*" + original.okuri;
    return text;
}
std::u32string Engine::registration_text() const {
    return registering() ? registrations_.back().draft + input_preedit() : std::u32string{};
}
RegistrationPaste Engine::paste_registration(std::u32string_view text) {
    if (!registering() || forgetting()) return RegistrationPaste::Inactive;
    if (text.ends_with(U"\r\n")) text.remove_suffix(2);
    else if (text.ends_with(U'\r') || text.ends_with(U'\n')) text.remove_suffix(1);
    if (text.empty()) return RegistrationPaste::Empty;
    if (text.size() > max_composition_chars) return RegistrationPaste::TooLong;
    for (const auto ch : text) {
        if (ch < 0x20 || (ch >= 0x7f && ch <= 0x9f) || ch == 0x2028 || ch == 0x2029 ||
            (ch >= 0xd800 && ch <= 0xdfff) || ch > 0x10ffff) return RegistrationPaste::InvalidText;
    }
    auto draft = registrations_.back().draft + input_literal();
    if (draft.size() + text.size() > max_composition_chars) return RegistrationPaste::TooLong;
    draft.append(text);
    registrations_.back().draft = std::move(draft);
    clear_composition();
    registration_limit_ = false;
    ++revision_;
    return RegistrationPaste::Appended;
}
std::u32string Engine::preedit() const {
    if (forgetting()) return U"[削除確認: " + forget_answer() + U"]";
    return registering() ? U"[登録 " + registration_reading() + U": " + registration_text() + U"]" : input_preedit();
}
std::u32string Engine::composition_text() const {
    if (registering()) return registrations_.front().anchor;
    if (input_.stage == Stage::Selecting) return literal_text();
    return display(input_.reading + input_.okuri) + ascii(input_.romaji.pending());
}
bool Engine::can_complete() const {
    return stage() == Stage::Reading && !input_.abbrev &&
        (!input_.reading.empty() || !input_.romaji.pending().empty());
}
void Engine::refresh_completion() {
    completions_.reset();
    if (!can_complete()) return;
    const auto prefixes = input_.romaji.completion_prefixes(input_.reading);
    if (prefixes.empty()) return;
    auto items = dictionary_->complete(prefixes);
    if (items.empty()) return;
    completions_ = std::make_shared<const std::vector<Completion>>(std::move(items));
    completion_index_ = 0;
}
const Completion* Engine::completion() const {
    return completions_ && can_complete() ? &(*completions_)[completion_index_] : nullptr;
}
bool Engine::period_continues_romaji() const {
    return !input_.romaji.pending().empty() && input_.romaji.accepts('.');
}
bool Engine::would_handle(Key key) const {
    if (key.code == KeyCode::NextCompletion || key.code == KeyCode::PreviousCompletion || key.code == KeyCode::AcceptCompletion)
        return completion() != nullptr;
    if (key.code == KeyCode::ForgetCandidate) return input_.stage == Stage::Selecting || forgetting();
    if (key.code == KeyCode::PageDown || key.code == KeyCode::PageUp || key.code == KeyCode::SelectCandidate)
        return input_.stage == Stage::Selecting;
    if (registering()) return key.code != KeyCode::Character || (key.character >= 0x20 && key.character <= 0x7e);
    if (key.code == KeyCode::Hiragana) return true;
    if (input_.mode == Mode::Latin) return false;
    if (key.code == KeyCode::Character) return key.character >= 0x20 && key.character <= 0x7e;
    if (input_.mode == Mode::FullWidthLatin && key.code == KeyCode::Space) return true;
    return input_.stage != Stage::Direct || !input_.romaji.pending().empty();
}
void Engine::append(std::u32string text, Result& result) {
    if (input_.stage == Stage::Direct) result.committed += display(text);
    else if (input_.stage == Stage::Okuri) input_.okuri += text;
    else input_.reading += text;
}
void Engine::convert(Result& result) {
    append(input_.romaji.flush(), result);
    if (profile_.method() == InputMethod::Azik && !input_.okuri.empty())
        input_.okuri_letter = okuri_prefix(input_.okuri, input_.okuri_letter);
    if (input_.reading.empty()) return;
    if (!dictionary_->ready()) { result.dictionary_pending = true; return; }
    result.conversion_started = true;
    input_.rerank.reset();
    input_.deleted_okuri = 0;
    input_.candidates_touched = input_.generation_attempted = false;
    const LookupKey lookup{input_.reading, input_.okuri_letter};
    const auto numeric = numeric_reading(lookup);
    std::vector<LookupKey> keys{lookup};
    if (!numeric.numbers.empty() && numeric.key != lookup) keys.push_back(numeric.key);
    const auto lookup_candidates = [&] {
        if (!numeric.numbers.empty()) return dictionary_->lookup_many(keys, input_.okuri);
        std::vector<LookupCandidate> found;
        for (auto& candidate : dictionary_->lookup(lookup, input_.okuri)) found.push_back({lookup, std::move(candidate)});
        return found;
    };
    auto stored = lookup_candidates();
    // Once a registered spelling is available in the shared snapshot, defer to
    // its ordering. A temporary cache must not pin an old choice forever.
    bool refresh = false;
    std::erase_if(registered_, [&](const LearningEvent& item) {
        if (std::find(keys.begin(), keys.end(), item.key) == keys.end() || item.okuri != input_.okuri) return false;
        if (!dictionary_->registration_pending(item)) { refresh = true; return true; }
        return std::any_of(stored.begin(), stored.end(), [&](const LookupCandidate& found) {
            return found.key == item.key && found.candidate.text == item.candidate.text;
        });
    });
    // A worker can publish a snapshot between lookup and the delivery check.
    if (refresh) stored = lookup_candidates();
    std::vector<Candidate> found_candidates;
    found_candidates.reserve(std::min(stored.size(), SkkCandidateBudget::max_candidates));
    if (numeric.numbers.empty()) {
        for (const auto& item : registered_)
            if (item.key == lookup && item.okuri == input_.okuri) found_candidates.push_back(item.candidate);
        const auto cached_count = found_candidates.size();
        for (auto& found : stored)
            if (std::none_of(found_candidates.begin(), found_candidates.begin() + static_cast<std::ptrdiff_t>(cached_count),
                [&](const Candidate& item) { return item.text == found.candidate.text; })) found_candidates.push_back(std::move(found.candidate));
    } else {
        SkkCandidateBudget display_budget;
        std::set<std::u32string> displayed;
        bool full = false;
        const auto add = [&](const LookupKey& key, Candidate candidate) {
            if (full) return;
            auto raw = std::move(candidate.text);
            bool converted = false;
            if (candidate.source == CandidateSource::Dictionary) {
                auto expanded = expand_numeric(raw, numeric.numbers);
                if (!expanded || expanded->text.empty()) return;
                candidate.text = std::move(expanded->text);
                converted = expanded->converted;
            } else candidate.text = raw;
            if (!displayed.insert(candidate.text).second) return;
            if (!display_budget.add(1, lookup.reading.size() + input_.okuri.size() + candidate.text.size() + candidate.annotation.size())) {
                full = true;
                return;
            }
            if (converted || key != lookup)
                candidate.origin = CandidateOrigin{key, converted ? numeric.key : lookup, std::move(raw)};
            found_candidates.push_back(std::move(candidate));
        };
        for (const auto& key : keys)
            for (const auto& item : registered_)
                if (item.key == key && item.okuri == input_.okuri) add(key, item.candidate);
        for (auto& found : stored) {
            if (full) break;
            add(found.key, std::move(found.candidate));
        }
    }
    input_.candidates = found_candidates.empty() ? nullptr :
        std::make_shared<const std::vector<Candidate>>(std::move(found_candidates));
    input_.candidate_index = 0;
    if (candidates().empty()) { result.dictionary_miss = true; begin_registration(result); }
    else input_.stage = Stage::Selecting;
}
LearningEvent Engine::learning_event(const Candidate& candidate) const {
    LearningEvent event{{input_.reading, input_.okuri_letter}, input_.okuri, candidate};
    if (candidate.origin) {
        event.key = candidate.origin->learning_key;
        event.candidate.text = candidate.origin->text;
        event.candidate.origin.reset();
    }
    learn_rerank_choice(input_, event);
    return event;
}
void Engine::learn_rerank_choice(const Input& input, LearningEvent& event) {
    if (!input.rerank || input.rerank->top == event.candidate.text) return;
    const auto& scores = *input.rerank->scores;
    const auto best = std::max_element(scores.begin(), scores.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    const auto selected = std::find_if(scores.begin(), scores.end(), [&](const auto& item) { return item.first == event.candidate.text; });
    event.rerank_gap = selected != scores.end() && best != scores.end() ?
        static_cast<double>(best->second) - selected->second : 0.0;
}
void Engine::confirm(Result& result) {
    result.committed += input_literal();
    if (input_.stage == Stage::Selecting) {
        auto event = learning_event(candidates()[input_.candidate_index]);
        if (event.candidate.learning == LearningPolicy::Learn && event.candidate.source != CandidateSource::GeneratedLong)
            result.learning = std::move(event);
        // Long generations are never persisted, including as a rerank preference.
        else if (event.rerank_gap && event.candidate.source != CandidateSource::GeneratedLong) {
            // Only the score preference changes; the generated word stays out
            // of the vocabulary when fallback learning is disabled.
            event.candidate.learning = LearningPolicy::Learn;
            result.rerank_learning = std::move(event);
        }
    }
    clear_composition();
}
Result Engine::handle(Key key) {
    Result result;
    if (!would_handle(key)) return result;
    result.consumed = true;
    ++revision_;
    registration_limit_ = false;
    if (key.code == KeyCode::NextCompletion || key.code == KeyCode::PreviousCompletion) {
        const auto size = completions_->size();
        completion_index_ = (completion_index_ + (key.code == KeyCode::NextCompletion ? 1 : size - 1)) % size;
        return result;
    }
    if (key.code == KeyCode::AcceptCompletion) {
        const auto& item = *completion();
        result.committed = item.candidate.text;
        if (item.kana_only) result.katakana_reading = item.reading;
        else result.learning = LearningEvent{{item.reading}, {}, item.candidate};
        clear_composition();
        return result;
    }
    completions_.reset();
    if (forgetting()) return handle_forgetting(key);
    if (input_.stage == Stage::Selecting && (key.code == KeyCode::ForgetCandidate ||
        (profile_.method() == InputMethod::Skk && key.code == KeyCode::Character && key.character == 'X'))) {
        input_.candidates_touched = true;
        const auto& candidate = candidates()[input_.candidate_index];
        const auto lookup = candidate.origin ? candidate.origin->lookup_key : LookupKey{input_.reading, input_.okuri_letter};
        const auto& text = candidate.origin ? candidate.origin->text : candidate.text;
        auto target = dictionary_->forget_target(lookup, input_.okuri, text);
        if (!target) {
            for (const auto& item : registered_)
                if (item.key == lookup && item.okuri == input_.okuri &&
                    item.candidate.text == text && dictionary_->registration_pending(item)) { target = item; break; }
        }
        forget_ = Forget{std::move(target), {}};
        return result;
    }
    if (!registering()) return handle_input(key);
    // Keep an oversized edit transactional, including an attempted nested registration.
    const auto old_input = input_;
    const auto old_registrations = registrations_;
    result = handle_registration(key);
    if (registering() && registrations_.back().draft.size() + input_literal().size() > max_composition_chars) {
        input_ = old_input; registrations_ = old_registrations;
        result = {}; result.consumed = true; result.registration_limit = true;
    }
    registration_limit_ = result.registration_limit;
    return result;
}
void Engine::begin_registration(Result& result) {
    if (!registration_enabled_ || !dictionary_->registration_allowed()) return;
    if (registrations_.size() >= 8 || input_.reading.size() > 1024 || input_.okuri.size() > 1024) {
        result.registration_limit = registration_limit_ = true; return;
    }
    auto anchor = display(input_.reading + std::u32string(input_.visible_okuri()));
    registrations_.push_back({input_, {}, std::move(anchor)});
    input_ = {}; // Registration always starts with normal hiragana input.
    input_.romaji = Romaji(profile_.rules());
}
void Engine::cancel_registration() {
    input_ = std::move(registrations_.back().original); registrations_.pop_back();
    // An edited candidate resumes with its shortened okuri still displayed.
    if (input_.stage != Stage::Selecting || !input_.deleted_okuri) restore_reading();
}
void Engine::abandon_registration() {
    forget_.reset();
    if (!registering()) return;
    input_ = std::move(registrations_.front().original); registrations_.clear();
    restore_reading(); registration_limit_ = false; ++revision_;
}
void Engine::remember_registration(const LearningEvent& event) noexcept {
    try {
        auto next = registered_;
        std::erase_if(next, [&](const LearningEvent& item) {
            return item.key == event.key && item.okuri == event.okuri && item.candidate.text == event.candidate.text;
        });
        next.insert(next.begin(), event);
        if (next.size() > 128) next.resize(128);
        registered_ = std::move(next);
    } catch (...) { /* The durable dictionary can supply it after synchronization. */ }
}
void Engine::forget_registration(const LearningEvent& event) noexcept {
    std::erase_if(registered_, [&](const LearningEvent& item) {
        return item.key == event.key && item.okuri == event.okuri && item.candidate.text == event.candidate.text;
    });
}
const std::optional<LearningEvent>& Engine::forget_target() const {
    static const std::optional<LearningEvent> none;
    return forget_ ? forget_->target : none;
}
std::u32string Engine::forget_answer() const { return forget_ ? forget_->answer : std::u32string{}; }
void Engine::cancel_forgetting() { if (forget_) { forget_.reset(); ++revision_; } }
Result Engine::handle_forgetting(Key key) {
    Result result; result.consumed = true;
    if (key.code == KeyCode::ForgetCandidate) return result;
    if (key.code == KeyCode::Cancel || key.code == KeyCode::Hiragana) { cancel_forgetting(); return result; }
    if (key.code == KeyCode::Enter) {
        if (forget_->target && forget_->answer == U"yes") {
            result.forgetting = forget_->target;
            restore_reading();
        }
        cancel_forgetting();
    } else if (key.code == KeyCode::Backspace) {
        if (!forget_->answer.empty()) forget_->answer.pop_back();
    } else if (key.code == KeyCode::Character && forget_->target && forget_->answer.size() < 16) {
        forget_->answer += static_cast<unsigned char>(key.character);
    } else if (key.code == KeyCode::Space && forget_->target && forget_->answer.size() < 16) {
        forget_->answer += U' ';
    }
    return result;
}
Result Engine::handle_registration(Key key) {
    Result result; result.consumed = true;
    // A candidate Enter settles only the inner conversion in the draft.
    if (key.code == KeyCode::Enter && input_.stage != Stage::Selecting) {
        const auto word = registrations_.back().draft + input_literal();
        if (word.empty()) { cancel_registration(); return result; }
        if (word.size() > max_composition_chars) { result.registration_limit = true; return result; }
        const auto original = registrations_.back().original;
        result.learning = LearningEvent{{original.reading, original.okuri_letter}, original.okuri,
            {"registered:" + utf8(original.reading), word, {}}};
        learn_rerank_choice(original, *result.learning);
        result.registration = true;
        input_.mode = original.mode; clear_composition(); registrations_.pop_back();
        const auto committed = word + display(original.visible_okuri());
        if (registering()) registrations_.back().draft += committed;
        else result.committed = committed;
        return result;
    }
    if (key.code == KeyCode::Cancel && input_.stage == Stage::Direct) {
        cancel_registration(); return result;
    }
    if (key.code == KeyCode::Backspace && input_.stage == Stage::Direct && input_.romaji.pending().empty()) {
        if (!registrations_.back().draft.empty()) registrations_.back().draft.pop_back();
        return result;
    }
    const auto parent = registrations_.size() - 1;
    if (input_.mode == Mode::Latin && key.code == KeyCode::Character)
        result.committed += static_cast<unsigned char>(key.character);
    else result = handle_input(key);
    registrations_[parent].draft += result.committed;
    result.committed.clear(); result.learning.reset(); result.rerank_learning.reset(); // Inner conversions are tentative.
    return result;
}
bool Engine::handle_candidate_key(Key key, Result& result) {
    if (key.code == KeyCode::SelectCandidate || (numeric_candidate_keys_ && input_.stage == Stage::Selecting &&
        key.code == KeyCode::Character && key.character >= '1' && key.character <= '7')) {
        const auto index = key.code == KeyCode::SelectCandidate ? key.candidate_index :
            input_.candidate_index / candidate_page_size * candidate_page_size + static_cast<std::size_t>(key.character - '1');
        // A missing row on the last page must not confirm a different word or
        // leak the shortcut into the document. Registration keeps the word in its draft.
        if (index < candidates().size()) { input_.candidate_index = index; confirm(result); }
        return true;
    }
    if (key.code == KeyCode::PageDown || key.code == KeyCode::PageUp) {
        if (key.code == KeyCode::PageDown)
            input_.candidate_index += std::min(candidate_page_size, candidates().size() - 1 - input_.candidate_index);
        else input_.candidate_index -= std::min(candidate_page_size, input_.candidate_index);
        return true; // Reaching either edge never confirms or starts registration.
    }
    return false;
}
void Engine::handle_backspace(Result& result) {
    if (input_.stage == Stage::Selecting) {
        if (!input_.visible_okuri().empty()) {
            ++input_.deleted_okuri;
            if (input_.visible_okuri().empty()) confirm(result);
        } else {
            confirm(result);
            if (!result.committed.empty()) result.committed.pop_back();
        }
    } else if (input_.romaji.backspace()) {
        if (input_.stage == Stage::Okuri) {
            input_.reading += input_.okuri; input_.okuri.clear();
            input_.okuri_letter = 0; input_.stage = Stage::Reading;
        }
    } else {
        if (!input_.okuri.empty()) input_.okuri.pop_back();
        else if (input_.okuri_letter) { input_.okuri_letter = 0; input_.stage = Stage::Reading; }
        else if (!input_.reading.empty()) input_.reading.pop_back();
        else clear_composition();
    }
}
void Engine::handle_space(Result& result) {
    if (!input_.abbrev && input_.stage != Stage::Selecting && !input_.romaji.pending().empty() && input_.romaji.accepts(' ')) {
        push_romaji(' ', result);
        return;
    }
    if (input_.stage == Stage::Selecting) {
        if (input_.candidate_index + 1 < candidates().size()) ++input_.candidate_index;
        else { result.candidates_exhausted = true; begin_registration(result); }
    } else if (input_.stage == Stage::Direct) {
        append(input_.romaji.flush(), result); result.committed += U" ";
    } else convert(result);
}
bool Engine::handle_mode_command(char ch, Result& result) {
    const bool azik = profile_.method() == InputMethod::Azik;
    if (!azik && ch == 'Q' && input_.stage == Stage::Direct) {
        append(input_.romaji.flush(), result);
        input_.stage = Stage::Reading;
        return true;
    }
    if (azik && ch == profile_.reading_key() && !input_.romaji.accepts(ch) && input_.stage == Stage::Direct) {
        input_.stage = Stage::Reading;
        return true;
    }
    // Resolve a failed prefix before dispatching a command. Other characters,
    // including normalized shifted input, resolve it inside Romaji::push.
    if (ch == '/' || ch == profile_.kana_key() || ch == 'l' || ch == 'L') append(input_.romaji.resolve_pending(ch), result);
    if (!input_.romaji.pending().empty()) return false;
    if (input_.stage == Stage::Direct && ch == '/') {
        input_.stage = Stage::Reading; input_.abbrev = true;
        return true;
    }
    if (ch == profile_.kana_key()) {
        handle_kana_command(result);
        return true;
    }
    if (ch == 'l' || ch == 'L') {
        confirm(result);
        input_.mode = ch == 'L' ? Mode::FullWidthLatin : Mode::Latin;
        return true;
    }
    return false;
}
void Engine::handle_kana_command(Result& result) {
    if (input_.stage == Stage::Direct) input_.mode = input_.mode == Mode::Hiragana ? Mode::Katakana : Mode::Hiragana;
    else {
        auto text = input_.reading + input_.okuri;
        result.committed += input_.mode == Mode::Hiragana ? katakana(text) : text;
        if (input_.mode == Mode::Hiragana && !registering() && input_.stage == Stage::Reading && kana_reading(text))
            result.katakana_reading = std::move(text);
        clear_composition();
    }
}
void Engine::push_romaji(char ch, Result& result) {
    // Compute one key on the small romaji state first. A custom rule can emit
    // several kana and a carry; either accept the whole key or keep the prefix.
    auto roman = input_.romaji;
    auto stage = input_.stage;
    std::u32string flushed;
    const bool azik = profile_.method() == InputMethod::Azik;
    const bool shifted_sokuon = azik && ch == profile_.shifted_sokuon_key();
    const bool shifted = ((ch >= 'A' && ch <= 'Z') || shifted_sokuon) && !roman.accepts(ch);
    if (shifted) {
        ch = shifted_sokuon ? ';' : static_cast<char>(ch - 'A' + 'a');
        if (stage == Stage::Direct) {
            if (!azik) flushed = roman.flush();
            stage = Stage::Reading;
        } else if (stage == Stage::Reading && !input_.reading.empty()) {
            flushed = roman.flush();
            stage = Stage::Okuri;
        }
    }
    auto output = roman.push(ch);
    const auto active_prefix = input_.stage == Stage::Direct ? 0 : flushed.size();
    if (stage != Stage::Direct && input_.reading.size() + input_.okuri.size() + active_prefix +
            output.size() + roman.pending().size() > max_composition_chars) return;

    if (!flushed.empty()) append(std::move(flushed), result);
    if (shifted) input_.shifted_kana_start = stage != input_.stage && profile_.correct_initial_shift() && (ch == 'k' || ch == 'w');
    if (stage == Stage::Okuri && stage != input_.stage) input_.okuri_letter = ch;
    input_.stage = stage;
    input_.romaji = std::move(roman);
    append(std::move(output), result);
    if (input_.stage == Stage::Okuri && !input_.okuri.empty() && input_.romaji.pending().empty()) convert(result);
}
void Engine::handle_character(char ch, Result& result) {
    if (input_.stage == Stage::Selecting) {
        if (ch == 'x') {
            if (input_.candidate_index > 0) --input_.candidate_index;
            else restore_reading();
            return;
        }
        confirm(result); // Reprocess this key after committing the selected word.
    }
    if (input_.abbrev) {
        // ASCII spelling and case are the dictionary key; q/l are ordinary letters.
        if (input_.reading.size() < max_composition_chars) input_.reading += static_cast<unsigned char>(ch);
        return;
    }
    if (handle_mode_command(ch, result)) return;
    push_romaji(ch, result);
}
Result Engine::handle_input(Key key) {
    Result result; result.consumed = true;
    if (input_.shifted_kana_start) {
        input_.shifted_kana_start = false;
        const auto& pending = input_.romaji.pending();
        const auto& kana = input_.stage == Stage::Okuri ? input_.okuri : input_.reading;
        if (key.code == KeyCode::Character && kana.empty() &&
            ((pending == "k" && (key.character == 'A' || key.character == 'E')) ||
             (pending == "w" && key.character == 'A'))) {
            key.character = static_cast<char>(key.character - 'A' + 'a');
        }
    }
    if (input_.stage == Stage::Selecting) input_.candidates_touched = true;
    if (handle_candidate_key(key, result)) return result;
    if (key.code == KeyCode::Hiragana) {
        confirm(result);
        input_.mode = Mode::Hiragana;
        return result;
    }
    if (input_.mode == Mode::FullWidthLatin && (key.code == KeyCode::Character || key.code == KeyCode::Space)) {
        const auto ch = key.code == KeyCode::Space ? ' ' : key.character;
        result.committed += fullwidth_latin_table[static_cast<std::size_t>(ch - ' ')];
        return result;
    }
    switch (key.code) {
    case KeyCode::Cancel:
        if (input_.stage == Stage::Selecting) restore_reading();
        else clear_composition();
        break;
    case KeyCode::Enter: confirm(result); break;
    case KeyCode::Backspace: handle_backspace(result); break;
    case KeyCode::Space: handle_space(result); break;
    default: handle_character(key.character, result); break;
    }
    return result;
}
} // namespace nskkzime

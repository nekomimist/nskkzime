#include "learning_client.h"
#include "app_container.h"
#include "learning_ipc.h"
#include "settings_file.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace nskkzime::windows {
namespace {
int module_anchor = 0;
thread_local ScopedLearningRead* current_read = nullptr;
HMODULE pin_module() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&module_anchor), &module))
        throw std::runtime_error("cannot pin learning worker module");
    return module;
}
}
struct ScopedLearningRead::Projection {
    std::string client;
    std::vector<LookupKey> keys;
    std::u32string okuri;
    UserDictionary data;
    std::vector<LearningRequest> pending;

    bool contains(const LookupKey& key) const {
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    }
    bool covers(std::string_view owner, std::span<const LookupKey> requested, std::u32string_view suffix) const {
        // A suffix query also returns the generic scope and boost for each key.
        return client == owner && (suffix.empty() || suffix == okuri) &&
            std::ranges::all_of(requested, [&](const LookupKey& key) { return contains(key); });
    }
};
ScopedLearningRead::ScopedLearningRead(std::function<bool()> allowed)
    : check_(std::move(allowed)), previous_(std::exchange(current_read, this)) {}
ScopedLearningRead::~ScopedLearningRead() { current_read = previous_; }
bool ScopedLearningRead::allowed() noexcept {
    auto* scope = std::exchange(current_read, nullptr);
    if (!scope) return false;
    bool result = false;
    try { result = scope->check_(); } catch (...) {}
    current_read = scope;
    return result;
}
struct LearningDictionary::State {
    std::shared_ptr<const Dictionary> base;
    std::shared_ptr<const UserDictionary> snapshot{std::make_shared<UserDictionary>()};
    std::filesystem::path file;
    std::string container_generation;
    bool scoped_queries = false;
    std::string client = learning_client_id();
    std::uint64_t sequence = 0;
    std::atomic<std::uint64_t> dropped{0};
    NativeHandle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::mutex mutex;
    std::deque<LearningRequest> queue;
    struct Recent { std::u32string reading; bool kana_only; };
    std::deque<Recent> recent;
    std::uint64_t capacity_rejections = 0;
    bool stop = false;
    std::wstring report = L"学習: 接続待ち";
    std::wstring skipped;
    static std::vector<Candidate> scope(const UserDictionary& data, const auto& pending,
                                        const LookupKey& key, std::u32string_view okuri) {
        auto result = data.lookup_scope(key, okuri);
        for (const auto& request : pending) {
            if (request.action == DictionaryAction::Rerank) continue;
            if (request.event.key != key || request.event.okuri != okuri) continue;
            std::erase_if(result, [&](const Candidate& item) { return item.text == request.event.candidate.text; });
            if (request.action == DictionaryAction::Learn) {
                result.insert(result.begin(), request.event.candidate);
                if (result.size() > 32) result.resize(32);
            }
        }
        return result;
    }
    void update_status(std::wstring value) { const std::lock_guard lock(mutex); report = std::move(value); }
    struct StaleSettings : std::runtime_error { StaleSettings() : std::runtime_error("stale settings") {} };
    // Broker-backed workers only; others read and write the file themselves.
    std::string exchange(std::string_view body, ULONGLONG deadline = 0) const {
        NativeHandle cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        auto response = container_operation(BrokerOperation::Learning, container_generation, body, deadline ? deadline : GetTickCount64() + 1500, cancel.get());
        if (response == "STAL") throw StaleSettings();
        return response;
    }
    void read(std::span<const LookupKey> keys, std::u32string_view okuri, const auto& visit) {
        if (!scoped_queries) {
            const std::lock_guard lock(mutex);
            visit(*snapshot, queue);
            return;
        }
        if (!ScopedLearningRead::allowed()) return;
        auto& edit = *current_read;
        const auto remember_pending = [&](ScopedLearningRead::Projection& view) {
            const std::lock_guard lock(mutex);
            const auto seen = view.pending.empty() ? 0 : view.pending.back().sequence;
            for (const auto& item : queue) {
                if (item.sequence > seen && view.contains(item.event.key)) view.pending.push_back(item);
            }
        };
        if (!edit.projection_ || !edit.projection_->covers(client, keys, okuri)) {
            auto view = std::make_unique<ScopedLearningRead::Projection>();
            view->client = client;
            view->keys.assign(keys.begin(), keys.end());
            view->okuri = okuri;
            // Keep pending updates visible if the worker acknowledges one
            // during the call. No worker lock crosses the process boundary.
            remember_pending(*view);
            const auto now = GetTickCount64();
            if (!edit.deadline_) edit.deadline_ = now + 75;
            if (now >= edit.deadline_) {
                visit(view->data, view->pending);
                return;
            }
            try {
                const auto response = exchange(learning_lookup_request(keys, okuri), edit.deadline_);
                if (response.size() <= learning_lookup_limit) view->data = UserDictionary::parse(response);
            } catch (...) { /* Reuse the base dictionary on failed lookups within this edit. */ }
            edit.projection_ = std::move(view);
        }
        remember_pending(*edit.projection_);
        visit(edit.projection_->data, edit.projection_->pending);
    }
    // Only ordinary or virtualized desktop readers synchronize full snapshots.
    std::shared_ptr<UserDictionary> refresh(std::uint64_t revision) {
        if (container_generation.empty()) {
            if (user_dictionary_revision(file) == revision) return nullptr;
            return std::make_shared<UserDictionary>(read_user_dictionary(file));
        }
        const auto response = exchange(snapshot_request(revision));
        if (response == "SAME") return nullptr;
        if (!response.starts_with("DATA")) throw std::runtime_error("dictionary snapshot rejected");
        return std::make_shared<UserDictionary>(UserDictionary::parse(std::string_view(response).substr(4)));
    }
    NativeHandle listen(std::uint64_t revision) const noexcept {
        try { return learning_change_event(file, revision); } catch (...) { return NativeHandle{}; }
    }
    void run() noexcept {
        try {
            constexpr std::uint64_t none = std::numeric_limits<std::uint64_t>::max();
            std::uint64_t revision = none;
            ULONGLONG stop_deadline = 0; DWORD retry_delay = 250;
            for (;;) {
                std::optional<LearningRequest> request;
                {
                    const std::lock_guard lock(mutex);
                    if (stop && !stop_deadline) stop_deadline = GetTickCount64() + 5000;
                    if (stop && (queue.empty() || GetTickCount64() >= stop_deadline)) break;
                    if (!queue.empty()) request = queue.front();
                }
                // Listen before reading the file, so a later change cannot be missed.
                NativeHandle changed(!scoped_queries && revision != none ? listen(revision) : NativeHandle{});
                try {
                    std::shared_ptr<const UserDictionary> next;
                    if (request && container_generation.empty()) {
                        // The saved result is the next snapshot; no second read.
                        auto saved = std::make_shared<UserDictionary>(commit_learning(file, *request));
                        if (saved->revision() != revision) next = std::move(saved);
                    } else {
                        if (request) {
                            const auto response = exchange(encode_learning(*request));
                            if (response == "FULL") throw UserDictionaryFull();
                            if (response != "OKAY") throw std::runtime_error("dictionary update rejected");
                        }
                        if (!scoped_queries) next = refresh(revision);
                    }
                    const bool published = next != nullptr;
                    // Keep the event pending until its acknowledged generation
                    // has been published. Engine caches can then safely retire,
                    // even if the word was deleted before the next lookup.
                    {
                        const std::lock_guard lock(mutex);
                        if (next) { revision = next->revision(); snapshot.swap(next); }
                        if (request) queue.pop_front();
                    }
                    update_status(scoped_queries ? L"学習: 読みごとに取得" : L"学習: 保存済み・同期済み（世代 " + std::to_wstring(revision) + L"）");
                    retry_delay = 250;
                    if (published) continue; // Listen on the new revision's event.
                } catch (const UserDictionaryFull&) {
                    const std::lock_guard lock(mutex);
                    if (request) {
                        queue.pop_front();
                        ++capacity_rejections;
                    }
                    retry_delay = 250;
                    continue;
                } catch (const StaleSettings&) {
                    // This generation can no longer save. The next activation
                    // bootstraps the new settings and replaces this worker.
                    update_status(L"学習: 設定が変わったため保存を停止中（次に入力を始めると新しい設定を読み込みます）");
                    { const std::lock_guard lock(mutex); if (stop) break; }
                    WaitForSingleObject(wake.get(), 60000);
                    continue;
                } catch (const std::exception&) {
                    // A busy lock, a corrupt or newer file, or a failed save.
                    update_status(request ? L"学習: 保存に失敗。未保存分を再試行中（通常の変換は利用できます）"
                                          : L"学習: ユーザー辞書を読めません。再試行中（通常の変換は利用できます）");
                    WaitForSingleObject(wake.get(), retry_delay);
                    retry_delay = (std::min)(retry_delay * 2, request ? DWORD{5000} : DWORD{60000});
                    continue;
                }
                {
                    const std::lock_guard lock(mutex);
                    if (!queue.empty()) continue;
                }
                if (changed.valid()) {
                    // A long timeout only guards against a missed signal; it reads a file header, not the helper.
                    const HANDLE events[]{wake.get(), changed.get()};
                    WaitForMultipleObjects(2, events, FALSE, 60000);
                } else if (scoped_queries) WaitForSingleObject(wake.get(), INFINITE);
                else WaitForSingleObject(wake.get(), container_generation.empty() ? 5000 : 1000);
            }
        } catch (...) { /* Background failure must never unwind through Windows. */ }
    }
    struct Work { std::shared_ptr<State> state; HMODULE module; };
    static void CALLBACK callback(PTP_CALLBACK_INSTANCE instance, void* raw) {
        std::unique_ptr<Work> work(static_cast<Work*>(raw));
        FreeLibraryWhenCallbackReturns(instance, work->module);
        CallbackMayRunLong(instance);
        work->state->run();
    }
};
LearningDictionary::LearningDictionary(std::shared_ptr<const Dictionary> base, std::filesystem::path file, std::string container_generation)
    : state_(std::make_shared<State>()) {
    if (!state_->wake.valid()) throw std::runtime_error("cannot allocate learning worker event");
    state_->scoped_queries = !container_generation.empty() && in_app_container();
    state_->container_generation = std::move(container_generation);
    state_->base = std::move(base); state_->file = std::move(file);
    auto work = std::make_unique<State::Work>(); work->state = state_; work->module = pin_module();
    if (!TrySubmitThreadpoolCallback(State::callback, work.get(), nullptr)) {
        FreeLibrary(work->module); throw std::runtime_error("cannot start learning worker");
    }
    work.release();
}
LearningDictionary::~LearningDictionary() {
    { const std::lock_guard lock(state_->mutex); state_->stop = true; }
    SetEvent(state_->wake.get()); // No join in a TSF callback or DLL unload.
}
void LearningDictionary::remember_completion(const Result& result) const noexcept {
    if (state_->scoped_queries) return;
    const bool kana_only = !result.katakana_reading.empty();
    if (!kana_only && (!result.learning || result.learning->key.okuri)) return;
    const auto& reading = kana_only ? result.katakana_reading : result.learning->key.reading;
    if (!kana_reading(reading)) return;
    try {
        const std::lock_guard lock(state_->mutex);
        auto& recent = state_->recent;
        std::erase_if(recent, [&](const auto& item) { return item.reading == reading; });
        recent.push_front({reading, kana_only});
        if (recent.size() > 128) recent.pop_back();
    } catch (...) { /* History is optional, and the edit has already succeeded. */ }
}
std::vector<Completion> LearningDictionary::complete(std::span<const std::u32string> prefixes) const {
    // AppContainers only have permission to ask the broker about exact conversions.
    if (state_->scoped_queries) return {};
    std::vector<Completion> result;
    // Pin a consistent view without holding the writer lock during range scans.
    std::unique_lock lock(state_->mutex);
    const auto snapshot = state_->snapshot;
    const auto& data = *snapshot;
    const auto pending = state_->queue;
    const auto add_user = [&](const std::u32string& reading) {
        auto candidates = State::scope(data, pending, {reading}, {});
        if (!candidates.empty()) result.push_back({reading, std::move(candidates.front())});
    };
    // Keep only reading identities in history. Resolve the current top spelling
    // again so a deletion or a change from another app is respected.
    for (const auto& item : state_->recent) {
        const auto& reading = item.reading;
        if (!std::ranges::any_of(prefixes, [&](const auto& prefix) { return reading.starts_with(prefix); })) continue;
        if (item.kana_only) result.push_back({reading, {"", katakana(reading), U""}, true});
        else add_user(reading);
        if (result.size() == max_completions) return result;
    }
    lock.unlock();
    for (auto& saved : data.complete(prefixes)) {
        if (std::ranges::any_of(result, [&](const auto& item) { return item.reading == saved.reading; })) continue;
        if (std::ranges::any_of(pending, [&](const auto& req) { return req.event.key.reading == saved.reading; }))
            add_user(saved.reading);
        else result.push_back(std::move(saved));
        if (result.size() == max_completions) break;
    }
    return result;
}
std::vector<Candidate> LearningDictionary::lookup(const LookupKey& key, std::u32string_view okuri) const {
    std::vector<Candidate> result;
    const auto append = [&](const std::vector<Candidate>& items) {
        for (const auto& candidate : items)
            if (std::none_of(result.begin(), result.end(), [&](const Candidate& old) { return old.text == candidate.text; }))
                result.push_back(candidate);
    };
    state_->read({&key, 1}, okuri, [&](const UserDictionary& data, const auto& pending) {
        result = State::scope(data, pending, key, okuri);
        if (key.okuri && !okuri.empty()) append(State::scope(data, pending, key, {}));
    });
    auto base = state_->base->lookup(key, okuri);
    // The production DictionarySet already merges duplicate spellings across sources.
    if (dynamic_cast<const DictionarySet*>(state_->base.get())) {
        if (result.empty()) return base;
        const auto learned = result.size();
        result.reserve(learned + base.size());
        for (auto& item : base)
            if (std::none_of(result.begin(), result.begin() + static_cast<std::ptrdiff_t>(learned),
                [&](const Candidate& candidate) { return candidate.text == item.text; }))
                result.push_back(std::move(item));
    } else {
        append(base);
    }
    return result;
}
std::optional<LearningEvent> LearningDictionary::forget_target(const LookupKey& key, std::u32string_view okuri, std::u32string_view text) const {
    std::optional<LearningEvent> found;
    state_->read({&key, 1}, okuri, [&](const UserDictionary& data, const auto& pending) {
        for (const auto suffix : {okuri, std::u32string_view{}}) {
            for (const auto& candidate : State::scope(data, pending, key, suffix)) {
                if (candidate.text != text) continue;
                found = LearningEvent{key, std::u32string(suffix), candidate};
                return;
            }
            if (!key.okuri || okuri.empty()) break;
        }
    });
    return found;
}
std::optional<RerankBoost> LearningDictionary::rerank_boost(const LookupKey& key) const {
    std::optional<RerankBoost> boost;
    state_->read({&key, 1}, {}, [&](const UserDictionary& data, const auto& pending) {
        boost = data.rerank_boost(key);
        for (const auto& request : pending) {
            if (request.event.key != key) continue;
            if (request.action == DictionaryAction::Forget) {
                if (boost && boost->text == request.event.candidate.text) boost.reset();
            } else if (request.event.rerank_gap) {
                if (*request.event.rerank_gap == 0) boost.reset();
                else boost = RerankBoost{request.event.candidate.text, *request.event.rerank_gap};
            }
        }
    });
    return boost;
}
std::vector<LookupCandidate> LearningDictionary::lookup_many(std::span<const LookupKey> keys, std::u32string_view okuri) const {
    std::vector<LookupCandidate> result;
    state_->read(keys, okuri, [&](const UserDictionary& data, const auto& pending) {
        for (const auto& key : keys) {
            for (auto& candidate : State::scope(data, pending, key, okuri)) result.push_back({key, std::move(candidate)});
            if (key.okuri && !okuri.empty())
                for (auto& candidate : State::scope(data, pending, key, {})) result.push_back({key, std::move(candidate)});
        }
    });
    for (auto& candidate : state_->base->lookup_many(keys, okuri)) result.push_back(std::move(candidate));
    return result;
}
bool LearningDictionary::registration_pending(const LearningEvent& event) const {
    if (state_->scoped_queries && !ScopedLearningRead::allowed()) return false;
    const std::lock_guard lock(state_->mutex);
    for (auto it = state_->queue.rbegin(); it != state_->queue.rend(); ++it)
        if (it->action != DictionaryAction::Rerank && it->event.key == event.key && it->event.okuri == event.okuri && it->event.candidate.text == event.candidate.text)
            return it->action == DictionaryAction::Learn;
    return false;
}
bool LearningDictionary::enqueue(const LearningEvent& event, DictionaryAction action) const noexcept {
    try {
        const std::lock_guard lock(state_->mutex);
        if (state_->queue.size() >= 128) { ++state_->dropped; return false; }
        LearningRequest request{state_->client, state_->sequence + 1, event, action}; validate_learning(request);
        state_->queue.push_back(std::move(request)); ++state_->sequence;
        state_->skipped.clear();
        SetEvent(state_->wake.get());
        return true;
    } catch (...) { ++state_->dropped; /* Never turn an applied key into a failed key. */ }
    return false;
}
void LearningDictionary::learn(const LearningEvent& event) const noexcept { enqueue(event, DictionaryAction::Learn); }
void LearningDictionary::learn_rerank(const LearningEvent& event) const noexcept { enqueue(event, DictionaryAction::Rerank); }
bool LearningDictionary::forget(const LearningEvent& event) const noexcept { return enqueue(event, DictionaryAction::Forget); }
void LearningDictionary::skipped(std::wstring reason) const noexcept {
    try { const std::lock_guard lock(state_->mutex); state_->skipped = std::move(reason); } catch (...) {}
}
std::wstring LearningDictionary::status() const {
    const std::lock_guard lock(state_->mutex);
    return state_->report + L" / 未保存 " + std::to_wstring(state_->queue.size()) + L"件 / 受付不可 " +
        std::to_wstring(state_->dropped.load()) + L"件" +
        (state_->capacity_rejections ? L" / 容量超過で未保存 " + std::to_wstring(state_->capacity_rejections) + L"件" : L"") +
        L"\r\nユーザー辞書: " + state_->file.native() +
        (state_->skipped.empty() ? L"" : L"\r\n学習省略: " + state_->skipped);
}
} // namespace nskkzime::windows

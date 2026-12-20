#pragma once
#include "nskkzime/dictionary.h"
#include "nskkzime/learning.h"
#include <filesystem>
#include <functional>

namespace nskkzime::windows {
// The TSF edit owner checks the active field just before a personal lookup
// would disclose the current reading to the broker. Outside an edit, deny it.
class ScopedLearningRead {
public:
    explicit ScopedLearningRead(std::function<bool()> allowed);
    ~ScopedLearningRead();
    ScopedLearningRead(const ScopedLearningRead&) = delete;
    ScopedLearningRead& operator=(const ScopedLearningRead&) = delete;
    static bool allowed() noexcept;
private:
    friend class LearningDictionary;
    struct Projection;
    std::unique_ptr<Projection> projection_;
    std::uint64_t deadline_ = 0;
    std::function<bool()> check_;
    ScopedLearningRead* previous_;
};
// Desktop lookups read memory. AppContainers request only the current reading
// during conversion. All writes use the background queue.
class LearningDictionary final : public Dictionary {
public:
    LearningDictionary(std::shared_ptr<const Dictionary> base, std::filesystem::path file, std::string container_generation = {});
    ~LearningDictionary() override;
    std::vector<Completion> complete(std::span<const std::u32string>) const override;
    void remember_completion(const Result&) const noexcept;
    std::vector<Candidate> lookup(const LookupKey&, std::u32string_view okuri = {}) const override;
    std::vector<LookupCandidate> lookup_many(std::span<const LookupKey>, std::u32string_view okuri = {}) const override;
    bool registration_pending(const LearningEvent&) const override;
    std::optional<LearningEvent> forget_target(const LookupKey&, std::u32string_view, std::u32string_view) const override;
    std::optional<RerankBoost> rerank_boost(const LookupKey&) const override;
    bool forget(const LearningEvent&) const noexcept;
    void learn(const LearningEvent&) const noexcept;
    void learn_rerank(const LearningEvent&) const noexcept;
    void skipped(std::wstring reason) const noexcept;
    std::wstring status() const;
private:
    bool enqueue(const LearningEvent&, DictionaryAction) const noexcept;
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace nskkzime::windows

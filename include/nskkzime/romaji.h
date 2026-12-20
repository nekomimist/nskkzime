#pragma once
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nskkzime {
struct RomajiRule { std::u32string output; std::string carry; };
class RomajiRules {
public:
    static std::shared_ptr<const RomajiRules> defaults();
    static std::shared_ptr<const RomajiRules> azik(bool japanese_keyboard = true);
    // UTF-8 TSV overlay: version=1, then input<TAB>output[<TAB>carry].
    static std::shared_ptr<const RomajiRules> parse(std::string_view,
        std::shared_ptr<const RomajiRules> base = defaults(), std::string_view reserved_roots = {});
    static std::shared_ptr<const RomajiRules> load(const std::filesystem::path&,
        std::shared_ptr<const RomajiRules> base = defaults(), std::string_view reserved_roots = {});
    const RomajiRule* find(std::string_view) const;
    bool prefix(std::string_view) const;
    std::size_t custom_count() const { return custom_count_; }
private:
    friend class Romaji;
    std::map<std::string, RomajiRule, std::less<>> rules_;
    std::size_t custom_count_ = 0;
};
class Romaji {
public:
    Romaji() : Romaji(RomajiRules::defaults()) {}
    explicit Romaji(std::shared_ptr<const RomajiRules> rules);
    // Resolve terminal n or discard a failed prefix without consuming ch.
    // Hosts can then dispatch ch as a command when pending() is empty.
    std::u32string resolve_pending(char ch);
    std::u32string push(char ch);
    std::u32string flush();
    bool backspace();
    void clear();
    const std::string& pending() const { return pending_; }
    bool accepts(char ch) const; // An explicit continuation, including z + Space.
    // Disjoint reading prefixes reachable without flushing the unfinished syllable.
    std::vector<std::u32string> completion_prefixes(std::u32string_view reading) const;
private:
    std::shared_ptr<const RomajiRules> rules_;
    std::string pending_;
    // The second n in "nn" may start the next syllable (konnichiha).
    bool carried_n_ = false;
};

std::u32string katakana(std::u32string_view text);
bool kana_reading(std::u32string_view text);
std::string utf8(std::u32string_view text);
// Strict decoder: malformed, overlong, surrogate and out-of-range sequences throw.
std::u32string from_utf8(std::string_view text);
std::u32string ascii(std::string_view text);
} // namespace nskkzime

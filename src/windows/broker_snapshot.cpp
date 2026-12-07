#include "dictionary_loader.h"
#include "windows_text.h"
#include "broker_snapshot.h"
#include "app_container.h"
#include "byte_codec.h"
#include "romaji_settings.h"
#include "nskkzime/compiled_dictionary.h"
#include "local_storage.h"

namespace nskkzime::windows {
namespace {
constexpr std::string_view bootstrap_magic = "NKB1";
constexpr std::size_t text_limit = 1024 * 1024, image_count_limit = 32;
ByteWriter bootstrap_header(const BrokerBootstrap& value, std::size_t count) {
    if (count > image_count_limit) throw std::runtime_error("too many dictionaries for a snapshot");
    ByteWriter w(bootstrap_magic);
    w.text(value.settings); w.text(value.file); w.number(value.demo); w.text(value.generation); w.text(value.romaji);
    w.text(value.status); w.number(value.learning); w.number(value.complete);
    w.number(static_cast<std::uint32_t>(count));
    return w;
}
}
AppSettings BrokerBootstrap::client_settings(bool privileged) const {
    auto result = parse_settings(settings);
    // A privileged host consumes conversion data only. Keep its input and
    // document diagnostics out of the ordinary user's files and processes.
    if (privileged) {
        result.learning = false;
        result.zenz = {};
        result.tsf_log = {};
    }
    return result;
}
BrokerBootstrap decode_broker_bootstrap(std::string bytes) {
    BrokerBootstrap value;
    value.frame = std::make_shared<const std::string>(std::move(bytes));
    ByteReader r(*value.frame, bootstrap_magic);
    value.settings = r.text(text_limit); value.file = r.text(text_limit); value.demo = r.flag();
    value.generation = r.text(64); value.romaji = r.text(text_limit); value.status = r.text(text_limit);
    value.learning = r.flag(); value.complete = r.flag();
    const auto count = r.number(); ByteReader::need(count <= image_count_limit);
    for (std::uint32_t i = 0; i < count; ++i) value.images.emplace_back(r.text(container_response_limit));
    r.end(); return value;
}
std::string dictionary_configuration_id(const SettingsConfiguration& config) {
    auto bytes = serialize_settings(config.settings) + utf8_message(config.file.native());
    bytes += config.demo ? "\ndemo" : "\nconfigured";
    return sha256_hex(bytes);
}
BrokerSnapshot build_broker_snapshot(const SettingsConfiguration& config, std::string_view generation,
    const std::optional<std::filesystem::path>& cache_root) {
    const auto dictionaries = load_dictionaries(config, cache_root);
    const auto romaji = load_romaji_rules(config);
    BrokerBootstrap value;
    value.settings = serialize_settings(config.settings); value.file = utf8_message(config.file.native());
    value.demo = config.demo; value.generation = generation; value.romaji = romaji.bytes;
    value.status = utf8_message(dictionaries.status + L"\r\n" + romaji.status);
    value.learning = config.settings.learning && !config.demo && !config.settings.dictionaries.empty() && !dictionaries.failed;
    value.complete = !dictionaries.failed && !romaji.failed;
    auto output = bootstrap_header(value, dictionaries.sources.size());
    std::vector<std::string> compiled_fallbacks;
    compiled_fallbacks.reserve(dictionaries.sources.size());
    std::vector<DictionaryImageView> images;
    std::size_t size = output.bytes.size();
    for (const auto& source : dictionaries.sources) {
        if (const auto* compiled = dynamic_cast<const CompiledDictionary*>(source.get())) images.push_back(compiled->image());
        else if (const auto* parsed = dynamic_cast<const SkkDictionary*>(source.get()))
            images.emplace_back(compiled_fallbacks.emplace_back(CompiledDictionary::compile(*parsed)));
        else throw std::runtime_error("unsupported broker dictionary source");
        const auto& image = images.back();
        if (size > container_response_limit - 4 || image.size() > container_response_limit - 4 - size)
            throw std::runtime_error("snapshot too large");
        size += 4 + image.size();
    }
    output.bytes.reserve(size);
    for (const auto image : images) {
        output.number(static_cast<std::uint32_t>(image.size()));
        const auto start = output.bytes.size();
        output.bytes.resize(start + image.size());
        image.read(0, output.bytes.data() + start, image.size());
    }
    return {std::move(output.bytes), value.learning, static_cast<int>(dictionaries.sources.size()),
        static_cast<int>(config.demo ? 0 : config.settings.dictionaries.size() - dictionaries.sources.size()), romaji.failed};
}
} // namespace nskkzime::windows

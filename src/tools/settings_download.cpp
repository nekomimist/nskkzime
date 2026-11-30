#include "settings_download.h"
#include "local_storage.h"
#include "nskkzime/dictionary.h"
#include <tinf.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#include <cstring>
#include <stdexcept>

namespace nskkzime::windows::settings_ui {
namespace {
namespace http = winrt::Windows::Web::Http;
namespace streams = winrt::Windows::Storage::Streams;
using winrt::Windows::Foundation::Uri;

constexpr wchar_t dictionary_url[] = L"https://skk-dev.github.io/dict/SKK-JISYO.L.gz";
constexpr std::size_t dictionary_gzip_limit = 32 * 1024 * 1024;
constexpr std::size_t dictionary_limit = 128 * 1024 * 1024;
constexpr std::size_t model_limit = 96 * 1024 * 1024;

void check_cancelled(std::stop_token stop) {
    if (stop.stop_requested()) throw std::runtime_error("ダウンロードをキャンセルしました。");
}

template <class Operation>
auto await_download(const Operation& operation, std::stop_token stop) {
    std::stop_callback cancel(stop, [&] {
        try { operation.Cancel(); } catch (const winrt::hresult_error&) { /* May already have completed. */ }
    });
    return operation.get();
}

std::string receive(DownloadAsset asset, DownloadProgress& progress, std::stop_token stop) {
    http::Filters::HttpBaseProtocolFilter filter;
    filter.AllowUI(false);
    filter.CookieUsageBehavior(http::Filters::HttpCookieUsageBehavior::NoCookies);
    filter.CacheControl().ReadBehavior(http::Filters::HttpCacheReadBehavior::MostRecent);
    filter.CacheControl().WriteBehavior(http::Filters::HttpCacheWriteBehavior::NoCache);
    // Keep the OS proxy and TLS settings, including when Hugging Face redirects to its CDN.
    http::HttpClient client(filter);
    const bool dictionary = asset == DownloadAsset::Dictionary;
    auto response = await_download(client.GetAsync(Uri(dictionary ? dictionary_url : NSKKZIME_MODEL_URL),
        http::HttpCompletionOption::ResponseHeadersRead), stop);
    if (response.StatusCode() != http::HttpStatusCode::Ok) {
        throw std::runtime_error("配布元の HTTP エラー " + std::to_string(static_cast<unsigned>(response.StatusCode())));
    }
    const auto limit = dictionary ? dictionary_gzip_limit : model_limit;
    const auto length = response.Content().Headers().ContentLength();
    std::string bytes;
    if (length) {
        if (length.Value() > limit) throw std::runtime_error("配布ファイルのサイズが上限を超えています。");
        progress.total = length.Value();
        bytes.reserve(static_cast<std::size_t>(length.Value()));
    }
    auto stream = await_download(response.Content().ReadAsInputStreamAsync(), stop);
    streams::Buffer buffer(128 * 1024);
    for (;;) {
        check_cancelled(stop);
        auto chunk = await_download(stream.ReadAsync(buffer, buffer.Capacity(), streams::InputStreamOptions::None), stop);
        if (!chunk.Length()) break;
        if (chunk.Length() > limit - bytes.size()) throw std::runtime_error("配布ファイルのサイズが上限を超えています。");
        bytes.append(reinterpret_cast<const char*>(chunk.data()), chunk.Length());
        progress.received = bytes.size();
    }
    if (length && length.Value() != bytes.size()) throw std::runtime_error("ダウンロードが途中で終了しました。");
    return bytes;
}

std::string unpack_dictionary(const std::string& gzip) {
    if (gzip.size() < 18 || gzip.size() > dictionary_gzip_limit) throw std::runtime_error("辞書の gzip ファイルが不正です。");
    // A gzip member ends with its uncompressed length, stored little-endian.
    std::uint32_t size;
    std::memcpy(&size, gzip.data() + gzip.size() - sizeof(size), sizeof(size));
    if (!size || size > dictionary_limit) throw std::runtime_error("辞書の展開サイズが不正です。");
    std::string text(size, '\0');
    if (tinf_gzip_uncompress(text.data(), &size, gzip.data(), static_cast<unsigned>(gzip.size())) != TINF_OK)
        throw std::runtime_error("辞書を展開できませんでした。gzip の整合性を確認してください。");
    if (SkkDictionary::parse_bytes(text)->report().entries == 0)
        throw std::runtime_error("ダウンロードした辞書に見出しがありません。");
    return text;
}
}

std::filesystem::path downloaded_asset_path(DownloadAsset asset, const std::filesystem::path& root) {
    if (asset == DownloadAsset::Dictionary) return root / L"dictionaries" / L"SKK-JISYO.L";
    return root / L"models" / L"zenz-v3.2-small" / NSKKZIME_MODEL_FILE;
}

std::filesystem::path install_asset_payload(DownloadAsset asset, const std::filesystem::path& root,
    std::string payload, std::stop_token stop) {
    check_cancelled(stop);
    if (asset == DownloadAsset::Dictionary) {
        payload = unpack_dictionary(payload);
    } else if (payload.size() > model_limit || sha256_hex(payload) != NSKKZIME_MODEL_SHA256) {
        throw std::runtime_error("モデルの SHA-256 が推奨版と一致しません。");
    }
    check_cancelled(stop);
    const auto path = downloaded_asset_path(asset, root);
    try {
        write_file_atomic(path, payload, true, asset == DownloadAsset::Dictionary ? dictionary_limit : model_limit);
    } catch (const std::exception&) {
        const auto location = path.u8string();
        throw std::runtime_error("ファイルを保存できませんでした。保存先の空き容量と書き込み権限を確認してください。\r\n" +
            std::string(location.begin(), location.end()));
    }
    return path;
}

std::filesystem::path download_asset(DownloadAsset asset, const std::filesystem::path& root,
    DownloadProgress& progress, std::stop_token stop) {
    check_cancelled(stop);
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
        auto payload = receive(asset, progress, stop);
        auto receiving = DownloadPhase::Receiving;
        if (!progress.phase.compare_exchange_strong(receiving, DownloadPhase::Finishing))
            throw std::runtime_error("ダウンロードをキャンセルしました。");
        return install_asset_payload(asset, root, std::move(payload), stop);
    } catch (const winrt::hresult_error& error) {
        throw std::runtime_error("通信できませんでした。 " + winrt::to_string(error.message()));
    }
}
}

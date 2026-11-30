#include "settings_download.h"
#include "learning_ipc.h"
#include "local_storage.h"
#include <fstream>
#include <iostream>

using namespace nskkzime::windows;
using namespace nskkzime::windows::settings_ui;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class Action> void must_reject(Action action) {
    try { action(); } catch (const std::exception&) { return; }
    throw std::runtime_error("invalid payload accepted");
}

std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
}

int main() {
    const auto root = std::filesystem::current_path() / ("asset-test-" + learning_client_id());
    try {
        // gzip of ";; okuri-nasi entries.\nhello /world/\n", including CRC32 and ISIZE.
        const unsigned char compressed[] = {
            0x1f,0x8b,0x08,0,0,0,0,0,0,0xff,0xb3,0xb6,0x56,0xc8,0xcf,0x2e,0x2d,0xca,0xd4,
            0xcd,0x4b,0x2c,0xce,0x54,0x48,0xcd,0x2b,0x29,0xca,0x4c,0x2d,0xd6,0xe3,0xca,
            0x48,0xcd,0xc9,0xc9,0x57,0xd0,0x2f,0xcf,0x2f,0xca,0x49,0xd1,0xe7,2,0,0xaf,6,0x18,0xcd,0x25,0,0,0};
        const std::string gzip(reinterpret_cast<const char*>(compressed), sizeof(compressed));
        constexpr auto dictionary = DownloadAsset::Dictionary;
        const auto path = install_asset_payload(dictionary, root, gzip, {});
        check(path == root / "dictionaries" / "SKK-JISYO.L", "dictionary destination");
        check(read(path) == ";; okuri-nasi entries.\nhello /world/\n", "decompressed bytes");

        write_file_atomic(path, "previous dictionary");
        auto corrupt = gzip;
        corrupt[corrupt.size() - 8] ^= 1;
        must_reject([&] { install_asset_payload(dictionary, root, corrupt, {}); });
        must_reject([&] { install_asset_payload(dictionary, root, gzip.substr(0, 15), {}); });
        corrupt = gzip;
        corrupt.back() = 0x7f;
        must_reject([&] { install_asset_payload(dictionary, root, corrupt, {}); });
        std::stop_source cancelled;
        cancelled.request_stop();
        must_reject([&] { install_asset_payload(dictionary, root, gzip, cancelled.get_token()); });
        check(read(path) == "previous dictionary", "failed or cancelled update replaced dictionary");

        const auto model = root / "models" / "zenz-v3.2-small" / "ggml-model-Q5_K_M.gguf";
        write_file_atomic(model, "previous model");
        must_reject([&] { install_asset_payload(DownloadAsset::Model, root, "GGUF", {}); });
        check(read(model) == "previous model", "unverified model replaced previous copy");
        check(!std::filesystem::exists(root / "settings.ini"), "download wrote settings before Save");
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

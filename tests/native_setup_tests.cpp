#include "platform.h"
#include <shellapi.h>
#include <cstring>
#include <iostream>
#include <memory>
#include <utility>

using namespace nskkzime::setup;
namespace {
void check(bool value, const char* message) { require(value, message); }
template<class Function> void fails(Function action, const std::string& text = {}) {
    try { action(); } catch (const std::exception& error) {
        check(text.empty() || std::string(error.what()).find(text) != std::string::npos, error.what()); return;
    }
    throw std::runtime_error("Expected failure");
}
void replace_file(const fs::path& path, const std::string& bytes) { fs::remove(path); write_new(path, bytes); }
Json build_info(bool x86) {
    return {{"format_version", 1}, {"source_revision", std::string(40, 'a')}, {"source_sha256", std::string(64, 'b')},
        {"source_modified", false}, {"configuration", "Release"}, {"compiler", "MSVC 19.44.35207.1"},
        {"variant", x86 ? "x86-companion" : "zenz-cpu"}, {"cmake_cache_sha256", std::string(64, 'c')},
        {"llama_revision", x86 ? Json(nullptr) : Json(std::string(40, 'd'))},
        {"llama_source_sha256", x86 ? Json(nullptr) : Json(std::string(64, 'e'))}};
}
std::string image(const std::string& name) {
    const bool x86 = name.starts_with("bin/x86/");
    auto metadata = build_info(x86);
    metadata["binary"] = utf8(fs::path(wide(name)).filename().native());
    std::string bytes(4608, '\0');
    auto put = [&](size_t offset, uint32_t value, size_t count) {
        for (size_t i = 0; i < count; ++i) bytes.at(offset + i) = static_cast<char>((value >> (8 * i)) & 255);
    };
    put(0, 0x5a4d, 2); put(60, 64, 4); put(64, 0x4550, 4); put(68, x86 ? 0x14c : 0x8664, 2);
    put(70, 1, 2); put(84, 240, 2); put(88, x86 ? 0x10b : 0x20b, 2);
    bytes.replace(328, 6, ".nskkz"); put(344, 4096, 4); put(348, 512, 4); put(364, 0x40000000, 4);
    const auto json = metadata.dump(); bytes.replace(512, json.size(), json);
    return bytes;
}
Bundle fixture(const fs::path& path, int format, const std::string& label) {
    fs::create_directories(extended_path(path));
    Json manifest{{"format_version", format}, {"product", "nskkzime"}, {"architecture", "x64"}, {"variant", "zenz-cpu"},
        {"configuration", "Release"}, {"version", "0.2.0"}, {"first_party_license", "MIT"},
        {"binary_build_metadata", build_info(false)}, {"x86_build_metadata", build_info(true)},
        {"binary_build_revision", std::string(40, 'a')}, {"files", Json::array()}};
    for (const auto& name : package_names(format)) {
        auto bytes = name.starts_with("bin/") ? image(name) : label;
        const auto target = path / wide(name);
        fs::create_directories(extended_path(target.parent_path()));
        write_new(target, bytes);
        manifest["files"].push_back({{"path", name}, {"size", bytes.size()}, {"sha256", sha256(bytes)}});
    }
    write_new(path / L"manifest.json", manifest.dump());
    return verify_x64_package(path);
}
void rehash(const fs::path& path, const std::string& name) {
    auto manifest = parse_json(read_file(path / L"manifest.json"));
    const auto bytes = read_file(path / wide(name));
    for (auto& entry : manifest["files"]) if (entry["path"] == name) { entry["size"] = bytes.size(); entry["sha256"] = sha256(bytes); }
    replace_file(path / L"manifest.json", manifest.dump());
}
void startup_command_test(const fs::path& root) {
    const auto broker = root / L"startup 日本語 space" / L"versions" / std::string(64, 'a') / L"bin/nskkzime_broker.exe";
    auto command = broker_startup_command(broker);
    int count = 0;
    auto parsed = CommandLineToArgvW(command.c_str(), &count);
    check(parsed != nullptr, "Startup command could not be parsed");
    const bool valid = count == 2 && std::wstring_view(parsed[0]).find(L'/') == std::wstring_view::npos &&
        same_path(parsed[0], broker) && std::wstring_view(parsed[1]) == L"--replace";
    LocalFree(parsed);
    check(valid, "Startup command must preserve the executable and arguments with Windows separators");
    fs::create_directories(broker.parent_path());
    fs::copy_file(executable_path(), broker);
    STARTUPINFOW start{}; start.cb = sizeof(start);
    PROCESS_INFORMATION child{};
    win_check(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
        root.c_str(), &start, &child), "Launch serialized startup command");
    Handle process(child.hProcess), thread(child.hThread);
    check(WaitForSingleObject(process.value, 10000) == WAIT_OBJECT_0, "Startup child did not finish");
    DWORD code = 0;
    win_check(GetExitCodeProcess(process.value, &code), "Read startup child result");
    check(code == 23, "Startup command launched the wrong child or lost its arguments");
}
void arm64_release_test(const fs::path& root, const fs::path& source) {
    fails([&] { verify_x64_package(source); });
    fs::path native, x86, startup;
    Installation install(root, {
        [&](bool companion) { return companion ? x86 : native; },
        [&](const fs::path& dll, bool remove) {
            (dll.parent_path().filename() == L"x86" ? x86 : native) = remove ? fs::path{} : dll;
        },
        [&](const fs::path& broker) { startup = broker; }}, verify_arm64_package);
    const auto first = install.stage(source);
    install.transition(first.version);
    check(first.format == 9 && same_path(native, first.dll()) && same_path(x86, first.x86()) &&
        same_path(startup, first.broker()), "ARM64 release registration");
    const auto copy = root / L"update";
    fs::copy(extended_path(fs::absolute(source)), extended_path(copy), fs::copy_options::recursive);
    const auto readme = copy / L"README.md";
    replace_file(readme, read_file(readme) + "\nUpdate fixture\n");
    rehash(copy, "README.md");
    const auto second = install.stage(copy);
    install.transition(second.version);
    check(same_path(native, second.dll()) && same_path(x86, second.x86()), "ARM64 release update");
    install.transition(first.version);
    check(same_path(native, first.dll()) && same_path(startup, first.broker()), "ARM64 rollback");
    install.transition({});
    check(native.empty() && x86.empty() && startup.empty(), "ARM64 unregister");
    auto manifest = parse_json(read_file(copy / L"manifest.json"));
    manifest["channel"] = "experimental";
    replace_file(copy / L"manifest.json", manifest.dump());
    fails([&] { install.stage(copy); }, "policy");
    manifest["channel"] = "release";
    replace_file(copy / L"manifest.json", manifest.dump());
    auto dll = read_file(copy / L"bin/nskkzime_tsf.dll");
    DWORD pe = 0;
    std::memcpy(&pe, dll.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(pe));
    const auto directory = pe + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory)
        + IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG * sizeof(IMAGE_DATA_DIRECTORY);
    dll.replace(directory, sizeof(IMAGE_DATA_DIRECTORY), sizeof(IMAGE_DATA_DIRECTORY), '\0');
    replace_file(copy / L"bin/nskkzime_tsf.dll", dll);
    rehash(copy, "bin/nskkzime_tsf.dll");
    fails([&] { install.stage(copy); }, "ARM64X");
}
void long_path_test(const fs::path& root, const Backend& backend) {
    // Reproduce both a deep Scoop extraction and a long staging destination
    // without relying on the checkout location or the machine's long-path policy.
    auto apps = root / L"Scoop 日本語";
    while (apps.native().size() < MAX_PATH) apps /= std::wstring(48, L'p');
    apps /= L"apps/nskkzime";
    auto managed = root / L"programs";
    const auto staged_file = fs::path("staging-" + unique_suffix()) / L"bin/nskkzime_user_dictionary.exe";
    while ((managed / staged_file).native().size() < MAX_PATH) managed /= L"directory";
    fs::create_directories(managed);
    Installation install(managed, backend, verify_x64_package);
    for (const auto* version : {"0.4.0", "0.5.0"}) {
        const auto package = fixture(apps / version / L"package", 8, version);
        const auto staged = install.stage(package.directory);
        check(staged.version == package.version, "Long path changed the staged package");
        install.transition(staged.version);
        check(backend.read_registration(false) == staged.dll() && backend.read_registration(true) == staged.x86(),
            "Long path changed the registered DLL paths");
        write_new(package.directory / L"bin/extra", "unexpected");
        fails([&] { install.stage(package.directory); }, "Unexpected package file");
    }
    install.transition({});
}
void retention_test(const fs::path& root) {
    fs::create_directory(root);
    fs::path native, x86, startup;
    bool fail_registration = false;
    Installation install(root, {
        [&](bool companion) { return companion ? x86 : native; },
        [&](const fs::path& dll, bool remove) {
            if (!remove && std::exchange(fail_registration, false)) throw std::runtime_error("injected registration failure");
            (dll.parent_path().filename() == L"x86" ? x86 : native) = remove ? fs::path{} : dll;
        },
        [&](const fs::path& broker) { startup = broker; }}, verify_x64_package);

    auto source = [&](char id, int format = 8) {
        return fixture(root / std::string(1, id), format, std::string(1, id)).directory;
    };
    const auto legacy = source('A', 2);
    auto manifest = parse_json(read_file(legacy / L"manifest.json"));
    manifest.erase("binary_build_metadata");
    replace_file(legacy / L"manifest.json", manifest.dump());
    wchar_t system[MAX_PATH]{};
    win_check(GetSystemDirectoryW(system, MAX_PATH) != 0, "Find system directory");
    fs::copy_file(fs::path(system) / L"version.dll", legacy / L"bin/nskkzime_tsf.dll", fs::copy_options::overwrite_existing);
    rehash(legacy, "bin/nskkzime_tsf.dll");
    const auto a = install.stage(legacy), b = install.stage(source('B')), c = install.stage(source('C')), d = install.stage(source('D'));
    uint64_t ticks = 116444736000000000ull;
    for (const auto* version : {&a, &b, &c, &d}) {
        const FILETIME created{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
        ticks += 10000000;
        Handle directory(CreateFileW(version->directory.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        win_check(directory.value != INVALID_HANDLE_VALUE && SetFileTime(directory.value, &created, nullptr, nullptr), "Set legacy directory age");
    }
    install.transition(d.version); // A machine updated by setup before it recorded any history.
    std::vector<std::string> warnings;
    auto warn = [&](const std::string& message) { warnings.push_back(message); };
    auto run_install = [&](const fs::path& path) {
        auto previous = install.remember_current();
        const auto target = install.stage(path);
        install.transition(target.version);
        install.prune_versions(previous, warn);
        return target;
    };
    const auto verify_available = [&](std::initializer_list<std::string> expected) {
        check(install.status().at("AvailableVersions") == Json(expected), "Unexpected available version order");
    };
    const auto new_source = source('E');
    using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;
    Module loaded(LoadLibraryExW(a.dll().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES), FreeLibrary);
    win_check(loaded != nullptr, "Map an old DLL before cleanup");
    const auto e = run_install(new_source);
    check(warnings.size() == 1 && warnings.front().find(a.version) != std::string::npos, "A loaded DLL must defer removal of the entire bundle");
    check(install.installed(a.version).version == a.version, "Deferral changed the old bundle");
    check(install.status().at("PendingRemoval").empty(), "Deferral should leave rollback available");
    verify_available({e.version, d.version, c.version, b.version, a.version});
    loaded.reset();
    warnings.clear();
    run_install(new_source);
    check(warnings.empty() && !fs::exists(a.directory), "Reinstall did not retry removal or consumed a retention slot");
    verify_available({e.version, d.version, c.version, b.version});

    install.remember_current();
    install.transition(c.version);
    verify_available({c.version, e.version, d.version, b.version});
    const auto next_source = source('F');
    fail_registration = true;
    fails([&] { run_install(next_source); }, "previous registration restored");
    check(fs::exists(b.directory) && same_path(native, c.dll()), "Failed install pruned or changed the active bundle");
    const auto f = run_install(next_source);
    verify_available({f.version, c.version, e.version, d.version});
    check(!fs::exists(b.directory) && same_path(startup, f.broker()), "Install after rollback kept the wrong set");

    auto mark_partial = [&](const Bundle& partial) {
        const auto marker = root / L"pruning" / wide(partial.version);
        fs::create_directories(marker.parent_path());
        write_new(marker, R"({"format_version":1,"package_format":8})");
        fs::remove(partial.dll());
        return marker;
    };
    const auto g_source = source('G');
    const auto g = install.stage(g_source);
    const auto g_marker = mark_partial(g);
    verify_available({f.version, c.version, e.version, d.version});
    check(install.status().at("PendingRemoval") == Json::array({g.version}), "Partial bundle must be reported as pending removal");
    fails([&] { install.transition(g.version); }, "removal is pending");
    const auto h = install.stage(source('H'));
    const auto h_marker = mark_partial(h);
    write_new(root / L"transaction.json", Json{{"format_version", 2}, {"previous", f.version}, {"target", e.version}}.dump());
    fails([&] { install.prune_versions(f.version, warn); }, "Pending transaction");
    check(fs::exists(h.directory), "Pruned while a transaction was pending");
    install.recover();
    check(fs::exists(h.directory), "Recovery pruned versions");
    run_install(g_source);
    check(!fs::exists(g_marker) && !fs::exists(h_marker) && !fs::exists(h.directory), "Interrupted removal was not retried");
    verify_available({g.version, f.version, c.version, e.version});
    check(warnings.empty(), "Clean retries unexpectedly warned");
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring(argv[1]) == L"--process-child") return 23;
    if (argc == 2 && std::wstring(argv[1]) == L"--replace") return 23;
    // All filesystem changes stay in this uniquely named CTest working directory.
    const auto root = fs::absolute(fs::path("setup-" + unique_suffix().substr(0, 32)));
    try {
        check(fs::create_directory(root), "Test directory already exists");
        if (argc == 3 && std::wstring_view(argv[1]) == L"--arm64-package") {
            arm64_release_test(root, argv[2]);
            no_reparse(root); fs::remove_all(extended_path(root));
            std::cout << "PASS ARM64 release, update, rollback, unregister and invalid package rejection\n";
            return 0;
        }
        startup_command_test(root);
        for (const bool x86_view : {false, true}) {
            const auto registrar = registrar_path(x86_view);
            check(registrar.is_absolute(), ("Non-absolute registrar: " + utf8(registrar.native())).c_str());
            check(fs::is_regular_file(registrar), "Windows registrar was not found");
        }
        check(run_process(executable_path(), {L"--process-child"}) == 23, "Native child exit code was lost");
        check(appended_log("old error\n", "old error\nnew error\n") == "new error\n", "Elevated failure details were lost");
        check(appended_log("old error\n", "old error\n").empty(), "Stale failure must not be reported again");
        check(appended_log("old error\n", "replaced log\n").empty(), "Replaced log must not be treated as appended records");
        check(appended_log({}, std::string(32768, 'x')).size() < 16500, "Failure output must be bounded");
        const auto source = root / L"package 日本語 space";
        auto a = fixture(source, 8, "A");
        fails([&] { verify_arm64_package(source); });
        const auto legacy = fixture(root / L"legacy", 5, "legacy");
        const auto old_release = fixture(root / L"legacy6", 6, "release");
        const auto oldest = fixture(root / L"legacy2", 2, "oldest");
        check(a.format == 8 && legacy.format == 5, "Formats 5 and 8 must verify");
        check(a.version == sha256(read_file(source / L"manifest.json")), "Manifest identity must use original bytes");
        fails([] { (void)parse_json("{\"x\":1,\"X\":2}"); }, "Duplicate");
        fails([] { (void)parse_json("{\"x\":1,\"x\":2}"); }, "Duplicate");
        fails([] { (void)parse_json(std::string("{\"x\":\"") + '\xff' + "\"}"); });
        const auto manifest_bytes = read_file(source / L"manifest.json");
        auto manifest = parse_json(manifest_bytes); manifest["format_version"] = 8.0;
        replace_file(source / L"manifest.json", manifest.dump()); fails([&] { verify_x64_package(source); });
        replace_file(source / L"manifest.json", manifest_bytes);
        manifest = parse_json(manifest_bytes); manifest["binary_build_metadata"]["format_version"] = 1.0;
        replace_file(source / L"manifest.json", manifest.dump()); fails([&] { verify_x64_package(source); }, "metadata mismatch");
        replace_file(source / L"manifest.json", manifest_bytes);
        write_new(source / L"extra", "x"); fails([&] { verify_x64_package(source); }, "Unexpected"); fs::remove(source / L"extra");
        replace_file(source / L"README.md", "tampered"); fails([&] { verify_x64_package(source); }, "mismatch");
        replace_file(source / L"README.md", "A");
        const auto original_image = read_file(source / L"bin/nskkzime_setup.exe");
        auto bad_image = original_image; bad_image[68] = char(0x4c); bad_image[69] = 1;
        replace_file(source / L"bin/nskkzime_setup.exe", bad_image); rehash(source, "bin/nskkzime_setup.exe");
        fails([&] { verify_x64_package(source); }, "architecture");
        replace_file(source / L"bin/nskkzime_setup.exe", original_image); replace_file(source / L"manifest.json", manifest_bytes);
        bad_image = original_image; bad_image[348] = '\xff'; bad_image[349] = '\xff'; bad_image[350] = '\xff'; bad_image[351] = '\x7f';
        replace_file(source / L"bin/nskkzime_setup.exe", bad_image); rehash(source, "bin/nskkzime_setup.exe");
        fails([&] { verify_x64_package(source); }, "metadata section");
        replace_file(source / L"bin/nskkzime_setup.exe", original_image); replace_file(source / L"manifest.json", manifest_bytes);
        fails([&] { protected_path(root); }); // A user's writable directory is never a production root.
        const std::vector<std::wstring> arguments{L"", L"日本語 space", L"C:\\space dir\\", L"quote\"slash\\", L"--action"};
        auto command = quote(L"setup.exe");
        for (const auto& argument : arguments) command += L" " + quote(argument);
        int count = 0; auto parsed = CommandLineToArgvW(command.c_str(), &count);
        check(parsed && count == static_cast<int>(arguments.size() + 1), "Argument count");
        for (size_t i = 0; i < arguments.size(); ++i) check(arguments[i] == parsed[i + 1], "Quoted argument lost");
        LocalFree(parsed);
        const auto managed_root = root / L"managed"; fs::create_directory(managed_root);
        fs::path native, x86, startup;
        std::string failure;
        int failures_left = 0, calls = 0;
        auto fault = [&](const std::string& operation) { if (failure == operation && failures_left > 0) { --failures_left; throw std::runtime_error("injected " + operation); } };
        Backend backend{
            [&](bool companion) { return companion ? x86 : native; },
            [&](const fs::path& dll, bool remove) {
                ++calls; const bool companion = dll.parent_path().filename() == L"x86";
                fault(std::string(remove ? "remove-" : "add-") + (companion ? "x86" : "native"));
                (companion ? x86 : native) = remove ? fs::path{} : dll;
            },
            [&](const fs::path& broker) { fault("startup"); startup = broker; }};
        Installation install(managed_root, backend, verify_x64_package);
        a = install.stage(source);
        install.transition(a.version);
        check(same_path(native, a.dll()) && same_path(x86, a.x86()) && same_path(startup, a.broker()), "Initial installation");
        auto b = install.stage(legacy.directory);
        for (const auto& operation : {"remove-x86", "remove-native", "add-native", "add-x86", "startup"}) {
            failure = operation; failures_left = 1;
            fails([&] { install.transition(b.version); }, "restored");
            check(same_path(native, a.dll()) && same_path(x86, a.x86()) && same_path(startup, a.broker()) && install.journal().is_null(), "Failure must restore both views and startup");
        }
        failure.clear(); install.transition(b.version); install.transition(a.version);
        failure = "add-native"; failures_left = 2;
        fails([&] { install.transition(b.version); }, "journal retained");
        check(!install.journal().is_null(), "Failed recovery must retain journal");
        failure.clear(); install.recover();
        check(same_path(native, a.dll()) && same_path(x86, a.x86()) && install.journal().is_null(), "Recovery after restart");
        // A transaction written by the PowerShell installer remains readable.
        Json pending{{"format_version", 2}, {"previous", a.version}, {"target", b.version}};
        write_new(managed_root / L"transaction.json", pending.dump());
        native = b.dll(); x86 = b.x86();
        fails([&] { install.transition(a.version); }, "Pending"); install.recover();
        check(same_path(native, a.dll()) && install.journal().is_null(), "Legacy journal recovery");
        const auto calls_before = calls;
        native = root / L"unmanaged.dll";
        fails([&] { install.transition(b.version); }, "Unmanaged"); check(calls == calls_before, "Unmanaged registration mutated"); native = a.dll();
        replace_file(a.directory / L"README.md", "corrupt");
        fails([&] { install.transition(b.version); }, "mismatch"); check(calls == calls_before, "Corrupt old version mutated registry");
        replace_file(a.directory / L"README.md", "A");
        install.transition({}); check(native.empty() && x86.empty() && startup.empty() && fs::exists(a.dll()), "Unregister must retain files");
        install.transition({}); install.recover();
        const auto release = install.stage(old_release.directory);
        install.transition(release.version); install.transition(a.version);
        const auto first = install.stage(oldest.directory);
        install.transition(first.version);
        check(x86.empty() && startup.empty(), "Legacy package without companion or broker");
        pending = {{"format_version", 1}, {"previous", nullptr}, {"target", first.version}};
        write_new(managed_root / L"transaction.json", pending.dump()); install.recover();
        check(native.empty() && install.journal().is_null(), "Version-1 journal compatibility");
        const auto before_reject = calls;
        write_new(managed_root / L"transaction.json", "{\"format_version\":2,\"previous\":\"../escape\",\"target\":null}");
        fails([&] { install.recover(); }, "Invalid journal"); check(calls == before_reject, "Malformed journal changed registration");
        fs::remove(managed_root / L"transaction.json");
        check(!install.status().at("AvailableVersions").empty(), "Status must retain available versions");
        long_path_test(root, backend);
        retention_test(root / L"retention");
        std::cout << "PASS native package validation, long paths, legacy migration, both ABI transitions, failure rollback, journal recovery, version retention, quoting and ACL rejection\n";
        no_reparse(root); fs::remove_all(extended_path(root)); return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << " (fixtures retained at " << utf8(root.native()) << ")\n"; return 1; }
}

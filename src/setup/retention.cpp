#include "installation.h"
#include <algorithm>
#include <memory>
#include <set>

namespace nskkzime::setup {
namespace {
constexpr size_t versions_to_keep = 4;
constexpr size_t history_size_limit = 1024 * 1024;

void write_record(const fs::path& path, const Json& record) {
    no_reparse(path);
    const auto temporary = path.parent_path() / wide(".tmp-" + unique_suffix());
    write_new(temporary, record.dump() + "\n");
    win_check(MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
        "Commit " + utf8(path.filename().native()));
}

int removal_format(const fs::path& marker) {
    const auto record = parse_json(read_file(marker, 1024));
    require(record.at("format_version").is_number_integer() && record.at("format_version") == 1 &&
        record.at("package_format").is_number_integer(), "Invalid version removal record");
    return record.at("package_format").get<int>();
}

std::vector<std::string> removal_records(const fs::path& directory) {
    std::vector<std::string> records;
    no_reparse(directory);
    if (fs::exists(directory)) for (const auto& item : fs::directory_iterator(directory)) {
        const auto id = utf8(item.path().filename().native());
        if (version_id(id)) records.push_back(id);
    }
    std::sort(records.begin(), records.end());
    return records;
}

void prepend_version(std::vector<std::string>& versions, const std::string& version) {
    if (version.empty()) return;
    std::erase(versions, version);
    versions.insert(versions.begin(), version);
}
}

std::optional<std::vector<std::string>> Installation::history() const {
    const auto path = root_ / L"version-history.json";
    no_reparse(path);
    if (!fs::exists(path)) return std::nullopt;
    const auto record = parse_json(read_file(path, history_size_limit));
    require(record.at("format_version").is_number_integer() && record.at("format_version") == 1 &&
        record.at("versions").is_array(), "Invalid version history");
    const auto versions = record.at("versions").get<std::vector<std::string>>();
    std::set<std::string> unique;
    for (const auto& id : versions)
        require(version_id(id) && unique.insert(id).second, "Invalid or duplicate version in history");
    return versions;
}

std::vector<std::string> Installation::stored_versions() const {
    const auto versions = root_ / L"versions";
    no_reparse(versions);
    std::vector<std::pair<uint64_t, std::string>> dated;
    if (fs::exists(versions)) for (const auto& item : fs::directory_iterator(versions)) {
        auto id = utf8(item.path().filename().native());
        if (!version_id(id)) continue;
        no_reparse(item.path());
        if (!item.is_directory()) continue;
        WIN32_FILE_ATTRIBUTE_DATA attributes{};
        win_check(GetFileAttributesExW(item.path().c_str(), GetFileExInfoStandard, &attributes), "Read version directory creation time");
        const auto& created = attributes.ftCreationTime;
        dated.emplace_back((static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime, std::move(id));
    }
    std::sort(dated.rbegin(), dated.rend());
    std::vector<std::string> result;
    for (auto& [created, id] : dated) result.push_back(std::move(id));
    return result;
}

bool Installation::removal_pending(const std::string& version) const {
    require(version_id(version), "Version must be a lowercase SHA-256 ID");
    const auto marker = root_ / L"pruning" / wide(version);
    no_reparse(marker);
    return fs::exists(marker);
}

Json Installation::status() const {
    no_reparse(root_);
    const auto dll = backend_.read_registration(false), x86 = backend_.read_registration(true);
    std::string current;
    try { current = managed(dll); } catch (const std::exception&) { /* Status still reports unmanaged paths. */ }
    Json result{{"Root", utf8(root_.native())}, {"RegisteredDll", utf8(dll.native())}, {"RegisteredX86Dll", utf8(x86.native())},
        {"ManagedVersion", current}, {"Pending", journal()}, {"PendingRemoval", removal_records(root_ / L"pruning")}};
    const auto stored = stored_versions();
    std::vector<std::string> ordered;
    try { ordered = history().value_or(std::vector<std::string>{}); }
    catch (const std::exception& error) { result["HistoryError"] = error.what(); }
    prepend_version(ordered, current);
    ordered.insert(ordered.end(), stored.begin(), stored.end());
    std::set<std::string> remaining(stored.begin(), stored.end());
    auto available = Json::array();
    for (const auto& id : ordered) if (remaining.erase(id) && !removal_pending(id)) {
        try { (void)installed(id); available.push_back(id); }
        catch (const std::exception&) { /* A missing, busy or invalid bundle is not a verified rollback candidate. */ }
    }
    result["AvailableVersions"] = std::move(available);
    return result;
}

std::string Installation::remember_current() {
    require(journal().is_null(), "Pending transaction; run Recover first");
    const auto current = registered_version();
    auto saved = history();
    auto versions = saved ? *saved : stored_versions();
    std::erase_if(versions, [&](const std::string& id) {
        if (removal_pending(id) || !fs::is_directory(root_ / L"versions" / wide(id))) return true;
        if (saved) return false;
        try { (void)installed(id); return false; }
        catch (const std::exception&) { return true; }
    });
    prepend_version(versions, current);
    // The registry itself provides the newest successful activation. Persist its predecessor
    // before changing it, so a failed or interrupted transaction never promotes its target.
    if (!saved || *saved != versions)
        write_record(root_ / L"version-history.json", {{"format_version", 1}, {"versions", versions}});
    return current;
}

void Installation::remove_version(const std::string& version, int format) {
    require(version_id(version), "Invalid version removal ID");
    const auto marker = root_ / L"pruning" / wide(version);
    const auto directory = root_ / L"versions" / wide(version);
    no_reparse(directory);
    const bool pending = removal_pending(version);
    if (pending) require(removal_format(marker) == format, "Version removal record has a different package format");
    if (!fs::exists(directory)) {
        if (pending) fs::remove(marker);
        return;
    }

    const auto names = package_names(format);
    std::set<fs::path> files;
    for (const auto& name : names) files.insert(fs::path(wide(name)).make_preferred());
    files.insert(L"manifest.json");
    std::vector<fs::path> directories{directory};
    {
        std::vector<std::unique_ptr<Handle>> guards;
        for (const auto& item : fs::recursive_directory_iterator(directory)) {
            no_reparse(item.path());
            const auto relative = item.path().lexically_relative(directory);
            if (item.is_directory()) {
                require(package_directory(utf8(relative.generic_wstring())), "Unexpected directory during version removal");
                directories.push_back(item.path());
                continue;
            }
            require(item.is_regular_file() && files.contains(relative), "Unexpected file during version removal");
            // Opening for write detects mapped images; exclusive read/write sharing prevents
            // another process from loading any bundle file while deletion is being prepared.
            auto file = std::make_unique<Handle>(CreateFileW(item.path().c_str(), FILE_WRITE_DATA | DELETE,
                FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            win_check(file->value != INVALID_HANDLE_VALUE, "Cannot lock " + utf8(relative.native()) + " for removal");
            guards.push_back(std::move(file));
        }
        if (!pending) {
            fs::create_directory(marker.parent_path());
            write_record(marker, {{"format_version", 1}, {"package_format", format}});
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        for (const auto& file : guards)
            win_check(SetFileInformationByHandle(file->value, FileDispositionInfo, &disposition, sizeof(disposition)), "Mark file for removal");
    }
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) fs::remove(*it);
    fs::remove(marker);
}

void Installation::prune_versions(const std::string& previous, const std::function<void(const std::string&)>& warn) {
    require(journal().is_null(), "Pending transaction; run Recover first");
    const auto current = registered_version();
    require(!current.empty(), "No registered version after installation");
    const auto saved = history();
    require(saved.has_value(), "Missing version history");
    std::set<std::string> keep{current};
    if (!previous.empty()) keep.insert(previous);
    std::set<std::string> unavailable;
    for (const auto& id : *saved) {
        if (keep.size() == versions_to_keep) break;
        if (keep.contains(id) || removal_pending(id)) continue;
        try { (void)installed(id); keep.insert(id); }
        catch (const std::exception& error) {
            unavailable.insert(id);
            warn("version=" + id + " " + error.what());
        }
    }

    const auto records = removal_records(root_ / L"pruning");
    for (const auto& id : records) if (!keep.contains(id)) {
        try { remove_version(id, removal_format(root_ / L"pruning" / wide(id))); }
        catch (const std::exception& error) { warn("version=" + id + " " + error.what()); }
    }
    for (const auto& id : stored_versions()) if (!keep.contains(id) && !unavailable.contains(id) && !removal_pending(id)) {
        try { remove_version(id, installed(id).format); }
        catch (const std::exception& error) { warn("version=" + id + " " + error.what()); }
    }
}
}

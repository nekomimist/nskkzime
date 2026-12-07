#include "learning_ipc.h"
#include "learning_client.h"
#include "local_storage.h"
#include <algorithm>
#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace nskkzime;
using namespace nskkzime::windows;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class F> void rejects(F f) { bool failed = false; try { f(); } catch (...) { failed = true; } check(failed, "invalid data accepted"); }
template<class F> void until(F f) {
    const auto deadline = GetTickCount64() + 8000;
    do { if (f()) return; Sleep(20); } while (GetTickCount64() < deadline);
    throw std::runtime_error("background operation did not complete");
}
LearningRequest update(std::string client = std::string(32, 'a'), std::uint64_t seq = 1, std::u32string text = U"感じ") {
    return {std::move(client), seq, {{U"かんじ"}, {}, {"candidate", std::move(text), U"注釈"}}};
}
struct Files {
    std::filesystem::path root = std::filesystem::current_path() / ("learning-test-" + learning_client_id());
    Files() { std::filesystem::create_directory(root); }
    ~Files() {
        // Only these known test artifacts; no recursive deletion.
        for (const auto name : {L"user.nskkdb", L"user.nskkdb.lock", L"broken.nskkdb", L"broken.nskkdb.lock", L"forget.nskkdb", L"forget.nskkdb.lock", L"queued.nskkdb", L"queued.nskkdb.lock", L"full.nskkdb", L"full.nskkdb.lock", L"notify.nskkdb", L"notify.nskkdb.lock", L"numeric.nskkdb", L"numeric.nskkdb.lock", L"held.nskkdb", L"held.nskkdb.lock", L"rerank.nskkdb", L"rerank.nskkdb.lock", L"blocker"}) {
            std::error_code ignored; std::filesystem::remove(root / name, ignored);
        }
        std::error_code ignored; std::filesystem::remove(root, ignored);
    }
};
struct Child {
    NativeHandle process;
    ~Child() { if (process.valid() && WaitForSingleObject(process.get(), 2000) == WAIT_TIMEOUT) { TerminateProcess(process.get(), 99); WaitForSingleObject(process.get(), 2000); } }
};
NativeHandle client_process(const std::filesystem::path& exe, const std::filesystem::path& file, wchar_t id) {
    auto command = L"\"" + exe.native() + L"\" --client \"" + file.native() + L"\" " + id;
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    check(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0, "cannot start test client");
    CloseHandle(pi.hThread); return NativeHandle(pi.hProcess);
}
// Opens the file without delete sharing, so an atomic replacement fails.
NativeHandle block_saves(const std::filesystem::path& file) {
    NativeHandle handle(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    check(handle.valid(), "cannot block saves"); return handle;
}
// What a writer of an earlier build holds for its whole lifetime.
NativeHandle hold_writer_lock(const std::filesystem::path& file) {
    NativeHandle handle(CreateFileW((file.native() + L".lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    check(handle.valid(), "cannot hold writer lock"); return handle;
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && std::wstring_view(argv[1]) == L"--client") {
        try {
            for (std::uint64_t i = 1; i <= 12; ++i)
                commit_learning(argv[2], update(std::string(32, static_cast<char>(argv[3][0])), i, U"候補" + ascii(std::to_string(i))), 5000);
            return 0;
        } catch (...) { return 1; }
    }
    if (argc != 1) return 2;
    Files files; const auto file = files.root / L"user.nskkdb";
    const std::vector<std::pair<const char*, std::function<void()>>> cases = {
        {"broker/return-only-requested-scopes-and-boost", [] {
            UserDictionary source;
            const std::string client(32, 'a');
            const LookupKey key{U"12か", 'k'}, numeric{U"#か", 'k'}, other{U"べつ"};
            const auto event = [](const LookupKey& reading, std::u32string suffix, std::u32string word) {
                return LearningEvent{reading, std::move(suffix), {"", std::move(word)}};
            };
            source.apply(ImportRequest{client, 1, {
                event(key, U"く", U"確定"), event(key, {}, U"共通"), event(key, U"け", U"別送り"),
                event(numeric, U"く", U"#0"), event(other, {}, U"別アプリ")
            }});
            auto ranked = event(key, U"く", U"確定"); ranked.rerank_gap = 2.0;
            source.apply({client, 2, ranked, DictionaryAction::Rerank});
            const LookupKey keys[]{key, numeric};
            const auto request = learning_lookup_request(keys, U"く");
            const auto bytes = learning_lookup_response(source, request);
            const auto view = UserDictionary::parse(bytes);
            const auto numeric_words = view.lookup(numeric, U"く");
            check(view.entries().size() == 3 && view.lookup(key, U"く").size() == 2 &&
                  numeric_words.size() == 1 && numeric_words.front().text == U"#0" && view.lookup(other).empty() &&
                  view.lookup_scope(key, U"け").empty(), "query returned the wrong scopes");
            check(view.rerank_boost(key) && view.rerank_boost(key)->gap == 2.0 && view.revision() == 0 &&
                  bytes.find(client) == std::string::npos && bytes.find(utf8(U"別アプリ")) == std::string::npos,
                  "query contained unrelated dictionary data or writer metadata");
            const LookupKey unrelated[]{key, other};
            rejects([&] { learning_lookup_request(unrelated, {}); });
            rejects([&] { learning_lookup_response(source, request + "x"); });
            rejects([&] { learning_lookup_response(source, std::string_view(request).substr(0, request.size() - 1)); });
        }},
        {"broker/learning-read-permission-is-edit-local", [] {
            check(!ScopedLearningRead::allowed(), "remote lookup allowed outside an edit");
            {
                ScopedLearningRead outer([] { return !ScopedLearningRead::allowed(); });
                check(ScopedLearningRead::allowed(), "guard was inherited by its own callback");
                { ScopedLearningRead nested([] { return false; }); check(!ScopedLearningRead::allowed(), "inner denial ignored"); }
                check(ScopedLearningRead::allowed(), "outer guard was lost");
            }
            check(!ScopedLearningRead::allowed(), "remote lookup allowed after edit");
        }},
        {"client/rerank-pending-overlay-sync-restart-and-boost-only-clear", [&] {
            const auto isolated = files.root / L"rerank.nskkdb";
            auto first = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            auto second = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            auto event = update().event; event.rerank_gap = 4.0;
            {
                const auto held = hold_writer_lock(isolated);
                first->learn(event);
                check(first->rerank_boost(event.key)->gap == 4.0 && first->lookup(event.key)[0].text == event.candidate.text, "pending boost or dictionary order invisible");
                auto clear = event; clear.rerank_gap = 0.0; clear.candidate.text = U"未学習";
                first->learn_rerank(clear);
                check(!first->rerank_boost(event.key) && first->lookup(event.key)[0].text == event.candidate.text, "pending boost-only clear changed vocabulary");
                first->learn(event);
            }
            until([&] { const auto boost = second->rerank_boost(event.key); return boost && boost->gap == 4.0; });
            until([&] { return !first->registration_pending(event); });
            auto restarted = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            until([&] { const auto boost = restarted->rerank_boost(event.key); return boost && boost->gap == 4.0; });
            check(user_dictionary_revision(isolated) == read_user_dictionary(isolated).revision(), "NKUD3 revision read failed");
            auto cleared = event; cleared.rerank_gap = 0.0; first->learn_rerank(cleared);
            until([&] { return !second->rerank_boost(event.key) && !restarted->rerank_boost(event.key); });
        }},
        {"client/numeric-template-pending-persisted-restarted-and-deleted", [&] {
            const auto isolated = files.root / L"numeric.nskkdb";
            const auto base = SkkDictionary::parse(U"# /#1/#3/#2/\n99 /固定/\n");
            const auto type = [](Engine& engine, std::string_view text) {
                for (const auto ch : text) engine.handle({KeyCode::Character, ch});
            };
            auto client = std::make_shared<LearningDictionary>(base, isolated);
            Engine engine(client); type(engine, "/98"); engine.handle({KeyCode::Space});
            const auto result = engine.handle({KeyCode::SelectCandidate, 0, 2});
            check(result.committed == U"九八" && result.learning->key == LookupKey{U"#"}, "numeric selection did not produce a template");
            client->learn(*result.learning);
            engine.remember_registration(*result.learning); // Exercise a pending template in the local overlay too.
            type(engine, "/99"); engine.handle({KeyCode::Space});
            check(engine.candidates()[0].text == U"九九", "pending template lost to base exact entry");
            engine.handle({KeyCode::Cancel}); engine.handle({KeyCode::Cancel});
            until([&] { return !client->registration_pending(*result.learning); });
            check(read_user_dictionary(isolated).lookup({U"#"})[0].text == U"#2", "numeric template was not saved raw");
            auto restarted = std::make_shared<LearningDictionary>(base, isolated);
            until([&] { return restarted->lookup({U"#"})[0].text == U"#2"; });
            Engine next(restarted); type(next, "/99"); next.handle({KeyCode::Space});
            check(next.candidates()[0].text == U"九九", "restarted learning lost to exact base entry");
            type(next, "Xyes"); const auto removed = next.handle({KeyCode::Enter});
            check(removed.forgetting && removed.forgetting->key == LookupKey{U"#"} && removed.forgetting->candidate.text == U"#2",
                "numeric deletion used display text");
            check(restarted->forget(*removed.forgetting), "numeric delete queue rejected");
            next.handle({KeyCode::Space}); check(next.candidates()[0].text == U"固定", "pending delete retained learned priority");
            until([&] { return read_user_dictionary(isolated).lookup({U"#"}).empty(); });
            type(engine, "/99"); engine.handle({KeyCode::Space});
            until([&] { return client->lookup({U"#"})[0].text == U"#1"; });
            engine.handle({KeyCode::Cancel}); engine.handle({KeyCode::Cancel});
            type(engine, "/99"); engine.handle({KeyCode::Space});
            check(engine.candidates()[0].text == U"固定", "delivered cache resurrected a deleted numeric template");
        }},
        {"codec/roundtrip-special-characters-and-corruption", [] {
            auto request = update(); request.event.candidate.text = U"(a/b);\\\"𠮷";
            auto decoded = decode_learning(encode_learning(request)); check(decoded.event.candidate.text == request.event.candidate.text, "special characters changed");
            UserDictionary data; data.apply(request); const auto bytes = data.serialize();
            check(UserDictionary::parse(bytes).lookup({U"かんじ"})[0].text == request.event.candidate.text, "snapshot text changed");
            for (std::size_t i = 0; i < bytes.size(); ++i) { auto broken = bytes; broken[i] ^= 1; rejects([&] { UserDictionary::parse(broken); }); }
            rejects([&] { UserDictionary::parse(bytes.substr(0, bytes.size() - 1)); });
            rejects([&] { decode_learning(encode_learning(request) + "garbage"); });
        }},
        {"store/priority-okuri-and-durable-deduplication", [] {
            UserDictionary data; const auto a = update(); check(data.apply(a), "first event rejected");
            auto b = update(std::string(32, 'b'), 1, U"漢字"); data.apply(b);
            data = UserDictionary::parse(data.serialize()); check(!data.apply(a) && data.revision() == 2, "old retry applied twice");
            check(data.lookup({U"かんじ"})[0].text == U"漢字", "retry reordered newer candidate");
            auto okuri = update(std::string(32, 'a'), 2, U"描"); okuri.event.key = {U"か", 'k'}; okuri.event.okuri = U"く"; data.apply(okuri);
            check(data.lookup({U"か", 'k'}, U"く")[0].text == U"描" && data.lookup({U"か", 'k'}, U"け").empty(), "okuri preference leaked");
        }},
        {"store/retire-old-client-ids", [] {
            // Every process lifetime has a new ID; the store must not fill up and refuse learning.
            UserDictionary data; std::string latest;
            for (unsigned i = 0; i < 2000; ++i) {
                latest = std::to_string(i); latest.insert(0, 32 - latest.size(), '0');
                check(data.apply(update(latest, 1, U"候補" + ascii(std::to_string(i % 7)))), "new client rejected");
            }
            const auto bytes = data.serialize();
            check(data.revision() == 2000 && bytes.size() < 60000, "client IDs were not retired");
            auto parsed = UserDictionary::parse(bytes);
            check(!parsed.apply(update(latest, 1)) && parsed.revision() == 2000, "recent retry applied twice");
        }},
        {"store/reject-invalid-and-forbidden-learning", [] {
            for (int mode = 0; mode < 5; ++mode) {
                auto request = update();
                if (mode == 0) request.event.candidate.learning = LearningPolicy::DoNotLearn;
                if (mode == 1) request.event.candidate.source = CandidateSource::GeneratedLong;
                if (mode == 2) request.event.candidate.text = U"bad\ntext";
                if (mode == 3) request.client = "invalid";
                if (mode == 4) request.event.key.reading.assign(1025, U'あ');
                rejects([&] { encode_learning(request); });
            }
        }},
        {"commit/serialize-multiple-processes-and-deduplicate", [&] {
            const auto request = update(); check(commit_learning(file, request).revision() == 1, "first update failed");
            wchar_t exe[32768]{}; GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
            Child first{client_process(exe, file, L'b')}, second{client_process(exe, file, L'c')};
            for (const auto handle : {first.process.get(), second.process.get()}) {
                check(WaitForSingleObject(handle, 10000) == WAIT_OBJECT_0, "concurrent client hung");
                DWORD exit = 1; GetExitCodeProcess(handle, &exit); check(exit == 0, "concurrent client failed");
            }
            check(read_user_dictionary(file).revision() == 25, "concurrent updates were lost");
            check(commit_learning(file, request).revision() == 25 && read_user_dictionary(file).revision() == 25, "retry applied twice");
        }},
        {"commit/save-failure-preserves-disk", [&] {
            const auto revision = read_user_dictionary(file).revision(); const auto request = update(std::string(32, 'd'), 1, U"失敗テスト");
            {
                const auto blocked = block_saves(file);
                rejects([&] { commit_learning(file, request); });
                check(read_user_dictionary(file).revision() == revision, "failed save changed the file");
            }
            check(commit_learning(file, request).revision() == revision + 1, "retry after save failure failed");
        }},
        {"commit/waits-for-an-earlier-builds-writer", [&] {
            const auto isolated = files.root / L"held.nskkdb";
            auto client = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            const auto event = update(std::string(32, 'e'), 1, U"待機").event;
            {
                const auto held = hold_writer_lock(isolated);
                rejects([&] { commit_learning(isolated, update(), 200); });
                client->learn(event); Sleep(500);
                check(client->registration_pending(event) && client->lookup({U"かんじ"})[0].text == U"待機", "held lock lost a pending update");
                check(!std::filesystem::exists(isolated), "a writer ignored the held lock");
            }
            until([&] { return !client->registration_pending(event); });
            check(read_user_dictionary(isolated).lookup({U"かんじ"})[0].text == U"待機", "update was not saved after the lock was released");
            std::jthread release;
            {
                auto held = std::make_shared<NativeHandle>(hold_writer_lock(isolated));
                release = std::jthread([held]() mutable { Sleep(300); held.reset(); });
            }
            check(commit_learning(isolated, update(std::string(32, 'f'), 1, U"後続"), 3000).lookup({U"かんじ"})[0].text == U"後続", "writer did not wait for the lock");
        }},
        {"client/async-update-cross-client-snapshot-and-selection-stability", [&] {
            auto first = std::make_shared<LearningDictionary>(demo_dictionary(), file);
            auto second = std::make_shared<LearningDictionary>(demo_dictionary(), file);
            Engine active(first); for (const auto ch : std::string("Kanji")) active.handle({KeyCode::Character, ch}); active.handle({KeyCode::Space});
            const auto displayed = active.candidates();
            const auto start = GetTickCount64(); first->learn(update(std::string(32, 'e'), 1, U"感じ").event);
            check(GetTickCount64() - start < 500, "queue waited for disk");
            until([&] { return second->lookup({U"かんじ"})[0].text == U"感じ"; });
            check(active.candidates()[0].text == displayed[0].text, "snapshot change reordered active selection");
            check(read_user_dictionary(file).lookup({U"かんじ"})[0].text == U"感じ", "async acknowledgement was not durable");
            auto removed = update(std::string(32, 'f'), 1, U"感じ"); removed.action = DictionaryAction::Forget;
            commit_learning(file, removed);
            until([&] { return second->lookup({U"かんじ"})[0].text != U"感じ"; });
            check(active.candidates()[0].text == displayed[0].text, "deletion changed active selection");
            // Register then delete without ever looking up the saved generation.
            auto registration = update(std::string(32, 'a'), 1, U"未知語").event; registration.key = {U"みち"};
            Engine immediate(first); first->learn(registration); immediate.remember_registration(registration);
            until([&] { return !first->registration_pending(registration); });
            removed.sequence = 2; removed.event = registration;
            commit_learning(file, removed);
            until([&] { return first->lookup({U"みち"}).empty(); });
            for (const auto ch : std::string("Michi")) immediate.handle({KeyCode::Character, ch});
            immediate.handle({KeyCode::Space});
            check(immediate.registering(), "temporary cache resurrected a deleted registration");
        }},
        {"client/change-notification-with-open-reader", [&] {
            const auto isolated = files.root / L"notify.nskkdb";
            auto observer = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            commit_learning(isolated, update(std::string(32, '7'), 1, U"通知"));
            until([&] { return observer->lookup({U"かんじ"})[0].text == U"通知"; });
            {
                // An open reader (FILE_SHARE_DELETE) must not make the next save fail.
                NativeHandle reader(CreateFileW(isolated.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, 0, nullptr));
                check(reader.valid(), "cannot open reader");
                commit_learning(isolated, update(std::string(32, '7'), 2, U"再通知"));
            }
            until([&] { return observer->lookup({U"かんじ"})[0].text == U"再通知"; });
        }},
        {"commit/forget-save-failure-and-stale-retries", [&] {
            const auto isolated = files.root / L"forget.nskkdb";
            const auto initial = update(); auto removed = update(std::string(32, 'b')); removed.action = DictionaryAction::Forget;
            commit_learning(isolated, initial);
            {
                const auto blocked = block_saves(isolated);
                rejects([&] { commit_learning(isolated, removed); });
                check(read_user_dictionary(isolated).lookup({U"かんじ"}).size() == 1 && read_user_dictionary(isolated).revision() == 1, "failed delete changed the file");
            }
            check(commit_learning(isolated, removed).lookup({U"かんじ"}).empty() && read_user_dictionary(isolated).revision() == 2, "deletion not durable");
            check(commit_learning(isolated, initial).revision() == 2, "old learning retry resurrected deleted word");
            commit_learning(isolated, update(std::string(32, 'a'), 2));
            const auto saved = commit_learning(isolated, removed);
            check(saved.revision() == 3 && saved.lookup({U"かんじ"}).size() == 1, "old delete retry removed a newer registration");
        }},
        {"commit/atomic-import-save-failure-concurrent-learning-and-retry", [&] {
            auto observer=std::make_shared<LearningDictionary>(demo_dictionary(),file);
            ImportRequest batch{std::string(32,'1'),1,{}};
            for(unsigned i=0;i<200;++i) batch.entries.push_back({{U"とりこみ"+ascii(std::to_string(i))},{},{"",U"語"+ascii(std::to_string(i)),std::u32string(100,U'注')}});
            batch.entries.push_back({{U"わ",'k'},{},{"",U"湧",U"共通"}});
            const auto before=read_user_dictionary(file).serialize();
            {
                const auto blocked=block_saves(file);
                rejects([&]{commit_import(file,batch,5000);});
                check(read_user_dictionary(file).serialize()==before,"failed import changed the file");
            }
            wchar_t exe[32768]{}; GetModuleFileNameW(nullptr,exe,ARRAYSIZE(exe));
            Child concurrent{client_process(exe,file,L'2')};
            commit_import(file,batch,5000);
            check(WaitForSingleObject(concurrent.process.get(),5000)==WAIT_OBJECT_0,"concurrent import learner hung");
            DWORD exit=1; GetExitCodeProcess(concurrent.process.get(),&exit); check(exit==0,"concurrent import learner failed");
            auto saved=read_user_dictionary(file);
            check(saved.revision()==UserDictionary::parse(before).revision()+13 && saved.lookup({U"とりこみ199"}).size()==1,"import overwrote concurrent learning or lost entries");
            until([&]{return observer->lookup({U"わ",'k'},U"く").size()==1;});
            check(observer->lookup({U"わ",'k'},U"け")[0].text==U"湧","snapshot lost generic okuri");
            auto removal=update(std::string(32,'3')); removal.action=DictionaryAction::Forget; removal.event=batch.entries.front();
            commit_learning(file,removal);
            check(commit_import(file,batch,5000).lookup(batch.entries.front().key).empty(),"import retry resurrected a deleted entry");
        }},
        {"client/unwritable-dictionary-keeps-base-conversion", [&] {
            write_file_atomic(files.root / L"blocker", "not a folder");
            LearningDictionary client(demo_dictionary(), files.root / L"blocker" / L"dictionary.nskkdb");
            const auto start = GetTickCount64(); client.learn(update().event);
            const auto candidates = client.lookup({U"かんじ"});
            check(candidates[0].text == U"感じ" && std::any_of(candidates.begin(), candidates.end(), [](const Candidate& item) { return item.text == U"漢字"; }) &&
                GetTickCount64() - start < 500, "failed save blocked conversion or lost base candidate");
        }},
        {"client/pending-forget-scope-and-learn-order-survive-save-failure", [&] {
            const auto isolated = files.root / L"queued.nskkdb";
            UserDictionary initial;
            const LearningEvent common{{U"か", 'k'}, {}, {"common", U"描", U"共通"}};
            auto exact = common; exact.okuri = U"く"; exact.candidate.annotation = U"個別";
            auto other = exact; other.okuri = U"け";
            initial.apply(ImportRequest{std::string(32, 'a'), 1, {common, exact, other}});
            write_file_atomic(isolated, initial.serialize());
            auto client = std::make_shared<LearningDictionary>(demo_dictionary(), isolated);
            until([&] { return client->forget_target(common.key, U"く", U"描").has_value(); });
            {
                const auto blocked = block_saves(isolated);
                check(client->forget(exact), "cannot enqueue exact deletion");
                check(client->forget_target(common.key, U"く", U"描")->okuri.empty(), "pending deletion still resolves exact scope");
                check(client->forget(common), "cannot enqueue generic deletion");
                check(!client->forget_target(common.key, U"く", U"描") && client->forget_target(common.key, U"け", U"描")->okuri == U"け", "pending delete affected another scope");
                check(client->lookup(common.key, U"く")[0].text == U"書", "forget hid base dictionary or kept learned priority");
                client->learn(exact);
                check(client->forget_target(common.key, U"く", U"描")->okuri == U"く" && client->registration_pending(exact), "later learning did not supersede delete");
                check(client->forget(exact) && !client->registration_pending(exact), "latest deletion left a registration pending");
                Sleep(350); check(read_user_dictionary(isolated).revision() == 1, "locked file was changed");
            }
            until([&] { return read_user_dictionary(isolated).revision() == 5 && !client->forget_target(common.key, U"く", U"描"); });
            const auto saved = read_user_dictionary(isolated);
            check(saved.lookup_scope(common.key, U"く").empty() && saved.lookup_scope(common.key, {}).empty() && saved.lookup_scope(common.key, U"け").size() == 1,
                "queued retry changed unrelated scope or resurrected deletion");
        }},
        {"client/full-dictionary-still-processes-deletion-and-next-learn", [&] {
            const auto path = files.root / L"full.nskkdb";
            auto entry = update().event;
            ImportRequest seed{learning_client_id(), 1, {}};
            for (unsigned i = 0; i < 50000; ++i) {
                entry.key = {ascii(std::to_string(i))};
                seed.entries.push_back(entry);
            }
            (void)commit_import(path, seed);
            LearningDictionary client(demo_dictionary(), path);
            auto rejected = entry;
            rejected.key = {U"あふれる"};
            auto accepted = entry;
            accepted.key = {U"つぎ"};
            client.learn(rejected);
            check(client.forget(entry), "delete not queued");
            client.learn(accepted);
            until([&] { return !client.registration_pending(accepted); });
            auto saved = read_user_dictionary(path);
            check(saved.lookup(entry.key).empty() && saved.lookup(rejected.key).empty() &&
                saved.lookup(accepted.key).size() == 1 && client.status().find(L"容量超過で未保存 1件") != std::wstring::npos,
                "capacity failure blocked or reordered later events");
        }},
        {"store/corrupt-or-newer-file-is-not-overwritten", [&] {
            const auto broken = files.root / L"broken.nskkdb";
            for (const auto contents : {std::string("broken user data"), std::string("NKUD9") + std::string(40, '\0')}) {
                write_file_atomic(broken, contents);
                rejects([&] { commit_learning(broken, update()); });
                rejects([&] { read_user_dictionary(broken); });
                check(std::filesystem::file_size(broken) == contents.size(), "unreadable database overwritten");
            }
        }}
    };
    unsigned passed = 0;
    for (const auto& [name, test] : cases) {
        try { test(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& error) { std::cerr << "FAIL " << name << ": " << error.what() << '\n'; }
    }
    std::cout << passed << '/' << cases.size() << " passed\n";
    Sleep(300); // Let background saves release the writer locks before removing the fixtures.
    return passed == cases.size() ? 0 : 1;
}

#include "dictionary_wait.h"
#include "learning_ipc.h"
#include "runtime_dictionary.h"
#include "tsf_test_host.h"
#include "inference_client.h"
#include "settings_file.h"
#include "candidate_ui.h"
#include "windows_text.h"
#include <atomic>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <source_location>
namespace nskkzime::windows { HINSTANCE module_instance=nullptr; std::atomic<long> module_objects{0},server_locks{0}; }
using namespace nskkzime;
using namespace nskkzime::windows;
using Microsoft::WRL::ComPtr;
namespace {
void check(bool value,const char* message, std::source_location location = std::source_location::current()) {
    if(!value)throw std::runtime_error(std::string(message) + " at line " + std::to_string(location.line()));
}
void messages() { MSG msg{}; while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {TranslateMessage(&msg);DispatchMessageW(&msg);} }
struct Session {
    ComPtr<test_host::Manager> host; ComPtr<test_host::Context> context, origin; ComPtr<ITfTextInputProcessorEx> service; ComPtr<ITfKeyEventSink> keys;
    std::source_location scenario;
    explicit Session(const wchar_t* prefix=L"前", std::source_location location = std::source_location::current()) : scenario(location) {
        host.Attach(new test_host::Manager); context.Attach(new test_host::Context); context->doc->text=std::wstring(prefix)+L"後"; context->doc->caret=static_cast<LONG>(wcslen(prefix));
        check(SUCCEEDED(create_text_service(IID_PPV_ARGS(&service))),"create"); service.As(&keys); check(SUCCEEDED(service->ActivateEx(host.Get(),1,0)),"activate"); wait_for_dictionary(nskkzime::windows::runtime_dictionary_ready);
    }
    ~Session() {service->Deactivate();context->pump();}
    void transitory() { origin = test_host::transitory_context(context.Get()); }
    void key(WPARAM code,bool shift=false,bool applied=true) {
        BYTE state[256]{}; if(shift)state[VK_SHIFT]=state[VK_LSHIFT]=0x80; SetKeyboardState(state);
        const auto param=static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(code),MAPVK_VK_TO_VSC))<<16;
        auto* input = origin ? origin.Get() : context.Get();
        BOOL eaten=FALSE; keys->OnTestKeyDown(input,code,param,&eaten);
        if (!eaten) throw std::runtime_error("preflight key " + std::to_string(code) + " in scenario at line " +
            std::to_string(scenario.line()) + " modifiers " + std::to_string(GetKeyState(VK_SHIFT)) + "," +
            std::to_string(GetKeyState(VK_CONTROL)) + "," + std::to_string(GetKeyState(VK_MENU)) + ": " + utf8_message(context->doc->text));
        keys->OnKeyDown(input,code,param,&eaten); check((eaten != FALSE)==applied,"key"); keys->OnKeyUp(input,code,param,&eaten);
    }
    void type(std::string_view text) {for(const auto ch:text) {const auto vk=VkKeyScanExW(ch,GetKeyboardLayout(0));key(LOBYTE(vk),(HIBYTE(vk)&1)!=0);}}
    void start(std::string_view text="Kaitou") {type(text);const auto time=GetTickCount64();key(VK_SPACE);check(GetTickCount64()-time<150,"key blocked on scoring");}
    void queued() {const auto end=GetTickCount64()+2500;while(context->queued.empty()&&GetTickCount64()<end) {messages();Sleep(5);}check(!context->queued.empty(),"missing completion edit");}
    void complete() {queued();context->pump();}
    void wait(DWORD ms=350) {const auto end=GetTickCount64()+ms;do {messages();context->pump();Sleep(5);}while(GetTickCount64()<end);}
    ComPtr<CandidateList> list() {check(host->ui!=nullptr,"no candidate list");return ComPtr<CandidateList>(static_cast<CandidateList*>(host->ui.Get()));}
};
}
int wmain(int argc,wchar_t** argv) {
    if(argc!=1)return 2;
    const auto id=learning_client_id();
    const auto root=std::filesystem::current_path()/("tsf-policy-"+id);std::filesystem::create_directory(root);
    const auto config=root/L"settings.ini", dictionary=root/L"dictionary.skk", user=root/L"user-dictionary.nskkdb";
    const auto log_directory = root / L"input-logs";
    {std::ofstream file(dictionary,std::ios::binary);file<<"かいとう /回答;元一/解答;元二/解凍;元三/\nありがとうございます /元一;辞書/元二/\nかk /書;文章/描;絵/\nかどう /稼動/稼働/\nこうどう /行動/公道/\nきどう /起動/軌道/\n";}
    AppSettings settings{{dictionary},false};settings.zenz={true,root/L"fixture.gguf",std::filesystem::absolute(argv[0]),4,1500}; settings.zenz.policy.rerank=true;
    settings.zenz.policy.rerank_wait_ms=0; // Most cases below exercise the asynchronous path; the wait is tested separately.
    save_settings(config,settings);
    SetEnvironmentVariableW(L"NSKKZIME_CONFIG",config.c_str());
    // The fixture server answers on the endpoint derived from these settings; the model is never opened.
    const auto token=current_inference_config()->token;
    std::mutex mutex;std::vector<InferenceRequest> requests;std::atomic<DWORD> delay=180;std::atomic<bool> empty=false;std::atomic<int> count=0;
    auto server=std::async(std::launch::async,[&]{return serve_inference(token,[&](const InferenceRequest& request,const std::function<bool()>& cancelled) {
        {const std::lock_guard lock(mutex);requests.push_back(request);}++count;
        const auto end=GetTickCount64()+delay;while(GetTickCount64()<end) {if(cancelled())throw std::runtime_error("cancelled");Sleep(5);}
        InferenceResponse response;response.id=request.id;response.operation=request.operation;
        if(request.operation==InferenceOperation::Score) {response.scores.assign(request.candidates.size(),-5.0f);if(response.scores.size()>1)response.scores[1]=0;}
        else if(!empty) {response.candidates={request.reading==U"みかん" ? U"蜜柑" : U"有難うございます",U"共通候補"};response.scores={0,-2};}
        return response;
    },5000,3000);});
    BYTE previous[256]{};GetKeyboardState(previous);CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);int result=1;
    try {
        NativeHandle stop(CreateEventW(nullptr,TRUE,FALSE,nullptr)); const auto ready=GetTickCount64()+3000;
        for(;;) try {inference_exchange(settings.zenz.server,token,{1,U"あ"},ready,stop.get());break;} catch(const InferenceFailure& failure) {if(failure.status!=InferenceStatus::Unavailable||GetTickCount64()>=ready)throw;Sleep(10);}
        {Session s;s.start();check(s.context->doc->text==L"前回答後","dictionary was not shown immediately");s.complete();check(s.context->doc->text==L"前解答後","score promotion not applied");
         BSTR text=nullptr;s.list()->GetString(1,&text);check(text&&std::wstring_view(text)==L"回答","remaining dictionary order changed");SysFreeString(text);}
        {Session s;s.transitory();s.start();s.complete();
         check(s.context->doc->text==L"前解答後"&&s.origin->doc->text.empty(),"transitory score did not update the parent");
         const std::lock_guard lock(mutex);const auto& request=requests.back();
         check(request.left==U"前"&&request.right==U"後","transitory score lost full surrounding text");}
        {Session s;s.transitory();s.start();s.queued();s.context->move_selection(0,0);s.context->pump();s.wait(50);
         check(s.context->doc->text==L"前回答後"&&!s.host->ui,"parent selection change applied a stale score");}
        {Session s(L"絵を");s.type("KaKu");check(s.context->doc->text==L"絵を書く後","initial okuri");s.complete();check(s.context->doc->text==L"絵を描く後","okuri score not applied");
         const std::lock_guard lock(mutex);const auto& request=requests.back();check(request.reading==U"かく"&&request.candidates==std::vector<std::u32string>{U"書く",U"描く"}&&request.left==U"絵を"&&request.right==U"後","okuri or surrounding context mixed");}
        {Session s;s.start("Arigatougozaimasu");check(s.context->doc->text==L"前元一後","long reading blocked dictionary");s.complete();
         UINT size=0;s.list()->GetCount(&size);check(s.context->doc->text==L"前有難うございます後"&&size==4,"long candidates were not prepended");}
        for(const auto key:std::initializer_list<WPARAM>{VK_SPACE,VK_NEXT,VK_PRIOR,'2','7',VK_ESCAPE}) {
            Session s;s.start();s.queued();s.key(static_cast<WPARAM>(key));const auto text=s.context->doc->text;s.context->pump();s.wait(50);check(s.context->doc->text==text,"late scoring reordered operated candidates");
        }
        {Session s;s.start();s.queued();auto list=s.list();list->begin_interaction();s.context->pump();check(s.context->doc->text==L"前回答後","pointer down failed to freeze order");
         list->request_selection(2);s.context->pump();check(s.context->doc->text==L"前解凍後","pointer freeze prevented click commit");}
        {Session s;s.start("Arigatougozaimasu");s.queued();s.key(VK_SPACE);s.context->pump();check(s.context->doc->text==L"前元二後","long generation ignored candidate navigation");
         const auto before=count.load();s.key(VK_SPACE);s.wait();check(count==before,"long generation retried at exhaustion");}
        {Session s;s.start();s.queued();s.context->host_replace(0,1,L"別");s.context->pump();check(s.context->doc->text==L"別回答後","score used stale context");}
        {Session s;s.start();s.queued();s.context->doc->reject_write=true;s.context->pump();check(s.context->doc->text==L"前回答後","failed edit adopted score");
         s.context->doc->reject_write=false;s.key(VK_SPACE);check(s.context->doc->text==L"前解答後","failed score damaged original order");}
        // Waiting for the score shows the promoted candidate first and never reorders afterwards.
        settings.zenz.policy.rerank_wait_ms=400;save_settings(config,settings);
        {Session s;const auto before=count.load();s.type("Kaitou");s.key(VK_SPACE);
         check(s.context->doc->text==L"前解答後","waited score was not applied before display");
         s.wait(300);check(s.context->doc->text==L"前解答後"&&count==before+1,"waited score was requested again asynchronously");
         BSTR text=nullptr;s.list()->GetString(1,&text);check(text&&std::wstring_view(text)==L"回答","waited score changed remaining order");SysFreeString(text);}
        // A server slower than the wait keeps the asynchronous promotion.
        settings.zenz.policy.rerank_wait_ms=50;save_settings(config,settings);
        {Session s;const auto before=count.load();s.start();check(s.context->doc->text==L"前回答後","timed-out wait changed the first display");
         s.complete();check(s.context->doc->text==L"前解答後" && count==before+1,"delayed score must finish the original request");}
        settings.zenz.policy.rerank_wait_ms=0;save_settings(config,settings);
        for(const bool long_reading:{false,true}) {
            delay=450;Session s;s.start(long_reading ? "Arigatougozaimasu" : "Kaitou");
            if(long_reading) {s.queued();Sleep(1550);s.context->pump();} else s.complete();
            check(s.context->doc->text==(long_reading ? L"前元一後" : L"前回答後"),"late result replaced dictionary fallback");delay=180;
        }
        empty=true;{Session s;s.start("Arigatougozaimasu");s.complete();check(s.context->doc->text==L"前元一後","empty long result lost dictionary");}empty=false;
        {
            Session s; const auto before = count.load();
            s.context->active_view.Attach(new test_host::ContextView);
            s.host->focused_document = s.context->document_manager;
            s.context->input_scope = IS_PRIVATE; s.start(); s.wait();
            check(count == before && s.context->doc->text == L"前回答後", "private field scored");
            GUID element_type{}; BSTR description = nullptr;
            check(s.host->ui_elements.size() == 2 && s.host->ui->GetGUID(&element_type) == S_OK && element_type == notice_ui_guid &&
                  s.host->ui->GetDescription(&description) == S_OK, "missing inference suppression notice beside candidates");
            const bool safe = std::wstring_view(description, SysStringLen(description)) == L"保護された入力欄のため、推論を省略しました";
            SysFreeString(description); check(safe, "inference suppression notice exposed input or omitted reason");
            s.key(VK_SPACE);
            ComPtr<ITfCandidateListUIElement> list;
            check(s.host->ui_elements.size() == 1 && SUCCEEDED(s.host->ui.As(&list)) &&
                  s.context->doc->text == L"前解答後", "notice interfered with private candidate selection");
        }
        {Session s; const auto before = count.load();
         s.type("Kaitou");
         s.context->doc->after_write = [&] { s.context->input_scope = IS_PASSWORD; };
         s.key(VK_SPACE); s.context->doc->after_write = {}; s.wait();
         check(count == before && !s.host->ui && s.context->doc->text == L"前回答後",
               "scope change during host edit submitted inference");}
        // Async scoring/generation changes the candidate, not the user's list counter.
        settings.candidates = {3, CandidateKeys::Asdfjkl}; save_settings(config, settings);
        {Session s; s.start(); check(!s.host->ui, "delayed list appeared before score"); s.complete();
         check(!s.host->ui && s.context->doc->text == L"前解答後", "score forced list display");
         s.key(VK_SPACE); check(!s.host->ui, "score incremented list count"); s.key(VK_SPACE);
         check(s.host->ui && s.context->doc->text == L"前解凍後", "third conversion after score missing");
         s.type("a"); check(s.context->doc->text == L"前解答後" && !s.host->ui, "letter shortcut ignored ranked order");}
        {Session s; s.start("Mikan"); s.complete();
         check(!s.host->ui && s.context->doc->text == L"前蜜柑後", "dictionary-miss generation forced list display");
         s.key(VK_SPACE); check(!s.host->ui, "generated candidate advanced delay unexpectedly");
         s.key(VK_PRIOR); check(s.host->ui != nullptr, "explicit page did not reveal generated candidates");}
        settings.candidates = {}; save_settings(config, settings);
        // Logging is opt-in per client, even when the inference server is shared.
        std::filesystem::create_directory(log_directory);
        settings.zenz.log_input = true; settings.zenz.log_directory = log_directory; save_settings(config, settings);
        auto log_files = [&] {
            std::vector<std::filesystem::path> paths;
            for (const auto& item : std::filesystem::directory_iterator(log_directory))
                if (item.path().extension() == L".jsonl") paths.push_back(item.path());
            return paths;
        };
        {Session s(L"ログ前😀"); s.start(); s.complete();
         const auto until = GetTickCount64() + 2000;
         while (inference_status().find(L"保存中") == std::wstring::npos && GetTickCount64() < until) s.wait(10);
         check(inference_status().find(L"保存中") != std::wstring::npos && log_files().size() == 1, "validated response was not logged");
         std::ifstream input(log_files()[0], std::ios::binary); const std::string bytes((std::istreambuf_iterator<char>(input)), {});
         check(bytes.find("ログ前😀") != std::string::npos && bytes.find("かいとう") != std::string::npos && bytes.find("回答") != std::string::npos,
               "diagnostic log lost reading/context/score candidates");}
        for (const auto scope : {IS_PASSWORD, IS_PRIVATE, IS_NUMERIC_PIN}) {
            Session s(L"保存禁止"); s.context->input_scope = scope; s.start(); s.wait();
        }
        for (const bool unknown : {false,true}) {
            Session s(L"親文書保護");s.transitory();s.context->unknown_scope=unknown;
            if (!unknown) s.context->input_scope=IS_PRIVATE;
            const auto before=count.load();s.start();
            if (unknown) {
                s.complete();
                check(count==before+1&&s.context->doc->text==L"親文書保護解答後","unknown parent blocked local scoring");
                const std::lock_guard lock(mutex);const auto& request=requests.back();
                check(request.left.empty()&&request.right.empty(),"unknown parent exposed surrounding text");
            } else { s.wait();check(count==before,"private parent was sent to inference"); }
        }
        {Session s(L"親文書途中保護");s.transitory();s.start();s.queued();
         s.context->input_scope=IS_PRIVATE;s.context->notify();s.context->pump();s.wait(50);
         check(s.context->doc->text==L"親文書途中保護回答後","private parent accepted a late response");}
        {
            Session s(L"属性不明");s.context->unknown_scope=true;
            s.start("Mikan");s.complete();
            check(s.context->doc->text==L"属性不明蜜柑後","unsupported scope blocked fallback generation");
            const std::lock_guard lock(mutex);const auto& request=requests.back();
            check(request.reading==U"みかん"&&request.left.empty()&&request.right.empty(),"unknown field exposed context instead of reading only");
        }
        settings.input_scope_policy=InputScopePolicy::Context;save_settings(config,settings);
        for (const auto status : {S_FALSE, E_FAIL}) {
            Session s; const auto before = count.load(); s.context->scope_value_status = status;
            s.start("Mikan"); s.wait();
            check(count == before && s.context->doc->text == L"前みかん後", "failed or mixed scope submitted inference");
        }
        for (const bool parent : {false,true}) {
            Session s(L"許可前😀");if(parent)s.transitory();s.context->unknown_scope=true;
            s.start("Mikan");s.complete();s.wait(50);
            check(s.context->doc->text==L"許可前😀蜜柑後","unknown context opt-in did not apply generation");
            const std::lock_guard lock(mutex);const auto& request=requests.back();
            check(request.reading==U"みかん"&&request.left==U"許可前😀"&&request.right==U"後","context setting not propagated through TSF");
        }
        {Session s(L"未知の隣接文脈");s.context->scope_query=[](ITfRange* range,InputScope&) {
            return static_cast<test_host::Range*>(range)->start==0 ? S_FALSE : S_OK;
         };s.start();s.complete();s.wait(50);
         const std::lock_guard lock(mutex);check(requests.back().left.empty()&&requests.back().right.empty(),"mixed adjacent context was sent");}
        {Session s(L"変更前");s.context->unknown_scope=true;s.start();s.queued();
         s.context->host_replace(0,1,L"別");s.context->pump();
         check(s.context->doc->text==L"別更前回答後","unknown context accepted a stale surrounding-text response");}
        {Session s;s.context->unknown_scope=true;s.start();s.queued();
         s.context->unknown_scope=false;s.context->input_scope=IS_PRIVATE;s.context->notify();s.context->pump();
         check(s.context->doc->text==L"前回答後","unknown-context opt-in ignored a later protected scope");}
        for (const auto scope : {IS_PASSWORD,IS_PRIVATE,IS_NUMERIC_PIN}) {
            Session s;const auto before=count.load();s.context->input_scope=scope;s.start();s.wait();
            check(count==before,"unknown-context opt-in sent a protected reading");
        }
        check(log_files().size()==1,"context permission enabled input logging");
        settings.input_scope_policy=InputScopePolicy::Standard;save_settings(config,settings);
        {Session s;s.context->unknown_scope=true;s.start();s.complete();
         const std::lock_guard lock(mutex);check(requests.back().left.empty()&&requests.back().right.empty(),"new activation ignored context opt-out");}
        {Session s(L"途中保護"); s.start(); s.context->input_scope = IS_PRIVATE; s.context->notify(); s.wait();}
        {Session s(L"取消応答"); s.start(); s.queued(); s.key(VK_ESCAPE); s.context->pump(); s.wait(50);}
        {Session s(L"編集拒否"); s.start(); s.queued(); s.context->doc->reject_write = true; s.context->pump(); s.wait(50);}
        {Session s(L"適用直後"); s.start(); s.queued();
         s.context->scope_query = [&](ITfRange*, InputScope& scope) {
             if (s.context->doc->text.find(L"解答") != std::wstring::npos) scope = IS_PRIVATE;
             return S_OK;
         };
         s.context->pump(); s.wait(50);}
        check(log_files().size() == 1, "protected, cancelled or rejected input was logged");
        settings.zenz.policy.rerank_wait_ms = 400; save_settings(config, settings);
        {Session s(L"同期照合"); s.type("Kaitou");
         s.context->scope_query = [&](ITfRange*, InputScope& scope) {
             if (s.context->doc->text.find(L"解答") != std::wstring::npos) scope = IS_PRIVATE;
             return S_OK;
         };
         s.key(VK_SPACE); check(s.context->doc->text == L"同期照合解答後", "synchronous score missing");
         s.wait(50); check(log_files().size() == 1, "synchronous logging ignored current scope");}
        {Session s(L"同期保存"); s.type("Kaitou"); s.key(VK_SPACE);
         check(s.context->doc->text == L"同期保存解答後", "ordinary synchronous score missing");
         const auto until = GetTickCount64() + 2000;
         while (log_files().size() == 1 && GetTickCount64() < until) s.wait(10);
         check(log_files().size() == 2, "validated synchronous score was not logged");}
        settings.input_scope_policy = InputScopePolicy::AllowEFail;
        for (const bool synchronous : {true, false}) {
            settings.zenz.policy.rerank_wait_ms = synchronous ? 400 : 0;
            save_settings(config, settings);
            const auto logs = log_files().size();
            Session s(L"互換"); s.context->scope_value_status = E_FAIL;
            s.type("Kaitou"); s.key(VK_SPACE);
            if (!synchronous) s.complete();
            check(s.context->doc->text == L"互換解答後", "E_FAIL opt-in blocked scoring");
            const auto until = GetTickCount64() + 2000;
            while (log_files().size() == logs && GetTickCount64() < until) s.wait(10);
            check(log_files().size() == logs + 1, "E_FAIL opt-in blocked configured input logging");
            const std::lock_guard lock(mutex);
            check(requests.back().left == U"互換" && requests.back().right == U"後", "E_FAIL opt-in lost context");
        }
        {Session s; s.context->scope_value_status = S_FALSE; const auto before = count.load();
         s.start("Mikan"); s.wait(); check(count == before, "E_FAIL opt-in allowed mixed scopes");}
        {Session s; s.context->scope_value_status = E_FAIL; s.start(); s.queued();
         s.context->scope_value_status = S_OK; s.context->input_scope = IS_PRIVATE; s.context->notify(); s.context->pump();
         check(s.context->doc->text == L"前回答後", "E_FAIL opt-in ignored a later private scope");}
        settings.input_scope_policy = InputScopePolicy::Standard;
        settings.zenz.policy.rerank_wait_ms = 0;
        settings.zenz.log_input = false; save_settings(config, settings);
        {Session s(L"無効化後"); s.start(); s.complete(); s.wait(50);}
        check(log_files().size() == 4, "new activation ignored input log opt-out or a protected field was logged");
        // Successful commit learns a short fallback only when explicitly enabled.
        settings.learning=true;settings.zenz.policy.learn_fallback=true;save_settings(config,settings);
        {Session s;s.start("Mikan");s.complete();check(s.context->doc->text==L"前蜜柑後","short fallback missing");s.key(VK_RETURN);
         const auto until=GetTickCount64()+4000;bool learned=false;do {s.wait(30);try {learned=!read_user_dictionary(user).lookup({U"みかん"}).empty();} catch(...) {} }while(!learned&&GetTickCount64()<until);check(learned,"short fallback did not persist");}
        // Explicitly unsupported scopes allow learning without the E_FAIL opt-in.
        {Session s;s.context->unknown_scope=true;s.start("Ringo");s.complete();check(s.context->doc->text==L"前有難うございます後","unknown-scope fallback missing");s.key(VK_RETURN);
         const auto until=GetTickCount64()+4000;bool learned=false;do {s.wait(30);try {learned=!read_user_dictionary(user).lookup({U"りんご"}).empty();} catch(...) {} }while(!learned&&GetTickCount64()<until);check(learned,"unknown-scope field did not persist a short fallback");}
        {Session s;s.start("Arigatougozaimasu");s.complete();s.key(VK_RETURN);s.wait(250);check(read_user_dictionary(user).lookup({U"ありがとうございます"}).empty(),"long generation polluted dictionary");}
        // Both application paths must retain raw scores when a boost keeps the
        // order unchanged, so choosing the raw best can clear that preference.
        for (const bool synchronous : {false, true}) {
            settings.zenz.policy.rerank_wait_ms = synchronous ? 400 : 0;
            settings.candidates.show_after = 1; save_settings(config, settings);
            const auto reading = synchronous ? U"こうどう" : U"かどう";
            const auto input = synchronous ? "Koudou" : "Kadou";
            const auto preferred = synchronous ? L"行動" : L"稼動";
            const auto boost_saved = [&](bool present) {
                const auto until = GetTickCount64() + 4000;
                do {
                    try { const auto boost = read_user_dictionary(user).rerank_boost({reading});
                        if (present ? boost && boost->gap == 5.0 : !boost) return; } catch (...) {}
                    messages(); Sleep(20);
                } while (GetTickCount64() < until);
                throw std::runtime_error("rerank learning was not saved");
            };
            { Session s; s.type(input); s.key(VK_SPACE); if (!synchronous) s.complete();
              s.key(VK_SPACE); s.key(VK_RETURN); boost_saved(true); }
            { Session s; s.type(input); s.key(VK_SPACE); if (!synchronous) s.complete();
              check(s.context->doc->text == std::wstring(L"前") + preferred + L"後", "learned word sank again");
              s.key(VK_SPACE); s.key(VK_RETURN); boost_saved(false); }
        }
        settings.zenz.policy.rerank_wait_ms = 0; save_settings(config, settings);
        { Session s; s.start("Kidou"); s.complete();
          // Selecting and committing another row must write different text.
          // Enter on the already displayed word intentionally skips SetText.
          s.context->doc->reject_write = true; s.key('S', false, false); s.wait(100);
          check(!read_user_dictionary(user).rerank_boost({U"きどう"}), "failed confirmation saved a rerank boost");
          s.context->doc->reject_write = false; s.context->input_scope = IS_PRIVATE; s.context->notify();
          s.key('S'); s.wait(100);
          check(!read_user_dictionary(user).rerank_boost({U"きどう"}), "protected confirmation saved a rerank boost"); }
        check(module_objects==0,"policy retained COM objects");std::cout<<"PASS asynchronous promote/long priority, okuri context, key/pointer freeze, deadlines, failed edits, privacy, opt-in logging and rerank learning\n";result=0;
    } catch(const std::exception& error) {std::cerr<<"FAIL "<<error.what()<<'\n';}
    SetKeyboardState(previous);CoUninitialize();try {server.get();}catch(...) {result=1;}Sleep(300); // Let background saves release the writer lock.
    std::error_code ignored;std::filesystem::remove_all(root,ignored);return result;
}

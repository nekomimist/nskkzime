#include "inference_client.h"
#include "container_runtime.h"
#include "runtime_configuration.h"
#include "settings_file.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <bcrypt.h>
#include <mutex>
#include <optional>

namespace nskkzime::windows {
namespace {
int anchor;
constexpr UINT completion_message = WM_APP + 1;
thread_local const void* status_owner = nullptr;
thread_local const wchar_t* status_text = L"推論: オフ";
thread_local const InferenceClient* logging_client = nullptr;
HMODULE module(bool pin) {
    HMODULE result = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | (pin ? 0 : GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT),
        reinterpret_cast<LPCWSTR>(&anchor), &result)) throw std::runtime_error("cannot locate inference module");
    return result;
}
std::wstring zenz_token(const InferenceConfig& config) {
    // Same settings share one server across activations/processes. A different
    // model/server/limit set cannot accidentally reuse an incompatible model.
    const auto key = L"zenz-v1\n" + config.model.lexically_normal().native() + L"\n" + config.server.lexically_normal().native() +
        L"\n" + std::to_wstring(config.threads) + L"\n" + std::to_wstring((std::max)(config.timeout_ms,static_cast<DWORD>(config.policy.score_timeout_ms)));
    unsigned char digest[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(key.data())),
        static_cast<ULONG>(key.size()*sizeof(wchar_t)),digest,sizeof(digest)) < 0) throw std::runtime_error("cannot name inference server");
    constexpr wchar_t hex[] = L"0123456789abcdef";
    std::wstring token;
    for (const auto byte : digest) { token += hex[byte >> 4]; token += hex[byte & 15]; }
    return token;
}
}
struct InferenceClient::State {
    struct Job {
        InferenceRequest request;
        ULONGLONG deadline = 0;
        NativeHandle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    };
    InferenceConfig config;
    NativeHandle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::mutex mutex;
    bool stop = false;
    std::shared_ptr<Job> pending;
    std::optional<InferenceCompletion> completion;
    std::unique_ptr<InputLog> logger;
    std::deque<InputLogRecord> records;
    std::atomic<InputLogStatus> log_status{InputLogStatus::Off};
    std::atomic<unsigned> log_dropped{0};
    NativeHandle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HWND dispatcher = nullptr;
    bool deferred = false, notified = false;
    // Called under mutex. A full UI queue is retried by the worker until delivery or cancellation.
    bool notify() noexcept {
        if (!completion || deferred || notified || !dispatcher) return true;
        notified = PostMessageW(dispatcher, completion_message, 0, 0) != FALSE;
        return notified;
    }
    // Desktop only: connect, launching the configured server while it is absent.
    InferenceResponse exchange(const InferenceRequest& request, ULONGLONG deadline, HANDLE cancel) const {
        InferenceLauncher launch;
        if (!config.model.empty()) launch = [config = config, deadline, cancel](DWORD idle) {
            return launch_zenz_server(config.server, config.model, config.token, config.threads,
                (std::max)(config.timeout_ms, static_cast<DWORD>(config.policy.score_timeout_ms)), idle, deadline, cancel);
        };
        return inference_exchange_launching(config.server, config.token, request, deadline, cancel, launch, config.idle_ms);
    }
    void run() noexcept {
        for (;;) {
            std::shared_ptr<Job> job;
            std::optional<InputLogRecord> record;
            DWORD wait = INFINITE;
            {
                const std::lock_guard lock(mutex); if (stop) return; job = pending;
                if (!notify()) wait = 20;
                if (!job && !records.empty()) { record = std::move(records.front()); records.pop_front(); }
            }
            if (!job) {
                if (record) {
                    if (config.container) {
                        try {
                            NativeHandle cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr));
                            const auto response = container_operation(BrokerOperation::Log, config.container_generation, encode_log_record(*record),
                                GetTickCount64() + 1000, cancel.get());
                            const auto status = response == "OFF" ? 0 : std::stoi(response);
                            if (status < 0 || status > static_cast<int>(InputLogStatus::Unavailable)) throw std::runtime_error("invalid log status");
                            log_status = static_cast<InputLogStatus>(status);
                        } catch (...) { log_status = InputLogStatus::Unavailable; }
                    } else log_status = logger->write(*record);
                    continue;
                }
                WaitForSingleObject(wake.get(), wait); continue;
            }
            InferenceCompletion result; result.id = job->request.id; result.deadline = job->deadline;
            try {
                if (config.container) {
                    result.response = decode_response(container_operation(BrokerOperation::Inference, config.container_generation, encode_request(job->request), job->deadline, job->cancel.get()), job->request);
                    result.status = InferenceStatus::Ok;
                } else {
                    result.response = exchange(job->request, job->deadline, job->cancel.get());
                    result.status = InferenceStatus::Ok;
                }
            } catch (const InferenceFailure& failure) { result.status = failure.status; }
            catch (...) { result.status = GetTickCount64() >= job->deadline ? InferenceStatus::Timeout : InferenceStatus::Unavailable; }
            { const std::lock_guard lock(mutex);
                if (pending == job) {
                    pending.reset();
                    if (!stop) {
                        completion = std::move(result);
                        notified = false;
                        SetEvent(done.get());
                    }
                }
            }
        }
    }
    struct Work { std::shared_ptr<State> state; HMODULE module; };
    static void CALLBACK callback(PTP_CALLBACK_INSTANCE instance, void* raw) {
        std::unique_ptr<Work> work(static_cast<Work*>(raw));
        FreeLibraryWhenCallbackReturns(instance, work->module); CallbackMayRunLong(instance); work->state->run();
    }
};
InferenceClient::InferenceClient(InferenceConfig config, Callback callback) : state_(std::make_shared<State>()), callback_(std::move(callback)) {
    if (!state_->wake.valid() || !state_->done.valid() || config.timeout_ms == 0 || config.timeout_ms > 10000) throw std::invalid_argument("invalid inference configuration");
    state_->config = std::move(config); owner_ = module(false);
    if (state_->config.log_input) {
        if (!state_->config.container) {
            if (state_->config.log_directory.empty()) throw std::invalid_argument("input log directory required");
            state_->logger = std::make_unique<InputLog>(state_->config.log_directory);
        }
        state_->log_status = InputLogStatus::Ready;
    }
    wchar_t name[96]{}; swprintf_s(name,L"nskkzime-inference-%lu-%p",GetCurrentThreadId(),this); class_name_ = name;
    WNDCLASSW cls{}; cls.lpfnWndProc = window_proc; cls.hInstance = owner_; cls.lpszClassName = class_name_.c_str();
    if (!RegisterClassW(&cls)) throw std::runtime_error("cannot create inference dispatcher");
    try {
        window_ = CreateWindowExW(0,class_name_.c_str(),L"",0,0,0,0,0,HWND_MESSAGE,nullptr,owner_,this);
        if (!window_) throw std::runtime_error("cannot start inference dispatcher");
        state_->dispatcher = window_;
        auto work = std::make_unique<State::Work>(); work->state = state_; work->module = module(true);
        if (!TrySubmitThreadpoolCallback(State::callback,work.get(),nullptr)) { FreeLibrary(work->module); throw std::runtime_error("cannot start inference worker"); }
        work.release();
        logging_client = this;
    } catch (...) { if (window_) DestroyWindow(window_); UnregisterClassW(class_name_.c_str(),owner_); throw; }
}
InferenceClient::~InferenceClient() {
    if (logging_client == this) logging_client = nullptr;
    { const std::lock_guard lock(state_->mutex); state_->dispatcher = nullptr; state_->stop = true; if (state_->pending) SetEvent(state_->pending->cancel.get()); state_->completion.reset(); state_->records.clear(); }
    if (window_) DestroyWindow(window_);
    UnregisterClassW(class_name_.c_str(),owner_);
    SetEvent(state_->wake.get()); // No join/pipe wait in a TSF callback.
}
ULONGLONG InferenceClient::submit(InferenceRequest request, DWORD timeout_ms, bool defer_delivery) {
    if (timeout_ms > 10000) throw std::invalid_argument("invalid request timeout");
    auto job = std::make_shared<State::Job>(); if (!job->cancel.valid()) throw std::runtime_error("cannot create cancellation event");
    job->request = std::move(request); job->deadline = GetTickCount64() + (timeout_ms ? timeout_ms : state_->config.timeout_ms);
    { const std::lock_guard lock(state_->mutex);
        if (state_->pending) SetEvent(state_->pending->cancel.get());
        ResetEvent(state_->done.get());
        state_->deferred = defer_delivery;
        state_->pending = job; state_->completion.reset();
    }
    SetEvent(state_->wake.get()); return job->deadline;
}
std::optional<InferenceResponse> InferenceClient::wait_for_response(std::uint64_t id, ULONGLONG until) {
    const auto now = GetTickCount64();
    if (now >= until || WaitForSingleObject(state_->done.get(), static_cast<DWORD>(until - now)) != WAIT_OBJECT_0)
        return std::nullopt;
    const std::lock_guard lock(state_->mutex);
    auto& result = state_->completion;
    if (!state_->deferred || !result || result->id != id || result->status != InferenceStatus::Ok ||
        GetTickCount64() >= until) return std::nullopt;
    auto response = std::move(result->response);
    result.reset();
    return response;
}
bool InferenceClient::deliver_deferred(std::uint64_t id) {
    const std::lock_guard lock(state_->mutex);
    if (!state_->deferred || !((state_->pending && state_->pending->request.id == id) ||
            (state_->completion && state_->completion->id == id))) return false;
    state_->deferred = false;
    if (!state_->notify()) SetEvent(state_->wake.get());
    return true;
}
void InferenceClient::discard_deferred(std::uint64_t id) noexcept {
    const std::lock_guard lock(state_->mutex);
    if (!state_->deferred) return;
    if (state_->pending && state_->pending->request.id == id) {
        SetEvent(state_->pending->cancel.get());
        state_->pending.reset();
    }
    if (state_->completion && state_->completion->id == id) state_->completion.reset();
}
void InferenceClient::cancel() noexcept {
    const std::lock_guard lock(state_->mutex);
    if (state_->pending) SetEvent(state_->pending->cancel.get());
    state_->pending.reset(); state_->completion.reset();
}
void InferenceClient::record_input(const InferenceRequest& request, const InferenceResponse* response, InferenceStatus status) noexcept {
    if (!state_->config.log_input) return;
    try {
        const std::lock_guard lock(state_->mutex);
        if (state_->stop || state_->log_status == InputLogStatus::Full || state_->log_status == InputLogStatus::Unavailable) return;
        if (state_->records.size() >= 8) { ++state_->log_dropped; return; }
        state_->records.push_back({request, response ? std::optional<InferenceResponse>(*response) : std::nullopt, status});
        SetEvent(state_->wake.get());
    } catch (...) { ++state_->log_dropped; }
}
bool InferenceClient::input_log_enabled() const noexcept { return state_->config.log_input; }
std::wstring InferenceClient::input_log_status() const {
    auto text = std::wstring(input_log_status_text(state_->log_status.load()));
    const auto dropped = state_->log_dropped.load();
    if (dropped) text += L" / 保存待ちから除外: " + std::to_wstring(dropped);
    return text;
}
void InferenceClient::poll() {
    std::optional<InferenceCompletion> result;
    { const std::lock_guard lock(state_->mutex); if (state_->deferred) return; result = std::move(state_->completion); state_->completion.reset(); }
    if (result) {
        if (result->status == InferenceStatus::Ok && GetTickCount64() >= result->deadline) { result->status = InferenceStatus::Timeout; result->response = {}; }
        const auto callback = callback_; if (callback) callback(std::move(*result)); // May destroy this object.
    }
}
LRESULT CALLBACK InferenceClient::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<InferenceClient*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    if (message == WM_NCCREATE) { self = static_cast<InferenceClient*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams); SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self)); }
    if (self && message == completion_message) {
        try { self->poll(); } catch (...) {}
        return 0;
    }
    return DefWindowProcW(window,message,wparam,lparam);
}
std::optional<InferenceConfig> current_inference_config() {
    if (uses_data_broker()) {
        const auto remote = container_configuration();
        return remote ? inference_config(*remote) : std::nullopt;
    }
    return inference_config(capture_runtime_configuration());
}
std::optional<InferenceConfig> inference_config(const ContainerConfiguration& remote) {
    const auto& settings = remote.configuration.settings.zenz;
    if (!settings.enabled) return {};
    InferenceConfig config;
    config.container = true; config.timeout_ms = settings.timeout_ms; config.policy = settings.policy;
    config.container_generation = remote.generation;
    config.log_input = settings.log_input; config.allow_unknown_context = settings.allow_unknown_context;
    return config;
}
std::optional<InferenceConfig> inference_config(const RuntimeConfiguration& runtime) {
    const auto& settings = runtime.dictionaries.settings.zenz;
    if (!settings.enabled) return {};
    validate_zenz_settings(settings); // Do not open a model or run a process on the TSF thread.
    InferenceConfig config;
    // The server bundled with this IME build, unless a development override is saved.
    config.server = settings.server.empty() ? runtime.inference_server : settings.server;
    if (config.server.empty()) throw std::runtime_error("cannot locate inference server");
    config.model = settings.model;
    config.threads = settings.threads; config.timeout_ms = settings.timeout_ms;
    config.idle_ms = settings.idle_seconds * 1000;
    config.policy = settings.policy;
    config.log_input = settings.log_input; config.log_directory = settings.log_directory;
    config.allow_unknown_context = settings.allow_unknown_context;
    config.token = zenz_token(config);
    (void)inference_pipe_name(config.token);
    return config;
}
void set_inference_status(const void* owner, const wchar_t* text) noexcept { status_owner = owner; status_text = text; }
void clear_inference_status(const void* owner) noexcept { if (status_owner == owner) { status_owner = nullptr; status_text = L"推論: オフ"; } }
std::wstring inference_status() {
    return std::wstring(status_text) + L"\r\n" + (logging_client ? logging_client->input_log_status() : L"入力ログ: オフ");
}
}

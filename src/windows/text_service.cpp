#include "module.h"
#include "tsf_edit.h"
#include "composition_session.h"
#include "registration_clipboard.h"
#include "windows_text.h"
#include "inference_session.h"
#include "nskkzime/engine.h"
#include "runtime_dictionary.h"
#include "runtime_configuration.h"
#include "container_runtime.h"
#include "learning_client.h"
#include <initguid.h>
#include <inputscope.h>
#include "display_attributes.h"
#include "candidate_ui.h"
#include "composition_underline.h"
#include "input_mode.h"
#include "mode_notice.h"
#include "context_text.h"
#include "inference_client.h"
#include "romaji_settings.h"
#include "tsf_diagnostics.h"
#include "cpu_requirements.h"
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <bitset>
#include <new>
#include <optional>
#include <utility>

namespace nskkzime::windows {
namespace {
using Microsoft::WRL::ComPtr;

HRESULT activation_identity_allowed() noexcept {
    // Detect the real token rather than the immersive/XAML flag. Containers
    // use only the broker path; an unreadable identity is never a desktop fallback.
    try { (void)in_app_container(); return S_OK; } catch (...) { return E_ACCESSDENIED; }
}

std::optional<Key> translate_key(WPARAM code, LPARAM parameter) {
    if (GetKeyState(VK_MENU) & 0x8000 || GetKeyState(VK_LWIN) & 0x8000 || GetKeyState(VK_RWIN) & 0x8000) return {};
    if (GetKeyState(VK_CONTROL) & 0x8000) {
        if (code == 'D' && !(GetKeyState(VK_SHIFT) & 0x8000)) return Key{KeyCode::ForgetCandidate};
        if (code == 'J') return Key{KeyCode::Hiragana};
        if (code == 'G') return Key{KeyCode::Cancel};
        return {};
    }
    switch (code) {
    case VK_SPACE: return Key{KeyCode::Space};
    case VK_RETURN: return Key{KeyCode::Enter};
    case VK_BACK: return Key{KeyCode::Backspace};
    case VK_ESCAPE: return Key{KeyCode::Cancel};
    case VK_DELETE:
        if (!(GetKeyState(VK_SHIFT) & 0x8000)) return Key{KeyCode::ForgetCandidate};
        return {};
    case VK_NEXT: case VK_PRIOR:
        if (GetKeyState(VK_SHIFT) & 0x8000) return {}; // Preserve application range-selection shortcuts.
        return Key{code == VK_NEXT ? KeyCode::PageDown : KeyCode::PageUp};
    default: break;
    }
    BYTE state[256]{};
    if (!GetKeyboardState(state)) return {};
    wchar_t text[4]{};
    // Flag 4 leaves the dead-key state unchanged, including during OnTestKeyDown.
    const int length = ToUnicodeEx(static_cast<UINT>(code), static_cast<UINT>((parameter >> 16) & 0xff),
                                  state, text, ARRAYSIZE(text), 4, GetKeyboardLayout(0));
    if (length != 1 || text[0] < 0x20 || text[0] > 0x7e) return {};
    return Key{KeyCode::Character, static_cast<char>(text[0])};
}

std::optional<Mode> mode_key(WPARAM code, Mode current) {
    if (GetKeyState(VK_MENU) & 0x8000 || GetKeyState(VK_LWIN) & 0x8000 || GetKeyState(VK_RWIN) & 0x8000 || GetKeyState(VK_SHIFT) & 0x8000) return {};
    if (GetKeyState(VK_CONTROL) & 0x8000) return {};
    if (code == VK_KANJI) return current == Mode::Latin ? Mode::Hiragana : Mode::Latin;
    if (code == VK_IME_ON) return Mode::Hiragana;
    if (code == VK_IME_OFF) return Mode::Latin;
    return {};
}

ComPtr<ITfRange> composition_range(ITfComposition* composition, ScopeCheck check) {
    ComPtr<ITfRange> range;
    if (!composition) return {};
    const auto hr = composition->GetRange(&range);
    if (FAILED(hr) || !range) {
        trace_input_scope({check, ScopeStep::GetRange}, hr);
        return {};
    }
    return range;
}
InputPermission composition_permission(ITfContext* context, ITfComposition* composition, TfEditCookie cookie,
                                       InputScopePolicy policy, ScopePurpose purpose) {
    // A caret just outside the conversion can have a different scope.
    return input_permission(context, composition_range(composition, {purpose}).Get(), cookie, policy, {purpose});
}

bool finishes_before_key(WPARAM code) {
    if (GetKeyState(VK_CONTROL) & 0x8000) return code != VK_CONTROL && code != VK_LCONTROL && code != VK_RCONTROL;
    switch (code) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_DELETE: case VK_TAB: return true;
    default: return false;
    }
}
bool modifier_key(WPARAM code) {
    switch (code) {
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: return true;
    default: return false;
    }
}
bool plain_control_key(WPARAM code, WPARAM expected) {
    return code == expected && (GetKeyState(VK_CONTROL) & 0x8000) &&
        !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
        !(GetKeyState(VK_LWIN) & 0x8000) && !(GetKeyState(VK_RWIN) & 0x8000);
}

class TextService final : public ITfTextInputProcessorEx, public ITfKeyEventSink,
                          public ITfCompositionSink, public ITfThreadMgrEventSink,
                          public ITfTextEditSink, public ITfTextLayoutSink, public ITfDisplayAttributeProvider, public CompositionOwner, public ModeNoticeOwner {
public:
    TextService() : engine_(std::make_shared<MemoryDictionary>()) { ++module_objects; }
    ~TextService() { --module_objects; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfTextInputProcessor || iid == IID_ITfTextInputProcessorEx)
            *output = static_cast<ITfTextInputProcessorEx*>(this);
        else if (iid == IID_ITfKeyEventSink) *output = static_cast<ITfKeyEventSink*>(this);
        else if (iid == IID_ITfCompositionSink) *output = static_cast<ITfCompositionSink*>(this);
        else if (iid == IID_ITfThreadMgrEventSink) *output = static_cast<ITfThreadMgrEventSink*>(this);
        else if (iid == IID_ITfTextEditSink) *output = static_cast<ITfTextEditSink*>(this);
        else if (iid == IID_ITfTextLayoutSink) *output = static_cast<ITfTextLayoutSink*>(this);
        else if (iid == IID_ITfDisplayAttributeProvider) *output = static_cast<ITfDisplayAttributeProvider*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const auto refs = --refs_; if (!refs) delete this; return refs; }
    HRESULT STDMETHODCALLTYPE Activate(ITfThreadMgr* manager, TfClientId client) override { return ActivateEx(manager, client, 0); }
    HRESULT STDMETHODCALLTYPE ActivateEx(ITfThreadMgr* manager, TfClientId client, DWORD) override {
        if (!manager || client == TF_CLIENTID_NULL) return E_INVALIDARG;
        if (manager_) return E_UNEXPECTED;
        const auto permission = activation_identity_allowed();
        if (FAILED(permission)) return permission;
        if (!dictionary_loaded_) {
            // Display-attribute-only COM instances never load a dictionary.
            try {
                configuration_ = capture_runtime_configuration();
                dictionary_ = runtime_dictionary(configuration_);
                engine_ = Engine(dictionary_, true, configuration_.broker ? InputProfile{} : runtime_input_profile(configuration_));
                engine_.set_numeric_candidate_keys(false);
                if (!configuration_.broker) {
                    candidate_settings_ = configuration_.dictionaries.settings.candidates;
                    ui_settings_ = configuration_.dictionaries.settings.ui;
                    tool_commands_ = configuration_.tools;
                }
                dictionary_loaded_ = true;
            }
            catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
            catch (...) { return E_FAIL; }
        }
        try {
            if (host_executable_.empty()) {
                wchar_t path[32768]{};
                const auto length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
                if (length && length < ARRAYSIZE(path)) host_executable_ = std::filesystem::path(path).filename().native();
            }
            // Container settings arrive later. Do not reserve OFF keys before exclusions are known.
            off_keys_enabled_ = !configuration_.broker && !off_keys_excluded(configuration_.dictionaries.settings, host_executable_);
        } catch (...) { return E_OUTOFMEMORY; }
        if (!configuration_.broker) {
            input_scope_policy_ = configuration_.dictionaries.settings.input_scope_policy;
            diagnostics_ = TsfDiagnosticLog::create(configuration_.dictionaries.settings.tsf_log, false);
        }
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::Activate, diagnostic_state());
        try {
            candidate_actions_ = std::make_shared<CandidateActions>();
            candidate_actions_->select = [this](std::size_t index, std::uint64_t revision) { select_candidate(index, revision); };
            candidate_actions_->interact = [this](std::uint64_t revision) {
                if (engine_.revision() == revision && inference_state_.pending) cancel_inference();
            };
            candidate_actions_->step = [this](int delta, std::uint64_t revision) { step_candidate(delta, revision); };
        } catch (...) { candidate_actions_.reset(); return E_OUTOFMEMORY; }
        manager_ = manager; client_ = client; key_foreground_ = true;
        auto hr = manager_.As(&keys_);
        if (SUCCEEDED(hr)) hr = keys_->AdviseKeyEventSink(client_, this, TRUE);
        if (FAILED(hr)) { candidate_actions_.reset(); keys_.Reset(); manager_.Reset(); client_ = TF_CLIENTID_NULL; return hr; }
        ComPtr<ITfSource> source;
        hr = manager_.As(&source);
        if (SUCCEEDED(hr)) hr = source->AdviseSink(IID_ITfThreadMgrEventSink,
            static_cast<ITfThreadMgrEventSink*>(this), &sink_cookie_);
        if (FAILED(hr)) { sink_cookie_ = TF_INVALID_COOKIE; Deactivate(); }
        if (SUCCEEDED(hr)) {
            display_attribute_atoms(input_atom_, converted_atom_);
            try {
                mode_actions_ = std::make_shared<ModeActions>();
                mode_actions_->change = [this](Mode mode) { change_mode(mode); };
                tool_launcher_ = std::make_shared<ToolLauncher>(tool_commands_);
                mode_actions_->tools_available = {tool_launcher_->available(ImeTool::Settings), tool_launcher_->available(ImeTool::Dictionary)};
                mode_actions_->open_tool = [launcher = tool_launcher_](ImeTool tool) { return launcher->open(tool); };
                input_mode_.Attach(new InputMode);
                connecting_mode_ = true;
                input_mode_->connect(manager_.Get(), client_, mode_actions_, engine_.mode(), ui_settings_.font);
                connecting_mode_ = false;
                apply_startup_mode();
                constexpr wchar_t description[] = L"nskkzime オン／オフ";
                kanji_preserved_ = SUCCEEDED(keys_->PreserveKey(client_, kanji_mode_key, &kanji_shortcut,
                                                               description, ARRAYSIZE(description) - 1));
                try {
                    if (const auto config = configuration_.broker ? std::nullopt : inference_config(configuration_)) {
                        // Report an unusable server now instead of failing each conversion.
                        // Read only its PE header; the server's ISA, not this DLL's, decides.
                        require_zenz_cpu(current_cpu_features(), zenz_server_cpu_contract(config->server));
                        inference_state_.configure(*config, [this](InferenceCompletion result) { receive_inference(std::move(result)); });
                        set_inference_status(this,L"推論: zenzを使用");
                    }
                } catch (const UnsupportedZenzCpu&) { set_inference_status(this,L"推論: CPU/OSがzenzの要件を満たしません。設定CLIの --check-cpu で確認できます。辞書入力を続けます"); }
                catch (...) { set_inference_status(this,L"推論: 起動できません。辞書入力を続けます"); }
            } catch (...) { Deactivate(); return E_OUTOFMEMORY; }
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Deactivate() override {
        composition_state_.cancel_start();
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::Deactivate, diagnostic_state());
        startup_mode_pending_ = false;
        mode_notice_.clear_focus();
        dismiss_mode_indicator();
        if (tool_launcher_) { tool_launcher_->close(); tool_launcher_.reset(); }
        mode_actions_.reset();
        auto mode = std::move(input_mode_); if (mode) mode->disconnect();
        if (kanji_preserved_ && keys_) keys_->UnpreserveKey(kanji_mode_key, &kanji_shortcut);
        kanji_preserved_ = false;
        candidate_actions_.reset();
        finish_composition(TsfReason::Deactivated); underline_.close();
        inference_state_.client.reset(); clear_inference_status(this);
        input_scope_policy_ = InputScopePolicy::Standard;
        if (keys_) keys_->UnadviseKeyEventSink(client_);
        if (manager_ && sink_cookie_ != TF_INVALID_COOKIE) {
            ComPtr<ITfSource> source;
            if (SUCCEEDED(manager_.As(&source))) source->UnadviseSink(sink_cookie_);
        }
        sink_cookie_ = TF_INVALID_COOKIE;
        keys_.Reset(); manager_.Reset(); client_ = TF_CLIENTID_NULL;
        eaten_keys_.reset(); reset_engine(TsfReason::Deactivated);
        paste_probe_.reset(); paste_down_ = false;
        cancel_quote(); quoted_keys_.reset(); quote_prefix_down_ = false;
        diagnostics_.reset();
        try { if (configuration_.broker) {
            engine_ = Engine(std::make_shared<MemoryDictionary>()); dictionary_.reset();
            dictionary_loaded_ = false; container_configured_ = container_rules_configured_ = false;
        } } catch (...) { /* Deactivation cannot unwind through COM. */ }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSetFocus(BOOL foreground) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::KeyFocus, diagnostic_state());
        trace_tsf(TsfEvent::KeyFocus, TsfReason::None, S_OK, foreground);
        key_foreground_ = foreground != FALSE;
        if (!foreground) {
            composition_state_.cancel_start();
            mode_notice_.clear_focus();
            dismiss_mode_indicator(); cancel_quote(); finish_composition(TsfReason::FocusLost);
        } else { apply_startup_mode(); configure_container(); show_focus_mode_indicator(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnTestKeyDown(ITfContext* context, WPARAM code, LPARAM parameter, BOOL* eaten) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::TestKeyDown, diagnostic_state(context));
        if (!eaten) return E_POINTER;
        *eaten = FALSE;
        paste_probe_.reset();
        if (plain_control_key(code, 'V') && (registration_paste_target(context) || repeating_paste(parameter))) {
            paste_probe_ = input_checkpoint();
            *eaten = TRUE;
            return S_OK;
        }
        // Visual cleanup also covers keys we pass through (notably IME-off
        // typing). It never consumes the key or advances the input engine.
        if (!mode_notice_.has_restriction()) dismiss_mode_indicator();
        if (!manager_ || !editable(context)) return S_OK;
        configure_container();
        const auto target = editing_context(context);
        if (target.Get() != context && !editable(target.Get())) return S_OK;
        context = target.Get();
        // Request one real callback so startup policy never mutates Windows
        // state during preflight, even when broker settings have just arrived.
        if (startup_mode_pending_) { *eaten = TRUE; return S_OK; }
        update_tsf_trace(diagnostic_state(context));
        if (off_key_callback_needed(code)) { *eaten = TRUE; return S_OK; }
        if (mode_key(code, engine_.outer_mode())) { *eaten = TRUE; return S_OK; }
        const auto key = service_key(context, code, parameter);
        if (key) {
            if (composition_state_.context && composition_state_.context.Get() != context) {
                try { auto fresh = engine_; fresh.reset(); *eaten = fresh.would_handle(*key); }
                catch (...) { return E_OUTOFMEMORY; }
            } else *eaten = engine_.would_handle(*key);
        }
        if (!*eaten && composition_state_.composition && finishes_before_key(code)) {
            // A native host can consume the first application key if it arrives
            // while still composing. Finish during the preflight and decline
            // the key. This lifecycle cleanup is idempotent; ordinary SKK key
            // probes never advance the engine or edit the document.
            finish_composition(TsfReason::Navigation, composition_state_.context.Get() == context ? TF_ES_ASYNCDONTCARE : TF_ES_ASYNC);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnKeyDown(ITfContext* context, WPARAM code, LPARAM parameter, BOOL* eaten) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::KeyDown, diagnostic_state(context));
        const KeyTiming timing;
        InputPhaseTiming setup(InputTimingPhase::KeySetup);
        if (!eaten) return E_POINTER;
        *eaten = FALSE;
        const auto paste_probe = std::exchange(paste_probe_, std::nullopt);
        if (plain_control_key(code, 'V') && (paste_probe || registration_paste_target(context) || repeating_paste(parameter))) {
            const bool repeat = repeating_paste(parameter);
            *eaten = TRUE; eaten_keys_.set('V'); paste_down_ = true;
            if (!repeat && registration_paste_target(context) && (!paste_probe || input_unchanged(*paste_probe)))
                paste_registration(context);
            return S_OK;
        }
        dismiss_mode_indicator();
        if (!manager_ || !editable(context)) return S_OK;
        configure_container();
        const ComPtr<ITfContext> origin(context);
        const auto resolved = editing_context(context);
        if (resolved.Get() != context && !editable(resolved.Get())) return S_OK;
        context = resolved.Get();
        apply_startup_mode();
        // Input already started: late broker settings must not reset its mode.
        startup_mode_pending_ = false;
        update_tsf_trace(diagnostic_state(context, origin.Get()));
        if (const auto handled = handle_off_key(context, code, parameter)) {
            *eaten = *handled;
            if (*handled && code < eaten_keys_.size()) eaten_keys_.set(code);
            return S_OK;
        }
        if (const auto mode = mode_key(code, engine_.outer_mode())) {
            if (!(parameter & (static_cast<LPARAM>(1) << 30))) change_mode(*mode, true, context);
            *eaten = TRUE; if (code < eaten_keys_.size()) eaten_keys_.set(code); return S_OK;
        }
        if (composition_state_.context && composition_state_.context.Get() != context) finish_composition(TsfReason::ContextChanged);
        const auto key = service_key(context, code, parameter);
        if (!key || !engine_.would_handle(*key)) return S_OK;
        setup.finish();
        try {
            const ComPtr<TextService> self(this);
            const ComPtr<ITfContext> target(context);
            const auto preview_revision = engine_.completion() ? engine_.revision() : 0;
            bool applied = false;
            InputPhaseTiming request(InputTimingPhase::EditRequest);
            const auto hr = request_edit(context, client_, TF_ES_SYNC | TF_ES_READWRITE,
                [self, target, origin, key, preview_revision, &applied](TfEditCookie cookie) {
                    update_tsf_trace(self->diagnostic_state(target.Get(), origin.Get()));
                    const InputPhaseTiming callback(InputTimingPhase::EditCallback);
                    for (;;) {
                        const auto it = std::find_if(self->pending_.begin(), self->pending_.end(), [&](const auto& item) {
                            return !item->done && item->context.Get() == target.Get();
                        });
                        if (it == self->pending_.end()) break;
                        // Host callbacks can replace the input and change the pending list.
                        const auto pending = *it;
                        const auto before = self->input_checkpoint();
                        const auto status = pending->finish(cookie);
                        if (FAILED(status) || !pending->done || !self->input_unchanged(before)) return status;
                    }
                    std::erase_if(self->pending_, [](const auto& pending) { return pending->done; });
                    if (self->composition_state_.composition) {
                        const auto checkpoint = self->input_checkpoint();
                        const bool valid = self->composition_state_.valid(cookie, checkpoint);
                        if (!self->input_unchanged(checkpoint)) return S_OK;
                        if (!valid) self->end_composition(cookie, TsfReason::InvalidBeforeKey);
                        else if (checkpoint.context.Get() == target.Get()) {
                            // A synchronous key can run before queued async edits.
                            // Valid input in this field supersedes its old null-focus notice.
                            self->cancel_focus_finish(TsfReason::FocusValidated);
                            ++self->focus_generation_;
                        }
                    }
                    if ((key->code == KeyCode::AcceptCompletion || key->code == KeyCode::NextCompletion ||
                         key->code == KeyCode::PreviousCompletion) && self->engine_.revision() != preview_revision) return S_OK;
                    return self->apply_key(target.Get(), cookie, self->candidates_.selection_key(*key, self->engine_), applied, origin.Get());
                });
            request.finish();
            update_tsf_trace(diagnostic_state(context, origin.Get()));
            trace_tsf(TsfEvent::KeyResult, FAILED(hr) ? TsfReason::EditRejected : TsfReason::None, hr, applied);
            // A refused synchronous session leaves both the key and engine untouched.
            if (SUCCEEDED(hr) && applied) {
                *eaten = TRUE;
                if (code < eaten_keys_.size()) eaten_keys_.set(code);
            }
        } catch (...) { return E_FAIL; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnTestKeyUp(ITfContext*, WPARAM code, LPARAM, BOOL* eaten) override {
        if (!eaten) return E_POINTER;
        *eaten = code < eaten_keys_.size() && (eaten_keys_.test(code) || quoted_keys_.test(code));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnKeyUp(ITfContext* context, WPARAM code, LPARAM, BOOL* eaten) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::KeyUp, diagnostic_state(context));
        if (!eaten) return E_POINTER;
        *eaten = code < eaten_keys_.size() && eaten_keys_.test(code);
        if (code < eaten_keys_.size()) { eaten_keys_.reset(code); quoted_keys_.reset(code); }
        if (code == 'Q') quote_prefix_down_ = false;
        if (code == 'V') { paste_down_ = false; paste_probe_.reset(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPreservedKey(ITfContext* context, REFGUID guid, BOOL* eaten) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::PreservedKey, diagnostic_state(context));
        if (!eaten) return E_POINTER;
        *eaten = FALSE;
        if (!manager_ || !editable(context)) return S_OK;
        const auto target = editing_context(context);
        if (target.Get() != context && !editable(target.Get())) return S_OK;
        if (kanji_preserved_ && guid == kanji_mode_key) {
            change_mode(engine_.outer_mode() == Mode::Latin ? Mode::Hiragana : Mode::Latin, true, target.Get());
            *eaten = TRUE;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnCompositionTerminated(TfEditCookie cookie, ITfComposition* composition) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::HostTerminated, diagnostic_state());
        trace_tsf(TsfEvent::HostTerminated, TsfReason::HostTermination, S_OK, diagnostics_ ? diagnostics_->identity(composition) : 0);
        if (!composition || CompositionSession::is_ending(composition)) return S_OK;
        // StartComposition may notify this sink before returning the new object.
        composition_state_.cancel_start();
        if (composition_state_.composition.Get() != composition) return S_OK;
        const auto checkpoint = input_checkpoint();
        try {
            ComPtr<ITfRange> range;
            if (SUCCEEDED(composition->GetRange(&range)) && range && input_unchanged(checkpoint)) {
                clear_display_attribute(checkpoint.context.Get(), cookie, range.Get());
            }
        } catch (...) { /* Do not allow a C++ exception to cross the COM boundary. */ }
        if (!input_unchanged(checkpoint)) return S_OK;
        detach_composition(); reset_engine(TsfReason::HostTermination);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnEndEdit(ITfContext* context, TfEditCookie cookie, ITfEditRecord*) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::EndEdit, diagnostic_state(context));
        if (context != composition_state_.context.Get() || !composition_state_.composition ||
            CompositionSession::is_ending(composition_state_.composition.Get())) return S_OK;
        const ComPtr<TextService> self(this);
        const auto validated = input_checkpoint();
        try {
            const bool valid = composition_state_.valid(cookie, validated);
            if (!input_unchanged(validated)) return S_OK;
            if (!valid) finish_composition(TsfReason::InvalidAfterEdit);
            else if (!composition_state_.reading_context) {
                composition_state_.reading_context = true;
                const auto checkpoint = input_checkpoint();
                clear_context_preview(this);
                suppress_candidate_text(cookie, checkpoint);
                if (!input_unchanged(checkpoint)) {
                    composition_state_.reading_context = false;
                    return S_OK;
                }
                ComPtr<ITfRange> range;
                const auto pending = inference_state_.pending;
                const bool preview = context_preview_enabled() && (engine_.stage() == Stage::Selecting || engine_.registering());
                if ((pending || preview) && SUCCEEDED(checkpoint.composition->GetRange(&range)) && range) {
                    // Legacy context consent was active only with a configured inference client.
                    const auto policy = !inference_state_.client && input_scope_policy_ == InputScopePolicy::Context
                        ? InputScopePolicy::Standard : input_scope_policy_;
                    auto text = surrounding_text(context, range.Get(), cookie, policy,
                        pending ? ScopePurpose::Inference : ScopePurpose::Preview);
                    // Property callbacks may deactivate or replace the composition.
                    if (input_unchanged(checkpoint)) {
                        if (pending && inference_state_.pending && pending->id == inference_state_.pending->id && text != pending->text) cancel_inference();
                        if (preview) publish_context_preview(this, std::move(text));
                    }
                } else if (pending && matches(*pending)) cancel_inference();
                composition_state_.reading_context = false;
            }
        }
        catch (...) {
            composition_state_.reading_context = false;
            if (input_unchanged(validated)) { clear_context_preview(this); finish_composition(TsfReason::Exception); }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnLayoutChange(ITfContext* context, TfLayoutCode code, ITfContextView* view) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::LayoutChange, diagnostic_state(context));
        if (context != composition_state_.context.Get() || !composition_state_.composition) return S_OK;
        const ComPtr<TextService> self(this);
        const auto before_layout = input_checkpoint();
        mode_notice_.restriction_layout(context, code, view);
        if (!input_unchanged(before_layout)) return S_OK;
        candidates_.invalidate_position();
        if (code == TF_LC_DESTROY) {
            cancel_inference();
            ++layout_generation_; layout_pending_ = false;
            clear_pending_pointer();
            candidates_.hide(); underline_.hide(); return S_OK;
        }
        if (layout_pending_) return S_OK;
        try {
            const auto generation = layout_generation_;
            layout_pending_ = true;
            const auto status = request_edit(context, client_, TF_ES_ASYNC | TF_ES_READ,
                [self, generation](TfEditCookie cookie) {
                    update_tsf_trace(self->diagnostic_state());
                    if (self->layout_generation_ != generation) return S_OK;
                    self->layout_pending_ = false;
                    const auto checkpoint = self->input_checkpoint();
                    if (checkpoint.composition) self->candidates_.locate(checkpoint.context.Get(), checkpoint.composition.Get(), cookie, checkpoint.session);
                    if (checkpoint.composition && self->input_unchanged(checkpoint)) self->locate_underline(cookie);
                    if (self->input_unchanged(checkpoint)) self->cancel_unshown_editor();
                    return S_OK;
                });
            if (FAILED(status)) layout_pending_ = false;
        } catch (...) { layout_pending_ = false; candidates_.hide(); underline_.hide(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo** output) override {
        return enum_display_attributes(output);
    }
    HRESULT STDMETHODCALLTYPE GetDisplayAttributeInfo(REFGUID guid, ITfDisplayAttributeInfo** output) override {
        return get_display_attribute(guid, output);
    }
    HRESULT STDMETHODCALLTYPE OnInitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnUninitDocumentMgr(ITfDocumentMgr* document) override {
        mode_notice_.remove_document(document);
        dismiss_mode_indicator();
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::DocumentUninit, diagnostic_state());
        const ComPtr<ITfContext> starting(composition_state_.starting_context());
        if (starting) {
            ComPtr<ITfDocumentMgr> owner;
            if (SUCCEEDED(starting->GetDocumentMgr(&owner)) && owner.Get() == document &&
                composition_state_.starting_context() == starting.Get()) composition_state_.cancel_start();
        }
        for (const auto& context : {composition_state_.context, composition_state_.origin}) {
            if (!context) continue;
            ComPtr<ITfDocumentMgr> owner;
            if (SUCCEEDED(context->GetDocumentMgr(&owner)) && owner.Get() == document) { finish_composition(TsfReason::DocumentRemoved); break; }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnSetFocus(ITfDocumentMgr* document, ITfDocumentMgr* previous) override {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::DocumentFocus, diagnostic_state());
        const ComPtr<TextService> self(this);
        const auto indicator_request = mode_notice_.request();
        const auto generation = ++focus_generation_;
        const auto quote_generation = quote_generation_;
        const auto current = composition_state_.composition;
        const auto session = composition_state_.session;
        trace_tsf(TsfEvent::DocumentFocus, TsfReason::None, S_OK,
                  diagnostics_ ? diagnostics_->identity(document) : 0, diagnostics_ ? diagnostics_->identity(previous) : 0, 0, false);
        ComPtr<ITfContext> context;
        const auto status = document ? document->GetTop(&context) : S_FALSE;
        trace_tsf(TsfEvent::DocumentTop, !context || FAILED(status) ? TsfReason::FocusUnavailable : TsfReason::None, status,
                  diagnostics_ ? diagnostics_->identity(context.Get()) : 0, diagnostics_ ? diagnostics_->identity(document) : 0, 0, document != nullptr);
        if (FAILED(status)) context.Reset();
        const auto top = context;
        context = editing_context(context.Get());
        auto snapshot = diagnostic_state();
        snapshot.context = diagnostics_ ? diagnostics_->identity(context.Get()) : 0; // Preserve a genuinely unresolved target.
        update_tsf_trace(snapshot);
        // GetTop/parent resolution can re-enter focus handling, accept a key or detach this session.
        if (generation != focus_generation_ || current.Get() != composition_state_.composition.Get() || session != composition_state_.session) {
            trace_tsf(TsfEvent::FocusResolved, TsfReason::Inactive, status, 0, 0, 0, document != nullptr); return S_OK;
        }
        if (composition_state_.starting_context() && composition_state_.starting_context() != context.Get())
            composition_state_.cancel_start();
        const bool focus_notice = indicator_request == mode_notice_.request();
        if (focus_notice) {
            mode_notice_.observe_focus(document, top.Get(), context.Get());
        }
        const auto focus_indicator_request = mode_notice_.request();
        if (quote_generation == quote_generation_ && quote_context_.Get() != context.Get()) cancel_quote();
        trace_tsf(TsfEvent::FocusResolved, context ? TsfReason::None : TsfReason::FocusUnavailable, status, 0, 0, 0, document != nullptr);
        if (composition_state_.context) {
            if (!context) defer_focus_finish();
            else if (composition_state_.context.Get() != context.Get()) finish_composition(TsfReason::ContextChanged);
            else cancel_focus_finish(TsfReason::FocusRestored);
        }
        if (!context) { mode_notice_.clear_focus(); }
        else if (focus_notice && focus_indicator_request == mode_notice_.request()) show_focus_mode_indicator();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPushContext(ITfContext* context) override {
        dismiss_mode_indicator();
        const auto indicator_request = mode_notice_.request();
        cancel_quote();
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::ContextPush, diagnostic_state(context));
        if (composition_state_.context || composition_state_.starting_context()) {
            const auto parent = editing_context(context); context = parent.Get();
            update_tsf_trace(diagnostic_state(context));
            if (composition_state_.starting_context() != context) composition_state_.cancel_start();
            if (composition_state_.context && composition_state_.context.Get() != context) finish_composition(TsfReason::ContextChanged);
        }
        if (indicator_request == mode_notice_.request()) show_focus_mode_indicator();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPopContext(ITfContext* context) override {
        dismiss_mode_indicator();
        const auto indicator_request = mode_notice_.request();
        cancel_quote();
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::ContextPop, diagnostic_state(context));
        // The parent compartment can already be gone when the origin is popped.
        if (composition_state_.starting_context() == context) composition_state_.cancel_start();
        if (composition_state_.context.Get() == context || composition_state_.origin.Get() == context) finish_composition(TsfReason::ContextPopped);
        if (indicator_request == mode_notice_.request()) show_focus_mode_indicator();
        return S_OK;
    }
private:
    bool registration_paste_target(ITfContext* origin) const noexcept {
        return origin && key_foreground_ && engine_.registering() && !engine_.forgetting() &&
            (origin == composition_state_.context.Get() || origin == composition_state_.origin.Get()) &&
            candidates_.presentation_available();
    }
    bool repeating_paste(LPARAM parameter) const noexcept {
        return paste_down_ && (parameter & (static_cast<LPARAM>(1) << 30));
    }
    void paste_registration(ITfContext* origin) noexcept {
        const ComPtr<TextService> self(this);
        const ComPtr<ITfContext> source(origin);
        const auto checkpoint = input_checkpoint();
        const auto focus = focus_generation_;
        const auto current = [&] {
            return focus == focus_generation_ && input_unchanged(checkpoint) && registration_paste_target(source.Get());
        };
        try {
            dismiss_mode_indicator();
            const auto validate = [&](TfEditCookie cookie) -> HRESULT {
                if (!current() || !editable(source.Get()) || editing_context(source.Get()) != checkpoint.context ||
                    (source != checkpoint.context && !editable(checkpoint.context.Get())) || !current()) return S_FALSE;
                const bool valid = composition_state_.valid(cookie, checkpoint);
                if (!current()) return S_FALSE;
                if (!valid) { finish_composition(TsfReason::InvalidBeforeKey); return S_FALSE; }
                Restriction restriction;
                if (suppress_candidate_text(cookie, checkpoint, &restriction) || !current()) return S_FALSE;
                return S_OK;
            };
            // Delayed clipboard rendering can call the host. Release the TSF lock
            // for that call, then validate the same draft and input scope again.
            const auto target = checkpoint.context.Get();
            const auto first = request_edit(target, client_, TF_ES_SYNC | TF_ES_READ, validate);
            if (first != S_OK || !current()) {
                if (FAILED(first) && current()) candidates_.show_paste_error(L"登録欄に貼り付けできません");
                return;
            }
            std::wstring clipboard;
            auto error = read_registration_clipboard(clipboard);
            std::u32string text;
            if (!error) {
                try { text = from_utf8(utf8_message(clipboard)); }
                catch (const std::invalid_argument&) { error = L"テキストの形式を読み取れません"; }
            }
            if (!current()) return;
            const auto applied = request_edit(target, client_, TF_ES_SYNC | TF_ES_READ, [&](TfEditCookie cookie) -> HRESULT {
                if (validate(cookie) != S_OK) return S_FALSE;
                if (error) { candidates_.show_paste_error(error); return S_OK; }
                switch (engine_.paste_registration(text)) {
                case RegistrationPaste::Appended:
                    cancel_focus_finish(TsfReason::FocusValidated);
                    cancel_inference(); clear_pending_pointer();
                    refresh_candidates(cookie);
                    break;
                case RegistrationPaste::Empty: candidates_.show_paste_error(L"貼り付けるテキストがありません"); break;
                case RegistrationPaste::InvalidText: candidates_.show_paste_error(L"改行や制御文字を含むテキストは登録できません"); break;
                case RegistrationPaste::TooLong: candidates_.show_paste_error(L"登録できるのは1024文字までです"); break;
                case RegistrationPaste::Inactive: break;
                }
                return S_OK;
            });
            if (FAILED(applied) && current()) candidates_.show_paste_error(L"登録欄に貼り付けできません");
        } catch (...) { /* A failed paste must never forward Ctrl+V to the application. */ }
    }
    bool off_mode() const noexcept { return !engine_.registering() && engine_.outer_mode() == Mode::Latin; }
    void cancel_quote() noexcept { ++quote_generation_; quote_context_.Reset(); }
    std::optional<Key> service_key(ITfContext* context, WPARAM code, LPARAM parameter) const {
        // Bootstrap publishes the profile and dictionaries together. Before it
        // arrives, leave text to the host rather than guessing SKK commands.
        if (configuration_.broker && !container_rules_configured_) return {};
        auto key = translate_key(code, parameter);
        if (composition_state_.context.Get() == context && engine_.completion() && candidates_.completion_visible(engine_.revision())) {
            if (plain_control_key(code, 'N')) return Key{KeyCode::AcceptCompletion};
            if (code == VK_TAB && !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
                !(GetKeyState(VK_LWIN) & 0x8000) && !(GetKeyState(VK_RWIN) & 0x8000))
                return Key{GetKeyState(VK_SHIFT) & 0x8000 ? KeyCode::PreviousCompletion : KeyCode::NextCompletion};
            if (ui_settings_.completion_period && key && key->code == KeyCode::Character && key->character == '.' &&
                !engine_.period_continues_romaji()) return Key{KeyCode::AcceptCompletion, '.'};
        }
        if (off_mode() && !off_keys_enabled_ && key && key->code == KeyCode::Hiragana) return {};
        return key;
    }
    bool off_key_callback_needed(WPARAM code) const {
        if (configuration_.broker && !container_rules_configured_) return false;
        return (code < quoted_keys_.size() && quoted_keys_.test(code)) ||
            (code == 'Q' && quote_prefix_down_) || quote_context_ ||
            (off_mode() && off_keys_enabled_ && plain_control_key(code, 'Q'));
    }
    std::optional<bool> handle_off_key(ITfContext* context, WPARAM code, LPARAM parameter) {
        if (configuration_.broker && !container_rules_configured_) return {};
        const bool repeat = (parameter & (static_cast<LPARAM>(1) << 30)) != 0;
        if (code < quoted_keys_.size() && quoted_keys_.test(code)) {
            if (repeat) return false;
            quoted_keys_.reset(code); // A new physical press also recovers from a missing key-up.
        }
        if (code == 'Q' && quote_prefix_down_) {
            if (repeat) return true;
            quote_prefix_down_ = false;
            eaten_keys_.reset(code);
        }
        if (quote_context_) {
            if (quote_context_.Get() != context || !off_mode() || !off_keys_enabled_) cancel_quote();
            else if (!modifier_key(code)) {
                cancel_quote();
                if (plain_control_key(code, 'Q') || plain_control_key(code, 'J')) {
                    // Decline the actual physical key, including its repeats and key-up.
                    quoted_keys_.set(code); eaten_keys_.reset(code);
                    return false;
                }
            }
        }
        if (off_mode() && off_keys_enabled_ && plain_control_key(code, 'Q')) {
            if (repeat) return false;
            ++quote_generation_; quote_context_ = context; quote_prefix_down_ = true;
            return true;
        }
        return {};
    }
    void apply_startup_mode() noexcept {
        if (!startup_mode_pending_) return;
        const auto remote = configuration_.broker ? container_configuration(dictionary_) : nullptr;
        if (configuration_.broker && !remote) return;
        const auto& settings = remote ? remote->configuration.settings : configuration_.dictionaries.settings;
        startup_mode_pending_ = false;
        if (settings.startup_ime_off) change_mode(Mode::Latin, false);
    }
    void configure_container() noexcept {
        try {
            if (!configuration_.broker) return;
            const auto remote = container_configuration(dictionary_);
            if (!remote || !dictionary_ || !dictionary_->ready()) return;
            if (!container_rules_configured_ && !composition_state_.composition && engine_.preedit().empty()) {
                const auto mode = engine_.outer_mode();
                engine_ = Engine(dictionary_, true, remote->input_profile); engine_.set_mode(mode); engine_.set_numeric_candidate_keys(false);
                container_rules_configured_ = true;
            }
            if (container_configured_) return;
            off_keys_enabled_ = !off_keys_excluded(remote->configuration.settings, host_executable_);
            input_scope_policy_ = remote->configuration.settings.input_scope_policy;
            diagnostics_ = TsfDiagnosticLog::create(remote->configuration.settings.tsf_log, in_app_container());
            candidate_settings_ = remote->configuration.settings.candidates;
            ui_settings_ = remote->configuration.settings.ui;
            if (input_mode_) input_mode_->set_font(ui_settings_.font);
            if (const auto config = inference_config(*remote)) {
                inference_state_.configure(*config, [this](InferenceCompletion result) { receive_inference(std::move(result)); });
                set_inference_status(this, L"推論: 補助プロセス経由でzenzを使用");
            }
            if (!in_app_container()) {
                tool_commands_ = tool_commands(remote->configuration.file,
                    remote->configuration.file.parent_path() / L"user-dictionary.nskkdb", remote->generation);
                tool_launcher_ = std::make_shared<ToolLauncher>(tool_commands_);
                if (mode_actions_) {
                    mode_actions_->tools_available = {tool_launcher_->available(ImeTool::Settings), tool_launcher_->available(ImeTool::Dictionary)};
                    mode_actions_->open_tool = [launcher = tool_launcher_](ImeTool tool) { return launcher->open(tool); };
                }
            }
            container_configured_ = true;
        } catch (...) { set_inference_status(this, L"推論: AppContainer設定を適用できません"); }
    }

    void cancel_inference() noexcept {
        if (inference_state_.cancel()) set_inference_status(this,L"推論: 入力状態が変わったため応答を破棄");
    }
    bool matches(const PendingInference& pending) const {
        return manager_ && inference_state_.matches(pending, input_checkpoint());
    }
    void receive_inference(InferenceCompletion result) noexcept {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::InferenceResult, diagnostic_state());
        if (!inference_state_.pending || result.id != inference_state_.pending->id) return;
        const auto id = result.id;
        try {
            const ComPtr<TextService> self(this); const auto pending = *inference_state_.pending;
            const auto hr = request_edit(pending.input.context.Get(),client_,TF_ES_ASYNC | TF_ES_READWRITE,
                [self,pending,result=std::move(result)](TfEditCookie cookie) {
                    update_tsf_trace(self->diagnostic_state(pending.input.context.Get()));
                    if (!self->matches(pending)) return S_OK;
                    const bool valid = editable(pending.input.context.Get()) && self->matches(pending) &&
                        self->composition_state_.valid(cookie, pending.input);
                    if (!self->matches(pending)) return S_OK;
                    if (!valid) { self->cancel_inference(); return S_OK; }
                    ComPtr<ITfRange> range;
                    const auto range_status = pending.input.composition->GetRange(&range);
                    if (!self->matches(pending)) return S_OK;
                    if (FAILED(range_status) || !range) { self->cancel_inference(); return S_OK; }
                    const auto text = surrounding_text(pending.input.context.Get(), range.Get(), cookie, self->input_scope_policy_);
                    if (!self->matches(pending)) return S_OK;
                    if (text != pending.text || !permits_personalization(text.permission)) { self->cancel_inference(); return S_OK; }
                    auto next = self->engine_; bool adjusted = false;
                    const bool timed_out = GetTickCount64() >= pending.deadline || result.status == InferenceStatus::Timeout;
                    if (!timed_out && result.status == InferenceStatus::Ok) {
                        // The text and input scope were checked under this same edit lock.
                        ScopedLearningRead permission([&] { return self->matches(pending) && permits_personalization(text.permission); });
                        adjusted = apply_inference_result(next,pending.plan,result.response,self->inference_state_.policy);
                    }
                    self->cancel_inference();
                    const bool fallback = pending.plan.purpose == InferencePurpose::Fallback ||
                        (pending.plan.purpose == InferencePurpose::LongReading && next.candidates().empty());
                    // Valid scores also retain evidence for learning when the
                    // threshold keeps the displayed order unchanged.
                    const bool changed = next.revision() != pending.input.revision || (fallback && next.resume_registration());
                    if (changed && next.registering()) {
                        self->candidates_.locate(pending.input.context.Get(), pending.input.composition.Get(), cookie, pending.input.session, true);
                        if (!self->input_unchanged(pending.input)) return S_OK;
                    }
                    if (changed) {
                        const auto status = self->apply(pending.input.context.Get(),cookie,U"",next);
                        if (status != S_OK) {
                            if (FAILED(status)) set_inference_status(self.Get(),L"推論: 応答を反映できません。現在の入力を維持します");
                            return S_OK;
                        }
                        self->engine_ = std::move(next);
                    }
                    const auto accepted = self->input_checkpoint();
                    if (changed) self->refresh_candidates(cookie);
                    if (pending.input.same_composition(accepted) && pending.text.available &&
                        pending.text.permission == InputPermission::Allowed && !pending.text.contains_unknown_scope)
                        self->log_current_input(cookie, accepted, pending.plan.request,
                            !timed_out && result.status == InferenceStatus::Ok ? &result.response : nullptr,
                            timed_out ? InferenceStatus::Timeout : result.status);
                    set_inference_status(self.Get(),adjusted ? (pending.plan.purpose == InferencePurpose::Rerank ? L"推論: 最良の辞書候補を先頭へ移動" : L"推論: 生成候補を反映") :
                        timed_out ? L"推論: 時間切れ。通常のSKK操作へ復帰" : L"推論: 現在の辞書候補または読みで継続");
                    return S_OK;
                });
            if (FAILED(hr) && matches(pending)) cancel_inference();
        } catch (...) { if (inference_state_.pending && inference_state_.pending->id == id) cancel_inference(); }
    }
    void dismiss_mode_indicator() noexcept { mode_notice_.dismiss(); }
    void publish_mode(ITfContext* target = nullptr) noexcept {
        mode_notice_.publish(input_mode_.Get(), engine_.mode(), target);
    }
    void show_focus_mode_indicator() noexcept {
        const ComPtr<TextService> self(this);
        mode_notice_.show_focus(*this);
    }
    void show_mode_indicator(ITfContext* target = nullptr) noexcept {
        const ComPtr<TextService> self(this);
        mode_notice_.show(*this, target);
    }
    ModeNoticeState mode_notice_state() const noexcept override {
        return {manager_, client_, ui_settings_, engine_.mode(), engine_.revision(), focus_generation_,
            key_foreground_, connecting_mode_, !engine_.registering() && !engine_.forgetting() &&
            engine_.stage() == Stage::Direct && engine_.pending_romaji_length() == 0};
    }
    void change_mode(Mode mode, bool notify = true, ITfContext* context = nullptr) noexcept {
        // Initial compartment synchronization is not an explicit mode choice.
        if (!connecting_mode_) startup_mode_pending_ = false;
        cancel_quote();
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::ModeChange, diagnostic_state());
        const ComPtr<TextService> self(this);
        if (!manager_) return;
        dismiss_mode_indicator();
        if (engine_.mode() != mode || engine_.registering()) {
            trace_tsf(TsfEvent::ModeChange, TsfReason::ModeChanged);
            finish_composition(TsfReason::ModeChanged); engine_.set_mode(mode);
            update_tsf_trace(diagnostic_state());
        }
        const auto revision = engine_.revision(), request = mode_notice_.request();
        publish_mode(context);
        if (notify && !connecting_mode_ && revision == engine_.revision() && request == mode_notice_.request())
            show_mode_indicator(context);
    }
    bool prepare_key_editor(ITfContext* target, TfEditCookie cookie) {
        const auto before_notice = input_checkpoint();
        candidates_.dismiss_notice();
        if (!input_unchanged(before_notice)) return false;
        // A destroyed or clipped view must not keep capturing registration
        // input while its own editor is hidden.
        if ((engine_.registering() || engine_.forgetting()) && !candidates_.presentation_available()) {
            const auto checkpoint = input_checkpoint();
            candidates_.locate(target, checkpoint.composition.Get(), cookie, checkpoint.session, true);
            if (!input_unchanged(checkpoint)) return false;
            cancel_unshown_editor();
        }
        return true;
    }
    struct Restriction {
        InputPermission permission = InputPermission::Unavailable;
        const wchar_t* action = nullptr;
        std::wstring message() const {
            return std::wstring(permission == InputPermission::Unavailable ?
                L"入力属性を確認できないため、" : L"保護された入力欄のため、") + action;
        }
    };
    struct KeyPersistence {
        bool starting_registration = false, starting_forget = false;
        ScopePurpose purpose = ScopePurpose::Learning;
        InputPermission permission = InputPermission::Unavailable;
        ComPtr<ITfRange> write_range;
        bool allowed() const { return permits_personalization(permission); }
        bool blocked_registration() const { return starting_registration && !allowed(); }
        const wchar_t* reason() const {
            return permission == InputPermission::Unavailable ? L"変換範囲の入力属性を確認できません" : L"パスワードまたはプライベート入力欄";
        }
    };
    std::optional<KeyPersistence> prepare_key_persistence(ITfContext* target, TfEditCookie cookie,
            const InputCheckpoint& checkpoint, const Result& result, Engine& next) {
        KeyPersistence persistence;
        persistence.starting_registration = next.registration_depth() > engine_.registration_depth();
        persistence.starting_forget = next.forgetting() && !engine_.forgetting() && next.forget_target().has_value();
        const bool writing = result.learning || result.rerank_learning || result.forgetting ||
            (ui_settings_.dynamic_completion && !result.katakana_reading.empty());
        if (!writing && !persistence.starting_registration && !persistence.starting_forget) return persistence;
        if (persistence.starting_registration || result.registration) persistence.purpose = ScopePurpose::Registration;
        else if (persistence.starting_forget || result.forgetting) persistence.purpose = ScopePurpose::Forget;
        const ScopeCheck check{persistence.purpose, writing ? ScopeTiming::BeforeCommit : ScopeTiming::Check};
        const auto range = composition_range(checkpoint.composition.Get(), check);
        persistence.permission = input_permission(target, range.Get(), cookie, input_scope_policy_, check);
        // Commit can end or shift the composition. Keep the original span for the final scope check.
        if (writing && persistence.allowed()) {
            const auto hr = range->Clone(&persistence.write_range);
            if (FAILED(hr) || !persistence.write_range) {
                persistence.permission = InputPermission::Unavailable;
                ScopeTrace trace{check, ScopeStep::Clone};
                trace.permission = persistence.permission;
                trace_input_scope(trace, hr);
            }
        }
        // Property callbacks can end or replace the composition while answering.
        if (!input_unchanged(checkpoint)) return {};
        if (persistence.starting_registration && !persistence.allowed()) next.abandon_registration();
        if (persistence.starting_forget && !persistence.allowed()) next.cancel_forgetting();
        return persistence;
    }
    struct KeyInference {
        explicit KeyInference(InferenceSession& session) : session(session) {}
        ~KeyInference() {
            if (deadline && plan && session.client) session.client->discard_deferred(plan->request.id);
        }
        InferenceSession& session;
        ULONGLONG deadline = 0;
        std::optional<PlannedInference> plan;
        std::optional<SurroundingText> text;
        std::optional<std::pair<InferenceRequest, InferenceResponse>> scored;
        Restriction restriction;
        bool promoted = false, log_scored = false;
    };
    bool prepare_key_inference(ITfContext* target, TfEditCookie cookie, const InputCheckpoint& checkpoint,
            bool was_pending, const Result& result, Engine& next, KeyInference& inference) {
        inference.plan = inference_state_.client && !was_pending ? plan_inference(engine_, next, result, inference_state_.policy) : std::nullopt;
        if (!inference.plan) return true;
        const auto range = composition_range(checkpoint.composition.Get(), {ScopePurpose::Inference});
        // Only synchronous scoring needs text before the host edit.
        const bool score = inference.plan->purpose == InferencePurpose::Rerank && inference_state_.policy.rerank_wait_ms;
        if (score) inference.text = surrounding_text(target, range.Get(), cookie, input_scope_policy_);
        const auto permission = score ? inference.text->permission :
            input_permission(target, range.Get(), cookie, input_scope_policy_, {ScopePurpose::Inference});
        if (!input_unchanged(checkpoint)) return false;
        if (!permits_personalization(permission)) {
            inference.plan.reset();
            inference.restriction = {permission, L"推論を省略しました"};
            set_inference_status(this, permission == InputPermission::Unavailable ?
                L"推論: 入力属性を確認できないため送信しません" : L"推論: 保護された入力欄のため送信しません");
            return true;
        }
        next.defer_registration();
        if (inference.plan->purpose != InferencePurpose::Rerank) next.note_generation_attempt();
        return true;
    }
    void score_key_inference(Engine& next, KeyInference& inference) {
        // Like skk-zenz, score before the first candidate is shown so the list
        // never reorders under the user. Too slow: fall back to the async path.
        if (!inference.plan || !inference.text) return;
        std::optional<InferenceResponse> response;
        try { response = inference_state_.score_now(*inference.plan, *inference.text, inference.deadline); }
        catch (...) { /* A local dispatch failure can still use ordinary dictionary order. */ }
        if (!response) return;
        inference.promoted = apply_inference_result(next, *inference.plan, *response, inference_state_.policy);
        inference.log_scored = inference.text->available && inference.text->permission == InputPermission::Allowed && !inference.text->contains_unknown_scope;
        inference.scored.emplace(std::move(inference.plan->request), std::move(*response));
        inference.plan.reset(); inference.text.reset();
    }
    void persist_key_result(const Result& result, const KeyPersistence& persistence) {
        if (ui_settings_.dynamic_completion && persistence.allowed() && dictionary_)
            dictionary_->remember_completion(result);
        if (result.forgetting && persistence.allowed() && dictionary_ && dictionary_->forget(*result.forgetting))
            engine_.forget_registration(*result.forgetting);
        if (result.learning && persistence.allowed()) {
            if (dictionary_) dictionary_->learn(*result.learning);
            if (result.registration) engine_.remember_registration(*result.learning);
        } else if (result.learning || ((result.forgetting || persistence.starting_registration || persistence.starting_forget) && !persistence.allowed())) {
            if (dictionary_) dictionary_->skipped(persistence.reason());
        }
        if (result.rerank_learning && dictionary_) {
            if (persistence.allowed()) dictionary_->learn_rerank(*result.rerank_learning);
            else dictionary_->skipped(persistence.reason());
        }
    }
    void log_current_input(TfEditCookie cookie, const InputCheckpoint& accepted, const InferenceRequest& request,
            const InferenceResponse* response, InferenceStatus status) noexcept {
        try {
            if (!inference_state_.client || !inference_state_.client->input_log_enabled() ||
                !accepted.composition || !input_unchanged(accepted)) return;
            const auto generation = inference_state_.generation;
            ComPtr<ITfRange> range;
            if (FAILED(accepted.composition->GetRange(&range)) || !range || !input_unchanged(accepted)) return;
            const auto text = surrounding_text(accepted.context.Get(), range.Get(), cookie, input_scope_policy_, ScopePurpose::InputLog);
            if (text.available && text.permission == InputPermission::Allowed && !text.contains_unknown_scope &&
                text.before == request.left && text.after == request.right && input_unchanged(accepted) &&
                inference_state_.generation == generation && inference_state_.client)
                inference_state_.client->record_input(request, response, status);
        } catch (...) { /* Logging must not affect an accepted edit. */ }
    }
    void report_key_score(TfEditCookie cookie, const InputCheckpoint& accepted, const KeyInference& inference) {
        if (!inference.scored) return;
        set_inference_status(this, inference.promoted ? L"推論: 表示前の採点で最良の辞書候補を先頭へ移動" : L"推論: 表示前に採点し、辞書候補の順位を維持");
        if (inference.log_scored)
            log_current_input(cookie, accepted, inference.scored->first, &inference.scored->second, InferenceStatus::Ok);
    }
    void publish_key_mode(ITfContext* target, bool mode_changed, std::uint64_t accepted_revision, std::uint64_t indicator_request) {
        // Inner registration input has its own modes. Keep Windows open
        // until the outer editor is completed or explicitly abandoned.
        if (input_mode_ && !engine_.registering()) {
            const InputPhaseTiming mode(InputTimingPhase::ModeSync);
            publish_mode(target);
        }
        if (mode_changed && engine_.revision() == accepted_revision && mode_notice_.request() == indicator_request)
            show_mode_indicator(target);
    }
    void submit_key_inference(KeyInference& inference, const InputCheckpoint& accepted, TfEditCookie cookie) {
        if (!inference.plan || !inference_state_.client || !accepted.composition || engine_.registering()) return;
        try {
            const auto range = composition_range(accepted.composition.Get(), {ScopePurpose::Inference});
            if (!input_unchanged(accepted)) return;
            auto text = surrounding_text(accepted.context.Get(), range.Get(), cookie, input_scope_policy_);
            if (!input_unchanged(accepted) || !inference_state_.client) return;
            if (!permits_personalization(text.permission)) {
                inference.restriction = {text.permission, L"推論を省略しました"};
                return;
            }
            // A slow synchronous score already used the earlier context.
            if (inference.deadline && text != *inference.text) return;
            if (!inference_state_.submit(std::move(*inference.plan), std::move(text), accepted, inference.deadline)) return;
            inference.deadline = 0;
            set_inference_status(this, inference_state_.pending->text.before.empty() && inference_state_.pending->text.after.empty()
                ? L"推論: 応答待ち（周辺本文なし）" : L"推論: 応答待ち（周辺本文あり）");
        } catch (...) { set_inference_status(this, L"推論: 要求を開始できません。Spaceで通常のSKK操作へ復帰"); }
    }
    bool personal_lookup_allowed(const InputCheckpoint& checkpoint, TfEditCookie cookie) const {
        if (!input_unchanged(checkpoint)) return false;
        const auto permission = composition_permission(checkpoint.context.Get(), checkpoint.composition.Get(), cookie,
                                                       input_scope_policy_, ScopePurpose::Lookup);
        return permits_personalization(permission) && input_unchanged(checkpoint);
    }
    HRESULT apply_key(ITfContext* target, TfEditCookie cookie, Key key, bool& applied, ITfContext* origin = nullptr) {
        if (!prepare_key_editor(target, cookie)) return S_OK;
        const auto checkpoint = input_checkpoint();
        const bool cycling = key.code == KeyCode::NextCompletion || key.code == KeyCode::PreviousCompletion;
        if ((cycling || key.code == KeyCode::AcceptCompletion) &&
            (!personal_lookup_allowed(checkpoint, cookie) || !candidates_.completion_visible(checkpoint.revision))) {
            if (!input_unchanged(checkpoint)) return S_OK;
            candidates_.close();
            if (key.character != '.' || !input_unchanged(checkpoint)) return S_OK;
            key = {KeyCode::Character, '.'};
        }
        InputPhaseTiming core(InputTimingPhase::Core);
        auto next = engine_;
        ScopedLearningRead permission([&] { return personal_lookup_allowed(checkpoint, cookie); });
        const auto result = next.handle(key);
        core.finish();
        if (!result.consumed || !input_unchanged(checkpoint)) return S_OK;
        if (cycling) {
            // Only the preview changes. Keep the host range and selection untouched.
            engine_ = std::move(next);
            applied = true;
            refresh_candidates(cookie);
            return S_OK;
        }
        const bool was_pending = inference_state_.pending.has_value();
        auto persistence = prepare_key_persistence(target, cookie, checkpoint, result, next);
        if (!persistence) return S_OK;
        if (key.code == KeyCode::AcceptCompletion && (!persistence->allowed() || !candidates_.completion_visible(checkpoint.revision))) {
            candidates_.close();
            return S_OK;
        }
        KeyInference inference(inference_state_);
        if (!prepare_key_inference(target, cookie, checkpoint, was_pending, result, next, inference)) return S_OK;
        score_key_inference(next, inference);
        if (!input_unchanged(checkpoint)) return S_OK;
        auto visibility = candidate_visibility_;
        if (next.registering() || next.forgetting() || persistence->blocked_registration()) {
            // Capture layout before changing a candidate back into the reading.
            // This also works with a delayed candidate list or a dictionary miss.
            candidates_.locate(target, checkpoint.composition.Get(), cookie, checkpoint.session, true);
            if (!input_unchanged(checkpoint) || composition_state_.context.Get() != target) return S_OK;
        }
        const auto status = apply(target, cookie, result.committed, next);
        if (FAILED(status)) return status;
        if (status == S_FALSE) { applied = true; return S_OK; }
        const bool mode_changed = engine_.mode() != next.mode();
        if (!inference.deadline || !inference.plan) cancel_inference();
        visibility.advance(key, result, next);
        candidate_visibility_ = visibility;
        clear_pending_pointer();
        engine_ = std::move(next); applied = true;
        const auto accepted = input_checkpoint();
        const auto indicator_request = mode_notice_.request();
        if (origin && composition_state_.composition && composition_state_.context.Get() == target) composition_state_.origin = origin;
        update_tsf_trace(diagnostic_state(target, origin));
        trace_tsf(TsfEvent::StateAccepted);
        if (persistence->write_range && persistence->allowed()) {
            persistence->permission = input_permission(target, persistence->write_range.Get(), cookie, input_scope_policy_,
                {persistence->purpose, ScopeTiming::AfterCommit});
            if (!input_unchanged(accepted)) return S_OK;
        }
        persist_key_result(result, *persistence);
        Restriction restriction;
        refresh_candidates(cookie, {}, &restriction, !result.conversion_started && !inference.plan);
        if (checkpoint.same_composition(accepted)) report_key_score(cookie, accepted, inference);
        publish_key_mode(target, mode_changed, accepted.revision, indicator_request);
        if (input_unchanged(accepted) && checkpoint.same_composition(accepted)) submit_key_inference(inference, accepted, cookie);
        if (!input_unchanged(accepted)) return status;
        if (!persistence->allowed() && (persistence->starting_registration || result.registration))
            restriction = {persistence->permission, L"単語登録を中止しました"};
        else if (!persistence->allowed() && (persistence->starting_forget || result.forgetting))
            restriction = {persistence->permission, L"学習語の削除を中止しました"};
        else if (!restriction.action && !persistence->allowed() && (result.learning || result.rerank_learning) &&
                 dictionary_ && dictionary_->registration_allowed())
            restriction = {persistence->permission, L"学習を省略しました"};
        if (!restriction.action) restriction = inference.restriction;
        if (restriction.action) show_restriction(target, cookie, accepted, restriction, persistence->blocked_registration());
        return status;
    }
    void show_restriction(ITfContext* target, TfEditCookie cookie, const InputCheckpoint& accepted,
                          const Restriction& restriction, bool registration) noexcept {
        try {
            const auto message = restriction.message();
            const auto focus = focus_generation_;
            const bool shown = mode_notice_.show(*this, target, message, !accepted.composition);
            // Retain the existing registration notice on hosts that only expose the composition anchor.
            if (!shown && registration && key_foreground_ && focus == focus_generation_ && input_unchanged(accepted))
                refresh_candidates(cookie, message);
        } catch (...) { /* A notification must not affect an accepted key. */ }
    }
    void clear_pending_pointer() noexcept {
        ++selection_request_;
        pending_pointer_ = PendingPointer::None;
        pending_step_ = 0;
        pending_step_revision_ = 0;
    }
    HRESULT apply_step(ITfContext* target, TfEditCookie cookie, int steps) {
        if (!steps || engine_.forgetting() || engine_.input_stage() != Stage::Selecting) return S_OK;
        if (!prepare_key_editor(target, cookie)) return S_OK;
        const auto count = engine_.candidates().size();
        if (count <= 1) return S_OK;
        const auto current = static_cast<long long>(engine_.candidate_index());
        const auto destination = std::clamp<long long>(current + steps, 0, static_cast<long long>(count - 1));
        const auto diff = static_cast<int>(destination - current);
        if (!diff) return S_OK;
        auto next = engine_;
        const Key single = diff > 0 ? Key{KeyCode::Space} : Key{KeyCode::Character, 'x'};
        const auto checkpoint = input_checkpoint();
        ScopedLearningRead permission([&] { return personal_lookup_allowed(checkpoint, cookie); });
        for (int i = 0; i < std::abs(diff); ++i) {
            const auto result = next.handle(single);
            if (!result.consumed || !input_unchanged(checkpoint)) return S_OK;
        }
        const auto status = apply(target, cookie, U"", next);
        if (status != S_OK) return status;
        cancel_inference();
        engine_ = std::move(next);
        update_tsf_trace(diagnostic_state(target));
        trace_tsf(TsfEvent::StateAccepted);
        refresh_candidates(cookie);
        return status;
    }
    void step_candidate(int delta, std::uint64_t revision) noexcept {
        if (!delta || pending_pointer_ == PendingPointer::Click || !manager_ || !composition_state_.composition || !composition_state_.context ||
            engine_.revision() != revision || engine_.forgetting() || engine_.input_stage() != Stage::Selecting) return;
        const auto count = engine_.candidates().size();
        if (count <= 1) return;
        const auto current = static_cast<long long>(engine_.candidate_index());
        const auto max_index = static_cast<long long>(count - 1);
        if (pending_pointer_ == PendingPointer::Step && pending_step_revision_ == revision) {
            const auto destination = std::clamp<long long>(current + pending_step_ + delta, 0, max_index);
            pending_step_ = static_cast<int>(destination - current);
            return;
        }
        const auto destination = std::clamp<long long>(current + delta, 0, max_index);
        const auto initial_step = static_cast<int>(destination - current);
        if (!initial_step) return;
        cancel_inference();
        const auto request = ++selection_request_;
        pending_pointer_ = PendingPointer::Step;
        pending_step_ = initial_step;
        pending_step_revision_ = revision;
        try {
            const ComPtr<TextService> self(this);
            const auto checkpoint = input_checkpoint();
            const auto status = request_edit(checkpoint.context.Get(), client_, TF_ES_ASYNC | TF_ES_READWRITE,
                [self, checkpoint, request](TfEditCookie cookie) {
                    update_tsf_trace(self->diagnostic_state(checkpoint.context.Get()));
                    if (self->selection_request_ != request) return S_OK;
                    const int steps = std::exchange(self->pending_step_, 0);
                    self->pending_pointer_ = PendingPointer::None;
                    self->pending_step_revision_ = 0;
                    if (!steps || !self->input_unchanged(checkpoint) || self->engine_.input_stage() != Stage::Selecting ||
                        !editable(checkpoint.context.Get())) return S_OK;
                    if (!self->input_unchanged(checkpoint)) return S_OK;
                    const bool valid = self->composition_state_.valid(cookie, checkpoint);
                    if (!self->input_unchanged(checkpoint)) return S_OK;
                    if (!valid) { self->end_composition(cookie, TsfReason::InvalidCandidateSelection); return S_OK; }
                    return self->apply_step(checkpoint.context.Get(), cookie, steps);
                });
            if (FAILED(status) && selection_request_ == request) clear_pending_pointer();
        } catch (...) { if (selection_request_ == request) clear_pending_pointer(); }
    }
    void select_candidate(std::size_t index, std::uint64_t revision) noexcept {
        TsfDiagnosticScope diagnostic(diagnostics_, TsfEvent::CandidateSelect, diagnostic_state());
        if (pending_pointer_ == PendingPointer::Click || !manager_ || !composition_state_.composition || !composition_state_.context ||
            engine_.revision() != revision || engine_.forgetting() || engine_.input_stage() != Stage::Selecting || index >= engine_.candidates().size()) return;
        cancel_inference();
        const auto request = ++selection_request_;
        pending_pointer_ = PendingPointer::Click;
        pending_step_ = 0;
        pending_step_revision_ = 0;
        try {
            const ComPtr<TextService> self(this);
            const auto checkpoint = input_checkpoint();
            const auto status = request_edit(checkpoint.context.Get(), client_, TF_ES_ASYNC | TF_ES_READWRITE,
                [self, checkpoint, index, request](TfEditCookie cookie) {
                    update_tsf_trace(self->diagnostic_state(checkpoint.context.Get()));
                    if (self->selection_request_ != request) return S_OK;
                    self->pending_pointer_ = PendingPointer::None;
                    if (!self->input_unchanged(checkpoint) || self->engine_.input_stage() != Stage::Selecting ||
                        !editable(checkpoint.context.Get())) return S_OK;
                    if (!self->input_unchanged(checkpoint)) return S_OK;
                    const bool valid = self->composition_state_.valid(cookie, checkpoint);
                    if (!self->input_unchanged(checkpoint)) return S_OK;
                    if (!valid) { self->end_composition(cookie, TsfReason::InvalidCandidateSelection); return S_OK; }
                    bool applied = false;
                    return self->apply_key(checkpoint.context.Get(), cookie, {KeyCode::SelectCandidate, 0, index}, applied);
                });
            if (FAILED(status) && selection_request_ == request) clear_pending_pointer();
        } catch (...) { if (selection_request_ == request) clear_pending_pointer(); }
    }
    bool suppress_candidate_text(TfEditCookie cookie, const InputCheckpoint& checkpoint, Restriction* restriction = nullptr) {
        if (engine_.completion()) {
            if (personal_lookup_allowed(checkpoint, cookie)) return false;
            if (input_unchanged(checkpoint)) candidates_.close();
            return true;
        }
        const bool editor = engine_.registering() || engine_.forgetting();
        if (!editor && engine_.stage() != Stage::Selecting) { candidate_restriction_reported_ = false; return false; }
        const auto permission = composition_permission(checkpoint.context.Get(), checkpoint.composition.Get(), cookie,
                                                       input_scope_policy_, ScopePurpose::Candidates);
        if (!input_unchanged(checkpoint)) return true;
        if (permits_personalization(permission) || (permission == InputPermission::Private && !editor)) {
            candidate_restriction_reported_ = false;
            return false;
        }
        if (!editor && restriction && !candidate_restriction_reported_ && candidate_visibility_.visible(candidate_settings_)) {
            *restriction = {permission, L"候補一覧を非表示にしました"};
            candidate_restriction_reported_ = true;
        }
        candidates_.close();
        if (editor && input_unchanged(checkpoint)) {
            const bool registration = engine_.registering();
            if (registration) engine_.abandon_registration();
            else engine_.cancel_forgetting();
            // The deliberate cancellation advances the revision. Present its reason
            // here, while this field still owns the accepted key and composition.
            if (restriction) show_restriction(checkpoint.context.Get(), cookie, input_checkpoint(),
                {permission, registration ? L"単語登録を中止しました" : L"学習語の削除を中止しました"}, registration);
        }
        return true;
    }
    void refresh_candidates(TfEditCookie cookie, std::wstring_view notice = {}, Restriction* restriction = nullptr,
                            bool offer_completion = false) noexcept {
        const InputPhaseTiming timing(InputTimingPhase::Candidates);
        const auto checkpoint = input_checkpoint();
        if (notice.empty() && suppress_candidate_text(cookie, checkpoint, restriction)) return;
        if (offer_completion && ui_settings_.dynamic_completion && engine_.can_complete() &&
            checkpoint.composition && dictionary_ && dictionary_->registration_allowed()) {
            try {
                if (personal_lookup_allowed(checkpoint, cookie)) engine_.refresh_completion();
            } catch (...) { /* An optional preview must never fail an accepted edit. */ }
            if (!input_unchanged(checkpoint)) return;
        }
        candidates_.update(manager_.Get(), checkpoint.context.Get(), engine_, candidate_actions_,
            candidate_visibility_.visible(candidate_settings_), candidate_settings_.keys, notice, ui_settings_.font, ui_settings_.show_input_mode);
        if (!input_unchanged(checkpoint)) return;
        candidates_.locate(checkpoint.context.Get(), checkpoint.composition.Get(), cookie, checkpoint.session);
        if (!input_unchanged(checkpoint)) return;
        locate_underline(cookie);
        if (input_unchanged(checkpoint)) cancel_unshown_editor();
    }
    // Common EDIT's full parent permits direct editing but does not paint
    // display attributes. Underline the host's own text in their place.
    void locate_underline(TfEditCookie cookie) noexcept {
        const auto& state = composition_state_;
        if (!state.composition || !state.origin || state.origin.Get() == state.context.Get()) { underline_.hide(); return; }
        underline_.locate(state.context.Get(), state.composition.Get(), cookie,
            engine_.stage() == Stage::Selecting && !engine_.registering() ? UnderlineStyle::Converted : UnderlineStyle::Reading);
    }
    void cancel_unshown_editor() noexcept {
        if (engine_.forgetting() && !candidates_.presentation_available()) {
            engine_.cancel_forgetting(); candidates_.close();
        }
        if (engine_.registering() && !candidates_.presentation_available()) {
            // The host text is still the outer reading. Never capture more keys
            // in an editor the user cannot see, even when popup creation fails.
            engine_.abandon_registration(); candidates_.close();
        }
    }
    InputCheckpoint input_checkpoint() const { return composition_state_.checkpoint(engine_.revision()); }
    bool input_unchanged(const InputCheckpoint& checkpoint) const {
        return manager_ && checkpoint.matches(input_checkpoint());
    }
    void cancel_focus_finish(TsfReason reason) noexcept {
        if (!focus_pending_) return;
        trace_tsf(TsfEvent::FocusCancelled, reason, S_OK, focus_request_);
        ++focus_request_; focus_pending_ = false;
    }
    bool focus_finish_current(std::uint64_t request, const InputCheckpoint& checkpoint) const noexcept {
        return focus_pending_ && focus_request_ == request && manager_ && checkpoint.same_composition(input_checkpoint());
    }
    void defer_focus_finish() noexcept {
        if (focus_pending_ || !manager_ || !composition_state_.context || !composition_state_.composition) return;
        const auto checkpoint = input_checkpoint();
        const auto request = ++focus_request_; focus_pending_ = true;
        trace_tsf(TsfEvent::FocusDeferred, TsfReason::FocusUnavailable, S_OK, request, 0);
        try {
            const ComPtr<TextService> self(this);
            const auto status = request_edit(checkpoint.context.Get(), client_, TF_ES_ASYNC | TF_ES_READWRITE,
                [self, checkpoint, request](TfEditCookie) {
                    update_tsf_trace(self->diagnostic_state(checkpoint.context.Get()));
                    if (!self->focus_finish_current(request, checkpoint)) {
                        trace_tsf(TsfEvent::FocusDeferred, TsfReason::Inactive, S_OK, request, 3); return S_OK;
                    }
                    self->focus_pending_ = false;
                    trace_tsf(TsfEvent::FocusDeferred, TsfReason::FocusUnavailable, S_OK, request, 1);
                    // Decide at this async opportunity, then use the existing detached
                    // cleanup so host re-entry cannot redirect it into a new field.
                    self->finish_composition(TsfReason::FocusUnavailable);
                    return S_OK;
                });
            if (FAILED(status) && focus_finish_current(request, checkpoint)) {
                trace_tsf(TsfEvent::FocusDeferred, TsfReason::EditRejected, status, request, 2);
                finish_composition(TsfReason::FocusUnavailable);
            }
        } catch (...) {
            if (focus_finish_current(request, checkpoint)) finish_composition(TsfReason::Exception);
        }
    }
    void detach_composition() noexcept override {
        trace_tsf(TsfEvent::DetachComposition);
        const auto notice_request = mode_notice_.request();
        cancel_focus_finish(TsfReason::Inactive); ++focus_generation_;
        candidate_visibility_.reset();
        candidate_restriction_reported_ = false;
        ++composition_state_.session; cancel_inference();
        clear_context_preview(this);
        ++layout_generation_; layout_pending_ = false;
        clear_pending_pointer();
        candidates_.close(); underline_.hide();
        composition_state_.release_context();
        if (mode_notice_.request() == notice_request && mode_notice_.has_restriction()) mode_notice_.dismiss();
        update_tsf_trace(diagnostic_state());
    }
    void end_composition(TfEditCookie cookie, TsfReason reason) noexcept override {
        const auto checkpoint = input_checkpoint();
        composition_state_.end(cookie);
        if (!input_unchanged(checkpoint)) return;
        detach_composition(); reset_engine(reason);
    }
    HRESULT apply(ITfContext* context, TfEditCookie cookie, std::u32string_view committed, Engine& next) {
        return composition_state_.apply(context, cookie, committed, next, *this,
            {this, this, this}, input_atom_, converted_atom_);
    }
    void finish_composition(TsfReason reason, DWORD scheduling = TF_ES_ASYNC) noexcept {
        trace_tsf(TsfEvent::FinishComposition, reason);
        cancel_focus_finish(reason);
        try {
            if (!composition_state_.composition || !composition_state_.context) { reset_engine(reason); return; }
            auto pending = std::make_shared<PendingComposition>();
            pending->composition = composition_state_.composition; pending->context = composition_state_.context;
            pending->session = composition_state_.session;
            std::erase_if(pending_, [](const auto& item) { return item->done; });
            pending_.push_back(pending);
            // Detach before scheduling: this session must never operate on a new input field.
            detach_composition(); reset_engine(reason);
            const auto status = request_edit(pending->context.Get(), client_, scheduling | TF_ES_READWRITE,
                [pending](TfEditCookie cookie) { return pending->finish(cookie); });
            if (FAILED(status)) std::erase(pending_, pending);
        } catch (...) { detach_composition(); reset_engine(TsfReason::Exception); }
    }
    TsfTraceState diagnostic_state(ITfContext* target = nullptr, ITfContext* origin = nullptr) noexcept {
        if (!diagnostics_) return {};
        TsfTraceState state;
        state.context = diagnostics_->identity(target ? target : composition_state_.context.Get());
        state.origin = diagnostics_->identity(origin ? origin : composition_state_.origin.Get());
        state.owner_context = diagnostics_->identity(composition_state_.context.Get());
        state.composition = diagnostics_->identity(composition_state_.composition.Get());
        state.session = composition_state_.session; state.revision = engine_.revision();
        state.stage = static_cast<unsigned>(engine_.stage()); state.mode = static_cast<unsigned>(engine_.mode());
        state.pending = engine_.pending_romaji_length(); state.reading = engine_.reading_length(); state.okuri = engine_.okuri_length();
        state.expected = composition_state_.expected_text.size(); return state;
    }
    void reset_engine(TsfReason reason) noexcept {
        update_tsf_trace(diagnostic_state()); trace_tsf(TsfEvent::EngineReset, reason, S_OK, 0);
        engine_.reset();
        update_tsf_trace(diagnostic_state()); trace_tsf(TsfEvent::EngineReset, reason, S_OK, 1);
    }
    std::atomic<ULONG> refs_{1};
    ComPtr<ITfThreadMgr> manager_;
    ComPtr<ITfKeystrokeMgr> keys_;
    TfClientId client_ = TF_CLIENTID_NULL;
    DWORD sink_cookie_ = TF_INVALID_COOKIE;
    CompositionSession composition_state_;
    InferenceSession inference_state_;
    std::uint64_t composition_revision() const override { return engine_.revision(); }
    Engine engine_;
    std::shared_ptr<const RuntimeDictionary> dictionary_;
    RuntimeConfiguration configuration_;
    std::shared_ptr<TsfDiagnosticLog> diagnostics_;
    std::vector<std::shared_ptr<PendingComposition>> pending_;
    CandidatePresenter candidates_;
    CompositionUnderline underline_;
    CandidateSettings candidate_settings_;
    InputScopePolicy input_scope_policy_ = InputScopePolicy::Standard;
    UiSettings ui_settings_;
    ModeNotice mode_notice_;
    bool key_foreground_ = true;
    CandidateVisibility candidate_visibility_;
    bool candidate_restriction_reported_ = false;
    ComPtr<InputMode> input_mode_;
    bool startup_mode_pending_ = true, connecting_mode_ = false;
    std::shared_ptr<ModeActions> mode_actions_;
    std::array<ToolCommand, 2> tool_commands_;
    std::shared_ptr<ToolLauncher> tool_launcher_;
    bool kanji_preserved_ = false;
    std::shared_ptr<CandidateActions> candidate_actions_;
    enum class PendingPointer { None, Click, Step };
    std::uint64_t selection_request_ = 0;
    PendingPointer pending_pointer_ = PendingPointer::None;
    int pending_step_ = 0;
    std::uint64_t pending_step_revision_ = 0;
    std::uint64_t layout_generation_ = 0;
    bool layout_pending_ = false;
    std::uint64_t focus_request_ = 0, focus_generation_ = 0;
    bool focus_pending_ = false;
    TfGuidAtom input_atom_ = TF_INVALID_GUIDATOM;
    TfGuidAtom converted_atom_ = TF_INVALID_GUIDATOM;
    std::bitset<256> eaten_keys_;
    std::optional<InputCheckpoint> paste_probe_;
    bool paste_down_ = false;
    std::bitset<256> quoted_keys_;
    ComPtr<ITfContext> quote_context_;
    std::uint64_t quote_generation_ = 0;
    std::wstring host_executable_;
    bool quote_prefix_down_ = false, off_keys_enabled_ = true;
    bool dictionary_loaded_ = false;
    bool container_configured_ = false;
    bool container_rules_configured_ = false;
};
}
HRESULT create_text_service(REFIID iid, void** output) noexcept {
    if (!output) return E_POINTER;
    *output = nullptr;
    try {
        auto* service = new TextService;
        const auto hr = service->QueryInterface(iid, output);
        service->Release(); return hr;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}
} // namespace nskkzime::windows

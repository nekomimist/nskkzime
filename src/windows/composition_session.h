#pragma once
#include "nskkzime/engine.h"
#include "input_checkpoint.h"
#include "tsf_diagnostics.h"
#include <msctf.h>
#include <wrl/client.h>

namespace nskkzime::windows {
class CompositionOwner {
public:
    virtual std::uint64_t composition_revision() const = 0;
    virtual void detach_composition() noexcept = 0;
    virtual void end_composition(TfEditCookie, TsfReason) noexcept = 0;
protected:
    ~CompositionOwner() = default;
};
struct CompositionSinks {
    ITfCompositionSink* composition;
    ITfTextEditSink* edit;
    ITfTextLayoutSink* layout;
};
struct PendingComposition {
    Microsoft::WRL::ComPtr<ITfComposition> composition;
    Microsoft::WRL::ComPtr<ITfContext> context;
    bool done = false;
    std::uint64_t session = 0;
    HRESULT finish(TfEditCookie) noexcept;
};
// One host composition. The adapter invalidates inference/UI before releasing
// this context; the session number remains monotonic across detach/reuse.
class CompositionSession {
public:
    Microsoft::WRL::ComPtr<ITfComposition> composition;
    Microsoft::WRL::ComPtr<ITfContext> context, origin;
    std::wstring expected_text;
    DWORD edit_sink_cookie = TF_INVALID_COOKIE, layout_sink_cookie = TF_INVALID_COOKIE;
    bool reading_context = false;
    std::uint64_t session = 0;
    static bool is_ending(ITfComposition*) noexcept;
    ITfContext* starting_context() const noexcept { return starting_context_; }
    void cancel_start() noexcept { starting_context_ = nullptr; }
    InputCheckpoint checkpoint(std::uint64_t revision) const { return {context, composition, session, revision}; }
    bool valid(TfEditCookie, const InputCheckpoint&) const;
    void release_context() noexcept;
    void end(TfEditCookie) noexcept;
    // S_FALSE means the text was applied but a host callback superseded this
    // input. Consume the key and keep the newer engine state.
    HRESULT apply(ITfContext*, TfEditCookie, std::u32string_view committed, Engine& next,
        CompositionOwner&, const CompositionSinks&, TfGuidAtom input, TfGuidAtom converted);
private:
    // Borrowed while the synchronous StartComposition transaction is on the stack.
    ITfContext* starting_context_ = nullptr;
    HRESULT start_composition(ITfContext*, TfEditCookie, CompositionOwner&, const CompositionSinks&,
        Microsoft::WRL::ComPtr<ITfRange>&);
};
} // namespace nskkzime::windows

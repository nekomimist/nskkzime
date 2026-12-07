#include "composition_session.h"
#include "tsf_edit.h"
#include "display_attributes.h"
#include "input_timing.h"
#include <utility>

namespace nskkzime::windows {
using Microsoft::WRL::ComPtr;
namespace {
// EndComposition may synchronously enter another composition on this TSF thread.
struct EndingComposition {
    static inline thread_local const EndingComposition* top = nullptr;
    ITfComposition* target;
    const EndingComposition* previous = std::exchange(top, this);
    ~EndingComposition() { top = previous; }
};
HRESULT end_host_composition(ITfComposition* target, TfEditCookie cookie) {
    const EndingComposition ending{target};
    return target->EndComposition(cookie);
}
void unadvise_sinks(ITfSource* source, DWORD edit, DWORD layout) noexcept {
    if (!source) return;
    if (layout != TF_INVALID_COOKIE) source->UnadviseSink(layout);
    if (edit != TF_INVALID_COOKIE) source->UnadviseSink(edit);
}
}
bool CompositionSession::is_ending(ITfComposition* target) noexcept {
    for (auto frame = EndingComposition::top; frame; frame = frame->previous)
        if (frame->target == target) return true;
    return false;
}
HRESULT PendingComposition::finish(TfEditCookie cookie) noexcept {
    if (done) return S_OK;
    if (CompositionSession::is_ending(composition.Get())) return S_FALSE;
    const EndingComposition ending{composition.Get()};
    update_tsf_trace_context(context.Get(), composition.Get(), session);
    ComPtr<ITfRange> range;
    if (SUCCEEDED(composition->GetRange(&range))) clear_display_attribute(context.Get(), cookie, range.Get());
    const auto hr = composition->EndComposition(cookie);
    trace_tsf(TsfEvent::EndComposition, TsfReason::None, hr);
    if (SUCCEEDED(hr)) { done = true; composition.Reset(); }
    return hr;
}

bool CompositionSession::valid(TfEditCookie cookie, const InputCheckpoint& input) const {
    const InputPhaseTiming timing(InputTimingPhase::CompositionCheck);
    const auto expected = expected_text;
    ComPtr<ITfRange> range;
    update_tsf_trace_context(input.context.Get(), input.composition.Get(), input.session);
    if (!input.context || !input.composition) { trace_tsf(TsfEvent::CompositionCheck, TsfReason::MissingComposition); return false; }
    const auto hr = input.composition->GetRange(&range);
    if (FAILED(hr) || !range) { trace_tsf(TsfEvent::CompositionCheck, TsfReason::MissingRange, hr); return false; }
    const bool matches = range_matches(range.Get(), cookie, expected) && selection_at_end(input.context.Get(), cookie, range.Get());
    trace_tsf(TsfEvent::CompositionCheck, TsfReason::None, S_OK, matches);
    return matches;
}

void CompositionSession::release_context() noexcept {
    auto old_context = std::move(context);
    auto old_composition = std::move(composition);
    auto old_origin = std::move(origin);
    const auto edit = std::exchange(edit_sink_cookie, TF_INVALID_COOKIE);
    const auto layout = std::exchange(layout_sink_cookie, TF_INVALID_COOKIE);
    expected_text.clear();
    ComPtr<ITfSource> source;
    if ((edit != TF_INVALID_COOKIE || layout != TF_INVALID_COOKIE) && old_context && SUCCEEDED(old_context.As(&source)))
        unadvise_sinks(source.Get(), edit, layout);
}

void CompositionSession::end(TfEditCookie cookie) noexcept {
    const auto current = composition;
    if (current) {
        ComPtr<ITfRange> range;
        if (SUCCEEDED(current->GetRange(&range)) && composition.Get() == current.Get()) clear_display_attribute(context.Get(), cookie, range.Get());
        if (composition.Get() != current.Get()) return;
        const auto hr = end_host_composition(current.Get(), cookie);
        trace_tsf(TsfEvent::EndComposition, TsfReason::None, hr);
    }
}

namespace {
HRESULT insert_text(ITfContext* target, TfEditCookie cookie, std::wstring_view text) {
    if (text.empty()) return S_OK;
    ComPtr<ITfRange> range;
    ComPtr<ITfInsertAtSelection> insert;
    auto hr = target->QueryInterface(IID_PPV_ARGS(&insert));
    if (FAILED(hr)) return hr;
    {
        const InputPhaseTiming write(InputTimingPhase::SetText);
        hr = insert->InsertTextAtSelection(cookie, 0, text.data(), static_cast<LONG>(text.size()), &range);
        trace_tsf(TsfEvent::InsertText, FAILED(hr) ? TsfReason::TextWriteFailed : TsfReason::None, hr, text.size());
    }
    if (FAILED(hr)) return hr;
    // The insertion succeeded; do not pass this key through on caret failure.
    select_end(target, cookie, range.Get());
    return S_OK;
}
}
HRESULT CompositionSession::start_composition(ITfContext* target, TfEditCookie cookie, CompositionOwner& owner,
    const CompositionSinks& sinks, ComPtr<ITfRange>& range) {
    const auto before = checkpoint(owner.composition_revision());
    starting_context_ = target;
    const auto current = [&] { return starting_context_ == target && before.matches(checkpoint(owner.composition_revision())); };
    ComPtr<ITfSource> source;
    ComPtr<ITfComposition> started;
    DWORD edit = TF_INVALID_COOKIE, layout = TF_INVALID_COOKIE;
    // Keep the new host objects private until every callback has returned.
    const auto begin = [&]() -> HRESULT {
        TF_SELECTION selection{};
        ULONG count = 0;
        auto hr = target->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &count);
        trace_tsf(TsfEvent::SelectionCheck, FAILED(hr) || count != 1 || !selection.range ? TsfReason::SelectionUnavailable : TsfReason::None, hr, count);
        range.Attach(selection.range);
        if (FAILED(hr)) return hr;
        if (!current() || count != 1 || !range) return E_UNEXPECTED;
        ComPtr<ITfContextComposition> compositions;
        hr = target->QueryInterface(IID_PPV_ARGS(&compositions));
        if (FAILED(hr)) return hr;
        hr = target->QueryInterface(IID_PPV_ARGS(&source));
        if (FAILED(hr)) return hr;
        if (!current() || !source || !compositions) return E_UNEXPECTED;
        hr = source->AdviseSink(IID_ITfTextEditSink, sinks.edit, &edit);
        if (FAILED(hr)) edit = TF_INVALID_COOKIE;
        trace_tsf(TsfEvent::AdviseEditSink, TsfReason::None, hr);
        if (FAILED(hr)) return hr;
        if (!current() || edit == TF_INVALID_COOKIE) return E_UNEXPECTED;
        if (FAILED(source->AdviseSink(IID_ITfTextLayoutSink, sinks.layout, &layout))) layout = TF_INVALID_COOKIE;
        if (!current()) return E_UNEXPECTED;
        return compositions->StartComposition(cookie, range.Get(), sinks.composition, &started);
    };
    HRESULT hr;
    try { hr = begin(); }
    catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
    catch (...) { hr = E_FAIL; }
    const bool accept = hr == S_OK && started && current();
    if (starting_context_ == target) starting_context_ = nullptr;
    if (!accept) {
        trace_tsf(TsfEvent::StartComposition, TsfReason::StartRejected, hr);
        if (started && started.Get() != composition.Get()) end_host_composition(started.Get(), cookie);
        unadvise_sinks(source.Get(), edit, layout);
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    context = target; composition = std::move(started);
    edit_sink_cookie = edit; layout_sink_cookie = layout;
    update_tsf_trace_context(context.Get(), composition.Get(), session);
    trace_tsf(TsfEvent::StartComposition, TsfReason::None, hr);
    return S_OK;
}
HRESULT CompositionSession::apply(ITfContext* target, TfEditCookie cookie, std::u32string_view committed, Engine& next,
    CompositionOwner& owner, const CompositionSinks& sinks, TfGuidAtom input, TfGuidAtom converted) {
    const InputPhaseTiming timing(InputTimingPhase::TextEdit);
    const auto preedit = next.composition_text();
    // An empty reading (notably just after '/') still owns an input range.
    // Track it so moving the caret or focus cannot carry its mode elsewhere.
    const bool needs_composition = next.stage() != Stage::Direct || !preedit.empty();
    auto expected = utf16(preedit);
    const auto text = utf16(std::u32string(committed) + std::u32string(preedit));
    auto current = checkpoint(owner.composition_revision());
    const auto still_current = [&] { return current.matches(checkpoint(owner.composition_revision())); };
    if (!composition && !needs_composition) {
        const auto hr = insert_text(target, cookie, text);
        return SUCCEEDED(hr) && !still_current() ? S_FALSE : hr;
    }
    ComPtr<ITfRange> range;
    bool created = false;
    HRESULT hr;
    if (composition) {
        hr = current.composition->GetRange(&range);
        if (FAILED(hr)) trace_tsf(TsfEvent::CompositionCheck, TsfReason::MissingRange, hr);
    } else {
        hr = start_composition(target, cookie, owner, sinks, range);
        created = SUCCEEDED(hr);
        current = checkpoint(owner.composition_revision());
    }
    if (FAILED(hr)) return hr;
    // Confirming the displayed candidate or editing only the registration
    // popup often leaves the document unchanged. Avoid another host text
    // mutation (layout/accessibility/undo), but still finish/shift the
    // composition and update its attributes and selection below.
    if (!range || !current.composition || !still_current() || current.context.Get() != target) return E_UNEXPECTED;
    const bool unchanged = !created && text == expected_text;
    if (unchanged && !range_matches(range.Get(), cookie, text)) return E_UNEXPECTED;
    // Reading the host range may reenter and end or replace the composition.
    if (!still_current()) return E_UNEXPECTED;
    if (!unchanged) {
        const InputPhaseTiming write(InputTimingPhase::SetText);
        hr = range->SetText(cookie, 0, text.data(), static_cast<LONG>(text.size()));
        trace_tsf(TsfEvent::SetText, FAILED(hr) ? TsfReason::TextWriteFailed : TsfReason::None, hr, text.size());
        if (FAILED(hr)) {
            if (created && still_current()) {
                const auto end_status = end_host_composition(current.composition.Get(), cookie);
                trace_tsf(TsfEvent::EndComposition, TsfReason::TextWriteFailed, end_status);
                if (still_current()) owner.detach_composition();
            }
            return hr;
        }
        if (!still_current()) return S_FALSE;
    }
    // The text is now applied or verified. Failures below abandon the
    // composition but must never replay the key or roll back its text.
    clear_display_attribute(target, cookie, range.Get());
    if (!still_current()) return S_FALSE;
    HRESULT post_status = S_OK;
    if (!needs_composition) {
        post_status = end_host_composition(current.composition.Get(), cookie);
        trace_tsf(TsfEvent::EndComposition, TsfReason::Commit, post_status);
    } else if (!committed.empty()) {
        ComPtr<ITfRange> start;
        post_status = range->Clone(&start);
        if (!still_current()) return S_FALSE;
        LONG shifted = 0;
        const auto length = static_cast<LONG>(utf16(committed).size());
        if (SUCCEEDED(post_status) && start) post_status = start->ShiftStart(cookie, length, &shifted, nullptr);
        if (SUCCEEDED(post_status) && shifted != length) post_status = E_FAIL;
        if (!still_current()) return S_FALSE;
        if (SUCCEEDED(post_status)) post_status = current.composition->ShiftStart(cookie, start.Get());
        trace_tsf(TsfEvent::ShiftRange, FAILED(post_status) ? TsfReason::RangeShiftFailed : TsfReason::None, post_status, shifted, length);
    }
    if (!still_current()) return S_FALSE;
    if (needs_composition) {
        expected_text = std::move(expected);
        ComPtr<ITfRange> composing;
        if (SUCCEEDED(post_status) && SUCCEEDED(current.composition->GetRange(&composing)) && composing && still_current())
            set_display_attribute(target, cookie, composing.Get(), next.stage() == Stage::Selecting ? converted : input);
        if (!still_current()) return S_FALSE;
    }
    const auto caret_status = select_end(target, cookie, range.Get());
    if (!still_current()) return S_FALSE;
    if (FAILED(post_status) || FAILED(caret_status)) {
        // Preserve the text as plain text and abandon this composition if the
        // host cannot maintain its range. Never overwrite committed text on
        // the next key, and never replay a key whose SetText already succeeded.
        owner.end_composition(cookie, FAILED(post_status) ? TsfReason::RangeShiftFailed : TsfReason::SelectionWriteFailed); next.reset();
    } else if (!needs_composition) owner.detach_composition();
    return S_OK;
}
} // namespace nskkzime::windows

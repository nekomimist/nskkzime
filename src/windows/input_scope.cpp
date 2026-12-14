#include "context_text.h"
#include <initguid.h>
#include <inputscope.h>
#include "tsf_diagnostics.h"
#include <wrl/client.h>

namespace nskkzime::windows {
namespace {
using Microsoft::WRL::ComPtr;

InputPermission classify(const InputScope* values, UINT count) {
    if (!count || !values) return InputPermission::Unavailable;
    auto result = InputPermission::Allowed;
    for (UINT i = 0; i < count; ++i) {
        if (values[i] == IS_PRIVATE) result = InputPermission::Private;
        if (values[i] == IS_PASSWORD || values[i] == IS_NUMERIC_PASSWORD || values[i] == IS_NUMERIC_PIN ||
            values[i] == IS_ALPHANUMERIC_PIN || values[i] == IS_ALPHANUMERIC_PIN_SET)
            return InputPermission::Masked;
    }
    return result;
}

InputPermission read_scope(ITfContext* context, ITfRange* range, TfEditCookie cookie, ScopeTrace& trace) {
    if (!context || !range) return InputPermission::Unavailable;
    ComPtr<ITfReadOnlyProperty> property;
    trace.step = ScopeStep::GetAppProperty;
    trace.property = context->GetAppProperty(GUID_PROP_INPUTSCOPE, &property);
    if (trace.property == E_NOTIMPL || trace.property == S_FALSE) return InputPermission::Unsupported;
    if (trace.property != S_OK || !property) return InputPermission::Unavailable;

    VARIANT value{};
    trace.step = ScopeStep::GetValue;
    trace.value = property->GetValue(cookie, range, &value);
    if (SUCCEEDED(*trace.value)) trace.variant = value.vt;
    // S_OK + VT_EMPTY can indicate an unsupported attribute. S_FALSE also
    // covers partial/mixed ranges, possibly including a password.
    auto result = InputPermission::Unavailable;
    if (trace.value == S_OK && value.vt == VT_EMPTY) {
        result = InputPermission::Unsupported;
    } else if (trace.value == S_OK && value.vt == VT_UNKNOWN && value.punkVal) {
        ComPtr<ITfInputScope> scope;
        trace.step = ScopeStep::QueryInterface;
        trace.query = value.punkVal->QueryInterface(IID_PPV_ARGS(&scope));
        if (SUCCEEDED(*trace.query) && scope) {
            InputScope* values = nullptr; UINT count = 0;
            trace.step = ScopeStep::GetInputScopes;
            trace.scopes = scope->GetInputScopes(&values, &count);
            if (trace.scopes == S_OK) {
                trace.count = count;
                result = classify(values, count);
                if (values && current_tsf_log())
                    for (UINT i = 0; i < count && i < trace.ids.size(); ++i) trace.ids[trace.captured++] = values[i];
            }
            CoTaskMemFree(values);
        }
    }
    VariantClear(&value);
    return result;
}

InputPermission inspect(ITfContext* context, ITfRange* range, TfEditCookie cookie, ScopeCheck check, unsigned segment = 0,
                        InputScopePolicy policy = InputScopePolicy::Standard) {
    ScopeTrace trace;
    trace.check = check;
    trace.segment = segment;
    trace.permission = read_scope(context, range, cookie, trace);
    // Only GetValue on an existing property qualifies. Preserve the HRESULT
    // for diagnostics, including when the effective decision is Allowed.
    if (policy == InputScopePolicy::AllowEFail && trace.value == E_FAIL)
        trace.permission = InputPermission::Allowed;
    auto status = trace.property;
    if (trace.value) status = trace.value;
    if (trace.query) status = trace.query;
    if (trace.scopes) status = trace.scopes;
    trace_input_scope(trace, status);
    return *trace.permission;
}

void inspect_segments(ITfContext* context, ITfRange* target, TfEditCookie cookie, ScopeCheck check) {
    ScopeTrace trace;
    check.range = ScopeRange::Enumeration;
    trace.check = check;
    ComPtr<ITfReadOnlyProperty> property;
    trace.step = ScopeStep::GetAppProperty;
    trace.property = context->GetAppProperty(GUID_PROP_INPUTSCOPE, &property);
    if (trace.property != S_OK || !property) return trace_input_scope(trace, trace.property);
    ComPtr<IEnumTfRanges> segments;
    trace.step = ScopeStep::EnumRanges;
    const auto hr = property->EnumRanges(cookie, &segments, target);
    trace_input_scope(trace, hr);
    if (hr != S_OK || !segments) return;
    check.range = ScopeRange::Segment;
    for (unsigned i = 1; i <= 8; ++i) {
        ComPtr<ITfRange> part;
        ULONG fetched = 0;
        const auto next = segments->Next(1, &part, &fetched);
        if (next != S_OK || fetched != 1 || !part) {
            trace.step = ScopeStep::Next;
            return trace_input_scope(trace, next);
        }
        inspect(context, part.Get(), cookie, check, i);
    }
    trace.step = ScopeStep::Limit;
    trace_input_scope(trace, std::nullopt);
}

// Probe only a failed persistence check. Never pass a probe decision to the
// caller or mutate the live range. Host callbacks can reenter the TIP.
void probe_ranges(ITfContext* context, ITfRange* range, TfEditCookie cookie, ScopeCheck check) {
    static thread_local bool probing = false;
    if (probing) return;
    const auto log = current_tsf_log();
    if (!log || !log->scope_probes_enabled()) return;
    struct Guard { ~Guard() { probing = false; } } guard;
    probing = true;
    TF_SELECTION selection{};
    ULONG fetched = 0;
    const auto hr = context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
    ComPtr<ITfRange> selected;
    selected.Attach(selection.range);
    check.range = ScopeRange::Selection;
    if (hr == S_OK && fetched == 1 && selected) inspect(context, selected.Get(), cookie, check);
    else trace_input_scope({check, ScopeStep::GetSelection}, hr);

    for (const auto anchor : {TF_ANCHOR_START, TF_ANCHOR_END}) {
        check.range = anchor == TF_ANCHOR_START ? ScopeRange::Start : ScopeRange::End;
        ComPtr<ITfRange> point;
        const auto clone = range->Clone(&point);
        if (clone != S_OK || !point) {
            trace_input_scope({check, ScopeStep::Clone}, clone);
            continue;
        }
        const auto collapse = point->Collapse(cookie, anchor);
        if (collapse == S_OK) inspect(context, point.Get(), cookie, check);
        else trace_input_scope({check, ScopeStep::Collapse}, collapse);
    }
    inspect_segments(context, range, cookie, check);
}
}

InputPermission input_permission(ITfContext* context, ITfRange* range, TfEditCookie cookie, InputScopePolicy policy, ScopeCheck check) {
    const auto permission = inspect(context, range, cookie, check, 0, policy);
    if (permission == InputPermission::Unavailable && context && range && check.timing != ScopeTiming::Check) {
        try { probe_ranges(context, range, cookie, check); }
        catch (...) { /* Diagnostics cannot change the original decision. */ }
    }
    return permission;
}
} // namespace nskkzime::windows

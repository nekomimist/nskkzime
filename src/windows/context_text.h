#pragma once
#include "app_settings.h"
#include <windows.h>
#include <msctf.h>
#include <string>

namespace nskkzime::windows {
enum class InputPermission { Allowed, Private, Masked, Unsupported, Unavailable };
enum class ScopePurpose { General, Candidates, Learning, Registration, Forget, Lookup, Inference, Preview, InputLog };
enum class ScopeTiming { Check, BeforeCommit, AfterCommit };
enum class ScopeRange { Composition, Before, After, Selection, Start, End, Enumeration, Segment };
struct ScopeCheck {
    ScopePurpose purpose = ScopePurpose::General;
    ScopeTiming timing = ScopeTiming::Check;
    ScopeRange range = ScopeRange::Composition;
};
inline bool permits_personalization(InputPermission permission) {
    return permission == InputPermission::Allowed || permission == InputPermission::Unsupported;
}
// Caller holds a TSF read lock. Unsupported means the host explicitly lacks the property.
InputPermission input_permission(ITfContext*, ITfRange*, TfEditCookie, InputScopePolicy, ScopeCheck = {});
struct SurroundingText {
    InputPermission permission = InputPermission::Unavailable;
    bool available = false;
    bool contains_unknown_scope = false; // Never grants permission to persist text.
    std::u32string before, after;
    bool operator==(const SurroundingText&) const = default;
};
// Excludes the target range. At most 40 Unicode scalar values on either side.
// Check target and both surrounding ranges before GetText. Explicit opt-in
// permits missing scopes, never a known protected scope.
SurroundingText surrounding_text(ITfContext*, ITfRange* target, TfEditCookie, InputScopePolicy = InputScopePolicy::Standard,
                                ScopePurpose = ScopePurpose::Inference);

// Opt-in, thread-local development preview; no files or logs. Cleared on
// composition end, deactivation, or disabling the preview.
void enable_context_preview(bool);
bool context_preview_enabled();
void publish_context_preview(const void* owner, SurroundingText);
void clear_context_preview(const void* owner);
std::wstring context_preview_status();
}

#pragma once
// Deterministic COM host for the TSF adapter contract. It is not a substitute
// for testing Windows' text stores, native key routing, or application UIs.
#include <windows.h>
#include <msctf.h>
#include <initguid.h>
#include <inputscope.h>
#include <wrl/client.h>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace test_host {
using Microsoft::WRL::ComPtr;
#define TEST_REFS(Type) \
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; } \
    ULONG STDMETHODCALLTYPE Release() override { auto n = --refs_; if (!n) delete this; return n; } \
    ULONG refs_ = 1
#define UNUSED_METHOD(name, ...) HRESULT STDMETHODCALLTYPE name(__VA_ARGS__) override { return E_NOTIMPL; }

class Manager : public ITfThreadMgr, public ITfKeystrokeMgr, public ITfSource, public ITfUIElementMgr {
public:
    bool reject_sink = false;
    unsigned unadvises = 0;
    ComPtr<ITfKeyEventSink> keys;
    ComPtr<ITfThreadMgrEventSink> events;
    ComPtr<ITfDocumentMgr> focused_document;
    ComPtr<ITfUIElement> ui;
    std::map<DWORD, ComPtr<ITfUIElement>> ui_elements;
    bool reject_ui = false;
    BOOL show_ui = FALSE;
    DWORD ui_id = 0;
    int ui_begins = 0, ui_updates = 0, ui_ends = 0;
    std::function<void()> ui_end_query;
    std::function<void()> ui_begin_query;
    TEST_REFS(Manager);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfThreadMgr) *out = static_cast<ITfThreadMgr*>(this);
        else if (iid == IID_ITfKeystrokeMgr) *out = static_cast<ITfKeystrokeMgr*>(this);
        else if (iid == IID_ITfSource) *out = static_cast<ITfSource*>(this);
        else if (iid == IID_ITfUIElementMgr) *out = static_cast<ITfUIElementMgr*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE AdviseKeyEventSink(TfClientId, ITfKeyEventSink* sink, BOOL) override { keys = sink; return S_OK; }
    HRESULT STDMETHODCALLTYPE UnadviseKeyEventSink(TfClientId) override { keys.Reset(); return S_OK; }
    HRESULT STDMETHODCALLTYPE AdviseSink(REFIID iid, IUnknown* sink, DWORD* cookie) override {
        if (reject_sink) { *cookie = 99; return E_FAIL; }
        if (iid != IID_ITfThreadMgrEventSink) return E_NOINTERFACE;
        *cookie = 42; return sink->QueryInterface(IID_PPV_ARGS(&events));
    }
    HRESULT STDMETHODCALLTYPE UnadviseSink(DWORD) override { ++unadvises; events.Reset(); return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginUIElement(ITfUIElement* value, BOOL* show, DWORD* id) override {
        if (reject_ui) return E_FAIL;
        ui = value; *show = show_ui; *id = ++ui_id; ++ui_begins;
        ui_elements.emplace(*id, ui);
        if (ui_begin_query) ui_begin_query();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateUIElement(DWORD id) override { if (!ui_elements.contains(id)) return E_INVALIDARG; ++ui_updates; return S_OK; }
    HRESULT STDMETHODCALLTYPE EndUIElement(DWORD id) override {
        if (!ui_elements.erase(id)) return E_INVALIDARG;
        if (ui_elements.empty()) ui.Reset(); else ui = ui_elements.rbegin()->second;
        ++ui_ends; if (ui_end_query) ui_end_query(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetUIElement(DWORD id, ITfUIElement** out) override {
        const auto it = ui_elements.find(id);
        return it == ui_elements.end() ? E_INVALIDARG : it->second.CopyTo(out);
    }
    UNUSED_METHOD(EnumUIElements, IEnumTfUIElements**)
    UNUSED_METHOD(Activate, TfClientId*)
    UNUSED_METHOD(Deactivate)
    UNUSED_METHOD(CreateDocumentMgr, ITfDocumentMgr**)
    UNUSED_METHOD(EnumDocumentMgrs, IEnumTfDocumentMgrs**)
    HRESULT STDMETHODCALLTYPE GetFocus(ITfDocumentMgr** out) override { return focused_document.CopyTo(out); }
    UNUSED_METHOD(SetFocus, ITfDocumentMgr*)
    UNUSED_METHOD(AssociateFocus, HWND, ITfDocumentMgr*, ITfDocumentMgr**)
    UNUSED_METHOD(IsThreadFocus, BOOL*)
    UNUSED_METHOD(GetFunctionProvider, REFCLSID, ITfFunctionProvider**)
    UNUSED_METHOD(EnumFunctionProviders, IEnumTfFunctionProviders**)
    UNUSED_METHOD(GetGlobalCompartment, ITfCompartmentMgr**)
    UNUSED_METHOD(GetForeground, CLSID*)
    UNUSED_METHOD(TestKeyDown, WPARAM, LPARAM, BOOL*)
    UNUSED_METHOD(TestKeyUp, WPARAM, LPARAM, BOOL*)
    UNUSED_METHOD(KeyDown, WPARAM, LPARAM, BOOL*)
    UNUSED_METHOD(KeyUp, WPARAM, LPARAM, BOOL*)
    UNUSED_METHOD(GetPreservedKey, ITfContext*, const TF_PRESERVEDKEY*, GUID*)
    UNUSED_METHOD(IsPreservedKey, REFGUID, const TF_PRESERVEDKEY*, BOOL*)
    UNUSED_METHOD(PreserveKey, TfClientId, REFGUID, const TF_PRESERVEDKEY*, const WCHAR*, ULONG)
    UNUSED_METHOD(UnpreserveKey, REFGUID, const TF_PRESERVEDKEY*)
    UNUSED_METHOD(SetPreservedKeyDescription, REFGUID, const WCHAR*, ULONG)
    UNUSED_METHOD(GetPreservedKeyDescription, REFGUID, BSTR*)
    UNUSED_METHOD(SimulatePreservedKey, ITfContext*, REFGUID, BOOL*)
};

class Range;
struct Document {
    std::wstring text;
    LONG caret = 0;
    LONG selection_end = -1; // -1 means a collapsed selection at caret.
    bool reject_write = false;
    bool reject_shift = false;
    bool reject_read = false;
    bool move_selection_on_write = true;
    unsigned reads = 0;
    unsigned writes = 0;
    std::function<void()> read_query;
    std::function<void()> after_write;
    ULONG read_limit = MAXDWORD;
    std::vector<Range*> ranges;
    void replace(LONG begin, LONG finish, std::wstring_view value);
};
class Range final : public ITfRange {
public:
    Range(std::shared_ptr<Document> document, LONG begin, LONG finish) : doc(std::move(document)), start(begin), end(finish) { doc->ranges.push_back(this); }
    ~Range() { std::erase(doc->ranges, this); }
    std::shared_ptr<Document> doc;
    LONG start;
    LONG end;
    TEST_REFS(Range);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_ITfRange) return E_NOINTERFACE;
        *out = static_cast<ITfRange*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetText(TfEditCookie, DWORD, const WCHAR* text, LONG length) override {
        ++doc->writes;
        if (doc->reject_write) return E_FAIL;
        const auto begin = start;
        doc->replace(start, end, std::wstring_view(text, static_cast<std::size_t>(length)));
        start = begin; end = start + length;
        if (doc->after_write) doc->after_write();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(ITfRange** out) override { *out = new Range(doc, start, end); return S_OK; }
    HRESULT STDMETHODCALLTYPE Collapse(TfEditCookie, TfAnchor anchor) override {
        if (anchor == TF_ANCHOR_START) end = start; else start = end;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ShiftStart(TfEditCookie, LONG count, LONG* shifted, const TF_HALTCOND*) override {
        if (doc->reject_shift) return E_FAIL;
        const auto next = std::clamp(start + count, 0L, end);
        *shifted = next - start; start = next; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetText(TfEditCookie, DWORD flags, WCHAR* text, ULONG maximum, ULONG* fetched) override {
        ++doc->reads;
        if (doc->read_query) doc->read_query();
        if (doc->reject_read) return E_FAIL;
        *fetched = (std::min)({maximum, static_cast<ULONG>(end - start), doc->read_limit});
        std::copy_n(doc->text.data() + start, *fetched, text);
        if (flags & TF_TF_MOVESTART) start += static_cast<LONG>(*fetched);
        return S_OK;
    }
    UNUSED_METHOD(GetFormattedText, TfEditCookie, IDataObject**)
    UNUSED_METHOD(GetEmbedded, TfEditCookie, REFGUID, REFIID, IUnknown**)
    UNUSED_METHOD(InsertEmbedded, TfEditCookie, DWORD, IDataObject*)
    HRESULT STDMETHODCALLTYPE ShiftEnd(TfEditCookie, LONG count, LONG* shifted, const TF_HALTCOND*) override {
        if (doc->reject_shift) return E_FAIL;
        const auto next = std::clamp(end + count, start, static_cast<LONG>(doc->text.size()));
        *shifted = next - end; end = next; return S_OK;
    }
    UNUSED_METHOD(ShiftStartToRange, TfEditCookie, ITfRange*, TfAnchor)
    UNUSED_METHOD(ShiftEndToRange, TfEditCookie, ITfRange*, TfAnchor)
    UNUSED_METHOD(ShiftStartRegion, TfEditCookie, TfShiftDir, BOOL*)
    UNUSED_METHOD(ShiftEndRegion, TfEditCookie, TfShiftDir, BOOL*)
    HRESULT STDMETHODCALLTYPE IsEmpty(TfEditCookie, BOOL* empty) override { *empty = start == end; return S_OK; }
    UNUSED_METHOD(IsEqualStart, TfEditCookie, ITfRange*, TfAnchor, BOOL*)
    UNUSED_METHOD(IsEqualEnd, TfEditCookie, ITfRange*, TfAnchor, BOOL*)
    HRESULT STDMETHODCALLTYPE CompareStart(TfEditCookie, ITfRange* other, TfAnchor anchor, LONG* result) override {
        const auto* range = static_cast<Range*>(other);
        if (doc != range->doc) return E_INVALIDARG;
        const auto position = anchor == TF_ANCHOR_START ? range->start : range->end;
        *result = start < position ? -1 : start > position ? 1 : 0; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CompareEnd(TfEditCookie, ITfRange* other, TfAnchor anchor, LONG* result) override {
        const auto* range = static_cast<Range*>(other);
        if (doc != range->doc) return E_INVALIDARG;
        const auto position = anchor == TF_ANCHOR_START ? range->start : range->end;
        *result = end < position ? -1 : end > position ? 1 : 0; return S_OK;
    }
    UNUSED_METHOD(AdjustForInsert, TfEditCookie, ULONG, BOOL*)
    UNUSED_METHOD(GetGravity, TfGravity*, TfGravity*)
    UNUSED_METHOD(SetGravity, TfEditCookie, TfGravity, TfGravity)
    UNUSED_METHOD(GetContext, ITfContext**)
};
inline void Document::replace(LONG begin, LONG finish, std::wstring_view value) {
    const auto length = static_cast<LONG>(value.size());
    const auto delta = length - (finish - begin);
    text.replace(static_cast<std::size_t>(begin), static_cast<std::size_t>(finish - begin), value);
    auto position = [&](LONG old, bool forward) {
        if (old < begin) return old;
        if (old > finish) return old + delta;
        if (old == finish && finish != begin) return begin + length;
        return forward ? begin + length : begin;
    };
    for (auto* range : ranges) {
        range->start = position(range->start, false);
        range->end = position(range->end, true);
    }
    if (move_selection_on_write) {
        caret = position(caret, true);
        if (selection_end >= 0) selection_end = position(selection_end, true);
    }
}

class Composition final : public ITfComposition {
public:
    ComPtr<Range> range;
    ComPtr<ITfCompositionSink> sink;
    bool ended = false;
    HRESULT end_status = S_OK;
    std::function<void()> during_end;
    TEST_REFS(Composition);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_ITfComposition) return E_NOINTERFACE;
        *out = static_cast<ITfComposition*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRange(ITfRange** out) override { return range.CopyTo(out); }
    HRESULT STDMETHODCALLTYPE ShiftStart(TfEditCookie, ITfRange* value) override { range->start = static_cast<Range*>(value)->start; return S_OK; }
    HRESULT STDMETHODCALLTYPE EndComposition(TfEditCookie) override {
        if (FAILED(end_status)) return end_status;
        auto callback = std::move(during_end);
        if (callback) callback();
        ended = true; sink.Reset(); return end_status;
    }
    void terminate() { auto keep_sink = sink; if (keep_sink) keep_sink->OnCompositionTerminated(1, this); ended = true; sink.Reset(); }
    UNUSED_METHOD(ShiftEnd, TfEditCookie, ITfRange*)
};

class ParentCompartment final : public ITfCompartment {
public:
    ComPtr<IUnknown> parent;
    HRESULT result = S_OK;
    VARTYPE type = VT_UNKNOWN;
    TEST_REFS(ParentCompartment);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr; if (iid != IID_IUnknown && iid != IID_ITfCompartment) return E_NOINTERFACE;
        *out = static_cast<ITfCompartment*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetValue(VARIANT* out) override {
        VariantInit(out); if (result != S_OK) return result;
        out->vt = type;
        if (type == VT_UNKNOWN) return parent.CopyTo(&out->punkVal);
        return S_OK;
    }
    UNUSED_METHOD(SetValue, TfClientId, const VARIANT*)
};
class DocumentManager final : public ITfDocumentMgr, public ITfCompartmentMgr {
public:
    // Context owns this manager. The non-owning top avoids a fixture cycle.
    ITfContext* top = nullptr;
    HRESULT top_status = S_OK;
    std::function<void()> top_query;
    std::function<void()> document_query;
    ComPtr<ITfCompartment> transitory_parent;
    TEST_REFS(DocumentManager);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfDocumentMgr) {
            if (iid == IID_ITfDocumentMgr && document_query) document_query();
            *out = static_cast<ITfDocumentMgr*>(this);
        }
        else if (iid == IID_ITfCompartmentMgr) *out = static_cast<ITfCompartmentMgr*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    UNUSED_METHOD(CreateContext, TfClientId, DWORD, IUnknown*, ITfContext**, TfEditCookie*)
    UNUSED_METHOD(Push, ITfContext*)
    UNUSED_METHOD(Pop, DWORD)
    HRESULT STDMETHODCALLTYPE GetTop(ITfContext** out) override {
        auto query = std::move(top_query); top_query = nullptr; if (query) query();
        *out = nullptr; if (FAILED(top_status)) return top_status;
        *out = top; if (top) top->AddRef(); return top_status;
    }
    UNUSED_METHOD(GetBase, ITfContext**)
    UNUSED_METHOD(EnumContexts, IEnumTfContexts**)
    HRESULT STDMETHODCALLTYPE GetCompartment(REFGUID id, ITfCompartment** out) override {
        *out = nullptr;
        if (id != GUID_COMPARTMENT_TRANSITORYEXTENSION_PARENT || !transitory_parent) return E_FAIL;
        return transitory_parent.CopyTo(out);
    }
    UNUSED_METHOD(ClearCompartment, TfClientId, REFGUID)
    UNUSED_METHOD(EnumCompartments, IEnumGUID**)
};
class InputScopeValue final : public ITfInputScope {
public:
    InputScope value = IS_DEFAULT;
    TEST_REFS(InputScopeValue);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr; if (iid != IID_IUnknown && iid != IID_ITfInputScope) return E_NOINTERFACE;
        *out = static_cast<ITfInputScope*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInputScopes(InputScope** out, UINT* count) override {
        *out = static_cast<InputScope*>(CoTaskMemAlloc(sizeof(InputScope))); if (!*out) return E_OUTOFMEMORY;
        **out = value; *count = 1; return S_OK;
    }
    UNUSED_METHOD(GetPhrase, BSTR**, UINT*)
    UNUSED_METHOD(GetRegularExpression, BSTR*)
    UNUSED_METHOD(GetSRGS, BSTR*)
    UNUSED_METHOD(GetXML, BSTR*)
};
class ScopeProperty final : public ITfReadOnlyProperty {
public:
    std::optional<InputScope> scope = IS_DEFAULT;
    HRESULT value_status = S_OK;
    bool require_text_range = false;
    std::function<HRESULT(ITfRange*, InputScope&)> query;
    std::function<HRESULT(IEnumTfRanges**, ITfRange*)> enumerate;
    TEST_REFS(ScopeProperty);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr; if (iid != IID_IUnknown && iid != IID_ITfReadOnlyProperty) return E_NOINTERFACE;
        *out = static_cast<ITfReadOnlyProperty*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetType(GUID* guid) override { *guid = GUID_PROP_INPUTSCOPE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetValue(TfEditCookie cookie, ITfRange* range, VARIANT* out) override {
        VariantInit(out);
        if (value_status != S_OK) return value_status;
        BOOL empty = TRUE;
        if (require_text_range && (FAILED(range->IsEmpty(cookie, &empty)) || empty)) return E_FAIL;
        if (!scope) return S_OK; // Context owner returned VT_EMPTY for an unsupported attribute.
        auto selected_scope = *scope;
        if (query) { const auto hr = query(range, selected_scope); if (hr != S_OK) return hr; }
        auto* value = new InputScopeValue; value->value = selected_scope;
        VariantInit(out); out->vt = VT_UNKNOWN; out->punkVal = value; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumRanges(TfEditCookie, IEnumTfRanges** out, ITfRange* target) override {
        return enumerate ? enumerate(out, target) : E_NOTIMPL;
    }
    UNUSED_METHOD(GetContext, ITfContext**)
};
class ContextView final : public ITfContextView {
public:
    HRESULT text_status = S_OK;
    RECT rect{100, 100, 110, 120};
    RECT viewport{0, 0, 1000, 800};
    HRESULT screen_status = S_OK;
    BOOL clipped = FALSE;
    HWND window = GetDesktopWindow();
    unsigned queries = 0;
    std::function<HRESULT(ITfRange*)> text_query;
    TEST_REFS(ContextView);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr; if (iid != IID_IUnknown && iid != IID_ITfContextView) return E_NOINTERFACE;
        *out = static_cast<ITfContextView*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextExt(TfEditCookie, ITfRange* range, RECT* out, BOOL* cut) override {
        ++queries; const auto status = text_query ? text_query(range) : text_status;
        *out = rect; *cut = clipped; return status;
    }
    HRESULT STDMETHODCALLTYPE GetWnd(HWND* out) override { *out = window; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetScreenExt(RECT* out) override { *out = viewport; return screen_status; }
    UNUSED_METHOD(GetRangeFromPoint, TfEditCookie, const POINT*, DWORD, ITfRange**)
};
class Context final : public ITfContext, public ITfContextComposition, public ITfInsertAtSelection, public ITfSource {
public:
    Context() {
        auto* manager = new DocumentManager; manager->top = this; document_manager.Attach(manager);
    }
    std::shared_ptr<Document> doc = std::make_shared<Document>();
    bool reject_session = false;
    bool notify_after_session = true;
    HRESULT async_session_error = S_OK;
    bool defer_optional_session = false;
    bool reject_composition = false;
    std::function<void()> after_start_composition;
    bool reject_selection_read = false, interim_selection = false;
    TfActiveSelEnd selection_active_end = TF_AE_NONE;
    unsigned selection_writes = 0, selection_reads = 0;
    bool reject_selection_write = false;
    bool readonly = false;
    DWORD static_flags = 0;
    HRESULT status_result = S_OK;
    bool unknown_scope = false;
    HRESULT scope_value_status = S_OK;
    HRESULT app_property_status = S_OK;
    bool scope_requires_text_range = false;
    std::optional<InputScope> input_scope = IS_DEFAULT;
    std::function<HRESULT(ITfRange*, InputScope&)> scope_query;
    std::function<HRESULT(IEnumTfRanges**, ITfRange*)> scope_enumerate;
    bool reject_edit_sink = false, reject_layout_sink = false;
    unsigned unadvises = 0;
    ComPtr<ITfTextEditSink> edits;
    ComPtr<ITfTextLayoutSink> layout;
    unsigned layout_queries = 0;
    ComPtr<ITfContextView> active_view;
    ComPtr<ITfDocumentMgr> document_manager;
    ComPtr<Composition> composition;
    std::vector<ComPtr<ITfEditSession>> queued;
    TEST_REFS(Context);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfContext) *out = static_cast<ITfContext*>(this);
        else if (iid == IID_ITfContextComposition) *out = static_cast<ITfContextComposition*>(this);
        else if (iid == IID_ITfInsertAtSelection) *out = static_cast<ITfInsertAtSelection*>(this);
        else if (iid == IID_ITfSource) *out = static_cast<ITfSource*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RequestEditSession(TfClientId, ITfEditSession* edit, DWORD flags, HRESULT* status) override {
        if (reject_session) { *status = TF_E_SYNCHRONOUS; return S_OK; }
        if ((flags & TF_ES_ASYNC) && FAILED(async_session_error)) { *status = async_session_error; return S_OK; }
        if ((flags & TF_ES_ASYNC) || (defer_optional_session && !(flags & TF_ES_SYNC))) {
            queued.emplace_back(edit); *status = TF_S_ASYNC;
        }
        else { *status = edit->DoEditSession(1); if (notify_after_session) notify(); }
        return S_OK;
    }
    void notify() { auto sink = edits; if (sink) sink->OnEndEdit(this, 1, nullptr); }
    void move_selection(LONG start, LONG end) { doc->caret = start; doc->selection_end = end; notify(); }
    void host_replace(LONG start, LONG end, std::wstring_view value) { doc->replace(start, end, value); notify(); }
    void pump() { auto work = std::move(queued); queued.clear(); for (const auto& item : work) { item->DoEditSession(1); if (notify_after_session) notify(); } }
    HRESULT STDMETHODCALLTYPE AdviseSink(REFIID iid, IUnknown* sink, DWORD* cookie) override {
        if (iid == IID_ITfTextLayoutSink) {
            if (reject_layout_sink) { *cookie = 99; return E_FAIL; }
            if (layout) return E_UNEXPECTED;
            *cookie = 44; return sink->QueryInterface(IID_PPV_ARGS(&layout));
        }
        if (reject_edit_sink) { *cookie = 99; return E_FAIL; }
        if (iid != IID_ITfTextEditSink || edits) return E_INVALIDARG;
        const auto hr = sink->QueryInterface(IID_PPV_ARGS(&edits));
        if (SUCCEEDED(hr)) *cookie = 43;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE UnadviseSink(DWORD cookie) override {
        ++unadvises;
        if (cookie == 44) { layout.Reset(); return S_OK; }
        if (cookie != 43) return E_INVALIDARG;
        edits.Reset(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSelection(TfEditCookie, ULONG, ULONG, TF_SELECTION* selection, ULONG* fetched) override {
        ++selection_reads;
        if (reject_selection_read) { *selection = {}; *fetched = 0; return E_FAIL; }
        *selection = {new Range(doc, doc->caret, doc->selection_end < 0 ? doc->caret : doc->selection_end), {selection_active_end, interim_selection ? TRUE : FALSE}};
        *fetched = 1; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSelection(TfEditCookie, ULONG, const TF_SELECTION* selection) override {
        ++selection_writes;
        if (reject_selection_write) return E_FAIL;
        doc->caret = static_cast<Range*>(selection->range)->start;
        doc->selection_end = static_cast<Range*>(selection->range)->end;
        interim_selection = selection->style.fInterimChar != FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS* status) override {
        *status = {readonly ? static_cast<DWORD>(TF_SD_READONLY) : 0UL, static_flags}; return status_result;
    }
    HRESULT STDMETHODCALLTYPE StartComposition(TfEditCookie, ITfRange* input, ITfCompositionSink* sink, ITfComposition** out) override {
        *out = nullptr;
        if (reject_composition) return S_OK;
        if (composition && !composition->ended) return E_UNEXPECTED;
        composition.Attach(new Composition);
        composition->range = static_cast<Range*>(input);
        composition->sink = sink;
        const auto started = composition;
        auto callback = std::move(after_start_composition);
        if (callback) callback();
        return started.CopyTo(out);
    }
    HRESULT STDMETHODCALLTYPE InsertTextAtSelection(TfEditCookie, DWORD, const WCHAR* text, LONG length, ITfRange** out) override {
        ComPtr<Range> range;
        range.Attach(new Range(doc, doc->caret, doc->selection_end < 0 ? doc->caret : doc->selection_end));
        auto hr = range->SetText(1, 0, text, length);
        if (FAILED(hr)) return hr;
        return range.CopyTo(out);
    }
    UNUSED_METHOD(InWriteSession, TfClientId, BOOL*)
    UNUSED_METHOD(GetStart, TfEditCookie, ITfRange**)
    UNUSED_METHOD(GetEnd, TfEditCookie, ITfRange**)
    HRESULT STDMETHODCALLTYPE GetActiveView(ITfContextView** view) override {
        ++layout_queries; *view = nullptr; return active_view ? active_view.CopyTo(view) : E_NOTIMPL;
    }
    UNUSED_METHOD(EnumViews, IEnumTfContextViews**)
    UNUSED_METHOD(GetProperty, REFGUID, ITfProperty**)
    HRESULT STDMETHODCALLTYPE GetAppProperty(REFGUID guid, ITfReadOnlyProperty** out) override {
        *out = nullptr; if (unknown_scope || guid != GUID_PROP_INPUTSCOPE) return E_NOTIMPL;
        if (app_property_status != S_OK) return app_property_status;
        auto* property = new ScopeProperty; property->scope = input_scope;
        property->value_status = scope_value_status; property->require_text_range = scope_requires_text_range;
        property->query = scope_query; property->enumerate = scope_enumerate;
        *out = property; return S_OK;
    }
    UNUSED_METHOD(TrackProperties, const GUID**, ULONG, const GUID**, ULONG, ITfReadOnlyProperty**)
    UNUSED_METHOD(EnumProperties, IEnumTfProperties**)
    HRESULT STDMETHODCALLTYPE GetDocumentMgr(ITfDocumentMgr** out) override { return document_manager.CopyTo(out); }
    UNUSED_METHOD(CreateRangeBackup, TfEditCookie, ITfRange*, ITfRangeBackup**)
    UNUSED_METHOD(EnumCompositions, IEnumITfCompositionView**)
    UNUSED_METHOD(FindComposition, TfEditCookie, ITfRange*, IEnumITfCompositionView**)
    UNUSED_METHOD(TakeOwnership, TfEditCookie, ITfCompositionView*, ITfCompositionSink*, ITfComposition**)
    UNUSED_METHOD(InsertEmbeddedAtSelection, TfEditCookie, DWORD, IDataObject*, ITfRange**)
};
inline ComPtr<Context> transitory_context(Context* parent) {
    ComPtr<Context> origin; origin.Attach(new Context); origin->static_flags = TF_SS_TRANSITORY;
    ComPtr<ParentCompartment> link; link.Attach(new ParentCompartment);
    link->parent = parent->document_manager;
    static_cast<DocumentManager*>(origin->document_manager.Get())->transitory_parent = link;
    return origin;
}
#undef TEST_REFS
#undef UNUSED_METHOD
} // namespace test_host

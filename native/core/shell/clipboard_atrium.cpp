// Atrium's local clipboard recorder and source (HWND_MESSAGE + AddClipboardFormatListener),
// running on a dedicated STA worker thread with bounded lazy thumbnail decoding.
#include "shell/clipboard_history.h"

#include "log.h"
#include "posted.h"
#include "shell/clipboard_codec.h"
#include "shell/clipboard_store.h"

#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace atrium::clipboard {

namespace {

constexpr UINT kWakeMsg = WM_APP + 1;
constexpr UINT_PTR kRetryOpenTimer = 1;
constexpr UINT kRetryOpenDelayMs = 25;
constexpr int kMaxOpenRetries = 5;
constexpr wchar_t kRecorderClass[] = L"AtriumClipboardRecorder";

int64_t NowUtcFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

std::pair<int, int> ThumbnailBoundsForScale(float scale)
{
    const float s = std::clamp(scale, 1.f, 4.f);
    return {std::max(1, static_cast<int>(std::lround(kImageMaxWDip * s))), std::max(1, static_cast<int>(std::lround(kImageMaxHDip * s)))};
}

HGLOBAL AllocGlobalBytes(const void* data, size_t size)
{
    if (!data || size == 0)
        return nullptr;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!mem)
        return nullptr;
    if (void* dst = GlobalLock(mem)) {
        std::memcpy(dst, data, size);
        GlobalUnlock(mem);
        return mem;
    }
    GlobalFree(mem);
    return nullptr;
}

HGLOBAL BuildUnicodeTextGlobal(const std::wstring& text)
{
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    return AllocGlobalBytes(text.c_str(), bytes);
}

HGLOBAL BuildHDropGlobal(const std::vector<std::wstring>& files)
{
    size_t chars = 1;
    for (const std::wstring& path : files) {
        if (!path.empty())
            chars += path.size() + 1;
    }
    if (chars <= 1)
        return nullptr;
    const size_t totalBytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes);
    if (!mem)
        return nullptr;
    auto* base = static_cast<uint8_t*>(GlobalLock(mem));
    if (!base) {
        GlobalFree(mem);
        return nullptr;
    }
    DROPFILES df{};
    df.pFiles = sizeof(DROPFILES);
    df.fWide = TRUE;
    std::memcpy(base, &df, sizeof(df));
    auto* dst = reinterpret_cast<wchar_t*>(base + sizeof(DROPFILES));
    for (const std::wstring& path : files) {
        if (path.empty())
            continue;
        std::memcpy(dst, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
        dst += path.size() + 1;
    }
    *dst = L'\0';
    GlobalUnlock(mem);
    return mem;
}

HGLOBAL BuildDropEffectGlobal(DWORD effect) { return AllocGlobalBytes(&effect, sizeof(effect)); }

bool ReadGlobalBytes(UINT format, size_t maxBytes, std::vector<uint8_t>& out, bool& tooLarge)
{
    out.clear();
    tooLarge = false;
    HANDLE h = GetClipboardData(format);
    if (!h)
        return false;
    const size_t sz = GlobalSize(h);
    if (sz == 0)
        return false;
    if (sz > maxBytes) {
        tooLarge = true;
        return false;
    }
    const void* ptr = GlobalLock(h);
    if (!ptr)
        return false;
    out.resize(sz);
    std::memcpy(out.data(), ptr, sz);
    GlobalUnlock(h);
    return true;
}

std::wstring ReadClipboardUnicodeText()
{
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h)
        return {};
    const size_t bytes = GlobalSize(h);
    if (bytes < sizeof(wchar_t))
        return {};
    const auto* ptr = static_cast<const wchar_t*>(GlobalLock(h));
    if (!ptr)
        return {};
    const size_t maxChars = bytes / sizeof(wchar_t);
    const size_t len = wcsnlen(ptr, maxChars);
    std::wstring text(ptr, len);
    GlobalUnlock(h);
    return text;
}

std::vector<std::wstring> ReadClipboardFiles()
{
    std::vector<std::wstring> files;
    HANDLE h = GetClipboardData(CF_HDROP);
    if (!h)
        return files;
    auto* drop = reinterpret_cast<HDROP>(h);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
    files.reserve(std::min<UINT>(count, 4096u));
    for (UINT i = 0; i < count && i < 4096u; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0 || len > 32768u)
            continue;
        std::wstring path(len + 1, L'\0');
        const UINT copied = DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size()));
        if (copied > 0) {
            path.resize(copied);
            files.push_back(std::move(path));
        }
    }
    return files;
}

bool TryOpenClipboardForWrite(HWND hwnd)
{
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(hwnd))
            return true;
        SwitchToThread();
    }
    return false;
}

} // namespace

struct AtriumClipboard::Impl {
    struct Action {
        enum class Kind { Remove, Clear, Activate, Fetch, SetPaused, SetLimit };
        Kind kind = Kind::Remove;
        std::wstring id;
        bool boolValue = false;
        size_t sizeValue = 0;
        std::shared_ptr<std::promise<Content>> reply; // Fetch
    };

    Impl(HWND notify, UINT readyMsg, UINT pasteDoneMsg, size_t limit, bool paused, std::wstring storageDir)
        : notify_(notify),
          readyMsg_(readyMsg),
          pasteDoneMsg_(pasteDoneMsg),
          store_(std::move(storageDir)),
          limit_(limit == 0 ? kDefaultLimit : std::min<size_t>(limit, 1000)),
          paused_(paused)
    {
        thread_ = std::thread([this] { Run(); });
        std::unique_lock lock(mu_);
        initCv_.wait(lock, [this] { return initDone_; });
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl()
    {
        HWND h = nullptr;
        {
            std::lock_guard lock(mu_);
            stop_ = true;
            actions_.clear();
            thumbsQueued_ = false;
            thumbIds_.clear();
            h = hwnd_;
        }
        if (h)
            PostMessageW(h, WM_CLOSE, 0, 0);
        if (thread_.joinable())
            thread_.join();
    }

    void QueueRefresh(float scale)
    {
        HWND h = nullptr;
        {
            std::lock_guard lock(mu_);
            if (stop_)
                return;
            scale_ = std::clamp(scale, 1.f, 4.f);
            refreshQueued_ = true;
            h = hwnd_;
        }
        if (h)
            PostMessageW(h, kWakeMsg, 0, 0);
    }

    void QueueThumbnails(std::vector<std::wstring> ids, float scale)
    {
        HWND h = nullptr;
        {
            std::lock_guard lock(mu_);
            if (stop_)
                return;
            thumbIds_ = std::move(ids);
            thumbRequestScale_ = std::clamp(scale, 1.f, 4.f);
            thumbsQueued_ = true;
            h = hwnd_;
        }
        if (h)
            PostMessageW(h, kWakeMsg, 0, 0);
    }

    void QueueAction(Action act)
    {
        HWND h = nullptr;
        {
            std::lock_guard lock(mu_);
            if (stop_)
                return;
            actions_.push_back(std::move(act));
            h = hwnd_;
        }
        if (h)
            PostMessageW(h, kWakeMsg, 0, 0);
    }

    void EnsureWic()
    {
        if (!wic_)
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic_.put()));
    }

    bool DecodeThumbnailForEntry(const std::wstring& id, int maxW, int maxH, IconImage& out)
    {
        std::vector<uint8_t> pngBytes;
        if (!store_.ReadEntryPng(id, pngBytes))
            return false;
        EnsureWic();
        return DecodeScaledImage(wic_.get(), pngBytes, maxW, maxH, out);
    }

    void ReconcileThumbnailScale(float nextScale)
    {
        const auto [nextW, nextH] = ThumbnailBoundsForScale(nextScale);
        activeScale_ = nextScale;
        if (nextW == thumbMaxW_ && nextH == thumbMaxH_)
            return;
        const std::vector<std::wstring> prevIds = thumbs_.CachedIds();
        thumbs_.Clear();
        failedThumbIds_.clear();
        thumbMaxW_ = nextW;
        thumbMaxH_ = nextH;
        for (const std::wstring& id : prevIds) {
            IconImage thumb;
            if (DecodeThumbnailForEntry(id, thumbMaxW_, thumbMaxH_, thumb))
                thumbs_.Put(id, thumbMaxW_, thumbMaxH_, std::move(thumb));
            else
                failedThumbIds_.insert(id);
        }
    }

    void PostSnapshot() const
    {
        if (!notify_)
            return;
        auto snap = std::make_unique<Snapshot>();
        snap->status = Status::Ok;
        snap->bytes = store_.TotalBytes();
        snap->approximate = false;
        snap->paused = paused_;
        const auto& entries = store_.Entries();
        snap->items.reserve(entries.size());
        for (const StoredEntry& e : entries) {
            Item item;
            item.id = e.id;
            item.timestampFileTime = e.timestampFileTime;
            item.kind = e.kind;
            item.text = e.textPreview;
            item.files = e.files;
            item.imageBytes = e.dataBytes;
            item.imageWidth = e.imageWidth;
            item.imageHeight = e.imageHeight;
            if (e.kind == ItemKind::Image) {
                if (auto cached = thumbs_.Peek(e.id, thumbMaxW_, thumbMaxH_))
                    item.image = std::move(*cached);
            }
            snap->items.push_back(std::move(item));
        }
        PostOwned(notify_, readyMsg_, 0, std::move(snap));
    }

    void HandleThumbnailRequest(std::vector<std::wstring> ids, float reqScale)
    {
        const auto [maxW, maxH] = ThumbnailBoundsForScale(reqScale);
        bool changed = false;
        if (maxW != thumbMaxW_ || maxH != thumbMaxH_) {
            thumbs_.Clear();
            failedThumbIds_.clear();
            thumbMaxW_ = maxW;
            thumbMaxH_ = maxH;
            activeScale_ = reqScale;
        }

        const size_t cap = std::min(ids.size(), thumbs_.Capacity());
        for (size_t i = 0; i < cap; ++i) {
            const std::wstring& id = ids[i];
            if (thumbs_.Get(id, thumbMaxW_, thumbMaxH_))
                continue;
            const StoredEntry* entry = store_.Find(id);
            if (!entry || entry->kind != ItemKind::Image || failedThumbIds_.contains(id))
                continue;
            IconImage thumb;
            if (DecodeThumbnailForEntry(id, thumbMaxW_, thumbMaxH_, thumb)) {
                thumbs_.Put(id, thumbMaxW_, thumbMaxH_, std::move(thumb));
                changed = true;
            } else {
                failedThumbIds_.insert(id);
            }
        }
        if (changed)
            PostSnapshot();
    }

    void PrepareActivatePayloads(const StoredEntry& entry, HGLOBAL& primaryMem, UINT& primaryFmt, HGLOBAL& secondaryMem, UINT& secondaryFmt)
    {
        if (entry.kind == ItemKind::Text) {
            std::wstring fullText;
            if (store_.ReadEntryText(entry.id, fullText)) {
                primaryFmt = CF_UNICODETEXT;
                primaryMem = BuildUnicodeTextGlobal(fullText);
            }
            return;
        }
        if (entry.kind == ItemKind::Image) {
            std::vector<uint8_t> pngBytes;
            if (!store_.ReadEntryPng(entry.id, pngBytes))
                return;
            if (cfPng_ != 0) {
                primaryFmt = cfPng_;
                primaryMem = AllocGlobalBytes(pngBytes.data(), pngBytes.size());
            }
            EnsureWic();
            std::vector<uint8_t> dibV5;
            if (!DecodePngToDibV5(wic_.get(), pngBytes, dibV5))
                return;
            HGLOBAL dibMem = AllocGlobalBytes(dibV5.data(), dibV5.size());
            if (!primaryMem) {
                primaryFmt = CF_DIBV5;
                primaryMem = dibMem;
            } else {
                secondaryFmt = CF_DIBV5;
                secondaryMem = dibMem;
            }
            return;
        }
        if (entry.kind == ItemKind::Files) {
            primaryFmt = CF_HDROP;
            primaryMem = BuildHDropGlobal(entry.files);
            if (primaryMem && cfDropEffect_ != 0) {
                secondaryFmt = cfDropEffect_;
                secondaryMem = BuildDropEffectGlobal(DROPEFFECT_COPY);
            }
        }
    }

    void ActivateEntry(const std::wstring& id)
    {
        const StoredEntry* entry = store_.Find(id);
        if (!entry) {
            if (notify_)
                PostMessageW(notify_, pasteDoneMsg_, 0, 0);
            return;
        }

        HGLOBAL primaryMem = nullptr;
        UINT primaryFmt = 0;
        HGLOBAL secondaryMem = nullptr;
        UINT secondaryFmt = 0;
        PrepareActivatePayloads(*entry, primaryMem, primaryFmt, secondaryMem, secondaryFmt);

        auto freePending = [&] {
            if (primaryMem)
                GlobalFree(primaryMem);
            if (secondaryMem)
                GlobalFree(secondaryMem);
        };

        if (!primaryMem || !TryOpenClipboardForWrite(hwnd_)) {
            freePending();
            if (notify_)
                PostMessageW(notify_, pasteDoneMsg_, 0, 0);
            return;
        }

        bool ok = false;
        if (EmptyClipboard()) {
            if (SetClipboardData(primaryFmt, primaryMem)) {
                primaryMem = nullptr;
                ok = true;
            }
            if (ok && secondaryMem && SetClipboardData(secondaryFmt, secondaryMem))
                secondaryMem = nullptr;
        }
        CloseClipboard();
        freePending();

        if (ok) {
            lastHandledSeq_ = GetClipboardSequenceNumber();
            store_.TouchToTop(id, NowUtcFileTime());
            thumbs_.Get(id, thumbMaxW_, thumbMaxH_);
            PostSnapshot();
        }
        if (notify_)
            PostMessageW(notify_, pasteDoneMsg_, ok ? 1 : 0, 0);
    }

    void RunAction(const Action& act)
    {
        if (act.kind == Action::Kind::Remove) {
            if (store_.Remove(act.id)) {
                thumbs_.Erase(act.id);
                failedThumbIds_.erase(act.id);
            }
            PostSnapshot();
        } else if (act.kind == Action::Kind::Clear) {
            store_.Clear();
            thumbs_.Clear();
            failedThumbIds_.clear();
            PostSnapshot();
        } else if (act.kind == Action::Kind::Activate) {
            ActivateEntry(act.id);
        } else if (act.kind == Action::Kind::Fetch) {
            Content content;
            if (!store_.ReadEntryText(act.id, content.text))
                store_.ReadEntryPng(act.id, content.png);
            act.reply->set_value(std::move(content));
        } else if (act.kind == Action::Kind::SetPaused) {
            if (paused_ != act.boolValue) {
                paused_ = act.boolValue;
                if (paused_) {
                    retryCount_ = 0;
                    KillTimer(hwnd_, kRetryOpenTimer);
                }
                PostSnapshot();
            }
        } else if (act.kind == Action::Kind::SetLimit) {
            const size_t next = act.sizeValue == 0 ? kDefaultLimit : std::min<size_t>(act.sizeValue, 1000);
            if (limit_ != next) {
                limit_ = next;
                std::vector<std::wstring> trimmed;
                if (store_.SetLimit(limit_, trimmed)) {
                    for (const std::wstring& id : trimmed) {
                        thumbs_.Erase(id);
                        failedThumbIds_.erase(id);
                    }
                    PostSnapshot();
                }
            }
        }
    }

    void DrainPending()
    {
        for (;;) {
            Action act;
            bool hasAction = false;
            bool doRefresh = false;
            float nextScale = activeScale_;
            bool doThumbs = false;
            std::vector<std::wstring> thumbIds;
            float thumbScale = activeScale_;
            {
                std::lock_guard lock(mu_);
                if (stop_)
                    return;
                if (!actions_.empty()) {
                    act = std::move(actions_.front());
                    actions_.pop_front();
                    hasAction = true;
                } else if (refreshQueued_) {
                    refreshQueued_ = false;
                    nextScale = scale_;
                    doRefresh = true;
                } else if (thumbsQueued_) {
                    thumbsQueued_ = false;
                    thumbIds = std::move(thumbIds_);
                    thumbScale = thumbRequestScale_;
                    doThumbs = true;
                } else {
                    return;
                }
            }
            if (hasAction)
                RunAction(act);
            else if (doRefresh) {
                ReconcileThumbnailScale(nextScale);
                PostSnapshot();
            } else if (doThumbs) {
                HandleThumbnailRequest(std::move(thumbIds), thumbScale);
            }
        }
    }

    std::vector<FormatEntry> ReadAvailableFormats() const
    {
        std::vector<FormatEntry> formats;
        for (UINT fmt = EnumClipboardFormats(0); fmt != 0; fmt = EnumClipboardFormats(fmt)) {
            FormatEntry entry;
            entry.id = fmt;
            if (fmt == cfPng_) {
                entry.name = L"PNG";
            } else if (fmt == cfExclude_) {
                entry.name = L"ExcludeClipboardContentFromMonitorProcessing";
            } else if (fmt == cfViewerIgnore_) {
                entry.name = L"Clipboard Viewer Ignore";
            } else if (fmt == cfCanInclude_) {
                entry.name = L"CanIncludeInClipboardHistory";
                if (HANDLE h = GetClipboardData(fmt); h && GlobalSize(h) >= sizeof(DWORD)) {
                    if (const auto* ptr = static_cast<const DWORD*>(GlobalLock(h))) {
                        entry.dwordValue = *ptr;
                        GlobalUnlock(h);
                    }
                }
            }
            formats.push_back(std::move(entry));
        }
        return formats;
    }

    void TryReadClipboard()
    {
        if (paused_)
            return;
        const DWORD seq = GetClipboardSequenceNumber();
        if (seq != 0 && seq == lastHandledSeq_)
            return;
        if (!OpenClipboard(hwnd_)) {
            if (retryCount_ < kMaxOpenRetries) {
                ++retryCount_;
                SetTimer(hwnd_, kRetryOpenTimer, kRetryOpenDelayMs, nullptr);
            }
            return;
        }
        retryCount_ = 0;

        const std::vector<FormatEntry> formats = ReadAvailableFormats();
        if (ShouldExcludeClipboard(formats)) {
            CloseClipboard();
            lastHandledSeq_ = seq;
            return;
        }
        const ItemKind kind = PickClipboardKind(formats);
        if (kind == ItemKind::Other) {
            CloseClipboard();
            lastHandledSeq_ = seq;
            return;
        }

        std::vector<std::wstring> files;
        std::wstring text;
        std::vector<uint8_t> rawPng;
        std::vector<uint8_t> rawDib;
        bool pngTooLarge = false;

        if (kind == ItemKind::Files) {
            files = ReadClipboardFiles();
        } else if (kind == ItemKind::Image) {
            if (cfPng_ != 0 && IsClipboardFormatAvailable(cfPng_))
                ReadGlobalBytes(cfPng_, kMaxImageBytes, rawPng, pngTooLarge);
            if (!pngTooLarge && rawPng.empty()) {
                bool dibTooLarge = false;
                if (IsClipboardFormatAvailable(CF_DIBV5))
                    ReadGlobalBytes(CF_DIBV5, kMaxDibReadBytes, rawDib, dibTooLarge);
                else if (IsClipboardFormatAvailable(CF_DIB))
                    ReadGlobalBytes(CF_DIB, kMaxDibReadBytes, rawDib, dibTooLarge);
            }
        } else if (kind == ItemKind::Text) {
            text = ReadClipboardUnicodeText();
        }
        CloseClipboard();
        lastHandledSeq_ = seq;

        if (pngTooLarge)
            return;

        const int64_t now = NowUtcFileTime();
        std::wstring entryId;
        bool deduped = false;
        std::vector<std::wstring> trimmed;
        bool saved = false;

        if (kind == ItemKind::Files && !files.empty()) {
            saved = store_.AddFiles(std::move(files), now, limit_, entryId, deduped, trimmed);
        } else if (kind == ItemKind::Text && !text.empty()) {
            saved = store_.AddText(text, now, limit_, entryId, deduped, trimmed);
        } else if (kind == ItemKind::Image) {
            EnsureWic();
            int w = 0, h = 0;
            if (!rawPng.empty() && InspectPngBytes(wic_.get(), rawPng.data(), rawPng.size(), w, h)) {
                saved = store_.AddPng(std::move(rawPng), w, h, now, limit_, entryId, deduped, trimmed);
            } else if (!rawDib.empty()) {
                std::vector<uint8_t> encodedPng;
                if (EncodeDibBytesToPng(wic_.get(), rawDib.data(), rawDib.size(), encodedPng, w, h) && encodedPng.size() <= kMaxImageBytes)
                    saved = store_.AddPng(std::move(encodedPng), w, h, now, limit_, entryId, deduped, trimmed);
            }
        }

        if (saved) {
            for (const std::wstring& dropId : trimmed) {
                thumbs_.Erase(dropId);
                failedThumbIds_.erase(dropId);
            }
            if (deduped)
                thumbs_.Get(entryId, thumbMaxW_, thumbMaxH_);
            PostSnapshot();
        }
    }

    void OnClipboardUpdate()
    {
        retryCount_ = 0;
        KillTimer(hwnd_, kRetryOpenTimer);
        TryReadClipboard();
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        if (msg == WM_CREATE) {
            AddClipboardFormatListener(hwnd);
            return 0;
        }
        if (msg == WM_CLIPBOARDUPDATE) {
            self->OnClipboardUpdate();
            return 0;
        }
        if (msg == WM_TIMER && wParam == kRetryOpenTimer) {
            KillTimer(hwnd, kRetryOpenTimer);
            self->TryReadClipboard();
            return 0;
        }
        if (msg == kWakeMsg) {
            self->DrainPending();
            return 0;
        }
        if (msg == WM_CLOSE) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (msg == WM_DESTROY) {
            RemoveClipboardFormatListener(hwnd);
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void Run()
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = inst;
        wc.lpszClassName = kRecorderClass;
        RegisterClassExW(&wc);

        HWND created = CreateWindowExW(0, kRecorderClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, this);
        {
            std::lock_guard lock(mu_);
            hwnd_ = created;
            initDone_ = true;
        }
        initCv_.notify_all();

        if (!created) {
            Log(L"clipboard: failed to create recorder window (%lu)", GetLastError());
            if (SUCCEEDED(com))
                CoUninitialize();
            return;
        }

        cfPng_ = RegisterClipboardFormatW(L"PNG");
        cfExclude_ = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
        cfCanInclude_ = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        cfViewerIgnore_ = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");
        cfDropEffect_ = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);

        store_.Load(limit_);
        DrainPending();

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        {
            std::lock_guard lock(mu_);
            hwnd_ = nullptr;
        }
        wic_ = nullptr;
        thumbs_.Clear();
        if (SUCCEEDED(com))
            CoUninitialize();
    }

private:
    HWND notify_ = nullptr;
    UINT readyMsg_ = 0;
    UINT pasteDoneMsg_ = 0;
    ClipboardDiskStore store_;

    std::mutex mu_;
    std::condition_variable initCv_;
    bool initDone_ = false;
    bool stop_ = false;
    HWND hwnd_ = nullptr;
    bool refreshQueued_ = false;
    float scale_ = 1.f;
    bool thumbsQueued_ = false;
    std::vector<std::wstring> thumbIds_;
    float thumbRequestScale_ = 1.f;
    std::deque<Action> actions_;
    std::thread thread_;

    // Worker-thread state only.
    size_t limit_ = kDefaultLimit;
    bool paused_ = false;
    float activeScale_ = 1.f;
    int thumbMaxW_ = static_cast<int>(kImageMaxWDip);
    int thumbMaxH_ = static_cast<int>(kImageMaxHDip);
    ThumbnailCache thumbs_{kMaxThumbnailCache};
    std::unordered_set<std::wstring> failedThumbIds_;
    winrt::com_ptr<IWICImagingFactory> wic_;
    DWORD lastHandledSeq_ = 0;
    int retryCount_ = 0;
    UINT cfPng_ = 0;
    UINT cfExclude_ = 0;
    UINT cfCanInclude_ = 0;
    UINT cfViewerIgnore_ = 0;
    UINT cfDropEffect_ = 0;
};

AtriumClipboard::AtriumClipboard(HWND notify, UINT readyMsg, UINT pasteDoneMsg, size_t limit, bool paused, std::wstring storageDir)
    : impl_(std::make_unique<Impl>(notify, readyMsg, pasteDoneMsg, limit, paused, std::move(storageDir)))
{
}

AtriumClipboard::~AtriumClipboard() = default;

void AtriumClipboard::RequestRefresh(float scale) { impl_->QueueRefresh(scale); }

void AtriumClipboard::RequestThumbnails(const std::vector<std::wstring>& ids, float scale) { impl_->QueueThumbnails(ids, scale); }

void AtriumClipboard::Remove(std::wstring id) { impl_->QueueAction({Impl::Action::Kind::Remove, std::move(id)}); }

void AtriumClipboard::Clear() { impl_->QueueAction({Impl::Action::Kind::Clear}); }

void AtriumClipboard::Activate(std::wstring id) { impl_->QueueAction({Impl::Action::Kind::Activate, std::move(id)}); }

Content AtriumClipboard::Fetch(const std::wstring& id)
{
    auto reply = std::make_shared<std::promise<Content>>();
    auto answer = reply->get_future();
    impl_->QueueAction({Impl::Action::Kind::Fetch, id, false, 0, std::move(reply)});
    return answer.wait_for(std::chrono::seconds(2)) == std::future_status::ready ? answer.get() : Content{};
}

void AtriumClipboard::SetPaused(bool paused) { impl_->QueueAction({Impl::Action::Kind::SetPaused, {}, paused}); }

void AtriumClipboard::SetLimit(size_t limit) { impl_->QueueAction({Impl::Action::Kind::SetLimit, {}, false, limit}); }

} // namespace atrium::clipboard

// OLE IDropTarget implementation for HWND file drops via CF_HDROP or Shell IDList Array (LINK or COPY only).
#include "shell/drop_target.h"

#include "log.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <utility>

namespace atrium::drop_target {

namespace {

constexpr size_t kMaxDropPaths = 512;
constexpr UINT kMaxPathChars = 32768;

bool ValidPidlInBuffer(const uint8_t* buf, size_t maxBytes)
{
    size_t offset = 0;
    while (offset + sizeof(USHORT) <= maxBytes) {
        USHORT cb = 0;
        std::memcpy(&cb, buf + offset, sizeof(cb));
        if (cb == 0)
            return true;
        if (cb < sizeof(USHORT) || cb > maxBytes - offset)
            return false;
        offset += cb;
    }
    return false;
}

CLIPFORMAT ShellIdListFormat()
{
    static const auto kFmt = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    return kFmt;
}

std::vector<std::wstring> ExtractFromHDrop(IDataObject* data)
{
    std::vector<std::wstring> paths;
    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM sm{};
    if (!data || FAILED(data->GetData(&fe, &sm)) || sm.tymed != TYMED_HGLOBAL || !sm.hGlobal)
        return paths;

    if (auto* drop = static_cast<HDROP>(GlobalLock(sm.hGlobal))) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count && paths.size() < kMaxDropPaths; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0 || len >= kMaxPathChars)
                continue;
            std::wstring path(len + 1, L'\0');
            if (const UINT copied = DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())); copied > 0 && copied < kMaxPathChars) {
                path.resize(copied);
                paths.push_back(std::move(path));
            }
        }
        GlobalUnlock(sm.hGlobal);
    }
    ReleaseStgMedium(&sm);
    return paths;
}

std::wstring ResolveShellIdListPath(PCIDLIST_ABSOLUTE parentPidl, PCUIDLIST_RELATIVE childPidl)
{
    PIDLIST_ABSOLUTE fullPidl = ILCombine(parentPidl, childPidl);
    if (!fullPidl)
        return {};
    std::wstring resolved;
    winrt::com_ptr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromIDList(fullPidl, IID_PPV_ARGS(item.put()))) && item) {
        PWSTR rawPath = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) && rawPath) {
            if (*rawPath != L'\0')
                resolved.assign(rawPath);
            CoTaskMemFree(rawPath);
        }
    }
    CoTaskMemFree(fullPidl);
    return resolved;
}

std::vector<std::wstring> ExtractFromShellIdList(IDataObject* data)
{
    std::vector<std::wstring> paths;
    const CLIPFORMAT cf = ShellIdListFormat();
    if (!data || cf == 0)
        return paths;
    FORMATETC fe{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM sm{};
    if (FAILED(data->GetData(&fe, &sm)) || sm.tymed != TYMED_HGLOBAL || !sm.hGlobal)
        return paths;

    const SIZE_T byteSize = GlobalSize(sm.hGlobal);
    const auto* bytes = static_cast<const uint8_t*>(GlobalLock(sm.hGlobal));
    if (!bytes) {
        ReleaseStgMedium(&sm);
        return paths;
    }

    if (byteSize >= sizeof(CIDA)) {
        const auto* cida = reinterpret_cast<const CIDA*>(bytes);
        const size_t minHeader = sizeof(UINT) + static_cast<size_t>(cida->cidl + 1) * sizeof(UINT);
        if (cida->cidl <= kMaxDropPaths && minHeader <= byteSize && cida->aoffset[0] < byteSize &&
            ValidPidlInBuffer(bytes + cida->aoffset[0], byteSize - cida->aoffset[0])) {
            const auto* parentPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(bytes + cida->aoffset[0]);
            for (UINT i = 1; i <= cida->cidl; ++i) {
                const UINT off = cida->aoffset[i];
                if (off >= byteSize || !ValidPidlInBuffer(bytes + off, byteSize - off))
                    continue;
                std::wstring resolved = ResolveShellIdListPath(parentPidl, reinterpret_cast<PCUIDLIST_RELATIVE>(bytes + off));
                if (!resolved.empty())
                    paths.push_back(std::move(resolved));
            }
        }
    }
    GlobalUnlock(sm.hGlobal);
    ReleaseStgMedium(&sm);
    return paths;
}

struct WindowDropTarget : winrt::implements<WindowDropTarget, IDropTarget> {
    Callbacks cb;
    bool hasFiles = false;

    explicit WindowDropTarget(Callbacks callbacks) : cb(std::move(callbacks)) {}

    DWORD ResolveEffect(POINTL pt, DWORD offered, bool checkEnter) const
    {
        if (!hasFiles)
            return DROPEFFECT_NONE;
        const DWORD allowed = AllowedDropEffect(offered);
        if (allowed == DROPEFFECT_NONE)
            return DROPEFFECT_NONE;
        const POINT screenPt{pt.x, pt.y};
        if (checkEnter) {
            if (cb.onEnter && !cb.onEnter(screenPt))
                return DROPEFFECT_NONE;
        } else if (cb.onOver && !cb.onOver(screenPt)) {
            return DROPEFFECT_NONE;
        }
        return allowed;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD /*keyState*/, POINTL pt, DWORD* effect) noexcept override
    {
        if (!effect)
            return E_INVALIDARG;
        hasFiles = HasFileDropData(data);
        *effect = ResolveEffect(pt, *effect, true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD /*keyState*/, POINTL pt, DWORD* effect) noexcept override
    {
        if (!effect)
            return E_INVALIDARG;
        *effect = ResolveEffect(pt, *effect, false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() noexcept override
    {
        hasFiles = false;
        if (cb.onLeave)
            cb.onLeave();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD /*keyState*/, POINTL pt, DWORD* effect) noexcept override
    {
        if (!effect)
            return E_INVALIDARG;
        const bool hadFiles = hasFiles || HasFileDropData(data);
        hasFiles = false;
        if (cb.onLeave)
            cb.onLeave();
        const DWORD allowed = AllowedDropEffect(*effect);
        if (!hadFiles || allowed == DROPEFFECT_NONE || !data) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        const std::vector<std::wstring> paths = ExtractPathsFromDataObject(data);
        if (paths.empty()) {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        const bool accepted = !cb.onDrop || cb.onDrop(POINT{pt.x, pt.y}, paths);
        *effect = accepted ? allowed : DROPEFFECT_NONE;
        return S_OK;
    }
};

} // namespace

DWORD AllowedDropEffect(DWORD offeredEffects)
{
    if ((offeredEffects & DROPEFFECT_LINK) != 0)
        return DROPEFFECT_LINK;
    if ((offeredEffects & DROPEFFECT_COPY) != 0)
        return DROPEFFECT_COPY;
    return DROPEFFECT_NONE;
}

bool HasFileDropData(IDataObject* data)
{
    if (!data)
        return false;
    FORMATETC feDrop{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (data->QueryGetData(&feDrop) == S_OK)
        return true;
    const CLIPFORMAT cfIdList = ShellIdListFormat();
    if (cfIdList != 0) {
        FORMATETC feIdList{cfIdList, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (data->QueryGetData(&feIdList) == S_OK)
            return true;
    }
    return false;
}

std::vector<std::wstring> ExtractPathsFromDataObject(IDataObject* data)
{
    std::vector<std::wstring> paths = ExtractFromHDrop(data);
    if (!paths.empty())
        return paths;
    return ExtractFromShellIdList(data);
}

DropTarget::DropTarget(HWND hwnd, Callbacks callbacks) : hwnd_(hwnd)
{
    if (!hwnd_ || !IsWindow(hwnd_))
        return;
    target_ = winrt::make<WindowDropTarget>(std::move(callbacks));
    const HRESULT hr = RegisterDragDrop(hwnd_, target_.get());
    if (SUCCEEDED(hr)) {
        registered_ = true;
    } else {
        Log(L"drop_target: RegisterDragDrop failed (0x%08lX)", static_cast<unsigned long>(hr));
        target_ = nullptr;
    }
}

DropTarget::~DropTarget()
{
    if (registered_ && hwnd_ && IsWindow(hwnd_))
        RevokeDragDrop(hwnd_);
    registered_ = false;
    target_ = nullptr;
}

} // namespace atrium::drop_target

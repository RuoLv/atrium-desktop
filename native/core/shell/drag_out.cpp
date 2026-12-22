// System drag-out implementation: shell file data objects, CF_UNICODETEXT, and PNG + CF_DIBV5 + temp CF_HDROP.
#include "shell/drag_out.h"

#include "log.h"

#include <ole2.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace atrium::drag_out {

namespace {

constexpr uint64_t kMaxDecodedBitmapBytes = 128ULL * 1024ULL * 1024ULL;
constexpr int kMaxDragThumbPx = 200;

struct ScopedPidl {
    PIDLIST_ABSOLUTE pidl = nullptr;
    ScopedPidl() = default;
    explicit ScopedPidl(PIDLIST_ABSOLUTE p) : pidl(p) {}
    ScopedPidl(const ScopedPidl&) = delete;
    ScopedPidl& operator=(const ScopedPidl&) = delete;
    ScopedPidl(ScopedPidl&& other) noexcept : pidl(other.pidl) { other.pidl = nullptr; }
    ScopedPidl& operator=(ScopedPidl&& other) noexcept
    {
        if (this != &other) {
            CoTaskMemFree(pidl);
            pidl = other.pidl;
            other.pidl = nullptr;
        }
        return *this;
    }
    ~ScopedPidl() { CoTaskMemFree(pidl); }
};

int64_t FileTimeToInt64(const FILETIME& ft) { return static_cast<int64_t>((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime); }

int64_t NowFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToInt64(ft);
}

std::wstring NormalizeSlashes(std::wstring_view path)
{
    std::wstring out(path);
    if (!out.starts_with(L"\\\\?\\") && !out.starts_with(L"\\\\.\\")) {
        for (wchar_t& ch : out) {
            if (ch == L'/')
                ch = L'\\';
        }
    }
    return out;
}

HGLOBAL AllocBytesHGlobal(const void* data, size_t size)
{
    if (size == 0)
        return nullptr;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!mem)
        return nullptr;
    void* locked = GlobalLock(mem);
    if (!locked) {
        GlobalFree(mem);
        return nullptr;
    }
    std::memcpy(locked, data, size);
    GlobalUnlock(mem);
    return mem;
}

HGLOBAL CloneHGlobal(HGLOBAL src)
{
    if (!src)
        return nullptr;
    const SIZE_T size = GlobalSize(src);
    if (size == 0)
        return nullptr;
    const void* lockedSrc = GlobalLock(src);
    if (!lockedSrc)
        return nullptr;
    HGLOBAL dst = AllocBytesHGlobal(lockedSrc, size);
    GlobalUnlock(src);
    return dst;
}

HGLOBAL BuildDropFilesHGlobal(const std::wstring& path)
{
    if (path.empty())
        return nullptr;
    const size_t chars = path.size() + 2; // double null-terminated
    const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!mem)
        return nullptr;
    auto* df = static_cast<DROPFILES*>(GlobalLock(mem));
    if (!df) {
        GlobalFree(mem);
        return nullptr;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    std::memcpy(dst, path.data(), path.size() * sizeof(wchar_t));
    dst[path.size()] = L'\0';
    dst[path.size() + 1] = L'\0';
    GlobalUnlock(mem);
    return mem;
}

bool CloneMedium(const FORMATETC& fe, const STGMEDIUM& src, STGMEDIUM& dst)
{
    dst = {};
    if (src.tymed == TYMED_HGLOBAL && src.hGlobal) {
        HGLOBAL copy = CloneHGlobal(src.hGlobal);
        if (!copy)
            return false;
        dst.tymed = TYMED_HGLOBAL;
        dst.hGlobal = copy;
        return true;
    }
    if (src.tymed == TYMED_GDI && src.hBitmap) {
        HANDLE copy = OleDuplicateData(src.hBitmap, fe.cfFormat, GMEM_MOVEABLE);
        if (!copy)
            return false;
        dst.tymed = TYMED_GDI;
        dst.hBitmap = static_cast<HBITMAP>(copy);
        return true;
    }
    if (src.tymed == TYMED_ISTREAM && src.pstm) {
        src.pstm->AddRef();
        dst.tymed = TYMED_ISTREAM;
        dst.pstm = src.pstm;
        return true;
    }
    return false;
}

class MemoryDataObject : public winrt::implements<MemoryDataObject, IDataObject> {
public:
    MemoryDataObject() = default;
    MemoryDataObject(const MemoryDataObject&) = delete;
    MemoryDataObject& operator=(const MemoryDataObject&) = delete;
    MemoryDataObject(MemoryDataObject&&) = delete;
    MemoryDataObject& operator=(MemoryDataObject&&) = delete;
    ~MemoryDataObject() override
    {
        for (Entry& e : entries_) {
            if (e.fe.ptd) {
                CoTaskMemFree(e.fe.ptd);
                e.fe.ptd = nullptr;
            }
            ReleaseStgMedium(&e.sm);
        }
    }

    int FindMatch(const FORMATETC& query, bool requireTymed) const
    {
        for (size_t i = 0; i < entries_.size(); ++i) {
            const FORMATETC& e = entries_[i].fe;
            if (e.cfFormat == query.cfFormat && e.dwAspect == query.dwAspect && e.lindex == query.lindex && (!requireTymed || (e.tymed & query.tymed) != 0)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool SetHGlobal(CLIPFORMAT cf, HGLOBAL mem)
    {
        if (!mem)
            return false;
        FORMATETC fe{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM sm{};
        sm.tymed = TYMED_HGLOBAL;
        sm.hGlobal = mem;
        if (FAILED(SetData(&fe, &sm, TRUE))) {
            GlobalFree(mem);
            return false;
        }
        return true;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* formatIn, STGMEDIUM* mediumOut) noexcept override
    {
        if (!formatIn || !mediumOut)
            return E_INVALIDARG;
        *mediumOut = {};
        const int idx = FindMatch(*formatIn, true);
        if (idx < 0)
            return FindMatch(*formatIn, false) >= 0 ? DV_E_TYMED : DV_E_FORMATETC;
        return CloneMedium(entries_[static_cast<size_t>(idx)].fe, entries_[static_cast<size_t>(idx)].sm, *mediumOut) ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) noexcept override { return DATA_E_FORMATETC; }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* formatIn) noexcept override
    {
        if (!formatIn)
            return E_INVALIDARG;
        if (FindMatch(*formatIn, true) >= 0)
            return S_OK;
        return FindMatch(*formatIn, false) >= 0 ? DV_E_TYMED : DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* formatIn, FORMATETC* formatOut) noexcept override
    {
        if (!formatOut)
            return E_INVALIDARG;
        *formatOut = formatIn ? *formatIn : FORMATETC{};
        formatOut->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* formatIn, STGMEDIUM* mediumIn, BOOL release) noexcept override
    {
        if (!formatIn || !mediumIn)
            return E_INVALIDARG;

        STGMEDIUM stored{};
        if (release != FALSE) {
            stored = *mediumIn;
        } else if (!CloneMedium(*formatIn, *mediumIn, stored)) {
            return E_NOTIMPL;
        }

        FORMATETC fe = *formatIn;
        fe.ptd = nullptr;
        const int existing = FindMatch(fe, false);
        if (existing >= 0) {
            Entry& dst = entries_[static_cast<size_t>(existing)];
            if (dst.fe.ptd)
                CoTaskMemFree(dst.fe.ptd);
            ReleaseStgMedium(&dst.sm);
            dst.fe = fe;
            dst.sm = stored;
        } else {
            entries_.push_back({fe, stored});
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** enumOut) noexcept override
    {
        if (!enumOut)
            return E_INVALIDARG;
        *enumOut = nullptr;
        if (direction != DATADIR_GET)
            return E_NOTIMPL;
        std::vector<FORMATETC> fmts;
        fmts.reserve(entries_.size());
        for (const Entry& e : entries_)
            fmts.push_back(e.fe);
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(fmts.size()), fmts.empty() ? nullptr : fmts.data(), enumOut);
    }

    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) noexcept override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    struct Entry {
        FORMATETC fe{};
        STGMEDIUM sm{};
    };

    std::vector<Entry> entries_;
};

struct DragDropSource : winrt::implements<DragDropSource, IDropSource> {
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escapePressed, DWORD keyState) noexcept override
    {
        if (escapePressed != FALSE)
            return DRAGDROP_S_CANCEL;
        if ((keyState & (MK_LBUTTON | MK_RBUTTON)) == 0)
            return DRAGDROP_S_DROP;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD /*effect*/) noexcept override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

bool DecodePngToBgra(std::span<const uint8_t> pngBytes, int maxDim, UINT& widthOut, UINT& heightOut, bool premultiplied, std::vector<uint8_t>& bgraOut)
{
    widthOut = 0;
    heightOut = 0;
    bgraOut.clear();
    if (pngBytes.empty() || pngBytes.size() > static_cast<size_t>((std::numeric_limits<DWORD>::max)()))
        return false;

    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) || !wic)
        return false;

    winrt::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngBytes.data()), static_cast<DWORD>(pngBytes.size()))))
        return false;

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
        return false;

    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        return false;

    UINT srcW = 0;
    UINT srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0)
        return false;

    UINT dstW = srcW;
    UINT dstH = srcH;
    winrt::com_ptr<IWICBitmapSource> source = frame;
    if (maxDim > 0 && (static_cast<int>(srcW) > maxDim || static_cast<int>(srcH) > maxDim)) {
        const double scale = static_cast<double>(maxDim) / static_cast<double>(std::max(srcW, srcH));
        dstW = std::max(1u, static_cast<UINT>(std::lround(srcW * scale)));
        dstH = std::max(1u, static_cast<UINT>(std::lround(srcH * scale)));
        winrt::com_ptr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(scaler.put())) || FAILED(scaler->Initialize(frame.get(), dstW, dstH, WICBitmapInterpolationModeFant)))
            return false;
        source = scaler;
    }

    const uint64_t totalBytes = static_cast<uint64_t>(dstW) * static_cast<uint64_t>(dstH) * 4ULL;
    if (totalBytes == 0 || totalBytes > kMaxDecodedBitmapBytes)
        return false;

    winrt::com_ptr<IWICFormatConverter> conv;
    const WICPixelFormatGUID targetFmt = premultiplied ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat32bppBGRA;
    if (FAILED(wic->CreateFormatConverter(conv.put())) ||
        FAILED(conv->Initialize(source.get(), targetFmt, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    const UINT stride = dstW * 4u;
    bgraOut.resize(static_cast<size_t>(totalBytes));
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(bgraOut.size()), bgraOut.data()))) {
        bgraOut.clear();
        return false;
    }
    widthOut = dstW;
    heightOut = dstH;
    return true;
}

void AttachPngDragImage(IDataObject* dataObj, std::span<const uint8_t> pngBytes)
{
    if (!dataObj || pngBytes.empty())
        return;
    UINT w = 0;
    UINT h = 0;
    std::vector<uint8_t> pixels;
    if (!DecodePngToBgra(pngBytes, kMaxDragThumbPx, w, h, true, pixels))
        return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(w);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down DIB for SHDRAGIMAGE
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp)
            DeleteObject(bmp);
        return;
    }
    std::memcpy(bits, pixels.data(), pixels.size());

    winrt::com_ptr<IDragSourceHelper> helper;
    if (FAILED(CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(helper.put()))) || !helper) {
        DeleteObject(bmp);
        return;
    }

    SHDRAGIMAGE sdi{};
    sdi.sizeDragImage = {static_cast<LONG>(w), static_cast<LONG>(h)};
    sdi.ptOffset = {static_cast<LONG>(w / 2), static_cast<LONG>(h / 2)};
    sdi.hbmpDragImage = bmp;
    sdi.crColorKey = CLR_NONE;
    if (FAILED(helper->InitializeFromBitmap(&sdi, dataObj)))
        DeleteObject(bmp);
}

DragResult RunSystemDrag(HWND owner, IDataObject* dataObj)
{
    DragResult res;
    if (!dataObj) {
        res.hr = E_INVALIDARG;
        return res;
    }
    auto source = winrt::make<DragDropSource>();
    DWORD effect = DROPEFFECT_NONE;
    res.hr = SHDoDragDrop(owner, dataObj, source.get(), kAllowedEffects, &effect);
    res.effect = effect & kAllowedEffects;
    res.dropped = res.hr == DRAGDROP_S_DROP && res.effect != DROPEFFECT_NONE;
    return res;
}

} // namespace

winrt::com_ptr<IDataObject> CreateFilesDataObject(std::span<const std::wstring> paths)
{
    if (paths.empty())
        return nullptr;

    std::vector<winrt::com_ptr<IShellItem>> items;
    std::vector<ScopedPidl> itemPidls;
    items.reserve(paths.size());
    itemPidls.reserve(paths.size());

    for (const std::wstring& raw : paths) {
        if (raw.empty())
            continue;
        const std::wstring normalized = NormalizeSlashes(raw);
        winrt::com_ptr<IShellItem> item;
        if (FAILED(SHCreateItemFromParsingName(normalized.c_str(), nullptr, IID_PPV_ARGS(item.put()))) || !item)
            continue;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(SHGetIDListFromObject(item.get(), &pidl)) || !pidl)
            continue;
        items.push_back(std::move(item));
        itemPidls.emplace_back(pidl);
    }
    if (items.empty())
        return nullptr;

    // Follow Files' ShellDataObject: share a common parent with single-child PIDLs when possible;
    // fall back to Desktop + full PIDLs for items across different directories.
    winrt::com_ptr<IShellItem> commonParent;
    if (SUCCEEDED(items[0]->GetParent(commonParent.put())) && commonParent) {
        for (size_t i = 1; i < items.size(); ++i) {
            winrt::com_ptr<IShellItem> parent;
            int order = 0;
            if (FAILED(items[i]->GetParent(parent.put())) || !parent || FAILED(commonParent->Compare(parent.get(), SICHINT_CANONICAL, &order)) || order != 0) {
                commonParent = nullptr;
                break;
            }
        }
    }

    ScopedPidl parentPidl;
    if (commonParent) {
        if (FAILED(SHGetIDListFromObject(commonParent.get(), &parentPidl.pidl)) || !parentPidl.pidl)
            return nullptr;
    } else {
        winrt::com_ptr<IShellFolder> desktop;
        if (FAILED(SHGetDesktopFolder(desktop.put())) || !desktop || FAILED(SHGetIDListFromObject(desktop.get(), &parentPidl.pidl)) || !parentPidl.pidl)
            return nullptr;
    }

    std::vector<PCITEMID_CHILD> childPidls;
    childPidls.reserve(itemPidls.size());
    for (const ScopedPidl& sp : itemPidls)
        childPidls.push_back(commonParent ? ILFindLastID(sp.pidl) : sp.pidl);

    winrt::com_ptr<IDataObject> dataObj;
    if (FAILED(SHCreateDataObject(parentPidl.pidl, static_cast<UINT>(childPidls.size()), childPidls.data(), nullptr, IID_PPV_ARGS(dataObj.put()))))
        return nullptr;
    return dataObj;
}

winrt::com_ptr<IDataObject> CreateTextDataObject(std::wstring_view text)
{
    if (text.empty())
        return nullptr;
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem)
        return nullptr;
    auto* dst = static_cast<wchar_t*>(GlobalLock(mem));
    if (!dst) {
        GlobalFree(mem);
        return nullptr;
    }
    std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
    dst[text.size()] = L'\0';
    GlobalUnlock(mem);

    auto obj = winrt::make_self<MemoryDataObject>();
    if (!obj->SetHGlobal(CF_UNICODETEXT, mem))
        return nullptr;
    return obj;
}

std::vector<uint8_t> BuildDibV5FromPng(std::span<const uint8_t> pngBytes, int* widthOut, int* heightOut)
{
    if (widthOut)
        *widthOut = 0;
    if (heightOut)
        *heightOut = 0;

    UINT w = 0;
    UINT h = 0;
    std::vector<uint8_t> topDown;
    if (!DecodePngToBgra(pngBytes, 0, w, h, false, topDown))
        return {};

    const size_t stride = static_cast<size_t>(w) * 4u;
    std::vector<uint8_t> out(sizeof(BITMAPV5HEADER) + topDown.size());
    BITMAPV5HEADER hdr{};
    hdr.bV5Size = sizeof(BITMAPV5HEADER);
    hdr.bV5Width = static_cast<LONG>(w);
    hdr.bV5Height = static_cast<LONG>(h); // positive height: bottom-up DIB for broad app compatibility
    hdr.bV5Planes = 1;
    hdr.bV5BitCount = 32;
    hdr.bV5Compression = BI_BITFIELDS;
    hdr.bV5SizeImage = static_cast<DWORD>(topDown.size());
    hdr.bV5RedMask = 0x00FF0000;
    hdr.bV5GreenMask = 0x0000FF00;
    hdr.bV5BlueMask = 0x000000FF;
    hdr.bV5AlphaMask = 0xFF000000;
    hdr.bV5CSType = LCS_sRGB;
    hdr.bV5Intent = LCS_GM_IMAGES;
    std::memcpy(out.data(), &hdr, sizeof(hdr));

    uint8_t* dstPixels = out.data() + sizeof(BITMAPV5HEADER);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(dstPixels + static_cast<size_t>(y) * stride, topDown.data() + static_cast<size_t>(h - 1 - y) * stride, stride);

    if (widthOut)
        *widthOut = static_cast<int>(w);
    if (heightOut)
        *heightOut = static_cast<int>(h);
    return out;
}

std::wstring DefaultTempDragDir()
{
    std::array<wchar_t, MAX_PATH + 1> tempBase{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(tempBase.size()), tempBase.data());
    if (len == 0 || len >= tempBase.size())
        return {};
    std::wstring dir(tempBase.data(), len);
    if (!dir.empty() && dir.back() != L'\\')
        dir.push_back(L'\\');
    dir += L"Atrium\\drag";
    return dir;
}

size_t PruneTempDragFiles(const std::wstring& dir, int64_t nowFileTime, int64_t maxAgeTicks)
{
    if (dir.empty() || maxAgeTicks < 0)
        return 0;
    std::wstring clean = dir;
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/'))
        clean.pop_back();

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((clean + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
        return 0;

    size_t deleted = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        const int64_t written = FileTimeToInt64(fd.ftLastWriteTime);
        if (nowFileTime > written && (nowFileTime - written) > maxAgeTicks) {
            if (DeleteFileW((clean + L"\\" + fd.cFileName).c_str()) != FALSE)
                ++deleted;
        }
    } while (FindNextFileW(find, &fd) != FALSE);
    FindClose(find);
    return deleted;
}

std::wstring WriteTempDragPng(std::span<const uint8_t> pngBytes, const std::wstring& dirOverride, int64_t nowFileTime)
{
    if (pngBytes.empty() || pngBytes.size() > static_cast<size_t>((std::numeric_limits<DWORD>::max)()))
        return {};
    std::wstring dir = dirOverride.empty() ? DefaultTempDragDir() : dirOverride;
    if (dir.empty())
        return {};
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/'))
        dir.pop_back();

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return {};

    const int64_t now = nowFileTime > 0 ? nowFileTime : NowFileTime();
    PruneTempDragFiles(dir, now, kOneDayFileTimeTicks);

    static std::atomic<uint64_t> seq{0};
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::array<wchar_t, 96> name{};
    swprintf_s(name.data(), name.size(), L"atrium-%04u%02u%02u-%02u%02u%02u-%lu-%llu.png", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               GetCurrentProcessId(), static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));

    std::wstring fullPath = dir + L"\\" + name.data();
    HANDLE file = CreateFileW(fullPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    DWORD written = 0;
    const bool ok = WriteFile(file, pngBytes.data(), static_cast<DWORD>(pngBytes.size()), &written, nullptr) != FALSE && written == pngBytes.size();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(fullPath.c_str());
        return {};
    }
    return fullPath;
}

winrt::com_ptr<IDataObject> CreateImageDataObject(std::span<const uint8_t> pngBytes, const std::wstring& tempDirOverride)
{
    if (pngBytes.empty())
        return nullptr;

    auto obj = winrt::make_self<MemoryDataObject>();
    const auto cfPng = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"PNG"));
    if (cfPng != 0)
        obj->SetHGlobal(cfPng, AllocBytesHGlobal(pngBytes.data(), pngBytes.size()));

    if (const std::vector<uint8_t> dibV5 = BuildDibV5FromPng(pngBytes); !dibV5.empty())
        obj->SetHGlobal(CF_DIBV5, AllocBytesHGlobal(dibV5.data(), dibV5.size()));

    if (const std::wstring tempPng = WriteTempDragPng(pngBytes, tempDirOverride); !tempPng.empty())
        obj->SetHGlobal(CF_HDROP, BuildDropFilesHGlobal(tempPng));

    return obj;
}

DragResult DragFiles(HWND owner, std::span<const std::wstring> paths)
{
    const winrt::com_ptr<IDataObject> dataObj = CreateFilesDataObject(paths);
    if (!dataObj)
        return {E_INVALIDARG, DROPEFFECT_NONE, false};
    return RunSystemDrag(owner, dataObj.get());
}

DragResult DragText(HWND owner, std::wstring_view text)
{
    const winrt::com_ptr<IDataObject> dataObj = CreateTextDataObject(text);
    if (!dataObj)
        return {E_INVALIDARG, DROPEFFECT_NONE, false};
    return RunSystemDrag(owner, dataObj.get());
}

DragResult DragImage(HWND owner, std::span<const uint8_t> pngBytes)
{
    const winrt::com_ptr<IDataObject> dataObj = CreateImageDataObject(pngBytes);
    if (!dataObj)
        return {E_INVALIDARG, DROPEFFECT_NONE, false};
    AttachPngDragImage(dataObj.get(), pngBytes);
    return RunSystemDrag(owner, dataObj.get());
}

} // namespace atrium::drag_out

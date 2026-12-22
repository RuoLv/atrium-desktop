// Sidebar items: the views built from each source (filtered by the search), what clicking, the
// hover actions and clearing do to them, dragging them out and dropping files on the Shelf.
#include "ui/sidebar.h"

#include "localization.h"
#include "posted.h"
#include "settings.h"
#include "shell/drag_out.h"
#include "shell/shell_launch.h"

#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace atrium {

namespace {

void RevealInFolder(const std::wstring& path)
{
    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr)) && item) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
    }
}

std::wstring FolderLeafName(const std::wstring& folder)
{
    std::wstring trimmed = folder;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
        trimmed.pop_back();
    const size_t slash = trimmed.find_last_of(L"\\/");
    return slash == std::wstring::npos ? trimmed : trimmed.substr(slash + 1);
}

std::wstring FileName(const std::wstring& path) { return recent::SplitFileNameAndFolder(path).first; }

std::wstring ClipMetaText(const clipboard::Item& item, const std::wstring& timeText)
{
    switch (item.kind) {
    case clipboard::ItemKind::Image: return TrFormat(L"%s · %s", Tr(L"Image"), timeText.c_str());
    case clipboard::ItemKind::Files:
        if (item.files.size() > 1)
            return TrFormat(L"%s · %d", Tr(L"Files"), static_cast<int>(item.files.size()));
        return TrFormat(L"%s · %s", Tr(L"File"), timeText.c_str());
    default: return TrFormat(L"%s · %s", Tr(L"Text"), timeText.c_str());
    }
}

bool ClipMatches(const clipboard::Item& item, const std::wstring& query)
{
    if (sidebar::MatchesQuery(item.text, query))
        return true;
    return std::ranges::any_of(item.files, [&](const std::wstring& f) { return sidebar::MatchesQuery(FileName(f), query); });
}

// Where the Shelf keeps what was added from the clipboard as text or an image: Atrium's own files.
std::wstring ShelfDirectory() { return DataDirectory() + L"\\shelf"; }

// A name that is not taken yet in the Shelf's folder: "stem.ext", "stem (2).ext"...
std::wstring FreeShelfPath(std::wstring stem, const wchar_t* ext)
{
    std::erase_if(stem, [](wchar_t ch) { return ch < 32 || wcschr(L"\\/:*?\"<>|", ch); });
    if (stem.empty())
        stem = Tr(L"Text");
    std::wstring path = ShelfDirectory() + L"\\" + stem + ext;
    for (int n = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; ++n)
        path = ShelfDirectory() + L"\\" + stem + L" (" + std::to_wstring(n) + L")" + ext;
    return path;
}

bool WriteBytes(const std::wstring& path, const std::vector<uint8_t>& bytes)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok;
}

// An image card's picture: the thumbnail's size, or the picture's own while the thumbnail is on its way,
// fitted to the card's width and the 160 limit.
void ImageCardSize(const clipboard::Item& item, float scale, float maxW, float& w, float& h)
{
    w = item.image.Empty() ? static_cast<float>(item.imageWidth) : static_cast<float>(item.image.width) / scale;
    h = item.image.Empty() ? static_cast<float>(item.imageHeight) : static_cast<float>(item.image.height) / scale;
    if (w <= 0.f || h <= 0.f)
        w = h = 48.f;
    const float k = std::min({1.f, maxW / w, sidebar::kImageMaxH / h});
    w = std::max(1.f, w * k);
    h = std::max(24.f, h * k);
}

// The longest start of `text` that fits `maxH` with an ellipsis, or all of it when it fits.
std::wstring FitLines(Canvas& metrics, std::wstring text, float width, float maxH)
{
    if (metrics.TextSize(text, design::kTypeBody, width).height <= maxH + 0.5f)
        return text;
    size_t lo = 0, hi = text.size();
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (metrics.TextSize(text.substr(0, mid) + L"…", design::kTypeBody, width).height <= maxH + 0.5f)
            lo = mid;
        else
            hi = mid - 1;
    }
    return text.substr(0, lo) + L"…";
}

} // namespace

// ---- views -------------------------------------------------------------------------------------

void Sidebar::RebuildClipboardMetrics()
{
    clipCards_.clear();
    clipContentH_ = 0.f;
    if (clipSnap_.status != clipboard::Status::Ok)
        return;

    Canvas metrics(surface_, nullptr, std::max(1.f, surface_.Scale()));
    const int64_t nowFt = sidebar::NowFileTime();
    const sidebar::LocalDateTime nowLocal = sidebar::FileTimeToLocal(nowFt);
    const float innerW = sidebar::kContentWidth - 2.f * sidebar::kCardPad;
    const float maxTextH = 3.f * design::kTypeBodyLine;
    const float scale = std::max(1.f, surface_.Scale());
    float y = 0.f;

    for (size_t i = 0; i < clipSnap_.items.size(); ++i) {
        const clipboard::Item& item = clipSnap_.items[i];
        if (!ClipMatches(item, query_))
            continue;
        ClipCard card;
        card.itemIndex = i;
        card.y = y;
        const sidebar::LocalDateTime itemLocal = sidebar::FileTimeToLocal(item.timestampFileTime);
        card.metaText = ClipMetaText(item, sidebar::FormatRelativeTime(item.timestampFileTime, nowFt, itemLocal, nowLocal));

        if (item.kind == clipboard::ItemKind::Image) {
            ImageCardSize(item, scale, innerW, card.imgW, card.imgH);
            card.contentH = card.imgH;
        } else if (item.kind == clipboard::ItemKind::Files) {
            if (!item.files.empty()) {
                auto [name, folder] = recent::SplitFileNameAndFolder(item.files.front());
                card.fileTitle = item.files.size() > 1 ? TrFormat(L"%s and %d more", name.c_str(), static_cast<int>(item.files.size() - 1)) : name;
                card.fileFolder = FolderLeafName(folder);
            }
            card.contentH = design::kIconXlBox + 4.f;
        } else {
            card.text = FitLines(metrics, item.text.substr(0, 600), innerW, maxTextH);
            card.contentH = std::clamp(std::ceil(metrics.TextSize(card.text, design::kTypeBody, innerW).height), design::kTypeBodyLine, maxTextH);
        }
        card.h = sidebar::kCardPad + card.contentH + design::kSpaceS + design::kTypeFootnoteLine + sidebar::kCardPad;
        y += card.h + sidebar::kCardGap;
        clipCards_.push_back(std::move(card));
    }
    clipContentH_ = clipCards_.empty() ? 0.f : y - sidebar::kCardGap;
}

void Sidebar::RebuildRecentRows()
{
    recentRows_.clear();
    recentContentH_ = 0.f;
    const int64_t nowFt = sidebar::NowFileTime();
    const sidebar::LocalDateTime nowLocal = sidebar::FileTimeToLocal(nowFt);
    std::optional<sidebar::RecentGroup> lastGroup;
    float y = 0.f;
    for (const recent::Entry& e : recent_.entries) {
        if (!sidebar::MatchesQuery(e.name, query_))
            continue;
        const sidebar::LocalDateTime local = sidebar::FileTimeToLocal(e.modifiedFileTime);
        const sidebar::RecentGroup group = sidebar::ClassifyRecentGroup(local, nowLocal);
        if (lastGroup != group) {
            lastGroup = group;
            recentRows_.push_back({true, sidebar::RecentGroupLabel(group), {}, {}, y, sidebar::kRecentGroupH});
            y += sidebar::kRecentGroupH;
        }
        const std::wstring timeStr = sidebar::FormatRelativeTime(e.modifiedFileTime, nowFt, local, nowLocal);
        const std::wstring folderName = FolderLeafName(e.folder);
        const std::wstring sub = folderName.empty() ? timeStr : TrFormat(L"%s · %s", folderName.c_str(), timeStr.c_str());
        recentRows_.push_back({false, e.name, sub, e.path, y, sidebar::kRecentRowH});
        y += sidebar::kRecentRowH;
    }
    recentContentH_ = y;
}

void Sidebar::RebuildShelfTiles()
{
    shelfTiles_.clear();
    const std::vector<shelf::Item>& items = shelf_.Items();
    for (size_t i = 0; i < items.size(); ++i)
        if (std::wstring name = FileName(items[i].path); sidebar::MatchesQuery(name, query_))
            shelfTiles_.push_back({i, std::move(name)});
}

void Sidebar::RebuildAll()
{
    if (press_.Item())
        OnMouseUp(false);
    RebuildClipboardMetrics();
    RebuildRecentRows();
    RebuildShelfTiles();
    UpdateLayout();
}

void Sidebar::OnClipboardSnapshot(std::unique_ptr<clipboard::Snapshot> snap)
{
    // A thumbnail refresh keeps the press. Removing or reordering its card must not
    // turn button-up into a paste of another item (or an access past the last card).
    const bool pressed = press_.sec == static_cast<int>(sidebar::Section::Clipboard);
    const auto index = static_cast<size_t>(press_.index);
    const auto id = pressed ? clipSnap_.items[clipCards_[index].itemIndex].id : std::wstring{};
    for (const clipboard::Item& old : clipSnap_.items)
        if (old.kind == clipboard::ItemKind::Image)
            surface_.ForgetImage(L"sbc|" + old.id);
    clipSnap_ = std::move(*snap);
    RebuildClipboardMetrics();
    if (pressed && (index >= clipCards_.size() || clipSnap_.items[clipCards_[index].itemIndex].id != id))
        OnMouseUp(false);
    UpdateLayout();
    if (surface_.Visible())
        surface_.Invalidate();
}

void Sidebar::OnRecentSnapshot(std::unique_ptr<RecentSnapshot> snap)
{
    if (press_.sec == static_cast<int>(sidebar::Section::Recent))
        OnMouseUp(false);
    recent_ = std::move(*snap);
    RebuildRecentRows();
    UpdateLayout();
    std::vector<std::wstring> paths;
    paths.reserve(recent_.entries.size());
    for (const recent::Entry& e : recent_.entries)
        paths.push_back(e.path);
    recentSize_ = {};
    recentSize_.request = recentSizer_->Request(std::move(paths));
    if (surface_.Visible())
        surface_.Invalidate();
}

void Sidebar::OnSize(sidebar::Section sec, std::unique_ptr<file_sizes::SizeResult> result)
{
    Size& size = sec == sidebar::Section::Recent ? recentSize_ : shelfSize_;
    if (result->requestId != size.request)
        return;
    size = {result->bytes, result->approximate, true, result->requestId};
    if (surface_.Visible())
        surface_.Invalidate();
}

std::wstring Sidebar::HeaderSummary(sidebar::Section sec) const
{
    std::wstring text;
    Size size;
    switch (sec) {
    case sidebar::Section::Clipboard:
        text = std::to_wstring(clipSnap_.items.size());
        size = {clipSnap_.bytes, clipSnap_.approximate, clipSnap_.bytes > 0};
        break;
    case sidebar::Section::Recent:
        text = std::to_wstring(recent_.entries.size());
        size = recentSize_;
        break;
    case sidebar::Section::Shelf:
        text = std::to_wstring(shelf_.Items().size());
        size = shelfSize_;
        break;
    }
    if (size.known && size.bytes > 0)
        text += L" · " + file_sizes::FormatSize(size.bytes, size.approximate);
    if (sec == sidebar::Section::Clipboard && clipSnap_.paused)
        text += std::wstring(L" · ") + Tr(L"Paused");
    return text;
}

bool Sidebar::SectionEmpty(sidebar::Section sec) const
{
    switch (sec) {
    case sidebar::Section::Clipboard: return clipSnap_.items.empty();
    case sidebar::Section::Recent: return recent_.entries.empty();
    case sidebar::Section::Shelf: return shelf_.Items().empty();
    }
    return true;
}

// ---- what the items do ---------------------------------------------------------------------------

std::vector<std::wstring> Sidebar::PathsOf(const Hit& item) const
{
    const auto i = static_cast<size_t>(item.index);
    switch (static_cast<sidebar::Section>(item.sec)) {
    case sidebar::Section::Clipboard: return clipSnap_.items[clipCards_[i].itemIndex].files;
    case sidebar::Section::Recent: return {recentRows_[i].path};
    case sidebar::Section::Shelf: return {shelf_.Items()[shelfTiles_[i].itemIndex].path};
    }
    return {};
}

void Sidebar::Click(const Hit& item)
{
    if (item.sec == static_cast<int>(sidebar::Section::Clipboard)) {
        pasteTarget_ = previous_;
        clipboard_->Activate(clipSnap_.items[clipCards_[static_cast<size_t>(item.index)].itemIndex].id);
        return;
    }
    const std::wstring path = PathsOf(item).front();
    Launch(path);
    if (item.sec == static_cast<int>(sidebar::Section::Shelf))
        QueueShellJob([path] { recent::Add(path); });
    Close(true);
}

void Sidebar::RunAction(const Hit& item)
{
    const auto sec = static_cast<sidebar::Section>(item.sec);
    const auto i = static_cast<size_t>(item.index);
    switch (item.action) {
    case Action::Reveal:
        QueueShellJob([path = PathsOf(item).front()] { RevealInFolder(path); });
        Close(true);
        break;
    case Action::Shelve: Shelve(item); break;
    case Action::Remove:
        if (sec == sidebar::Section::Clipboard) {
            clipboard_->Remove(clipSnap_.items[clipCards_[i].itemIndex].id);
        } else if (sec == sidebar::Section::Recent) {
            QueueShellJob([this, path = recentRows_[i].path] {
                recent::Remove(path);
                RequestRecentRefresh();
            });
        } else {
            RemoveShelfItem(shelfTiles_[i].itemIndex);
        }
        hover_ = {};
        break;
    case Action::None: break;
    }
}

// Files go to the Shelf as they are; clipboard text or an image becomes a file of the Shelf's own.
void Sidebar::Shelve(const Hit& item)
{
    std::vector<std::wstring> paths = PathsOf(item);
    if (paths.empty()) {
        const clipboard::Item& clip = clipSnap_.items[clipCards_[static_cast<size_t>(item.index)].itemIndex];
        const clipboard::Content content = clipboard_->Fetch(clip.id);
        CreateDirectoryW(ShelfDirectory().c_str(), nullptr);
        std::wstring path;
        if (!content.png.empty()) {
            const sidebar::LocalDateTime t = sidebar::FileTimeToLocal(clip.timestampFileTime);
            wchar_t stem[64];
            swprintf_s(stem, L"%s %04d-%02d-%02d %02d%02d", Tr(L"Image"), t.year, t.month, t.day, t.hour, t.minute);
            path = FreeShelfPath(stem, L".png");
            if (!WriteBytes(path, content.png))
                return;
        } else if (!content.text.empty()) {
            const std::wstring firstLine = content.text.substr(0, std::min(content.text.find_first_of(L"\r\n"), size_t{40}));
            path = FreeShelfPath(firstLine, L".txt");
            if (!WriteTextFile(path, content.text))
                return;
        } else {
            return;
        }
        paths.push_back(std::move(path));
    }
    shelf_.AddBatch(paths);
    ShelfChanged();
}

void Sidebar::ShelfChanged()
{
    if (press_.sec == static_cast<int>(sidebar::Section::Shelf))
        OnMouseUp(false);
    RebuildShelfTiles();
    UpdateLayout();
    std::vector<std::wstring> paths;
    paths.reserve(shelf_.Items().size());
    for (const shelf::Item& it : shelf_.Items())
        paths.push_back(it.path);
    shelfSize_ = {};
    shelfSize_.request = shelfSizer_->Request(std::move(paths));
    surface_.Invalidate();
}

void Sidebar::RemoveShelfItem(size_t itemIndex)
{
    // Even a file created from a clip can have been opened and edited since.
    shelf_.Remove(shelf_.Items()[itemIndex].path);
    ShelfChanged();
}

void Sidebar::ClearSection(sidebar::Section sec)
{
    switch (sec) {
    case sidebar::Section::Clipboard: clipboard_->Clear(); break;
    case sidebar::Section::Recent:
        QueueShellJob([this] {
            recent::Clear();
            RequestRecentRefresh();
        });
        break;
    case sidebar::Section::Shelf:
        shelf_.Clear();
        ShelfChanged();
        break;
    }
}

// "Clear" asks again in place (DESIGN §9): the first click arms it for 4 s, a second click clears.
void Sidebar::OnHeaderAction(sidebar::Section sec)
{
    const int i = static_cast<int>(sec);
    if (confirmSec_ != i) {
        CancelConfirm();
        confirmSec_ = i;
        confirmAtMs_ = GetTickCount64();
        config_.headerExtra[static_cast<size_t>(i)] = sidebar::kConfirmNoteH;
        SetTimer(surface_.Hwnd(), kConfirmTimer, kConfirmMs, nullptr);
        UpdateLayout();
        surface_.Invalidate();
        return;
    }
    if (GetTickCount64() - confirmAtMs_ < GetDoubleClickTime())
        return; // a double click is not a confirmation
    CancelConfirm();
    ClearSection(sec);
}

void Sidebar::CancelConfirm()
{
    if (confirmSec_ < 0)
        return;
    KillTimer(surface_.Hwnd(), kConfirmTimer);
    config_.headerExtra = {};
    confirmSec_ = -1;
    UpdateLayout();
    surface_.Invalidate();
}

// ---- dragging out and dropping in ----------------------------------------------------------------

void Sidebar::StartDrag()
{
    const Hit item = std::exchange(press_, {});
    if (GetCapture() == surface_.Hwnd())
        ReleaseCapture();
    dragging_ = true;
    const HWND owner = surface_.Hwnd();
    if (std::vector<std::wstring> paths = PathsOf(item); !paths.empty()) {
        drag_out::DragFiles(owner, paths);
    } else {
        const clipboard::Content content = clipboard_->Fetch(clipSnap_.items[clipCards_[static_cast<size_t>(item.index)].itemIndex].id);
        if (!content.png.empty())
            drag_out::DragImage(owner, content.png);
        else if (!content.text.empty())
            drag_out::DragText(owner, content.text);
    }
    dragging_ = false;
    hover_ = {};
    surface_.Invalidate();
}

bool Sidebar::InShelf(POINT screen) const
{
    const auto& sr = layout_.sections[static_cast<size_t>(sidebar::Section::Shelf)];
    if (!sr.visible || sr.collapsed)
        return false;
    const D2D1_POINT_2F p = ToDip(surface_.ScreenToContent(screen));
    return p.x >= sr.header.left && p.x < sr.body.right && p.y >= sr.header.top && p.y < sr.body.bottom;
}

// Anything dragged over the sidebar lights the Shelf up; only the Shelf takes the drop.
bool Sidebar::OnDropOver(POINT screen)
{
    if (!Visible() || !SectionOn(sidebar::Section::Shelf))
        return false;
    if (!dropHover_) {
        dropHover_ = true;
        surface_.Invalidate();
    }
    return InShelf(screen);
}

bool Sidebar::OnDrop(POINT screen, const std::vector<std::wstring>& paths)
{
    dropHover_ = false;
    surface_.Invalidate();
    if (!InShelf(screen))
        return false;
    shelf_.AddBatch(paths);
    ShelfChanged();
    return true;
}

} // namespace atrium

// Background icon and display-name worker for TaskModel.

#include "shell/task_model.h"
#include "shell/app_catalog.h"
#include "shell/icon_pack.h"
#include "shell/shell_icon.h"
#include "shell/task_rules.h"

#include "log.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atrium::detail {

namespace {

constexpr ULONGLONG kRetryFailedIconMs = 10000;
// A --app=<url> window shows the browser's icon until its page has set its own: looked at again a few times.
constexpr ULONGLONG kWebIconRecheckMs[] = {1500, 4000, 10000, 30000};
constexpr size_t kMaxIconCacheBytes = 16 * 1024 * 1024;
constexpr size_t kMaxIconCacheEntries = 512;

struct ComScope {
    bool owned;
    explicit ComScope(DWORD flags = COINIT_APARTMENTTHREADED) : owned(SUCCEEDED(CoInitializeEx(nullptr, flags))) {}
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    ~ComScope()
    {
        if (owned)
            CoUninitialize();
    }
};

struct Job {
    bool name = false; // false: icon
    std::wstring key;
    int size = 0;
    std::wstring sig, aumid, pinPath, exePath, relaunchIcon, relaunchName;
    bool webApp = false;
    bool installedWebApp = false;
    std::vector<TaskIconWindow> windows;
    size_t recheck = 0; // web window icon looks so far
    std::wstring displayName; // the item's shown name, for an icon pack's name match
    bool builtin = false;     // one of the bar's own entries, not an app
    IconPackSlot slot = IconPackSlot::Start;
};

// An icon job for `source`: the identity, the shown name (the icon pack matches on it) and the web
// window recheck start over.
Job MakeIconJob(const std::wstring& key, int size, const std::wstring& sig, const TaskIconSource& source, size_t recheck, const std::wstring& displayName)
{
    Job job;
    job.key = key;
    job.size = size;
    job.sig = sig;
    job.aumid = source.aumid;
    job.pinPath = source.pinPath;
    job.exePath = source.exePath;
    job.relaunchIcon = source.relaunchIcon;
    job.relaunchName = source.relaunchName;
    job.webApp = source.webApp;
    job.installedWebApp = source.installedWebApp;
    job.windows = source.windows;
    job.recheck = recheck;
    job.displayName = displayName;
    return job;
}

struct IconEntry {
    bool requested = false, loading = false, have = false;
    std::wstring sig;
    std::wstring displayName;
    ULONGLONG failedAt = 0;
    uint64_t used = 0;
    std::optional<TaskIconSource> lastSource;
    std::wstring pendingSig;
    std::optional<TaskIconSource> pendingSource;
    std::wstring pendingDisplayName;
    bool pendingBuiltin = false;
    IconPackSlot pendingSlot = IconPackSlot::Start;
    IconImage image;
};

struct IconKey {
    std::wstring key;
    int size = 0;
    bool operator==(const IconKey&) const = default;
};

struct IconKeyHash {
    size_t operator()(const IconKey& k) const { return std::hash<std::wstring>()(k.key) * 31 + static_cast<size_t>(k.size); }
};

bool IsExePath(const std::wstring& path) { return path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".exe") == 0; }

bool TryLoadPinOrCatalogIcon(const std::wstring& targetPath, int sizePx, IconImage& out)
{
    if (targetPath.empty())
        return false;
    if (IsLink(targetPath)) {
        const ShellLinkInfo linkInfo = ReadShellLinkInfo(targetPath);
        return HasUsablePinLinkIcon(linkInfo) && LoadShellLinkImage(targetPath, linkInfo, sizePx, out);
    }
    return PinPathHasUsableIcon(targetPath) && LoadShellImage(targetPath, sizePx, out);
}

bool TryWindowIcons(const std::vector<TaskIconWindow>& windows, int size, IconImage& out)
{
    for (const auto& window : windows) {
        IconImage raw;
        if (window.StillOwned() && TaskWindowIcon(window.hwnd, size, raw)) {
            out = ApplySquircleMaskIfFullBleed(FitToSquare(raw, size));
            return true;
        }
    }
    return false;
}

// The window's own icon when it is not the exe's (a web app's page icon, a launcher's app).
bool TryWindowDiffIcon(const Job& job, const IconImage& exeImg, IconImage& out)
{
    IconImage rawWin;
    const int minSide = job.webApp ? 16 : 24;
    if (job.windows.empty() || !job.windows.front().StillOwned() || !TaskWindowDirectIcon(job.windows.front().hwnd, job.size, rawWin) ||
        rawWin.width < minSide || rawWin.height < minSide)
        return false;
    IconImage winImg = ApplySquircleMaskIfFullBleed(FitToSquare(rawWin, job.size));
    if (!ImagesVisuallyDifferent(winImg, exeImg))
        return false;
    out = std::move(winImg);
    return true;
}

bool TryExeOrWindowDiffIcon(const Job& job, IconImage& out)
{
    IconImage exeImg;
    if (!LoadShellImage(job.exePath, job.size, exeImg))
        return false;
    if ((job.pinPath.empty() || job.webApp) && TryWindowDiffIcon(job, exeImg, out))
        return true;
    out = std::move(exeImg);
    return true;
}

// hostOnly: a --app=<url> window that got the browser's icon, its page's not set yet.
bool LoadIconForJob(const Job& job, IconImage& img, bool& hostOnly)
{
    hostOnly = false;
    if (LoadAtriumIcon(job.exePath, job.size, img))
        return true;
    const std::wstring effectiveAumid = !job.aumid.empty() ? job.aumid : PackagedAumidForExe(job.exePath);
    const bool installedPwa = job.installedWebApp || IsInstalledWebApp(effectiveAumid);
    const bool siteWindow = !job.windows.empty() && ShouldUseSiteWindowLiveIcon(job.webApp, effectiveAumid, job.relaunchIcon, {}, installedPwa);
    if (siteWindow) {
        IconImage exeImg;
        if (LoadShellImage(job.exePath, job.size, exeImg) && TryWindowDiffIcon(job, exeImg, img))
            return true;
        hostOnly = true;
    }
    if (!job.relaunchIcon.empty() && !siteWindow && (!job.webApp || !IsHostRelaunchIcon(job.relaunchIcon))) {
        std::wstring iconPath;
        int iconIndex = 0;
        if (ParseIconResource(job.relaunchIcon, iconPath, iconIndex) && LoadIconResourceImage(iconPath, iconIndex, job.size, img))
            return true;
    }
    // Shortcuts (.lnk) and non-exe pin targets may carry custom icons; bare .exe pins wait for AUMID first.
    if (!job.pinPath.empty() && !IsExePath(job.pinPath) && TryLoadPinOrCatalogIcon(job.pinPath, job.size, img))
        return true;
    if (!effectiveAumid.empty() && LoadShellImage(AppsFolderPath(effectiveAumid), job.size, img))
        return true;
    if (job.webApp && !effectiveAumid.empty()) {
        const std::wstring webCatalogTarget = AppCatalog::IconTargetFor(effectiveAumid, L"", job.pinPath);
        if (TryLoadPinOrCatalogIcon(webCatalogTarget, job.size, img))
            return true;
    }
    const bool exeIcon = HasEmbeddedExeIcon(job.exePath);
    if (installedPwa && AppCatalog::HasPendingInitialRefresh()) {
        IconImage exeImg;
        return exeIcon && LoadShellImage(job.exePath, job.size, exeImg) && TryWindowDiffIcon(job, exeImg, img);
    }
    if (exeIcon && TryExeOrWindowDiffIcon(job, img))
        return true;
    if (!job.pinPath.empty() && IsExePath(job.pinPath) && HasEmbeddedExeIcon(job.pinPath) && LoadShellImage(job.pinPath, job.size, img))
        return true;
    if (TryWindowIcons(job.windows, job.size, img))
        return true;
    const std::wstring catalogTarget = AppCatalog::IconTargetFor(effectiveAumid, job.exePath, job.pinPath);
    if (TryLoadPinOrCatalogIcon(catalogTarget, job.size, img))
        return true;
    if (!exeIcon && !job.exePath.empty() && !AppCatalog::HasPendingInitialRefresh())
        return LoadShellImage(job.exePath, job.size, img);
    return false;
}

} // namespace

// The worker can be several shell lookups behind the UI thread's window scan (#431).
bool TaskIconWindow::StillOwned() const
{
    DWORD owner = 0;
    return GetWindowThreadProcessId(hwnd, &owner) && owner == pid;
}

std::wstring TaskIconSource::Signature() const
{
    std::wstring sig = aumid + L"|" + pinPath + L"|" + exePath + L"|" + relaunchIcon + (webApp ? L"|web" : L"") + (installedWebApp ? L"|pwa" : L"");
    if ((pinPath.empty() || webApp) && !windows.empty()) {
        const auto& window = *std::ranges::min_element(windows, std::less<HWND>{}, &TaskIconWindow::hwnd);
        sig += L"|" + std::to_wstring(reinterpret_cast<uintptr_t>(window.hwnd)) + L"|" + std::to_wstring(window.pid);
    }
    return sig;
}

class TaskIconWorker::Impl {
public:
    Impl(HWND ui, UINT readyMsg, IconLoaderFn loader) : ui_(ui), readyMsg_(readyMsg), loader_(std::move(loader)), worker_([this] { WorkerMain(); }) {}

    ~Impl()
    {
        {
            std::lock_guard g(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    IconImage GetOrRequest(const std::wstring& key, int sizePx, const TaskIconSource& source, const std::wstring& displayName)
    {
        const int px = std::clamp(sizePx, 8, 512);
        // The identity, the shown name and the icon pack decide whether the picture is still current.
        const std::wstring sourceSignature = source.Signature();

        std::unique_lock g(mutex_);
        latestIconSize_[key] = px;
        PruneIcons();
        IconEntry& e = icons_[IconKey{key, px}];
        e.used = ++iconUse_;
        const std::wstring sig = sourceSignature + L"|" + displayName + L"|pack:" + std::to_wstring(packRevision_);
        if (e.have && e.lastSource && e.lastSource->exePath != source.exePath) {
            e.have = false;
            e.image = {};
        }
        bool want = !e.requested;
        if (e.loading) {
            if (sig != e.sig) {
                e.pendingSig = sig;
                e.pendingSource = source;
                e.pendingDisplayName = displayName;
                e.pendingBuiltin = false;
            } else {
                e.pendingSig.clear();
                e.pendingSource.reset();
                e.pendingDisplayName.clear();
                e.pendingBuiltin = false;
            }
        } else {
            if (e.requested && e.sig != sig)
                want = true; // identity changed (pinned, relaunched, another pack): refresh
            if (e.requested && !e.have && e.sig == sig && GetTickCount64() - e.failedAt > kRetryFailedIconMs)
                want = true;
        }
        if (want) {
            e.requested = e.loading = true;
            e.sig = sig;
            e.displayName = displayName;
            e.lastSource = source;
            e.pendingSig.clear();
            e.pendingSource.reset();
            e.pendingDisplayName.clear();
            e.pendingBuiltin = false;
            jobs_.push_back(MakeIconJob(key, px, sig, source, 0, displayName));
            cv_.notify_one();
        }
        return e.have ? e.image : IconImage{};
    }

    IconImage GetOrRequestSlot(const std::wstring& key, int sizePx, IconPackSlot slot)
    {
        const int px = std::clamp(sizePx, 8, 512);
        std::unique_lock g(mutex_);
        builtinKeys_.insert(key);
        liveIconKeys_.insert(key);
        latestIconSize_[key] = px;
        PruneIcons();
        IconEntry& e = icons_[IconKey{key, px}];
        e.used = ++iconUse_;
        const std::wstring sig = L"slot:" + std::to_wstring(static_cast<int>(slot)) + L"|pack:" + std::to_wstring(packRevision_);
        bool want = !e.requested;
        if (e.loading) {
            if (sig != e.sig) {
                e.pendingSig = sig;
                e.pendingBuiltin = true;
                e.pendingSlot = slot;
                e.pendingSource.reset();
                e.pendingDisplayName.clear();
            } else {
                e.pendingSig.clear();
                e.pendingBuiltin = false;
                e.pendingSource.reset();
                e.pendingDisplayName.clear();
            }
        } else {
            if (e.requested && e.sig != sig)
                want = true;
            if (e.requested && !e.have && e.sig == sig && GetTickCount64() - e.failedAt > kRetryFailedIconMs)
                want = true;
        }
        if (want) {
            e.requested = true;
            e.loading = true;
            e.sig = sig;
            e.lastSource.reset();
            e.displayName.clear();
            e.pendingSig.clear();
            e.pendingSource.reset();
            e.pendingDisplayName.clear();
            e.pendingBuiltin = false;
            Job job;
            job.builtin = true;
            job.slot = slot;
            job.key = key;
            job.size = px;
            job.sig = sig;
            jobs_.push_back(std::move(job));
            cv_.notify_one();
        }
        return e.have ? e.image : IconImage{};
    }

    void RequestName(const std::wstring& key, const TaskIconSource& source)
    {
        Job j;
        j.name = true;
        j.key = key;
        j.aumid = source.aumid;
        j.exePath = source.exePath;
        j.pinPath = source.pinPath;
        j.relaunchName = source.relaunchName;
        j.webApp = source.webApp;
        {
            std::lock_guard g(mutex_);
            jobs_.push_back(std::move(j));
        }
        cv_.notify_one();
    }

    void SyncLiveKeys(const std::unordered_set<std::wstring>& liveKeys)
    {
        std::lock_guard g(mutex_);
        liveIconKeys_ = liveKeys;
        liveIconKeys_.insert(builtinKeys_.begin(), builtinKeys_.end());
        std::erase_if(latestIconSize_, [&](const auto& entry) { return !liveIconKeys_.contains(entry.first); });
        PruneIcons();
    }

    void SetIconPack(std::shared_ptr<IconPack> pack)
    {
        std::lock_guard g(mutex_);
        const uint64_t revision = pack ? pack->Revision() : 0;
        if (packRevision_ == revision)
            return;
        pack_ = std::move(pack);
        packRevision_ = revision; // every entry's signature changes: its next read takes the new pictures
    }

    void RetryFailedIcons()
    {
        bool woke = false;
        {
            std::lock_guard g(mutex_);
            for (auto& [iconKey, e] : icons_) {
                if (!liveIconKeys_.contains(iconKey.key) || e.have || e.loading || !e.lastSource)
                    continue;
                e.failedAt = 0;
                e.loading = true;
                jobs_.push_back(MakeIconJob(iconKey.key, iconKey.size, e.sig, *e.lastSource, 0, e.displayName));
                woke = true;
            }
        }
        if (woke)
            cv_.notify_one();
    }

    void TakeReady(std::vector<std::wstring>& doneIcons, std::vector<std::pair<std::wstring, std::wstring>>& doneNames)
    {
        std::lock_guard g(mutex_);
        doneIcons.swap(readyIcons_);
        doneNames.swap(readyNames_);
    }

private:
    HWND ui_ = nullptr;
    UINT readyMsg_ = 0;
    IconLoaderFn loader_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    std::vector<std::pair<ULONGLONG, Job>> later_; // (due, job): web window icons looked at again
    std::unordered_map<IconKey, IconEntry, IconKeyHash> icons_;
    std::unordered_set<std::wstring> liveIconKeys_;
    std::unordered_set<std::wstring> builtinKeys_;
    std::unordered_map<std::wstring, int> latestIconSize_;
    std::shared_ptr<IconPack> pack_;
    uint64_t packRevision_ = 0;
    uint64_t iconUse_ = 0;
    std::vector<std::wstring> readyIcons_;
    std::vector<std::pair<std::wstring, std::wstring>> readyNames_;
    bool stop_ = false;
    std::thread worker_;

    // Under mutex_. Keep the latest size of every live/pinned item and every
    // in-flight lookup. Historical sizes share a byte/count budget.
    void PruneIcons()
    {
        std::erase_if(icons_, [&](const auto& entry) { return !entry.second.loading && !liveIconKeys_.contains(entry.first.key); });
        size_t bytes = 0;
        for (const auto& [key, entry] : icons_)
            bytes += entry.image.ByteSize();
        while (bytes > kMaxIconCacheBytes || icons_.size() > kMaxIconCacheEntries) {
            auto victim = icons_.end();
            for (auto it = icons_.begin(); it != icons_.end(); ++it) {
                const auto current = latestIconSize_.find(it->first.key);
                if (it->second.loading || (current != latestIconSize_.end() && current->second == it->first.size))
                    continue;
                if (victim == icons_.end() || it->second.used < victim->second.used)
                    victim = it;
            }
            if (victim == icons_.end())
                break; // protected live working set only
            bytes -= victim->second.image.ByteSize();
            icons_.erase(victim);
        }
    }

    void WorkerMain()
    {
        ComScope workerCom; // STA is fine for IShellItemImageFactory
        for (;;) {
            Job job;
            {
                std::unique_lock g(mutex_);
                for (;;) {
                    if (stop_)
                        return;
                    const ULONGLONG now = GetTickCount64();
                    ULONGLONG next = 0;
                    std::erase_if(later_, [&](auto& due) {
                        if (due.first > now) {
                            next = next ? std::min(next, due.first) : due.first;
                            return false;
                        }
                        jobs_.push_back(std::move(due.second));
                        return true;
                    });
                    if (!jobs_.empty())
                        break;
                    if (next)
                        cv_.wait_for(g, std::chrono::milliseconds(next - now));
                    else
                        cv_.wait(g);
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
                if (!liveIconKeys_.contains(job.key)) {
                    if (!job.name)
                        icons_.erase(IconKey{job.key, job.size});
                    continue;
                }
            }
            if (job.name)
                RunNameJob(job);
            else
                RunIconJob(job);
        }
    }

    void RunNameJob(const Job& job)
    {
        std::wstring name;
        if (!job.aumid.empty())
            name = TaskShellDisplayName(AppsFolderPath(job.aumid));
        if (name.empty() && !job.relaunchName.empty())
            name = job.relaunchName;
        if (name.empty() && !job.exePath.empty())
            name = TaskFileDescription(job.exePath);
        if (name.empty() && !job.pinPath.empty() && IsLink(job.pinPath))
            name = FileStem(job.pinPath);
        if (name.empty() && !job.exePath.empty())
            name = FileStem(job.exePath);
        if (name.empty())
            return;
        {
            std::lock_guard g(mutex_);
            readyNames_.emplace_back(job.key, std::move(name));
        }
        if (ui_)
            PostMessageW(ui_, readyMsg_, 0, 0);
    }

    bool LoadPackedIcon(const Job& job, const std::shared_ptr<IconPack>& pack, IconImage& img)
    {
        if (!pack)
            return false;
        const std::wstring file = job.builtin ? pack->FileForSlot(job.slot) : pack->FileFor({job.aumid, job.exePath, job.pinPath, job.displayName});
        if (file.empty())
            return false;
        img = pack->Image(file, job.size);
        return !img.Empty();
    }

    bool QueuePendingIcon(IconEntry& e, const Job& job)
    {
        if ((!e.pendingSource.has_value() && !e.pendingBuiltin) || e.pendingSig == e.sig)
            return false;
        e.loading = true;
        e.failedAt = 0;
        if (e.pendingBuiltin) {
            const IconPackSlot nextSlot = e.pendingSlot;
            e.sig = e.pendingSig;
            e.lastSource.reset();
            e.displayName.clear();
            e.pendingSig.clear();
            e.pendingSource.reset();
            e.pendingDisplayName.clear();
            e.pendingBuiltin = false;
            Job next;
            next.builtin = true;
            next.slot = nextSlot;
            next.key = job.key;
            next.size = job.size;
            next.sig = e.sig;
            jobs_.push_back(std::move(next));
        } else {
            TaskIconSource nextSource = std::move(*e.pendingSource);
            std::wstring nextSig = std::move(e.pendingSig);
            std::wstring nextDisplayName = std::move(e.pendingDisplayName);
            e.pendingSource.reset();
            e.pendingSig.clear();
            e.pendingDisplayName.clear();
            e.pendingBuiltin = false;
            e.sig = std::move(nextSig);
            e.lastSource = nextSource;
            e.displayName = std::move(nextDisplayName);
            jobs_.push_back(MakeIconJob(job.key, job.size, e.sig, nextSource, 0, e.displayName));
        }
        return true;
    }

    void RunIconJob(const Job& job)
    {
        std::shared_ptr<IconPack> pack;
        {
            std::lock_guard g(mutex_);
            pack = pack_;
        }
        IconImage img;
        LARGE_INTEGER t0{}, t1{}, f{};
        QueryPerformanceCounter(&t0);
        bool hostOnly = false;
        // The pack's picture first; an unreadable app picture falls back to the app's own icon.
        bool ok = LoadPackedIcon(job, pack, img);
        if (!ok && !job.builtin) {
            if (loader_) {
                const TaskIconSource src{job.aumid, job.pinPath, job.exePath, job.relaunchIcon, job.relaunchName, job.webApp, job.installedWebApp, job.windows};
                ok = loader_(src, job.size, img, hostOnly);
            } else {
                ok = LoadIconForJob(job, img, hostOnly);
            }
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&f);
        if (!ok && !job.builtin) {
            const unsigned long long hwndVal =
                job.windows.empty() ? 0ULL : static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(job.windows.front().hwnd));
            Log(L"tasks: no icon for %s (hwnd=0x%llx exe=%d %.1f ms)", job.key.c_str(), hwndVal, !job.exePath.empty() ? 1 : 0,
                static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart));
        }

        bool changed = false;
        bool notifyWorker = false;
        {
            std::lock_guard g(mutex_);
            auto found = icons_.find(IconKey{job.key, job.size});
            if (found == icons_.end())
                return;
            if (!liveIconKeys_.contains(job.key)) {
                icons_.erase(found);
                return;
            }
            IconEntry& e = found->second;
            if (e.sig != job.sig)
                return;
            e.loading = false;
            if (ok && !e.pendingSource) {
                changed = !e.have || (e.image.pixels != img.pixels && e.image.Bytes() != img.Bytes());
                e.image = std::move(img);
                e.have = true;
            } else {
                e.failedAt = GetTickCount64();
                if (job.builtin && e.have) {
                    e.have = false;
                    e.image = {};
                    changed = true;
                }
            }
            if (changed)
                readyIcons_.push_back(job.key);
            if (QueuePendingIcon(e, job)) {
                notifyWorker = true;
            } else if (hostOnly && job.recheck < std::size(kWebIconRecheckMs)) {
                Job again = job;
                ++again.recheck;
                later_.emplace_back(GetTickCount64() + kWebIconRecheckMs[job.recheck], std::move(again));
            }
            PruneIcons();
        }
        if (notifyWorker)
            cv_.notify_one();
        if (changed && ui_)
            PostMessageW(ui_, readyMsg_, 0, 0);
    }
};

TaskIconWorker::TaskIconWorker(HWND ui, UINT readyMsg, IconLoaderFn loader) : impl_(std::make_unique<Impl>(ui, readyMsg, std::move(loader))) {}

TaskIconWorker::~TaskIconWorker() = default;

IconImage TaskIconWorker::GetOrRequest(const std::wstring& key, int sizePx, const TaskIconSource& source, const std::wstring& displayName)
{
    return impl_->GetOrRequest(key, sizePx, source, displayName);
}

IconImage TaskIconWorker::GetOrRequestSlot(const std::wstring& key, int sizePx, IconPackSlot slot) { return impl_->GetOrRequestSlot(key, sizePx, slot); }

void TaskIconWorker::RequestName(const std::wstring& key, const TaskIconSource& source) { impl_->RequestName(key, source); }

void TaskIconWorker::SyncLiveKeys(const std::unordered_set<std::wstring>& liveKeys) { impl_->SyncLiveKeys(liveKeys); }

void TaskIconWorker::RetryFailedIcons() { impl_->RetryFailedIcons(); }

void TaskIconWorker::SetIconPack(std::shared_ptr<IconPack> pack) { impl_->SetIconPack(std::move(pack)); }

void TaskIconWorker::TakeReady(std::vector<std::wstring>& doneIcons, std::vector<std::pair<std::wstring, std::wstring>>& doneNames)
{
    impl_->TakeReady(doneIcons, doneNames);
}

} // namespace atrium::detail

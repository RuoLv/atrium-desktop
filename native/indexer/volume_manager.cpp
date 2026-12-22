#include "volume_manager.h"

#include "index_cache.h"
#include "usn_journal.h"

#include <psapi.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <utility>

namespace atrium::index {

namespace {

constexpr DWORD kLiveUsnWaitMs = 30000;
constexpr DWORD kQueryRemoveWaitMs = 4000;
constexpr ULONGLONG kEjectSuppressCooldownMs = 10000ULL;

struct ScopedWinHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle(HANDLE h) : handle(h) {}
    ~ScopedWinHandle()
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr)
            CloseHandle(handle);
    }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    bool Valid() const { return handle != INVALID_HANDLE_VALUE && handle != nullptr; }
};

struct ScopedSignalEvent {
    HANDLE event = nullptr;
    explicit ScopedSignalEvent(HANDLE ev) : event(ev) {}
    ~ScopedSignalEvent()
    {
        if (event != nullptr)
            SetEvent(event);
    }
    ScopedSignalEvent(const ScopedSignalEvent&) = delete;
    ScopedSignalEvent& operator=(const ScopedSignalEvent&) = delete;
};

void TrimProcessWorkingSet()
{
    HANDLE self = GetCurrentProcess();
    SetProcessWorkingSetSize(self, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    K32EmptyWorkingSet(self);
}

wchar_t UpperDriveLetter(wchar_t c)
{
    if (c >= L'a' && c <= L'z')
        return static_cast<wchar_t>(c - (L'a' - L'A'));
    return c;
}

std::string_view TrimAsciiWhitespace(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

std::string LowerAscii(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

bool RemovableNtfsHasActiveJournal(wchar_t driveLetter)
{
    const ScopedWinHandle h(OpenNtfsVolumeRead(driveLetter, false));
    if (!h.Valid())
        return false;
    UsnJournalInfo info{};
    return QueryUsnJournal(h.handle, info);
}

} // namespace

bool SameVolumeIdentity(const VolumeInfo& a, const VolumeInfo& b)
{
    return UpperDriveLetter(a.driveLetter) == UpperDriveLetter(b.driveLetter) && a.serialNumber == b.serialNumber && a.isNtfs == b.isNtfs &&
           a.isRemovable == b.isRemovable && CompareStringOrdinal(a.rootPath.c_str(), -1, b.rootPath.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool ShouldSaveVolumeCache(uint64_t mutations, ULONGLONG elapsedMs, bool stopping)
{
    // Saving rewrites the entire volume and can itself produce USN events on the system drive.
    // Bound both the replay work worth checkpointing and the frequency under sustained churn.
    constexpr uint64_t kCheckpointChanges = 50000;
    constexpr ULONGLONG kMinIntervalMs = 60ULL * 60 * 1000;
    return stopping ? mutations != 0 : mutations >= kCheckpointChanges && elapsedMs >= kMinIntervalMs;
}

IndexerServiceConfig LoadIndexerServiceConfig(std::wstring_view cacheDir)
{
    IndexerServiceConfig cfg{};
    if (cacheDir.empty())
        return cfg;

    std::wstring path(cacheDir);
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    path += L"\\indexer.cfg";

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
        return cfg;

    std::string line;
    while (std::getline(in, line)) {
        const std::string_view trimmed = TrimAsciiWhitespace(line);
        if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';')
            continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string_view::npos)
            continue;
        const std::string key = LowerAscii(TrimAsciiWhitespace(trimmed.substr(0, eq)));
        const std::string val = LowerAscii(TrimAsciiWhitespace(trimmed.substr(eq + 1)));
        if (key == "index_removable" || key == "index_removable_volumes") {
            if (val == "0" || val == "false" || val == "no" || val == "off")
                cfg.indexRemovableVolumes = false;
            else if (val == "1" || val == "true" || val == "yes" || val == "on")
                cfg.indexRemovableVolumes = true;
        }
    }
    return cfg;
}

VolumeManager::ManagedVolume::~ManagedVolume()
{
    if (volStopEvent != nullptr) {
        CloseHandle(volStopEvent);
        volStopEvent = nullptr;
    }
    if (handlesReleasedEvent != nullptr) {
        CloseHandle(handlesReleasedEvent);
        handlesReleasedEvent = nullptr;
    }
}

VolumeManager::VolumeManager(VolumeManagerConfig config)
    : config_(std::move(config)),
      frecency_(config_.useCache ? (config_.cacheDir.empty() ? DefaultCacheDirectory() : config_.cacheDir) : std::wstring{})
{
    if (config_.useCache && config_.cacheDir.empty())
        config_.cacheDir = DefaultCacheDirectory();
}

VolumeManager::~VolumeManager() { Stop(); }

void VolumeManager::LogMessage(std::wstring_view msg) const
{
    if (config_.logFn)
        config_.logFn(msg);
}

std::vector<VolumeInfo> VolumeManager::EnumerateCurrentVolumes() const
{
    if (config_.volumeEnumerator)
        return config_.volumeEnumerator();
    return EnumerateIndexableVolumes(VolumeEligibilityPolicy{config_.indexRemovableVolumes});
}

std::function<void(bool, bool)> VolumeManager::MakeDeviceEventCallback(wchar_t driveLetter)
{
    const wchar_t letter = UpperDriveLetter(driveLetter);
    return [this, letter](bool queryRemove, bool failed) {
        if (queryRemove)
            DetachDrive(letter, true, false);
        else if (failed)
            NotifyVolumeQueryRemoveFailed(letter);
        else
            NotifyVolumeRemoved(letter);
    };
}

bool VolumeManager::ShouldAttachVolumeLocked(const VolumeInfo& info) const
{
    const wchar_t letter = UpperDriveLetter(info.driveLetter);
    const auto ejIt = ejectedVolumes_.find(letter);
    if (ejIt != ejectedVolumes_.end() && ejIt->second.serialNumber == info.serialNumber)
        return false;
    return !std::ranges::any_of(volumes_, [&info](const std::shared_ptr<ManagedVolume>& mv) { return mv && SameVolumeIdentity(mv->info, info); });
}

void VolumeManager::ProbeAndAttachCandidates(const std::vector<VolumeInfo>& candidates)
{
    if (candidates.empty())
        return;
    std::vector<bool> candidateUseDir;
    candidateUseDir.reserve(candidates.size());
    for (const VolumeInfo& info : candidates) {
        const bool useDir = !info.isNtfs || (info.isRemovable && !RemovableNtfsHasActiveJournal(UpperDriveLetter(info.driveLetter)));
        candidateUseDir.push_back(useDir);
    }
    std::unique_lock lock(volumesMutex_);
    if (WaitForSingleObject(stopEvent_, 0) != WAIT_TIMEOUT)
        return;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const VolumeInfo& info = candidates[i];
        if (ShouldAttachVolumeLocked(info)) {
            LogMessage(L"Attaching newly mounted volume " + info.rootPath + L" (" + info.fileSystem + (info.isRemovable ? L", removable)" : L", fixed)"));
            AttachVolumeLocked(info, candidateUseDir[i]);
        }
    }
}

void VolumeManager::AttachVolumeLocked(const VolumeInfo& info, bool useDirIndex)
{
    auto mv = std::make_shared<ManagedVolume>();
    mv->info = info;
    mv->info.driveLetter = UpperDriveLetter(info.driveLetter);
    mv->volStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    mv->handlesReleasedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (mv->volStopEvent == nullptr || mv->handlesReleasedEvent == nullptr)
        return;

    mv->useDirIndex = useDirIndex;

    pendingInitialVolumes_.fetch_add(1, std::memory_order_acq_rel);
    state_.store(static_cast<uint32_t>(IndexerState::Indexing), std::memory_order_release);

    if (!mv->useDirIndex)
        mv->worker = std::thread([this, mv] { RunNtfsVolumeWorker(mv); });
    else
        mv->worker = std::thread([this, mv] { RunNonNtfsVolumeWorker(mv); });
    volumes_.push_back(std::move(mv));
}

void VolumeManager::Start()
{
    if (started_)
        return;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    reconcileEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stopEvent_ == nullptr || reconcileEvent_ == nullptr) {
        lastError_.store(GetLastError(), std::memory_order_relaxed);
        if (stopEvent_ != nullptr) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        if (reconcileEvent_ != nullptr) {
            CloseHandle(reconcileEvent_);
            reconcileEvent_ = nullptr;
        }
        return;
    }

    const std::vector<VolumeInfo> initial = EnumerateCurrentVolumes();
    std::vector<bool> initialUseDir;
    initialUseDir.reserve(initial.size());
    for (const VolumeInfo& info : initial) {
        // Probe removable USN journal outside volumesMutex_ so stalling USB I/O never blocks queries or eject handling.
        bool useDir = !info.isNtfs;
        if (info.isNtfs && info.isRemovable && !RemovableNtfsHasActiveJournal(UpperDriveLetter(info.driveLetter)))
            useDir = true;
        initialUseDir.push_back(useDir);
    }
    {
        std::unique_lock lock(volumesMutex_);
        if (initial.empty()) {
            state_.store(static_cast<uint32_t>(IndexerState::Ready), std::memory_order_release);
        } else {
            volumes_.reserve(initial.size());
            for (size_t i = 0; i < initial.size(); ++i)
                AttachVolumeLocked(initial[i], initialUseDir[i]);
        }
    }

    if (config_.enableDeviceNotifications) {
        interfaceWatch_.Start([this](bool /*arrival*/) { NotifyVolumeArrival(); });
    }
    volumeMonitorThread_ = std::thread([this] { RunVolumeMonitorLoop(); });
    started_ = true;
}

void VolumeManager::Stop()
{
    if (!started_)
        return;
    interfaceWatch_.Stop();
    if (stopEvent_ != nullptr)
        SetEvent(stopEvent_);
    if (reconcileEvent_ != nullptr)
        SetEvent(reconcileEvent_);

    {
        std::shared_lock lock(volumesMutex_);
        for (const auto& mv : volumes_) {
            if (mv && mv->volStopEvent != nullptr)
                SetEvent(mv->volStopEvent);
        }
        for (const auto& mv : retiringVolumes_) {
            if (mv && mv->volStopEvent != nullptr)
                SetEvent(mv->volStopEvent);
        }
    }

    if (volumeMonitorThread_.joinable())
        volumeMonitorThread_.join();

    std::vector<std::shared_ptr<ManagedVolume>> toJoin;
    {
        std::unique_lock lock(volumesMutex_);
        toJoin.swap(volumes_);
        toJoin.insert(toJoin.end(), std::make_move_iterator(retiringVolumes_.begin()), std::make_move_iterator(retiringVolumes_.end()));
        retiringVolumes_.clear();
        ejectedVolumes_.clear();
    }
    // A volume attached while the monitor was still reconciling never saw the stop above: every one is told again
    // before it is waited for.
    for (auto& mv : toJoin) {
        if (mv && mv->volStopEvent != nullptr)
            SetEvent(mv->volStopEvent);
        if (mv && mv->worker.joinable())
            mv->worker.join();
    }

    if (reconcileEvent_ != nullptr) {
        CloseHandle(reconcileEvent_);
        reconcileEvent_ = nullptr;
    }
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    pendingInitialVolumes_.store(0, std::memory_order_release);
    state_.store(static_cast<uint32_t>(IndexerState::Idle), std::memory_order_release);
    started_ = false;
}

void VolumeManager::NotifyVolumeArrival()
{
    if (reconcileEvent_ != nullptr)
        SetEvent(reconcileEvent_);
}

void VolumeManager::DetachDrive(wchar_t driveLetter, bool isQueryRemove, bool waitForHandles)
{
    const wchar_t letter = UpperDriveLetter(driveLetter);
    std::vector<std::shared_ptr<ManagedVolume>> detachedList;
    {
        std::unique_lock lock(volumesMutex_);
        for (auto it = volumes_.begin(); it != volumes_.end();) {
            const auto& mv = *it;
            if (mv && UpperDriveLetter(mv->info.driveLetter) == letter) {
                mv->detached.store(true, std::memory_order_release);
                mv->ready.store(false, std::memory_order_release);
                if (isQueryRemove) {
                    mv->ejectRequested.store(true, std::memory_order_release);
                    ejectedVolumes_[letter] = EjectedVolumeState{mv->info.serialNumber, GetTickCount64()};
                }
                if (mv->volStopEvent != nullptr)
                    SetEvent(mv->volStopEvent);
                detachedList.push_back(mv);
                retiringVolumes_.push_back(mv);
                it = volumes_.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (waitForHandles) {
        for (const auto& mv : detachedList) {
            if (mv && mv->handlesReleasedEvent != nullptr)
                WaitForSingleObject(mv->handlesReleasedEvent, kQueryRemoveWaitMs);
        }
    }

    if (!detachedList.empty()) {
        LogMessage(std::wstring(isQueryRemove ? L"Detached volume for Safe Eject: " : L"Detached removed volume: ") + letter + L":\\");
        if (reconcileEvent_ != nullptr)
            SetEvent(reconcileEvent_);
    }
}

void VolumeManager::NotifyVolumeQueryRemove(wchar_t driveLetter) { DetachDrive(driveLetter, true, true); }

void VolumeManager::NotifyVolumeQueryRemoveFailed(wchar_t driveLetter)
{
    const wchar_t letter = UpperDriveLetter(driveLetter);
    {
        std::unique_lock lock(volumesMutex_);
        ejectedVolumes_.erase(letter);
    }
    if (reconcileEvent_ != nullptr)
        SetEvent(reconcileEvent_);
}

void VolumeManager::NotifyVolumeRemoved(wchar_t driveLetter)
{
    const wchar_t letter = UpperDriveLetter(driveLetter);
    DetachDrive(letter, false, false);
    {
        std::unique_lock lock(volumesMutex_);
        ejectedVolumes_.erase(letter);
    }
    if (reconcileEvent_ != nullptr)
        SetEvent(reconcileEvent_);
}

void VolumeManager::ReapRetiredVolumes()
{
    std::vector<std::shared_ptr<ManagedVolume>> retired;
    {
        std::unique_lock lock(volumesMutex_);
        retired.swap(retiringVolumes_);
    }
    for (auto& mv : retired) {
        if (mv && mv->worker.joinable())
            mv->worker.join();
    }
}

void VolumeManager::ReconcileVolumes()
{
    ReapRetiredVolumes();
    if (stopEvent_ == nullptr || WaitForSingleObject(stopEvent_, 0) != WAIT_TIMEOUT)
        return;

    const std::vector<VolumeInfo> current = EnumerateCurrentVolumes();

    std::vector<std::shared_ptr<ManagedVolume>> removed;
    std::vector<VolumeInfo> attachCandidates;
    {
        std::unique_lock lock(volumesMutex_);
        // Stop() may have begun since the check above: no volume is attached that it would not stop.
        if (WaitForSingleObject(stopEvent_, 0) != WAIT_TIMEOUT)
            return;

        const ULONGLONG nowTick = GetTickCount64();

        // Clear eject suppression once the drive is gone, replaced by another serial, or cooldown elapsed.
        for (auto it = ejectedVolumes_.begin(); it != ejectedVolumes_.end();) {
            const auto curIt = std::ranges::find_if(current, [letter = it->first](const VolumeInfo& v) { return UpperDriveLetter(v.driveLetter) == letter; });
            if (curIt == current.end() || curIt->serialNumber != it->second.serialNumber || (nowTick - it->second.tickMs) >= kEjectSuppressCooldownMs)
                it = ejectedVolumes_.erase(it);
            else
                ++it;
        }

        // Detach volumes that disappeared or were swapped for a different volume on the same drive letter.
        for (auto it = volumes_.begin(); it != volumes_.end();) {
            const auto& mv = *it;
            const bool stillPresent = mv && std::ranges::any_of(current, [&mv](const VolumeInfo& v) { return SameVolumeIdentity(mv->info, v); });
            if (!stillPresent) {
                if (mv) {
                    mv->detached.store(true, std::memory_order_release);
                    mv->ready.store(false, std::memory_order_release);
                    if (mv->volStopEvent != nullptr)
                        SetEvent(mv->volStopEvent);
                    removed.push_back(mv);
                }
                it = volumes_.erase(it);
            } else {
                ++it;
            }
        }

        // Collect newly mounted eligible volumes so removable USB probing happens outside volumesMutex_.
        for (const VolumeInfo& info : current) {
            if (ShouldAttachVolumeLocked(info))
                attachCandidates.push_back(info);
        }
    }

    ProbeAndAttachCandidates(attachCandidates);

    for (auto& mv : removed) {
        if (mv && mv->worker.joinable())
            mv->worker.join();
    }
}

void VolumeManager::RunVolumeMonitorLoop()
{
    HANDLE handles[2] = {stopEvent_, reconcileEvent_};
    for (;;) {
        const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED)
            break;
        ReconcileVolumes();
    }
}

void VolumeManager::NoteVolumeInitialDone()
{
    uint32_t prev = pendingInitialVolumes_.load(std::memory_order_acquire);
    while (prev > 0 && !pendingInitialVolumes_.compare_exchange_weak(prev, prev - 1, std::memory_order_acq_rel)) {}
    if (prev == 1) {
        state_.store(static_cast<uint32_t>(IndexerState::Ready), std::memory_order_release);
        if (config_.trimWorkingSetWhenReady)
            TrimProcessWorkingSet();
        LogMessage(L"All volumes finished initial indexing; working set trimmed.");
    }
}

bool VolumeManager::InitialLoadNtfsVolume(ManagedVolume& vol, VolumeStore& outStore, bool& loadedFromCache)
{
    loadedFromCache = false;
    const bool useCacheForVol = config_.useCache && !config_.cacheDir.empty() && !vol.info.isRemovable;
    if (useCacheForVol) {
        const std::wstring cachePath = CacheFilePath(config_.cacheDir, vol.info.serialNumber);
        VolumeStore cached;
        if (LoadVolumeCache(cachePath, vol.info.serialNumber, cached) && cached.JournalId() != 0) {
            DWORD openErr = 0;
            DeviceHandleWatch deviceWatch;
            const ScopedWinHandle h(OpenNtfsVolumeRead(vol.info.driveLetter, true, &openErr));
            const ScopedWinHandle ioEv(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (h.Valid() && ioEv.Valid()) {
                deviceWatch.Start(h.handle, vol.volStopEvent, MakeDeviceEventCallback(vol.info.driveLetter));
                OVERLAPPED ov{};
                ov.hEvent = ioEv.handle;
                int64_t nextUsn = cached.NextUsn();
                const UsnReadStatus st = ReplayUsnJournalToPresent(h.handle, ov, vol.volStopEvent, cached, cached.JournalId(), nextUsn);
                if (st == UsnReadStatus::CaughtUp) {
                    outStore = std::move(cached);
                    loadedFromCache = true;
                    return true;
                }
                if (st == UsnReadStatus::Cancelled)
                    return false;
            }
        }
    }

    NtfsEnumOptions opts;
    opts.allowCreateJournal = config_.allowCreateJournal && !vol.info.isRemovable;
    opts.backgroundIoPriority = config_.backgroundIoPriority;
    opts.stopEvent = vol.volStopEvent;
    opts.onDeviceEvent = MakeDeviceEventCallback(vol.info.driveLetter);
    const NtfsEnumResult res = EnumerateNtfsVolume(vol.info.driveLetter, outStore, opts);
    if (!res.ok && !res.cancelled)
        lastError_.store(res.win32Error, std::memory_order_relaxed);
    return res.ok;
}

void VolumeManager::RunNtfsVolumeWorker(const std::shared_ptr<ManagedVolume>& volPtr)
{
    ManagedVolume& vol = *volPtr;
    const ScopedSignalEvent signalReleased(vol.handlesReleasedEvent);

    VolumeStore fresh;
    bool loadedFromCache = false;
    const bool ok = InitialLoadNtfsVolume(vol, fresh, loadedFromCache);
    if (ok && !vol.detached.load(std::memory_order_acquire)) {
        const size_t count = fresh.Size();
        if (config_.useCache && !config_.cacheDir.empty() && !loadedFromCache && !vol.info.isRemovable)
            SaveVolumeCache(fresh, CacheFilePath(config_.cacheDir, vol.info.serialNumber));
        {
            std::unique_lock lock(vol.mutex);
            vol.ntfsStore = std::move(fresh);
        }
        vol.fileCount.store(count, std::memory_order_release);
        vol.ready.store(true, std::memory_order_release);
        LogMessage(L"Indexed NTFS volume " + vol.info.rootPath + L" (" + std::to_wstring(count) + L" records" +
                   (loadedFromCache ? L", cache+USN replay)" : L", MFT scan)"));
    } else if (!vol.detached.load(std::memory_order_acquire)) {
        LogMessage(L"Failed to index NTFS volume " + vol.info.rootPath);
    }
    NoteVolumeInitialDone();

    if (ok && !vol.detached.load(std::memory_order_acquire) && WaitForSingleObject(vol.volStopEvent, 0) == WAIT_TIMEOUT)
        RunNtfsLiveLoop(vol);
}

void VolumeManager::ReenumerateNtfsVolume(ManagedVolume& vol)
{
    LogMessage(L"USN journal reset on " + vol.info.rootPath + L"; re-enumerating volume.");
    VolumeStore rebuilt;
    NtfsEnumOptions opts;
    opts.allowCreateJournal = config_.allowCreateJournal && !vol.info.isRemovable;
    opts.backgroundIoPriority = config_.backgroundIoPriority;
    opts.stopEvent = vol.volStopEvent;
    opts.onDeviceEvent = MakeDeviceEventCallback(vol.info.driveLetter);
    if (!EnumerateNtfsVolume(vol.info.driveLetter, rebuilt, opts).ok)
        return;

    const size_t count = rebuilt.Size();
    if (config_.useCache && !config_.cacheDir.empty() && !vol.info.isRemovable)
        SaveVolumeCache(rebuilt, CacheFilePath(config_.cacheDir, vol.info.serialNumber));
    {
        std::unique_lock lock(vol.mutex);
        vol.ntfsStore = std::move(rebuilt);
    }
    vol.fileCount.store(count, std::memory_order_release);
}

uint64_t VolumeManager::ApplyUsnBatchLocked(ManagedVolume& vol, uint64_t journalId, const std::vector<ParsedUsnRecord>& records, int64_t nextUsn)
{
    uint64_t applied = 0;
    std::unique_lock lock(vol.mutex);
    for (const ParsedUsnRecord& rec : records) {
        if (ApplyUsnRecord(vol.ntfsStore, rec, true))
            ++applied;
    }
    if (applied > 0)
        vol.ntfsStore.CompactPoolIfNeeded();
    vol.ntfsStore.SetJournalState(journalId, nextUsn);
    vol.fileCount.store(vol.ntfsStore.Size(), std::memory_order_release);
    return applied;
}

void VolumeManager::FlushVolumeCacheIfDirty(ManagedVolume& vol, uint64_t& dirtyMutations, ULONGLONG& lastSaveTick, bool force) const
{
    if (!config_.useCache || config_.cacheDir.empty() || vol.info.isRemovable)
        return;
    const ULONGLONG now = GetTickCount64();
    if (!ShouldSaveVolumeCache(dirtyMutations, now - lastSaveTick, force))
        return;
    std::shared_lock lock(vol.mutex);
    if (!vol.ntfsStore.Empty() && SaveVolumeCache(vol.ntfsStore, CacheFilePath(config_.cacheDir, vol.info.serialNumber)))
        dirtyMutations = 0;
    lastSaveTick = now;
}

void VolumeManager::RunNtfsLiveLoop(ManagedVolume& vol)
{
    const ScopedWinHandle ioEv(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ioEv.Valid())
        return;

    OVERLAPPED ov{};
    ov.hEvent = ioEv.handle;
    UsnBatchResult batch;
    uint64_t dirtyMutations = 0;
    ULONGLONG lastSaveTick = GetTickCount64();

    while (WaitForSingleObject(vol.volStopEvent, 0) == WAIT_TIMEOUT) {
        uint64_t journalId = 0;
        int64_t nextUsn = 0;
        {
            std::shared_lock lock(vol.mutex);
            journalId = vol.ntfsStore.JournalId();
            nextUsn = vol.ntfsStore.NextUsn();
        }
        if (journalId == 0)
            break;

        // Declare DeviceHandleWatch BEFORE handle so handle closes BEFORE watch unregisters on Safe Eject.
        DeviceHandleWatch deviceWatch;
        const ScopedWinHandle handle(OpenNtfsVolumeRead(vol.info.driveLetter, true));
        if (!handle.Valid()) {
            if (vol.info.isRemovable)
                break;
            WaitForSingleObject(vol.volStopEvent, 5000);
            continue;
        }
        deviceWatch.Start(handle.handle, vol.volStopEvent, MakeDeviceEventCallback(vol.info.driveLetter));

        while (WaitForSingleObject(vol.volStopEvent, 0) == WAIT_TIMEOUT) {
            const UsnReadStatus st = ReadUsnJournalBatch(handle.handle, ov, vol.volStopEvent, journalId, nextUsn, true, kLiveUsnWaitMs, batch);
            if (st == UsnReadStatus::Cancelled)
                break;
            if (st == UsnReadStatus::JournalInvalid) {
                ReenumerateNtfsVolume(vol);
                dirtyMutations = 0;
                lastSaveTick = GetTickCount64();
                break;
            }
            if (st == UsnReadStatus::Error) {
                if (vol.info.isRemovable || batch.win32Error == ERROR_DEVICE_REMOVED || batch.win32Error == ERROR_NOT_READY ||
                    batch.win32Error == ERROR_INVALID_HANDLE) {
                    break;
                }
                WaitForSingleObject(vol.volStopEvent, 2000);
                break;
            }
            if (st == UsnReadStatus::Ok) {
                dirtyMutations += ApplyUsnBatchLocked(vol, journalId, batch.records, batch.nextUsn);
                nextUsn = batch.nextUsn;
            }
            FlushVolumeCacheIfDirty(vol, dirtyMutations, lastSaveTick, false);
        }
    }

    // All volume handles are now closed; signal release BEFORE any optional cache flush to LocalSystem storage.
    if (vol.handlesReleasedEvent != nullptr)
        SetEvent(vol.handlesReleasedEvent);
    if (!vol.ejectRequested.load(std::memory_order_acquire))
        FlushVolumeCacheIfDirty(vol, dirtyMutations, lastSaveTick, true);
}

void VolumeManager::RunNonNtfsVolumeWorker(const std::shared_ptr<ManagedVolume>& volPtr)
{
    ManagedVolume& vol = *volPtr;
    const ScopedSignalEvent signalReleased(vol.handlesReleasedEvent);
    const auto onDevice = MakeDeviceEventCallback(vol.info.driveLetter);

    DirectoryIndex fresh;
    DirWalkOptions opts;
    opts.backgroundIoPriority = config_.backgroundIoPriority;
    opts.stopEvent = vol.volStopEvent;
    opts.onDeviceEvent = onDevice;
    const bool ok = fresh.WalkFull(vol.info.rootPath, opts);
    if (ok && !vol.detached.load(std::memory_order_acquire)) {
        const size_t count = fresh.Store().Size();
        {
            std::unique_lock lock(vol.mutex);
            vol.dirIndex = std::move(fresh);
        }
        vol.fileCount.store(count, std::memory_order_release);
        vol.ready.store(true, std::memory_order_release);
        LogMessage(L"Indexed volume " + vol.info.rootPath + L" (" + std::to_wstring(count) + L" records, " + vol.info.fileSystem + L")");
    }
    NoteVolumeInitialDone();

    if (ok && !vol.detached.load(std::memory_order_acquire) && WaitForSingleObject(vol.volStopEvent, 0) == WAIT_TIMEOUT) {
        RunDirectoryWatchLoop(
            vol.info.rootPath, vol.dirIndex, vol.mutex, vol.volStopEvent,
            [&vol] {
                std::shared_lock lock(vol.mutex);
                vol.fileCount.store(vol.dirIndex.Store().Size(), std::memory_order_release);
            },
            onDevice);
    }
}

void VolumeManager::WriteBackVolumeLazyMetadata(const std::vector<std::shared_ptr<ManagedVolume>>& activeVols, const std::vector<SearchHit>& items)
{
    for (size_t v = 0; v < activeVols.size(); ++v) {
        const auto& mv = activeVols[v];
        if (!mv || mv->useDirIndex || mv->detached.load(std::memory_order_acquire))
            continue;
        const bool hasAny = std::ranges::any_of(items, [v](const SearchHit& h) { return h.volumeIndex == v && h.hasMetadata && h.lastWrite != 0; });
        if (!hasAny)
            continue;
        std::unique_lock lock(mv->mutex, std::try_to_lock);
        if (!lock.owns_lock())
            continue;
        for (const SearchHit& h : items) {
            if (h.volumeIndex == v && h.hasMetadata && h.lastWrite != 0)
                mv->ntfsStore.UpdateCompactMetadata(h.frn, h.size, h.lastWrite);
        }
    }
}

SearchResult VolumeManager::Query(std::wstring_view rawText, size_t maxResults, const QueryContext& ctx) const
{
    const ParsedQuery parsed = ParseQuery(rawText);
    if (parsed.empty)
        return {};

    const size_t desiredMax = std::clamp<size_t>(maxResults, 1, kMaxQueryResults);
    const size_t candidatePool = RecommendedCandidatePool(parsed, desiredMax);

    QueryContext localCtx = ctx;
    localCtx.maxResults = candidatePool;
    if (!localCtx.frecency && !localCtx.clientSid.empty())
        localCtx.frecency = frecency_.SnapshotForSid(localCtx.clientSid);

    // Snapshot active volume shared_ptrs under volumesMutex_, then release volumesMutex_ before scanning.
    std::vector<std::shared_ptr<ManagedVolume>> activeVols;
    {
        std::shared_lock listLock(volumesMutex_);
        activeVols.reserve(volumes_.size());
        for (const auto& mv : volumes_) {
            if (mv && mv->ready.load(std::memory_order_acquire) && !mv->detached.load(std::memory_order_acquire))
                activeVols.push_back(mv);
        }
    }
    if (activeVols.empty())
        return {};

    SearchResult result;
    {
        std::vector<std::shared_lock<std::shared_mutex>> locks;
        std::vector<const VolumeStore*> stores;
        locks.reserve(activeVols.size());
        stores.reserve(activeVols.size());
        for (const auto& mv : activeVols) {
            locks.emplace_back(mv->mutex);
            stores.push_back(mv->useDirIndex ? &mv->dirIndex.Store() : &mv->ntfsStore);
        }
        result = ExecuteQuery(stores, parsed, localCtx);
    }

    const size_t stattedCount =
        PopulateLazyMetadata(result.items, candidatePool, localCtx.nowFileTime, desiredMax, localCtx.sortMode == QuerySortMode::NewestFirst);

    // Persist newly statted metadata back into each NTFS volume only when lazy stat actually ran.
    if (stattedCount > 0)
        WriteBackVolumeLazyMetadata(activeVols, result.items);

    if (result.items.size() > desiredMax)
        result.items.resize(desiredMax);
    return result;
}

void VolumeManager::NoteOpened(std::wstring_view path, const QueryContext& ctx)
{
    if (path.empty() || ctx.clientSid.empty())
        return;
    if (ctx.enforcePrivacy) {
        std::wstring foldedUser = FoldString(ctx.userProfileDir);
        while (!foldedUser.empty() && (foldedUser.back() == L'\\' || foldedUser.back() == L'/'))
            foldedUser.pop_back();
        std::wstring foldedRoot = FoldString(ctx.profilesRootDir);
        while (!foldedRoot.empty() && (foldedRoot.back() == L'\\' || foldedRoot.back() == L'/'))
            foldedRoot.pop_back();
        if (foldedRoot.empty() && !foldedUser.empty()) {
            const size_t slash = foldedUser.rfind(L'\\');
            if (slash != std::wstring::npos && slash > 2)
                foldedRoot = foldedUser.substr(0, slash);
        }
        if (IsPathBlockedForPrivacy(FoldString(path), foldedUser, foldedRoot))
            return;
    }
    frecency_.NoteOpened(ctx.clientSid, path, ctx.nowFileTime);
}

StatusReplyMsg VolumeManager::GetStatus() const
{
    StatusReplyMsg status;
    status.state = static_cast<IndexerState>(state_.load(std::memory_order_acquire));
    status.lastError = lastError_.load(std::memory_order_relaxed);
    status.protocolVersion = kProtocolVersion;
    status.serviceBuild = kIndexerBuild;
    uint32_t volCount = 0;
    uint64_t totalFiles = 0;
    {
        std::shared_lock lock(volumesMutex_);
        for (const auto& mv : volumes_) {
            if (mv && !mv->detached.load(std::memory_order_acquire)) {
                ++volCount;
                totalFiles += mv->fileCount.load(std::memory_order_relaxed);
            }
        }
    }
    status.volumes = volCount;
    status.files = totalFiles;
    return status;
}

} // namespace atrium::index

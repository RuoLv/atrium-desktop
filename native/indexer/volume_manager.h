// Multi-volume coordinator: NTFS MFT/USN + non-NTFS directory walk, dynamic hot-plug/eject, cache replay, and search.
#pragma once

#include "device_notify.h"
#include "dir_walker.h"
#include "frecency_store.h"
#include "index_protocol.h"
#include "ntfs_volume.h"
#include "query.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace atrium::index {

// Determines whether a mount can keep its live index when the volume list changes.
bool SameVolumeIdentity(const VolumeInfo& a, const VolumeInfo& b);

// The snapshot is a startup accelerator. Changes since it was written are replayed from NTFS.
bool ShouldSaveVolumeCache(uint64_t mutations, ULONGLONG elapsedMs, bool stopping);

struct IndexerServiceConfig {
    bool indexRemovableVolumes = true; // default ON for NTFS/exFAT USB disks
};

// Reads optional <cacheDir>\indexer.cfg (e.g. "index_removable=0|1"); defaults to indexRemovableVolumes=true when absent.
IndexerServiceConfig LoadIndexerServiceConfig(std::wstring_view cacheDir);

struct VolumeManagerConfig {
    std::wstring cacheDir;
    bool useCache = true;
    bool allowCreateJournal = true;
    bool backgroundIoPriority = true;
    bool trimWorkingSetWhenReady = true;
    bool indexRemovableVolumes = true;
    bool enableDeviceNotifications = true;
    // Optional custom enumerator for deterministic unit testing; empty => EnumerateIndexableVolumes.
    std::function<std::vector<VolumeInfo>()> volumeEnumerator;
    std::function<void(std::wstring_view)> logFn;
};

class VolumeManager {
public:
    explicit VolumeManager(VolumeManagerConfig config = {});
    ~VolumeManager();

    VolumeManager(const VolumeManager&) = delete;
    VolumeManager& operator=(const VolumeManager&) = delete;

    void Start();
    void Stop();

    // Hot-plug notifications (called by CM_Register_Notification, SCM SERVICE_CONTROL_DEVICEEVENT, or tests).
    void NotifyVolumeArrival();
    // Synchronously detaches driveLetter and waits briefly until its open handles close so Safe Eject does not block.
    void NotifyVolumeQueryRemove(wchar_t driveLetter);
    void NotifyVolumeQueryRemoveFailed(wchar_t driveLetter);
    void NotifyVolumeRemoved(wchar_t driveLetter);

    SearchResult Query(std::wstring_view rawText, size_t maxResults, const QueryContext& ctx) const;
    void NoteOpened(std::wstring_view path, const QueryContext& ctx);
    StatusReplyMsg GetStatus() const;

private:
    struct ManagedVolume {
        VolumeInfo info;
        mutable std::shared_mutex mutex;
        mutable VolumeStore ntfsStore;
        DirectoryIndex dirIndex;
        bool useDirIndex = false;
        HANDLE volStopEvent = nullptr;
        HANDLE handlesReleasedEvent = nullptr;
        std::atomic<bool> ready{false};
        std::atomic<bool> detached{false};
        std::atomic<bool> ejectRequested{false};
        std::atomic<uint64_t> fileCount{0};
        std::thread worker;

        ManagedVolume() = default;
        ManagedVolume(const ManagedVolume&) = delete;
        ManagedVolume& operator=(const ManagedVolume&) = delete;
        ~ManagedVolume();
    };

    struct EjectedVolumeState {
        uint32_t serialNumber = 0;
        ULONGLONG tickMs = 0;
    };

    void LogMessage(std::wstring_view msg) const;
    std::vector<VolumeInfo> EnumerateCurrentVolumes() const;
    bool ShouldAttachVolumeLocked(const VolumeInfo& info) const;
    void ProbeAndAttachCandidates(const std::vector<VolumeInfo>& candidates);
    void AttachVolumeLocked(const VolumeInfo& info, bool useDirIndex);
    void DetachDrive(wchar_t driveLetter, bool isQueryRemove, bool waitForHandles);
    void ReconcileVolumes();
    void ReapRetiredVolumes();
    void RunVolumeMonitorLoop();
    void RunNtfsVolumeWorker(const std::shared_ptr<ManagedVolume>& vol);
    void RunNonNtfsVolumeWorker(const std::shared_ptr<ManagedVolume>& vol);
    bool InitialLoadNtfsVolume(ManagedVolume& vol, VolumeStore& outStore, bool& loadedFromCache);
    void ReenumerateNtfsVolume(ManagedVolume& vol);
    uint64_t ApplyUsnBatchLocked(ManagedVolume& vol, uint64_t journalId, const std::vector<ParsedUsnRecord>& records, int64_t nextUsn);
    void FlushVolumeCacheIfDirty(ManagedVolume& vol, uint64_t& dirtyMutations, ULONGLONG& lastSaveTick, bool force) const;
    void RunNtfsLiveLoop(ManagedVolume& vol);
    void NoteVolumeInitialDone();
    static void WriteBackVolumeLazyMetadata(const std::vector<std::shared_ptr<ManagedVolume>>& activeVols, const std::vector<SearchHit>& items);
    std::function<void(bool, bool)> MakeDeviceEventCallback(wchar_t driveLetter);

    VolumeManagerConfig config_;
    HANDLE stopEvent_ = nullptr;
    HANDLE reconcileEvent_ = nullptr;
    VolumeInterfaceWatch interfaceWatch_;
    std::thread volumeMonitorThread_;
    mutable std::shared_mutex volumesMutex_;
    std::vector<std::shared_ptr<ManagedVolume>> volumes_;
    std::vector<std::shared_ptr<ManagedVolume>> retiringVolumes_;
    std::unordered_map<wchar_t, EjectedVolumeState> ejectedVolumes_;
    std::atomic<uint32_t> pendingInitialVolumes_{0};
    std::atomic<uint32_t> state_{static_cast<uint32_t>(IndexerState::Idle)};
    std::atomic<uint32_t> lastError_{0};
    mutable FrecencyManager frecency_;
    bool started_ = false;
};

} // namespace atrium::index

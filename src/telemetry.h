#pragma once

#include "common.h"

namespace wgc_itm {

// Active-conflict attribution: exact status PID plus two nonzero, equal display IDs.
inline bool ShmStatusMatches(bool statusActive, uint32_t statusPid, uint32_t statusDisplayId,
                             uint32_t targetPid, uint32_t targetDisplayId) {
    return statusActive && targetPid != 0 && statusPid == targetPid &&
           targetDisplayId != 0 && statusDisplayId != 0 && statusDisplayId == targetDisplayId;
}

// Per-PID clear proof: an SHM record active for a different PID without NVAPI confirmation
// does NOT prove the target PID is cleared.
inline bool ComputeTargetClearedVerified(const ConflictSnapshot& c, uint32_t targetPid) {
    if (c.isStale || c.activeMatchedConflict || c.uncertainWarning) return false;
    const bool nvapiInactive = c.nvapiStateQueried && !c.nvapiActive;
    const bool shmInactiveForTarget = c.shmAvailable && c.shmCoherent && c.shmDisplayResolved &&
                                      (c.shmStatusActive == 0 || (targetPid != 0 && c.shmStatusPid == targetPid));
    return nvapiInactive || shmInactiveForTarget;
}

class ConflictReader {
public:
    ConflictReader() = default;
    ~ConflictReader();
    ConflictReader(const ConflictReader&) = delete;
    ConflictReader& operator=(const ConflictReader&) = delete;

    ConflictSnapshot Read(uint64_t generation, uint32_t targetPid, const wchar_t* gdiDeviceName);
    void Shutdown() noexcept;

private:
    void EnsureNvapiInit();
    uint32_t GetNvDisplayId(const wchar_t* gdiDeviceName);

    using QueryInterfaceFn = void*(__cdecl*)(unsigned int);
    HMODULE nvapiDll_ = nullptr;
    QueryInterfaceFn qi_ = nullptr;
    bool nvapiInitialized_ = false;
    uint32_t driverVersion_ = 0;
};

class TelemetryWorker {
public:
    explicit TelemetryWorker(std::shared_ptr<AppSharedState> shared);
    ~TelemetryWorker();
    TelemetryWorker(const TelemetryWorker&) = delete;
    TelemetryWorker& operator=(const TelemetryWorker&) = delete;

    bool Start();
    void SignalStop();
    HANDLE ThreadHandle() const { return thread_; }
    void SetTarget(uint64_t generation, uint32_t pid, const std::wstring& deviceName,
                   uint32_t expectedWhiteLevel = 0, bool expectedIsHdr = false,
                   const DisplayPeakReport& adoptedPeak = {});
    // The peak the host now works to. Only this moves the baseline, so a lost message or a
    // different value read by the host is reported again on the next poll.
    void AckAdoptedPeak(const std::wstring& deviceName, uint64_t generation, const DisplayPeakReport& adopted);
    void ClearTarget();
    std::wstring CurrentDeviceName() const;

private:
    static DWORD WINAPI ThreadProc(LPVOID param);
    void Run();

    std::shared_ptr<AppSharedState> shared_;
    HANDLE thread_ = nullptr;
    mutable std::mutex targetMutex_;
    uint64_t targetGen_ = 0;
    uint32_t targetPid_ = 0;
    std::wstring targetDevice_;
    uint32_t expectedWhiteLevel_ = 0;
    bool expectedIsHdr_ = false;
    DisplayPeakReport adoptedPeak_{};
    bool hasDisplayBaseline_ = false;
};

} // namespace wgc_itm

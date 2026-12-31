#include "telemetry.h"
#include "display.h"

namespace wgc_itm {

namespace {

constexpr wchar_t kShmName[] = L"Global\\{52813408-3561-4705-820a-2b3b78be92ba}";

constexpr uint32_t kNvapiInit               = 0x0150E828;
constexpr uint32_t kNvapiUnload             = 0xD22BDD7E;
constexpr uint32_t kNvapiGetDriverVer       = 0x2926AAAD;
constexpr uint32_t kNvapiGetDisplayIdByName = 0xAE457190;
constexpr uint32_t kNvapiGetTrueHdrState    = 0x18073F7C;

uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

} // namespace

ConflictReader::~ConflictReader() {
    Shutdown();
}

void ConflictReader::Shutdown() noexcept {
    // [P3-2] Explicitly call NvAPI_Unload (0xD22BDD7E) before FreeLibrary(nvapiDll_).
    if (nvapiInitialized_ && qi_) {
        auto unload = reinterpret_cast<int(__cdecl*)()>(qi_(kNvapiUnload));
        if (unload) unload();
    }
    nvapiInitialized_ = false;
    qi_ = nullptr;
    driverVersion_ = 0;
    if (nvapiDll_) {
        FreeLibrary(nvapiDll_);
        nvapiDll_ = nullptr;
    }
}

void ConflictReader::EnsureNvapiInit() {
    if (nvapiDll_) return;
    nvapiDll_ = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!nvapiDll_) return;
    qi_ = reinterpret_cast<QueryInterfaceFn>(GetProcAddress(nvapiDll_, "nvapi_QueryInterface"));
    if (!qi_) return;

    auto init = reinterpret_cast<int(__cdecl*)()>(qi_(kNvapiInit));
    if (init && init() == 0) {
        nvapiInitialized_ = true;
        auto getVer = reinterpret_cast<int(__cdecl*)(unsigned int*, char*)>(qi_(kNvapiGetDriverVer));
        unsigned int ver = 0;
        char branch[64]{};
        if (getVer && getVer(&ver, branch) == 0) {
            driverVersion_ = ver;
        }
    }
}

uint32_t ConflictReader::GetNvDisplayId(const wchar_t* gdiDeviceName) {
    EnsureNvapiInit();
    if (!nvapiInitialized_ || !qi_ || !gdiDeviceName || !*gdiDeviceName) return 0;
    auto getId = reinterpret_cast<int(__cdecl*)(const char*, unsigned int*)>(qi_(kNvapiGetDisplayIdByName));
    if (!getId) return 0;
    char name[64]{};
    WideCharToMultiByte(CP_ACP, 0, gdiDeviceName, -1, name, sizeof(name), nullptr, nullptr);
    unsigned int id = 0;
    return (getId(name, &id) == 0) ? id : 0;
}

ConflictSnapshot ConflictReader::Read(uint64_t generation, uint32_t targetPid, const wchar_t* gdiDeviceName) {
    ConflictSnapshot out{};
    out.generation = generation;
    out.targetPid = targetPid;
    out.targetDevice = gdiDeviceName ? gdiDeviceName : L"";
    out.timestampMs = QpcNowMs();
    out.valid = true;
    out.isStale = false;

    // 1. Read-only SHM mapping (Global\{52813408-3561-4705-820a-2b3b78be92ba})
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kShmName);
    if (mapping) {
        const uint8_t* base = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0xD00));
        if (base) {
            out.shmAvailable = true;
            uint8_t snapA[48]{}, snapB[48]{};
            for (int attempt = 0; attempt < 3; ++attempt) {
                std::memcpy(snapA, base + 0xA18, sizeof(snapA));
                MemoryBarrier();
                std::memcpy(snapB, base + 0xA18, sizeof(snapB));
                if (std::memcmp(snapA, snapB, sizeof(snapA)) == 0) {
                    out.shmCoherent = true;
                    break;
                }
            }
            if (out.shmCoherent) {
                const uint8_t* s = snapA;
                out.shmRecordValid     = ReadU32(s + 0x00); // +0xA18
                out.shmEnable          = s[0x04];           // +0xA1C
                out.shmPid             = ReadU32(s + 0x10); // +0xA28
                out.shmAny             = s[0x14];           // +0xA2C
                out.shmDisplayId       = ReadU32(s + 0x1C); // +0xA34
                out.shmStatusPid       = ReadU32(s + 0x20); // +0xA38
                out.shmStatusActive    = s[0x24] & 1u;      // +0xA3C
                out.shmStatusErrorMask = s[0x25];           // +0xA3D
                out.shmStatusAny       = s[0x27];           // +0xA3F
                out.shmStatusDisplayId = ReadU32(s + 0x28); // +0xA40
            }
            UnmapViewOfFile(base);
        }
        CloseHandle(mapping);
    }

    // 2. Version-gated NVAPI query (strictly 62101)
    uint32_t dispId = GetNvDisplayId(gdiDeviceName);
    out.nvapiLoaded = (nvapiDll_ != nullptr);
    out.nvapiInitialized = nvapiInitialized_;
    out.nvapiVersion = driverVersion_;
    out.nvapiDisplayId = dispId;

    if (nvapiInitialized_ && qi_ && driverVersion_ == 62101u && targetPid != 0 && dispId != 0) {
        auto getState = reinterpret_cast<int(__cdecl*)(uint32_t*)>(qi_(kNvapiGetTrueHdrState));
        if (getState) {
            uint32_t data[5]{ 0x30014u, targetPid, 0u, 0u, dispId };
            if (getState(data) == 0) {
                out.nvapiStateQueried = true;
                out.nvapiActive = (data[2] & 1u) != 0;
                out.nvapiRtErrors = data[3] & 0xFFu;
            }
        }
    }

    // Attribution needs the exact status PID and two nonzero, equal display IDs (0 is not a wildcard).
    out.shmDisplayResolved = out.shmCoherent && dispId != 0 && out.shmStatusDisplayId == dispId;
    const bool shmMatchedActive = out.shmCoherent &&
        ShmStatusMatches(out.shmStatusActive != 0, out.shmStatusPid, out.shmStatusDisplayId, targetPid, dispId);

    bool nvapiMatchedActive = out.nvapiStateQueried && out.nvapiActive;
    out.activeMatchedConflict = shmMatchedActive || nvapiMatchedActive;

    bool shmEnabledUnmatched = out.shmCoherent && out.shmRecordValid != 0 && out.shmEnable != 0 && !shmMatchedActive;
    bool disagree = out.nvapiStateQueried && out.shmCoherent && (shmMatchedActive != nvapiMatchedActive);
    bool missingInfo = (!out.shmAvailable || !out.shmCoherent || !out.nvapiStateQueried);
    out.uncertainWarning = shmEnabledUnmatched || disagree || missingInfo;
    out.targetClearedVerified = ComputeTargetClearedVerified(out, targetPid);

    if (out.activeMatchedConflict) {
        out.summary = L"CONFLICT: Driver HDR expansion active on target";
    } else if (disagree) {
        out.summary = L"WARN: SHM/NVAPI status mismatch";
    } else if (shmEnabledUnmatched) {
        out.summary = L"WARN: Driver HDR record enabled (unmatched)";
    } else if (!out.nvapiStateQueried) {
        out.summary = L"Unknown (NVAPI unqueried; verify SDR source)";
    } else {
        out.summary = L"No matched active driver HDR (verify SDR source)";
    }
    return out;
}

// ============================================================================
// TelemetryWorker
// ============================================================================
TelemetryWorker::TelemetryWorker(std::shared_ptr<AppSharedState> shared)
    : shared_(std::move(shared)) {}

TelemetryWorker::~TelemetryWorker() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
}

bool TelemetryWorker::Start() {
    if (thread_) return true;
    thread_ = CreateThread(nullptr, 0, &TelemetryWorker::ThreadProc, this, 0, nullptr);
    return thread_ != nullptr;
}

void TelemetryWorker::SignalStop() {
    if (shared_ && shared_->telemetryWakeEvent) {
        SetEvent(shared_->telemetryWakeEvent);
    }
}

void TelemetryWorker::SetTarget(uint64_t generation, uint32_t pid, const std::wstring& deviceName,
                                uint32_t expectedWhiteLevel, bool expectedIsHdr,
                                const DisplayPeakReport& adoptedPeak) {
    {
        std::lock_guard<std::mutex> lock(targetMutex_);
        targetGen_ = generation;
        targetPid_ = pid;
        targetDevice_ = deviceName;
        expectedWhiteLevel_ = expectedWhiteLevel;
        expectedIsHdr_ = expectedIsHdr;
        adoptedPeak_ = adoptedPeak;
        hasDisplayBaseline_ = (expectedWhiteLevel > 0);
    }
    if (shared_ && shared_->telemetryWakeEvent) {
        SetEvent(shared_->telemetryWakeEvent);
    }
}

void TelemetryWorker::AckAdoptedPeak(const std::wstring& deviceName, uint64_t generation,
                                     const DisplayPeakReport& adopted) {
    std::lock_guard<std::mutex> lock(targetMutex_);
    if (targetGen_ == generation && targetDevice_ == deviceName) adoptedPeak_ = adopted;
}

void TelemetryWorker::ClearTarget() {
    SetTarget(0, 0, L"", 0, false);
}

std::wstring TelemetryWorker::CurrentDeviceName() const {
    std::lock_guard<std::mutex> lock(targetMutex_);
    return targetDevice_;
}

DWORD WINAPI TelemetryWorker::ThreadProc(LPVOID param) {
    static_cast<TelemetryWorker*>(param)->Run();
    return 0;
}

void TelemetryWorker::Run() {
    ConflictReader reader;
    DisplayCatalog localCatalog;
    HANDLE waits[2] = { shared_->stopEvent, shared_->telemetryWakeEvent };

    while (!shared_->stopFlag.load(std::memory_order_acquire)) {
        uint64_t gen = 0;
        uint32_t pid = 0;
        std::wstring dev;
        uint32_t expWhite = 0;
        bool expHdr = false;
        DisplayPeakReport adoptedPeak{};
        bool hasBase = false;
        {
            std::lock_guard<std::mutex> lock(targetMutex_);
            gen = targetGen_;
            pid = targetPid_;
            dev = targetDevice_;
            expWhite = expectedWhiteLevel_;
            expHdr = expectedIsHdr_;
            adoptedPeak = adoptedPeak_;
            hasBase = hasDisplayBaseline_;
        }

        if (pid != 0) {
            ConflictSnapshot snap = reader.Read(gen, pid, dev.c_str());
            const bool suppressed = shared_->testSuppressTelemetry.load(std::memory_order_acquire);
            if (!suppressed && snap.activeMatchedConflict) {
                // Retained until the host consumes it, whatever the next sample says.
                std::lock_guard<std::mutex> lock(shared_->mutex);
                shared_->pendingPositive = snap;
                shared_->hasPendingPositive = true;
            }
            if (!suppressed && gen == shared_->activeGeneration.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::mutex> lock(shared_->mutex);
                    shared_->conflict = std::move(snap);
                }
                HWND host = shared_->hostHwnd.load(std::memory_order_acquire);
                // Full 64-bit generation in WPARAM (no truncation).
                if (host) PostMessageW(host, kMsgHostTelemetry, static_cast<WPARAM>(gen), 0);
            }

            // [P1-3] Live 250 ms SDRWhiteLevel + HDR output status + reported peak poll.
            if (!dev.empty() && hasBase) {
                OutputInfo oi{};
                // A failed catalog refresh is reported as "output not found", never skipped.
                bool found = localCatalog.Refresh(shared_->testReportedPeakNits.load(std::memory_order_acquire)) && localCatalog.FindByDeviceName(dev.c_str(), oi);
                const bool whiteChanged = !found || !oi.validWhite || oi.sdrWhiteLevel != expWhite || oi.isHdr != expHdr;
                const bool peakChanged = found && ReportedPeakDiffers(
                    ResolveDisplayPeak(oi.hasMaxLuminance, oi.rawMaxLuminance), adoptedPeak);
                if (whiteChanged || peakChanged) {
                    HWND host = shared_->hostHwnd.load(std::memory_order_acquire);
                    if (host && gen == shared_->activeGeneration.load(std::memory_order_acquire)) {
                        // The white/HDR handler re-reads the peak too, so one message covers both.
                        const BOOL posted = PostMessageW(host, whiteChanged ? kMsgHostWhiteChanged : kMsgHostPeakChanged,
                                                         static_cast<WPARAM>(gen),
                                                         static_cast<LPARAM>(found ? oi.sdrWhiteLevel : 0u));
                        // Report each white/HDR change once. The peak baseline moves only in AckAdoptedPeak.
                        if (posted && found && oi.validWhite) {
                            std::lock_guard<std::mutex> lock(targetMutex_);
                            if (targetGen_ == gen && targetDevice_ == dev) {
                                expectedWhiteLevel_ = oi.sdrWhiteLevel;
                                expectedIsHdr_ = oi.isHdr;
                            }
                        }
                    }
                }
            }
        }

        DWORD r = WaitForMultipleObjects(2, waits, FALSE, 250);
        if (r == WAIT_OBJECT_0) break;
    }

    reader.Shutdown();
}

} // namespace wgc_itm

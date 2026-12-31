#pragma once

#include "common.h"

namespace wgc_itm {

constexpr uint64_t kDiscordPngLimit = 9'900'000ull; // stays under the 10 MB free upload limit
constexpr size_t kShotQueueDepth = 2;
// Raw FP16 bytes allowed at once across staging readback, queue and the job being encoded.
constexpr uint64_t kShotByteBudget = 256ull * 1024ull * 1024ull;

// Releases its share of the byte budget when destroyed.
class ByteReservation {
public:
    ByteReservation() = default;
    ByteReservation(std::shared_ptr<std::atomic<uint64_t>> counter, uint64_t bytes)
        : counter_(std::move(counter)), bytes_(bytes) {}
    ~ByteReservation() { Release(); }
    ByteReservation(const ByteReservation&) = delete;
    ByteReservation& operator=(const ByteReservation&) = delete;
    ByteReservation(ByteReservation&& o) noexcept : counter_(std::move(o.counter_)), bytes_(o.bytes_) { o.bytes_ = 0; }
    ByteReservation& operator=(ByteReservation&& o) noexcept {
        if (this != &o) {
            Release();
            counter_ = std::move(o.counter_);
            bytes_ = o.bytes_;
            o.bytes_ = 0;
        }
        return *this;
    }
    explicit operator bool() const { return counter_ != nullptr; }
    uint64_t Bytes() const { return bytes_; }
    bool BoundTo(const std::shared_ptr<std::atomic<uint64_t>>& counter) const {
        return counter_ != nullptr && counter_ == counter;
    }
    void Release() noexcept {
        if (counter_) counter_->fetch_sub(bytes_, std::memory_order_acq_rel);
        counter_.reset();
        bytes_ = 0;
    }

private:
    std::shared_ptr<std::atomic<uint64_t>> counter_;
    uint64_t bytes_ = 0;
};

// FileIdentity and CaptureFileIdentity are defined in common.h.

struct StrandedFileRecord {
    std::wstring name;
    FileIdentity identity{};
};

// Fault injection for --selftest (always zero/null in production).
struct ShotTestHooks {
    static std::atomic<int> failThreadSpawns; // this many worker-thread creations throw
    static std::atomic<int> failEncodeAt;     // 1-based image index that fails to encode
    static std::atomic<int> collideAtMove;    // 1-based final rename that reports a name collision once
    static std::atomic<int> failRollback;     // nonzero: a published file cannot be taken back
    static std::atomic<int> failWriteFlush;   // nonzero: simulate temp-file flush failure once
    static std::atomic<int> failWorkerPostCommitAlloc; // nonzero: inject bad_alloc after Process succeeds once
    static std::atomic<void (*)(const std::wstring& vacatedTmpPath)> onCollideBeforeRollback;
    static std::atomic<void (*)(const std::wstring& failedTmpPath)> onTempWriteFailed;
    static std::vector<std::wstring> lastStrandedNames; // exact leaf names stranded by last CommitShots
    static std::vector<StrandedFileRecord> lastStrandedFiles; // exact leaf + handle-captured identity
    static std::wstring lastPublishedFinalPath;         // valid during onCollideBeforeRollback
};

struct ShotRequest {
    ShotMode mode = ShotMode::After;
    ShotSize size = ShotSize::Discord;
    float paperWhiteNits = 203.0f;
    uint32_t sdrWhiteLevel = 1000;
    uint32_t transport = 0;
    SourceEotf eotf = SourceEotf::Gamma22;
    std::wstring outDir;
    SYSTEMTIME localTime{};
};

struct ShotJob {
    ShotRequest req;
    ShotSurfaces surfaces;
    ByteReservation reservation;
};

struct ShotFile {
    std::wstring name; // file name only
    std::wstring path;
    uint64_t bytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    FileIdentity identity{};
};

// Encodes 16-bit BT.2020 PQ RGB (3 values per pixel) as a PNG carrying sBIT, iCCP
// (RGB_D65_202_Rel_PeQ) and cHRM, with no cICP chunk. Requires COM on the calling thread.
bool EncodeHdrPng(const uint16_t* rgb16, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& outPng, std::wstring& outErr);

// The embedded zlib-compressed ICC profile.
const uint8_t* ShotIccCompressed(size_t& outSize);

class ScreenshotWorker {
public:
    explicit ScreenshotWorker(std::shared_ptr<AppSharedState> shared);
    ~ScreenshotWorker();
    ScreenshotWorker(const ScreenshotWorker&) = delete;
    ScreenshotWorker& operator=(const ScreenshotWorker&) = delete;

    bool Start();
    void SignalStop();   // queued jobs are still written before the thread exits
    HANDLE ThreadHandle() const { return thread_; }

    bool CanAccept() const;
    // Accepts only a job carrying this worker's reservation for exactly its raw payload.
    bool Submit(std::unique_ptr<ShotJob> job);
    static uint64_t PayloadBytes(const ShotSurfaces& s);
    ByteReservation Reserve(uint64_t rawBytes); // empty when the byte budget would be exceeded
    uint64_t ReservedBytes() const { return reserved_->load(std::memory_order_acquire); }

    // Converts, encodes and atomically writes one job. Requires COM on the calling thread.
    // On failure outFiles still lists whatever was written (a pair can complete partially).
    static bool Process(const ShotJob& job, std::vector<ShotFile>& outFiles, std::wstring& outErr);
    static std::wstring DefaultDir();

private:
    static DWORD WINAPI ThreadProc(LPVOID param);
    void Run(bool comReady);

    std::shared_ptr<AppSharedState> shared_;
    HANDLE thread_ = nullptr;
    HANDLE wake_ = nullptr;
    std::atomic<bool> stop_{false};
    mutable std::mutex mutex_;
    std::deque<std::unique_ptr<ShotJob>> queue_;
    std::shared_ptr<std::atomic<uint64_t>> reserved_ = std::make_shared<std::atomic<uint64_t>>(0);
};

} // namespace wgc_itm

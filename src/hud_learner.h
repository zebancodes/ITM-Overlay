#pragma once

#include "common.h"
#include "ui_mask.h"

namespace wgc_itm {

// ============================================================================
// Learn HUD: finds the parts of the picture that stay put while the camera moves.
// Everything here works on quarter-size luma ("cells", 4x4 source pixels each) and never
// touches the GPU. The mask is made once; nothing of this runs during normal play.
// ============================================================================
constexpr double   kLearnSampleIntervalSec = 1.0 / 15.0; // whatever the game's frame rate
constexpr double   kLearnCountdownMs       = 2000.0;
constexpr double   kLearnTimeoutMs         = 20000.0;
constexpr uint32_t kLearnWindows           = 4;  // the recording is split into this many parts in time...
constexpr uint32_t kLearnWindowsNeeded     = 3;  // ...and an edge must hold still in this many of them
constexpr uint32_t kLearnTargetSamples     = 60; // about five seconds of camera movement
constexpr uint32_t kLearnMinSamples        = 32;
constexpr uint32_t kLearnMaxSamples        = 72;
constexpr uint32_t kMaxLearnRegions        = 64; // one bit each in an inclusion set
constexpr uint32_t kLearnMaskMaxWidth      = 2048;
constexpr float    kLearnMinCoverage       = 0.001f;
constexpr float    kLearnMaxCoverage       = 0.60f;
constexpr uint64_t kLearnAllRegions        = ~0ull;

// Source time from which the next sample may be taken. It counts from the sample just taken, so a late one
// is never followed by a quick second one. Half a millisecond early: 60 fps then gives exactly every fourth frame.
constexpr double NextLearnSampleAt(double takenAtSec) { return takenAtSec + kLearnSampleIntervalSec - 0.0005; }

// One quarter-size picture, as 0..255 code values.
struct LearnFrame {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> mean;     // average luma of the 4x4 block
    std::vector<uint8_t> contrast; // brightest minus darkest pixel of the block
};
// From CS_HansDownsample texels: RGBA16F holding (min, mean, max, 0).
LearnFrame LearnFrameFromHalves(const uint16_t* rgba16f, uint32_t w, uint32_t h);

struct LearnRegion {
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; // bounding box in cells, right and bottom exclusive
    uint32_t cells = 0;
    std::array<float, 4> normalized{};       // the same box as fractions of the picture
};

// The result of one recording. Immutable: what is kept is a separate 64-bit set.
struct LearnHudDraft {
    uint32_t cellsW = 0, cellsH = 0;
    uint32_t srcW = 0, srcH = 0;
    uint32_t samples = 0;
    std::vector<uint8_t> labels;      // region number + 1 per cell, 0 = none
    std::vector<uint8_t> thumb;       // grayscale picture of the last accepted frame
    std::vector<LearnRegion> regions; // largest first, at most kMaxLearnRegions

    uint64_t AllRegions() const {
        return regions.size() >= 64 ? kLearnAllRegions : (1ull << regions.size()) - 1ull;
    }
    // Region number at a point given as fractions of the picture, or the one with the nearest cell
    // within `slop` cells; -1 when there is none. Empty space inside a region's box is not the region.
    int RegionAt(float nx, float ny, float slopCells) const;
};
using LearnDraft = std::shared_ptr<const LearnHudDraft>;

enum class LearnVerdict : uint32_t {
    Accepted = 0,
    First,         // nothing to compare with yet
    TooSimilar,    // still camera, flash or exposure change
    NoDetail,      // nearly black or flat: nothing to measure movement with
    NotCamera,     // the picture changed, but not by moving: a cut, a fade or an effect
    WrongSize
};

enum class LearnFailure : uint32_t {
    None = 0,
    NoMotion,      // insufficient_motion
    SidewaysOnly,  // no up / down movement
    VerticalOnly,  // no left / right movement
    NothingFound,
    TooMuch,
    NoMemory,
    Cancelled
};

struct LearnProgress {
    uint32_t seen = 0; // always the sum of the next six: one verdict per picture
    uint32_t accepted = 0;
    uint32_t first = 0, tooSimilar = 0, noDetail = 0, notCamera = 0, wrongSize = 0;
    bool movedX = false; // enough left / right movement so far
    bool movedY = false;
    bool ready = false;  // enough of everything
    float Fraction() const; // 0..1; stays below 1 until ready
};

// ----------------------------------------------------------------------------
// How the picture moved between two thumbnails (about 160 wide). Scenery at different distances moves at
// different speeds, so patches have to agree on a direction, and near neighbours also on a speed.
// ----------------------------------------------------------------------------
constexpr int kLearnMatchMinW = 32, kLearnMatchMinH = 24; // smaller thumbnails: MatchSmallLearnThumbs

struct LearnMatch {
    bool ok = false;
    int dx = 0, dy = 0;  // typical movement in thumbnail pixels; 0 on an axis without a clear direction
    int usable = 0;      // patches with something in them
    int still = 0;       // of those: did not move, such as the HUD
    int voters = 0;      // found somewhere else, without doubt
    int inliers = 0;     // of those: in the winning direction
    int paired = 0;      // of those: with a neighbour that moved as far
    bool operator==(const LearnMatch&) const = default;
};
struct LearnMatchScratch {
    struct PatchStat { int32_t sum = 0; float inverse = 0.0f; }; // inverse of the spread; 0 = flat
    std::vector<PatchStat> stats; // one per position of a patch in the reference
    std::vector<float> scores;
};
// Sum of products of two 8x8 patches, rows `stride` bytes apart. Both give exactly the same number.
int32_t LearnDot64Scalar(const uint8_t* a, const uint8_t* b, size_t stride);
int32_t LearnDot64(const uint8_t* a, const uint8_t* b, size_t stride); // SSE2, always there on x64
// `maxReach` limits the search on both axes. `scalar`: --selftest, the same result without SSE2.
LearnMatch MatchLearnThumbs(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int w, int h, int maxReach,
                            LearnMatchScratch& scratch, bool scalar = false);
// Only for windows too small for the above, from 8x8 thumbnail pixels: a single shift for the whole picture.
// Throws std::bad_alloc.
LearnMatch MatchSmallLearnThumbs(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int w, int h, int maxReach);

class HudLearner {
public:
    void Reset(uint32_t srcW, uint32_t srcH); // also frees everything a previous recording held
    LearnVerdict Add(LearnFrame&& frame);     // throws std::bad_alloc
    LearnProgress Progress() const;
    LearnFailure Finish(LearnDraft& out, const MaskCancel& cancelled = {}) const; // throws std::bad_alloc
    size_t StoredSamples() const { return samples_.size(); }

private:
    struct Sample {
        std::vector<uint8_t> mean;
        int dx = 0, dy = 0; // movement of the comparison that ended here, in thumbnail pixels
    };
    struct Reference {
        std::vector<uint8_t> mean;
        std::vector<int16_t> gx, gy;
        std::vector<uint8_t> thumb;
    };
    void MakeReference(const LearnFrame& f, Reference& out) const;
    LearnVerdict Judge(LearnFrame& frame);
    LearnVerdict Compare(const Reference& now, int& dx, int& dy);
    LearnMatch FindMovement(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int maxReach);
    void AxisWindows(uint32_t& x, uint32_t& y) const; // parts of the recording with real travel on each axis

    uint32_t srcW_ = 0, srcH_ = 0, w_ = 0, h_ = 0;
    uint32_t thumbScale_ = 1, thumbW_ = 0, thumbH_ = 0;
    LearnProgress counts_{}; // only the numbers; the rest is worked out by Progress()
    bool hasReference_ = false;
    Reference ref_;          // always the previous picture of the right size
    // Movement too slow to see from one picture to the next: an older thumbnail, for three more pictures at most.
    std::vector<uint8_t> slowThumb_;
    uint8_t slowAge_ = 0;    // 0 = none
    LearnMatchScratch scratch_;
    std::deque<Sample> samples_;
    std::vector<uint8_t> minContrast_; // lowest block contrast seen at each cell

    friend struct HudLearnerProbe; // --selftest
};

// Size of a learned PNG: the source, at most kLearnMaskMaxWidth wide, never below `base` on either axis.
void LearnedMaskSize(uint32_t srcW, uint32_t srcH, const DecodedMask* base, uint32_t& outW, uint32_t& outH);
// What a mask does on screen once stretched to another size, including Invert.
MaskPixels ResampleCoverage(const DecodedMask& src, bool invert, uint32_t w, uint32_t h);
// Solid white over every kept region with a soft edge outside it. `base` (same size) is only ever added to.
MaskPixels BuildLearnedMask(const LearnHudDraft& draft, uint64_t included, uint32_t w, uint32_t h,
                            const DecodedMask* base, float* outCoverage = nullptr);

// ============================================================================
// The background thread of one host. It is created on first use and owns all sample memory.
// The render thread only copies pixels into Submit(); the host thread polls for results.
// ============================================================================
struct LearnEvent {
    enum class Kind : uint32_t { Draft, Preview, Saved, Failed, SaveFailed };
    Kind kind = Kind::Failed;
    uint64_t run = 0;
    LearnDraft draft;
    MaskPixels pixels;      // Draft, Preview: the mask to show
    uint64_t included = 0;
    float coverage = 0.0f;
    LearnFailure failure = LearnFailure::None;
    LearnProgress progress{}; // Draft, Failed: the final numbers of the recording
    MaskStatus saveStatus = MaskStatus::None;
    MaskLeaf leaf{};        // Saved
};

class LearnHudWorker {
public:
    LearnHudWorker() = default;
    ~LearnHudWorker();
    LearnHudWorker(const LearnHudWorker&) = delete;
    LearnHudWorker& operator=(const LearnHudWorker&) = delete;

    // Host thread.
    bool Start();
    void Begin(uint64_t run, uint32_t srcW, uint32_t srcH, MaskPixels base, bool invertBase);
    void Finish(uint64_t run);
    void Rebuild(uint64_t run, uint64_t included);
    void Save(uint64_t run, uint64_t included, std::wstring masksDir);
    // Frees all samples and the draft; anything still running is discarded. A save that has not created its
    // file by the time this returns never will; one that has is no longer reported.
    void Cancel();
    bool TryTake(LearnEvent& out);
    LearnProgress ProgressOf(uint64_t run);
    void SignalStop();
    HANDLE ThreadHandle() const { return thread_; }
    size_t SpareBytes(); // --selftest: sample buffers kept for reuse

    // Render thread: never waits for the analysis. Full queue: the sample is dropped. `queueFull` tells that
    // apart from a recording that is over.
    std::vector<uint16_t> TakeBuffer();
    bool Submit(uint64_t run, std::vector<uint16_t>&& rgba16f, uint32_t w, uint32_t h, bool* queueFull = nullptr);

    static constexpr size_t kMaxQueuedSamples = 3;

private:
    struct Job {
        enum class Kind : uint32_t { Begin, Sample, Finish, Rebuild, Save, Release };
        Kind kind = Kind::Release;
        uint64_t run = 0;
        uint32_t w = 0, h = 0;
        uint64_t included = 0;
        bool invert = false;
        MaskPixels base;
        std::vector<uint16_t> texels;
        std::wstring dir;
    };
    static DWORD WINAPI ThreadProc(LPVOID param);
    void Run();
    void Push(Job&& job);
    void Execute(Job& job);
    void Post(LearnEvent&& e);
    bool Stale(uint64_t run) const { return stop_.load(std::memory_order_acquire) || run_.load(std::memory_order_acquire) != run; }

    HANDLE thread_ = nullptr;
    HANDLE wake_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> run_{0};
    std::mutex saveCommitMutex_; // a save's last check and rename against Cancel and SignalStop; taken before mutex_

    std::mutex mutex_; // protects the members below; never held during analysis or file work
    std::deque<Job> jobs_;
    size_t queuedSamples_ = 0;
    std::vector<std::vector<uint16_t>> spare_;
    std::deque<LearnEvent> events_;
    LearnProgress progress_{};
    uint64_t progressRun_ = 0;

    // Worker thread only.
    HudLearner learner_;
    bool sampling_ = false; // from Begin to Finish
    LearnDraft draft_;
    MaskPixels base_;      // as loaded
    MaskPixels baseSized_; // resampled to the output size
    bool invertBase_ = false;
    uint32_t outW_ = 0, outH_ = 0;

    friend struct LearnHostProbe; // --selftest
};

} // namespace wgc_itm

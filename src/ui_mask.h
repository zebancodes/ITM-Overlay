#pragma once

#include "common.h"

#include <functional>
#include <wincodec.h>

namespace wgc_itm {

constexpr uint64_t kMaxMaskFileBytes   = 32ull * 1024ull * 1024ull;
constexpr uint32_t kMaxMaskAxis        = 8192;
constexpr uint64_t kMaxMaskPixels      = 67'108'864ull;
constexpr size_t   kMaxMaskCatalog     = 256;  // files offered in Studio
constexpr uint32_t kMaxMaskDirEntries  = 4096; // folder entries examined before giving up

// ASCII case-insensitive, like the file system for these names.
bool MaskLeafLess(const MaskLeaf& a, const MaskLeaf& b) noexcept;
bool MaskLeafSameFile(const MaskLeaf& a, const MaskLeaf& b) noexcept;
std::wstring MaskLeafText(const MaskLeaf& leaf); // the full file name, or empty

// Pure bounds, checked before anything is allocated.
constexpr bool MaskFileSizeOk(uint64_t bytes) { return bytes >= 1 && bytes <= kMaxMaskFileBytes; }
constexpr bool MaskDimensionsOk(uint32_t w, uint32_t h) {
    return w >= 1 && h >= 1 && w <= kMaxMaskAxis && h <= kMaxMaskAxis &&
           static_cast<uint64_t>(w) * h <= kMaxMaskPixels;
}
// Straight 8-bit RGBA -> Rec.709-weighted code value times opacity, rounded exactly once.
constexpr uint8_t MaskCoverage(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    const uint32_t y = 2126u * r + 7152u * g + 722u * b;
    return static_cast<uint8_t>((y * a + 1275000u) / 2550000u);
}

struct MaskRequest {
    uint64_t serial = 0;
    MaskLeaf leaf{};
    bool createFolder = false;
};
struct MaskResult {
    uint64_t serial = 0;
    MaskLeaf leaf{};
    MaskStatus status = MaskStatus::None;
    std::shared_ptr<const MaskCatalog> catalog; // null when the folder could not be listed
    MaskPixels pixels;                          // null unless status is Ready
};

using MaskCancel = std::function<bool()>;

// Rejects anything that is not one complete, static PNG with sane dimensions.
MaskStatus CheckPngStructure(const std::vector<uint8_t>& png, uint32_t& outW, uint32_t& outH) noexcept;
// Decodes the whole compressed stream without keeping it: Ready only if it is complete, exact and unaltered.
// Call it only on a file CheckPngStructure accepted. None: cancelled.
MaskStatus CheckPngImageData(const std::vector<uint8_t>& png, const MaskCancel& cancelled) noexcept;
// Any WIC source -> straight RGBA -> tightly packed coverage. Throws std::bad_alloc.
MaskStatus ConvertMaskSource(IWICImagingFactory* factory, IWICBitmapSource* source,
                             const MaskCancel& cancelled, MaskPixels& out);
MaskStatus DecodeMaskPng(IWICImagingFactory* factory, const std::vector<uint8_t>& png,
                         const MaskCancel& cancelled, MaskPixels& out);
// Lists the folder and decodes the requested file, if any. False: cancelled, nothing to report.
bool RunMaskRequest(const std::wstring& masksDir, const MaskRequest& req, IWICImagingFactory* factory,
                    const MaskCancel& cancelled, MaskResult& out) noexcept;

// 8-bit grayscale PNG of the coverage, accepted by the two checks above. Throws std::bad_alloc.
bool EncodeMaskPng(IWICImagingFactory* factory, const DecodedMask& mask, std::vector<uint8_t>& outPng);
// Writes learned_hud_NN.png into a plain masks folder under a number nobody uses yet. Nothing that
// already exists is ever replaced, and on any failure nothing is left behind. Ready: saved as `outLeaf`.
// The last look at `cancelled` and the rename happen under `commitMutex`: whoever cancels while holding it
// knows that the file either exists already or never will.
MaskStatus SaveLearnedMask(const std::wstring& masksDir, const DecodedMask& mask, const MaskCancel& cancelled,
                           MaskLeaf& outLeaf, FileIdentity* outIdentity = nullptr, std::mutex* commitMutex = nullptr) noexcept;

// Fault injection and observation for --selftest (never set in production).
struct MaskTestHooks {
    static std::atomic<uint32_t> failComInit;
    static std::atomic<uint32_t> failDecoder;
    static std::atomic<uint32_t> failStripAlloc;
    static std::atomic<uint32_t> reportFileAsReparse;     // the opened handle claims to be a link
    static std::atomic<uint64_t> bytesRead;               // file content actually read
    static std::atomic<uint32_t> fileOpens;               // image files opened by name
    static std::atomic<void (*)()> beforeFileOpen;        // between listing and opening
    static std::atomic<void (*)()> afterFileRead;         // before the final stability check
    static std::atomic<uint32_t> changeTimeAfterRead;     // the stability check sees another write time
    static std::atomic<HANDLE> workerBarrier;             // the worker waits here before each request
    static std::atomic<uint32_t> failSaveFlush;
    static std::atomic<uint32_t> failSaveDispose;         // the first way of removing a failed file does not work
    static std::atomic<void (*)(const wchar_t* dest)> beforeSaveRename; // never called with the commit mutex held
};

// One request being served, one queued, one completion. All folder, file and codec work for UI
// masks happens on this thread, and it never calls back into the host.
class MaskWorker {
public:
    explicit MaskWorker(std::wstring masksDir);
    ~MaskWorker();
    MaskWorker(const MaskWorker&) = delete;
    MaskWorker& operator=(const MaskWorker&) = delete;

    bool Start();
    bool Submit(const MaskRequest& req); // supersedes queued, running and completed work
    bool TryTake(MaskResult& out);
    void SignalStop();
    HANDLE ThreadHandle() const { return thread_; }

private:
    static DWORD WINAPI ThreadProc(LPVOID param);
    void Run();
    void Post(MaskResult&& result);

    std::wstring dir_;
    HANDLE thread_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE workEvent_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> latestSerial_{0};

    std::mutex mutex_; // protects the four slots below; never held during I/O, COM or waits
    bool hasRequest_ = false;
    MaskRequest request_{};
    bool hasResult_ = false;
    MaskResult result_{};
};

} // namespace wgc_itm

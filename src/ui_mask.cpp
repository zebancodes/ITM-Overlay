#include "ui_mask.h"

#include <new>
#include <objbase.h>

namespace wgc_itm {

std::atomic<uint32_t> MaskTestHooks::failComInit{0};
std::atomic<uint32_t> MaskTestHooks::failDecoder{0};
std::atomic<uint32_t> MaskTestHooks::failStripAlloc{0};
std::atomic<uint32_t> MaskTestHooks::reportFileAsReparse{0};
std::atomic<uint64_t> MaskTestHooks::bytesRead{0};
std::atomic<uint32_t> MaskTestHooks::fileOpens{0};
std::atomic<void (*)()> MaskTestHooks::beforeFileOpen{nullptr};
std::atomic<void (*)()> MaskTestHooks::afterFileRead{nullptr};
std::atomic<uint32_t> MaskTestHooks::changeTimeAfterRead{0};
std::atomic<HANDLE> MaskTestHooks::workerBarrier{nullptr};
std::atomic<uint32_t> MaskTestHooks::failSaveFlush{0};
std::atomic<uint32_t> MaskTestHooks::failSaveDispose{0};
std::atomic<void (*)(const wchar_t*)> MaskTestHooks::beforeSaveRename{nullptr};

namespace {

constexpr wchar_t kMasksLeaf[] = L"masks";
constexpr DWORD kReadChunk = 1024u * 1024u;
constexpr uint32_t kStripRows = 64;

char FoldAscii(char c) noexcept {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

int CompareFolded(const MaskLeaf& a, const MaskLeaf& b) noexcept {
    for (size_t i = 0; i < a.bytes.size(); ++i) {
        const char x = FoldAscii(a.bytes[i]);
        const char y = FoldAscii(b.bytes[i]);
        if (x != y) return (static_cast<unsigned char>(x) < static_cast<unsigned char>(y)) ? -1 : 1;
        if (x == 0) return 0;
    }
    return 0;
}

class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) : h_(h) {}
    ~ScopedHandle() { Reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    void Reset(HANDLE h = INVALID_HANDLE_VALUE) {
        if (Valid()) CloseHandle(h_);
        h_ = h;
    }
    HANDLE Get() const { return h_; }
    bool Valid() const { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

// The resolved path behind an open handle, without a trailing separator (also for a drive root).
std::wstring FinalPath(HANDLE h) {
    std::wstring buf(1024, L'\0');
    for (int attempt = 0; attempt < 2; ++attempt) {
        const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            while (!buf.empty() && buf.back() == L'\\') buf.pop_back();
            return buf;
        }
        buf.assign(static_cast<size_t>(n) + 1, L'\0');
    }
    return {};
}

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
                                b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Holds the masks folder and its parent open for one request. The folder must be a plain
// directory that resolves to exactly "<resolved parent>\masks".
class PinnedMaskFolder {
public:
    MaskStatus Open(std::wstring dir, bool create) {
        while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
        const bool absolute = (dir.size() > 3 && dir[1] == L':' && dir[2] == L'\\') || dir.rfind(L"\\\\", 0) == 0;
        const size_t slash = dir.find_last_of(L'\\');
        if (!absolute || slash == std::wstring::npos || _wcsicmp(dir.c_str() + slash + 1, kMasksLeaf) != 0) {
            return MaskStatus::Folder;
        }
        parent_.Reset(CreateFileW(dir.substr(0, slash + 1).c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        const std::wstring up = parent_.Valid() ? FinalPath(parent_.Get()) : std::wstring{};
        if (up.empty()) return MaskStatus::Folder;
        path_ = up + L"\\" + kMasksLeaf;
        // An existing folder of any kind is accepted or refused by the handle checks below.
        if (create) CreateDirectoryW(path_.c_str(), nullptr);

        dir_.Reset(CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!dir_.Valid() || GetFileType(dir_.Get()) != FILE_TYPE_DISK) return MaskStatus::Folder;
        const MaskStatus plain = CheckPlainDirectory();
        if (plain != MaskStatus::None) return plain;
        const std::wstring self = FinalPath(dir_.Get());
        if (self.empty() || !SamePath(self, path_)) return MaskStatus::Unsafe;
        path_ = self;
        id_ = CaptureFileIdentity(dir_.Get());
        return id_.valid ? MaskStatus::None : MaskStatus::Folder;
    }

    bool Unchanged() const {
        return CheckPlainDirectory() == MaskStatus::None && CaptureFileIdentity(dir_.Get()).Matches(id_);
    }
    HANDLE Get() const { return dir_.Get(); }
    const std::wstring& Path() const { return path_; }
    DWORD Volume() const { return id_.volSerial; }

private:
    MaskStatus CheckPlainDirectory() const {
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(dir_.Get(), FileAttributeTagInfo, &info, sizeof(info)) ||
            !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return MaskStatus::Folder;
        }
        return (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? MaskStatus::Unsafe : MaskStatus::None;
    }

    ScopedHandle parent_;
    ScopedHandle dir_;
    std::wstring path_;
    FileIdentity id_{};
};

struct ListedFile {
    MaskLeaf leaf{};
    uint64_t fileId = 0;
};
struct Listing {
    std::vector<ListedFile> files; // plain files with valid names, sorted, colliding names removed
    std::vector<MaskLeaf> links;   // valid names that are links: refused by name, never opened
};

// Calls fn(name, record) for every entry, files and folders alike. None: complete, or cancelled.
template <class Fn>
MaskStatus VisitFolder(const PinnedMaskFolder& folder, const MaskCancel& cancelled, Fn&& fn) {
    // 8-byte aligned, as the directory records require.
    std::vector<uint64_t> buffer(64u * 1024u / sizeof(uint64_t));
    const auto* base = reinterpret_cast<const uint8_t*>(buffer.data());
    const size_t total = buffer.size() * sizeof(uint64_t);
    constexpr size_t kHead = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    uint32_t entries = 0;
    for (bool first = true;; first = false) {
        if (cancelled && cancelled()) return MaskStatus::None;
        if (!GetFileInformationByHandleEx(folder.Get(), first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
                                          buffer.data(), static_cast<DWORD>(total))) {
            const DWORD err = GetLastError();
            if (err == ERROR_NO_MORE_FILES || (first && err == ERROR_FILE_NOT_FOUND)) break;
            return MaskStatus::Folder;
        }
        for (size_t at = 0;;) {
            if (at + kHead > total) return MaskStatus::Folder;
            const auto* rec = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(base + at);
            if ((rec->FileNameLength % sizeof(wchar_t)) != 0 || rec->FileNameLength > total - at - kHead) {
                return MaskStatus::Folder;
            }
            if (++entries > kMaxMaskDirEntries) return MaskStatus::TooLarge;
            fn(std::wstring_view(rec->FileName, rec->FileNameLength / sizeof(wchar_t)), *rec);
            const size_t next = rec->NextEntryOffset;
            if (next == 0) break;
            if (next < kHead || next > total - at) return MaskStatus::Folder;
            at += next;
        }
    }
    return MaskStatus::None;
}

MaskStatus ListFolder(const PinnedMaskFolder& folder, const MaskCancel& cancelled, Listing& out) {
    const MaskStatus st = VisitFolder(folder, cancelled, [&out](std::wstring_view name, const FILE_ID_BOTH_DIR_INFO& rec) {
        ListedFile f{};
        if (!TryMaskLeaf(name, f.leaf)) return;
        if (rec.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            out.links.push_back(f.leaf);
        } else if (!(rec.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            f.fileId = static_cast<uint64_t>(rec.FileId.QuadPart);
            out.files.push_back(f);
        }
    });
    if (st != MaskStatus::None) return st;
    std::sort(out.files.begin(), out.files.end(), [](const ListedFile& a, const ListedFile& b) {
        return MaskLeafLess(a.leaf, b.leaf);
    });
    return MaskStatus::None;
}

struct FileStamp {
    LARGE_INTEGER size{};
    LARGE_INTEGER lastWrite{};
    LARGE_INTEGER change{};
    bool ok = false;
    bool operator==(const FileStamp& o) const {
        return ok && o.ok && size.QuadPart == o.size.QuadPart && lastWrite.QuadPart == o.lastWrite.QuadPart &&
               change.QuadPart == o.change.QuadPart;
    }
};

FileStamp StampOf(HANDLE h) {
    FileStamp s{};
    FILE_BASIC_INFO basic{};
    s.ok = GetFileSizeEx(h, &s.size) && GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic));
    s.lastWrite = basic.LastWriteTime;
    s.change = basic.ChangeTime;
    return s;
}

MaskStatus CheckOpenFile(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO tag{};
    FILE_STANDARD_INFO standard{};
    if (GetFileType(h) != FILE_TYPE_DISK ||
        !GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag)) ||
        !GetFileInformationByHandleEx(h, FileStandardInfo, &standard, sizeof(standard))) {
        return MaskStatus::ReadFailed;
    }
    if (MaskTestHooks::reportFileAsReparse.load(std::memory_order_acquire) != 0) {
        tag.FileAttributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    }
    if ((tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || standard.Directory ||
        standard.NumberOfLinks != 1) {
        return MaskStatus::Unsafe;
    }
    return standard.DeletePending ? MaskStatus::ReadFailed : MaskStatus::None;
}

// Opens the listed file once and copies it into memory. Nothing else ever sees its path.
MaskStatus ReadListedFile(const PinnedMaskFolder& folder, const ListedFile& entry, const MaskCancel& cancelled,
                          std::vector<uint8_t>& out) {
    if (auto hook = MaskTestHooks::beforeFileOpen.load(std::memory_order_acquire)) hook();
    const std::wstring path = folder.Path() + L"\\" + MaskLeafText(entry.leaf);
    MaskTestHooks::fileOpens.fetch_add(1, std::memory_order_relaxed);
    ScopedHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file.Valid()) {
        return (GetLastError() == ERROR_FILE_NOT_FOUND) ? MaskStatus::Missing : MaskStatus::ReadFailed;
    }
    if (const MaskStatus st = CheckOpenFile(file.Get()); st != MaskStatus::None) return st;
    const FileIdentity id = CaptureFileIdentity(file.Get());
    if (!id.valid || id.volSerial != folder.Volume()) return MaskStatus::Unsafe;
    if (((static_cast<uint64_t>(id.indexHi) << 32) | id.indexLo) != entry.fileId) return MaskStatus::ReadFailed;
    if (FinalPath(file.Get()) != path) return MaskStatus::Unsafe;

    const FileStamp before = StampOf(file.Get());
    if (!before.ok || before.size.QuadPart < 0) return MaskStatus::ReadFailed;
    if (!MaskFileSizeOk(static_cast<uint64_t>(before.size.QuadPart))) {
        return (before.size.QuadPart == 0) ? MaskStatus::InvalidPng : MaskStatus::TooLarge;
    }
    out.resize(static_cast<size_t>(before.size.QuadPart));
    for (size_t at = 0; at < out.size();) {
        if (cancelled && cancelled()) return MaskStatus::None;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(kReadChunk, out.size() - at));
        DWORD got = 0;
        if (!ReadFile(file.Get(), out.data() + at, want, &got, nullptr) || got == 0) return MaskStatus::ReadFailed;
        MaskTestHooks::bytesRead.fetch_add(got, std::memory_order_relaxed);
        at += got;
    }
    if (auto hook = MaskTestHooks::afterFileRead.load(std::memory_order_acquire)) hook();
    FileStamp after = StampOf(file.Get());
    if (MaskTestHooks::changeTimeAfterRead.load(std::memory_order_acquire) != 0) ++after.lastWrite.QuadPart;
    if (!(after == before) || CheckOpenFile(file.Get()) != MaskStatus::None ||
        !CaptureFileIdentity(file.Get()).Matches(id) || !folder.Unchanged()) {
        return MaskStatus::ReadFailed;
    }
    return MaskStatus::None;
}

uint32_t BigEndian32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint32_t PngCrc(const uint8_t* p, size_t n) noexcept {
    static const auto table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------------------------
// Strict check of the compressed image data. The Windows codec returns blank pixels, not an error,
// for some damaged streams with intact chunk checksums, and an inverted blank mask would dim the
// whole screen. So the stream (RFC 1950 and 1951) is decoded once here before the codec sees it.
// Nothing is kept but a 32 KiB window, and decoding stops at the exact size the header promises.
// ---------------------------------------------------------------------------------------------
struct PngHeader {
    uint32_t width = 0, height = 0;
    uint8_t depth = 0, color = 0;
    bool interlaced = false;
};

bool ParsePngHeader(const uint8_t* ihdr, PngHeader& out) noexcept {
    out.width = BigEndian32(ihdr);
    out.height = BigEndian32(ihdr + 4);
    out.depth = ihdr[8];
    out.color = ihdr[9];
    out.interlaced = ihdr[12] == 1;
    const bool sub = out.depth == 1 || out.depth == 2 || out.depth == 4;
    bool depthOk = false;
    switch (out.color) {
    case 0: depthOk = sub || out.depth == 8 || out.depth == 16; break; // gray
    case 3: depthOk = sub || out.depth == 8; break;                    // palette
    case 2:                                                            // RGB
    case 4:                                                            // gray + alpha
    case 6: depthOk = out.depth == 8 || out.depth == 16; break;        // RGBA
    default: break;
    }
    return out.width != 0 && out.height != 0 && depthOk && ihdr[10] == 0 && ihdr[11] == 0 && ihdr[12] <= 1;
}

// Follows the decoded bytes row by row: how many there must be, and a valid filter type before each row.
class ScanlineCheck {
public:
    explicit ScanlineCheck(const PngHeader& h) noexcept {
        const uint32_t samples = h.color == 2 ? 3u : h.color == 4 ? 2u : h.color == 6 ? 4u : 1u;
        auto add = [&](uint32_t w, uint32_t rows) {
            if (w == 0 || rows == 0) return; // an empty pass has no rows, not even filter bytes
            const uint64_t rowBytes = 1 + (static_cast<uint64_t>(w) * samples * h.depth + 7) / 8;
            passes_[passCount_++] = { rowBytes, rows };
            total_ += rowBytes * rows;
        };
        if (!h.interlaced) {
            add(h.width, h.height);
            return;
        }
        static constexpr uint32_t kAdam7[7][4] = { // first column and row, then column and row step
            { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 }
        };
        for (const auto& p : kAdam7) add((h.width + p[2] - 1 - p[0]) / p[2], (h.height + p[3] - 1 - p[1]) / p[3]);
    }
    uint64_t Total() const noexcept { return total_; }
    bool Accept(const uint8_t* p, size_t n) noexcept {
        while (n > 0) {
            if (rowLeft_ == 0) {
                if (rowsLeft_ == 0) {
                    if (pass_ == passCount_) return false;
                    rowsLeft_ = passes_[pass_++].rows;
                }
                if (*p > 4) return false;
                --rowsLeft_;
                rowLeft_ = passes_[pass_ - 1].rowBytes;
            }
            const size_t take = static_cast<size_t>(std::min<uint64_t>(rowLeft_, n));
            rowLeft_ -= take;
            p += take;
            n -= take;
        }
        return true;
    }

private:
    struct Pass { uint64_t rowBytes; uint32_t rows; };
    std::array<Pass, 7> passes_{};
    uint32_t passCount_ = 0, pass_ = 0, rowsLeft_ = 0;
    uint64_t rowLeft_ = 0, total_ = 0;
};

class HuffmanCode {
public:
    static constexpr uint32_t kMaxBits = 15;
    static constexpr uint32_t kFastBits = 10;

    // Codes must use their whole space. The one exception RFC 1951 makes is a code of at most one
    // symbol, one bit long; it does not apply to the code that describes the other two.
    bool Build(const uint8_t* lengths, size_t n, bool mayBeSingle) noexcept {
        count_.fill(0);
        fast_.fill(0);
        for (size_t i = 0; i < n; ++i) ++count_[lengths[i]];
        const size_t used = n - count_[0];
        count_[0] = 0;
        int32_t space = 1;
        for (uint32_t len = 1; len <= kMaxBits; ++len) {
            space = space * 2 - count_[len];
            if (space < 0) return false;
        }
        if (space > 0 && !(mayBeSingle && (used == 0 || (used == 1 && count_[1] == 1)))) return false;

        std::array<uint16_t, kMaxBits + 2> at{};
        for (uint32_t len = 1; len <= kMaxBits; ++len) at[len + 1] = static_cast<uint16_t>(at[len] + count_[len]);
        for (size_t i = 0; i < n; ++i) {
            if (lengths[i] != 0) symbols_[at[lengths[i]]++] = static_cast<uint16_t>(i);
        }
        uint32_t code = 0, index = 0;
        for (uint32_t len = 1; len <= kFastBits; ++len, code <<= 1) {
            for (uint32_t k = 0; k < count_[len]; ++k, ++code, ++index) {
                uint32_t reversed = 0;
                for (uint32_t b = 0; b < len; ++b) reversed |= ((code >> b) & 1u) << (len - 1 - b);
                for (uint32_t slot = reversed; slot < fast_.size(); slot += 1u << len) {
                    fast_[slot] = static_cast<uint16_t>((symbols_[index] << 4) | len);
                }
            }
        }
        return true;
    }

    // The length of the code at the start of `bits`, or 0 if there is none within `have` bits.
    uint32_t Find(uint64_t bits, uint32_t have, uint32_t& symbol) const noexcept {
        if (const uint32_t entry = fast_[bits & (fast_.size() - 1)]; entry != 0) {
            symbol = entry >> 4;
            return (entry & 15u) <= have ? (entry & 15u) : 0;
        }
        uint32_t code = 0, first = 0, index = 0;
        for (uint32_t len = 1; len <= std::min(kMaxBits, have); ++len) {
            code |= static_cast<uint32_t>(bits >> (len - 1)) & 1u;
            if (code < first + count_[len]) {
                symbol = symbols_[index + (code - first)];
                return len;
            }
            index += count_[len];
            first = (first + count_[len]) << 1;
            code <<= 1;
        }
        return 0;
    }

private:
    std::array<uint16_t, size_t{ 1 } << kFastBits> fast_{}; // symbol << 4 | length; 0: longer or unused
    std::array<uint16_t, kMaxBits + 1> count_{};
    std::array<uint16_t, 288> symbols_{};
};

class ImageDataCheck {
public:
    // `png` has passed CheckPngStructure, so every chunk is in bounds and IEND follows the image data.
    ImageDataCheck(const std::vector<uint8_t>& png, const PngHeader& header, const MaskCancel& cancelled) noexcept
        : cancelled_(cancelled), rows_(header) {
        const uint8_t* chunk = png.data() + 8;
        while (!IsImageData(chunk)) chunk += static_cast<size_t>(BigEndian32(chunk)) + 12;
        in_ = inEnd_ = chunk - 4; // where the data of a chunk before this one would have ended
    }

    // Ready: the stream is complete and exact. None: cancelled.
    MaskStatus Run() noexcept {
        const bool ok = Stream();
        return stopped_ ? MaskStatus::None : ok ? MaskStatus::Ready : MaskStatus::InvalidPng;
    }

private:
    static constexpr size_t kWindow = 32768;

    static bool IsImageData(const uint8_t* chunk) noexcept { return std::memcmp(chunk + 4, "IDAT", 4) == 0; }

    bool Stop() noexcept {
        stopped_ = stopped_ || (cancelled_ && cancelled_());
        return stopped_;
    }

    // The image data may be split anywhere, also into empty chunks. It is read in place.
    void Refill() noexcept {
        while (bitCount_ <= 56) {
            while (in_ == inEnd_) {
                const uint8_t* next = inEnd_ + 4; // behind the checksum
                if (!IsImageData(next)) return;
                in_ = next + 8;
                inEnd_ = in_ + BigEndian32(next);
            }
            bits_ |= static_cast<uint64_t>(*in_++) << bitCount_;
            bitCount_ += 8;
        }
    }
    void Skip(uint32_t n) noexcept { bits_ >>= n; bitCount_ -= n; }
    bool Take(uint32_t n, uint32_t& value) noexcept { // n <= 16
        if (bitCount_ < n) Refill();
        if (bitCount_ < n) return false;
        value = static_cast<uint32_t>(bits_ & ((uint64_t{ 1 } << n) - 1));
        Skip(n);
        return true;
    }
    bool TakeSymbol(const HuffmanCode& code, uint32_t& symbol) noexcept {
        if (bitCount_ < HuffmanCode::kMaxBits) Refill();
        const uint32_t used = code.Find(bits_, bitCount_, symbol);
        Skip(used);
        return used != 0;
    }

    bool Flush() noexcept {
        for (size_t i = 0; i < windowAt_;) {
            const size_t end = std::min(windowAt_, i + 5552); // the most that cannot overflow 32 bits
            for (; i < end; ++i) { adlerA_ += window_[i]; adlerB_ += adlerA_; }
            adlerA_ %= 65521u;
            adlerB_ %= 65521u;
        }
        const bool ok = rows_.Accept(window_.data(), windowAt_);
        windowAt_ = 0;
        return ok && !Stop();
    }
    bool Put(uint8_t v) noexcept {
        if (produced_ == rows_.Total()) return false; // more than the image can hold
        ++produced_;
        window_[windowAt_++] = v;
        return windowAt_ < kWindow || Flush();
    }
    bool Copy(uint32_t distance, uint32_t length) noexcept {
        if (distance > produced_ || distance > maxDistance_ || length > rows_.Total() - produced_) return false;
        for (; length > 0; --length) {
            if (!Put(window_[(windowAt_ - distance) & (kWindow - 1)])) return false;
        }
        return true;
    }

    bool StoredBlock() noexcept {
        Skip(bitCount_ % 8);
        uint32_t length = 0, inverse = 0, v = 0;
        if (!Take(16, length) || !Take(16, inverse) || length != (inverse ^ 0xFFFFu)) return false;
        for (; length > 0; --length) {
            if (!Take(8, v) || !Put(static_cast<uint8_t>(v))) return false;
        }
        return true;
    }

    bool UseFixedCodes() noexcept {
        if (fixedReady_) return true;
        std::array<uint8_t, 288> lengths{};
        for (size_t i = 0; i < lengths.size(); ++i) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        std::array<uint8_t, 32> distances{};
        distances.fill(5);
        fixedReady_ = fixedLiterals_.Build(lengths.data(), lengths.size(), false) &&
                      fixedDistances_.Build(distances.data(), distances.size(), false);
        return fixedReady_;
    }

    bool ReadDynamicCodes() noexcept {
        static constexpr uint8_t kOrder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
        uint32_t literals = 0, distances = 0, described = 0;
        if (!Take(5, literals) || !Take(5, distances) || !Take(4, described)) return false;
        literals += 257;
        distances += 1;
        described += 4;
        if (literals > 286 || distances > 30) return false;
        std::array<uint8_t, 286 + 30> lengths{};
        uint32_t v = 0;
        for (uint32_t i = 0; i < described; ++i) {
            if (!Take(3, v)) return false;
            lengths[kOrder[i]] = static_cast<uint8_t>(v);
        }
        if (!literals_.Build(lengths.data(), std::size(kOrder), false)) return false;
        lengths.fill(0);
        for (uint32_t i = 0; i < literals + distances;) {
            uint32_t symbol = 0;
            if (!TakeSymbol(literals_, symbol)) return false;
            if (symbol < 16) {
                lengths[i++] = static_cast<uint8_t>(symbol);
                continue;
            }
            if (symbol == 16 && i == 0) return false; // nothing to repeat
            const uint8_t repeated = symbol == 16 ? lengths[i - 1] : uint8_t{ 0 };
            if (!Take(symbol == 16 ? 2u : symbol == 17 ? 3u : 7u, v)) return false;
            uint32_t times = v + (symbol == 18 ? 11u : 3u);
            if (times > literals + distances - i) return false;
            for (; times > 0; --times) lengths[i++] = repeated;
        }
        return lengths[256] != 0 && // the block could never end
               literals_.Build(lengths.data(), literals, true) &&
               distances_.Build(lengths.data() + literals, distances, true);
    }

    bool CompressedBlock(const HuffmanCode& literals, const HuffmanCode& distances) noexcept {
        static constexpr uint16_t kLengthBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                                      67, 83, 99, 115, 131, 163, 195, 227, 258 };
        static constexpr uint8_t kLengthBits[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                                     4, 4, 4, 4, 5, 5, 5, 5, 0 };
        static constexpr uint16_t kDistanceBase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                                        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
        static constexpr uint8_t kDistanceBits[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
                                                       9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
        for (;;) {
            uint32_t symbol = 0, extra = 0;
            if (!TakeSymbol(literals, symbol)) return false;
            if (symbol < 256) {
                if (!Put(static_cast<uint8_t>(symbol))) return false;
                continue;
            }
            if (symbol == 256) return true;
            symbol -= 257;
            if (symbol >= std::size(kLengthBase) || !Take(kLengthBits[symbol], extra)) return false;
            const uint32_t length = kLengthBase[symbol] + extra;
            if (!TakeSymbol(distances, symbol) || symbol >= std::size(kDistanceBase) ||
                !Take(kDistanceBits[symbol], extra) || !Copy(kDistanceBase[symbol] + extra, length)) return false;
        }
    }

    bool Stream() noexcept {
        uint32_t method = 0, flags = 0;
        if (!Take(8, method) || !Take(8, flags) || (method & 15u) != 8 || (method >> 4) > 7 ||
            ((method << 8) | flags) % 31 != 0 || (flags & 0x20u) != 0) return false; // PNG allows no preset dictionary
        maxDistance_ = 256u << (method >> 4);
        uint32_t last = 0;
        for (uint32_t blocks = 0; last == 0; ++blocks) {
            uint32_t type = 0;
            if (blocks % 64 == 0 && Stop()) return false; // blocks may be empty, so output alone is no measure
            if (!Take(1, last) || !Take(2, type)) return false;
            switch (type) {
            case 0: if (!StoredBlock()) return false; break;
            case 1: if (!UseFixedCodes() || !CompressedBlock(fixedLiterals_, fixedDistances_)) return false; break;
            case 2: if (!ReadDynamicCodes() || !CompressedBlock(literals_, distances_)) return false; break;
            default: return false;
            }
        }
        if (!Flush() || produced_ != rows_.Total()) return false;
        Skip(bitCount_ % 8);
        uint32_t stored = 0, v = 0;
        for (int i = 0; i < 4; ++i) {
            if (!Take(8, v)) return false;
            stored = (stored << 8) | v;
        }
        Refill();
        return stored == ((adlerB_ << 16) | adlerA_) && bitCount_ == 0; // and nothing may follow
    }

    const MaskCancel& cancelled_;
    ScanlineCheck rows_;
    const uint8_t* in_ = nullptr;
    const uint8_t* inEnd_ = nullptr;
    uint64_t bits_ = 0;
    uint32_t bitCount_ = 0;
    uint32_t maxDistance_ = 0;
    uint64_t produced_ = 0;
    uint32_t adlerA_ = 1, adlerB_ = 0;
    size_t windowAt_ = 0;
    bool stopped_ = false;
    bool fixedReady_ = false;
    HuffmanCode fixedLiterals_, fixedDistances_, literals_, distances_;
    std::array<uint8_t, kWindow> window_{};
};

MaskStatus StatusOf(HRESULT hr) {
    return (hr == E_OUTOFMEMORY || hr == WINCODEC_ERR_OUTOFMEMORY) ? MaskStatus::NoMemory : MaskStatus::InvalidPng;
}

bool SameCatalogFile(const ListedFile& a, const ListedFile& b) {
    return MaskLeafSameFile(a.leaf, b.leaf);
}

constexpr std::wstring_view kLearnedStem = L"learned_hud_";
constexpr uint32_t kMaxLearnedNumber = 9999;

std::wstring LearnedName(uint32_t number) {
    wchar_t name[32]{};
    std::swprintf(name, std::size(name), L"%ls%02u.png", kLearnedStem.data(), number);
    return name;
}

// The number in a learned mask's name, in any letter case and with any zeros in front; 0: another name.
uint32_t LearnedNumberOf(std::wstring_view name) {
    if (name.size() < kLearnedStem.size() + 5) return 0;
    const std::wstring_view digits = name.substr(kLearnedStem.size(), name.size() - kLearnedStem.size() - 4);
    auto same = [](std::wstring_view a, std::wstring_view b) {
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
    };
    if (!same(name.substr(0, kLearnedStem.size()), kLearnedStem) || !same(name.substr(name.size() - 4), L".png")) return 0;
    uint32_t v = 0;
    for (const wchar_t c : digits) {
        if (c < L'0' || c > L'9' || v > kMaxLearnedNumber) return 0;
        v = v * 10 + static_cast<uint32_t>(c - L'0');
    }
    return v <= kMaxLearnedNumber ? v : 0;
}

// A file of our own, open from creation to its final name. It is removed unless Keep() is called.
class NewMaskFile {
public:
    ~NewMaskFile() {
        if (handle_ == INVALID_HANDLE_VALUE) return;
        FILE_DISPOSITION_INFO gone{};
        gone.DeleteFile = TRUE;
        const bool marked = keep_ || (MaskTestHooks::failSaveDispose.exchange(0, std::memory_order_acq_rel) == 0 &&
                                      SetFileInformationByHandle(handle_, FileDispositionInfo, &gone, sizeof(gone)));
        CloseHandle(handle_);
        if (marked) return;
        // By name only if it is still the very file created here.
        const HANDLE again = CreateFileW(path_.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (again == INVALID_HANDLE_VALUE) return;
        if (CaptureFileIdentity(again).Matches(id_)) SetFileInformationByHandle(again, FileDispositionInfo, &gone, sizeof(gone));
        CloseHandle(again);
    }
    NewMaskFile() = default;
    NewMaskFile(const NewMaskFile&) = delete;
    NewMaskFile& operator=(const NewMaskFile&) = delete;

    bool Create(const PinnedMaskFolder& folder) {
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return false;
        wchar_t name[64]{};
        std::swprintf(name, std::size(name), L".tmp_mask_%08lx%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x.png", guid.Data1, guid.Data2,
                      guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6],
                      guid.Data4[7]);
        path_ = folder.Path() + L"\\" + name;
        handle_ = CreateFileW(path_.c_str(), GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        id_ = CaptureFileIdentity(handle_);
        return id_.valid && id_.volSerial == folder.Volume() && SamePath(FinalPath(handle_), path_);
    }
    bool Write(const std::vector<uint8_t>& data, const MaskCancel& cancelled) {
        for (size_t at = 0; at < data.size();) {
            if (cancelled && cancelled()) return false;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(kReadChunk, data.size() - at));
            DWORD wrote = 0;
            if (!WriteFile(handle_, data.data() + at, want, &wrote, nullptr) || wrote != want) return false;
            at += wrote;
        }
        return MaskTestHooks::failSaveFlush.exchange(0, std::memory_order_acq_rel) == 0 && FlushFileBuffers(handle_);
    }
    // ERROR_SUCCESS, or why the file still has its temporary name.
    DWORD RenameTo(const std::wstring& dest) {
        std::vector<uint64_t> buffer((sizeof(FILE_RENAME_INFO) + dest.size() * sizeof(wchar_t)) / sizeof(uint64_t) + 1, 0);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->ReplaceIfExists = FALSE;
        info->FileNameLength = static_cast<DWORD>(dest.size() * sizeof(wchar_t));
        std::memcpy(info->FileName, dest.data(), info->FileNameLength);
        if (!SetFileInformationByHandle(handle_, FileRenameInfo, info, static_cast<DWORD>(buffer.size() * sizeof(uint64_t)))) {
            return GetLastError();
        }
        path_ = dest;
        return ERROR_SUCCESS;
    }
    HANDLE Get() const { return handle_; }
    const FileIdentity& Identity() const { return id_; }
    void Keep() { keep_ = true; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::wstring path_;
    FileIdentity id_{};
    bool keep_ = false;
};

} // namespace

// Same characters as a preset name. Written without allocations because Settings::IsValid() uses it.
bool TryMaskLeaf(std::wstring_view input, MaskLeaf& out) noexcept {
    out = {};
    if (input.size() < 5 || input.size() > 52) return false;
    const size_t stem = input.size() - 4;
    MaskLeaf leaf{};
    char upper[48]{};
    for (size_t i = 0; i < input.size(); ++i) {
        const wchar_t ch = input[i];
        const bool letter = (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
        const bool inStem = letter || (ch >= L'0' && ch <= L'9') || ch == L' ' || ch == L'_' || ch == L'-';
        if (i < stem ? !inStem : (i == stem ? ch != L'.' : !letter)) return false;
        leaf.bytes[i] = static_cast<char>(ch);
        if (i < stem) upper[i] = FoldAscii(leaf.bytes[i]);
    }
    const std::string_view ext(leaf.bytes.data() + stem + 1, 3);
    if (FoldAscii(ext[0]) != 'P' || FoldAscii(ext[1]) != 'N' || FoldAscii(ext[2]) != 'G') return false;
    if (upper[0] == ' ' || upper[stem - 1] == ' ') return false;
    const std::string_view name(upper, stem);
    for (const std::string_view reserved : { "CON", "PRN", "AUX", "NUL" }) {
        if (name == reserved) return false;
    }
    if (stem == 4 && (name.substr(0, 3) == "COM" || name.substr(0, 3) == "LPT") && name[3] >= '0' && name[3] <= '9') {
        return false;
    }
    out = leaf;
    return true;
}

bool ValidStoredLeaf(const MaskLeaf& leaf) noexcept {
    const size_t n = leaf.view().size();
    if (n >= leaf.bytes.size()) return false; // no terminator
    for (size_t i = n; i < leaf.bytes.size(); ++i) {
        if (leaf.bytes[i] != 0) return false;
    }
    if (n == 0) return true;
    wchar_t wide[53]{};
    for (size_t i = 0; i < n; ++i) wide[i] = static_cast<wchar_t>(static_cast<unsigned char>(leaf.bytes[i]));
    MaskLeaf check{};
    return TryMaskLeaf({ wide, n }, check) && check == leaf;
}

bool MaskLeafLess(const MaskLeaf& a, const MaskLeaf& b) noexcept {
    const int folded = CompareFolded(a, b);
    return folded != 0 ? folded < 0 : a.view() < b.view();
}

bool MaskLeafSameFile(const MaskLeaf& a, const MaskLeaf& b) noexcept {
    return CompareFolded(a, b) == 0;
}

std::wstring MaskLeafText(const MaskLeaf& leaf) {
    const std::string_view v = leaf.view();
    return std::wstring(v.begin(), v.end()); // ASCII only
}

MaskStatus CheckPngStructure(const std::vector<uint8_t>& png, uint32_t& outW, uint32_t& outH) noexcept {
    outW = outH = 0;
    static constexpr uint8_t kSignature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    if (png.size() < sizeof(kSignature) || std::memcmp(png.data(), kSignature, sizeof(kSignature)) != 0) {
        return MaskStatus::InvalidPng;
    }
    PngHeader header{};
    bool sawPalette = false, sawData = false, dataEnded = false;
    for (size_t at = sizeof(kSignature); at < png.size();) {
        const size_t left = png.size() - at;
        if (left < 12) return MaskStatus::InvalidPng;
        const uint8_t* chunk = png.data() + at;
        const uint32_t length = BigEndian32(chunk);
        if (length > 0x7FFFFFFFu || length > left - 12) return MaskStatus::InvalidPng;
        const std::string_view type(reinterpret_cast<const char*>(chunk + 4), 4);
        const bool critical = (chunk[4] & 0x20u) == 0;
        if (critical && PngCrc(chunk + 4, static_cast<size_t>(length) + 4) != BigEndian32(chunk + 8 + length)) {
            return MaskStatus::InvalidPng;
        }
        if (at == sizeof(kSignature)) {
            if (type != "IHDR" || length != 13 || !ParsePngHeader(chunk + 8, header)) return MaskStatus::InvalidPng;
            outW = header.width;
            outH = header.height;
            if (!MaskDimensionsOk(outW, outH)) return MaskStatus::TooLarge;
        } else if (type == "IHDR" || type == "acTL" || type == "fcTL" || type == "fdAT") {
            return MaskStatus::InvalidPng;
        } else if (type == "PLTE" && header.color == 3) { // elsewhere it is only a hint
            if (sawPalette || sawData || length == 0 || length % 3 != 0 || length / 3 > (1u << header.depth)) {
                return MaskStatus::InvalidPng;
            }
            sawPalette = true;
        } else if (type == "IDAT") {
            if (dataEnded || (header.color == 3 && !sawPalette)) return MaskStatus::InvalidPng;
            sawData = true;
        } else if (type == "IEND") {
            return (length == 0 && sawData && left == 12) ? MaskStatus::None : MaskStatus::InvalidPng;
        }
        dataEnded = sawData && type != "IDAT"; // the image data is one unbroken run of chunks
        at += static_cast<size_t>(length) + 12;
    }
    return MaskStatus::InvalidPng;
}

MaskStatus CheckPngImageData(const std::vector<uint8_t>& png, const MaskCancel& cancelled) noexcept {
    PngHeader header{};
    if (png.size() < 33 || !ParsePngHeader(png.data() + 16, header)) return MaskStatus::InvalidPng;
    ImageDataCheck check(png, header, cancelled);
    return check.Run();
}

MaskStatus ConvertMaskSource(IWICImagingFactory* factory, IWICBitmapSource* source,
                             const MaskCancel& cancelled, MaskPixels& out) {
    out.reset();
    UINT w = 0, h = 0;
    if (!factory || !source) return MaskStatus::WorkerFailed;
    HRESULT hr = source->GetSize(&w, &h);
    if (FAILED(hr)) return StatusOf(hr);
    if (!MaskDimensionsOk(w, h)) return MaskStatus::TooLarge;
    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(conv.GetAddressOf());
    // Straight alpha: a premultiplied source is divided back out here, so opacity is applied once.
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(source, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    }
    if (FAILED(hr)) return StatusOf(hr);

    if (MaskTestHooks::failStripAlloc.exchange(0, std::memory_order_acq_rel) != 0) throw std::bad_alloc();
    auto mask = std::make_shared<DecodedMask>();
    mask->width = w;
    mask->height = h;
    mask->r8.resize(static_cast<size_t>(w) * h);
    const UINT stride = 4u * w;
    std::vector<uint8_t> strip(static_cast<size_t>(stride) * std::min<UINT>(h, kStripRows));
    for (UINT y = 0; y < h; y += kStripRows) {
        if (cancelled && cancelled()) return MaskStatus::None;
        const UINT rows = std::min<UINT>(kStripRows, h - y);
        const WICRect rc{ 0, static_cast<INT>(y), static_cast<INT>(w), static_cast<INT>(rows) };
        hr = conv->CopyPixels(&rc, stride, stride * rows, strip.data());
        if (FAILED(hr)) return StatusOf(hr);
        uint8_t* dst = mask->r8.data() + static_cast<size_t>(y) * w;
        const uint8_t* src = strip.data();
        for (size_t i = 0, n = static_cast<size_t>(w) * rows; i < n; ++i, src += 4) {
            dst[i] = MaskCoverage(src[0], src[1], src[2], src[3]);
        }
    }
    out = std::move(mask);
    return MaskStatus::Ready;
}

MaskStatus DecodeMaskPng(IWICImagingFactory* factory, const std::vector<uint8_t>& png,
                         const MaskCancel& cancelled, MaskPixels& out) {
    out.reset();
    if (!factory) return MaskStatus::WorkerFailed;
    uint32_t headerW = 0, headerH = 0;
    if (const MaskStatus st = CheckPngStructure(png, headerW, headerH); st != MaskStatus::None) return st;
    if (const MaskStatus st = CheckPngImageData(png, cancelled); st != MaskStatus::Ready) return st;

    // Declared before the decoder and frame, so the stream outlives everything reading from it.
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = factory->CreateStream(stream.GetAddressOf());
    if (SUCCEEDED(hr)) {
        // WIC takes a non-const pointer but only reads from it.
        hr = stream->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size()));
    }
    if (SUCCEEDED(hr)) {
        hr = MaskTestHooks::failDecoder.exchange(0, std::memory_order_acq_rel) != 0
            ? E_OUTOFMEMORY
            : CoCreateInstance(CLSID_WICPngDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(decoder.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) hr = decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand);
    GUID container{};
    UINT frames = 0, w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = decoder->GetContainerFormat(&container);
    if (SUCCEEDED(hr)) hr = decoder->GetFrameCount(&frames);
    if (FAILED(hr)) return StatusOf(hr);
    if (container != GUID_ContainerFormatPng || frames != 1) return MaskStatus::InvalidPng;
    hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (SUCCEEDED(hr)) hr = frame->GetSize(&w, &h);
    if (FAILED(hr)) return StatusOf(hr);
    if (w != headerW || h != headerH) return MaskStatus::InvalidPng;
    return ConvertMaskSource(factory, frame.Get(), cancelled, out);
}

bool EncodeMaskPng(IWICImagingFactory* factory, const DecodedMask& mask, std::vector<uint8_t>& outPng) {
    outPng.clear();
    if (!factory || !MaskDimensionsOk(mask.width, mask.height) ||
        mask.r8.size() != static_cast<size_t>(mask.width) * mask.height) return false;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf());
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(mask.width, mask.height);
    WICPixelFormatGUID format = GUID_WICPixelFormat8bppGray;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (FAILED(hr) || !IsEqualGUID(format, GUID_WICPixelFormat8bppGray)) return false; // never another layout
    for (UINT y = 0; y < mask.height && SUCCEEDED(hr); y += kStripRows) {
        const UINT rows = std::min<UINT>(kStripRows, mask.height - y);
        // WIC takes a non-const pointer but only reads from it.
        hr = frame->WritePixels(rows, mask.width, mask.width * rows,
                                const_cast<BYTE*>(mask.r8.data() + static_cast<size_t>(y) * mask.width));
    }
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    STATSTG stat{};
    if (SUCCEEDED(hr)) hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr) || !MaskFileSizeOk(stat.cbSize.QuadPart)) return false;
    outPng.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG got = 0;
    hr = stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    if (SUCCEEDED(hr)) hr = stream->Read(outPng.data(), static_cast<ULONG>(outPng.size()), &got);
    return SUCCEEDED(hr) && got == outPng.size();
}

MaskStatus SaveLearnedMask(const std::wstring& masksDir, const DecodedMask& mask, const MaskCancel& cancelled,
                           MaskLeaf& outLeaf, FileIdentity* outIdentity, std::mutex* commitMutex) noexcept {
    outLeaf = {};
    if (outIdentity) *outIdentity = {};
    struct ComScope {
        HRESULT hr;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
        ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com;
    try {
        // Everything that can go wrong with the picture is found before the folder is touched.
        std::vector<uint8_t> png;
        {
            ComPtr<IWICImagingFactory> factory;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) ||
                !EncodeMaskPng(factory.Get(), mask, png)) return MaskStatus::WorkerFailed;
        }
        uint32_t w = 0, h = 0;
        if (CheckPngStructure(png, w, h) != MaskStatus::None || w != mask.width || h != mask.height) return MaskStatus::InvalidPng;
        if (const MaskStatus st = CheckPngImageData(png, cancelled); st != MaskStatus::Ready) return st;

        PinnedMaskFolder folder;
        if (const MaskStatus st = folder.Open(masksDir, true); st != MaskStatus::None) return st;
        uint32_t last = 0;
        const MaskStatus listed = VisitFolder(folder, cancelled, [&last](std::wstring_view name, const FILE_ID_BOTH_DIR_INFO&) {
            last = std::max(last, LearnedNumberOf(name));
        });
        if (listed != MaskStatus::None) return listed;
        if (cancelled && cancelled()) return MaskStatus::None;

        NewMaskFile file;
        if (!file.Create(folder) || !file.Write(png, cancelled)) {
            return (cancelled && cancelled()) ? MaskStatus::None : MaskStatus::ReadFailed;
        }
        // Always past the highest number currently in the folder, so existing files are never replaced.
        for (uint32_t number = last + 1; number <= kMaxLearnedNumber && number <= last + 100; ++number) {
            const std::wstring name = LearnedName(number);
            const std::wstring dest = folder.Path() + L"\\" + name;
            MaskLeaf leaf{};
            if (!TryMaskLeaf(name, leaf)) return MaskStatus::WorkerFailed;
            if (auto hook = MaskTestHooks::beforeSaveRename.load(std::memory_order_acquire)) hook(dest.c_str());
            std::unique_lock<std::mutex> commit;
            if (commitMutex) commit = std::unique_lock<std::mutex>(*commitMutex);
            if (cancelled && cancelled()) return MaskStatus::None;
            const DWORD err = file.RenameTo(dest);
            if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) continue; // someone was faster: next number
            if (err != ERROR_SUCCESS) return MaskStatus::ReadFailed;
            if (!folder.Unchanged() || CheckOpenFile(file.Get()) != MaskStatus::None || !SamePath(FinalPath(file.Get()), dest)) {
                return MaskStatus::Unsafe;
            }
            file.Keep();
            outLeaf = leaf;
            if (outIdentity) *outIdentity = file.Identity();
            return MaskStatus::Ready;
        }
        return MaskStatus::TooLarge;
    } catch (const std::bad_alloc&) {
        return MaskStatus::NoMemory;
    } catch (...) {
        return MaskStatus::WorkerFailed;
    }
}

bool RunMaskRequest(const std::wstring& masksDir, const MaskRequest& req, IWICImagingFactory* factory,
                    const MaskCancel& cancelled, MaskResult& out) noexcept {
    out = {};
    out.serial = req.serial;
    out.leaf = req.leaf;
    auto stopped = [&]() { return cancelled && cancelled(); };
    try {
        PinnedMaskFolder folder;
        out.status = folder.Open(masksDir, req.createFolder);
        if (out.status != MaskStatus::None) return !stopped();
        Listing listing;
        out.status = ListFolder(folder, cancelled, listing);
        if (stopped()) return false;
        if (out.status != MaskStatus::None) return true;

        // Names that differ only by case cannot be told apart in a preset, so none of them is offered.
        std::vector<ListedFile> unique;
        bool ambiguous = false;
        for (size_t i = 0; i < listing.files.size();) {
            size_t j = i + 1;
            while (j < listing.files.size() && SameCatalogFile(listing.files[i], listing.files[j])) ++j;
            if (j == i + 1) unique.push_back(listing.files[i]);
            else ambiguous = ambiguous || (!req.leaf.empty() && MaskLeafSameFile(listing.files[i].leaf, req.leaf));
            i = j;
        }
        auto catalog = std::make_shared<MaskCatalog>();
        catalog->truncated = unique.size() > kMaxMaskCatalog;
        for (size_t i = 0; i < std::min(unique.size(), kMaxMaskCatalog); ++i) catalog->leaves.push_back(unique[i].leaf);
        out.catalog = std::move(catalog);
        if (req.leaf.empty()) return true;

        const bool linked = std::any_of(listing.links.begin(), listing.links.end(), [&](const MaskLeaf& l) {
            return MaskLeafSameFile(l, req.leaf);
        });
        if (linked || ambiguous) {
            out.status = MaskStatus::Unsafe;
            return true;
        }
        const auto entry = std::find_if(unique.begin(), unique.end(), [&](const ListedFile& f) {
            return MaskLeafSameFile(f.leaf, req.leaf);
        });
        if (entry == unique.end()) {
            out.status = MaskStatus::Missing;
            return true;
        }
        std::vector<uint8_t> png;
        out.status = ReadListedFile(folder, *entry, cancelled, png);
        if (stopped()) return false;
        if (out.status == MaskStatus::None) out.status = DecodeMaskPng(factory, png, cancelled, out.pixels);
        if (stopped()) return false;
        if (out.status != MaskStatus::Ready) out.pixels.reset();
        return true;
    } catch (const std::bad_alloc&) {
        out.status = MaskStatus::NoMemory;
    } catch (...) {
        out.status = MaskStatus::WorkerFailed;
    }
    out.pixels.reset();
    return !stopped();
}

MaskWorker::MaskWorker(std::wstring masksDir) : dir_(std::move(masksDir)) {
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    workEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

MaskWorker::~MaskWorker() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
    SafeCloseHandle(stopEvent_);
    SafeCloseHandle(workEvent_);
}

bool MaskWorker::Start() {
    if (thread_) return true;
    if (!stopEvent_ || !workEvent_ || dir_.empty()) return false;
    thread_ = CreateThread(nullptr, 0, &MaskWorker::ThreadProc, this, 0, nullptr);
    return thread_ != nullptr;
}

bool MaskWorker::Submit(const MaskRequest& req) {
    if (!thread_ || stop_.load(std::memory_order_acquire) || WaitForSingleObject(thread_, 0) == WAIT_OBJECT_0) {
        return false;
    }
    MaskResult displaced; // released after the lock
    {
        std::lock_guard<std::mutex> lock(mutex_);
        latestSerial_.store(req.serial, std::memory_order_release);
        request_ = req;
        hasRequest_ = true;
        if (hasResult_) displaced = std::move(result_);
        result_ = {};
        hasResult_ = false;
    }
    return SetEvent(workEvent_) != FALSE;
}

bool MaskWorker::TryTake(MaskResult& out) {
    MaskResult taken;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!hasResult_) return false;
        taken = std::move(result_);
        result_ = {};
        hasResult_ = false;
    }
    out = std::move(taken);
    return true;
}

void MaskWorker::SignalStop() {
    stop_.store(true, std::memory_order_release);
    latestSerial_.store(0, std::memory_order_release); // request serials start at 1
    if (stopEvent_) SetEvent(stopEvent_);
    if (thread_) CancelSynchronousIo(thread_); // best effort: a slow disk must not hold up closing
}

void MaskWorker::Post(MaskResult&& result) {
    MaskResult displaced;
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_.load(std::memory_order_acquire) || latestSerial_.load(std::memory_order_acquire) != result.serial) return;
    if (hasResult_) displaced = std::move(result_);
    result_ = std::move(result);
    hasResult_ = true;
}

DWORD WINAPI MaskWorker::ThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    static_cast<MaskWorker*>(param)->Run();
    return 0;
}

void MaskWorker::Run() {
    struct ComScope {
        HRESULT hr;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
        ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com;
    ComPtr<IWICImagingFactory> factory; // released before COM is
    const HANDLE waits[2] = { stopEvent_, workEvent_ };
    while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        MaskRequest req{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!hasRequest_) continue;
            req = request_;
            hasRequest_ = false;
        }
        if (HANDLE barrier = MaskTestHooks::workerBarrier.load(std::memory_order_acquire)) {
            const HANDLE hold[2] = { stopEvent_, barrier };
            WaitForMultipleObjects(2, hold, FALSE, INFINITE);
        }
        auto cancelled = [this, serial = req.serial]() {
            return stop_.load(std::memory_order_acquire) || latestSerial_.load(std::memory_order_acquire) != serial;
        };
        const bool comOk = SUCCEEDED(com.hr) && MaskTestHooks::failComInit.exchange(0, std::memory_order_acq_rel) == 0;
        if (comOk && !factory) {
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()));
        }
        MaskResult result;
        if (RunMaskRequest(dir_, req, comOk ? factory.Get() : nullptr, cancelled, result)) Post(std::move(result));
    }
}

} // namespace wgc_itm

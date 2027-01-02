#include "hud_learner.h"

#include <DirectXPackedVector.h>
#include <emmintrin.h>
#include <new>
#include <numeric>

namespace wgc_itm {

namespace {

using Plane = std::vector<uint8_t>;

constexpr int kChangedCodes = 5;            // a cell changed by more than 2%
constexpr size_t kMinChangedPercent = 10;   // of all cells
constexpr float kActiveAgreement = 0.70f;   // gradient correlation of a tile below which it changed; a still one is near 1
constexpr size_t kMinDetailPercent = 20;    // tiles with something to measure
constexpr float kDetailEnergy = 16.0f;      // mean squared Sobel response: well above 8-bit rounding
// Changed tiles have to be all over the picture. A moving window or a few busy icons are not a camera.
constexpr size_t kMinActivePercent = 18;
constexpr uint32_t kMinActiveSpanX = 54, kMinActiveSpanY = 40; // percent of the picture
constexpr uint32_t kActiveBox = 56;         // percent of the columns and of the rows...
constexpr size_t kMinOutsideBox = 7;        // ...and this percent of all tiles changed outside any such box

constexpr int kPatch = 8, kPatchCells = kPatch * kPatch;
constexpr int kMaxAnchorsX = 18, kMaxAnchorsY = 11;
constexpr int kMaxReachX = 80, kMaxReachY = 52;
constexpr int32_t kMinPatchSpread = 16384;  // 64 * sum of squares - square of the sum: two code values of deviation
constexpr float kStillScore = 0.88f;
constexpr float kMinScore = 0.76f;
constexpr float kMinGain = 0.10f;           // over having stayed in place
constexpr float kMinLead = 0.035f;          // over the best other place: repeated scenery does not vote
constexpr float kSameDirection = 0.707f;    // within 45 degrees
constexpr int kSlowFrames = 4;              // how far back the slow thumbnail may reach
constexpr int kSlowReach = 6;
constexpr int kMostlyStill = 60;            // percent of the usable patches
// The same for windows too small for all this.
constexpr int kSmallPatch = 4;
constexpr int32_t kSmallSpread = 16 * 16 * 4; // two code values of deviation again
constexpr float kSmallScore = 0.82f, kSmallGain = 0.12f, kSmallLead = 0.05f;
constexpr int kSmallVotes = 24;             // patches, overlapping, with exactly the same movement...
constexpr int kSmallShare = 65;             // ...percent of all votes...
constexpr int kSmallSupport = 45;           // ...and percent of the patches that could have moved like that
constexpr float kSobelUnit = 4.0f * 255.0f; // a full black to white step

constexpr float kSeedStrength = 0.02f;      // mean signed gradient, 1 = black to white
constexpr float kSeedCoherence = 0.75f;
constexpr float kSeedNoise = 0.004f;
constexpr float kSeedPresence = 0.5f;       // mean over RMS: a cheap first look at how often an edge was there
constexpr float kHeldShare = 0.65f;         // of the pictures in which it really has to be there...
constexpr float kHeldStrength = 0.30f;      // ...with this much of its own average strength...
constexpr float kHeldLeast = 0.01f;         // ...and never less than this. Faint glass is not far above it
constexpr uint8_t kStrokeContrast = 64;     // fine strokes that never lose their contrast
constexpr float kMaxFillShare = 0.35f;      // larger outlines are not filled: they frame the whole picture

uint32_t ScaledTo540(float value, uint32_t h, uint32_t least) {
    return std::max(least, static_cast<uint32_t>(std::lround(value * static_cast<float>(h) / 540.0f)));
}

// Sobel with clamped borders, in units of 1/4 code value.
void Sobel(const Plane& src, uint32_t w, uint32_t h, std::vector<int16_t>& gx, std::vector<int16_t>& gy) {
    gx.resize(src.size());
    gy.resize(src.size());
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* a = src.data() + static_cast<size_t>(y ? y - 1 : 0) * w;
        const uint8_t* b = src.data() + static_cast<size_t>(y) * w;
        const uint8_t* c = src.data() + static_cast<size_t>(y + 1 < h ? y + 1 : y) * w;
        int16_t* ox = gx.data() + static_cast<size_t>(y) * w;
        int16_t* oy = gy.data() + static_cast<size_t>(y) * w;
        auto at = [&](uint32_t x, uint32_t l, uint32_t r) {
            ox[x] = static_cast<int16_t>((a[r] - a[l]) + 2 * (b[r] - b[l]) + (c[r] - c[l]));
            oy[x] = static_cast<int16_t>((c[l] - a[l]) + 2 * (c[x] - a[x]) + (c[r] - a[r]));
        };
        at(0, 0, w > 1 ? 1 : 0);
        for (uint32_t x = 1; x + 1 < w; ++x) {
            ox[x] = static_cast<int16_t>((a[x + 1] - a[x - 1]) + 2 * (b[x + 1] - b[x - 1]) + (c[x + 1] - c[x - 1]));
            oy[x] = static_cast<int16_t>((c[x - 1] - a[x - 1]) + 2 * (c[x] - a[x]) + (c[x + 1] - a[x + 1]));
        }
        if (w > 1) at(w - 1, w - 2, w - 1);
    }
}

template <class Fn> // fn(first, last) for every run of non-zero cells
void ForRuns(const uint8_t* row, uint32_t w, Fn&& fn) {
    for (uint32_t x = 0; x < w;) {
        if (!row[x]) {
            ++x;
            continue;
        }
        const uint32_t from = x;
        while (x < w && row[x]) ++x;
        fn(from, x - 1);
    }
}

Plane DilateDisc(const Plane& src, uint32_t w, uint32_t h, uint32_t radius) {
    Plane out(src.size(), 0);
    const int r = static_cast<int>(radius);
    std::vector<int> half(static_cast<size_t>(2 * r + 1));
    for (int dy = -r; dy <= r; ++dy) half[static_cast<size_t>(dy + r)] = static_cast<int>(std::sqrt(static_cast<float>(r * r - dy * dy) + 0.5f));
    for (uint32_t y = 0; y < h; ++y) {
        ForRuns(src.data() + static_cast<size_t>(y) * w, w, [&](uint32_t a, uint32_t b) {
            for (int dy = -r; dy <= r; ++dy) {
                const int ty = static_cast<int>(y) + dy;
                if (ty < 0 || ty >= static_cast<int>(h)) continue;
                const int k = half[static_cast<size_t>(dy + r)];
                const int x0 = std::max(0, static_cast<int>(a) - k), x1 = std::min(static_cast<int>(w) - 1, static_cast<int>(b) + k);
                std::memset(out.data() + static_cast<size_t>(ty) * w + x0, 1, static_cast<size_t>(x1 - x0 + 1));
            }
        });
    }
    return out;
}

// Joins strokes closer than about two radii. The picture's border counts as filled, so nothing erodes there.
Plane CloseDisc(const Plane& src, uint32_t w, uint32_t h, uint32_t radius) {
    Plane grown = DilateDisc(src, w, h, radius);
    for (uint8_t& v : grown) v = !v;
    Plane holes = DilateDisc(grown, w, h, radius);
    for (uint8_t& v : holes) v = !v;
    return holes;
}

// Square grow, for the small radii of the final edge.
Plane GrowSquare(const Plane& src, uint32_t w, uint32_t h, uint32_t radius) {
    Plane out(src.size(), 0);
    for (uint32_t y = 0; y < h; ++y) {
        ForRuns(src.data() + static_cast<size_t>(y) * w, w, [&](uint32_t a, uint32_t b) {
            const uint32_t x0 = a > radius ? a - radius : 0, x1 = std::min(w - 1, b + radius);
            const uint32_t y0 = y > radius ? y - radius : 0, y1 = std::min(h - 1, y + radius);
            for (uint32_t ty = y0; ty <= y1; ++ty) std::memset(out.data() + static_cast<size_t>(ty) * w + x0, 255, x1 - x0 + 1);
        });
    }
    return out;
}

struct Component {
    uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0; // inclusive
    std::vector<uint32_t> cells;
};

std::vector<Component> Components(const Plane& mask, uint32_t w, uint32_t h) {
    std::vector<Component> out;
    Plane open = mask;
    std::vector<uint32_t> stack;
    for (uint32_t start = 0; start < open.size(); ++start) {
        if (!open[start]) continue;
        Component c;
        open[start] = 0;
        stack.push_back(start);
        while (!stack.empty()) {
            const uint32_t at = stack.back();
            stack.pop_back();
            c.cells.push_back(at);
            const uint32_t x = at % w, y = at / w;
            c.x0 = std::min(c.x0, x); c.x1 = std::max(c.x1, x);
            c.y0 = std::min(c.y0, y); c.y1 = std::max(c.y1, y);
            for (uint32_t ny = y ? y - 1 : 0; ny <= std::min(h - 1, y + 1); ++ny) {
                for (uint32_t nx = x ? x - 1 : 0; nx <= std::min(w - 1, x + 1); ++nx) {
                    const uint32_t n = ny * w + nx;
                    if (open[n]) {
                        open[n] = 0;
                        stack.push_back(n);
                    }
                }
            }
        }
        out.push_back(std::move(c));
    }
    return out;
}

// Adds cells with the component on at least three sides, so a bar, button or minimap is solid
// while its contents change. The open corner of an L shape has it on two sides and stays open.
void FillEnvelope(Component& c, uint32_t w) {
    const uint32_t bw = c.x1 - c.x0 + 1, bh = c.y1 - c.y0 + 1;
    Plane box(static_cast<size_t>(bw) * bh, 0);
    for (const uint32_t at : c.cells) box[static_cast<size_t>(at / w - c.y0) * bw + (at % w - c.x0)] = 1;
    Plane sides(box.size(), 0);
    auto sweep = [&](size_t start, size_t step, uint32_t count) {
        bool seen = false;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t at = start + step * i; // a negative step wraps around and back
            seen = seen || box[at] != 0;
            sides[at] = static_cast<uint8_t>(sides[at] + (seen ? 1 : 0));
        }
    };
    for (uint32_t y = 0; y < bh; ++y) {
        sweep(static_cast<size_t>(y) * bw, 1, bw);
        sweep(static_cast<size_t>(y) * bw + bw - 1, static_cast<size_t>(0) - 1, bw);
    }
    for (uint32_t x = 0; x < bw; ++x) {
        sweep(x, bw, bh);
        sweep(static_cast<size_t>(bh - 1) * bw + x, static_cast<size_t>(0) - bw, bh);
    }
    for (uint32_t y = 0; y < bh; ++y) {
        for (uint32_t x = 0; x < bw; ++x) {
            const size_t at = static_cast<size_t>(y) * bw + x;
            if (!box[at] && sides[at] >= 3) c.cells.push_back((y + c.y0) * w + x + c.x0);
        }
    }
}

int Median(std::vector<int> v) {
    const auto mid = v.begin() + static_cast<ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

} // namespace

LearnFrame LearnFrameFromHalves(const uint16_t* rgba16f, uint32_t w, uint32_t h) {
    LearnFrame f;
    f.w = w;
    f.h = h;
    const size_t n = static_cast<size_t>(w) * h;
    f.mean.resize(n);
    f.contrast.resize(n);
    std::vector<float> row(static_cast<size_t>(w) * 4);
    for (uint32_t y = 0; y < h; ++y) {
        DirectX::PackedVector::XMConvertHalfToFloatStream(row.data(), sizeof(float), rgba16f + static_cast<size_t>(y) * w * 4,
                                                          sizeof(uint16_t), row.size());
        uint8_t* mean = f.mean.data() + static_cast<size_t>(y) * w;
        uint8_t* contrast = f.contrast.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            const float* t = row.data() + static_cast<size_t>(x) * 4;
            // Written so that a value that is not a number becomes 0.
            const float m = t[1] > 0.0f ? std::min(t[1], 1.0f) : 0.0f;
            const float c = t[2] - t[0] > 0.0f ? std::min(t[2] - t[0], 1.0f) : 0.0f;
            mean[x] = static_cast<uint8_t>(m * 255.0f + 0.5f);
            contrast[x] = static_cast<uint8_t>(c * 255.0f + 0.5f);
        }
    }
    return f;
}

int LearnHudDraft::RegionAt(float nx, float ny, float slopCells) const {
    if (!(nx >= 0.0f && nx <= 1.0f && ny >= 0.0f && ny <= 1.0f) || cellsW == 0 || cellsH == 0) return -1;
    const float fx = nx * static_cast<float>(cellsW), fy = ny * static_cast<float>(cellsH);
    const uint32_t cx = std::min(cellsW - 1, static_cast<uint32_t>(fx)), cy = std::min(cellsH - 1, static_cast<uint32_t>(fy));
    if (const uint8_t hit = labels[static_cast<size_t>(cy) * cellsW + cx]) return hit - 1;
    if (!(slopCells > 0.0f)) return -1;
    auto distance = [fx, fy](uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) { // squared, to a box of cells
        const float dx = std::max({ static_cast<float>(x0) - fx, 0.0f, fx - static_cast<float>(x1) });
        const float dy = std::max({ static_cast<float>(y0) - fy, 0.0f, fy - static_cast<float>(y1) });
        return dx * dx + dy * dy;
    };
    // The boxes only tell where to look. What counts is the distance to a cell that really belongs to a region.
    float bestDistance = slopCells * slopCells;
    uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
    for (const LearnRegion& r : regions) {
        if (distance(r.x0, r.y0, r.x1, r.y1) > bestDistance) continue;
        x0 = std::min(x0, r.x0); x1 = std::max(x1, std::min(r.x1, cellsW));
        y0 = std::min(y0, r.y0); y1 = std::max(y1, std::min(r.y1, cellsH));
    }
    // One cell more on each side: a cell that only touches the limit still counts. The exact distance decides below.
    auto from = [slopCells](float at, uint32_t lo, uint32_t hi) {
        return static_cast<uint32_t>(std::clamp(std::floor(at - slopCells) - 1.0f, static_cast<float>(lo), static_cast<float>(hi)));
    };
    auto to = [slopCells](float at, uint32_t lo, uint32_t hi) {
        return static_cast<uint32_t>(std::clamp(std::ceil(at + slopCells) + 1.0f, static_cast<float>(lo), static_cast<float>(hi)));
    };
    if (x0 >= x1 || y0 >= y1) return -1;
    int best = -1;
    for (uint32_t y = from(fy, y0, y1), lastY = to(fy, y0, y1); y < lastY; ++y) {
        for (uint32_t x = from(fx, x0, x1), lastX = to(fx, x0, x1); x < lastX; ++x) {
            const int region = labels[static_cast<size_t>(y) * cellsW + x] - 1;
            if (region < 0) continue;
            const float d = distance(x, y, x + 1, y + 1);
            if (d < bestDistance || (d == bestDistance && region > best)) { // the later, smaller region wins a tie
                bestDistance = d;
                best = region;
            }
        }
    }
    return best;
}

// ============================================================================
// Movement between two thumbnails
// ============================================================================
int32_t LearnDot64Scalar(const uint8_t* a, const uint8_t* b, size_t stride) {
    int32_t sum = 0;
    for (int y = 0; y < kPatch; ++y, a += stride, b += stride) {
        for (int x = 0; x < kPatch; ++x) sum += a[x] * b[x];
    }
    return sum;
}

namespace {

__m128i LoadRow(const uint8_t* p) { // eight bytes as 16-bit numbers
    return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(p)), _mm_setzero_si128());
}

struct PatchRows { // the patch being looked for, unpacked once
    __m128i row[kPatch];
    PatchRows(const uint8_t* p, size_t stride) {
        for (int y = 0; y < kPatch; ++y) row[y] = LoadRow(p + y * stride);
    }
    int32_t Dot(const uint8_t* p, size_t stride) const {
        __m128i sum = _mm_setzero_si128();
        for (int y = 0; y < kPatch; ++y, p += stride) sum = _mm_add_epi32(sum, _mm_madd_epi16(row[y], LoadRow(p)));
        sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(1, 0, 3, 2)));
        sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(2, 3, 0, 1)));
        return _mm_cvtsi128_si32(sum);
    }
};
struct PatchBytes { // the same without SSE2
    const uint8_t* at;
    PatchBytes(const uint8_t* p, size_t) : at(p) {}
    int32_t Dot(const uint8_t* p, size_t stride) const { return LearnDot64Scalar(at, p, stride); }
};

// All sums fit: 64 * 64 * 255 * 255 is below 2^31.
LearnMatchScratch::PatchStat StatOf(int32_t sum, int32_t squares) {
    const int32_t spread = kPatchCells * squares - sum * sum;
    return { sum, spread < kMinPatchSpread ? 0.0f : 1.0f / std::sqrt(static_cast<float>(spread)) };
}

void PatchStats(const uint8_t* p, int w, int h, std::vector<LearnMatchScratch::PatchStat>& out) {
    const int across = w - kPatch + 1, down = h - kPatch + 1;
    out.resize(static_cast<size_t>(across) * down);
    std::vector<int32_t> sum(static_cast<size_t>(w), 0), squares(static_cast<size_t>(w), 0); // of eight rows, per column
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(x), at = static_cast<size_t>(y) * w + i;
            const int32_t in = p[at], gone = y >= kPatch ? p[at - static_cast<size_t>(kPatch) * w] : 0;
            sum[i] += in - gone;
            squares[i] += in * in - gone * gone;
        }
        if (y + 1 < kPatch) continue;
        auto* row = out.data() + static_cast<size_t>(y + 1 - kPatch) * across;
        int32_t s = 0, q = 0;
        for (int x = 0; x < w; ++x) {
            s += sum[static_cast<size_t>(x)];
            q += squares[static_cast<size_t>(x)];
            if (x + 1 < kPatch) continue;
            const int from = x + 1 - kPatch;
            row[from] = StatOf(s, q);
            s -= sum[static_cast<size_t>(from)];
            q -= squares[static_cast<size_t>(from)];
        }
    }
}

struct Vote {
    int i, j;     // place in the grid of patches
    int u, v;     // movement
    float x, y;   // the same with length 1
};

int CeilPercent(int percent, int of) { return (percent * of + 99) / 100; }

// The direction most votes share, whatever their speed, and whether that is a camera.
void JudgeVotes(const Vote* votes, int count, int nx, int ny, LearnMatch& m) {
    if (count < 7) return;
    std::array<int, kMaxAnchorsX * kMaxAnchorsY> set{}, tried{};
    int size = 0;
    for (int t = 0; t < 24; ++t) {
        const double angle = t * 3.14159265358979323846 / 12.0;
        const auto ax = static_cast<float>(std::cos(angle)), ay = static_cast<float>(std::sin(angle));
        int k = 0;
        for (int i = 0; i < count; ++i) {
            if (votes[i].x * ax + votes[i].y * ay >= kSameDirection) tried[static_cast<size_t>(k++)] = i;
        }
        if (k > size) {
            size = k;
            set = tried;
        }
    }
    m.inliers = size;
    if (size < 7 || size * 100 < count * 64) return;
    int i0 = INT_MAX, i1 = INT_MIN, j0 = INT_MAX, j1 = INT_MIN;
    for (int k = 0; k < size; ++k) {
        const Vote& l = votes[set[static_cast<size_t>(k)]];
        i0 = std::min(i0, l.i); i1 = std::max(i1, l.i);
        j0 = std::min(j0, l.j); j1 = std::max(j1, l.j);
        for (int o = 0; o < size; ++o) {
            const Vote& r = votes[set[static_cast<size_t>(o)]];
            if (o == k || std::abs(l.i - r.i) > 3 || std::abs(l.j - r.j) > 3) continue;
            const int slack = std::max(1, std::max({ std::abs(l.u), std::abs(l.v), std::abs(r.u), std::abs(r.v) }) / 4);
            if (std::abs(l.u - r.u) > slack || std::abs(l.v - r.v) > slack) continue;
            ++m.paired;
            break;
        }
    }
    if ((i1 - i0) * 100 < 28 * nx || (j1 - j0) * 100 < 18 * ny) return;
    if (m.paired < 6 || m.paired * 100 < size * 60) return; // a cut finds lookalikes, but not side by side
    auto typical = [&](int Vote::* axis) { // 0 unless a clear majority went the same way
        std::vector<int> all(static_cast<size_t>(size));
        for (int k = 0; k < size; ++k) all[static_cast<size_t>(k)] = votes[set[static_cast<size_t>(k)]].*axis;
        const int mid = Median(all);
        int same = 0;
        for (const int a : all) same += (a > 0 && mid > 0) || (a < 0 && mid < 0) ? 1 : 0;
        return same * 100 >= size * 55 ? mid : 0;
    };
    m.dx = typical(&Vote::u);
    m.dy = typical(&Vote::v);
    m.ok = m.dx != 0 || m.dy != 0;
}

template <class Patch>
LearnMatch MatchThumbs(const uint8_t* now, const uint8_t* ref, int w, int h, int maxReach, LearnMatchScratch& scratch) {
    LearnMatch m;
    const auto stride = static_cast<size_t>(w);
    const int nx = std::min(kMaxAnchorsX, w / kPatch), ny = std::min(kMaxAnchorsY, h / kPatch);
    const int reachX = std::min({ maxReach, kMaxReachX, CeilPercent(40, w) }), reachY = std::min({ maxReach, kMaxReachY, CeilPercent(30, h) });
    const int across = w - kPatch + 1, down = h - kPatch + 1;
    PatchStats(ref, w, h, scratch.stats);
    scratch.scores.resize(static_cast<size_t>(2 * reachX + 1) * (2 * reachY + 1));
    std::array<Vote, kMaxAnchorsX * kMaxAnchorsY> votes{};
    for (int j = 0; j < ny; ++j) {
        for (int i = 0; i < nx; ++i) {
            const int x = (2 * i + 1) * w / (2 * nx) - kPatch / 2, y = (2 * j + 1) * h / (2 * ny) - kPatch / 2;
            const uint8_t* p = now + static_cast<size_t>(y) * stride + x;
            int32_t sum = 0, squares = 0;
            for (int r = 0; r < kPatch; ++r) {
                for (int c = 0; c < kPatch; ++c) {
                    const int32_t v = p[r * stride + c];
                    sum += v;
                    squares += v * v;
                }
            }
            const LearnMatchScratch::PatchStat mine = StatOf(sum, squares);
            if (mine.inverse == 0.0f) continue; // flat: matches anywhere
            ++m.usable;
            const Patch patch(p, stride);
            // Correlation around each patch's own mean: brightness and contrast changes do not count.
            auto score = [&](int rx, int ry) {
                const auto& other = scratch.stats[static_cast<size_t>(ry) * across + rx];
                if (other.inverse == 0.0f) return -1.0f;
                const int32_t dot = patch.Dot(ref + static_cast<size_t>(ry) * stride + rx, stride);
                return static_cast<float>(kPatchCells * dot - mine.sum * other.sum) * mine.inverse * other.inverse;
            };
            const float stayed = score(x, y);
            if (stayed > kStillScore) {
                ++m.still;
                continue;
            }
            const int x0 = std::max(0, x - reachX), x1 = std::min(across - 1, x + reachX);
            const int y0 = std::max(0, y - reachY), y1 = std::min(down - 1, y + reachY);
            float best = -2.0f;
            int bx = x, by = y;
            float* out = scratch.scores.data();
            for (int ry = y0; ry <= y1; ++ry) {
                for (int rx = x0; rx <= x1; ++rx) {
                    const float s = score(rx, ry);
                    *out++ = s;
                    if (s > best) {
                        best = s;
                        bx = rx;
                        by = ry;
                    }
                }
            }
            if ((bx == x && by == y) || best < kMinScore || best < stayed + kMinGain) continue;
            float runner = -2.0f;
            const float* in = scratch.scores.data();
            for (int ry = y0; ry <= y1; ++ry) {
                for (int rx = x0; rx <= x1; ++rx, ++in) {
                    if (*in > runner && (std::abs(rx - bx) > 1 || std::abs(ry - by) > 1)) runner = *in;
                }
            }
            if (best - runner < kMinLead) continue;
            const int u = x - bx, v = y - by;
            const float length = std::sqrt(static_cast<float>(u * u + v * v));
            votes[static_cast<size_t>(m.voters++)] = { i, j, u, v, static_cast<float>(u) / length, static_cast<float>(v) / length };
        }
    }
    JudgeVotes(votes.data(), m.voters, nx, ny, m);
    return m;
}

bool ThumbsOk(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int w, int h, int leastW, int leastH) {
    return w >= leastW && h >= leastH && now.size() == static_cast<size_t>(w) * h && ref.size() == now.size();
}

} // namespace

int32_t LearnDot64(const uint8_t* a, const uint8_t* b, size_t stride) { return PatchRows(a, stride).Dot(b, stride); }

LearnMatch MatchLearnThumbs(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int w, int h, int maxReach,
                            LearnMatchScratch& scratch, bool scalar) {
    if (!ThumbsOk(now, ref, w, h, kLearnMatchMinW, kLearnMatchMinH) || maxReach < 1) return {};
    return scalar ? MatchThumbs<PatchBytes>(now.data(), ref.data(), w, h, maxReach, scratch)
                  : MatchThumbs<PatchRows>(now.data(), ref.data(), w, h, maxReach, scratch);
}

// Twelve patches side by side are too few to tell a shift from chance, and on eight rows a shift up or down
// leaves only one row of them inside the picture. So there is a 4x4 patch at every position, each has to fit
// well by itself, and only patches that went to exactly the same place count together.
LearnMatch MatchSmallLearnThumbs(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int w, int h, int maxReach) {
    LearnMatch m;
    if (!ThumbsOk(now, ref, w, h, kPatch, kPatch) || maxReach < 1) return m;
    constexpr int tile = kSmallPatch, count = tile * tile;
    const int reach = std::min(maxReach, std::clamp(h / 4, 2, 6)), side = 2 * reach + 1;
    const int across = w - tile + 1, down = h - tile + 1;
    auto stats = [&](const std::vector<uint8_t>& p) {
        std::vector<LearnMatchScratch::PatchStat> out(static_cast<size_t>(across) * down);
        for (int y = 0; y < down; ++y) {
            for (int x = 0; x < across; ++x) {
                int32_t sum = 0, squares = 0;
                for (int j = 0; j < tile; ++j) {
                    for (int i = 0; i < tile; ++i) {
                        const int32_t v = p[static_cast<size_t>(y + j) * w + x + i];
                        sum += v;
                        squares += v * v;
                    }
                }
                const int32_t spread = count * squares - sum * sum;
                out[static_cast<size_t>(y) * across + x] = { sum, spread < kSmallSpread ? 0.0f : 1.0f / std::sqrt(static_cast<float>(spread)) };
            }
        }
        return out;
    };
    const auto mine = stats(now), other = stats(ref);
    auto inside = [&](int x, int y) { return x >= 0 && y >= 0 && x < across && y < down; };
    struct Place { int x, y, at; }; // `at`: where it went, as an index into the scores; -1 = no vote
    std::vector<Place> places;      // everything that did not stay where it was
    std::array<float, 13 * 13> scores{};
    std::array<int, 13 * 13> votes{};
    for (int y = 0; y < down; ++y) {
        for (int x = 0; x < across; ++x) {
            const auto& a = mine[static_cast<size_t>(y) * across + x];
            if (a.inverse == 0.0f) continue; // flat: matches anywhere
            ++m.usable;
            auto score = [&](int rx, int ry) {
                if (!inside(rx, ry)) return -2.0f;
                const auto& b = other[static_cast<size_t>(ry) * across + rx];
                if (b.inverse == 0.0f) return -1.0f;
                int32_t dot = 0;
                for (int j = 0; j < tile; ++j) {
                    for (int i = 0; i < tile; ++i) dot += now[static_cast<size_t>(y + j) * w + x + i] * ref[static_cast<size_t>(ry + j) * w + rx + i];
                }
                return static_cast<float>(count * dot - a.sum * b.sum) * a.inverse * b.inverse;
            };
            const float stayed = score(x, y);
            if (stayed > kStillScore) {
                ++m.still;
                continue;
            }
            places.push_back({ x, y, -1 });
            float best = -2.0f, runner = -2.0f;
            int bestAt = 0;
            for (int at = 0; at < side * side; ++at) {
                const int ox = at % side - reach, oy = at / side - reach;
                const float s = scores[static_cast<size_t>(at)] = ox == 0 && oy == 0 ? stayed : score(x + ox, y + oy);
                if (s > best && (ox != 0 || oy != 0)) {
                    best = s;
                    bestAt = at;
                }
            }
            if (best < kSmallScore || best < stayed + kSmallGain) continue;
            for (int at = 0; at < side * side; ++at) {
                if (std::abs(at % side - bestAt % side) > 1 || std::abs(at / side - bestAt / side) > 1) runner = std::max(runner, scores[static_cast<size_t>(at)]);
            }
            if (best - runner < kSmallLead) continue;
            places.back().at = bestAt;
            ++votes[static_cast<size_t>(bestAt)];
            ++m.voters;
        }
    }
    const auto most = std::max_element(votes.begin(), votes.end());
    m.inliers = *most;
    if (m.inliers < kSmallVotes || m.inliers * 100 < m.voters * kSmallShare) return m;
    const int won = static_cast<int>(most - votes.begin()), ox = won % side - reach, oy = won / side - reach;
    int possible = 0, x0 = INT_MAX, x1 = INT_MIN, y0 = INT_MAX, y1 = INT_MIN;
    for (const Place& p : places) {
        possible += inside(p.x + ox, p.y + oy) ? 1 : 0; // the others came from outside the picture
        if (p.at != won) continue;
        x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
        y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
    }
    if (m.inliers * 100 < possible * kSmallSupport) return m;
    if (x1 - x0 < tile * std::max(2, w / tile / 3) || y1 - y0 < std::max(2, h / 4)) return m; // one corner of the picture is not a camera
    m.dx = -ox;
    m.dy = -oy;
    m.ok = true;
    return m;
}

float LearnProgress::Fraction() const {
    if (ready) return 1.0f;
    const float cap = (movedX && movedY) ? 0.99f : 0.90f;
    return std::min(cap, static_cast<float>(accepted) / static_cast<float>(kLearnTargetSamples));
}

void HudLearner::Reset(uint32_t srcW, uint32_t srcH) {
    *this = HudLearner{};
    srcW_ = srcW;
    srcH_ = srcH;
    w_ = (srcW + 3) / 4;
    h_ = (srcH + 3) / 4;
    thumbScale_ = std::max(1u, (w_ + 80) / 160);
    thumbW_ = w_ / thumbScale_;
    thumbH_ = h_ / thumbScale_;
}

void HudLearner::MakeReference(const LearnFrame& f, Reference& out) const {
    out.mean = f.mean;
    Sobel(out.mean, w_, h_, out.gx, out.gy);
    out.thumb.resize(static_cast<size_t>(thumbW_) * thumbH_);
    const uint32_t s = thumbScale_;
    for (uint32_t y = 0; y < thumbH_; ++y) {
        for (uint32_t x = 0; x < thumbW_; ++x) {
            uint32_t sum = 0;
            for (uint32_t j = 0; j < s; ++j) {
                const uint8_t* p = out.mean.data() + static_cast<size_t>(y * s + j) * w_ + static_cast<size_t>(x) * s;
                for (uint32_t i = 0; i < s; ++i) sum += p[i];
            }
            out.thumb[static_cast<size_t>(y) * thumbW_ + x] = static_cast<uint8_t>((sum + s * s / 2) / (s * s));
        }
    }
}

LearnMatch HudLearner::FindMovement(const std::vector<uint8_t>& now, const std::vector<uint8_t>& ref, int maxReach) {
    const int w = static_cast<int>(thumbW_), h = static_cast<int>(thumbH_);
    if (w < kLearnMatchMinW || h < kLearnMatchMinH) return MatchSmallLearnThumbs(now, ref, w, h, maxReach);
    return MatchLearnThumbs(now, ref, w, h, maxReach, scratch_);
}

// Every picture gets one verdict, counted here and nowhere else.
LearnVerdict HudLearner::Add(LearnFrame&& frame) {
    const LearnVerdict v = Judge(frame);
    ++counts_.seen;
    switch (v) {
    case LearnVerdict::Accepted:   ++counts_.accepted; break;
    case LearnVerdict::First:      ++counts_.first; break;
    case LearnVerdict::TooSimilar: ++counts_.tooSimilar; break;
    case LearnVerdict::NoDetail:   ++counts_.noDetail; break;
    case LearnVerdict::NotCamera:  ++counts_.notCamera; break;
    case LearnVerdict::WrongSize:  ++counts_.wrongSize; break;
    }
    return v;
}

LearnVerdict HudLearner::Judge(LearnFrame& frame) {
    const size_t n = static_cast<size_t>(w_) * h_;
    if (n == 0 || frame.w != w_ || frame.h != h_ || frame.mean.size() != n || frame.contrast.size() != n) {
        slowAge_ = 0;
        return LearnVerdict::WrongSize;
    }
    Reference now;
    MakeReference(frame, now);
    LearnVerdict v = LearnVerdict::First;
    int dx = 0, dy = 0;
    if (hasReference_) v = Compare(now, dx, dy);
    if (v == LearnVerdict::Accepted) {
        Sample s;
        s.mean = std::move(frame.mean);
        s.dx = dx;
        s.dy = dy;
        if (minContrast_.empty()) minContrast_ = std::move(frame.contrast);
        else for (size_t i = 0; i < n; ++i) minContrast_[i] = std::min(minContrast_[i], frame.contrast[i]);
        samples_.push_back(std::move(s));
        if (samples_.size() > kLearnMaxSamples) samples_.pop_front(); // still waiting for the other direction
    }
    // Whatever the verdict was: one picture that could not be followed must not make the next ones harder.
    ref_ = std::move(now);
    hasReference_ = true;
    return v;
}

LearnVerdict HudLearner::Compare(const Reference& now, int& dx, int& dy) {
    const size_t n = static_cast<size_t>(w_) * h_;
    size_t changed = 0;
    for (size_t i = 0; i < n; ++i) changed += std::abs(now.mean[i] - ref_.mean[i]) > kChangedCodes ? 1 : 0;

    // Do edges still point the same way in the same places? Flashes and exposure changes keep them.
    const uint32_t tile = std::max(4u, w_ / 32);
    const uint32_t columns = w_ / tile, rows = h_ / tile;
    const size_t tiles = static_cast<size_t>(columns) * rows;
    size_t detailed = 0, active = 0;
    uint32_t x0 = UINT32_MAX, x1 = 0, y0 = UINT32_MAX, y1 = 0; // first cells of the active tiles
    const size_t stride = static_cast<size_t>(columns) + 1;
    std::vector<uint32_t> sums(stride * (static_cast<size_t>(rows) + 1), 0); // active tiles above and to the left
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < columns; ++c) {
            const uint32_t tx = c * tile, ty = r * tile;
            float both = 0.0f, a = 0.0f, b = 0.0f;
            for (uint32_t y = ty; y < ty + tile; ++y) {
                const size_t row = static_cast<size_t>(y) * w_;
                int64_t sBoth = 0, sA = 0, sB = 0;
                for (uint32_t x = tx; x < tx + tile; ++x) {
                    const int ax = now.gx[row + x], ay = now.gy[row + x], bx = ref_.gx[row + x], by = ref_.gy[row + x];
                    sBoth += ax * bx + ay * by;
                    sA += ax * ax + ay * ay;
                    sB += bx * bx + by * by;
                }
                both += static_cast<float>(sBoth);
                a += static_cast<float>(sA);
                b += static_cast<float>(sB);
            }
            const float least = kDetailEnergy * static_cast<float>(tile * tile);
            uint32_t on = 0;
            if (a >= least && b >= least) {
                ++detailed;
                if (both / std::sqrt(a * b) < kActiveAgreement) {
                    on = 1;
                    ++active;
                    x0 = std::min(x0, tx); x1 = std::max(x1, tx);
                    y0 = std::min(y0, ty); y1 = std::max(y1, ty);
                }
            }
            const size_t at = (r + 1) * stride + c + 1;
            sums[at] = on + sums[at - 1] + sums[at - stride] - sums[at - stride - 1];
        }
    }
    if (detailed == 0 || detailed * 100 < kMinDetailPercent * tiles) {
        slowAge_ = 0;
        return LearnVerdict::NoDetail;
    }
    bool moved = changed * 100 >= kMinChangedPercent * n && active > 0 && active * 100 >= kMinActivePercent * tiles &&
                 (x1 - x0) * 100 >= kMinActiveSpanX * w_ && (y1 - y0) * 100 >= kMinActiveSpanY * h_;
    if (moved) {
        const uint32_t bw = (kActiveBox * columns + 99) / 100, bh = (kActiveBox * rows + 99) / 100;
        size_t densest = 0;
        for (uint32_t r = 0; r + bh <= rows; ++r) {
            for (uint32_t c = 0; c + bw <= columns; ++c) {
                const size_t top = r * stride + c, low = (r + bh) * stride + c;
                densest = std::max<size_t>(densest, sums[low + bw] - sums[low] - sums[top + bw] + sums[top]);
            }
        }
        moved = (active - densest) * 100 >= kMinOutsideBox * tiles;
    }

    if (moved) {
        LearnMatch m = FindMovement(now.thumb, ref_.thumb, INT_MAX);
        const bool mostlyStill = m.usable > 0 && m.still * 100 >= m.usable * kMostlyStill;
        if (!m.ok && mostlyStill && slowAge_ > 0) m = FindMovement(now.thumb, slowThumb_, kSlowReach);
        if (m.ok) {
            slowAge_ = 0;
            dx = m.dx;
            dy = m.dy;
            return LearnVerdict::Accepted;
        }
        if (!mostlyStill) {
            slowAge_ = 0;
            return LearnVerdict::NotCamera;
        }
    }
    if (slowAge_ == 0) slowThumb_ = ref_.thumb;
    if (++slowAge_ >= kSlowFrames) slowAge_ = 0;
    return moved ? LearnVerdict::NotCamera : LearnVerdict::TooSimilar;
}

// An edge along the only direction of travel never leaves its place, so each direction has to show up
// in at least two parts of the recording: then such an edge cannot hold still in three of them.
void HudLearner::AxisWindows(uint32_t& outX, uint32_t& outY) const {
    outX = outY = 0;
    const size_t n = samples_.size();
    for (size_t k = 0; k < kLearnWindows; ++k) {
        int x = 0, y = 0, x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        for (size_t i = k * n / kLearnWindows; i < (k + 1) * n / kLearnWindows; ++i) {
            x += samples_[i].dx;
            y += samples_[i].dy;
            x0 = std::min(x0, x); x1 = std::max(x1, x);
            y0 = std::min(y0, y); y1 = std::max(y1, y);
        }
        outX += (x1 - x0 >= 2) ? 1 : 0;
        outY += (y1 - y0 >= 2) ? 1 : 0;
    }
}

LearnProgress HudLearner::Progress() const {
    LearnProgress p = counts_;
    uint32_t x = 0, y = 0;
    AxisWindows(x, y);
    constexpr uint32_t kNeeded = kLearnWindows - kLearnWindowsNeeded + 1;
    p.movedX = x >= kNeeded;
    p.movedY = y >= kNeeded;
    p.ready = samples_.size() >= kLearnTargetSamples && p.movedX && p.movedY;
    return p;
}

LearnFailure HudLearner::Finish(LearnDraft& out, const MaskCancel& cancelled) const {
    out.reset();
    const LearnProgress p = Progress();
    if (p.movedX != p.movedY && samples_.size() >= kLearnWindows * 2) {
        return p.movedX ? LearnFailure::SidewaysOnly : LearnFailure::VerticalOnly;
    }
    if (samples_.size() < kLearnMinSamples || !p.movedX) return LearnFailure::NoMotion;

    // A fixed edge is there nearly all the time and keeps its direction; the scenery behind it averages out.
    // Averages alone cannot tell that from a strong horizon that swings back to the same row now and then, so
    // the edges that pass are then counted picture by picture.
    const size_t n = static_cast<size_t>(w_) * h_;
    Plane votes(n, 0);
    {
        std::vector<int32_t> sumX(n), sumY(n);
        std::vector<float> sumLen(n), sumSquare(n);
        std::vector<int16_t> gx, gy;
        Plane held(n);
        for (size_t k = 0; k < kLearnWindows; ++k) {
            const size_t from = k * samples_.size() / kLearnWindows, to = (k + 1) * samples_.size() / kLearnWindows;
            std::fill(sumX.begin(), sumX.end(), 0);
            std::fill(sumY.begin(), sumY.end(), 0);
            std::fill(sumLen.begin(), sumLen.end(), 0.0f);
            std::fill(sumSquare.begin(), sumSquare.end(), 0.0f);
            for (size_t s = from; s < to; ++s) {
                if (cancelled && cancelled()) return LearnFailure::Cancelled;
                Sobel(samples_[s].mean, w_, h_, gx, gy);
                for (size_t i = 0; i < n; ++i) {
                    const float x = gx[i], y = gy[i];
                    sumX[i] += gx[i];
                    sumY[i] += gy[i];
                    const float square = x * x + y * y;
                    sumLen[i] += std::sqrt(square);
                    sumSquare[i] += square;
                }
            }
            const auto shots = static_cast<float>(to - from);
            const float count = shots * kSobelUnit;
            bool any = false;
            for (size_t i = 0; i < n; ++i) {
                const float x = static_cast<float>(sumX[i]), y = static_cast<float>(sumY[i]);
                const float strength = std::sqrt(x * x + y * y);
                const bool holds = strength > kSeedStrength * count && strength > kSeedCoherence * (sumLen[i] + kSeedNoise * count) &&
                                   strength > kSeedPresence * std::sqrt(shots * sumSquare[i]);
                // What a picture's gradient times the summed one has to reach. The other windows cannot make up
                // for more than one miss.
                const bool candidate = holds && votes[i] + (kLearnWindows - k) >= kLearnWindowsNeeded;
                sumLen[i] = candidate ? std::max(kHeldLeast * kSobelUnit, kHeldStrength * strength / shots) * strength : 0.0f;
                any = any || candidate;
            }
            if (!any) continue;
            std::fill(held.begin(), held.end(), static_cast<uint8_t>(0));
            for (size_t s = from; s < to; ++s) {
                if (cancelled && cancelled()) return LearnFailure::Cancelled;
                Sobel(samples_[s].mean, w_, h_, gx, gy);
                for (size_t i = 0; i < n; ++i) {
                    const float along = static_cast<float>(gx[i]) * static_cast<float>(sumX[i]) + static_cast<float>(gy[i]) * static_cast<float>(sumY[i]);
                    held[i] = static_cast<uint8_t>(held[i] + (along >= sumLen[i] ? 1 : 0));
                }
            }
            const auto least = static_cast<uint8_t>(std::ceil(kHeldShare * shots));
            for (size_t i = 0; i < n; ++i) votes[i] = static_cast<uint8_t>(votes[i] + (sumLen[i] > 0.0f && held[i] >= least ? 1 : 0));
        }
    }
    Plane seed(n);
    for (size_t i = 0; i < n; ++i) seed[i] = votes[i] >= kLearnWindowsNeeded ? 1 : 0;
    // Thin lettering can average out inside a cell. It counts only right beside an edge found above.
    {
        const Plane beside = DilateDisc(seed, w_, h_, 1);
        for (size_t i = 0; i < n; ++i) seed[i] |= (beside[i] && minContrast_[i] >= kStrokeContrast) ? 1 : 0;
    }
    if (cancelled && cancelled()) return LearnFailure::Cancelled;

    const float scale = static_cast<float>(h_) / 540.0f;
    const auto leastCells = static_cast<uint32_t>(std::max(2.0f, 90.0f * scale * scale));
    const uint32_t leastSide = ScaledTo540(4.0f, h_, 1);
    std::vector<Component> parts = Components(CloseDisc(seed, w_, h_, ScaledTo540(7.0f, h_, 1)), w_, h_);
    std::erase_if(parts, [&](const Component& c) {
        return c.cells.size() < leastCells || std::min(c.x1 - c.x0, c.y1 - c.y0) + 1 < leastSide;
    });
    for (Component& c : parts) {
        const float box = static_cast<float>(c.x1 - c.x0 + 1) * static_cast<float>(c.y1 - c.y0 + 1);
        if (box <= kMaxFillShare * static_cast<float>(n)) FillEnvelope(c, w_);
    }
    std::stable_sort(parts.begin(), parts.end(), [](const Component& a, const Component& b) { return a.cells.size() > b.cells.size(); });

    auto draft = std::make_shared<LearnHudDraft>();
    draft->cellsW = w_;
    draft->cellsH = h_;
    draft->srcW = srcW_;
    draft->srcH = srcH_;
    draft->samples = static_cast<uint32_t>(samples_.size());
    draft->labels.assign(n, 0);
    draft->thumb = samples_.back().mean;
    size_t covered = 0;
    for (const Component& c : parts) {
        if (draft->regions.size() == kMaxLearnRegions) break;
        // Cells inside a larger area already belong to it.
        LearnRegion r{ UINT32_MAX, UINT32_MAX, 0, 0, 0, {} };
        for (const uint32_t at : c.cells) r.cells += draft->labels[at] == 0 ? 1 : 0;
        if (r.cells < leastCells) continue;
        const auto label = static_cast<uint8_t>(draft->regions.size() + 1);
        for (const uint32_t at : c.cells) {
            if (draft->labels[at] != 0) continue;
            draft->labels[at] = label;
            r.x0 = std::min(r.x0, at % w_); r.x1 = std::max(r.x1, at % w_ + 1);
            r.y0 = std::min(r.y0, at / w_); r.y1 = std::max(r.y1, at / w_ + 1);
        }
        r.normalized = { static_cast<float>(r.x0) / static_cast<float>(w_), static_cast<float>(r.y0) / static_cast<float>(h_),
                         static_cast<float>(r.x1) / static_cast<float>(w_), static_cast<float>(r.y1) / static_cast<float>(h_) };
        covered += r.cells;
        draft->regions.push_back(r);
    }
    const float coverage = static_cast<float>(covered) / static_cast<float>(n);
    if (coverage < kLearnMinCoverage) return LearnFailure::NothingFound;
    if (coverage > kLearnMaxCoverage) return LearnFailure::TooMuch;
    out = std::move(draft);
    return LearnFailure::None;
}

void LearnedMaskSize(uint32_t srcW, uint32_t srcH, const DecodedMask* base, uint32_t& outW, uint32_t& outH) {
    outW = std::clamp(srcW, 1u, kLearnMaskMaxWidth);
    outH = std::clamp(static_cast<uint32_t>((static_cast<uint64_t>(srcH) * outW + srcW / 2) / std::max(1u, srcW)), 1u, kMaxMaskAxis);
    if (!base) return;
    // A mask is stretched over the window, so each side may keep the finer of the two sizes.
    const uint32_t w = std::max(outW, base->width), h = std::max(outH, base->height);
    const bool fits = MaskDimensionsOk(w, h);
    outW = fits ? w : base->width;
    outH = fits ? h : base->height;
}

namespace {

struct Tap { uint32_t a, b, weight; }; // weight of b, out of 256

std::vector<Tap> LinearTaps(uint32_t out, uint32_t in, double scale) { // scale: input samples per output sample
    std::vector<Tap> taps(out);
    for (uint32_t i = 0; i < out; ++i) {
        const double at = std::clamp((i + 0.5) * scale - 0.5, 0.0, static_cast<double>(in - 1));
        const auto a = static_cast<uint32_t>(at);
        taps[i] = { a, std::min(a + 1, in - 1), static_cast<uint32_t>(std::lround((at - a) * 256.0)) };
    }
    return taps;
}

// Bilinear, one row at a time; fully empty rows are skipped.
void Resample(const uint8_t* src, uint32_t sw, uint32_t sh, double scaleX, double scaleY, uint32_t w, uint32_t h, Plane& out) {
    out.assign(static_cast<size_t>(w) * h, 0);
    const std::vector<Tap> tx = LinearTaps(w, sw, scaleX), ty = LinearTaps(h, sh, scaleY);
    struct Line { uint32_t row = UINT32_MAX; bool empty = true; Plane v; };
    Line lines[2];
    for (Line& l : lines) l.v.resize(w);
    auto line = [&](uint32_t row, const Line* keep) -> Line& {
        for (Line& l : lines) if (l.row == row) return l;
        Line& l = (&lines[0] == keep) ? lines[1] : lines[0];
        l.row = row;
        const uint8_t* s = src + static_cast<size_t>(row) * sw;
        l.empty = s[0] == 0 && std::memcmp(s, s + 1, sw - 1) == 0;
        if (!l.empty) {
            for (uint32_t x = 0; x < w; ++x) {
                const Tap& t = tx[x];
                l.v[x] = static_cast<uint8_t>((s[t.a] * (256u - t.weight) + s[t.b] * t.weight + 128u) >> 8);
            }
        }
        return l;
    };
    for (uint32_t y = 0; y < h; ++y) {
        const Line& a = line(ty[y].a, nullptr);
        const Line& b = line(ty[y].b, &a);
        if (a.empty && b.empty) continue;
        if (a.empty || b.empty) { // an empty line's buffer holds an older row
            const Line& full = a.empty ? b : a;
            const uint32_t weight = a.empty ? ty[y].weight : 256u - ty[y].weight;
            uint8_t* d = out.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint8_t>((full.v[x] * weight + 128u) >> 8);
            continue;
        }
        const uint32_t wb = ty[y].weight, wa = 256u - wb;
        const uint8_t* pa = a.v.data();
        const uint8_t* pb = b.v.data();
        uint8_t* d = out.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint8_t>((pa[x] * wa + pb[x] * wb + 128u) >> 8);
    }
}

// Separable Gaussian on bytes.
Plane Blur(const Plane& src, uint32_t w, uint32_t h, float sigma) {
    const int r = std::max(1, static_cast<int>(std::ceil(sigma * 2.5f)));
    std::vector<uint32_t> k(static_cast<size_t>(2 * r + 1));
    float total = 0.0f;
    for (int i = -r; i <= r; ++i) total += std::exp(-0.5f * static_cast<float>(i * i) / (sigma * sigma));
    uint32_t sum = 0;
    for (int i = -r; i <= r; ++i) {
        k[static_cast<size_t>(i + r)] = static_cast<uint32_t>(256.0f * std::exp(-0.5f * static_cast<float>(i * i) / (sigma * sigma)) / total);
        sum += k[static_cast<size_t>(i + r)];
    }
    k[static_cast<size_t>(r)] += 256u - sum;
    Plane mid(src.size(), 0), out(src.size(), 0);
    std::vector<uint8_t> used(h, 0);
    std::vector<uint32_t> acc(w);
    std::vector<uint8_t> padded(static_cast<size_t>(w) + 2 * static_cast<size_t>(r));
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src.data() + static_cast<size_t>(y) * w;
        if (s[0] == 0 && std::memcmp(s, s + 1, w - 1) == 0) continue;
        used[y] = 1;
        std::memset(padded.data(), s[0], static_cast<size_t>(r));
        std::memcpy(padded.data() + r, s, w);
        std::memset(padded.data() + r + w, s[w - 1], static_cast<size_t>(r));
        std::fill(acc.begin(), acc.end(), 128u);
        for (size_t i = 0; i < k.size(); ++i) {
            const uint32_t weight = k[i];
            const uint8_t* p = padded.data() + i;
            for (uint32_t x = 0; x < w; ++x) acc[x] += p[x] * weight;
        }
        uint8_t* d = mid.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint8_t>(acc[x] >> 8);
    }
    for (uint32_t y = 0; y < h; ++y) {
        bool any = false;
        std::fill(acc.begin(), acc.end(), 128u);
        for (int i = -r; i <= r; ++i) {
            const auto row = static_cast<uint32_t>(std::clamp(static_cast<int>(y) + i, 0, static_cast<int>(h) - 1));
            if (!used[row]) continue;
            any = true;
            const uint32_t weight = k[static_cast<size_t>(i + r)];
            const uint8_t* p = mid.data() + static_cast<size_t>(row) * w;
            for (uint32_t x = 0; x < w; ++x) acc[x] += p[x] * weight;
        }
        if (!any) continue;
        uint8_t* d = out.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) d[x] = static_cast<uint8_t>(acc[x] >> 8);
    }
    return out;
}

} // namespace

MaskPixels ResampleCoverage(const DecodedMask& src, bool invert, uint32_t w, uint32_t h) {
    auto out = std::make_shared<DecodedMask>();
    out->width = w;
    out->height = h;
    if (src.width == w && src.height == h) out->r8 = src.r8;
    else Resample(src.r8.data(), src.width, src.height, static_cast<double>(src.width) / w, static_cast<double>(src.height) / h, w, h, out->r8);
    if (invert) for (uint8_t& v : out->r8) v = static_cast<uint8_t>(255 - v);
    return out;
}

MaskPixels BuildLearnedMask(const LearnHudDraft& draft, uint64_t included, uint32_t w, uint32_t h,
                            const DecodedMask* base, float* outCoverage) {
    const uint32_t cw = draft.cellsW, ch = draft.cellsH;
    std::array<uint8_t, 256> keep{};
    for (size_t i = 0; i < draft.regions.size(); ++i) keep[i + 1] = (included >> i) & 1u ? 1 : 0;
    Plane kept(draft.labels.size());
    for (size_t i = 0; i < kept.size(); ++i) kept[i] = keep[draft.labels[i]];

    // One solid cell of margin, then a fade that starts from a wider copy: thin lettering stays fully white.
    const uint32_t reach = ScaledTo540(3.0f, ch, 2);
    const Plane core = GrowSquare(kept, cw, ch, 1);
    Plane soft = Blur(GrowSquare(kept, cw, ch, reach), cw, ch, static_cast<float>(reach) * 0.5f);
    for (size_t i = 0; i < soft.size(); ++i) soft[i] = std::max(soft[i], core[i]);

    auto out = std::make_shared<DecodedMask>();
    out->width = w;
    out->height = h;
    // The last cell may reach past the picture, so positions follow source pixels, not the cell count.
    Resample(soft.data(), cw, ch, static_cast<double>(draft.srcW) / (4.0 * w), static_cast<double>(draft.srcH) / (4.0 * h), w, h, out->r8);
    if (base && base->r8.size() == out->r8.size()) {
        for (size_t i = 0; i < out->r8.size(); ++i) out->r8[i] = std::max(out->r8[i], base->r8[i]);
    }
    if (outCoverage) {
        uint32_t solid = 0;
        for (const uint8_t v : out->r8) solid += v >= 128 ? 1u : 0u;
        *outCoverage = static_cast<float>(solid) / static_cast<float>(std::max<size_t>(1, out->r8.size()));
    }
    return out;
}

// ============================================================================
// LearnHudWorker
// ============================================================================
LearnHudWorker::~LearnHudWorker() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
    SafeCloseHandle(wake_);
}

bool LearnHudWorker::Start() {
    if (thread_) return WaitForSingleObject(thread_, 0) == WAIT_TIMEOUT;
    if (!wake_) wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_ || stop_.load(std::memory_order_acquire)) return false;
    thread_ = CreateThread(nullptr, 0, &LearnHudWorker::ThreadProc, this, 0, nullptr);
    return thread_ != nullptr;
}

void LearnHudWorker::SignalStop() {
    if (thread_) CancelSynchronousIo(thread_); // also a rename that holds the lock
    {
        std::lock_guard<std::mutex> commit(saveCommitMutex_);
        stop_.store(true, std::memory_order_release);
    }
    if (wake_) SetEvent(wake_);
    if (thread_) CancelSynchronousIo(thread_); // best effort: a slow disk must not hold up closing
}

void LearnHudWorker::Push(Job&& job) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    if (wake_) SetEvent(wake_);
}

void LearnHudWorker::Begin(uint64_t run, uint32_t srcW, uint32_t srcH, MaskPixels base, bool invertBase) {
    Cancel();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        progress_ = {};
        progressRun_ = run;
    }
    run_.store(run, std::memory_order_release);
    Job j;
    j.kind = Job::Kind::Begin;
    j.run = run;
    j.w = srcW;
    j.h = srcH;
    j.base = std::move(base);
    j.invert = invertBase;
    Push(std::move(j));
}

void LearnHudWorker::Finish(uint64_t run) {
    Job j;
    j.kind = Job::Kind::Finish;
    j.run = run;
    Push(std::move(j));
}

void LearnHudWorker::Rebuild(uint64_t run, uint64_t included) {
    Job j;
    j.kind = Job::Kind::Rebuild;
    j.run = run;
    j.included = included;
    Push(std::move(j));
}

void LearnHudWorker::Save(uint64_t run, uint64_t included, std::wstring masksDir) {
    Job j;
    j.kind = Job::Kind::Save;
    j.run = run;
    j.included = included;
    j.dir = std::move(masksDir);
    Push(std::move(j));
}

void LearnHudWorker::Cancel() {
    {
        std::lock_guard<std::mutex> commit(saveCommitMutex_);
        run_.store(0, std::memory_order_release); // whatever is running stops at its next check
    }
    std::deque<Job> dropped; // released after the lock
    std::deque<LearnEvent> events;
    std::vector<std::vector<uint16_t>> spare;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dropped.swap(jobs_);
        events.swap(events_);
        queuedSamples_ = 0;
        spare.swap(spare_);
        progress_ = {};
        progressRun_ = 0;
    }
    if (thread_) Push(Job{});
}

bool LearnHudWorker::TryTake(LearnEvent& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty()) return false;
    out = std::move(events_.front());
    events_.pop_front();
    return true;
}

LearnProgress LearnHudWorker::ProgressOf(uint64_t run) {
    std::lock_guard<std::mutex> lock(mutex_);
    return progressRun_ == run ? progress_ : LearnProgress{};
}

size_t LearnHudWorker::SpareBytes() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = spare_.capacity() * sizeof(spare_[0]);
    for (const auto& b : spare_) n += b.capacity() * sizeof(uint16_t);
    return n;
}

std::vector<uint16_t> LearnHudWorker::TakeBuffer() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (spare_.empty()) return {};
    std::vector<uint16_t> b = std::move(spare_.back());
    spare_.pop_back();
    return b;
}

bool LearnHudWorker::Submit(uint64_t run, std::vector<uint16_t>&& rgba16f, uint32_t w, uint32_t h, bool* queueFull) {
    if (queueFull) *queueFull = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!thread_ || run == 0 || run_.load(std::memory_order_acquire) != run) return false;
        if (queuedSamples_ >= kMaxQueuedSamples) {
            if (queueFull) *queueFull = true;
            return false;
        }
        Job j;
        j.kind = Job::Kind::Sample;
        j.run = run;
        j.w = w;
        j.h = h;
        j.texels = std::move(rgba16f);
        jobs_.push_back(std::move(j));
        ++queuedSamples_;
    }
    SetEvent(wake_);
    return true;
}

// A result is never lost to a lack of memory: the host waits for it, and a saved file must be reported.
void LearnHudWorker::Post(LearnEvent&& e) {
    for (;; Sleep(20)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (Stale(e.run)) return;
        try {
            events_.push_back(std::move(e));
            return;
        } catch (const std::bad_alloc&) { // the event itself is unchanged
        }
    }
}

DWORD WINAPI LearnHudWorker::ThreadProc(LPVOID param) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    static_cast<LearnHudWorker*>(param)->Run();
    return 0;
}

void LearnHudWorker::Run() {
    while (!stop_.load(std::memory_order_acquire)) {
        Job job;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!jobs_.empty()) {
                job = std::move(jobs_.front());
                jobs_.pop_front();
                if (job.kind == Job::Kind::Sample && queuedSamples_ > 0) --queuedSamples_;
                have = true;
            }
        }
        if (!have) {
            WaitForSingleObject(wake_, INFINITE);
            continue;
        }
        if (job.kind != Job::Kind::Release && Stale(job.run)) continue;
        try {
            Execute(job);
        } catch (...) { // only memory can run out here
            LearnEvent e;
            e.progress = learner_.Progress();
            learner_ = HudLearner{};
            e.kind = job.kind == Job::Kind::Save ? LearnEvent::Kind::SaveFailed : LearnEvent::Kind::Failed;
            e.run = job.run;
            e.failure = LearnFailure::NoMemory;
            e.saveStatus = MaskStatus::NoMemory;
            Post(std::move(e));
        }
    }
}

void LearnHudWorker::Execute(Job& job) {
    const MaskCancel cancelled = [this, run = job.run]() { return Stale(run); };
    auto freeSpare = [this] {
        std::vector<std::vector<uint16_t>> spare; // released after the lock
        std::lock_guard<std::mutex> lock(mutex_);
        spare.swap(spare_);
    };
    LearnEvent e;
    e.run = job.run;
    switch (job.kind) {
    case Job::Kind::Release:
        sampling_ = false;
        learner_ = HudLearner{};
        freeSpare();
        draft_.reset();
        base_.reset();
        baseSized_.reset();
        return;
    case Job::Kind::Begin:
        learner_.Reset(job.w, job.h);
        sampling_ = true;
        draft_.reset();
        baseSized_.reset();
        base_ = std::move(job.base);
        invertBase_ = job.invert;
        return;
    case Job::Kind::Sample: {
        if (!sampling_) return; // it was on its way when the recording ended
        learner_.Add(LearnFrameFromHalves(job.texels.data(), job.w, job.h));
        const LearnProgress p = learner_.Progress();
        std::lock_guard<std::mutex> lock(mutex_);
        if (progressRun_ == job.run) progress_ = p;
        if (!Stale(job.run) && spare_.size() < kMaxQueuedSamples) spare_.push_back(std::move(job.texels));
        return;
    }
    case Job::Kind::Finish:
        e.failure = learner_.Finish(draft_, cancelled);
        e.progress = learner_.Progress();
        learner_ = HudLearner{}; // the samples are not needed any more
        sampling_ = false;
        freeSpare();
        if (e.failure != LearnFailure::None) {
            if (e.failure != LearnFailure::Cancelled) Post(std::move(e));
            return;
        }
        LearnedMaskSize(draft_->srcW, draft_->srcH, base_.get(), outW_, outH_);
        if (base_) baseSized_ = ResampleCoverage(*base_, invertBase_, outW_, outH_);
        base_.reset();
        e.kind = LearnEvent::Kind::Draft;
        e.draft = draft_;
        e.included = draft_->AllRegions();
        e.pixels = BuildLearnedMask(*draft_, e.included, outW_, outH_, baseSized_.get(), &e.coverage);
        Post(std::move(e));
        return;
    case Job::Kind::Rebuild:
        if (!draft_) return;
        e.kind = LearnEvent::Kind::Preview;
        e.included = job.included;
        e.pixels = BuildLearnedMask(*draft_, job.included, outW_, outH_, baseSized_.get(), &e.coverage);
        Post(std::move(e));
        return;
    case Job::Kind::Save: {
        e.saveStatus = MaskStatus::WorkerFailed;
        if (draft_) {
            const MaskPixels mask = BuildLearnedMask(*draft_, job.included, outW_, outH_, baseSized_.get());
            e.saveStatus = SaveLearnedMask(job.dir, *mask, cancelled, e.leaf, nullptr, &saveCommitMutex_);
        }
        e.kind = e.saveStatus == MaskStatus::Ready ? LearnEvent::Kind::Saved : LearnEvent::Kind::SaveFailed;
        Post(std::move(e));
        return;
    }
    }
}

} // namespace wgc_itm

// Clean-room FP16 linear scRGB inverse tone mapper pipeline (HLSL SM5).
// All image surfaces are DXGI_FORMAT_R16G16B16A16_FLOAT.
// Contains protected luminance RCAS (adapted from AMD FidelityFX RCAS, MIT), the optional RenoFX ITM
// curve (ported from RenoFX, MIT; see THIRD_PARTY_NOTICES.txt),
// two-scale FP16 debanding, OKLab gamut mapping, TwoSum compensated reduction, and a
// Lilium-style HDR analysis (metrics, PQ waveform, CIE 1976 u'v' diagram, false-color views).

static const uint FLAG_RCAS          = 1u << 0;
static const uint FLAG_DENOISE       = 1u << 1;
static const uint FLAG_DEBAND        = 1u << 2;
static const uint FLAG_MULTISCALE    = 1u << 3;
static const uint FLAG_ANIMATE_TAPS  = 1u << 4;
static const uint FLAG_MARGIN_DIMMER    = 1u << 5;
static const uint FLAG_LOCAL_HIGHLIGHTS = 1u << 6;
static const uint FLAG_OUTPUT_DITHER    = 1u << 7;

// Temporary view after the six saved ones: cyan where the custom UI mask applies.
static const uint VIEW_MASK = 6u;

cbuffer FrameCB : register(b0) {
    uint width, height, frameIndex, flags;                                  // row 0  (0..15)
    float2 invSize; float scaleS, invS;                                     // row 1  (16..31)
    uint sourceEotf, curve, debugMode, adaptation;                          // row 2  (32..47)
    float paper, peak, targetGamma, saturation;                             // row 3  (48..63)
    float expansionStart, rationalShape, split, dt;                         // row 4  (64..79)
    float rcasAmount, fineRadius, wideRadius, T;                            // row 5  (80..95)
    float grainLimit, feather, marginWhite, tau;                            // row 6  (96..111)
    float4 margins;                                                         // row 7  (112..127) top, bottom, left, right
    uint tileCount, minHdrPixels, resetState, epoch;                        // row 8  (128..143)
    float aplLow, aplHigh, aplFloor, hdrRatio;                              // row 9  (144..159)
    uint transport, freshFrame, sourceMode, gamutTarget;                    // row 10 (160..175)
    float emissiveLift, highlightSat, specularBlowout, localHighlightFloor; // row 11 (176..191)
    uint hansW, hansH, maskActive, maskInvert;                              // row 12 (192..207)
    float renofxStart, renofxRamp, renofxGamutExp, padReno;                 // row 13 (208..223)
};

struct TileRecord {
    uint valid;
    uint bright;
    uint wide;
    uint invalid;
    float sumY;
    float compensation;
    float maxY;
    float pad;
};

struct StateRecord {
    uint bypass;
    uint valid;
    uint evidence;
    uint epoch;
    float meanY;
    float workingPeak;
    float peakGoal;
    float initialized;
};

// Analysis overlay constants (ABI: AnalysisCB in common.h, 80 bytes).
cbuffer AnalysisCB : register(b1) {
    uint viewMode, panelFlags, aPad0, aPad1;         // row 0
    float4 hudRect;                                  // row 1: x, y, w, h (pixels)
    float4 waveRect;                                 // row 2
    float4 cieRect;                                  // row 3
    float panelNits, panelAlpha, panelScale, aPad2;  // row 4
};

struct LiliumTile {
    float maxY;
    float maxCll;
    float minY;
    float sumY;
    float compY;
    uint valid;
    uint gtPaper;
    uint gt1000;
    uint c709;
    uint cP3;
    uint c2020;
    uint cOog;
};

struct LiliumMetrics {
    float maxY;
    float maxCll;
    float minY;
    float meanY;
    uint valid;
    uint gtPaper;
    uint gt1000;
    uint c709;
    uint cP3;
    uint c2020;
    uint cOog;
    uint pad;
};

Texture2D<float4> tRaw : register(t0);
Texture2D<float4> tImg : register(t1);
StructuredBuffer<TileRecord> tTiles : register(t2);
StructuredBuffer<StateRecord> tPrevState : register(t3);

RWTexture2D<float4> uOutA : register(u0);
RWStructuredBuffer<TileRecord> uTiles : register(u1);
RWStructuredBuffer<StateRecord> uCurrState : register(u2);

Texture2D<float4> tFinal : register(t4);
Texture2D<uint> tWave : register(t5);
Texture2D<uint> tCie : register(t6);
Texture2D<float4> tHud : register(t7);
StructuredBuffer<LiliumTile> tLiliumTiles : register(t8);
Texture2D<float4> tHans : register(t9);
Texture2D<float> tUiMask : register(t10);
SamplerState sLinear : register(s0);

RWStructuredBuffer<LiliumTile> uLiliumTiles : register(u3);
RWTexture2D<uint> uWave : register(u4);
RWTexture2D<uint> uCie : register(u5);
RWStructuredBuffer<LiliumMetrics> uMetrics : register(u6);
RWTexture2D<float4> uHansOut : register(u7);

static const uint WAVE_W = 512u;
static const uint WAVE_H = 256u;
static const uint CIE_SIZE = 256u;
static const float CIE_RANGE = 0.65f;
static const float PQ_AT_0001 = 0.00630238f; // PQ OETF of 0.001 nits (bottom of the waveform)

// Exact CIE-primary-derived D65 matrices for gamut classification.
static const float3x3 M_709_TO_P3 = float3x3(
    0.8224619687f, 0.1775380313f, 0.0f,
    0.0331941989f, 0.9668058011f, 0.0f,
    0.0170826307f, 0.0723974407f, 0.9105199286f
);
static const float3x3 M_709_TO_XYZ = float3x3(
    0.4123907993f, 0.3575843394f, 0.1804807884f,
    0.2126390059f, 0.7151686788f, 0.0721923154f,
    0.0193308187f, 0.1191947798f, 0.9505321522f
);
static const float3x3 M_XYZ_TO_709 = float3x3(
     3.2409699419f, -1.5373831776f, -0.4986107603f,
    -0.9692436363f,  1.8759675015f,  0.0415550574f,
     0.0556300797f, -0.2039769589f,  1.0569715142f
);

static const float3 LUMA_709  = float3(0.2126390059f, 0.7151686788f, 0.0721923154f);
static const float3 LUMA_YF   = float3(0.220118f,     0.692514f,     0.087368f);
static const float3 RCAS_LUMA = float3(0.212639003f,  0.715168654f,  0.0721923187f);
static const float3 LUMA_2020 = float3(0.2627002120f, 0.6779980715f, 0.0593017165f);

// Ottosson OKLab & BT.2087 D65 matrices (row matrices with column vectors).
static const float3x3 RGB709_TO_LMS = float3x3(
    0.4122214708f, 0.5363325363f, 0.0514459929f,
    0.2119034982f, 0.6806995451f, 0.1073969566f,
    0.0883024619f, 0.2817188376f, 0.6299787005f
);
static const float3x3 LMS_ROOT_TO_LAB = float3x3(
    0.2104542553f,  0.7936177850f, -0.0040720468f,
    1.9779984951f, -2.4285922050f,  0.4505937099f,
    0.0259040371f,  0.7827717662f, -0.8086757660f
);
static const float3x3 LAB_TO_LMS_ROOT = float3x3(
    1.0f,  0.3963377922f,  0.2158037581f,
    1.0f, -0.1055613423f, -0.0638541748f,
    1.0f, -0.0894841821f, -1.2914855379f
);
static const float3x3 LMS_TO_RGB709 = float3x3(
     4.0767416613f, -3.3077115904f,  0.2309699287f,
    -1.2684380041f,  2.6097574007f, -0.3413193963f,
    -0.0041960865f, -0.7034186145f,  1.7076147009f
);
static const float3x3 LMS_TO_P3 = float3x3(
     3.1277689866f, -2.2571357955f,  0.1293668086f,
    -1.0910090471f,  2.4133317580f, -0.3223227106f,
    -0.0260108133f, -0.5080413255f,  1.5340521388f
);
static const float3x3 LMS_TO_RGB2020 = float3x3(
     2.1399067357f, -1.2463895088f,  0.1064827730f,
    -0.8847358625f,  2.1632309821f, -0.2784951194f,
    -0.0485737580f, -0.4545031429f,  1.5030769009f
);
static const float3x3 P3_TO_2020 = float3x3(
     0.7538330343f,  0.1985973691f,  0.0475695966f,
     0.0457438490f,  0.9417772199f,  0.0124789313f,
    -0.0012103403f,  0.0176017173f,  0.9836086230f
);
static const float3x3 RGB709_TO_2020 = float3x3(
    0.6274038959f, 0.3292830384f, 0.0433130657f,
    0.0690972894f, 0.9195403951f, 0.0113623156f,
    0.0163914389f, 0.0880133079f, 0.8955952532f
);
static const float3x3 RGB2020_TO_709 = float3x3(
     1.6604910021f, -0.5876411388f, -0.0728498633f,
    -0.1245504745f,  1.1328998971f, -0.0083494226f,
    -0.0181507634f, -0.1005788980f,  1.1187296614f
);

float Max3(float3 v) { return max(v.r, max(v.g, v.b)); }
float Min3(float3 v) { return min(v.r, min(v.g, v.b)); }

float SafePow(float x, float e) {
    return (x > 0.0f) ? pow(max(x, 1e-20f), e) : 0.0f;
}

// 0 = inside Rec.709, 1 = DCI-P3 only, 2 = BT.2020 only, 3 = outside BT.2020.
// The tolerance scales with magnitude so FP16 rounding of boundary colors never reclassifies them.
uint GamutClass(float3 c) {
    float tol = max(1e-4f, 1e-3f * Max3(abs(c)));
    if (any(mul(RGB709_TO_2020, c) < -tol)) return 3u;
    if (any(mul(M_709_TO_P3, c) < -tol)) return 2u;
    if (any(c < -tol)) return 1u;
    return 0u;
}

// False-color analysis views of a final scRGB pixel (modes 2 = nit heatmap, 4 = gamut, 5 = clip).
float3 AnalysisViewColor(float3 c, uint mode, float paperN, float peakN) {
    float y = dot(c, LUMA_709) * 80.0f;
    float gray = saturate(y / max(paperN, 1.0f)) * 1.5f; // neutral 0..120 nits
    if (mode == 2u) {
        float3 pal = float3(0.03f, 0.03f, 0.06f);
        if (y >= 1.0f)            pal = float3(0.05f, 0.10f, 0.80f);
        if (y >= 10.0f)           pal = float3(0.00f, 0.60f, 0.80f);
        if (y >= 100.0f)          pal = float3(0.00f, 0.70f, 0.10f);
        if (y >= paperN)          pal = float3(0.90f, 0.80f, 0.00f);
        if (y >= 400.0f)          pal = float3(1.00f, 0.35f, 0.00f);
        if (y >= 1000.0f)         pal = float3(0.90f, 0.00f, 0.00f);
        if (y >= 0.99f * peakN)   pal = float3(1.00f, 0.00f, 1.00f);
        return pal * 2.0f; // ~160 nits
    }
    if (mode == 4u) {
        uint cls = GamutClass(c);
        if (cls == 1u) return float3(0.00f, 0.85f, 0.45f) * 2.0f;
        if (cls == 2u) return float3(1.00f, 0.22f, 0.00f) * 2.0f;
        if (cls == 3u) return float3(1.00f, 0.00f, 1.00f) * 2.0f;
        return gray.xxx;
    }
    if (mode == 5u) {
        if (y >= 0.99f * peakN) return float3(1.00f, 0.00f, 1.00f) * 2.0f;
        if (y > 1000.0f)        return float3(1.00f, 0.02f, 0.02f) * 2.0f;
        if (y > paperN)         return float3(1.00f, 0.82f, 0.00f) * 2.0f;
        return gray.xxx;
    }
    return c;
}

float3 SafePow3(float3 x, float e) {
    return float3(SafePow(x.r, e), SafePow(x.g, e), SafePow(x.b, e));
}

float3 MulUnitSum(float3x3 m, float3 v) {
    return float3(
        v.b + m[0].x * (v.r - v.b) + m[0].y * (v.g - v.b),
        v.b + m[1].x * (v.r - v.b) + m[1].y * (v.g - v.b),
        v.b + m[2].x * (v.r - v.b) + m[2].y * (v.g - v.b)
    );
}

// Recover 8-bit integer code [0..255] from linear scRGB WGC sample.
// Uses explicit if/else so unused transport branches never evaluate pow(0).
float Recover8Scalar(float s) {
    float l = saturate(s * invS);
    float v = 0.0f;
    if (transport == 0u) {
        v = SafePow(l, 1.0f / 2.2f);
    } else {
        v = (l <= 0.0031308f) ? (12.92f * l) : (1.055f * SafePow(l, 1.0f / 2.4f) - 0.055f);
    }
    return min(255.0f, floor(255.0f * saturate(v) + 0.5f));
}

float3 Recover8(float3 s) {
    return float3(Recover8Scalar(s.r), Recover8Scalar(s.g), Recover8Scalar(s.b));
}

float3 DecodeSource(float3 v) {
    if (sourceEotf == 0u) return SafePow3(v, 2.2f);
    if (sourceEotf == 1u) return SafePow3(v, 2.4f);
    return float3(
        (v.r <= 0.04045f) ? (v.r / 12.92f) : SafePow((v.r + 0.055f) / 1.055f, 2.4f),
        (v.g <= 0.04045f) ? (v.g / 12.92f) : SafePow((v.g + 0.055f) / 1.055f, 2.4f),
        (v.b <= 0.04045f) ? (v.b / 12.92f) : SafePow((v.b + 0.055f) / 1.055f, 2.4f)
    );
}

// Knuth's branchless 6-op TwoSum merge preserving exact = s - c.
void TwoSumMerge(inout float sa, inout float ca, float sb, float cb) {
    precise float t = sa + sb;
    precise float v = t - sa;
    precise float e = (sa - (t - v)) + (sb - v);
    ca = (ca + cb) - e;
    sa = t;
}

// Decorrelated PCG-based uniform [0, 1) hash for symmetric triangular-PDF dithering.
uint PcgHash(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float HashUniform01(uint2 px, uint frame, uint seed) {
    uint h = PcgHash(px.x ^ PcgHash(px.y ^ PcgHash(frame ^ seed)));
    return float(h) * (1.0f / 4294967296.0f);
}

float Noise(float2 pixel, float salt) {
    float f = ((flags & FLAG_ANIMATE_TAPS) != 0u) ? float(frameIndex & 63u) : 0.0f;
    float2 p = pixel + 47.0f * salt + 5.588238f * f;
    return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
}

float3 FetchClamped(Texture2D<float4> tex, int2 p) {
    int2 hi = int2(int(width) - 1, int(height) - 1);
    return tex.Load(int3(clamp(p, int2(0, 0), hi), 0)).rgb;
}

static const float PQ_M1 = 0.1593017578125f;
static const float PQ_M2 = 78.84375f;
static const float PQ_C1 = 0.8359375f;
static const float PQ_C2 = 18.8515625f;
static const float PQ_C3 = 18.6875f;

float PqEncode1(float nits) {
    if (nits <= 0.0f) return 0.0f;
    float x = SafePow(nits * 0.0001f, PQ_M1);
    return SafePow((PQ_C1 + PQ_C2 * x) / (1.0f + PQ_C3 * x), PQ_M2);
}

float PqDecode1(float q) {
    if (q <= 0.0f) return 0.0f;
    float e = SafePow(q, 1.0f / PQ_M2);
    return 10000.0f * SafePow(max(e - PQ_C1, 0.0f) / max(PQ_C2 - PQ_C3 * e, 1e-9f), 1.0f / PQ_M1);
}

// ============================================================================
// Fullscreen clockwise triangle
// ============================================================================
float4 VS_Quad(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2(id == 1u ? 2.0f : 0.0f, id == 2u ? 2.0f : 0.0f);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

// ============================================================================
// Pass 0a: CS_Unpack (16x16)
// ============================================================================
#ifdef COMPUTE_STAGE
groupshared uint gValid[256];
groupshared uint gBright[256];
groupshared uint gWide[256];
groupshared uint gInvalid[256];
groupshared float gSumY[256];
groupshared float gCompY[256];
groupshared float gMaxY[256];

[numthreads(16, 16, 1)]
void CS_Unpack(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gidx : SV_GroupIndex) {
    uint lv = 0u;
    uint lb = 0u;
    uint lw = 0u;
    uint li = 0u;
    float ls = 0.0f;
    float lc = 0.0f;
    float lm = 0.0f;

    if (dtid.x < width && dtid.y < height) {
        float4 raw = tRaw.Load(int3(dtid.xy, 0));
        // [P0-2] Trigger invalid strictly on nonfinite RGB/A; NEVER fail on raw.a != 1.0.
        bool isFinite = all(isfinite(raw.rgb)) && isfinite(raw.a);
        if (!isFinite) {
            li = 1u;
            uOutA[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        } else {
            lv = 1u;
            bool isWide = (Min3(raw.rgb) < (-0.02f * scaleS));
            bool isBright = (Max3(raw.rgb) > (hdrRatio * scaleS)) || isWide;
            lb = isBright ? 1u : 0u;
            lw = isWide ? 1u : 0u;

            float3 codes = Recover8(raw.rgb);
            // [P1-4] Always write alpha 0.0 so Deband Gate preview reads 0 when filters are off.
            uOutA[dtid.xy] = float4(codes, 0.0f);

            if (adaptation != 0u) {
                float3 lin = DecodeSource(saturate(codes * (1.0f / 255.0f)));
                float y = dot(lin, LUMA_709);
                ls = y;
                lm = y;
            }
        }
    }

    gValid[gidx] = lv;
    gBright[gidx] = lb;
    gWide[gidx] = lw;
    gInvalid[gidx] = li;
    gSumY[gidx] = ls;
    gCompY[gidx] = lc;
    gMaxY[gidx] = lm;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128u; stride > 0u; stride >>= 1u) {
        if (gidx < stride) {
            gValid[gidx] += gValid[gidx + stride];
            gBright[gidx] += gBright[gidx + stride];
            gWide[gidx] += gWide[gidx + stride];
            gInvalid[gidx] += gInvalid[gidx + stride];
            float sa = gSumY[gidx];
            float ca = gCompY[gidx];
            TwoSumMerge(sa, ca, gSumY[gidx + stride], gCompY[gidx + stride]);
            gSumY[gidx] = sa;
            gCompY[gidx] = ca;
            gMaxY[gidx] = max(gMaxY[gidx], gMaxY[gidx + stride]);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u) {
        uint tilesX = (width + 15u) / 16u;
        uint tileIdx = gid.y * tilesX + gid.x;
        TileRecord rec;
        rec.valid = gValid[0];
        rec.bright = gBright[0];
        rec.wide = gWide[0];
        rec.invalid = gInvalid[0];
        rec.sumY = gSumY[0];
        rec.compensation = gCompY[0];
        rec.maxY = gMaxY[0];
        rec.pad = 0.0f;
        uTiles[tileIdx] = rec;
    }
}

// ============================================================================
// Pass 0b: CS_ReduceState (256x1, single group)
// ============================================================================
[numthreads(256, 1, 1)]
void CS_ReduceState(uint gidx : SV_GroupIndex) {
    uint lv = 0u;
    uint lb = 0u;
    uint li = 0u;
    float ls = 0.0f;
    float lc = 0.0f;
    float lm = 0.0f;

    for (uint i = gidx; i < tileCount; i += 256u) {
        TileRecord rec = tTiles[i];
        lv += rec.valid;
        lb += rec.bright;
        li += rec.invalid;
        TwoSumMerge(ls, lc, rec.sumY, rec.compensation);
        lm = max(lm, rec.maxY);
    }

    gValid[gidx] = lv;
    gBright[gidx] = lb;
    gInvalid[gidx] = li;
    gSumY[gidx] = ls;
    gCompY[gidx] = lc;
    gMaxY[gidx] = lm;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128u; stride > 0u; stride >>= 1u) {
        if (gidx < stride) {
            gValid[gidx] += gValid[gidx + stride];
            gBright[gidx] += gBright[gidx + stride];
            gInvalid[gidx] += gInvalid[gidx + stride];
            float sa = gSumY[gidx];
            float ca = gCompY[gidx];
            TwoSumMerge(sa, ca, gSumY[gidx + stride], gCompY[gidx + stride]);
            gSumY[gidx] = sa;
            gCompY[gidx] = ca;
            gMaxY[gidx] = max(gMaxY[gidx], gMaxY[gidx + stride]);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u) {
        StateRecord prev = tPrevState[0];
        uint totalValid = gValid[0];
        uint totalEvidence = gBright[0];
        uint totalInvalid = gInvalid[0];

        precise float totalSum = gSumY[0] - gCompY[0];
        float meanY = (totalValid > 0u) ? (totalSum / float(totalValid)) : 0.0f;

        // [P3-2] Preserve prev.bypass across resetState=1; only a new attach zeros prevState.
        uint bypassed = (prev.bypass != 0u) ? 1u : 0u;
        if (sourceMode != 1u || totalInvalid > 0u || totalEvidence >= minHdrPixels) {
            bypassed = 1u;
        }

        float W = paper;
        float P = max(peak, W);
        float goal = P;
        float workingPeak = P;

        if (adaptation != 0u && bypassed == 0u) {
            float tApl = smoothstep(aplLow, max(aplLow + 1e-5f, aplHigh), meanY);
            goal = lerp(P, max(W, aplFloor * P), tApl);
            goal = clamp(goal, W, P);

            bool hasPrev = (prev.initialized >= 0.5f) && (resetState == 0u) && (prev.epoch == epoch);
            if (!hasPrev) {
                workingPeak = goal;
            } else if (freshFrame == 0u) {
                workingPeak = clamp(prev.workingPeak, W, P);
                goal = clamp(prev.peakGoal, W, P);
            } else if (goal <= prev.workingPeak) {
                workingPeak = goal;
            } else {
                float safeDt = max(dt, 0.0f);
                float safeTau = max(tau, 0.001f);
                float alpha = 1.0f - exp(-safeDt / safeTau);
                workingPeak = prev.workingPeak + (goal - prev.workingPeak) * alpha;
                workingPeak = clamp(workingPeak, W, P);
            }
        }

        StateRecord outState;
        outState.bypass = bypassed;
        outState.valid = totalValid;
        outState.evidence = totalEvidence;
        outState.epoch = epoch;
        outState.meanY = meanY;
        outState.workingPeak = workingPeak;
        outState.peakGoal = goal;
        outState.initialized = (adaptation != 0u) ? 1.0f : 0.0f;
        uCurrState[0] = outState;
    }
}

// ============================================================================
// Lilium-style analysis: CS_LiliumAnalyze (16x16) + CS_LiliumReduce (256x1)
// ============================================================================
groupshared float aMaxY[256];
groupshared float aMaxCll[256];
groupshared float aMinY[256];
groupshared float aSumY[256];
groupshared float aCompY[256];
groupshared uint aValid[256];
groupshared uint aGtPaper[256];
groupshared uint aGt1000[256];
groupshared uint a709[256];
groupshared uint aP3[256];
groupshared uint a2020[256];
groupshared uint aOog[256];

void LiliumStore(uint i, LiliumTile t) {
    aMaxY[i] = t.maxY;
    aMaxCll[i] = t.maxCll;
    aMinY[i] = t.minY;
    aSumY[i] = t.sumY;
    aCompY[i] = t.compY;
    aValid[i] = t.valid;
    aGtPaper[i] = t.gtPaper;
    aGt1000[i] = t.gt1000;
    a709[i] = t.c709;
    aP3[i] = t.cP3;
    a2020[i] = t.c2020;
    aOog[i] = t.cOog;
}

LiliumTile LiliumEmpty() {
    LiliumTile t;
    t.maxY = -1e30f;
    t.maxCll = -1e30f;
    t.minY = 1e30f;
    t.sumY = 0.0f;
    t.compY = 0.0f;
    t.valid = 0u;
    t.gtPaper = 0u;
    t.gt1000 = 0u;
    t.c709 = 0u;
    t.cP3 = 0u;
    t.c2020 = 0u;
    t.cOog = 0u;
    return t;
}

void LiliumTreeStep(uint i, uint j) {
    aMaxY[i] = max(aMaxY[i], aMaxY[j]);
    aMaxCll[i] = max(aMaxCll[i], aMaxCll[j]);
    aMinY[i] = min(aMinY[i], aMinY[j]);
    float sa = aSumY[i];
    float ca = aCompY[i];
    TwoSumMerge(sa, ca, aSumY[j], aCompY[j]);
    aSumY[i] = sa;
    aCompY[i] = ca;
    aValid[i] += aValid[j];
    aGtPaper[i] += aGtPaper[j];
    aGt1000[i] += aGt1000[j];
    a709[i] += a709[j];
    aP3[i] += aP3[j];
    a2020[i] += a2020[j];
    aOog[i] += aOog[j];
}

[numthreads(16, 16, 1)]
void CS_LiliumAnalyze(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    LiliumTile t = LiliumEmpty();
    if (id.x < width && id.y < height) {
        float3 c = tFinal.Load(int3(id.xy, 0)).rgb;
        if (all(isfinite(c))) {
            float y = 80.0f * dot(c, LUMA_709);
            float cll = Max3(mul(RGB709_TO_2020, c)) * 80.0f;
            if (abs(y) < 1e20f && abs(cll) < 1e20f) {
                t.valid = 1u;
                t.maxY = y;
                t.maxCll = cll;
                t.minY = y;
                t.sumY = y;
                t.gtPaper = (y > paper) ? 1u : 0u;
                t.gt1000 = (y > 1000.0f) ? 1u : 0u;
                uint cls = GamutClass(c);
                t.c709 = (cls == 0u) ? 1u : 0u;
                t.cP3 = (cls == 1u) ? 1u : 0u;
                t.c2020 = (cls == 2u) ? 1u : 0u;
                t.cOog = (cls == 3u) ? 1u : 0u;

                uint stride = (width > 1920u) ? 2u : 1u;
                if ((id.x % stride) == 0u && (id.y % stride) == 0u) {
                    float tn = saturate((PqEncode1(clamp(y, 0.001f, 10000.0f)) - PQ_AT_0001) / (1.0f - PQ_AT_0001));
                    uint wx = min(WAVE_W - 1u, (id.x * WAVE_W) / width);
                    uint wy = min(WAVE_H - 1u, (uint)((1.0f - tn) * ((float)WAVE_H - 0.001f)));
                    InterlockedAdd(uWave[uint2(wx, wy)], 1u);

                    float3 xyz = mul(M_709_TO_XYZ, c);
                    float den = xyz.x + 15.0f * xyz.y + 3.0f * xyz.z;
                    if (xyz.y > 1e-6f && den > 1e-6f) {
                        float2 uv = float2(4.0f * xyz.x, 9.0f * xyz.y) / den;
                        if (all(uv >= 0.0f) && all(uv < CIE_RANGE)) {
                            uint cx = min(CIE_SIZE - 1u, (uint)(uv.x * ((float)CIE_SIZE / CIE_RANGE)));
                            uint cy = min(CIE_SIZE - 1u, (uint)(uv.y * ((float)CIE_SIZE / CIE_RANGE)));
                            InterlockedAdd(uCie[uint2(cx, CIE_SIZE - 1u - cy)], 1u);
                        }
                    }
                }
            }
        }
    }

    LiliumStore(gi, t);
    [unroll]
    for (uint s = 128u; s > 0u; s >>= 1u) {
        GroupMemoryBarrierWithGroupSync();
        if (gi < s) LiliumTreeStep(gi, gi + s);
    }

    if (gi == 0u) {
        LiliumTile o;
        o.maxY = aMaxY[0];
        o.maxCll = aMaxCll[0];
        o.minY = aMinY[0];
        o.sumY = aSumY[0];
        o.compY = aCompY[0];
        o.valid = aValid[0];
        o.gtPaper = aGtPaper[0];
        o.gt1000 = aGt1000[0];
        o.c709 = a709[0];
        o.cP3 = aP3[0];
        o.c2020 = a2020[0];
        o.cOog = aOog[0];
        uLiliumTiles[gid.y * ((width + 15u) / 16u) + gid.x] = o;
    }
}

[numthreads(256, 1, 1)]
void CS_LiliumReduce(uint gi : SV_GroupIndex) {
    LiliumTile t = LiliumEmpty();
    for (uint i = gi; i < tileCount; i += 256u) {
        LiliumTile r = tLiliumTiles[i];
        if (r.valid == 0u) continue;
        t.maxY = max(t.maxY, r.maxY);
        t.maxCll = max(t.maxCll, r.maxCll);
        t.minY = min(t.minY, r.minY);
        TwoSumMerge(t.sumY, t.compY, r.sumY, r.compY);
        t.valid += r.valid;
        t.gtPaper += r.gtPaper;
        t.gt1000 += r.gt1000;
        t.c709 += r.c709;
        t.cP3 += r.cP3;
        t.c2020 += r.c2020;
        t.cOog += r.cOog;
    }

    LiliumStore(gi, t);
    [unroll]
    for (uint s = 128u; s > 0u; s >>= 1u) {
        GroupMemoryBarrierWithGroupSync();
        if (gi < s) LiliumTreeStep(gi, gi + s);
    }

    if (gi == 0u) {
        LiliumMetrics m;
        uint v = aValid[0];
        precise float total = aSumY[0] - aCompY[0];
        m.maxY = (v > 0u) ? aMaxY[0] : 0.0f;
        m.maxCll = (v > 0u) ? aMaxCll[0] : 0.0f;
        m.minY = (v > 0u) ? aMinY[0] : 0.0f;
        m.meanY = (v > 0u) ? (total / float(v)) : 0.0f;
        m.valid = v;
        m.gtPaper = aGtPaper[0];
        m.gt1000 = aGt1000[0];
        m.c709 = a709[0];
        m.cP3 = aP3[0];
        m.c2020 = a2020[0];
        m.cOog = aOog[0];
        m.pad = 0u;
        uMetrics[0] = m;
    }
}

// ============================================================================
// Quarter-res HAnS local highlight modulator (clean-room Stojkovic et al. 2021)
// ============================================================================
[numthreads(8, 8, 1)]
void CS_HansDownsample(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= hansW || dtid.y >= hansH) return;
    int2 base = int2(dtid.xy) * 4;
    float minL = 1e30f;
    float maxL = -1e30f;
    float sumL = 0.0f;
    float cnt = 0.0f;
    [unroll]
    for (int dy = 0; dy < 4; ++dy) {
        [unroll]
        for (int dx = 0; dx < 4; ++dx) {
            int2 p = base + int2(dx, dy);
            if (p.x < int(width) && p.y < int(height)) {
                float3 v = saturate(tImg.Load(int3(p, 0)).rgb * (1.0f / 255.0f));
                float l = dot(v, LUMA_YF);
                minL = min(minL, l);
                maxL = max(maxL, l);
                sumL += l;
                cnt += 1.0f;
            }
        }
    }
    float meanL = (cnt > 0.0f) ? (sumL / cnt) : 0.0f;
    if (cnt == 0.0f) { minL = 0.0f; maxL = 0.0f; }
    uHansOut[dtid.xy] = float4(minL, meanL, maxL, 0.0f);
}

[numthreads(8, 8, 1)]
void CS_HansBlurH(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= hansW || dtid.y >= hansH) return;
    int maxX = int(hansW) - 1;
    int cy = int(dtid.y);
    float minL = 1e30f;
    float maxL = -1e30f;
    float sumL = 0.0f;
    [unroll]
    for (int k = -6; k <= 6; ++k) {
        int sx = clamp(int(dtid.x) + k, 0, maxX);
        float4 s = tHans.Load(int3(sx, cy, 0));
        minL = min(minL, s.r);
        sumL += s.g;
        maxL = max(maxL, s.b);
    }
    uHansOut[dtid.xy] = float4(minL, sumL * (1.0f / 13.0f), maxL, 0.0f);
}

[numthreads(8, 8, 1)]
void CS_HansBlurV(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= hansW || dtid.y >= hansH) return;
    int maxY = int(hansH) - 1;
    int cx = int(dtid.x);
    float minL = 1e30f;
    float maxL = -1e30f;
    float sumL = 0.0f;
    [unroll]
    for (int k = -6; k <= 6; ++k) {
        int sy = clamp(int(dtid.y) + k, 0, maxY);
        float4 s = tHans.Load(int3(cx, sy, 0));
        minL = min(minL, s.r);
        sumL += s.g;
        maxL = max(maxL, s.b);
    }
    float avgLocal = sumL * (1.0f / 13.0f);
    float localRange = max(0.0f, maxL - avgLocal);
    float areaFill = smoothstep(0.55f, 0.90f, avgLocal);
    float avail = lerp(1.0f, max(localHighlightFloor, smoothstep(0.02f, 0.25f, localRange)), areaFill);
    uHansOut[dtid.xy] = float4(avail, avgLocal, maxL, localRange);
}
#endif // COMPUTE_STAGE

// ============================================================================
// Pass 1: Protected Luminance RCAS (fixed 2.2 domain, code space [0..255])
// Adapted from AMD FidelityFX RCAS (MIT).
// ============================================================================
float RcasLum(int2 p) {
    float3 c = saturate(FetchClamped(tImg, p) * (1.0f / 255.0f));
    return dot(SafePow3(c, 2.2f), RCAS_LUMA);
}

float4 PS_ProtectedRCAS(float4 pos : SV_Position) : SV_Target {
    int2 ipos = int2(pos.xy);
    float3 E = FetchClamped(tImg, ipos);
    if ((flags & FLAG_RCAS) == 0u) {
        return float4(E, 0.0f);
    }

    float3 lin = SafePow3(saturate(E * (1.0f / 255.0f)), 2.2f);
    float e = dot(lin, RCAS_LUMA);
    float b = RcasLum(ipos + int2(0, -1));
    float d = RcasLum(ipos + int2(-1, 0));
    float f = RcasLum(ipos + int2(1, 0));
    float h = RcasLum(ipos + int2(0, 1));
    float ring = b + d + f + h;

    float mn = min(min(b, d), min(f, h));
    float mx = max(max(b, d), max(f, h));
    float lim = min(mx, 0.99f);
    float lo = min(mn, e);
    float hi = max(mx, e);

    float lobe = max(-mn / max(4.0f * lim, 1e-30f), (1.0f - lim) / min(4.0f * mn - 4.0f, -1e-30f));
    lobe = clamp(lobe, -0.1875f, 0.0f) * exp2(rcasAmount - 1.0f);
    if ((flags & FLAG_DENOISE) != 0u) {
        lobe *= 1.0f - 0.5f * saturate(abs(0.25f * ring - e) / max(hi - lo, 1e-30f));
    }

    float u = SafePow(hi, 1.0f / 2.2f);
    float v = SafePow(lo, 1.0f / 2.2f);
    lobe *= smoothstep(2.0f, 6.0f, 255.0f * (u - v)) * (1.0f - smoothstep(0.78f, 0.96f, u));
    if (lobe > -1e-5f) {
        return float4(E, 0.0f);
    }

    float gain = max(0.0f, (ring * lobe + e) / (1.0f + 4.0f * lobe)) / max(e, 1e-30f);
    float3 outCodes = 255.0f * saturate(SafePow3(max(lin * gain, 0.0f), 1.0f / 2.2f));
    return float4(outCodes, 0.0f);
}

// ============================================================================
// Passes 2 & 3: Two-scale FP16 debanding in code space
// ============================================================================
float ComputeDebandGate(int2 ipos, float3 centre) {
    float3 wobble = 0.0f;
    float3 slope = 0.0f;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        int2 dir = (i == 0) ? int2(1, 0) : (i == 1) ? int2(0, 1) : (i == 2) ? int2(1, 1) : int2(1, -1);
        float3 a = FetchClamped(tImg, ipos - 2 * dir);
        float3 b = FetchClamped(tImg, ipos - dir);
        float3 d = FetchClamped(tImg, ipos + dir);
        float3 e = FetchClamped(tImg, ipos + 2 * dir);
        float3 net = abs(e - a);
        wobble += abs(b - a) + abs(centre - b) + abs(d - centre) + abs(e - d) - net;
        slope = max(slope, net);
    }
    float grain = 0.25f * Max3(wobble);
    float edge = Max3(slope);
    return (1.0f - smoothstep(0.35f * grainLimit, grainLimit, grain))
         * (1.0f - smoothstep(T, 2.0f * T, edge));
}

float3 RunDebandPass(int2 ipos, float3 centre, float gate, float radiusParam, float saltA, float saltB) {
    float jitter = Noise(float2(ipos), saltA);
    float angle = 6.2831853f * Noise(float2(ipos), saltB);
    float3 sum = 0.0f;
    float weight = 0.25f;

    [unroll]
    for (int i = 0; i < 4; ++i) {
        float radius = max(1.0f, radiusParam * (float(i) + jitter) * 0.25f);
        float2 o = float2(cos(angle), sin(angle)) * radius;
        [unroll]
        for (int j = 0; j < 2; ++j) {
            int2 off = int2(floor(o + 0.5f));
            float3 d1 = FetchClamped(tImg, ipos + off) - centre;
            float3 d2 = FetchClamped(tImg, ipos - off) - centre;
            float dist = max(Max3(abs(d1)), Max3(abs(d2)));
            float w = saturate(T + 1.0f - dist);
            sum += 0.5f * w * (d1 + d2);
            weight += w;
            o = float2(-o.y, o.x);
        }
        angle += 2.3999632f;
    }
    return clamp(centre + sum * (gate / weight), 0.0f, 255.0f);
}

float4 PS_DebandFine(float4 pos : SV_Position) : SV_Target {
    int2 ipos = int2(pos.xy);
    float3 centre = FetchClamped(tImg, ipos);
    float gate = ComputeDebandGate(ipos, centre);
    if (gate > 0.0f) {
        centre = RunDebandPass(ipos, centre, gate, fineRadius, 5.0f, 7.0f);
    }
    return float4(centre, gate);
}

float4 PS_DebandWide(float4 pos : SV_Position) : SV_Target {
    int2 ipos = int2(pos.xy);
    float4 cur = tImg.Load(int3(clamp(ipos, int2(0, 0), int2(int(width) - 1, int(height) - 1)), 0));
    float3 centre = cur.rgb;
    float prevGate = ((flags & FLAG_MULTISCALE) != 0u) ? cur.a : 0.0f;
    float gate = ComputeDebandGate(ipos, centre);
    if (gate > 0.0f) {
        centre = RunDebandPass(ipos, centre, gate, wideRadius, 11.0f, 13.0f);
    }
    return float4(centre, max(prevGate, gate));
}

// ============================================================================
// Pass 4: PS_ITM_Present (Tone expansion, OKLab gamut map, dimmer, previews)
// ============================================================================
float ToneNits(float Y, float W, float P) {
    if (Y <= 0.0f) return 0.0f;
    float g = targetGamma;
    float g0 = (sourceEotf == 1u) ? 2.4f : 2.2f;
    float y = SafePow(saturate(Y), g / g0);
    if (y >= 1.0f) return P;

    float sdr = W * y;
    if (curve == 1u) {
        // Rational Two-Anchor
        float z = SafePow(0.5f, g);
        float zd = SafePow(z, rationalShape);
        float B = (1.0f / W - zd / P) / max(1.0f - zd, 1e-9f);
        float A = 1.0f / P - B;
        return clamp(y / max(A * SafePow(y, rationalShape) + B, 1e-9f), 0.0f, P);
    }

    // Smooth C2 Quartic PQ curve (q''(0) = q''(1) = 0, exact SDR identity below knee)
    if (P <= W + 1e-6f) return clamp(sdr, 0.0f, P);
    float knee = W * SafePow(expansionStart, g);
    if (sdr <= knee) return clamp(sdr, 0.0f, P);
    float x0 = PqEncode1(knee);
    float span = PqEncode1(W) - x0;
    float rise = PqEncode1(P) - x0;
    float t = saturate((PqEncode1(sdr) - x0) / max(span, 1e-9f));
    float q = t * t * t * (2.0f - t);
    return clamp(PqDecode1(x0 + span * t + (rise - span) * q), 0.0f, P);
}

bool InsideTarget(float3 v, uint target) {
    if (!all(isfinite(v))) return false;
    if (Min3(v) < 0.0f || Max3(v) > 1.0f) return false;
    if (target == 1u) {
        // For Display P3, also ensure conversion into BT.2020 remains strictly non-negative.
        float3 b20 = MulUnitSum(P3_TO_2020, v);
        if (!all(isfinite(b20)) || Min3(b20) < 0.0f || Max3(b20) > 1.0f) return false;
    }
    return true;
}

float3 LabToTargetMat(float L, float2 ab, float3x3 lmsToTarget) {
    float3 r = mul(LAB_TO_LMS_ROOT, float3(L, ab));
    float3 lms = r * r * r;
    return MulUnitSum(lmsToTarget, lms);
}

float3 TargetTo2020(float3 v, uint target) {
    if (target == 0u) return MulUnitSum(RGB709_TO_2020, v);
    if (target == 1u) return MulUnitSum(P3_TO_2020, v);
    return v;
}

// Vibrance plus Highlight Color Boost for one pixel. Exactly Vibrance up to Normal White.
float EffectiveSaturation(float tone, float W) {
    float stops = max(0.0f, log2(max(tone, 1e-6f) / max(W, 1.0f)));
    float taper = 1.0f / (1.0f + 0.35f * stops * stops);
    return saturation + highlightSat * smoothstep(0.0f, 1.0f, stops) * taper;
}

float3 MapGamutTarget(float3 rel709, float tone, float W) {
    float effSat = EffectiveSaturation(tone, W);

    float3 directTarget = (gamutTarget == 0u) ? rel709
                        : (gamutTarget == 1u) ? MulUnitSum(M_709_TO_P3, rel709)
                                              : MulUnitSum(RGB709_TO_2020, rel709);
    if (effSat == 1.0f && InsideTarget(directTarget, gamutTarget)) {
        return saturate(TargetTo2020(directTarget, gamutTarget));
    }

    // Pre-select the target matrix once before the bisection loops (avoids per-iteration branching).
    float3x3 lmsToTarget = (gamutTarget == 0u) ? LMS_TO_RGB709
                         : (gamutTarget == 1u) ? LMS_TO_P3
                                               : LMS_TO_RGB2020;

    // Positive-cone guard before cube root prevents shadow NaN/radial blowup.
    float3 lmsLin = max(MulUnitSum(RGB709_TO_LMS, rel709), 0.0f);
    float3 lmsRoot = SafePow3(lmsLin, 1.0f / 3.0f);
    float3 lab = mul(LMS_ROOT_TO_LAB, lmsRoot);
    float L = clamp(lab.x, 0.0f, 1.0f);
    float2 ab = lab.yz;

    if (effSat > 1.0f) {
        // Bisect target gamut boundary multiplier in [1.0, 4.0] (10 steps), then apply
        // smooth Neutwo/hyperbolic easing so saturation boost never hard-clips.
        float lo = 1.0f;
        float hi = 4.0f;
        [loop]
        for (int i = 0; i < 10; ++i) {
            float mid = 0.5f * (lo + hi);
            if (InsideTarget(LabToTargetMat(L, lab.yz * mid, lmsToTarget), gamutTarget)) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        float extra = effSat - 1.0f;
        float headroom = max(lo - 1.0f, 1e-5f);
        float ratio = extra / headroom;
        float easedScale = 1.0f + extra * rsqrt(1.0f + ratio * ratio);
        ab = lab.yz * easedScale;
    } else {
        ab = lab.yz * effSat;
    }

    float3 candidate = LabToTargetMat(L, ab, lmsToTarget);
    if (!InsideTarget(candidate, gamutTarget)) {
        float lo = 0.0f;
        float hi = 1.0f;
        [loop]
        for (int i = 0; i < 14; ++i) {
            float mid = 0.5f * (lo + hi);
            if (InsideTarget(LabToTargetMat(L, ab * mid, lmsToTarget), gamutTarget)) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        candidate = LabToTargetMat(L, ab * lo, lmsToTarget);
    }
    return saturate(TargetTo2020(saturate(candidate), gamutTarget));
}

// ============================================================================
// RenoFX ITM (curve == 2). Ported from RenoFX, MIT License, Copyright (c) 2026 Carlos Lopez:
// https://github.com/clshortfuse/renofx at commit 0d2c6668 (see THIRD_PARTY_NOTICES.txt).
// ============================================================================
// Working space of the curve: D65, encloses Display P3. Rows sum to 1, so grays stay gray.
static const float3x3 BT709_TO_ITM = float3x3(
    0.661046094f, 0.268235362f, 0.070718544f,
    0.072510637f, 0.917026049f, 0.010463314f,
    0.021325392f, 0.089591028f, 0.889083580f
);
static const float3x3 ITM_TO_BT709 = float3x3(
     1.565554472f, -0.446280922f, -0.119273550f,
    -0.123504301f,  1.126943255f, -0.003438953f,
    -0.025105835f, -0.102855222f,  1.127961057f
);

// CInfinityTransition: 0 to 1 with every derivative zero at both ends.
float RenoFxTransition(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return rcp(1.0f + exp2(clamp((1.0f - 2.0f * t) / max(t * (1.0f - t), 1e-12f), -80.0f, 80.0f)));
}

// CInfinityInverseTonemap with input peak 1: identity up to start, then a smooth rise to peakMult at 1.
float RenoFxCurve1(float x, float peakMult, float start, float ramp) {
    if (x <= start || peakMult <= 1.0f) return x;
    if (x >= 1.0f) return x * peakMult;
    float r = max(1.0f - start, 1e-6f);
    float L = max(peakMult - start, r + 1e-6f);
    float u = (x - start) / r;
    float s = 1.0f - r / L;
    float p = rcp(max(ramp, 1e-3f));
    float onset = RenoFxTransition(min(u * 4.0f, 1.0f));
    return start + (r * u) / max(1.0f - s * SafePow(u, p) * onset, r / L);
}

// ApplyCInfinityInverseTonemapYf: the same curve on brightness alone, color ratios unchanged.
float3 RenoFxApplyYf(float3 lin709, float peakMult, float start, float ramp, float avail) {
    float y = max(dot(lin709, LUMA_YF), 0.0f);
    if (y <= 1e-6f) return lin709;
    return lin709 * (lerp(y, RenoFxCurve1(y, peakMult, start, ramp), avail) / y);
}

float3 BT709ToGamutTarget(float3 c) {
    if (gamutTarget == 0u) return c;
    if (gamutTarget == 1u) return MulUnitSum(M_709_TO_P3, c);
    return MulUnitSum(RGB709_TO_2020, c);
}

// GamutSmoothUnitLimit: about demand while small, never above 1. Below 1e-3 the direct form loses
// precision, so its Taylor expansion takes over there.
float RenoFxGamutSmoothUnitLimit(float demand) {
    const float sharpness = 16.0f;
    const float zeroOffset = 1.0f - log2(1.0f + exp2(sharpness)) / sharpness;
    float nearZero = 0.0f;
    if (demand < 1e-3f) {
        const float originSlope = rcp(1.0f + exp2(-sharpness));
        nearZero = demand * originSlope * (1.0f - 0.5f * sharpness * log(2.0f) * (1.0f - originSlope) * demand)
                 / (1.0f - zeroOffset);
        if (demand <= 1e-4f) return nearZero;
    }
    float limited = 1.0f - log2(1.0f + exp2(sharpness * (1.0f - demand))) / sharpness;
    float mapped = (limited - zeroOffset) / (1.0f - zeroOffset);
    if (demand >= 1e-3f) return mapped;
    return lerp(nearZero, mapped, RenoFxTransition((demand - 1e-4f) / 9e-4f));
}

// ApplyGamutExpansionGuardBT709: eases target709 back toward ref709 before a channel of the chosen
// Color Range would turn negative.
float3 RenoFxGamutExpansionGuard(float3 target709, float3 ref709) {
    float3 origin = BT709ToGamutTarget(ref709);
    float3 delta = BT709ToGamutTarget(target709 - ref709);
    float floorEps = max(Max3(origin), 1e-6f) * 1e-5f;
    float demand = Max3(max(-delta, 0.0f) / (max(origin, 0.0f) + floorEps));
    if (demand <= 0.0f) return target709;
    return lerp(ref709, target709, RenoFxGamutSmoothUnitLimit(demand) / demand);
}

// BlendHDRBoostGamutExpansion: how much of the added color is kept. The added brightness always is.
float3 RenoFxBlendGamutExpansion(float3 src709, float3 boosted709, float amount) {
    float srcYf = dot(src709, LUMA_YF);
    float boostedYf = dot(boosted709, LUMA_YF);
    if (srcYf <= 1e-6f || boostedYf <= 1e-6f) return boosted709;
    float stops = log2(max(boostedYf / srcYf, 1.0f));
    float w = rcp(1.0f + 0.35f * stops * stops);
    return lerp(src709 * (boostedYf / srcYf), boosted709, saturate(amount) * w);
}

// A whole colored pixel, relative to Normal White. avail is the share of the boost that Smart Local
// Highlights leaves available.
float3 RenoFxExpand(float3 src709, float peakMult, float avail) {
    float3 itm = max(MulUnitSum(BT709_TO_ITM, src709), 0.0f);
    if (Max3(itm) <= renofxStart) return src709; // the curve is the identity for every channel
    float3 curved = float3(RenoFxCurve1(itm.r, peakMult, renofxStart, renofxRamp),
                           RenoFxCurve1(itm.g, peakMult, renofxStart, renofxRamp),
                           RenoFxCurve1(itm.b, peakMult, renofxStart, renofxRamp));
    float3 boosted = MulUnitSum(ITM_TO_BT709, lerp(itm, curved, avail));
    boosted = RenoFxGamutExpansionGuard(boosted, RenoFxApplyYf(src709, peakMult, renofxStart, renofxRamp, avail));
    return RenoFxBlendGamutExpansion(src709, boosted, renofxGamutExp);
}

// Optional sub-LSB decorrelated triangular-PDF output dithering (strictly gated on yNits > 0 so OLED pure black stays exact 0).
float3 ApplyOutputDither(float3 outC, int2 ipos) {
    float yNits = Max3(outC) * 80.0f;
    if (yNits <= 0.0f) return outC;
    float q = PqEncode1(yNits);
    float stepNits = max(PqDecode1(min(1.0f, q + 1.0f / 1023.0f)) - yNits, 1e-5f);
    uint fIdx = ((flags & FLAG_ANIMATE_TAPS) != 0u) ? (frameIndex & 63u) : 0u;
    float u1 = HashUniform01(uint2(ipos), fIdx, 0x9E3779B9u);
    float u2 = HashUniform01(uint2(ipos), fIdx, 0x85EBCA6Bu);
    float tpdf = (u1 - u2) * 0.5f; // symmetric triangular PDF on (-0.5, +0.5) PQ10
    float dither = tpdf * (stepNits / 80.0f);
    if (Min3(outC) >= 0.0f) {
        return max(outC + dither, 0.0f);
    }
    return outC + dither;
}

// Negative-safe 6-sextant luminance-preserving curved linear desaturation for specular blowout.
float3 ApplyCurvedDesaturate(float3 rgbNits, float W, float P) {
    if (specularBlowout <= 0.0f) return rgbNits;
    float postY = dot(rgbNits, LUMA_YF);
    if (postY <= 0.0f) return rgbNits;

    float postStops = max(0.0f, log2(max(postY, 1e-6f) / max(W, 1.0f)));
    float peakStops = max(log2(max(P, W + 1.0f) / max(W, 1.0f)), 0.76f);
    float u = saturate((postStops - 0.75f) / max(peakStops - 0.75f, 1e-4f));
    float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
    float t = saturate(specularBlowout * 0.75f * s);
    if (t <= 0.0f) return rgbNits;

    float cMin = Min3(rgbNits);
    float cMax = Max3(rgbNits);
    float chroma = cMax - cMin;
    if (chroma <= 1e-6f) return rgbNits;

    float3 rel = max(rgbNits - cMin, 0.0f);
    float cSum = max(rel.r + rel.g + rel.b, 1e-6f);
    float3 h = rel / cSum;
    float3 bendRaw = float3(
        h.g * 0.25f - h.b * 0.15f,
        h.r * 0.45f + h.b * 0.30f,
       -h.r * 0.20f - h.g * 0.25f
    );
    float3 bend = bendRaw - dot(bendRaw, LUMA_YF); // exact dot(bend, LUMA_YF) == 0
    float curveEnv = t * SafePow(t, 0.29f) * (1.0f - t * t * t);
    float bendScale = min(chroma, postY) * curveEnv * 0.55f;
    float3 straight = lerp(rgbNits, postY.xxx, t);
    return straight + bend * bendScale;
}

float MarginAxisMask(float m, float d, float f) {
    return (m <= 1e-4f) ? 0.0f : (1.0f - smoothstep(max(0.0f, m - f), m, d));
}

// Coverage of the user's PNG at this pixel; the whole map is stretched over the whole picture.
float CustomMask(float2 uv) {
    [branch] if (maskActive == 0u) return 0.0f;
    float s = saturate(tUiMask.SampleLevel(sLinear, uv, 0.0f));
    return (maskInvert != 0u) ? (1.0f - s) : s;
}

// Coverage of the four dimmed borders.
float EdgeMask(float2 uv) {
    if ((flags & FLAG_MARGIN_DIMMER) == 0u) return 0.0f;
    float4 d = float4(uv.y, 1.0f - uv.y, uv.x, 1.0f - uv.x);
    return max(max(MarginAxisMask(margins.x, d.x, feather), MarginAxisMask(margins.y, d.y, feather)),
               max(MarginAxisMask(margins.z, d.z, feather), MarginAxisMask(margins.w, d.w, feather)));
}

// One highlight roll-off for borders and PNG together, weighted by the stronger coverage.
float3 ApplyMarginDimmer(float3 nits2020, float mask, float P) {
    if (mask <= 0.0f) return nits2020;
    float M = clamp(marginWhite, 80.0f, P);
    float x = Max3(nits2020);
    float a = 0.75f * M;
    if (M >= P || x <= a) return nits2020;

    // Musa C-infinity forward rolloff (MIT)
    float R = max(M - a, 1e-6f);
    float dd = max(0.0f, x - a);
    float c = 1.5f;
    float u = R / max(c * dd, 1e-30f);
    float w = (u < 80.0f) ? exp2(-u) : 0.0f;
    float limited = a + R / max(c * u + w, 1e-9f);
    return nits2020 * lerp(1.0f, limited / max(x, 1e-9f), mask);
}

float3 MaskTint(float3 scRGB, float s, float W) {
    return lerp(scRGB, float3(0.0f, 1.0f, 1.0f) * (W / 80.0f), 0.55f * s);
}

// Split SDR / HDR preview: divider at 100 nits, unfiltered recovered SDR at paper white on the left.
bool SplitPreviewPixel(float2 uv, float3 raw, float W, out float3 outC) {
    outC = float3(0.0f, 0.0f, 0.0f);
    if (split > 0.0f && split < 1.0f && abs(uv.x - split) < 0.5f * invSize.x) {
        outC = (100.0f / 80.0f).xxx;
        return true;
    }
    if (uv.x < split) {
        if (all(isfinite(raw))) {
            float3 sdrCodes = Recover8(raw);
            float3 sdrLin = DecodeSource(saturate(sdrCodes * (1.0f / 255.0f)));
            outC = sdrLin * (W / 80.0f);
        }
        return true;
    }
    return false;
}

float4 PS_ITM_Present(float4 pos : SV_Position) : SV_Target {
    int2 ipos = clamp(int2(pos.xy), int2(0, 0), int2(int(width) - 1, int(height) - 1));
    float2 uv = pos.xy * invSize;
    StateRecord st = tPrevState[0];
    float4 raw = tRaw.Load(int3(ipos, 0));

    // Same-frame safety bypass: ignore filtering, split, dimmer, debug.
    if (st.bypass != 0u) {
        // [P1-4] Sanitize nonfinite pixels to finite black so NaN/Inf never reaches scRGB chain.
        if (!all(isfinite(raw.rgb))) {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }
        return float4(raw.rgb, 1.0f);
    }

    float W = paper;
    float P = max(st.workingPeak, W);

    // Split SDR / HDR preview (left side is unfiltered recovered SDR at paper white).
    if (debugMode == 1u) {
        float3 sdrSide;
        if (SplitPreviewPixel(uv, raw.rgb, W, sdrSide)) {
            return float4(sdrSide, 1.0f);
        }
    }

    float4 filtSample = tImg.Load(int3(ipos, 0));

    // Deband Gate preview (neutral 0..120 nits).
    if (debugMode == 3u) {
        float gVal = saturate(filtSample.a) * (120.0f / 80.0f);
        return float4(gVal, gVal, gVal, 1.0f);
    }

    float P_local = P;
    float avail = 1.0f;
    if ((flags & FLAG_LOCAL_HIGHLIGHTS) != 0u) {
        avail = saturate(tHans.SampleLevel(sLinear, uv, 0.0f).r);
        P_local = lerp(W, P, avail);
    }

    float3 v = saturate(filtSample.rgb * (1.0f / 255.0f));
    float3 lin = DecodeSource(v);
    float Yf = dot(lin, LUMA_YF);
    float maxC = Max3(lin);
    float driver = lerp(Yf, maxC, emissiveLift);

    float3 nits2020 = 0.0f;
    bool isNeutral = (filtSample.r == filtSample.g) && (filtSample.g == filtSample.b);
    float3 rel709 = 0.0f;   // colored pixels: Rec.709 relative to P_local
    float tone = 0.0f;      // brightness in nits
    bool fitted = false;    // nits2020 is already final
    [branch]
    if (curve == 2u) {
        float g0 = (sourceEotf == 1u) ? 2.4f : 2.2f;
        float3 linG = (abs(targetGamma - g0) > 1e-5f) ? SafePow3(saturate(lin), targetGamma / g0) : saturate(lin);
        float peakMult = max(P / max(W, 1.0f), 1.0f);
        if (isNeutral) {
            float outY = lerp(linG.x, RenoFxCurve1(linG.x, peakMult, renofxStart, renofxRamp), avail);
            tone = clamp(outY * W, 0.0f, P_local); // white: W * lerp(1, P / W, avail) is P_local
        } else {
            float3 expanded709 = RenoFxExpand(linG, peakMult, avail);
            tone = dot(expanded709, LUMA_YF) * W;
            rel709 = expanded709 * (W / max(P_local, 1e-30f));
            if (EffectiveSaturation(tone, W) == 1.0f) {
                // No color change for this pixel. RenoFxExpand already fits the Color Range, so the clamp
                // only removes rounding-sized overshoot.
                float3 direct = saturate(BT709ToGamutTarget(rel709));
                nits2020 = saturate(TargetTo2020(direct, gamutTarget)) * P_local;
                fitted = true;
            }
        }
    } else if (driver > 0.0f) {
        tone = ToneNits(driver, W, P_local);
        rel709 = lin * (tone / max(driver * P_local, 1e-30f));
    }
    if (isNeutral) {
        nits2020 = tone.xxx;
    } else if (!fitted && tone > 0.0f) {
        nits2020 = MapGamutTarget(rel709, tone, W) * P_local;
    }

    float custom = CustomMask(uv);
    float combinedMask = max(EdgeMask(uv), custom);
    nits2020 = ApplyMarginDimmer(nits2020, combinedMask, P);

    // Preserve signed scRGB values (including negative Rec.709 and > P/80).
    float3 nits709 = isNeutral ? nits2020.x.xxx : MulUnitSum(RGB2020_TO_709, nits2020);
    if (!isNeutral && specularBlowout > 0.0f) {
        nits709 = ApplyCurvedDesaturate(nits709, W, P);
    }
    float3 outC = nits709 / 80.0f;

    if ((flags & FLAG_OUTPUT_DITHER) != 0u && (debugMode == 0u || debugMode == 1u)) {
        outC = ApplyOutputDither(outC, ipos);
    }

    if (debugMode == VIEW_MASK) {
        outC = MaskTint(outC, custom, W);
    } else if (debugMode == 2u || debugMode == 4u || debugMode == 5u) {
        outC = AnalysisViewColor(outC, debugMode, W, P);
    }
    return float4(outC, 1.0f);
}

// ============================================================================
// PS_AnalysisComposite: final FP16 image + optional false-color view + panels
// ============================================================================
static const float2 SPECTRAL_XY[20] = {
    float2(0.1741f, 0.0050f), float2(0.1714f, 0.0051f), float2(0.1644f, 0.0109f), float2(0.1440f, 0.0297f),
    float2(0.1241f, 0.0578f), float2(0.0913f, 0.1327f), float2(0.0454f, 0.2950f), float2(0.0082f, 0.5384f),
    float2(0.0139f, 0.7502f), float2(0.0743f, 0.8338f), float2(0.1547f, 0.8059f), float2(0.2296f, 0.7543f),
    float2(0.3016f, 0.6923f), float2(0.3731f, 0.6245f), float2(0.4441f, 0.5547f), float2(0.5125f, 0.4866f),
    float2(0.5752f, 0.4242f), float2(0.6270f, 0.3725f), float2(0.6915f, 0.3083f), float2(0.7347f, 0.2653f)
};
// u'v' primaries: Rec.709, DCI-P3, BT.2020 (R, G, B each)
static const float2 TRI_UV[9] = {
    float2(0.4507f, 0.5229f), float2(0.1250f, 0.5625f), float2(0.1754f, 0.1579f),
    float2(0.4964f, 0.5256f), float2(0.0986f, 0.5777f), float2(0.1754f, 0.1579f),
    float2(0.5566f, 0.5165f), float2(0.0556f, 0.5868f), float2(0.1593f, 0.1258f)
};

float SegmentDistance(float2 p, float2 a, float2 b) {
    float2 ab = b - a;
    float t = saturate(dot(p - a, ab) / max(dot(ab, ab), 1e-9f));
    return length(p - a - ab * t);
}

float2 CiePixel(float2 uv, float side) {
    return float2(uv.x, CIE_RANGE - uv.y) * (side / CIE_RANGE);
}

bool InRect(float2 p, float4 r) {
    return p.x >= r.x && p.y >= r.y && p.x < r.x + r.z && p.y < r.y + r.w;
}

float3 SrgbToLinear3(float3 v) {
    return float3(
        (v.r <= 0.04045f) ? (v.r / 12.92f) : SafePow((v.r + 0.055f) / 1.055f, 2.4f),
        (v.g <= 0.04045f) ? (v.g / 12.92f) : SafePow((v.g + 0.055f) / 1.055f, 2.4f),
        (v.b <= 0.04045f) ? (v.b / 12.92f) : SafePow((v.b + 0.055f) / 1.055f, 2.4f));
}

float WaveRowFor(float nits, float h) {
    float tn = saturate((PqEncode1(nits) - PQ_AT_0001) / (1.0f - PQ_AT_0001));
    return (1.0f - tn) * h;
}

// Returns linear panel content relative to panel white (1.0 = panelNits), with coverage in .a
float4 WaveformPanel(float2 local, float2 size, float peakN) {
    float4 col = float4(0.0f, 0.0f, 0.0f, 0.0f);
    const float lines[6] = { 10.0f, 100.0f, paper, 400.0f, 1000.0f, peakN };
    const float3 lineCol[6] = {
        float3(0.12f, 0.12f, 0.14f), float3(0.12f, 0.12f, 0.14f), float3(0.00f, 0.55f, 0.65f),
        float3(0.12f, 0.12f, 0.14f), float3(0.75f, 0.30f, 0.00f), float3(0.70f, 0.00f, 0.60f)
    };
    for (uint i = 0u; i < 6u; ++i) {
        if (abs(local.y - WaveRowFor(lines[i], size.y)) < 0.75f) col = float4(lineCol[i], 1.0f);
    }

    uint x0 = min(WAVE_W - 1u, (uint)(local.x / size.x * (float)WAVE_W));
    uint x1 = min(min(WAVE_W - 1u, x0 + 3u), max(x0, (uint)ceil((local.x + 1.0f) / size.x * (float)WAVE_W) - 1u));
    uint y0 = min(WAVE_H - 1u, (uint)(local.y / size.y * (float)WAVE_H));
    uint y1 = min(min(WAVE_H - 1u, y0 + 3u), max(y0, (uint)ceil((local.y + 1.0f) / size.y * (float)WAVE_H) - 1u));
    uint cnt = 0u;
    for (uint yy = y0; yy <= y1; ++yy) {
        for (uint xx = x0; xx <= x1; ++xx) {
            cnt += tWave.Load(int3(xx, yy, 0));
        }
    }
    if (cnt > 0u) {
        float density = saturate(log2(1.0f + (float)cnt) / 8.0f);
        col = float4(lerp(float3(0.04f, 0.40f, 0.26f), float3(0.80f, 1.00f, 0.85f), density), 1.0f);
    }
    return col;
}

float4 CiePanel(float2 local, float side) {
    float4 col = float4(0.0f, 0.0f, 0.0f, 0.0f);

    float best = 1e9f;
    float2 prev = float2(0.0f, 0.0f);
    float2 first = float2(0.0f, 0.0f);
    for (uint i = 0u; i < 20u; ++i) {
        float2 xy = SPECTRAL_XY[i];
        float2 uv = float2(4.0f * xy.x, 9.0f * xy.y) / (-2.0f * xy.x + 12.0f * xy.y + 3.0f);
        float2 q = CiePixel(uv, side);
        if (i == 0u) first = q;
        else best = min(best, SegmentDistance(local, prev, q));
        prev = q;
    }
    best = min(best, SegmentDistance(local, prev, first)); // line of purples
    if (best < 0.9f) col = float4(0.30f, 0.30f, 0.34f, 1.0f);

    uint x0 = min(CIE_SIZE - 1u, (uint)(local.x / side * (float)CIE_SIZE));
    uint x1 = min(min(CIE_SIZE - 1u, x0 + 2u), max(x0, (uint)ceil((local.x + 1.0f) / side * (float)CIE_SIZE) - 1u));
    uint y0 = min(CIE_SIZE - 1u, (uint)(local.y / side * (float)CIE_SIZE));
    uint y1 = min(min(CIE_SIZE - 1u, y0 + 2u), max(y0, (uint)ceil((local.y + 1.0f) / side * (float)CIE_SIZE) - 1u));
    uint cnt = 0u;
    for (uint yy = y0; yy <= y1; ++yy) {
        for (uint xx = x0; xx <= x1; ++xx) {
            cnt += tCie.Load(int3(xx, yy, 0));
        }
    }
    if (cnt > 0u) {
        float2 uv = float2(local.x / side, 1.0f - local.y / side) * CIE_RANGE;
        float d = 6.0f * uv.x - 16.0f * uv.y + 12.0f;
        float2 xy = float2(9.0f * uv.x, 4.0f * uv.y) / max(d, 1e-6f);
        float3 xyz = float3(xy.x, xy.y, 1.0f - xy.x - xy.y) / max(xy.y, 1e-4f);
        float3 rgb = max(mul(M_XYZ_TO_709, xyz), 0.0f);
        rgb /= max(Max3(rgb), 1e-4f);
        float density = saturate(0.45f + log2(1.0f + (float)cnt) / 14.0f);
        col = float4(rgb * density, 1.0f);
    }

    const float3 triCol[3] = { float3(1.0f, 1.0f, 1.0f), float3(1.0f, 0.80f, 0.0f), float3(0.0f, 0.80f, 1.0f) };
    for (uint tri = 0u; tri < 3u; ++tri) {
        float2 r = CiePixel(TRI_UV[tri * 3u + 0u], side);
        float2 g = CiePixel(TRI_UV[tri * 3u + 1u], side);
        float2 b = CiePixel(TRI_UV[tri * 3u + 2u], side);
        float dist = min(SegmentDistance(local, r, g), min(SegmentDistance(local, g, b), SegmentDistance(local, b, r)));
        if (dist < 0.8f) col = float4(triCol[tri], 1.0f);
    }

    float2 white = CiePixel(float2(0.1978f, 0.4683f), side);
    float2 dw = abs(local - white);
    if ((dw.x < 0.8f && dw.y < 6.0f) || (dw.y < 0.8f && dw.x < 6.0f)) col = float4(1.0f, 1.0f, 1.0f, 1.0f);
    return col;
}

float4 PS_AnalysisComposite(float4 pos : SV_Position) : SV_Target {
    int2 ipos = clamp(int2(pos.xy), int2(0, 0), int2(int(width) - 1, int(height) - 1));
    StateRecord st = tPrevState[0];

    // Same-frame safety bypass: sanitized raw only; views, HUD and scopes are ignored.
    if (st.bypass != 0u) {
        float4 raw = tRaw.Load(int3(ipos, 0));
        if (!all(isfinite(raw.rgb))) {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }
        return float4(raw.rgb, 1.0f);
    }

    float W = paper;
    float P = max(st.workingPeak, W);
    // tFinal always holds the clean, undithered HDR image (that is what was measured); previews apply here.
    float3 col = tFinal.Load(int3(ipos, 0)).rgb;
    bool ditherEligible = (viewMode == 0u);
    if (viewMode == 1u) {
        float3 sdrSide;
        if (SplitPreviewPixel(pos.xy * invSize, tRaw.Load(int3(ipos, 0)).rgb, W, sdrSide)) {
            col = sdrSide;
            ditherEligible = false;
        } else {
            ditherEligible = true;
        }
    } else if (viewMode == 3u) {
        col = (saturate(tImg.Load(int3(ipos, 0)).a) * (120.0f / 80.0f)).xxx;
    } else if (viewMode == VIEW_MASK) {
        col = MaskTint(col, CustomMask(pos.xy * invSize), W); // already dimmed: only the tint is added
    } else if (viewMode == 2u || viewMode == 4u || viewMode == 5u) {
        col = AnalysisViewColor(col, viewMode, W, P);
    }

    const float white = panelNits / 80.0f;
    const float3 backdrop = float3(0.010f, 0.012f, 0.018f) * white;
    float2 p = pos.xy;

    if ((panelFlags & 1u) != 0u && InRect(p, hudRect)) {
        col = lerp(col, backdrop, panelAlpha);
        float4 h = tHud.Load(int3(int2((p - hudRect.xy) / max(panelScale, 1e-3f)), 0));
        if (h.a > 0.0f) {
            float3 lin = SrgbToLinear3(saturate(h.rgb / h.a)); // HUD bitmap is premultiplied
            col = col * (1.0f - h.a) + lin * (white * h.a);
        }
    } else if ((panelFlags & 2u) != 0u && InRect(p, waveRect)) {
        col = lerp(col, backdrop, panelAlpha);
        float4 w = WaveformPanel(p - waveRect.xy, waveRect.zw, P);
        col = lerp(col, w.rgb * white, w.a);
    } else if ((panelFlags & 4u) != 0u && InRect(p, cieRect)) {
        col = lerp(col, backdrop, panelAlpha);
        float4 c = CiePanel(p - cieRect.xy, cieRect.z);
        col = lerp(col, c.rgb * white, c.a);
    } else if (ditherEligible && (flags & FLAG_OUTPUT_DITHER) != 0u) {
        col = ApplyOutputDither(col, ipos);
    }
    return float4(col, 1.0f);
}

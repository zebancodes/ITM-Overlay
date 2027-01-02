#include "gpu_pipeline.h"
#include "ui_mask.h"

#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <new>
#include <utility>

namespace wgc_itm {

namespace {

constexpr uint64_t kMaxImageSurfaceBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kSoftVramBudgetBytes  = 2048ull * 1024ull * 1024ull;

// [P0-3] In-process compiled shader bytecode cache (keyed by source hash + length)
// so resume/recovery skips ~500 ms D3DCompile recompilation.
struct CachedShaderBlobs {
    uint64_t srcHash = 0;
    size_t srcLen = 0;
    ComPtr<ID3DBlob> csUnpack;
    ComPtr<ID3DBlob> csReduce;
    ComPtr<ID3DBlob> csHansDown;
    ComPtr<ID3DBlob> csHansBlurH;
    ComPtr<ID3DBlob> csHansBlurV;
    ComPtr<ID3DBlob> vsQuad;
    ComPtr<ID3DBlob> psRcas;
    ComPtr<ID3DBlob> psDebandFine;
    ComPtr<ID3DBlob> psDebandWide;
    ComPtr<ID3DBlob> psPresent;
    ComPtr<ID3DBlob> csLiliumAnalyze;
    ComPtr<ID3DBlob> csLiliumReduce;
    ComPtr<ID3DBlob> psComposite;
};

std::mutex& ShaderCacheMutex() {
    static auto* m = new std::mutex();
    return *m;
}

CachedShaderBlobs& ShaderCache() {
    static auto* c = new CachedShaderBlobs();
    return *c;
}

std::atomic<uint64_t> g_shaderCacheCompiles{0};
std::atomic<uint64_t> g_shaderCacheHits{0};

uint64_t HashBytes(const std::string& s) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ull;
    }
    return h;
}

bool CompileEntry(const std::string& src, const char* entry, const char* target,
                  const D3D_SHADER_MACRO* macros, UINT flags,
                  ComPtr<ID3DBlob>& outBlob, std::wstring& outErr) {
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(
        src.data(), src.size(), "shaders.hlsl",
        macros, nullptr,
        entry, target, flags, 0,
        outBlob.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !outBlob) {
        std::string msg = std::string("HLSL compile failed (") + entry + "): ";
        if (err && err->GetBufferSize() > 0) {
            msg.append(static_cast<const char*>(err->GetBufferPointer()),
                       std::min<size_t>(err->GetBufferSize(), 512));
        } else {
            char hex[32]{};
            std::snprintf(hex, sizeof(hex), "0x%08X", static_cast<unsigned>(hr));
            msg += hex;
        }
        outErr = Utf8ToWide(msg);
        return false;
    }
    return true;
}

bool ReflectMemberOffset(ID3D11ShaderReflectionConstantBuffer* cb, const char* name,
                         UINT expectedOffset, std::wstring& outErr) {
    ID3D11ShaderReflectionVariable* var = cb->GetVariableByName(name);
    if (!var) {
        outErr = L"Missing reflected FrameCB member: " + Utf8ToWide(name);
        return false;
    }
    D3D11_SHADER_VARIABLE_DESC vd{};
    if (FAILED(var->GetDesc(&vd)) || vd.StartOffset != expectedOffset) {
        wchar_t buf[160]{};
        std::swprintf(buf, 160, L"FrameCB.%S offset mismatch (got %u, expected %u)",
                      name, vd.StartOffset, expectedOffset);
        outErr = buf;
        return false;
    }
    return true;
}

} // namespace

GpuPipeline::~GpuPipeline() {
    Shutdown();
}

bool GpuPipeline::LoadShaderSource(std::string& outSource, std::wstring& outErr) {
    outSource.clear();
    std::wstring path = GetExeDirectory() + L"shaders.hlsl";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        outErr = L"shaders.hlsl not found beside executable";
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        outErr = L"shaders.hlsl size invalid";
        return false;
    }
    outSource.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    BOOL ok = ReadFile(h, outSource.data(), static_cast<DWORD>(outSource.size()), &readBytes, nullptr);
    CloseHandle(h);
    if (!ok || readBytes != outSource.size()) {
        outSource.clear();
        outErr = L"Failed reading shaders.hlsl";
        return false;
    }
    return true;
}

uint64_t GpuPipeline::ShaderCacheCompiles() {
    return g_shaderCacheCompiles.load(std::memory_order_relaxed);
}

uint64_t GpuPipeline::ShaderCacheHits() {
    return g_shaderCacheHits.load(std::memory_order_relaxed);
}

// Caller holds ShaderCacheMutex(). Fills the cache for this source if needed.
static bool EnsureCacheLocked(const std::string& src, bool& outHit, std::wstring& outErr) {
    CachedShaderBlobs& cache = ShaderCache();
    const uint64_t hash = HashBytes(src);
    outHit = cache.csUnpack && cache.srcHash == hash && cache.srcLen == src.size();
    if (outHit) return true;

    const UINT stdFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    // [P1-5] Compile summing compute entries with strict IEEE precision.
    const UINT ieeeFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS;
    const D3D_SHADER_MACRO kCsMacros[] = { { "COMPUTE_STAGE", "1" }, { nullptr, nullptr } };

    CachedShaderBlobs c;
    if (!CompileEntry(src, "CS_Unpack",            "cs_5_0", kCsMacros, ieeeFlags, c.csUnpack, outErr) ||
        !CompileEntry(src, "CS_ReduceState",       "cs_5_0", kCsMacros, ieeeFlags, c.csReduce, outErr) ||
        !CompileEntry(src, "CS_HansDownsample",    "cs_5_0", kCsMacros, stdFlags,  c.csHansDown, outErr) ||
        !CompileEntry(src, "CS_HansBlurH",         "cs_5_0", kCsMacros, stdFlags,  c.csHansBlurH, outErr) ||
        !CompileEntry(src, "CS_HansBlurV",         "cs_5_0", kCsMacros, stdFlags,  c.csHansBlurV, outErr) ||
        !CompileEntry(src, "CS_LiliumAnalyze",     "cs_5_0", kCsMacros, ieeeFlags, c.csLiliumAnalyze, outErr) ||
        !CompileEntry(src, "CS_LiliumReduce",      "cs_5_0", kCsMacros, ieeeFlags, c.csLiliumReduce, outErr) ||
        !CompileEntry(src, "VS_Quad",              "vs_5_0", nullptr,   stdFlags,  c.vsQuad, outErr) ||
        !CompileEntry(src, "PS_ProtectedRCAS",     "ps_5_0", nullptr,   stdFlags,  c.psRcas, outErr) ||
        !CompileEntry(src, "PS_DebandFine",        "ps_5_0", nullptr,   stdFlags,  c.psDebandFine, outErr) ||
        !CompileEntry(src, "PS_DebandWide",        "ps_5_0", nullptr,   stdFlags,  c.psDebandWide, outErr) ||
        !CompileEntry(src, "PS_ITM_Present",       "ps_5_0", nullptr,   stdFlags,  c.psPresent, outErr) ||
        !CompileEntry(src, "PS_AnalysisComposite", "ps_5_0", nullptr,   stdFlags,  c.psComposite, outErr)) {
        return false;
    }
    c.srcHash = hash;
    c.srcLen = src.size();
    cache = std::move(c);
    g_shaderCacheCompiles.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool GpuPipeline::WarmShaderCache(std::wstring& outErr) {
    std::string src;
    if (!LoadShaderSource(src, outErr)) return false;
    std::lock_guard<std::mutex> lock(ShaderCacheMutex());
    bool hit = false;
    return EnsureCacheLocked(src, hit, outErr);
}

bool GpuPipeline::CompileShaders(std::wstring& outErr) {
    std::string src;
    if (!LoadShaderSource(src, outErr)) return false;
    {
        std::lock_guard<std::mutex> lock(ShaderCacheMutex());
        CachedShaderBlobs& cache = ShaderCache();
        bool hit = false;
        if (!EnsureCacheLocked(src, hit, outErr)) return false;
        csUnpackBlob_        = cache.csUnpack;
        csReduceBlob_        = cache.csReduce;
        csHansDownBlob_      = cache.csHansDown;
        csHansBlurHBlob_     = cache.csHansBlurH;
        csHansBlurVBlob_     = cache.csHansBlurV;
        vsQuadBlob_          = cache.vsQuad;
        psRcasBlob_          = cache.psRcas;
        psDebandFineBlob_    = cache.psDebandFine;
        psDebandWideBlob_    = cache.psDebandWide;
        psPresentBlob_       = cache.psPresent;
        csLiliumAnalyzeBlob_ = cache.csLiliumAnalyze;
        csLiliumReduceBlob_  = cache.csLiliumReduce;
        psCompositeBlob_     = cache.psComposite;
        if (hit) g_shaderCacheHits.fetch_add(1, std::memory_order_relaxed);
    }

    if (!VerifyShaderAbi(outErr)) return false;

    auto mkCS = [&](ID3DBlob* b, ComPtr<ID3D11ComputeShader>& dst) {
        return SUCCEEDED(device_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, dst.GetAddressOf()));
    };
    auto mkPS = [&](ID3DBlob* b, ComPtr<ID3D11PixelShader>& dst) {
        return SUCCEEDED(device_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, dst.GetAddressOf()));
    };

    if (!mkCS(csUnpackBlob_.Get(), csUnpack_) ||
        !mkCS(csReduceBlob_.Get(), csReduce_) ||
        !mkCS(csHansDownBlob_.Get(), csHansDown_) ||
        !mkCS(csHansBlurHBlob_.Get(), csHansBlurH_) ||
        !mkCS(csHansBlurVBlob_.Get(), csHansBlurV_) ||
        FAILED(device_->CreateVertexShader(vsQuadBlob_->GetBufferPointer(), vsQuadBlob_->GetBufferSize(), nullptr, vsQuad_.GetAddressOf())) ||
        !mkPS(psRcasBlob_.Get(), psRcas_) ||
        !mkPS(psDebandFineBlob_.Get(), psDebandFine_) ||
        !mkPS(psDebandWideBlob_.Get(), psDebandWide_) ||
        !mkPS(psPresentBlob_.Get(), psPresent_) ||
        !mkCS(csLiliumAnalyzeBlob_.Get(), csLiliumAnalyze_) ||
        !mkCS(csLiliumReduceBlob_.Get(), csLiliumReduce_) ||
        !mkPS(psCompositeBlob_.Get(), psComposite_)) {
        outErr = L"Failed creating D3D11 shader objects";
        return false;
    }
    return true;
}

bool GpuPipeline::VerifyShaderAbi(std::wstring& outErr) const {
    if (!csUnpackBlob_ || !psPresentBlob_) {
        outErr = L"Shader blobs not compiled";
        return false;
    }
    // [P3-1] Use __uuidof(ID3D11ShaderReflection) (avoids extra GUID helper library).
    ComPtr<ID3D11ShaderReflection> refl;
    HRESULT hr = D3DReflect(csUnpackBlob_->GetBufferPointer(), csUnpackBlob_->GetBufferSize(),
                            __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(refl.GetAddressOf()));
    if (FAILED(hr) || !refl) {
        outErr = L"D3DReflect failed on CS_Unpack";
        return false;
    }
    ID3D11ShaderReflectionConstantBuffer* cb = refl->GetConstantBufferByName("FrameCB");
    if (!cb) {
        outErr = L"FrameCB not found in CS_Unpack reflection";
        return false;
    }
    D3D11_SHADER_BUFFER_DESC sbd{};
    if (FAILED(cb->GetDesc(&sbd)) || sbd.Size != sizeof(FrameCB)) {
        wchar_t buf[96]{};
        std::swprintf(buf, 96, L"FrameCB size mismatch (got %u, expected %zu)", sbd.Size, sizeof(FrameCB));
        outErr = buf;
        return false;
    }

    const struct { const char* name; UINT off; } kMembers[] = {
        { "width", 0 }, { "invSize", 16 }, { "scaleS", 24 }, { "invS", 28 },
        { "sourceEotf", 32 }, { "paper", 48 }, { "expansionStart", 64 },
        { "rcasAmount", 80 }, { "grainLimit", 96 }, { "margins", 112 },
        { "tileCount", 128 }, { "aplLow", 144 }, { "aplHigh", 148 }, { "aplFloor", 152 }, { "hdrRatio", 156 },
        { "transport", 160 }, { "gamutTarget", 172 },
        { "emissiveLift", 176 }, { "highlightSat", 180 },
        { "specularBlowout", 184 }, { "localHighlightFloor", 188 },
        { "hansW", 192 }, { "hansH", 196 }, { "maskActive", 200 }, { "maskInvert", 204 },
        { "renofxStart", 208 }, { "renofxRamp", 212 }, { "renofxGamutExp", 216 }
    };
    for (const auto& m : kMembers) {
        if (!ReflectMemberOffset(cb, m.name, m.off, outErr)) return false;
    }
    return VerifyMaskBindings(psPresentBlob_.Get(), L"PS_ITM_Present", outErr) &&
           VerifyMaskBindings(psCompositeBlob_.Get(), L"PS_AnalysisComposite", outErr);
}

// Both shaders that draw the final picture agree with the C++ side on FrameCB, t10 and s0.
bool GpuPipeline::VerifyMaskBindings(ID3DBlob* blob, const wchar_t* shader, std::wstring& outErr) const {
    auto fail = [&](const wchar_t* what) {
        outErr = std::wstring(shader) + L": " + what;
        return false;
    };
    ComPtr<ID3D11ShaderReflection> refl;
    if (!blob || FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D11ShaderReflection),
                                   reinterpret_cast<void**>(refl.GetAddressOf())))) {
        return fail(L"reflection failed");
    }
    D3D11_SHADER_INPUT_BIND_DESC b{};
    if (FAILED(refl->GetResourceBindingDescByName("FrameCB", &b)) || b.Type != D3D_SIT_CBUFFER || b.BindPoint != 0) {
        return fail(L"FrameCB is not at b0");
    }
    ID3D11ShaderReflectionConstantBuffer* cb = refl->GetConstantBufferByName("FrameCB");
    D3D11_SHADER_BUFFER_DESC sbd{};
    if (!cb || FAILED(cb->GetDesc(&sbd)) || sbd.Size != sizeof(FrameCB)) return fail(L"FrameCB size mismatch");
    if (!ReflectMemberOffset(cb, "margins", offsetof(FrameCB, marginTop), outErr) ||
        !ReflectMemberOffset(cb, "maskActive", offsetof(FrameCB, maskActive), outErr) ||
        !ReflectMemberOffset(cb, "maskInvert", offsetof(FrameCB, maskInvert), outErr) ||
        !ReflectMemberOffset(cb, "renofxStart", offsetof(FrameCB, renofxStart), outErr) ||
        !ReflectMemberOffset(cb, "renofxRamp", offsetof(FrameCB, renofxRamp), outErr) ||
        !ReflectMemberOffset(cb, "renofxGamutExp", offsetof(FrameCB, renofxGamutExp), outErr)) {
        return false;
    }
    b = {};
    if (FAILED(refl->GetResourceBindingDescByName("tUiMask", &b)) || b.Type != D3D_SIT_TEXTURE || b.BindPoint != 10 ||
        b.BindCount != 1 || b.Dimension != D3D_SRV_DIMENSION_TEXTURE2D) {
        return fail(L"tUiMask is not one Texture2D at t10");
    }
    b = {};
    if (FAILED(refl->GetResourceBindingDescByName("sLinear", &b)) || b.Type != D3D_SIT_SAMPLER || b.BindPoint != 0) {
        return fail(L"sLinear is not at s0");
    }
    return true;
}

bool GpuPipeline::DisassembleComputeShader(const char* entryName, std::string& outAsm) const {
    outAsm.clear();
    ID3DBlob* blob = nullptr;
    if (std::strcmp(entryName, "CS_Unpack") == 0) blob = csUnpackBlob_.Get();
    else if (std::strcmp(entryName, "CS_ReduceState") == 0) blob = csReduceBlob_.Get();
    if (!blob) return false;

    ComPtr<ID3DBlob> asmBlob;
    HRESULT hr = D3DDisassemble(blob->GetBufferPointer(), blob->GetBufferSize(), 0, nullptr, asmBlob.GetAddressOf());
    if (FAILED(hr) || !asmBlob) return false;
    outAsm.assign(static_cast<const char*>(asmBlob->GetBufferPointer()), asmBlob->GetBufferSize());
    return true;
}

bool GpuPipeline::CreateStaticState(std::wstring& outErr) {
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(FrameCB);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cbd, nullptr, frameCb_.GetAddressOf()))) {
        outErr = L"CreateBuffer FrameCB failed";
        return false;
    }

    cbd.ByteWidth = sizeof(AnalysisCB);
    if (FAILED(device_->CreateBuffer(&cbd, nullptr, analysisCb_.GetAddressOf()))) {
        outErr = L"CreateBuffer AnalysisCB failed";
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device_->CreateRasterizerState(&rd, rasterSolidNoCull_.GetAddressOf()))) {
        outErr = L"CreateRasterizerState failed";
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&bd, blendOpaque_.GetAddressOf()))) {
        outErr = L"CreateBlendState failed";
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    if (FAILED(device_->CreateDepthStencilState(&dsd, depthDisabled_.GetAddressOf()))) {
        outErr = L"CreateDepthStencilState failed";
        return false;
    }

    D3D11_SAMPLER_DESC sampd{};
    sampd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sampd, linearClampSampler_.GetAddressOf()))) {
        outErr = L"CreateSamplerState failed";
        return false;
    }

    // Bound whenever no mask applies. Without it this device draws unmasked and reports masks as failed.
    static constexpr uint8_t kNoCoverage = 0;
    CreateMaskTexture(1, 1, &kNoCoverage, testFailMaskFallback_, false, maskFallbackTex_, maskFallbackSrv_);
    testFailMaskFallback_ = false;

    for (int i = 0; i < kStageRing; ++i) {
        D3D11_BUFFER_DESC sd{};
        sd.ByteWidth = sizeof(StateRecord);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateBuffer(&sd, nullptr, stateStage_[i].GetAddressOf()))) {
            outErr = L"CreateBuffer state staging failed";
            return false;
        }
        stateStagePending_[i] = false;
        stateStageFrame_[i] = 0;
    }

    for (int i = 0; i < kQueryRing; ++i) {
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        HRESULT qhr = device_->CreateQuery(&qd, queries_[i].disjoint.GetAddressOf());
        qd.Query = D3D11_QUERY_TIMESTAMP;
        for (ComPtr<ID3D11Query>* q : { std::addressof(queries_[i].tsStart), std::addressof(queries_[i].tsUnpackEnd),
                                        std::addressof(queries_[i].tsFilterEnd), std::addressof(queries_[i].tsToneEnd) }) {
            const HRESULT one = device_->CreateQuery(&qd, q->GetAddressOf());
            if (FAILED(one)) qhr = one;
        }
        if (FAILED(qhr)) CountFailure(); // timing is unavailable for this slot
        queries_[i].inFlight = false;
        queries_[i].submitSeq = 0;
    }
    return true;
}

bool GpuPipeline::Init(ID3D11Device* device, ID3D11DeviceContext* ctx, std::wstring& outErr) {
    Shutdown();
    if (!device || !ctx) {
        outErr = L"Null D3D11 device/context";
        return false;
    }
    device_ = device;
    ctx_ = ctx;

    // [P3-1] Require FL 11_0 typed UAV store for DXGI_FORMAT_R16G16B16A16_FLOAT.
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2{};
    fs2.InFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (FAILED(device_->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2))) ||
        (fs2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
        outErr = L"R16G16B16A16_FLOAT typed UAV store unsupported";
        Shutdown();
        return false;
    }
    supportsTypedUav_ = true;

    if (!CompileShaders(outErr) || !CreateStaticState(outErr)) {
        Shutdown();
        return false;
    }
    initialized_ = true;
    return true;
}

void GpuPipeline::UnbindAll() noexcept {
    if (!ctx_) return;
    ID3D11ShaderResourceView* nullSrvs[11] = {}; // t0..t10
    ID3D11UnorderedAccessView* nullUavs[8] = {};
    ID3D11RenderTargetView* nullRtv[1] = {};
    ctx_->CSSetShaderResources(0, static_cast<UINT>(std::size(nullSrvs)), nullSrvs);
    ctx_->CSSetUnorderedAccessViews(0, 8, nullUavs, nullptr);
    ctx_->PSSetShaderResources(0, static_cast<UINT>(std::size(nullSrvs)), nullSrvs);
    ctx_->OMSetRenderTargets(1, nullRtv, nullptr);
}

bool GpuPipeline::CreateMaskTexture(uint32_t w, uint32_t h, const uint8_t* r8, bool failTexture, bool failView,
                                    ComPtr<ID3D11Texture2D>& outTex, ComPtr<ID3D11ShaderResourceView>& outSrv) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM; // coverage as stored: never an sRGB view
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init{ r8, w, 0 };
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (failTexture || FAILED(device_->CreateTexture2D(&td, &init, tex.GetAddressOf())) ||
        failView || FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, srv.GetAddressOf()))) {
        CountFailure(failTexture || failView);
        return false;
    }
    outTex = std::move(tex);
    outSrv = std::move(srv);
    return true;
}

void GpuPipeline::ReleaseMask() noexcept {
    frameMaskSrv_ = nullptr;
    maskSrv_.Reset();
    maskTex_.Reset();
    residentId_ = 0;
    residentLeaf_ = {};
    attemptedId_ = 0;
    maskUploadFailed_ = false;
}

void GpuPipeline::SyncMask(const MaskFrameState& mask) {
    frameMaskSrv_ = nullptr;
    if (!initialized_) return;
    if (mask.leaf.empty() || !mask.pixels || mask.contentId == 0) {
        if (attemptedId_ != 0) ReleaseMask();
        return;
    }
    if (mask.contentId == attemptedId_) return; // resident, or already failed on this device
    ReleaseMask();
    attemptedId_ = mask.contentId;
    const DecodedMask& m = *mask.pixels;
    const bool sane = MaskDimensionsOk(m.width, m.height) &&
                      m.r8.size() == static_cast<size_t>(m.width) * m.height;
    const bool failTexture = std::exchange(testFailMaskTexture_, 0) != 0;
    const bool failView = std::exchange(testFailMaskView_, 0) != 0;
    if (!sane || !maskFallbackSrv_ ||
        !CreateMaskTexture(m.width, m.height, m.r8.data(), failTexture, failView, maskTex_, maskSrv_)) {
        maskUploadFailed_ = true;
        return;
    }
    residentId_ = mask.contentId;
    residentLeaf_ = mask.leaf;
    ++maskUploads_;
}

void GpuPipeline::SyncDraft(const MaskFrameState& mask) {
    if (!initialized_ || mask.draftContentId == draftId_) return;
    draftSrv_.Reset();
    draftTex_.Reset();
    draftId_ = mask.draftContentId;
    if (draftId_ == 0 || !mask.draftPixels) return;
    const DecodedMask& m = *mask.draftPixels;
    if (!MaskDimensionsOk(m.width, m.height) || m.r8.size() != static_cast<size_t>(m.width) * m.height) return;
    if (CreateMaskTexture(m.width, m.height, m.r8.data(), false, false, draftTex_, draftSrv_)) ++draftUploads_;
}

bool GpuPipeline::TestMaskSlotUnbound() const {
    if (!ctx_) return false;
    ComPtr<ID3D11ShaderResourceView> ps, cs;
    ctx_->PSGetShaderResources(10, 1, ps.GetAddressOf());
    ctx_->CSGetShaderResources(10, 1, cs.GetAddressOf());
    return !ps && !cs;
}

void GpuPipeline::ReleaseHansResources() noexcept {
    hansRawSrv_.Reset(); hansRawUav_.Reset(); hansRawTex_.Reset();
    hansTmpSrv_.Reset(); hansTmpUav_.Reset(); hansTmpTex_.Reset();
    hansOutSrv_.Reset(); hansOutUav_.Reset(); hansOutTex_.Reset();
    hansW_ = 0;
    hansH_ = 0;
}

void GpuPipeline::ReleaseLearn() noexcept {
    learnUav_.Reset();
    learnTex_.Reset();
    for (int i = 0; i < kLearnRing; ++i) {
        learnStage_[i].Reset();
    }
    DropLearnSamples();
}

void GpuPipeline::DropLearnSamples() noexcept {
    for (bool& pending : learnPending_) pending = false;
    learnWrite_ = learnRead_ = 0;
}

void GpuPipeline::ReleaseSizeDependent() noexcept {
    UnbindAll();
    AbortShot();
    ReleaseHansResources();
    ReleaseLearn();
    srvFinal_.Reset();
    rtvFinal_.Reset();
    texFinal_.Reset();
    rtvComposite_.Reset();
    texComposite_.Reset();
    liliumTileSrv_.Reset();
    liliumTileUav_.Reset();
    liliumTileBuf_.Reset();
    hasRendered_ = false;
    stateCopyMissed_ = false;
    rawSrv_.Reset();
    rawTex_.Reset();
    srvA_.Reset();
    rtvA_.Reset();
    uavA_.Reset();
    texA_.Reset();
    srvB_.Reset();
    rtvB_.Reset();
    texB_.Reset();
    tileSrv_.Reset();
    tileUav_.Reset();
    tileBuf_.Reset();
    for (int i = 0; i < 2; ++i) {
        stateSrv_[i].Reset();
        stateUav_[i].Reset();
        stateBuf_[i].Reset();
    }
    for (int i = 0; i < kStageRing; ++i) {
        stateStagePending_[i] = false;
    }
    width_ = 0;
    height_ = 0;
    tilesX_ = 0;
    tilesY_ = 0;
    tileCount_ = 0;
    currStateIdx_ = 0;
    lastReadStateFrame_ = 0;
    hasReadState_ = false;
    lastReadState_ = {};
}

void GpuPipeline::Shutdown() noexcept {
    initialized_ = false;
    supportsTypedUav_ = false;
    ReleaseSizeDependent();
    ReleaseMask();
    maskFallbackSrv_.Reset();
    maskFallbackTex_.Reset();
    drawnMaskId_ = 0;
    draftSrv_.Reset();
    draftTex_.Reset();
    draftId_ = 0;
    drawnDraftId_ = 0;
    testFailLearnAlloc_ = 0;
    testFailMaskTexture_ = 0;
    testFailMaskView_ = 0;
    testForgeMaskInvert_ = false;

    for (int i = 0; i < kStageRing; ++i) {
        stateStage_[i].Reset();
    }
    ReleaseAnalysisResources();
    analysisBacklogCount_ = 0;
    lastSubmittedGen_ = lastSubmission_ = 0;
    lastReadGen_ = lastReadSubmission_ = 0;
    readFailurePending_ = false;
    failedGen_ = failedSubmission_ = 0;
    testFailHudBuffer_ = 0;
    testFailTileBuffer_ = 0;
    testFailSafetyReads_ = false;
    testFailConstantUploads_ = 0;
    testFailCompositeRestore_ = false;
    testFailAnalysisStaging_ = 0;
    testFailMetricsAlloc_ = 0;
    analysisCb_.Reset();
    csLiliumAnalyze_.Reset();
    csLiliumReduce_.Reset();
    psComposite_.Reset();
    csLiliumAnalyzeBlob_.Reset();
    csLiliumReduceBlob_.Reset();
    psCompositeBlob_.Reset();
    metricsWriteIdx_ = 0;
    metricsSubmit_ = 0;
    for (int i = 0; i < kQueryRing; ++i) {
        queries_[i] = {};
    }

    frameCb_.Reset();
    linearClampSampler_.Reset();
    rasterSolidNoCull_.Reset();
    blendOpaque_.Reset();
    depthDisabled_.Reset();

    csUnpack_.Reset();
    csReduce_.Reset();
    csHansDown_.Reset();
    csHansBlurH_.Reset();
    csHansBlurV_.Reset();
    vsQuad_.Reset();
    psRcas_.Reset();
    psDebandFine_.Reset();
    psDebandWide_.Reset();
    psPresent_.Reset();

    csUnpackBlob_.Reset();
    csReduceBlob_.Reset();
    csHansDownBlob_.Reset();
    csHansBlurHBlob_.Reset();
    csHansBlurVBlob_.Reset();
    vsQuadBlob_.Reset();
    psRcasBlob_.Reset();
    psDebandFineBlob_.Reset();
    psDebandWideBlob_.Reset();
    psPresentBlob_.Reset();

    if (ctx_) {
        ctx_->ClearState();
        ctx_->Flush();
    }
    ctx_.Reset();
    device_.Reset();
    lastTiming_ = {};
    submitCounter_ = 0;
    queryWriteIdx_ = 0;
    carriedBypass_ = false;
    validatedSafeSeq_ = failedSafetySeq_ = 0;
}

bool GpuPipeline::CheckMemoryBudget(uint32_t w, uint32_t h, std::wstring& outErr) const {
    uint64_t oneSurface = 0;
    if (!CheckedAllocSize(w, h, 8, kMaxImageSurfaceBytes, oneSurface)) {
        outErr = L"Surface dimensions exceed allocation limits";
        return false;
    }
    uint64_t hansSurface = 0;
    CheckedAllocSize(std::max(1u, (w + 3u) / 4u), std::max(1u, (h + 3u) / 4u), 8, kMaxImageSurfaceBytes, hansSurface);
    const uint64_t needed = oneSurface * 3ull + hansSurface * 3ull; // raw + A + B + optional 3x quarter-res HAnS
    if (!FitsVideoMemory(needed)) {
        outErr = L"Insufficient GPU memory budget";
        return false;
    }
    return true;
}

bool GpuPipeline::FitsVideoMemory(uint64_t needed) const {
    ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(device_.As(&dxgiDev)) && dxgiDev) {
        ComPtr<IDXGIAdapter> ad;
        if (SUCCEEDED(dxgiDev->GetAdapter(ad.GetAddressOf())) && ad) {
            ComPtr<IDXGIAdapter3> ad3;
            if (SUCCEEDED(ad.As(&ad3)) && ad3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                    if (info.Budget > 0 && (info.CurrentUsage + needed > info.Budget + 256ull * 1024ull * 1024ull)) {
                        // Also allow generous fallback cap check
                        if (info.CurrentUsage + needed > kSoftVramBudgetBytes) return false;
                    }
                }
            }
        }
    }
    return true;
}

bool GpuPipeline::EnsureTargetSize(uint32_t width, uint32_t height, std::wstring& outErr) {
    if (!initialized_) {
        outErr = L"GpuPipeline not initialized";
        return false;
    }
    if (width == 0 || height == 0) {
        outErr = L"Zero pipeline dimensions";
        return false;
    }
    if (width == width_ && height == height_ && rawTex_ && texA_ && texB_ && tileBuf_ && stateBuf_[0] && stateBuf_[1]) {
        return true;
    }

    // [P0-3] Preserve native-HDR safety latch across same-attach texture resize.
    bool preserveBypass = carriedBypass_ || (hasReadState_ && lastReadState_.bypass != 0u);
    if (width_ != 0 && height_ != 0 && stateBuf_[0] && stateBuf_[1]) {
        StateRecord cur{};
        if (testFailSafetyReads_ || !ReadbackState(cur, true)) {
            if (hasRendered_) {
                CountFailure(testFailSafetyReads_);
                failedSafetySeq_ = submitCounter_;
                LatchReadFailure(lastSubmittedGen_, lastSubmission_); // reported to the owner
            }
        } else if (cur.bypass != 0u) {
            preserveBypass = true;
        }
    }
    carriedBypass_ = preserveBypass;
    if (carriedBypass_) validatedSafeSeq_ = 0;

    ReleaseSizeDependent();
    if (!CheckMemoryBudget(width, height, outErr)) {
        return false;
    }

    auto makeTex = [&](UINT bind, ComPtr<ID3D11Texture2D>& outTex) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = bind;
        return SUCCEEDED(device_->CreateTexture2D(&td, nullptr, outTex.GetAddressOf()));
    };

    if (!makeTex(D3D11_BIND_SHADER_RESOURCE, rawTex_) ||
        !makeTex(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS, texA_) ||
        !makeTex(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, texB_)) {
        outErr = L"Failed creating RGBA16F working textures";
        ReleaseSizeDependent();
        return false;
    }

    if (FAILED(device_->CreateShaderResourceView(rawTex_.Get(), nullptr, rawSrv_.GetAddressOf())) ||
        FAILED(device_->CreateShaderResourceView(texA_.Get(), nullptr, srvA_.GetAddressOf())) ||
        FAILED(device_->CreateRenderTargetView(texA_.Get(), nullptr, rtvA_.GetAddressOf())) ||
        FAILED(device_->CreateUnorderedAccessView(texA_.Get(), nullptr, uavA_.GetAddressOf())) ||
        FAILED(device_->CreateShaderResourceView(texB_.Get(), nullptr, srvB_.GetAddressOf())) ||
        FAILED(device_->CreateRenderTargetView(texB_.Get(), nullptr, rtvB_.GetAddressOf()))) {
        outErr = L"Failed creating RGBA16F views";
        ReleaseSizeDependent();
        return false;
    }

    uint32_t tx = (width + 15u) / 16u;
    uint32_t ty = (height + 15u) / 16u;
    uint64_t tc64 = static_cast<uint64_t>(tx) * static_cast<uint64_t>(ty);
    if (tc64 == 0 || tc64 > 65535u * 64u) {
        outErr = L"Tile count out of range";
        ReleaseSizeDependent();
        return false;
    }
    uint32_t tc = static_cast<uint32_t>(tc64);

    D3D11_BUFFER_DESC tbd{};
    tbd.ByteWidth = tc * sizeof(TileRecord);
    tbd.Usage = D3D11_USAGE_DEFAULT;
    tbd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    tbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    tbd.StructureByteStride = sizeof(TileRecord);
    if (FAILED(device_->CreateBuffer(&tbd, nullptr, tileBuf_.GetAddressOf()))) {
        outErr = L"Failed creating tile buffer";
        ReleaseSizeDependent();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC tsrvd{};
    tsrvd.Format = DXGI_FORMAT_UNKNOWN;
    tsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    tsrvd.Buffer.NumElements = tc;
    D3D11_UNORDERED_ACCESS_VIEW_DESC tuavd{};
    tuavd.Format = DXGI_FORMAT_UNKNOWN;
    tuavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    tuavd.Buffer.NumElements = tc;
    if (FAILED(device_->CreateShaderResourceView(tileBuf_.Get(), &tsrvd, tileSrv_.GetAddressOf())) ||
        FAILED(device_->CreateUnorderedAccessView(tileBuf_.Get(), &tuavd, tileUav_.GetAddressOf()))) {
        outErr = L"Failed creating tile views";
        ReleaseSizeDependent();
        return false;
    }

    StateRecord initState{};
    initState.bypass = carriedBypass_ ? 1u : 0u;
    D3D11_SUBRESOURCE_DATA initData{ &initState, sizeof(initState), 0 };
    D3D11_BUFFER_DESC sbd{};
    sbd.ByteWidth = sizeof(StateRecord);
    sbd.Usage = D3D11_USAGE_DEFAULT;
    sbd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbd.StructureByteStride = sizeof(StateRecord);

    D3D11_SHADER_RESOURCE_VIEW_DESC ssrvd{};
    ssrvd.Format = DXGI_FORMAT_UNKNOWN;
    ssrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    ssrvd.Buffer.NumElements = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC suavd{};
    suavd.Format = DXGI_FORMAT_UNKNOWN;
    suavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    suavd.Buffer.NumElements = 1;

    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateBuffer(&sbd, &initData, stateBuf_[i].GetAddressOf())) ||
            FAILED(device_->CreateShaderResourceView(stateBuf_[i].Get(), &ssrvd, stateSrv_[i].GetAddressOf())) ||
            FAILED(device_->CreateUnorderedAccessView(stateBuf_[i].Get(), &suavd, stateUav_[i].GetAddressOf()))) {
            outErr = L"Failed creating state buffers";
            ReleaseSizeDependent();
            return false;
        }
    }

    width_ = width;
    height_ = height;
    tilesX_ = tx;
    tilesY_ = ty;
    tileCount_ = tc;
    currStateIdx_ = 0;
    return true;
}

bool GpuPipeline::CopyFromCapture(ID3D11Texture2D* srcTex, int cropX, int cropY,
                                  uint32_t width, uint32_t height, std::wstring& outErr) {
    if (!srcTex || !EnsureTargetSize(width, height, outErr)) return false;
    D3D11_TEXTURE2D_DESC sd{};
    srcTex->GetDesc(&sd);
    if (sd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
        outErr = L"Capture format is not RGBA16F";
        return false;
    }
    if (cropX < 0 || cropY < 0 ||
        static_cast<uint64_t>(cropX) + width > sd.Width ||
        static_cast<uint64_t>(cropY) + height > sd.Height) {
        outErr = L"Capture crop exceeds texture bounds";
        return false;
    }
    D3D11_BOX box{
        static_cast<UINT>(cropX), static_cast<UINT>(cropY), 0,
        static_cast<UINT>(cropX) + width, static_cast<UINT>(cropY) + height, 1
    };
    ctx_->CopySubresourceRegion(rawTex_.Get(), 0, 0, 0, 0, srcTex, 0, &box);
    return true;
}

bool GpuPipeline::UploadRawPixels(const void* rgba16fData, uint32_t rowPitchBytes,
                                  uint32_t width, uint32_t height, std::wstring& outErr) {
    if (!rgba16fData || !EnsureTargetSize(width, height, outErr)) return false;
    ctx_->UpdateSubresource(rawTex_.Get(), 0, nullptr, rgba16fData, rowPitchBytes, 0);
    return true;
}

FrameCB GpuPipeline::BuildFrameCB(const FrameRunParams& params, uint32_t tileCount) {
    FrameCB cb{};
    const Settings s = params.settings.Clamped();
    cb.width = params.width;
    cb.height = params.height;
    cb.frameIndex = params.frameIndex;
    cb.flags = s.Flags();
    cb.invSizeX = (params.width > 0) ? (1.0f / static_cast<float>(params.width)) : 0.0f;
    cb.invSizeY = (params.height > 0) ? (1.0f / static_cast<float>(params.height)) : 0.0f;
    float scale = static_cast<float>(params.sdrWhiteLevel) * 0.001f;
    if (!std::isfinite(scale) || scale <= 0.0f) scale = 1.0f;
    cb.scaleS = scale;
    cb.invS = 1.0f / scale;
    cb.sourceEotf = static_cast<uint32_t>(s.sourceEotf);
    cb.curve = static_cast<uint32_t>(s.toneCurve);
    cb.debugMode = static_cast<uint32_t>(s.preview);
    cb.adaptation = static_cast<uint32_t>(s.adaptation);
    cb.paper = s.paperWhiteNits;
    cb.peak = std::clamp(std::min(s.displayPeakNits, params.effectivePeakCap), s.paperWhiteNits, 4000.0f);
    cb.targetGamma = s.targetGamma;
    cb.saturation = s.saturation;
    cb.expansionStart = s.expansionStart;
    cb.rationalShape = s.rationalShape;
    cb.renofxStart = s.renofxStart;
    cb.renofxRamp = s.renofxRamp;
    cb.renofxGamutExp = s.renofxGamutExp;
    cb.split = s.split;
    cb.dt = std::isfinite(params.dtSeconds) ? std::max(0.0f, params.dtSeconds) : 0.0f;
    cb.rcasAmount = s.rcasAmount;
    cb.fineRadius = s.fineRadius;
    cb.wideRadius = s.wideRadius;
    cb.T = s.threshold;
    cb.grainLimit = s.grainProtect;
    cb.feather = s.marginFeather;
    cb.marginWhite = std::clamp(s.marginWhiteNits, 80.0f, cb.peak);
    cb.tau = s.releaseSeconds;
    cb.marginTop = s.top;
    cb.marginBottom = s.bottom;
    cb.marginLeft = s.left;
    cb.marginRight = s.right;
    cb.tileCount = tileCount;
    cb.minHdrPixels = MinHdrPixelsFor(params.width, params.height);
    cb.resetState = params.resetAdaptation ? 1u : 0u;
    cb.epoch = params.epoch;
    cb.aplLow = kDefaultAplLow;
    cb.aplHigh = kDefaultAplHigh;
    cb.aplFloor = s.aplFloor;
    // [P1-4] Explicitly initialize hdrRatio = 1.15f.
    cb.hdrRatio = kDefaultHdrRatio;
    cb.transport = params.transport;
    cb.freshFrame = params.freshFrame ? 1u : 0u;
    cb.sourceMode = static_cast<uint32_t>(params.sourceMode);
    cb.gamutTarget = static_cast<uint32_t>(s.gamutTarget);
    cb.emissiveLift = s.emissiveLift;
    cb.highlightSat = s.highlightSat;
    cb.specularBlowout = s.specularBlowout;
    cb.localHighlightFloor = s.localHighlightFloor;
    cb.hansW = std::max(1u, (params.width + 3u) / 4u);
    cb.hansH = std::max(1u, (params.height + 3u) / 4u);
    cb.maskActive = 0u; // only ExecuteFrame knows whether a matching mask is resident
    cb.maskInvert = 0u;
    return cb;
}

void GpuPipeline::CountFailure(bool injected) noexcept {
    if (injected) {
        ++injectedCount_;
        if (injectedSink_) injectedSink_->fetch_add(1, std::memory_order_relaxed);
    } else {
        ++failureCount_;
        if (errorSink_) errorSink_->fetch_add(1, std::memory_order_relaxed);
    }
}

bool GpuPipeline::UploadConstants(ID3D11Buffer* buffer, const void* data, size_t bytes) {
    if (testFailConstantUploads_ > 0) {
        --testFailConstantUploads_;
        CountFailure(true);
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (!buffer || FAILED(ctx_->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) || !m.pData) {
        CountFailure();
        return false;
    }
    std::memcpy(m.pData, data, bytes);
    ctx_->Unmap(buffer, 0);
    return true;
}

// Callers must not draw or dispatch when this returns false (the constants would be stale).
bool GpuPipeline::UpdateFrameCB(const FrameCB& cb) {
    return UploadConstants(frameCb_.Get(), &cb, sizeof(cb));
}

bool GpuPipeline::WritePrevState(const StateRecord& st) const {
    if (!stateBuf_[0] || !stateBuf_[1]) return false;
    int prevIdx = 1 - currStateIdx_;
    ctx_->UpdateSubresource(stateBuf_[prevIdx].Get(), 0, nullptr, &st, sizeof(st), 0);
    return true;
}

void GpuPipeline::ResetTimers() {
    for (int i = 0; i < kQueryRing; ++i) queries_[i].inFlight = false;
    queryWriteIdx_ = 0; // submitCounter_ is also the safety frame sequence: never rewound
    hansDispatchCount_ = 0;
    lastTiming_ = {};
}

void GpuPipeline::PollQueries() {
    for (int i = 0; i < kQueryRing; ++i) {
        auto& q = queries_[i];
        if (!q.inFlight || (submitCounter_ - q.submitSeq) < 3) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        HRESULT hr = ctx_->GetData(q.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (FAILED(hr)) {
            CountFailure();
            q.inFlight = false;
            continue;
        }
        if (hr != S_OK) continue;
        if (dj.Disjoint || dj.Frequency == 0) {
            q.inFlight = false;
            continue;
        }
        UINT64 t[4] = {};
        ID3D11Query* const stamps[4] = { q.tsStart.Get(), q.tsUnpackEnd.Get(), q.tsFilterEnd.Get(), q.tsToneEnd.Get() };
        bool failed = false;
        bool pending = false;
        for (int k = 0; k < 4; ++k) {
            const HRESULT one = ctx_->GetData(stamps[k], &t[k], sizeof(t[k]), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            failed = failed || FAILED(one);
            pending = pending || one == S_FALSE;
        }
        if (failed) {
            CountFailure();
            q.inFlight = false; // release the slot; never leave it in flight forever
            continue;
        }
        if (pending) continue;
        const double scale = 1000.0 / static_cast<double>(dj.Frequency);
        lastTiming_.unpackMs = static_cast<double>(t[1] - t[0]) * scale;
        lastTiming_.filterMs = static_cast<double>(t[2] - t[1]) * scale;
        lastTiming_.toneMs   = static_cast<double>(t[3] - t[2]) * scale;
        lastTiming_.totalMs  = static_cast<double>(t[3] - t[0]) * scale;
        lastTiming_.valid = true;
        lastTimingQpcMs_ = QpcNowMs();
        q.inFlight = false;
    }
    if (lastTiming_.valid) {
        lastTiming_.ageMs = std::max(0.0, QpcNowMs() - lastTimingQpcMs_);
    }
}

void GpuPipeline::LatchReadFailure(uint64_t generation, uint64_t submission) noexcept {
    if (!readFailurePending_ || submission >= failedSubmission_) {
        failedGen_ = generation;
        failedSubmission_ = submission;
    }
    readFailurePending_ = true;
}

void GpuPipeline::NoteSafetyState(const StateRecord& rec, uint64_t seq) noexcept {
    if (rec.bypass != 0u) carriedBypass_ = true;
    if (carriedBypass_) validatedSafeSeq_ = 0;
    else if (rec.valid > 0u) validatedSafeSeq_ = std::max(validatedSafeSeq_, seq);
}

// Reads completed slots. Failures are latched, never consumed here.
void GpuPipeline::DrainStateRing(bool flushIfPending) {
    if (!ctx_) return;
    bool stillPending = false;
    // [P1-7] Poll without minimum 2-frame lag and never allow an older slot to overwrite a newer StateRecord.
    for (int i = 0; i < kStageRing; ++i) {
        if (!stateStagePending_[i]) continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = testFailSafetyReads_
            ? E_FAIL
            : ctx_->Map(stateStage_[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == S_OK && m.pData) {
            StateRecord rec{};
            std::memcpy(&rec, m.pData, sizeof(StateRecord));
            ctx_->Unmap(stateStage_[i].Get(), 0);
            const uint64_t seq = stateStageFrame_[i];
            stateStagePending_[i] = false;
            NoteSafetyState(rec, seq);
            if (!hasReadState_ || seq > lastReadStateFrame_) {
                lastReadState_ = rec;
                lastReadStateFrame_ = seq;
                lastReadGen_ = stateStageGen_[i];
                lastReadSubmission_ = stateStageSubmission_[i];
                hasReadState_ = true;
            }
        } else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
            stateStagePending_[i] = false;
            CountFailure(testFailSafetyReads_);
            failedSafetySeq_ = std::max(failedSafetySeq_, stateStageFrame_[i]);
            LatchReadFailure(stateStageGen_[i], stateStageSubmission_[i]);
        } else {
            stillPending = true;
        }
    }
    // A frame whose ring slot was still busy is re-queued so its result is never lost.
    if (stateCopyMissed_ && hasRendered_) QueueStateCopy(1 - currStateIdx_);
    if (stillPending && flushIfPending) ctx_->Flush();
}

SafetyReadResult GpuPipeline::PollStateStaging(bool flushIfPending) {
    SafetyReadResult out{};
    if (!ctx_) return out;
    DrainStateRing(flushIfPending);
    out.failed = readFailurePending_; // consumed only here, by the owner
    readFailurePending_ = false;
    if (out.failed) {
        out.failedGeneration = failedGen_;
        out.failedSubmission = failedSubmission_;
    }
    out.generation = out.failed ? failedGen_ : lastReadGen_;
    out.submittedFrame = out.failed ? failedSubmission_ : lastReadSubmission_;
    if (carriedBypass_) {
        out.status = SafetyReadStatus::Bypass;
    } else if (!out.failed && hasReadState_ && lastSubmission_ != 0 && lastReadSubmission_ == lastSubmission_ &&
               lastReadState_.valid > 0u) {
        out.status = SafetyReadStatus::ValidatedSdr;
    }
    return out;
}

void GpuPipeline::QueueStateCopy(int bufIdx) {
    if (!stateStage_[stateStageWriteIdx_] || !stateBuf_[bufIdx]) {
        CountFailure();
        failedSafetySeq_ = submitCounter_;
        LatchReadFailure(lastSubmittedGen_, lastSubmission_);
        stateCopyMissed_ = true;
        return;
    }
    if (stateStagePending_[stateStageWriteIdx_]) {
        stateCopyMissed_ = true;
        return;
    }
    ctx_->CopyResource(stateStage_[stateStageWriteIdx_].Get(), stateBuf_[bufIdx].Get());
    stateStagePending_[stateStageWriteIdx_] = true;
    stateStageFrame_[stateStageWriteIdx_] = submitCounter_;
    stateStageGen_[stateStageWriteIdx_] = lastSubmittedGen_;
    stateStageSubmission_[stateStageWriteIdx_] = lastSubmission_;
    stateStageWriteIdx_ = (stateStageWriteIdx_ + 1) % kStageRing;
    stateCopyMissed_ = false;
}

SafetyReadResult GpuPipeline::FlushSafety() {
    SafetyReadResult out{};
    if (!initialized_) {
        out.status = carriedBypass_ ? SafetyReadStatus::Bypass : SafetyReadStatus::Unknown;
        return out;
    }
    const SafetyReadResult polled = PollStateStaging();
    out.generation = lastSubmittedGen_;
    out.submittedFrame = lastSubmission_;
    out.failed = polled.failed; // an earlier lost result is still reported
    if (polled.failed) {
        out.failedGeneration = polled.failedGeneration;
        out.failedSubmission = polled.failedSubmission;
    }
    bool valid = false;
    if (hasRendered_) {
        StateRecord cur{};
        if (testFailSafetyReads_ || !ReadbackState(cur, true)) {
            CountFailure(testFailSafetyReads_);
            failedSafetySeq_ = submitCounter_;
            out.failed = true;
            out.failedGeneration = lastSubmittedGen_;
            out.failedSubmission = lastSubmission_;
        } else {
            lastReadState_ = cur;
            lastReadStateFrame_ = submitCounter_;
            lastReadGen_ = lastSubmittedGen_;
            lastReadSubmission_ = lastSubmission_;
            hasReadState_ = true;
            NoteSafetyState(cur, submitCounter_);
            valid = cur.valid > 0u;
        }
    }
    if (carriedBypass_) out.status = SafetyReadStatus::Bypass;
    else if (valid) out.status = SafetyReadStatus::ValidatedSdr;
    return out;
}

void GpuPipeline::ReleaseAnalysisResources() noexcept {
    // Results of frames already submitted are kept before their staging buffers go away.
    if (ctx_) {
        try {
            for (int k = 0; k < kStageRing; ++k) {
                const int i = (metricsWriteIdx_ + k) % kStageRing;
                if (metricsPending_[i] && metricsStage_[i]) CollectAnalysisSlot(i, true);
            }
        } catch (const std::bad_alloc&) {
            CountFailure();
        }
    }
    analysisReady_ = false;
    srvWave_.Reset(); uavWave_.Reset(); texWave_.Reset();
    srvCie_.Reset(); uavCie_.Reset(); texCie_.Reset();
    srvHud_.Reset(); texHud_.Reset();
    metricsUav_.Reset(); metricsBuf_.Reset();
    liliumTileSrv_.Reset(); liliumTileUav_.Reset(); liliumTileBuf_.Reset();
    for (int i = 0; i < kStageRing; ++i) {
        metricsStage_[i].Reset();
        metricsPending_[i] = false;
    }
    metricsWriteIdx_ = 0;
}

// Transactional: either every analysis resource exists or none does.
bool GpuPipeline::EnsureAnalysisResources(std::wstring& outErr) {
    if (analysisReady_ && liliumTileUav_) return true;
    auto fail = [this, &outErr](const wchar_t* what, bool injected = false) {
        ReleaseAnalysisResources();
        CountFailure(injected);
        outErr = what;
        return false;
    };
    auto makeUintTex = [&](uint32_t w, uint32_t h, ComPtr<ID3D11Texture2D>& tex,
                           ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11UnorderedAccessView>& uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        return SUCCEEDED(device_->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())) &&
               SUCCEEDED(device_->CreateShaderResourceView(tex.Get(), nullptr, srv.ReleaseAndGetAddressOf())) &&
               SUCCEEDED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, uav.ReleaseAndGetAddressOf()));
    };

    if (!analysisReady_) {
        ReleaseAnalysisResources();
        if (!makeUintTex(kWaveWidth, kWaveHeight, texWave_, srvWave_, uavWave_)) return fail(L"Waveform texture failed");
        if (!makeUintTex(kCieSize, kCieSize, texCie_, srvCie_, uavCie_)) return fail(L"CIE texture failed");

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kHudWidth; td.Height = kHudHeight; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<uint32_t> zero;
        try {
            if (testFailHudBuffer_ > 0) throw std::bad_alloc();
            zero.assign(static_cast<size_t>(kHudWidth) * kHudHeight, 0u);
        } catch (const std::bad_alloc&) {
            const bool injected = testFailHudBuffer_ > 0;
            if (injected) --testFailHudBuffer_;
            return fail(L"HUD buffer allocation failed", injected);
        }
        D3D11_SUBRESOURCE_DATA init{ zero.data(), kHudWidth * 4u, 0 };
        if (FAILED(device_->CreateTexture2D(&td, &init, texHud_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateShaderResourceView(texHud_.Get(), nullptr, srvHud_.ReleaseAndGetAddressOf()))) {
            return fail(L"HUD texture failed");
        }
        ++hudSerial_; // the panel content must be uploaded again

        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(LiliumMetrics);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(LiliumMetrics);
        if (FAILED(device_->CreateBuffer(&bd, nullptr, metricsBuf_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateUnorderedAccessView(metricsBuf_.Get(), nullptr, metricsUav_.ReleaseAndGetAddressOf()))) {
            return fail(L"Metrics buffer failed");
        }
        for (int i = 0; i < kStageRing; ++i) {
            D3D11_BUFFER_DESC sd{};
            sd.ByteWidth = sizeof(LiliumMetrics);
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            const bool injected = (i == 2 && testFailAnalysisStaging_ > 0);
            if (injected) --testFailAnalysisStaging_;
            if (injected ||
                FAILED(device_->CreateBuffer(&sd, nullptr, metricsStage_[i].ReleaseAndGetAddressOf()))) {
                return fail(L"Metrics staging failed", injected);
            }
        }
        analysisReady_ = true;
    }

    if (!liliumTileUav_) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = tileCount_ * static_cast<UINT>(sizeof(LiliumTile));
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(LiliumTile);
        const bool injected = testFailTileBuffer_ > 0;
        if (injected) {
            --testFailTileBuffer_;
            return fail(L"Analysis tile buffer failed", true);
        }
        if (FAILED(device_->CreateBuffer(&bd, nullptr, liliumTileBuf_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateShaderResourceView(liliumTileBuf_.Get(), nullptr, liliumTileSrv_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateUnorderedAccessView(liliumTileBuf_.Get(), nullptr, liliumTileUav_.ReleaseAndGetAddressOf()))) {
            return fail(L"Analysis tile buffer failed");
        }
    }
    return true;
}

bool GpuPipeline::EnsureFinalTargets(bool needComposite, std::wstring& outErr) {
    auto make = [&](ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11RenderTargetView>& rtv) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width_; td.Height = height_; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        return SUCCEEDED(device_->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())) &&
               SUCCEEDED(device_->CreateRenderTargetView(tex.Get(), nullptr, rtv.ReleaseAndGetAddressOf()));
    };
    if (!srvFinal_) {
        if (!make(texFinal_, rtvFinal_) ||
            FAILED(device_->CreateShaderResourceView(texFinal_.Get(), nullptr, srvFinal_.ReleaseAndGetAddressOf()))) {
            srvFinal_.Reset(); rtvFinal_.Reset(); texFinal_.Reset();
            CountFailure();
            outErr = L"Failed creating FP16 final target";
            return false;
        }
    }
    if (needComposite && !rtvComposite_ && !make(texComposite_, rtvComposite_)) {
        rtvComposite_.Reset(); texComposite_.Reset();
        CountFailure();
        outErr = L"Failed creating FP16 composite target";
        return false;
    }
    return true;
}

AnalysisCB GpuPipeline::BuildAnalysisCB(uint32_t width, uint32_t height, const Settings& s) {
    AnalysisCB cb{};
    // Every preview is evaluated by the composite, so analysis always measures the clean image.
    cb.viewMode = static_cast<uint32_t>(s.preview);
    if (s.analysisOverlay) {
        if (s.showMetricsHud) cb.panelFlags |= kPanelMetrics;
        if (s.showWaveform) cb.panelFlags |= kPanelWaveform;
        if (s.showCie) cb.panelFlags |= kPanelCie;
    }
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);
    const float sc = std::clamp(std::min(w / 1600.0f, h / 900.0f), 0.2f, 1.0f);
    const float m = std::floor(24.0f * sc);
    const auto set = [](float (&r)[4], float x, float y, float rw, float rh) {
        r[0] = std::floor(x); r[1] = std::floor(y); r[2] = std::floor(rw); r[3] = std::floor(rh);
    };
    set(cb.hudRect, m, m, kHudWidth * sc, kHudHeight * sc);
    set(cb.waveRect, m, h - m - 360.0f * sc, 768.0f * sc, 360.0f * sc);
    set(cb.cieRect, w - m - 400.0f * sc, h - m - 400.0f * sc, 400.0f * sc, 400.0f * sc);
    cb.panelScale = sc;
    return cb;
}

bool GpuPipeline::EnsureHansResources(std::wstring& outErr) {
    const uint32_t hw = std::max(1u, (width_ + 3u) / 4u);
    const uint32_t hh = std::max(1u, (height_ + 3u) / 4u);
    if (hansOutSrv_ && hansW_ == hw && hansH_ == hh) return true;
    ReleaseHansResources();
    auto makeTex = [&](ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv,
                       ComPtr<ID3D11UnorderedAccessView>& uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = hw; td.Height = hh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        return SUCCEEDED(device_->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())) &&
               SUCCEEDED(device_->CreateShaderResourceView(tex.Get(), nullptr, srv.ReleaseAndGetAddressOf())) &&
               SUCCEEDED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, uav.ReleaseAndGetAddressOf()));
    };
    if (!makeTex(hansRawTex_, hansRawSrv_, hansRawUav_) ||
        !makeTex(hansTmpTex_, hansTmpSrv_, hansTmpUav_) ||
        !makeTex(hansOutTex_, hansOutSrv_, hansOutUav_)) {
        ReleaseHansResources();
        CountFailure();
        outErr = L"Failed creating quarter-res HAnS textures";
        return false;
    }
    hansW_ = hw;
    hansH_ = hh;
    return true;
}

bool GpuPipeline::RunHansPasses(ID3D11ShaderResourceView* filteredSrv) {
    if (!hansOutSrv_ || hansW_ == 0 || hansH_ == 0) return false;
    ++hansDispatchCount_;
    const UINT gx = (hansW_ + 7u) / 8u;
    const UINT gy = (hansH_ + 7u) / 8u;
    // Pass 1: 4x4 block downsample tImg(t1) -> hansRaw(u7)
    {
        ID3D11ShaderResourceView* srvs[1] = { filteredSrv };
        ID3D11UnorderedAccessView* uavs[1] = { hansRawUav_.Get() };
        ctx_->CSSetShader(csHansDown_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(1, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(7, 1, uavs, nullptr);
        ctx_->Dispatch(gx, gy, 1);
        UnbindAll();
    }
    // Pass 2: horizontal radius-6 box blur + max dilation hansRaw(t9) -> hansTmp(u7)
    {
        ID3D11ShaderResourceView* srvs[1] = { hansRawSrv_.Get() };
        ID3D11UnorderedAccessView* uavs[1] = { hansTmpUav_.Get() };
        ctx_->CSSetShader(csHansBlurH_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(9, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(7, 1, uavs, nullptr);
        ctx_->Dispatch(gx, gy, 1);
        UnbindAll();
    }
    // Pass 3: vertical radius-6 box blur + max dilation + availability hansTmp(t9) -> hansOut(u7)
    {
        ID3D11ShaderResourceView* srvs[1] = { hansTmpSrv_.Get() };
        ID3D11UnorderedAccessView* uavs[1] = { hansOutUav_.Get() };
        ctx_->CSSetShader(csHansBlurV_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(9, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(7, 1, uavs, nullptr);
        ctx_->Dispatch(gx, gy, 1);
        UnbindAll();
    }
    return true;
}

bool GpuPipeline::EnsureLearnResources() {
    if (learnTex_) return true;
    const uint32_t w = std::max(1u, (width_ + 3u) / 4u);
    const uint32_t h = std::max(1u, (height_ + 3u) / 4u);
    const bool injected = std::exchange(testFailLearnAlloc_, 0) != 0;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bool ok = !injected && FitsVideoMemory(static_cast<uint64_t>(w) * h * 8u * (1u + kLearnRing)) &&
              SUCCEEDED(device_->CreateTexture2D(&td, nullptr, learnTex_.GetAddressOf())) &&
              SUCCEEDED(device_->CreateUnorderedAccessView(learnTex_.Get(), nullptr, learnUav_.GetAddressOf()));
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& stage : learnStage_) ok = ok && SUCCEEDED(device_->CreateTexture2D(&td, nullptr, stage.GetAddressOf()));
    if (!ok) {
        ReleaseLearn();
        CountFailure(injected);
    }
    return ok;
}

bool GpuPipeline::QueueLearnSample() {
    if (learnPending_[learnWrite_]) return false; // all three copies are still on their way: skip this one
    ID3D11ShaderResourceView* srvs[1] = { srvA_.Get() };
    ID3D11UnorderedAccessView* uavs[1] = { learnUav_.Get() };
    ctx_->CSSetShader(csHansDown_.Get(), nullptr, 0);
    ctx_->CSSetShaderResources(1, 1, srvs);
    ctx_->CSSetUnorderedAccessViews(7, 1, uavs, nullptr);
    ctx_->Dispatch((std::max(1u, (width_ + 3u) / 4u) + 7u) / 8u, (std::max(1u, (height_ + 3u) / 4u) + 7u) / 8u, 1);
    UnbindAll();
    ctx_->CopyResource(learnStage_[learnWrite_].Get(), learnTex_.Get());
    learnPending_[learnWrite_] = true;
    learnGen_[learnWrite_] = lastSubmittedGen_;
    learnSubmission_[learnWrite_] = lastSubmission_;
    learnSubmitSeq_[learnWrite_] = submitCounter_;
    learnWrite_ = (learnWrite_ + 1) % kLearnRing;
    ++learnDispatchCount_;
    return true;
}

bool GpuPipeline::PollLearn(std::vector<uint16_t>& out, uint32_t& w, uint32_t& h) {
    if (!ctx_ || !learnPending_[learnRead_]) return false;
    // The picture that turns out to be native HDR is sampled before anyone can know. It must not get out.
    DrainStateRing(false);
    if (carriedBypass_ || (hasReadState_ && lastReadState_.bypass != 0u)) {
        learnUnsafeDrops_ += LearnPending();
        DropLearnSamples();
        return false;
    }
    while (learnPending_[learnRead_] && (failedSafetySeq_ >= learnSubmitSeq_[learnRead_] || learnGen_[learnRead_] != lastSubmittedGen_)) {
        learnPending_[learnRead_] = false;
        learnRead_ = (learnRead_ + 1) % kLearnRing;
        ++learnUnsafeDrops_;
    }
    if (!learnPending_[learnRead_] || !learnStage_[learnRead_]) return false;
    if (validatedSafeSeq_ < learnSubmitSeq_[learnRead_]) {
        ctx_->Flush(); // its result is still on the way
        return false;
    }
    ID3D11Texture2D* stage = learnStage_[learnRead_].Get();
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = ctx_->Map(stage, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
    learnPending_[learnRead_] = false;
    learnRead_ = (learnRead_ + 1) % kLearnRing;
    if (FAILED(hr) || !m.pData) {
        CountFailure();
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    stage->GetDesc(&td);
    bool ok = true;
    try {
        out.resize(static_cast<size_t>(td.Width) * td.Height * 4u);
        for (uint32_t y = 0; y < td.Height; ++y) {
            std::memcpy(out.data() + static_cast<size_t>(y) * td.Width * 4u,
                        static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(td.Width) * 8u);
        }
        w = td.Width;
        h = td.Height;
    } catch (const std::bad_alloc&) {
        ok = false; // one sample less
    }
    ctx_->Unmap(stage, 0);
    return ok;
}

void GpuPipeline::DrawPresent(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* filtered, int stateIdx) {
    ID3D11RenderTargetView* rtvs[1] = { rtv };
    ID3D11ShaderResourceView* srvs[2] = { rawSrv_.Get(), filtered };
    ID3D11ShaderResourceView* stSrv[1] = { stateSrv_[stateIdx].Get() };
    ID3D11ShaderResourceView* hSrv[2] = { hansOutSrv_.Get(), frameMaskSrv_ }; // t9, t10
    ID3D11SamplerState* samps[1] = { linearClampSampler_.Get() };
    ctx_->OMSetRenderTargets(1, rtvs, nullptr);
    ctx_->PSSetShaderResources(0, 2, srvs);
    ctx_->PSSetShaderResources(3, 1, stSrv);
    ctx_->PSSetShaderResources(9, 2, hSrv);
    ctx_->PSSetSamplers(0, 1, samps);
    ctx_->PSSetShader(psPresent_.Get(), nullptr, 0);
    ctx_->Draw(3, 0);
    UnbindAll();
}

void GpuPipeline::DrawComposite(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* filtered, int stateIdx) {
    ID3D11RenderTargetView* rtvs[1] = { rtv };
    ID3D11ShaderResourceView* rawSrv[2] = { rawSrv_.Get(), filtered };
    ID3D11ShaderResourceView* stSrv[1] = { stateSrv_[stateIdx].Get() };
    ID3D11ShaderResourceView* panel[4] = { srvFinal_.Get(), srvWave_.Get(), srvCie_.Get(), srvHud_.Get() };
    ID3D11ShaderResourceView* mSrv[1] = { frameMaskSrv_ };
    ID3D11SamplerState* samps[1] = { linearClampSampler_.Get() };
    ctx_->OMSetRenderTargets(1, rtvs, nullptr);
    ctx_->PSSetShaderResources(0, 2, rawSrv);
    ctx_->PSSetShaderResources(3, 1, stSrv);
    ctx_->PSSetShaderResources(4, 4, panel);
    ctx_->PSSetShaderResources(10, 1, mSrv);
    ctx_->PSSetSamplers(0, 1, samps);
    ctx_->PSSetShader(psComposite_.Get(), nullptr, 0);
    ctx_->Draw(3, 0);
    UnbindAll();
}

void GpuPipeline::RunAnalysisPasses(uint32_t analysisEpoch) {
    const UINT zero[4] = {};
    ctx_->ClearUnorderedAccessViewUint(uavWave_.Get(), zero);
    ctx_->ClearUnorderedAccessViewUint(uavCie_.Get(), zero);
    {
        ID3D11ShaderResourceView* srvs[1] = { srvFinal_.Get() };
        ID3D11UnorderedAccessView* uavs[3] = { liliumTileUav_.Get(), uavWave_.Get(), uavCie_.Get() };
        ctx_->CSSetShader(csLiliumAnalyze_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(4, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(3, 3, uavs, nullptr);
        ctx_->Dispatch(tilesX_, tilesY_, 1);
        UnbindAll();
    }
    {
        ID3D11ShaderResourceView* srvs[1] = { liliumTileSrv_.Get() };
        ID3D11UnorderedAccessView* uavs[1] = { metricsUav_.Get() };
        ctx_->CSSetShader(csLiliumReduce_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(8, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(6, 1, uavs, nullptr);
        ctx_->Dispatch(1, 1, 1);
        UnbindAll();
    }
    // Never skip a frame: a busy slot is collected (oldest, so effectively finished) before reuse.
    if (metricsPending_[metricsWriteIdx_]) CollectAnalysisSlot(metricsWriteIdx_, true);
    ctx_->CopyResource(metricsStage_[metricsWriteIdx_].Get(), metricsBuf_.Get());
    metricsPending_[metricsWriteIdx_] = true;
    metricsSeq_[metricsWriteIdx_] = ++metricsSubmit_;
    metricsEpoch_[metricsWriteIdx_] = analysisEpoch;
    metricsWriteIdx_ = (metricsWriteIdx_ + 1) % kStageRing;
}

// Returns false only while the slot is still being written by the GPU.
bool GpuPipeline::CollectAnalysisSlot(int slot, bool block) {
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = ctx_->Map(metricsStage_[slot].Get(), 0, D3D11_MAP_READ,
                                 block ? 0u : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT), &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
    metricsPending_[slot] = false;
    if (FAILED(hr) || !m.pData) {
        CountFailure();
        return true;
    }
    AnalysisSample sample{};
    std::memcpy(&sample.metrics, m.pData, sizeof(LiliumMetrics));
    ctx_->Unmap(metricsStage_[slot].Get(), 0);
    sample.seq = metricsSeq_[slot];
    sample.epoch = metricsEpoch_[slot];
    if (analysisBacklogCount_ < kAnalysisBacklogCap) {
        analysisBacklog_[analysisBacklogCount_++] = sample;
    } else {
        AnalysisSample& last = analysisBacklog_[kAnalysisBacklogCap - 1];
        if (sample.epoch == last.epoch) {
            last.metrics.maxCll = std::max(last.metrics.maxCll, sample.metrics.maxCll);
            last.metrics.meanY = std::max(last.metrics.meanY, sample.metrics.meanY);
        }
        CountFailure();
    }
    return true;
}

bool GpuPipeline::PollAnalysisStaging(std::vector<AnalysisSample>& out, bool block) {
    if (!ctx_) return false;
    // The write index is the oldest slot: walk forward to keep submission order.
    bool stillPending = false;
    for (int k = 0; k < kStageRing && !stillPending; ++k) {
        const int i = (metricsWriteIdx_ + k) % kStageRing;
        if (metricsPending_[i]) stillPending = !CollectAnalysisSlot(i, block);
    }
    if (stillPending) ctx_->Flush();
    if (analysisBacklogCount_ == 0) return false;
    bool injected = false;
    try {
        if (testFailMetricsAlloc_ > 0) {
            --testFailMetricsAlloc_;
            injected = true;
            throw std::bad_alloc();
        }
        out.reserve(out.size() + analysisBacklogCount_);
        for (size_t i = 0; i < analysisBacklogCount_; ++i) {
            out.push_back(analysisBacklog_[i]);
        }
        analysisBacklogCount_ = 0;
        return true;
    } catch (const std::bad_alloc&) {
        CountFailure(injected);
        return false; // analysisBacklog_ stays intact for retry
    }
}

bool GpuPipeline::UploadHud(const uint8_t* rgbaPremultiplied, uint32_t rowPitchBytes) {
    if (!initialized_ || !texHud_ || !rgbaPremultiplied) return false;
    ctx_->UpdateSubresource(texHud_.Get(), 0, nullptr, rgbaPremultiplied, rowPitchBytes, 0);
    return true;
}

void GpuPipeline::AbortShot() noexcept {
    shotStageAfter_.Reset();
    shotStageBefore_.Reset();
    shotPending_ = false;
}

ShotPoll GpuPipeline::PollShot(ShotSurfaces& out, bool block) {
    if (!shotPending_ || !ctx_) return ShotPoll::Idle;
    const UINT flags = block ? 0u : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT);
    D3D11_MAPPED_SUBRESOURCE ma{}, mb{};
    HRESULT hr = ctx_->Map(shotStageAfter_.Get(), 0, D3D11_MAP_READ, flags, &ma);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        ctx_->Flush();
        return ShotPoll::Pending;
    }
    if (FAILED(hr)) {
        CountFailure();
        AbortShot();
        return ShotPoll::Failed;
    }
    if (shotStageBefore_) {
        hr = ctx_->Map(shotStageBefore_.Get(), 0, D3D11_MAP_READ, flags, &mb);
        if (FAILED(hr)) {
            ctx_->Unmap(shotStageAfter_.Get(), 0);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                ctx_->Flush();
                return ShotPoll::Pending;
            }
            CountFailure();
            AbortShot();
            return ShotPoll::Failed;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    shotStageAfter_->GetDesc(&td);
    const size_t rowElems = static_cast<size_t>(td.Width) * 4u;
    auto copyRows = [&](const D3D11_MAPPED_SUBRESOURCE& m) {
        std::unique_ptr<uint16_t[]> buf(new (std::nothrow) uint16_t[rowElems * td.Height]);
        if (buf) {
            for (uint32_t y = 0; y < td.Height; ++y) {
                std::memcpy(buf.get() + y * rowElems,
                            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                            rowElems * sizeof(uint16_t));
            }
        }
        return buf;
    };
    out = {};
    out.width = td.Width;
    out.height = td.Height;
    out.after = copyRows(ma);
    ctx_->Unmap(shotStageAfter_.Get(), 0);
    bool ok = out.after != nullptr;
    if (shotStageBefore_) {
        out.before = copyRows(mb);
        ctx_->Unmap(shotStageBefore_.Get(), 0);
        ok = ok && out.before != nullptr;
    }
    AbortShot(); // releases staging memory
    if (!ok) CountFailure(); // host allocation failed
    return ok ? ShotPoll::Ready : ShotPoll::Failed;
}

bool GpuPipeline::ReadbackUintTexture(ID3D11Texture2D* tex, std::vector<uint32_t>& out) const {
    out.clear();
    if (!device_ || !ctx_ || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(device_->CreateTexture2D(&sd, nullptr, stg.GetAddressOf()))) return false;
    ctx_->CopyResource(stg.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
    out.resize(static_cast<size_t>(td.Width) * td.Height);
    for (uint32_t y = 0; y < td.Height; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * td.Width,
                    static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                    static_cast<size_t>(td.Width) * 4u);
    }
    ctx_->Unmap(stg.Get(), 0);
    return true;
}

bool GpuPipeline::RunAnalysisHarness(const void* finalRgba16f, uint32_t rowPitchBytes, uint32_t width, uint32_t height,
                                     const Settings& settings, LiliumMetrics& outMetrics,
                                     std::vector<uint32_t>& outWave, std::vector<uint32_t>& outCie, std::wstring& outErr) {
    outMetrics = {};
    if (!finalRgba16f || !EnsureTargetSize(width, height, outErr) ||
        !EnsureAnalysisResources(outErr) || !EnsureFinalTargets(false, outErr)) {
        return false;
    }
    UnbindAll();
    ctx_->UpdateSubresource(texFinal_.Get(), 0, nullptr, finalRgba16f, rowPitchBytes, 0);

    FrameRunParams fp{};
    fp.width = width;
    fp.height = height;
    fp.settings = settings;
    if (!UpdateFrameCB(BuildFrameCB(fp, tileCount_))) {
        outErr = L"Harness constant upload failed";
        return false;
    }
    ID3D11Buffer* cbs[1] = { frameCb_.Get() };
    ctx_->CSSetConstantBuffers(0, 1, cbs);
    RunAnalysisPasses(0u);

    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = sizeof(LiliumMetrics);
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> stg;
    if (FAILED(device_->CreateBuffer(&sd, nullptr, stg.GetAddressOf()))) {
        outErr = L"Harness staging failed";
        return false;
    }
    ctx_->CopyResource(stg.Get(), metricsBuf_.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) {
        outErr = L"Harness metrics map failed";
        return false;
    }
    std::memcpy(&outMetrics, m.pData, sizeof(LiliumMetrics));
    ctx_->Unmap(stg.Get(), 0);
    return ReadbackUintTexture(texWave_.Get(), outWave) && ReadbackUintTexture(texCie_.Get(), outCie);
}

bool GpuPipeline::ExecuteFrame(const FrameRunParams& params, ID3D11RenderTargetView* targetRtv, PipelineRunResult& outRes) {
    outRes = {};
    if (!initialized_ || !targetRtv) {
        outRes.error = L"Pipeline or RTV not ready";
        return false;
    }
    if (!EnsureTargetSize(params.width, params.height, outRes.error)) {
        CountFailure();
        outRes.hr = E_FAIL;
        return false;
    }

    PollQueries();
    DrainStateRing(false); // never consumes a latched read failure

    if (params.resetPrevStateBuffer) {
        StateRecord zero{};
        ctx_->UpdateSubresource(stateBuf_[0].Get(), 0, nullptr, &zero, sizeof(zero), 0);
        ctx_->UpdateSubresource(stateBuf_[1].Get(), 0, nullptr, &zero, sizeof(zero), 0);
        hasReadState_ = false;
        lastReadState_ = {};
        lastReadStateFrame_ = 0;
        carriedBypass_ = false;
        currStateIdx_ = 0;
        hasRendered_ = false;
        stateCopyMissed_ = false;
        for (int i = 0; i < kStageRing; ++i) stateStagePending_[i] = false;
        validatedSafeSeq_ = failedSafetySeq_ = 0;
        learnUnsafeDrops_ += LearnPending();
        DropLearnSamples(); // their safety results are gone
    }
    if (params.latchBypass) {
        StateRecord latched{};
        latched.bypass = 1u;
        ctx_->UpdateSubresource(stateBuf_[1 - currStateIdx_].Get(), 0, nullptr, &latched, sizeof(latched), 0);
        carriedBypass_ = true;
        validatedSafeSeq_ = 0;
    }

    const Settings es = params.settings.Clamped();
    const bool analysis = es.analysisOverlay;
    std::wstring resErr;
    bool composite = analysis && EnsureAnalysisResources(resErr) && EnsureFinalTargets(false, resErr);
    // A draft under review replaces the selected mask on screen; a clean screenshot needs its own picture then.
    const bool draftOn = params.draftContentId != 0 && draftSrv_ && draftId_ == params.draftContentId;
    bool wantShot = params.captureShot && !shotPending_ &&
                    EnsureFinalTargets(params.shotIncludeHud || draftOn, resErr);
    bool wantHans = es.localHighlights && EnsureHansResources(resErr);

    FrameCB cb = BuildFrameCB(params, tileCount_);
    if (!wantHans) cb.flags &= ~kFlagLocalHighlights;
    // One decision for the whole frame: the resident mask must be the very one these settings name.
    const bool maskOn = !es.uiMaskFile.empty() && maskSrv_ && params.maskContentId != 0 &&
                        residentId_ == params.maskContentId && residentLeaf_ == es.uiMaskFile;
    cb.maskActive = maskOn ? 1u : 0u;
    cb.maskInvert = (maskOn && es.invertMask) ? 1u : 0u;
    if (testForgeMaskInvert_ && !maskOn) cb.maskInvert = 1u;
    ID3D11ShaderResourceView* const savedMaskSrv = maskOn ? maskSrv_.Get() : maskFallbackSrv_.Get();
    const uint32_t savedMaskActive = cb.maskActive, savedMaskInvert = cb.maskInvert;
    if (draftOn) {
        cb.maskActive = 1u;
        cb.maskInvert = 0u;
    }
    frameMaskSrv_ = draftOn ? draftSrv_.Get() : savedMaskSrv;
    drawnMaskId_ = maskOn ? residentId_ : 0;
    drawnDraftId_ = draftOn ? draftId_ : 0;
    const bool maskView = draftOn ? params.draftOverlay : (maskOn && params.maskOverlay);
    const uint32_t effectiveView = maskView ? kMaskOverlayView : static_cast<uint32_t>(es.preview);
    // Draws the picture the saved settings alone would give.
    auto drawSaved = [&](FrameCB clean, ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* filtered) {
        clean.debugMode = 0u;
        clean.maskActive = savedMaskActive;
        clean.maskInvert = savedMaskInvert;
        if (!UpdateFrameCB(clean)) return false;
        ID3D11ShaderResourceView* const shown = std::exchange(frameMaskSrv_, savedMaskSrv);
        DrawPresent(rtv, filtered, currStateIdx_);
        frameMaskSrv_ = shown;
        return true;
    };
    cb.debugMode = effectiveView;
    // With the composite path, every preview and output dither are applied after analysis: measure the clean image.
    const uint32_t origFlags = cb.flags;
    if (composite) {
        cb.debugMode = 0u;
        cb.flags &= ~kFlagOutputDither;
    }
    // Upload every constant before any GPU work: never execute shaders with stale constants.
    bool constantsOk = UpdateFrameCB(cb);
    if (constantsOk && composite) {
        AnalysisCB acb = BuildAnalysisCB(width_, height_, es);
        acb.viewMode = effectiveView;
        constantsOk = UploadConstants(analysisCb_.Get(), &acb, sizeof(acb));
    }
    if (!constantsOk) {
        outRes.error = L"Constant buffer upload failed; frame not drawn";
        outRes.hr = E_FAIL;
        return false;
    }

    QuerySlot& qs = queries_[queryWriteIdx_];
    const bool useQuery = qs.disjoint && qs.tsStart && qs.tsUnpackEnd && qs.tsFilterEnd && qs.tsToneEnd && !qs.inFlight;
    if (useQuery) {
        ctx_->Begin(qs.disjoint.Get());
        ctx_->End(qs.tsStart.Get());
    }

    UnbindAll();
    ID3D11Buffer* cbs[1] = { frameCb_.Get() };
    ctx_->CSSetConstantBuffers(0, 1, cbs);
    ctx_->VSSetConstantBuffers(0, 1, cbs);
    ctx_->PSSetConstantBuffers(0, 1, cbs);

    // ------------------------------------------------------------------
    // Pass 0a: CS_Unpack (16x16)
    // ------------------------------------------------------------------
    {
        ID3D11ShaderResourceView* srvs[1] = { rawSrv_.Get() };
        ID3D11UnorderedAccessView* uavs[2] = { uavA_.Get(), tileUav_.Get() };
        ctx_->CSSetShader(csUnpack_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(0, 1, srvs);
        ctx_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx_->Dispatch(tilesX_, tilesY_, 1);
        UnbindAll();
    }

    // ------------------------------------------------------------------
    // Pass 0b: CS_ReduceState (256x1, single group)
    // ------------------------------------------------------------------
    const int prevIdx = 1 - currStateIdx_;
    {
        ID3D11ShaderResourceView* srvs[2] = { tileSrv_.Get(), stateSrv_[prevIdx].Get() };
        ID3D11UnorderedAccessView* uavs[1] = { stateUav_[currStateIdx_].Get() };
        ctx_->CSSetShader(csReduce_.Get(), nullptr, 0);
        ctx_->CSSetShaderResources(2, 2, srvs);
        ctx_->CSSetUnorderedAccessViews(2, 1, uavs, nullptr);
        ctx_->Dispatch(1, 1, 1);
        UnbindAll();
    }

    if (useQuery) ctx_->End(qs.tsUnpackEnd.Get());

    // Queue non-blocking state readback copy
    lastSubmittedGen_ = params.safetyGeneration;
    lastSubmission_ = params.safetySubmission ? params.safetySubmission : lastSubmission_ + 1;
    ++submitCounter_; // once per frame, before stamping; FlushSafety uses the same number
    QueueStateCopy(currStateIdx_);

    // Learn HUD reads the picture exactly as it was captured: before sharpening or smoothing reuse texA_.
    if (params.captureLearn && params.freshFrame && !carriedBypass_ && !(hasReadState_ && lastReadState_.bypass != 0u)) {
        if (EnsureLearnResources()) outRes.learnQueued = QueueLearnSample();
        else outRes.learnFailed = true;
    }

    // Common fullscreen state
    D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f };
    ctx_->RSSetViewports(1, &vp);
    ctx_->RSSetState(rasterSolidNoCull_.Get());
    float blendFactor[4] = {};
    ctx_->OMSetBlendState(blendOpaque_.Get(), blendFactor, 0xFFFFFFFFu);
    ctx_->OMSetDepthStencilState(depthDisabled_.Get(), 0);
    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vsQuad_.Get(), nullptr, 0);

    // Ping-pong tracking starting from A
    ID3D11ShaderResourceView* latestSrv = srvA_.Get();
    ID3D11RenderTargetView* otherRtv = rtvB_.Get();
    ID3D11ShaderResourceView* otherSrv = srvB_.Get();
    auto swapPingPong = [&]() {
        if (latestSrv == srvA_.Get()) {
            latestSrv = srvB_.Get();
            otherRtv = rtvA_.Get();
            otherSrv = srvA_.Get();
        } else {
            latestSrv = srvA_.Get();
            otherRtv = rtvB_.Get();
            otherSrv = srvB_.Get();
        }
    };

    const uint32_t f = cb.flags;
    uint32_t actualFlags = 0u;
    if ((f & kFlagAnimateTaps) != 0u) actualFlags |= kFlagAnimateTaps;
    if ((f & kFlagMarginDimmer) != 0u) actualFlags |= kFlagMarginDimmer;

    // ------------------------------------------------------------------
    // Pass 1: PS_ProtectedRCAS
    // ------------------------------------------------------------------
    if ((f & kFlagRcas) != 0u) {
        ID3D11RenderTargetView* rtvs[1] = { otherRtv };
        ID3D11ShaderResourceView* srvs[1] = { latestSrv };
        ctx_->OMSetRenderTargets(1, rtvs, nullptr);
        ctx_->PSSetShaderResources(1, 1, srvs);
        ctx_->PSSetShader(psRcas_.Get(), nullptr, 0);
        ctx_->Draw(3, 0);
        UnbindAll();
        swapPingPong();
        actualFlags |= kFlagRcas;
        if ((f & kFlagDenoise) != 0u) actualFlags |= kFlagDenoise;
    }

    // ------------------------------------------------------------------
    // Pass 2 & 3: PS_DebandFine / PS_DebandWide
    // ------------------------------------------------------------------
    if ((f & kFlagDeband) != 0u) {
        bool ranFine = false;
        if ((f & kFlagMultiScale) != 0u) {
            ID3D11RenderTargetView* rtvs[1] = { otherRtv };
            ID3D11ShaderResourceView* srvs[1] = { latestSrv };
            ctx_->OMSetRenderTargets(1, rtvs, nullptr);
            ctx_->PSSetShaderResources(1, 1, srvs);
            ctx_->PSSetShader(psDebandFine_.Get(), nullptr, 0);
            ctx_->Draw(3, 0);
            UnbindAll();
            swapPingPong();
            ranFine = true;
        }
        {
            ID3D11RenderTargetView* rtvs[1] = { otherRtv };
            ID3D11ShaderResourceView* srvs[1] = { latestSrv };
            ctx_->OMSetRenderTargets(1, rtvs, nullptr);
            ctx_->PSSetShaderResources(1, 1, srvs);
            ctx_->PSSetShader(psDebandWide_.Get(), nullptr, 0);
            ctx_->Draw(3, 0);
            UnbindAll();
            swapPingPong();
        }
        actualFlags |= kFlagDeband;
        if (ranFine) actualFlags |= kFlagMultiScale;
    }

    if (useQuery) ctx_->End(qs.tsFilterEnd.Get());

    if (wantHans && RunHansPasses(latestSrv) && (f & kFlagLocalHighlights) != 0u) {
        actualFlags |= kFlagLocalHighlights;
    }

    // ------------------------------------------------------------------
    // Pass 4: PS_ITM_Present -> swapchain / output RTV (fast path), or into FP16
    // targets when the analysis composite or a screenshot needs the final image.
    // ------------------------------------------------------------------
    ID3D11Texture2D* shotSource = nullptr;
    uint32_t finalUploadedFlags = cb.flags;
    if (!composite) {
        DrawPresent(targetRtv, latestSrv, currStateIdx_);
        if (wantShot) {
            // Pure post-ITM image (no preview) and, with the HUD option, the on-screen image.
            if (drawSaved(cb, rtvFinal_.Get(), latestSrv)) {
                shotSource = texFinal_.Get();
                if (params.shotIncludeHud) {
                    shotSource = nullptr;
                    if (UpdateFrameCB(cb)) {
                        DrawPresent(rtvComposite_.Get(), latestSrv, currStateIdx_);
                        shotSource = texComposite_.Get();
                    }
                }
            }
        }
    } else {
        DrawPresent(rtvFinal_.Get(), latestSrv, currStateIdx_);
        RunAnalysisPasses(params.analysisEpoch);
        outRes.analysisRan = true;

        // Restore full flags (including kFlagOutputDither) so PS_AnalysisComposite applies dither
        // strictly to eligible HDR pixels after false-color views and analysis panels.
        FrameCB compCb = cb;
        compCb.flags = origFlags;
        const bool forcedRestoreFail = testFailCompositeRestore_;
        if (forcedRestoreFail) {
            testFailCompositeRestore_ = false;
            CountFailure(true);
        }
        if (forcedRestoreFail || !UpdateFrameCB(compCb)) {
            if (useQuery) {
                ctx_->End(qs.tsToneEnd.Get());
                ctx_->End(qs.disjoint.Get());
                qs.inFlight = false;
            }
            UnbindAll();
            outRes.ok = false;
            outRes.error = L"Failed updating composite constants";
            outRes.hr = E_FAIL;
            return false;
        }
        finalUploadedFlags = compCb.flags;

        ID3D11Buffer* acbs[1] = { analysisCb_.Get() };
        ctx_->PSSetConstantBuffers(1, 1, acbs);
        DrawComposite(targetRtv, latestSrv, currStateIdx_);
        if (wantShot) {
            if (params.shotIncludeHud) {
                DrawComposite(rtvComposite_.Get(), latestSrv, currStateIdx_);
                shotSource = texComposite_.Get();
            } else if (!draftOn) {
                shotSource = texFinal_.Get(); // always the clean image on this path
            } else if (drawSaved(cb, rtvComposite_.Get(), latestSrv)) {
                shotSource = texComposite_.Get(); // the meters measured the draft; the file must not show it
            }
        }
    }
    if ((finalUploadedFlags & kFlagOutputDither) != 0u) actualFlags |= kFlagOutputDither;

    if (shotSource) {
        auto makeStaging = [&](ID3D11Texture2D* src, ComPtr<ID3D11Texture2D>& dst) {
            D3D11_TEXTURE2D_DESC sd{};
            src->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            return SUCCEEDED(device_->CreateTexture2D(&sd, nullptr, dst.ReleaseAndGetAddressOf()));
        };
        if (!makeStaging(shotSource, shotStageAfter_) ||
            (params.shotWantBefore && !makeStaging(rawTex_.Get(), shotStageBefore_))) {
            AbortShot();
            CountFailure();
            resErr = L"Screenshot staging allocation failed";
        } else {
            // Last check and both copies happen under the same lock the host cancels under.
            const ShotCommitGuard* guard = params.shotGuard;
            std::unique_lock<std::mutex> boundary;
            if (guard && guard->boundary) boundary = std::unique_lock<std::mutex>(*guard->boundary);
            if (guard && !guard->Current()) {
                AbortShot();
                outRes.shotCancelled = true;
            } else {
                ctx_->CopyResource(shotStageAfter_.Get(), shotSource);
                if (params.shotWantBefore) ctx_->CopyResource(shotStageBefore_.Get(), rawTex_.Get());
                shotPending_ = true;
                outRes.shotQueued = true;
                outRes.committedShotSeq = guard ? guard->seq : 0;
            }
        }
    }

    if (useQuery) {
        ctx_->End(qs.tsToneEnd.Get());
        ctx_->End(qs.disjoint.Get());
        qs.inFlight = true;
        qs.submitSeq = submitCounter_ - 1; // frames issued before this one
        queryWriteIdx_ = (queryWriteIdx_ + 1) % kQueryRing;
    }

    currStateIdx_ = 1 - currStateIdx_;
    hasRendered_ = true;
    if (!resErr.empty()) outRes.error = resErr; // non-fatal: the frame itself was rendered

    outRes.ok = true;
    outRes.stateReady = hasReadState_;
    outRes.latestState = lastReadState_;
    outRes.bypassLatched = carriedBypass_ || (hasReadState_ && (lastReadState_.bypass != 0u));
    outRes.timing = lastTiming_;
    outRes.executedFlags = actualFlags;
    return true;
}

bool GpuPipeline::RunReductionHarness(const std::vector<TileRecord>& tiles, const StateRecord& prevState,
                                      const FrameCB& cb, StateRecord& outState, std::wstring& outErr) {
    outState = {};
    if (!initialized_ || tiles.empty()) {
        outErr = L"Reduction harness invalid input";
        return false;
    }

    D3D11_BUFFER_DESC tbd{};
    tbd.ByteWidth = static_cast<UINT>(tiles.size() * sizeof(TileRecord));
    tbd.Usage = D3D11_USAGE_DEFAULT;
    tbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    tbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    tbd.StructureByteStride = sizeof(TileRecord);
    D3D11_SUBRESOURCE_DATA initTiles{ tiles.data(), tbd.ByteWidth, 0 };
    ComPtr<ID3D11Buffer> tBuf;
    if (FAILED(device_->CreateBuffer(&tbd, &initTiles, tBuf.GetAddressOf()))) {
        outErr = L"Harness tile buffer failed";
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC tsrvd{};
    tsrvd.Format = DXGI_FORMAT_UNKNOWN;
    tsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    tsrvd.Buffer.NumElements = static_cast<UINT>(tiles.size());
    ComPtr<ID3D11ShaderResourceView> tSrv;
    if (FAILED(device_->CreateShaderResourceView(tBuf.Get(), &tsrvd, tSrv.GetAddressOf()))) {
        outErr = L"Harness tile SRV failed";
        return false;
    }

    D3D11_BUFFER_DESC sbd{};
    sbd.ByteWidth = sizeof(StateRecord);
    sbd.Usage = D3D11_USAGE_DEFAULT;
    sbd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbd.StructureByteStride = sizeof(StateRecord);
    D3D11_SUBRESOURCE_DATA initPrev{ &prevState, sizeof(prevState), 0 };
    ComPtr<ID3D11Buffer> pBuf, cBuf, stgBuf;
    if (FAILED(device_->CreateBuffer(&sbd, &initPrev, pBuf.GetAddressOf())) ||
        FAILED(device_->CreateBuffer(&sbd, nullptr, cBuf.GetAddressOf()))) {
        outErr = L"Harness state buffer failed";
        return false;
    }
    D3D11_BUFFER_DESC stgd{};
    stgd.ByteWidth = sizeof(StateRecord);
    stgd.Usage = D3D11_USAGE_STAGING;
    stgd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateBuffer(&stgd, nullptr, stgBuf.GetAddressOf()))) {
        outErr = L"Harness staging buffer failed";
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC ssrvd{};
    ssrvd.Format = DXGI_FORMAT_UNKNOWN;
    ssrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    ssrvd.Buffer.NumElements = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC suavd{};
    suavd.Format = DXGI_FORMAT_UNKNOWN;
    suavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    suavd.Buffer.NumElements = 1;
    ComPtr<ID3D11ShaderResourceView> pSrv;
    ComPtr<ID3D11UnorderedAccessView> cUav;
    if (FAILED(device_->CreateShaderResourceView(pBuf.Get(), &ssrvd, pSrv.GetAddressOf())) ||
        FAILED(device_->CreateUnorderedAccessView(cBuf.Get(), &suavd, cUav.GetAddressOf()))) {
        outErr = L"Harness state view failed";
        return false;
    }

    FrameCB cbCopy = cb;
    cbCopy.tileCount = static_cast<uint32_t>(tiles.size());
    if (!UpdateFrameCB(cbCopy)) {
        outErr = L"Harness constant upload failed";
        return false;
    }

    UnbindAll();
    ID3D11Buffer* cbs[1] = { frameCb_.Get() };
    ID3D11ShaderResourceView* srvs[2] = { tSrv.Get(), pSrv.Get() };
    ID3D11UnorderedAccessView* uavs[1] = { cUav.Get() };
    ctx_->CSSetConstantBuffers(0, 1, cbs);
    ctx_->CSSetShader(csReduce_.Get(), nullptr, 0);
    ctx_->CSSetShaderResources(2, 2, srvs);
    ctx_->CSSetUnorderedAccessViews(2, 1, uavs, nullptr);
    ctx_->Dispatch(1, 1, 1);
    UnbindAll();

    ctx_->CopyResource(stgBuf.Get(), cBuf.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stgBuf.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) {
        outErr = L"Harness Map failed";
        return false;
    }
    std::memcpy(&outState, m.pData, sizeof(StateRecord));
    ctx_->Unmap(stgBuf.Get(), 0);
    return true;
}

bool GpuPipeline::ReadbackTexture(ID3D11Texture2D* tex, std::vector<uint16_t>& outHalfRgba,
                                  uint32_t& outW, uint32_t& outH) const {
    outHalfRgba.clear();
    outW = 0;
    outH = 0;
    if (!device_ || !ctx_ || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return false;

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = td.Width;
    sd.Height = td.Height;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = td.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(device_->CreateTexture2D(&sd, nullptr, stg.GetAddressOf()))) return false;

    ctx_->CopyResource(stg.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;

    outW = td.Width;
    outH = td.Height;
    outHalfRgba.resize(static_cast<size_t>(td.Width) * td.Height * 4);
    for (uint32_t y = 0; y < td.Height; ++y) {
        std::memcpy(outHalfRgba.data() + static_cast<size_t>(y) * td.Width * 4,
                    static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                    static_cast<size_t>(td.Width) * 8);
    }
    ctx_->Unmap(stg.Get(), 0);
    return true;
}

bool GpuPipeline::ReadbackStageA(std::vector<uint16_t>& outHalfRgba, uint32_t& outW, uint32_t& outH) const {
    return ReadbackTexture(texA_.Get(), outHalfRgba, outW, outH);
}

bool GpuPipeline::ReadbackRaw(std::vector<uint16_t>& outHalfRgba, uint32_t& outW, uint32_t& outH) const {
    return ReadbackTexture(rawTex_.Get(), outHalfRgba, outW, outH);
}

bool GpuPipeline::ReadbackState(StateRecord& outState, bool fromCurrent) const {
    outState = {};
    int idx = fromCurrent ? (1 - currStateIdx_) : currStateIdx_;
    if (!stateBuf_[idx]) return false;
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = sizeof(StateRecord);
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> stg;
    if (FAILED(device_->CreateBuffer(&sd, nullptr, stg.GetAddressOf()))) return false;
    ctx_->CopyResource(stg.Get(), stateBuf_[idx].Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx_->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
    std::memcpy(&outState, m.pData, sizeof(StateRecord));
    ctx_->Unmap(stg.Get(), 0);
    return true;
}

} // namespace wgc_itm

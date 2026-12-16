#include "CompositorD3D11.h"
#include "FalseColor.h"
#include "Lut.h"
#include "Shaders.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct DecodeCB { int32_t size[2]; int32_t interlaced; int32_t words; int32_t full; int32_t dpx; int32_t pad[2]; };
struct LayerCB { float dest[4]; float crop[4]; float size[2]; float kscale[2]; int32_t rotation; int32_t scaler; float antiRing; float sharpen; };
struct EncodeCB { int32_t size[2]; float sharpen; float pad; };
struct LutCB { float dmin[3]; int32_t size; float dmax[3]; float pad; };
struct ScopeCB {
    float plot[4]; float crop[4]; float src[4]; float acc[4];
    int32_t cfg[4];
    float opt[4];
    float m0[4], m1[4], m2[4];
    float ex[4];   // brillo, opacidad de la retícula, giro
    float loc[4];  // tamaño sin girar y del rectángulo en la salida
    float pk[4];   // marcas de pico, escala de sus números, tamaño de letra
};
struct ScaleCB {
    float dest[4]; float crop[4]; float size[2]; float k[2];
    int32_t rot; int32_t scaler; float anti; float sharp;
    int32_t lim0[2]; int32_t lim1[2];
    float destST[2]; int32_t rows; int32_t pad;
};

void CompositorD3D11::InputTex::Release() {
    SafeRelease(upload); SafeRelease(uploadSRV);
    SafeRelease(rgb); SafeRelease(rgbRTV); SafeRelease(rgbSRV);
    w = h = 0;
}

void CompositorD3D11::Accum::Release() {
    SafeRelease(tex); SafeRelease(rtv); SafeRelease(srv);
    w = h = 0;
}

void CompositorD3D11::Graded::Release() {
    SafeRelease(tex); SafeRelease(rtv); SafeRelease(srv);
    w = h = 0;
}

CompositorD3D11::~CompositorD3D11() {
    for (auto& t : inputs_) t.Release();
    for (auto& [k, gr] : graded_) gr.Release();
    for (auto& a : accums_) a.Release();
    for (auto& a : peaks_) a.Release();
    for (auto& a : peaksWide_) a.Release();
    for (TimeSet& t : timeSets_) {
        SafeRelease(t.disjoint);
        for (auto*& q : t.ts) SafeRelease(q);
    }
    SafeRelease(psPeaksReduce_);
    for (auto& [k, gr] : gamut_) gr.Release();
    SafeRelease(psGamut_);
    SafeRelease(vsPeaks_); SafeRelease(blendMax_);
    SafeRelease(vsScope_); SafeRelease(psScopePts_); SafeRelease(psScopeShow_); SafeRelease(cbScope_);
    SafeRelease(blendAdd_); SafeRelease(blendPremul_);
    for (auto& [k, l] : luts_) { SafeRelease(l.tex); SafeRelease(l.srv); }
    for (auto& [k, f] : fcs_) { SafeRelease(f.tex); SafeRelease(f.srv); }
    SafeRelease(psLut_); SafeRelease(cbLut_); SafeRelease(psFc_); SafeRelease(cbFc_);
    SafeRelease(viewComp_); SafeRelease(viewCompRTV_); SafeRelease(viewCompSRV_); SafeRelease(viewOut_); SafeRelease(viewOutRTV_);
    SafeRelease(psScaleH_); SafeRelease(psScaleV_); SafeRelease(cbScale_);
    SafeRelease(mid_); SafeRelease(midRTV_); SafeRelease(midSRV_);
    ReleaseOutput();
    SafeRelease(vs_); SafeRelease(psDecode_); SafeRelease(psLayer_); SafeRelease(psEncode_); SafeRelease(psPreview_); SafeRelease(psDecodeV210_); SafeRelease(psDecodeR210_); SafeRelease(psEncodeV210_);
    SafeRelease(cbDecode_); SafeRelease(cbLayer_); SafeRelease(cbEncode_);
    SafeRelease(rsScissor_); SafeRelease(rsNoScissor_);
    SafeRelease(ctx_); SafeRelease(dev_);
}

static bool Compile(const char* entry, const char* target, ID3DBlob** out, std::string& err) {
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(kShaderSource, strlen(kShaderSource), "shaders", nullptr, nullptr,
                            entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errors);
    if (FAILED(hr)) {
        err = std::string("error compilando ") + entry + ": " +
              (errors ? (const char*)errors->GetBufferPointer() : "?");
        SafeRelease(errors);
        return false;
    }
    SafeRelease(errors);
    return true;
}

static ID3D11Buffer* MakeCB(ID3D11Device* dev, UINT size) {
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = (size + 15) & ~15u;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* b = nullptr;
    dev->CreateBuffer(&d, nullptr, &b);
    return b;
}

bool CompositorD3D11::Init(std::string& err) {
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                                   D3D11_SDK_VERSION, &dev_, nullptr, &ctx_);
    if (FAILED(hr))  // sin GPU (máquinas virtuales): renderizador por software de Windows
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev_,
                               nullptr, &ctx_);
    if (FAILED(hr)) { err = "no se pudo crear el dispositivo Direct3D 11"; return false; }

    ID3DBlob *bvs = nullptr, *bd = nullptr, *bl = nullptr, *be = nullptr, *bp = nullptr;
    if (!Compile("VSMain", "vs_5_0", &bvs, err) || !Compile("PSDecode", "ps_5_0", &bd, err) ||
        !Compile("PSLayer", "ps_5_0", &bl, err) || !Compile("PSEncode", "ps_5_0", &be, err) ||
        !Compile("PSPreview", "ps_5_0", &bp, err)) {
        SafeRelease(bvs); SafeRelease(bd); SafeRelease(bl); SafeRelease(be); SafeRelease(bp);
        return false;
    }
    dev_->CreatePixelShader(bp->GetBufferPointer(), bp->GetBufferSize(), nullptr, &psPreview_);
    SafeRelease(bp);
    ID3DBlob *bd10 = nullptr, *be10 = nullptr, *br = nullptr;
    if (!Compile("PSDecodeV210", "ps_5_0", &bd10, err) || !Compile("PSEncodeV210", "ps_5_0", &be10, err) ||
        !Compile("PSDecodeR210", "ps_5_0", &br, err)) {
        SafeRelease(bd10); SafeRelease(be10); SafeRelease(br); SafeRelease(bvs); SafeRelease(bd); SafeRelease(bl); SafeRelease(be);
        return false;
    }
    dev_->CreatePixelShader(br->GetBufferPointer(), br->GetBufferSize(), nullptr, &psDecodeR210_);
    SafeRelease(br);
    dev_->CreatePixelShader(bd10->GetBufferPointer(), bd10->GetBufferSize(), nullptr, &psDecodeV210_);
    dev_->CreatePixelShader(be10->GetBufferPointer(), be10->GetBufferSize(), nullptr, &psEncodeV210_);
    SafeRelease(bd10); SafeRelease(be10);
    dev_->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &vs_);
    dev_->CreatePixelShader(bd->GetBufferPointer(), bd->GetBufferSize(), nullptr, &psDecode_);
    dev_->CreatePixelShader(bl->GetBufferPointer(), bl->GetBufferSize(), nullptr, &psLayer_);
    dev_->CreatePixelShader(be->GetBufferPointer(), be->GetBufferSize(), nullptr, &psEncode_);
    SafeRelease(bvs); SafeRelease(bd); SafeRelease(bl); SafeRelease(be);

    cbDecode_ = MakeCB(dev_, sizeof(DecodeCB));
    cbLayer_ = MakeCB(dev_, sizeof(LayerCB));
    cbEncode_ = MakeCB(dev_, sizeof(EncodeCB));
    cbLut_ = MakeCB(dev_, sizeof(LutCB));
    {
        ID3DBlob* bl3 = nullptr;
        if (!Compile("PSLut", "ps_5_0", &bl3, err)) return false;
        dev_->CreatePixelShader(bl3->GetBufferPointer(), bl3->GetBufferSize(), nullptr, &psLut_);
        SafeRelease(bl3);
        ID3DBlob* bfc = nullptr;
        if (!Compile("PSFalseColor", "ps_5_0", &bfc, err)) return false;
        dev_->CreatePixelShader(bfc->GetBufferPointer(), bfc->GetBufferSize(), nullptr, &psFc_);
        SafeRelease(bfc);
        cbFc_ = MakeCB(dev_, sizeof(FcParams));
        ID3DBlob *bh = nullptr, *bv = nullptr;
        if (!Compile("PSScaleH", "ps_5_0", &bh, err) || !Compile("PSScaleV", "ps_5_0", &bv, err)) return false;
        dev_->CreatePixelShader(bh->GetBufferPointer(), bh->GetBufferSize(), nullptr, &psScaleH_);
        dev_->CreatePixelShader(bv->GetBufferPointer(), bv->GetBufferSize(), nullptr, &psScaleV_);
        SafeRelease(bh); SafeRelease(bv);
        cbScale_ = MakeCB(dev_, sizeof(ScaleCB));
        // scopes
        ID3DBlob *bsv = nullptr, *bsp = nullptr, *bss = nullptr;
        ID3DBlob* bpk = nullptr;
        if (!Compile("VSScopePts", "vs_5_0", &bsv, err) || !Compile("PSScopePts", "ps_5_0", &bsp, err) ||
            !Compile("PSScopeShow", "ps_5_0", &bss, err) || !Compile("VSScopePeaks", "vs_5_0", &bpk, err)) {
            SafeRelease(bsv); SafeRelease(bsp); SafeRelease(bss); SafeRelease(bpk);
            return false;
        }
        dev_->CreateVertexShader(bpk->GetBufferPointer(), bpk->GetBufferSize(), nullptr, &vsPeaks_);
        SafeRelease(bpk);
        ID3DBlob* bpr = nullptr;
        if (!Compile("PSScopePeaksReduce", "ps_5_0", &bpr, err)) return false;
        dev_->CreatePixelShader(bpr->GetBufferPointer(), bpr->GetBufferSize(), nullptr, &psPeaksReduce_);
        SafeRelease(bpr);
        ID3DBlob* bgm = nullptr;
        if (!Compile("PSGamut", "ps_5_0", &bgm, err)) return false;
        dev_->CreatePixelShader(bgm->GetBufferPointer(), bgm->GetBufferSize(), nullptr, &psGamut_);
        SafeRelease(bgm);
        dev_->CreateVertexShader(bsv->GetBufferPointer(), bsv->GetBufferSize(), nullptr, &vsScope_);
        dev_->CreatePixelShader(bsp->GetBufferPointer(), bsp->GetBufferSize(), nullptr, &psScopePts_);
        dev_->CreatePixelShader(bss->GetBufferPointer(), bss->GetBufferSize(), nullptr, &psScopeShow_);
        SafeRelease(bsv); SafeRelease(bsp); SafeRelease(bss);
        cbScope_ = MakeCB(dev_, sizeof(ScopeCB));
        D3D11_BLEND_DESC bdsc = {};
        bdsc.RenderTarget[0].BlendEnable = TRUE;
        bdsc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bdsc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bdsc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bdsc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bdsc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bdsc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bdsc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev_->CreateBlendState(&bdsc, &blendAdd_);
        bdsc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;   // premultiplicado: c + fondo * (1 - a)
        bdsc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bdsc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        dev_->CreateBlendState(&bdsc, &blendPremul_);
        D3D11_BLEND_DESC bmx = {};
        bmx.RenderTarget[0].BlendEnable = TRUE;
        bmx.RenderTarget[0].SrcBlend = bmx.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bmx.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
        bmx.RenderTarget[0].SrcBlendAlpha = bmx.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bmx.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
        bmx.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        dev_->CreateBlendState(&bmx, &blendMax_);
        if (!vsScope_ || !psScopePts_ || !psScopeShow_ || !cbScope_ || !blendAdd_ || !blendPremul_ || !vsPeaks_ || !blendMax_) {
            err = "fallo creando los scopes en la GPU";
            return false;
        }
    }

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    dev_->CreateRasterizerState(&rd, &rsNoScissor_);
    rd.ScissorEnable = TRUE;
    dev_->CreateRasterizerState(&rd, &rsScissor_);

    if (!vs_ || !psDecode_ || !psLayer_ || !psEncode_ || !psPreview_ || !psDecodeV210_ || !psEncodeV210_ || !psDecodeR210_ || !cbDecode_ || !cbLayer_ || !cbEncode_ ||
        !rsScissor_ || !rsNoScissor_ || !psLut_ || !cbLut_ || !psFc_ || !cbFc_ || !psScaleH_ || !psScaleV_ || !cbScale_) {
        err = "fallo creando recursos de GPU";
        return false;
    }
    return true;
}

template <class T> void CompositorD3D11::UpdateCB(ID3D11Buffer* cb, const T& data) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx_->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &data, sizeof(T));
        ctx_->Unmap(cb, 0);
    }
}

static ID3D11Texture2D* MakeTex(ID3D11Device* dev, int w, int h, DXGI_FORMAT fmt, D3D11_USAGE usage,
                                UINT bind, UINT cpu) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = fmt; d.SampleDesc.Count = 1;
    d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu;
    ID3D11Texture2D* t = nullptr;
    dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

void CompositorD3D11::ReleaseOutput() {
    SafeRelease(comp_); SafeRelease(compRTV_); SafeRelease(compSRV_);
    SafeRelease(enc_); SafeRelease(encRTV_); SafeRelease(staging_);
    SafeRelease(preview_); SafeRelease(previewRTV_); SafeRelease(previewSRV_);
    outW_ = outH_ = 0;
}

bool CompositorD3D11::SetOutputSize(int w, int h, bool ten, std::string& err) {
    if (w == outW_ && h == outH_ && ten == outTen_ && comp_) return true;
    ReleaseOutput();
    comp_ = MakeTex(dev_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    // UYVY: un texel RGBA8 cada 2 píxeles. v210: un texel R10G10B10A2 por palabra de 32 bits.
    const int encW = ten ? V210RowBytes(w) / 4 : w / 2;
    const DXGI_FORMAT encF = ten ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    enc_ = MakeTex(dev_, encW, h, encF, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    staging_ = MakeTex(dev_, encW, h, encF, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    preview_ = MakeTex(dev_, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    if (!comp_ || !enc_ || !staging_ || !preview_) { err = "no se pudieron crear las texturas de salida"; return false; }
    dev_->CreateRenderTargetView(preview_, nullptr, &previewRTV_);
    dev_->CreateShaderResourceView(preview_, nullptr, &previewSRV_);
    dev_->CreateRenderTargetView(comp_, nullptr, &compRTV_);
    dev_->CreateShaderResourceView(comp_, nullptr, &compSRV_);
    dev_->CreateRenderTargetView(enc_, nullptr, &encRTV_);
    outW_ = w; outH_ = h; outTen_ = ten;
    return true;
}

bool CompositorD3D11::EnsureInput(int slot, int w, int h, int fmt, int rowBytes) {
    if (slot >= (int)inputs_.size()) inputs_.resize(slot + 1);
    InputTex& t = inputs_[slot];
    const int words = fmt ? rowBytes / 4 : w / 2;
    if (t.w == w && t.h == h && t.fmt == fmt && t.words == words && t.rgb) return true;
    t.Release();
    const DXGI_FORMAT uf = fmt >= 2 ? DXGI_FORMAT_R32_UINT : fmt == 1 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    t.upload = MakeTex(dev_, words, h, uf, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE);
    t.rgb = MakeTex(dev_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    if (!t.upload || !t.rgb) { t.Release(); return false; }
    dev_->CreateShaderResourceView(t.upload, nullptr, &t.uploadSRV);
    dev_->CreateRenderTargetView(t.rgb, nullptr, &t.rgbRTV);
    dev_->CreateShaderResourceView(t.rgb, nullptr, &t.rgbSRV);
    t.w = w; t.h = h; t.fmt = fmt; t.words = words;
    return true;
}

bool CompositorD3D11::HasInput(int slot) const {
    return slot >= 0 && slot < (int)inputs_.size() && inputs_[slot].rgb != nullptr;
}

void CompositorD3D11::InputSize(int slot, int& w, int& h) const {
    w = h = 0;
    if (HasInput(slot)) { w = inputs_[slot].w; h = inputs_[slot].h; }
}

// El contexto se comparte con la interfaz (ImGui): fija todo el estado que usamos.
void CompositorD3D11::ResetState() {
    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_, nullptr, 0);
    ctx_->GSSetShader(nullptr, nullptr, 0);
    ctx_->HSSetShader(nullptr, nullptr, 0);
    ctx_->DSSetShader(nullptr, nullptr, 0);
    ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx_->OMSetDepthStencilState(nullptr, 0);
}

static void SetViewport(ID3D11DeviceContext* ctx, int w, int h) {
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
}

bool CompositorD3D11::UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt, bool fullLevels) {
    if (w <= 0 || h <= 0 || (w & 1)) return false;
    if (!EnsureInput(slot, w, h, fmt, rowBytes)) return false;
    InputTex& t = inputs_[slot];

    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(t.upload, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    const size_t lineBytes = (size_t)t.words * 4;
    for (int y = 0; y < h; ++y)
        memcpy((uint8_t*)m.pData + (size_t)y * m.RowPitch, data + (size_t)y * rowBytes, lineBytes);
    ctx_->Unmap(t.upload, 0);

    DecodeCB cb = {{w, h}, interlaced ? 1 : 0, t.words, fullLevels ? 1 : 0, fmt == 3 ? 1 : 0, {0, 0}};
    UpdateCB(cbDecode_, cb);
    ResetState();
    ctx_->RSSetState(rsNoScissor_);
    ctx_->OMSetRenderTargets(1, &t.rgbRTV, nullptr);
    SetViewport(ctx_, w, h);
    ctx_->PSSetShader(fmt >= 2 ? psDecodeR210_ : fmt == 1 ? psDecodeV210_ : psDecode_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cbDecode_);
    ctx_->PSSetShaderResources(0, 1, &t.uploadSRV);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    ctx_->PSSetShaderResources(0, 1, &nullSRV);
    return true;
}

bool CompositorD3D11::EnsureMid(int w, int h) {
    if (mid_ && w <= midW_ && h <= midH_) return true;
    SafeRelease(mid_); SafeRelease(midRTV_); SafeRelease(midSRV_);
    midW_ = std::max(w, midW_);
    midH_ = std::max(h, midH_);
    mid_ = MakeTex(dev_, midW_, midH_, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    if (!mid_) { midW_ = midH_ = 0; return false; }
    dev_->CreateRenderTargetView(mid_, nullptr, &midRTV_);
    dev_->CreateShaderResourceView(mid_, nullptr, &midSRV_);
    return true;
}

int CompositorD3D11::CreateLut(const Lut3D& lut, std::string& err) {
    const int n = lut.size;
    if (n < 2 || lut.rgb.size() != (size_t)n * n * n * 3) { err = "LUT vacío"; return -1; }
    std::vector<float> rgba((size_t)n * n * n * 4);
    for (size_t i = 0, m = (size_t)n * n * n; i < m; ++i) {
        rgba[i * 4 + 0] = lut.rgb[i * 3 + 0];
        rgba[i * 4 + 1] = lut.rgb[i * 3 + 1];
        rgba[i * 4 + 2] = lut.rgb[i * 3 + 2];
        rgba[i * 4 + 3] = 1;
    }
    D3D11_TEXTURE3D_DESC d = {};
    d.Width = d.Height = d.Depth = (UINT)n;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {rgba.data(), (UINT)(n * 16), (UINT)(n * n * 16)};
    LutTex t;
    if (FAILED(dev_->CreateTexture3D(&d, &sd, &t.tex)) || FAILED(dev_->CreateShaderResourceView(t.tex, nullptr, &t.srv))) {
        SafeRelease(t.tex);
        err = "la GPU no pudo crear el LUT";
        return -1;
    }
    t.size = n;
    for (int k = 0; k < 3; ++k) { t.dmin[k] = lut.domainMin[k]; t.dmax[k] = lut.domainMax[k]; }
    const int id = nextLut_++;
    luts_[id] = t;
    return id;
}

void CompositorD3D11::DestroyLut(int id) {
    auto it = luts_.find(id);
    if (it == luts_.end()) return;
    SafeRelease(it->second.tex);
    SafeRelease(it->second.srv);
    luts_.erase(it);
    for (auto g = graded_.begin(); g != graded_.end();) {
        if (std::get<1>(g->first) == id) { g->second.Release(); g = graded_.erase(g); }
        else ++g;
    }
    for (auto g = gamut_.begin(); g != gamut_.end();) {
        if (std::get<1>(g->first) == id) { g->second.Release(); g = gamut_.erase(g); }
        else ++g;
    }
}

int CompositorD3D11::CreateFalseColor(const FcBuilt& fc, std::string& err) {
    if (fc.table.size() < 2) { err = "False Color sin tabla"; return -1; }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)fc.table.size();
    d.Height = 1;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {fc.table.data(), (UINT)(fc.table.size() * 4), 0};
    FcTex t;
    if (FAILED(dev_->CreateTexture2D(&d, &sd, &t.tex)) || FAILED(dev_->CreateShaderResourceView(t.tex, nullptr, &t.srv))) {
        SafeRelease(t.tex);
        err = "la GPU no pudo crear el False Color";
        return -1;
    }
    t.params.resize(sizeof(FcParams) / 4);
    memcpy(t.params.data(), &fc.p, sizeof(FcParams));
    const int id = nextFc_++;
    fcs_[id] = t;
    return id;
}

void CompositorD3D11::DestroyFalseColor(int id) {
    auto it = fcs_.find(id);
    if (it == fcs_.end()) return;
    SafeRelease(it->second.tex);
    SafeRelease(it->second.srv);
    fcs_.erase(it);
    for (auto g = graded_.begin(); g != graded_.end();) {
        if (std::get<2>(g->first) == id) { g->second.Release(); g = graded_.erase(g); }
        else ++g;
    }
    for (auto g = gamut_.begin(); g != gamut_.end();) {
        if (std::get<2>(g->first) == id) { g->second.Release(); g = gamut_.erase(g); }
        else ++g;
    }
}

// Imagen de la entrada 'slot' con el LUT y/o el falso color aplicados (se recalcula en cada Render). Con los
// dos, primero el LUT y el falso color mide el resultado.
ID3D11ShaderResourceView* CompositorD3D11::GradedInput(int slot, int lut, int fc) {
    if (!HasInput(slot) || (lut < 0 && fc < 0)) return nullptr;
    auto lt = luts_.find(lut);
    auto ft = fcs_.find(fc);
    if ((lut >= 0 && lt == luts_.end()) || (fc >= 0 && ft == fcs_.end())) return nullptr;
    const InputTex& in = inputs_[slot];
    ID3D11ShaderResourceView* src = in.rgbSRV;
    if (lut >= 0 && fc >= 0) {
        src = GradedInput(slot, lut, -1);
        if (!src) return nullptr;
    }
    Graded& gr = graded_[{slot, lut, fc}];
    if (gr.w != in.w || gr.h != in.h || !gr.tex) {
        gr.Release();
        gr.tex = MakeTex(dev_, in.w, in.h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        if (!gr.tex) return nullptr;
        dev_->CreateRenderTargetView(gr.tex, nullptr, &gr.rtv);
        dev_->CreateShaderResourceView(gr.tex, nullptr, &gr.srv);
        gr.w = in.w;
        gr.h = in.h;
    }
    ID3D11ShaderResourceView* srvs[2] = {src, nullptr};
    if (fc < 0) {
        LutCB cb = {};
        for (int k = 0; k < 3; ++k) { cb.dmin[k] = lt->second.dmin[k]; cb.dmax[k] = lt->second.dmax[k]; }
        cb.size = lt->second.size;
        UpdateCB(cbLut_, cb);
        ctx_->PSSetShader(psLut_, nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, &cbLut_);
        srvs[1] = lt->second.srv;
    } else {
        FcParams fp;
        memcpy(&fp, ft->second.params.data(), sizeof(FcParams));
        UpdateCB(cbFc_, fp);
        ctx_->PSSetShader(psFc_, nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, &cbFc_);
        srvs[1] = ft->second.srv;
    }
    ctx_->RSSetState(rsNoScissor_);
    ctx_->OMSetRenderTargets(1, &gr.rtv, nullptr);
    SetViewport(ctx_, in.w, in.h);
    ctx_->PSSetShaderResources(0, 2, srvs);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* nulls[2] = {nullptr, nullptr};
    ctx_->PSSetShaderResources(0, 2, nulls);
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    return gr.srv;
}

// Scope k del fotograma: acumula la traza de 'src' y la dibuja (con su retícula y fondo) en el rectángulo de la capa.
void CompositorD3D11::DrawScope(const LayerDraw& l, ID3D11ShaderResourceView* src, int srcW, int srcH, ID3D11RenderTargetView* rtv,
                                int W, int H, int k) {
    const ScopeDraw& sd = l.scope;
    const bool timed = timing_ && k < kTimeScopes;  // medida por pasos: las 4 marcas siempre, aunque no se dibuje
    if (timed) { Stamp(2 + 4 * k); timing_->scopes = std::max(timing_->scopes, k + 1); }
    auto bail = [&] { if (timed) { Stamp(2 + 4 * k + 1); Stamp(2 + 4 * k + 2); Stamp(2 + 4 * k + 3); } };
    if (sd.gridW <= 0 || sd.gridH <= 0 || sd.accW <= 0 || sd.accH <= 0) { bail(); return; }
    if ((int)accums_.size() <= k) accums_.resize(k + 1);
    Accum& a = accums_[k];
    if (a.w != sd.accW || a.h != sd.accH || !a.tex) {
        a.Release();
        a.tex = MakeTex(dev_, sd.accW, sd.accH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        if (!a.tex) { bail(); return; }
        dev_->CreateRenderTargetView(a.tex, nullptr, &a.rtv);
        dev_->CreateShaderResourceView(a.tex, nullptr, &a.srv);
        a.w = sd.accW;
        a.h = sd.accH;
    }
    ScopeCB cb = {};
    memcpy(cb.plot, sd.plot, sizeof(cb.plot));
    memcpy(cb.crop, l.crop, sizeof(cb.crop));
    cb.src[0] = (float)srcW; cb.src[1] = (float)srcH; cb.src[2] = (float)sd.gridW; cb.src[3] = (float)sd.gridH;
    cb.acc[0] = (float)sd.accW; cb.acc[1] = (float)sd.accH; cb.acc[2] = sd.gain; cb.acc[3] = sd.bg;
    cb.cfg[0] = sd.type; cb.cfg[1] = sd.mode; cb.cfg[2] = sd.chans; cb.cfg[3] = sd.sampleRot;
    ID3D11ShaderResourceView* over = sd.overlay >= 0 && HasInput(sd.overlay) ? inputs_[sd.overlay].rgbSRV : nullptr;
    cb.opt[0] = sd.zoom; cb.opt[1] = l.dest[0]; cb.opt[2] = l.dest[1]; cb.opt[3] = over ? 1.0f : 0.0f;
    for (int q = 0; q < 3; ++q) { cb.m0[q] = sd.xyz[q]; cb.m1[q] = sd.xyz[3 + q]; cb.m2[q] = sd.xyz[6 + q]; }
    cb.m0[3] = (float)sd.cieCheck;
    cb.ex[0] = sd.bright; cb.ex[1] = sd.gridAlpha; cb.ex[2] = (float)sd.rot;
    cb.loc[0] = (float)sd.localW; cb.loc[1] = (float)sd.localH; cb.loc[2] = l.dest[2]; cb.loc[3] = l.dest[3];
    cb.pk[0] = sd.peaks && sd.type == 0 ? 1.0f : 0.0f; cb.pk[1] = (float)sd.scale; cb.pk[2] = (float)sd.fontScale; cb.pk[3] = (float)sd.zone;
    UpdateCB(cbScope_, cb);
    ID3D11ShaderResourceView* nulls[2] = {nullptr, nullptr};

    // 1) acumulación: un punto por píxel muestreado y canal
    const float zero[4] = {0, 0, 0, 0};
    ctx_->OMSetRenderTargets(1, &a.rtv, nullptr);
    ctx_->ClearRenderTargetView(a.rtv, zero);
    SetViewport(ctx_, sd.accW, sd.accH);
    ctx_->RSSetState(rsNoScissor_);
    ctx_->OMSetBlendState(blendAdd_, nullptr, 0xffffffff);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ctx_->VSSetShader(vsScope_, nullptr, 0);
    ctx_->VSSetConstantBuffers(0, 1, &cbScope_);
    ctx_->VSSetShaderResources(0, 1, &src);
    ctx_->PSSetShader(psScopePts_, nullptr, 0);
    ctx_->Draw((UINT)((size_t)sd.gridW * sd.gridH * std::max(1, sd.chans)), 0);
    if (timed) Stamp(2 + 4 * k + 1);
    // picos del Waveform: máximo (x = 0) y 1 - mínimo (x = 1) de cada canal
    ID3D11ShaderResourceView* peakSrv = nullptr;
    if (sd.peaks && sd.type == 0) {
        if ((int)peaks_.size() <= k) { peaks_.resize(k + 1); peaksWide_.resize(k + 1); }
        auto make = [&](Accum& t, int w, int h) {
            if (t.tex) return;
            t.tex = MakeTex(dev_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
            if (!t.tex) return;
            dev_->CreateRenderTargetView(t.tex, nullptr, &t.rtv);
            dev_->CreateShaderResourceView(t.tex, nullptr, &t.srv);
            t.w = w; t.h = h;
        };
        Accum &pk = peaks_[k], &pw = peaksWide_[k];
        make(pk, 2, 1);
        make(pw, 128, 64);
        if (pk.tex && pw.tex) {
            ctx_->OMSetRenderTargets(1, &pw.rtv, nullptr);  // los puntos, repartidos para no pelearse por un píxel
            ctx_->ClearRenderTargetView(pw.rtv, zero);
            SetViewport(ctx_, 128, 64);
            ctx_->OMSetBlendState(blendMax_, nullptr, 0xffffffff);
            ctx_->VSSetShader(vsPeaks_, nullptr, 0);
            ctx_->Draw((UINT)((size_t)sd.gridW * sd.gridH * 2), 0);
            ctx_->VSSetShaderResources(0, 1, nulls);
            ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);  // y su máximo, a 2 x 1
            ctx_->VSSetShader(vs_, nullptr, 0);
            ctx_->OMSetRenderTargets(1, &pk.rtv, nullptr);
            SetViewport(ctx_, 2, 1);
            ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
            ctx_->PSSetShader(psPeaksReduce_, nullptr, 0);
            ctx_->PSSetShaderResources(0, 1, &pw.srv);
            ctx_->Draw(3, 0);
            ctx_->PSSetShaderResources(0, 1, nulls);
            peakSrv = pk.srv;
        }
    }
    ctx_->VSSetShaderResources(0, 1, nulls);
    if (timed) Stamp(2 + 4 * k + 2);

    // 2) la traza con su retícula, en el rectángulo de la subcapa
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_, nullptr, 0);
    ctx_->OMSetRenderTargets(1, &rtv, nullptr);
    SetViewport(ctx_, W, H);
    ctx_->OMSetBlendState(blendPremul_, nullptr, 0xffffffff);
    ctx_->RSSetState(rsScissor_);
    D3D11_RECT r = {(LONG)l.dest[0], (LONG)l.dest[1], (LONG)(l.dest[0] + l.dest[2]), (LONG)(l.dest[1] + l.dest[3])};
    ctx_->RSSetScissorRects(1, &r);
    ctx_->PSSetShader(psScopeShow_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cbScope_);
    ID3D11ShaderResourceView* srvs[3] = {a.srv, over, peakSrv};
    ctx_->PSSetShaderResources(0, 3, srvs);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* nulls3[3] = {nullptr, nullptr, nullptr};
    ctx_->PSSetShaderResources(0, 3, nulls3);
    ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    if (timed) Stamp(2 + 4 * k + 3);
}

// Lee, sin esperar, las medidas de cuadros anteriores que la GPU ya ha terminado.
void CompositorD3D11::CollectTimes() {
    for (TimeSet& t : timeSets_) {
        if (!t.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        if (ctx_->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        UINT64 v[2 + 4 * kTimeScopes] = {};
        bool ok = !dj.Disjoint && dj.Frequency > 0;
        for (int i = 0; ok && i < 2 + 4 * t.scopes; ++i)
            ok = ctx_->GetData(t.ts[i], &v[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ok && !dj.Disjoint) continue;  // aún no
        t.pending = false;
        if (!ok) continue;
        const double f = 1000.0 / (double)dj.Frequency;
        double acc = 0, pk = 0, show = 0;
        for (int k = 0; k < t.scopes; ++k) {
            const UINT64* s = &v[2 + 4 * k];
            acc += (double)(s[1] - s[0]) * f;
            pk += (double)(s[2] - s[1]) * f;
            show += (double)(s[3] - s[2]) * f;
        }
        gpuMs_[0] = (float)((double)(v[1] - v[0]) * f);
        gpuMs_[1] = (float)acc;
        gpuMs_[2] = (float)pk;
        gpuMs_[3] = (float)show;
    }
}

ID3D11ShaderResourceView* CompositorD3D11::LayerSource(const LayerDraw& l) {
    if (!HasInput(l.slot)) return nullptr;
    const InputTex& in = inputs_[l.slot];
    ID3D11ShaderResourceView* src = (l.lut >= 0 || l.fc >= 0) ? GradedInput(l.slot, l.lut, l.fc) : nullptr;
    if (!l.gamut) return src;
    if (!src) src = in.rgbSRV;
    Graded& gr = gamut_[{l.slot, l.lut, l.fc}];
    if (gr.w != in.w || gr.h != in.h || !gr.tex) {
        gr.Release();
        gr.tex = MakeTex(dev_, in.w, in.h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        if (!gr.tex) return src;
        dev_->CreateRenderTargetView(gr.tex, nullptr, &gr.rtv);
        dev_->CreateShaderResourceView(gr.tex, nullptr, &gr.srv);
        gr.w = in.w;
        gr.h = in.h;
    }
    ctx_->RSSetState(rsNoScissor_);
    ctx_->OMSetRenderTargets(1, &gr.rtv, nullptr);
    SetViewport(ctx_, in.w, in.h);
    ctx_->PSSetShader(psGamut_, nullptr, 0);
    ctx_->PSSetShaderResources(0, 1, &src);
    ctx_->Draw(3, 0);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    ctx_->PSSetShaderResources(0, 1, &nullSRV);
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    return gr.srv;
}

// Compone las capas en 'rtv' (W x H): LUTs y falso color, escalado y recorte de cada capa.
void CompositorD3D11::ComposeLayers(const std::vector<LayerDraw>& layers, ID3D11RenderTargetView* rtv, int W, int H) {
    ID3D11ShaderResourceView* nullSRV = nullptr;
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};  // RGB 0 -> negro legal (código 16)
    // 0) LUTs y falso color: cada combinación entrada + LUT + escala que se usa, una vez
    auto keyOf = [](const LayerDraw& l) { return std::make_tuple(l.slot, l.lut, l.fc, l.gamut ? 1 : 0); };
    auto graded = [](const LayerDraw& l) { return l.lut >= 0 || l.fc >= 0 || l.gamut; };
    std::map<std::tuple<int, int, int, int>, ID3D11ShaderResourceView*> gradedSrv;
    for (const LayerDraw& l : layers)
        if (graded(l) && HasInput(l.slot) && !gradedSrv.count(keyOf(l))) gradedSrv[keyOf(l)] = LayerSource(l);

    // 1) composición
    ctx_->OMSetRenderTargets(1, &rtv, nullptr);
    ctx_->ClearRenderTargetView(rtv, black);
    SetViewport(ctx_, W, H);
    ctx_->RSSetState(rsScissor_);
    ctx_->PSSetShader(psLayer_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cbLayer_);
    int scopeK = 0;
    for (const LayerDraw& l : layers) {
        if (!HasInput(l.slot)) continue;
        const InputTex& t = inputs_[l.slot];
        ID3D11ShaderResourceView* src = t.rgbSRV;
        if (graded(l)) {
            auto gs = gradedSrv.find(keyOf(l));
            if (gs != gradedSrv.end() && gs->second) src = gs->second;
        }
        if (l.scope.type >= 0) {
            DrawScope(l, src, t.w, t.h, rtv, W, H, scopeK++);
            continue;
        }
        D3D11_RECT r = {(LONG)l.dest[0], (LONG)l.dest[1], (LONG)(l.dest[0] + l.dest[2]),
                        (LONG)(l.dest[1] + l.dest[3])};
        const bool swap = l.rotation == 90 || l.rotation == 270;
        const int destS = (int)(swap ? l.dest[3] : l.dest[2]), destT = (int)(swap ? l.dest[2] : l.dest[3]);
        const int lim0x = (int)std::floor(l.crop[0] * t.w), lim0y = (int)std::floor(l.crop[1] * t.h);
        const int lim1x = (int)std::ceil((l.crop[0] + l.crop[2]) * t.w) - 1, lim1y = (int)std::ceil((l.crop[1] + l.crop[3]) * t.h) - 1;
        const int rows = lim1y - lim0y + 1;

        if (l.scaler != 1 && destS > 0 && destT > 0 && rows > 0 && EnsureMid(destS, rows)) {
            // Lanczos en dos pasadas: s (fuente -> intermedia) y t (intermedia -> salida)
            ScaleCB sc = {};
            memcpy(sc.dest, l.dest, sizeof(sc.dest));
            memcpy(sc.crop, l.crop, sizeof(sc.crop));
            sc.size[0] = (float)t.w; sc.size[1] = (float)t.h;
            sc.k[0] = l.kscale[0]; sc.k[1] = l.kscale[1];
            sc.rot = l.rotation;
            sc.scaler = l.scaler;
            sc.anti = l.antiRing;
            sc.sharp = l.sharpen;
            sc.lim0[0] = lim0x; sc.lim0[1] = lim0y; sc.lim1[0] = lim1x; sc.lim1[1] = lim1y;
            sc.destST[0] = (float)destS; sc.destST[1] = (float)destT;
            sc.rows = rows;
            UpdateCB(cbScale_, sc);
            ctx_->PSSetConstantBuffers(0, 1, &cbScale_);

            ctx_->RSSetState(rsNoScissor_);
            ctx_->OMSetRenderTargets(1, &midRTV_, nullptr);
            SetViewport(ctx_, destS, rows);
            ctx_->PSSetShader(psScaleH_, nullptr, 0);
            ctx_->PSSetShaderResources(0, 1, &src);
            ctx_->Draw(3, 0);
            ctx_->PSSetShaderResources(0, 1, &nullSRV);

            ctx_->OMSetRenderTargets(1, &rtv, nullptr);
            SetViewport(ctx_, W, H);
            ctx_->RSSetState(rsScissor_);
            ctx_->RSSetScissorRects(1, &r);
            ctx_->PSSetShader(psScaleV_, nullptr, 0);
            ctx_->PSSetShaderResources(0, 1, &midSRV_);
            ctx_->Draw(3, 0);
            ctx_->PSSetShaderResources(0, 1, &nullSRV);
            continue;
        }

        // Píxel exacto (o caso límite): una pasada, sin interpolar.
        LayerCB cb = {};
        memcpy(cb.dest, l.dest, sizeof(cb.dest));
        memcpy(cb.crop, l.crop, sizeof(cb.crop));
        cb.size[0] = (float)t.w; cb.size[1] = (float)t.h;
        cb.kscale[0] = l.kscale[0]; cb.kscale[1] = l.kscale[1];
        cb.rotation = l.rotation;
        cb.scaler = l.scaler;
        cb.antiRing = l.antiRing;
        cb.sharpen = l.scaler == 1 ? 0.0f : l.sharpen;
        UpdateCB(cbLayer_, cb);
        ctx_->OMSetRenderTargets(1, &rtv, nullptr);
        SetViewport(ctx_, W, H);
        ctx_->RSSetState(rsScissor_);
        ctx_->RSSetScissorRects(1, &r);
        ctx_->PSSetShader(psLayer_, nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, &cbLayer_);
        ctx_->PSSetShaderResources(0, 1, &src);
        ctx_->Draw(3, 0);
    }
    ctx_->PSSetShaderResources(0, 1, &nullSRV);

}

bool CompositorD3D11::RenderView(const std::vector<LayerDraw>& layers, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (w != viewW_ || h != viewH_ || !viewComp_) {
        SafeRelease(viewComp_); SafeRelease(viewCompRTV_); SafeRelease(viewCompSRV_);
        SafeRelease(viewOut_); SafeRelease(viewOutRTV_);
        viewComp_ = MakeTex(dev_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        viewOut_ = MakeTex(dev_, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
        if (!viewComp_ || !viewOut_) { viewW_ = viewH_ = 0; return false; }
        dev_->CreateRenderTargetView(viewComp_, nullptr, &viewCompRTV_);
        dev_->CreateShaderResourceView(viewComp_, nullptr, &viewCompSRV_);
        dev_->CreateRenderTargetView(viewOut_, nullptr, &viewOutRTV_);
        viewW_ = w;
        viewH_ = h;
    }
    ResetState();
    ComposeLayers(layers, viewCompRTV_, w, h);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    ctx_->RSSetState(rsNoScissor_);
    EncodeCB ecb = {{w, h}, 0, 0};
    UpdateCB(cbEncode_, ecb);
    ctx_->OMSetRenderTargets(1, &viewOutRTV_, nullptr);
    SetViewport(ctx_, w, h);
    ctx_->PSSetShader(psPreview_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cbEncode_);
    ctx_->PSSetShaderResources(0, 1, &viewCompSRV_);
    ctx_->Draw(3, 0);
    ctx_->PSSetShaderResources(0, 1, &nullSRV);
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

bool CompositorD3D11::Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes) {
    if (!comp_) return false;
    ID3D11ShaderResourceView* nullSRV = nullptr;

    ResetState();
    timing_ = nullptr;
    if (dst) {  // solo los cuadros de salida: una medida en vuelo por juego, sin esperar a la GPU
        CollectTimes();
        TimeSet& t = timeSets_[timeNext_];
        if (!t.disjoint) {
            D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            dev_->CreateQuery(&qd, &t.disjoint);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            for (auto*& q : t.ts) dev_->CreateQuery(&qd, &q);
        }
        if (t.disjoint && !t.pending) {
            timing_ = &t;
            t.scopes = 0;
            ctx_->Begin(t.disjoint);
            Stamp(0);
        }
    }

    ComposeLayers(layers, compRTV_, outW_, outH_);

    // 2) pre-enfoque + RGB -> UYVY
    ctx_->RSSetState(rsNoScissor_);
    ctx_->OMSetRenderTargets(1, &encRTV_, nullptr);
    SetViewport(ctx_, outTen_ ? V210RowBytes(outW_) / 4 : outW_ / 2, outH_);
    EncodeCB ecb = {{outW_, outH_}, opt.sharpen, 0};
    UpdateCB(cbEncode_, ecb);
    ctx_->PSSetShader(outTen_ ? psEncodeV210_ : psEncode_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cbEncode_);
    ctx_->PSSetShaderResources(0, 1, &compSRV_);
    ctx_->Draw(3, 0);
    ctx_->PSSetShaderResources(0, 1, &nullSRV);

    // 3) vista previa para la interfaz (mismo pre-enfoque que la salida)
    ctx_->OMSetRenderTargets(1, &previewRTV_, nullptr);
    SetViewport(ctx_, outW_, outH_);
    ctx_->PSSetShader(psPreview_, nullptr, 0);
    ctx_->PSSetShaderResources(0, 1, &compSRV_);
    ctx_->Draw(3, 0);
    ctx_->PSSetShaderResources(0, 1, &nullSRV);
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);

    if (!dst) return true;

    if (timing_) {
        Stamp(1);
        ctx_->End(timing_->disjoint);
        timing_->pending = true;
        timing_ = nullptr;
        timeNext_ = (timeNext_ + 1) % kTimeSets;
    }
    // 4) lectura a memoria de la tarjeta
    ctx_->CopyResource(staging_, enc_);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx_->Map(staging_, 0, D3D11_MAP_READ, 0, &m))) return false;
    const size_t lineBytes = outTen_ ? (size_t)V210RowBytes(outW_) : (size_t)outW_ * 2;
    for (int y = 0; y < outH_; ++y)
        memcpy(dst + (size_t)y * dstRowBytes, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, std::min(lineBytes, (size_t)dstRowBytes));
    ctx_->Unmap(staging_, 0);
    return true;
}

std::unique_ptr<Compositor> CreateCompositor() { return std::make_unique<CompositorD3D11>(); }

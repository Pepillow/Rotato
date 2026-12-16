// Compositor en GPU con Metal (macOS). Mismos pasos que CompositorD3D11.cpp:
//   subir -> decodificar a RGB (16 bits float) -> [LUT] -> escalado en dos pasadas (o píxel
//   exacto) por capa -> codificar a UYVY / v210 -> leer a memoria para la tarjeta.
// Requiere ARC (-fobjc-arc).
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>

#include "Compositor.h"
#include "FalseColor.h"
#include "Lut.h"
#include "ShadersMetal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <tuple>
#include <utility>

namespace {

struct DecodeCB { int32_t size[2]; int32_t interlaced; int32_t words; int32_t full; int32_t dpx; int32_t pad[2]; };
struct LayerCB { float dest[4]; float crop[4]; float size[2]; float kscale[2]; int32_t rotation; int32_t scaler; float antiRing; float sharpen; };
struct EncodeCB { int32_t size[2]; float sharpen; float pad; };
struct LutCB { float dmin[3]; int32_t size; float dmax[3]; float pad; };
struct ScaleCB {
    float dest[4]; float crop[4]; float size[2]; float k[2];
    int32_t rot; int32_t scaler; float anti; float sharp;
    int32_t lim0[2]; int32_t lim1[2];
    float destST[2]; int32_t rows; int32_t pad;
};
struct ScopeCB {
    float plot[4]; float crop[4]; float src[4]; float acc[4];
    int32_t cfg[4];
    float opt[4];
    float m0[4], m1[4], m2[4];
    float ex[4];   // brillo, opacidad de la retícula, giro
    float loc[4];  // tamaño sin girar y del rectángulo en la salida
    float pk[4];   // marcas de pico, escala de sus números, tamaño de letra
};
static_assert(sizeof(ScopeCB) == 192, "ScopeCB");
static_assert(sizeof(FcParams) == 16 * (4 + 2 * kFcMaxBands), "FcCB en Metal");
static_assert(sizeof(DecodeCB) == 32 && sizeof(LayerCB) == 64 && sizeof(EncodeCB) == 16 && sizeof(LutCB) == 32 &&
              sizeof(ScaleCB) == 96, "mismo tamaño que en Metal");

class CompositorMetal final : public Compositor {
public:
    bool Init(std::string& err) override;
    const char* ApiName() const override { return "Metal"; }
    bool SetOutputSize(int w, int h, bool ten, std::string& err) override;
    bool OutputTenBit() const override { return outTen_; }
    bool UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt,
                     bool fullLevels) override;
    bool HasInput(int slot) const override { return slot >= 0 && slot < (int)inputs_.size() && inputs_[slot].rgb != nil; }
    void InputSize(int slot, int& w, int& h) const override {
        w = h = 0;
        if (HasInput(slot)) { w = inputs_[slot].w; h = inputs_[slot].h; }
    }
    int CreateLut(const Lut3D& lut, std::string& err) override;
    void DestroyLut(int id) override;
    int CreateFalseColor(const FcBuilt& fc, std::string& err) override;
    void DestroyFalseColor(int id) override;
    bool Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes) override;
    bool RenderView(const std::vector<LayerDraw>& layers, int w, int h) override;
    void* ViewNativeTexture() override { return (__bridge void*)viewOut_; }
    int OutputWidth() const override { return outW_; }
    int OutputHeight() const override { return outH_; }
    void* AcquireOutputTexture() override { return preview_ ? (void*)CFBridgingRetain(preview_) : nullptr; }
    void* AcquireInputTexture(int slot) override {
        return HasInput(slot) ? (void*)CFBridgingRetain(inputs_[slot].rgb) : nullptr;
    }
    void ReleaseTexture(void* tex) override { if (tex) CFRelease(tex); }
    void* NativeDevice() const override { return (__bridge void*)dev_; }
    void* NativeQueue() const override { return (__bridge void*)queue_; }

private:
    struct InputTex {
        int w = 0, h = 0, words = 0, fmt = 0, rowBytes = 0;
        id<MTLBuffer> upload;   // la imagen tal como llega de la tarjeta
        id<MTLTexture> raw;     // la misma, como textura (UYVY/v210/r210)
        id<MTLTexture> rgb;     // RGB 16 bits float
    };
    struct LutTex {
        id<MTLTexture> tex;
        int size = 0;
        float dmin[3] = {0, 0, 0}, dmax[3] = {1, 1, 1};
    };
    struct Graded { int w = 0, h = 0; id<MTLTexture> tex; };
    struct FcTex { id<MTLTexture> table; FcParams p; };

    id<MTLRenderPipelineState> Pipeline(NSString* fn, MTLPixelFormat fmt, std::string& err);
    id<MTLTexture> MakeTex(int w, int h, MTLPixelFormat f, MTLTextureUsage u);
    bool EnsureInput(int slot, int w, int h, int fmt, int rowBytes);
    bool EnsureMid(int w, int h);
    // Imagen de la entrada con el LUT y/o el falso color (-1 = sin él); con los dos, el falso color mide la imagen con el LUT.
    id<MTLTexture> GradedInput(id<MTLCommandBuffer> cb, int slot, int lut, int fc);
    // La imagen de la capa: la entrada, con LUT y/o falso color, y con el aviso de gamut si se pide (nil = la entrada)
    id<MTLTexture> LayerSource(id<MTLCommandBuffer> cb, const LayerDraw& l);
    std::map<std::tuple<int, int, int>, Graded> gamut_;
    id<MTLRenderPipelineState> psGamut_;
    static void Draw(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p, int vw, int vh);
    void ComposeLayers(id<MTLCommandBuffer> cb, const std::vector<LayerDraw>& layers, id<MTLTexture> target, int W, int H);
    // Scopes: acumulación (una textura por scope del fotograma) y su dibujo encima de la composición
    void DrawScope(id<MTLCommandBuffer> cb, const LayerDraw& l, id<MTLTexture> src, int srcW, int srcH, id<MTLTexture> target,
                   int W, int H, int k, bool& cleared);
    std::vector<id<MTLTexture>> accums_;
    id<MTLRenderPipelineState> psScopePts_, psScopeShow_, psScopePeaks_, psPeaksReduce_;
    float gpuTotalMs_ = -1;  // tiempo de GPU del último cuadro de salida
public:
    void GpuTimes(float ms[4]) const override { ms[0] = gpuTotalMs_; ms[1] = ms[2] = ms[3] = -1; }
private:
    std::vector<id<MTLTexture>> peaksWide_;  // picos repartidos en 128 x 64 (ver VSScopePeaks)
    std::vector<id<MTLTexture>> peaks_;  // picos del Waveform: 2 x 1 por scope (máximos y 1 - mínimos)
    id<MTLTexture> blank_;  // retícula vacía
    id<MTLTexture> viewComp_, viewOut_;  // vista aparte (ventana externa)
    int viewW_ = 0, viewH_ = 0;
    id<MTLRenderPipelineState> psPreviewBGRA_;

    id<MTLDevice> dev_;
    id<MTLCommandQueue> queue_;
    id<MTLLibrary> lib_;
    id<MTLRenderPipelineState> psDecode_, psDecodeV210_, psDecodeR210_, psLut_, psFc_, psLayer_, psScaleH_, psScaleV_,
        psEncode_, psEncodeV210_, psPreview_;
    std::vector<InputTex> inputs_;
    std::map<int, LutTex> luts_;
    int nextLut_ = 0;
    std::map<int, FcTex> fcs_;
    int nextFc_ = 0;
    std::map<std::tuple<int, int, int>, Graded> graded_;
    id<MTLTexture> mid_;
    int midW_ = 0, midH_ = 0;
    int outW_ = 0, outH_ = 0;
    bool outTen_ = false;
    id<MTLTexture> comp_, enc_, preview_;
    id<MTLBuffer> readback_;
    size_t readbackRow_ = 0;
};

id<MTLRenderPipelineState> CompositorMetal::Pipeline(NSString* fn, MTLPixelFormat fmt, std::string& err) {
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib_ newFunctionWithName:@"VSMain"];
    d.fragmentFunction = [lib_ newFunctionWithName:fn];
    d.colorAttachments[0].pixelFormat = fmt;
    NSError* e = nil;
    id<MTLRenderPipelineState> p = [dev_ newRenderPipelineStateWithDescriptor:d error:&e];
    if (!p) err = std::string("error creando ") + fn.UTF8String + ": " + (e ? e.localizedDescription.UTF8String : "?");
    return p;
}

bool CompositorMetal::Init(std::string& err) {
    dev_ = MTLCreateSystemDefaultDevice();
    if (!dev_) { err = "este Mac no tiene una GPU con Metal"; return false; }
    queue_ = [dev_ newCommandQueue];
    MTLCompileOptions* o = [MTLCompileOptions new];
    // Matemática exacta (sin "fast math"): mismos resultados que Direct3D en Windows.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    o.fastMathEnabled = NO;
#pragma clang diagnostic pop
    NSError* e = nil;
    lib_ = [dev_ newLibraryWithSource:@(kMetalShaderSource) options:o error:&e];
    if (!lib_) {
        err = std::string("error compilando los shaders: ") + (e ? e.localizedDescription.UTF8String : "?");
        return false;
    }
    const MTLPixelFormat F16 = MTLPixelFormatRGBA16Float;
    if (!(psDecode_ = Pipeline(@"PSDecode", F16, err)) || !(psDecodeV210_ = Pipeline(@"PSDecodeV210", F16, err)) ||
        !(psDecodeR210_ = Pipeline(@"PSDecodeR210", F16, err)) || !(psLut_ = Pipeline(@"PSLut", F16, err)) ||
        !(psFc_ = Pipeline(@"PSFalseColor", F16, err)) ||
        !(psLayer_ = Pipeline(@"PSLayer", F16, err)) || !(psScaleH_ = Pipeline(@"PSScaleH", F16, err)) ||
        !(psScaleV_ = Pipeline(@"PSScaleV", F16, err)) || !(psEncode_ = Pipeline(@"PSEncode", MTLPixelFormatRGBA8Unorm, err)) ||
        !(psEncodeV210_ = Pipeline(@"PSEncodeV210", MTLPixelFormatRGB10A2Unorm, err)) ||
        !(psPreview_ = Pipeline(@"PSPreview", MTLPixelFormatRGBA8Unorm, err)) ||
        !(psPreviewBGRA_ = Pipeline(@"PSPreview", MTLPixelFormatBGRA8Unorm, err)) || !(psGamut_ = Pipeline(@"PSGamut", F16, err)))
        return false;
    {   // scopes: puntos sumando (aditivo) y la traza encima de la composición (premultiplicado)
        MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib_ newFunctionWithName:@"VSScopePts"];
        d.fragmentFunction = [lib_ newFunctionWithName:@"PSScopePts"];
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
        d.colorAttachments[0].pixelFormat = F16;
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        NSError* pe = nil;
        psScopePts_ = [dev_ newRenderPipelineStateWithDescriptor:d error:&pe];
        MTLRenderPipelineDescriptor* d2 = [MTLRenderPipelineDescriptor new];
        d2.vertexFunction = [lib_ newFunctionWithName:@"VSMain"];
        d2.fragmentFunction = [lib_ newFunctionWithName:@"PSScopeShow"];
        d2.colorAttachments[0].pixelFormat = F16;
        d2.colorAttachments[0].blendingEnabled = YES;
        d2.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        d2.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d2.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
        d2.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        NSError* pe2 = nil;
        psScopeShow_ = [dev_ newRenderPipelineStateWithDescriptor:d2 error:&pe2];
        MTLRenderPipelineDescriptor* d3 = [MTLRenderPipelineDescriptor new];
        d3.vertexFunction = [lib_ newFunctionWithName:@"VSScopePeaks"];
        d3.fragmentFunction = [lib_ newFunctionWithName:@"PSScopePts"];
        d3.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
        d3.colorAttachments[0].pixelFormat = F16;
        d3.colorAttachments[0].blendingEnabled = YES;
        d3.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMax;
        d3.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        d3.colorAttachments[0].sourceRGBBlendFactor = d3.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        d3.colorAttachments[0].sourceAlphaBlendFactor = d3.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        NSError* pe3 = nil;
        psScopePeaks_ = [dev_ newRenderPipelineStateWithDescriptor:d3 error:&pe3];
        if (!pe2 && pe3) pe2 = pe3;
        psPeaksReduce_ = Pipeline(@"PSScopePeaksReduce", F16, err);
        if (!psPeaksReduce_) return false;
        if (!psScopePts_ || !psScopeShow_ || !psScopePeaks_) {
            NSError* x = pe ? pe : pe2;
            err = std::string("error creando los scopes: ") + (x ? x.localizedDescription.UTF8String : "?");
            return false;
        }
        blank_ = MakeTex(1, 1, F16, MTLTextureUsageShaderRead);
    }
    return true;
}

id<MTLTexture> CompositorMetal::MakeTex(int w, int h, MTLPixelFormat f, MTLTextureUsage u) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.usage = u;
    d.storageMode = MTLStorageModePrivate;
    return [dev_ newTextureWithDescriptor:d];
}

void CompositorMetal::Draw(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p, int vw, int vh) {
    [e setRenderPipelineState:p];
    [e setViewport:(MTLViewport){0, 0, (double)vw, (double)vh, 0, 1}];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

static MTLRenderPassDescriptor* Pass(id<MTLTexture> t, bool clear) {
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);  // RGB 0 -> negro legal
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    return p;
}

bool CompositorMetal::SetOutputSize(int w, int h, bool ten, std::string& err) {
    if (w == outW_ && h == outH_ && ten == outTen_ && comp_) return true;
    const MTLTextureUsage rw = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    comp_ = MakeTex(w, h, MTLPixelFormatRGBA16Float, rw);
    // UYVY: un texel RGBA8 cada 2 píxeles. v210: un texel RGB10A2 por palabra de 32 bits.
    const int encW = ten ? V210RowBytes(w) / 4 : w / 2;
    enc_ = MakeTex(encW, h, ten ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatRGBA8Unorm, rw);
    preview_ = MakeTex(w, h, MTLPixelFormatRGBA8Unorm, rw);
    readbackRow_ = (size_t)encW * 4;
    readback_ = [dev_ newBufferWithLength:readbackRow_ * h options:MTLResourceStorageModeShared];
    if (!comp_ || !enc_ || !preview_ || !readback_) {
        err = "no se pudieron crear las texturas de salida";
        comp_ = enc_ = preview_ = nil;
        outW_ = outH_ = 0;
        return false;
    }
    outW_ = w; outH_ = h; outTen_ = ten;
    return true;
}

bool CompositorMetal::EnsureInput(int slot, int w, int h, int fmt, int rowBytes) {
    if (slot >= (int)inputs_.size()) inputs_.resize(slot + 1);
    InputTex& t = inputs_[slot];
    const int words = fmt ? rowBytes / 4 : w / 2;
    if (t.w == w && t.h == h && t.fmt == fmt && t.words == words && t.rowBytes == rowBytes && t.rgb) return true;
    const MTLPixelFormat uf = fmt >= 2 ? MTLPixelFormatR32Uint : fmt == 1 ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatRGBA8Unorm;
    t = InputTex();
    t.upload = [dev_ newBufferWithLength:(size_t)rowBytes * h options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    t.raw = MakeTex(words, h, uf, MTLTextureUsageShaderRead);
    t.rgb = MakeTex(w, h, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    if (!t.upload || !t.raw || !t.rgb) { t = InputTex(); return false; }
    t.w = w; t.h = h; t.fmt = fmt; t.words = words; t.rowBytes = rowBytes;
    return true;
}

bool CompositorMetal::UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt,
                                  bool fullLevels) {
    if (w <= 0 || h <= 0 || (w & 1)) return false;
    if (!EnsureInput(slot, w, h, fmt, rowBytes)) return false;
    InputTex& t = inputs_[slot];
    @autoreleasepool {
        memcpy(t.upload.contents, data, (size_t)rowBytes * h);
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromBuffer:t.upload sourceOffset:0 sourceBytesPerRow:rowBytes sourceBytesPerImage:(NSUInteger)rowBytes * h
               sourceSize:MTLSizeMake(t.words, h, 1) toTexture:t.raw destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
        [b endEncoding];
        DecodeCB c = {{w, h}, interlaced ? 1 : 0, t.words, fullLevels ? 1 : 0, fmt == 3 ? 1 : 0, {0, 0}};
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:Pass(t.rgb, false)];
        [e setFragmentTexture:t.raw atIndex:0];
        [e setFragmentBytes:&c length:sizeof(c) atIndex:0];
        Draw(e, fmt >= 2 ? psDecodeR210_ : fmt == 1 ? psDecodeV210_ : psDecode_, w, h);
        [e endEncoding];
        [cb commit];
        // El búfer de subida se reutiliza en el siguiente fotograma: espera a que la GPU lo haya leído.
        [cb waitUntilCompleted];
    }
    return true;
}

bool CompositorMetal::EnsureMid(int w, int h) {
    if (mid_ && w <= midW_ && h <= midH_) return true;
    midW_ = std::max(w, midW_);
    midH_ = std::max(h, midH_);
    mid_ = MakeTex(midW_, midH_, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    if (!mid_) { midW_ = midH_ = 0; return false; }
    return true;
}

int CompositorMetal::CreateLut(const Lut3D& lut, std::string& err) {
    const int n = lut.size;
    if (n < 2 || lut.rgb.size() != (size_t)n * n * n * 3) { err = "LUT vacío"; return -1; }
    std::vector<float> rgba((size_t)n * n * n * 4);
    for (size_t i = 0, m = (size_t)n * n * n; i < m; ++i) {
        rgba[i * 4 + 0] = lut.rgb[i * 3 + 0];
        rgba[i * 4 + 1] = lut.rgb[i * 3 + 1];
        rgba[i * 4 + 2] = lut.rgb[i * 3 + 2];
        rgba[i * 4 + 3] = 1;
    }
    MTLTextureDescriptor* d = [MTLTextureDescriptor new];
    d.textureType = MTLTextureType3D;
    d.pixelFormat = MTLPixelFormatRGBA32Float;
    d.width = d.height = d.depth = n;
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeManaged;
    if (dev_.hasUnifiedMemory) d.storageMode = MTLStorageModeShared;
    LutTex t;
    t.tex = [dev_ newTextureWithDescriptor:d];
    if (!t.tex) { err = "la GPU no pudo crear el LUT"; return -1; }
    [t.tex replaceRegion:MTLRegionMake3D(0, 0, 0, n, n, n) mipmapLevel:0 slice:0 withBytes:rgba.data()
             bytesPerRow:(NSUInteger)n * 16 bytesPerImage:(NSUInteger)n * n * 16];
    t.size = n;
    for (int k = 0; k < 3; ++k) { t.dmin[k] = lut.domainMin[k]; t.dmax[k] = lut.domainMax[k]; }
    const int id = nextLut_++;
    luts_[id] = t;
    return id;
}

void CompositorMetal::DestroyLut(int id) {
    luts_.erase(id);
    for (auto g = graded_.begin(); g != graded_.end();) {
        if (std::get<1>(g->first) == id) g = graded_.erase(g);
        else ++g;
    }
    for (auto g = gamut_.begin(); g != gamut_.end();) {
        if (std::get<1>(g->first) == id) g = gamut_.erase(g);
        else ++g;
    }
}

int CompositorMetal::CreateFalseColor(const FcBuilt& fc, std::string& err) {
    if (fc.table.size() < 2) { err = "False Color sin tabla"; return -1; }
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                 width:fc.table.size() height:1 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = dev_.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
    FcTex t;
    t.table = [dev_ newTextureWithDescriptor:d];
    if (!t.table) { err = "la GPU no pudo crear el False Color"; return -1; }
    [t.table replaceRegion:MTLRegionMake2D(0, 0, fc.table.size(), 1) mipmapLevel:0 withBytes:fc.table.data()
               bytesPerRow:fc.table.size() * 4];
    t.p = fc.p;
    const int id = nextFc_++;
    fcs_[id] = t;
    return id;
}

void CompositorMetal::DestroyFalseColor(int id) {
    fcs_.erase(id);
    for (auto g = graded_.begin(); g != graded_.end();) {
        if (std::get<2>(g->first) == id) g = graded_.erase(g);
        else ++g;
    }
    for (auto g = gamut_.begin(); g != gamut_.end();) {
        if (std::get<2>(g->first) == id) g = gamut_.erase(g);
        else ++g;
    }
}

id<MTLTexture> CompositorMetal::GradedInput(id<MTLCommandBuffer> cb, int slot, int lut, int fc) {
    if (!HasInput(slot) || (lut < 0 && fc < 0)) return nil;
    auto lt = luts_.find(lut);
    auto ft = fcs_.find(fc);
    if ((lut >= 0 && lt == luts_.end()) || (fc >= 0 && ft == fcs_.end())) return nil;
    const InputTex& in = inputs_[slot];
    id<MTLTexture> src = in.rgb;
    if (lut >= 0 && fc >= 0) {
        src = GradedInput(cb, slot, lut, -1);
        if (!src) return nil;
    }
    Graded& gr = graded_[std::make_tuple(slot, lut, fc)];
    if (gr.w != in.w || gr.h != in.h || !gr.tex) {
        gr.tex = MakeTex(in.w, in.h, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!gr.tex) return nil;
        gr.w = in.w;
        gr.h = in.h;
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:Pass(gr.tex, false)];
    [e setFragmentTexture:src atIndex:0];
    if (fc < 0) {
        LutCB c = {};
        for (int k = 0; k < 3; ++k) { c.dmin[k] = lt->second.dmin[k]; c.dmax[k] = lt->second.dmax[k]; }
        c.size = lt->second.size;
        [e setFragmentTexture:lt->second.tex atIndex:1];
        [e setFragmentBytes:&c length:sizeof(c) atIndex:0];
        Draw(e, psLut_, in.w, in.h);
    } else {
        [e setFragmentTexture:ft->second.table atIndex:1];
        [e setFragmentBytes:&ft->second.p length:sizeof(FcParams) atIndex:0];
        Draw(e, psFc_, in.w, in.h);
    }
    [e endEncoding];
    return gr.tex;
}

static MTLScissorRect Clip(const float* dest, int ow, int oh);

id<MTLTexture> CompositorMetal::LayerSource(id<MTLCommandBuffer> cb, const LayerDraw& l) {
    if (!HasInput(l.slot)) return nil;
    const InputTex& in = inputs_[l.slot];
    id<MTLTexture> src = (l.lut >= 0 || l.fc >= 0) ? GradedInput(cb, l.slot, l.lut, l.fc) : nil;
    if (!l.gamut) return src;
    if (!src) src = in.rgb;
    Graded& gr = gamut_[std::make_tuple(l.slot, l.lut, l.fc)];
    if (gr.w != in.w || gr.h != in.h || !gr.tex) {
        gr.tex = MakeTex(in.w, in.h, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!gr.tex) return src;
        gr.w = in.w;
        gr.h = in.h;
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:Pass(gr.tex, false)];
    [e setFragmentTexture:src atIndex:0];
    Draw(e, psGamut_, in.w, in.h);
    [e endEncoding];
    return gr.tex;
}

// Scope k del fotograma: acumula la traza de 'src' y la dibuja (con su retícula y fondo) en el rectángulo de la capa.
void CompositorMetal::DrawScope(id<MTLCommandBuffer> cb, const LayerDraw& l, id<MTLTexture> src, int srcW, int srcH,
                                id<MTLTexture> target, int W, int H, int k, bool& cleared) {
    const ScopeDraw& sd = l.scope;
    if (sd.gridW <= 0 || sd.gridH <= 0 || sd.accW <= 0 || sd.accH <= 0) return;
    if ((int)accums_.size() <= k) accums_.resize(k + 1);
    __strong id<MTLTexture>& a = accums_[k];
    if (!a || (int)a.width != sd.accW || (int)a.height != sd.accH) {
        a = MakeTex(sd.accW, sd.accH, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!a) return;
    }
    ScopeCB c = {};
    memcpy(c.plot, sd.plot, sizeof(c.plot));
    memcpy(c.crop, l.crop, sizeof(c.crop));
    c.src[0] = (float)srcW; c.src[1] = (float)srcH; c.src[2] = (float)sd.gridW; c.src[3] = (float)sd.gridH;
    c.acc[0] = (float)sd.accW; c.acc[1] = (float)sd.accH; c.acc[2] = sd.gain; c.acc[3] = sd.bg;
    c.cfg[0] = sd.type; c.cfg[1] = sd.mode; c.cfg[2] = sd.chans; c.cfg[3] = sd.sampleRot;
    id<MTLTexture> over = sd.overlay >= 0 && HasInput(sd.overlay) ? inputs_[sd.overlay].rgb : nil;
    c.opt[0] = sd.zoom; c.opt[1] = l.dest[0]; c.opt[2] = l.dest[1]; c.opt[3] = over ? 1.0f : 0.0f;
    for (int q = 0; q < 3; ++q) { c.m0[q] = sd.xyz[q]; c.m1[q] = sd.xyz[3 + q]; c.m2[q] = sd.xyz[6 + q]; }
    c.m0[3] = (float)sd.cieCheck;
    c.ex[0] = sd.bright; c.ex[1] = sd.gridAlpha; c.ex[2] = (float)sd.rot;
    c.loc[0] = (float)sd.localW; c.loc[1] = (float)sd.localH; c.loc[2] = l.dest[2]; c.loc[3] = l.dest[3];
    c.pk[0] = sd.peaks && sd.type == 0 ? 1.0f : 0.0f; c.pk[1] = (float)sd.scale; c.pk[2] = (float)sd.fontScale; c.pk[3] = (float)sd.zone;

    // 1) acumulación
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = a;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:psScopePts_];
    [e setViewport:(MTLViewport){0, 0, (double)sd.accW, (double)sd.accH, 0, 1}];
    [e setVertexTexture:src atIndex:0];
    [e setVertexBytes:&c length:sizeof(c) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:(NSUInteger)sd.gridW * sd.gridH * std::max(1, sd.chans)];
    [e endEncoding];
    // picos del Waveform: máximo (x = 0) y 1 - mínimo (x = 1) de cada canal
    id<MTLTexture> peak = nil;
    if (sd.peaks && sd.type == 0) {
        if ((int)peaks_.size() <= k) { peaks_.resize(k + 1); peaksWide_.resize(k + 1); }
        if (!peaks_[k]) peaks_[k] = MakeTex(2, 1, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (!peaksWide_[k]) peaksWide_[k] = MakeTex(128, 64, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        if (peaks_[k] && peaksWide_[k]) {
            MTLRenderPassDescriptor* pp = [MTLRenderPassDescriptor renderPassDescriptor];
            pp.colorAttachments[0].texture = peaksWide_[k];
            pp.colorAttachments[0].loadAction = MTLLoadActionClear;
            pp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            pp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> ep = [cb renderCommandEncoderWithDescriptor:pp];
            [ep setRenderPipelineState:psScopePeaks_];
            [ep setViewport:(MTLViewport){0, 0, 128, 64, 0, 1}];
            [ep setVertexTexture:src atIndex:0];
            [ep setVertexBytes:&c length:sizeof(c) atIndex:0];
            [ep drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:(NSUInteger)sd.gridW * sd.gridH * 2];
            [ep endEncoding];
            id<MTLRenderCommandEncoder> er = [cb renderCommandEncoderWithDescriptor:Pass(peaks_[k], false)];  // a 2 x 1
            [er setFragmentTexture:peaksWide_[k] atIndex:0];
            Draw(er, psPeaksReduce_, 2, 1);
            [er endEncoding];
            peak = peaks_[k];
        }
    }

    // 2) la traza con su retícula, en el rectángulo de la subcapa
    const MTLScissorRect r = Clip(l.dest, W, H);
    if (r.width == 0 || r.height == 0) return;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:Pass(target, !cleared)];
    cleared = true;
    [e2 setFragmentTexture:a atIndex:0];
    [e2 setFragmentTexture:over ? over : blank_ atIndex:1];
    [e2 setFragmentTexture:peak ? peak : blank_ atIndex:2];
    [e2 setFragmentBytes:&c length:sizeof(c) atIndex:0];
    [e2 setScissorRect:r];
    Draw(e2, psScopeShow_, W, H);
    [e2 endEncoding];
}

static MTLScissorRect Clip(const float* dest, int ow, int oh) {
    int x0 = std::clamp((int)dest[0], 0, ow), y0 = std::clamp((int)dest[1], 0, oh);
    int x1 = std::clamp((int)(dest[0] + dest[2]), 0, ow), y1 = std::clamp((int)(dest[1] + dest[3]), 0, oh);
    return MTLScissorRect{(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)std::max(0, x1 - x0), (NSUInteger)std::max(0, y1 - y0)};
}

void CompositorMetal::ComposeLayers(id<MTLCommandBuffer> cb, const std::vector<LayerDraw>& layers, id<MTLTexture> target, int W, int H) {
    // 0) LUTs y falso color: cada combinación entrada + LUT (o escala) que se usa, una vez
    auto keyOf = [](const LayerDraw& l) { return std::make_tuple(l.slot, l.lut, l.fc, l.gamut ? 1 : 0); };
    auto isGraded = [](const LayerDraw& l) { return l.lut >= 0 || l.fc >= 0 || l.gamut; };
    std::map<std::tuple<int, int, int, int>, id<MTLTexture>> graded;
    for (const LayerDraw& l : layers)
        if (isGraded(l) && HasInput(l.slot) && !graded.count(keyOf(l))) graded[keyOf(l)] = LayerSource(cb, l);

    // 1) composición: el fondo a negro y cada capa encima, recortada a su rectángulo
    bool cleared = false;
    auto compPass = [&]() {
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:Pass(target, !cleared)];
        cleared = true;
        return e;
    };
    int scopeK = 0;
    for (const LayerDraw& l : layers) {
        if (!HasInput(l.slot)) continue;
        const InputTex& t = inputs_[l.slot];
        id<MTLTexture> src = t.rgb;
        if (isGraded(l)) {
            auto gs = graded.find(keyOf(l));
            if (gs != graded.end() && gs->second) src = gs->second;
        }
        if (l.scope.type >= 0) {
            DrawScope(cb, l, src, t.w, t.h, target, W, H, scopeK++, cleared);
            continue;
        }
        const MTLScissorRect r = Clip(l.dest, W, H);
        if (r.width == 0 || r.height == 0) continue;
        const bool swap = l.rotation == 90 || l.rotation == 270;
        const int destS = (int)(swap ? l.dest[3] : l.dest[2]), destT = (int)(swap ? l.dest[2] : l.dest[3]);
        const int lim0x = (int)std::floor(l.crop[0] * t.w), lim0y = (int)std::floor(l.crop[1] * t.h);
        const int lim1x = (int)std::ceil((l.crop[0] + l.crop[2]) * t.w) - 1, lim1y = (int)std::ceil((l.crop[1] + l.crop[3]) * t.h) - 1;
        const int rows = lim1y - lim0y + 1;

        if (l.scaler != 1 && destS > 0 && destT > 0 && rows > 0 && EnsureMid(destS, rows)) {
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
            // pasada s: fuente -> intermedia
            id<MTLRenderCommandEncoder> eh = [cb renderCommandEncoderWithDescriptor:Pass(mid_, false)];
            [eh setFragmentTexture:src atIndex:0];
            [eh setFragmentBytes:&sc length:sizeof(sc) atIndex:0];
            Draw(eh, psScaleH_, destS, rows);
            [eh endEncoding];
            // pasada t: intermedia -> salida, en el rectángulo de la capa
            id<MTLRenderCommandEncoder> ev = compPass();
            [ev setFragmentTexture:mid_ atIndex:0];
            [ev setFragmentBytes:&sc length:sizeof(sc) atIndex:0];
            [ev setScissorRect:r];
            Draw(ev, psScaleV_, W, H);
            [ev endEncoding];
            continue;
        }
        // Píxel exacto (o caso límite): una pasada, sin interpolar.
        LayerCB c = {};
        memcpy(c.dest, l.dest, sizeof(c.dest));
        memcpy(c.crop, l.crop, sizeof(c.crop));
        c.size[0] = (float)t.w; c.size[1] = (float)t.h;
        c.kscale[0] = l.kscale[0]; c.kscale[1] = l.kscale[1];
        c.rotation = l.rotation;
        c.scaler = l.scaler;
        c.antiRing = l.antiRing;
        c.sharpen = l.scaler == 1 ? 0.0f : l.sharpen;
        id<MTLRenderCommandEncoder> e = compPass();
        [e setFragmentTexture:src atIndex:0];
        [e setFragmentBytes:&c length:sizeof(c) atIndex:0];
        [e setScissorRect:r];
        Draw(e, psLayer_, W, H);
        [e endEncoding];
    }
    if (!cleared) [compPass() endEncoding];  // sin capas: negro

}

bool CompositorMetal::RenderView(const std::vector<LayerDraw>& layers, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    @autoreleasepool {
        if (w != viewW_ || h != viewH_ || !viewComp_) {
            viewComp_ = MakeTex(w, h, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            viewOut_ = MakeTex(w, h, MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            if (!viewComp_ || !viewOut_) { viewW_ = viewH_ = 0; return false; }
            viewW_ = w;
            viewH_ = h;
        }
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        ComposeLayers(cb, layers, viewComp_, w, h);
        EncodeCB ec = {{w, h}, 0, 0};
        id<MTLRenderCommandEncoder> ep = [cb renderCommandEncoderWithDescriptor:Pass(viewOut_, false)];
        [ep setFragmentTexture:viewComp_ atIndex:0];
        [ep setFragmentBytes:&ec length:sizeof(ec) atIndex:0];
        Draw(ep, psPreviewBGRA_, w, h);
        [ep endEncoding];
        [cb commit];
    }
    return true;
}

bool CompositorMetal::Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes) {
    if (!comp_) return false;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];

        ComposeLayers(cb, layers, comp_, outW_, outH_);

        // 2) RGB -> UYVY / v210
        EncodeCB ec = {{outW_, outH_}, opt.sharpen, 0};
        id<MTLRenderCommandEncoder> ee = [cb renderCommandEncoderWithDescriptor:Pass(enc_, false)];
        [ee setFragmentTexture:comp_ atIndex:0];
        [ee setFragmentBytes:&ec length:sizeof(ec) atIndex:0];
        Draw(ee, outTen_ ? psEncodeV210_ : psEncode_, (int)enc_.width, outH_);
        [ee endEncoding];

        // 3) vista previa para la interfaz
        id<MTLRenderCommandEncoder> ep = [cb renderCommandEncoderWithDescriptor:Pass(preview_, false)];
        [ep setFragmentTexture:comp_ atIndex:0];
        [ep setFragmentBytes:&ec length:sizeof(ec) atIndex:0];
        Draw(ep, psPreview_, outW_, outH_);
        [ep endEncoding];

        if (!dst) {
            [cb commit];
            return true;
        }
        // 4) lectura a memoria de la tarjeta
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:enc_ sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(enc_.width, outH_, 1) toBuffer:readback_ destinationOffset:0
       destinationBytesPerRow:readbackRow_ destinationBytesPerImage:readbackRow_ * outH_];
        [b endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        if (cb.GPUEndTime > cb.GPUStartTime) gpuTotalMs_ = (float)((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
        const size_t lineBytes = outTen_ ? (size_t)V210RowBytes(outW_) : (size_t)outW_ * 2;
        const uint8_t* src = (const uint8_t*)readback_.contents;
        for (int y = 0; y < outH_; ++y)
            memcpy(dst + (size_t)y * dstRowBytes, src + (size_t)y * readbackRow_, std::min(lineBytes, (size_t)dstRowBytes));
    }
    return true;
}

}  // namespace

std::unique_ptr<Compositor> CreateCompositor() { return std::make_unique<CompositorMetal>(); }

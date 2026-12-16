// Compositor en GPU con Direct3D 11 (Windows).
#pragma once
#include "Compositor.h"
#include <d3d11.h>
#include <map>
#include <tuple>
#include <utility>

class CompositorD3D11 final : public Compositor {
public:
    ~CompositorD3D11() override;
    bool Init(std::string& err) override;
    const char* ApiName() const override { return "Direct3D 11"; }
    // ten = salida en 10 bits (v210); si no, UYVY 8 bits.
    bool SetOutputSize(int w, int h, bool ten, std::string& err) override;
    bool OutputTenBit() const override { return outTen_; }

    bool UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt,
                     bool fullLevels) override;
    bool HasInput(int slot) const override;

    int CreateLut(const Lut3D& lut, std::string& err) override;
    void DestroyLut(int id) override;
    int CreateFalseColor(const FcBuilt& fc, std::string& err) override;
    void DestroyFalseColor(int id) override;
    void InputSize(int slot, int& w, int& h) const override;

    bool Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes) override;
    bool RenderView(const std::vector<LayerDraw>& layers, int w, int h) override;
    void* ViewNativeTexture() override { return viewOut_; }
    int OutputWidth() const override { return outW_; }
    int OutputHeight() const override { return outH_; }

    void* AcquireOutputTexture() override { return Acquire(previewSRV_); }
    void* AcquireInputTexture(int slot) override { return Acquire(HasInput(slot) ? inputs_[slot].rgbSRV : nullptr); }
    void ReleaseTexture(void* tex) override { if (tex) ((ID3D11ShaderResourceView*)tex)->Release(); }
    void* NativeDevice() const override { return dev_; }
    void* NativeQueue() const override { return ctx_; }

private:
    static void* Acquire(ID3D11ShaderResourceView* v) { if (v) v->AddRef(); return v; }
    struct InputTex {
        int w = 0, h = 0, words = 0;
        int fmt = 0;
        ID3D11Texture2D* upload = nullptr;          // UYVY (RGBA8, w/2 x h), dinámica
        ID3D11ShaderResourceView* uploadSRV = nullptr;
        ID3D11Texture2D* rgb = nullptr;             // RGBA16F, w x h
        ID3D11RenderTargetView* rgbRTV = nullptr;
        ID3D11ShaderResourceView* rgbSRV = nullptr;
        void Release();
    };
    bool EnsureInput(int slot, int w, int h, int fmt, int rowBytes);
    void ResetState();
    template <class T> void UpdateCB(ID3D11Buffer* cb, const T& data);
    void ReleaseOutput();

    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* psDecode_ = nullptr;
    ID3D11PixelShader* psLayer_ = nullptr;
    ID3D11PixelShader* psEncode_ = nullptr;
    ID3D11PixelShader* psPreview_ = nullptr;
    ID3D11PixelShader* psDecodeV210_ = nullptr;
    ID3D11PixelShader* psDecodeR210_ = nullptr;
    ID3D11PixelShader* psEncodeV210_ = nullptr;
    bool outTen_ = false;
    ID3D11Buffer* cbDecode_ = nullptr;
    ID3D11Buffer* cbLayer_ = nullptr;
    ID3D11Buffer* cbEncode_ = nullptr;
    ID3D11RasterizerState* rsScissor_ = nullptr;
    ID3D11RasterizerState* rsNoScissor_ = nullptr;

    std::vector<InputTex> inputs_;

    // LUTs: textura 3D (RGBA 32 bits por canal) y, por cada entrada que la usa, la imagen de la
    // entrada ya con el LUT aplicado (se calcula una vez por fotograma aunque la usen varias capas).
    struct LutTex {
        ID3D11Texture3D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        int size = 0;
        float dmin[3] = {0, 0, 0}, dmax[3] = {1, 1, 1};
    };
    struct Graded {
        int w = 0, h = 0;
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        void Release();
    };
    std::map<int, LutTex> luts_;
    int nextLut_ = 0;
    // (entrada, LUT, falso color) -> imagen con el LUT y/o el falso color (-1 = sin él). Con los dos, el falso
    // color mide la imagen ya con el LUT.
    std::map<std::tuple<int, int, int>, Graded> graded_;
    ID3D11PixelShader* psLut_ = nullptr;
    // Escalado en dos pasadas: textura intermedia (ancho de destino x filas del recorte), se reutiliza.
    ID3D11PixelShader* psScaleH_ = nullptr;
    ID3D11PixelShader* psScaleV_ = nullptr;
    ID3D11Buffer* cbScale_ = nullptr;
    ID3D11Texture2D* mid_ = nullptr;
    ID3D11RenderTargetView* midRTV_ = nullptr;
    ID3D11ShaderResourceView* midSRV_ = nullptr;
    int midW_ = 0, midH_ = 0;
    bool EnsureMid(int w, int h);
    ID3D11Buffer* cbLut_ = nullptr;
    // Falso color: tabla de la curva (1 línea, float 32) y constantes; la imagen va a graded_.
    struct FcTex {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        std::vector<float> params;  // FcParams
    };
    std::map<int, FcTex> fcs_;
    int nextFc_ = 0;
    ID3D11PixelShader* psFc_ = nullptr;
    ID3D11Buffer* cbFc_ = nullptr;
    ID3D11ShaderResourceView* GradedInput(int slot, int lut, int fc);
    // La imagen de la capa: la entrada, con LUT y/o falso color, y con el aviso de gamut si se pide (nullptr = la entrada)
    ID3D11ShaderResourceView* LayerSource(const LayerDraw& l);
    std::map<std::tuple<int, int, int>, Graded> gamut_;  // (entrada, LUT, falso color) -> con el aviso de gamut
    ID3D11PixelShader* psGamut_ = nullptr;
    void ComposeLayers(const std::vector<LayerDraw>& layers, ID3D11RenderTargetView* rtv, int W, int H);
    // Scopes: acumulación (una textura por scope del fotograma) y su dibujo encima de la composición
    struct Accum {
        int w = 0, h = 0;
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        void Release();
    };
    std::vector<Accum> accums_;
    ID3D11VertexShader* vsScope_ = nullptr;
    ID3D11PixelShader* psScopePts_ = nullptr;
    ID3D11PixelShader* psScopeShow_ = nullptr;
    ID3D11Buffer* cbScope_ = nullptr;
    ID3D11BlendState* blendAdd_ = nullptr;
    ID3D11BlendState* blendPremul_ = nullptr;
    // Picos del Waveform: textura de 2 x 1 por scope (máximos y 1 - mínimos), con mezcla MAX
    std::vector<Accum> peaks_;      // picos del Waveform, 2 x 1 por scope
    std::vector<Accum> peaksWide_;  // los mismos repartidos en 128 x 64 (ver VSScopePeaks)
    ID3D11PixelShader* psPeaksReduce_ = nullptr;
    ID3D11VertexShader* vsPeaks_ = nullptr;
    ID3D11BlendState* blendMax_ = nullptr;
    // Medida del tiempo de GPU por pasos (consultas de marca de tiempo, leídas unos cuadros después, sin esperar)
    static constexpr int kTimeSets = 4, kTimeScopes = 48;
    struct TimeSet {
        ID3D11Query* disjoint = nullptr;
        ID3D11Query* ts[2 + 4 * kTimeScopes] = {};
        int scopes = 0;
        bool pending = false;
    };
    TimeSet timeSets_[kTimeSets];
    TimeSet* timing_ = nullptr;  // el que se está midiendo en este Render
    int timeNext_ = 0;
    float gpuMs_[4] = {-1, -1, -1, -1};
    void Stamp(int i) { if (timing_ && timing_->ts[i]) ctx_->End(timing_->ts[i]); }
    void CollectTimes();
public:
    void GpuTimes(float ms[4]) const override { for (int i = 0; i < 4; ++i) ms[i] = gpuMs_[i]; }
private:
    void DrawScope(const LayerDraw& l, ID3D11ShaderResourceView* src, int srcW, int srcH, ID3D11RenderTargetView* rtv, int W, int H,
                   int k);
    // Vista aparte (ventana externa): composición y su imagen RGBA 8 bits al tamaño de la ventana.
    ID3D11Texture2D* viewComp_ = nullptr;
    ID3D11RenderTargetView* viewCompRTV_ = nullptr;
    ID3D11ShaderResourceView* viewCompSRV_ = nullptr;
    ID3D11Texture2D* viewOut_ = nullptr;
    ID3D11RenderTargetView* viewOutRTV_ = nullptr;
    int viewW_ = 0, viewH_ = 0;

    int outW_ = 0, outH_ = 0;
    ID3D11Texture2D* comp_ = nullptr;               // RGBA16F
    ID3D11RenderTargetView* compRTV_ = nullptr;
    ID3D11ShaderResourceView* compSRV_ = nullptr;
    ID3D11Texture2D* enc_ = nullptr;                // RGBA8 (UYVY) outW/2 x outH
    ID3D11RenderTargetView* encRTV_ = nullptr;
    ID3D11Texture2D* staging_ = nullptr;
    ID3D11Texture2D* preview_ = nullptr;             // RGBA8 para la interfaz
    ID3D11RenderTargetView* previewRTV_ = nullptr;
    ID3D11ShaderResourceView* previewSRV_ = nullptr;
};

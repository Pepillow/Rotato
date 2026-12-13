// Compositor en GPU (Direct3D 11). En macOS se sustituye por una versión Metal
// con la misma interfaz.
#pragma once
#include <d3d11.h>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct Lut3D;

struct LayerDraw {
    int slot;          // índice de textura de entrada
    float dest[4];
    float crop[4];
    float kscale[2];
    int rotation;
    int scaler = 0;        // 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4
    float antiRing = 0.8f; // 0..1
    float sharpen = 0;     // nitidez de la capa (compensación del escalado), 0..1
    int lut = -1;          // LUT 3D (de CreateLut), -1 = ninguno
};

struct RenderOptions {
    float sharpen = 0;   // realce global de la salida (sin uso: la nitidez va por capa)
};

class Compositor {
public:
    ~Compositor();
    bool Init(std::string& err);
    // ten = salida en 10 bits (v210); si no, UYVY 8 bits.
    bool SetOutputSize(int w, int h, bool ten, std::string& err);
    bool OutputTenBit() const { return outTen_; }
    static int V210RowBytes(int w) { return ((w + 47) / 48) * 128; }

    // Sube un fotograma de la entrada 'slot' y lo convierte a RGB en GPU.
    // fmt: 0 = UYVY 8 bits, 1 = v210 (YUV 4:2:2 10 bits), 2 = r210 (RGB 4:4:4 10 bits), 3 = DPX (RGB 10 bits, AJA).
    bool UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt = 0,
                     bool fullLevels = false);
    bool HasInput(int slot) const;

    // LUT 3D en la GPU. Devuelve un identificador (>= 0) para LayerDraw::lut, o -1 si falla.
    int CreateLut(const Lut3D& lut, std::string& err);
    void DestroyLut(int id);
    void InputSize(int slot, int& w, int& h) const;

    // Compone las capas y deja el resultado en UYVY en dst (rowBytes de la tarjeta).
    // Con dst == nullptr solo compone (para la vista previa sin salida).
    bool Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes);

    ID3D11Device* Device() const { return dev_; }
    ID3D11DeviceContext* Context() const { return ctx_; }
    ID3D11ShaderResourceView* OutputSRV() const { return previewSRV_; }  // como sale
    ID3D11ShaderResourceView* InputSRV(int slot) const { return HasInput(slot) ? inputs_[slot].rgbSRV : nullptr; }
    int OutputWidth() const { return outW_; }
    int OutputHeight() const { return outH_; }

private:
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
    std::map<std::pair<int, int>, Graded> graded_;  // (entrada, LUT) -> imagen con el LUT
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
    ID3D11ShaderResourceView* GradedInput(int slot, int lut);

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

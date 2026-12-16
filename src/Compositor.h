// Compositor en GPU: compone las capas y deja la salida lista para la tarjeta (UYVY o v210).
// Interfaz común; cada plataforma tiene su implementación: Direct3D 11 en Windows
// (CompositorD3D11.cpp) y Metal en macOS (CompositorMetal.mm). Las dos ejecutan los mismos
// algoritmos (Shaders.h y ShadersMetal.h) y las autopruebas comprueban que dan lo mismo.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct Lut3D;
struct FcBuilt;

// Scope: la traza se acumula en la GPU (un punto por píxel muestreado, sumando) y se dibuja con su retícula.
struct ScopeDraw {
    int type = -1;          // ScopeType (Config.h); -1 = la capa es una imagen
    int mode = 0;
    int chans = 1;          // puntos por píxel (canales)
    int gridW = 0, gridH = 0;  // píxeles muestreados de la imagen (dentro del recorte de su capa)
    int accW = 0, accH = 0;    // textura de acumulación
    float zoom = 1;
    float gain = 1;         // brillo = 1 - exp(-cuenta * gain)
    float bg = 0.7f;        // opacidad del fondo
    float plot[4] = {0, 0, 0, 0};  // rectángulo del gráfico, en píxeles del scope sin girar
    int overlay = -1;       // ranura con la retícula (del tamaño de 'dest'), -1 = sin ella
    float xyz[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // CIE: RGB lineal -> XYZ
    float bright = 1;       // brillo de la traza (intensidad)
    float gridAlpha = 1;    // opacidad de la retícula
    int sampleRot = 0;      // giro con el que se mide la imagen (el de su capa si el scope no gira con ella)
    int rot = 0;            // giro del scope en la salida (0/90/180/270, horario)
    int localW = 0, localH = 0;  // tamaño del scope sin girar ('plot' y la retícula van en estas coordenadas)
    bool peaks = false;     // Waveform: marcas de máximo y mínimo de cada canal con su número
    int scale = 0;          // escala de los números de las marcas (ScopeConfig::scale)
    int fontScale = 1;      // tamaño de la letra de las marcas
    int zone = 0;           // solo los píxeles de una zona de luminancia: 1 bajas, 2 medias, 3 altas (0 = todos)
    int cieCheck = 0;       // CIE: en magenta lo que cae fuera de 1 Rec 709, 2 P3, 3 Rec 2020 (0 = nada)
};

struct LayerDraw {
    int slot;          // índice de textura de entrada
    float dest[4];
    float crop[4];
    float kscale[2];
    int rotation;
    int scaler = 0;        // 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4
    float antiRing = 0.8f; // 0..1
    float sharpen = 0;     // nitidez de la capa (compensación del escalado), 0..1,5
    int lut = -1;          // LUT 3D (de CreateLut), -1 = ninguno
    int fc = -1;           // falso color (de CreateFalseColor), -1 = ninguno; con LUT, mide la imagen ya con el LUT
    // Scope: mide la entrada 'slot' (con el LUT si 'lut' >= 0) en el recorte 'crop' y con el giro 'rotation' de su
    // capa, y se dibuja en 'dest'.
    ScopeDraw scope;
    bool gamut = false;    // rayas sobre lo que se sale de 0-100 % (después del LUT o del falso color)
};

struct RenderOptions {
    float sharpen = 0;   // realce global de la salida (sin uso: la nitidez va por capa)
};

class Compositor {
public:
    virtual ~Compositor() = default;
    virtual bool Init(std::string& err) = 0;
    virtual const char* ApiName() const = 0;  // "Direct3D 11", "Metal"
    // ten = salida en 10 bits (v210); si no, UYVY 8 bits.
    virtual bool SetOutputSize(int w, int h, bool ten, std::string& err) = 0;
    virtual bool OutputTenBit() const = 0;
    static int V210RowBytes(int w) { return ((w + 47) / 48) * 128; }

    // Sube un fotograma de la entrada 'slot' y lo convierte a RGB en GPU.
    // fmt: 0 = UYVY 8 bits, 1 = v210 (YUV 4:2:2 10 bits), 2 = r210 (RGB 4:4:4 10 bits), 3 = DPX (RGB 10 bits, AJA).
    virtual bool UploadInput(int slot, const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt = 0,
                             bool fullLevels = false) = 0;
    virtual bool HasInput(int slot) const = 0;
    virtual void InputSize(int slot, int& w, int& h) const = 0;

    // LUT 3D en la GPU. Devuelve un identificador (>= 0) para LayerDraw::lut, o -1 si falla.
    virtual int CreateLut(const Lut3D& lut, std::string& err) = 0;
    virtual void DestroyLut(int id) = 0;
    // Falso color ya preparado para una entrada (FalseColor.h). Devuelve un id para LayerDraw::fc.
    virtual int CreateFalseColor(const FcBuilt& fc, std::string& err) = 0;
    virtual void DestroyFalseColor(int id) = 0;

    // Compone las capas y deja el resultado en dst (rowBytes de la tarjeta).
    // Con dst == nullptr solo compone (para la vista previa sin salida).
    virtual bool Render(const std::vector<LayerDraw>& layers, const RenderOptions& opt, uint8_t* dst, int dstRowBytes) = 0;
    // Tiempo de GPU del último cuadro de salida medido, en ms: [0] total, [1] acumulación de los scopes, [2] picos del
    // Waveform, [3] dibujo de los scopes. -1 = no se sabe (Metal solo da el total).
    virtual void GpuTimes(float ms[4]) const { ms[0] = ms[1] = ms[2] = ms[3] = -1; }
    // Vista aparte (la ventana externa): compone otro layout a w x h sin tocar la salida. La imagen queda en
    // ViewNativeTexture (ID3D11Texture2D* RGBA8 / id<MTLTexture> BGRA8), lista para copiarla a la ventana.
    virtual bool RenderView(const std::vector<LayerDraw>& layers, int w, int h) = 0;
    virtual void* ViewNativeTexture() = 0;
    virtual int OutputWidth() const = 0;
    virtual int OutputHeight() const = 0;

    // Texturas para la interfaz (ImTextureID de la plataforma), con una referencia propia: hay que
    // devolverla con ReleaseTexture cuando la interfaz termine el fotograma (el hilo de render puede
    // rehacerlas mientras tanto).
    virtual void* AcquireOutputTexture() = 0;          // la salida, tal como sale
    virtual void* AcquireInputTexture(int slot) = 0;   // una entrada, ya en RGB
    virtual void ReleaseTexture(void* tex) = 0;

    // Objetos nativos para la ventana de la plataforma (ID3D11Device/Context, MTLDevice/MTLCommandQueue).
    virtual void* NativeDevice() const = 0;
    virtual void* NativeQueue() const = 0;
};

std::unique_ptr<Compositor> CreateCompositor();

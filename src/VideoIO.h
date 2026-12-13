// Rotato: entradas y salidas de vídeo, independientes del fabricante.
// Cada fabricante (Blackmagic DeckLink, AJA) aporta "conectores": un conector es una
// toma física (SDI 1, HDMI In...) que puede capturar, sacar señal o ambas cosas.
// El resto del programa solo conoce estas interfaces.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Formatos de salida que se ofrecen, por nombre ("1080p25"...). Cada fabricante los traduce.
const std::vector<std::string>& StandardModeKeys();
// "2160p25" -> "1080p25" (para salidas que no llegan a 4K). Igual si no hay equivalente.
std::string HdEquivalentKey(const std::string& key);

struct VideoMode {
    std::string key;     // "1080p25"
    std::string name;    // nombre para mostrar
    int w = 0, h = 0;
    double fps = 0;
    bool interlaced = false;
};

// Información de un conector, consultable sin ocuparlo.
struct DeviceInfo {
    std::string vendor;          // "Blackmagic" o "AJA"
    std::string name;            // p. ej. "DeckLink Duo (2)" o "Kona 4 · SDI 2"
    std::string model;           // p. ej. "DeckLink Duo 2"
    bool hasInput = false, hasOutput = false;
    bool active = true;          // false si el perfil actual deja este conector inactivo
    std::string duplex;          // "half duplex" si entrada y salida comparten la toma
    std::string profile;         // perfil de la tarjeta, si aplica
    bool busyCapture = false;    // alguien (nosotros u otro programa) está capturando
    bool busyPlayback = false;   // alguien está sacando señal
    bool signalKnown = false;    // si la tarjeta informa de la señal sin capturar
    bool signalLocked = false;
    std::string detectedMode;    // formato detectado, si la tarjeta lo informa
    bool statusOk = false;       // la tarjeta responde a consultas de estado
};

struct CaptureStatus {
    bool signal = false;
    std::string modeName = "-";
    std::string modeKey;      // "1080p25"... (vacío si no es uno de StandardModeKeys)
    double fps = 0;
    bool interlaced = false;
    std::string timecode = "--:--:--:--";
    uint64_t frames = 0;      // fotogramas con señal
    uint64_t callbacks = 0;   // fotogramas recibidos en total (con o sin señal)
    std::string note;         // aviso sobre la señal
    std::string sampling;     // "YUV 4:2:2" o "RGB 4:4:4", si se sabe
    int signalBits = 0;       // profundidad que declara la señal (8/10/12), 0 = no informada
    int contentBits = 0;      // profundidad real del contenido medida en la imagen (8 o 10), 0 = sin medir
    bool looksFull = false;   // valores fuera de 64-940: probablemente llega en Full (ver Levels.h)
    bool looksLegal = false;  // nada fuera de 64-940 y recorte justo en 940 o 64: probablemente Vídeo
    double repeatsPerSec = 0; // fotogramas que llegan repetidos por segundo (la fuente no da abasto)
    double repeatFraction = 0;// fracción de fotogramas repetidos (1 = imagen fija)
};

// Formatos de fotograma que entregan las capturas:
// 0 = UYVY 8 bits, 1 = v210 (YUV 4:2:2 10 bits), 2 = r210 (RGB 10 bits, big-endian, XX R G B),
// 3 = DPX 10 bits (RGB, big-endian, R G B XX).
using FrameFn = std::function<void(const uint8_t* data, int w, int h, int rowBytes, bool interlaced, int fmt)>;

class ICapture {
public:
    virtual ~ICapture() = default;
    virtual bool Start(std::string& err) = 0;
    virtual void Stop() = 0;
    virtual CaptureStatus GetStatus() = 0;
    // Llama a f si hay un fotograma más nuevo que 'lastSeq'. Devuelve el número de secuencia actual.
    virtual uint64_t WithLatestFrame(uint64_t lastSeq, const FrameFn& f) = 0;
    virtual bool TenBit() const = 0;
    // Recuento de referencias (el hilo de salida la usa mientras la interfaz puede cerrarla).
    virtual void Retain() = 0;
    virtual void Drop() = 0;
};

class IPlayout {
public:
    using RenderFn = std::function<void(uint8_t* dst, int rowBytes)>;
    virtual ~IPlayout() = default;
    virtual bool Start(const std::string& modeKey, int preroll, bool tenBit, RenderFn render, std::string& err) = 0;
    virtual void Stop() = 0;
    virtual int Width() const = 0;
    virtual int Height() const = 0;
    virtual std::string ModeName() const = 0;
    virtual uint64_t Late() const = 0;
    virtual uint64_t Dropped() const = 0;
    virtual double LastRenderMs() const = 0;
    virtual void Retain() = 0;
    virtual void Drop() = 0;
};

class IConnector {
public:
    virtual ~IConnector() = default;
    // Identificador estable entre sesiones (para la configuración): "bmd:DeckLink Duo (2)", "aja:<serie>:SDI 2"...
    virtual std::string Id() const = 0;
    virtual DeviceInfo Query() = 0;
    virtual ICapture* CreateCapture(int slot, const std::string& label, bool tenBit) = 0;  // nullptr si no puede
    virtual IPlayout* CreatePlayout() = 0;                                                  // nullptr si no puede
    // ¿Puede sacar este formato? Rellena sus datos.
    virtual bool OutputMode(const std::string& key, VideoMode& out) = 0;
    // Si OutputMode dice que no, el motivo para el usuario (vacío si no hay nada útil que decir).
    virtual std::string OutputModeWhyNot(const std::string&) { return ""; }
};

using ConnectorList = std::vector<std::unique_ptr<IConnector>>;

// Añaden los conectores de cada fabricante y devuelven la versión del driver ("" si no hay).
std::string EnumerateDeckLink(ConnectorList& out);
std::string EnumerateAja(ConnectorList& out);
// Para los canales AJA que dejó en marcha una copia de Rotato que ya no existe (matada o caída):
// salida a negro y canales libres. Devuelve cuántos ha parado.
int CleanStaleAja();
bool AjaRegistryTest();
void AjaLog(const char* text);  // al diario del registro de canales AJA

// Entradas y salida Blackmagic DeckLink. La API DeckLink es la misma en macOS,
// así que esta capa se reutiliza casi entera (cambian BSTR -> CFStringRef y la
// creación del iterador).
#pragma once
#include <windows.h>
#include "DeckLinkAPI_h.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

std::string BstrToUtf8(BSTR s);

// Información de un (sub)dispositivo DeckLink, consultable sin ocuparlo.
struct DeviceInfo {
    std::string name;            // p. ej. "DeckLink Duo (1)" (igual que en Desktop Video Setup)
    std::string model;           // p. ej. "DeckLink Duo 2"
    bool hasInput = false, hasOutput = false;
    bool active = true;          // false si el perfil actual deja este sub-dispositivo inactivo
    std::string duplex;          // "half duplex", "full duplex"...
    std::string profile;         // perfil de la tarjeta
    bool busyCapture = false;    // alguien (nosotros u otro programa) está capturando
    bool busyPlayback = false;   // alguien está sacando señal
    bool signalKnown = false;    // si la tarjeta informa de la señal sin capturar
    bool signalLocked = false;
    std::string detectedMode;    // formato detectado, si la tarjeta lo informa
    bool statusOk = false;       // la tarjeta responde a consultas de estado
};
// Versión del driver Desktop Video instalado ("15.3.1"...), vacío si no se sabe.
std::string DriverVersion();
DeviceInfo QueryDeviceInfo(IDeckLink* dl);
bool ModeInfo(IDeckLink* dl, bool output, BMDDisplayMode mode, int& w, int& h,
              BMDTimeValue& duration, BMDTimeScale& scale, std::string& name);

// ------------------------------------------------------------------ entrada
class InputDevice final : public IDeckLinkInputCallback {
public:
    InputDevice(int slot, IDeckLink* dl, std::string label, bool tenBit = true);
    ~InputDevice();
    bool Start(std::string& err);
    void Stop();

    struct Status {
        bool signal = false;
        std::string modeName = "-";
        BMDDisplayMode mode = bmdModeUnknown;
        double fps = 0;
        bool interlaced = false;
        std::string timecode = "--:--:--:--";
        uint64_t frames = 0;      // fotogramas con señal
        uint64_t callbacks = 0;   // fotogramas recibidos en total (con o sin señal)
        std::string note;         // aviso sobre la señal (p. ej. RGB 4:4:4)
        std::string sampling;     // "YUV 4:2:2" o "RGB 4:4:4", si la tarjeta lo ha detectado
        int signalBits = 0;       // profundidad que declara la señal (8/10/12), 0 = no informada
        int contentBits = 0;      // profundidad real del contenido medida en la imagen (8 o 10), 0 = sin medir
        bool rgbLooksFull = false;// RGB con muchos valores fuera de 64-940: probablemente niveles full
        bool rgbLooksLegal = false;// RGB sin nada fuera de 64-940 y recortado en 940 o 64: probablemente Vídeo
    };
    Status GetStatus();

    // Llama a f(datos, ancho, alto, rowBytes, entrelazado, formato) si hay un fotograma
    // más nuevo que 'lastSeq'. formato: 0 = UYVY 8 bits, 1 = v210 (YUV 10 bits), 2 = r210 (RGB 10 bits).
    // Devuelve el número de secuencia actual.
    uint64_t WithLatestFrame(uint64_t lastSeq,
                             const std::function<void(const uint8_t*, int, int, int, bool, int)>& f);
    bool TenBit() const { return ten_; }

    int Slot() const { return slot_; }
    const std::string& Label() const { return label_; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    // IDeckLinkInputCallback
    HRESULT STDMETHODCALLTYPE VideoInputFormatChanged(BMDVideoInputFormatChangedEvents events,
                                                      IDeckLinkDisplayMode* mode,
                                                      BMDDetectedVideoInputFormatFlags flags) override;
    HRESULT STDMETHODCALLTYPE VideoInputFrameArrived(IDeckLinkVideoInputFrame* frame,
                                                     IDeckLinkAudioInputPacket* audio) override;

private:
    void SetMode(IDeckLinkDisplayMode* mode);

    std::atomic<ULONG> ref_{1};
    int slot_;
    std::string label_;
    IDeckLink* dl_ = nullptr;
    IDeckLinkInput* in_ = nullptr;
    bool ten_ = true;
    bool rgb_ = false;   // la señal llega en RGB 4:4:4: se captura en RGB 10 bits
    int fmt_ = 0;        // formato del fotograma guardado en buf_
    int levelGuess_ = 0; // +1 Full, -1 Vídeo, 0 sin saber (con memoria; ver RgbLevels.h)
    int levelAge_ = 0;   // mediciones sin veredicto desde el último
    BMDPixelFormat PixFmt() const { return rgb_ ? bmdFormat10BitRGB : ten_ ? bmdFormat10BitYUV : bmdFormat8BitYUV; }

    std::mutex mtx_;
    std::vector<uint8_t> buf_;
    int w_ = 0, h_ = 0, rowBytes_ = 0;
    bool interlaced_ = false;
    uint64_t seq_ = 0;
    Status status_;
};

// ------------------------------------------------------------------ salida
class OutputDevice final : public IDeckLinkVideoOutputCallback {
public:
    using RenderFn = std::function<void(uint8_t* dst, int rowBytes)>;
    OutputDevice(IDeckLink* dl);
    ~OutputDevice();
    bool Start(BMDDisplayMode mode, int preroll, bool tenBit, RenderFn render, std::string& err);
    void Stop();
    int Width() const { return w_; }
    int Height() const { return h_; }
    std::string ModeName() const { return modeName_; }
    uint64_t Late() const { return late_; }
    uint64_t Dropped() const { return dropped_; }
    double LastRenderMs() const { return lastRenderMs_; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE ScheduledFrameCompleted(IDeckLinkVideoFrame* frame,
                                                      BMDOutputFrameCompletionResult result) override;
    HRESULT STDMETHODCALLTYPE ScheduledPlaybackHasStopped() override;

private:
    bool RenderAndSchedule(IDeckLinkMutableVideoFrame* frame);

    std::atomic<ULONG> ref_{1};
    IDeckLink* dl_ = nullptr;
    IDeckLinkOutput* out_ = nullptr;
    std::vector<IDeckLinkMutableVideoFrame*> frames_;
    RenderFn render_;
    int w_ = 0, h_ = 0;
    BMDTimeValue duration_ = 0, next_ = 0;
    BMDTimeScale scale_ = 0;
    std::string modeName_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> late_{0}, dropped_{0};
    std::atomic<double> lastRenderMs_{0};
};

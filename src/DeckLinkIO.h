// Entradas y salida Blackmagic DeckLink. La API DeckLink es la misma en macOS,
// así que esta capa se reutiliza casi entera (cambian BSTR -> CFStringRef y la
// creación del iterador).
#pragma once
#include <windows.h>
#include <objbase.h>  // "interface", COM (por si WIN32_LEAN_AND_MEAN está definido, p. ej. por el SDK de AJA)
#include <oleauto.h>
#include "DeckLinkAPI_h.h"
#include "VideoIO.h"
#include "LevelTracker.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

std::string BstrToUtf8(BSTR s);

// Versión del driver Desktop Video instalado ("15.3.1"...), vacío si no se sabe.
std::string DriverVersion();
DeviceInfo QueryDeviceInfo(IDeckLink* dl);
bool ModeInfo(IDeckLink* dl, bool output, BMDDisplayMode mode, int& w, int& h,
              BMDTimeValue& duration, BMDTimeScale& scale, std::string& name);

// ------------------------------------------------------------------ entrada
class InputDevice final : public IDeckLinkInputCallback, public ICapture {
public:
    InputDevice(int slot, IDeckLink* dl, std::string label, bool tenBit = true);
    ~InputDevice();
    bool Start(std::string& err) override;
    void Stop() override;

    using Status = CaptureStatus;
    Status GetStatus() override;

    // Llama a f(datos, ancho, alto, rowBytes, entrelazado, formato) si hay un fotograma
    // más nuevo que 'lastSeq'. formato: 0 = UYVY 8 bits, 1 = v210 (YUV 10 bits), 2 = r210 (RGB 10 bits).
    // Devuelve el número de secuencia actual.
    uint64_t WithLatestFrame(uint64_t lastSeq, const FrameFn& f) override;
    bool TenBit() const override { return ten_; }
    void Retain() override { AddRef(); }
    void Drop() override { Release(); }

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
    LevelTracker levels_;
    RepeatTracker repeats_;
    BMDPixelFormat PixFmt() const { return rgb_ ? bmdFormat10BitRGB : ten_ ? bmdFormat10BitYUV : bmdFormat8BitYUV; }

    std::mutex mtx_;
    std::vector<uint8_t> buf_;
    int w_ = 0, h_ = 0, rowBytes_ = 0;
    bool interlaced_ = false;
    uint64_t seq_ = 0;
    Status status_;
};

// ------------------------------------------------------------------ salida
class OutputDevice final : public IDeckLinkVideoOutputCallback, public IPlayout {
public:
    OutputDevice(IDeckLink* dl);
    ~OutputDevice();
    bool Start(const std::string& modeKey, int preroll, bool tenBit, RenderFn render, std::string& err) override;
    void Stop() override;
    int Width() const override { return w_; }
    int Height() const override { return h_; }
    std::string ModeName() const override { return modeName_; }
    uint64_t Late() const override { return late_; }
    uint64_t Dropped() const override { return dropped_; }
    double LastRenderMs() const override { return lastRenderMs_; }
    void Retain() override { AddRef(); }
    void Drop() override { Release(); }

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

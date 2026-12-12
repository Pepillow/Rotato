#include "DeckLinkIO.h"

#include <chrono>
#include <cstdio>
#include <cstring>

#if __has_include("DeckLinkAPIVersion.h")
#include "DeckLinkAPIVersion.h"
#endif
// Desde el SDK 14.3 el acceso a los píxeles se hace con IDeckLinkVideoBuffer.
#if defined(BLACKMAGIC_DECKLINK_API_VERSION) && BLACKMAGIC_DECKLINK_API_VERSION >= 0x0e030000
#define DL_USE_VIDEO_BUFFER 1
#endif

namespace {
class FrameAccess {
public:
    FrameAccess(IDeckLinkVideoFrame* f, bool write) {
#ifdef DL_USE_VIDEO_BUFFER
        flags_ = write ? bmdBufferAccessWrite : bmdBufferAccessRead;
        if (SUCCEEDED(f->QueryInterface(IID_IDeckLinkVideoBuffer, (void**)&buf_)) &&
            SUCCEEDED(buf_->StartAccess(flags_))) {
            started_ = true;
            buf_->GetBytes(&p_);
        }
#else
        (void)write;
        f->GetBytes(&p_);
#endif
    }
    ~FrameAccess() {
#ifdef DL_USE_VIDEO_BUFFER
        if (started_) buf_->EndAccess(flags_);
        if (buf_) buf_->Release();
#endif
    }
    uint8_t* Bytes() const { return (uint8_t*)p_; }

private:
    void* p_ = nullptr;
#ifdef DL_USE_VIDEO_BUFFER
    IDeckLinkVideoBuffer* buf_ = nullptr;
    BMDBufferAccessFlags flags_;
    bool started_ = false;
#endif
};

bool IsInterlaced(IDeckLinkDisplayMode* m) {
    BMDFieldDominance d = m->GetFieldDominance();
    return d == bmdLowerFieldFirst || d == bmdUpperFieldFirst;
}
}  // namespace

std::string BstrToUtf8(BSTR s) {
    if (!s) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n, nullptr, nullptr);
    return out;
}

static std::string ModeName(IDeckLinkDisplayMode* m) {
    BSTR b = nullptr;
    std::string s = "?";
    if (SUCCEEDED(m->GetName(&b))) { s = BstrToUtf8(b); SysFreeString(b); }
    return s;
}

bool ModeInfo(IDeckLink* dl, bool output, BMDDisplayMode mode, int& w, int& h,
              BMDTimeValue& duration, BMDTimeScale& scale, std::string& name) {
    IDeckLinkDisplayModeIterator* it = nullptr;
    if (output) {
        IDeckLinkOutput* o = nullptr;
        if (FAILED(dl->QueryInterface(IID_IDeckLinkOutput, (void**)&o))) return false;
        o->GetDisplayModeIterator(&it);
        o->Release();
    } else {
        IDeckLinkInput* i = nullptr;
        if (FAILED(dl->QueryInterface(IID_IDeckLinkInput, (void**)&i))) return false;
        i->GetDisplayModeIterator(&it);
        i->Release();
    }
    if (!it) return false;
    bool found = false;
    IDeckLinkDisplayMode* m = nullptr;
    while (!found && it->Next(&m) == S_OK) {
        if (m->GetDisplayMode() == mode) {
            w = (int)m->GetWidth();
            h = (int)m->GetHeight();
            m->GetFrameRate(&duration, &scale);
            name = ModeName(m);
            found = true;
        }
        m->Release();
    }
    it->Release();
    return found;
}

DeviceInfo QueryDeviceInfo(IDeckLink* dl) {
    DeviceInfo d;
    BSTR b = nullptr;
    if (SUCCEEDED(dl->GetDisplayName(&b))) { d.name = BstrToUtf8(b); SysFreeString(b); }
    b = nullptr;
    if (SUCCEEDED(dl->GetModelName(&b))) { d.model = BstrToUtf8(b); SysFreeString(b); }
    IDeckLinkInput* in = nullptr;
    IDeckLinkOutput* out = nullptr;
    d.hasInput = SUCCEEDED(dl->QueryInterface(IID_IDeckLinkInput, (void**)&in));
    d.hasOutput = SUCCEEDED(dl->QueryInterface(IID_IDeckLinkOutput, (void**)&out));
    if (in) in->Release();
    if (out) out->Release();

    IDeckLinkProfileAttributes* attr = nullptr;
    if (SUCCEEDED(dl->QueryInterface(IID_IDeckLinkProfileAttributes, (void**)&attr))) {
        LONGLONG v = 0;
        if (SUCCEEDED(attr->GetInt(BMDDeckLinkDuplex, &v))) {
            switch ((BMDDuplexMode)v) {
                case bmdDuplexFull: d.duplex = "full duplex"; break;
                case bmdDuplexHalf: d.duplex = "half duplex"; break;
                case bmdDuplexSimplex: d.duplex = "simplex"; break;
                case bmdDuplexInactive: d.duplex = "inactivo"; d.active = false; break;
                default: break;
            }
        }
        if (SUCCEEDED(attr->GetInt(BMDDeckLinkProfileID, &v))) {
            switch ((BMDProfileID)v) {
                case bmdProfileFourSubDevicesHalfDuplex: d.profile = "4 sub-dispositivos half duplex"; break;
                case bmdProfileTwoSubDevicesFullDuplex: d.profile = "2 sub-dispositivos full duplex"; break;
                case bmdProfileTwoSubDevicesHalfDuplex: d.profile = "2 sub-dispositivos half duplex"; break;
                case bmdProfileOneSubDeviceFullDuplex: d.profile = "1 sub-dispositivo full duplex"; break;
                case bmdProfileOneSubDeviceHalfDuplex: d.profile = "1 sub-dispositivo half duplex"; break;
                default: break;
            }
        }
        attr->Release();
    }

    IDeckLinkStatus* st = nullptr;
    if (SUCCEEDED(dl->QueryInterface(IID_IDeckLinkStatus, (void**)&st))) {
        LONGLONG v = 0;
        if (SUCCEEDED(st->GetInt(bmdDeckLinkStatusBusy, &v))) {
            d.busyCapture = (v & bmdDeviceCaptureBusy) != 0;
            d.busyPlayback = (v & bmdDevicePlaybackBusy) != 0;
        }
        BOOL locked = FALSE;
        if (d.hasInput && SUCCEEDED(st->GetFlag(bmdDeckLinkStatusVideoInputSignalLocked, &locked))) {
            d.signalKnown = true;
            d.signalLocked = locked != FALSE;
        }
        if (d.hasInput && d.signalLocked && SUCCEEDED(st->GetInt(bmdDeckLinkStatusDetectedVideoInputMode, &v))) {
            int w, h;
            BMDTimeValue du;
            BMDTimeScale sc;
            std::string name;
            if (ModeInfo(dl, false, (BMDDisplayMode)v, w, h, du, sc, name)) d.detectedMode = name;
        }
        st->Release();
    }
    return d;
}

// =================================================================== entrada
InputDevice::InputDevice(int slot, IDeckLink* dl, std::string label)
    : slot_(slot), label_(std::move(label)), dl_(dl) {
    dl_->AddRef();
}

InputDevice::~InputDevice() {
    Stop();
    if (dl_) dl_->Release();
}

bool InputDevice::Start(std::string& err) {
    if (FAILED(dl_->QueryInterface(IID_IDeckLinkInput, (void**)&in_))) {
        err = "el dispositivo no tiene entrada de vídeo";
        return false;
    }
    in_->SetCallback(this);
    // Arranca en 1080p25; la detección automática cambia al formato real.
    HRESULT hr = in_->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV,
                                       bmdVideoInputEnableFormatDetection);
    if (FAILED(hr)) {
        err = "EnableVideoInput falló (¿el conector está configurado como entrada o en uso por otra app?)";
        return false;
    }
    if (FAILED(in_->StartStreams())) { err = "StartStreams falló"; return false; }
    return true;
}

void InputDevice::Stop() {
    if (!in_) return;
    in_->StopStreams();
    in_->DisableVideoInput();
    in_->SetCallback(nullptr);
    in_->Release();
    in_ = nullptr;
}

void InputDevice::SetMode(IDeckLinkDisplayMode* mode) {
    BMDTimeValue d = 0;
    BMDTimeScale s = 0;
    mode->GetFrameRate(&d, &s);
    std::lock_guard<std::mutex> lk(mtx_);
    status_.mode = mode->GetDisplayMode();
    status_.modeName = ModeName(mode);
    status_.fps = d ? (double)s / (double)d : 0;
    status_.interlaced = IsInterlaced(mode);
    interlaced_ = status_.interlaced;
}

HRESULT InputDevice::VideoInputFormatChanged(BMDVideoInputFormatChangedEvents events,
                                             IDeckLinkDisplayMode* mode,
                                             BMDDetectedVideoInputFormatFlags) {
    if (!mode || !in_) return S_OK;
    if (events & (bmdVideoInputDisplayModeChanged | bmdVideoInputFieldDominanceChanged |
                  bmdVideoInputColorspaceChanged)) {
        in_->PauseStreams();
        in_->EnableVideoInput(mode->GetDisplayMode(), bmdFormat8BitYUV,
                              bmdVideoInputEnableFormatDetection);
        in_->FlushStreams();
        in_->StartStreams();
    }
    SetMode(mode);
    return S_OK;
}

HRESULT InputDevice::VideoInputFrameArrived(IDeckLinkVideoInputFrame* frame, IDeckLinkAudioInputPacket*) {
    if (!frame) return S_OK;
    if (frame->GetFlags() & bmdFrameHasNoInputSource) {
        std::lock_guard<std::mutex> lk(mtx_);
        status_.signal = false;
        return S_OK;
    }
    std::string tcStr = "--:--:--:--";
    IDeckLinkTimecode* tc = nullptr;
    if (frame->GetTimecode(bmdTimecodeRP188Any, &tc) == S_OK && tc) {
        unsigned char hh, mm, ss, ff;
        if (SUCCEEDED(tc->GetComponents(&hh, &mm, &ss, &ff))) {
            char b[16];
            bool df = (tc->GetFlags() & bmdTimecodeIsDropFrame) != 0;
            snprintf(b, sizeof(b), "%02u:%02u:%02u%c%02u", hh, mm, ss, df ? ';' : ':', ff);
            tcStr = b;
        }
        tc->Release();
    }

    const int w = (int)frame->GetWidth(), h = (int)frame->GetHeight();
    const int rb = (int)frame->GetRowBytes();
    FrameAccess acc(frame, false);
    if (!acc.Bytes()) return S_OK;

    std::lock_guard<std::mutex> lk(mtx_);
    buf_.resize((size_t)rb * h);
    memcpy(buf_.data(), acc.Bytes(), buf_.size());
    w_ = w; h_ = h; rowBytes_ = rb;
    ++seq_;
    status_.signal = true;
    status_.timecode = tcStr;
    status_.frames++;
    return S_OK;
}

InputDevice::Status InputDevice::GetStatus() {
    std::lock_guard<std::mutex> lk(mtx_);
    return status_;
}

uint64_t InputDevice::WithLatestFrame(uint64_t lastSeq,
                                      const std::function<void(const uint8_t*, int, int, int, bool)>& f) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (seq_ != lastSeq && !buf_.empty()) f(buf_.data(), w_, h_, rowBytes_, interlaced_);
    return seq_;
}

HRESULT InputDevice::QueryInterface(REFIID iid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (iid == IID_IUnknown || iid == IID_IDeckLinkInputCallback) {
        *ppv = static_cast<IDeckLinkInputCallback*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}
ULONG InputDevice::AddRef() { return ++ref_; }
ULONG InputDevice::Release() {
    ULONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

// =================================================================== salida
OutputDevice::OutputDevice(IDeckLink* dl) : dl_(dl) { dl_->AddRef(); }

OutputDevice::~OutputDevice() {
    Stop();
    if (dl_) dl_->Release();
}

bool OutputDevice::Start(BMDDisplayMode mode, int preroll, RenderFn render, std::string& err) {
    render_ = std::move(render);
    if (FAILED(dl_->QueryInterface(IID_IDeckLinkOutput, (void**)&out_))) {
        err = "el dispositivo no tiene salida de vídeo";
        return false;
    }
    if (!ModeInfo(dl_, true, mode, w_, h_, duration_, scale_, modeName_)) {
        err = "la salida no admite ese formato";
        return false;
    }
    out_->SetScheduledFrameCompletionCallback(this);
    if (FAILED(out_->EnableVideoOutput(mode, bmdVideoOutputFlagDefault))) {
        err = "EnableVideoOutput falló (¿conector configurado como salida? ¿formato admitido?)";
        return false;
    }
    next_ = 0;
    for (int i = 0; i < preroll; ++i) {
        IDeckLinkMutableVideoFrame* f = nullptr;
        if (FAILED(out_->CreateVideoFrame(w_, h_, w_ * 2, bmdFormat8BitYUV, bmdFrameFlagDefault, &f))) {
            err = "CreateVideoFrame falló";
            return false;
        }
        frames_.push_back(f);
    }
    // Pre-roll: 'preroll' fotogramas en cola; cada uno se reutiliza al terminar de mostrarse.
    for (int i = 0; i < preroll; ++i)
        if (!RenderAndSchedule(frames_[i])) { err = "ScheduleVideoFrame falló"; return false; }
    running_ = true;
    if (FAILED(out_->StartScheduledPlayback(0, scale_, 1.0))) {
        err = "StartScheduledPlayback falló";
        running_ = false;
        return false;
    }
    return true;
}

bool OutputDevice::RenderAndSchedule(IDeckLinkMutableVideoFrame* frame) {
    auto t0 = std::chrono::steady_clock::now();
    {
        FrameAccess acc(frame, true);
        if (acc.Bytes() && render_) render_(acc.Bytes(), (int)frame->GetRowBytes());
    }
    lastRenderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    HRESULT hr = out_->ScheduleVideoFrame(frame, next_, duration_, scale_);
    next_ += duration_;
    return SUCCEEDED(hr);
}

HRESULT OutputDevice::ScheduledFrameCompleted(IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult result) {
    if (!running_) return S_OK;
    if (result == bmdOutputFrameDisplayedLate) ++late_;
    if (result == bmdOutputFrameDropped) ++dropped_;
    if (result == bmdOutputFrameDisplayedLate || result == bmdOutputFrameDropped) {
        // Si nos hemos quedado atrás, re-sincroniza con el reloj de la tarjeta.
        BMDTimeValue now = 0;
        double speed = 0;
        if (SUCCEEDED(out_->GetScheduledStreamTime(scale_, &now, &speed)) && next_ <= now)
            next_ = (now / duration_ + 1) * duration_;
    }
    for (auto* f : frames_)
        if (static_cast<IDeckLinkVideoFrame*>(f) == frame) {
            RenderAndSchedule(f);
            break;
        }
    return S_OK;
}

HRESULT OutputDevice::ScheduledPlaybackHasStopped() { return S_OK; }

void OutputDevice::Stop() {
    if (!out_) return;
    running_ = false;
    out_->StopScheduledPlayback(0, nullptr, 0);
    out_->DisableVideoOutput();
    out_->SetScheduledFrameCompletionCallback(nullptr);
    for (auto* f : frames_) f->Release();
    frames_.clear();
    out_->Release();
    out_ = nullptr;
}

HRESULT OutputDevice::QueryInterface(REFIID iid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (iid == IID_IUnknown || iid == IID_IDeckLinkVideoOutputCallback) {
        *ppv = static_cast<IDeckLinkVideoOutputCallback*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}
ULONG OutputDevice::AddRef() { return ++ref_; }
ULONG OutputDevice::Release() {
    ULONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

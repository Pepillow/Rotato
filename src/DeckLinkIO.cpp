#include "DeckLinkIO.h"
#include "Levels.h"

#include <algorithm>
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

// ---- Compatibilidad con drivers Desktop Video anteriores a 16.x
// El SDK 16.6 cambió el identificador (IID) de varias interfaces. Un driver más
// antiguo (14.3 - 15.x, muy habitual con DaVinci Resolve) solo responde a los IID
// de la versión 15.3.1. Input, Output, Status y ProfileAttributes tienen los mismos
// métodos en el mismo orden (o la versión nueva solo añade métodos al final), así
// que basta con pedir el IID antiguo. IDeckLinkVideoBuffer sí cambió de forma y se
// trata aparte en FrameAccess.
template <class T>
static HRESULT QueryCompat(IUnknown* obj, REFIID iidNew, REFIID iidOld, T** out) {
    HRESULT hr = obj->QueryInterface(iidNew, (void**)out);
    if (FAILED(hr)) hr = obj->QueryInterface(iidOld, (void**)out);
    return hr;
}
#define QI_INPUT(o, p) QueryCompat((o), IID_IDeckLinkInput, IID_IDeckLinkInput_v15_3_1, (p))
#define QI_OUTPUT(o, p) QueryCompat((o), IID_IDeckLinkOutput, IID_IDeckLinkOutput_v15_3_1, (p))
#define QI_STATUS(o, p) QueryCompat((o), IID_IDeckLinkStatus, IID_IDeckLinkStatus_v15_3_1, (p))
#define QI_PROFATTR(o, p) QueryCompat((o), IID_IDeckLinkProfileAttributes, IID_IDeckLinkProfileAttributes_v15_3_1, (p))

std::string DriverVersion() {
    IDeckLinkAPIInformation* info = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CDeckLinkAPIInformation, nullptr, CLSCTX_ALL, IID_IDeckLinkAPIInformation,
                                (void**)&info)))
        return "";
    LONGLONG v = 0;
    std::string s;
    if (SUCCEEDED(info->GetInt(BMDDeckLinkAPIVersion, &v))) {
        char b[32];
        snprintf(b, sizeof(b), "%d.%d.%d", (int)((v >> 24) & 0xff), (int)((v >> 16) & 0xff), (int)((v >> 8) & 0xff));
        s = b;
    }
    info->Release();
    return s;
}

namespace {
class FrameAccess {
public:
    FrameAccess(IDeckLinkVideoFrame* f, bool write) {
#ifdef DL_USE_VIDEO_BUFFER
        flags_ = write ? bmdBufferAccessWrite : bmdBufferAccessRead;
        if (SUCCEEDED(f->QueryInterface(IID_IDeckLinkVideoBuffer, (void**)&buf_))) {
            if (SUCCEEDED(buf_->StartAccess(flags_))) { started_ = true; buf_->GetBytes(&p_); }
        } else if (SUCCEEDED(f->QueryInterface(IID_IDeckLinkVideoBuffer_v15_3_1, (void**)&old_))) {
            if (SUCCEEDED(old_->StartAccess(flags_))) { started_ = true; old_->GetBytes(&p_); }
        }
#else
        (void)write;
        f->GetBytes(&p_);
#endif
    }
    ~FrameAccess() {
#ifdef DL_USE_VIDEO_BUFFER
        if (started_) { if (buf_) buf_->EndAccess(flags_); else old_->EndAccess(flags_); }
        if (buf_) buf_->Release();
        if (old_) old_->Release();
#endif
    }
    uint8_t* Bytes() const { return (uint8_t*)p_; }

private:
    void* p_ = nullptr;
#ifdef DL_USE_VIDEO_BUFFER
    IDeckLinkVideoBuffer* buf_ = nullptr;
    IDeckLinkVideoBuffer_v15_3_1* old_ = nullptr;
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

// Formatos estándar de Rotato <-> modos DeckLink
static const struct { const char* key; BMDDisplayMode mode; } kDlModes[] = {
    {"1080p23.98", bmdModeHD1080p2398}, {"1080p24", bmdModeHD1080p24},
    {"1080p25", bmdModeHD1080p25},      {"1080p29.97", bmdModeHD1080p2997},
    {"1080p30", bmdModeHD1080p30},      {"1080p50", bmdModeHD1080p50},
    {"1080p59.94", bmdModeHD1080p5994}, {"1080p60", bmdModeHD1080p6000},
    {"1080i50", bmdModeHD1080i50},      {"1080i59.94", bmdModeHD1080i5994},
    {"1080i60", bmdModeHD1080i6000},    {"2160p23.98", bmdMode4K2160p2398},
    {"2160p24", bmdMode4K2160p24},      {"2160p25", bmdMode4K2160p25},
    {"2160p29.97", bmdMode4K2160p2997}, {"2160p30", bmdMode4K2160p30},
    {"2160p50", bmdMode4K2160p50},      {"2160p59.94", bmdMode4K2160p5994},
    {"2160p60", bmdMode4K2160p60},
};
static BMDDisplayMode ModeFromKey(const std::string& k) {
    for (auto& m : kDlModes)
        if (k == m.key) return m.mode;
    return bmdModeUnknown;
}
static std::string KeyFromMode(BMDDisplayMode mode) {
    for (auto& m : kDlModes)
        if (m.mode == mode) return m.key;
    return "";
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
        if (FAILED(QI_OUTPUT(dl, &o))) return false;
        o->GetDisplayModeIterator(&it);
        o->Release();
    } else {
        IDeckLinkInput* i = nullptr;
        if (FAILED(QI_INPUT(dl, &i))) return false;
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
    d.vendor = "Blackmagic";
    BSTR b = nullptr;
    if (SUCCEEDED(dl->GetDisplayName(&b))) { d.name = BstrToUtf8(b); SysFreeString(b); }
    b = nullptr;
    if (SUCCEEDED(dl->GetModelName(&b))) { d.model = BstrToUtf8(b); SysFreeString(b); }
    IDeckLinkInput* in = nullptr;
    IDeckLinkOutput* out = nullptr;
    d.hasInput = SUCCEEDED(QI_INPUT(dl, &in));
    d.hasOutput = SUCCEEDED(QI_OUTPUT(dl, &out));
    if (in) in->Release();
    if (out) out->Release();

    IDeckLinkProfileAttributes* attr = nullptr;
    if (SUCCEEDED(QI_PROFATTR(dl, &attr))) {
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
    d.statusOk = false;
    if (SUCCEEDED(QI_STATUS(dl, &st))) {
        d.statusOk = true;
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
InputDevice::InputDevice(int slot, IDeckLink* dl, std::string label, bool tenBit)
    : slot_(slot), label_(std::move(label)), dl_(dl), ten_(tenBit) {
    dl_->AddRef();
}

InputDevice::~InputDevice() {
    Stop();
    if (dl_) dl_->Release();
}

bool InputDevice::Start(std::string& err) {
    if (FAILED(QI_INPUT(dl_, &in_))) {
        err = "el dispositivo no tiene entrada de vídeo";
        return false;
    }
    in_->SetCallback(this);
    // Arranca en 1080p25; la detección automática cambia al formato real.
    HRESULT hr = in_->EnableVideoInput(bmdModeHD1080p25, PixFmt(), bmdVideoInputEnableFormatDetection);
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
    status_.modeKey = KeyFromMode(mode->GetDisplayMode());
    status_.modeName = ModeName(mode);
    status_.fps = d ? (double)s / (double)d : 0;
    status_.interlaced = IsInterlaced(mode);
    interlaced_ = status_.interlaced;
}

HRESULT InputDevice::VideoInputFormatChanged(BMDVideoInputFormatChangedEvents events,
                                             IDeckLinkDisplayMode* mode,
                                             BMDDetectedVideoInputFormatFlags flags) {
    if (!mode || !in_) return S_OK;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        status_.sampling = (flags & bmdDetectedVideoInputRGB444) ? "RGB 4:4:4"
                           : (flags & bmdDetectedVideoInputYCbCr422) ? "YUV 4:2:2" : status_.sampling;
        status_.signalBits = (flags & bmdDetectedVideoInput12BitDepth) ? 12
                             : (flags & bmdDetectedVideoInput10BitDepth) ? 10
                             : (flags & bmdDetectedVideoInput8BitDepth) ? 8 : status_.signalBits;
        status_.note.clear();
        rgb_ = (flags & bmdDetectedVideoInputRGB444) != 0;  // RGB 4:4:4: se captura en RGB, no hay que tocar el origen
    }
    if (events & (bmdVideoInputDisplayModeChanged | bmdVideoInputFieldDominanceChanged |
                  bmdVideoInputColorspaceChanged)) {
        in_->PauseStreams();
        in_->EnableVideoInput(mode->GetDisplayMode(), PixFmt(), bmdVideoInputEnableFormatDetection);
        in_->FlushStreams();
        in_->StartStreams();
    }
    SetMode(mode);
    return S_OK;
}

HRESULT InputDevice::VideoInputFrameArrived(IDeckLinkVideoInputFrame* frame, IDeckLinkAudioInputPacket*) {
    if (!frame) return S_OK;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        status_.callbacks++;
    }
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
    const BMDPixelFormat pf = frame->GetPixelFormat();
    const int fmt = pf == bmdFormat10BitRGB ? 2 : pf == bmdFormat10BitYUV ? 1 : 0;
    FrameAccess acc(frame, false);
    if (!acc.Bytes()) return S_OK;

    // Profundidad real del contenido y niveles Full/Vídeo (ver Levels.h). Se mide de vez en cuando.
    int guess = 2, measured = 0;  // 2 = no medido en este cuadro
    if ((status_.frames % 25) == 0) {
        FrameLevels fl = AnalyzeFrame(acc.Bytes(), w, h, (int)rb, fmt);
        guess = fl.levels;
        measured = fl.bits;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    // Un veredicto se mantiene unas 12 mediciones (≈12 s a 25p) aunque el plano deje de delatarlo
    // (un plano oscuro tras uno con el fuego recortado); un veredicto contrario lo sustituye.
    if (fmt != fmt_) { levelGuess_ = 0; levelAge_ = 0; status_.contentBits = 0; }  // cambio de formato: de cero
    if (guess == 1 || guess == -1) { levelGuess_ = guess; levelAge_ = 0; }
    else if (guess == 0 && levelGuess_ != 0 && ++levelAge_ > 12) levelGuess_ = 0;
    status_.looksFull = levelGuess_ == 1;
    status_.looksLegal = levelGuess_ == -1;
    if (measured) status_.contentBits = measured;
    if (fmt == 0) status_.contentBits = 0;
    fmt_ = fmt;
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

uint64_t InputDevice::WithLatestFrame(uint64_t lastSeq, const FrameFn& f) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (seq_ != lastSeq && !buf_.empty()) f(buf_.data(), w_, h_, rowBytes_, interlaced_, fmt_);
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

bool OutputDevice::Start(const std::string& modeKey, int preroll, bool tenBit, RenderFn render, std::string& err) {
    render_ = std::move(render);
    const BMDDisplayMode mode = ModeFromKey(modeKey);
    if (FAILED(QI_OUTPUT(dl_, &out_))) {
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
    const BMDPixelFormat fmt = tenBit ? bmdFormat10BitYUV : bmdFormat8BitYUV;
    int rowBytes = tenBit ? ((w_ + 47) / 48) * 128 : w_ * 2;
    int rb = 0;
    if (SUCCEEDED(out_->RowBytesForPixelFormat(fmt, w_, &rb)) && rb > 0) rowBytes = rb;
    for (int i = 0; i < preroll; ++i) {
        IDeckLinkMutableVideoFrame* f = nullptr;
        if (FAILED(out_->CreateVideoFrame(w_, h_, rowBytes, fmt, bmdFrameFlagDefault, &f))) {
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

// =================================================================== conector
namespace {
class DeckLinkConnector final : public IConnector {
public:
    explicit DeckLinkConnector(IDeckLink* dl) : dl_(dl) {
        BSTR b = nullptr;
        if (SUCCEEDED(dl_->GetDisplayName(&b))) { name_ = BstrToUtf8(b); SysFreeString(b); }
    }
    ~DeckLinkConnector() override { dl_->Release(); }
    std::string Id() const override { return "bmd:" + name_; }
    DeviceInfo Query() override { return QueryDeviceInfo(dl_); }
    ICapture* CreateCapture(int slot, const std::string& label, bool tenBit) override {
        return new InputDevice(slot, dl_, label, tenBit);
    }
    IPlayout* CreatePlayout() override { return new OutputDevice(dl_); }
    bool OutputMode(const std::string& key, VideoMode& out) override {
        BMDDisplayMode m = ModeFromKey(key);
        if (m == bmdModeUnknown) return false;
        BMDTimeValue du = 0;
        BMDTimeScale sc = 0;
        if (!ModeInfo(dl_, true, m, out.w, out.h, du, sc, out.name)) return false;
        out.key = key;
        out.fps = du ? (double)sc / du : 0;
        out.interlaced = key.find('i') != std::string::npos;
        return true;
    }

private:
    IDeckLink* dl_;
    std::string name_;
};
}  // namespace

std::string EnumerateDeckLink(ConnectorList& out) {
    IDeckLinkIterator* it = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator, (void**)&it)))
        return "";
    IDeckLink* dl = nullptr;
    while (it->Next(&dl) == S_OK) out.push_back(std::make_unique<DeckLinkConnector>(dl));
    it->Release();
    return DriverVersion();
}

// Rotato: entradas y salidas AJA (Kona, Corvid, Io... por PCIe o Thunderbolt) con libajantv2.
// Todos usan el mismo driver NTV2, así que una sola implementación sirve para toda la gama.
//
// Cada toma (SDI 1, HDMI In...) es un conector. Una tarjeta AJA mueve el vídeo por "frame
// stores" (canales) y un enrutador interno: para capturar se conecta la entrada SDI/HDMI a un
// frame store en modo captura; para sacar señal, un frame store en modo reproducción a la salida
// SDI. Rotato trabaja en modo multiformato y comparte la tarjeta con otros programas, como en
// DeckLink: solo usa los frame stores y las tomas que nadie más está usando, sin reservar la
// tarjeta entera. El 4K va por una sola toma 12G-SDI en las tarjetas que lo permiten (Kona 5,
// Corvid 44 12G, Kona X...), con el multiplexado TSI integrado en el frame store.
#include "VideoIO.h"
#include "LevelTracker.h"

#include "ajabase/system/process.h"
#include "ntv2card.h"
#include "ntv2devicescanner.h"
#include "ntv2formatdescriptor.h"
#include "ntv2signalrouter.h"
#include "ntv2utils.h"
#include "ntv2vpid.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <cstdarg>
#include <ctime>
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#endif

namespace {

const ULWord kAppSignature = NTV2_FOURCC('R', 'O', 'T', 'A');

// ------------------------------------------------------------------ formatos
const struct { const char* key; NTV2VideoFormat fmt; } kAjaModes[] = {
    {"1080p23.98", NTV2_FORMAT_1080p_2398}, {"1080p24", NTV2_FORMAT_1080p_2400},
    {"1080p25", NTV2_FORMAT_1080p_2500},    {"1080p29.97", NTV2_FORMAT_1080p_2997},
    {"1080p30", NTV2_FORMAT_1080p_3000},    {"1080p50", NTV2_FORMAT_1080p_5000_A},
    {"1080p59.94", NTV2_FORMAT_1080p_5994_A}, {"1080p60", NTV2_FORMAT_1080p_6000_A},
    {"1080i50", NTV2_FORMAT_1080i_5000},    {"1080i59.94", NTV2_FORMAT_1080i_5994},
    {"1080i60", NTV2_FORMAT_1080i_6000},
    // UHD por una sola toma 12G (formatos "TSI")
    {"2160p23.98", NTV2_FORMAT_3840x2160p_2398}, {"2160p24", NTV2_FORMAT_3840x2160p_2400},
    {"2160p25", NTV2_FORMAT_3840x2160p_2500},    {"2160p29.97", NTV2_FORMAT_3840x2160p_2997},
    {"2160p30", NTV2_FORMAT_3840x2160p_3000},    {"2160p50", NTV2_FORMAT_3840x2160p_5000},
    {"2160p59.94", NTV2_FORMAT_3840x2160p_5994}, {"2160p60", NTV2_FORMAT_3840x2160p_6000},
};

NTV2VideoFormat FormatFromKey(const std::string& k) {
    for (auto& m : kAjaModes)
        if (k == m.key) return m.fmt;
    return NTV2_FORMAT_UNKNOWN;
}

bool Is4K(NTV2VideoFormat f) { return NTV2_IS_4K_VIDEO_FORMAT(f) || NTV2_IS_QUAD_FRAME_FORMAT(f); }

// Nivel B (3G) -> equivalente en nivel A, que es como se guarda en el frame store.
NTV2VideoFormat LevelA(NTV2VideoFormat f) {
    switch (f) {
        case NTV2_FORMAT_1080p_5000_B: return NTV2_FORMAT_1080p_5000_A;
        case NTV2_FORMAT_1080p_5994_B: return NTV2_FORMAT_1080p_5994_A;
        case NTV2_FORMAT_1080p_6000_B: return NTV2_FORMAT_1080p_6000_A;
        case NTV2_FORMAT_3840x2160p_5000_B: return NTV2_FORMAT_3840x2160p_5000;
        case NTV2_FORMAT_3840x2160p_5994_B: return NTV2_FORMAT_3840x2160p_5994;
        case NTV2_FORMAT_3840x2160p_6000_B: return NTV2_FORMAT_3840x2160p_6000;
        default: return f;
    }
}

double Fps(NTV2VideoFormat f) { return ::GetFramesPerSecond(::GetNTV2FrameRateFromVideoFormat(f)); }

// Clave estándar ("1080p25", "2160p50"...) a partir del tamaño y la cadencia, así sirven igual
// las variantes de nivel B, PsF (cada fotograma es completo: se trata como progresivo) y 4K.
std::string KeyFromFormat(NTV2VideoFormat f) {
    if (f == NTV2_FORMAT_UNKNOWN) return "";
    f = LevelA(f);
    NTV2FormatDescriptor fd(f, NTV2_FBF_10BIT_YCBCR);
    const int w = (int)fd.GetRasterWidth(), h = (int)fd.GetRasterHeight(true);
    const double fps = Fps(f);
    const bool interlaced = !::IsProgressivePicture(f);
    if (!((w == 1920 && h == 1080) || (w == 3840 && h == 2160))) return "";
    const double rate = interlaced ? fps * 2 : fps;  // 1080i50 = 25 fotogramas
    char r[16];
    if (std::fabs(rate - std::round(rate)) < 0.01) snprintf(r, sizeof(r), "%d", (int)std::lround(rate));
    else snprintf(r, sizeof(r), "%.2f", rate);  // 23.976 -> 23.98, 59.94...
    std::string key = std::to_string(h) + (interlaced ? "i" : "p") + r;
    const auto& keys = StandardModeKeys();
    return std::find(keys.begin(), keys.end(), key) != keys.end() ? key : "";
}

std::string FormatName(NTV2VideoFormat f) {
    std::string k = KeyFromFormat(f);
    if (k.empty()) return ::NTV2VideoFormatToString(f, true);
    if (NTV2_IS_PSF_VIDEO_FORMAT(f)) return k.substr(0, 4) + "PsF" + k.substr(5);
    return k;
}

// ------------------------------------------------------------------ registro de canales
// Qué frame stores tiene en marcha cada copia de Rotato, en un archivo que comparten todas. Si
// Rotato muere sin pararlos (Administrador de tareas, fallo), la tarjeta los deja en marcha: la
// salida repitiendo el último fotograma y esos canales "en uso por otro programa". El vigilante
// (al morir Rotato) y el siguiente arranque los paran: salida a negro, canales libres.
// Cada línea: pid serie frame_store toma salida(0/1) modo_servicios. frame_store -1: línea del
// modo de servicios que Rotato cambió y hay que devolver.
struct RegLine {
    long pid = 0;
    std::string serial;
    int fs = -1, spigot = -1, out = 0, tasks = -1;
};

std::string RegPath() {
#ifdef _WIN32
    const char* a = getenv("APPDATA");
    std::string d = a ? std::string(a) + "\\Rotato" : std::string(".");
    CreateDirectoryA(d.c_str(), nullptr);
    return d + "\\aja_canales.txt";
#else
    const char* h = getenv("HOME");
#ifdef __APPLE__
    // Junto a la configuración: ~/Library/Application Support/Rotato
    std::string d = h ? std::string(h) + "/Library/Application Support/Rotato" : std::string(".");
#else
    std::string d = h ? std::string(h) + "/.rotato" : std::string(".");
#endif
    mkdir(d.c_str(), 0755);
    return d + "/aja_canales.txt";
#endif
}

// Diario de lo que hace el registro (aja_canales.log, junto al registro): para diagnosticar.
void RegLog(const char* fmt, ...) {
    std::string p = RegPath();
    p = p.substr(0, p.size() - 4) + ".log";
    FILE* f = fopen(p.c_str(), "a+");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    if (ftell(f) > 512 * 1024) {  // no crece sin límite
        fclose(f);
        f = fopen(p.c_str(), "w");
        if (!f) return;
    }
    time_t t = time(nullptr);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&t));
    fprintf(f, "%s pid %ld  ", ts, (long)AJAProcess::GetPid());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

struct RegLock {  // entre procesos
#ifdef _WIN32
    HANDLE h = nullptr;
    RegLock() {
        h = CreateMutexA(nullptr, FALSE, "Local\\RotatoAjaCanales");
        if (h) WaitForSingleObject(h, 3000);
    }
    ~RegLock() {
        if (h) { ReleaseMutex(h); CloseHandle(h); }
    }
#else
    ~RegLock() {}
#endif
};

std::vector<RegLine> RegRead() {
    std::vector<RegLine> v;
    FILE* f = fopen(RegPath().c_str(), "r");
    if (!f) return v;
    char s[128];
    RegLine l;
    while (fscanf(f, "%ld %127s %d %d %d %d", &l.pid, s, &l.fs, &l.spigot, &l.out, &l.tasks) == 6) {
        l.serial = s;
        v.push_back(l);
    }
    fclose(f);
    return v;
}

void RegWrite(const std::vector<RegLine>& v) {
    const std::string p = RegPath(), t = p + ".tmp";
    FILE* f = fopen(t.c_str(), "w");
    if (!f) return;
    for (const RegLine& l : v) fprintf(f, "%ld %s %d %d %d %d\n", l.pid, l.serial.c_str(), l.fs, l.spigot, l.out, l.tasks);
    fclose(f);
#ifdef _WIN32
    MoveFileExA(t.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    rename(t.c_str(), p.c_str());
#endif
}

long MyPid() { return (long)AJAProcess::GetPid(); }

bool PidAlive(long pid) {
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;  // existe, pero no nos deja mirar
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

void RegAdd(const RegLine& add) {
    RegLock k;
    auto v = RegRead();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const RegLine& l) {
                return l.pid == add.pid && l.serial == add.serial && l.fs == add.fs;
            }), v.end());
    v.push_back(add);
    RegWrite(v);
    RegLog("apunta %s canal %d toma %d %s modo %d (%d líneas)", add.serial.c_str(), add.fs + 1, add.spigot + 1,
           add.out ? "salida" : "entrada", add.tasks, (int)v.size());
}

void RegRemove(const std::string& serial, int fs) {
    RegLock k;
    auto v = RegRead();
    const long me = MyPid();
    v.erase(std::remove_if(v.begin(), v.end(), [&](const RegLine& l) {
                return l.pid == me && l.serial == serial && l.fs == fs;
            }), v.end());
    RegWrite(v);
    RegLog("borra %s canal %d (%d líneas)", serial.c_str(), fs + 1, (int)v.size());
}

// ------------------------------------------------------------------ dispositivo
// Estado compartido de una tarjeta AJA. La tarjeta no se reserva: varios programas pueden usarla
// a la vez, cada uno con sus frame stores y sus tomas (modo multiformato).
struct AjaDevice {
    ULWord index = 0;
    std::string model, serial, label;
    std::mutex mtx;
    CNTV2Card card;            // para consultas (bajo mtx)
    int users = 0;
    NTV2TaskMode savedTasks = NTV2_TASK_MODE_INVALID;
    bool changedTasks = false;
    std::vector<bool> fsUsed;  // frame stores en uso por Rotato
    bool bidir = false, multiFormat = false, dualLink = false, levelConv = false, twelveG = false;

    // Otro programa ha reservado la tarjeta en exclusiva (lo hacen algunos programas que no la comparten).
    bool ReservedByOther() {
        ULWord app = 0;
        int32_t pid = 0;
        if (!card.IsOpen() || !card.GetStreamingApplication(app, pid)) return false;
        return pid != 0 && pid != (int32_t)AJAProcess::GetPid();
    }

    // Frame stores que está usando otro programa (con AutoCirculate en marcha). Bajo mtx.
    std::vector<bool> ForeignFrameStores() {
        std::vector<bool> f(fsUsed.size(), false);
        for (size_t i = 0; i < fsUsed.size(); ++i) {
            if (fsUsed[i]) continue;
            AUTOCIRCULATE_STATUS s;
            if (card.AutoCirculateGetStatus(NTV2Channel(i), s) && !s.IsStopped()) {
                f[i] = true;
                static int logged[16] = {};  // sin llenar el diario: una vez por canal y estado
                if (i < 16 && logged[i] != (int)s.GetState() + 1) {
                    logged[i] = (int)s.GetState() + 1;
                    RegLog("canal %d en marcha y no es nuestro (estado %d)", (int)i + 1, (int)s.GetState());
                }
            }
        }
        return f;
    }

    // Primera toma que usa Rotato: modo multiformato y servicios de AJA en modo OEM (que no
    // reconfiguren la tarjeta por su cuenta), como hacen los programas que la comparten.
    bool Use(std::string& err) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!card.IsOpen()) { err = "la tarjeta AJA no responde"; return false; }
        if (ReservedByOther()) { err = "otro programa ha reservado la tarjeta AJA en exclusiva"; return false; }
        if (users == 0) {
            changedTasks = false;
            if (card.GetTaskMode(savedTasks) && savedTasks == NTV2_STANDARD_TASKS) {
                card.SetTaskMode(NTV2_OEM_TASKS);
                changedTasks = true;
                RegLine l;
                l.pid = MyPid(); l.serial = serial; l.tasks = (int)savedTasks;
                RegAdd(l);
            }
            if (multiFormat) card.SetMultiFormatMode(true);
        }
        ++users;
        return true;
    }

    // Última toma que deja de usar: si cambiamos el modo de los servicios y nadie más usa la
    // tarjeta, se deja como estaba.
    void Unuse() {
        std::lock_guard<std::mutex> lk(mtx);
        if (users <= 0 || --users > 0) return;
        if (!changedTasks) return;
        auto foreign = ForeignFrameStores();
        if (std::find(foreign.begin(), foreign.end(), true) == foreign.end()) card.SetTaskMode(savedTasks);
        changedTasks = false;
        RegRemove(serial, -1);
    }

    // Frame store libre (ni nuestro ni de otro programa), a ser posible el del mismo número que
    // la toma. 'exact': solo ese (el 4K por 12G necesita el frame store de su toma).
    int AllocFrameStore(int preferred, bool exact, bool output) {
        std::lock_guard<std::mutex> lk(mtx);
        auto foreign = ForeignFrameStores();
        auto free = [&](int i) { return i >= 0 && i < (int)fsUsed.size() && !fsUsed[i] && !foreign[i]; };
        int got = -1;
        if (free(preferred)) got = preferred;
        else if (!exact)
            for (int i = 0; i < (int)fsUsed.size() && got < 0; ++i)
                if (free(i)) got = i;
        if (got < 0) return -1;
        fsUsed[got] = true;
        RegLine l;
        l.pid = MyPid(); l.serial = serial; l.fs = got; l.spigot = preferred; l.out = output ? 1 : 0;
        RegAdd(l);
        return got;
    }

    void FreeFrameStore(int fs) {
        std::lock_guard<std::mutex> lk(mtx);
        if (fs >= 0 && fs < (int)fsUsed.size()) fsUsed[fs] = false;
        RegRemove(serial, fs);
    }
};

// Cada hilo de captura o salida abre su propia instancia de la tarjeta.
bool OpenCard(const AjaDevice& d, CNTV2Card& card) { return CNTV2DeviceScanner::GetDeviceAtIndex(d.index, card); }

enum class Kind { Sdi, Hdmi };

// ------------------------------------------------------------------ captura
class AjaCapture final : public ICapture {
public:
    AjaCapture(std::shared_ptr<AjaDevice> dev, Kind kind, int spigot, bool tenBit)
        : dev_(std::move(dev)), kind_(kind), spigot_(spigot), ten_(tenBit) {}
    ~AjaCapture() override { Stop(); }

    bool Start(std::string& err) override {
        if (!dev_->Use(err)) return false;
        acquired_ = true;
        fs_ = dev_->AllocFrameStore(spigot_, false, false);
        if (fs_ < 0) {
            err = "no quedan canales libres en la tarjeta AJA (los usan otros programas)";
            return false;
        }
        quit_ = false;
        th_ = std::thread([this] { Run(); });
        return true;
    }

    void Stop() override {
        quit_ = true;
        if (th_.joinable()) th_.join();
        if (fs_ >= 0) { dev_->FreeFrameStore(fs_); fs_ = -1; }
        if (acquired_) { dev_->Unuse(); acquired_ = false; }
    }

    CaptureStatus GetStatus() override {
        std::lock_guard<std::mutex> lk(mtx_);
        return status_;
    }

    uint64_t WithLatestFrame(uint64_t lastSeq, const FrameFn& f) override {
        std::lock_guard<std::mutex> lk(mtx_);
        if (seq_ != lastSeq && !buf_.empty()) f(buf_.data(), w_, h_, rb_, interlaced_, fmt_);
        return seq_;
    }
    bool TenBit() const override { return ten_; }
    void Retain() override { ++ref_; }
    void Drop() override {
        if (--ref_ == 0) delete this;
    }

private:
    NTV2InputSource Source() const {
        return ::NTV2ChannelToInputSource(NTV2Channel(spigot_), kind_ == Kind::Hdmi ? NTV2_IOKINDS_HDMI : NTV2_IOKINDS_SDI);
    }

    // RGB 4:4:4 en la entrada? SDI: por el VPID; HDMI: por el espacio de color que informa la tarjeta.
    bool InputIsRGB(CNTV2Card& card) {
        if (kind_ == Kind::Hdmi) {
            NTV2LHIHDMIColorSpace cs = NTV2_LHIHDMIColorSpaceYCbCr;
            card.GetHDMIInputColor(cs, NTV2Channel(spigot_));
            return cs == NTV2_LHIHDMIColorSpaceRGB;
        }
        ULWord a = 0, b = 0;
        if (!card.GetVPIDValidA(NTV2Channel(spigot_)) || !card.ReadSDIInVPID(NTV2Channel(spigot_), a, b)) return false;
        return CNTV2VPID(a).IsRGBSampling();
    }

    void Unroute(CNTV2Card& card) {
        const NTV2Channel fs = NTV2Channel(fs_);
        card.AutoCirculateStop(fs);
        card.Disconnect(::GetFrameStoreInputXptFromChannel(fs));
        if (routedDL_) {
            card.Disconnect(::GetDLInInputXptFromChannel(fs, false));
            card.Disconnect(::GetDLInInputXptFromChannel(fs, true));
            routedDL_ = false;
        }
        running_ = false;
    }

    // Configura el frame store para el formato detectado y lo conecta a la toma.
    bool Configure(CNTV2Card& card, NTV2VideoFormat detected, std::string& note) {
        const NTV2Channel fs = NTV2Channel(fs_), sp = NTV2Channel(spigot_);
        Unroute(card);
        NTV2VideoFormat vf = detected;
        if (kind_ == Kind::Sdi && ::IsVideoFormatB(vf) && dev_->levelConv) {
            card.SetSDIInLevelBtoLevelAConversion(UWord(spigot_), true);
            vf = LevelA(vf);
        } else if (kind_ == Kind::Sdi && dev_->levelConv) {
            card.SetSDIInLevelBtoLevelAConversion(UWord(spigot_), false);
        }
        const bool uhd = Is4K(vf);
        if (uhd) {  // por 12G el frame store usa el formato UHD "TSI" (3840x2160), no el de cuatro cuadrantes
            NTV2VideoFormat tsi = FormatFromKey(KeyFromFormat(vf));
            if (tsi != NTV2_FORMAT_UNKNOWN) vf = tsi;
        }
        if (uhd && (kind_ != Kind::Sdi || !dev_->twelveG)) {
            note = "Llega 4K y esta toma no puede capturarlo: Rotato captura 4K por una sola toma 12G-SDI "
                   "(Kona 5, Corvid 44 12G...). Saca la señal en 1080.";
            return false;
        }
        if (uhd && fs_ != spigot_) {
            note = "Llega 4K, pero el canal de esta toma lo está usando otro programa.";
            return false;
        }
        const bool rgb = InputIsRGB(card);
        NTV2PixelFormat pf = rgb ? NTV2_FBF_10BIT_DPX : ten_ ? NTV2_FBF_10BIT_YCBCR : NTV2_FBF_8BIT_YCBCR;
        if (rgb && kind_ == Kind::Sdi && !dev_->dualLink) {
            note = "Llega RGB 4:4:4 y esta tarjeta AJA no puede capturarlo: pon el origen en YUV 4:2:2.";
            pf = ten_ ? NTV2_FBF_10BIT_YCBCR : NTV2_FBF_8BIT_YCBCR;
        }
        if (!card.features().CanDoFrameBufferFormat(pf)) {
            note = "Esta tarjeta AJA no admite el formato de captura necesario.";
            return false;
        }
        card.EnableChannel(fs);
        card.SetMode(fs, NTV2_MODE_CAPTURE);
        card.SetVideoFormat(vf, false, false, fs);
        if (dev_->twelveG) card.SetTsiFrameEnable(uhd, fs);  // 4K: multiplexado TSI integrado en el frame store
        card.SetVANCMode(NTV2_VANCMODE_OFF, fs);
        card.SetFrameBufferFormat(fs, pf);
        card.EnableInputInterrupt(fs);
        card.SubscribeInputVerticalEvent(fs);

        bool ok = true;
        const NTV2InputXptID fbIn = ::GetFrameStoreInputXptFromChannel(fs);
        if (kind_ == Kind::Sdi && rgb && pf == NTV2_FBF_10BIT_DPX) {
            // RGB 4:4:4 por SDI: dos flujos de datos que une el widget dual link.
            ok &= card.Connect(::GetDLInInputXptFromChannel(fs, false), ::GetSDIInputOutputXptFromChannel(sp, false));
            ok &= card.Connect(::GetDLInInputXptFromChannel(fs, true), ::GetSDIInputOutputXptFromChannel(sp, true));
            ok &= card.Connect(fbIn, ::GetDLInOutputXptFromChannel(fs));
            routedDL_ = true;
        } else {
            ok &= card.Connect(fbIn, ::GetInputSourceOutputXpt(Source(), false, rgb && pf == NTV2_FBF_10BIT_DPX));
        }
        if (!ok) { note = "No se pudo enrutar la entrada en la tarjeta AJA."; return false; }

        NTV2FormatDescriptor fd(vf, pf);
        w_new_ = (int)fd.GetRasterWidth();
        h_new_ = (int)fd.GetRasterHeight();
        rb_new_ = (int)fd.GetBytesPerRow();
        fmt_new_ = pf == NTV2_FBF_10BIT_DPX ? 3 : pf == NTV2_FBF_10BIT_YCBCR ? 1 : 0;
        host_.Allocate(fd.GetVideoWriteSize(), true);

        card.AutoCirculateStop(fs);
        if (!card.AutoCirculateInitForInput(fs, 3) || !card.AutoCirculateStart(fs)) {
            note = "La tarjeta AJA no pudo empezar a capturar.";
            return false;
        }
        running_ = true;

        std::lock_guard<std::mutex> lk(mtx_);
        status_.modeName = FormatName(detected);
        status_.modeKey = KeyFromFormat(detected);
        status_.fps = Fps(vf);
        status_.interlaced = !::IsProgressivePicture(vf);
        status_.sampling = rgb ? "RGB 4:4:4" : "YUV 4:2:2";
        status_.signalBits = kind_ == Kind::Sdi ? 10 : 0;
        return true;
    }

    void Run() {
        CNTV2Card card;
        if (!OpenCard(*dev_, card)) {
            std::lock_guard<std::mutex> lk(mtx_);
            status_.note = "No se pudo abrir la tarjeta AJA.";
            return;
        }
        const NTV2Channel fs = NTV2Channel(fs_);
        if (kind_ == Kind::Sdi && dev_->bidir) {
            card.SetSDITransmitEnable(NTV2Channel(spigot_), false);  // la toma SDI, como entrada
            card.WaitForOutputVerticalInterrupt(NTV2_CHANNEL1, 4);    // que el receptor se enganche
        }
        NTV2VideoFormat current = NTV2_FORMAT_UNKNOWN;
        AUTOCIRCULATE_TRANSFER xfer;
        while (!quit_) {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                status_.callbacks++;
            }
            const NTV2VideoFormat detected = card.GetInputVideoFormat(Source(), false);
            if (detected == NTV2_FORMAT_UNKNOWN) {
                if (running_) Unroute(card);
                current = NTV2_FORMAT_UNKNOWN;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    status_.signal = false;
                    repeats_.Reset(status_);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (detected != current) {
                std::string note;
                bool ok = Configure(card, detected, note);
                current = detected;
                std::lock_guard<std::mutex> lk(mtx_);
                status_.note = note;
                if (!ok) status_.signal = false;
            }
            if (!running_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            AUTOCIRCULATE_STATUS acs;
            card.AutoCirculateGetStatus(fs, acs);
            if (!(acs.IsRunning() && acs.HasAvailableInputFrame())) {
                card.WaitForInputVerticalInterrupt(fs);
                continue;
            }
            xfer.SetVideoBuffer((ULWord*)host_.GetHostPointer(), (ULWord)host_.GetByteCount());
            if (!card.AutoCirculateTransfer(fs, xfer)) continue;
            Publish();
        }
        if (running_) Unroute(card);
        card.DisableChannel(fs);
    }

    void Publish() {
        const uint8_t* p = (const uint8_t*)host_.GetHostPointer();
        FrameLevels fl;
        bool due;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            due = LevelTracker::Due(status_.frames);
        }
        if (due) fl = AnalyzeFrame(p, w_new_, h_new_, rb_new_, fmt_new_);
        const uint64_t fp = FrameFingerprint(p, rb_new_, h_new_);
        std::lock_guard<std::mutex> lk(mtx_);
        levels_.Apply(fmt_new_, due ? &fl : nullptr, status_);
        repeats_.Add(fp, status_);
        w_ = w_new_; h_ = h_new_; rb_ = rb_new_; fmt_ = fmt_new_;
        interlaced_ = status_.interlaced;
        buf_.assign(p, p + (size_t)rb_ * h_);
        ++seq_;
        status_.signal = true;
        status_.frames++;
    }

    std::shared_ptr<AjaDevice> dev_;
    Kind kind_;
    int spigot_;
    bool ten_;
    std::atomic<int> ref_{1};
    std::atomic<bool> quit_{false};
    std::thread th_;
    bool acquired_ = false;
    int fs_ = -1;
    bool running_ = false, routedDL_ = false;
    NTV2Buffer host_;
    int w_new_ = 0, h_new_ = 0, rb_new_ = 0, fmt_new_ = 1;

    std::mutex mtx_;
    std::vector<uint8_t> buf_;
    int w_ = 0, h_ = 0, rb_ = 0, fmt_ = 1;
    bool interlaced_ = false;
    uint64_t seq_ = 0;
    CaptureStatus status_;
    LevelTracker levels_;
    RepeatTracker repeats_;
};

// ------------------------------------------------------------------ salida
class AjaPlayout final : public IPlayout {
public:
    AjaPlayout(std::shared_ptr<AjaDevice> dev, int spigot) : dev_(std::move(dev)), spigot_(spigot) {}
    ~AjaPlayout() override { Stop(); }

    bool Start(const std::string& modeKey, int preroll, bool tenBit, RenderFn render, std::string& err) override {
        render_ = std::move(render);
        const NTV2VideoFormat vf = FormatFromKey(modeKey);
        if (vf == NTV2_FORMAT_UNKNOWN) { err = "la salida AJA no admite ese formato"; return false; }
        const bool uhd = Is4K(vf);
        if (uhd && !dev_->twelveG) { err = "esta toma AJA no saca 4K por un solo cable (hace falta 12G-SDI)"; return false; }
        if (!dev_->Use(err)) return false;
        acquired_ = true;
        if (!OpenCard(*dev_, card_)) { err = "no se pudo abrir la tarjeta AJA"; return false; }
        if (!card_.features().CanDoVideoFormat(vf)) { err = "la salida AJA no admite ese formato"; return false; }
        fs_ = dev_->AllocFrameStore(spigot_, uhd, true);
        if (fs_ < 0) {
            err = uhd ? "el canal 4K de esta toma lo está usando otro programa"
                      : "no quedan canales libres en la tarjeta AJA (los usan otros programas)";
            return false;
        }
        const NTV2Channel fs = NTV2Channel(fs_), sp = NTV2Channel(spigot_);
        const NTV2PixelFormat pf = tenBit ? NTV2_FBF_10BIT_YCBCR : NTV2_FBF_8BIT_YCBCR;

        if (dev_->bidir) card_.SetSDITransmitEnable(sp, true);  // la toma SDI, como salida
        card_.EnableChannel(fs);
        card_.SetMode(fs, NTV2_MODE_DISPLAY);
        card_.SetVideoFormat(vf, false, false, fs);
        if (dev_->twelveG) card_.SetTsiFrameEnable(uhd, fs);  // 4K: multiplexado TSI integrado
        card_.SetVANCMode(NTV2_VANCMODE_OFF, fs);
        card_.SetFrameBufferFormat(fs, pf);
        card_.SubscribeOutputVerticalEvent(fs);
        if (!card_.Connect(::GetSDIOutputInputXpt(sp, false), ::GetFrameStoreOutputXptFromChannel(fs, false, false))) {
            err = "no se pudo enrutar la salida en la tarjeta AJA";
            return false;
        }
        card_.SetSDIOutputStandard(UWord(spigot_), ::GetNTV2StandardFromVideoFormat(vf));
        // Referencia: la entrada de referencia si tiene señal (genlock). Si no, se deja como esté:
        // la referencia es de toda la tarjeta y otro programa puede estar usándola.
        if (card_.GetReferenceVideoFormat() != NTV2_FORMAT_UNKNOWN) card_.SetReference(NTV2_REFERENCE_EXTERNAL);

        NTV2FormatDescriptor fd(vf, pf);
        w_ = (int)fd.GetRasterWidth();
        h_ = (int)fd.GetRasterHeight();
        rb_ = (int)fd.GetBytesPerRow();
        host_.Allocate(fd.GetVideoWriteSize(), true);
        modeName_ = FormatName(vf);
        preroll_ = std::max(1, preroll);

        card_.AutoCirculateStop(fs);
        if (!card_.AutoCirculateInitForOutput(fs, UWord(preroll_ + 1))) {
            err = "la tarjeta AJA no pudo preparar la salida";
            return false;
        }
        quit_ = false;
        th_ = std::thread([this] { Run(); });
        return true;
    }

    void Stop() override {
        quit_ = true;
        if (th_.joinable()) th_.join();
        if (fs_ >= 0) {
            const NTV2Channel fs = NTV2Channel(fs_);
            card_.AutoCirculateStop(fs);
            card_.Disconnect(::GetSDIOutputInputXpt(NTV2Channel(spigot_), false));
            card_.DisableChannel(fs);
            dev_->FreeFrameStore(fs_);
            fs_ = -1;
        }
        if (acquired_) { dev_->Unuse(); acquired_ = false; }
    }

    int Width() const override { return w_; }
    int Height() const override { return h_; }
    std::string ModeName() const override { return modeName_; }
    uint64_t Late() const override { return 0; }
    uint64_t Dropped() const override { return dropped_; }
    double LastRenderMs() const override { return lastRenderMs_; }
    void Retain() override { ++ref_; }
    void Drop() override {
        if (--ref_ == 0) delete this;
    }

private:
    // Cada vez que la tarjeta tiene un hueco, se compone un fotograma y se le pasa. Con
    // 'preroll' fotogramas en cola, la latencia es la misma que en DeckLink.
    void Run() {
        const NTV2Channel fs = NTV2Channel(fs_);
        AUTOCIRCULATE_TRANSFER xfer;
        int sent = 0;
        bool started = false;
        while (!quit_) {
            AUTOCIRCULATE_STATUS acs;
            card_.AutoCirculateGetStatus(fs, acs);
            dropped_ = acs.GetDroppedFrameCount();
            if (!acs.CanAcceptMoreOutputFrames()) {
                card_.WaitForOutputVerticalInterrupt(fs);
                continue;
            }
            auto t0 = std::chrono::steady_clock::now();
            if (render_) render_((uint8_t*)host_.GetHostPointer(), rb_);
            lastRenderMs_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            xfer.SetVideoBuffer((ULWord*)host_.GetHostPointer(), (ULWord)host_.GetByteCount());
            if (card_.AutoCirculateTransfer(fs, xfer)) ++sent;
            if (!started && sent >= preroll_) {
                card_.AutoCirculateStart(fs);
                started = true;
            }
        }
    }

    std::shared_ptr<AjaDevice> dev_;
    int spigot_;
    CNTV2Card card_;
    RenderFn render_;
    std::atomic<int> ref_{1};
    std::atomic<bool> quit_{false};
    std::thread th_;
    bool acquired_ = false;
    int fs_ = -1, preroll_ = 2;
    NTV2Buffer host_;
    int w_ = 0, h_ = 0, rb_ = 0;
    std::string modeName_;
    std::atomic<uint64_t> dropped_{0};
    std::atomic<double> lastRenderMs_{0};
};

// ------------------------------------------------------------------ conector
class AjaConnector final : public IConnector {
public:
    AjaConnector(std::shared_ptr<AjaDevice> dev, Kind kind, int spigot, bool in, bool out, std::string name,
                 std::string idSuffix)
        : dev_(std::move(dev)), kind_(kind), spigot_(spigot), in_(in), out_(out), name_(std::move(name)),
          id_("aja:" + dev_->serial + ":" + idSuffix) {}

    std::string Id() const override { return id_; }

    DeviceInfo Query() override {
        DeviceInfo d;
        d.vendor = "AJA";
        d.name = name_;
        d.model = dev_->model;
        d.hasInput = in_;
        d.hasOutput = out_;
        if (in_ && out_) d.duplex = "half duplex";  // SDI bidireccional: entrada o salida, no ambas
        std::lock_guard<std::mutex> lk(dev_->mtx);
        d.statusOk = dev_->card.IsOpen();
        if (!d.statusOk) return d;
        if (dev_->ReservedByOther()) d.busyCapture = d.busyPlayback = true;
        else if (UsedByOther()) d.busyCapture = d.busyPlayback = true;
        if (in_) {
            bool transmitting = false;
            if (kind_ == Kind::Sdi && dev_->bidir) dev_->card.GetSDITransmitEnable(NTV2Channel(spigot_), transmitting);
            if (!transmitting) {
                const NTV2InputSource src = ::NTV2ChannelToInputSource(
                    NTV2Channel(spigot_), kind_ == Kind::Hdmi ? NTV2_IOKINDS_HDMI : NTV2_IOKINDS_SDI);
                const NTV2VideoFormat vf = dev_->card.GetInputVideoFormat(src, false);
                d.signalKnown = true;
                d.signalLocked = vf != NTV2_FORMAT_UNKNOWN;
                if (d.signalLocked) d.detectedMode = FormatName(vf);
            }
        }
        return d;
    }

    ICapture* CreateCapture(int, const std::string&, bool tenBit) override {
        return in_ ? new AjaCapture(dev_, kind_, spigot_, tenBit) : nullptr;
    }

    IPlayout* CreatePlayout() override { return out_ ? new AjaPlayout(dev_, spigot_) : nullptr; }

    std::string OutputModeWhyNot(const std::string& key) override {
        const NTV2VideoFormat vf = FormatFromKey(key);
        if (!Is4K(vf)) return "";
        if (kind_ != Kind::Sdi) return "Esta toma no saca 4K.";
        if (dev_->twelveG) return "";
        if (dev_->model.find("KONA5") != std::string::npos || dev_->model.find("Kona5") != std::string::npos ||
            dev_->model.find("KONA 5") != std::string::npos)
            return "Con el firmware 4K de la Kona 5 no se puede sacar 4K por un cable en esta toma. "
                   "Con el firmware 8K (AJA Control Panel > Firmware) sale por cualquier SDI.";
        return "Esta tarjeta AJA, con su firmware actual, no saca 4K por un solo cable (12G-SDI).";
    }

    bool OutputMode(const std::string& key, VideoMode& out) override {
        if (!out_) return false;
        const NTV2VideoFormat vf = FormatFromKey(key);
        if (vf == NTV2_FORMAT_UNKNOWN) return false;
        if (Is4K(vf) && (!dev_->twelveG || kind_ != Kind::Sdi)) return false;
        {
            std::lock_guard<std::mutex> lk(dev_->mtx);
            if (!dev_->card.IsOpen() || !dev_->card.features().CanDoVideoFormat(vf)) return false;
        }
        NTV2FormatDescriptor fd(vf, NTV2_FBF_10BIT_YCBCR);
        out.key = key;
        out.name = FormatName(vf);
        out.w = (int)fd.GetRasterWidth();
        out.h = (int)fd.GetRasterHeight();
        out.fps = Fps(vf);
        out.interlaced = !::IsProgressivePicture(vf);
        return true;
    }

private:
    // ¿Otro programa está usando esta toma? Se mira qué frame stores de otros programas están en
    // marcha y si están conectados a ella. Bajo dev_->mtx.
    bool UsedByOther() {
        CNTV2Card& card = dev_->card;
        auto foreign = dev_->ForeignFrameStores();
        const NTV2Channel sp = NTV2Channel(spigot_);
        const NTV2InputSource src = ::NTV2ChannelToInputSource(sp, kind_ == Kind::Hdmi ? NTV2_IOKINDS_HDMI : NTV2_IOKINDS_SDI);
        NTV2OutputXptID sdiOutFrom = NTV2_XptBlack;
        if (out_) card.GetConnectedOutput(::GetSDIOutputInputXpt(sp, false), sdiOutFrom);
        for (size_t i = 0; i < foreign.size(); ++i) {
            if (!foreign[i]) continue;
            const NTV2Channel fs = NTV2Channel(i);
            NTV2Mode mode = NTV2_MODE_INVALID;
            card.GetMode(fs, mode);
            if (in_ && mode == NTV2_MODE_CAPTURE) {
                NTV2OutputXptID from = NTV2_XptBlack;
                card.GetConnectedOutput(::GetFrameStoreInputXptFromChannel(fs), from);
                if (from == ::GetInputSourceOutputXpt(src, false, false) || from == ::GetInputSourceOutputXpt(src, false, true))
                    return true;
                if (kind_ == Kind::Sdi && from == ::GetDLInOutputXptFromChannel(fs)) {
                    NTV2OutputXptID dl = NTV2_XptBlack;
                    card.GetConnectedOutput(::GetDLInInputXptFromChannel(fs, false), dl);
                    if (dl == ::GetSDIInputOutputXptFromChannel(sp, false)) return true;
                }
            }
            if (out_ && mode == NTV2_MODE_DISPLAY &&
                (sdiOutFrom == ::GetFrameStoreOutputXptFromChannel(fs, false, false) ||
                 sdiOutFrom == ::GetFrameStoreOutputXptFromChannel(fs, true, false) ||
                 sdiOutFrom == ::GetFrameStoreOutputXptFromChannel(fs, false, true)))
                return true;
        }
        return false;
    }

    std::shared_ptr<AjaDevice> dev_;
    Kind kind_;
    int spigot_;
    bool in_, out_;
    std::string name_, id_;
};

}  // namespace

// Canales huérfanos: AutoCirculate en marcha sin nadie que los atienda. El driver de AJA no los
// para cuando muere el programa que los abrió (el de Blackmagic, sí). Se reconocen sin saber de
// quién eran: en ~0,25 s no avanza ningún fotograma procesado y sí los descartados (la captura
// se llena; la salida repite). Un programa vivo, capturando o sacando señal, siempre procesa.
// Se paran: salida desconectada de su toma (negro), captura desconectada, canal libre.
int ReclaimOrphans(CNTV2Card& c, const std::string& serial) {
    const UWord n = (UWord)c.features().GetNumFrameStores();
    std::vector<AUTOCIRCULATE_STATUS> a(n), b(n);
    std::vector<bool> ok(n, false);
    for (UWord i = 0; i < n; ++i) ok[i] = c.AutoCirculateGetStatus(NTV2Channel(i), a[i]) && a[i].GetState() == NTV2_AUTOCIRCULATE_RUNNING;
    if (std::find(ok.begin(), ok.end(), true) == ok.end()) return 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    int count = 0;
    for (UWord i = 0; i < n; ++i) {
        if (!ok[i] || !c.AutoCirculateGetStatus(NTV2Channel(i), b[i])) continue;
        const long proc = (long)b[i].acFramesProcessed - (long)a[i].acFramesProcessed;
        const long drop = (long)b[i].acFramesDropped - (long)a[i].acFramesDropped;
        const bool orphan = b[i].GetState() == NTV2_AUTOCIRCULATE_RUNNING && proc == 0 && drop > 0;
        RegLog("huérfanos: %s canal %d %s procesados +%ld descartados +%ld -> %s", serial.c_str(), (int)i + 1,
               b[i].IsInput() ? "entrada" : "salida", proc, drop, orphan ? "huérfano, se para" : "atendido, se deja");
        if (!orphan) continue;
        const NTV2Channel fs = NTV2Channel(i);
        const bool input = b[i].IsInput();
        c.AutoCirculateStop(fs, true);
        AUTOCIRCULATE_STATUS after;
        c.AutoCirculateGetStatus(fs, after);
        if (!after.IsStopped()) c.AutoCirculateStop(fs);
        if (input) {
            c.Disconnect(::GetFrameStoreInputXptFromChannel(fs));
        } else {
            for (UWord s = 0; s < 8; ++s) {  // la toma SDI que lo sacaba, de vuelta a negro
                NTV2OutputXptID src = NTV2_XptBlack;
                const NTV2InputXptID dst = ::GetSDIOutputInputXpt(NTV2Channel(s), false);
                if (!c.GetConnectedOutput(dst, src)) continue;
                if (src == ::GetFrameStoreOutputXptFromChannel(fs, false, false) ||
                    src == ::GetFrameStoreOutputXptFromChannel(fs, true, false))
                    c.Disconnect(dst);
            }
        }
        c.DisableChannel(fs);
        c.AutoCirculateGetStatus(fs, after);
        RegLog("huérfanos: %s canal %d parado (estado %d)", serial.c_str(), (int)i + 1, (int)after.GetState());
        ++count;
    }
    return count;
}

int CleanStaleRegistry();

int ReclaimAllOrphans() {
    int n = 0;
    for (ULWord i = 0; i < 16; ++i) {
        CNTV2Card c;
        if (!CNTV2DeviceScanner::GetDeviceAtIndex(i, c)) break;
        if (!c.IsDeviceReady()) continue;
        std::string s;
        if (!c.GetSerialNumberString(s) || s.empty()) s = "idx" + std::to_string(i);
        n += ReclaimOrphans(c, s);
    }
    return n;
}

// Para los canales que dejó en marcha una copia de Rotato que ya no existe: salida a negro
// (se desconecta de la toma), captura parada, canal libre, y el modo de servicios como estaba.
int CleanStaleAja() {
    const int stale = CleanStaleRegistry();
    return stale + ReclaimAllOrphans();
}

int CleanStaleRegistry() {
    RegLock k;
    auto v = RegRead();
    if (v.empty()) return 0;
    std::vector<RegLine> keep;
    std::map<std::string, std::vector<RegLine>> dead;
    for (const RegLine& l : v) {
        const bool alive = PidAlive(l.pid);
        RegLog("limpieza: línea pid %ld %s canal %d %s -> %s", l.pid, l.serial.c_str(), l.fs + 1,
               l.fs < 0 ? "modo" : l.out ? "salida" : "entrada", alive ? "vivo, se deja" : "muerto, se para");
        if (alive) keep.push_back(l);
        else dead[l.serial].push_back(l);
    }
    if (dead.empty()) return 0;
    int n = 0;
    for (ULWord i = 0; i < 16 && !dead.empty(); ++i) {
        CNTV2Card c;
        if (!CNTV2DeviceScanner::GetDeviceAtIndex(i, c)) break;
        std::string s;
        if (!c.GetSerialNumberString(s) || s.empty()) s = "idx" + std::to_string(i);
        auto it = dead.find(s);
        if (it == dead.end()) continue;
        int tasks = -1;
        for (const RegLine& l : it->second) {
            if (l.fs < 0) { tasks = l.tasks; continue; }
            const NTV2Channel fs = NTV2Channel(l.fs);
            AUTOCIRCULATE_STATUS before, after;
            c.AutoCirculateGetStatus(fs, before);
            c.AutoCirculateStop(fs, true);  // abortar: sin esperar a un dueño que ya no existe
            c.AutoCirculateGetStatus(fs, after);
            if (!after.IsStopped()) {
                c.AutoCirculateStop(fs);
                c.AutoCirculateGetStatus(fs, after);
            }
            RegLog("limpieza: %s canal %d estado %d -> %d", s.c_str(), l.fs + 1, (int)before.GetState(), (int)after.GetState());
            if (l.out) c.Disconnect(::GetSDIOutputInputXpt(NTV2Channel(l.spigot), false));
            else c.Disconnect(::GetFrameStoreInputXptFromChannel(fs));
            c.DisableChannel(fs);
            ++n;
        }
        if (tasks >= 0) {
            bool running = false;
            for (UWord ch = 0; ch < (UWord)c.features().GetNumFrameStores(); ++ch) {
                AUTOCIRCULATE_STATUS st;
                if (c.AutoCirculateGetStatus(NTV2Channel(ch), st) && !st.IsStopped()) running = true;
            }
            if (!running) c.SetTaskMode(NTV2TaskMode(tasks));
        }
        dead.erase(it);
    }
    for (auto& [s, ls] : dead) RegLog("limpieza: tarjeta %s no encontrada (%d líneas)", s.c_str(), (int)ls.size());
    RegWrite(keep);  // lo de tarjetas que ya no están también se olvida
    return n;
}

// Autoprueba sin tarjeta: una línea de un proceso que no existe se borra; la nuestra se queda.
bool AjaRegistryTest() {
    RegLine dead, mine;
    dead.pid = 0x7FFFFFF0; dead.serial = "autoprueba"; dead.fs = 2; dead.spigot = 2; dead.out = 1;
    mine.pid = MyPid(); mine.serial = "autoprueba"; mine.fs = 3; mine.spigot = 3;
    RegAdd(dead);
    RegAdd(mine);
    CleanStaleAja();
    bool hasDead = false, hasMine = false;
    for (const RegLine& l : RegRead()) {
        if (l.serial != "autoprueba") continue;
        hasDead |= l.pid == dead.pid;
        hasMine |= l.pid == mine.pid && l.fs == 3;
    }
    RegRemove("autoprueba", 3);
    return !hasDead && hasMine;
}

void AjaLog(const char* text) { RegLog("%s", text); }

std::string EnumerateAja(ConnectorList& out) {
    CleanStaleAja();  // lo que dejó en marcha una copia de Rotato que murió sin pararlo
    std::string version;
    std::map<std::string, int> sameModel;
    for (ULWord i = 0; i < 16; ++i) {
        auto dev = std::make_shared<AjaDevice>();
        if (!CNTV2DeviceScanner::GetDeviceAtIndex(i, dev->card)) break;
        CNTV2Card& c = dev->card;
        if (!c.IsDeviceReady()) continue;
        dev->index = i;
        dev->model = ::NTV2DeviceIDToString(c.GetDeviceID(), true);
        if (!c.GetSerialNumberString(dev->serial) || dev->serial.empty()) dev->serial = "idx" + std::to_string(i);
        int n = ++sameModel[dev->model];
        dev->label = n > 1 ? dev->model + " (" + std::to_string(n) + ")" : dev->model;
        auto& f = c.features();
        dev->bidir = f.HasBiDirectionalSDI();
        dev->multiFormat = f.CanDoMultiFormat();
        dev->dualLink = f.CanDoDualLink();
        dev->levelConv = f.CanDo3GLevelConversion();
        dev->twelveG = f.CanDo12gRouting();
        dev->fsUsed.assign(f.GetNumFrameStores(), false);
        if (version.empty()) {
            UWord a = 0, b = 0, p = 0, bd = 0;
            if (c.GetDriverVersionComponents(a, b, p, bd))
                version = std::to_string(a) + "." + std::to_string(b) + "." + std::to_string(p);
        }

        // Tomas SDI: bidireccionales (entrada o salida) o separadas.
        for (int s = 0; s < 8; ++s) {
            const NTV2Channel ch = NTV2Channel(s);
            const bool canIn = f.CanDoCapture() && f.CanDoInputSource(::NTV2ChannelToInputSource(ch, NTV2_IOKINDS_SDI));
            const bool canOut = f.CanDoPlayback() && f.CanDoOutputDestination(::NTV2ChannelToOutputDestination(ch, NTV2_IOKINDS_SDI));
            const std::string num = std::to_string(s + 1);
            if (dev->bidir && canIn && canOut) {
                out.push_back(std::make_unique<AjaConnector>(dev, Kind::Sdi, s, true, true, dev->label + " · SDI " + num, "sdi" + num));
            } else {
                if (canIn)
                    out.push_back(std::make_unique<AjaConnector>(dev, Kind::Sdi, s, true, false, dev->label + " · SDI In " + num, "sdiin" + num));
                if (canOut)
                    out.push_back(std::make_unique<AjaConnector>(dev, Kind::Sdi, s, false, true, dev->label + " · SDI Out " + num, "sdiout" + num));
            }
        }
        // Entradas HDMI (Io 4K Plus, Kona HDMI, Io X3...).
        const int hdmiIn = f.CanDoCapture() ? f.GetNumHDMIVideoInputs() : 0;
        for (int s = 0; s < hdmiIn; ++s) {
            const std::string num = hdmiIn > 1 ? " " + std::to_string(s + 1) : "";
            out.push_back(std::make_unique<AjaConnector>(dev, Kind::Hdmi, s, true, false, dev->label + " · HDMI In" + num,
                                                         "hdmiin" + std::to_string(s + 1)));
        }
    }
    return version;
}

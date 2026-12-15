// Archivos como entrada (ver FileInput.h): conector, reproducción y DPX.
#include "FileInput.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "Platform.h"

namespace {
std::string Lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string Ext(const std::string& path) {
    const size_t d = path.find_last_of('.'), s = path.find_last_of("/\\");
    if (d == std::string::npos || (s != std::string::npos && d < s)) return "";
    return Lower(path.substr(d + 1));
}
}  // namespace

bool IsStillImageFile(const std::string& path) {
    const std::string e = Ext(path);
    return e == "png" || e == "jpg" || e == "jpeg" || e == "tif" || e == "tiff" || e == "dpx" || e == "exr";
}

bool IsMediaFile(const std::string& path) {
    const std::string e = Ext(path);
    return IsStillImageFile(path) || e == "mov" || e == "mp4" || e == "m4v" || e == "mxf" || e == "mkv";
}

const char* MediaFileExtensions() { return "mov, mp4, m4v, mxf, mkv, png, jpg, tif, dpx, exr"; }

std::string MediaFileName(const std::string& path) {
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

std::string FileConnectorId(const std::string& path) { return "file:" + path; }
bool IsFileConnectorId(const std::string& id) { return id.rfind("file:", 0) == 0; }
std::string FileConnectorPath(const std::string& id) { return IsFileConnectorId(id) ? id.substr(5) : std::string(); }

void PackV210Line(const uint16_t* y, const uint16_t* cb, const uint16_t* cr, int w, uint8_t* out) {
    auto put = [&](uint32_t v) {
        out[0] = (uint8_t)v; out[1] = (uint8_t)(v >> 8); out[2] = (uint8_t)(v >> 16); out[3] = (uint8_t)(v >> 24);
        out += 4;
    };
    auto Y = [&](int i) { return (uint32_t)(y[std::min(i, w - 1)] & 1023); };
    auto B = [&](int i) { return (uint32_t)(cb[std::min(i, (w + 1) / 2 - 1)] & 1023); };
    auto R = [&](int i) { return (uint32_t)(cr[std::min(i, (w + 1) / 2 - 1)] & 1023); };
    for (int x = 0; x < w; x += 6) {
        const int c = x / 2;
        put(B(c) | Y(x) << 10 | R(c) << 20);
        put(Y(x + 1) | B(c + 1) << 10 | Y(x + 2) << 20);
        put(R(c + 1) | Y(x + 3) << 10 | B(c + 2) << 20);
        put(Y(x + 4) | R(c + 2) << 10 | Y(x + 5) << 20);
    }
}

void PackR210VideoLine(const uint16_t* rgb, int w, int stride, uint8_t* out) {
    for (int x = 0; x < w; ++x) {
        const uint16_t* p = rgb + (size_t)x * stride;
        auto q = [](uint16_t v) { return (uint32_t)std::lround(64.0 + v / 65535.0 * 876.0); };
        const uint32_t v = q(p[0]) << 20 | q(p[1]) << 10 | q(p[2]);
        out[x * 4 + 0] = (uint8_t)(v >> 24); out[x * 4 + 1] = (uint8_t)(v >> 16);
        out[x * 4 + 2] = (uint8_t)(v >> 8);  out[x * 4 + 3] = (uint8_t)v;
    }
}

// ------------------------------------------------------------------ DPX
namespace {
class DpxDecoder final : public IFileDecoder {
public:
    bool Open(const std::string& path, std::string& err) override {
        FILE* f = plat::OpenFile(path, "rb");
        if (!f) { err = "no se puede abrir el archivo"; return false; }
        std::vector<uint8_t> h(2048);
        if (fread(h.data(), 1, h.size(), f) < 820) { fclose(f); err = "DPX demasiado corto"; return false; }
        const bool be = memcmp(h.data(), "SDPX", 4) == 0, le = memcmp(h.data(), "XPDS", 4) == 0;
        if (!be && !le) { fclose(f); err = "no es un DPX"; return false; }
        auto u32 = [&](int o) {
            const uint8_t* p = &h[o];
            return be ? (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3] : (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
        };
        auto u16 = [&](int o) { const uint8_t* p = &h[o]; return be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]); };
        const uint32_t dataOff = u32(4);
        w_ = (int)u32(772);
        h_ = (int)u32(776);
        const int desc = h[800], bits = h[803], packing = u16(804), enc = u16(806);
        if (w_ <= 0 || h_ <= 0 || w_ > 16384 || h_ > 16384) { fclose(f); err = "DPX con un tamaño no válido"; return false; }
        if (desc != 50 || bits != 10 || packing != 1 || enc != 0) {
            fclose(f);
            err = "solo DPX RGB de 10 bits sin comprimir (método A)";
            return false;
        }
        std::vector<uint8_t> raw((size_t)w_ * h_ * 4);
        fseek(f, (long)dataOff, SEEK_SET);
        const size_t got = fread(raw.data(), 1, raw.size(), f);
        fclose(f);
        if (got < raw.size()) { err = "DPX incompleto"; return false; }
        frame_.w = w_;
        frame_.h = h_;
        frame_.fmt = 2;  // r210: XX R G B en big-endian, los códigos tal cual
        frame_.rowBytes = ((w_ + 63) / 64) * 256;
        frame_.data.assign((size_t)frame_.rowBytes * h_, 0);
        for (int y = 0; y < h_; ++y)
            for (int x = 0; x < w_; ++x) {
                const uint8_t* p = &raw[((size_t)y * w_ + x) * 4];
                const uint32_t v = be ? (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3] : (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
                const uint32_t o = (v >> 2) & 0x3FFFFFFF;  // R G B en los 30 bits altos -> bajos
                uint8_t* d = &frame_.data[(size_t)y * frame_.rowBytes + (size_t)x * 4];
                d[0] = (uint8_t)(o >> 24); d[1] = (uint8_t)(o >> 16); d[2] = (uint8_t)(o >> 8); d[3] = (uint8_t)o;
            }
        return true;
    }
    bool IsStill() const override { return true; }
    double Fps() const override { return 0; }
    double Duration() const override { return 0; }
    int Width() const override { return w_; }
    int Height() const override { return h_; }
    bool Next(DecodedFrame& f) override {
        if (given_) return false;
        f = frame_;
        given_ = true;
        return true;
    }
    bool Seek(double) override { given_ = false; return true; }
    std::string Codec() const override { return "DPX 10 bits"; }

private:
    int w_ = 0, h_ = 0;
    DecodedFrame frame_;
    bool given_ = false;
};
}  // namespace

std::unique_ptr<IFileDecoder> CreateDpxDecoder() { return std::make_unique<DpxDecoder>(); }

std::unique_ptr<IFileDecoder> OpenMediaFile(const std::string& path, std::string& err) {
    if (!IsMediaFile(path)) { err = std::string("formato no admitido (") + MediaFileExtensions() + ")"; return nullptr; }
    std::unique_ptr<IFileDecoder> d = Ext(path) == "dpx" ? CreateDpxDecoder() : CreatePlatformDecoder();
    if (!d) { err = "este equipo no tiene con qué leer vídeo (faltan las librerías de FFmpeg junto a Rotato)"; return nullptr; }
    if (!d->Open(path, err)) return nullptr;
    return d;
}

// ------------------------------------------------------------------ reproducción
namespace {
using Clock = std::chrono::steady_clock;

class FileCapture final : public ICapture, public IFilePlayer {
public:
    FileCapture(std::string path, std::string label) : path_(std::move(path)), label_(std::move(label)) {}
    ~FileCapture() override { Stop(); }

    bool Start(std::string& err) override {
        dec_ = OpenMediaFile(path_, err);
        if (!dec_) return false;
        still_ = dec_->IsStill();
        dur_ = dec_->Duration();
        fps_ = dec_->Fps();
        stop_ = false;
        th_ = std::thread([this] { Run(); });
        return true;
    }
    void Stop() override {
        stop_ = true;
        if (th_.joinable()) th_.join();
    }
    CaptureStatus GetStatus() override {
        CaptureStatus s;
        std::lock_guard<std::mutex> lk(m_);
        s.signal = seq_ > 0;
        s.callbacks = callbacks_;
        s.frames = frames_;
        s.fps = fps_;
        if (latest_.w > 0) {
            char b[96];
            if (still_) snprintf(b, sizeof(b), "%dx%d · imagen", latest_.w, latest_.h);
            else snprintf(b, sizeof(b), "%dx%d · %.3g fps", latest_.w, latest_.h, fps_);
            s.modeName = b;
        }
        s.sampling = latest_.fmt == 2 ? "RGB 4:4:4" : "YUV 4:2:2";
        s.signalBits = latest_.fmt == 0 ? 8 : 10;
        s.note = dec_ ? dec_->Codec() : std::string();
        s.timecode = Timecode(pos_);
        return s;
    }
    uint64_t WithLatestFrame(uint64_t lastSeq, const FrameFn& f) override {
        std::lock_guard<std::mutex> lk(m_);
        if (seq_ > lastSeq && latest_.w > 0) f(latest_.data.data(), latest_.w, latest_.h, latest_.rowBytes, false, latest_.fmt);
        return seq_;
    }
    bool TenBit() const override { return true; }
    void Retain() override { ++refs_; }
    void Drop() override {
        if (--refs_ == 0) delete this;
    }

    bool IsStill() const override { return still_; }
    double Duration() const override { return dur_; }
    double Position() const override { return pos_; }
    double Fps() const override { return fps_; }
    bool Playing() const override { return playing_; }
    void SetPlaying(bool on) override { playing_ = on; }
    bool Loop() const override { return loop_; }
    void SetLoop(bool on) override { loop_ = on; }
    void Seek(double t) override { seekTo_ = std::clamp(t, 0.0, std::max(0.0, dur_)); }

private:
    std::string Timecode(double t) const {
        const double fr = fps_ > 0 ? fps_ : 25;
        const long n = (long)std::floor(t * fr + 1e-6);
        const int f = (int)(n % (long)std::lround(fr)), s = (int)(t) % 60, m = (int)(t / 60) % 60, h = (int)(t / 3600);
        char b[32];
        snprintf(b, sizeof(b), "%02d:%02d:%02d:%02d", h, m, s, f);
        return b;
    }
    void Publish(DecodedFrame& f) {
        std::lock_guard<std::mutex> lk(m_);
        std::swap(latest_, f);
        ++seq_;
        ++frames_;
        pos_ = latest_.pts;
    }
    void Tick() {
        std::lock_guard<std::mutex> lk(m_);
        ++callbacks_;
    }
    // Espera hasta 'until' (o hasta que pidan parar, ir a otro punto o pausar). false si se interrumpe.
    bool WaitUntil(Clock::time_point until) {
        while (Clock::now() < until) {
            if (stop_ || seekTo_ >= 0 || !playing_) return false;
            const auto left = until - Clock::now();
            std::this_thread::sleep_for(std::min<Clock::duration>(left, std::chrono::milliseconds(5)));
        }
        return true;
    }
    void Run() {
        DecodedFrame f;
        bool based = false;
        Clock::time_point baseWall;
        double basePts = 0;
        if (dec_->Next(f)) Publish(f);  // el primer fotograma, ya
        while (!stop_) {
            Tick();
            const double sk = seekTo_.exchange(-1);
            if (sk >= 0) {
                if (dec_->Seek(sk) && dec_->Next(f)) Publish(f);
                based = false;
                continue;
            }
            if (still_ || !playing_) {
                based = false;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (!dec_->Next(f)) {  // final del archivo
                if (loop_) dec_->Seek(0);
                else playing_ = false;
                based = false;
                continue;
            }
            const auto now = Clock::now();
            if (!based) { baseWall = now; basePts = f.pts; based = true; }
            const auto target = baseWall + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(f.pts - basePts));
            if (now - target > std::chrono::milliseconds(250)) { baseWall = now; basePts = f.pts; }  // va con retraso: se recoloca
            else if (!WaitUntil(target)) { based = false; if (seekTo_ < 0 && !stop_) Publish(f); continue; }
            Publish(f);
        }
    }

    std::string path_, label_;
    std::unique_ptr<IFileDecoder> dec_;
    std::thread th_;
    std::atomic<bool> stop_{false}, playing_{true}, loop_{true};
    std::atomic<double> seekTo_{-1};
    std::atomic<int> refs_{1};
    bool still_ = false;
    double dur_ = 0, fps_ = 0;
    mutable std::mutex m_;
    DecodedFrame latest_;
    uint64_t seq_ = 0, frames_ = 0, callbacks_ = 0;
    std::atomic<double> pos_{0};
};

class FileConnector final : public IConnector {
public:
    explicit FileConnector(std::string path) : path_(std::move(path)) {}
    std::string Id() const override { return FileConnectorId(path_); }
    DeviceInfo Query() override {
        DeviceInfo d;
        d.vendor = "Archivo";
        d.name = MediaFileName(path_);
        d.model = path_;
        d.hasInput = true;
        d.statusOk = true;
        FILE* f = plat::OpenFile(path_, "rb");
        d.signalKnown = true;
        d.signalLocked = f != nullptr;
        if (f) fclose(f);
        return d;
    }
    ICapture* CreateCapture(int, const std::string& label, bool) override { return new FileCapture(path_, label); }
    IPlayout* CreatePlayout() override { return nullptr; }
    bool OutputMode(const std::string&, VideoMode&) override { return false; }

private:
    std::string path_;
};
}  // namespace

std::unique_ptr<IConnector> CreateFileConnector(const std::string& path) { return std::make_unique<FileConnector>(path); }

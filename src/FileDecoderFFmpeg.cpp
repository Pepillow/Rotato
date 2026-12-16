// Decodificador de vídeo e imágenes con FFmpeg (Windows). Las librerías (LGPL, compilación "shared") van junto a
// Rotato.exe y se cargan al abrir el primer archivo: si no están, Rotato funciona igual sin archivos de vídeo.
// En Linux carga las del sistema (solo para las pruebas de desarrollo).
#include "FileInput.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {
struct Ff {
#define FF_FN(name) decltype(&::name) name = nullptr;
    FF_FN(avformat_open_input) FF_FN(avformat_find_stream_info) FF_FN(av_find_best_stream) FF_FN(av_read_frame)
    FF_FN(av_seek_frame) FF_FN(avformat_close_input)
    FF_FN(avcodec_find_decoder) FF_FN(avcodec_alloc_context3) FF_FN(avcodec_parameters_to_context) FF_FN(avcodec_open2)
    FF_FN(avcodec_send_packet) FF_FN(avcodec_receive_frame) FF_FN(avcodec_flush_buffers) FF_FN(avcodec_free_context)
    FF_FN(avcodec_profile_name) FF_FN(av_packet_alloc) FF_FN(av_packet_free) FF_FN(av_packet_unref)
    FF_FN(av_frame_alloc) FF_FN(av_frame_free) FF_FN(av_frame_unref) FF_FN(av_pix_fmt_desc_get)
    FF_FN(sws_getCachedContext) FF_FN(sws_scale) FF_FN(sws_freeContext) FF_FN(sws_setColorspaceDetails) FF_FN(sws_getCoefficients)
#undef FF_FN
    bool ok = false;
};

#ifdef _WIN32
// La DLL 'base' (p. ej. "avcodec") con su número de versión ("avcodec-61.dll"), en la carpeta ffmpeg junto al .exe
// (o junto al .exe, como en versiones anteriores). Sus dependencias se buscan en su misma carpeta.
void* LoadLib(const char* base) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring root(exe);
    root = root.substr(0, root.find_last_of(L"\\/") + 1);
    for (const std::wstring& dir : {root + L"ffmpeg\\", root}) {
        const std::wstring pat = dir + std::wstring(base, base + strlen(base)) + L"-*.dll";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        FindClose(h);
        if (void* lib = (void*)LoadLibraryExW((dir + fd.cFileName).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return lib;
    }
    return nullptr;
}
void* Sym(void* lib, const char* n) { return lib ? (void*)GetProcAddress((HMODULE)lib, n) : nullptr; }
#else
void* LoadLib(const char* base) {
    const std::string n = std::string("lib") + base + ".so";
    return dlopen(n.c_str(), RTLD_NOW | RTLD_GLOBAL);
}
void* Sym(void* lib, const char* n) { return lib ? dlsym(lib, n) : nullptr; }
#endif

const Ff& Lib() {
    static Ff f;
    static std::once_flag once;
    std::call_once(once, [] {
        void* u = LoadLib("avutil");
        LoadLib("swresample");
        void* c = LoadLib("avcodec");
        void* fm = LoadLib("avformat");
        void* s = LoadLib("swscale");
        bool ok = u && c && fm && s;
#define FF_GET(lib, name) f.name = (decltype(f.name))Sym(lib, #name); ok = ok && f.name;
        FF_GET(fm, avformat_open_input) FF_GET(fm, avformat_find_stream_info) FF_GET(fm, av_find_best_stream)
        FF_GET(fm, av_read_frame) FF_GET(fm, av_seek_frame) FF_GET(fm, avformat_close_input)
        FF_GET(c, avcodec_find_decoder) FF_GET(c, avcodec_alloc_context3) FF_GET(c, avcodec_parameters_to_context)
        FF_GET(c, avcodec_open2) FF_GET(c, avcodec_send_packet) FF_GET(c, avcodec_receive_frame) FF_GET(c, avcodec_flush_buffers)
        FF_GET(c, avcodec_free_context) FF_GET(c, avcodec_profile_name) FF_GET(c, av_packet_alloc) FF_GET(c, av_packet_free)
        FF_GET(c, av_packet_unref) FF_GET(u, av_frame_alloc) FF_GET(u, av_frame_free) FF_GET(u, av_frame_unref)
        FF_GET(u, av_pix_fmt_desc_get) FF_GET(s, sws_getCachedContext) FF_GET(s, sws_scale) FF_GET(s, sws_freeContext)
        FF_GET(s, sws_setColorspaceDetails) FF_GET(s, sws_getCoefficients)
#undef FF_GET
        f.ok = ok;
    });
    return f;
}

class FfDecoder final : public IFileDecoder {
public:
    ~FfDecoder() override {
        const Ff& f = Lib();
        if (sws_) f.sws_freeContext(sws_);
        if (frame_) f.av_frame_free(&frame_);
        if (pkt_) f.av_packet_free(&pkt_);
        if (cc_) f.avcodec_free_context(&cc_);
        if (fmt_) f.avformat_close_input(&fmt_);
    }
    bool Open(const std::string& path, std::string& err) override {
        const Ff& f = Lib();
        if (!f.ok) { err = "faltan las librerías de FFmpeg junto a Rotato"; return false; }
        still_ = IsStillImageFile(path);
        if (f.avformat_open_input(&fmt_, path.c_str(), nullptr, nullptr) < 0) { err = "no se puede abrir el archivo"; return false; }
        if (f.avformat_find_stream_info(fmt_, nullptr) < 0) { err = "no se entiende el archivo"; return false; }
        vs_ = f.av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vs_ < 0) { err = "el archivo no tiene vídeo"; return false; }
        AVStream* st = fmt_->streams[vs_];
        const AVCodec* codec = f.avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) { err = "códec de vídeo no admitido"; return false; }
        cc_ = f.avcodec_alloc_context3(codec);
        f.avcodec_parameters_to_context(cc_, st->codecpar);
        cc_->thread_count = 0;  // todos los núcleos
        cc_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        if (f.avcodec_open2(cc_, codec, nullptr) < 0) { err = "no se puede abrir el decodificador"; return false; }
        pkt_ = f.av_packet_alloc();
        frame_ = f.av_frame_alloc();
        tb_ = st->time_base.den ? (double)st->time_base.num / st->time_base.den : 0;
        const AVRational fr = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
        fps_ = fr.den ? (double)fr.num / fr.den : 0;
        start_ = st->start_time != AV_NOPTS_VALUE ? st->start_time * tb_ : 0;
        dur_ = fmt_->duration > 0 ? fmt_->duration / (double)AV_TIME_BASE : st->duration > 0 ? st->duration * tb_ : 0;
        w_ = cc_->width;
        h_ = cc_->height;
        const char* prof = f.avcodec_profile_name(cc_->codec_id, cc_->profile);
        const AVCodecID id = cc_->codec_id;
        codec_ = id == AV_CODEC_ID_PRORES ? "Apple ProRes" : id == AV_CODEC_ID_H264 ? "H.264" : id == AV_CODEC_ID_HEVC ? "HEVC"
               : codec->long_name ? codec->long_name : codec->name;
        if (prof && id != AV_CODEC_ID_PNG && id != AV_CODEC_ID_MJPEG) codec_ += std::string(" ") + prof;
        if (still_) {  // la imagen, una vez
            if (!Decode(still0_)) { err = "no se puede leer la imagen"; return false; }
            still0_.pts = 0;
        }
        return true;
    }
    bool IsStill() const override { return still_; }
    double Fps() const override { return fps_; }
    double Duration() const override { return dur_; }
    int Width() const override { return w_; }
    int Height() const override { return h_; }
    std::string Codec() const override { return codec_; }
    bool Next(DecodedFrame& out) override {
        if (still_) {
            if (stillGiven_) return false;
            out = still0_;
            stillGiven_ = true;
            return true;
        }
        while (Decode(out))
            if (out.pts >= skipUntil_) { skipUntil_ = -1e9; return true; }
        return false;
    }
    bool Seek(double t) override {
        if (still_) { stillGiven_ = false; return true; }
        const Ff& f = Lib();
        const int64_t ts = (int64_t)std::llround((t + start_) / std::max(tb_, 1e-9));
        if (f.av_seek_frame(fmt_, vs_, ts, AVSEEK_FLAG_BACKWARD) < 0) return false;
        f.avcodec_flush_buffers(cc_);
        eof_ = false;
        skipUntil_ = t - (fps_ > 0 ? 0.25 / fps_ : 0.001);
        return true;
    }

private:
    // El siguiente fotograma del decodificador, convertido
    bool Decode(DecodedFrame& out) {
        const Ff& f = Lib();
        for (;;) {
            const int r = f.avcodec_receive_frame(cc_, frame_);
            if (r == 0) {
                Convert(out);
                f.av_frame_unref(frame_);
                return true;
            }
            if (r == AVERROR_EOF) return false;
            if (r != AVERROR(EAGAIN)) return false;
            if (eof_) return false;
            const int rr = f.av_read_frame(fmt_, pkt_);
            if (rr < 0) {  // final: vaciar el decodificador
                eof_ = true;
                f.avcodec_send_packet(cc_, nullptr);
                continue;
            }
            if (pkt_->stream_index == vs_) f.avcodec_send_packet(cc_, pkt_);
            f.av_packet_unref(pkt_);
        }
    }
    void Convert(DecodedFrame& out) {
        const Ff& f = Lib();
        const int w = frame_->width, h = frame_->height;
        const int64_t ts = frame_->best_effort_timestamp != AV_NOPTS_VALUE ? frame_->best_effort_timestamp : frame_->pts;
        out.pts = ts != AV_NOPTS_VALUE ? ts * tb_ - start_ : 0;
        out.w = w;
        out.h = h;
        const AVPixelFormat src = (AVPixelFormat)frame_->format;
        const AVPixFmtDescriptor* d = f.av_pix_fmt_desc_get(src);
        const bool rgb = d && (d->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL));
        if (rgb && DirectRgb(src, out)) return;
        if (rgb) {  // RGB (PNG, TIFF; ProRes 4444 no: ese es YUV): a r210 con códigos de vídeo
            sws_ = f.sws_getCachedContext(sws_, w, h, src, w, h, AV_PIX_FMT_RGB48LE,
                                          SWS_POINT | SWS_ACCURATE_RND | SWS_BITEXACT | SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP,
                                          nullptr, nullptr, nullptr);
            buf16_.resize((size_t)w * 3 * h);
            uint8_t* dst[1] = {(uint8_t*)buf16_.data()};
            int ls[1] = {w * 6};
            f.sws_scale(sws_, frame_->data, frame_->linesize, 0, h, dst, ls);
            out.fmt = 2;
            out.rowBytes = ((w + 63) / 64) * 256;
            out.data.assign((size_t)out.rowBytes * h, 0);
            for (int y = 0; y < h; ++y) PackR210VideoLine(&buf16_[(size_t)y * w * 3], w, 3, &out.data[(size_t)y * out.rowBytes]);
            return;
        }
        // YUV: a 4:2:2 de 10 bits en rango de vídeo, sin cambiar de matriz, y a v210
        const bool full = frame_->color_range == AVCOL_RANGE_JPEG || src == AV_PIX_FMT_YUVJ420P || src == AV_PIX_FMT_YUVJ422P ||
                          src == AV_PIX_FMT_YUVJ444P;
        sws_ = f.sws_getCachedContext(sws_, w, h, src, w, h, AV_PIX_FMT_YUV422P10LE, SWS_BILINEAR | SWS_ACCURATE_RND, nullptr,
                                      nullptr, nullptr);
        const int cs = frame_->colorspace == AVCOL_SPC_BT470BG || frame_->colorspace == AVCOL_SPC_SMPTE170M ? SWS_CS_ITU601
                     : frame_->colorspace == AVCOL_SPC_BT2020_NCL ? SWS_CS_BT2020 : SWS_CS_ITU709;
        const int* tab = f.sws_getCoefficients(cs);
        f.sws_setColorspaceDetails(sws_, tab, full ? 1 : 0, tab, 0, 0, 1 << 16, 1 << 16);
        const int cw = (w + 1) / 2;
        y_.resize((size_t)w * h);
        cb_.resize((size_t)cw * h);
        cr_.resize((size_t)cw * h);
        uint8_t* dst[3] = {(uint8_t*)y_.data(), (uint8_t*)cb_.data(), (uint8_t*)cr_.data()};
        int ls[3] = {w * 2, cw * 2, cw * 2};
        f.sws_scale(sws_, frame_->data, frame_->linesize, 0, h, dst, ls);
        out.fmt = 1;
        out.rowBytes = ((w + 47) / 48) * 128;
        out.data.assign((size_t)out.rowBytes * h, 0);
        for (int y = 0; y < h; ++y)
            PackV210Line(&y_[(size_t)y * w], &cb_[(size_t)y * cw], &cr_[(size_t)y * cw], w, &out.data[(size_t)y * out.rowBytes]);
    }

    // RGB empaquetado de 8 o 16 bits: a mano, exacto (swscale redondea al pasar por YUV)
    bool DirectRgb(AVPixelFormat src, DecodedFrame& out) {
        int ch, bytes, order[3] = {0, 1, 2};
        bool be = false;
        switch (src) {
            case AV_PIX_FMT_RGB24: ch = 3; bytes = 1; break;
            case AV_PIX_FMT_BGR24: ch = 3; bytes = 1; order[0] = 2; order[2] = 0; break;
            case AV_PIX_FMT_RGBA: ch = 4; bytes = 1; break;
            case AV_PIX_FMT_BGRA: ch = 4; bytes = 1; order[0] = 2; order[2] = 0; break;
            case AV_PIX_FMT_RGB48LE: ch = 3; bytes = 2; break;
            case AV_PIX_FMT_RGB48BE: ch = 3; bytes = 2; be = true; break;
            case AV_PIX_FMT_RGBA64LE: ch = 4; bytes = 2; break;
            case AV_PIX_FMT_RGBA64BE: ch = 4; bytes = 2; be = true; break;
            default: return false;
        }
        const int w = frame_->width, h = frame_->height;
        buf16_.resize((size_t)w * 3);
        out.fmt = 2;
        out.rowBytes = ((w + 63) / 64) * 256;
        out.data.assign((size_t)out.rowBytes * h, 0);
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = frame_->data[0] + (ptrdiff_t)y * frame_->linesize[0];
            for (int x = 0; x < w; ++x)
                for (int k = 0; k < 3; ++k) {
                    const uint8_t* p = row + ((size_t)x * ch + order[k]) * bytes;
                    buf16_[(size_t)x * 3 + k] = bytes == 1 ? (uint16_t)(p[0] * 257) : be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]);
                }
            PackR210VideoLine(buf16_.data(), w, 3, &out.data[(size_t)y * out.rowBytes]);
        }
        return true;
    }

    AVFormatContext* fmt_ = nullptr;
    AVCodecContext* cc_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    SwsContext* sws_ = nullptr;
    int vs_ = -1, w_ = 0, h_ = 0;
    double tb_ = 0, fps_ = 0, dur_ = 0, start_ = 0, skipUntil_ = -1e9;
    bool eof_ = false, still_ = false, stillGiven_ = false;
    DecodedFrame still0_;
    std::string codec_;
    std::vector<uint16_t> buf16_, y_, cb_, cr_;
};
}  // namespace

std::unique_ptr<IFileDecoder> CreatePlatformDecoder() {
    if (!Lib().ok) return nullptr;
    return std::make_unique<FfDecoder>();
}

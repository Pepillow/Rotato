// Multiview de baja latencia: N entradas DeckLink -> composición en GPU -> salida DeckLink.
// Prototipo para Windows 11 + DeckLink Duo 2.
#include <windows.h>
#include <conio.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Compositor.h"
#include "Config.h"
#include "DeckLinkIO.h"

static const struct { const char* name; BMDDisplayMode mode; } kModes[] = {
    {"1080p23.98", bmdModeHD1080p2398}, {"1080p24", bmdModeHD1080p24},
    {"1080p25", bmdModeHD1080p25},      {"1080p29.97", bmdModeHD1080p2997},
    {"1080p30", bmdModeHD1080p30},      {"1080p50", bmdModeHD1080p50},
    {"1080p59.94", bmdModeHD1080p5994}, {"1080p60", bmdModeHD1080p6000},
    {"1080i50", bmdModeHD1080i50},      {"1080i59.94", bmdModeHD1080i5994},
    {"1080i60", bmdModeHD1080i6000},
    // Para tarjetas 12G-SDI (no la Duo 2):
    {"2160p23.98", bmdMode4K2160p2398}, {"2160p24", bmdMode4K2160p24},
    {"2160p25", bmdMode4K2160p25},      {"2160p29.97", bmdMode4K2160p2997},
    {"2160p30", bmdMode4K2160p30},      {"2160p50", bmdMode4K2160p50},
    {"2160p59.94", bmdMode4K2160p5994}, {"2160p60", bmdMode4K2160p60},
};

static std::string ExeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    size_t k = s.find_last_of("\\/");
    return k == std::string::npos ? "" : s.substr(0, k + 1);
}

static std::vector<IDeckLink*> EnumerateDevices() {
    std::vector<IDeckLink*> devs;
    IDeckLinkIterator* it = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator,
                                (void**)&it)))
        return devs;
    IDeckLink* dl = nullptr;
    while (it->Next(&dl) == S_OK) devs.push_back(dl);
    it->Release();
    return devs;
}

static void PrintDevices(const std::vector<IDeckLink*>& devs) {
    printf("Dispositivos DeckLink:\n");
    for (size_t i = 0; i < devs.size(); ++i) {
        BSTR b = nullptr;
        std::string name = "?";
        if (SUCCEEDED(devs[i]->GetDisplayName(&b))) { name = BstrToUtf8(b); SysFreeString(b); }
        IDeckLinkInput* in = nullptr;
        IDeckLinkOutput* out = nullptr;
        bool hasIn = SUCCEEDED(devs[i]->QueryInterface(IID_IDeckLinkInput, (void**)&in));
        bool hasOut = SUCCEEDED(devs[i]->QueryInterface(IID_IDeckLinkOutput, (void**)&out));
        if (in) in->Release();
        if (out) out->Release();
        printf("  [%zu] %s%s%s\n", i, name.c_str(), hasIn ? "  (entrada)" : "", hasOut ? "  (salida)" : "");
    }
    if (devs.empty()) printf("  ninguno. ¿Está instalado Desktop Video?\n");
}

// Guarda un fotograma UYVY como BMP (para medir en píxeles los recortes croppx=).
static bool SaveBmp(const std::string& path, const uint8_t* uyvy, int w, int h, int rowBytes) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const int stride = (w * 3 + 3) & ~3;
    const uint32_t dataSize = (uint32_t)stride * h, fileSize = 54 + dataSize;
    uint8_t hdr[54] = {'B', 'M'};
    auto put32 = [&](int off, uint32_t v) { for (int i = 0; i < 4; ++i) hdr[off + i] = (uint8_t)(v >> (8 * i)); };
    put32(2, fileSize); put32(10, 54); put32(14, 40); put32(18, (uint32_t)w); put32(22, (uint32_t)h);
    hdr[26] = 1; hdr[28] = 24; put32(34, dataSize);
    fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> line(stride, 0);
    auto c8 = [](float v) { return (uint8_t)std::clamp((int)std::lround(v * 255.0f), 0, 255); };
    for (int y = h - 1; y >= 0; --y) {  // BMP va de abajo arriba
        const uint8_t* s = uyvy + (size_t)y * rowBytes;
        for (int x = 0; x < w; ++x) {
            const uint8_t* t = s + (x / 2) * 4;
            float Y = ((x & 1 ? t[3] : t[1]) - 16.0f) / 219.0f;
            float Cb = (t[0] - 128.0f) / 224.0f, Cr = (t[2] - 128.0f) / 224.0f;
            line[x * 3 + 2] = c8(Y + 1.5748f * Cr);
            line[x * 3 + 1] = c8(Y - 0.1873f * Cb - 0.4681f * Cr);
            line[x * 3 + 0] = c8(Y + 1.8556f * Cb);
        }
        fwrite(line.data(), 1, stride, f);
    }
    fclose(f);
    return true;
}

struct Shared {
    std::mutex m;
    AppConfig cfg;
    int layout = 0;
};

// Si se abrió con doble clic, la consola es solo nuestra: al salir hay que
// esperar una tecla o la ventana se cierra sin dejar leer el mensaje.
static bool OwnConsole() {
    DWORD list[2];
    return GetConsoleProcessList(list, 2) <= 1;
}

static void PauseIfOwnConsole() {
    if (!OwnConsole()) return;
    printf("\nPulsa una tecla para cerrar...\n");
    fflush(stdout);
    _getch();
}

static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* e) {
    printf("\n*** El programa ha fallado (excepción 0x%08lX en %p).\n"
           "*** Haz una captura de esta ventana y envíala.\n",
           (unsigned long)e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    PauseIfOwnConsole();
    return EXCEPTION_EXECUTE_HANDLER;
}

static int RealMain(int argc, char** argv);

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(CrashHandler);
    int r = RealMain(argc, argv);
    if (r != 0 || (argc > 1 && (std::string(argv[1]) == "--list" || std::string(argv[1]) == "-l")))
        PauseIfOwnConsole();
    return r;
}

static int RealMain(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD cm = 0;
    if (GetConsoleMode(hOut, &cm)) SetConsoleMode(hOut, cm | ENABLE_VIRTUAL_TERMINAL_PROCESSING);

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { printf("COM no disponible\n"); return 1; }
    std::vector<IDeckLink*> devs = EnumerateDevices();

    std::string arg1 = argc > 1 ? argv[1] : "";
    if (arg1 == "--list" || arg1 == "-l") { PrintDevices(devs); return 0; }

    std::string cfgPath = !arg1.empty() ? arg1 : ExeDir() + "multiview.ini";
    Shared sh;
    std::string err;
    printf("Rotato 0.1  |  configuración: %s\n\n", cfgPath.c_str());
    if (!LoadConfig(cfgPath, sh.cfg, err)) { printf("Config: %s\n", err.c_str()); return 1; }
    sh.layout = sh.cfg.startLayout;
    PrintDevices(devs);

    auto devOk = [&](int d) { return d >= 0 && d < (int)devs.size(); };

    Compositor comp;
    if (!comp.Init(err)) { printf("GPU: %s\n", err.c_str()); return 1; }

    // ---- entradas
    std::map<int, InputDevice*> inputs;
    for (auto& [id, ic] : sh.cfg.inputs) {
        if (!devOk(ic.device)) { printf("Entrada %d: dispositivo %d no existe\n", id, ic.device); continue; }
        // Un mismo dispositivo puede ser entrada y salida a la vez si es bidireccional
        // (p. ej. UltraStudio Mini Replay 12G o un conector en full duplex).
        auto* in = new InputDevice(id, devs[ic.device], ic.name.empty() ? "Entrada " + std::to_string(id) : ic.name);
        if (!in->Start(err)) { printf("Entrada %d: %s\n", id, err.c_str()); in->Release(); continue; }
        inputs[id] = in;
    }
    if (inputs.empty()) {
        printf("\nNo hay entradas activas. Revisa en multiview.ini que los números de [input] coinciden\n"
               "con la lista de arriba y, en Desktop Video Setup, que la tarjeta está en un perfil\n"
               "con esos conectores como entradas (Duo 2: 4 sub-dispositivos half duplex).\n");
        return 1;
    }

    // ---- formato de salida
    if (!devOk(sh.cfg.output.device)) { printf("Salida: dispositivo %d no existe\n", sh.cfg.output.device); return 1; }
    BMDDisplayMode mode = bmdModeUnknown;
    if (sh.cfg.output.mode == "auto") {
        printf("Esperando señal en la entrada %d para fijar el formato de salida...\n", inputs.begin()->first);
        for (int i = 0; i < 40 && mode == bmdModeUnknown; ++i) {
            auto st = inputs.begin()->second->GetStatus();
            if (st.signal && st.mode != bmdModeUnknown) mode = st.mode;
            else std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (mode == bmdModeUnknown) { printf("Sin señal: salida en 1080p25.\n"); mode = bmdModeHD1080p25; }
    } else {
        for (auto& m : kModes)
            if (sh.cfg.output.mode == m.name) mode = m.mode;
        if (mode == bmdModeUnknown) { printf("Formato de salida desconocido: %s\n", sh.cfg.output.mode.c_str()); return 1; }
    }
    int outW = 0, outH = 0;
    BMDTimeValue dur = 0;
    BMDTimeScale scale = 0;
    std::string modeName;
    if (!ModeInfo(devs[sh.cfg.output.device], true, mode, outW, outH, dur, scale, modeName)) {
        printf("La salida no admite el formato elegido.\n");
        return 1;
    }
    if (!comp.SetOutputSize(outW, outH, err)) { printf("GPU: %s\n", err.c_str()); return 1; }
    const double outFps = dur ? (double)scale / dur : 0;

    // ---- render (se ejecuta en el hilo de la tarjeta, una vez por fotograma de salida)
    std::map<int, uint64_t> seqs;
    auto render = [&](uint8_t* dst, int rowBytes) {
        for (auto& [id, in] : inputs) {
            seqs[id] = in->WithLatestFrame(seqs[id], [&](const uint8_t* p, int w, int h, int rb, bool il) {
                comp.UploadInput(id, p, w, h, rb, il);
            });
        }
        std::vector<LayerDraw> draws;
        RenderOptions opt;
        {
            std::lock_guard<std::mutex> lk(sh.m);
            opt.sharpen = sh.cfg.output.sharpen;
            opt.scaler = sh.cfg.output.scaler;
            opt.antiRing = sh.cfg.output.antiRing;
            for (const LayerConfig& l : sh.cfg.layouts[sh.layout].layers) {
                int sw, shh;
                comp.InputSize(l.input, sw, shh);
                LayerPlacement p;
                if (!sw || !PlaceLayer(l, sh.cfg.inputs[l.input], sw, shh, outW, outH, p)) continue;
                LayerDraw d;
                d.slot = l.input;
                memcpy(d.dest, p.dest, sizeof(d.dest));
                memcpy(d.crop, p.crop, sizeof(d.crop));
                d.kscale[0] = p.kscale[0];
                d.kscale[1] = p.kscale[1];
                d.rotation = p.rotation;
                draws.push_back(d);
            }
        }
        comp.Render(draws, opt, dst, rowBytes);
    };

    auto* out = new OutputDevice(devs[sh.cfg.output.device]);
    if (!out->Start(mode, sh.cfg.output.preroll, render, err)) { printf("Salida: %s\n", err.c_str()); return 1; }

    // ---- bucle de control
    std::string msg;
    bool quit = false;
    while (!quit) {
        while (_kbhit()) {
            int c = _getch();
            std::lock_guard<std::mutex> lk(sh.m);
            if (c == 'q' || c == 'Q' || c == 27) quit = true;
            else if (c >= '1' && c <= '9' && c - '1' < (int)sh.cfg.layouts.size()) sh.layout = c - '1';
            else if (c == '+') sh.cfg.output.sharpen = std::min(2.0f, sh.cfg.output.sharpen + 0.1f);
            else if (c == '-') sh.cfg.output.sharpen = std::max(0.0f, sh.cfg.output.sharpen - 0.1f);
            else if (c == 's' || c == 'S') sh.cfg.output.scaler = 1 - sh.cfg.output.scaler;
            else if (c == 'f' || c == 'F') {
                msg = "Fotogramas guardados:";
                for (auto& [id, in] : inputs) {
                    in->WithLatestFrame(~0ull, [&](const uint8_t* p, int w, int h, int rb, bool) {
                        std::string fn = ExeDir() + "entrada_" + std::to_string(id) + ".bmp";
                        if (SaveBmp(fn, p, w, h, rb))
                            msg += "\n  " + fn + "  (" + std::to_string(w) + "x" + std::to_string(h) + ")";
                    });
                }
            }
            else if (c == 'r' || c == 'R') {
                AppConfig nc;
                if (LoadConfig(cfgPath, nc, err)) {
                    bool devChanged = nc.output.device != sh.cfg.output.device || nc.output.mode != sh.cfg.output.mode ||
                                      nc.output.preroll != sh.cfg.output.preroll;
                    for (auto& [id, ic] : nc.inputs)
                        if (!sh.cfg.inputs.count(id) || sh.cfg.inputs[id].device != ic.device) devChanged = true;
                    // Las capas solo pueden usar entradas que ya están abiertas.
                    bool usable = true;
                    for (auto& L : nc.layouts)
                        for (auto& l : L.layers)
                            if (!inputs.count(l.input)) usable = false;
                    if (!usable) msg = "Recarga rechazada: un layout usa una entrada que no está abierta (reinicia).";
                    else {
                        sh.cfg = nc;
                        if (sh.layout >= (int)sh.cfg.layouts.size()) sh.layout = 0;
                        msg = devChanged ? "Recargado. Cambios de dispositivo/formato/preroll requieren reiniciar."
                                         : "Configuración recargada.";
                    }
                } else msg = "Error al recargar: " + err;
            }
        }

        // ---- estado
        printf("\x1b[H\x1b[J");
        {
            std::lock_guard<std::mutex> lk(sh.m);
            printf("MULTIVIEW  |  salida [%d] %s  preroll %d  |  render %.2f ms  tarde %llu  perdidos %llu\n",
                   sh.cfg.output.device, out->ModeName().c_str(), sh.cfg.output.preroll, out->LastRenderMs(),
                   (unsigned long long)out->Late(), (unsigned long long)out->Dropped());
            printf("Layout %d/%zu: %s   |   escalado %s   |   pre-enfoque %.1f\n\n", sh.layout + 1, sh.cfg.layouts.size(),
                   sh.cfg.layouts[sh.layout].name.c_str(),
                   sh.cfg.output.scaler == 1 ? "píxel exacto" : "Lanczos-3", sh.cfg.output.sharpen);
        }
        for (auto& [id, in] : inputs) {
            auto st = in->GetStatus();
            const char* warn = "";
            if (st.signal && outFps > 0 && std::fabs(st.fps - outFps) > 0.01) warn = "  <- cadencia distinta a la salida (repite/descarta)";
            printf("  Entrada %d  %-14s  %-9s  %-18s  TC %s  %s%s\n", id, in->Label().c_str(),
                   st.signal ? "OK" : "SIN SEÑAL", st.signal ? st.modeName.c_str() : "-", st.timecode.c_str(),
                   st.interlaced ? "(entrelazado)" : "", warn);
        }
        printf("\nTeclas: 1-%zu layout   s escalado   +/- pre-enfoque   f foto de entradas   r recargar config   q salir\n", sh.cfg.layouts.size());
        if (!msg.empty()) printf("\n%s\n", msg.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    out->Stop();
    out->Release();
    for (auto& [id, in] : inputs) { in->Stop(); in->Release(); }
    for (auto* d : devs) d->Release();
    CoUninitialize();
    return 0;
}

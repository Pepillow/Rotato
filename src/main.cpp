// Rotato: multiview por software para tarjetas Blackmagic DeckLink y AJA.
// Interfaz gráfica (Dear ImGui + Direct3D 11) sobre el motor de captura,
// composición en GPU y salida SDI.
//
// Modelo:
//  - Conector: cada toma de vídeo de una tarjeta (p. ej. "DeckLink Duo (2)" o "Kona 4 · SDI 2"),
//    sea del fabricante que sea (ver VideoIO.h).
//  - Entrada 1..8: entradas globales. Se asigna un conector a cada una, y las capas
//    de todos los layouts hacen referencia a entradas, no a conectores.
//  - Salida: un conector libre.
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "imgui_internal.h"  // orden visual de las pestañas reordenables

#include "Compositor.h"
#include "Config.h"
#include "VideoIO.h"
#include "Levels.h"
#include "LevelTracker.h"
#include "Lut.h"
#include <commdlg.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static HWND gHwnd;

static std::string ExeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    size_t k = s.find_last_of("\\/");
    return k == std::string::npos ? "" : s.substr(0, k + 1);
}

// Configuración en la carpeta estándar de Windows para los ajustes de cada usuario
// (%APPDATA%\Rotato, oculta como la Library de macOS), no junto al programa.
// Si había un rotato.ini junto al exe de versiones anteriores, se traslada allí.
static std::string ConfigPath(const char* file) {
    std::string dir;
    if (const char* ad = getenv("APPDATA")) dir = std::string(ad) + "\\Rotato\\";
    if (dir.empty() || (!CreateDirectoryA(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS))
        return ExeDir() + file;  // sin AppData utilizable: como antes
    std::string path = dir + file, old = ExeDir() + file;
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesA(old.c_str()) != INVALID_FILE_ATTRIBUTES)
        if (!MoveFileExA(old.c_str(), path.c_str(), MOVEFILE_COPY_ALLOWED)) CopyFileA(old.c_str(), path.c_str(), TRUE);
    return path;
}

static double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static ImTextureID Tex(ID3D11ShaderResourceView* srv) { return (ImTextureID)(intptr_t)srv; }

// ============================================================ estado
struct Connector {
    IConnector* dev = nullptr;  // nullptr en el modo demo (los posee App::devs)
    std::string id;             // identificador estable (para la configuración)
    DeviceInfo info;
    ICapture* cap = nullptr;    // captura activa (vista previa o entrada asignada)
    std::string capErr;
    double capRetry = 0;        // no reintentar abrir antes de este instante
    int demoPattern = -1;       // demo: carta de prueba (-1 = sin señal)
    bool demoBusy = false;      // demo: simula un conector usado por otro programa
    // Vigilancia de la captura (reabrir si se queda colgada)
    uint64_t lastCallbacks = 0;
    double lastCbTime = 0, noSignalSince = 0, lastReopen = 0;
};

struct App {
    // 'state' protege cfg/layout/caps (los lee el hilo de salida);
    // 'gpu' protege el contexto Direct3D, compartido por salida e interfaz.
    std::mutex state, gpu;
    AppConfig cfg;                       // copia que usa el render
    int layout = 0;
    std::map<int, ICapture*> caps;       // conector -> captura (bajo 'state')
    std::map<int, uint64_t> seqs;        // bajo 'gpu'

    AppConfig ui;                        // copia que edita la interfaz
    int uiLayout = 0;
    std::string cfgPath;

    Compositor comp;
    ConnectorList devs;                  // conectores de todos los fabricantes
    std::vector<Connector> conns;
    double infoTime = 0;
    std::string driverVer;               // Desktop Video (Blackmagic)
    std::string ajaVer;                  // driver AJA

    IPlayout* out = nullptr;
    bool demoOut = false;
    std::string outErr;
    std::string outNote;                 // aviso: sale en otro formato del elegido, y por qué
    std::string outMode;                 // formato de salida ("1080p25"...), vacío si no hay
    std::string outModeName;
    double outFps = 0;

    std::vector<std::function<void()>> pending;  // acciones que paran/arrancan dispositivos
    bool dirty = false;
    double dirtyTime = 0;

    int selLayer = -1;
    bool snap = true;
    int openQuality = -1;        // autoprueba: abrir/cerrar el apartado de calidad
    bool scaleEditOpen = false;  // apartado "Ajustar" del escalado de la capa
    bool scrollRightEnd = false; // autoprueba: panel derecho desplazado hasta el final
    // LUTs cargados en la GPU, por id de la biblioteca (bajo 'gpu': el render los lee)
    struct LutRuntime {
        int handle = -1;         // en el Compositor
        int size = 0;            // puntos por eje
        bool from1D = false;
        std::string err;         // si no se pudo leer
    };
    std::map<std::string, LutRuntime> lutRt;
    bool hasClip = false;        // capa copiada (Ctrl+C), con todo: entrada, posición, recorte, escalado...
    LayerConfig clip;
    int clipLayoutUid = -1;      // layout del que se copió
    bool showLeft = true, showRight = true;
    std::set<int> editing;       // entradas desplegadas para elegir conector
    int forceTab = 0;            // pestaña de layout a seleccionar en el próximo fotograma
    int gridCols = 2, gridRows = 2;
    int nextUid = 1;
    int renameIdx = -1;          // layout que se está renombrando
    int ctxLayout = -1;          // layout del menú contextual
    char renameBuf[64] = {};
    bool gridVertical = false;
    bool demo = false;
    bool demoUploaded = false;
    float dpi = 1;
} g;

// Carta de prueba UYVY: degradado de color por entrada, bloque rojo arriba a la
// izquierda, verde arriba a la derecha, flecha blanca hacia arriba y tantas barras
// abajo como el número de la carta.
static std::vector<uint8_t> MakePattern(int idx, int W, int H) {
    std::vector<uint8_t> u((size_t)W * 2 * H);
    const float tint[3][3] = {{0.55f, 0.25f, 0.45f}, {0.2f, 0.35f, 0.6f}, {0.25f, 0.5f, 0.3f}};
    const float* t = tint[idx % 3];
    auto px = [&](int x, int y, float* c) {
        float fx = (float)x / W, fy = (float)y / H;
        c[0] = t[0] * (0.6f + 0.4f * fx); c[1] = t[1] * (0.6f + 0.4f * fy); c[2] = t[2];
        if (x < W / 5 && y < H / 5) { c[0] = 0.9f; c[1] = 0.1f; c[2] = 0.1f; }
        if (x > W * 4 / 5 && y < H / 5) { c[0] = 0.1f; c[1] = 0.9f; c[2] = 0.1f; }
        int cx = W / 2;
        bool shaft = y > H / 4 + H / 8 && y < H * 3 / 4 && std::abs(x - cx) < W / 40;
        bool head = y >= H / 4 && y <= H / 4 + H / 8 && std::abs(x - cx) < (y - H / 4) * 0.8f;
        if (shaft || head) { c[0] = c[1] = c[2] = 0.95f; }
        for (int b = 0; b <= idx; ++b) {
            int bx = W / 2 - (idx + 1) * W / 40 + b * W / 20;
            if (y > H * 85 / 100 && y < H * 95 / 100 && x >= bx && x < bx + W / 40) { c[0] = c[1] = c[2] = 0.95f; }
        }
    };
    auto Y = [](const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
    auto q = [](float v) { return (uint8_t)std::clamp((int)std::lround(v), 1, 254); };
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; x += 2) {
            float a[3], b[3], m3[3];
            px(x, y, a); px(x + 1, y, b);
            for (int k = 0; k < 3; ++k) m3[k] = 0.5f * (a[k] + b[k]);
            float ym = Y(m3);
            uint8_t* p = &u[((size_t)y * W + x) * 2];
            p[0] = q(128 + 224 * (m3[2] - ym) / 1.8556f);
            p[1] = q(16 + 219 * Y(a));
            p[2] = q(128 + 224 * (m3[0] - ym) / 1.5748f);
            p[3] = q(16 + 219 * Y(b));
        }
    return u;
}

// ============================================================ render
// Lo llama el hilo de la tarjeta (con salida) o la interfaz (sin salida).
static void RenderFrame(uint8_t* dst, int rowBytes) {
    std::vector<std::pair<int, ICapture*>> caps;
    std::vector<LayerConfig> layers;
    std::map<int, InputConfig> slots;
    AppConfig presets;  // solo los presets de escalado
    RenderOptions opt;
    {
        std::lock_guard<std::mutex> lk(g.state);
        for (auto& [c, in] : g.caps) { in->Retain(); caps.push_back({c, in}); }
        if (g.layout >= 0 && g.layout < (int)g.cfg.layouts.size()) layers = g.cfg.layouts[g.layout].layers;
        slots = g.cfg.inputs;
        presets.scalePresets = g.cfg.scalePresets;
    }
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        if (g.demo && !g.demoUploaded) {
            for (int c = 0; c < (int)g.conns.size(); ++c)
                if (g.conns[c].demoPattern >= 0) {
                    auto pat = MakePattern(g.conns[c].demoPattern, 1920, 1080);
                    g.comp.UploadInput(c, pat.data(), 1920, 1080, 1920 * 2, false);
                }
            g.demoUploaded = true;
        }
        for (auto& [c, in] : caps) {
            bool full = false;  // niveles (Full/Vídeo) de la entrada que usa este conector
            for (auto& [s, ic] : slots)
                if (ic.device == c) full = ic.fullLevels;
            g.seqs[c] = in->WithLatestFrame(g.seqs[c], [&](const uint8_t* p, int w, int h, int rb, bool il, int fmt) {
                g.comp.UploadInput(c, p, w, h, rb, il, fmt, full);
            });
        }
        std::vector<LayerDraw> draws;
        const int ow = g.comp.OutputWidth(), oh = g.comp.OutputHeight();
        for (const LayerConfig& l : layers) {
            auto it = slots.find(l.input);
            if (it == slots.end() || it->second.device < 0) continue;
            int c = it->second.device;
            // Sin señal no se dibuja nada: nunca una imagen congelada que parezca buena.
            bool live = c < (int)g.conns.size() && g.conns[c].demoPattern >= 0;
            for (auto& p : caps) live |= p.first == c && p.second->GetStatus().signal;
            int sw, sh;
            g.comp.InputSize(c, sw, sh);
            LayerPlacement pl;
            if (!live || !sw || !PlaceLayer(l, it->second, sw, sh, ow, oh, pl)) continue;
            LayerDraw d;
            d.slot = c;
            memcpy(d.dest, pl.dest, sizeof(d.dest));
            memcpy(d.crop, pl.crop, sizeof(d.crop));
            d.kscale[0] = pl.kscale[0];
            d.kscale[1] = pl.kscale[1];
            d.rotation = pl.rotation;
            const ScaleSettings ss = ResolveScale(presets, l, pl.zoom);
            d.scaler = ss.scaler;
            d.antiRing = ss.antiRing;
            d.sharpen = ss.sharpen;
            if (!l.lut.empty()) {
                auto lr = g.lutRt.find(l.lut);
                if (lr != g.lutRt.end()) d.lut = lr->second.handle;
            }
            draws.push_back(d);
        }
        g.comp.Render(draws, opt, dst, rowBytes);
    }
    for (auto& p : caps) p.second->Drop();
}

static void SyncToRender() {
    std::lock_guard<std::mutex> lk(g.state);
    g.cfg = g.ui;
    g.layout = g.uiLayout;
}

static void MarkDirty() {
    g.dirty = true;
    g.dirtyTime = Now();
    SyncToRender();
}

static int ConnectorIndex(const std::string& id) {
    for (int c = 0; c < (int)g.conns.size(); ++c)
        if (g.conns[c].id == id) return c;
    return -1;
}

// Identificador estable de cada conector elegido. Si una entrada apunta a un conector que no está
// en esta sesión (equipo desconectado), lo conserva para cuando vuelva.
static void SyncConnectorIds(int device, std::string& conn) {
    if (device >= 0 && device < (int)g.conns.size()) conn = g.conns[device].id;
    else if (ConnectorIndex(conn) >= 0) conn.clear();  // se quitó a propósito
}

static void Save() {
    for (auto& [s, ic] : g.ui.inputs) SyncConnectorIds(ic.device, ic.conn);
    SyncConnectorIds(g.ui.output.device, g.ui.output.conn);
    g.ui.startLayout = g.uiLayout;
    SaveConfig(g.cfgPath, g.ui);
    g.dirty = false;
}

// ============================================================ conectores
static int SlotOfConnector(int c) {
    for (auto& [s, ic] : g.ui.inputs)
        if (ic.device == c) return s;
    return -1;
}

static bool Capturing(int c) { return g.conns[c].cap != nullptr || g.conns[c].demoPattern >= 0; }

// La señal llega con fotogramas repetidos (no una imagen fija, que los repite todos).
static bool SourceStutters(const CaptureStatus& st) {
    return st.signal && st.repeatsPerSec >= 0.5 && st.repeatFraction < 0.9;
}

// Ocupado por OTRO programa (si lo estamos usando nosotros, no cuenta).
static bool BusyByOther(int c) {
    const Connector& k = g.conns[c];
    if (k.demoBusy) return true;
    if (k.cap || g.ui.output.device == c) return false;
    return k.info.busyCapture || k.info.busyPlayback;
}

static bool HalfDuplex(int c) { return g.conns[c].info.duplex == "half duplex"; }

static void OpenCapture(int c) {
    Connector& k = g.conns[c];
    if (k.cap || !k.dev) return;
    ICapture* in = k.dev->CreateCapture(c, k.info.name, g.ui.output.tenBit);
    std::string err;
    if (!in || !in->Start(err)) {
        k.capErr = in ? err : "este conector no puede capturar";
        k.capRetry = Now() + 5;
        if (in) { in->Stop(); in->Drop(); }
        return;
    }
    k.capErr.clear();
    k.cap = in;
    std::lock_guard<std::mutex> lk(g.state);
    g.caps[c] = in;
}

static void CloseCapture(int c) {
    Connector& k = g.conns[c];
    if (!k.cap) return;
    {
        std::lock_guard<std::mutex> lk(g.state);
        g.caps.erase(c);
    }
    k.cap->Stop();
    k.cap->Drop();
    k.cap = nullptr;
}

// Abre o cierra capturas: solo se capturan los conectores elegidos en una entrada.
// Además vigila las capturas abiertas y las reabre si se quedan colgadas (p. ej.
// cuando otro programa acaba de soltar el conector). Sin bloqueos tomados.
static void ManageCaptures() {
    double t = Now();
    for (int c = 0; c < (int)g.conns.size(); ++c) {
        Connector& k = g.conns[c];
        if (!k.dev) continue;
        bool isOut = g.ui.output.device == c;
        bool want = SlotOfConnector(c) >= 0 && k.info.hasInput && k.info.active && !(isOut && HalfDuplex(c)) &&
                    !BusyByOther(c);
        if (want && !k.cap && t >= k.capRetry) {
            OpenCapture(c);
            k.lastCbTime = k.noSignalSince = t;
            k.lastCallbacks = 0;
        }
        if (!want && k.cap) CloseCapture(c);
        if (!k.cap) continue;

        auto st = k.cap->GetStatus();
        if (st.callbacks != k.lastCallbacks) { k.lastCallbacks = st.callbacks; k.lastCbTime = t; }
        if (st.signal) k.noSignalSince = t;
        bool stalled = t - k.lastCbTime > 2.0;                                  // no llegan fotogramas
        bool stuck = t - k.noSignalSince > 3.0 && k.info.signalKnown && k.info.signalLocked;  // la tarjeta ve señal y la captura no
        if ((stalled || stuck) && t - k.lastReopen > 5.0) {
            k.lastReopen = t;
            CloseCapture(c);
            OpenCapture(c);
            k.lastCbTime = k.noSignalSince = t;
            k.lastCallbacks = 0;
        }
    }
}

static void StopOutput() {
    g.demoOut = false;
    if (!g.out) return;
    g.out->Stop();
    g.out->Drop();
    g.out = nullptr;
}

static std::string AutoMode() {
    for (int s = 0; s < kMaxInputs; ++s) {  // la primera entrada con señal manda
        auto it = g.ui.inputs.find(s);
        if (it == g.ui.inputs.end() || it->second.device < 0) continue;
        Connector& k = g.conns[it->second.device];
        if (k.cap) {
            auto st = k.cap->GetStatus();
            if (st.signal && !st.modeKey.empty()) return st.modeKey;
        }
    }
    return "1080p25";
}

static void StartOutput() {
    StopOutput();
    g.outErr.clear();
    g.outNote.clear();
    g.outMode.clear();
    int c = g.ui.output.device;
    if (c < 0 || c >= (int)g.conns.size()) return;
    ManageCaptures();  // en half duplex, suelta antes la vista previa de ese conector

    std::string mode = g.ui.output.mode == "auto" ? AutoMode() : g.ui.output.mode;
    const auto& keys = StandardModeKeys();
    if (std::find(keys.begin(), keys.end(), mode) == keys.end()) mode = "1080p25";

    if (!g.conns[c].dev) {  // demo: salida simulada
        g.demoOut = true;
        g.outMode = mode;
        g.outModeName = mode + " (simulada)";
        return;
    }
    IConnector* dev = g.conns[c].dev;
    VideoMode vm;
    if (!dev->OutputMode(mode, vm)) {
        std::string hd = HdEquivalentKey(mode);  // p. ej. entrada 4K y salida 3G
        const std::string why = dev->OutputModeWhyNot(mode);
        if (hd == mode || !dev->OutputMode(hd, vm)) {
            g.outErr = why.empty() ? "Este conector no admite el formato elegido." : why;
            return;
        }
        g.outNote = "No puede sacar " + mode + ", sale en " + hd + "." + (why.empty() ? "" : " " + why);
        mode = hd;
    }
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        std::string e;
        g.comp.SetOutputSize(vm.w, vm.h, g.ui.output.tenBit, e);
    }
    IPlayout* o = dev->CreatePlayout();
    std::string err;
    if (!o || !o->Start(mode, g.ui.output.preroll, g.ui.output.tenBit, RenderFrame, err)) {
        if (o) { o->Stop(); o->Drop(); }
        g.outErr = o ? err : "Este conector no puede sacar señal.";
        return;
    }
    g.out = o;
    g.outMode = mode;
    g.outModeName = o->ModeName().empty() ? vm.name : o->ModeName();
    g.outFps = vm.fps;
}

static void RefreshInfo() {
    for (auto& k : g.conns)
        if (k.dev) k.info = k.dev->Query();
    g.infoTime = Now();
}

// ============================================================ estilo y ayudas
static ImFont* gFontBold = nullptr;
static ImFont* gFontHeader = nullptr;  // encabezados de bloque (Entradas, Salida, Layout, Capas)
static bool gIcons = false;            // fuente de iconos de Windows (Segoe MDL2 / Fluent) cargada

// Iconos (Segoe MDL2 Assets / Segoe Fluent Icons), en UTF-8
#define ICON_SAVE "\xee\x9d\x8e"     // E74E
#define ICON_RESET "\xee\x9c\xac"    // E72C
#define ICON_DELETE "\xee\x9d\x8d"   // E74D
#define ICON_ADD "\xee\x9c\x90"      // E710
#define ICON_COPY "\xee\xa3\x88"     // E8C8
#define ICON_ROT_L "\xee\x9e\xa7"    // E7A7
#define ICON_ROT_R "\xee\x9e\xa6"    // E7A6
#define ICON_FULL "\xee\x9d\x80"     // E740
static const ImU32 kLayerCol[] = {IM_COL32(86, 170, 255, 255), IM_COL32(255, 166, 77, 255),
                                  IM_COL32(110, 214, 140, 255), IM_COL32(236, 112, 196, 255),
                                  IM_COL32(240, 214, 90, 255),  IM_COL32(160, 140, 255, 255),
                                  IM_COL32(90, 214, 214, 255),  IM_COL32(255, 120, 120, 255)};
static const ImVec4 kGreen(.42f, .85f, .55f, 1), kAmber(.96f, .72f, .32f, 1), kRed(1, .45f, .45f, 1),
    kBlue(.45f, .72f, 1, 1), kAccent(.26f, .52f, 1.0f, 1);

static ImU32 LayerColor(const LayerConfig& l) { return kLayerCol[(l.id + 7) % 8]; }
static ImU32 Alpha(ImU32 c, int a) { return (c & 0x00FFFFFF) | ((ImU32)a << 24); }

// Tamaño general de la interfaz (texto y controles, proporcional). 1,0 = 16 px a 100 %.
static const float kUiScale = 1.225f;

static void ApplyStyle(float dpi) {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0; s.ChildRounding = 10; s.FrameRounding = 6; s.PopupRounding = 8;
    s.GrabRounding = 6; s.TabRounding = 6; s.ScrollbarRounding = 6;
    s.WindowPadding = ImVec2(14, 12); s.FramePadding = ImVec2(8, 4); s.ItemSpacing = ImVec2(8, 6);
    s.ItemInnerSpacing = ImVec2(6, 4); s.CellPadding = ImVec2(6, 4);
    s.ChildBorderSize = 0; s.FrameBorderSize = 0; s.WindowBorderSize = 0; s.PopupBorderSize = 1;
    s.ScrollbarSize = 10; s.GrabMinSize = 10; s.TabBorderSize = 0;
    s.SeparatorTextBorderSize = 1; s.SeparatorTextPadding = ImVec2(0, 4);
    ImVec4* c = s.Colors;
    const ImVec4 bg(.067f, .071f, .078f, 1), panel(.102f, .106f, .118f, 1), frame(.15f, .155f, .17f, 1),
        frameH(.19f, .195f, .215f, 1), text(.91f, .92f, .94f, 1), muted(.53f, .55f, .6f, 1);
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = muted;
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = panel;
    c[ImGuiCol_PopupBg] = ImVec4(.12f, .125f, .14f, 1);
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, .08f);
    c[ImGuiCol_FrameBg] = frame;
    c[ImGuiCol_FrameBgHovered] = frameH;
    c[ImGuiCol_FrameBgActive] = frameH;
    c[ImGuiCol_Button] = frame;
    c[ImGuiCol_ButtonHovered] = frameH;
    c[ImGuiCol_ButtonActive] = ImVec4(.22f, .23f, .26f, 1);
    c[ImGuiCol_Header] = ImVec4(kAccent.x, kAccent.y, kAccent.z, .16f);
    c[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, .06f);
    c[ImGuiCol_HeaderActive] = ImVec4(kAccent.x, kAccent.y, kAccent.z, .32f);
    c[ImGuiCol_CheckMark] = kAccent;
    c[ImGuiCol_SliderGrab] = kAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(.4f, .62f, 1, 1);
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, .07f);
    c[ImGuiCol_SeparatorHovered] = c[ImGuiCol_SeparatorActive] = kAccent;
    c[ImGuiCol_Tab] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered] = frameH;
    c[ImGuiCol_TabSelected] = frame;
    c[ImGuiCol_TabSelectedOverline] = kAccent;
    c[ImGuiCol_TabDimmed] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabDimmedSelected] = frame;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, .1f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1, 1, 1, .18f);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(1, 1, 1, .25f);
    c[ImGuiCol_PopupBg] = ImVec4(.12f, .125f, .14f, 1);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, .55f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_TitleBgCollapsed] = ImVec4(.14f, .145f, .16f, 1);
    s.ScaleAllSizes(dpi * kUiScale);
}

static std::string SlotName(int s) {
    auto it = g.ui.inputs.find(s);
    std::string base = "Entrada " + std::to_string(s + 1);
    if (it == g.ui.inputs.end() || it->second.name.empty() || it->second.name == base) return base;
    return base + " · " + it->second.name;
}

static std::string SlotShort(int s) {  // "Cam A" o "Entrada 2"
    auto it = g.ui.inputs.find(s);
    if (it == g.ui.inputs.end() || it->second.name.empty()) return "Entrada " + std::to_string(s + 1);
    return it->second.name;
}

static bool SlotHasConnector(int s) {
    auto it = g.ui.inputs.find(s);
    return it != g.ui.inputs.end() && it->second.device >= 0 && it->second.device < (int)g.conns.size();
}

static void Wrapped(const ImVec4& col, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrapped("%s", buf);
    ImGui::PopStyleColor();
}

static void Hint(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

// Explicación en un recuadro al pasar el ratón por el control anterior (igual en toda la interfaz).
static void Tip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

// Nombre de un ajuste encima de su control, con aire respecto al anterior.
static void Field(const char* label) {
    ImGui::Dummy(ImVec2(0, 4 * g.dpi));
    ImGui::TextDisabled("%s", label);
}

static void Section(const char* title) {
    ImGui::Spacing();
    ImFont* f = gFontHeader ? gFontHeader : gFontBold;
    if (f) ImGui::PushFont(f);
    ImGui::TextUnformatted(title);
    if (f) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 2));
}

// Botón cuadrado con icono (o con texto si no hay fuente de iconos), con su explicación al pasar.
static bool IconButton(const char* id, const char* icon, const char* fallback, const char* tip, bool accent = false) {
    const float s = ImGui::GetFrameHeight();
    if (accent) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, .85f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(kAccent.x, kAccent.y, kAccent.z, 1));
    }
    std::string lab = std::string(gIcons ? icon : fallback) + "##" + id;
    const bool r = ImGui::Button(lab.c_str(), gIcons ? ImVec2(s, s) : ImVec2(0, s));
    if (accent) ImGui::PopStyleColor(2);
    if (tip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", tip);
    return r;
}

static bool ToggleButton(const char* label, bool on, ImVec2 size = ImVec2(0, 0)) {
    if (on) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(kAccent.x, kAccent.y, kAccent.z, .85f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(kAccent.x, kAccent.y, kAccent.z, 1));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(kAccent.x, kAccent.y, kAccent.z, 1));
    }
    bool r = ImGui::Button(label, size);
    if (on) ImGui::PopStyleColor(3);
    return r;
}

static void ColorDot(ImU32 col) {
    float sz = ImGui::GetTextLineHeight() * 0.55f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    float y = p.y + (ImGui::GetTextLineHeight() - sz) / 2;
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + sz, y + sz), col, 3);
    ImGui::Dummy(ImVec2(sz, ImGui::GetTextLineHeight()));
    ImGui::SameLine();
}

static ID3D11ShaderResourceView* GrabSRV(int conn, int& w, int& h, std::vector<ID3D11ShaderResourceView*>& refs) {
    std::lock_guard<std::mutex> lk(g.gpu);
    ID3D11ShaderResourceView* srv = g.comp.InputSRV(conn);
    g.comp.InputSize(conn, w, h);
    if (srv) { srv->AddRef(); refs.push_back(srv); }
    return srv;
}

static void SourceSize(int slot, int& w, int& h) {
    w = 1920; h = 1080;
    if (!SlotHasConnector(slot)) return;
    std::lock_guard<std::mutex> lk(g.gpu);
    int a, b;
    g.comp.InputSize(g.ui.inputs[slot].device, a, b);
    if (a) { w = a; h = b; }
}

static float Snap(float v) {
    if (!g.snap) return v;
    float s = std::round(v * 24.0f) / 24.0f;  // rejilla de 1/24: mitades, tercios, cuartos, sextos...
    return std::fabs(s - v) < 0.012f ? s : v;
}

static LayoutConfig* CurrentLayout() {
    if (g.uiLayout < 0 || g.uiLayout >= (int)g.ui.layouts.size()) return nullptr;
    return &g.ui.layouts[g.uiLayout];
}

static void SelectLayout(int i) {
    g.uiLayout = i;
    g.selLayer = -1;
    g.forceTab = i;
    MarkDirty();
}

static void AddLayout(LayoutConfig L) {
    L.uid = g.nextUid++;
    g.ui.layouts.push_back(L);
    SelectLayout((int)g.ui.layouts.size() - 1);
}

// ¿Difiere de su punto de restablecer? (los propios sin guardar cuentan como modificados)
static bool CanReset(const LayoutConfig& L) { return !L.saved.empty() || L.preset >= 0; }

static void SanitizeName(std::string& n) {
    n.erase(std::remove_if(n.begin(), n.end(), [](char c) { return c == ';' || c == '#'; }), n.end());
}

static void PreviewBox(ID3D11ShaderResourceView* srv, int w, int h, const char* emptyText, ImU32 border) {
    float tw = ImGui::GetContentRegionAvail().x;
    float th = tw * 9.0f / 16.0f;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + tw, p0.y + th), IM_COL32(0, 0, 0, 255), 6);
    if (srv && w > 0) {
        float ih = std::min(th, tw * h / w), iw = ih * w / h;
        ImGui::SetCursorScreenPos(ImVec2(p0.x + (tw - iw) / 2, p0.y + (th - ih) / 2));
        ImGui::Image(Tex(srv), ImVec2(iw, ih));
    } else {
        float wrap = tw - 16;
        ImVec2 ts = ImGui::CalcTextSize(emptyText, nullptr, false, wrap);
        dl->AddText(nullptr, 0, ImVec2(p0.x + (tw - ts.x) / 2, p0.y + (th - ts.y) / 2),
                    ImGui::GetColorU32(ImGuiCol_TextDisabled), emptyText, nullptr, wrap);
    }
    dl->AddRect(p0, ImVec2(p0.x + tw, p0.y + th), border, 6, 0, 1.5f);
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + th + ImGui::GetStyle().ItemSpacing.y));
    ImGui::Dummy(ImVec2(tw, 0));
}

// Estado corto de una entrada: texto y color.
static std::string SlotStatus(int s, ImVec4& col) {
    const int s_slot = s;
    col = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    if (!SlotHasConnector(s)) return "Sin conector";
    int c = g.ui.inputs[s].device;
    Connector& k = g.conns[c];
    std::string src = k.info.name + "  ·  ";
    if (BusyByOther(c)) { col = kAmber; return src + "en uso por otro programa"; }
    if (k.demoPattern >= 0) { col = kGreen; return src + "1080p25"; }
    if (k.cap) {
        auto st = k.cap->GetStatus();
        if (st.signal) {
            col = kGreen;
            std::string s = src + st.modeName + (st.interlaced ? " (entrelazado)" : "");
            if (!st.sampling.empty()) s += "  ·  " + st.sampling;
            bool full = g.ui.inputs.count(s_slot) && g.ui.inputs[s_slot].fullLevels;
            s += full ? " Full" : " Vídeo";
            if ((st.looksFull && !full) || (st.looksLegal && full)) {
                col = kAmber;
                s += "  ·  revisa los niveles";
            }
            if (SourceStutters(st)) {
                col = kAmber;
                s += "  ·  la fuente repite fotogramas";
            }
            if (!k.cap->TenBit()) s += "  ·  capturando en 8 bits";
            else if (st.contentBits == 8) s += "  ·  10 bits (contenido de 8)";
            else if (st.contentBits == 10) s += "  ·  10 bits";
            else if (st.signalBits) s += "  ·  " + std::to_string(st.signalBits) + " bits (sin medir)";
            return s;
        }
        col = kAmber;
        return src + "sin señal";
    }
    if (!k.capErr.empty()) { col = kRed; return src + "no se pudo abrir"; }
    return src + "abriendo...";
}

// ============================================================ panel izquierdo: entradas y salida
static bool ConnectorAvailable(int c, int slot, std::string* why) {
    const DeviceInfo& d = g.conns[c].info;
    int owner = SlotOfConnector(c);
    if (!d.hasInput || !d.active) { if (why) *why = "sin entrada"; return false; }
    if (BusyByOther(c)) { if (why) *why = "en uso por otro programa"; return false; }
    if (owner >= 0 && owner != slot) { if (why) *why = "ya es la " + SlotName(owner); return false; }
    if (g.ui.output.device == c && HalfDuplex(c)) { if (why) *why = "es la salida"; return false; }
    return true;
}

static void InputsPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    Section("Entradas");
    if (!g.driverVer.empty()) {
        int a = 0, b = 0;
        sscanf(g.driverVer.c_str(), "%d.%d", &a, &b);
        if (a < 14 || (a == 14 && b < 3)) Wrapped(kRed, "Rotato necesita Desktop Video 14.3 o posterior (tienes %s).", g.driverVer.c_str());
    }
    if (g.conns.empty())
        Wrapped(kAmber, "No se ha encontrado ninguna tarjeta. Comprueba que está instalado el driver: Desktop Video "
                        "(Blackmagic) o AJA Desktop Software (AJA).");

    int removeSlot = -1;
    const float btnW = ImGui::CalcTextSize("Editar").x + ImGui::GetStyle().FramePadding.x * 2;
    for (auto& [s, ic] : g.ui.inputs) {
        ImGui::PushID(s);
        bool editing = g.editing.count(s) != 0;
        ImGui::Spacing();
        ColorDot(kLayerCol[s % 8]);
        if (gFontBold) ImGui::PushFont(gFontBold);
        ImGui::TextUnformatted(SlotName(s).c_str());
        if (gFontBold) ImGui::PopFont();
        ImGui::SameLine(ImGui::GetContentRegionMax().x - btnW);
        if (ImGui::SmallButton(editing ? "Listo" : "Editar")) {
            if (editing) g.editing.erase(s); else g.editing.insert(s);
        }
        if (!editing) {
            ImVec4 col;
            std::string st = SlotStatus(s, col);
            Wrapped(col, "%s", st.c_str());
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "%s", ic.name.c_str());
            Field("Nombre");
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputTextWithHint("##nombre", "p. ej. Cam A", buf, sizeof(buf))) {
                ic.name = buf;
                SanitizeName(ic.name);
                MarkDirty();
            }
            int c = (ic.device >= 0 && ic.device < (int)g.conns.size()) ? ic.device : -1;
            Field("Conector");
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##conector", c >= 0 ? g.conns[c].info.name.c_str() : "Elegir conector...")) {
                if (ImGui::Selectable("Ninguno", c < 0)) { ic.device = -1; MarkDirty(); }
                for (int k = 0; k < (int)g.conns.size(); ++k) {
                    if (!g.conns[k].info.hasInput) continue;
                    std::string why;
                    bool ok = ConnectorAvailable(k, s, &why);
                    std::string lab = g.conns[k].info.name + (ok ? "" : "   (" + why + ")");
                    ImGui::BeginDisabled(!ok);
                    if (ImGui::Selectable(lab.c_str(), k == c)) { ic.device = k; MarkDirty(); }
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
            ImU32 border = kLayerCol[s % 8];
            int w = 0, h = 0;
            ID3D11ShaderResourceView* srv = nullptr;
            bool signal = false;
            const char* empty = "Sin conector";
            if (c >= 0) {
                Connector& k = g.conns[c];
                if (BusyByOther(c)) empty = "En uso por otro programa";
                else if (Capturing(c)) {
                    signal = k.demoPattern >= 0 || (k.cap && k.cap->GetStatus().signal);
                    if (signal) srv = GrabSRV(c, w, h, refs);
                    empty = "Sin señal";
                } else if (!k.capErr.empty()) empty = "No se pudo abrir";
                else empty = "Abriendo...";
            }
            PreviewBox(srv, w, h, empty, border);
            ImVec4 col;
            std::string st = SlotStatus(s, col);
            Wrapped(col, "%s", st.c_str());
            if (c >= 0 && g.conns[c].cap) {
                auto stt = g.conns[c].cap->GetStatus();
                if (!stt.note.empty()) Wrapped(kAmber, "%s", stt.note.c_str());
                if (stt.signal) {
                    Field("Niveles");
                    int lv = ic.fullLevels ? 1 : 0;
                    const char* lvs[] = {"Vídeo (64-940)", "Full (0-1023)"};
                    ImGui::SetNextItemWidth(-1);
                    if (ImGui::Combo("##niveles", &lv, lvs, 2)) { ic.fullLevels = lv == 1; MarkDirty(); }
                    Tip("Cómo codifica el equipo de origen la señal. Lo normal en SDI es Vídeo, sobre todo en YUV. "
                        "Si los negros se ven aplastados y los blancos quemados, prueba Full; si se ve lavada, Vídeo.");
                    if (stt.looksFull && !ic.fullLevels)
                        Wrapped(kAmber, stt.sampling == "RGB 4:4:4"
                                            ? "La imagen tiene valores fuera de 64-940: probablemente llega en Full."
                                            : "Los negros bajan bastante de 64: probablemente llega en Full.");
                    if (stt.looksLegal && ic.fullLevels)
                        Wrapped(kAmber, "Nada pasa de 64-940 y la imagen se recorta justo en 940 o 64: probablemente llega en Vídeo.");
                }
                if (stt.signal && stt.contentBits == 8)
                    Hint("La señal SDI va en 10 bits, pero lo que llega solo usa 8: el equipo de origen está sacando 8 bits.");
                if (stt.signal && stt.contentBits == 0 && g.conns[c].cap->TenBit())
                    Hint("Profundidad del contenido sin medir: la imagen tiene muy pocos valores distintos "
                         "(barras, plano liso). Se mide en cuanto haya una imagen normal.");
                if (stt.signal && g.out && g.outFps > 0 && std::fabs(stt.fps - g.outFps) > 0.01)
                    Wrapped(kAmber, "Cadencia distinta a la salida: se repiten o descartan fotogramas.");
                if (SourceStutters(stt))
                    Wrapped(kAmber, "Llegan %.0f fotogramas repetidos por segundo: el equipo de origen no da abasto y "
                                    "repite imágenes. Los tirones vienen de la señal, no de Rotato.",
                            stt.repeatsPerSec);
            }
            if (c >= 0 && !g.conns[c].capErr.empty()) Wrapped(kRed, "%s", g.conns[c].capErr.c_str());
            {   // a la derecha, como Editar/Listo, y en rojo
                const char* ql = "Quitar entrada";
                const float qw = ImGui::CalcTextSize(ql).x + ImGui::GetStyle().FramePadding.x * 2;
                ImGui::Spacing();
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - qw));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.55f, .17f, .17f, 1));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(.70f, .21f, .21f, 1));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.80f, .25f, .25f, 1));
                if (ImGui::Button(ql)) removeSlot = s;
                ImGui::PopStyleColor(3);
            }
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::PopID();
    }
    if (removeSlot >= 0) {
        g.ui.inputs.erase(removeSlot);
        g.editing.erase(removeSlot);
        MarkDirty();
    }
    ImGui::Spacing();
    if ((int)g.ui.inputs.size() < kMaxInputs && ImGui::Button("+  Añadir entrada", ImVec2(-1, 0))) {
        int s = 0;
        while (g.ui.inputs.count(s)) ++s;
        g.ui.inputs[s] = InputConfig();
        g.editing.insert(s);
        MarkDirty();
    }
    if (g.ui.inputs.empty()) Hint("Añade una entrada por cada cámara o señal y elige su conector.");
}

static void OutputSection() {
    ImGui::Spacing();
    Section("Salida");
    int c = (g.ui.output.device >= 0 && g.ui.output.device < (int)g.conns.size()) ? g.ui.output.device : -1;
    Field("Conector");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##salida", c >= 0 ? g.conns[c].info.name.c_str() : "Elegir conector de salida...")) {
        if (ImGui::Selectable("Ninguno", c < 0)) {
            g.ui.output.device = -1;
            MarkDirty();
            g.pending.push_back([] { StopOutput(); });
        }
        for (int k = 0; k < (int)g.conns.size(); ++k) {
            const DeviceInfo& d = g.conns[k].info;
            if (!d.hasOutput || !d.active) continue;
            std::string why;
            int slot = SlotOfConnector(k);
            if (BusyByOther(k)) why = "en uso por otro programa";
            else if (slot >= 0 && HalfDuplex(k)) why = "es la " + SlotName(slot);
            std::string lab = d.name + (why.empty() ? "" : "   (" + why + ")");
            ImGui::BeginDisabled(!why.empty());
            if (ImGui::Selectable(lab.c_str(), k == c)) {
                g.ui.output.device = k;
                MarkDirty();
                g.pending.push_back([] { StartOutput(); });
            }
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    const char* cur = g.ui.output.mode == "auto" ? "Automático" : g.ui.output.mode.c_str();
    Field("Formato");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##formato", cur)) {
        if (ImGui::Selectable("Automático (como la primera entrada con señal)", g.ui.output.mode == "auto")) {
            g.ui.output.mode = "auto";
            MarkDirty();
            g.pending.push_back([] { StartOutput(); });
        }
        for (const std::string& m : StandardModeKeys())
            if (ImGui::Selectable(m.c_str(), g.ui.output.mode == m)) {
                g.ui.output.mode = m;
                MarkDirty();
                g.pending.push_back([] { StartOutput(); });
            }
        ImGui::EndCombo();
    }
    if (g.out || g.demoOut) Wrapped(kBlue, "Saliendo en %s", g.outModeName.c_str());
    if ((g.out || g.demoOut) && !g.outNote.empty()) Wrapped(kAmber, "%s", g.outNote.c_str());
    else if (c >= 0 && !g.outErr.empty()) Wrapped(kRed, "%s", g.outErr.c_str());
    else if (c < 0) Hint("Sin salida. Solo se ofrecen conectores libres.");
    // Calidad: afecta a toda la salida, no a una capa
    ImGui::Spacing();
    // Encabezado plegable propio: mismo ancho y esquinas que el resto de controles.
    static bool qualityOpen = false;
    if (g.openQuality >= 0) { qualityOpen = g.openQuality == 1; g.openQuality = -1; }
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float fs = ImGui::GetFontSize();
        if (ImGui::Button("##calidad", ImVec2(-1, 0))) qualityOpen = !qualityOpen;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 pad = ImGui::GetStyle().FramePadding;
        ImGui::RenderArrow(dl, ImVec2(p.x + pad.x + 2, p.y + pad.y), ImGui::GetColorU32(ImGuiCol_Text),
                           qualityOpen ? ImGuiDir_Down : ImGuiDir_Right, 0.7f);
        dl->AddText(ImVec2(p.x + pad.x + fs + 8, p.y + pad.y), ImGui::GetColorU32(ImGuiCol_Text), "Ajustes de la tarjeta");
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();
    }
    if (qualityOpen) {
        ImGui::PushItemWidth(-1);
        Field("Profundidad");
        int bits = g.ui.output.tenBit ? 0 : 1;
        const char* bitNames[] = {"10 bits", "8 bits"};
        if (ImGui::Combo("##bits", &bits, bitNames, 2)) {
            g.ui.output.tenBit = bits == 0;
            MarkDirty();
            g.pending.push_back([] {  // reabrir capturas y salida con el nuevo formato
                for (int c = 0; c < (int)g.conns.size(); ++c) CloseCapture(c);
                ManageCaptures();
                StartOutput();
                if (!g.out) { std::lock_guard<std::mutex> lk(g.gpu); std::string e; g.comp.SetOutputSize(g.comp.OutputWidth(), g.comp.OutputHeight(), g.ui.output.tenBit, e); }
            });
        }
        Tip("10 bits en entrada y salida: sin bandas en degradados. Mismo retardo; solo un 33 % más de datos por fotograma.");
        Field("Preroll (latencia)");
        int pr = g.ui.output.preroll;
        if (ImGui::SliderInt("##preroll", &pr, 1, 4)) {
            g.ui.output.preroll = pr;
            MarkDirty();
            g.pending.push_back([] { StartOutput(); });
        }
        Tip("Fotogramas en cola en la tarjeta. 2 = baja latencia; súbelo a 3 si aparecen fotogramas tardíos.");
        ImGui::PopItemWidth();
    }
    if (!g.driverVer.empty() || !g.ajaVer.empty()) {
        ImGui::Spacing();
        std::string drivers;
        if (!g.driverVer.empty()) drivers = "Desktop Video " + g.driverVer;
        if (!g.ajaVer.empty()) drivers += (drivers.empty() ? "" : "  ·  ") + std::string("AJA ") + g.ajaVer;
        Hint(drivers.c_str());
    }
}

// Paneles laterales: el hueco de la barra de desplazamiento está siempre reservado, así el
// contenido no cambia de ancho al desplegar o plegar entradas; la barra solo se ve si hace falta.
static void PushPanelScrollbar(bool scrolls) {
    const float a = scrolls ? 1.0f : 0.0f;
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(1, 1, 1, .14f * a));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1, 1, 1, .24f * a));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1, 1, 1, .32f * a));
}

static void LeftPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    InputsPanel(refs);
    OutputSection();
}

// ============================================================ editor (centro)
static std::string LayerLabel(const LayerConfig& l) {
    std::string s = "Capa " + std::to_string(l.id) + " · " + SlotShort(l.input);
    if (l.cropMode && l.cropOn) s += " (recorte)";
    return s;
}

static void EditorPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    ID3D11ShaderResourceView* srv = nullptr;
    int ow, oh;
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        srv = g.comp.OutputSRV();
        if (srv) { srv->AddRef(); refs.push_back(srv); }
        ow = g.comp.OutputWidth();
        oh = g.comp.OutputHeight();
    }
    if (!srv || ow <= 0) return;

    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.y = std::max(50.0f, avail.y - ImGui::GetFrameHeightWithSpacing());
    float s = std::min(avail.x / ow, avail.y / oh);
    ImVec2 size(ow * s, oh * s);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    p0.x += (avail.x - size.x) * 0.5f;
    p0.y += (avail.y - size.y) * 0.5f;
    ImGui::SetCursorScreenPos(p0);
    ImGui::Image(Tex(srv), size);
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##lienzo", size);
    bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive(), clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRect(ImVec2(p0.x - 1, p0.y - 1), ImVec2(p0.x + size.x + 1, p0.y + size.y + 1), IM_COL32(255, 255, 255, 30));
    dl->PushClipRect(p0, ImVec2(p0.x + size.x, p0.y + size.y), true);

    LayoutConfig* L = CurrentLayout();
    if (L) {
        if (g.selLayer >= (int)L->layers.size()) g.selLayer = -1;
        auto cellRect = [&](const LayerConfig& l, ImVec2& a, ImVec2& b) {
            a = ImVec2(p0.x + l.cell[0] * size.x, p0.y + l.cell[1] * size.y);
            b = ImVec2(a.x + l.cell[2] * size.x, a.y + l.cell[3] * size.y);
        };
        ImVec2 m = ImGui::GetMousePos();
        for (int pass = 0; pass < 2; ++pass)  // la seleccionada se dibuja la última, por encima
            for (int i = 0; i < (int)L->layers.size(); ++i) {
                bool sel = i == g.selLayer;
                if ((pass == 1) != sel) continue;
                const LayerConfig& l = L->layers[i];
                ImU32 col = LayerColor(l);
                ImVec2 a, b;
                cellRect(l, a, b);
                if (!SlotHasConnector(l.input)) {
                    dl->AddRectFilled(a, b, Alpha(col, 24));
                    const char* t = g.ui.inputs.count(l.input) ? "sin conector" : "sin entrada";
                    ImVec2 ts = ImGui::CalcTextSize(t);
                    dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), Alpha(col, 170), t);
                }
                // La seleccionada se marca solo con el borde (con un filo oscuro para que se vea sobre
                // cualquier imagen) y los tiradores: nada encima de la imagen que cambie su contraste.
                if (sel) {
                    dl->AddRect(ImVec2(a.x - 1, a.y - 1), ImVec2(b.x + 1, b.y + 1), IM_COL32(0, 0, 0, 200), 0, 0, 5.0f);
                    dl->AddRect(a, b, col, 0, 0, 2.5f);
                } else {
                    dl->AddRect(a, b, Alpha(col, 150), 0, 0, 1.0f);
                }
                std::string lab = LayerLabel(l);
                if (l.rotation) lab += "  " + std::to_string(l.rotation) + "°";
                ImVec2 ts = ImGui::CalcTextSize(lab.c_str());
                dl->PushClipRect(a, b, true);
                dl->AddRectFilled(ImVec2(a.x + 3, a.y + 3), ImVec2(a.x + 11 + ts.x, a.y + 7 + ts.y), sel ? col : IM_COL32(0, 0, 0, 170), 4);
                dl->AddText(ImVec2(a.x + 7, a.y + 5), sel ? IM_COL32(10, 10, 12, 255) : col, lab.c_str());
                dl->PopClipRect();
                if (sel)
                    for (float hx : {a.x, (a.x + b.x) / 2, b.x})
                        for (float hy : {a.y, (a.y + b.y) / 2, b.y})
                            if (!(hx == (a.x + b.x) / 2 && hy == (a.y + b.y) / 2)) {
                                dl->AddRectFilled(ImVec2(hx - 5, hy - 5), ImVec2(hx + 5, hy + 5), IM_COL32(255, 255, 255, 255), 2);
                                dl->AddRect(ImVec2(hx - 5, hy - 5), ImVec2(hx + 5, hy + 5), col, 2, 0, 2);
                            }
            }

        static int dragMode = 0;  // 1 izq, 2 dcha, 4 arriba, 8 abajo, 16 mover
        static float startCell[4];
        static ImVec2 startMouse;
        auto edgeMask = [&](const LayerConfig& l) {
            ImVec2 a, b;
            cellRect(l, a, b);
            const float t = 7 * g.dpi;
            if (m.x < a.x - t || m.x > b.x + t || m.y < a.y - t || m.y > b.y + t) return 0;
            int e = 0;
            if (std::fabs(m.x - a.x) < t) e |= 1;
            if (std::fabs(m.x - b.x) < t) e |= 2;
            if (std::fabs(m.y - a.y) < t) e |= 4;
            if (std::fabs(m.y - b.y) < t) e |= 8;
            if (!e && m.x > a.x && m.x < b.x && m.y > a.y && m.y < b.y) e = 16;
            return e;
        };
        auto cursorFor = [](int e) {
            if ((e & 3) && (e & 12)) ImGui::SetMouseCursor(((e & 1) != 0) == ((e & 4) != 0) ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
            else if (e & 3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            else if (e & 12) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            else if (e & 16) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        };
        if (hovered && g.selLayer >= 0 && !active) cursorFor(edgeMask(L->layers[g.selLayer]));
        if (active) cursorFor(dragMode);
        if (clicked) {
            dragMode = 0;
            if (g.selLayer >= 0) dragMode = edgeMask(L->layers[g.selLayer]);
            if (!dragMode) {  // la capa de delante bajo el ratón (la última del vector)
                g.selLayer = -1;
                for (int i = (int)L->layers.size() - 1; i >= 0; --i)
                    if (edgeMask(L->layers[i]) == 16) { g.selLayer = i; dragMode = 16; break; }
            }
            if (g.selLayer >= 0) {
                memcpy(startCell, L->layers[g.selLayer].cell, sizeof(startCell));
                startMouse = m;
            }
        }
        if (active && g.selLayer >= 0 && dragMode && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
            float dx = (m.x - startMouse.x) / size.x, dy = (m.y - startMouse.y) / size.y;
            float x0 = startCell[0], y0 = startCell[1], x1 = x0 + startCell[2], y1 = y0 + startCell[3];
            if (dragMode == 16) {
                float w = startCell[2], h = startCell[3];
                float nx = std::clamp(x0 + dx, 0.0f, 1.0f - w), ny = std::clamp(y0 + dy, 0.0f, 1.0f - h);
                float sx = Snap(nx), sx1 = Snap(nx + w);
                nx = (sx != nx) ? sx : (sx1 != nx + w ? sx1 - w : nx);
                float sy = Snap(ny), sy1 = Snap(ny + h);
                ny = (sy != ny) ? sy : (sy1 != ny + h ? sy1 - h : ny);
                x0 = nx; y0 = ny; x1 = nx + w; y1 = ny + h;
            } else {
                if (dragMode & 1) x0 = Snap(std::clamp(x0 + dx, 0.0f, 1.0f));
                if (dragMode & 2) x1 = Snap(std::clamp(x1 + dx, 0.0f, 1.0f));
                if (dragMode & 4) y0 = Snap(std::clamp(y0 + dy, 0.0f, 1.0f));
                if (dragMode & 8) y1 = Snap(std::clamp(y1 + dy, 0.0f, 1.0f));
            }
            float* c = L->layers[g.selLayer].cell;
            c[0] = std::min(x0, x1); c[1] = std::min(y0, y1);
            c[2] = std::fabs(x1 - x0); c[3] = std::fabs(y1 - y0);
            ClampCell(c);
            MarkDirty();
        }
    }
    dl->PopClipRect();

    // Barra bajo el lienzo
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + size.y + ImGui::GetStyle().ItemSpacing.y));
    ImGui::Checkbox("Imantar a rejilla", &g.snap);
    Tip("Al mover o redimensionar, las capas se ajustan a mitades, tercios, cuartos y sextos.");

    std::string info = std::to_string(ow) + "×" + std::to_string(oh);
    float iw = ImGui::CalcTextSize(info.c_str()).x;
    {  // atajos, solo si caben sin pisar la resolución
        const char* longH = "Clic: seleccionar  ·  Arrastrar: mover  ·  Bordes: tamaño  ·  Ctrl+C/V/D: copiar, pegar, duplicar  ·  Supr: borrar  ·  1-9: layout";
        const char* shortH = "Supr: borrar  ·  1-9: layout";
        ImGui::SameLine();
        float room = (p0.x + size.x - iw - 20) - ImGui::GetCursorScreenPos().x;
        if (ImGui::CalcTextSize(longH).x < room) ImGui::TextDisabled("%s", longH);
        else if (ImGui::CalcTextSize(shortH).x < room) ImGui::TextDisabled("%s", shortH);
        else ImGui::NewLine();
    }
    ImGui::SameLine(p0.x + size.x - ImGui::GetWindowPos().x - iw);
    ImGui::TextDisabled("%s", info.c_str());
}

// Recorte sobre la imagen de la entrada.
static void CropEditor(LayerConfig& l, std::vector<ID3D11ShaderResourceView*>& refs) {
    int conn = SlotHasConnector(l.input) ? g.ui.inputs[l.input].device : -1;
    int w = 0, h = 0;
    ID3D11ShaderResourceView* srv = conn >= 0 && Capturing(conn) ? GrabSRV(conn, w, h, refs) : nullptr;
    if (!srv || w <= 0) {
        Hint("Conecta una señal a esta entrada para dibujar el recorte sobre su imagen.");
        return;
    }
    if (l.cropMode != 2) {
        float c[4] = {0, 0, 1, 1};
        if (l.cropMode == 1) memcpy(c, l.crop, sizeof(c));
        l.crop[0] = c[0] * w; l.crop[1] = c[1] * h; l.crop[2] = c[2] * w; l.crop[3] = c[3] * h;
        l.cropMode = 2;
        MarkDirty();
    }
    float tw = ImGui::GetContentRegionAvail().x;
    float s = tw / w;
    ImVec2 size(tw, h * s);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::Image(Tex(srv), size);
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##recorte", size);
    bool active = ImGui::IsItemActive(), hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 a(p0.x + l.crop[0] * s, p0.y + l.crop[1] * s), b(a.x + l.crop[2] * s, a.y + l.crop[3] * s);
    ImU32 shade = IM_COL32(0, 0, 0, 160);
    dl->AddRectFilled(p0, ImVec2(p0.x + size.x, a.y), shade);
    dl->AddRectFilled(ImVec2(p0.x, b.y), ImVec2(p0.x + size.x, p0.y + size.y), shade);
    dl->AddRectFilled(ImVec2(p0.x, a.y), ImVec2(a.x, b.y), shade);
    dl->AddRectFilled(ImVec2(b.x, a.y), ImVec2(p0.x + size.x, b.y), shade);
    dl->AddRect(a, b, LayerColor(l), 0, 0, 2);

    ImVec2 m = ImGui::GetMousePos();
    static int mode = 0;
    static float start[4];
    static ImVec2 sm;
    auto mask = [&]() {
        const float t = 7 * g.dpi;
        if (m.x < a.x - t || m.x > b.x + t || m.y < a.y - t || m.y > b.y + t) return 0;
        int e = 0;
        if (std::fabs(m.x - a.x) < t) e |= 1;
        if (std::fabs(m.x - b.x) < t) e |= 2;
        if (std::fabs(m.y - a.y) < t) e |= 4;
        if (std::fabs(m.y - b.y) < t) e |= 8;
        return e ? e : 16;
    };
    if (hovered && !active) {
        int e = mask();
        if ((e & 3) && (e & 12)) ImGui::SetMouseCursor(((e & 1) != 0) == ((e & 4) != 0) ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
        else if (e & 3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (e & 12) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        else if (e & 16) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        mode = mask();
        if (!mode) {
            mode = 2 | 8;
            l.crop[0] = (m.x - p0.x) / s; l.crop[1] = (m.y - p0.y) / s; l.crop[2] = l.crop[3] = 1;
        }
        memcpy(start, l.crop, sizeof(start));
        sm = m;
    }
    if (active && mode && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
        float dx = (m.x - sm.x) / s, dy = (m.y - sm.y) / s;
        float x0 = start[0], y0 = start[1], x1 = x0 + start[2], y1 = y0 + start[3];
        if (mode == 16) {
            float cw = start[2], ch = start[3];
            x0 = std::clamp(x0 + dx, 0.0f, (float)w - cw); y0 = std::clamp(y0 + dy, 0.0f, (float)h - ch);
            x1 = x0 + cw; y1 = y0 + ch;
        } else {
            if (mode & 1) x0 += dx;
            if (mode & 2) x1 += dx;
            if (mode & 4) y0 += dy;
            if (mode & 8) y1 += dy;
        }
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);
        if (l.cropLock && mode != 16) {  // mantener la proporción de la imagen: zoom sin deformar
            const float A = (float)w / h;
            bool horiz = (mode & 3) != 0, vert = (mode & 12) != 0;
            float cw = x1 - x0, ch = y1 - y0;
            if (horiz && !vert) ch = cw / A;
            else if (vert && !horiz) cw = ch * A;
            else cw = std::max(cw, ch * A), ch = cw / A;
            // anclado en el lado/esquina contraria; sin salirse de la imagen
            float ax = (mode & 1) ? x1 : x0, ay = (mode & 4) ? y1 : y0;
            if (horiz && !vert) ay = std::clamp((start[1] + start[3] / 2) - ch / 2, 0.0f, std::max(0.0f, (float)h - ch));
            if (vert && !horiz) ax = std::clamp((start[0] + start[2] / 2) - cw / 2, 0.0f, std::max(0.0f, (float)w - cw));
            float maxW = (mode & 1) ? ax : (float)w - ax, maxH = (mode & 4) ? ay : (float)h - ay;
            if (horiz && !vert) maxH = (float)h;
            if (vert && !horiz) maxW = (float)w;
            float s = std::min({1.0f, maxW / std::max(cw, 1.0f), maxH / std::max(ch, 1.0f)});
            cw *= s; ch *= s;
            if (horiz && !vert) { x0 = (mode & 1) ? ax - cw : ax; x1 = x0 + cw; y0 = ay; y1 = ay + ch; }
            else if (vert && !horiz) { y0 = (mode & 4) ? ay - ch : ay; y1 = y0 + ch; x0 = ax; x1 = ax + cw; }
            else { x0 = (mode & 1) ? ax - cw : ax; x1 = x0 + cw; y0 = (mode & 4) ? ay - ch : ay; y1 = y0 + ch; }
        }
        x0 = std::round(std::clamp(x0, 0.0f, (float)w)); x1 = std::round(std::clamp(x1, 0.0f, (float)w));
        y0 = std::round(std::clamp(y0, 0.0f, (float)h)); y1 = std::round(std::clamp(y1, 0.0f, (float)h));
        if (x1 - x0 >= 8 && y1 - y0 >= 8) {
            l.crop[0] = x0; l.crop[1] = y0; l.crop[2] = x1 - x0; l.crop[3] = y1 - y0;
            MarkDirty();
        }
    }
    if (ImGui::DragFloat4("Recorte px", l.crop, 1.0f, 0, 8192, "%.0f")) MarkDirty();
}

// ============================================================ panel derecho
static void ResetLayout(LayoutConfig& L) {
    if (!L.saved.empty()) {  // versión guardada por el usuario
        L.layers = L.saved;
        return;
    }
    if (L.preset >= 0) {  // plantilla: geometría original, conservando entradas, recortes e id
        std::vector<LayerConfig> layers = PresetLayout(L.preset).layers;
        for (auto& p : layers)  // la capa con el mismo número conserva su entrada y su recorte
            for (auto& cur : L.layers)
                if (cur.id == p.id) {
                    p.input = cur.input;
                    p.cropMode = cur.cropMode;
                    p.cropOn = cur.cropOn;
                    p.cropLock = cur.cropLock;
                    memcpy(p.crop, cur.crop, sizeof(p.crop));
                }
        L.layers = layers;
    }
}

static bool Modified(const LayoutConfig& L) {
    if (!CanReset(L)) return true;
    LayoutConfig r = L;
    ResetLayout(r);
    return !SameLayers(L.layers, r.layers);
}

// Divide una capa en varias, cada una con el recorte de una cámara del multiview.
static void SplitLayer(LayoutConfig& L, int idx, int mode) {
    LayerConfig base = L.layers[idx];
    int w, h;
    SourceSize(base.input, w, h);
    const float W = (float)w, H = (float)h, *c = base.cell;
    struct R { float x, y, w, h; };
    std::vector<R> src, cells;
    switch (mode) {
        case 0:  // 2 lado a lado
            src = {{0, 0, W / 2, H}, {W / 2, 0, W / 2, H}};
            cells = {{c[0], c[1], c[2] / 2, c[3]}, {c[0] + c[2] / 2, c[1], c[2] / 2, c[3]}};
            break;
        case 1:  // 2 lado a lado, 16:9 con bandas negras arriba y abajo
            src = {{0, H / 4, W / 2, H / 2}, {W / 2, H / 4, W / 2, H / 2}};
            cells = {{c[0], c[1], c[2] / 2, c[3]}, {c[0] + c[2] / 2, c[1], c[2] / 2, c[3]}};
            break;
        case 2:  // 2 arriba y abajo
            src = {{0, 0, W, H / 2}, {0, H / 2, W, H / 2}};
            cells = {{c[0], c[1], c[2], c[3] / 2}, {c[0], c[1] + c[3] / 2, c[2], c[3] / 2}};
            break;
        default:  // quad
            src = {{0, 0, W / 2, H / 2}, {W / 2, 0, W / 2, H / 2}, {0, H / 2, W / 2, H / 2}, {W / 2, H / 2, W / 2, H / 2}};
            cells = {{c[0], c[1], c[2] / 2, c[3] / 2}, {c[0] + c[2] / 2, c[1], c[2] / 2, c[3] / 2},
                     {c[0], c[1] + c[3] / 2, c[2] / 2, c[3] / 2}, {c[0] + c[2] / 2, c[1] + c[3] / 2, c[2] / 2, c[3] / 2}};
            break;
    }
    L.layers.erase(L.layers.begin() + idx);
    int nextId = std::max(NextLayerId(L), base.id + 1);
    std::vector<LayerConfig> nl;
    for (size_t k = 0; k < src.size(); ++k) {
        LayerConfig l = base;
        l.cropMode = 2;
        l.cropOn = true;
        l.crop[0] = src[k].x; l.crop[1] = src[k].y; l.crop[2] = src[k].w; l.crop[3] = src[k].h;
        l.cell[0] = cells[k].x; l.cell[1] = cells[k].y; l.cell[2] = cells[k].w; l.cell[3] = cells[k].h;
        l.id = k == 0 ? base.id : nextId++;
        nl.push_back(l);
    }
    // la primera queda delante: se insertan en orden inverso de dibujo
    L.layers.insert(L.layers.begin() + idx, nl.rbegin(), nl.rend());
}

static void NewLayoutPopup() {
    if (!ImGui::BeginPopup("nuevo")) return;
    ImGui::TextDisabled("Plantillas");
    for (int k = 0; k < PresetCount(); ++k)
        if (ImGui::Selectable(PresetName(k))) AddLayout(PresetLayout(k));
    if (!g.ui.templates.empty()) {
        ImGui::Separator();
        ImGui::TextDisabled("Mis plantillas");
        int del = -1;
        for (int t = 0; t < (int)g.ui.templates.size(); ++t) {
            ImGui::PushID(t);
            float xw = ImGui::GetFrameHeight();
            if (ImGui::Selectable(g.ui.templates[t].name.c_str(), false, 0, ImVec2(ImGui::GetContentRegionAvail().x - xw - 6, 0))) {
                LayoutConfig L = g.ui.templates[t];
                L.preset = -1;
                L.saved = L.layers;  // restablecer vuelve a la plantilla
                AddLayout(L);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) del = t;
            Tip("Borrar esta plantilla");
            ImGui::PopID();
        }
        if (del >= 0) {
            g.ui.templates.erase(g.ui.templates.begin() + del);
            MarkDirty();
        }
    }
    ImGui::Separator();
    ImGui::TextDisabled("Rejilla");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
    ImGui::SliderInt("Columnas", &g.gridCols, 1, 4);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
    ImGui::SliderInt("Filas", &g.gridRows, 1, 4);
    if (ImGui::RadioButton("Horizontal", !g.gridVertical)) g.gridVertical = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Vertical (monitor girado)", g.gridVertical)) g.gridVertical = true;
    // Miniatura de la rejilla tal como se verá en el monitor
    {
        float bw = ImGui::GetFontSize() * (g.gridVertical ? 4.5f : 8), bh = ImGui::GetFontSize() * (g.gridVertical ? 8 : 4.5f);
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (int r = 0; r < g.gridRows; ++r)
            for (int q = 0; q < g.gridCols; ++q) {
                ImVec2 a(p.x + q * bw / g.gridCols, p.y + r * bh / g.gridRows);
                ImVec2 b(a.x + bw / g.gridCols - 2, a.y + bh / g.gridRows - 2);
                dl->AddRectFilled(a, b, Alpha(kLayerCol[(r * g.gridCols + q) % 8], 120), 3);
            }
        ImGui::Dummy(ImVec2(bw, bh));
    }
    if (ImGui::Button("Crear rejilla")) {
        std::vector<int> ins;
        for (auto& [s, ic] : g.ui.inputs) ins.push_back(s);
        LayoutConfig L = GridLayout(g.gridCols, g.gridRows, g.gridVertical, ins);
        L.saved = L.layers;
        AddLayout(L);
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    if (ImGui::Selectable("Vacío")) {
        LayoutConfig L;
        L.name = "Layout " + std::to_string(g.ui.layouts.size() + 1);
        AddLayout(L);
    }
    ImGui::EndPopup();
}

static void ScaleSection(LayerConfig& l);

// ---- LUTs
// Lee (o vuelve a leer) un LUT de la biblioteca y lo sube a la GPU.
static void LoadLutEntry(const LutEntry& e) {
    Lut3D lut;
    std::string err;
    const bool ok = LoadCube(e.path, lut, err);
    std::lock_guard<std::mutex> lk(g.gpu);
    App::LutRuntime& rt = g.lutRt[e.id];
    if (rt.handle >= 0) g.comp.DestroyLut(rt.handle);
    rt = App::LutRuntime();
    if (!ok) { rt.err = err; return; }
    rt.handle = g.comp.CreateLut(lut, err);
    if (rt.handle < 0) { rt.err = err; return; }
    rt.size = lut.size;
    rt.from1D = lut.from1D;
}

static const LutEntry* FindLut(const std::string& id) {
    for (const LutEntry& e : g.ui.luts)
        if (e.id == id) return &e;
    return nullptr;
}

// Añade un .cube a la biblioteca (si ya estaba, lo reutiliza y lo vuelve a leer). Devuelve su id.
static std::string AddLut(const std::string& path) {
    for (const LutEntry& e : g.ui.luts)
        if (e.path == path) { LoadLutEntry(e); return e.id; }
    LutEntry e;
    for (int n = 1;; ++n) {
        e.id = "l" + std::to_string(n);
        if (!FindLut(e.id)) break;
    }
    e.path = path;
    g.ui.luts.push_back(e);
    LoadLutEntry(e);
    MarkDirty();
    return e.id;
}

// Quita un LUT de la biblioteca: las capas que lo usaban se quedan sin LUT.
static void RemoveLut(const std::string& id) {
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        auto it = g.lutRt.find(id);
        if (it != g.lutRt.end()) {
            if (it->second.handle >= 0) g.comp.DestroyLut(it->second.handle);
            g.lutRt.erase(it);
        }
    }
    auto& v = g.ui.luts;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const LutEntry& e) { return e.id == id; }), v.end());
    auto fix = [&](std::vector<LayerConfig>& ls) {
        for (auto& l : ls)
            if (l.lut == id) l.lut.clear();
    };
    for (auto& L : g.ui.layouts) { fix(L.layers); fix(L.saved); }
    for (auto& L : g.ui.templates) { fix(L.layers); fix(L.saved); }
    MarkDirty();
}

static std::string ChooseCubeFile() {
    wchar_t file[1024] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = gHwnd;
    ofn.lpstrFilter = L"LUT 3D (*.cube)\0*.cube\0Todos los archivos\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = L"Cargar LUT";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, file, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 1 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, file, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static std::string LutLabel(const std::string& id) {
    const LutEntry* e = FindLut(id);
    if (!e) return "Sin LUT";
    std::string s = LutFileName(e->path);
    std::lock_guard<std::mutex> lk(g.gpu);
    auto it = g.lutRt.find(id);
    if (it == g.lutRt.end() || it->second.handle < 0) s += "  (no se puede leer)";
    return s;
}

static void LutSection(LayerConfig& l) {
    Field("LUT");
    ImGui::SetNextItemWidth(-1);
    {
        const float cw = ImGui::GetContentRegionAvail().x;
        ImGui::SetNextWindowSizeConstraints(ImVec2(cw, 0), ImVec2(cw, FLT_MAX));
    }
    if (ImGui::BeginCombo("##lut", l.lut.empty() ? "Sin LUT" : LutLabel(l.lut).c_str())) {
        if (ImGui::Selectable("Sin LUT", l.lut.empty())) { l.lut.clear(); MarkDirty(); }
        if (!g.ui.luts.empty()) ImGui::Separator();
        std::string toRemove;
        for (const LutEntry& e : g.ui.luts) {
            ImGui::PushID(e.id.c_str());
            const float xw = ImGui::GetFrameHeight();
            if (ImGui::Selectable(LutLabel(e.id).c_str(), l.lut == e.id, 0, ImVec2(ImGui::GetContentRegionAvail().x - xw - 4, 0))) {
                l.lut = e.id;
                MarkDirty();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", e.path.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) toRemove = e.id;
            ImGui::PopID();
        }
        if (!toRemove.empty()) RemoveLut(toRemove);
        ImGui::Separator();
        if (ImGui::Selectable("Cargar .cube...")) {
            std::string p = ChooseCubeFile();
            if (!p.empty()) { l.lut = AddLut(p); MarkDirty(); }
        }
        ImGui::EndCombo();
    }
    Tip("LUT 3D .cube (17, 33 o 65 puntos) aplicado a esta capa. Va a la resolución de la entrada, antes de escalar, "
        "con interpolación tetraédrica y sin retraso. Varias capas de la misma entrada pueden llevar LUTs distintos. "
        "Los .cube suelen esperar la señal en rango completo (0-1): así trabaja Rotato una vez leída la entrada con su "
        "ajuste de niveles.");
    if (!l.lut.empty()) {
        const LutEntry* e = FindLut(l.lut);
        std::string info, err;
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            auto it = g.lutRt.find(l.lut);
            if (it != g.lutRt.end()) {
                err = it->second.err;
                if (it->second.handle >= 0)
                    info = it->second.from1D ? "LUT 1D (convertido a 3D)" : std::to_string(it->second.size) + " puntos";
            }
        }
        if (!e) Wrapped(kAmber, "El LUT ya no está en la biblioteca.");
        else if (!err.empty()) {
            Wrapped(kRed, "No se puede leer %s: %s", LutFileName(e->path).c_str(), err.c_str());
            if (ImGui::SmallButton("Reintentar")) LoadLutEntry(*e);
        } else if (!info.empty()) {
            Hint(info.c_str());
        }
    }
}

// ---- copiar, pegar y duplicar capas
static void CopyLayer(const LayoutConfig& L, int idx) {
    if (idx < 0 || idx >= (int)L.layers.size()) return;
    g.clip = L.layers[idx];
    g.hasClip = true;
    g.clipLayoutUid = L.uid;
}

// Pega delante de las demás. En el mismo layout, un poco desplazada para que se vea que hay dos;
// en otro layout, en la misma posición. Devuelve el índice de la capa nueva.
static int PasteLayer(LayoutConfig& L, const LayerConfig& src, bool offset) {
    LayerConfig l = src;
    l.id = NextLayerId(L);
    if (offset) {
        const float d = 0.03f;
        float c[4] = {l.cell[0] + d, l.cell[1] + d, l.cell[2], l.cell[3]};
        ClampCell(c);
        if (std::fabs(c[0] - l.cell[0]) < 1e-4f && std::fabs(c[1] - l.cell[1]) < 1e-4f) {  // ya en el borde
            c[0] = l.cell[0] - d; c[1] = l.cell[1] - d;
            ClampCell(c);
        }
        for (int k = 0; k < 4; ++k) l.cell[k] = c[k];
    }
    L.layers.push_back(l);
    return (int)L.layers.size() - 1;
}

static void PasteClip(LayoutConfig& L) {
    if (!g.hasClip) return;
    g.selLayer = PasteLayer(L, g.clip, L.uid == g.clipLayoutUid);
    MarkDirty();
}

static void DuplicateLayer(LayoutConfig& L, int idx) {
    if (idx < 0 || idx >= (int)L.layers.size()) return;
    LayerConfig copy = L.layers[idx];
    g.selLayer = PasteLayer(L, copy, true);
    MarkDirty();
}

static void RightPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    ImGui::PushItemWidth(-ImGui::GetFontSize() * 6.0f);
    struct PopW { ~PopW() { ImGui::PopItemWidth(); } } popw;
    const ImGuiStyle& st = ImGui::GetStyle();
    const float full = ImGui::GetContentRegionAvail().x;
    LayoutConfig* L = CurrentLayout();
    if (!L) return;

    // ---- layout: nombre y, en la misma línea, guardar, restablecer y borrar
    Section("Layout");
    char nb[64];
    snprintf(nb, sizeof(nb), "%s", L->name.c_str());
    const float icon = ImGui::GetFrameHeight();
    ImGui::SetNextItemWidth(full - (icon + st.ItemSpacing.x) * 3);
    if (ImGui::InputTextWithHint("##nombreLayout", "Nombre del layout", nb, sizeof(nb))) {
        L->name = nb;
        SanitizeName(L->name);
        MarkDirty();
    }
    bool mod = Modified(*L);
    ImGui::SameLine();
    ImGui::BeginDisabled(!mod);
    if (IconButton("guardar", ICON_SAVE, "Guardar", "Guardar el layout tal como está: será su punto de restablecer.", mod)) {
        L->saved = L->layers;
        MarkDirty();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!CanReset(*L) || !mod);
    if (IconButton("restablecer", ICON_RESET, "Restablecer",
                   !L->saved.empty() ? "Restablecer: vuelve a la última versión guardada."
                                     : "Restablecer: vuelve a la plantilla original, conservando entradas y recortes.")) {
        ResetLayout(*L);
        g.selLayer = -1;
        MarkDirty();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(g.ui.layouts.size() <= 1);
    if (IconButton("borrarLayout", ICON_DELETE, "Borrar",
                   "Borrar este layout. Duplicar y guardar como plantilla: clic derecho en su pestaña.")) {
        g.ui.layouts.erase(g.ui.layouts.begin() + g.uiLayout);
        SelectLayout(std::max(0, g.uiLayout - 1));
        MarkDirty();
        ImGui::EndDisabled();
        return;
    }
    ImGui::EndDisabled();
    if (!CanReset(*L)) Hint("Layout propio sin guardar: pulsa Guardar para tener un punto de restablecer.");

    // ---- capas (la primera de la lista es la de delante)
    ImGui::Spacing();
    Section("Capas");
    int n = (int)L->layers.size();
    // Lista: la primera es la de delante (la última del vector). Arrastrar una capa arriba o abajo
    // la cambia de orden.
    for (int d = 0; d < n; ++d) {
        const int i = n - 1 - d;
        const LayerConfig& l = L->layers[i];
        ImGui::PushID(l.id);
        ColorDot(LayerColor(l));
        std::string lab = LayerLabel(l);
        if (l.rotation) lab += "   " + std::to_string(l.rotation) + "°";
        if (!l.lut.empty()) lab += "   · LUT";
        if (l.scaleCustom) lab += "   · escalado propio";
        if (ImGui::Selectable(lab.c_str(), i == g.selLayer)) g.selLayer = i;
        if (ImGui::IsItemActive() && !ImGui::IsItemHovered()) {
            const float dy = ImGui::GetMouseDragDelta(0).y;
            const int dd = d + (dy < 0 ? -1 : 1);
            if (dd >= 0 && dd < n && std::fabs(dy) > 2) {
                const int j = n - 1 - dd;
                std::swap(L->layers[i], L->layers[j]);
                if (g.selLayer == i) g.selLayer = j;
                else if (g.selLayer == j) g.selLayer = i;
                ImGui::ResetMouseDragDelta();
                MarkDirty();
            }
        }
        if (ImGui::IsItemHovered() && !ImGui::IsItemActive())
            ImGui::SetTooltip("Arrastra arriba o abajo para cambiar el orden (la primera queda delante).");
        ImGui::PopID();
    }
    if (n == 0) Hint("Sin capas. Añade una o crea un layout desde una plantilla o rejilla (+ en la barra de arriba).");
    if (IconButton("nuevaCapa", ICON_ADD, "+ Capa", "Añadir una capa delante de las demás")) {
        LayerConfig l;
        l.input = g.ui.inputs.empty() ? 0 : g.ui.inputs.begin()->first;
        l.cell[0] = l.cell[1] = 0.25f; l.cell[2] = l.cell[3] = 0.5f;
        l.id = NextLayerId(*L);
        L->layers.push_back(l);
        g.selLayer = (int)L->layers.size() - 1;
        MarkDirty();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(g.selLayer < 0);
    if (IconButton("duplicarCapa", ICON_COPY, "Duplicar",
                   "Duplicar la capa con todos sus ajustes (Ctrl+D). Ctrl+C y Ctrl+V copian y pegan, también en otro layout."))
        DuplicateLayer(*L, g.selLayer);
    ImGui::SameLine();
    if (IconButton("borrarCapa", ICON_DELETE, "Borrar", "Borrar la capa (Supr)")) {
        L->layers.erase(L->layers.begin() + g.selLayer);
        g.selLayer = -1;
        MarkDirty();
    }
    ImGui::EndDisabled();

    // ---- capa seleccionada
    if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size()) {
        LayerConfig& l = L->layers[g.selLayer];
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LayerColor(l)));
        Section(("Capa " + std::to_string(l.id)).c_str());
        ImGui::PopStyleColor();
        ImGui::PushItemWidth(-1);
        Field("Entrada");
        std::string curIn = g.ui.inputs.count(l.input) ? SlotName(l.input) : SlotName(l.input) + " (no creada)";
        if (ImGui::BeginCombo("##entradaCapa", curIn.c_str())) {
            for (auto& [s, ic] : g.ui.inputs)
                if (ImGui::Selectable(SlotName(s).c_str(), s == l.input)) { l.input = s; MarkDirty(); }
            if (g.ui.inputs.empty()) ImGui::TextDisabled("Crea entradas en el panel izquierdo.");
            ImGui::EndCombo();
        }
        Field("Rotación");
        if (IconButton("rotIzq", ICON_ROT_L, "-90°", "Girar 90° a la izquierda")) { l.rotation = (l.rotation + 270) % 360; MarkDirty(); }
        ImGui::SameLine();
        if (IconButton("rotDer", ICON_ROT_R, "+90°", "Girar 90° a la derecha")) { l.rotation = (l.rotation + 90) % 360; MarkDirty(); }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%d°", l.rotation);
        Field("Posición y tamaño  (X, Y, ancho, alto en %)");
        float pct[4] = {l.cell[0] * 100, l.cell[1] * 100, l.cell[2] * 100, l.cell[3] * 100};
        if (ImGui::DragFloat4("##posicion", pct, 0.1f, 0, 100, "%.1f")) {
            for (int k = 0; k < 4; ++k) l.cell[k] = pct[k] / 100;
            ClampCell(l.cell);
            MarkDirty();
        }
        ImGui::PopItemWidth();

        Field("Zona de la entrada");
        if (ImGui::Button("Dividir multiview...")) ImGui::OpenPopup("dividir");
        Tip("Separa en capas las cámaras de una señal multiview, "
            "cada una con su recorte.");
        if (ImGui::BeginPopup("dividir")) {
            ImGui::TextDisabled("La entrada trae...");
            const char* opts[] = {"2 cámaras lado a lado", "2 lado a lado con bandas negras (16:9)", "2 cámaras arriba y abajo",
                                  "4 cámaras (quad)"};
            for (int k = 0; k < 4; ++k)
                if (ImGui::Selectable(opts[k])) {
                    SplitLayer(*L, g.selLayer, k);
                    MarkDirty();
                }
            ImGui::EndPopup();
        }
        // Recortar · Mantener proporción · restablecer, en una línea
        bool ownCrop = l.cropMode != 0 && l.cropOn;
        if (ImGui::Checkbox("Recortar", &ownCrop)) {
            if (!ownCrop) l.cropOn = false;  // se recuerda el recorte para volver a activarlo
            else if (l.cropMode == 0) { l.cropMode = 1; l.crop[0] = l.crop[1] = 0; l.crop[2] = l.crop[3] = 1; l.cropOn = true; }
            else l.cropOn = true;
            MarkDirty();
        }
        Tip("Elige qué zona de la entrada muestra esta capa: para separar cámaras de un multiview, quitar los menús "
            "de cámara o hacer zoom. Al desactivarlo se recuerda el recorte.");
        int srcW = 0, srcH = 0;
        if (SlotHasConnector(l.input)) {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.InputSize(g.ui.inputs[l.input].device, srcW, srcH);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!ownCrop);
        if (ImGui::Checkbox("Mantener proporción", &l.cropLock)) {
            if (l.cropLock && l.cropMode == 2 && srcW > 0) {  // ajustar el alto a la proporción de la imagen, centrado
                float ch = l.crop[2] * srcH / srcW;
                l.crop[1] = std::clamp(l.crop[1] + (l.crop[3] - ch) / 2, 0.0f, std::max(0.0f, srcH - ch));
                l.crop[3] = std::min(ch, (float)srcH);
            }
            MarkDirty();
        }
        Tip("Activado: el recuadro conserva la forma de la imagen y funciona como un zoom sin deformar. "
            "Arrastra el recuadro o sus bordes sobre la imagen; clic fuera de él para dibujar uno nuevo.");
        ImGui::SameLine();
        if (IconButton("cropReset", ICON_RESET, "Completa", "Restablecer el recorte: vuelve a toda la imagen de la entrada")) {
            if (l.cropMode == 2 && srcW > 0) { l.crop[0] = l.crop[1] = 0; l.crop[2] = (float)srcW; l.crop[3] = (float)srcH; }
            else { l.cropMode = 1; l.crop[0] = l.crop[1] = 0; l.crop[2] = l.crop[3] = 1; }
            MarkDirty();
        }
        ImGui::EndDisabled();
        if (g.selLayer < (int)L->layers.size() && L->layers[g.selLayer].cropMode != 0 && L->layers[g.selLayer].cropOn) CropEditor(L->layers[g.selLayer], refs);
        if (g.selLayer < (int)L->layers.size()) {
            ImGui::Spacing();
            LutSection(L->layers[g.selLayer]);
            ImGui::Spacing();
            ScaleSection(L->layers[g.selLayer]);
        }
    }

}

// ============================================================ escalado por capa
// Cuánto se amplía (>1) o reduce (<1) una capa con la señal que llega ahora. false si no se sabe.
static bool LayerZoom(const LayerConfig& l, float& zoom) {
    auto it = g.ui.inputs.find(l.input);
    if (it == g.ui.inputs.end() || it->second.device < 0) return false;
    int sw = 0, sh = 0, ow = 0, oh = 0;
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        g.comp.InputSize(it->second.device, sw, sh);
        ow = g.comp.OutputWidth();
        oh = g.comp.OutputHeight();
    }
    LayerPlacement pl;
    if (!sw || !ow || !PlaceLayer(l, it->second, sw, sh, ow, oh, pl)) return false;
    zoom = pl.zoom;
    return true;
}

static std::string ScalePresetName(const std::string& id) {
    const ScalePreset* p = FindScalePreset(g.ui, id);
    return p ? p->name : id;
}

static std::string ZoomText(float z) {
    char b[48];
    if (z > 1.03f) snprintf(b, sizeof(b), "ampliada ×%.2f", z);
    else if (z < 0.97f) snprintf(b, sizeof(b), "reducida ×%.2f", z);
    else snprintf(b, sizeof(b), "1:1");
    std::string s = b;
    for (auto& ch : s) if (ch == '.') ch = ',';
    return s;
}

// Quita un preset del usuario: las capas que lo usaban pasan a Automático.
static void DeleteScalePreset(const std::string& id) {
    auto& v = g.ui.scalePresets;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const ScalePreset& p) { return p.id == id && !p.builtin; }), v.end());
    auto fix = [&](std::vector<LayerConfig>& ls) {
        for (auto& l : ls)
            if (l.scale == id) l.scale = "auto";
    };
    for (auto& L : g.ui.layouts) { fix(L.layers); fix(L.saved); }
    for (auto& L : g.ui.templates) { fix(L.layers); fix(L.saved); }
    MarkDirty();
}

static std::string NewScalePresetId() {
    for (int n = 1;; ++n) {
        std::string id = "u" + std::to_string(n);
        if (!FindScalePreset(g.ui, id)) return id;
    }
}

static bool SameScale(const ScaleSettings& a, const ScaleSettings& b) {
    return a.scaler == b.scaler && std::fabs(a.antiRing - b.antiRing) < 1e-3f && std::fabs(a.sharpen - b.sharpen) < 1e-3f;
}

static void ScaleSection(LayerConfig& l) {
    bool& editOpen = g.scaleEditOpen;
    static char newName[64] = "";
    float zoom = 1;
    const bool known = LayerZoom(l, zoom);
    std::string usedId;
    ScaleSettings cur = ResolveScale(g.ui, l, known ? zoom : 1.0f, &usedId);
    const std::string baseId = l.scale == "auto" ? (known ? AutoScalePresetId(zoom) : "neutro") : l.scale;

    Field("Escalado");
    std::string label;
    if (l.scale == "auto") label = "Automático → " + ScalePresetName(baseId);
    else label = ScalePresetName(l.scale);
    if (l.scaleCustom) label += " (modificado)";
    ImGui::SetNextItemWidth(-1);
    {
        const float cw = ImGui::GetContentRegionAvail().x;
        ImGui::SetNextWindowSizeConstraints(ImVec2(cw, 0), ImVec2(cw, FLT_MAX));
    }
    if (ImGui::BeginCombo("##escaladoCapa", label.c_str())) {
        if (ImGui::Selectable("Automático (según la escala de la capa)", l.scale == "auto" && !l.scaleCustom)) {
            l.scale = "auto";
            l.scaleCustom = false;
            MarkDirty();
        }
        ImGui::Separator();
        std::string toDelete;
        for (const ScalePreset& p : g.ui.scalePresets) {
            ImGui::PushID(p.id.c_str());
            const float xw = p.builtin ? 0 : ImGui::GetFrameHeight();
            if (ImGui::Selectable(p.name.c_str(), l.scale == p.id && !l.scaleCustom, 0,
                                  ImVec2(ImGui::GetContentRegionAvail().x - xw - (xw > 0 ? 4 : 0), 0))) {
                l.scale = p.id;
                l.scaleCustom = false;
                MarkDirty();
            }
            if (!p.builtin) {
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) toDelete = p.id;
                Tip("Borrar este preset (las capas que lo usan pasan a Automático)");
            }
            ImGui::PopID();
        }
        if (!toDelete.empty()) DeleteScalePreset(toDelete);
        ImGui::EndCombo();
    }
    Tip("Automático elige según cuánto se escala la capa: Neutro a 1:1, Reducción al reducir y Ampliación al ampliar. "
        "Los presets están enlazados: si cambias uno, cambian todas las capas que lo usan, en todos los layouts.");
    Hint(known ? ("Esta capa: " + ZoomText(zoom)).c_str() : "Esta capa: escala desconocida (sin señal)");

    // Ajustes: tocarlos deja esta capa con valores propios ("modificado").
    if (ImGui::SmallButton(editOpen ? "Ocultar ajustes" : "Ajustar...")) editOpen = !editOpen;
    if (!editOpen) return;
    ImGui::PushItemWidth(-1);
    ScaleSettings v = cur;
    bool changed = false;
    Field("Filtro");
    const char* names[] = {"Lanczos-3", "Lanczos-4 (más nítido)", "Píxel exacto"};
    const int map[] = {0, 2, 1};
    int idx = v.scaler == 2 ? 1 : v.scaler == 1 ? 2 : 0;
    if (ImGui::Combo("##filtro", &idx, names, 3)) { v.scaler = map[idx]; changed = true; }
    Tip(v.scaler == 1 ? "Sin interpolar: cada píxel se repite. Para ampliaciones exactas (×2) cuando quieres ver el píxel real."
                      : "Filtro sinc multi-tap: al reducir conserva el detalle sin aliasing; al ampliar, transiciones limpias.");
    ImGui::BeginDisabled(v.scaler == 1);
    Field("Nitidez");
    if (ImGui::SliderFloat("##nitidez", &v.sharpen, 0, 1.5f, "%.2f")) changed = true;
    Tip("Compensa el detalle fino que pierde el propio escalado. Medido: 0,20 al ampliar y 0,10 al reducir dejan la "
        "imagen como el original. Por encima, sale con más definición que el original, y puede engañar al juzgar el foco.");
    Field("Anti-ringing");
    if (ImGui::SliderFloat("##antiring", &v.antiRing, 0, 1, "%.2f")) changed = true;
    Tip("Solo actúa al ampliar: evita el halo junto a los bordes de mucho contraste. Con 0,8 el halo se queda en un 2 %.");
    ImGui::EndDisabled();
    if (v.scaler != 1 && known) {
        const float fair = zoom > 1.03f ? 0.2f : zoom < 0.97f ? 0.1f : 0.0f;
        if (v.sharpen > fair + 0.12f)
            Wrapped(kAmber, fair == 0 ? "A 1:1 el escalado no pierde detalle: con esta nitidez la imagen sale con más definición que el original."
                                      : "Más nitidez de la que pierde el escalado: la imagen sale con más definición que el original.");
    }
    ImGui::PopItemWidth();
    if (changed) {
        l.scaleCustom = true;
        l.custom = v;
        MarkDirty();
    }

    const float bw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2;
    if (l.scaleCustom) {
        if (ImGui::Button("Volver al preset", ImVec2(bw, 0))) { l.scaleCustom = false; MarkDirty(); }
        ImGui::SameLine();
        std::string save = "Guardar en «" + ScalePresetName(baseId) + "»";
        if (ImGui::Button(save.c_str(), ImVec2(bw, 0))) {
            for (auto& p : g.ui.scalePresets)
                if (p.id == baseId) p.s = l.custom;
            l.scaleCustom = false;
            MarkDirty();
        }
        Tip("Cambia el preset: se aplica a todas las capas que lo usan, en todos los layouts.");
    } else if (const ScalePreset* p = FindScalePreset(g.ui, baseId); p && p->builtin) {
        for (const ScalePreset& f : BuiltinScalePresets())
            if (f.id == p->id && !SameScale(f.s, p->s)) {
                std::string lab = "Valores de fábrica de «" + p->name + "»";
                if (ImGui::Button(lab.c_str(), ImVec2(-1, 0))) {
                    for (auto& q : g.ui.scalePresets)
                        if (q.id == f.id) q.s = f.s;
                    MarkDirty();
                }
            }
    }
    if (ImGui::Button("Guardar como preset nuevo...", ImVec2(-1, 0))) {
        newName[0] = 0;
        ImGui::OpenPopup("nuevoPreset");
    }
    if (ImGui::BeginPopup("nuevoPreset")) {
        ImGui::TextDisabled("Nombre del preset");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        bool enter = ImGui::InputText("##nombrePreset", newName, sizeof(newName), ImGuiInputTextFlags_EnterReturnsTrue);
        if ((ImGui::Button("Guardar") || enter) && newName[0]) {
            ScalePreset p;
            p.id = NewScalePresetId();
            p.name = newName;
            p.s = l.scaleCustom ? l.custom : cur;
            g.ui.scalePresets.push_back(p);
            l.scale = p.id;
            l.scaleCustom = false;
            MarkDirty();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// ============================================================ barra superior e inferior
static void TopBar() {
    const ImGuiStyle& st = ImGui::GetStyle();
    float bw = ImGui::CalcTextSize("Entradas").x + st.FramePadding.x * 2;
    if (ToggleButton("Entradas", g.showLeft, ImVec2(bw, 0))) g.showLeft = !g.showLeft;
    ImGui::SameLine();
    float rbw = ImGui::CalcTextSize("Capas").x + st.FramePadding.x * 2;
    float tabsW = ImGui::GetContentRegionAvail().x - rbw - st.ItemSpacing.x;
    ImGui::BeginChild("tabs", ImVec2(tabsW, ImGui::GetFrameHeight() + 4), 0,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);
    if (ImGui::BeginTabBar("layouts", ImGuiTabBarFlags_Reorderable | ImGuiTabBarFlags_FittingPolicyScroll | ImGuiTabBarFlags_NoTooltip)) {
        int force = g.forceTab;
        int ctxIdx = -1;
        std::vector<std::pair<ImGuiID, int>> tabIds;  // id de la pestaña -> índice del layout
        for (int i = 0; i < (int)g.ui.layouts.size(); ++i) {
            LayoutConfig& L = g.ui.layouts[i];
            char lab[112];
            snprintf(lab, sizeof(lab), "%d  %s%s###L%d", i + 1, L.name.c_str(), Modified(L) ? "  •" : "", L.uid);
            bool open = ImGui::BeginTabItem(lab, nullptr, force == i ? ImGuiTabItemFlags_SetSelected : 0);
            tabIds.push_back({ImGui::GetItemID(), i});
            // Doble clic: renombrar. Clic derecho: menú. Arrastrar: lo hace la propia barra (reordenable).
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) g.renameIdx = i;
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ctxIdx = i;
            if (open) {
                if (force < 0 && i != g.uiLayout) {
                    g.uiLayout = i;
                    g.selLayer = -1;
                    MarkDirty();
                }
                ImGui::EndTabItem();
            }
        }
        g.forceTab = -1;
        // Si se han arrastrado pestañas, aplicar su orden visual a la lista de layouts (y a las teclas 1-9).
        if (ImGuiTabBar* tb = ImGui::GetCurrentTabBar()) {
            std::vector<int> order;
            for (const ImGuiTabItem& t : tb->Tabs)
                for (auto& [id, idx] : tabIds)
                    if (t.ID == id) order.push_back(idx);
            bool changed = order.size() == g.ui.layouts.size();
            if (changed) {
                changed = false;
                for (size_t k = 0; k < order.size(); ++k) changed |= order[k] != (int)k;
            }
            if (changed) {
                int selUid = g.ui.layouts[g.uiLayout].uid;
                std::vector<LayoutConfig> re;
                for (int idx : order) re.push_back(g.ui.layouts[idx]);
                g.ui.layouts = re;
                for (int k = 0; k < (int)re.size(); ++k)
                    if (re[k].uid == selUid) g.uiLayout = k;
                MarkDirty();
            }
        }
        if (ImGui::TabItemButton("+", ImGuiTabItemFlags_Trailing | ImGuiTabItemFlags_NoTooltip)) ImGui::OpenPopup("nuevo");
        NewLayoutPopup();
        if (ctxIdx >= 0) {
            g.ctxLayout = ctxIdx;
            ImGui::OpenPopup("ctxLayout");
        }
        if (ImGui::BeginPopup("ctxLayout")) {
            int i = g.ctxLayout;
            if (i >= 0 && i < (int)g.ui.layouts.size()) {
                ImGui::TextDisabled("%s", g.ui.layouts[i].name.c_str());
                if (ImGui::Selectable("Renombrar")) g.renameIdx = i;
                if (ImGui::Selectable("Duplicar")) {
                    LayoutConfig c = g.ui.layouts[i];
                    c.name += " (copia)";
                    AddLayout(c);
                }
                if (ImGui::Selectable("Guardar como plantilla")) {
                    LayoutConfig t = g.ui.layouts[i];
                    t.saved.clear();
                    g.ui.templates.push_back(t);
                    MarkDirty();
                }
                ImGui::BeginDisabled(g.ui.layouts.size() <= 1);
                if (ImGui::Selectable("Borrar")) {
                    g.ui.layouts.erase(g.ui.layouts.begin() + i);
                    SelectLayout(std::clamp(g.uiLayout >= i ? g.uiLayout - 1 : g.uiLayout, 0, (int)g.ui.layouts.size() - 1));
                }
                ImGui::EndDisabled();
            }
            ImGui::EndPopup();
        }
        ImGui::EndTabBar();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    if (ToggleButton("Capas", g.showRight, ImVec2(rbw, 0))) g.showRight = !g.showRight;

    // Renombrar layout
    static bool focus = false;
    if (g.renameIdx >= 0 && !ImGui::IsPopupOpen("Renombrar layout")) {
        snprintf(g.renameBuf, sizeof(g.renameBuf), "%s", g.ui.layouts[g.renameIdx].name.c_str());
        ImGui::OpenPopup("Renombrar layout");
        focus = true;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Renombrar layout", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (focus) { ImGui::SetKeyboardFocusHere(); focus = false; }
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
        bool enter = ImGui::InputText("##nuevoNombre", g.renameBuf, sizeof(g.renameBuf), ImGuiInputTextFlags_EnterReturnsTrue);
        if (enter || ImGui::Button("Aceptar")) {
            if (g.renameIdx >= 0 && g.renameIdx < (int)g.ui.layouts.size() && g.renameBuf[0]) {
                g.ui.layouts[g.renameIdx].name = g.renameBuf;
                SanitizeName(g.ui.layouts[g.renameIdx].name);
                MarkDirty();
            }
            g.renameIdx = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancelar") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g.renameIdx = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

static void StatusBar() {
    std::string left;
    bool warn = false;
    if (g.out) {
        // ¿Siguen apareciendo fotogramas tardíos o perdidos? (en los últimos 2 s)
        static uint64_t lastBad = 0;
        static double lastBadTime = -100;
        const uint64_t bad = g.out->Late() + g.out->Dropped();
        if (bad != lastBad) { lastBad = bad; lastBadTime = Now(); }
        warn = Now() - lastBadTime < 2.0 && bad > 0;
        char b[220];
        snprintf(b, sizeof(b), "Salida %s  ·  render %.2f ms  ·  tardíos %llu  ·  perdidos %llu%s", g.outModeName.c_str(),
                 g.out->LastRenderMs(), (unsigned long long)g.out->Late(), (unsigned long long)g.out->Dropped(),
                 warn ? "  ·  no llega a tiempo: se repiten fotogramas (sube el preroll o aligera las capas)" : "");
        left = b;
    } else if (g.demoOut) {
        left = "Salida " + g.outModeName;
    } else {
        left = "Sin salida";
    }
    const char* right = g.dirty ? "Guardando..." : "Guardado";
    float rw = ImGui::CalcTextSize(right).x;
    float winR = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    ImVec2 c0 = ImGui::GetCursorScreenPos();
    ImGui::PushClipRect(c0, ImVec2(winR - rw - 20, c0.y + ImGui::GetTextLineHeight() + 4), true);
    if (warn) ImGui::TextColored(kAmber, "%s", left.c_str());
    else ImGui::TextDisabled("%s", left.c_str());
    ImGui::PopClipRect();
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(winR - rw, c0.y));
    ImGui::TextDisabled("%s", right);
}

// ============================================================ ventana y D3D
static IDXGISwapChain2* gSwap = nullptr;
static ID3D11RenderTargetView* gRTV = nullptr;
static HANDLE gWait = nullptr;
static UINT gResizeW = 0, gResizeH = 0;

static void CreateRTV() {
    ID3D11Texture2D* bb = nullptr;
    gSwap->GetBuffer(0, IID_PPV_ARGS(&bb));
    g.comp.Device()->CreateRenderTargetView(bb, nullptr, &gRTV);
    bb->Release();
}

static bool CreateSwapChain() {
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    if (FAILED(g.comp.Device()->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) return false;
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = factory->CreateSwapChainForHwnd(g.comp.Device(), gHwnd, &sd, nullptr, nullptr, &sc1);
    factory->Release();
    adapter->Release();
    dxgiDev->Release();
    if (FAILED(hr)) return false;
    sc1->QueryInterface(IID_PPV_ARGS(&gSwap));
    sc1->Release();
    gSwap->SetMaximumFrameLatency(1);
    gWait = gSwap->GetFrameLatencyWaitableObject();
    CreateRTV();
    return true;
}

static float gNewDpi = 0;  // escala nueva pendiente de aplicar (otra pantalla o cambio de escala en Windows)

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_DPICHANGED: {  // la ventana pasa a una pantalla con otra escala, o cambia la escala de Windows
            gNewDpi = HIWORD(wParam) / 96.0f;
            const RECT* r = (const RECT*)lParam;  // tamaño que propone Windows para la nueva escala
            SetWindowPos(hWnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) { gResizeW = LOWORD(lParam); gResizeH = HIWORD(lParam); }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.x = 1000;
            mmi->ptMinTrackSize.y = 640;
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void BuildFonts(float dpi) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    gFontBold = gFontHeader = nullptr;
    gIcons = false;
    io.FontGlobalScale = 1.0f;
    ImFontConfig fc;
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0x2190, 0x2193, 0};  // latín, guiones, flechas
    if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 16.0f * kUiScale * dpi, &fc, ranges);
        const char* bold = GetFileAttributesA("C:\\Windows\\Fonts\\seguisb.ttf") != INVALID_FILE_ATTRIBUTES
                               ? "C:\\Windows\\Fonts\\seguisb.ttf" : "C:\\Windows\\Fonts\\segoeuib.ttf";
        // Iconos de Windows, fundidos con la fuente normal (Segoe Fluent Icons en Windows 11, MDL2 en 10)
        const char* iconFont = GetFileAttributesA("C:\\Windows\\Fonts\\SegoeIcons.ttf") != INVALID_FILE_ATTRIBUTES
                                   ? "C:\\Windows\\Fonts\\SegoeIcons.ttf" : "C:\\Windows\\Fonts\\segmdl2.ttf";
        if (GetFileAttributesA(iconFont) != INVALID_FILE_ATTRIBUTES) {
            static const ImWchar iconRanges[] = {0xE700, 0xE900, 0};
            ImFontConfig ic;
            ic.MergeMode = true;
            ic.GlyphOffset = ImVec2(0, 2.0f * kUiScale * dpi);
            gIcons = io.Fonts->AddFontFromFileTTF(iconFont, 15.0f * kUiScale * dpi, &ic, iconRanges) != nullptr;
        }
        if (GetFileAttributesA(bold) != INVALID_FILE_ATTRIBUTES) {
            gFontBold = io.Fonts->AddFontFromFileTTF(bold, 16.0f * kUiScale * dpi, &fc, ranges);
            gFontHeader = io.Fonts->AddFontFromFileTTF(bold, 19.0f * kUiScale * dpi, &fc, ranges);
        }
    } else {
        io.FontGlobalScale = dpi * kUiScale;
    }
}

// Escala de la interfaz (texto, controles, iconos): se rehace al cambiar de pantalla o de escala.
static void ApplyUiScale(float dpi) {
    ImGui::GetStyle() = ImGuiStyle();
    ApplyStyle(dpi);
    BuildFonts(dpi);
}

static bool gNoDialogs = false;  // en la autoprueba no puede haber ventanas modales

static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* e) {
    if (gNoDialogs) {
        fprintf(stderr, "excepción 0x%08lX\n", (unsigned long)e->ExceptionRecord->ExceptionCode);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "Rotato ha fallado (excepción 0x%08lX en %p).\nHaz una captura de este mensaje y envíala.",
             (unsigned long)e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    MessageBoxA(nullptr, msg, "Rotato", MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}

// ============================================================ autoprueba (CI)
static void UyvyToRgb(const uint8_t* buf, int rb, int x, int y, float* c) {
    const uint8_t* t = buf + (size_t)y * rb + (x / 2) * 4;
    float Y = ((x & 1 ? t[3] : t[1]) - 16.0f) / 219.0f, Cb = (t[0] - 128.0f) / 224.0f, Cr = (t[2] - 128.0f) / 224.0f;
    c[0] = Y + 1.5748f * Cr; c[1] = Y - 0.1873f * Cb - 0.4681f * Cr; c[2] = Y + 1.8556f * Cb;
}

struct SelfTest {
    std::string dir;
    FILE* log = nullptr;
    int fails = 0;
    void Check(bool ok, const char* what) {
        if (!ok) ++fails;
        fprintf(log, "%s  %s\n", ok ? "OK   " : "FALLO", what);
        fflush(log);
    }
};

static bool IsColor(const uint8_t* buf, int rb, int x, int y, float r, float gg, float b) {
    float c[3];
    UyvyToRgb(buf, rb, x, y, c);
    return std::fabs(c[0] - r) < 0.15f && std::fabs(c[1] - gg) < 0.15f && std::fabs(c[2] - b) < 0.15f;
}

static void RunRenderChecks(SelfTest& st) {
    const int W = 1920, H = 1080, RB = W * 2;
    std::vector<uint8_t> buf((size_t)RB * H);
    std::string e;
    g.ui.output.tenBit = false;  // estas comprobaciones leen la salida en UYVY 8 bits
    g.comp.SetOutputSize(W, H, false, e);
    auto renderLayout = [&](int idx) {
        g.uiLayout = idx;
        SyncToRender();
        RenderFrame(buf.data(), RB);
    };
    renderLayout(2);  // 2 apiladas, giradas 90°: Entrada 1 a la derecha, Entrada 2 a la izquierda
    st.Check(IsColor(buf.data(), RB, 960, 540, 0, 0, 0), "2 apiladas: hueco central negro");
    st.Check(IsColor(buf.data(), RB, 40, 540, 0, 0, 0), "2 apiladas: margen izquierdo negro");
    st.Check(IsColor(buf.data(), RB, 1744 - 50, 80, 0.9f, 0.1f, 0.1f), "Entrada 1 girada: rojo arriba a la derecha");
    st.Check(IsColor(buf.data(), RB, 1744 - 50, 1000, 0.1f, 0.9f, 0.1f), "Entrada 1 girada: verde abajo a la derecha");
    st.Check(IsColor(buf.data(), RB, 784 - 50, 80, 0.9f, 0.1f, 0.1f), "Entrada 2 girada: rojo arriba a la derecha");
    st.Check(IsColor(buf.data(), RB, 784 - 50, 1000, 0.1f, 0.9f, 0.1f), "Entrada 2 girada: verde abajo a la derecha");

    auto pat = MakePattern(0, W, H);  // Entrada 1 = carta 0
    auto setScale = [&](std::vector<LayerConfig>& ls, int scaler, float ar, float sh) {
        for (auto& l : ls) { l.scaleCustom = true; l.custom.scaler = scaler; l.custom.antiRing = ar; l.custom.sharpen = sh; }
    };
    auto autoScale = [&](std::vector<LayerConfig>& ls) { for (auto& l : ls) l.scaleCustom = false; };
    for (int sc = 0; sc < 2; ++sc) {
        setScale(g.ui.layouts[4].layers, sc, 0.8f, 0);
        renderLayout(4);
        double diff = 0, maxd = 0;
        for (size_t i = 0; i < buf.size(); ++i) {
            double d = std::fabs((double)buf[i] - pat[i]);
            diff += d;
            maxd = std::max(maxd, d);
        }
        diff /= buf.size();
        char what[128];
        snprintf(what, sizeof(what), "pantalla completa (%s): diferencia media %.3f, máxima %.0f códigos",
                 sc ? "píxel exacto" : "Lanczos-3", diff, maxd);
        st.Check(diff < 0.6, what);
    }
    autoScale(g.ui.layouts[4].layers);
    {   // Automático a 1:1 = Neutro: la imagen sale idéntica
        renderLayout(4);
        double diff = 0;
        for (size_t i = 0; i < buf.size(); ++i) diff += std::fabs((double)buf[i] - pat[i]);
        diff /= buf.size();
        char what[128];
        snprintf(what, sizeof(what), "escalado Automático a 1:1 usa Neutro: diferencia media %.3f códigos", diff);
        st.Check(diff < 0.6, what);
    }

    LayoutConfig lc;
    lc.name = "prueba recorte";
    LayerConfig l;
    l.input = 1;
    l.cropMode = 2;
    l.crop[0] = 960; l.crop[1] = 0; l.crop[2] = 960; l.crop[3] = 540;
    l.fit = FitMode::Stretch;
    lc.layers.push_back(l);
    g.ui.layouts.push_back(lc);
    renderLayout((int)g.ui.layouts.size() - 1);
    st.Check(IsColor(buf.data(), RB, 1800, 100, 0.1f, 0.9f, 0.1f), "recorte: verde arriba a la derecha");
    st.Check(!IsColor(buf.data(), RB, 100, 100, 0.9f, 0.1f, 0.1f), "recorte: sin rojo a la izquierda");
    g.ui.layouts.pop_back();

    // Una entrada asignada a otro conector cambia en todos los layouts a la vez.
    int prev = g.ui.inputs[0].device;
    g.ui.inputs[0].device = 3;  // carta 2 (verde)
    renderLayout(4);
    float c[3];
    UyvyToRgb(buf.data(), RB, 400, 700, c);
    st.Check(c[1] > c[0] && c[1] > c[2], "reasignar la Entrada 1 cambia la imagen en el layout");
    g.ui.inputs[0].device = prev;

    // Anti-ringing: ampliando un borde de mucho contraste (esquina del bloque rojo) debe cambiar la imagen.
    {
        LayoutConfig z;
        z.name = "prueba anti-ringing";
        LayerConfig l;
        l.input = 0;
        l.cropMode = 2;
        l.crop[0] = 344; l.crop[1] = 186; l.crop[2] = 80; l.crop[3] = 45;  // zoom x24
        z.layers.push_back(l);
        g.ui.layouts.push_back(z);
        double maxd[2] = {0, 0};
        for (int sc : {0, 2}) {  // Lanczos-3 y Lanczos-4
            setScale(g.ui.layouts.back().layers, sc, 0, 0);
            renderLayout((int)g.ui.layouts.size() - 1);
            std::vector<uint8_t> a = buf;
            setScale(g.ui.layouts.back().layers, sc, 1, 0);
            renderLayout((int)g.ui.layouts.size() - 1);
            for (size_t i = 0; i < buf.size(); ++i) maxd[sc / 2] = std::max(maxd[sc / 2], std::fabs((double)buf[i] - a[i]));
        }
        g.ui.layouts.pop_back();
        char what[128];
        snprintf(what, sizeof(what), "anti-ringing quita el halo al ampliar (máx. %.0f códigos Lanczos-3, %.0f Lanczos-4)", maxd[0], maxd[1]);
        st.Check(maxd[0] >= 3 && maxd[1] >= 3, what);
    }

    // Nitidez por capa, medida en la GPU: unas barras sinusoidales al 80 % del límite de la fuente,
    // ampliadas x2. Sin nitidez Lanczos las deja en ~0,79 de su amplitud; con el preset
    // Ampliación (nitidez 0,2) deben volver a ~1 sin pasarse. A 1:1 sin nitidez, intactas.
    {
        std::vector<uint8_t> src((size_t)W * 2 * H);
        auto amplitude = [&](float zoom, int scaler, float sharpen, float f = 0.4f /* ciclos por píxel de la fuente */) {
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    uint8_t* p = &src[(size_t)y * W * 2 + x * 2];
                    p[0] = 128;
                    p[1] = (uint8_t)std::lround(126 + 40 * std::sin(2 * 3.14159265 * f * (x + 0.5)));
                }
            {
                std::lock_guard<std::mutex> lk(g.gpu);
                g.comp.UploadInput(15, src.data(), W, H, W * 2, false, 0);
                LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1.0f / zoom, 1.0f / zoom}, {1, 1}, 0};
                d.scaler = scaler;
                d.antiRing = 0.8f;
                d.sharpen = sharpen;
                RenderOptions o;
                g.comp.Render({d}, o, buf.data(), RB);
            }
            const double fo = f / zoom;  // ciclos por píxel de salida
            double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0, s1 = 0, c1 = 0, y1 = 0;
            int n = 0;
            for (int row : {300, 500, 700})
                for (int x = 100; x < W - 100; ++x) {
                    double ph = 2 * 3.14159265 * fo * (x + 0.5), s = std::sin(ph), c = std::cos(ph);
                    double v = buf[(size_t)row * RB + x * 2 + 1];
                    ss += s * s; sc += s * c; cc += c * c; ys += v * s; yc += v * c; s1 += s; c1 += c; y1 += v; ++n;
                }
            // mínimos cuadrados v = a sin + b cos + k (3x3)
            double M[3][4] = {{ss, sc, s1, ys}, {sc, cc, c1, yc}, {s1, c1, (double)n, y1}};
            for (int i = 0; i < 3; ++i)
                for (int j = i + 1; j < 3; ++j) {
                    double r = M[j][i] / M[i][i];
                    for (int k = i; k < 4; ++k) M[j][k] -= r * M[i][k];
                }
            double z[3];
            for (int i = 2; i >= 0; --i) {
                z[i] = M[i][3];
                for (int k = i + 1; k < 3; ++k) z[i] -= M[i][k] * z[k];
                z[i] /= M[i][i];
            }
            return std::hypot(z[0], z[1]) / 40.0;
        };
        const double a11 = amplitude(1, 0, 0), aL3 = amplitude(2, 0, 0), aL3s = amplitude(2, 0, 0.2f),
                     aL4s = amplitude(2, 2, 0.2f), aOver = amplitude(2, 0, 1.0f);
        // Detalle medio (10 y 6,7 px por ciclo) a 1:1 con nitidez 1,0: tiene que verse, como el antiguo
        // realce de salida a 2 (x1,19 y x1,42). Y con 0,2 casi intacto.
        const double m10 = amplitude(1, 0, 1.0f, 0.1f), m15 = amplitude(1, 0, 1.0f, 0.15f), m10s = amplitude(1, 0, 0.2f, 0.1f);
        char what[320];
        snprintf(what, sizeof(what), "nitidez medida en GPU (80 %% del límite, x2): 1:1 %.2f; Lanczos-3 %.2f; con 0,2 %.2f; "
                 "Lanczos-4 con 0,2 %.2f; con 1,0 %.2f (realce); detalle medio a 1:1 con 1,0: %.2f (10 px) %.2f (6,7 px), con 0,2 %.2f",
                 a11, aL3, aL3s, aL4s, aOver, m10, m15, m10s);
        st.Check(std::fabs(a11 - 1) < 0.04 && aL3 < 0.86 && aL3s > 0.92 && aL3s < 1.06 && aL4s > 0.94 && aL4s < 1.08 &&
                     aOver > 1.15 && m10 > 1.10 && m15 > 1.25 && std::fabs(m10s - 1) < 0.06,
                 what);
    }

    // Guardar y restablecer un layout propio
    {
        LayoutConfig L = GridLayout(2, 1, false, {0, 1});
        L.saved = L.layers;
        std::vector<LayerConfig> original = L.layers;
        L.layers[0].cell[0] = 0.3f;
        L.layers[1].rotation = 180;
        bool modBefore = Modified(L);
        ResetLayout(L);
        st.Check(modBefore && !Modified(L) && SameLayers(L.layers, original),
                 "layout propio: modificar, restablecer y volver a lo guardado");
        LayoutConfig E;  // propio nunca guardado: no se puede restablecer
        st.Check(!CanReset(E), "layout vacío sin guardar no ofrece restablecer");
    }

    // 10 bits: un degradado fino de luma debe salir con todos sus valores intactos.
    {
        const int RB10 = Compositor::V210RowBytes(W);
        std::vector<uint8_t> in((size_t)RB10 * H, 0), out((size_t)RB10 * H, 0);
        auto lumaAt = [&](int x) { return 64 + (x * 876) / (W - 1); };  // 64..940, paso < 1 código por píxel
        for (int y = 0; y < H; ++y) {
            uint32_t* row = (uint32_t*)&in[(size_t)y * RB10];
            for (int gx = 0; gx < W / 6; ++gx) {
                int Yv[6];
                for (int k = 0; k < 6; ++k) Yv[k] = lumaAt(gx * 6 + k);
                const uint32_t C = 512;
                row[gx * 4 + 0] = C | (uint32_t)Yv[0] << 10 | C << 20;
                row[gx * 4 + 1] = (uint32_t)Yv[1] | C << 10 | (uint32_t)Yv[2] << 20;
                row[gx * 4 + 2] = C | (uint32_t)Yv[3] << 10 | C << 20;
                row[gx * 4 + 3] = (uint32_t)Yv[4] | C << 10 | (uint32_t)Yv[5] << 20;
            }
        }
        g.comp.SetOutputSize(W, H, true, e);
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RB10, false, 1);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp.Render({d}, o, out.data(), RB10);
        }
        int maxd = 0, notMul4 = 0;
        for (int y = 100; y < 110; ++y) {
            const uint32_t* row = (const uint32_t*)&out[(size_t)y * RB10];
            for (int gx = 0; gx < W / 6; ++gx) {
                int Yo[6] = {(int)(row[gx * 4] >> 10 & 1023), (int)(row[gx * 4 + 1] & 1023), (int)(row[gx * 4 + 1] >> 20 & 1023),
                             (int)(row[gx * 4 + 2] >> 10 & 1023), (int)(row[gx * 4 + 3] & 1023), (int)(row[gx * 4 + 3] >> 20 & 1023)};
                for (int k = 0; k < 6; ++k) {
                    maxd = std::max(maxd, std::abs(Yo[k] - lumaAt(gx * 6 + k)));
                    notMul4 += Yo[k] % 4 != 0;
                }
            }
        }
        g.comp.SetOutputSize(W, H, false, e);
        char what[128];
        snprintf(what, sizeof(what), "10 bits: degradado intacto (dif. máx. %d códigos, %d valores que en 8 bits se perderían)", maxd, notMul4);
        st.Check(maxd <= 1 && notMul4 > 10000, what);
    }

    // RGB 4:4:4 (r210): mitad izquierda roja, mitad derecha verde, debe salir igual.
    {
        const int RBR = ((W + 63) / 64) * 256;
        std::vector<uint8_t> in((size_t)RBR * H, 0);
        for (int y = 0; y < H; ++y) {
            uint8_t* row = &in[(size_t)y * RBR];
            for (int x = 0; x < W; ++x) {
                uint32_t R = x < W / 2 ? 940 : 64, G = x < W / 2 ? 64 : 940, B = 64;
                uint32_t v = R << 20 | G << 10 | B;
                row[x * 4 + 0] = v >> 24; row[x * 4 + 1] = v >> 16; row[x * 4 + 2] = v >> 8; row[x * 4 + 3] = v;  // big-endian
            }
        }
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RBR, false, 2);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp.Render({d}, o, buf.data(), RB);
        }
        st.Check(IsColor(buf.data(), RB, 400, 500, 1, 0, 0) && IsColor(buf.data(), RB, 1500, 500, 0, 1, 0),
                 "entrada RGB 4:4:4 10 bits se lee correctamente");
        // Niveles de datos: 0-1023 debe dar el mismo resultado que 64-940 en niveles de vídeo; un gris medio
        // en datos (512) interpretado como vídeo saldría distinto.
        for (int y = 0; y < H; ++y) {
            uint8_t* row = &in[(size_t)y * RBR];
            for (int x = 0; x < W; ++x) {
                uint32_t R = x < W / 2 ? 1023 : 0, G = x < W / 2 ? 0 : 1023, B = 0;
                uint32_t v = R << 20 | G << 10 | B;
                row[x * 4 + 0] = v >> 24; row[x * 4 + 1] = v >> 16; row[x * 4 + 2] = v >> 8; row[x * 4 + 3] = v;
            }
        }
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RBR, false, 2, true);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp.Render({d}, o, buf.data(), RB);
        }
        st.Check(IsColor(buf.data(), RB, 400, 500, 1, 0, 0) && IsColor(buf.data(), RB, 1500, 500, 0, 1, 0),
                 "entrada RGB en niveles de datos (0-1023) se lee correctamente");
    }

    // Copiar, pegar y duplicar capas: se copia todo; en otro layout va en la misma posición, en el
    // mismo layout se desplaza; cada copia tiene su propio número de capa.
    {
        LayoutConfig A = GridLayout(2, 1, false, {0, 1}), B = PresetLayout(1);
        A.uid = 901; B.uid = 902;
        LayerConfig& src = A.layers[0];
        src.rotation = 90; src.cropMode = 2; src.crop[0] = 100; src.crop[2] = 480; src.crop[3] = 270;
        src.scale = "ampliacion"; src.scaleCustom = true; src.custom.sharpen = 0.3f;
        CopyLayer(A, 0);
        const size_t nb = B.layers.size();
        PasteClip(B);
        const LayerConfig& pb = B.layers.back();
        bool other = B.layers.size() == nb + 1 && pb.rotation == 90 && pb.cropMode == 2 && pb.crop[2] == 480 &&
                     pb.scale == "ampliacion" && pb.scaleCustom && std::fabs(pb.custom.sharpen - 0.3f) < 1e-4f &&
                     std::fabs(pb.cell[0] - src.cell[0]) < 1e-5f && pb.id == NextLayerId(B) - 1 && g.selLayer == (int)B.layers.size() - 1;
        PasteClip(A);
        const LayerConfig& pa = A.layers.back();
        bool same = A.layers.size() == 3 && std::fabs(pa.cell[0] - src.cell[0]) > 0.01f && pa.id != src.id && pa.id != A.layers[1].id;
        DuplicateLayer(A, 1);
        bool dup = A.layers.size() == 4 && A.layers.back().input == A.layers[1].input && A.layers.back().id != A.layers[1].id;
        std::set<int> ids;
        for (auto& l : A.layers) ids.insert(l.id);
        st.Check(other && same && dup && ids.size() == A.layers.size(),
                 "copiar/pegar capa: a otro layout en la misma posición; en el mismo, desplazada; duplicar; números únicos");
        g.hasClip = false;
        g.selLayer = -1;
    }

    // Huella de fotograma (detección de fotogramas repetidos en la fuente)
    {
        std::vector<uint8_t> f1((size_t)5120 * 1080), f2;
        for (size_t i = 0; i < f1.size(); ++i) f1[i] = (uint8_t)(i * 2654435761u >> 13);
        f2 = f1;
        const bool same = FrameFingerprint(f1.data(), 5120, 1080) == FrameFingerprint(f2.data(), 5120, 1080);
        for (int y = 0; y < 1080; y += 4) f2[(size_t)y * 5120 + 64] ^= 0x10;  // un ligero cambio
        const bool differs = FrameFingerprint(f1.data(), 5120, 1080) != FrameFingerprint(f2.data(), 5120, 1080);
        st.Check(same && differs, "huella de fotograma: igual si se repite, distinta si cambia");
    }

    // Tiempo de composición de un caso pesado (cuatro capas reducidas x0,56 con nitidez, 1080p).
    // En la autoprueba la GPU es por software (WARP), así que el número solo sirve para comparar versiones.
    {
        auto src = MakePattern(0, W, H);
        std::vector<LayerDraw> ds;
        for (int q = 0; q < 4; ++q) {
            LayerDraw d{15, {(float)(q % 2) * W / 2, (float)(q / 2) * H / 2, (float)W / 2 * 1.12f, (float)H / 2 * 1.12f},
                        {0, 0, 1, 1}, {1.78f, 1.78f}, 0};
            d.dest[2] = std::min(d.dest[2], W - d.dest[0]);
            d.dest[3] = std::min(d.dest[3], H - d.dest[1]);
            d.scaler = 2;
            d.sharpen = 0.1f;
            ds.push_back(d);
        }
        double ms = 0;
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, src.data(), W, H, W * 2, false, 0);
            RenderOptions o;
            g.comp.Render(ds, o, buf.data(), RB);  // calentar
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 3; ++i) g.comp.Render(ds, o, buf.data(), RB);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 3;
        }
        char what[160];
        snprintf(what, sizeof(what), "rendimiento: cuatro capas reducidas con nitidez, %.0f ms por fotograma en GPU por software", ms);
        st.Check(true, what);
    }

    // LUT 3D por capa: lectura de .cube de disco (ruta con acentos), exactitud en la GPU, quad con
    // cuatro LUTs sobre la misma entrada y que el layout los aplique.
    {
        auto cube = [](int n, auto f) {
            std::string s = "TITLE \"prueba\"\nLUT_3D_SIZE " + std::to_string(n) + "\n";
            char b[96];
            for (int B = 0; B < n; ++B)
                for (int G = 0; G < n; ++G)
                    for (int R = 0; R < n; ++R) {
                        float i[3] = {R / float(n - 1), G / float(n - 1), B / float(n - 1)}, o[3];
                        f(i, o);
                        snprintf(b, sizeof(b), "%.6f %.6f %.6f\n", o[0], o[1], o[2]);
                        s += b;
                    }
            return s;
        };
        auto write = [&](const std::string& name, const std::string& text) {
            std::string p = st.dir + "/" + name;
            int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
            std::wstring w(n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, &w[0], n);
            if (FILE* f = _wfopen(w.c_str(), L"wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
            return p;
        };
        const std::string pId = write("LUT identidad 65 \xc3\xb1.cube", cube(65, [](const float* i, float* o) { for (int k = 0; k < 3; ++k) o[k] = i[k]; }));
        const std::string pInv = write("invertir.cube", cube(17, [](const float* i, float* o) { for (int k = 0; k < 3; ++k) o[k] = 1 - i[k]; }));
        const std::string pRed = write("solo rojo.cube", cube(33, [](const float* i, float* o) { o[0] = i[0]; o[1] = o[2] = 0; }));
        const std::string pGray = write("gris.cube", cube(33, [](const float* i, float* o) {
            float y = 0.2126f * i[0] + 0.7152f * i[1] + 0.0722f * i[2];
            o[0] = o[1] = o[2] = y;
        }));
        const std::string pGam = write("gamma.cube", cube(65, [](const float* i, float* o) { for (int k = 0; k < 3; ++k) o[k] = std::pow(i[k], 1 / 2.4f); }));
        const std::string idId = AddLut(pId), idInv = AddLut(pInv), idRed = AddLut(pRed), idGray = AddLut(pGray), idGam = AddLut(pGam);
        auto handle = [&](const std::string& id) {
            std::lock_guard<std::mutex> lk(g.gpu);
            auto it = g.lutRt.find(id);
            return it == g.lutRt.end() ? -1 : it->second.handle;
        };
        int sizeId = 0;
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            sizeId = g.lutRt[idId].size;
        }
        st.Check(handle(idId) >= 0 && handle(idInv) >= 0 && handle(idRed) >= 0 && handle(idGray) >= 0 && handle(idGam) >= 0 && sizeId == 65,
                 "LUT: se leen de disco (17, 33 y 65 puntos, ruta con acentos) y se suben a la GPU");

        // Color fijo en RGB 10 bits: R 0,8  G 0,3  B 0,1 (niveles de vídeo)
        const int RBR = ((W + 63) / 64) * 256;
        std::vector<uint8_t> in((size_t)RBR * H, 0);
        auto fill = [&](auto rgbAt) {
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    float c[3];
                    rgbAt(x, y, c);
                    uint32_t R = (uint32_t)std::lround(64 + 876 * c[0]), G = (uint32_t)std::lround(64 + 876 * c[1]),
                             B = (uint32_t)std::lround(64 + 876 * c[2]);
                    uint32_t v = R << 20 | G << 10 | B;
                    uint8_t* p = &in[(size_t)y * RBR + x * 4];
                    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
                }
        };
        fill([](int, int, float* c) { c[0] = 0.8f; c[1] = 0.3f; c[2] = 0.1f; });
        const int hs[4] = {handle(idId), handle(idInv), handle(idRed), handle(idGray)};
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RBR, false, 2);
            std::vector<LayerDraw> ds;
            for (int q = 0; q < 4; ++q) {  // quad: la misma entrada con cuatro LUTs
                LayerDraw d{15, {(float)(q % 2) * W / 2, (float)(q / 2) * H / 2, (float)W / 2, (float)H / 2}, {0, 0, 1, 1}, {2, 2}, 0};
                d.lut = hs[q];
                ds.push_back(d);
            }
            RenderOptions o;
            g.comp.Render(ds, o, buf.data(), RB);
        }
        const float gy = 0.2126f * 0.8f + 0.7152f * 0.3f + 0.0722f * 0.1f;
        bool quad = IsColor(buf.data(), RB, 480, 270, 0.8f, 0.3f, 0.1f) && IsColor(buf.data(), RB, 1440, 270, 0.2f, 0.7f, 0.9f) &&
                    IsColor(buf.data(), RB, 480, 810, 0.8f, 0.0f, 0.0f) && IsColor(buf.data(), RB, 1440, 810, gy, gy, gy);
        st.Check(quad, "LUT: quad con la misma entrada y cuatro LUTs (identidad, invertir, solo rojo, gris), cada cuarto el suyo");

        // Exactitud: rampa de grises con un LUT de gamma de 65 puntos frente a la curva exacta.
        fill([&](int x, int, float* c) { c[0] = c[1] = c[2] = x / float(W - 1); });
        const int hGam = handle(idGam);  // fuera del cerrojo: handle() lo toma
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RBR, false, 2);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            d.lut = hGam;
            RenderOptions o;
            g.comp.Render({d}, o, buf.data(), RB);
        }
        double maxErr = 0;
        for (int x = W / 20; x < W; x += 7) {
            const double v = std::lround(876 * x / double(W - 1)) / 876.0;  // valor de entrada tras los 10 bits
            const double want = 16 + 219 * std::pow(v, 1 / 2.4);
            maxErr = std::max(maxErr, std::fabs(buf[(size_t)540 * RB + x * 2 + 1] - want));
        }
        char what[160];
        snprintf(what, sizeof(what), "LUT: gamma con 65 puntos, error máximo %.2f códigos (8 bits) frente a la curva exacta", maxErr);
        st.Check(maxErr <= 1.6, what);

        // A través del layout (RenderFrame): una capa con el LUT de invertir cambia la imagen; sin él, no.
        LayoutConfig lt = PresetLayout(4);  // pantalla completa
        g.ui.layouts.push_back(lt);
        renderLayout((int)g.ui.layouts.size() - 1);
        std::vector<uint8_t> plain = buf;
        for (auto& l : g.ui.layouts.back().layers) l.lut = idId;
        renderLayout((int)g.ui.layouts.size() - 1);
        // Con identidad solo cambian (unos códigos) los colores que la conversión YUV->RGB deja algo
        // fuera de 0-1: el LUT, como cualquier LUT, los recorta a su dominio.
        double dId = 0, dIdMean = 0;
        for (size_t i = 0; i < buf.size(); ++i) {
            const double d = std::fabs((double)buf[i] - plain[i]);
            dId = std::max(dId, d);
            dIdMean += d;
        }
        dIdMean /= buf.size();
        for (auto& l : g.ui.layouts.back().layers) l.lut = idInv;
        renderLayout((int)g.ui.layouts.size() - 1);
        double dInv = 0;
        for (size_t i = 0; i < buf.size(); i += 2) dInv += std::fabs((double)buf[i + 1] - plain[i + 1]);
        dInv /= buf.size() / 2;
        g.ui.layouts.pop_back();
        snprintf(what, sizeof(what), "LUT en el layout: identidad no cambia la imagen (media %.3f, máx. %.0f códigos); invertir sí (media %.0f)",
                 dIdMean, dId, dInv);
        st.Check(dIdMean < 0.1 && dId <= 4 && dInv > 30, what);

        // Quitar un LUT de la biblioteca deja sin LUT a las capas que lo usaban.
        g.ui.layouts[0].layers[0].lut = idRed;
        RemoveLut(idRed);
        st.Check(g.ui.layouts[0].layers[0].lut.empty() && !FindLut(idRed) && handle(idRed) < 0,
                 "LUT: quitarlo de la biblioteca lo quita de las capas y de la GPU");
        for (const std::string& id : {idId, idInv, idGray, idGam}) RemoveLut(id);
    }

    // Buscar tarjetas sin drivers instalados (como en este equipo) no debe fallar.
    {
        ConnectorList none;
        std::string bmd = EnumerateDeckLink(none), aja = EnumerateAja(none);
        char what[160];
        snprintf(what, sizeof(what), "buscar tarjetas sin drivers no falla (%d conectores; Desktop Video '%s', AJA '%s')",
                 (int)none.size(), bmd.c_str(), aja.c_str());
        st.Check(true, what);
    }
    st.Check(AjaRegistryTest(), "AJA: los canales que deja una copia de Rotato muerta se liberan; los de una viva, no");

    // RGB 10 bits DPX (AJA): R G B en los 30 bits altos, big-endian. Rojo/verde y gris medio.
    {
        std::vector<uint8_t> in((size_t)W * 4 * H, 0);
        for (int y = 0; y < H; ++y) {
            uint8_t* row = &in[(size_t)y * W * 4];
            for (int x = 0; x < W; ++x) {
                uint32_t R = x < W / 2 ? 940 : 64, G = x < W / 2 ? 64 : 940, B = 64;
                if (y > H * 3 / 4) R = G = B = 502;  // gris medio en vídeo
                uint32_t v = (R << 22) | (G << 12) | (B << 2);
                row[x * 4 + 0] = v >> 24; row[x * 4 + 1] = v >> 16; row[x * 4 + 2] = v >> 8; row[x * 4 + 3] = v;
            }
        }
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, W * 4, false, 3);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp.Render({d}, o, buf.data(), RB);
        }
        const int yGray = buf[(size_t)1000 * RB + 960 * 2 + 1];  // luma de salida (gris medio = 126)
        char what[160];
        snprintf(what, sizeof(what), "entrada AJA RGB 10 bits (DPX) se lee correctamente (gris medio: luma %d)", yGray);
        st.Check(IsColor(buf.data(), RB, 400, 500, 1, 0, 0) && IsColor(buf.data(), RB, 1500, 500, 0, 1, 0) &&
                     std::abs(yGray - 126) <= 2,
                 what);
        FrameLevels fl = AnalyzeFrame(in.data(), W, H, W * 4, 3);
        st.Check(fl.bits == 0 || fl.bits == 10, "análisis de niveles acepta fotogramas DPX");
    }

    // Deducción de niveles RGB con un plano nocturno sintético: negros levantados (nunca llegan a
    // 64 en Vídeo) y un fuego recortado. En Vídeo el recorte queda en 940; en Full, en 1023.
    {
        const int RBR = ((W + 63) / 64) * 256;
        std::vector<uint8_t> in((size_t)RBR * H, 0);
        auto make = [&](bool video, double gain, bool fire) {
            for (int y = 0; y < H; ++y) {
                uint8_t* row = &in[(size_t)y * RBR];
                for (int x = 0; x < W; ++x) {
                    double u = (double)x / W, v = (double)y / H;
                    double base = 0.035 + 0.25 * u * u + 0.08 * std::sin(v * 9 + u * 4) * 0.5 + 0.04;
                    if (fire && u > 0.7) base = 0.6 + (u - 0.7) * 3.0;  // sube y se recorta
                    uint32_t c[3];
                    const double k[3] = {1.0, 0.7, 0.45};
                    for (int s = 0; s < 3; ++s) {
                        double val = std::min(1.0, std::max(0.0, base * gain * (fire && u > 0.7 ? 1.0 : k[s])));
                        c[s] = (uint32_t)std::lround(video ? 64 + val * 876 : val * 1023);
                    }
                    uint32_t px = c[0] << 20 | c[1] << 10 | c[2];
                    row[x * 4 + 0] = px >> 24; row[x * 4 + 1] = px >> 16; row[x * 4 + 2] = px >> 8; row[x * 4 + 3] = px;
                }
            }
            return GuessRgbLevels(in.data(), W, H, RBR);
        };
        int gv = make(true, 1.0, true), gf = make(false, 1.0, true);
        int dv = make(true, 1.0, false), df = make(false, 1.0, false);
        char what[200];
        snprintf(what, sizeof(what), "niveles RGB: plano nocturno con fuego en Vídeo=%d (esperado -1), en Full=%d (+1); "
                 "sin fuego Vídeo=%d (0), Full=%d (nunca -1)", gv, gf, dv, df);
        st.Check(gv == -1 && gf == 1 && dv == 0 && df != -1, what);
    }

    // YUV: mismo plano nocturno en v210 (solo luma). En Vídeo, recorte en 940 -> Vídeo; en Full con
    // negros profundos -> Full; una cámara en Vídeo con superblancos hasta 1019 no debe dar Full.
    // Y la decodificación: blanco Full (1023) con Full puesto debe salir igual que blanco Vídeo (940).
    {
        const int RB10 = Compositor::V210RowBytes(W);
        std::vector<uint8_t> in((size_t)RB10 * H, 0);
        auto fill = [&](auto lumaAt) {
            for (int y = 0; y < H; ++y) {
                uint32_t* row = (uint32_t*)&in[(size_t)y * RB10];
                for (int gx = 0; gx < (W + 5) / 6; ++gx) {
                    uint32_t Yv[6];
                    for (int k = 0; k < 6; ++k) Yv[k] = (uint32_t)lumaAt(std::min(W - 1, gx * 6 + k), y);
                    const uint32_t C = 512;
                    row[gx * 4 + 0] = C | Yv[0] << 10 | C << 20;
                    row[gx * 4 + 1] = Yv[1] | C << 10 | Yv[2] << 20;
                    row[gx * 4 + 2] = C | Yv[3] << 10 | C << 20;
                    row[gx * 4 + 3] = Yv[4] | C << 10 | Yv[5] << 20;
                }
            }
        };
        auto night = [&](bool video, double top, double black) {
            fill([&](int x, int y) {
                double u = (double)x / W, v = (double)y / H;
                double val = black + 0.25 * u * u + 0.04 * std::sin(v * 9 + u * 4) + 0.04;
                if (u > 0.7) val = 0.6 + (u - 0.7) * 3.0;
                val = std::max(0.0, val);
                if (video) return (int)std::min(top, std::lround(64 + val * 876) * 1.0);
                return (int)std::lround(std::min(1.0, val) * 1023);
            });
            return GuessLevels(in.data(), W, H, RB10, 1);
        };
        int v = night(true, 940, 0.035), f = night(false, 1023, 0.0), cam = night(true, 1019, 0.035);
        int fl = night(false, 1023, 0.035);  // Full con negros levantados: no se puede saber, pero nunca Vídeo
        char what[220];
        snprintf(what, sizeof(what), "niveles YUV: Vídeo con recorte=%d (-1), Full con negros=%d (+1), "
                 "cámara con superblancos=%d (nunca +1), Full con negros levantados=%d (nunca -1)", v, f, cam, fl);
        st.Check(v == -1 && f == 1 && cam != 1 && fl != -1, what);

        // Profundidad del contenido: degradado de 10 bits -> 10; el mismo en 8 bits metido en 10
        // (con ceros o escalado x1023/255) -> 8.
        auto ramp = [&](int mode) {
            fill([&](int x, int y) {
                double val = 64 + 876.0 * x / (W - 1) * (0.6 + 0.4 * y / H);
                if (mode == 0) return (int)std::lround(val);
                int v8 = (int)std::lround(val / 4.0);
                return mode == 1 ? v8 << 2 : (int)std::lround(v8 * 1023.0 / 255.0);
            });
            return AnalyzeFrame(in.data(), W, H, RB10, 1).bits;
        };
        int b10 = ramp(0), b8z = ramp(1), b8s = ramp(2);
        snprintf(what, sizeof(what), "profundidad del contenido YUV: 10 bits=%d, 8 bits con ceros=%d, 8 bits escalado=%d", b10, b8z, b8s);
        st.Check(b10 == 10 && b8z == 8 && b8s == 8, what);

        g.comp.SetOutputSize(W, H, false, e);
        auto white = [&](int code, bool full) {
            fill([&](int, int) { return code; });
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp.UploadInput(15, in.data(), W, H, RB10, false, 1, full);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp.Render({d}, o, buf.data(), RB);
            return (int)buf[(size_t)540 * RB + 960 * 2 + 1];  // luma de salida en 8 bits (blanco = 235)
        };
        int yV = white(940, false), yF = white(1023, true), yVasF = white(940, true), yFasV = white(1023, false);
        snprintf(what, sizeof(what), "YUV 10 bits Full/Vídeo: blanco Vídeo=%d, blanco Full=%d (235); "
                 "Vídeo leído como Full=%d (oscurece), Full leído como Vídeo=%d (quema)", yV, yF, yVasF, yFasV);
        st.Check(std::abs(yV - 235) <= 1 && std::abs(yF - 235) <= 1 && yVasF < 225 && yFasV > 245, what);
    }

    // Configuración: guardar y volver a leer sin perder nada (capas con número, plantillas, recortes...)
    {
        std::string p = st.dir + "/config_prueba.ini";
        AppConfig a = g.ui, b;
        a.templates.push_back(GridLayout(2, 2, true, {0, 1}));
        a.layouts[0].saved = a.layouts[0].layers;
        a.layouts[1].layers[0].cropLock = false;
        // presets de escalado: uno propio, uno de serie retocado, una capa con valores propios
        ScalePreset up;
        up.id = "u1"; up.name = "Zoom foco B-Cam"; up.s.scaler = 2; up.s.antiRing = 0.6f; up.s.sharpen = 0.35f;
        a.scalePresets.push_back(up);
        for (auto& p2 : a.scalePresets)
            if (p2.id == "ampliacion") p2.s.sharpen = 0.25f;
        a.layouts[0].layers[0].scale = "u1";
        a.layouts[1].layers[0].scaleCustom = true;
        a.layouts[1].layers[0].custom.scaler = 1;
        a.layouts[1].layers[0].custom.sharpen = 0.15f;
        std::string err2;
        bool ok = SaveConfig(p, a) && LoadConfig(p, b, err2);
        const ScalePreset* bu = ok ? FindScalePreset(b, "u1") : nullptr;
        const ScalePreset* ba = ok ? FindScalePreset(b, "ampliacion") : nullptr;
        bool same = ok && b.layouts.size() == a.layouts.size() && b.templates.size() == a.templates.size() &&
                    !b.layouts[1].layers[0].cropLock && b.layouts[0].saved.size() == a.layouts[0].saved.size() &&
                    bu && bu->name == "Zoom foco B-Cam" && bu->s.scaler == 2 && std::fabs(bu->s.sharpen - 0.35f) < 1e-3f &&
                    ba && ba->builtin && std::fabs(ba->s.sharpen - 0.25f) < 1e-3f && b.scalePresets.size() == a.scalePresets.size();
        for (size_t i = 0; same && i < a.layouts.size(); ++i) same = SameLayers(a.layouts[i].layers, b.layouts[i].layers);
        st.Check(same, ok ? "configuración: guardar y leer conserva layouts, plantillas, recortes y presets de escalado"
                          : ("configuración: error al leer: " + err2).c_str());
    }

    float cell[4] = {1.4f, -0.3f, 0.5f, 0.5f};
    ClampCell(cell);
    st.Check(cell[0] >= 0 && cell[0] + cell[2] <= 1.0001f && cell[1] >= 0, "capa fuera del lienzo vuelve dentro");

    LayoutConfig r = PresetLayout(2);
    auto capa1 = [&]() -> LayerConfig& { for (auto& x : r.layers) if (x.id == 1) return x; return r.layers[0]; };
    capa1().input = 5;
    capa1().cell[0] = 0.1f;
    capa1().rotation = 0;
    ResetLayout(r);
    st.Check(capa1().input == 5 && capa1().rotation == 90 && std::fabs(capa1().cell[0] - 0.5f) < 1e-4f,
             "restablecer conserva la entrada y recupera tamaño y rotación");
    st.Check(PresetLayout(1).layers.back().id == 1 && GridLayout(2, 2, false, {}).layers.back().id == 1,
             "plantillas y rejillas: la Capa 1 queda delante (primera de la lista)");
    renderLayout(2);
}

static void SaveBackbuffer(const std::string& path, ID3D11Texture2D* bb) {
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g.comp.Device()->CreateTexture2D(&d, nullptr, &st))) return;
    g.comp.Context()->CopyResource(st, bb);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g.comp.Context()->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        FILE* f = fopen(path.c_str(), "wb");
        if (f) {
            fprintf(f, "P6 %u %u 255\n", d.Width, d.Height);
            for (UINT y = 0; y < d.Height; ++y) {
                const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                for (UINT x = 0; x < d.Width; ++x) fwrite(row + x * 4, 1, 3, f);
            }
            fclose(f);
        }
        g.comp.Context()->Unmap(st, 0);
    }
    st->Release();
}

// Escenas de la autoprueba: tamaño de ventana + estado de la interfaz.
struct Scene { int w, h, layout, sel; bool crop; int out; bool left, right; int edit; const char* file; };
static const Scene kScenes[] = {
    {1280, 720, 2, 0, false, -1, true, true, -1, "a_2apiladas.ppm"},
    {1920, 1080, 1, 1, false, 3, true, true, 0, "b_quad_editando_entrada.ppm"},
    {1600, 900, 0, 1, true, 3, true, true, -1, "c_recorte.ppm"},
    {1600, 900, 3, -1, false, -1, false, false, -1, "d_sin_paneles.ppm"},
    {1000, 640, 1, 2, false, -1, true, true, -1, "e_ventana_minima.ppm"},
    {1280, 720, 3, 0, false, 3, true, true, -3, "f_calidad_salida.ppm"},
    {1280, 720, 0, 1, false, -1, true, true, -4, "h_tres_entradas_abiertas.ppm"},
    {1280, 900, 0, 1, true, -1, true, true, -5, "i_escalado_capa.ppm"},
    {1280, 720, 0, 0, false, -1, true, true, -6, "j_escala_125.ppm"},
    {1280, 720, 0, -1, false, -1, true, true, -2, "g_renombrar.ppm"},
};
static const int kSceneCount = (int)(sizeof(kScenes) / sizeof(kScenes[0]));

static void SetupDemo() {
    // Simula una DeckLink Duo 2: SDI1 ocupado por otro programa, tres con carta de prueba.
    const char* names[] = {"DeckLink Duo (1)", "DeckLink Duo (2)", "DeckLink Duo (3)", "DeckLink Duo (4)"};
    for (int i = 0; i < 4; ++i) {
        Connector k;
        k.info.name = names[i];
        k.id = std::string("demo:") + names[i];
        k.info.vendor = "Blackmagic";
        k.info.model = "DeckLink Duo 2 (demo)";
        k.info.profile = "4 sub-dispositivos half duplex";
        k.info.duplex = "half duplex";
        k.info.hasInput = k.info.hasOutput = true;
        k.info.statusOk = true;
        g.conns.push_back(k);
    }
    g.conns[0].demoBusy = true;
    g.conns[0].info.busyPlayback = true;
    g.conns[1].demoPattern = 0;
    g.conns[2].demoPattern = 1;
    g.conns[3].demoPattern = 2;
}

// Vigilante: una segunda copia de Rotato, sin ventana, que espera a que la principal termine. Si
// termina sin parar las salidas (Administrador de tareas, fallo), deja la salida en negro y los
// canales libres, en vez de un fotograma congelado y canales "en uso por otro programa".
static int RunGuardian(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return 0;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    AjaLog("vigilante: Rotato ha terminado, limpieza");
    CleanStaleAja();  // si cerró bien no queda nada suyo y no hace nada
    return 0;
}

// El vigilante no puede ser hijo directo de Rotato: "Finalizar tarea" del Administrador de tareas
// cierra la aplicación con sus hijos, y el vigilante moriría con ella. Se lanza a través de un
// intermediario que termina enseguida: así queda suelto y sobrevive.
static void StartGuardian(DWORD pid = 0, bool direct = false) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    if (!pid) pid = GetCurrentProcessId();
    std::wstring cmd = L"\"" + std::wstring(exe) + (direct ? L"\" --vigilante " : L"\" --lanzar-vigilante ") + std::to_wstring(pid);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    for (int i = 1; i + 1 < __argc; ++i) {
        if (std::string(__argv[i]) == "--vigilante") return RunGuardian((DWORD)strtoul(__argv[i + 1], nullptr, 10));
        if (std::string(__argv[i]) == "--lanzar-vigilante") {
            StartGuardian((DWORD)strtoul(__argv[i + 1], nullptr, 10), true);
            return 0;
        }
    }
    SetUnhandledExceptionFilter(CrashHandler);
    ImGui_ImplWin32_EnableDpiAwareness();
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;

    SelfTest st;
    for (int i = 1; i < __argc; ++i) {
        std::string a = __argv[i];
        if (a == "--demo") g.demo = true;
        if (a == "--selftest" && i + 1 < __argc) { st.dir = __argv[++i]; g.demo = true; }
    }
    if (st.dir.empty() && !g.demo) { AjaLog("arranque"); StartGuardian(); }
    if (!st.dir.empty()) {
        CreateDirectoryA(st.dir.c_str(), nullptr);
        st.log = fopen((st.dir + "/resultado.txt").c_str(), "w");
        if (!st.log) return 3;
        gNoDialogs = true;
    }

    // ---- configuración
    g.cfgPath = ConfigPath(g.demo ? "rotato_demo.ini" : "rotato.ini");
    std::string err;
    if (!LoadConfig(g.cfgPath, g.ui, err) || !st.dir.empty()) {
        g.ui = AppConfig();
        g.ui.layouts = DefaultLayouts();
        EnsureScalePresets(g.ui);
        if (!g.demo) {  // de inicio, una entrada lista para elegir su conector
            g.ui.inputs[0] = InputConfig();
            g.editing.insert(0);
        }
        if (g.demo)
            for (int s = 0; s < 3; ++s) {
                g.ui.inputs[s].device = s + 1;
                g.ui.inputs[s].name = std::string("Cam ") + (char)('A' + s);
            }
    }
    for (auto& L : g.ui.layouts) L.uid = g.nextUid++;
    g.uiLayout = std::clamp(g.ui.startLayout, 0, (int)g.ui.layouts.size() - 1);
    g.forceTab = g.uiLayout;

    // ---- GPU
    if (!g.comp.Init(err)) {
        if (st.log) { fprintf(st.log, "FALLO  GPU: %s\n", err.c_str()); fclose(st.log); return 2; }
        MessageBoxA(nullptr, ("No se pudo iniciar la GPU: " + err).c_str(), "Rotato", MB_ICONERROR);
        return 1;
    }
    if (st.log) st.Check(true, "Direct3D 11 iniciado y shaders compilados");
    g.comp.SetOutputSize(1920, 1080, g.ui.output.tenBit, err);

    // ---- ventana
    HICON icon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0, 0, hInst, icon, LoadCursor(nullptr, IDC_ARROW),
                      nullptr, nullptr, L"Rotato", icon};
    RegisterClassExW(&wc);
    int w0 = st.log ? kScenes[0].w : 1600, h0 = st.log ? kScenes[0].h : 940;
    gHwnd = CreateWindowW(wc.lpszClassName, L"Rotato", WS_OVERLAPPEDWINDOW, 0, 0, w0, h0, nullptr, nullptr, hInst, nullptr);
    if (!CreateSwapChain()) {
        if (st.log) { fprintf(st.log, "FALLO  no se pudo crear la ventana Direct3D\n"); fclose(st.log); return 2; }
        MessageBoxA(nullptr, "No se pudo crear la ventana Direct3D.", "Rotato", MB_ICONERROR);
        return 1;
    }
    ShowWindow(gHwnd, st.log ? SW_SHOWNORMAL : SW_SHOWMAXIMIZED);
    UpdateWindow(gHwnd);

    // ---- ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    g.dpi = ImGui_ImplWin32_GetDpiScaleForHwnd(gHwnd);
    ApplyStyle(g.dpi);
    BuildFonts(g.dpi);
    ImGui_ImplWin32_Init(gHwnd);
    ImGui_ImplDX11_Init(g.comp.Device(), g.comp.Context());

    // ---- conectores
    if (g.demo) SetupDemo();
    else {
        g.driverVer = EnumerateDeckLink(g.devs);
        g.ajaVer = EnumerateAja(g.devs);
        for (auto& d : g.devs) {
            Connector k;
            k.dev = d.get();
            k.id = d->Id();
            g.conns.push_back(k);
        }
    }
    RefreshInfo();
    for (const LutEntry& e : g.ui.luts) LoadLutEntry(e);  // biblioteca de LUTs a la GPU
    // Los conectores se guardan por identificador estable: si cambia el orden (otra tarjeta, un
    // equipo Thunderbolt desconectado), cada entrada sigue apuntando a su toma. Configuraciones
    // antiguas, solo con índice, se traducen al identificador del conector que tenga ese índice.
    auto resolve = [](int& device, std::string& conn) {
        if (!conn.empty()) {
            device = ConnectorIndex(conn);
        } else if (device >= 0 && device < (int)g.conns.size()) {
            conn = g.conns[device].id;
        } else {
            device = -1;
        }
    };
    for (auto& [s, ic] : g.ui.inputs) resolve(ic.device, ic.conn);
    resolve(g.ui.output.device, g.ui.output.conn);
    SyncToRender();
    ManageCaptures();
    StartOutput();
    if (st.log) RunRenderChecks(st);

    double lastPreview = 0, lastAutoCheck = 0, lastManage = 0;
    bool done = false;
    int frameNo = 0, scene = 0;
    while (!done) {
        WaitForSingleObjectEx(gWait, 50, TRUE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        auto todo = std::move(g.pending);
        g.pending.clear();
        for (auto& f : todo) f();

        if (gResizeW) {
            std::lock_guard<std::mutex> lk(g.gpu);
            if (gRTV) { gRTV->Release(); gRTV = nullptr; }
            gSwap->ResizeBuffers(0, gResizeW, gResizeH, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
            gResizeW = gResizeH = 0;
            CreateRTV();
        }
        // Autoprueba: preparar la escena
        if (st.log && frameNo % 30 == 0 && scene < kSceneCount) {
            const Scene& sc = kScenes[scene];
            SetWindowPos(gHwnd, nullptr, 0, 0, sc.w, sc.h, SWP_NOMOVE | SWP_NOZORDER);
            g.uiLayout = sc.layout;
            g.forceTab = sc.layout;
            g.selLayer = sc.sel;
            g.showLeft = sc.left;
            g.showRight = sc.right;
            g.editing.clear();
            if (sc.edit >= 0) g.editing.insert(sc.edit);
            if (sc.edit == -4)  // todas las entradas desplegadas: el panel tiene que desplazarse
                for (auto& [s, ic] : g.ui.inputs) g.editing.insert(s);
            if (sc.edit == -2) g.renameIdx = sc.layout;  // diálogo de renombrar
            g.openQuality = sc.edit == -3 ? 1 : 0;       // apartado de calidad de salida
            g.scaleEditOpen = sc.edit == -5;              // ajustes de escalado de la capa
            g.scrollRightEnd = sc.edit == -5;
            static float dpiBefore = 0;
            if (sc.edit == -6) { dpiBefore = g.dpi; gNewDpi = 1.25f; }      // como si la pantalla pasara a 125 %
            else if (dpiBefore > 0) { gNewDpi = dpiBefore; dpiBefore = 0; } // y vuelta
            if (sc.crop) {  // la capa de delante del side by side, recortando su mitad izquierda
                LayerConfig& l = g.ui.layouts[sc.layout].layers[sc.sel];
                l.cropMode = 2;
                l.crop[0] = 0; l.crop[1] = 0; l.crop[2] = 960; l.crop[3] = 1080;
                if (sc.edit == -5) { l.crop[0] = 120; l.crop[1] = 120; l.crop[2] = 480; l.crop[3] = 270; }  // zoom x2
            }
            if (sc.out != g.ui.output.device) {
                g.ui.output.device = sc.out;
                StartOutput();
            }
            SyncToRender();
        }

        double t = Now();
        if (t - g.infoTime > 1.0) RefreshInfo();
        if (t - lastManage > 0.5) { lastManage = t; ManageCaptures(); }
        if (g.out && g.ui.output.mode == "auto" && t - lastAutoCheck > 1.0) {
            lastAutoCheck = t;
            std::string m = AutoMode();
            if (m != g.outMode && HdEquivalentKey(m) != g.outMode) StartOutput();
        }
        // En la autoprueba (renderizador por software, lento) se compone justo antes de cada captura.
        if (!g.out && (st.log ? frameNo % 30 == 28 : t - lastPreview > 1.0 / 30)) {
            lastPreview = t;
            RenderFrame(nullptr, 0);
        }
        if (g.dirty && !st.log && t - g.dirtyTime > 1.0) Save();

        if (gNewDpi > 0) {
            if (std::fabs(gNewDpi - g.dpi) > 0.01f) {
                g.dpi = gNewDpi;
                ApplyUiScale(g.dpi);
                ImGui_ImplDX11_InvalidateDeviceObjects();  // la textura de las fuentes se rehace en NewFrame
            }
            gNewDpi = 0;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        std::vector<ID3D11ShaderResourceView*> refs;

        if (!io.WantTextInput) {
            for (int k = 0; k < 9; ++k)
                if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + k), false) && k < (int)g.ui.layouts.size()) SelectLayout(k);
            LayoutConfig* L = CurrentLayout();
            if (L && g.selLayer >= 0 && g.selLayer < (int)L->layers.size() &&
                (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) {
                L->layers.erase(L->layers.begin() + g.selLayer);
                g.selLayer = -1;
                MarkDirty();
            }
            // Copiar, pegar y duplicar capas (Ctrl en Windows, Cmd en Mac)
            if (L && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C)) CopyLayer(*L, g.selLayer);
            if (L && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) PasteClip(*L);
            if (L && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_D)) DuplicateLayer(*L, g.selLayer);
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("Rotato", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);
        TopBar();
        float fullW = ImGui::GetContentRegionAvail().x;
        float leftW = std::clamp(fullW * 0.2f, 240 * g.dpi * kUiScale, 330 * g.dpi * kUiScale);
        float rightW = std::clamp(fullW * 0.25f, 300 * g.dpi * kUiScale, 400 * g.dpi * kUiScale);
        {   // ventana estrecha para la escala: los paneles ceden sitio y el lienzo conserva al menos un 30 %
            const float sides = (g.showLeft ? leftW : 0) + (g.showRight ? rightW : 0);
            if (sides > fullW * 0.7f && sides > 0) {
                const float k = fullW * 0.7f / sides;
                leftW *= k;
                rightW *= k;
            }
        }
        float bodyH = ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing() - style.ItemSpacing.y;
        if (g.showLeft) {
            static bool leftScrolls = false;
            PushPanelScrollbar(leftScrolls);
            ImGui::BeginChild("izq", ImVec2(leftW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding,
                              ImGuiWindowFlags_AlwaysVerticalScrollbar);
            ImGui::PopStyleColor(3);
            LeftPanel(refs);
            leftScrolls = ImGui::GetScrollMaxY() > 0.5f;
            ImGui::EndChild();
            ImGui::SameLine();
        }
        float centerW = ImGui::GetContentRegionAvail().x - (g.showRight ? rightW + style.ItemSpacing.x : 0);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("centro", ImVec2(centerW, bodyH), 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        EditorPanel(refs);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (g.showRight) {
            ImGui::SameLine();
            static bool rightScrolls = false;
            PushPanelScrollbar(rightScrolls);
            ImGui::BeginChild("dcha", ImVec2(0, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding,
                              ImGuiWindowFlags_AlwaysVerticalScrollbar);
            ImGui::PopStyleColor(3);
            RightPanel(refs);
            rightScrolls = ImGui::GetScrollMaxY() > 0.5f;
            if (g.scrollRightEnd) ImGui::SetScrollY(ImGui::GetScrollMaxY());  // autoprueba
            ImGui::EndChild();
        }
        StatusBar();
        ImGui::End();

        ImGui::Render();
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            const float clear[4] = {0.08f, 0.08f, 0.09f, 1};
            g.comp.Context()->OMSetRenderTargets(1, &gRTV, nullptr);
            g.comp.Context()->ClearRenderTargetView(gRTV, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            g.comp.Context()->OMSetRenderTargets(0, nullptr, nullptr);
            ++frameNo;
            if (st.log && frameNo % 30 == 29 && scene < kSceneCount) {
                ID3D11Texture2D* bb = nullptr;
                gSwap->GetBuffer(0, IID_PPV_ARGS(&bb));
                SaveBackbuffer(st.dir + "/" + kScenes[scene].file, bb);
                bb->Release();
                char what[160];
                snprintf(what, sizeof(what), "captura %s", kScenes[scene].file);
                st.Check(true, what);
                if (kScenes[scene].edit == -6) {
                    const float want = 16.0f * kUiScale * 1.25f;
                    snprintf(what, sizeof(what), "cambio de escala en directo (125 %%): texto a %.1f px (esperado %.1f)",
                             ImGui::GetFontSize(), want);
                    st.Check(std::fabs(ImGui::GetFontSize() - want) < 0.6f, what);
                }
                if (++scene == kSceneCount) done = true;
            }
            gSwap->Present(1, 0);
        }
        for (auto* r : refs) r->Release();
    }

    // ---- cierre
    if (!st.log) Save();
    StopOutput();
    for (int c = 0; c < (int)g.conns.size(); ++c) CloseCapture(c);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (gRTV) gRTV->Release();
    if (gSwap) gSwap->Release();
    g.conns.clear();
    g.devs.clear();
    DestroyWindow(gHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    CoUninitialize();
    if (st.log) {
        fprintf(st.log, "%s\n", st.fails ? "RESULTADO: HAY FALLOS" : "RESULTADO: TODO CORRECTO");
        fclose(st.log);
        return st.fails ? 2 : 0;
    }
    return 0;
}

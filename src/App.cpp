// Rotato: multiview por software para tarjetas Blackmagic DeckLink y AJA.
// Interfaz gráfica (Dear ImGui) sobre el motor de captura, composición en GPU y salida SDI.
// Este archivo no depende de la plataforma: la ventana, los diálogos y las rutas están en
// Platform.h (PlatformWin.cpp en Windows, PlatformMac.mm en macOS).
//
// Modelo:
//  - Conector: cada toma de vídeo de una tarjeta (p. ej. "DeckLink Duo (2)" o "Kona 4 · SDI 2"),
//    sea del fabricante que sea (ver VideoIO.h).
//  - Entrada 1..8: entradas globales. Se asigna un conector a cada una, y las capas
//    de todos los layouts hacen referencia a entradas, no a conectores.
//  - Salida: un conector libre.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <filesystem>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"  // orden visual de las pestañas reordenables

#include "Compositor.h"
#include "Config.h"
#include "VideoIO.h"
#include "Levels.h"
#include "FalseColor.h"
#include "LevelTracker.h"
#include "Lut.h"
#include "Platform.h"
#include "Scopes.h"
#include "FileInput.h"

static double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static ImTextureID Tex(void* tex) { return (ImTextureID)(intptr_t)tex; }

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

    std::unique_ptr<Compositor> comp;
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
    double outStart = 0;             // cuándo arrancó la salida (para no contar los tardíos del arranque)
    bool latencyReset = false;       // salida nueva de verdad (no un cambio de latencia): la latencia automática empieza de cero
    uint64_t outBadBase = 0;         // tardíos + perdidos al acabar el arranque
    bool keepPreroll = false;        // el próximo StartOutput viene de AutoLatency: conserva la cola que ha subido
    // Registro de rendimiento (Rendimiento.csv): lo que pasa en cada segundo con la salida activa
    std::atomic<int> perfRenderMaxUs{0};  // render más lento del segundo (hilo de salida)
    std::atomic<int> perfWaitMaxUs{0};    // espera más larga por la GPU (la estaba usando la interfaz)
    std::atomic<bool> hiResScopes{false}; // hay scopes en alta resolución en la salida
    double lastEdit = -100;          // último cambio de capas o layout (SyncToRender)
    std::string perfEvent;           // lo que ha pasado en este segundo, para el registro
    int perfLateEdit = 0;            // tardíos de este segundo durante un cambio de capas (no cuentan)

    std::vector<std::function<void()>> pending;  // acciones que paran/arrancan dispositivos
    bool dirty = false;
    double dirtyTime = 0;

    int selLayer = -1;
    bool snap = true;
    bool scaleEditOpen = false;  // apartado "Ajustar" del escalado de la capa
    bool scrollRightEnd = false; // autoprueba: panel derecho desplazado hasta el final
    // LUTs cargados en la GPU, por id de la biblioteca (bajo 'gpu': el render los lee)
    struct LutRuntime {
        int handle = -1;         // en el Compositor
        int size = 0;            // puntos por eje
        bool from1D = false;
        std::string err;         // si no se pudo leer
        std::shared_ptr<Lut3D> cpu;  // copia para el cuentagotas (unos pocos píxeles en la CPU)
    };
    std::map<std::string, LutRuntime> lutRt;
    // Falso color en la GPU, por entrada + escala (bajo 'gpu'). 'sig' resume todo lo que influye
    // (escala, curva, EI, niveles, medidas): si cambia, se rehace.
    struct FcRuntime {
        int handle = -1;
        std::string sig;
        std::string note;        // aviso para la interfaz (escala que no cuadra con la entrada)
        int idle = 0;            // composiciones seguidas sin usarse (se libera al rato)
    };
    std::map<std::string, FcRuntime> fcRt;
    // Leyendas: imagen subida como una entrada más (ranura kLegendSlot0 + n), por escala + entrada
    struct LegendRuntime {
        int slot = -1;
        std::string sig;
        int idle = 0;
    };
    std::map<std::string, LegendRuntime> legendRt;
    // Retículas de los scopes: imagen subida como una entrada más, por su firma (tipo, modo, escala, tamaño...)
    std::map<std::string, LegendRuntime> scopeRt;
    float ctxPos[2] = {0.5f, 0.5f};  // dónde se abrió el menú del lienzo (0..1 de la salida)
    std::set<int> cropOpen;      // capas con el apartado Recortar desplegado
    // Ventana externa
    bool extShown[plat::kExtWindows] = {};
    std::string extTitle[plat::kExtWindows];
    // Editor de escalas de falso color (ventana aparte)
    bool fcEditOpen = false;
    std::string fcEditScale = "rotato";  // escala que se edita
    int fcEditInput = -1;                // entrada de referencia (curva, EI, quemado)
    int fcEditLayer = -1;                // capa del layout actual que abrió el editor: la escala elegida es la suya
    int fcDrag = 0;                      // arrastre de un borde del tramo seleccionado (1 inicio, 2 fin)
    int fcSel = -1;                      // tramo seleccionado
    std::string fcMsg;                   // resultado de importar/exportar
    bool fcMsgErr = false;
    std::map<int, std::string> fcMeasureMsg;  // por entrada: resultado de la última medida
    bool hasClip = false;        // capa copiada (Ctrl+C), con todo: entrada, posición, recorte, escalado...
    LayerConfig clip;
    std::vector<LayerConfig> clipKids;  // sus subcapas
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
    float canvas[4] = {0, 0, 0, 0};  // lienzo en pantalla (x y w h), para soltar archivos encima
    std::string fileMsg;             // resultado de añadir un archivo
    bool fileMsgErr = false;
    std::atomic<int> soloId{0};      // modo solo: id de la capa que llena la salida (0 = todas)
    // La GPU no llegaba a tiempo a la salida con los scopes en alta resolución: van a resolución normal mientras la
    // carga de scopes no baje de la que había entonces (o hasta que la salida arranque de nuevo).
    std::atomic<bool> scopeLoRes{false};
    double loResLoad = 0;            // píxeles medidos por los scopes en alta resolución cuando bajaron
    double loResMs = 0;              // lo que tardaba entonces componer un cuadro con ellos (ms)
    std::atomic<double> curHiLoad{0};  // los que miden ahora (hilo de salida)
    double renderEma = 0;            // tiempo medio de componer un cuadro de salida (s)
} g;

// Suceso para el registro de rendimiento (Rendimiento.csv): cada uno una vez por segundo, aunque se repita.
static void PerfEvent(const std::string& e) {
    std::lock_guard<std::mutex> lk(g.state);
    if (g.perfEvent.find(e + "; ") == std::string::npos) g.perfEvent += e + "; ";
}

// Los scopes bajan a resolución normal: se apunta la carga y lo que costaba, para volver solo si va a caber.
static void LowerScopes(double load, double ms, const char* why) {
    g.loResLoad = load;
    g.loResMs = ms;
    g.scopeLoRes = true;
    PerfEvent(std::string("scopes a resolución normal (") + why + ")");
}

// Modo solo: la capa (con su leyenda) ocupando toda la salida. Si ya no existe, todas.
static std::vector<LayerConfig> SoloLayers(const std::vector<LayerConfig>& layers, int id) {
    const int i = id ? LayerIndexById(layers, id) : -1;
    if (i < 0 || layers[i].parent) return layers;
    std::vector<LayerConfig> v{layers[i]};
    LayerConfig& s = v[0];
    s.cell[0] = s.cell[1] = 0;
    s.cell[2] = s.cell[3] = 1;
    s.hidden = false;
    for (const LayerConfig& k : layers)
        if (k.parent == id) v.push_back(k);
    LayoutConfig t;  // la leyenda anclada se recoloca y escala con su capa, que ahora ocupa toda la salida
    t.layers = std::move(v);
    SyncSubLayers(t);
    return t.layers;
}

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
static std::string FcSignature(const FcScale& s, const InputConfig& in) {
    // Lo que cambia la tabla: curva, EI, rango, límites resueltos (publicados o medidos para este EI y modo) y la escala.
    const FcLimits L = FcInputLimits(in);
    char b[256];
    snprintf(b, sizeof(b), "%d|%d|%d|%.6f %.6f %.6f %.6f|%.6f|%d|%d|%.5f|%.3f %.3f %.3f|%d|%.5f|%.3f %.3f %.3f|", in.curve, in.ei,
             in.fullLevels ? 1 : 0, L.clipV, L.clipCh[0], L.clipCh[1], L.clipCh[2], L.floorV, s.stops ? 1 : 0, s.clipOn ? 1 : 0,
             s.clipMargin, s.clipRgb[0], s.clipRgb[1], s.clipRgb[2], s.floorOn ? 1 : 0, s.floorMargin, s.floorRgb[0], s.floorRgb[1],
             s.floorRgb[2]);
    std::string r = b;
    for (const FcBand& x : s.bands) {
        snprintf(b, sizeof(b), "%.6g %.6g %.3f %.3f %.3f %d %.3f;", x.lo, x.hi, x.rgb[0], x.rgb[1], x.rgb[2],
                 (x.blend ? 1 : 0) + (x.gray ? 2 : 0) + (x.fromClip ? 4 : 0), x.blendW);
        r += b;
    }
    return r;
}

// Escala que se usa de verdad: la de la capa si vale para la entrada (con curva log, Stops o IRE; con
// Rec 709, solo IRE); si no, la escala por defecto.
static std::string FcResolve(const AppConfig& c, const std::string& id, const InputConfig& in) {
    const bool log = FcCurveIsLog(in.curve);
    const FcScale* s = FcFindScale(c, id);
    if (s && (log || !s->stops)) return id;  // una señal log se puede medir en Stops o en IRE; Rec 709 solo en IRE
    const std::string& d = log ? c.fcDefaultStops : c.fcDefaultIre;
    const FcScale* ds = FcFindScale(c, d);
    return ds && ds->stops == log ? d : log ? "rotato" : "ire";
}

// Lo que mide el falso color de una capa: la señal de la cámara (su curva, EI y quemado) o, después del LUT,
// una imagen de vídeo (como Rec 709: solo IRE o 10 bits, quemado al 100 %).
static InputConfig FcMeasuredInput(const InputConfig& in, bool afterLut) {
    if (!afterLut) return in;
    InputConfig v = in;
    v.curve = 0;
    v.camera = 0;
    v.mode = false;
    v.measures.clear();
    return v;
}
static bool FcAfterLut(const LayerConfig& l) { return l.kind == 1 ? l.fcAfterLut : l.fcAfterLut && !l.lut.empty(); }
static std::string FcKey(int inputId, const std::string& scaleId, bool afterLut) {
    return std::to_string(inputId) + "|" + scaleId + (afterLut ? "|lut" : "");
}

// False Color de una entrada con una escala, listo en la GPU (con 'gpu' tomado).
static int FalseColorHandle(const AppConfig& c, int inputId, const InputConfig& in, const std::string& scaleId, bool afterLut) {
    const FcScale* s = FcFindScale(c, scaleId);
    if (!s) return -1;
    const FcScale* ire = FcFindScale(c, "ire");
    std::string sig = FcSignature(*s, in);
    App::FcRuntime& rt = g.fcRt[FcKey(inputId, scaleId, afterLut)];
    rt.idle = 0;
    if (rt.handle >= 0 && rt.sig == sig) return rt.handle;
    if (rt.handle >= 0) g.comp->DestroyFalseColor(rt.handle);
    const FcBuilt b = FcBuild(*s, in, ire);
    std::string err;
    rt.handle = g.comp->CreateFalseColor(b, err);
    rt.sig = sig;
    rt.note = rt.handle >= 0 ? b.note : err;
    return rt.handle;
}

static const int kLegendSlot0 = 48;  // ranuras del compositor para las leyendas (las entradas usan 0..)

// Ranura libre para una imagen de la interfaz (leyendas y retículas de scopes)
static int FreeUiSlot() {
    std::set<int> used;
    for (auto& [k, r] : g.legendRt) used.insert(r.slot);
    for (auto& [k, r] : g.scopeRt) used.insert(r.slot);
    int s = kLegendSlot0;
    while (used.count(s)) ++s;
    return s;
}

// Leyenda de una escala con una entrada, subida como textura (con 'gpu' tomado). Devuelve la ranura.
// Se dibuja al tamaño W x H que ocupa en la salida, para que la letra salga como en los scopes.
static int LegendSlot(const AppConfig& c, int inputId, const InputConfig& in, const std::string& scaleId, bool afterLut, int W, int H) {
    const FcScale* s = FcFindScale(c, scaleId);
    if (!s) return -1;
    const FcScale* shown = s->stops && !FcCurveIsLog(in.curve) ? FcFindScale(c, "ire") : s;
    if (!shown) return -1;
    const std::string sig = FcSignature(*shown, in);
    App::LegendRuntime& rt = g.legendRt[FcKey(inputId, scaleId, afterLut) + "|" + std::to_string(W) + "x" + std::to_string(H)];
    rt.idle = 0;
    if (rt.slot < 0) rt.slot = FreeUiSlot();
    if (rt.sig != sig) {
        const std::vector<uint8_t> img = FcLegendImage(*shown, in, W, H);
        g.comp->UploadInput(rt.slot, img.data(), W, H, ((W + 63) / 64) * 256, false, 2, true);
        rt.sig = sig;
    }
    return rt.slot;
}

// Retícula de un scope a W x H, subida como textura (con 'gpu' tomado). Devuelve la ranura (-1 sin retícula).
static int ScopeOverlaySlot(const ScopeConfig& sc, const InputConfig* curveIn, int W, int H) {
    if (!sc.grid || W < 8 || H < 8) return -1;
    char b[160];
    snprintf(b, sizeof(b), "%d|%d|%d|%d|%d|%d|%dx%d|%d|%d|%d", sc.type, sc.mode, sc.scale, sc.zoom, sc.skin ? 1 : 0, sc.boxes75 ? 1 : 0,
             W, H, curveIn ? curveIn->curve : -1, curveIn ? curveIn->ei : 0, curveIn && curveIn->fullLevels ? 1 : 0);
    App::LegendRuntime& rt = g.scopeRt[b];
    rt.idle = 0;
    if (rt.slot < 0) {
        rt.slot = FreeUiSlot();
        const std::vector<uint8_t> img = ScopeOverlayImage(sc, curveIn, W, H);
        g.comp->UploadInput(rt.slot, img.data(), W, H, ((W + 63) / 64) * 256, false, 2, true);
        rt.sig = b;
    }
    return rt.slot;
}

// Scope que mide la entrada 'slot' (srcW x srcH) en el recorte 'crop' girada 'sampleRot', dibujado en 'dest' (píxeles de
// salida) girado 'rot'. 'curveIn': entrada con curva log para la escala en Stops (nullptr = sin Stops). 'hiRes': mide
// la imagen entera y acumula al tamaño del gráfico en pantalla. Con 'gpu' tomado.
static LayerDraw ScopeLayerDraw(const ScopeConfig& sc, int slot, int srcW, int srcH, const float* crop, int sampleRot, int rot,
                                const float* dest0, const InputConfig* curveIn, int lut, bool hiRes) {
    LayerDraw d;
    d.slot = slot;
    memcpy(d.crop, crop, sizeof(d.crop));
    d.rotation = sampleRot;
    // tamaños pares (las texturas de la interfaz no admiten anchos impares)
    const float dest[4] = {dest0[0], dest0[1], (float)((int)dest0[2] & ~1), (float)((int)dest0[3] & ~1)};
    memcpy(d.dest, dest, sizeof(d.dest));
    d.kscale[0] = d.kscale[1] = 1;
    d.lut = lut;
    ScopeDraw& s = d.scope;
    s.type = sc.type;
    s.mode = sc.mode;
    s.chans = ScopeChannels(sc);
    s.sampleRot = sampleRot;
    s.rot = rot;
    const bool turn = rot == 90 || rot == 270;
    s.localW = (int)(turn ? dest[3] : dest[2]);
    s.localH = (int)(turn ? dest[2] : dest[3]);
    ScopePlotRect(sc, s.localW, s.localH, s.plot);
    int cw = std::max(1, (int)std::lround(crop[2] * srcW)), ch = std::max(1, (int)std::lround(crop[3] * srcH));
    if (sampleRot == 90 || sampleRot == 270) std::swap(cw, ch);
    if (hiRes) {  // la imagen entera (hasta 4K) y la traza al tamaño del gráfico
        s.gridW = std::min(cw, 3840);
        s.gridH = std::min(ch, 2160);
        s.accW = std::clamp((int)std::lround(s.plot[2]), 64, 4096);
        s.accH = std::clamp((int)std::lround(s.plot[3]), 64, 4096);
    } else {
        s.gridW = std::min(cw, sc.type == kScopeWaveform ? 1024 : 960);
        s.gridH = std::min(ch, 540);
        ScopeAccumSize(sc.type, s.gridW, s.accW, s.accH);
    }
    s.zoom = (float)sc.zoom;
    s.gain = ScopeGain(sc, s.accW, s.accH, s.gridW * s.gridH);
    s.bright = ScopeBrightness(sc);
    s.gridAlpha = sc.gridAlpha;
    s.bg = sc.bg;
    s.overlay = ScopeOverlaySlot(sc, curveIn, s.localW, s.localH);
    s.peaks = sc.peaks && sc.type == kScopeWaveform;
    s.scale = sc.scale;
    s.fontScale = ScopeFontScale(s.localW, s.localH);
    s.zone = sc.type == kScopeVector ? sc.zone : 0;
    s.cieCheck = sc.type == kScopeCie ? sc.cieCheck : 0;
    ScopeRgbToXyz(sc.mode, s.xyz);
    return d;
}

// Capas de un layout listas para el compositor a ow x oh (con 'gpu' tomado). Sin señal no se dibuja nada:
// nunca una imagen congelada que parezca buena.
static std::vector<LayerDraw> BuildDraws(const std::vector<LayerConfig>& layers, const std::map<int, InputConfig>& slots,
                                         const AppConfig& presets, const std::vector<std::pair<int, ICapture*>>& caps, int ow,
                                         int oh) {
    std::vector<LayerDraw> draws;
    for (int li : DrawOrder(layers)) {  // cada capa con sus subcapas delante
        const LayerConfig& l = layers[li];
        if (l.hidden) continue;  // deshabilitada (en una capa con subcapas, solo su imagen: las subcapas tienen su ojo)
        if (l.kind == 2) {  // scope: mide la imagen de su capa (su entrada, recorte y giro), con el LUT si se pide
            const int oi = l.parent ? LayerIndexById(layers, l.parent) : li;  // capa de scope suelta: ella misma
            if (oi < 0) continue;
            const LayerConfig& o = layers[oi];
            auto it2 = slots.find(o.input);
            if (it2 == slots.end() || it2->second.device < 0) continue;
            const int dev = it2->second.device;
            bool live = dev < (int)g.conns.size() && g.conns[dev].demoPattern >= 0;
            for (auto& p : caps) live |= p.first == dev && p.second->GetStatus().signal;
            if (!live) continue;
            int sw, sh;
            g.comp->InputSize(dev, sw, sh);
            LayerPlacement pl;
            if (!sw || !PlaceLayer(o, it2->second, sw, sh, ow, oh, pl)) continue;
            int lut = -1;
            if ((l.scope.afterLut || l.scope.type == kScopeCie) && !o.lut.empty()) {
                auto lr = g.lutRt.find(o.lut);
                if (lr != g.lutRt.end()) lut = lr->second.handle;
            }
            const bool stopsOk = !l.scope.afterLut && FcCurveIsLog(it2->second.curve);
            const float dest[4] = {std::round(l.cell[0] * ow), std::round(l.cell[1] * oh), std::round(l.cell[2] * ow),
                                   std::round(l.cell[3] * oh)};
            if (dest[2] < 8 || dest[3] < 8) continue;
            // el scope gira con su capa (monitor vertical): mide la imagen sin girar y se dibuja girado
            draws.push_back(ScopeLayerDraw(l.scope, dev, sw, sh, pl.crop, 0, l.rotation, dest, stopsOk ? &it2->second : nullptr, lut,
                                           o.scopeHiRes && !g.scopeLoRes));
            continue;
        }
        auto it = slots.find(l.input);
        int c = -1;
        InputConfig legendIn;  // la leyenda va entera, sin el recorte de la entrada
        const InputConfig* place = &legendIn;
        if (l.kind == 1) {
            if (l.fc.empty()) continue;
            const InputConfig lin = FcMeasuredInput(it != slots.end() ? it->second : InputConfig(), l.fcAfterLut);
            const bool turn = l.rotation == 90 || l.rotation == 270;
            int lw = (int)std::lround((turn ? l.cell[3] * oh : l.cell[2] * ow)), lh = (int)std::lround(turn ? l.cell[2] * ow : l.cell[3] * oh);
            lw = std::clamp(lw & ~1, 16, 4096);
            lh = std::clamp(lh, 8, 2160);
            c = LegendSlot(presets, l.input, lin, FcResolve(presets, l.fc, lin), l.fcAfterLut, lw, lh);
            if (c < 0) continue;
        } else {
            if (it == slots.end() || it->second.device < 0) continue;
            c = it->second.device;
            bool live = c < (int)g.conns.size() && g.conns[c].demoPattern >= 0;
            for (auto& p : caps) live |= p.first == c && p.second->GetStatus().signal;
            if (!live) continue;
            place = &it->second;
        }
        int sw, sh;
        g.comp->InputSize(c, sw, sh);
        LayerPlacement pl;
        if (!sw || !PlaceLayer(l, *place, sw, sh, ow, oh, pl)) continue;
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
        d.sharpen = l.kind == 1 ? 0.0f : ss.sharpen;
        if (l.kind == 0) {
            if (!l.lut.empty()) {
                auto lr = g.lutRt.find(l.lut);
                if (lr != g.lutRt.end()) d.lut = lr->second.handle;
            }
            d.gamut = l.gamut;
            if (!l.fc.empty()) {  // falso color: mide la señal de la cámara (sin el LUT) o la imagen ya con el LUT
                const bool after = FcAfterLut(l);
                const InputConfig min = FcMeasuredInput(it->second, after);
                d.fc = FalseColorHandle(presets, l.input, min, FcResolve(presets, l.fc, min), after);
                if (!after) d.lut = -1;
            }
        }
        draws.push_back(d);
    }
    return draws;
}

// Libera falsos colores y leyendas que nadie usa desde hace un rato (con 'gpu' tomado). La salida y la
// ventana externa componen por separado: se espera unos segundos antes de soltar nada.
static void CollectIdle() {
    for (auto it = g.fcRt.begin(); it != g.fcRt.end();) {
        if (++it->second.idle > 600) {
            if (it->second.handle >= 0) g.comp->DestroyFalseColor(it->second.handle);
            it = g.fcRt.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g.legendRt.begin(); it != g.legendRt.end();) {
        if (++it->second.idle > 600) it = g.legendRt.erase(it);
        else ++it;
    }
    for (auto it = g.scopeRt.begin(); it != g.scopeRt.end();) {  // retículas (al redimensionar se rehacen)
        if (++it->second.idle > 120) it = g.scopeRt.erase(it);
        else ++it;
    }
}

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
        if (g.layout >= 0 && g.layout < (int)g.cfg.layouts.size()) layers = SoloLayers(g.cfg.layouts[g.layout].layers, g.soloId);
        slots = g.cfg.inputs;
        presets.scalePresets = g.cfg.scalePresets;
        presets.fcScales = g.cfg.fcScales;
    }
    const auto tWait = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        if (g.demo && !g.demoUploaded) {
            for (int c = 0; c < (int)g.conns.size(); ++c)
                if (g.conns[c].demoPattern >= 0) {
                    auto pat = MakePattern(g.conns[c].demoPattern, 1920, 1080);
                    g.comp->UploadInput(c, pat.data(), 1920, 1080, 1920 * 2, false);
                }
            g.demoUploaded = true;
        }
        if (dst) {  // espera por la GPU (la interfaz la tenía): para el registro de rendimiento
            const int us = (int)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tWait).count();
            if (us > g.perfWaitMaxUs) g.perfWaitMaxUs = us;
        }
        for (auto& [c, in] : caps) {
            bool full = false;  // niveles (Full/Vídeo) de la entrada que usa este conector
            for (auto& [s, ic] : slots)
                if (ic.device == c) full = ic.fullLevels;
            g.seqs[c] = in->WithLatestFrame(g.seqs[c], [&](const uint8_t* p, int w, int h, int rb, bool il, int fmt) {
                g.comp->UploadInput(c, p, w, h, rb, il, fmt, full);
            });
        }
        const std::vector<LayerDraw> draws =
            BuildDraws(layers, slots, presets, caps, g.comp->OutputWidth(), g.comp->OutputHeight());
        // Carga de scopes en alta resolución: píxeles de entrada que miden. Si bajaron a resolución normal, vuelven a
        // alta solo si, con la carga de ahora, cabrían con holgura: lo que costaba componer al bajar, en proporción a
        // la carga (por lo alto: las capas de imagen no cuentan aparte). Quitar un scope de cien no basta.
        double hiLoad = 0;
        for (const LayerConfig& l : layers) {
            if (l.kind != 2 || !l.scopeHiRes || l.hidden) continue;
            auto it = slots.find(l.input);
            int sw = 0, sh = 0;
            if (it != slots.end() && it->second.device >= 0) g.comp->InputSize(it->second.device, sw, sh);
            hiLoad += (double)sw * sh;
        }
        if (dst && g.scopeLoRes && hiLoad < g.loResLoad && g.loResLoad > 0 && g.outFps > 0 &&
            g.loResMs * hiLoad / g.loResLoad < 0.6 * 1000.0 / g.outFps) {
            g.scopeLoRes = false;
            g.renderEma = 0;
            PerfEvent("scopes vuelven a alta resolución (menos carga)");
        }
        if (dst) g.curHiLoad = hiLoad;
        const auto t0 = std::chrono::steady_clock::now();
        g.comp->Render(draws, opt, dst, rowBytes);
        if (dst && g.outFps > 0) {  // con salida, Render espera a la GPU: si se come el cuadro, bajan los scopes
            const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if ((int)(dt * 1e6) > g.perfRenderMaxUs) g.perfRenderMaxUs = (int)(dt * 1e6);
            g.renderEma = g.renderEma * 0.9 + dt * 0.1;
            bool hi = false;
            for (const LayerDraw& d : draws) hi = hi || (d.scope.type >= 0 && d.scope.gridW * d.scope.gridH > 1024 * 540);
            g.hiResScopes = hi && !g.scopeLoRes;
            if (hi && g.renderEma > 0.75 / g.outFps && !g.scopeLoRes)
                LowerScopes(hiLoad, std::max(dt, g.renderEma) * 1000.0, "render lento");
        }
        CollectIdle();
    }
    for (auto& p : caps) p.second->Drop();
}

// Ventana externa: el layout elegido, compuesto al tamaño de la ventana (lo llama la interfaz).
static void RenderExtWindow(int i) {
    int w = 0, h = 0;
    plat::ExtWindowSize(i, w, h);
    if (w <= 0 || h <= 0) return;
    std::vector<std::pair<int, ICapture*>> caps;
    std::vector<LayerConfig> layers;
    std::map<int, InputConfig> slots;
    AppConfig presets;
    {
        std::lock_guard<std::mutex> lk(g.state);
        for (auto& [c, in] : g.caps) { in->Retain(); caps.push_back({c, in}); }
        const std::string want = i < (int)g.cfg.extWindows.size() ? g.cfg.extWindows[i].layout : std::string();
        for (const LayoutConfig& L : g.cfg.layouts)
            if (L.name == want) { layers = L.layers; break; }
        slots = g.cfg.inputs;
        presets.scalePresets = g.cfg.scalePresets;
        presets.fcScales = g.cfg.fcScales;
    }
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        const std::vector<LayerDraw> draws = BuildDraws(layers, slots, presets, caps, w, h);
        if (g.comp->RenderView(draws, w, h)) plat::ExtWindowPresent(i, g.comp->ViewNativeTexture(), w, h);
    }
    for (auto& p : caps) p.second->Drop();
}

static void SyncToRender() {
    std::lock_guard<std::mutex> lk(g.state);
    g.renderEma = 0;
    if (g.out && Now() - g.lastEdit > 1.0) g.perfEvent += "cambio de capas o layout; ";
    g.lastEdit = Now();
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

// ---- carpetas propias de Rotato (dentro de la de ajustes): LUTs del usuario y escalas de falso color
namespace fsys = std::filesystem;

static fsys::path U8Path(const std::string& s) {
#if defined(_WIN32)
    return fsys::u8path(s);
#else
    return fsys::path(s);
#endif
}
static std::string PathU8(const fsys::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static std::string FcFolder() { return plat::ConfigPath("False Color"); }
static std::string UserLutFolder() { return plat::ConfigPath("LUTs"); }

// Las escalas iban antes en la carpeta "Falso color": se pasan a "False Color" (sin pisar nada).
static void MigrateFcFolder() {
    std::error_code ec;
    const fsys::path oldDir = U8Path(plat::ConfigPath("Falso color")), newDir = U8Path(FcFolder());
    if (!fsys::is_directory(oldDir, ec)) return;
    fsys::create_directories(newDir, ec);
    bool all = true;
    for (const auto& e : fsys::directory_iterator(oldDir, ec)) {
        if (!e.is_regular_file()) continue;
        std::error_code ce;
        const fsys::path to = newDir / e.path().filename();
        if (!fsys::exists(to, ce)) fsys::copy_file(e.path(), to, ce);
        all &= !ce;
    }
    if (all && !ec) fsys::remove_all(oldDir, ec);
}

// LUTs de fabricante: las que vienen con Rotato (junto al programa) se copian a la carpeta LUTs de los
// ajustes, que es de donde se eligen. Se copia lo que falta y lo que ha cambiado en una versión nueva de
// Rotato; un archivo que el usuario haya cambiado no se pisa mientras Rotato no traiga otro distinto, y
// sus propios archivos no se tocan. Un índice (.rotato-incluidas) recuerda qué se copió (tamaño y fecha
// del original). Devuelve cuántos archivos se han copiado, o -1 si no hay LUTs incluidas.
static int SyncBundledLuts(const std::string& srcRoot, const std::string& dstRoot) {
    std::error_code ec;
    const fsys::path src = U8Path(srcRoot), dst = U8Path(dstRoot);
    if (!fsys::is_directory(src, ec)) return -1;
    std::map<std::string, std::string> index, seen;
    const fsys::path indexFile = dst / ".rotato-incluidas";
    if (FILE* f = plat::OpenFile(PathU8(indexFile), "rb")) {
        char line[2048];
        while (fgets(line, sizeof(line), f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            const size_t t = l.find('\t');
            if (t != std::string::npos) index[l.substr(0, t)] = l.substr(t + 1);
        }
        fclose(f);
    }
    int copied = 0;
    for (auto it = fsys::recursive_directory_iterator(src, ec); !ec && it != fsys::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code fe;
        if (!it->is_regular_file(fe)) continue;
        const fsys::path rel = fsys::relative(it->path(), src, fe);
        if (fe) continue;
        std::string key = PathU8(rel);
        std::replace(key.begin(), key.end(), '\\', '/');
        const auto size = fsys::file_size(it->path(), fe);
        const auto when = fsys::last_write_time(it->path(), fe).time_since_epoch().count();
        const std::string stamp = std::to_string(size) + " " + std::to_string((long long)when);
        seen[key] = stamp;
        const fsys::path to = dst / rel;
        const bool missing = !fsys::exists(to, fe);
        auto old = index.find(key);
        if (!missing && old != index.end() && old->second == stamp) continue;  // ya copiado y sin cambios
        if (!missing && old == index.end() && fsys::file_size(to, fe) == size) continue;  // ya estaba (copia anterior)
        fsys::create_directories(to.parent_path(), fe);
        fsys::copy_file(it->path(), to, fsys::copy_options::overwrite_existing, fe);
        if (!fe) ++copied;
        else seen.erase(key);
    }
    // Las que una versión anterior de Rotato copió y la actual ya no trae se quitan, si nadie las ha cambiado.
    for (auto& [k, v] : index) {
        if (seen.count(k)) continue;
        std::error_code fe;
        const fsys::path old = dst / U8Path(k);
        if (fsys::exists(old, fe) && std::to_string(fsys::file_size(old, fe)) == v.substr(0, v.find(' '))) fsys::remove(old, fe);
    }
    if (FILE* f = plat::OpenFile(PathU8(indexFile), "wb")) {
        for (auto& [k, v] : seen) fprintf(f, "%s\t%s\n", k.c_str(), v.c_str());
        fclose(f);
    }
    return copied;
}

static std::string SafeFileName(std::string n) {
    for (char& ch : n)
        if (strchr("\\/:*?\"<>|", ch) || (unsigned char)ch < 32) ch = '_';
    while (!n.empty() && (n.back() == ' ' || n.back() == '.')) n.pop_back();
    return n.empty() ? std::string("escala") : n;
}

// Escalas de la carpeta "False Color" que aún no están (por nombre): copiadas desde otro ordenador.
static void LoadFcFolder() {
    std::error_code ec;
    for (const auto& e : fsys::directory_iterator(U8Path(FcFolder()), ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".rfc") continue;
        std::string err, text;
        if (FILE* f = plat::OpenFile(PathU8(e.path()), "rb")) {
            char buf[65536];
            size_t r;
            while ((r = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < (1u << 20)) text.append(buf, r);
            fclose(f);
        }
        FcScale sc;
        if (!FcScaleFromText(text, sc)) continue;
        if (sc.name.empty()) sc.name = PathU8(e.path().stem());
        bool have = false;
        for (const FcScale& x : g.ui.fcScales) have |= x.name == sc.name;
        if (have) continue;
        for (int n = 1;; ++n) {
            sc.id = "f" + std::to_string(n);
            if (!FcFindScale(g.ui, sc.id)) break;
        }
        sc.builtin = false;
        g.ui.fcScales.push_back(sc);
    }
}

// Cada escala del usuario en su archivo (para copiarla a otro ordenador); los de escalas borradas se quitan.
static void SaveFcFolder() {
    std::set<std::string> keep;
    for (const FcScale& sc : g.ui.fcScales) {
        if (sc.builtin) continue;
        const std::string file = SafeFileName(sc.name) + ".rfc";
        keep.insert(file);
        const std::string text = FcScaleToText(sc);
        if (FILE* f = plat::OpenFile(FcFolder() + "/" + file, "wb")) {
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
        }
    }
    std::error_code ec;
    for (const auto& e : fsys::directory_iterator(U8Path(FcFolder()), ec))
        if (e.is_regular_file() && e.path().extension() == ".rfc" && !keep.count(PathU8(e.path().filename())))
            fsys::remove(e.path(), ec);
}

struct LutFile { std::string group, name, path; };
// Carpeta de LUTs como árbol: cada subcarpeta con su nombre, como en el disco.
struct LutDir {
    std::map<std::string, LutDir> dirs;
    std::vector<LutFile> files;
};
static LutDir gLutTree;
static bool gLutTreeScanned = false;
// .cube de una carpeta y sus subcarpetas; 'group' = subcarpeta (el fabricante).
static std::vector<LutFile> ScanLuts(const std::string& root) {
    std::vector<LutFile> v;
    std::error_code ec;
    const fsys::path base = U8Path(root);
    for (auto it = fsys::recursive_directory_iterator(base, ec); !ec && it != fsys::recursive_directory_iterator(); it.increment(ec)) {
        const fsys::path& p = it->path();
        std::string ext = PathU8(p.extension());
        for (auto& ch : ext) ch = (char)tolower((unsigned char)ch);
        if (!it->is_regular_file(ec) || ext != ".cube") continue;
        LutFile f;
        f.group = PathU8(p.parent_path().filename());
        if (p.parent_path() == base) f.group.clear();
        f.name = PathU8(p.stem());
        f.path = PathU8(p);
        v.push_back(f);
    }
    std::sort(v.begin(), v.end(), [](const LutFile& a, const LutFile& b) { return a.group != b.group ? a.group < b.group : a.name < b.name; });
    return v;
}

static LutDir ScanLutTree(const std::string& root) {
    LutDir t;
    std::error_code ec;
    const fsys::path base = U8Path(root);
    for (auto it = fsys::recursive_directory_iterator(base, ec); !ec && it != fsys::recursive_directory_iterator(); it.increment(ec)) {
        const fsys::path& p = it->path();
        std::string ext = PathU8(p.extension());
        for (auto& ch : ext) ch = (char)tolower((unsigned char)ch);
        if (!it->is_regular_file(ec) || ext != ".cube") continue;
        LutDir* d = &t;
        for (const fsys::path& part : fsys::relative(p.parent_path(), base, ec))
            if (PathU8(part) != ".") d = &d->dirs[PathU8(part)];
        d->files.push_back({"", PathU8(p.stem()), PathU8(p)});
    }
    std::function<void(LutDir&)> sortAll = [&](LutDir& d) {
        std::sort(d.files.begin(), d.files.end(), [](const LutFile& a, const LutFile& b) { return a.name < b.name; });
        for (auto& [n, sub] : d.dirs) sortAll(sub);
    };
    sortAll(t);
    return t;
}

static void Save() {
    for (auto& [s, ic] : g.ui.inputs) SyncConnectorIds(ic.device, ic.conn);
    SyncConnectorIds(g.ui.output.device, g.ui.output.conn);
    g.ui.startLayout = g.uiLayout;
    SaveConfig(g.cfgPath, g.ui);
    if (!g.demo) SaveFcFolder();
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
    const bool keep = g.keepPreroll;  // reinicio de AutoLatency: misma salida, conserva cola y resolución de scopes
    if (!keep) {  // salida nueva (formato, tarjeta, arranque): otra vez la mínima segura, y el freno de bajar de cero
        g.ui.output.preroll = 2;
        g.latencyReset = true;
    }
    g.keepPreroll = false;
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
        g.comp->SetOutputSize(vm.w, vm.h, g.ui.output.tenBit, e);
    }
    IPlayout* o = dev->CreatePlayout();
    std::string err;
    if (!o || !o->Start(mode, g.ui.output.preroll, g.ui.output.tenBit, RenderFrame, err)) {
        if (o) { o->Stop(); o->Drop(); }
        g.outErr = o ? err : "Este conector no puede sacar señal.";
        return;
    }
    g.out = o;
    g.outStart = Now();
    if (!keep) g.scopeLoRes = false;  // salida nueva (otro formato u otra tarjeta): se vuelve a probar la alta resolución
    g.renderEma = 0;
    {
        std::lock_guard<std::mutex> lk(g.state);
        g.perfEvent += "salida arranca con latencia " + std::to_string(g.ui.output.preroll) + "; ";
    }
    g.outBadBase = ~0ull;
    g.outMode = mode;
    g.outModeName = o->ModeName().empty() ? vm.name : o->ModeName();
    g.outFps = vm.fps;
}

static void RefreshInfo() {
    for (auto& k : g.conns)
        if (k.dev) k.info = k.dev->Query();
    g.infoTime = Now();
}

static void SanitizeName(std::string& n);

// ---- archivos como entrada: cada archivo es un conector más (FileInput.h)
static int EnsureFileConnector(const std::string& path) {
    const int have = ConnectorIndex(FileConnectorId(path));
    if (have >= 0) return have;
    g.devs.push_back(CreateFileConnector(path));
    Connector k;
    k.dev = g.devs.back().get();
    k.id = k.dev->Id();
    k.info = k.dev->Query();
    g.conns.push_back(k);  // sin realojar: se reservó sitio al arrancar (el render lee g.conns)
    return (int)g.conns.size() - 1;
}

// Nueva entrada con el archivo. Devuelve la entrada (-1 si no hay sitio o no se puede leer).
static int AddFileInput(const std::string& path) {
    if (!IsMediaFile(path)) {
        g.fileMsg = MediaFileName(path) + ": formato no admitido (" + MediaFileExtensions() + ").";
        g.fileMsgErr = true;
        return -1;
    }
    for (auto& [s, ic] : g.ui.inputs)  // ya está en una entrada
        if (ic.conn == FileConnectorId(path)) return s;
    if ((int)g.ui.inputs.size() >= kMaxInputs || g.conns.size() + 1 >= g.conns.capacity()) {
        g.fileMsg = "No caben más entradas (máximo " + std::to_string(kMaxInputs) + ").";
        g.fileMsgErr = true;
        return -1;
    }
    int s = 0;
    while (g.ui.inputs.count(s)) ++s;
    InputConfig ic;
    ic.conn = FileConnectorId(path);
    ic.device = EnsureFileConnector(path);
    ic.name = MediaFileName(path);
    const size_t dot = ic.name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) ic.name = ic.name.substr(0, dot);
    SanitizeName(ic.name);
    g.ui.inputs[s] = ic;
    g.fileMsg.clear();
    MarkDirty();
    return s;
}

// ============================================================ estilo y ayudas
static ImFont* gFontBold = nullptr;
static ImFont* gFontHeader = nullptr;  // encabezados de bloque (Entradas, Salida, Layout, Capas)
static bool gIcons = false;            // fuente de iconos de Windows (Segoe MDL2 / Fluent) cargada

// Iconos (Segoe MDL2 Assets / Segoe Fluent Icons), en UTF-8
// Atajos de teclado tal como se llaman en cada sistema
#ifdef __APPLE__
#define KEY_MOD "Cmd"
#define KEY_DEL "Borrar"
#define KEY_ALT "Option"
#else
#define KEY_MOD "Ctrl"
#define KEY_DEL "Supr"
#define KEY_ALT "Alt"
#endif
#define ICON_SAVE "\xee\x9d\x8e"     // E74E
#define ICON_RESET "\xee\x9c\xac"    // E72C
#define ICON_DELETE "\xee\x9d\x8d"   // E74D
#define ICON_ADD "\xee\x9c\x90"      // E710
#define ICON_COPY "\xee\xa3\x88"     // E8C8
#define ICON_ROT_L "\xee\x9e\xa7"    // E7A7
#define ICON_ROT_R "\xee\x9e\xa6"    // E7A6
#define ICON_FULL "\xee\x9d\x80"     // E740
#define ICON_VIEW "\xee\xa2\x90"     // E890
#define ICON_HIDE "\xee\xb4\x9a"     // ED1A
static const ImU32 kLayerCol[] = {IM_COL32(86, 170, 255, 255), IM_COL32(255, 166, 77, 255),
                                  IM_COL32(110, 214, 140, 255), IM_COL32(236, 112, 196, 255),
                                  IM_COL32(240, 214, 90, 255),  IM_COL32(160, 140, 255, 255),
                                  IM_COL32(90, 214, 214, 255),  IM_COL32(255, 120, 120, 255)};
static const ImVec4 kGreen(.42f, .85f, .55f, 1), kAmber(.96f, .72f, .32f, 1), kRed(1, .45f, .45f, 1),
    kBlue(.45f, .72f, 1, 1), kAccent(.26f, .52f, 1.0f, 1);

static ImU32 LayerColor(const LayerConfig& l) { return kLayerCol[((l.parent ? l.parent : l.id) + 7) % 8]; }  // subcapa: el de su capa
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

// Slider compacto: una línea fina con un punto y, a la derecha, el valor en una casilla (se arrastra o, con doble
// clic, se escribe). 'fmt' es el formato de la casilla; sin casilla si es nullptr. Devuelve true si cambia.
static bool SliderRow(const char* id, float* v, float vmin, float vmax, const char* fmt = "%.2f", float width = -1) {
    ImGui::PushID(id);
    const ImGuiStyle& st = ImGui::GetStyle();
    // En una ventana que se ajusta a su contenido, ocupar el ancho disponible la haría crecer sin fin: ancho fijo.
    const bool autoSize = (ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_AlwaysAutoResize) != 0;
    const float w = width > 0 ? width : autoSize ? ImGui::GetFontSize() * 22 : ImGui::GetContentRegionAvail().x;
    const float bw = fmt ? std::max(ImGui::CalcTextSize("00000").x, ImGui::CalcTextSize(fmt).x * 0.6f) + st.FramePadding.x * 2 : 0;
    const float tw = std::max(30.0f, w - (fmt ? bw + st.ItemSpacing.x : 0));
    const float h = ImGui::GetFrameHeight();
    bool changed = false;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##pista", ImVec2(tw, h));
    const bool active = ImGui::IsItemActive(), hov = ImGui::IsItemHovered();
    const float r = h * 0.2f, x0 = p0.x + r, x1 = p0.x + tw - r;
    if (active && vmax > vmin) {
        const float t = std::clamp((ImGui::GetIO().MousePos.x - x0) / std::max(1.0f, x1 - x0), 0.0f, 1.0f);
        const float nv = vmin + t * (vmax - vmin);
        if (nv != *v) { *v = nv; changed = true; }
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = p0.y + h / 2, t = vmax > vmin ? std::clamp((*v - vmin) / (vmax - vmin), 0.0f, 1.0f) : 0;
    const float kx = x0 + t * (x1 - x0);
    dl->AddLine(ImVec2(x0, cy), ImVec2(x1, cy), IM_COL32(70, 72, 78, 255), 2.0f);
    dl->AddLine(ImVec2(x0, cy), ImVec2(kx, cy), IM_COL32(120, 124, 132, 255), 2.0f);
    dl->AddCircleFilled(ImVec2(kx, cy), r * (active || hov ? 1.15f : 1.0f),
                        active ? ImGui::GetColorU32(ImGuiCol_SliderGrabActive) : IM_COL32(165, 168, 175, 255));
    if (fmt) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(bw);
        if (ImGui::DragFloat("##valor", v, (vmax - vmin) / 300.0f, vmin, vmax, fmt)) changed = true;
    }
    ImGui::PopID();
    return changed;
}

static bool SliderRowInt(const char* id, int* v, int vmin, int vmax, float width = -1) {
    float f = (float)*v;
    const bool ch = SliderRow(id, &f, (float)vmin, (float)vmax, "%.0f", width);
    const int nv = std::clamp((int)std::lround(f), vmin, vmax);
    const bool changed = ch && nv != *v;
    *v = nv;
    return changed;
}

static void ColorDot(ImU32 col) {
    float sz = ImGui::GetTextLineHeight() * 0.55f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    float y = p.y + (ImGui::GetTextLineHeight() - sz) / 2;
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + sz, y + sz), col, 3);
    ImGui::Dummy(ImVec2(sz, ImGui::GetTextLineHeight()));
    ImGui::SameLine();
}

static void* GrabSRV(int conn, int& w, int& h, std::vector<void*>& refs) {
    std::lock_guard<std::mutex> lk(g.gpu);
    void* srv = g.comp->AcquireInputTexture(conn);
    g.comp->InputSize(conn, w, h);
    if (srv) refs.push_back(srv);
    return srv;
}

static void SourceSize(int slot, int& w, int& h) {
    w = 1920; h = 1080;
    if (!SlotHasConnector(slot)) return;
    std::lock_guard<std::mutex> lk(g.gpu);
    int a, b;
    g.comp->InputSize(g.ui.inputs[slot].device, a, b);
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

static void PreviewBox(void* srv, int w, int h, const char* emptyText, ImU32 border) {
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
            s += full ? " Full" : " Legal";
            if ((st.looksFull && !full) || (st.looksLegal && full)) {
                col = kAmber;
                s += "  ·  revisa el rango de la señal (legal/full)";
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

static void InputCurveSection(int s, InputConfig& ic, int c);

// Reproducción de una entrada de archivo: reproducir/pausa, bucle y la línea de tiempo.
static std::string TimeText(double t) {
    char b[32];
    const int m = (int)(t / 60), sec = (int)t % 60, d = (int)((t - std::floor(t)) * 10);
    snprintf(b, sizeof(b), "%d:%02d.%d", m, sec, d);
    return b;
}

static void FilePlaybackControls(int c) {
    if (c < 0 || c >= (int)g.conns.size() || !g.conns[c].cap) return;
    IFilePlayer* pl = dynamic_cast<IFilePlayer*>(g.conns[c].cap);
    if (!pl || pl->IsStill()) return;
    const float h = ImGui::GetFrameHeight();
    {   // reproducir / pausa (dibujado: no depende de la fuente)
        const bool playing = pl->Playing();
        if (ImGui::Button("##play", ImVec2(h * 1.3f, h))) pl->SetPlaying(!playing);
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 col = ImGui::GetColorU32(ImGuiCol_Text);
        const float cx = (a.x + b.x) / 2, cy = (a.y + b.y) / 2, r = h * 0.26f;
        if (playing) {
            dl->AddRectFilled(ImVec2(cx - r * 0.9f, cy - r), ImVec2(cx - r * 0.25f, cy + r), col);
            dl->AddRectFilled(ImVec2(cx + r * 0.25f, cy - r), ImVec2(cx + r * 0.9f, cy + r), col);
        } else {
            dl->AddTriangleFilled(ImVec2(cx - r * 0.7f, cy - r), ImVec2(cx - r * 0.7f, cy + r), ImVec2(cx + r, cy), col);
        }
        Tip(playing ? "Pausa" : "Reproducir");
    }
    ImGui::SameLine();
    if (ToggleButton("Bucle", pl->Loop())) pl->SetLoop(!pl->Loop());
    Tip("Al llegar al final vuelve a empezar.");
    ImGui::SameLine();
    const std::string tt = TimeText(pl->Position()) + " / " + TimeText(pl->Duration());
    const float tw = ImGui::CalcTextSize(tt.c_str()).x;
    float pos = (float)pl->Position();
    if (SliderRow("##tiempo", &pos, 0, (float)std::max(0.01, pl->Duration()), nullptr,
                  std::max(40.0f, ImGui::GetContentRegionAvail().x - tw - ImGui::GetStyle().ItemSpacing.x)))
        pl->Seek(pos);
    Tip("Arrastra para ir a otro momento del archivo.");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", tt.c_str());
}

static void InputsPanel(std::vector<void*>& refs) {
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
            if (IsFileConnectorId(ic.conn)) FilePlaybackControls(ic.device);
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
            void* srv = nullptr;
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
            if (IsFileConnectorId(ic.conn)) {
                FilePlaybackControls(c);
                Hint(FileConnectorPath(ic.conn).c_str());
            }
            ImVec4 col;
            std::string st = SlotStatus(s, col);
            Wrapped(col, "%s", st.c_str());
            if (c >= 0 && g.conns[c].cap) {
                auto stt = g.conns[c].cap->GetStatus();
                if (!stt.note.empty()) Wrapped(kAmber, "%s", stt.note.c_str());
                if (stt.signal) {
                    Field("Rango de la señal");
                    int lv = ic.fullLevels ? 1 : 0;
                    const char* lvs[] = {"Legal (64-940)", "Full (0-1023)"};
                    ImGui::SetNextItemWidth(-1);
                    if (ImGui::Combo("##niveles", &lv, lvs, 2)) { ic.fullLevels = lv == 1; MarkDirty(); }
                    Tip("Cómo codifica el equipo de origen la señal. Lo normal en SDI es legal; Sony en log suele salir en full "
                        "salvo que la cámara o un conversor la pase a legal. Si los negros se ven aplastados y los blancos quemados, "
                        "prueba Full; si se ve lavada, Legal. El LUT y el False Color trabajan sobre la señal ya leída con este rango: "
                        "si el LUT se ve bien, el False Color también está bien.");
                    if (stt.looksFull && !ic.fullLevels)
                        Wrapped(kAmber, stt.sampling == "RGB 4:4:4"
                                            ? "La imagen tiene valores fuera de 64-940: probablemente llega en Full."
                                            : "Los negros bajan bastante de 64: probablemente llega en full.");
                    if (stt.looksLegal && ic.fullLevels)
                        Wrapped(kAmber, "Nada pasa de 64-940 y la imagen se recorta justo en 940 o 64: probablemente llega en legal.");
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
            InputCurveSection(s, ic, c);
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
    if ((int)g.ui.inputs.size() < kMaxInputs && ImGui::Button("Añadir archivo...", ImVec2(-1, 0))) {
        const std::string f = plat::ChooseFile("Añadir archivo", "Vídeo e imágenes", "mov;mp4;m4v;mxf;mkv;png;jpg;jpeg;tif;tiff;dpx;exr");
        if (!f.empty()) AddFileInput(f);
    }
    Tip("Un vídeo (ProRes, H.264, HEVC) o una imagen (PNG, JPG, TIFF, DPX, EXR) como una entrada más. "
        "También se puede arrastrar el archivo aquí o al lienzo.");
    if (!g.fileMsg.empty()) Wrapped(g.fileMsgErr ? kRed : kGreen, "%s", g.fileMsg.c_str());
    if (g.ui.inputs.empty()) Hint("Añade una entrada por cada cámara o señal y elige su conector, o arrastra aquí un vídeo o una imagen.");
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

// Ventana externa: otro layout en un monitor del ordenador (para tener aparte el falso color, por ejemplo).
// Ventanas virtuales: cada una con su layout, para llevarla a otro monitor (debajo del lienzo).
static int ExtWindowRows() { return 1 + (int)g.ui.extWindows.size(); }
static void ExtWindowSection() {
    ImGui::TextDisabled("Ventanas virtuales");
    ImGui::SameLine();
    ImGui::BeginDisabled((int)g.ui.extWindows.size() >= plat::kExtWindows);
    if (IconButton("nuevaVentana", ICON_ADD, "+", "Nueva ventana virtual con un layout")) {
        ExtWindowConfig w;
        const LayoutConfig* cur = CurrentLayout();
        w.layout = cur ? cur->name : g.ui.layouts.empty() ? std::string() : g.ui.layouts[0].name;
        g.ui.extWindows.push_back(w);
        MarkDirty();
    }
    ImGui::EndDisabled();
    Tip("Abre una ventana con el layout que elijas, para llevarla a otro monitor del ordenador (HDMI o DisplayPort). "
        "Arrástrala a ese monitor y haz doble clic (o pulsa F) para ponerla a pantalla completa; Esc vuelve a ventana. "
        "El lienzo toma el tamaño de la ventana. La salida SDI no cambia. Hasta 4 ventanas: cada una se compone en la "
        "GPU, así que más ventanas son más trabajo.");
    int del = -1;
    for (int i = 0; i < (int)g.ui.extWindows.size(); ++i) {
        ExtWindowConfig& w = g.ui.extWindows[i];
        ImGui::PushID(i);
        bool open = w.open;
        if (ImGui::Checkbox("##abierta", &open)) { w.open = open; MarkDirty(); }
        Tip("Abrir o cerrar esta ventana (se queda en la lista).");
        ImGui::SameLine();
        ImGui::Text("%d", i + 1);
        ImGui::SameLine();
        const float bw = ImGui::GetFrameHeight() * 2 + ImGui::GetStyle().ItemSpacing.x * 2;
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x - bw, 260 * g.dpi * kUiScale));
        const bool found = std::any_of(g.ui.layouts.begin(), g.ui.layouts.end(), [&](const LayoutConfig& L) { return L.name == w.layout; });
        if (ImGui::BeginCombo("##layout", found ? w.layout.c_str() : "Elegir layout...")) {
            for (const LayoutConfig& L : g.ui.layouts)
                if (ImGui::Selectable(L.name.c_str(), L.name == w.layout)) { w.layout = L.name; MarkDirty(); }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!g.extShown[i]);
        if (IconButton("pantalla", ICON_FULL, "Completa", "Pantalla completa en el monitor donde esté la ventana (doble clic o F en la ventana)."))
            plat::ExtWindowSetFullscreen(i, !plat::ExtWindowFullscreen(i));
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (IconButton("borrarVentana", ICON_DELETE, "Quitar", "Quitar esta ventana virtual")) del = i;
        ImGui::PopID();
    }
    if (del >= 0) {
        g.ui.extWindows.erase(g.ui.extWindows.begin() + del);
        MarkDirty();
    }
}

static void LeftPanel(std::vector<void*>& refs) {
    InputsPanel(refs);
    OutputSection();
}

// ============================================================ editor (centro)
static std::string SubLayerName(const LayerConfig& l) {
    if (l.kind == 1) {
        const FcScale* sc = FcFindScale(g.ui, l.fc);
        return std::string("Leyenda") + (sc ? " · " + sc->name : std::string());
    }
    return ScopeLabel(l.scope);
}

static std::string LayerLabel(const LayerConfig& l) {
    if (l.parent) return "Capa " + std::to_string(l.parent) + " · " + SubLayerName(l);
    if (l.kind == 2) return "Capa " + std::to_string(l.id) + " · " + ScopeLabel(l.scope) + " · " + SlotShort(l.input);
    if (l.kind == 1) {
        const FcScale* sc = FcFindScale(g.ui, l.fc);
        return "Capa " + std::to_string(l.id) + " · Leyenda" + (sc ? " · " + sc->name : std::string());
    }
    std::string s = "Capa " + std::to_string(l.id) + " · " + SlotShort(l.input);
    if (l.cropMode && l.cropOn) s += " (recorte)";
    return s;
}

static void CopyLayer(const LayoutConfig& L, int idx);
static void SyncLayout(LayoutConfig& L);
static void DeleteLayer(LayoutConfig& L, int idx);
static void SetLayerType(LayoutConfig& L, int idx, int type);
static int NewLayer(LayoutConfig& L, int input, int type, float cx = 0.5f, float cy = 0.5f);
static void CropSection(LayerConfig& l, std::vector<void*>& refs);
static void PasteClip(LayoutConfig& L);
static void DuplicateLayer(LayoutConfig& L, int idx);


// ============================================================ cuentagotas y marcadores
static InputConfig FcRefInput(int slot);
static int gSoloLayout = -1;  // layout en el que se entró en modo solo

// Códigos de 10 bits de un punto (u v, 0..1) de la imagen de una entrada, del último cuadro que ha llegado.
static bool SampleInput(int input, float u, float v, float rgb[3], float& y, bool& full) {
    auto it = g.ui.inputs.find(input);
    if (it == g.ui.inputs.end()) return false;
    const int dev = it->second.device;
    if (dev < 0 || dev >= (int)g.conns.size() || !g.conns[dev].cap) return false;
    full = it->second.fullLevels;
    bool ok = false;
    g.conns[dev].cap->WithLatestFrame(0, [&](const uint8_t* p, int w, int h, int rb, bool, int fmt) {
        ok = SampleCodes(p, w, h, rb, fmt, std::clamp((int)(u * w), 0, w - 1), std::clamp((int)(v * h), 0, h - 1), rgb, y);
    });
    return ok;
}

// Dónde va la imagen de una capa en la salida (con la señal que llega ahora).
static bool PlaceForView(const LayerConfig& l, LayerPlacement& pl, int ow, int oh) {
    auto it = g.ui.inputs.find(l.input);
    if (it == g.ui.inputs.end() || it->second.device < 0) return false;
    int sw = 0, sh = 0;
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        g.comp->InputSize(it->second.device, sw, sh);
    }
    return sw && PlaceLayer(l, it->second, sw, sh, ow, oh, pl);
}

// Punto de la imagen de la entrada (u v) -> punto de la salida en píxeles, y al revés (false si cae fuera).
static ImVec2 SrcToOut(const LayerPlacement& pl, float u, float v) {
    const float s = (u - pl.crop[0]) / pl.crop[2], t = (v - pl.crop[1]) / pl.crop[3];
    float x = s, y = t;
    if (pl.rotation == 90) { x = 1 - t; y = s; }
    else if (pl.rotation == 180) { x = 1 - s; y = 1 - t; }
    else if (pl.rotation == 270) { x = t; y = 1 - s; }
    return ImVec2(pl.dest[0] + x * pl.dest[2], pl.dest[1] + y * pl.dest[3]);
}
static bool OutToSrc(const LayerPlacement& pl, float ox, float oy, float& u, float& v) {
    const float x = (ox - pl.dest[0]) / pl.dest[2], y = (oy - pl.dest[1]) / pl.dest[3];
    if (x < 0 || y < 0 || x >= 1 || y >= 1) return false;
    float s = x, t = y;
    if (pl.rotation == 90) { s = y; t = 1 - x; }
    else if (pl.rotation == 180) { s = 1 - x; t = 1 - y; }
    else if (pl.rotation == 270) { s = 1 - y; t = x; }
    u = pl.crop[0] + s * pl.crop[2];
    v = pl.crop[1] + t * pl.crop[3];
    return true;
}

// Texto del valor, como mide el False Color de la capa: sin "Medir después del LUT", la señal de la cámara en códigos
// de 10 bits, la luma en % y, con curva log, los Stops de cada canal respecto al gris medio; con él, la imagen ya
// con el LUT de la capa (códigos de vídeo e IRE, como un monitor Rec 709).
// Sin 'detail', un solo número en la unidad del False Color de la capa (Stops, IRE o 10 bits), de la luma; sin False
// Color, en IRE. Con 'detail' (Mayúsculas), todo: R, G y B en códigos, la luma en % y los Stops de cada canal.
static std::string PinText(const LayerConfig& l, const float code[3], float y, bool full, bool detail) {
    const InputConfig in = FcRefInput(l.input);
    const FcScale* sc = l.fc.empty() ? nullptr : FcFindScale(g.ui, FcResolve(g.ui, l.fc, FcMeasuredInput(in, FcAfterLut(l))));
    const bool bits10 = sc && !sc->stops && sc->bits10;
    auto sig = [&](float c) { return full ? c / 1023.0f : (c - 64) / 876.0f; };  // 0..1 con el rango de la entrada
    auto num = [](double v, int dec) {
        char b[32];
        snprintf(b, sizeof(b), dec ? "%+.1f" : "%.0f", v);
        std::string s = b;
        for (auto& ch : s) if (ch == '.') ch = ',';
        return s;
    };
    char b[160];
    const auto lr = l.lut.empty() ? g.lutRt.end() : g.lutRt.find(l.lut);
    if (FcAfterLut(l) && lr != g.lutRt.end() && lr->second.cpu) {
        const float v[3] = {sig(code[0]), sig(code[1]), sig(code[2])};
        float o[3];
        ApplyLut(*lr->second.cpu, v, o);
        const float yo = 0.2126f * o[0] + 0.7152f * o[1] + 0.0722f * o[2];
        if (!detail) return bits10 ? num(64 + yo * 876, 0) : num(yo * 100, 0) + " %";
        snprintf(b, sizeof(b), "con LUT\nR %d  G %d  B %d\nY %s %%", (int)std::lround(64 + o[0] * 876), (int)std::lround(64 + o[1] * 876),
                 (int)std::lround(64 + o[2] * 876), num(yo * 100, 0).c_str());
        return b;
    }
    if (!detail) {
        if (sc && sc->stops && FcCurveIsLog(in.curve)) {
            const double sv = FcStopsAt(in.curve, in.ei, full, sig(y));
            return sv <= -29 ? std::string("-- st") : (std::fabs(sv) < 0.05 ? std::string("0,0") : num(sv, 1)) + " st";
        }
        return bits10 ? num(y, 0) : num(sig(y) * 100, 0) + " %";
    }
    snprintf(b, sizeof(b), "R %d  G %d  B %d\nY %s %%", (int)std::lround(code[0]), (int)std::lround(code[1]), (int)std::lround(code[2]),
             num(sig(y) * 100, 0).c_str());
    std::string s = b;
    if (FcCurveIsLog(in.curve)) {
        std::string st;
        for (int k = 0; k < 3; ++k) {
            const double sv = FcStopsAt(in.curve, in.ei, full, sig(code[k]));
            st += (k ? "  " : "") + std::string(k == 0 ? "R " : k == 1 ? "G " : "B ") + (sv <= -29 ? std::string("--") : num(sv, 1));
        }
        s += "\n" + st + " st";
    }
    return s;
}

// Marcadores de las capas a la vista y cuentagotas con Alt (Option). Alt+clic deja un marcador fijo.
// Devuelve true si el clic era para un marcador.
static bool PinsOverlay(LayoutConfig& L, const std::vector<LayerConfig>& view, ImVec2 p0, ImVec2 size, int ow, int oh,
                        bool hovered, bool clicked, ImDrawList* dl) {
    auto toCanvas = [&](ImVec2 o) { return ImVec2(p0.x + o.x / ow * size.x, p0.y + o.y / oh * size.y); };
    const bool detail = ImGui::GetIO().KeyShift;  // Mayúsculas: todos los valores
    const float fsz = ImGui::GetFontSize() * (detail ? 1.0f : 1.5f);
    auto label = [&](ImVec2 c, const std::string& head, const std::string& txt, ImU32 col) {
        const std::string all = head + txt;
        const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fsz, FLT_MAX, 0, all.c_str());
        ImVec2 a(c.x + 9 * g.dpi, c.y + 6 * g.dpi);
        if (a.x + ts.x + 8 > p0.x + size.x) a.x = c.x - 9 * g.dpi - ts.x - 8;
        if (a.y + ts.y + 6 > p0.y + size.y) a.y = c.y - 6 * g.dpi - ts.y - 6;
        dl->AddRectFilled(a, ImVec2(a.x + ts.x + 8, a.y + ts.y + 6), IM_COL32(0, 0, 0, 190), 4);
        dl->AddText(ImGui::GetFont(), fsz, ImVec2(a.x + 4, a.y + 3), col, all.c_str());
    };
    auto cross = [&](ImVec2 c, ImU32 col) {
        const float r = 6 * g.dpi;
        for (int k = 0; k < 2; ++k) {
            const ImU32 cc = k ? col : IM_COL32(0, 0, 0, 220);
            const float th = k ? 1.5f : 3.5f;
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x - 2, c.y), cc, th);
            dl->AddLine(ImVec2(c.x + 2, c.y), ImVec2(c.x + r, c.y), cc, th);
            dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y - 2), cc, th);
            dl->AddLine(ImVec2(c.x, c.y + 2), ImVec2(c.x, c.y + r), cc, th);
        }
    };
    for (const LayerConfig& l : view) {  // marcadores fijos
        if (l.kind != 0 || l.parent || l.hidden || l.pins.empty()) continue;
        LayerPlacement pl;
        if (!PlaceForView(l, pl, ow, oh)) continue;
        for (size_t k = 0; k + 1 < l.pins.size(); k += 2) {
            const ImVec2 c = toCanvas(SrcToOut(pl, l.pins[k], l.pins[k + 1]));
            cross(c, IM_COL32(255, 220, 60, 255));
            float rgb[3], y;
            bool full = false;
            const std::string head = std::to_string(k / 2 + 1) + "  ";
            label(c, head, SampleInput(l.input, l.pins[k], l.pins[k + 1], rgb, y, full) ? PinText(l, rgb, y, full, detail) : "sin señal",
                  IM_COL32(255, 220, 60, 255));
        }
    }
    if (!hovered || !ImGui::GetIO().KeyAlt) return false;
    const ImVec2 m = ImGui::GetMousePos();
    const float ox = (m.x - p0.x) / size.x * ow, oy = (m.y - p0.y) / size.y * oh;
    const std::vector<int> order = DrawOrder(view);
    for (int k = (int)order.size() - 1; k >= 0; --k) {  // la imagen de delante bajo el ratón
        const LayerConfig& l = view[order[k]];
        if (l.kind != 0 || l.parent || l.hidden) continue;
        LayerPlacement pl;
        float u, v;
        if (!PlaceForView(l, pl, ow, oh) || !OutToSrc(pl, ox, oy, u, v)) continue;
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        cross(m, IM_COL32(255, 255, 255, 255));
        float rgb[3], y;
        bool full = false;
        label(m, "", SampleInput(l.input, u, v, rgb, y, full) ? PinText(l, rgb, y, full, detail) : "sin señal", IM_COL32(255, 255, 255, 255));
        if (clicked) {
            const int ri = LayerIndexById(L.layers, l.id);
            if (ri >= 0 && L.layers[ri].pins.size() < 16) {
                L.layers[ri].pins.push_back(u);
                L.layers[ri].pins.push_back(v);
                MarkDirty();
            }
            return true;
        }
        return false;
    }
    return false;
}

static void EditorPanel(std::vector<void*>& refs) {
    void* srv = nullptr;
    int ow, oh;
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        srv = g.comp->AcquireOutputTexture();
        if (srv) refs.push_back(srv);
        ow = g.comp->OutputWidth();
        oh = g.comp->OutputHeight();
    }
    if (!srv || ow <= 0) return;

    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.y = std::max(50.0f, avail.y - ImGui::GetFrameHeightWithSpacing() * (1 + ExtWindowRows()) - ImGui::GetStyle().ItemSpacing.y);
    float s = std::min(avail.x / ow, avail.y / oh);
    ImVec2 size(ow * s, oh * s);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    p0.x += (avail.x - size.x) * 0.5f;
    p0.y += (avail.y - size.y) * 0.5f;
    ImGui::SetCursorScreenPos(p0);
    g.canvas[0] = p0.x; g.canvas[1] = p0.y; g.canvas[2] = size.x; g.canvas[3] = size.y;
    ImGui::Image(Tex(srv), size);
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##lienzo", size);
    bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive(), clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRect(ImVec2(p0.x - 1, p0.y - 1), ImVec2(p0.x + size.x + 1, p0.y + size.y + 1), IM_COL32(255, 255, 255, 30));
    dl->PushClipRect(p0, ImVec2(p0.x + size.x, p0.y + size.y), true);

    LayoutConfig* L = CurrentLayout();
    if (g.soloId && (g.uiLayout != gSoloLayout || !L || LayerIndexById(L->layers, g.soloId) < 0)) g.soloId = 0;
    if (L) {  // marcadores y cuentagotas (Alt), sobre lo que se ve: todas las capas o la del modo solo
        const int solo = g.soloId;
        if (PinsOverlay(*L, solo ? SoloLayers(L->layers, solo) : L->layers, p0, size, ow, oh, hovered, clicked, dl)) {
            ImGui::ClearActiveID();
            clicked = active = false;
        }
    }
    if (L && g.soloId) {  // modo solo: la capa llena la salida; doble clic o Esc para volver
        const std::string t = "Solo: " + LayerLabel(L->layers[LayerIndexById(L->layers, g.soloId)]) + "   ·   doble clic o Esc para volver";
        const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
        const ImVec2 a(p0.x + (size.x - ts.x) / 2 - 8, p0.y + 8);
        dl->AddRectFilled(a, ImVec2(a.x + ts.x + 16, a.y + ts.y + 8), IM_COL32(0, 0, 0, 190), 5);
        dl->AddText(ImVec2(a.x + 8, a.y + 4), IM_COL32(255, 255, 255, 230), t.c_str());
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyAlt) g.soloId = 0;
        L = nullptr;  // en modo solo no se mueve ni se redimensiona nada
    }
    if (L) {
        if (g.selLayer >= (int)L->layers.size()) g.selLayer = -1;
        auto cellRect = [&](const LayerConfig& l, ImVec2& a, ImVec2& b) {
            a = ImVec2(p0.x + l.cell[0] * size.x, p0.y + l.cell[1] * size.y);
            b = ImVec2(a.x + l.cell[2] * size.x, a.y + l.cell[3] * size.y);
        };
        ImVec2 m = ImGui::GetMousePos();
        const std::vector<int> order = DrawOrder(L->layers);  // del fondo al frente
        auto dashed = [&](ImVec2 a, ImVec2 b, ImU32 col, float th) {  // contorno discontinuo de una subcapa
            const float d = 6 * g.dpi;
            auto seg = [&](ImVec2 p, ImVec2 q) {
                const float len = std::hypot(q.x - p.x, q.y - p.y);
                for (float t = 0; t < len; t += 2 * d) {
                    const float t1 = std::min(len, t + d);
                    dl->AddLine(ImVec2(p.x + (q.x - p.x) * t / len, p.y + (q.y - p.y) * t / len),
                                ImVec2(p.x + (q.x - p.x) * t1 / len, p.y + (q.y - p.y) * t1 / len), col, th);
                }
            };
            seg(a, ImVec2(b.x, a.y)); seg(ImVec2(b.x, a.y), b); seg(b, ImVec2(a.x, b.y)); seg(ImVec2(a.x, b.y), a);
        };
        for (int pass = 0; pass < 2; ++pass)  // la seleccionada se dibuja la última, por encima
            for (int i = 0; i < (int)L->layers.size(); ++i) {
                bool sel = i == g.selLayer;
                if ((pass == 1) != sel) continue;
                const LayerConfig& l = L->layers[i];
                ImU32 col = LayerColor(l);
                ImVec2 a, b;
                cellRect(l, a, b);
                if (l.hidden && !sel) continue;  // oculta: nada en el lienzo, salvo seleccionada en la lista
                if (l.hidden) {
                    dashed(a, b, Alpha(col, 130), 1.0f);
                    for (float hx : {a.x, (a.x + b.x) / 2, b.x})
                        for (float hy : {a.y, (a.y + b.y) / 2, b.y})
                            if (!(hx == (a.x + b.x) / 2 && hy == (a.y + b.y) / 2))
                                dl->AddRect(ImVec2(hx - 4, hy - 4), ImVec2(hx + 4, hy + 4), Alpha(col, 160), 2, 0, 1.5f);
                    continue;
                }
                if (!SlotHasConnector(l.input) && !l.parent) {
                    dl->AddRectFilled(a, b, Alpha(col, 24));
                    const char* t = g.ui.inputs.count(l.input) ? "sin conector" : "sin entrada";
                    ImVec2 ts = ImGui::CalcTextSize(t);
                    dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), Alpha(col, 170), t);
                }
                // La seleccionada se marca solo con el borde (con un filo oscuro para que se vea sobre
                // cualquier imagen) y los tiradores: nada encima de la imagen que cambie su contraste.
                if (l.parent) {  // subcapa: discontinua
                    if (sel) dashed(ImVec2(a.x - 1, a.y - 1), ImVec2(b.x + 1, b.y + 1), IM_COL32(0, 0, 0, 200), 4.0f);
                    dashed(a, b, sel ? col : Alpha(col, 170), sel ? 2.0f : 1.0f);
                } else if (sel) {
                    dl->AddRect(ImVec2(a.x - 1, a.y - 1), ImVec2(b.x + 1, b.y + 1), IM_COL32(0, 0, 0, 200), 0, 0, 5.0f);
                    dl->AddRect(a, b, col, 0, 0, 2.5f);
                } else {
                    dl->AddRect(a, b, Alpha(col, 150), 0, 0, 1.0f);
                }
                std::string lab = l.parent ? SubLayerName(l) : LayerLabel(l);
                if (l.rotation && !l.parent) lab += "  " + std::to_string(l.rotation) + "°";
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

        static int dragMode = 0;  // 1 izq, 2 dcha, 4 arriba, 8 abajo, 16 mover, 32 girar
        static float startCell[4];
        static ImVec2 startMouse;
        static int startRot = 0;
        // Tirador de giro de la capa seleccionada: junto a su esquina de arriba a la derecha (dentro si no cabe fuera)
        auto rotHandle = [&](const LayerConfig& l, ImVec2& hc) {
            if (l.parent && l.anchored) return false;  // una subcapa anclada gira con su capa
            ImVec2 a, b;
            cellRect(l, a, b);
            const float o = 16 * g.dpi;
            hc = ImVec2(b.x + o, a.y - o);
            if (hc.x > p0.x + size.x - 6 || hc.y < p0.y + 6) hc = ImVec2(b.x - o * 1.4f, a.y + o * 1.4f);
            return true;
        };
        auto onRotHandle = [&]() {
            ImVec2 hc;
            if (g.selLayer < 0 || !rotHandle(L->layers[g.selLayer], hc)) return false;
            return std::hypot(m.x - hc.x, m.y - hc.y) < 9 * g.dpi;
        };
        if (g.selLayer >= 0) {  // dibujo del tirador
            ImVec2 hc;
            if (rotHandle(L->layers[g.selLayer], hc)) {
                const ImU32 col = LayerColor(L->layers[g.selLayer]);
                const float r = 7 * g.dpi;
                dl->AddCircleFilled(hc, r + 2, IM_COL32(0, 0, 0, 200));
                dl->AddCircleFilled(hc, r, IM_COL32(255, 255, 255, 255));
                dl->PathArcTo(hc, r * 0.55f, -2.6f, 1.6f, 12);
                dl->PathStroke(col, 0, 2.0f);
                const ImVec2 t(hc.x + r * 0.55f * std::cos(1.6f), hc.y + r * 0.55f * std::sin(1.6f));
                dl->AddTriangleFilled(ImVec2(t.x - 3 * g.dpi, t.y - 1 * g.dpi), ImVec2(t.x + 3 * g.dpi, t.y - 1 * g.dpi),
                                      ImVec2(t.x, t.y + 3 * g.dpi), col);
                if (hovered && !active && onRotHandle()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::SetTooltip("Arrastra para girar la capa (90°, 180°, 270°)");
                }
            }
        }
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
        if (hovered && g.selLayer >= 0 && !active && !onRotHandle()) cursorFor(edgeMask(L->layers[g.selLayer]));
        if (active && dragMode != 32) cursorFor(dragMode);
        if (active && dragMode == 32) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (clicked) {
            dragMode = 0;
            if (onRotHandle()) {
                dragMode = 32;
                startRot = L->layers[g.selLayer].rotation;
            } else if (g.selLayer >= 0) {
                dragMode = edgeMask(L->layers[g.selLayer]);
            }
            if (!dragMode) {  // la capa de delante bajo el ratón
                g.selLayer = -1;
                for (int k = (int)order.size() - 1; k >= 0; --k)
                    if (!L->layers[order[k]].hidden && edgeMask(L->layers[order[k]]) == 16) { g.selLayer = order[k]; dragMode = 16; break; }
            }
            if (g.selLayer >= 0) {
                memcpy(startCell, L->layers[g.selLayer].cell, sizeof(startCell));
                startMouse = m;
            }
        }
        // doble clic: la capa (o la de su leyenda) llena la salida
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && g.selLayer >= 0 && !ImGui::GetIO().KeyAlt) {
            const LayerConfig& sl = L->layers[g.selLayer];
            g.soloId = sl.parent ? sl.parent : sl.id;
            gSoloLayout = g.uiLayout;
        }
        // botón derecho: la capa bajo el ratón (o ninguna) y su menú
        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            g.selLayer = -1;
            for (int k = (int)order.size() - 1; k >= 0; --k)
                if (!L->layers[order[k]].hidden && edgeMask(L->layers[order[k]]) == 16) { g.selLayer = order[k]; break; }
            g.ctxPos[0] = (m.x - p0.x) / size.x;
            g.ctxPos[1] = (m.y - p0.y) / size.y;
            ImGui::OpenPopup("##menuCapa");
        }
        if (ImGui::BeginPopup("##menuCapa")) {
            const bool has = g.selLayer >= 0 && g.selLayer < (int)L->layers.size();
            if (has) ImGui::TextDisabled("%s", LayerLabel(L->layers[g.selLayer]).c_str());
            if (ImGui::MenuItem("Copiar", KEY_MOD "+C", false, has)) CopyLayer(*L, g.selLayer);
            if (g.hasClip && ImGui::MenuItem("Pegar", KEY_MOD "+V")) PasteClip(*L);
            if (ImGui::MenuItem("Duplicar", KEY_MOD "+D", false, has)) DuplicateLayer(*L, g.selLayer);
            if (has) {  // cambiar la entrada: la de la capa (en la leyenda, la de su capa)
                LayerConfig& cl = L->layers[g.selLayer];
                const int oi = cl.parent ? LayerIndexById(L->layers, cl.parent) : g.selLayer;
                const std::string mt = cl.parent ? "Entrada de la Capa " + std::to_string(cl.parent) : std::string("Entrada");
                if (oi >= 0 && ImGui::BeginMenu(mt.c_str())) {
                    for (auto& [sIn, ic] : g.ui.inputs)
                        if (ImGui::MenuItem(SlotName(sIn).c_str(), nullptr, L->layers[oi].input == sIn)) {
                            L->layers[oi].input = sIn;
                            SyncLayout(*L);
                            MarkDirty();
                        }
                    if (g.ui.inputs.empty()) ImGui::TextDisabled("Crea entradas en el panel izquierdo.");
                    ImGui::EndMenu();
                }
            }
            if (has && !L->layers[g.selLayer].parent && ImGui::BeginMenu("Tipo")) {  // imagen o un scope de su entrada
                const LayerConfig& cl = L->layers[g.selLayer];
                if (ImGui::MenuItem("Imagen", nullptr, cl.kind == 0)) SetLayerType(*L, g.selLayer, -1);
                ImGui::Separator();
                for (int t = 0; t < kScopeTypes; ++t)
                    if (ImGui::MenuItem(ScopeTypeName(t), nullptr, cl.kind == 2 && cl.scope.type == t)) SetLayerType(*L, g.selLayer, t);
                ImGui::EndMenu();
            }
            if (!g.ui.inputs.empty() && ImGui::BeginMenu("Nueva capa")) {  // con el reparto automático, se reparten el lienzo
                for (auto& [sIn, ic] : g.ui.inputs)
                    if (ImGui::BeginMenu(SlotName(sIn).c_str())) {
                        if (ImGui::MenuItem("Imagen")) NewLayer(*L, sIn, -1, g.ctxPos[0], g.ctxPos[1]);
                        ImGui::Separator();
                        for (int t = 0; t < kScopeTypes; ++t)
                            if (ImGui::MenuItem(ScopeTypeName(t))) NewLayer(*L, sIn, t, g.ctxPos[0], g.ctxPos[1]);
                        ImGui::EndMenu();
                    }
                ImGui::EndMenu();
            }
            if (!L->layers.empty() && ImGui::MenuItem("Repartir capas", nullptr, L->autoLayout)) {
                L->autoLayout = true;
                TileLayers(*L);
                MarkDirty();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Reparte las capas por el lienzo y las mantiene repartidas al añadir o quitar.");
            if (has && ImGui::MenuItem("Ver solo esta capa", "doble clic")) {
                const LayerConfig& sl = L->layers[g.selLayer];
                g.soloId = sl.parent ? sl.parent : sl.id;
                gSoloLayout = g.uiLayout;
            }
            if (has && !L->layers[g.selLayer].pins.empty() && ImGui::MenuItem("Quitar los marcadores")) {
                L->layers[g.selLayer].pins.clear();
                MarkDirty();
            }
            if (has && ImGui::MenuItem(L->layers[g.selLayer].hidden ? "Mostrar" : "Ocultar")) {
                L->layers[g.selLayer].hidden = !L->layers[g.selLayer].hidden;
                if (L->autoLayout) TileLayers(*L);
                MarkDirty();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Borrar", KEY_DEL, false, has)) DeleteLayer(*L, g.selLayer);
            ImGui::EndPopup();
        }
        if (active && g.selLayer >= 0 && dragMode == 32 && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
            // girar: el ángulo arrastrado alrededor del centro de la capa, en pasos de 90°
            ImVec2 a, b;
            cellRect(L->layers[g.selLayer], a, b);
            const ImVec2 c((a.x + b.x) / 2, (a.y + b.y) / 2);
            const float a0 = std::atan2(startMouse.y - c.y, startMouse.x - c.x), a1 = std::atan2(m.y - c.y, m.x - c.x);
            float dd = (a1 - a0) * 180.0f / 3.14159265f;
            while (dd > 180) dd -= 360;
            while (dd < -180) dd += 360;
            const int steps = (int)std::lround(dd / 90.0f);
            const int rot = ((startRot + steps * 90) % 360 + 360) % 360;
            if (rot != L->layers[g.selLayer].rotation) {
                L->layers[g.selLayer].rotation = rot;
                MarkDirty();
            }
        } else if (active && g.selLayer >= 0 && dragMode && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
            float dx = (m.x - startMouse.x) / size.x, dy = (m.y - startMouse.y) / size.y;
            float x0 = startCell[0], y0 = startCell[1], x1 = x0 + startCell[2], y1 = y0 + startCell[3];
            if (dragMode == 16) {
                float w = startCell[2], h = startCell[3];
                float nx = std::clamp(x0 + dx, 0.0f, 1.0f - w), ny = std::clamp(y0 + dy, 0.0f, 1.0f - h);
                // imán: el borde (izquierdo o derecho, de arriba o de abajo) que esté más cerca de su línea
                auto snapEdges = [](float p, float size) {
                    const float a = Snap(p), b = Snap(p + size);
                    const bool ha = a != p, hb = b != p + size;
                    if (ha && (!hb || std::fabs(a - p) <= std::fabs(b - (p + size)))) return a;
                    if (hb) return b - size;
                    return p;
                };
                nx = snapEdges(nx, w);
                ny = snapEdges(ny, h);
                x0 = nx; y0 = ny; x1 = nx + w; y1 = ny + h;
            } else {
                if (dragMode & 1) x0 = Snap(std::clamp(x0 + dx, 0.0f, 1.0f));
                if (dragMode & 2) x1 = Snap(std::clamp(x1 + dx, 0.0f, 1.0f));
                if (dragMode & 4) y0 = Snap(std::clamp(y0 + dy, 0.0f, 1.0f));
                if (dragMode & 8) y1 = Snap(std::clamp(y1 + dy, 0.0f, 1.0f));
            }
            LayerConfig& dl0 = L->layers[g.selLayer];
            if (!dl0.parent) L->autoLayout = false;  // colocada a mano: se acaba el reparto automático
            float* c = dl0.cell;
            c[0] = std::min(x0, x1); c[1] = std::min(y0, y1);
            c[2] = std::fabs(x1 - x0); c[3] = std::fabs(y1 - y0);
            ClampCell(c);
            if (dl0.parent) {  // subcapa anclada: su sitio dentro de la capa
                const int oi = LayerIndexById(L->layers, dl0.parent);
                if (oi >= 0) ComputeRel(dl0, L->layers[oi]);
            }
            SyncLayout(*L);  // las subcapas ancladas siguen a la capa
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
        const char* longH = "Clic: seleccionar  ·  Arrastrar: mover  ·  Doble clic: solo  ·  " KEY_ALT ": cuentagotas  ·  " KEY_MOD "+C/V/D  ·  " KEY_DEL ": borrar  ·  1-9: layout";
        const char* shortH = KEY_DEL ": borrar  ·  1-9: layout";
        ImGui::SameLine();
        float room = (p0.x + size.x - iw - 20) - ImGui::GetCursorScreenPos().x;
        if (ImGui::CalcTextSize(longH).x < room) ImGui::TextDisabled("%s", longH);
        else if (ImGui::CalcTextSize(shortH).x < room) ImGui::TextDisabled("%s", shortH);
        else ImGui::NewLine();
    }
    ImGui::SameLine(p0.x + size.x - ImGui::GetWindowPos().x - iw);
    ImGui::TextDisabled("%s", info.c_str());
    ImGui::SetCursorScreenPos(ImVec2(p0.x, ImGui::GetCursorScreenPos().y));
    ImGui::BeginGroup();
    ExtWindowSection();
    ImGui::EndGroup();
}

// Recorte sobre la imagen de la entrada.
static void CropEditor(LayerConfig& l, std::vector<void*>& refs) {
    int conn = SlotHasConnector(l.input) ? g.ui.inputs[l.input].device : -1;
    int w = 0, h = 0;
    void* srv = conn >= 0 && Capturing(conn) ? GrabSRV(conn, w, h, refs) : nullptr;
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
// Recortar: casilla para activarlo y, desplegado, sus opciones y la imagen de la entrada con el recuadro.
static void CropSection(LayerConfig& l, std::vector<void*>& refs) {
    ImGui::PushID("recortar");
    const bool open = g.cropOpen.count(l.id) > 0;
    if (ImGui::ArrowButton("##plegar", open ? ImGuiDir_Down : ImGuiDir_Right)) {
        if (open) g.cropOpen.erase(l.id);
        else g.cropOpen.insert(l.id);
    }
    Tip(open ? "Recoger" : "Desplegar: el recuadro sobre la imagen de la entrada y sus opciones");
    ImGui::SameLine();
    bool ownCrop = l.cropMode != 0 && l.cropOn;
    if (ImGui::Checkbox("Recortar", &ownCrop)) {
        if (!ownCrop) l.cropOn = false;  // se recuerda el recorte para volver a activarlo
        else {
            if (l.cropMode == 0) { l.cropMode = 1; l.crop[0] = l.crop[1] = 0; l.crop[2] = l.crop[3] = 1; }
            l.cropOn = true;
            g.cropOpen.insert(l.id);  // al activarlo, se despliega para dibujar el recuadro
        }
        MarkDirty();
    }
    Tip("Elige qué zona de la entrada usa esta capa: para separar cámaras de un multiview, quitar los menús de cámara o "
        "hacer zoom. Al desactivarlo se recuerda el recorte.");
    if (g.cropOpen.count(l.id)) {
        ImGui::Indent(ImGui::GetFontSize() * 0.8f);
        int srcW = 0, srcH = 0;
        if (SlotHasConnector(l.input)) {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp->InputSize(g.ui.inputs[l.input].device, srcW, srcH);
        }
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
        if (ownCrop) CropEditor(l, refs);
        else Hint("Marca Recortar para elegir la zona de la entrada.");
        ImGui::Unindent(ImGui::GetFontSize() * 0.8f);
    }
    ImGui::PopID();
}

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
    ImGui::TextUnformatted("Columnas");
    SliderRowInt("##columnas", &g.gridCols, 1, 4, ImGui::GetFontSize() * 11);
    ImGui::TextUnformatted("Filas");
    SliderRowInt("##filas", &g.gridRows, 1, 4, ImGui::GetFontSize() * 11);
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
    if (rt.handle >= 0) g.comp->DestroyLut(rt.handle);
    rt = App::LutRuntime();
    if (!ok) { rt.err = err; return; }
    rt.handle = g.comp->CreateLut(lut, err);
    if (rt.handle < 0) { rt.err = err; return; }
    rt.size = lut.size;
    rt.from1D = lut.from1D;
    rt.cpu = std::make_shared<Lut3D>(std::move(lut));
}

static const LutEntry* FindLut(const std::string& id) {
    for (const LutEntry& e : g.ui.luts)
        if (e.id == id) return &e;
    return nullptr;
}

// Añade un .cube a la biblioteca (si ya estaba, lo reutiliza y lo vuelve a leer). Devuelve su id.
static bool LutInUse(const std::string& id) {
    auto uses = [&](const std::vector<LayerConfig>& ls) {
        return std::any_of(ls.begin(), ls.end(), [&](const LayerConfig& l) { return l.lut == id; });
    };
    for (const LayoutConfig& L : g.ui.layouts)
        if (uses(L.layers) || uses(L.saved)) return true;
    for (const LayoutConfig& L : g.ui.templates)
        if (uses(L.layers) || uses(L.saved)) return true;
    return false;
}

// La biblioteca guarda las LUTs elegidas, la última al final (la lista enseña las 4 últimas). Las que ninguna
// capa usa y no están entre las 4 últimas se olvidan (el archivo no se toca).
static bool gKeepAllLuts = false;  // solo en las autopruebas, que cargan varias seguidas sin ponerlas en capas
static void RemoveLut(const std::string& id);
static void PruneLuts(const std::string& keep) {
    const int n = (int)g.ui.luts.size();
    std::vector<std::string> drop;
    for (int k = 0; !gKeepAllLuts && k < n - 4; ++k) {
        const LutEntry& e = g.ui.luts[k];
        if (e.id != keep && !LutInUse(e.id)) drop.push_back(e.id);
    }
    for (const std::string& id : drop) RemoveLut(id);  // ninguna capa la usa: solo se libera
}

static std::string AddLut(const std::string& path) {
    for (size_t k = 0; k < g.ui.luts.size(); ++k)
        if (g.ui.luts[k].path == path) {
            const LutEntry e = g.ui.luts[k];
            g.ui.luts.erase(g.ui.luts.begin() + k);  // pasa al final: la más reciente
            g.ui.luts.push_back(e);
            LoadLutEntry(e);
            PruneLuts(e.id);
            MarkDirty();
            return e.id;
        }
    LutEntry e;
    for (int n = 1;; ++n) {
        e.id = "l" + std::to_string(n);
        if (!FindLut(e.id)) break;
    }
    e.path = path;
    g.ui.luts.push_back(e);
    LoadLutEntry(e);
    PruneLuts(e.id);
    MarkDirty();
    return e.id;
}

// Quita un LUT de la biblioteca: las capas que lo usaban se quedan sin LUT.
static void RemoveLut(const std::string& id) {
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        auto it = g.lutRt.find(id);
        if (it != g.lutRt.end()) {
            if (it->second.handle >= 0) g.comp->DestroyLut(it->second.handle);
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
    return plat::ChooseFile("Cargar LUT", "LUT 3D", "cube");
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

// ============================================================ falso color (interfaz)
static std::string Num(double v, int dec, bool sign = false) {
    char b[32];
    snprintf(b, sizeof(b), sign ? "%+.*f" : "%.*f", dec, v);
    std::string r = b;
    for (auto& ch : r) if (ch == '.') ch = ',';
    return r;
}

// Diafragmas en el formato de un fotómetro: +2, +1 1/3, -2/3, 0.
static std::string StopText(double v) {
    const double t = std::round(v * 3.0);
    if (std::fabs(v * 3.0 - t) < 0.02) {
        const int n = (int)t;
        const int whole = std::abs(n) / 3, frac = std::abs(n) % 3;
        if (n == 0) return "0";
        std::string r = n < 0 ? "-" : "+";
        if (whole) r += std::to_string(whole);
        if (frac) r += std::string(whole ? " " : "") + std::to_string(frac) + "/3";
        return r;
    }
    const double h = std::round(v * 2.0);
    if (std::fabs(v * 2.0 - h) < 0.02) {
        const int n = (int)h;
        const int whole = std::abs(n) / 2;
        std::string r = n < 0 ? "-" : "+";
        if (whole) r += std::to_string(whole) + " ";
        return r + "1/2";
    }
    return Num(v, 2, true);
}

static ImU32 Col3(const float* c, float a = 1) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c[0], c[1], c[2], a)); }

static InputConfig FcRefInput(int slot) {
    auto it = g.ui.inputs.find(slot);
    return it != g.ui.inputs.end() ? it->second : InputConfig();
}

static FcScale* FcEditable(const std::string& id) {
    for (FcScale& s : g.ui.fcScales)
        if (s.id == id) return &s;
    return nullptr;
}

// Escala que sale al activar el False Color: la elegida como "por defecto" para curvas log o para Rec 709.
static std::string FcDefaultFor(const InputConfig& in) { return FcResolve(g.ui, std::string(), in); }

// Unidades de la escala en texto: "+1 1/3" o "45 %".
static std::string FcUnitText(const FcScale& s, double x) {
    if (!s.stops && s.bits10) return Num(64 + x * 8.76, 0) + " (10 bits)";
    return s.stops ? StopText(x) : Num(x, 0) + " %";
}

// Tramos de la escala: primero los del gris medio (cada uno hasta el siguiente), luego los anclados al
// quemado (cada uno de quemado + lo a quemado + hi). Posiciones en las unidades de la escala.
static int FcGrayCount(const FcScale& s) {
    int n = 0;
    while (n < (int)s.bands.size() && !s.bands[n].fromClip) ++n;
    return n;
}
static double FcBandStart(const FcScale& s, int i, double clipX) {
    const FcBand& b = s.bands[i];
    if (b.fromClip) return clipX + b.lo;
    return i == 0 ? -1e9 : b.lo;
}
static double FcBandEnd(const FcScale& s, int i, double clipX) {
    const FcBand& b = s.bands[i];
    if (b.fromClip) return clipX + std::max(b.hi, b.lo);
    return i + 1 < FcGrayCount(s) ? s.bands[i + 1].lo : 1e9;
}
// Tramo que se ve en v: un anclado si cae dentro de él (el último manda), si no el del gris medio.
static int FcBandAt(const FcScale& s, double v, double clipX) {
    int k = -1;
    for (int i = FcGrayCount(s); i < (int)s.bands.size(); ++i)
        if (v >= FcBandStart(s, i, clipX) && v < FcBandEnd(s, i, clipX)) k = i;
    if (k >= 0) return k;
    k = 0;
    for (int i = 1; i < FcGrayCount(s); ++i)
        if (v >= s.bands[i].lo) k = i;
    return FcGrayCount(s) ? k : -1;
}

// Ordena los tramos y deja el primero sin inicio.
static void FcNormalize(FcScale& s) { FcSortBands(s); }

// Índice de un tramo tras reordenar (se busca por su contenido).
static int FcFindBand(const FcScale& s, const FcBand& x) {
    for (int k = 0; k < (int)s.bands.size(); ++k) {
        const FcBand& b = s.bands[k];
        if (b.fromClip == x.fromClip && std::fabs(b.lo - x.lo) < 1e-4f && std::fabs(b.hi - x.hi) < 1e-4f &&
            !memcmp(b.rgb, x.rgb, sizeof(x.rgb)))
            return k;
    }
    return -1;
}

// Barra de la escala tal como se verá con la entrada 'in' (quemado y ruido incluidos). Devuelve el
// tramo de la escala sobre el que se ha hecho clic, o -1. 'sel' se dibuja recuadrado y, si 'edit' no es
// nulo (es la misma escala), sus bordes blancos se pueden arrastrar en pasos de 1/10 de Stop o 1 IRE.
static int FcBar(const FcScale& s, const InputConfig& in, float h, int sel, bool interactive, FcScale* edit = nullptr) {
    std::vector<FcBand> eff = FcEffectiveBands(s, in);
    const bool stops = s.stops;
    const int curve = FcCurveIsLog(in.curve) ? in.curve : kCurveLogC4;
    const FcLimits L = FcInputLimits(in);
    const double clipX = FcClipX(s, in);
    double lo, hi;
    if (stops) {
        const double floorS = L.floorV >= 0 ? FcStopsAt(curve, in.ei, in.fullLevels, L.floorV) : -8.0;
        lo = std::floor(std::min(floorS, -6.0)) - 1;
        hi = std::ceil(clipX) + 1;
        for (int i = 0; i < (int)s.bands.size(); ++i) {
            const double a = FcBandStart(s, i, clipX);
            if (a > -1e8) { lo = std::min(lo, std::floor(a) - 1.0); hi = std::max(hi, std::ceil(a) + 1.0); }
        }
        hi = std::min(hi, 16.0);
        lo = std::max(lo, -14.0);
    } else {
        lo = 0;
        hi = 109;  // lo más alto que puede llevar una señal de vídeo (superblanco, código 1019)
    }
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float lab = ImGui::GetTextLineHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto X = [&](double v) { return p0.x + (float)((std::clamp(v, lo, hi) - lo) / (hi - lo)) * w; };
    auto grayAt = [&](double v) {  // gris que se verá en un tramo "en gris": la luminancia de la señal ahí
        const double sig = stops ? FcSignalAtStops(curve, in.ei, in.fullLevels, v) : v / 100.0;
        const float gv = (float)std::clamp(sig, 0.0, 1.0);
        return ImGui::ColorConvertFloat4ToU32(ImVec4(gv, gv, gv, 1));
    };
    for (size_t i = 0; i < eff.size(); ++i) {
        const double a = std::max<double>(eff[i].lo, lo), b = i + 1 < eff.size() ? std::min<double>(eff[i + 1].lo, hi) : hi;
        if (b <= a) continue;
        const ImU32 ca = eff[i].gray ? grayAt(a) : Col3(eff[i].rgb);
        if (eff[i].blend && i + 1 < eff.size()) {
            // igual que en la GPU: el degradado ocupa la última parte del tramo (como mucho 1 Stop o 10 IRE en el primero)
            const double a0 = std::max<double>(eff[i].lo, eff[i + 1].lo - (stops ? 1.0 : 10.0));
            const double s0 = std::max(a, eff[i + 1].lo - (eff[i + 1].lo - a0) * std::clamp(eff[i].blendW, 0.02f, 1.0f));
            const ImU32 cs = eff[i].gray ? grayAt(s0) : ca;
            const ImU32 cb = eff[i + 1].gray ? grayAt(eff[i + 1].lo) : Col3(eff[i + 1].rgb);
            if (s0 > a) dl->AddRectFilledMultiColor(ImVec2(X(a), p0.y), ImVec2(X(s0), p0.y + h), ca, cs, cs, ca);
            dl->AddRectFilledMultiColor(ImVec2(X(s0), p0.y), ImVec2(X(b), p0.y + h), cs, cb, cb, cs);
        } else {
            const ImU32 cb = eff[i].gray ? grayAt(b) : ca;
            dl->AddRectFilledMultiColor(ImVec2(X(a), p0.y), ImVec2(X(b), p0.y + h), ca, cb, cb, ca);
        }
    }
    dl->AddRect(p0, ImVec2(p0.x + w, p0.y + h), IM_COL32(255, 255, 255, 60));
    // marcas: cada Stop (o cada 10 IRE, o cada 100 códigos en 10 bits), con número cada 2 si no caben
    const bool b10 = !stops && s.bits10;
    const double step = stops ? 1.0 : b10 ? 100.0 / 8.76 : 10.0, off = b10 ? 64 / 8.76 : 0.0;
    const float minGap = ImGui::CalcTextSize(b10 ? "1000" : "+10").x + 6;
    const int every = (w / (float)((hi - lo) / step)) < minGap ? 2 : 1;
    for (double v0 = std::ceil((lo + off) / step) * step; v0 - off <= hi + 1e-9; v0 += step) {
        const double v = v0 - off;
        const float x = X(v);
        const bool zero = stops && std::fabs(v) < 1e-9;
        dl->AddLine(ImVec2(x, p0.y + h), ImVec2(x, p0.y + h + (zero ? 6.0f : 4.0f)), IM_COL32(200, 200, 200, zero ? 255 : 150));
        if (((int)std::lround(v0 / step)) % every == 0) {
            std::string t = stops ? (zero ? "0" : StopText(v)) : b10 ? Num(v0 * 8.76, 0) : Num(v, 0);
            const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
            dl->AddText(ImVec2(std::clamp(x - ts.x / 2, p0.x, p0.x + w - ts.x), p0.y + h + 6),
                        zero ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled), t.c_str());
        }
    }
    // tramo seleccionado (posiciones con el quemado de esta entrada)
    const bool hasSel = sel >= 0 && sel < (int)s.bands.size();
    double selA = 0, selB = 0;
    if (hasSel) {
        selA = std::max(lo, FcBandStart(s, sel, clipX));
        selB = std::min(hi, FcBandEnd(s, sel, clipX));
        dl->AddRect(ImVec2(X(selA) - 1, p0.y - 2), ImVec2(X(selB) + 1, p0.y + h + 2), IM_COL32(255, 255, 255, 255), 2, 0, 2.0f);
    }
    int clicked = -1;
    ImGui::InvisibleButton("##fcbar", ImVec2(w, h + lab + 8));
    const double mv = lo + (ImGui::GetIO().MousePos.x - p0.x) / w * (hi - lo);
    // bordes arrastrables del tramo seleccionado
    int edge = 0;
    if (edit && hasSel) {
        const float mx = ImGui::GetIO().MousePos.x, grab = 5.0f * g.dpi;
        const bool startMovable = s.bands[sel].fromClip || sel > 0;
        const bool endMovable = s.bands[sel].fromClip || sel + 1 < FcGrayCount(s);
        if (ImGui::IsItemHovered()) {
            if (startMovable && selA > lo && std::fabs(mx - X(selA)) <= grab) edge = 1;
            else if (endMovable && selB < hi && std::fabs(mx - X(selB)) <= grab) edge = 2;
        }
        if (edge && ImGui::IsItemClicked()) g.fcDrag = edge;
        if (g.fcDrag && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) g.fcDrag = 0;
        if (g.fcDrag || edge) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (g.fcDrag && ImGui::IsItemActive()) {
            const double q = stops ? 0.1 : 1.0, gap = q;
            const double v = std::round(mv / q) * q;  // posición absoluta, en pasos de 1/10 de Stop o 1 IRE
            FcBand& b = edit->bands[sel];
            const int nG = FcGrayCount(*edit);
            if (b.fromClip) {
                if (g.fcDrag == 1) b.lo = (float)std::min(v - clipX, (double)std::max(b.hi, b.lo) - gap);
                else b.hi = (float)std::clamp(v - clipX, (double)b.lo + gap, 3.0);
            } else if (g.fcDrag == 1) {
                const double mn = sel - 1 > 0 ? edit->bands[sel - 1].lo + gap : -1e8;
                const double mx2 = sel + 1 < nG ? edit->bands[sel + 1].lo - gap : 1e8;
                b.lo = (float)std::clamp(v, mn, mx2);
            } else {  // el fin de un tramo del gris medio es el inicio del siguiente
                FcBand& nb = edit->bands[sel + 1];
                const double mn = sel > 0 ? b.lo + gap : -1e8;
                const double mx2 = sel + 2 < nG ? edit->bands[sel + 2].lo - gap : 1e8;
                nb.lo = (float)std::clamp(v, mn, mx2);
            }
            MarkDirty();
        }
    }
    if (ImGui::IsItemHovered() || g.fcDrag) {
        std::string tip = FcUnitText(s, stops ? std::round(mv * 10) / 10 : std::round(mv));
        if (stops && FcCurveIsLog(in.curve))
            tip += "  ·  señal " + Num(FcSignalAtStops(in.curve, in.ei, in.fullLevels, mv) * 100.0, 1) + " %";
        if (interactive && !g.fcDrag)
            tip += edge ? "\nArrastra para mover el borde (pasos de " + std::string(stops ? "1/10 de Stop" : "1 IRE") + ")"
                        : "\nClic para editar este tramo";
        ImGui::SetTooltip("%s", tip.c_str());
        if (interactive && !edge && !g.fcDrag && ImGui::IsItemClicked()) clicked = FcBandAt(s, mv, clipX);
    }
    return clicked;
}

static LayerConfig* FcEditLayer() {
    if (g.fcEditLayer < 0) return nullptr;
    LayoutConfig* L = CurrentLayout();
    if (!L) return nullptr;
    for (LayerConfig& l : L->layers)
        if (l.id == g.fcEditLayer && !l.fc.empty()) return &l;
    return nullptr;
}

// Escala que muestra el editor; si lo abrió una capa, también es la de esa capa.
static void FcEditSelect(const std::string& id) {
    g.fcEditScale = id;
    g.fcSel = -1;
    if (LayerConfig* l = FcEditLayer()) {
        if (l->fc != id) { l->fc = id; MarkDirty(); }
    }
}

static void FcOpenEditor(const std::string& scale, int inputSlot, int layerId) {
    g.fcEditOpen = true;
    g.fcEditInput = inputSlot;
    g.fcEditLayer = layerId;
    g.fcSel = -1;
    g.fcMsg.clear();
    FcEditSelect(scale);
}

static void FcFixLayerModes(int inputId) {
    const InputConfig in = FcRefInput(inputId);
    auto fix = [&](std::vector<LayerConfig>& ls) {
        for (LayerConfig& l : ls)
            if (l.input == inputId && !l.fc.empty()) l.fc = FcResolve(g.ui, l.fc, in);
    };
    for (auto& L : g.ui.layouts) { fix(L.layers); fix(L.saved); }
    for (auto& L : g.ui.templates) { fix(L.layers); fix(L.saved); }
}

// Registro de medidas: cada medida se añade a "Mediciones False Color.csv" en la carpeta de ajustes, con la
// cámara, el EI, el modo y la señal, para poder pasar los datos de cada ISO a la tabla de Rotato.
static void LogMeasure(const InputConfig& ic, int slot, const char* what, double v, const double* ch, int w, int h,
                       const CaptureStatus& st) {
    const std::string path = plat::ConfigPath("Mediciones False Color.csv");
    FILE* test = plat::OpenFile(path, "rb");
    const bool fresh = !test;
    if (test) fclose(test);
    FILE* f = plat::OpenFile(path, "ab");
    if (!f) return;
    if (fresh)
        fputs("fecha;entrada;curva;camara;EI;modo;rango;medida;senal_pct;codigo_10bit;R_pct;G_pct;B_pct;stops;"
              "publicado_stops;resolucion;fps;muestreo\r\n", f);
    char date[32] = "";
    const std::time_t t = std::time(nullptr);
    if (const std::tm* lt = std::localtime(&t)) std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", lt);
    const FcCamera& cam = FcCameraOf(ic);
    InputConfig pub = ic;  // valor publicado en ese EI (sin medidas)
    pub.measures.clear();
    const FcLimits P = FcInputLimits(pub);
    const bool clip = what[0] == 's';
    const double pubV = clip ? (P.clipFrom == 1 ? P.clipV : -1) : (P.floorFrom == 1 ? P.floorV : -1);
    const double code = ic.fullLevels ? v * 1023.0 : 64.0 + v * 876.0;
    auto n = [](double x, int d) {  // con coma decimal, como lo abre Excel en español
        if (x < -1e8) return std::string();
        std::string r = Num(x, d);
        std::replace(r.begin(), r.end(), '.', ',');
        return r;
    };
    fprintf(f, "%s;%s;%s;%s;%d;%s;%s;%s;%s;%s;%s;%s;%s;%s;%s;%dx%d;%s;%s\r\n", date, SlotName(slot).c_str(), FcCurveName(ic.curve),
            cam.name, ic.ei, FcModeActive(ic) ? cam.mode : "-", ic.fullLevels ? "Full" : "Legal", clip ? "saturacion" : "umbral",
            n(v * 100, 2).c_str(), n(code, 1).c_str(), n(ch ? ch[0] * 100 : -1e9, 2).c_str(), n(ch ? ch[1] * 100 : -1e9, 2).c_str(),
            n(ch ? ch[2] * 100 : -1e9, 2).c_str(), n(FcStopsAt(ic.curve, ic.ei, ic.fullLevels, v), 2).c_str(),
            n(pubV >= 0 ? FcStopsAt(ic.curve, ic.ei, ic.fullLevels, pubV) : -1e9, 2).c_str(), w, h, n(st.fps, 3).c_str(),
            st.sampling.c_str());
    fclose(f);
}

// Curva de una entrada, cámara, EI, modo y quemado/ruido (panel de entradas).
static void InputCurveSection(int s, InputConfig& ic, int c) {
    const int inputId = s;  // las entradas se guardan por su id
    Field("Curva de la señal");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##curva", FcCurveName(ic.curve))) {
        for (int k = 0; k < kCurveCount; ++k)
            if (ImGui::Selectable(FcCurveName(k), k == ic.curve) && k != ic.curve) {
                ic.curve = k;
                ic.camera = 0;
                ic.mode = false;
                ic.measures.clear();  // las medidas eran de otra curva
                g.fcMeasureMsg.erase(s);
                FcFixLayerModes(inputId);
                MarkDirty();
            }
        ImGui::EndCombo();
    }
    Tip("Curva que lleva la señal que entra por aquí; solo la usa el False Color. Con curva log se mide en Stops respecto "
        "al gris medio (o en IRE); con Rec 709, en IRE. Si la cámara saca Rec 709 por SDI aunque grabe en log, elige Rec 709.");
    const std::vector<FcCamera>& cams = FcCameras(ic.curve);
    if (cams.empty()) return;  // Rec 709: el 100 % es el blanco, no hay nada que elegir ni medir
    const int cam = std::clamp(ic.camera, 0, (int)cams.size() - 1);
    const FcCamera& camera = cams[cam];
    if (cams.size() > 1 || cams[0].name[0]) {
        Field("Cámara");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##camara", camera.name)) {
            for (int k = 0; k < (int)cams.size(); ++k)
                if (ImGui::Selectable(cams[k].name, k == cam) && k != cam) {
                    ic.camera = k;
                    ic.mode = false;
                    ic.measures.clear();
                    g.fcMeasureMsg.erase(s);
                    const std::vector<int>& e = cams[k].eis;
                    if (!e.empty() && std::find(e.begin(), e.end(), ic.ei) == e.end())
                        ic.ei = !cams[k].nativeOff.empty() ? cams[k].nativeOff[0] : e[0];
                    MarkDirty();
                }
            ImGui::EndCombo();
        }
        if (camera.note) Tip(camera.note);
    }
    // modo de la cámara (DR Expansion / Boost, Enhanced Sensitivity) y EI
    const bool modeRange = camera.mode && camera.modeMinEi;  // el modo tiene sus propios EI (ES, Dual Gain)
    if (camera.mode) {
        if (ImGui::Checkbox(camera.mode, &ic.mode)) {
            if (ic.mode && modeRange) ic.ei = std::clamp(ic.ei, camera.modeMinEi, camera.modeMaxEi);
            g.fcMeasureMsg.erase(s);
            MarkDirty();
        }
        Tip(camera.modeTag ? "Enhanced Sensitivity (EI 2560 a 6400) reduce el ruido dentro de la cámara. La curva y el quemado no "
                             "cambian; el ruido sí, así que sus medidas se guardan aparte de las del mismo EI sin ES."
            : modeRange ? "Márcalo si la cámara lo tiene activado. Solo deja los EI que admite el modo, y sus medidas se guardan "
                          "aparte de las del mismo EI sin él."
                        : "Márcalo si la cámara lo tiene activado: cambia las ISO nativas y dónde se quema. Sus medidas se "
                          "guardan aparte.");
    }
    const bool pickEi = !camera.eis.empty();  // GoPro: la ISO es solo ganancia, no se elige
    if (pickEi) {
        const bool esList = modeRange && ic.mode;
        Field("EI de la cámara");
        ImGui::SetNextItemWidth(-1);
        auto eiLabel = [&](int e) {
            return std::to_string(e) + (esList && camera.modeTag ? std::string(" ") + camera.modeTag : std::string()) +
                   (FcIsNativeEI(ic, e) ? "  (nativa)" : "");
        };
        if (ImGui::BeginCombo("##ei", eiLabel(ic.ei).c_str())) {
            for (int e : camera.eis) {
                if (esList && (e < camera.modeMinEi || e > camera.modeMaxEi)) continue;
                if (ImGui::Selectable(eiLabel(e).c_str(), e == ic.ei) && e != ic.ei) {
                    ic.ei = e;
                    g.fcMeasureMsg.erase(s);
                    MarkDirty();
                }
            }
            ImGui::EndCombo();
        }
        Tip("El mismo EI que tiene la cámara. Cada medida se guarda con su EI (y su modo).");
    }
    // quemado y ruido: una línea, el origen en la ayuda
    const FcLimits L = FcInputLimits(ic);
    auto stopsAt = [&](double v) { return StopText(std::round(FcStopsAt(ic.curve, ic.ei, ic.fullLevels, v) * 10) / 10.0); };
    auto source = [&](int from, int fromEi) {
        if (from == 1) return std::string("publicado por el fabricante");
        if (fromEi) return "medido a EI " + std::to_string(fromEi) + ", no a este EI";
        return std::string("medido");
    };
    const std::string clipT = L.clipFrom ? stopsAt(L.clipV) : "sin medir";
    const std::string floorT = L.floorV >= 0 ? stopsAt(L.floorV) : "sin medir";
    std::string range;
    if (L.clipFrom && L.floorV >= 0)  // rango dinámico de este EI: de la saturación al umbral
        range = "  ·  Rango " + Num(std::round((FcStopsAt(ic.curve, ic.ei, ic.fullLevels, L.clipV) -
                                                 FcStopsAt(ic.curve, ic.ei, ic.fullLevels, L.floorV)) * 10) / 10.0, 1) + " Stops";
    const bool warn = L.clipFrom == 0 || L.clipFromEi;
    Wrapped(warn ? kAmber : ImGui::GetStyle().Colors[ImGuiCol_TextDisabled], "Saturación %s  ·  Umbral %s%s", clipT.c_str(),
            floorT.c_str(), range.c_str());
    if (ImGui::IsItemHovered()) {
        std::string t = "Stops sobre y bajo el gris medio.\nSaturación (saturated signal, donde quema el sensor): " +
                        (L.clipFrom ? "señal " + Num(L.clipV * 100, 1) + " %, " + source(L.clipFrom, L.clipFromEi)
                                    : std::string("sin medir: el aviso de quemado no salta hasta que la midas")) +
                        "\nUmbral de sensibilidad (sensitivity threshold, donde el ruido tapa la imagen): " +
                        (L.floorV >= 0 ? "señal " + Num(L.floorV * 100, 1) + " %, " + source(L.floorFrom, L.floorFromEi)
                                       : std::string("sin medir")) +
                        (range.empty() ? std::string() : "\nRango dinámico de este EI: la suma de los dos. Cambia con el EI.");
        if (camera.note) t += std::string("\n\n") + camera.note;
        ImGui::SetTooltip("%s", t.c_str());
    }
    const bool live = c >= 0 && c < (int)g.conns.size() && g.conns[c].cap && g.conns[c].cap->GetStatus().signal;
    double ch[3] = {-1, -1, -1};
    int fw = 0, fh = 0;
    auto measure = [&](bool floor) {
        double r = -1;
        g.conns[c].cap->WithLatestFrame(~0ull, [&](const uint8_t* p, int w, int h, int rb, bool, int fmt) {
            fw = w;
            fh = h;
            r = floor ? FcMeasureFloor(p, w, h, rb, fmt, ic.fullLevels) : FcMeasureClip(p, w, h, rb, fmt, ic.fullLevels, ch);
        });
        if (r >= 0) LogMeasure(ic, s, floor ? "umbral" : "saturacion", r, floor ? nullptr : ch, fw, fh, g.conns[c].cap->GetStatus());
        return r;
    };
    const std::string forEi = pickEi ? " a EI " + std::to_string(ic.ei) + (L.modeOn ? " (" + std::string(camera.mode) + ")" : "") : "";
    ImGui::BeginDisabled(!live);
    if (ImGui::SmallButton("Medir saturación")) {
        const double r = measure(false);
        if (r < 0) g.fcMeasureMsg[s] = "No hay nada saturado en cuadro.";
        else {
            FcMeasure& m = FcCurrentMeasureRef(ic);
            m.clipV = (float)r;
            for (int k = 0; k < 3; ++k) m.clipCh[k] = (float)ch[k];
            g.fcMeasureMsg[s] = "Saturación" + forEi + ": " + stopsAt(r) + ".";
            MarkDirty();
        }
    }
    Tip(("Antes, pon aquí el EI" + std::string(camera.mode ? " y el modo" : "") +
         " de la cámara. Saturación: con algo muy quemado en cuadro (sin óptica y mucha luz, o una fuente directa), pulsa: Rotato toma el "
         "último fotograma y busca, en cada canal, el nivel donde se amontonan los píxeles. Se guarda" + forEi +
         " y se apunta en \"Mediciones False Color.csv\" en la carpeta de ajustes.").c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Medir umbral")) {
        const double r = measure(true);
        if (r < 0) g.fcMeasureMsg[s] = "No se pudo medir.";
        else {
            FcCurrentMeasureRef(ic).floorV = (float)r;
            g.fcMeasureMsg[s] = "Umbral" + forEi + ": " + stopsAt(r) + ".";
            MarkDirty();
        }
    }
    Tip(("Umbral de sensibilidad: con la tapa puesta, pulsa. Rotato toma el nivel por debajo del cual queda el 99,5 % del ruido. Se guarda" + forEi + ".")
            .c_str());
    ImGui::EndDisabled();
    const FcMeasure* cur = FcCurrentMeasure(ic);
    if (cur && (cur->clipV >= 0 || cur->floorV >= 0)) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Olvidar")) {
            ic.measures.erase(FcMeasureKey(ic.ei, FcModeActive(ic)));
            g.fcMeasureMsg.erase(s);
            MarkDirty();
        }
        Tip(("Borra las medidas" + forEi + ".").c_str());
    }
    auto mm = g.fcMeasureMsg.find(s);
    if (mm != g.fcMeasureMsg.end()) Hint(mm->second.c_str());
}

static std::string FcRuntimeNote(int inputId, const std::string& scale, bool afterLut) {
    std::lock_guard<std::mutex> lk(g.gpu);
    auto it = g.fcRt.find(FcKey(inputId, scale, afterLut));
    return it != g.fcRt.end() ? it->second.note : std::string();
}

// Lista de escalas para un desplegable: con una entrada log, las de Stops y debajo las de IRE; con Rec 709,
// solo las de IRE.
template <class F> static void FcScaleList(const std::string& cur, bool log, F pick) {
    for (int pass = log ? 0 : 1; pass < 2; ++pass) {
        if (log) ImGui::SeparatorText(pass == 0 ? "Stops" : "IRE");
        for (const FcScale& x : g.ui.fcScales)
            if (x.stops == (pass == 0) && ImGui::Selectable(x.name.c_str(), x.id == cur)) pick(x.id);
    }
}

// Combo de escalas de una capa: solo las del modo de su entrada (Stops con curva log, IRE con Rec 709).
// Mientras el editor está abierto para esta capa, la escala se elige allí.
static void FcScaleCombo(const char* id, LayerConfig& l, const InputConfig& in, float width) {
    const std::string cur = FcResolve(g.ui, l.fc, in);
    const FcScale* cs = FcFindScale(g.ui, cur);
    const bool log = FcCurveIsLog(in.curve);
    const bool ruled = g.fcEditOpen && FcEditLayer() == &l;
    ImGui::BeginDisabled(ruled);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo(id, cs ? cs->name.c_str() : "Elegir escala...")) {
        FcScaleList(cur, log, [&](const std::string& id) { l.fc = id; MarkDirty(); });
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (ruled) Tip("Mientras la ventana False Color está abierta, la escala de esta capa se elige allí.");
    else Tip(log ? "Con curva log se puede medir en Stops respecto al gris medio o en IRE (% de la señal log)."
                 : "La entrada es Rec 709: solo escalas IRE. Las de Stops necesitan la curva log de la cámara: elígela en la entrada.");
}

// Subcapas al día (las que se quedan sin su capa se van; las ancladas siguen a su capa). La selección se
// conserva por id.
// Las filas de la lista de capas, de arriba abajo: cada capa (y cada subcapa suelta) desde la de delante, con sus
// subcapas ancladas debajo.
static std::vector<int> ListOrder(const LayoutConfig& L) {
    std::vector<int> rows;
    const int n = (int)L.layers.size();
    for (int i = n - 1; i >= 0; --i) {
        const LayerConfig& l = L.layers[i];
        if (l.parent && l.anchored) continue;
        rows.push_back(i);
        if (!l.parent)
            for (int k = n - 1; k >= 0; --k)
                if (L.layers[k].parent == l.id && L.layers[k].anchored) rows.push_back(k);
    }
    return rows;
}

static void SyncLayout(LayoutConfig& L) {
    const int selId = g.selLayer >= 0 && g.selLayer < (int)L.layers.size() ? L.layers[g.selLayer].id : -1;
    if (!SyncSubLayers(L)) return;
    g.selLayer = selId >= 0 ? LayerIndexById(L.layers, selId) : -1;
    MarkDirty();
}

// Borra una capa (y su leyenda). Con el reparto automático, las que quedan se reparten el lienzo.
static void DeleteLayer(LayoutConfig& L, int idx) {
    if (idx < 0 || idx >= (int)L.layers.size()) return;
    L.layers.erase(L.layers.begin() + idx);
    g.selLayer = -1;
    SyncSubLayers(L);
    if (L.autoLayout) TileLayers(L);
    MarkDirty();
}

// Imagen (type < 0) o un scope de su entrada. La leyenda, si la tenía, se va con la imagen.
static void SetLayerType(LayoutConfig& L, int idx, int type) {
    if (idx < 0 || idx >= (int)L.layers.size() || L.layers[idx].parent) return;
    LayerConfig& l = L.layers[idx];
    if (type < 0) {
        l.kind = 0;
    } else {
        if (l.kind != 2 || l.scope.type != type) {
            auto d = g.ui.scopeDefaults.find(type);
            l.scope = d != g.ui.scopeDefaults.end() ? d->second : ScopeConfig();
            l.scope.type = type;
        }
        l.kind = 2;
        l.fc.clear();
    }
    SyncLayout(L);
    MarkDirty();
}

// Capa nueva (imagen si type < 0, o un scope) con la entrada 'input', siempre al final de la lista (así el mosaico no
// cambia de orden al volver a repartir). Con el reparto automático (o en un layout sin capas), todas se reparten el
// lienzo; si no, va centrada en cx, cy (detrás de las demás: queda seleccionada, con su marco encima de todo).
static int NewLayer(LayoutConfig& L, int input, int type, float cx, float cy) {
    int tops = 0, turned = 0;
    for (const LayerConfig& x : L.layers)
        if (!x.parent) { ++tops; turned += x.rotation == 90 || x.rotation == 270; }
    if (tops == 0) L.autoLayout = true;
    LayerConfig l;
    l.input = input;
    if (type >= 0) {
        l.kind = 2;
        auto d = g.ui.scopeDefaults.find(type);
        if (d != g.ui.scopeDefaults.end()) l.scope = d->second;
        l.scope.type = type;
    }
    for (const LayerConfig& x : L.layers)  // monitor vertical: girada como las demás
        if (!x.parent && tops > 0 && turned == tops) { l.rotation = x.rotation; break; }
    l.cell[2] = l.cell[3] = 0.5f;
    l.cell[0] = cx - 0.25f;
    l.cell[1] = cy - 0.25f;
    ClampCell(l.cell);
    l.id = NextLayerId(L);
    L.layers.insert(L.layers.begin(), l);  // el vector va del fondo al frente: el principio es el final de la lista
    if (L.autoLayout) TileLayers(L);
    g.selLayer = LayerIndexById(L.layers, l.id);
    MarkDirty();
    return g.selLayer;
}

// Vista de la capa: imagen normal o False Color, con su escala.
static void FalseColorSection(LayerConfig& l) {
    const InputConfig in = FcMeasuredInput(FcRefInput(l.input), FcAfterLut(l));
    bool on = !l.fc.empty();
    if (ImGui::Checkbox("False Color", &on)) {
        if (on) l.fc = FcDefaultFor(in);
        else l.fc.clear();
        MarkDirty();
    }
    Tip("Colorea la imagen según su exposición: en Stops respecto al gris medio, en IRE o en 10 bits con una curva log; "
        "solo en IRE o 10 bits con Rec 709. La curva se elige en la entrada. Se calcula píxel a píxel, sin LUT intermedio.");
    if (l.fc.empty()) return;
    ImGui::SameLine();
    ImGui::BeginDisabled(l.lut.empty());
    bool after = l.fcAfterLut && !l.lut.empty();
    const bool afterChanged = ImGui::Checkbox("Medir después del LUT", &after);
    ImGui::EndDisabled();
    if (afterChanged) {
        l.fcAfterLut = after;
        MarkDirty();
        return;
    }
    Tip(l.lut.empty() ? "La capa no tiene LUT: el False Color mide la señal de la cámara."
                      : "Desmarcado: mide la señal de la cámara (Stops, IRE o 10 bits según su curva). Marcado: mide la imagen "
                        "ya con el LUT de la capa, como la vería un monitor Rec 709 (solo IRE o 10 bits).");
    // La escala guardada no se cambia: después del LUT se usa una IRE solo mientras esté marcado, y al desmarcarlo
    // vuelve la que había (p. ej. Stops).
    const std::string shown = FcResolve(g.ui, l.fc, in);
    Field("Escala");
    const float bw = ImGui::CalcTextSize("Editar").x + ImGui::GetStyle().FramePadding.x * 2;
    FcScaleCombo("##fcscale", l, in, ImGui::GetContentRegionAvail().x - bw - ImGui::GetStyle().ItemSpacing.x);
    ImGui::SameLine();
    if (ImGui::Button("Editar")) FcOpenEditor(l.fc, l.input, l.id);
    Tip("Abre la ventana False Color: colores por tramo, unir y dividir, aviso de quemado, importar .tfc4 de OmniScope y "
        "exportar .tfc4 o .cube. La escala que elijas allí pasa a esta capa.");
    {   // leyenda: una capa más (se mueve y escala como las demás) que sigue a esta
        LayoutConfig* Lc = CurrentLayout();
        int leg = -1;
        if (Lc)
            for (int k = 0; k < (int)Lc->layers.size(); ++k)
                if (Lc->layers[k].kind == 1 && Lc->layers[k].parent == l.id) leg = k;
        bool on = leg >= 0;
        if (Lc && ImGui::Checkbox("Leyenda", &on)) {
            if (on) {
                LayerConfig lg;
                lg.kind = 1;
                lg.parent = l.id;
                lg.input = l.input;
                lg.fc = l.fc;
                lg.rel[0] = 0; lg.rel[1] = 0.92f; lg.rel[2] = 1; lg.rel[3] = 0.08f;  // una franja abajo de la capa
                lg.id = NextLayerId(*Lc);
                Lc->layers.push_back(lg);  // 'l' ya no vale a partir de aquí
                SyncSubLayers(*Lc);
            } else {
                Lc->layers.erase(Lc->layers.begin() + leg);
                if (g.selLayer > leg) --g.selLayer;
            }
            MarkDirty();
            return;
        }
        Tip("Añade la barra del False Color (colores y Stops o IRE) como subcapa, delante de esta capa: va anclada a "
            "ella (se mueve y escala con la capa) y sigue su entrada y su escala. Se puede mover y redimensionar por "
            "separado. Se quita al desmarcarlo o al quitar el False Color.");
    }
    if (const FcScale* cur = FcFindScale(g.ui, shown)) {
        ImGui::Dummy(ImVec2(0, 2));
        ImGui::PushID("leyenda");
        FcBar(*cur, in, ImGui::GetFrameHeight() * 0.6f, -1, false);
        ImGui::PopID();
        std::string note = FcRuntimeNote(l.input, shown, FcAfterLut(l));
        if (!note.empty()) Wrapped(kAmber, "%s", note.c_str());
    }
    if (!l.lut.empty() && !FcAfterLut(l)) Hint("El False Color mide la señal de la cámara, sin el LUT de la capa.");
}

// ---- editor de escalas (ventana aparte)
static std::string FcNewId() {
    for (int n = 1;; ++n) {
        std::string id = "f" + std::to_string(n);
        if (!FcFindScale(g.ui, id)) return id;
    }
}

static std::string ReadTextFile(const std::string& path, std::string& err) {
    FILE* f = plat::OpenFile(path, "rb");
    if (!f) { err = "no se puede abrir el archivo"; return ""; }
    std::string t;
    char buf[65536];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0 && t.size() < 8u * 1024 * 1024) t.append(buf, r);
    fclose(f);
    return t;
}

static bool WriteTextFile(const std::string& path, const std::string& text) {
    FILE* f = plat::OpenFile(path, "wb");
    if (!f) return false;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    return fclose(f) == 0 && ok;
}

static std::string FileStemOf(const std::string& path) {
    size_t a = path.find_last_of("/\\");
    std::string n = a == std::string::npos ? path : path.substr(a + 1);
    size_t d = n.find_last_of('.');
    return d == std::string::npos ? n : n.substr(0, d);
}

static void FcDeleteScale(const std::string& id) {
    auto& v = g.ui.fcScales;
    v.erase(std::remove_if(v.begin(), v.end(), [&](const FcScale& s) { return s.id == id && !s.builtin; }), v.end());
    auto fix = [&](std::vector<LayerConfig>& ls) {
        for (auto& l : ls)
            if (l.fc == id) l.fc = FcDefaultFor(FcRefInput(l.input));
    };
    for (auto& L : g.ui.layouts) { fix(L.layers); fix(L.saved); }
    for (auto& L : g.ui.templates) { fix(L.layers); fix(L.saved); }
    MarkDirty();
}

static void FalseColorEditor() {
    if (!g.fcEditOpen) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * 0.9f, 720 * g.dpi * kUiScale), 0), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x / 2, vp->WorkPos.y + vp->WorkSize.y * 0.06f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0));
    // en pantallas bajas no se sale: se desplaza por dentro
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, vp->WorkSize.y * 0.9f));
    if (!ImGui::Begin("False Color###fceditor", &g.fcEditOpen, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                                   ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    // La capa que abrió el editor manda: su entrada es la de referencia y su escala es la que se edita.
    LayerConfig* link = FcEditLayer();
    if (link) g.fcEditInput = link->input;
    if (!g.ui.inputs.count(g.fcEditInput) && !g.ui.inputs.empty()) g.fcEditInput = g.ui.inputs.begin()->first;
    const InputConfig in = FcRefInput(g.fcEditInput);
    const bool refLog = FcCurveIsLog(in.curve);
    if (link && link->fc != g.fcEditScale) { g.fcEditScale = link->fc; g.fcSel = -1; }
    if (FcResolve(g.ui, g.fcEditScale, in) != g.fcEditScale) FcEditSelect(FcResolve(g.ui, g.fcEditScale, in));  // Stops con Rec 709
    FcScale* s = FcEditable(g.fcEditScale);
    if (!s) { ImGui::End(); return; }
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2;

    // ---- escala y entrada de referencia
    ImGui::BeginGroup();
    Field("Escala");
    ImGui::SetNextItemWidth(half);
    if (ImGui::BeginCombo("##escala", s->name.c_str())) {
        FcScaleList(s->id, refLog, [](const std::string& id) { FcEditSelect(id); });
        ImGui::EndCombo();
    }
    Tip(link ? "La escala que elijas aquí es la de la capa que abrió esta ventana."
             : "Con una entrada log, escalas en Stops o en IRE; con Rec 709, solo en IRE.");
    ImGui::EndGroup();
    ImGui::SameLine();
    ImGui::BeginGroup();
    Field(link ? "Entrada de la capa" : "Ver con la entrada");
    ImGui::SetNextItemWidth(half);
    std::string inLab = g.ui.inputs.empty() ? "Sin entradas" : SlotName(g.fcEditInput) + "  ·  " + FcCurveName(in.curve);
    ImGui::BeginDisabled(link != nullptr);
    if (ImGui::BeginCombo("##refin", inLab.c_str())) {
        for (auto& [id, ic] : g.ui.inputs)
            if (ImGui::Selectable((SlotName(id) + "  ·  " + FcCurveName(ic.curve)).c_str(), id == g.fcEditInput)) g.fcEditInput = id;
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    Tip("Entrada con la que se dibuja la escala: su curva, EI y quemado. Los porcentajes de señal, el aviso de quemado y "
        "lo que se exporta dependen de ella. Una escala de Stops vale para cualquier cámara con curva log. Abierta desde "
        "una capa, es la entrada de esa capa.");
    ImGui::EndGroup();

    s = FcEditable(g.fcEditScale);
    if (!s) { ImGui::End(); return; }
    // nombre, nueva, borrar, restablecer
    Field("Nombre");
    {
        char buf[96];
        snprintf(buf, sizeof(buf), "%s", s->name.c_str());
        ImGui::SetNextItemWidth(half);
        if (ImGui::InputText("##fcname", buf, sizeof(buf))) {
            s->name = buf;
            SanitizeName(s->name);
            MarkDirty();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Duplicar")) {
        FcScale c = *s;
        c.id = FcNewId();
        c.name = s->name + " (copia)";
        c.builtin = false;
        g.ui.fcScales.push_back(c);
        FcEditSelect(c.id);
        MarkDirty();
        s = FcEditable(g.fcEditScale);
    }
    Tip("Crea una escala nueva a partir de esta.");
    ImGui::SameLine();
    if (s->builtin) {
        if (ImGui::Button("De fábrica")) {
            for (const FcScale& b : FcBuiltinScales())
                if (b.id == s->id) *s = b;
            g.fcSel = -1;
            MarkDirty();
        }
        Tip("Vuelve a los colores y tramos de serie de esta escala.");
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.55f, .17f, .17f, 1));
        if (ImGui::Button("Borrar")) {
            const std::string id = s->id;
            ImGui::PopStyleColor();
            FcDeleteScale(id);
            FcEditSelect(FcDefaultFor(in));
            ImGui::End();
            return;
        }
        ImGui::PopStyleColor();
        Tip("Borra esta escala. Las capas que la usaban pasan a la escala por defecto.");
    }

    // ---- por defecto y copiar las altas luces
    {
        const bool isDef = s->id == (s->stops ? g.ui.fcDefaultStops : g.ui.fcDefaultIre);
        ImGui::BeginDisabled(isDef);
        if (ImGui::Button(isDef ? "Es la escala por defecto" : "Usar por defecto")) {
            (s->stops ? g.ui.fcDefaultStops : g.ui.fcDefaultIre) = s->id;
            MarkDirty();
        }
        ImGui::EndDisabled();
        Tip(s->stops ? "La que sale al activar el False Color en una capa cuya entrada tiene curva log."
                     : "La que sale al activar el False Color en una capa cuya entrada es Rec 709.");
        ImGui::SameLine();
        int nAnch = 0;
        for (const FcBand& b : s->bands) nAnch += b.fromClip;
        ImGui::BeginDisabled(nAnch == 0);
        if (ImGui::Button("Copiar altas luces a...")) ImGui::OpenPopup("##copiaraltas");
        ImGui::EndDisabled();
        Tip("Copia los tramos anclados al quemado de esta escala (las altas luces) a otras escalas que elijas. En esas "
            "escalas sustituyen a sus propios tramos anclados; el resto de sus tramos no cambia.");
        if (ImGui::BeginPopup("##copiaraltas")) {
            static std::set<std::string> pick;
            ImGui::TextDisabled("Copiar %d tramos anclados al quemado a:", nAnch);
            for (const FcScale& o : g.ui.fcScales) {
                if (o.id == s->id || o.stops != s->stops) continue;
                bool on = pick.count(o.id) > 0;
                if (ImGui::Checkbox(o.name.c_str(), &on)) { if (on) pick.insert(o.id); else pick.erase(o.id); }
            }
            ImGui::BeginDisabled(pick.empty());
            if (ImGui::Button("Copiar")) {
                std::vector<FcBand> hi;
                for (const FcBand& b : s->bands)
                    if (b.fromClip) hi.push_back(b);
                for (FcScale& o : g.ui.fcScales) {
                    if (!pick.count(o.id)) continue;
                    o.bands.erase(std::remove_if(o.bands.begin(), o.bands.end(), [](const FcBand& b) { return b.fromClip; }),
                                  o.bands.end());
                    o.bands.insert(o.bands.end(), hi.begin(), hi.end());
                    if ((int)o.bands.size() > kFcMaxBands) o.bands.resize(kFcMaxBands);
                    FcSortBands(o);
                }
                g.fcMsg = "Altas luces copiadas a " + std::to_string(pick.size()) + (pick.size() == 1 ? " escala." : " escalas.");
                g.fcMsgErr = false;
                pick.clear();
                MarkDirty();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::EndPopup();
        }
        s = FcEditable(g.fcEditScale);
        if (!s) { ImGui::End(); return; }
    }

    // ---- la barra
    ImGui::Dummy(ImVec2(0, 6 * g.dpi));
    const int clicked = FcBar(*s, in, ImGui::GetFrameHeight() * 1.4f, g.fcSel, true, s);
    if (clicked >= 0) g.fcSel = clicked;

    // ---- tramo seleccionado
    if (g.fcSel >= (int)s->bands.size()) g.fcSel = -1;
    if (g.fcSel < 0) {
        Hint("Haz clic en un tramo de la barra para cambiar su color, unirlo con el de al lado o dividirlo. Con un tramo "
             "elegido, arrastra sus bordes blancos para moverlos.");
    } else {
        const int i = g.fcSel;
        FcBand& b = s->bands[i];
        const int nG = FcGrayCount(*s);
        const double clipX = FcClipX(*s, in);
        const double A = FcBandStart(*s, i, clipX), B = FcBandEnd(*s, i, clipX);
        const std::string uName = s->stops ? " Stops" : " IRE";
        auto rel = [&](double d) {  // distancia al quemado en texto
            if (std::fabs(d) < 1e-3) return std::string("en el quemado");
            const std::string t = s->stops ? StopText(std::fabs(d)).substr(1) : Num(std::fabs(d), 0);
            return t + uName + (d < 0 ? " antes del quemado" : " después del quemado");
        };
        std::string range = A < -1e8 ? "por debajo de " + FcUnitText(*s, B)
                            : B > 1e8 ? "desde " + FcUnitText(*s, A) + " hacia arriba"
                                      : "de " + FcUnitText(*s, A) + " a " + FcUnitText(*s, B);
        if (b.fromClip) range += "  ·  de " + rel(b.lo) + " a " + rel(std::max(b.hi, b.lo));
        if (s->stops && A > -1e8)
            range += "  (señal desde " + Num(FcSignalAtStops(in.curve, in.ei, in.fullLevels, A) * 100.0, 1) + " %)";
        Field(b.fromClip ? "Tramo anclado al quemado" : "Tramo");
        ImGui::TextUnformatted(range.c_str());
        ImGui::BeginDisabled(b.gray);
        if (ImGui::ColorEdit3("##fccol", b.rgb, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) MarkDirty();
        ImGui::EndDisabled();
        Tip("Color del tramo.");
        ImGui::SameLine();
        if (ImGui::Checkbox("En gris", &b.gray)) MarkDirty();
        Tip("El tramo muestra la imagen en blanco y negro en vez de un color: para que solo destaque lo importante.");
        ImGui::SameLine();
        if (ImGui::Checkbox("Degradado al siguiente", &b.blend)) MarkDirty();
        Tip("El color pasa poco a poco al del tramo que viene detrás en vez de cambiar de golpe en el borde.");
        ImGui::SameLine();
        bool anchored = b.fromClip;
        ImGui::BeginDisabled(!b.fromClip && (A < -1e8 || A >= clipX));
        if (ImGui::Checkbox("Anclado al quemado", &anchored)) {
            FcBand moved = b;
            moved.fromClip = anchored;
            if (anchored) {
                // conserva su sitio y su anchura con esta entrada: de quemado + lo a quemado + hi
                const double end = std::min(B, clipX + 3.0);
                moved.lo = (float)(A - clipX);
                moved.hi = (float)std::max(end - clipX, (double)moved.lo + (s->stops ? 0.1 : 1.0));
                s->bands.erase(s->bands.begin() + i);
            } else {
                // vuelve al gris medio en el mismo sitio; lo que había debajo sigue después de su fin
                int cover = -1;  // tramo del gris medio que hay en B
                for (int k = 0; k < nG; ++k)
                    if (k == 0 || s->bands[k].lo <= B) cover = k;
                FcBand after = cover >= 0 ? s->bands[cover] : FcBand();
                const bool needAfter = cover >= 0 && (cover == 0 || s->bands[cover].lo < A);
                moved.lo = (float)A;
                moved.hi = 0;
                s->bands.erase(s->bands.begin() + i);
                if (needAfter && B < 1e8) {
                    after.lo = (float)B;
                    s->bands.push_back(after);
                }
            }
            s->bands.push_back(moved);
            FcSortBands(*s);
            g.fcSel = FcFindBand(*s, moved);
            MarkDirty();
            ImGui::EndDisabled();
            ImGui::End();
            return;
        }
        ImGui::EndDisabled();
        Tip("El tramo se coloca respecto al quemado de cada cámara en vez de respecto al gris medio, con la misma "
            "anchura. Al marcarlo no se mueve con esta entrada; con otra cámara con más o menos margen sobre el gris, se "
            "desplaza con su quemado. Para las altas luces: un amarillo a 1 Stop del quemado cae siempre 1 Stop por "
            "debajo del quemado de cada cámara. Donde pisa a los tramos del gris medio, manda.");
        if (b.blend) {
            Field("Ancho del degradado");
            float pct = b.blendW * 100.0f;
            if (SliderRow("##blendw", &pct, 5, 100, "%.0f %%", half)) { b.blendW = pct / 100.0f; MarkDirty(); }
            Tip("Qué parte del tramo, contando desde su final, ocupa el paso al color siguiente. 100 % = todo el tramo "
                "(en el primer tramo, como mucho 1 Stop o 10 IRE).");
        }

        // mover los bordes con botones (el arrastre en la barra va en pasos de 1/10)
        const float u = s->stops ? 1.0f / 3.0f : 1.0f;
        const double gap = s->stops ? 0.1 : 1.0;
        auto moveStart = [&](double d) {
            if (b.fromClip) b.lo = (float)std::min((double)b.lo + d, (double)std::max(b.hi, b.lo) - gap);
            else {
                const double mn = i - 1 > 0 ? s->bands[i - 1].lo + gap : -1e8, mx = i + 1 < nG ? s->bands[i + 1].lo - gap : 1e8;
                b.lo = (float)std::clamp((double)b.lo + d, mn, mx);
            }
            MarkDirty();
        };
        auto moveEnd = [&](double d) {
            if (b.fromClip) b.hi = (float)std::clamp((double)b.hi + d, (double)b.lo + gap, 3.0);
            else {
                FcBand& nb = s->bands[i + 1];
                const double mn = i > 0 ? b.lo + gap : -1e8, mx = i + 2 < nG ? s->bands[i + 2].lo - gap : 1e8;
                nb.lo = (float)std::clamp((double)nb.lo + d, mn, mx);
            }
            MarkDirty();
        };
        const bool canStart = b.fromClip || i > 0, canEnd = b.fromClip || i + 1 < nG;
        const std::string stepTxt = s->stops ? "1/3 de Stop" : "1 IRE";
        ImGui::BeginDisabled(!canStart);
        if (ImGui::SmallButton("< Inicio")) moveStart(-u);
        Tip(("Adelanta el inicio del tramo " + stepTxt + ". Para afinar, arrastra el borde en la barra.").c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Inicio >")) moveStart(u);
        Tip(("Retrasa el inicio del tramo " + stepTxt + ".").c_str());
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!canEnd);
        if (ImGui::SmallButton("< Fin")) moveEnd(-u);
        Tip(("Adelanta el final del tramo " + stepTxt + (b.fromClip ? "." : " (el siguiente empieza antes).")).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Fin >")) moveEnd(u);
        Tip(("Retrasa el final del tramo " + stepTxt + (b.fromClip ? "." : " (el siguiente empieza después).")).c_str());
        ImGui::EndDisabled();
        ImGui::SameLine();
        auto split = [&](int n) {
            const double step = s->stops ? 1.0 : 10.0;
            const double a = A < -1e8 ? (B < 1e8 ? B : 0) - step : A;
            const double e = B > 1e8 ? a + step : B;
            if (e <= a || (int)s->bands.size() + n - 1 > kFcMaxBands) return;
            std::vector<FcBand> parts;
            for (int k = 0; k < n; ++k) {
                FcBand x = b;
                const double pa = a + (e - a) * k / n, pb = a + (e - a) * (k + 1) / n;
                if (b.fromClip) { x.lo = (float)(pa - clipX); x.hi = (float)(pb - clipX); }
                else x.lo = k == 0 ? b.lo : (float)pa;
                parts.push_back(x);
            }
            s->bands.erase(s->bands.begin() + i);
            s->bands.insert(s->bands.end(), parts.begin(), parts.end());
            FcSortBands(*s);
            g.fcSel = FcFindBand(*s, parts[0]);
            MarkDirty();
        };
        if (ImGui::SmallButton("Dividir en 2")) split(2);
        Tip(s->stops ? "Parte el tramo en dos mitades (medio Stop si el tramo es de uno). Luego da a cada una su color."
                     : "Parte el tramo en dos mitades.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Dividir en 3")) split(3);
        Tip(s->stops ? "Parte el tramo en tres (tercios de Stop si el tramo es de uno)." : "Parte el tramo en tres.");
        // unir: con el vecino del mismo tipo (del gris medio con el del gris medio, anclado con anclado)
        const int prev = b.fromClip ? (i - 1 >= nG ? i - 1 : -1) : i - 1;
        const int next = b.fromClip ? (i + 1 < (int)s->bands.size() ? i + 1 : -1) : (i + 1 < nG ? i + 1 : -1);
        auto join = [&](int keep, int drop) {
            FcBand k = s->bands[keep];
            const FcBand d = s->bands[drop];
            if (k.fromClip) { k.lo = std::min(k.lo, d.lo); k.hi = std::max(std::max(k.hi, k.lo), std::max(d.hi, d.lo)); }
            else k.lo = std::min(k.lo, d.lo);
            s->bands[keep] = k;
            s->bands.erase(s->bands.begin() + drop);
            FcSortBands(*s);
            g.fcSel = FcFindBand(*s, k);
            MarkDirty();
        };
        ImGui::BeginDisabled(prev < 0);
        if (ImGui::SmallButton("Unir con el anterior")) join(prev, i);
        Tip(b.fromClip ? "Junta este tramo anclado con el anclado anterior, con el color del anterior."
                       : "El tramo anterior se alarga hasta cubrir este.");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(next < 0);
        if (ImGui::SmallButton("Unir con el siguiente")) join(i, next);
        Tip(b.fromClip ? "Junta este tramo anclado con el anclado siguiente, con el color de este."
                       : "Este tramo se alarga hasta cubrir el siguiente: por ejemplo, para juntar varios Stops de las altas "
                         "luces en un solo color.");
        ImGui::EndDisabled();
    }
    {   // al reordenar (un anclado arrastrado más allá de otro) la selección sigue al mismo tramo
        const bool had = g.fcSel >= 0 && g.fcSel < (int)s->bands.size();
        const FcBand keep = had ? s->bands[g.fcSel] : FcBand();
        FcNormalize(*s);
        if (had) g.fcSel = FcFindBand(*s, keep);
    }

    // ---- quemado y ruido
    ImGui::Dummy(ImVec2(0, 4 * g.dpi));
    ImGui::Separator();
    auto marginCombo = [&](const char* id, float& m, bool below) {
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("1 Stop por encima  ").x + ImGui::GetFrameHeight());
        if (s->stops) {
            const float opts[] = {0, 1.0f / 3, 2.0f / 3, 1};
            const char* labs[] = {below ? "Justo en el quemado" : "Justo en el ruido", below ? "1/3 antes" : "1/3 por encima",
                                  below ? "2/3 antes" : "2/3 por encima", below ? "1 Stop antes" : "1 Stop por encima"};
            int k = 0;
            for (int q = 0; q < 4; ++q)
                if (std::fabs(m - opts[q]) < 0.01f) k = q;
            if (ImGui::Combo(id, &k, labs, 4)) { m = opts[k]; MarkDirty(); }
        } else {
            if (SliderRow(id, &m, 0, 10, "%.0f IRE")) MarkDirty();
            Tip(below ? "Puntos IRE antes del quemado." : "Puntos IRE por encima del ruido.");
        }
    };
    const FcLimits refL = FcInputLimits(in);
    ImGui::BeginGroup();
    if (ImGui::Checkbox("Aviso de quemado", &s->clipOn)) MarkDirty();
    Tip(s->stops ? "Un tramo pegado al quemado del sensor de cada entrada (publicado por el fabricante o medido en la "
                   "entrada), y cualquier píxel con un canal R, G o B quemado, en este color aunque su luminancia sea más baja."
                 : "En Rec 709 el quemado es el 100 %: desde ahí (menos el margen) en este color, y también cualquier píxel "
                   "con un canal R, G o B en el 100 % o más.");
    if (ImGui::ColorEdit3("##clipcol", s->clipRgb, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) MarkDirty();
    ImGui::SameLine();
    ImGui::BeginDisabled(!s->clipOn);
    marginCombo("##clipm", s->clipMargin, true);
    Tip("Cuánto antes del quemado empieza el aviso por luminancia. El aviso de canal quemado va siempre justo en el quemado.");
    ImGui::EndDisabled();
    ImGui::EndGroup();
    if (refLog) {  // en Rec 709 no hay ruido de fondo que medir: los negros se marcan con los primeros tramos
        ImGui::SameLine(0, 24 * g.dpi);
        ImGui::BeginGroup();
        if (ImGui::Checkbox("Sin información", &s->floorOn)) MarkDirty();
        Tip("Un tramo pegado al ruido de fondo de la entrada: por debajo no hay detalle útil. Solo aparece si el ruido está "
            "publicado (ALEXA 35 hasta EI 3200) o medido en la entrada con la tapa puesta.");
        if (ImGui::ColorEdit3("##floorcol", s->floorRgb, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) MarkDirty();
        ImGui::SameLine();
        ImGui::BeginDisabled(!s->floorOn);
        marginCombo("##floorm", s->floorMargin, false);
        ImGui::EndDisabled();
        ImGui::EndGroup();
        if (s->floorOn && refL.floorV < 0)
            Wrapped(kAmber, "La entrada %s no tiene ruido de fondo publicado ni medido para EI %d: este tramo no se ve hasta que lo "
                            "midas (Entradas → Medir ruido, con la tapa puesta).",
                    SlotName(g.fcEditInput).c_str(), in.ei);
    }

    // ---- importar y exportar
    ImGui::Dummy(ImVec2(0, 4 * g.dpi));
    ImGui::Separator();
    Field("Archivos");
    if (ImGui::Button("Importar .tfc4...")) {
        std::string p = plat::ChooseFile("Importar False Color de OmniScope", "False Color OmniScope", "tfc4");
        if (!p.empty()) {
            std::string err, text = ReadTextFile(p, err);
            FcScale ns;
            if (err.empty() && FcParseTfc4(text, FileStemOf(p), in.curve, in.ei, ns, err)) {
                ns.id = FcNewId();
                g.ui.fcScales.push_back(ns);
                FcEditSelect(ns.id);
                g.fcMsg = refLog ? "Importada con la curva " + std::string(FcCurveName(in.curve)) +
                                       ": sus posiciones (% IRE) se han pasado a Stops."
                                 : "Importada en IRE (la entrada de referencia es Rec 709).";
                g.fcMsgErr = false;
                MarkDirty();
            } else {
                g.fcMsg = "No se pudo importar: " + err;
                g.fcMsgErr = true;
            }
        }
    }
    Tip("Escala de False Color de Nobe OmniScope. Sus posiciones están en % IRE de una curva concreta: elige antes en "
        "\"Ver con la entrada\" una entrada con esa curva (por ejemplo, LogC4 para una escala hecha para ALEXA 35).");
    s = FcEditable(g.fcEditScale);
    if (!s) { ImGui::End(); return; }
    ImGui::SameLine();
    ImGui::BeginDisabled(s->stops && !refLog);
    if (ImGui::Button("Exportar .tfc4...")) {
        std::string p = plat::ChooseSaveFile("Exportar False Color para OmniScope", "False Color OmniScope", "tfc4",
                                             s->name + " " + FcCurveKey(in.curve));
        if (!p.empty()) {
            std::string text, err;
            const bool ok = FcTfc4Text(*s, in, text, err) && WriteTextFile(p, text);
            g.fcMsg = ok ? "Exportada para " + std::string(FcCurveName(in.curve)) + ": " + FileStemOf(p) + ".tfc4"
                         : "No se pudo exportar: " + (err.empty() ? std::string("no se puede escribir el archivo") : err);
            g.fcMsgErr = !ok;
        }
    }
    Tip("Para OmniScope, con la curva y el quemado de la entrada de referencia (sus posiciones van en % IRE).");
    ImGui::SameLine();
    static int cubeSize = 65;
    if (ImGui::Button("Exportar .cube...")) {
        std::string p = plat::ChooseSaveFile("Exportar False Color como LUT", "LUT 3D", "cube",
                                             s->name + " " + FcCurveKey(in.curve) + " " + std::to_string(cubeSize));
        if (!p.empty()) {
            std::string text, err;
            const bool ok = FcCubeText(*s, in, FcFindScale(g.ui, "ire"), cubeSize, text, err) && WriteTextFile(p, text);
            g.fcMsg = ok ? "Exportado " + FileStemOf(p) + ".cube (" + std::to_string(cubeSize) + " puntos)."
                         : "No se pudo exportar: " + (err.empty() ? std::string("no se puede escribir el archivo") : err);
            g.fcMsgErr = !ok;
        }
    }
    Tip("LUT 3D para monitores u otros programas, con la curva y el quemado de la entrada de referencia. Un LUT tiene "
        "menos precisión que el cálculo de Rotato: en las sombras de las curvas log una celda puede abarcar más de un "
        "Stop y los bordes se suavizan.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("65 puntos ").x + ImGui::GetFrameHeight());
    int ci = cubeSize == 33 ? 0 : 1;
    const char* cs[] = {"33 puntos", "65 puntos"};
    if (ImGui::Combo("##cubesize", &ci, cs, 2)) cubeSize = ci == 0 ? 33 : 65;
    Tip("Usa 65 si el monitor o el programa lo admite: la mitad de error en los bordes.");
    ImGui::EndDisabled();
    if (!g.fcMsg.empty()) Wrapped(g.fcMsgErr ? kRed : kGreen, "%s", g.fcMsg.c_str());
    ImGui::End();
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
        if (ImGui::IsWindowAppearing()) gLutTree = ScanLutTree(UserLutFolder());  // la carpeta, leída al abrir la lista
        // recientes: las 4 últimas elegidas (la más reciente arriba)
        std::vector<const LutEntry*> recent;
        for (auto it = g.ui.luts.rbegin(); it != g.ui.luts.rend() && recent.size() < 4; ++it) recent.push_back(&*it);
        if (!recent.empty()) ImGui::Separator();
        std::string toRemove;
        for (const LutEntry* ep : recent) {
            const LutEntry& e = *ep;
            ImGui::PushID(e.id.c_str());
            const float xw = ImGui::GetFrameHeight();
            if (ImGui::Selectable(LutLabel(e.id).c_str(), l.lut == e.id, 0, ImVec2(ImGui::GetContentRegionAvail().x - xw - 4, 0))) {
                l.lut = AddLut(e.path);  // pasa a ser la más reciente
                MarkDirty();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", e.path.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) toRemove = e.id;
            ImGui::PopID();
        }
        if (!toRemove.empty()) RemoveLut(toRemove);
        ImGui::Separator();
        // carpetas como submenús con su nombre, y los .cube sueltos de la carpeta de LUTs debajo
        std::function<void(const LutDir&)> tree = [&](const LutDir& d) {
            for (const auto& [name, sub] : d.dirs)
                if (ImGui::BeginMenu(name.c_str())) {
                    tree(sub);
                    ImGui::EndMenu();
                }
            for (const LutFile& f : d.files)
                if (ImGui::MenuItem(f.name.c_str())) { l.lut = AddLut(f.path); MarkDirty(); }
        };
        if (gLutTree.dirs.empty() && gLutTree.files.empty())
            ImGui::TextDisabled("Carpeta de LUTs vacía");
        tree(gLutTree);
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
    if (ImGui::SmallButton("Abrir carpeta de LUTs")) plat::OpenFolder(UserLutFolder());
    Tip("Abre la carpeta de LUTs (las de fabricante y las tuyas). Lo que copies ahí sale en la lista al volver a abrirla.");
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
static std::vector<LayerConfig> KidsOf(const LayoutConfig& L, int id) {
    std::vector<LayerConfig> k;
    for (const LayerConfig& x : L.layers)
        if (x.parent == id) k.push_back(x);
    return k;
}

static void CopyLayer(const LayoutConfig& L, int idx) {
    if (idx < 0 || idx >= (int)L.layers.size()) return;
    g.clip = L.layers[idx];
    g.clipKids = g.clip.parent ? std::vector<LayerConfig>() : KidsOf(L, g.clip.id);
    g.hasClip = true;
    g.clipLayoutUid = L.uid;
}

// Pega una capa con sus subcapas. En el mismo layout va justo detrás de la original en la lista (al repartir,
// queda a su lado), un poco desplazada para que se vea que hay dos; en otro layout, al final de la lista y en la
// misma posición. Una subcapa solo se pega si su capa está en el layout. Con el reparto automático se reparten de
// nuevo. Devuelve el índice de la capa nueva (-1 si no se pega).
static int PasteLayer(LayoutConfig& L, const LayerConfig& src, const std::vector<LayerConfig>& kids, bool offset) {
    LayerConfig l = src;
    const int owner = l.parent ? LayerIndexById(L.layers, l.parent) : -1;
    if (l.parent && owner < 0) return -1;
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
        if (l.parent) ComputeRel(l, L.layers[owner]);
    }
    // detrás de la original en la lista = justo antes en el vector (que va del fondo al frente)
    const int orig = offset ? LayerIndexById(L.layers, src.id) : -1;
    int at = orig >= 0 ? orig : 0;
    L.layers.insert(L.layers.begin() + at, l);
    for (LayerConfig k : kids) {
        k.id = NextLayerId(L);
        k.parent = l.id;
        if (offset && !k.anchored) {
            float c[4] = {k.cell[0] + l.cell[0] - src.cell[0], k.cell[1] + l.cell[1] - src.cell[1], k.cell[2], k.cell[3]};
            ClampCell(c);
            for (int q = 0; q < 4; ++q) k.cell[q] = c[q];
        }
        L.layers.insert(L.layers.begin() + at, k);  // detrás de su capa
    }
    SyncSubLayers(L);
    if (L.autoLayout && !l.parent) TileLayers(L);
    return LayerIndexById(L.layers, l.id);
}

static void PasteClip(LayoutConfig& L) {
    if (!g.hasClip) return;
    const int i = PasteLayer(L, g.clip, g.clipKids, L.uid == g.clipLayoutUid);
    if (i >= 0) g.selLayer = i;
    MarkDirty();
}

static void DuplicateLayer(LayoutConfig& L, int idx) {
    if (idx < 0 || idx >= (int)L.layers.size()) return;
    const LayerConfig copy = L.layers[idx];
    const int i = PasteLayer(L, copy, copy.parent ? std::vector<LayerConfig>() : KidsOf(L, copy.id), true);
    if (i >= 0) g.selLayer = i;
    MarkDirty();
}

// ---- scopes
// Opciones de un scope. Lo que se cambia queda como ajuste por defecto de su tipo.
static void ScopeOptions(LayoutConfig& L, LayerConfig& sl) {
    ScopeConfig& sc = sl.scope;
    const ScopeConfig before = sc;
    (void)L;
    const InputConfig in = FcRefInput(sl.input);
    const bool hasLut = !sl.lut.empty();
    auto combo = [&](const char* id, int& v, int n, auto name) {
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo(id, name(v))) {
            for (int k = 0; k < n; ++k)
                if (ImGui::Selectable(name(k), v == k)) v = k;
            ImGui::EndCombo();
        }
    };
    const int modes = ScopeModeCount(sc.type);
    if (modes > 1) {
        Field(sc.type == kScopeCie ? "Espacio de color de la señal" : "Modo");
        combo("##modo", sc.mode, modes, [&](int k) { return ScopeModeName(sc.type, k); });
        if (sc.type == kScopeWaveform) Tip("Luma: solo la luminancia. RGB: los tres canales superpuestos. YCbCr y Parade: en tres partes.");
        if (sc.type == kScopeVector) Tip("YUV: el vectorscopio clásico (Cb, Cr). HSL: el tono en el ángulo y la saturación HSL en el radio.");
        if (sc.type == kScopeChannel) Tip("Un canal frente a otro. En una imagen neutra, R/G, G/B y R/B caen en la diagonal.");
        if (sc.type == kScopeCie) Tip("Primarios con los que se interpreta la señal (después del LUT) para situarla en el diagrama CIE 1931.");
    }
    if (sc.type == kScopeCie) {
        Field("Marcar fuera de");
        const char* chk[4] = {"Nada", "Rec 709", "P3", "Rec 2020"};
        combo("##fueraDe", sc.cieCheck, 4, [&](int k) { return chk[std::clamp(k, 0, 3)]; });
        Tip("Pinta en magenta los colores que caen fuera del triángulo de ese espacio: lo que no cabe en una entrega "
            "Rec 709 (o P3) aunque la señal venga en un espacio más grande.");
    }
    if (sc.type == kScopeWaveform || sc.type == kScopeSatLum) {
        const bool stopsOk = FcCurveIsLog(in.curve) && !sc.afterLut;
        if (!stopsOk && sc.scale == 2) sc.scale = 0;
        Field("Escala");
        // en el desplegable, en este orden (el número es el que se guarda)
        const int order[6] = {0, 3, 1, 2, 4, 5};
        const char* names[6] = {"IRE", "10 bits", "Stops", "8 bits", "PQ (ST 2084), nits", "HLG, nits (monitor de 1000)"};
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##escala", names[std::clamp(sc.scale, 0, 5)])) {
            for (int k : order) {
                if (k == 2 && !stopsOk) continue;
                if (ImGui::Selectable(names[k], sc.scale == k)) sc.scale = k;
            }
            ImGui::EndCombo();
        }
        Tip("IRE (0-100), códigos de 8 bits (0-255) o 10 bits (0-1023), Stops respecto al gris medio con la curva log de la "
            "entrada (midiendo la señal de la cámara), o nits para señales HDR en PQ o HLG.");
    }
    if (sc.type == kScopeVector) {
        Field("Zona");
        const char* zones[4] = {"Toda la imagen", "Bajas (sombras)", "Medias", "Altas (luces)"};
        combo("##zona", sc.zone, 4, [&](int k) { return zones[std::clamp(k, 0, 3)]; });
        Tip("Solo los píxeles de un tercio de la luminancia: para ver el color de las sombras, los medios tonos o las luces "
            "por separado (p. ej. una dominante solo en las sombras).");
        bool z2 = sc.zoom == 2;
        if (ImGui::Checkbox("Zoom ×2", &z2)) sc.zoom = z2 ? 2 : 1;
        Tip("Amplía la señal al doble; la retícula y las cajas se quedan en su sitio.");
        ImGui::SameLine();
        ImGui::Checkbox("Indicador de piel", &sc.skin);
        Tip("Línea donde caen los tonos de piel, de cualquier etnia. Si la piel se aparta de ella, hay una dominante. "
            "Las cajas marcan las barras de color: al 75 % en YUV y en el borde en HSL.");
    }
    if (sc.type == kScopeWaveform) {
        ImGui::Checkbox("Máximo y mínimo", &sc.peaks);
        Tip("Marca el valor más alto y el más bajo de cada canal, con su número (en IRE, 8 bits o 10 bits según la escala).");
    }
    ImGui::Checkbox("Retícula", &sc.grid);
    Tip("Líneas y números de la escala.");
    if (sc.grid) {
        ImGui::SameLine();
        SliderRow("##opacidadReticula", &sc.gridAlpha, 0.05f, 1, "%.2f");
        Tip("Opacidad de las líneas y los números de la retícula.");
    }
    if (sc.type != kScopeCie) {
        ImGui::BeginDisabled(!hasLut);
        bool after = sc.afterLut && hasLut;
        if (ImGui::Checkbox("Medir después del LUT", &after)) sc.afterLut = after;
        ImGui::EndDisabled();
        Tip(hasLut ? "Desmarcado: mide la señal de la cámara. Marcado: la imagen con el LUT de la capa."
                   : "La capa no tiene LUT: mide la señal de la cámara.");
    } else if (!hasLut && FcCurveIsLog(in.curve)) {
        Hint("El CIE mide la imagen de salida: con una entrada log, pon un LUT en la capa.");
    }
    Field("Fondo");
    SliderRow("##fondo", &sc.bg, 0, 1, "%.2f");
    Tip("Opacidad del fondo negro detrás del scope (0 = transparente).");
    ImGui::Spacing();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("Restablecer").x -
                         ImGui::GetStyle().FramePadding.x * 2);
    if (ImGui::Button("Restablecer")) {
        const int t = sc.type;
        sc = ScopeConfig();
        sc.type = t;
        g.ui.scopeDefaults.erase(t);
        MarkDirty();
    }
    Tip("Vuelve al ajuste de fábrica de este tipo de scope (también para los que añadas después).");
    if (!SameScope(before, sc)) {
        g.ui.scopeDefaults[sc.type] = sc;  // el siguiente de este tipo sale igual
        MarkDirty();
    }
}

// Panel de una subcapa (la leyenda): su sitio dentro de su capa.
static void SubLayerPanel(LayoutConfig& L, LayerConfig& l) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LayerColor(l)));
    Section(LayerLabel(l).c_str());
    ImGui::PopStyleColor();
    const int oi = LayerIndexById(L.layers, l.parent);
    ImGui::PushItemWidth(-1);
    Field("Posición y tamaño  (X, Y, ancho, alto en %)");
    float pct[4] = {l.cell[0] * 100, l.cell[1] * 100, l.cell[2] * 100, l.cell[3] * 100};
    if (ImGui::DragFloat4("##posicionSub", pct, 0.1f, 0, 100, "%.1f")) {
        for (int k = 0; k < 4; ++k) l.cell[k] = pct[k] / 100;
        ClampCell(l.cell);
        if (oi >= 0) ComputeRel(l, L.layers[oi]);
        MarkDirty();
    }
    ImGui::PopItemWidth();
    Hint(("Va dentro de la Capa " + std::to_string(l.parent) + " y sigue su entrada y su escala. Se quita desde su False Color.").c_str());
}

static void RightPanel(std::vector<void*>& refs) {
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

    // ---- capas (la primera de la lista es la de delante); bajo cada capa, sus subcapas
    SyncLayout(*L);
    ImGui::Spacing();
    Section("Capas");
    int n = (int)L->layers.size();
    // En la lista, cada capa (en el orden del vector: la última es la de delante) y, debajo, su leyenda con sangría.
    std::vector<int> top;
    for (int i = 0; i < n; ++i)
        if (!L->layers[i].parent) top.push_back(i);
    const int nt = (int)top.size();
    auto layerRow = [&](int i, bool indent) {
        const LayerConfig& l = L->layers[i];
        const bool sub = l.parent != 0;
        ImGui::PushID(l.id);
        if (indent) ImGui::Indent(ImGui::GetFontSize() * 1.2f);
        {   // ojo: deshabilitar la capa sin borrarla
            LayerConfig& lw = L->layers[i];
            bool vis = !lw.hidden;
            const char* tipV = sub ? "Mostrar u ocultar la leyenda sin quitarla." : "Mostrar u ocultar la capa sin borrarla.";
            if (gIcons) {
                const float h = ImGui::GetTextLineHeight() + 2;
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
                if (lw.hidden) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                if (ImGui::Button(vis ? ICON_VIEW "##ojo" : ICON_HIDE "##ojo", ImVec2(h * 1.3f, h))) vis = !vis;
                if (lw.hidden) ImGui::PopStyleColor();  // se puso arriba si estaba oculta
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            } else {
                ImGui::Checkbox("##ojo", &vis);
            }
            Tip(tipV);
            if (vis == lw.hidden) {
                lw.hidden = !vis;
                if (L->autoLayout && !lw.parent) TileLayers(*L);
                MarkDirty();
            }
            ImGui::SameLine();
        }
        if (!sub) ColorDot(LayerColor(l));
        std::string lab = sub ? SubLayerName(l) : LayerLabel(l);
        if (l.hidden) lab += "   · oculta";
        if (!sub && l.rotation) lab += "   " + std::to_string(l.rotation) + "°";
        if (!sub && !l.lut.empty()) lab += "   · LUT";
        if (!sub && l.scaleCustom) lab += "   · escalado propio";
        if (ImGui::Selectable(lab.c_str(), i == g.selLayer)) g.selLayer = i;
        const bool dragging = ImGui::IsItemActive() && !ImGui::IsItemHovered();
        const bool hov = ImGui::IsItemHovered() && !ImGui::IsItemActive();
        if (indent) ImGui::Unindent(ImGui::GetFontSize() * 1.2f);
        ImGui::PopID();
        return dragging ? 1 : hov ? 2 : 0;
    };
    // Lista: la primera es la de delante. Arrastrar una capa arriba o abajo la cambia de orden (con sus subcapas ancladas).
    for (int d = 0; d < nt; ++d) {
        const int i = top[nt - 1 - d];
        const int pid = L->layers[i].id;
        const int r = layerRow(i, false);
        if (r == 1) {
            const float dy = ImGui::GetMouseDragDelta(0).y;
            const int dd = d + (dy < 0 ? -1 : 1);
            if (dd >= 0 && dd < nt && std::fabs(dy) > 2) {
                const int j = top[nt - 1 - dd];
                std::swap(L->layers[i], L->layers[j]);
                if (g.selLayer == i) g.selLayer = j;
                else if (g.selLayer == j) g.selLayer = i;
                ImGui::ResetMouseDragDelta();
                MarkDirty();
            }
        } else if (r == 2) {
            ImGui::SetTooltip("Arrastra arriba o abajo para cambiar el orden (la primera queda delante).");
        }
        for (int k = n - 1; k >= 0; --k)
            if (L->layers[k].parent == pid) layerRow(k, true);
    }
    if (n == 0) Hint("Sin capas. Añade una o crea un layout desde una plantilla o rejilla (+ en la barra de arriba).");
    if (IconButton("nuevaCapa", ICON_ADD, "+ Capa",
                   "Añadir una capa con la primera entrada que no esté en el layout. Con el reparto automático, las capas se "
                   "reparten el lienzo; clic derecho en el lienzo para elegir entrada y tipo.")) {
        int in = g.ui.inputs.empty() ? 0 : g.ui.inputs.begin()->first;
        for (auto& [sIn, ic] : g.ui.inputs) {
            bool used = false;
            for (const LayerConfig& x : L->layers) used = used || x.input == sIn;
            if (!used) { in = sIn; break; }
        }
        NewLayer(*L, in, -1);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(g.selLayer < 0);
    if (IconButton("duplicarCapa", ICON_COPY, "Duplicar",
                   "Duplicar la capa con todos sus ajustes (" KEY_MOD "+D). " KEY_MOD "+C y " KEY_MOD "+V copian y pegan, también en otro layout."))
        DuplicateLayer(*L, g.selLayer);
    ImGui::SameLine();
    if (IconButton("borrarCapa", ICON_DELETE, "Borrar", "Borrar la capa y sus subcapas (" KEY_DEL ")")) DeleteLayer(*L, g.selLayer);
    ImGui::EndDisabled();

    // ---- capa seleccionada
    if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size() && L->layers[g.selLayer].parent) {
        SubLayerPanel(*L, L->layers[g.selLayer]);
        return;
    }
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
            L->autoLayout = false;  // colocada a mano
            SyncSubLayers(*L);
            MarkDirty();
        }

        Field("Tipo");
        if (ImGui::BeginCombo("##tipoCapa", l.kind == 2 ? ScopeTypeName(l.scope.type) : l.kind == 1 ? "Leyenda" : "Imagen")) {
            if (ImGui::Selectable("Imagen", l.kind == 0)) SetLayerType(*L, g.selLayer, -1);
            ImGui::Separator();
            for (int t = 0; t < kScopeTypes; ++t)
                if (ImGui::Selectable(ScopeTypeName(t), l.kind == 2 && l.scope.type == t)) SetLayerType(*L, g.selLayer, t);
            ImGui::EndCombo();
        }
        Tip("Imagen: la entrada tal cual (con su LUT o False Color). Un scope: la capa mide su entrada (con su recorte y, si "
            "se pide, su LUT) en vez de mostrarla.");
        ImGui::PopItemWidth();
        if (g.selLayer >= (int)L->layers.size()) return;
        LayerConfig& lc = L->layers[g.selLayer];

        if (lc.kind == 1) {  // leyenda suelta (versiones anteriores): solo la escala (la entrada da la curva y el quemado)
            const InputConfig lin = FcRefInput(lc.input);
            if (lc.fc.empty() || lc.fc != FcResolve(g.ui, lc.fc, lin)) { lc.fc = FcResolve(g.ui, lc.fc, lin); MarkDirty(); }
            Field("Escala");
            FcScaleCombo("##leyendaEscala", lc, lin, -1);
            Tip("La barra muestra esta escala con la curva, el EI y el quemado de la entrada elegida arriba.");
            if (ImGui::Button("Editar escala")) FcOpenEditor(lc.fc, lc.input, lc.id);
            return;
        }
        if (lc.kind == 0) {
            ImGui::Spacing();
            if (ImGui::Button("Dividir multiview...")) ImGui::OpenPopup("dividir");
            Tip("Separa en capas las cámaras de una señal multiview, cada una con su recorte.");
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
        }
        ImGui::Spacing();
        CropSection(L->layers[g.selLayer], refs);
        if (g.selLayer >= (int)L->layers.size()) return;
        LayerConfig& l2 = L->layers[g.selLayer];
        if (l2.kind == 2) {  // scope: mide su entrada (con su LUT si se pide), sin imagen
            ImGui::Spacing();
            if (ImGui::Checkbox("Alta resolución", &l2.scopeHiRes)) MarkDirty();
            Tip("Mide la imagen entera (hasta 4K) y dibuja la traza al tamaño que tiene en pantalla: más detalle, más "
                "trabajo para la GPU. Si con la salida activa la GPU no llega a tiempo, baja sola a resolución normal hasta "
                "que haya bastante menos carga de scopes o la salida arranque de nuevo.");
            if (l2.scopeHiRes && g.scopeLoRes) Wrapped(kAmber, "En pausa: demasiada carga. Vuelve sola al quitar scopes.");
            ImGui::Spacing();
            ScopeOptions(*L, l2);
            ImGui::Spacing();
            if (g.selLayer < (int)L->layers.size()) LutSection(L->layers[g.selLayer]);
            Hint("En un scope, el LUT solo se usa al medir después del LUT y en el CIE.");
            return;
        }
        ImGui::Spacing();
        FalseColorSection(L->layers[g.selLayer]);
        ImGui::Spacing();
        if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size()) LutSection(L->layers[g.selLayer]);
        if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size()) {
            ImGui::Spacing();
            if (ImGui::Checkbox("Aviso fuera de rango", &L->layers[g.selLayer].gamut)) MarkDirty();
            Tip("Raya en magenta lo que pasa del 100 % (código 940) y en azul lo que baja del 0 % (código 64), en la imagen "
                "tal como sale: con su LUT o su False Color. Es un aviso de rango, no de gamut: los colores que no caben "
                "en Rec 709, P3 o Rec 2020 se ven en el scope CIE.");
            LayerConfig& lp = L->layers[g.selLayer];
            ImGui::Spacing();
            const int np = (int)lp.pins.size() / 2;
            if (np) {
                ImGui::TextDisabled("%d marcador%s", np, np == 1 ? "" : "es");
                ImGui::SameLine();
                if (ImGui::SmallButton("Quitar##pins")) {
                    lp.pins.clear();
                    MarkDirty();
                }
            } else {
                ImGui::TextDisabled("Sin marcadores");
            }
            Tip(KEY_ALT " sobre la imagen: cuentagotas, con el valor de la luma en la unidad del False Color de la capa "
                "(Stops, IRE o 10 bits; sin False Color, IRE), de la señal de la cámara o, con \"Medir después del LUT\", "
                "de la imagen con el LUT. Con Mayúsculas, todo: R, G y B en códigos, la luma en % y los Stops de cada canal. "
                KEY_ALT "+clic deja un marcador fijo con su valor (hasta 8).");
        }
        ImGui::Spacing();
        if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size()) ScaleSection(L->layers[g.selLayer]);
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
        g.comp->InputSize(it->second.device, sw, sh);
        ow = g.comp->OutputWidth();
        oh = g.comp->OutputHeight();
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
    if (l.scale == "auto") {
        char b[96];
        snprintf(b, sizeof(b), "Automático · nitidez %.2f", cur.sharpen);
        label = b;
        (void)baseId;
    }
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
    Tip("Automático ajusta la nitidez y el anti-ringing según cuánto se escala de verdad la capa (el recorte por el tamaño): "
        "nada a 1:1 y, de forma continua, hasta los valores de Reducción al reducir a la mitad o menos, o de Ampliación al "
        "ampliar al doble o más. Los presets están enlazados: si cambias uno, cambian todas las capas que lo usan.");
    Hint(known ? ("Esta capa: " + ZoomText(zoom)).c_str() : "Esta capa: escala desconocida (sin señal)");
    // un preset de serie elegido a mano que ya no es el que toca (p. ej. Neutro en una capa ampliada)
    const ScalePreset* fixedP = l.scale != "auto" ? FindScalePreset(g.ui, l.scale) : nullptr;
    if (known && fixedP && fixedP->builtin && l.scale != AutoScalePresetId(zoom) && FindScalePreset(g.ui, AutoScalePresetId(zoom)))
        Wrapped(kAmber, "Fijado en %s; en Automático usaría %s.", ScalePresetName(l.scale).c_str(),
                ScalePresetName(AutoScalePresetId(zoom)).c_str());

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
    if (SliderRow("##nitidez", &v.sharpen, 0, 1.5f, "%.2f")) changed = true;
    Tip("Compensa el detalle fino que pierde el propio escalado. Medido: 0,20 al ampliar y 0,10 al reducir dejan la "
        "imagen como el original. Por encima, sale con más definición que el original, y puede engañar al juzgar el foco.");
    Field("Anti-ringing");
    if (SliderRow("##antiring", &v.antiRing, 0, 1, "%.2f")) changed = true;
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

// Latencia automática: la mínima sin fotogramas tardíos ni perdidos. No reacciona a un tropiezo suelto ni a los
// de un cambio de capas (crear un scope o una retícula nueva cuesta un momento): solo si se repiten, 3 en 10 s.
// Entonces, si hay scopes en alta resolución, primero bajan a resolución normal; si sigue, un fotograma más de
// cola y se reinicia la salida (no si componer ya no cabe en un fotograma: más cola no lo arreglaría).
// Baja sola un fotograma cuando lleva un rato estable (sin tardíos y componiendo holgado, por debajo del 70 % del
// fotograma). Con freno, para no entrar en bucle: si tras bajar vuelven los tardíos y tiene que subir, la próxima
// espera es el doble (30 s, 60 s, 120 s) y, tras dos fallos seguidos, ya no lo intenta hasta que la carga baje de
// verdad (componer un 20 % más rápido que cuando falló) o la salida arranque de nuevo.
static void AutoLatency() {
    static std::vector<double> hits;  // cuándo se vieron tardíos o perdidos
    static double calmSince = 0;      // desde cuándo va estable (sin tardíos y holgado)
    static double downWait = 30;      // cuánto estable hace falta para bajar un fotograma (s)
    static int fails = 0;             // bajadas seguidas que no aguantaron
    static double lastDown = -1;      // cuándo bajó por última vez
    static double failEma = 0;        // lo que costaba componer cuando falló la última bajada (s)
    if (!g.out) { hits.clear(); return; }
    const double now = Now();
    if (g.latencyReset) {  // salida nueva (formato, tarjeta, arranque): el freno empieza de cero
        g.latencyReset = false;
        downWait = 30;
        fails = 0;
        failEma = 0;
        lastDown = -1;
        calmSince = now;
    }
    const double frame = g.outFps > 0 ? 1.0 / g.outFps : 0;
    if (frame > 0 && g.renderEma > 0.7 * frame) calmSince = now;  // componiendo justo: no es momento de bajar
    if (fails > 0 && failEma > 0 && g.renderEma > 0 && g.renderEma < 0.8 * failEma) {  // la carga bajó de verdad
        fails = 0;
        downWait = 30;
        failEma = 0;
    }
    const uint64_t bad = g.out->Late() + g.out->Dropped();
    if (now - g.outStart < 3.0) { calmSince = now; return; }  // el arranque llena la cola: lo de esos segundos no cuenta
    if (g.outBadBase == ~0ull) { g.outBadBase = bad; hits.clear(); return; }
    if (bad > g.outBadBase) {
        const uint64_t n = bad - g.outBadBase;
        g.outBadBase = bad;
        calmSince = now;
        if (now - g.lastEdit < 2.0) {  // durante un cambio de capas: no cuenta
            g.perfLateEdit += (int)n;
            return;
        }
        hits.push_back(now);
        hits.erase(std::remove_if(hits.begin(), hits.end(), [&](double t) { return now - t > 10.0; }), hits.end());
        if (hits.size() < 3) return;
        hits.clear();
        if (g.hiResScopes && !g.scopeLoRes) {
            LowerScopes(g.curHiLoad, g.renderEma * 1000.0, "tardíos repetidos");
            return;
        }
        if (g.ui.output.preroll >= 6) return;  // ya no compensa más cola: avisa la barra de estado
        if (frame > 0 && g.renderEma > 0.95 * frame) {  // el render no cabe en un fotograma: más cola no lo arreglaría
            PerfEvent("el render no cabe en un fotograma: la latencia no sube");
            return;
        }
        if (lastDown >= 0 && now - lastDown < 60.0) {  // la bajada no aguantó: la próxima, más tarde
            ++fails;
            downWait = std::min(downWait * 2, 120.0);
            failEma = g.renderEma;
            lastDown = -1;
            PerfEvent(fails >= 2 ? "la bajada de latencia no aguantó: no lo vuelve a intentar hasta que baje la carga"
                                 : "la bajada de latencia no aguantó: espera más para la próxima");
        }
        ++g.ui.output.preroll;
        PerfEvent("latencia sube a " + std::to_string(g.ui.output.preroll));
        g.pending.push_back([] { g.keepPreroll = true; StartOutput(); });
        g.outBadBase = ~0ull;
        return;
    }
    // estable: un fotograma menos
    if (g.ui.output.preroll > 2 && fails < 2 && now - calmSince >= downWait && now - g.lastEdit >= downWait) {
        --g.ui.output.preroll;
        lastDown = now;
        calmSince = now;
        PerfEvent("latencia baja a " + std::to_string(g.ui.output.preroll) + " (estable " + std::to_string((int)downWait) + " s)");
        g.pending.push_back([] { g.keepPreroll = true; StartOutput(); });
        g.outBadBase = ~0ull;
    }
}

// Registro de rendimiento: una línea por segundo con la salida activa, en Rendimiento.csv (carpeta de ajustes).
// Al abrir Rotato, si pasa de 5 MB, el anterior queda como Rendimiento anterior.csv.
static void PerfLog() {
    static double last = 0;
    static FILE* f = nullptr;
    static uint64_t lastLate = 0, lastDrop = 0;
    static const void* lastOut = nullptr;
    const double now = Now();
    if (!g.out || now - last < 1.0) return;
    last = now;
    if (!f) {
        const std::string path = plat::ConfigPath("Rendimiento.csv");
        std::error_code ec;
        if (fsys::exists(U8Path(path), ec) && fsys::file_size(U8Path(path), ec) > 5u * 1024 * 1024)
            fsys::rename(U8Path(path), U8Path(plat::ConfigPath("Rendimiento anterior.csv")), ec);
        static const char* kHeader =
            "hora;salida;latencia_fotogramas;render_max_ms;espera_gpu_max_ms;ultimo_cuadro_ms;tardios;perdidos;"
            "tardios_en_cambios;capas;scopes;scopes_alta_res;gpu_total_ms;gpu_scopes_acumulacion_ms;gpu_picos_ms;"
            "gpu_scopes_dibujo_ms;eventos";
        bool fresh = !fsys::exists(U8Path(path), ec);
        if (!fresh) {  // otro formato de columnas (versión anterior): se aparta
            std::string first;
            if (FILE* r = plat::OpenFile(path, "r")) {
                char line[512] = {};
                if (fgets(line, sizeof(line), r)) first = line;
                fclose(r);
            }
            while (!first.empty() && (first.back() == '\n' || first.back() == '\r')) first.pop_back();
            if (first != kHeader) {
                fsys::rename(U8Path(path), U8Path(plat::ConfigPath("Rendimiento anterior.csv")), ec);
                fresh = true;
            }
        }
        f = plat::OpenFile(path, "a");
        if (!f) return;
        if (fresh) fprintf(f, "%s\n", kHeader);
    }
    if (g.out != lastOut) { lastOut = g.out; lastLate = g.out->Late(); lastDrop = g.out->Dropped(); }
    const uint64_t late = g.out->Late(), drop = g.out->Dropped();
    int layers = 0, scopes = 0;
    if (LayoutConfig* L = CurrentLayout())
        for (const LayerConfig& l : L->layers) {
            if (l.parent) continue;
            ++layers;
            if (l.kind == 2) ++scopes;
        }
    std::string ev;
    {
        std::lock_guard<std::mutex> lk(g.state);
        ev.swap(g.perfEvent);
    }
    const std::time_t tt = std::time(nullptr);
    char hora[32];
    std::strftime(hora, sizeof(hora), "%Y-%m-%d %H:%M:%S", std::localtime(&tt));
    float gt[4];
    g.comp->GpuTimes(gt);
    auto ms = [](float v) {
        char b[16];
        if (v < 0) return std::string();
        snprintf(b, sizeof(b), "%.2f", v);
        return std::string(b);
    };
    fprintf(f, "%s;%s;%d;%.2f;%.2f;%.2f;%llu;%llu;%d;%d;%d;%s;%s;%s;%s;%s;%s\n", hora, g.outModeName.c_str(), g.ui.output.preroll,
            g.perfRenderMaxUs.exchange(0) / 1000.0, g.perfWaitMaxUs.exchange(0) / 1000.0, g.out->LastRenderMs(),
            (unsigned long long)(late - lastLate), (unsigned long long)(drop - lastDrop), g.perfLateEdit, layers, scopes,
            g.hiResScopes ? "si" : "no", ms(gt[0]).c_str(), ms(gt[1]).c_str(), ms(gt[2]).c_str(), ms(gt[3]).c_str(), ev.c_str());
    g.perfLateEdit = 0;
    fflush(f);
    lastLate = late;
    lastDrop = drop;
}

static void StatusBar() {
    std::string left;
    bool err = false;
    if (g.out) {
        // Solo informa: formato y latencia (la ajusta AutoLatency). Error si, con la cola al máximo, siguen
        // apareciendo fotogramas tardíos o perdidos (en los últimos 2 s).
        static uint64_t lastBad = 0;
        static double lastBadTime = -100;
        const uint64_t bad = g.out->Late() + g.out->Dropped();
        if (bad != lastBad) { lastBad = bad; lastBadTime = Now(); }
        const double frameMs = g.outFps > 0 ? 1000.0 / g.outFps : 0;
        const bool over = frameMs > 0 && g.renderEma * 1000.0 > 0.95 * frameMs && Now() - lastBadTime < 2.0 && bad > 0;
        err = over || (g.ui.output.preroll >= 6 && Now() - lastBadTime < 2.0 && bad > 0);
        const char* tail = err ? "  ·  quita capas o scopes" : "";
        char b[300];
        snprintf(b, sizeof(b), "Salida %s  ·  latencia %d fotogramas · %.0f ms%s", g.outModeName.c_str(), g.ui.output.preroll,
                 g.ui.output.preroll * frameMs, tail);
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
    if (err) ImGui::TextColored(kRed, "%s", left.c_str());
    else ImGui::TextDisabled("%s", left.c_str());
    ImGui::PopClipRect();
    if (g.out) Tip("Entrada y salida siempre en 10 bits. La latencia la ajusta Rotato: arranca con la mínima segura "
                   "(2 fotogramas en cola). Un fotograma tardío suelto, o los de un cambio de capas, no la suben; si se "
                   "repiten (3 en 10 s), primero los scopes pasan a resolución normal y, si sigue, añade un fotograma y "
                   "reinicia la salida, hasta 6. Vuelve a la mínima cuando la salida arranca de nuevo (otro formato, otra "
                   "tarjeta o al abrir Rotato). Cada segundo queda anotado en Rendimiento.csv, en la carpeta de ajustes.");
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(winR - rw, c0.y));
    ImGui::TextDisabled("%s", right);
}

// ============================================================ escala de la interfaz
static float gNewDpi = 0;  // escala nueva pendiente de aplicar (otra pantalla, cambio de escala del sistema, autoprueba)

static void BuildFonts(float dpi) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    gFontBold = gFontHeader = nullptr;
    gIcons = false;
    io.FontGlobalScale = 1.0f;
    ImFontConfig fc;
    fc.RasterizerDensity = plat::FontRasterScale();  // nítidas en pantallas Retina
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0x2190, 0x2193, 0};  // latín, guiones, flechas
    const plat::Fonts f = plat::SystemFonts();
    static bool scopeFont = false;  // la misma fuente para los números de las retículas de los scopes
    if (!scopeFont && !f.regular.empty())
        if (FILE* ff = plat::OpenFile(f.regular, "rb")) {
            std::vector<unsigned char> ttf;
            unsigned char buf[65536];
            size_t r;
            while ((r = fread(buf, 1, sizeof(buf), ff)) > 0) ttf.insert(ttf.end(), buf, buf + r);
            fclose(ff);
            scopeFont = ScopeSetFont(ttf);
        }
    if (!f.regular.empty()) {
        io.Fonts->AddFontFromFileTTF(f.regular.c_str(), 16.0f * kUiScale * dpi, &fc, ranges);
        // Iconos del sistema, fundidos con la fuente normal (en Windows, Segoe Fluent Icons o MDL2)
        if (!f.icons.empty()) {
            static const ImWchar iconRanges[] = {0xE700, 0xE900, 0xED1A, 0xED1A, 0};
            ImFontConfig ic;
            ic.MergeMode = true;
            ic.RasterizerDensity = fc.RasterizerDensity;
            ic.GlyphOffset = ImVec2(0, 2.0f * kUiScale * dpi);
            gIcons = io.Fonts->AddFontFromFileTTF(f.icons.c_str(), 15.0f * kUiScale * dpi, &ic, iconRanges) != nullptr;
        }
        if (!f.bold.empty()) {
            gFontBold = io.Fonts->AddFontFromFileTTF(f.bold.c_str(), 16.0f * kUiScale * dpi, &fc, ranges);
            gFontHeader = io.Fonts->AddFontFromFileTTF(f.bold.c_str(), 19.0f * kUiScale * dpi, &fc, ranges);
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
    g.comp->SetOutputSize(W, H, false, e);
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
    {   // Automático continuo: la nitidez crece con cuánto se escala (x0,97 casi nada; x0,03 la de Reducción)
        LayerConfig al;
        const float s100 = ResolveScale(g.ui, al, 1.0f).sharpen, s097 = ResolveScale(g.ui, al, 0.97f).sharpen,
                    s070 = ResolveScale(g.ui, al, 0.7f).sharpen, s003 = ResolveScale(g.ui, al, 0.03f).sharpen,
                    s120 = ResolveScale(g.ui, al, 1.2f).sharpen, s300 = ResolveScale(g.ui, al, 3.0f).sharpen;
        const float red = FindScalePreset(g.ui, "reduccion")->s.sharpen, amp = FindScalePreset(g.ui, "ampliacion")->s.sharpen;
        char what[200];
        snprintf(what, sizeof(what), "escalado Automático continuo: nitidez %.3f (1:1) %.3f (x0,97) %.3f (x0,7) %.3f (x0,03) %.3f (x1,2) %.3f (x3)",
                 s100, s097, s070, s003, s120, s300);
        st.Check(s100 < 1e-4f && s097 < 0.01f && s070 > s097 && s070 < red && std::fabs(s003 - red) < 1e-4f && s120 > 0 && s120 < amp &&
                     std::fabs(s300 - amp) < 1e-4f,
                 what);
    }
    {   // cuentagotas: lectura de un píxel en v210 y r210, y del lienzo a la imagen con giro y recorte
        const int w = 12;
        uint16_t Y[w], cb[w / 2], cr[w / 2];
        for (int i = 0; i < w; ++i) Y[i] = (uint16_t)(100 + i * 50);
        for (int i = 0; i < w / 2; ++i) { cb[i] = (uint16_t)(512 + i); cr[i] = 512; }
        uint8_t line[64] = {};
        PackV210Line(Y, cb, cr, w, line);
        bool okv = true;
        for (int x = 0; x < w; ++x) {
            float rgb[3], yy;
            okv = okv && SampleCodes(line, w, 1, 64, 1, x, 0, rgb, yy) && yy == Y[x] && std::fabs(rgb[2] - (Y[x] + 1.8556f * (x / 2) * 876.0f / 896.0f)) < 0.01f;
        }
        const uint32_t px = 900u << 20 | 500u << 10 | 70u;
        const uint8_t r210[4] = {(uint8_t)(px >> 24), (uint8_t)(px >> 16), (uint8_t)(px >> 8), (uint8_t)px};
        float rgb[3], yy;
        const bool okr = SampleCodes(r210, 1, 1, 4, 2, 0, 0, rgb, yy) && rgb[0] == 900 && rgb[1] == 500 && rgb[2] == 70;
        bool okm = true;
        for (int rot : {0, 90, 180, 270}) {
            LayerPlacement pl{{100, 50, 400, 300}, {0.1f, 0.2f, 0.5f, 0.6f}, {1, 1}, 1, rot};
            float u, v;
            const ImVec2 o = SrcToOut(pl, 0.3f, 0.65f);
            okm = okm && OutToSrc(pl, o.x, o.y, u, v) && std::fabs(u - 0.3f) < 1e-4f && std::fabs(v - 0.65f) < 1e-4f;
        }
        LayerConfig lp;
        lp.pins = {0.25f, 0.5f, 0.75f, 0.125f};
        LayoutConfig Lp;
        Lp.layers = {lp};
        AppConfig cp;
        cp.layouts = {Lp};
        const std::string tmp = (fsys::temp_directory_path() / "rotato_pins.ini").string();
        std::string err;
        AppConfig rd;
        const bool okc = SaveConfig(tmp, cp) && LoadConfig(tmp, rd, err) && rd.layouts.size() == 1 && rd.layouts[0].layers.size() == 1 &&
                         rd.layouts[0].layers[0].pins == lp.pins;
        char what[160];
        snprintf(what, sizeof(what), "cuentagotas: v210 %d, r210 %d, lienzo-imagen con giro %d, marcadores guardados %d", okv, okr, okm, okc);
        st.Check(okv && okr && okm && okc, what);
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
                g.comp->UploadInput(15, src.data(), W, H, W * 2, false, 0);
                LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1.0f / zoom, 1.0f / zoom}, {1, 1}, 0};
                d.scaler = scaler;
                d.antiRing = 0.8f;
                d.sharpen = sharpen;
                RenderOptions o;
                g.comp->Render({d}, o, buf.data(), RB);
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
        g.comp->SetOutputSize(W, H, true, e);
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp->UploadInput(15, in.data(), W, H, RB10, false, 1);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp->Render({d}, o, out.data(), RB10);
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
        g.comp->SetOutputSize(W, H, false, e);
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
            g.comp->UploadInput(15, in.data(), W, H, RBR, false, 2);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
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
            g.comp->UploadInput(15, in.data(), W, H, RBR, false, 2, true);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
        }
        st.Check(IsColor(buf.data(), RB, 400, 500, 1, 0, 0) && IsColor(buf.data(), RB, 1500, 500, 0, 1, 0),
                 "entrada RGB en niveles de datos (0-1023) se lee correctamente");
    }

    // Falso color. Primero en la CPU: curvas contra colour-science 0.4.7 (que implementa las fórmulas
    // publicadas por cada fabricante), gris medio y quemado de ARRI, lectura de un .tfc4 de OmniScope.
    {
        const double E[5] = {0.10, 0.25, 0.40, 0.60, 0.85};
        struct Ref { int c; double v[5]; } refs[] = {
            {kCurveLogC3, {0.00133969117, 0.0415196075, 0.196550678, 1.31760759, 13.6126925}},
            {kCurveLogC4, {0.00227472822, 0.125334231, 0.737674903, 6.48158365, 94.3907961}},
            {kCurveSLog3, {0.00107761032, 0.0347349057, 0.162764063, 1.03679728, 9.94116804}},
            {kCurveVLog, {-0.00446428571, 0.0274306967, 0.142388905, 1.00852104, 11.0209984}},
            {kCurveCLog2, {0.000727930905, 0.0359337214, 0.183195624, 1.29397552, 14.1532843}},
            {kCurveCLog3, {-0.0114453061, 0.0736083739, 0.282284436, 1.1395235, 5.69080945}},
            {kCurveLog3G10, {0.0014870118, 0.0670744571, 0.373004128, 3.01851143, 39.5034831}},
            {kCurveAppleLog, {-0.0104245657, 0.0178424722, 0.0830760227, 0.45947685, 3.55025187}},
            {kCurveDLog, {0.00117842324, 0.0393436382, 0.18212768, 1.15024162, 10.9269303}},
            {kCurveBMDGen5, {0.000909537059, 0.034413796, 0.218613102, 2.23143423, 39.6814304}},
            {kCurveLLog, {0.00125, 0.0300368986, 0.130892291, 0.760384615, 6.47723792}},
            {kCurveFLog, {0.000816884321, 0.0316284897, 0.115532259, 0.487288486, 2.66233819}},
            {kCurveFLog2, {0.000810958762, 0.0393427354, 0.196883309, 1.35167897, 14.2393506}},
        };
        double worst = 0;
        for (const Ref& r : refs)
            for (int i = 0; i < 5; ++i)
                worst = std::max(worst, std::fabs(FcDecode(r.c, 800, E[i]) - r.v[i]) / std::max(1e-3, std::fabs(r.v[i])));
        char what[200];
        snprintf(what, sizeof(what), "falso color: 13 curvas de cámara iguales a las fórmulas publicadas (error relativo máx. %.1e)", worst);
        st.Check(worst < 1e-6, what);
        {   // GoPro GP-Log2 (gopro.github.io/labs/log): el gris del 18 % en el código 554 (señal 0,542)
            const double gp = FcEncode(kCurveGPLog2, 800, 0.18), top = FcStopsAt(kCurveGPLog2, 800, true, 1.0);
            snprintf(what, sizeof(what), "False Color: GoPro GP-Log2, gris medio en código %.1f (GoPro: 554), señal 100 %% a %+.2f Stops",
                     gp * 1023, top);
            st.Check(std::fabs(gp * 1023 - 554) < 1.0 && std::fabs(top - std::log2(1 / 0.0517)) < 0.01, what);
            // GP-Log y Protune Flat (HERO): bases 400 y 113, gris en L = 0,18 como en las LUTs de ese repositorio
            const double gq0 = FcEncode(kCurveGPLog, 800, 0.18), gt = FcEncode(kCurveProtune, 800, 0.18);
            const double topq = FcStopsAt(kCurveGPLog, 800, true, 1.0), topt = FcStopsAt(kCurveProtune, 800, true, 1.0);
            snprintf(what, sizeof(what), "False Color: GoPro GP-Log gris en %.2f %% (LUT de GoPro: 49,04) y Protune Flat en %.2f %% (los dos con +2 EV); señal 100 %% a %+.2f y %+.2f Stops",
                     gq0 * 100, gt * 100, topq, topt);
            st.Check(std::fabs(gq0 - 0.49043) < 1e-4 &&
                         std::fabs(gt - 0.37975) < 2e-4 && std::fabs(topq - std::log2(399.0 / (std::pow(400.0, 0.49043) - 1.0))) < 0.01 &&
                         std::fabs(topt - topq) < 0.01,
                     what);
        }
        const double g4 = FcEncode(kCurveLogC4, 800, 0.18), s3 = FcEncode(kCurveSLog3, 800, 0.18) * 1023;
        snprintf(what, sizeof(what), "falso color: gris medio LogC4 %.4f (ARRI: 0,2784) y S-Log3 código %.1f (Sony: 420)", g4, s3);
        st.Check(std::fabs(g4 - 0.2784) < 2e-4 && std::fabs(s3 - 420) < 0.2, what);
        InputConfig a4;
        a4.curve = kCurveLogC4;
        a4.ei = 800;
        const FcLimits L4 = FcInputLimits(a4);
        const double clip4 = FcStopsAt(kCurveLogC4, 800, false, L4.clipV);
        const double red4 = FcStopsAt(kCurveLogC4, 800, false, 3476.0 / 4095.0);
        snprintf(what, sizeof(what), "falso color: quemado ALEXA 35 EI 800 a %+.2f diafragmas, 1/3 por encima del rojo de ARRI (%+.2f)",
                 clip4, red4);
        st.Check(L4.clipFrom == 1 && std::fabs(clip4 - red4 - 1.0 / 3.0) < 0.01, what);
        // DJI X9-6K: quemado en el código 948 al EI nativo, 868 a EI 400 (un Stop menos)
        InputConfig x9;
        x9.curve = kCurveDLog;
        x9.camera = 0;
        x9.ei = 800;
        const double n800 = FcStopsAt(kCurveDLog, 800, false, FcInputLimits(x9).clipV);
        x9.ei = 400;
        const double n400 = FcStopsAt(kCurveDLog, 400, false, FcInputLimits(x9).clipV);
        x9.mode = true;  // la 6K no tiene DR Expansion: marcarlo no cambia nada
        const bool sixNoMode = !FcModeActive(x9) && FcInputLimits(x9).clipFrom == 1;
        snprintf(what, sizeof(what), "False Color: DJI X9-6K quema a %+.2f Stops a EI 800 y %+.2f a EI 400; sin modo DR Expansion",
                 n800, n400);
        st.Check(std::fabs(n800 - 6.92) < 0.02 && std::fabs(n800 - n400 - 1) < 0.03 && sixNoMode, what);
        // DJI X9-8K: los datos de DJI son con DR Expansion; sin él, solo lo medido. Las medidas van por EI y modo.
        {
            InputConfig e8;
            e8.curve = kCurveDLog;
            e8.camera = 1;
            e8.ei = 800;
            const bool offUnmeasured = FcInputLimits(e8).clipFrom == 0 && FcIsNativeEI(e8, 320) && FcIsNativeEI(e8, 1600) &&
                                       !FcIsNativeEI(e8, 800);
            e8.mode = true;
            const bool onPublished = FcInputLimits(e8).clipFrom == 1 && FcIsNativeEI(e8, 800) && FcIsNativeEI(e8, 4000);
            e8.mode = false;
            FcCurrentMeasureRef(e8).clipV = 0.9f;
            const bool m800 = FcInputLimits(e8).clipFrom == 2 && std::fabs(FcInputLimits(e8).clipV - 0.9) < 1e-6;
            e8.ei = 1600;
            const bool other = FcInputLimits(e8).clipFrom == 2 && FcInputLimits(e8).clipFromEi == 800;  // usa la de EI 800, avisando
            e8.mode = true;
            e8.ei = 800;
            const bool modeKeepsPublished = FcInputLimits(e8).clipFrom == 1;
            e8.mode = false;
            const bool back = FcInputLimits(e8).clipFrom == 2;
            st.Check(offUnmeasured && onPublished && m800 && other && modeKeepsPublished && back,
                     "False Color: X9-8K nativas 320/1600 y 800/4000 con DR Expansion; la medida es de su EI y modo (en otro EI sin datos se usa avisando)");
        }
        {   // Sin datos en un EI: se usa la medida de la ISO nativa antes que la de un EI más cercano
            InputConfig v2;
            v2.curve = kCurveSLog3;
            v2.camera = 1;  // VENICE 2 8K, nativas 800/3200
            v2.measures[FcMeasureKey(800, false)].clipV = 0.90f;
            v2.measures[FcMeasureKey(1250, false)].clipV = 0.85f;
            v2.ei = 1600;
            const FcLimits b = FcInputLimits(v2);
            v2.ei = 800;
            const FcLimits own = FcInputLimits(v2);
            InputConfig c3;  // LogC3 nunca usa medidas de otro EI (la curva cambia con el EI)
            c3.curve = kCurveLogC3;
            c3.ei = 1600;
            c3.measures[FcMeasureKey(800, false)].floorV = 0.1f;
            st.Check(b.clipFromEi == 800 && std::fabs(b.clipV - 0.9) < 1e-6 && own.clipFromEi == 0 && FcInputLimits(c3).floorV < 0,
                     "False Color: EI sin medir usa la medida de la ISO nativa (avisando); LogC3 no");
        }
        {   // cámaras por nombre: VENICE y VENICE 2 6K son la misma entrada (mismo sensor)
            const int a = FcCameraIndex(kCurveSLog3, "Sony VENICE"), b = FcCameraIndex(kCurveSLog3, "Sony VENICE 2 6K");
            const int fx6 = FcCameraIndex(kCurveSLog3, "Sony FX6");
            st.Check(a >= 0 && a == b && fx6 > 0 && FcCameras(kCurveSLog3)[fx6].nativeOff[1] == 12800,
                     "False Color: VENICE y VENICE 2 6K comparten entrada (y medidas); las cámaras se buscan por su nombre");
        }
        // ALEXA 35 Enhanced Sensitivity: misma curva y mismo quemado; el ruido publicado deja de valer
        {
            InputConfig es = a4;
            es.ei = 3200;
            const FcLimits off = FcInputLimits(es);
            es.mode = true;
            const FcLimits on = FcInputLimits(es);
            es.ei = 800;
            const bool notAt800 = !FcModeActive(es);
            st.Check(off.floorV >= 0 && on.floorV < 0 && std::fabs(on.clipV - off.clipV) < 1e-9 && notAt800,
                     "False Color: ALEXA 35 con Enhanced Sensitivity (EI 2560-6400): mismo quemado, ruido sin dato publicado");
        }
        // Tramos anclados al quemado: conservan su anchura y caen a la misma distancia del quemado en cada cámara.
        {
            auto colorAt = [](const std::vector<FcBand>& eff, double v) {
                const FcBand* c = &eff[0];
                for (const FcBand& b : eff)
                    if (v >= b.lo) c = &b;
                return c->rgb[0] * 1e6f + c->rgb[1] * 1e3f + c->rgb[2] + (c->gray ? 7e6f : 0);
            };
            // a) anclar el tramo del gris medio (verde) con la ALEXA 35 no mueve nada en esa cámara
            FcScale sc = FcBuiltinScales()[0];
            FcSortBands(sc);
            const std::vector<FcBand> before = FcEffectiveBands(sc, a4);
            const double clipA = FcClipX(sc, a4);
            int gi = -1;
            for (int k = 1; k < (int)sc.bands.size(); ++k)
                if (!sc.bands[k].fromClip && sc.bands[k].lo <= 0.0f) gi = k;
            bool same = gi > 0 && gi + 1 < (int)sc.bands.size();
            if (same) {
                FcBand gb = sc.bands[gi];
                const double A = gb.lo, B = sc.bands[gi + 1].lo;
                gb.fromClip = true;
                gb.lo = (float)(A - clipA);
                gb.hi = (float)(B - clipA);
                sc.bands.erase(sc.bands.begin() + gi);
                sc.bands.push_back(gb);
                FcSortBands(sc);
                const std::vector<FcBand> after = FcEffectiveBands(sc, a4);
                for (double v = -7; v <= 10; v += 0.05)
                    if (colorAt(before, v) != colorAt(after, v) && std::fabs(v - A) > 0.01 && std::fabs(v - B) > 0.01) same = false;
            }
            st.Check(same, "False Color: anclar al quemado el tramo del gris medio lo deja en su sitio y con su anchura");
            // b) un amarillo de 1 a 2/3 de Stop antes del quemado: +8,35 en ALEXA 35, +5,92 en X9-6K; después sigue la escala
            FcScale an = FcBuiltinScales()[0];
            FcBand y;
            y.lo = -1;
            y.hi = -2.0f / 3.0f;
            y.fromClip = true;
            y.rgb[0] = 1; y.rgb[1] = 1; y.rgb[2] = 0;
            an.bands.push_back(y);
            FcSortBands(an);
            auto yellowAt = [&](const InputConfig& in, double& end) {
                const std::vector<FcBand> eff = FcEffectiveBands(an, in);
                for (size_t k = 0; k < eff.size(); ++k)
                    if (eff[k].rgb[0] == 1 && eff[k].rgb[1] == 1 && eff[k].rgb[2] == 0) {
                        end = k + 1 < eff.size() ? eff[k + 1].lo : 99.0;
                        return (double)eff[k].lo;
                    }
                return 99.0;
            };
            InputConfig x6;
            x6.curve = kCurveDLog;
            x6.camera = 0;
            x6.ei = 800;
            double ea = 0, ex = 0;
            const double ya = yellowAt(a4, ea), yx = yellowAt(x6, ex);
            snprintf(what, sizeof(what), "False Color: tramo anclado de %+.2f a %+.2f en ALEXA 35 y de %+.2f a %+.2f en X9-6K "
                                         "(esperado +8,35/+8,68 y +5,92/+6,25)", ya, ea, yx, ex);
            st.Check(std::fabs(ya - 8.35) < 0.02 && std::fabs(yx - 5.92) < 0.02 && std::fabs(ea - ya - 1.0 / 3.0) < 0.01 &&
                         std::fabs(ex - yx - 1.0 / 3.0) < 0.01, what);
            FcScale back;
            const bool rt2 = FcScaleFromText(FcScaleToText(an), back) && back.bands.size() == an.bands.size() &&
                             back.bands.back().fromClip && std::fabs(back.bands.back().lo + 1) < 1e-6 &&
                             std::fabs(back.bands.back().hi + 2.0f / 3.0f) < 1e-4;
            st.Check(rt2, "False Color: escala guardada como archivo y vuelta a leer, con su tramo anclado (inicio y fin)");
            // c) escala de una versión anterior (tramo anclado sin fin): llega hasta el quemado, como antes
            FcScale old;
            const bool okOld = FcScaleFromText("name = vieja\nmode = stops\nclip = 1 0.3333 1 0 0\nband = -1e+09 0.5 0.5 0.5 2\n"
                                               "band = -1 1 1 0 4\n", old);
            st.Check(okOld && old.bands.size() == 2 && std::fabs(old.bands[1].hi) < 1e-6,
                     "False Color: tramo anclado de una versión anterior leído hasta el quemado");
        }
        // Modo de la escala según la entrada: con Rec 709 solo IRE (quemado al 100 %), con log solo Stops
        {
            InputConfig r709;
            AppConfig cfg;
            FcEnsureScales(cfg);
            const bool res = FcResolve(cfg, "rotato", r709) == "ire" && FcResolve(cfg, "ire", a4) == "ire" &&
                             FcResolve(cfg, "rotato", a4) == "rotato" && FcResolve(cfg, "arri709", r709) == "arri709";
            // IRE sobre una señal log: el aviso va donde se quema el sensor (ALEXA 35 EI 800), no en el 100 %
            bool ireLog = false;
            if (const FcScale* i2 = FcFindScale(cfg, "ire")) {
                const std::vector<FcBand> e2 = FcEffectiveBands(*i2, a4);
                ireLog = std::fabs(e2.back().lo - (FcInputLimits(a4).clipV * 100 - i2->clipMargin)) < 1e-3;
            }
            const FcScale* ire = FcFindScale(cfg, "ire");
            bool red = false;
            if (ire) {
                const std::vector<FcBand> eff = FcEffectiveBands(*ire, r709);
                red = std::fabs(eff.back().lo - (100 - ire->clipMargin)) < 1e-3 && FcInputLimits(r709).clipV == 1.0;
            }
            st.Check(res && red && ireLog, "False Color: Rec 709 solo con escalas IRE (aviso desde el 100 % menos el margen); log en "
                                           "Stops o IRE (aviso en el quemado del sensor)");
        }
        // .tfc4 de OmniScope (extracto de una escala LogC4: puntos en el gris medio y a +1)
        const char* tfc =
            "{ \"mode\": \"0\", \"ranges\": ["
            "{\"pos\": \"0\", \"rgba\": {\"r\": \"0\", \"g\": \"0\", \"b\": \"0\", \"a\": \"1\"}, \"sharp_up\": \"false\", \"sharp_down\": \"true\"},"
            "{\"pos\": \"27.852253\", \"rgba\": {\"r\": \"0\", \"g\": \"1\", \"b\": \"0.09\", \"a\": \"1\"}, \"sharp_up\": \"false\", \"sharp_down\": \"false\"},"
            "{\"pos\": \"33.5349159\", \"rgba\": {\"r\": \"0.98\", \"g\": \"0.66\", \"b\": \"1\", \"a\": \"1\"}, \"sharp_up\": \"false\", \"sharp_down\": \"false\"},"
            "{\"pos\": \"100\", \"rgba\": {\"r\": \"1\", \"g\": \"1\", \"b\": \"1\", \"a\": \"1\"}, \"sharp_up\": \"false\", \"sharp_down\": \"true\"}]}";
        FcScale imp;
        std::string err;
        const bool ok = FcParseTfc4(tfc, "prueba", kCurveLogC4, 800, imp, err);
        snprintf(what, sizeof(what), "falso color: .tfc4 de OmniScope leído, puntos en %+.3f y %+.3f diafragmas (esperado 0 y +1)",
                 ok && imp.bands.size() > 2 ? imp.bands[1].lo : 99.0f, ok && imp.bands.size() > 2 ? imp.bands[2].lo : 99.0f);
        st.Check(ok && imp.bands.size() == 4 && std::fabs(imp.bands[1].lo) < 0.01 && std::fabs(imp.bands[2].lo - 1) < 0.03, what);
        std::string back;
        FcScale again;
        const bool rt = ok && FcTfc4Text(imp, a4, back, err) && FcParseTfc4(back, "x", kCurveLogC4, 800, again, err) &&
                        again.bands.size() == imp.bands.size() && std::fabs(again.bands[2].lo - imp.bands[2].lo) < 1e-4;
        st.Check(rt, "falso color: .tfc4 exportado y vuelto a leer da la misma escala");
    }

    // Leyenda del falso color como capa: la barra de la escala de serie con LogC4 a toda la anchura; el gris
    // medio (0) sale verde. Y la vista aparte (ventana externa) compone el mismo layout a otro tamaño.
    {
        const InputConfig before = g.ui.inputs[0];
        g.ui.inputs[0].curve = kCurveLogC4;
        g.ui.inputs[0].ei = 800;
        LayoutConfig LL;
        LL.name = "prueba leyenda";
        LayerConfig lg;
        lg.kind = 1;
        lg.input = 0;
        lg.fc = "rotato";
        lg.id = 1;
        LL.layers.push_back(lg);
        g.ui.layouts.push_back(LL);
        renderLayout((int)g.ui.layouts.size() - 1);
        // la leyenda se dibuja al tamaño de su capa (aquí, toda la salida): el 0 de la escala, en la barra
        const int xg = FcLegendX(*FcFindScale(g.ui, "rotato"), FcMeasuredInput(g.ui.inputs[0], false), 1920, 1080, 0.0), yg = 1080 / 4;
        char what[200];
        float c[3];
        UyvyToRgb(buf.data(), RB, xg, yg, c);
        snprintf(what, sizeof(what), "leyenda como capa: el gris medio sale verde (%.2f %.2f %.2f en %d,%d)", c[0], c[1], c[2], xg, yg);
        st.Check(IsColor(buf.data(), RB, xg, yg, 0.15f, 0.85f, 0.20f), what);
        bool viewOk = false;
        {
            std::vector<std::pair<int, ICapture*>> none;
            std::lock_guard<std::mutex> lk(g.gpu);
            const std::vector<LayerDraw> d = BuildDraws(LL.layers, g.ui.inputs, g.ui, none, 2560, 720);
            {   // capa oculta: no se dibuja, ni su leyenda; y una leyenda se va cuando su capa deja el False Color
                LayoutConfig H = LL;
                for (LayerConfig& x : H.layers) x.hidden = true;
                const bool none0 = BuildDraws(H.layers, g.ui.inputs, g.ui, none, 2560, 720).empty();
                LayoutConfig S;
                LayerConfig own, lg;
                own.id = 1;
                own.fc = "rotato";
                lg.id = 2;
                lg.kind = 1;
                lg.parent = 1;
                S.layers = {own, lg};
                SyncSubLayers(S);
                const bool kept = S.layers.size() == 2 && S.layers[1].fc == "rotato";
                S.layers[0].fc.clear();
                SyncSubLayers(S);
                st.Check(none0 && kept && S.layers.size() == 1, "Capas: ocultar no dibuja la capa; la leyenda sigue a su capa y se va con su False Color");
            }
            {   // la leyenda va anclada a su capa (se mueve y escala con ella) y se dibuja delante de ella
                LayoutConfig S;
                LayerConfig own, other, lg;
                own.id = 1; own.fc = "rotato";
                own.cell[0] = 0.5f; own.cell[1] = 0; own.cell[2] = 0.5f; own.cell[3] = 0.5f;
                other.id = 2;
                lg.id = 3; lg.kind = 1; lg.parent = 1;
                lg.rel[0] = 0; lg.rel[1] = 0.9f; lg.rel[2] = 1; lg.rel[3] = 0.1f;
                S.layers = {lg, own, other};
                SyncSubLayers(S);
                const LayerConfig& L3 = S.layers[LayerIndexById(S.layers, 3)];
                bool ok = std::fabs(L3.cell[0] - 0.5f) < 1e-5f && std::fabs(L3.cell[1] - 0.45f) < 1e-5f && std::fabs(L3.cell[3] - 0.05f) < 1e-5f;
                S.layers[LayerIndexById(S.layers, 1)].cell[0] = 0;
                S.layers[LayerIndexById(S.layers, 1)].cell[2] = 1;
                SyncSubLayers(S);
                ok = ok && std::fabs(S.layers[LayerIndexById(S.layers, 3)].cell[2] - 1) < 1e-5f;
                std::vector<int> ids;
                for (int k : DrawOrder(S.layers)) ids.push_back(S.layers[k].id);
                ok = ok && ids == std::vector<int>({1, 3, 2});
                S.layers.erase(S.layers.begin() + LayerIndexById(S.layers, 1));
                SyncSubLayers(S);
                ok = ok && S.layers.size() == 1 && S.layers[0].id == 2;
                st.Check(ok, "Leyenda: anclada a su capa, se dibuja delante de ella y se va con ella");
            }
            {   // capa girada (monitor vertical): la leyenda gira con ella y sigue abajo de la imagen tal como se ve
                LayoutConfig S;
                LayerConfig own, lg;
                own.id = 1; own.fc = "rotato"; own.rotation = 90;
                own.cell[0] = 0; own.cell[1] = 0; own.cell[2] = 0.5f; own.cell[3] = 1;
                lg.id = 2; lg.kind = 1; lg.parent = 1;
                lg.rel[0] = 0; lg.rel[1] = 0.92f; lg.rel[2] = 1; lg.rel[3] = 0.08f;  // franja abajo, en el marco derecho
                S.layers = {own, lg};
                SyncSubLayers(S);
                const LayerConfig& g2 = S.layers[LayerIndexById(S.layers, 2)];
                // girada a la izquierda: abajo en la pantalla = el borde izquierdo de la señal, a lo alto
                bool ok = g2.rotation == 90 && std::fabs(g2.cell[0]) < 1e-5f && std::fabs(g2.cell[1]) < 1e-5f &&
                          std::fabs(g2.cell[2] - 0.04f) < 1e-5f && std::fabs(g2.cell[3] - 1) < 1e-5f;
                S.layers[LayerIndexById(S.layers, 1)].rotation = 270;  // la capa gira: la leyenda la sigue
                SyncSubLayers(S);
                const LayerConfig& g3 = S.layers[LayerIndexById(S.layers, 2)];
                ok = ok && g3.rotation == 270 && std::fabs(g3.cell[0] - 0.46f) < 1e-5f && std::fabs(g3.cell[2] - 0.04f) < 1e-5f;
                LayerConfig moved = g3;  // y al moverla a mano, su sitio se guarda en el marco derecho
                ComputeRel(moved, S.layers[LayerIndexById(S.layers, 1)]);
                ok = ok && std::fabs(moved.rel[1] - 0.92f) < 1e-4f && std::fabs(moved.rel[3] - 0.08f) < 1e-4f && std::fabs(moved.rel[2] - 1) < 1e-4f;
                st.Check(ok, "Leyenda: en una capa girada gira con ella y queda abajo de la imagen tal como se ve");
            }
            {   // versión anterior: un scope que era subcapa pasa a capa propia, justo delante de la suya, midiendo lo mismo
                LayoutConfig S;
                LayerConfig own, other, sc;
                own.id = 1; own.input = 2; own.lut = "l1"; own.cropMode = 1; own.crop[2] = 0.5f; own.rotation = 90;
                other.id = 2;
                sc.id = 3; sc.kind = 2; sc.parent = 1;
                sc.cell[0] = 0.1f; sc.cell[1] = 0.2f; sc.cell[2] = 0.3f; sc.cell[3] = 0.3f;
                S.layers = {own, other, sc};
                SyncSubLayers(S);
                std::vector<int> ids;
                for (int k : DrawOrder(S.layers)) ids.push_back(S.layers[k].id);
                const LayerConfig& s3 = S.layers[LayerIndexById(S.layers, 3)];
                const bool ok = ids == std::vector<int>({1, 3, 2}) && s3.parent == 0 && s3.input == 2 && s3.lut == "l1" &&
                                s3.cropMode == 1 && s3.rotation == 90 && std::fabs(s3.cell[0] - 0.1f) < 1e-6f;
                st.Check(ok, "Capas: un scope que era subcapa pasa a capa propia delante de la suya, con su entrada, recorte, giro y LUT");
            }
            {   // reparto automático en el orden de la lista: la primera arriba a la izquierda, las nuevas al final
                LayoutConfig S;
                auto add = [&](int rot) {  // como NewLayer en reparto automático: al final de la lista
                    LayerConfig l;
                    l.id = NextLayerId(S);
                    l.rotation = rot;
                    S.layers.insert(S.layers.begin(), l);
                    TileLayers(S);
                };
                auto at = [&](int id, float x, float y, float w, float h) {
                    const LayerConfig& l = S.layers[LayerIndexById(S.layers, id)];
                    return std::fabs(l.cell[0] - x) < 1e-5f && std::fabs(l.cell[1] - y) < 1e-5f && std::fabs(l.cell[2] - w) < 1e-5f &&
                           std::fabs(l.cell[3] - h) < 1e-5f;
                };
                add(0);
                bool ok = at(1, 0, 0, 1, 1);
                add(0);
                ok = ok && at(1, 0, 0, 0.5f, 1) && at(2, 0.5f, 0, 0.5f, 1);
                add(0);
                ok = ok && at(1, 0, 0, 1.0f / 3, 1) && at(3, 2.0f / 3, 0, 1.0f / 3, 1);
                add(0);
                ok = ok && at(1, 0, 0, 0.5f, 0.5f) && at(2, 0.5f, 0, 0.5f, 0.5f) && at(3, 0, 0.5f, 0.5f, 0.5f) && at(4, 0.5f, 0.5f, 0.5f, 0.5f);
                LayoutConfig V;
                for (int k = 0; k < 2; ++k) {
                    LayerConfig l;
                    l.id = k + 1;
                    l.rotation = 90;
                    V.layers.insert(V.layers.begin(), l);
                }
                TileLayers(V);  // monitor girado: la primera de la lista arriba en la pantalla = la mitad derecha de la señal
                const LayerConfig &v1 = V.layers[LayerIndexById(V.layers, 1)], &v2 = V.layers[LayerIndexById(V.layers, 2)];
                ok = ok && std::fabs(v1.cell[2] - 0.5f) < 1e-6f && std::fabs(v1.cell[3] - 1) < 1e-6f && std::fabs(v1.cell[0] - 0.5f) < 1e-6f &&
                     std::fabs(v2.cell[0]) < 1e-6f;
                LayoutConfig N;  // números: el libre más bajo
                for (int k = 0; k < 4; ++k) { LayerConfig l; l.id = NextLayerId(N); N.layers.push_back(l); }
                N.layers.erase(N.layers.begin() + 1);
                ok = ok && NextLayerId(N) == 2;
                st.Check(ok, "Capas: reparto automático (1, 2, 3, 4 y en vertical) y número libre más bajo");
            }
            viewOk = !d.empty() && g.comp->RenderView(d, 2560, 720) && g.comp->ViewNativeTexture() != nullptr;
        }
        st.Check(viewOk, "ventana externa: el layout se compone aparte a 2560x720 (monitor panorámico)");
        g.ui.layouts.pop_back();
        g.ui.inputs[0] = before;
        SyncToRender();
    }

    // LUTs de fabricante incluidas con la app: se encuentran y todas se leen bien.
    {
        const std::vector<LutFile> luts = ScanLuts(plat::BundledPath("LUTs"));
        int ok = 0;
        std::string bad;
        for (const LutFile& f : luts) {
            Lut3D lut;
            std::string err;
            if (LoadCube(f.path, lut, err)) ++ok;
            else bad += " " + f.name + " (" + err + ")";
        }
        char what[300];
        snprintf(what, sizeof(what), "LUTs de fabricante incluidas: %d de %d se leen bien%s", ok, (int)luts.size(), bad.c_str());
        st.Check(!luts.empty() && ok == (int)luts.size(), what);
        // copia a la carpeta de LUTs de los ajustes (aquí, una carpeta temporal)
        std::error_code ec;
        const fsys::path tmp = fsys::temp_directory_path(ec) / "rotato-prueba-luts";
        fsys::remove_all(tmp, ec);
        const std::string dst = PathU8(tmp);
        const int first = SyncBundledLuts(plat::BundledPath("LUTs"), dst);
        const int copiedN = (int)ScanLuts(dst).size();
        {   // el menú enseña las carpetas tal como están en el disco: 709 y dentro cada fabricante
            const LutDir t = ScanLutTree(plat::BundledPath("LUTs"));
            auto it709 = t.dirs.find("709");
            const bool okTree = it709 != t.dirs.end() && it709->second.dirs.count("GoPro") && it709->second.dirs.count("Arri LogC3") &&
                                t.files.empty();
            st.Check(okTree, "LUTs: el menú sigue las carpetas del disco (709 > GoPro, Arri LogC3...)");
        }
        bool userKept = false, restored = false, second = false;
        if (!luts.empty()) {
            const fsys::path one = U8Path(dst) / fsys::relative(U8Path(luts[0].path), U8Path(plat::BundledPath("LUTs")), ec);
            if (FILE* f = plat::OpenFile(PathU8(one), "wb")) { fputs("# cambiado por el usuario\n", f); fclose(f); }
            fsys::remove(U8Path(dst) / fsys::relative(U8Path(luts.back().path), U8Path(plat::BundledPath("LUTs")), ec), ec);
            if (FILE* f = plat::OpenFile(dst + "/mia.cube", "wb")) { fputs("LUT_3D_SIZE 2\n", f); fclose(f); }
            // una que copió una versión anterior y esta ya no trae (sin cambiar): se quita
            if (FILE* f = plat::OpenFile(dst + "/vieja.cube", "wb")) { fputs("LUT_3D_SIZE 2\n", f); fclose(f); }
            if (FILE* f = plat::OpenFile(dst + "/.rotato-incluidas", "ab")) { fputs("vieja.cube\t14 0\n", f); fclose(f); }
            second = SyncBundledLuts(plat::BundledPath("LUTs"), dst) == 1;  // solo vuelve la que faltaba
            second = second && !fsys::exists(U8Path(dst + "/vieja.cube"), ec);
            userKept = fsys::file_size(one, ec) < 100;
            restored = (int)ScanLuts(dst).size() == copiedN + 1;
        }
        fsys::remove_all(tmp, ec);
        snprintf(what, sizeof(what), "LUTs de fabricante copiadas a la carpeta de LUTs: %d de %d; luego solo la que faltaba, sin pisar "
                                     "la cambiada ni las propias, y fuera la que ya no viene", copiedN, (int)luts.size());
        st.Check(first >= (int)luts.size() && copiedN == (int)luts.size() && second && userKept && restored, what);
    }

    // Falso color en la GPU contra FcShade: rampa de grises de 10 bits (r210) con LogC4 y la escala de
    // serie, más un píxel con solo el rojo quemado. Fuera de los bordes de los tramos (donde el
    // submuestreo de croma de la salida mezcla dos colores) tiene que salir lo mismo.
    {
        const int RBR = ((W + 63) / 64) * 256;
        std::vector<uint8_t> in((size_t)RBR * H, 0);
        auto code = [&](int x) { return 64 + (x * (1019 - 64)) / (W - 1); };
        for (int y = 0; y < H; ++y) {
            uint8_t* row = &in[(size_t)y * RBR];
            for (int x = 0; x < W; ++x) {
                uint32_t R = code(x), G = R, B = R;
                if (y >= H / 2) { R = 900; G = B = 400; }  // canal rojo quemado, luminancia media
                const uint32_t v = R << 20 | G << 10 | B;
                row[x * 4 + 0] = v >> 24; row[x * 4 + 1] = v >> 16; row[x * 4 + 2] = v >> 8; row[x * 4 + 3] = v;
            }
        }
        InputConfig a4;
        a4.curve = kCurveLogC4;
        a4.ei = 800;
        FcScale sc = FcBuiltinScales()[0];
        sc.bands[3].blend = true;  // un degradado también (azul de -4 hacia el cian de -3), en su último 40 %
        sc.bands[3].blendW = 0.4f;
        {   // y un tramo anclado al quemado, de 2 a 1 Stop antes del quemado
            FcBand an;
            an.fromClip = true;
            an.lo = -2; an.hi = -1;
            an.rgb[0] = 1; an.rgb[1] = 0.5f; an.rgb[2] = 0;
            sc.bands.push_back(an);
            FcSortBands(sc);
        }
        const FcBuilt b = FcBuild(sc, a4, nullptr);
        std::string err;
        int h = -1;
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            h = g.comp->CreateFalseColor(b, err);
            g.comp->UploadInput(15, in.data(), W, H, RBR, false, 2);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            d.fc = h;
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
        }
        auto half = [](float f) {  // la imagen de la entrada va en float de 16 bits en la GPU
            if (f == 0) return 0.0f;
            int e;
            const float m = std::frexp(f, &e);
            return std::ldexp(std::nearbyint(m * 2048.0f) / 2048.0f, e);
        };
        auto expectAt = [&](int x, float k, float* o) {
            const float v = half((code(x) - 64.0f) / 876.0f) * k;
            const float c[3] = {v, v, v};
            FcShade(b, c, o);
        };
        auto expect = [&](int x, float* o) { expectAt(x, 1.0f, o); };
        int checked = 0, bad = 0, worstX = -1;
        double worst = 0;
        for (int x = 2; x < W - 2; ++x) {
            float e0[3], e1[3], e2[3], e3[3], e4[3];
            expect(x - 2, e0); expect(x - 1, e1); expect(x, e2); expect(x + 1, e3); expect(x + 2, e4);
            bool flat = true;
            for (int k = 0; k < 3; ++k)
                flat &= std::fabs(e0[k] - e2[k]) < 0.02f && std::fabs(e1[k] - e2[k]) < 0.02f && std::fabs(e3[k] - e2[k]) < 0.02f &&
                        std::fabs(e4[k] - e2[k]) < 0.02f;
            // un valor a menos de una diezmilésima de un borde puede caer a un lado u otro según el
            // redondeo de cada GPU: esos se saltan (en el ensayo, el código 160 cae a -4,999 diafragmas)
            for (int q = -2; q <= 2 && flat; ++q) {
                float lo[3], hi[3];
                expectAt(x + q, 0.9997f, lo);
                expectAt(x + q, 1.0003f, hi);
                for (int k = 0; k < 3; ++k) flat &= std::fabs(lo[k] - e2[k]) < 0.02f && std::fabs(hi[k] - e2[k]) < 0.02f;
            }
            if (!flat) continue;
            float c[3];
            UyvyToRgb(buf.data(), RB, x, 200, c);
            double d = 0;
            for (int k = 0; k < 3; ++k) d = std::max(d, (double)std::fabs(c[k] - e2[k]));
            ++checked;
            if (d > 0.04) { ++bad; if (d > worst) { worst = d; worstX = x; } }
        }
        char what[220];
        snprintf(what, sizeof(what), "falso color en la GPU igual que en la CPU: %d de %d píxeles distintos (peor %.3f en x=%d)",
                 bad, checked, worst, worstX);
        st.Check(h >= 0 && checked > W / 2 && bad == 0, what);
        st.Check(IsColor(buf.data(), RB, 960, 800, 1, 0, 0), "falso color: un canal quemado sale en el color de quemado");
        // gris medio de LogC4 (código 308) en verde
        int xg = 0;
        while (xg < W - 1 && code(xg) < 308) ++xg;
        st.Check(IsColor(buf.data(), RB, xg, 200, 0.15f, 0.85f, 0.20f), "falso color: el gris medio de LogC4 sale verde");
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp->DestroyFalseColor(h);
        }
        {   // después del LUT: el falso color mide la imagen ya con el LUT (aquí uno que invierte: 1 - v), en IRE
            Lut3D inv;
            inv.size = 2;
            inv.rgb.resize(2 * 2 * 2 * 3);
            for (int bq = 0; bq < 2; ++bq)
                for (int gq = 0; gq < 2; ++gq)
                    for (int rq = 0; rq < 2; ++rq) {
                        float* o = &inv.rgb[((size_t)(bq * 4 + gq * 2 + rq)) * 3];
                        o[0] = 1.0f - rq; o[1] = 1.0f - gq; o[2] = 1.0f - bq;
                    }
            InputConfig v709;  // lo que mide después del LUT: vídeo, como Rec 709
            const FcBuilt b7 = FcBuild(FcBuiltinScales()[1], v709, nullptr);
            int hl = -1, hf = -1;
            {
                std::lock_guard<std::mutex> lk(g.gpu);
                hl = g.comp->CreateLut(inv, err);
                hf = g.comp->CreateFalseColor(b7, err);
                LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
                d.lut = hl;
                d.fc = hf;
                RenderOptions o;
                g.comp->Render({d}, o, buf.data(), RB);
                g.comp->DestroyFalseColor(hf);
                g.comp->DestroyLut(hl);
            }
            int okN = 0, badN = 0;
            for (int x = 8; x < W - 8; x += 37) {
                float e[3], lo3[3], hi3[3];
                auto at = [&](float k, float* o) {
                    const float v = 1.0f - half((code(x) - 64.0f) / 876.0f) * k;
                    const float c[3] = {v, v, v};
                    FcShade(b7, c, o);
                };
                at(1, e); at(0.99f, lo3); at(1.01f, hi3);
                bool flat = true;
                for (int k = 0; k < 3; ++k) flat &= std::fabs(lo3[k] - e[k]) < 0.02f && std::fabs(hi3[k] - e[k]) < 0.02f;
                if (!flat) continue;
                float c[3];
                UyvyToRgb(buf.data(), RB, x, 200, c);
                double dd = 0;
                for (int k = 0; k < 3; ++k) dd = std::max(dd, (double)std::fabs(c[k] - e[k]));
                if (dd > 0.04) ++badN; else ++okN;
            }
            snprintf(what, sizeof(what), "falso color después del LUT: mide la imagen con el LUT (%d bien, %d mal)", okN, badN);
            st.Check(hl >= 0 && hf >= 0 && okN > 20 && badN == 0, what);
        }
        {   // Scopes: con una imagen de un solo color, cada scope (todos sus modos) enciende justo donde dice ScopeMap
            const float col[3] = {0.6f, 0.3f, 0.2f};
            std::vector<uint8_t> flat((size_t)RBR * H);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    auto q = [&](float v) { return (uint32_t)std::lround(64 + v * 876); };
                    const uint32_t v = q(col[0]) << 20 | q(col[1]) << 10 | q(col[2]);
                    uint8_t* d = &flat[(size_t)y * RBR + (size_t)x * 4];
                    d[0] = (uint8_t)(v >> 24); d[1] = (uint8_t)(v >> 16); d[2] = (uint8_t)(v >> 8); d[3] = (uint8_t)v;
                }
            std::string bad;
            int tested = 0;
            for (int t = 0; t < kScopeTypes; ++t)
                for (int m = 0; m < ScopeModeCount(t); ++m) {
                    ScopeConfig sc;
                    sc.type = t;
                    sc.mode = m;
                    sc.grid = false;
                    sc.bg = 1;
                    const float crop[4] = {0, 0, 1, 1}, dest[4] = {0, 0, (float)W, (float)H};
                    LayerDraw d;
                    {
                        std::lock_guard<std::mutex> lk(g.gpu);
                        g.comp->UploadInput(15, flat.data(), W, H, RBR, false, 2);
                        d = ScopeLayerDraw(sc, 15, W, H, crop, 0, 0, dest, nullptr, -1, false);
                        RenderOptions o;
                        g.comp->Render({d}, o, buf.data(), RB);
                    }
                    auto bright = [&](float u, float v) {
                        const int cx = (int)(d.scope.plot[0] + u * d.scope.plot[2]), cy = (int)(d.scope.plot[1] + v * d.scope.plot[3]);
                        float best = 0;
                        for (int y = cy - 3; y <= cy + 3; ++y)
                            for (int x = cx - 3; x <= cx + 3; ++x) {
                                if (x < 0 || y < 0 || x >= W || y >= H) continue;
                                float c[3];
                                UyvyToRgb(buf.data(), RB, x, y, c);
                                best = std::max(best, std::max(c[0], std::max(c[1], c[2])));
                            }
                        return best;
                    };
                    bool ok = true;
                    std::vector<std::pair<float, float>> pts;
                    for (int ch = 0; ch < ScopeChannels(sc); ++ch) {
                        float u, v;
                        if (!ScopeMap(sc, col, ch, 0.5f, u, v)) continue;
                        pts.push_back({u, v});
                        ok = ok && bright(u, v) > 0.35f;
                    }
                    // y oscuro lejos de la traza (el Waveform pinta toda la fila: se mira en otra altura)
                    float du = 0.12f, dv = 0.12f;
                    for (auto& p2 : pts)
                        if ((t == kScopeWaveform ? std::fabs(p2.second - dv) : std::hypot(p2.first - du, p2.second - dv)) < 0.1f) { du = 0.88f; dv = 0.88f; }
                    ok = ok && bright(du, dv) < 0.1f;
                    ++tested;
                    if (!ok) bad += std::string(" ") + ScopeLabel(sc);
                }
            {   // girado 90° (monitor vertical) y en alta resolución: el punto del vectorscopio, girado con el scope
                ScopeConfig sc;
                sc.type = kScopeVector;
                sc.grid = false;
                sc.bg = 1;
                const float crop[4] = {0, 0, 1, 1}, dest[4] = {200, 100, 600, 800};
                LayerDraw d;
                {
                    std::lock_guard<std::mutex> lk(g.gpu);
                    d = ScopeLayerDraw(sc, 15, W, H, crop, 0, 90, dest, nullptr, -1, true);
                    RenderOptions o;
                    g.comp->Render({d}, o, buf.data(), RB);
                }
                float u, v;
                ScopeMap(sc, col, 0, 0.5f, u, v);
                // sin girar (localW x localH = 800 x 600): lx, ly; girado 90° horario: x = 600 - ly, y = lx
                const float lx = d.scope.plot[0] + u * d.scope.plot[2], ly = d.scope.plot[1] + v * d.scope.plot[3];
                const int ox = (int)(dest[0] + 600 - ly), oy = (int)(dest[1] + lx);
                float best = 0;
                for (int y = oy - 3; y <= oy + 3; ++y)
                    for (int x = ox - 3; x <= ox + 3; ++x) {
                        float c[3];
                        UyvyToRgb(buf.data(), RB, x, y, c);
                        best = std::max(best, std::max(c[0], std::max(c[1], c[2])));
                    }
                if (best < 0.35f || d.scope.localW != 800 || d.scope.accW < 400) bad += " girado/alta resolución";
            }
            snprintf(what, sizeof(what), "scopes en la GPU: la traza cae donde la calcula la CPU (%d scopes y modos, y girado)%s%s", tested,
                     bad.empty() ? "" : "; fallan:", bad.c_str());
            st.Check(bad.empty() && tested == 17, what);
        }
        {   // aviso fuera de rango: un blanco por encima de 940 sale rayado en magenta
            std::vector<uint8_t> hot((size_t)RBR * H);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const uint32_t v = 1000u << 20 | 1000u << 10 | 1000u;
                    uint8_t* d = &hot[(size_t)y * RBR + (size_t)x * 4];
                    d[0] = (uint8_t)(v >> 24); d[1] = (uint8_t)(v >> 16); d[2] = (uint8_t)(v >> 8); d[3] = (uint8_t)v;
                }
            {
                std::lock_guard<std::mutex> lk(g.gpu);
                g.comp->UploadInput(15, hot.data(), W, H, RBR, false, 2);
                LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
                d.scaler = 1;
                d.gamut = true;
                RenderOptions o;
                g.comp->Render({d}, o, buf.data(), RB);
            }
            float a[3], b[3];
            UyvyToRgb(buf.data(), RB, 400, 300, a);  // (400 + 300) / 6 = 116: raya
            UyvyToRgb(buf.data(), RB, 406, 300, b);  // 117: imagen
            snprintf(what, sizeof(what), "aviso fuera de rango: raya magenta (%.2f %.2f %.2f) junto a la imagen (%.2f %.2f %.2f)", a[0], a[1],
                     a[2], b[0], b[1], b[2]);
            st.Check(a[0] > 0.8f && a[1] < 0.25f && a[2] > 0.8f && b[1] > 0.8f, what);
        }
        // Medida del quemado sobre la misma imagen: el rojo apilado en 900
        const double mv = FcMeasureClip(in.data(), W, H, RBR, 2, false);
        snprintf(what, sizeof(what), "falso color: medir quemado encuentra el código %.0f (esperado 900)", mv * 876 + 64);
        st.Check(std::fabs(mv * 876 + 64 - 900) < 0.5, what);
        // Sensor saturado entero con el balance de blancos dejando cada canal en su código: R 1000, G 940, B 880
        for (int y = 0; y < H; ++y) {
            uint8_t* row = &in[(size_t)y * RBR];
            for (int x = 0; x < W; ++x) {
                const uint32_t v = 1000u << 20 | 940u << 10 | 880u;
                row[x * 4 + 0] = (uint8_t)(v >> 24); row[x * 4 + 1] = (uint8_t)(v >> 16); row[x * 4 + 2] = (uint8_t)(v >> 8); row[x * 4 + 3] = (uint8_t)v;
            }
        }
        double ch[3] = {0, 0, 0};
        const double mx = FcMeasureClip(in.data(), W, H, RBR, 2, false, ch);
        snprintf(what, sizeof(what), "falso color: quemado por canal R %.0f, G %.0f, B %.0f (esperado 1000, 940, 880), máx. %.0f",
                 ch[0] * 876 + 64, ch[1] * 876 + 64, ch[2] * 876 + 64, mx * 876 + 64);
        st.Check(std::fabs(ch[0] * 876 + 64 - 1000) < 0.5 && std::fabs(ch[1] * 876 + 64 - 940) < 0.5 &&
                     std::fabs(ch[2] * 876 + 64 - 880) < 0.5 && std::fabs(mx * 876 + 64 - 1000) < 0.5, what);
    }

    // Archivos como entrada: un DPX de 10 bits (los códigos tal cual) y un TIFF de 8 bits (a códigos de vídeo), leídos
    // con el decodificador de la plataforma (FFmpeg en Windows, ImageIO en Mac) y como entrada (conector de archivo).
    {
        const int w = 64, h = 32;
        std::string dpxPath = st.dir + "/prueba.dpx", tifPath = st.dir + "/prueba.tif";
        {   // DPX big-endian, RGB 10 bits método A: R 600, G 400, B 200
            std::vector<uint8_t> f(2048 + (size_t)w * h * 4, 0);
            auto be32 = [&](size_t o, uint32_t v) { f[o] = (uint8_t)(v >> 24); f[o + 1] = (uint8_t)(v >> 16); f[o + 2] = (uint8_t)(v >> 8); f[o + 3] = (uint8_t)v; };
            memcpy(f.data(), "SDPX", 4);
            be32(4, 2048);
            be32(772, w);
            be32(776, h);
            f[800] = 50; f[803] = 10; f[805] = 1;  // RGB, 10 bits, empaquetado método A
            for (int i = 0; i < w * h; ++i) be32(2048 + (size_t)i * 4, (600u << 22) | (400u << 12) | (200u << 2));
            if (FILE* o = plat::OpenFile(dpxPath, "wb")) { fwrite(f.data(), 1, f.size(), o); fclose(o); }
        }
        {   // TIFF sin comprimir, RGB 8 bits: 153, 102, 51
            std::vector<uint8_t> f;
            auto u16 = [&](uint16_t v) { f.push_back((uint8_t)v); f.push_back((uint8_t)(v >> 8)); };
            auto u32 = [&](uint32_t v) { u16((uint16_t)v); u16((uint16_t)(v >> 16)); };
            const uint32_t ifd = 8, nTags = 10, bpsOff = ifd + 2 + nTags * 12 + 4, dataOff = bpsOff + 6;
            f.insert(f.end(), {'I', 'I', 42, 0});
            u32(ifd);
            u16((uint16_t)nTags);
            auto tag = [&](uint16_t t, uint16_t type, uint32_t n, uint32_t v) { u16(t); u16(type); u32(n); u32(v); };
            tag(256, 4, 1, w); tag(257, 4, 1, h); tag(258, 3, 3, bpsOff); tag(259, 3, 1, 1); tag(262, 3, 1, 2);
            tag(273, 4, 1, dataOff); tag(277, 3, 1, 3); tag(278, 4, 1, h); tag(279, 4, 1, (uint32_t)(w * h * 3)); tag(284, 3, 1, 1);
            u32(0);
            u16(8); u16(8); u16(8);
            for (int i = 0; i < w * h; ++i) f.insert(f.end(), {153, 102, 51});
            if (FILE* o = plat::OpenFile(tifPath, "wb")) { fwrite(f.data(), 1, f.size(), o); fclose(o); }
        }
        auto r210At = [](const DecodedFrame& fr, int x, int y, int* c) {
            const uint8_t* p = &fr.data[(size_t)y * fr.rowBytes + (size_t)x * 4];
            const uint32_t v = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
            c[0] = (int)(v >> 20 & 1023); c[1] = (int)(v >> 10 & 1023); c[2] = (int)(v & 1023);
        };
        std::string err;
        DecodedFrame fr;
        int c[3] = {0, 0, 0};
        auto d1 = OpenMediaFile(dpxPath, err);
        const bool dpxOk = d1 && d1->IsStill() && d1->Next(fr) && fr.w == w && fr.h == h && fr.fmt == 2 &&
                           (r210At(fr, 5, 5, c), c[0] == 600 && c[1] == 400 && c[2] == 200);
        char what[200];
        snprintf(what, sizeof(what), "archivo DPX 10 bits: los códigos tal cual (R %d, G %d, B %d; esperado 600, 400, 200) %s", c[0], c[1],
                 c[2], err.c_str());
        st.Check(dpxOk, what);
        err.clear();
        c[0] = c[1] = c[2] = 0;
        auto d2 = OpenMediaFile(tifPath, err);
        // 153/255 = 0,6 -> 64 + 0,6 * 876 = 589,6; 102 -> 414,4; 51 -> 239,2
        const bool tifOk = d2 && d2->IsStill() && d2->Next(fr) && fr.w == w && fr.h == h && fr.fmt == 2 &&
                           (r210At(fr, 5, 5, c), std::abs(c[0] - 590) <= 1 && std::abs(c[1] - 414) <= 1 && std::abs(c[2] - 239) <= 1);
        snprintf(what, sizeof(what), "archivo TIFF 8 bits (%s): a códigos de vídeo R %d, G %d, B %d (esperado 590, 414, 239) %s",
                 d2 ? d2->Codec().c_str() : "-", c[0], c[1], c[2], err.c_str());
        st.Check(tifOk, what);
        // como entrada: el conector de archivo entrega la imagen como una captura
        std::unique_ptr<IConnector> con = CreateFileConnector(dpxPath);
        ICapture* cap = con->CreateCapture(0, "prueba", true);
        bool capOk = false;
        if (cap && cap->Start(err)) {
            for (int k = 0; k < 100 && !capOk; ++k) {
                cap->WithLatestFrame(0, [&](const uint8_t*, int fw, int fh, int, bool, int fmt) { capOk = fw == w && fh == h && fmt == 2; });
                if (!capOk) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            capOk = capOk && cap->GetStatus().signal && dynamic_cast<IFilePlayer*>(cap) && dynamic_cast<IFilePlayer*>(cap)->IsStill();
            cap->Stop();
        }
        if (cap) cap->Drop();
        st.Check(capOk && con->Id() == FileConnectorId(dpxPath) && con->Query().hasInput,
                 "archivo como entrada: el conector entrega la imagen como una captura con señal");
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
        const int srcId = src.id;
        const LayerConfig srcCopy = src;
        const size_t nb = B.layers.size();
        PasteClip(B);  // otro layout: al final de la lista (principio del vector), en la misma posición
        const LayerConfig& pb = B.layers.front();
        bool other = B.layers.size() == nb + 1 && pb.rotation == 90 && pb.cropMode == 2 && pb.crop[2] == 480 &&
                     pb.scale == "ampliacion" && pb.scaleCustom && std::fabs(pb.custom.sharpen - 0.3f) < 1e-4f &&
                     std::fabs(pb.cell[0] - srcCopy.cell[0]) < 1e-5f && pb.id == NextLayerId(B) - 1 && g.selLayer == 0;
        PasteClip(A);  // mismo layout: justo detrás de la original en la lista, desplazada
        const int ia = g.selLayer;
        const LayerConfig& pa = A.layers[ia];
        bool same = A.layers.size() == 3 && ia + 1 == LayerIndexById(A.layers, srcId) && std::fabs(pa.cell[0] - srcCopy.cell[0]) > 0.01f &&
                    pa.id != srcId;
        int otherId = -1;  // la otra capa original
        for (const LayerConfig& x : A.layers)
            if (x.id != srcId && x.id != pa.id) otherId = x.id;
        DuplicateLayer(A, LayerIndexById(A.layers, otherId));
        const int id2 = g.selLayer;
        bool dup = A.layers.size() == 4 && id2 + 1 == LayerIndexById(A.layers, otherId) && A.layers[id2].input == A.layers[id2 + 1].input &&
                   A.layers[id2].id != otherId;
        // con el reparto automático: la copia va al lado de su original en el mosaico y las ocultas no ocupan hueco
        LayoutConfig R;
        R.autoLayout = true;
        for (int k = 0; k < 3; ++k) { LayerConfig l; l.id = NextLayerId(R); R.layers.insert(R.layers.begin(), l); }
        TileLayers(R);  // lista 1, 2, 3
        DuplicateLayer(R, LayerIndexById(R.layers, 1));  // lista 1, copia, 2, 3 -> 2x2
        const LayerConfig& rc = R.layers[g.selLayer];
        const LayerConfig& r2 = R.layers[LayerIndexById(R.layers, 2)];
        bool tiled = R.layers.size() == 4 && std::fabs(rc.cell[0] - 0.5f) < 1e-5f && std::fabs(rc.cell[1]) < 1e-5f &&
                     std::fabs(r2.cell[0]) < 1e-5f && std::fabs(r2.cell[1] - 0.5f) < 1e-5f;
        R.layers[LayerIndexById(R.layers, 2)].hidden = true;  // 3 visibles: una fila de tres
        TileLayers(R);
        const LayerConfig& r3 = R.layers[LayerIndexById(R.layers, 3)];
        tiled = tiled && std::fabs(r3.cell[0] - 2.0f / 3) < 1e-5f && std::fabs(r3.cell[2] - 1.0f / 3) < 1e-5f;
        // capa nueva en un layout libre: al final de la lista
        LayoutConfig F;
        for (int k = 0; k < 2; ++k) { LayerConfig l; l.id = NextLayerId(F); F.layers.insert(F.layers.begin(), l); }
        F.autoLayout = false;
        const int ni = NewLayer(F, 0, -1, 0.5f, 0.5f);
        tiled = tiled && ni == 0 && !F.autoLayout;
        std::set<int> ids;
        for (auto& l : A.layers) ids.insert(l.id);
        st.Check(other && same && dup && tiled && ids.size() == A.layers.size(),
                 "copiar/pegar capa: a otro layout al final y en la misma posición; en el mismo, detrás de la original y desplazada; "
                 "duplicar; con reparto, al lado de la original; las ocultas no ocupan hueco; nueva al final; números únicos");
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
            g.comp->UploadInput(15, src.data(), W, H, W * 2, false, 0);
            RenderOptions o;
            g.comp->Render(ds, o, buf.data(), RB);  // calentar
            auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 3; ++i) g.comp->Render(ds, o, buf.data(), RB);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 3;
        }
        char what[160];
        snprintf(what, sizeof(what), "rendimiento: cuatro capas reducidas con nitidez, %.0f ms por fotograma (%s del equipo de pruebas)", ms, g.comp->ApiName());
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
            const std::string p = st.dir + "/" + name;
            if (FILE* f = plat::OpenFile(p, "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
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
        gKeepAllLuts = true;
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
            g.comp->UploadInput(15, in.data(), W, H, RBR, false, 2);
            std::vector<LayerDraw> ds;
            for (int q = 0; q < 4; ++q) {  // quad: la misma entrada con cuatro LUTs
                LayerDraw d{15, {(float)(q % 2) * W / 2, (float)(q / 2) * H / 2, (float)W / 2, (float)H / 2}, {0, 0, 1, 1}, {2, 2}, 0};
                d.lut = hs[q];
                ds.push_back(d);
            }
            RenderOptions o;
            g.comp->Render(ds, o, buf.data(), RB);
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
            g.comp->UploadInput(15, in.data(), W, H, RBR, false, 2);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            d.lut = hGam;
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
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
        gKeepAllLuts = false;
        {   // la biblioteca se queda en las 4 últimas elegidas (más las que usen las capas)
            for (const std::string& pp : {pId, pInv, pRed, pGray, pGam}) AddLut(pp);
            size_t unusedOld = 0;
            for (size_t k = 0; k + 4 < g.ui.luts.size(); ++k) unusedOld += !LutInUse(g.ui.luts[k].id);
            const bool last = !g.ui.luts.empty() && g.ui.luts.back().path == pGam;
            st.Check(unusedOld == 0 && last, "LUT: la lista guarda las 4 últimas elegidas y las que usan las capas");
            for (const std::string& pp : {pId, pInv, pRed, pGray, pGam})
                for (const LutEntry& e : std::vector<LutEntry>(g.ui.luts))
                    if (e.path == pp && !LutInUse(e.id)) RemoveLut(e.id);
        }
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
            g.comp->UploadInput(15, in.data(), W, H, W * 4, false, 3);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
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

        g.comp->SetOutputSize(W, H, false, e);
        auto white = [&](int code, bool full) {
            fill([&](int, int) { return code; });
            std::lock_guard<std::mutex> lk(g.gpu);
            g.comp->UploadInput(15, in.data(), W, H, RB10, false, 1, full);
            LayerDraw d{15, {0, 0, (float)W, (float)H}, {0, 0, 1, 1}, {1, 1}, 0};
            RenderOptions o;
            g.comp->Render({d}, o, buf.data(), RB);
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
        a.extWindows = {{a.layouts[0].name, true}, {a.layouts[1].name, false}};
        {   // subcapas: una leyenda anclada y un scope suelto en la capa de delante del primer layout
            LayoutConfig& L0 = a.layouts[0];
            L0.layers.back().fc = "rotato";
            LayerConfig lg, sc;
            lg.kind = 1; lg.parent = L0.layers.back().id; lg.id = NextLayerId(L0);
            lg.rel[0] = 0.1f; lg.rel[1] = 0.8f; lg.rel[2] = 0.8f; lg.rel[3] = 0.15f;
            L0.layers.push_back(lg);
            sc.kind = 2; sc.parent = lg.parent; sc.id = NextLayerId(L0); sc.anchored = false;
            sc.cell[0] = 0.6f; sc.cell[1] = 0.6f; sc.cell[2] = 0.3f; sc.cell[3] = 0.3f;
            L0.layers.push_back(sc);
            SyncSubLayers(L0);
        }
        std::string err2;
        bool ok = SaveConfig(p, a) && LoadConfig(p, b, err2);
        const ScalePreset* bu = ok ? FindScalePreset(b, "u1") : nullptr;
        const ScalePreset* ba = ok ? FindScalePreset(b, "ampliacion") : nullptr;
        bool same = ok && b.layouts.size() == a.layouts.size() && b.templates.size() == a.templates.size() &&
                    !b.layouts[1].layers[0].cropLock && b.layouts[0].saved.size() == a.layouts[0].saved.size() &&
                    bu && bu->name == "Zoom foco B-Cam" && bu->s.scaler == 2 && std::fabs(bu->s.sharpen - 0.35f) < 1e-3f &&
                    ba && ba->builtin && std::fabs(ba->s.sharpen - 0.25f) < 1e-3f && b.scalePresets.size() == a.scalePresets.size() && b.extWindows.size() == 2 &&
                    b.extWindows[0].layout == a.layouts[0].name && b.extWindows[0].open && !b.extWindows[1].open &&
                    b.extWindows[1].layout == a.layouts[1].name;
        for (size_t i = 0; same && i < a.layouts.size(); ++i) same = SameLayers(a.layouts[i].layers, b.layouts[i].layers);
        st.Check(same, ok ? "configuración: guardar y leer conserva layouts, plantillas, recortes, presets de escalado, subcapas y ventanas virtuales"
                          : ("configuración: error al leer: " + err2).c_str());
        {   // versión anterior: la leyenda era una capa con legendof=N y su propia celda: pasa a subcapa anclada en su sitio
            std::string txt, err3;
            if (FILE* f = plat::OpenFile(p, "rb")) {
                char bf[4096];
                size_t r;
                while ((r = fread(bf, 1, sizeof(bf), f)) > 0) txt.append(bf, r);
                fclose(f);
            }
            std::string old;
            std::istringstream ls(txt);
            std::string line;
            while (std::getline(ls, line)) {
                size_t q;
                if ((q = line.find(" parent=")) != std::string::npos) line.replace(q, 8, " legendof=");
                if ((q = line.find(" rel=")) != std::string::npos) line.erase(q, line.find(' ', q + 1) == std::string::npos ? std::string::npos : line.find(' ', q + 1) - q);
                old += line + "\n";
            }
            const std::string p2 = st.dir + "/config_antigua.ini";
            AppConfig c2;
            bool ok2 = WriteTextFile(p2, old) && LoadConfig(p2, c2, err3) && !c2.layouts.empty();
            const LayerConfig* leg = nullptr;
            if (ok2)
                for (const LayerConfig& x : c2.layouts[0].layers)
                    if (x.kind == 1 && x.parent) leg = &x;
            ok2 = ok2 && leg && leg->anchored && std::fabs(leg->rel[0] - 0.1f) < 1e-3f && std::fabs(leg->rel[3] - 0.15f) < 1e-3f;
            st.Check(ok2, ("configuración anterior: la leyenda (legendof) pasa a subcapa anclada en el mismo sitio " + err3).c_str());
        }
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
    {1600, 960, 1, 0, false, 0, true, true, -7, "k_falso_color.ppm"},
    {1600, 960, 1, 1, false, -1, true, true, -8, "l_scopes.ppm"},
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

// Programa principal, igual en todas las plataformas. Lo llama el main de cada una (PlatformWin.cpp,
// PlatformMac.mm) después de preparar el proceso.
int RotatoMain(int argc, char** argv) {
    SelfTest st;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--demo") g.demo = true;
        if (a == "--selftest" && i + 1 < argc) { st.dir = argv[++i]; g.demo = true; }
    }
    if (st.dir.empty() && !g.demo) { AjaLog("arranque"); plat::StartGuardian(); }
    if (!st.dir.empty()) {
        plat::MakeDir(st.dir);
        st.log = plat::OpenFile(st.dir + "/resultado.txt", "w");
        if (!st.log) return 3;
        plat::SetNoDialogs(true);
    }

    // ---- configuración
    g.cfgPath = plat::ConfigPath(g.demo ? "rotato_demo.ini" : "rotato.ini");
    std::string err;
    if (!LoadConfig(g.cfgPath, g.ui, err) || !st.dir.empty()) {
        g.ui = AppConfig();
        g.ui.layouts = DefaultLayouts();
        EnsureScalePresets(g.ui);
        FcEnsureScales(g.ui);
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
    // carpetas propias dentro de la de ajustes: LUTs del usuario y escalas de falso color
    plat::MakeDir(UserLutFolder());
    if (!g.demo && st.dir.empty()) {
        MigrateFcFolder();
        SyncBundledLuts(plat::BundledPath("LUTs"), UserLutFolder());
    }
    plat::MakeDir(FcFolder());
    if (!g.demo && st.dir.empty()) LoadFcFolder();
    for (auto& L : g.ui.layouts) L.uid = g.nextUid++;
    g.uiLayout = std::clamp(g.ui.startLayout, 0, (int)g.ui.layouts.size() - 1);
    g.forceTab = g.uiLayout;

    // ---- GPU
    g.comp = CreateCompositor();
    if (!g.comp->Init(err)) {
        if (st.log) { fprintf(st.log, "FALLO  GPU: %s\n", err.c_str()); fclose(st.log); return 2; }
        plat::ShowError("No se pudo iniciar la GPU: " + err);
        return 1;
    }
    if (st.log) st.Check(true, (std::string(g.comp->ApiName()) + " iniciado y shaders compilados").c_str());
    g.comp->SetOutputSize(1920, 1080, g.ui.output.tenBit, err);

    // ---- ventana e ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    int w0 = st.log ? kScenes[0].w : 1600, h0 = st.log ? kScenes[0].h : 940;
    if (!plat::CreateMainWindow(w0, h0, !st.log, *g.comp, err)) {
        if (st.log) { fprintf(st.log, "FALLO  no se pudo crear la ventana: %s\n", err.c_str()); fclose(st.log); return 2; }
        plat::ShowError("No se pudo crear la ventana: " + err);
        return 1;
    }
    g.dpi = plat::WindowDpi();
    ApplyStyle(g.dpi);
    BuildFonts(g.dpi);

    // ---- conectores
    g.conns.reserve(256);  // los de archivo se añaden en marcha: así el vector no se realoja mientras lo lee el render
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
    for (auto& [s, ic] : g.ui.inputs)  // entradas de archivo: su conector
        if (IsFileConnectorId(ic.conn)) EnsureFileConnector(FileConnectorPath(ic.conn));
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
        if (!plat::PumpEvents()) break;
        if (float d = plat::TakeDpiChange(); d > 0) gNewDpi = d;

        auto todo = std::move(g.pending);
        g.pending.clear();
        for (auto& f : todo) f();
        {   // archivos soltados: una entrada cada uno; sobre el lienzo, además una capa con él donde se suelta
            std::vector<std::string> files;
            float dx, dy;
            if (plat::TakeDroppedFiles(files, dx, dy)) {
                const bool onCanvas = dx >= g.canvas[0] && dy >= g.canvas[1] && dx < g.canvas[0] + g.canvas[2] &&
                                      dy < g.canvas[1] + g.canvas[3] && g.canvas[2] > 0;
                int n = 0;
                for (const std::string& f : files) {
                    const int s = AddFileInput(f);
                    LayoutConfig* L = CurrentLayout();
                    if (s < 0 || !onCanvas || !L) continue;
                    NewLayer(*L, s, -1, (dx - g.canvas[0]) / g.canvas[2] + 0.03f * n, (dy - g.canvas[1]) / g.canvas[3] + 0.03f * n);
                    ++n;
                }
                MarkDirty();
            }
        }

        // Autoprueba: preparar la escena
        if (st.log && frameNo % 30 == 0 && scene < kSceneCount) {
            const Scene& sc = kScenes[scene];
            plat::SetWindowSize(sc.w, sc.h);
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
            g.scaleEditOpen = sc.edit == -5;              // ajustes de escalado de la capa
            g.scrollRightEnd = sc.edit == -5;
            g.fcEditOpen = false;
            if (sc.edit == -8) {  // scopes: la capa a toda la salida con un Waveform y un Vectorscopio
                LayoutConfig& L = g.ui.layouts[sc.layout];
                LayerConfig& l = L.layers[sc.sel];
                l.cell[0] = l.cell[1] = 0; l.cell[2] = l.cell[3] = 1;
                const int pid = l.id;
                (void)pid;
                const int inSel = l.input;  // 'l' deja de valer al añadir capas
                for (int t : {kScopeWaveform, kScopeVector}) {  // capas de scope de la misma entrada, encima de la imagen
                    LayerConfig s2;
                    s2.kind = 2;
                    s2.input = inSel;
                    s2.scope.type = t;
                    if (t == kScopeWaveform) { s2.cell[0] = 0.02f; s2.cell[1] = 0.5f; s2.cell[2] = 0.5f; s2.cell[3] = 0.47f; }
                    else { s2.cell[0] = 0.62f; s2.cell[1] = 0.42f; s2.cell[2] = 0.33f; s2.cell[3] = 0.55f; }
                    s2.id = NextLayerId(L);
                    L.layers.push_back(s2);
                }
                g.selLayer = (int)L.layers.size() - 2;  // el Waveform, con sus opciones a la vista
                SyncSubLayers(L);
                g.scrollRightEnd = true;
            }
            if (sc.edit == -7) {  // falso color: entrada 1 en LogC4, capa en falso color y el editor abierto
                g.ui.inputs[0].curve = kCurveLogC4;
                g.ui.inputs[0].ei = 800;
                g.ui.layouts[sc.layout].layers[sc.sel].fc = "rotato";
                LayerConfig lg;  // y la leyenda como subcapa, abajo
                lg.kind = 1;
                lg.parent = g.ui.layouts[sc.layout].layers[sc.sel].id;
                lg.rel[0] = 0.05f; lg.rel[1] = 0.88f; lg.rel[2] = 0.9f; lg.rel[3] = 0.1f;
                lg.id = NextLayerId(g.ui.layouts[sc.layout]);
                g.ui.layouts[sc.layout].layers.push_back(lg);
                SyncSubLayers(g.ui.layouts[sc.layout]);
                g.editing.insert(0);
                FcOpenEditor("rotato", 0, g.ui.layouts[sc.layout].layers[sc.sel].id);
                g.fcSel = 10;
            }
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

        static float raster = plat::FontRasterScale();
        if (gNewDpi > 0) {
            if (std::fabs(gNewDpi - g.dpi) > 0.01f || plat::FontRasterScale() != raster) {  // otra escala u otra pantalla
                raster = plat::FontRasterScale();
                g.dpi = gNewDpi;
                ApplyUiScale(g.dpi);
                plat::InvalidateFontTexture();  // la textura de las fuentes se rehace en el siguiente fotograma
            }
            gNewDpi = 0;
        }
        plat::BeginFrame(g.gpu);
        ImGui::NewFrame();
        std::vector<void*> refs;

        if (!io.WantTextInput) {
            for (int k = 0; k < 9; ++k)
                if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + k), false) && k < (int)g.ui.layouts.size()) SelectLayout(k);
            LayoutConfig* L = CurrentLayout();
            if (L && g.selLayer >= 0 && g.selLayer < (int)L->layers.size() &&
                (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)))
                DeleteLayer(*L, g.selLayer);
            // Espacio: reproducir o pausar el archivo de la capa seleccionada (o de la capa de su subcapa)
            if (L && g.selLayer >= 0 && g.selLayer < (int)L->layers.size() && ImGui::IsKeyPressed(ImGuiKey_Space, false)) {
                const LayerConfig& sl = L->layers[g.selLayer];
                const int oi = sl.parent ? LayerIndexById(L->layers, sl.parent) : g.selLayer;
                auto it = oi >= 0 ? g.ui.inputs.find(L->layers[oi].input) : g.ui.inputs.end();
                if (it != g.ui.inputs.end() && IsFileConnectorId(it->second.conn) && it->second.device >= 0 &&
                    it->second.device < (int)g.conns.size() && g.conns[it->second.device].cap)
                    if (IFilePlayer* pl = dynamic_cast<IFilePlayer*>(g.conns[it->second.device].cap)) pl->SetPlaying(!pl->Playing());
            }
            if (g.soloId && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g.soloId = 0;  // salir del modo solo
            // Flechas arriba y abajo: la capa anterior o siguiente de la lista
            if (L && !L->layers.empty() && (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow))) {
                const std::vector<int> rows = ListOrder(*L);
                int at = -1;
                for (int k = 0; k < (int)rows.size(); ++k)
                    if (rows[k] == g.selLayer) at = k;
                const int nx = at < 0 ? 0 : std::clamp(at + (ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? -1 : 1), 0, (int)rows.size() - 1);
                g.selLayer = rows[nx];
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
        AutoLatency();
        PerfLog();
        StatusBar();
        ImGui::End();
        FalseColorEditor();
        // ventana externa: abrirla, cerrarla y componer su layout (no en la autoprueba)
        if (!st.log) {
            for (int i = 0; i < plat::kExtWindows; ++i) {
                const bool want = i < (int)g.ui.extWindows.size() && g.ui.extWindows[i].open;
                const std::string title =
                    want ? "Rotato · Ventana " + std::to_string(i + 1) + " · " + g.ui.extWindows[i].layout : std::string();
                if (want && (!g.extShown[i] || title != g.extTitle[i])) {
                    g.extShown[i] = plat::ExtWindowOpen(i, title.c_str());
                    g.extTitle[i] = title;
                } else if (!want && g.extShown[i]) {
                    plat::ExtWindowClose(i);
                    g.extShown[i] = false;
                } else if (g.extShown[i] && !plat::ExtWindowIsOpen(i)) {  // cerrada desde la propia ventana
                    g.extShown[i] = false;
                    g.ui.extWindows[i].open = false;
                    MarkDirty();
                }
                if (g.extShown[i]) RenderExtWindow(i);
            }
        }

        ImGui::Render();
        {
            ++frameNo;
            const bool shot = st.log && frameNo % 30 == 29 && scene < kSceneCount;
            plat::EndFrame(g.gpu, shot ? st.dir + "/" + kScenes[scene].file : std::string());
            if (shot) {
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
        }
        {
            std::lock_guard<std::mutex> lk(g.gpu);
            for (auto* r : refs) g.comp->ReleaseTexture(r);
        }
    }

    // ---- cierre
    if (!st.log) Save();
    StopOutput();
    for (int c = 0; c < (int)g.conns.size(); ++c) CloseCapture(c);
    plat::DestroyMainWindow();
    ImGui::DestroyContext();
    g.conns.clear();
    g.devs.clear();
    g.comp.reset();
    if (st.log) {
        fprintf(st.log, "%s\n", st.fails ? "RESULTADO: HAY FALLOS" : "RESULTADO: TODO CORRECTO");
        fclose(st.log);
        return st.fails ? 2 : 0;
    }
    return 0;
}

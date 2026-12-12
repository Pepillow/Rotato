// Rotato: multiview por software para tarjetas DeckLink.
// Interfaz gráfica (Dear ImGui + Direct3D 11) sobre el mismo motor de captura,
// composición en GPU y salida SDI.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "Compositor.h"
#include "Config.h"
#include "DeckLinkIO.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ============================================================ formatos
static const struct { const char* name; BMDDisplayMode mode; } kModes[] = {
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

// Equivalente en 1080 de un modo UHD (para tarjetas de salida que no llegan a 4K).
static BMDDisplayMode HdEquivalent(BMDDisplayMode m) {
    switch (m) {
        case bmdMode4K2160p2398: return bmdModeHD1080p2398;
        case bmdMode4K2160p24: return bmdModeHD1080p24;
        case bmdMode4K2160p25: return bmdModeHD1080p25;
        case bmdMode4K2160p2997: return bmdModeHD1080p2997;
        case bmdMode4K2160p30: return bmdModeHD1080p30;
        case bmdMode4K2160p50: return bmdModeHD1080p50;
        case bmdMode4K2160p5994: return bmdModeHD1080p5994;
        case bmdMode4K2160p60: return bmdModeHD1080p6000;
        default: return m;
    }
}

static std::string ExeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    size_t k = s.find_last_of("\\/");
    return k == std::string::npos ? "" : s.substr(0, k + 1);
}

static double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static ImTextureID Tex(ID3D11ShaderResourceView* srv) { return (ImTextureID)(intptr_t)srv; }

// ============================================================ estado
struct App {
    // Bloqueos: 'state' protege cfg/layout/inputs (lo lee el hilo de salida);
    // 'gpu' protege el contexto Direct3D, compartido por salida e interfaz.
    std::mutex state, gpu;
    AppConfig cfg;              // copia que usa el render
    int layout = 0;
    std::map<int, InputDevice*> inputs;
    std::map<int, uint64_t> seqs;  // solo bajo 'gpu'

    AppConfig ui;               // copia que edita la interfaz
    int uiLayout = 0;
    std::string cfgPath;

    Compositor comp;
    std::vector<IDeckLink*> devs;
    std::vector<DeviceInfo> info;
    double infoTime = 0;
    std::map<int, std::string> inputErr;

    OutputDevice* out = nullptr;
    std::string outErr;
    BMDDisplayMode outMode = bmdModeUnknown;
    std::string outModeName;
    double outFps = 0;

    std::vector<std::function<void()>> pending;  // acciones que paran/arrancan dispositivos
    bool dirty = false;
    double dirtyTime = 0;

    int selLayer = -1;
    bool snap = true;
    bool editCrop = false;

    std::string driverVer;       // versión de Desktop Video instalada
    bool demo = false;           // entradas de prueba generadas (sin tarjeta)
    bool demoUploaded = false;
} g;

// Carta de prueba UYVY: degradado de color distinto por entrada, bloque rojo arriba
// a la izquierda, verde arriba a la derecha, flecha blanca hacia arriba y tantas
// barras abajo como el número de la entrada (para reconocerlas en la vista previa).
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

// Render de un fotograma: lo llama el hilo de la tarjeta (con salida) o la interfaz (sin salida).
static void RenderFrame(uint8_t* dst, int rowBytes) {
    std::vector<std::pair<int, InputDevice*>> ins;
    std::vector<LayerConfig> layers;
    std::map<int, InputConfig> inCfg;
    RenderOptions opt;
    {
        std::lock_guard<std::mutex> lk(g.state);
        for (auto& [id, in] : g.inputs) { in->AddRef(); ins.push_back({id, in}); }
        if (g.layout >= 0 && g.layout < (int)g.cfg.layouts.size()) layers = g.cfg.layouts[g.layout].layers;
        inCfg = g.cfg.inputs;
        opt.sharpen = g.cfg.output.sharpen;
        opt.scaler = g.cfg.output.scaler;
        opt.antiRing = g.cfg.output.antiRing;
    }
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        if (g.demo && !g.demoUploaded) {
            for (int k = 0; k < 3; ++k) {
                auto pat = MakePattern(k, 1920, 1080);
                g.comp.UploadInput(k, pat.data(), 1920, 1080, 1920 * 2, false);
            }
            g.demoUploaded = true;
        }
        for (auto& [id, in] : ins) {
            g.seqs[id] = in->WithLatestFrame(g.seqs[id], [&](const uint8_t* p, int w, int h, int rb, bool il) {
                g.comp.UploadInput(id, p, w, h, rb, il);
            });
        }
        std::vector<LayerDraw> draws;
        const int ow = g.comp.OutputWidth(), oh = g.comp.OutputHeight();
        for (const LayerConfig& l : layers) {
            bool active = g.demo && l.input >= 0 && l.input < 3;
            for (auto& p : ins) active |= p.first == l.input;
            int sw, sh;
            g.comp.InputSize(l.input, sw, sh);
            LayerPlacement pl;
            if (!active || !sw || !PlaceLayer(l, inCfg[l.input], sw, sh, ow, oh, pl)) continue;
            LayerDraw d;
            d.slot = l.input;
            memcpy(d.dest, pl.dest, sizeof(d.dest));
            memcpy(d.crop, pl.crop, sizeof(d.crop));
            d.kscale[0] = pl.kscale[0];
            d.kscale[1] = pl.kscale[1];
            d.rotation = pl.rotation;
            draws.push_back(d);
        }
        g.comp.Render(draws, opt, dst, rowBytes);
    }
    for (auto& p : ins) p.second->Release();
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

static void Save() {
    g.ui.startLayout = g.uiLayout;
    SaveConfig(g.cfgPath, g.ui);
    g.dirty = false;
}

// ============================================================ dispositivos
static int InputIdForDevice(int dev) {
    for (auto& [id, ic] : g.ui.inputs)
        if (ic.device == dev) return id;
    return -1;
}

static bool InputActive(int id) { return g.inputs.count(id) != 0 || (g.demo && id >= 0 && id < 3); }

static void OpenInput(int id) {
    InputConfig& ic = g.ui.inputs[id];
    if (ic.device < 0 || ic.device >= (int)g.devs.size()) return;
    auto* in = new InputDevice(id, g.devs[ic.device], ic.name);
    std::string err;
    if (!in->Start(err)) {
        g.inputErr[id] = err;
        in->Release();
        return;
    }
    g.inputErr.erase(id);
    std::lock_guard<std::mutex> lk(g.state);
    g.inputs[id] = in;
}

static void CloseInput(int id) {
    InputDevice* in = nullptr;
    {
        std::lock_guard<std::mutex> lk(g.state);
        auto it = g.inputs.find(id);
        if (it == g.inputs.end()) return;
        in = it->second;
        g.inputs.erase(it);
    }
    in->Stop();
    in->Release();
}

static void AddInputForDevice(int dev) {
    int id = InputIdForDevice(dev);
    if (id < 0) {
        id = 0;
        while (g.ui.inputs.count(id)) ++id;
        InputConfig ic;
        ic.device = dev;
        ic.name = std::string("Cam ") + (char)('A' + (id % 26));
        g.ui.inputs[id] = ic;
    }
    MarkDirty();
    OpenInput(id);
}

static void RemoveInputForDevice(int dev) {
    int id = InputIdForDevice(dev);
    if (id < 0) return;
    CloseInput(id);
    g.inputErr.erase(id);
    g.ui.inputs.erase(id);
    MarkDirty();
}

static void StopOutput() {
    if (!g.out) return;
    g.out->Stop();
    g.out->Release();
    g.out = nullptr;
}

static BMDDisplayMode AutoMode() {
    for (auto& [id, in] : g.inputs) {
        auto s = in->GetStatus();
        if (s.signal && s.mode != bmdModeUnknown) return s.mode;
    }
    return bmdModeHD1080p25;
}

static void StartOutput() {
    StopOutput();
    g.outErr.clear();
    g.outMode = bmdModeUnknown;
    int dev = g.ui.output.device;
    if (dev < 0 || dev >= (int)g.devs.size()) return;

    BMDDisplayMode mode = bmdModeUnknown;
    if (g.ui.output.mode == "auto") mode = AutoMode();
    else
        for (auto& m : kModes)
            if (g.ui.output.mode == m.name) mode = m.mode;
    if (mode == bmdModeUnknown) mode = bmdModeHD1080p25;

    int w = 0, h = 0;
    BMDTimeValue du = 0;
    BMDTimeScale sc = 0;
    std::string name;
    if (!ModeInfo(g.devs[dev], true, mode, w, h, du, sc, name)) {
        BMDDisplayMode hd = HdEquivalent(mode);  // p. ej. entrada 4K y salida 3G
        if (hd == mode || !ModeInfo(g.devs[dev], true, hd, w, h, du, sc, name)) {
            g.outErr = "Esta salida no admite el formato elegido.";
            return;
        }
        mode = hd;
    }
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        std::string e;
        g.comp.SetOutputSize(w, h, e);
    }
    auto* o = new OutputDevice(g.devs[dev]);
    std::string err;
    if (!o->Start(mode, g.ui.output.preroll, RenderFrame, err)) {
        o->Stop();
        o->Release();
        g.outErr = err;
        return;
    }
    g.out = o;
    g.outMode = mode;
    g.outModeName = name;
    g.outFps = du ? (double)sc / du : 0;
}

static void RefreshInfo() {
    g.info.resize(g.devs.size());
    for (size_t i = 0; i < g.devs.size(); ++i) g.info[i] = QueryDeviceInfo(g.devs[i]);
    g.infoTime = Now();
}

// ============================================================ interfaz
static const ImU32 kLayerCol[] = {IM_COL32(80, 200, 255, 255), IM_COL32(255, 170, 60, 255),
                                  IM_COL32(120, 230, 120, 255), IM_COL32(240, 100, 200, 255),
                                  IM_COL32(250, 230, 90, 255),  IM_COL32(170, 140, 255, 255)};

static std::string InputLabel(int id) {
    auto it = g.ui.inputs.find(id);
    if (it == g.ui.inputs.end()) return "Entrada " + std::to_string(id) + " (sin asignar)";
    return it->second.name.empty() ? "Entrada " + std::to_string(id) : it->second.name;
}

static void InputSizeOrDefault(int id, int& w, int& h) {
    std::lock_guard<std::mutex> lk(g.gpu);
    g.comp.InputSize(id, w, h);
    if (!w) { w = 1920; h = 1080; }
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

static void DevicesPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    if (g.demo) {
        ImGui::SeparatorText("Modo demo: entradas de prueba");
        for (int k = 0; k < 3; ++k) {
            ImGui::Text("%s", InputLabel(k).c_str());
            ID3D11ShaderResourceView* srv = nullptr;
            {
                std::lock_guard<std::mutex> lk(g.gpu);
                srv = g.comp.InputSRV(k);
                if (srv) { srv->AddRef(); refs.push_back(srv); }
            }
            if (srv) {
                float tw = ImGui::GetContentRegionAvail().x;
                ImGui::Image(Tex(srv), ImVec2(tw, tw * 9 / 16));
            }
        }
    }
    ImGui::SeparatorText("Tarjetas y conectores");
    if (!g.driverVer.empty()) {
        int a = 0, b = 0;
        sscanf(g.driverVer.c_str(), "%d.%d", &a, &b);
        ImGui::TextDisabled("Desktop Video %s", g.driverVer.c_str());
        if (a < 14 || (a == 14 && b < 3))
            ImGui::TextColored(ImVec4(1, .45f, .45f, 1), "Rotato necesita Desktop Video 14.3 o posterior.");
    }
    if (g.devs.empty()) {
        ImGui::TextWrapped("No se ha encontrado ninguna tarjeta DeckLink. Comprueba que los drivers Desktop Video están instalados.");
        return;
    }
    std::string lastModel;
    for (size_t i = 0; i < g.devs.size(); ++i) {
        const DeviceInfo& d = g.info[i];
        ImGui::PushID((int)i);
        if (d.model != lastModel) {
            ImGui::Spacing();
            ImGui::TextDisabled("%s%s%s", d.model.c_str(), d.profile.empty() ? "" : "  |  perfil: ", d.profile.c_str());
            lastModel = d.model;
        }
        ImGui::BeginGroup();
        ImGui::Text("%s", d.name.c_str());

        int inId = InputIdForDevice((int)i);
        bool isIn = inId >= 0;
        bool isOut = g.ui.output.device == (int)i;
        bool halfDuplex = d.duplex == "half duplex";

        // Estado
        if (!d.active) {
            ImGui::TextColored(ImVec4(.6f, .6f, .6f, 1), "Inactivo con el perfil actual");
        } else if (isIn && g.inputs.count(inId)) {
            auto s = g.inputs[inId]->GetStatus();
            if (s.signal)
                ImGui::TextColored(ImVec4(.4f, .9f, .4f, 1), "Entrada: %s  TC %s%s", s.modeName.c_str(),
                                   s.timecode.c_str(), s.interlaced ? "  (entrelazado)" : "");
            else
                ImGui::TextColored(ImVec4(.95f, .75f, .3f, 1), "Entrada: sin señal");
            if (s.signal && g.out && std::fabs(s.fps - g.outFps) > 0.01)
                ImGui::TextColored(ImVec4(.95f, .75f, .3f, 1), "Cadencia distinta a la salida");
        } else if (isIn && g.inputErr.count(inId)) {
            ImGui::TextColored(ImVec4(1, .45f, .45f, 1), "No se pudo abrir: %s", g.inputErr[inId].c_str());
        } else if (!isOut && (d.busyCapture || d.busyPlayback)) {
            ImGui::TextColored(ImVec4(1, .6f, .3f, 1), "En uso por otro programa (%s)",
                               d.busyCapture ? "captura" : "salida");
        } else if (!isIn && !isOut) {
            if (!d.statusOk)
                ImGui::TextDisabled("Libre (la tarjeta no informa de su estado)");
            else if (d.signalKnown && d.hasInput)
                ImGui::TextDisabled("Libre  |  %s", d.signalLocked
                                                       ? (d.detectedMode.empty() ? "hay señal" : ("señal " + d.detectedMode).c_str())
                                                       : "sin señal");
            else
                ImGui::TextDisabled("Libre");
        }
        if (isOut) {
            if (g.out)
                ImGui::TextColored(ImVec4(.4f, .8f, 1, 1), "Salida: %s", g.outModeName.c_str());
            else if (!g.outErr.empty())
                ImGui::TextColored(ImVec4(1, .45f, .45f, 1), "Salida: %s", g.outErr.c_str());
        }

        // Asignación
        if (d.hasInput) {
            bool v = isIn;
            ImGui::BeginDisabled(!d.active || (halfDuplex && isOut));
            if (ImGui::Checkbox("Entrada", &v)) {
                int dev = (int)i;
                if (v) g.pending.push_back([dev] { AddInputForDevice(dev); });
                else g.pending.push_back([dev] { RemoveInputForDevice(dev); });
            }
            ImGui::EndDisabled();
            if (d.hasOutput) ImGui::SameLine();
        }
        if (d.hasOutput) {
            bool v = isOut;
            ImGui::BeginDisabled(!d.active || (halfDuplex && isIn));
            if (ImGui::Checkbox("Salida", &v)) {
                g.ui.output.device = v ? (int)i : -1;
                MarkDirty();
                g.pending.push_back([] { StartOutput(); });
            }
            ImGui::EndDisabled();
        }
        if (isIn) {
            ImGui::SameLine();
            if (g.inputs.count(inId) || g.inputErr.count(inId)) {
                if (g.inputErr.count(inId) && ImGui::SmallButton("Reintentar"))
                    g.pending.push_back([inId] { OpenInput(inId); });
            }
            InputConfig& ic = g.ui.inputs[inId];
            char buf[64];
            snprintf(buf, sizeof(buf), "%s", ic.name.c_str());
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputText("##nombre", buf, sizeof(buf))) {
                std::string n = buf;
                n.erase(std::remove_if(n.begin(), n.end(), [](char c) { return c == ';' || c == '#'; }), n.end());
                ic.name = n;
                MarkDirty();
            }
            // Miniatura
            ID3D11ShaderResourceView* srv = nullptr;
            int w = 0, h = 0;
            {
                std::lock_guard<std::mutex> lk(g.gpu);
                srv = g.inputs.count(inId) ? g.comp.InputSRV(inId) : nullptr;
                g.comp.InputSize(inId, w, h);
                if (srv) { srv->AddRef(); refs.push_back(srv); }
            }
            if (srv && w > 0) {
                float tw = ImGui::GetContentRegionAvail().x;
                ImGui::Image(Tex(srv), ImVec2(tw, tw * h / w));
            }
        }
        ImGui::EndGroup();
        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::TextWrapped("Solo se usan los conectores que marques; el resto queda libre para otros programas. "
                       "La imagen en miniatura aparece al marcar un conector como Entrada.");
}

// Editor visual de la salida: arrastrar para mover, esquinas/bordes para redimensionar.
static void OutputPanel(std::vector<ID3D11ShaderResourceView*>& refs) {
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
    avail.y -= ImGui::GetFrameHeightWithSpacing() * 2;
    float s = std::min(avail.x / ow, avail.y / oh);
    ImVec2 size(ow * s, oh * s);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    p0.x += (avail.x - size.x) * 0.5f;
    ImGui::SetCursorScreenPos(p0);
    ImGui::Image(Tex(srv), size);
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##lienzo", size);
    bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRect(p0, ImVec2(p0.x + size.x, p0.y + size.y), IM_COL32(90, 90, 90, 255));

    LayoutConfig* L = CurrentLayout();
    if (!L) return;
    if (g.selLayer >= (int)L->layers.size()) g.selLayer = -1;

    auto cellRect = [&](const LayerConfig& l, ImVec2& a, ImVec2& b) {
        a = ImVec2(p0.x + l.cell[0] * size.x, p0.y + l.cell[1] * size.y);
        b = ImVec2(a.x + l.cell[2] * size.x, a.y + l.cell[3] * size.y);
    };
    ImVec2 m = ImGui::GetMousePos();

    // Dibujo de capas
    for (int i = 0; i < (int)L->layers.size(); ++i) {
        const LayerConfig& l = L->layers[i];
        ImU32 col = kLayerCol[i % 6];
        ImVec2 a, b;
        cellRect(l, a, b);
        int sw, sh;
        InputSizeOrDefault(l.input, sw, sh);
        LayerPlacement pl;
        if (PlaceLayer(l, g.ui.inputs.count(l.input) ? g.ui.inputs[l.input] : InputConfig(), sw, sh, ow, oh, pl)) {
            ImVec2 da(p0.x + pl.dest[0] * s, p0.y + pl.dest[1] * s);
            ImVec2 db(da.x + pl.dest[2] * s, da.y + pl.dest[3] * s);
            dl->AddRect(da, db, (col & 0x00FFFFFF) | 0x60000000);
        }
        bool sel = i == g.selLayer;
        dl->AddRect(a, b, sel ? col : (col & 0x00FFFFFF) | 0xA0000000, 0, 0, sel ? 3.0f : 1.0f);
        char lab[96];
        snprintf(lab, sizeof(lab), "%d  %s%s", i + 1, InputLabel(l.input).c_str(),
                 l.rotation ? ("  " + std::to_string(l.rotation) + "°").c_str() : "");
        dl->AddRectFilled(ImVec2(a.x + 2, a.y + 2), ImVec2(a.x + 8 + ImGui::CalcTextSize(lab).x, a.y + 6 + ImGui::GetTextLineHeight()),
                          IM_COL32(0, 0, 0, 160));
        dl->AddText(ImVec2(a.x + 5, a.y + 4), col, lab);
        if (sel) {
            for (float hx : {a.x, (a.x + b.x) / 2, b.x})
                for (float hy : {a.y, (a.y + b.y) / 2, b.y})
                    if (!(hx == (a.x + b.x) / 2 && hy == (a.y + b.y) / 2))
                        dl->AddRectFilled(ImVec2(hx - 4, hy - 4), ImVec2(hx + 4, hy + 4), col);
        }
    }

    // Interacción
    static int dragMode = 0;  // bit 1 izq, 2 dcha, 4 arriba, 8 abajo, 16 mover
    static float startCell[4];
    static ImVec2 startMouse;
    auto edgeMask = [&](const LayerConfig& l) {
        ImVec2 a, b;
        cellRect(l, a, b);
        const float t = 7;
        if (m.x < a.x - t || m.x > b.x + t || m.y < a.y - t || m.y > b.y + t) return 0;
        int e = 0;
        if (std::fabs(m.x - a.x) < t) e |= 1;
        if (std::fabs(m.x - b.x) < t) e |= 2;
        if (std::fabs(m.y - a.y) < t) e |= 4;
        if (std::fabs(m.y - b.y) < t) e |= 8;
        if (!e && m.x > a.x && m.x < b.x && m.y > a.y && m.y < b.y) e = 16;
        return e;
    };
    if (hovered && g.selLayer >= 0 && !active) {
        int e = edgeMask(L->layers[g.selLayer]);
        if ((e & 3) && (e & 12)) ImGui::SetMouseCursor(((e & 1) != 0) == ((e & 4) != 0) ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
        else if (e & 3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (e & 12) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        else if (e & 16) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        dragMode = 0;
        if (g.selLayer >= 0) dragMode = edgeMask(L->layers[g.selLayer]);
        if (!dragMode) {  // seleccionar la capa de arriba bajo el ratón
            g.selLayer = -1;
            for (int i = (int)L->layers.size() - 1; i >= 0; --i)
                if (edgeMask(L->layers[i])) { g.selLayer = i; dragMode = 16; break; }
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
            float nx = Snap(x0 + dx), ny = Snap(y0 + dy);
            float nx1 = Snap(x1 + dx), ny1 = Snap(y1 + dy);
            if (nx1 != x1 + dx) nx = nx1 - startCell[2];  // imanta también por el borde derecho/inferior
            if (ny1 != y1 + dy) ny = ny1 - startCell[3];
            x0 = nx; y0 = ny; x1 = nx + startCell[2]; y1 = ny + startCell[3];
        } else {
            if (dragMode & 1) x0 = Snap(x0 + dx);
            if (dragMode & 2) x1 = Snap(x1 + dx);
            if (dragMode & 4) y0 = Snap(y0 + dy);
            if (dragMode & 8) y1 = Snap(y1 + dy);
        }
        const float minS = 0.02f;
        if (x1 - x0 < minS) { if (dragMode & 1) x0 = x1 - minS; else x1 = x0 + minS; }
        if (y1 - y0 < minS) { if (dragMode & 4) y0 = y1 - minS; else y1 = y0 + minS; }
        float* c = L->layers[g.selLayer].cell;
        c[0] = x0; c[1] = y0; c[2] = x1 - x0; c[3] = y1 - y0;
        MarkDirty();
    }

    ImGui::Checkbox("Imantar a rejilla", &g.snap);
    ImGui::SameLine();
    ImGui::TextDisabled("  Clic para seleccionar una capa · arrastra para moverla · bordes y esquinas para redimensionar · teclas 1-9 cambian de layout");
}

// Recorte sobre la imagen de la entrada.
static void CropEditor(LayerConfig& l, std::vector<ID3D11ShaderResourceView*>& refs) {
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(g.gpu);
        srv = InputActive(l.input) ? g.comp.InputSRV(l.input) : nullptr;
        g.comp.InputSize(l.input, w, h);
        if (srv) { srv->AddRef(); refs.push_back(srv); }
    }
    if (!srv || w <= 0) {
        ImGui::TextDisabled("La entrada no está activa: actívala para dibujar el recorte.");
        return;
    }
    if (l.cropMode != 2) {  // pasar a píxeles para editar
        float c[4] = {0, 0, 1, 1};
        if (l.cropMode == 1) memcpy(c, l.crop, sizeof(c));
        else if (g.ui.inputs.count(l.input)) memcpy(c, g.ui.inputs[l.input].crop, sizeof(c));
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
    ImU32 shade = IM_COL32(0, 0, 0, 140);
    dl->AddRectFilled(p0, ImVec2(p0.x + size.x, a.y), shade);
    dl->AddRectFilled(ImVec2(p0.x, b.y), ImVec2(p0.x + size.x, p0.y + size.y), shade);
    dl->AddRectFilled(ImVec2(p0.x, a.y), ImVec2(a.x, b.y), shade);
    dl->AddRectFilled(ImVec2(b.x, a.y), ImVec2(p0.x + size.x, b.y), shade);
    dl->AddRect(a, b, IM_COL32(255, 210, 60, 255), 0, 0, 2);

    ImVec2 m = ImGui::GetMousePos();
    static int mode = 0;
    static float start[4];
    static ImVec2 sm;
    auto mask = [&]() {
        const float t = 7;
        int e = 0;
        if (m.x < a.x - t || m.x > b.x + t || m.y < a.y - t || m.y > b.y + t) return 0;
        if (std::fabs(m.x - a.x) < t) e |= 1;
        if (std::fabs(m.x - b.x) < t) e |= 2;
        if (std::fabs(m.y - a.y) < t) e |= 4;
        if (std::fabs(m.y - b.y) < t) e |= 8;
        if (!e) e = 16;
        return e;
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
        if (!mode) {  // clic fuera: empezar un recuadro nuevo
            mode = 2 | 8;
            l.crop[0] = (m.x - p0.x) / s; l.crop[1] = (m.y - p0.y) / s; l.crop[2] = l.crop[3] = 1;
        }
        memcpy(start, l.crop, sizeof(start));
        sm = m;
    }
    if (active && mode && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f)) {
        float dx = (m.x - sm.x) / s, dy = (m.y - sm.y) / s;
        float x0 = start[0], y0 = start[1], x1 = x0 + start[2], y1 = y0 + start[3];
        if (mode == 16) { x0 += dx; x1 += dx; y0 += dy; y1 += dy; }
        else {
            if (mode & 1) x0 += dx;
            if (mode & 2) x1 += dx;
            if (mode & 4) y0 += dy;
            if (mode & 8) y1 += dy;
        }
        if (mode == 16) {  // mover sin salirse
            float ox = std::min(0.0f, (float)w - x1) + std::max(0.0f, -x0);
            float oy = std::min(0.0f, (float)h - y1) + std::max(0.0f, -y0);
            x0 += ox; x1 += ox; y0 += oy; y1 += oy;
        }
        x0 = std::round(std::clamp(x0, 0.0f, (float)w)); x1 = std::round(std::clamp(x1, 0.0f, (float)w));
        y0 = std::round(std::clamp(y0, 0.0f, (float)h)); y1 = std::round(std::clamp(y1, 0.0f, (float)h));
        if (x1 - x0 >= 8 && y1 - y0 >= 8) {
            l.crop[0] = x0; l.crop[1] = y0; l.crop[2] = x1 - x0; l.crop[3] = y1 - y0;
            MarkDirty();
        }
    }
    ImGui::TextDisabled("Arrastra el recuadro o sus bordes; clic fuera para dibujar uno nuevo.");
}

static LayoutConfig FromPreset(int k) {
    LayoutConfig L = DefaultLayouts()[k];
    std::vector<int> ids;  // entradas activas por orden
    for (auto& [id, ic] : g.ui.inputs) ids.push_back(id);
    for (size_t i = 0; i < L.layers.size(); ++i)
        L.layers[i].input = ids.empty() ? (int)i : ids[i % ids.size()];
    return L;
}

static void SidePanel(std::vector<ID3D11ShaderResourceView*>& refs) {
    ImGui::PushItemWidth(-ImGui::GetFontSize() * 7.5f);  // deja sitio a las etiquetas a la derecha
    struct PopW { ~PopW() { ImGui::PopItemWidth(); } } popw;
    // ---- layouts
    ImGui::SeparatorText("Layouts");
    for (int i = 0; i < (int)g.ui.layouts.size(); ++i) {
        char lab[96];
        snprintf(lab, sizeof(lab), "%d   %s##L%d", i + 1, g.ui.layouts[i].name.c_str(), i);
        if (ImGui::Selectable(lab, i == g.uiLayout)) {
            g.uiLayout = i;
            g.selLayer = -1;
            MarkDirty();
        }
    }
    if (ImGui::Button("Nuevo")) {
        g.ui.layouts.push_back({"Layout " + std::to_string(g.ui.layouts.size() + 1), {}});
        g.uiLayout = (int)g.ui.layouts.size() - 1;
        MarkDirty();
    }
    ImGui::SameLine();
    if (ImGui::Button("Duplicar") && CurrentLayout()) {
        LayoutConfig c = *CurrentLayout();
        c.name += " (copia)";
        g.ui.layouts.push_back(c);
        g.uiLayout = (int)g.ui.layouts.size() - 1;
        MarkDirty();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(g.ui.layouts.size() <= 1);
    if (ImGui::Button("Borrar") && CurrentLayout()) {
        g.ui.layouts.erase(g.ui.layouts.begin() + g.uiLayout);
        g.uiLayout = std::max(0, g.uiLayout - 1);
        g.selLayer = -1;
        MarkDirty();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##plantilla", "Plantilla...")) {
        const char* names[] = {"Side by side", "Quad", "2 apiladas (vertical)", "3 apiladas (vertical)", "Pantalla completa"};
        for (int k = 0; k < 5; ++k)
            if (ImGui::Selectable(names[k])) {
                g.ui.layouts.push_back(FromPreset(k));
                g.uiLayout = (int)g.ui.layouts.size() - 1;
                g.selLayer = -1;
                MarkDirty();
            }
        ImGui::EndCombo();
    }

    LayoutConfig* L = CurrentLayout();
    if (!L) return;
    char nb[64];
    snprintf(nb, sizeof(nb), "%s", L->name.c_str());
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##nombreLayout", nb, sizeof(nb))) {
        std::string n = nb;
        n.erase(std::remove_if(n.begin(), n.end(), [](char c) { return c == ';' || c == '#'; }), n.end());
        L->name = n;
        MarkDirty();
    }

    // ---- capas
    ImGui::SeparatorText("Capas");
    for (int i = 0; i < (int)L->layers.size(); ++i) {
        char lab[96];
        snprintf(lab, sizeof(lab), "%d   %s##C%d", i + 1, InputLabel(L->layers[i].input).c_str(), i);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kLayerCol[i % 6]));
        if (ImGui::Selectable(lab, i == g.selLayer)) { g.selLayer = i; g.editCrop = false; }
        ImGui::PopStyleColor();
    }
    if (ImGui::Button("Añadir capa")) {
        LayerConfig l;
        l.input = g.ui.inputs.empty() ? 0 : g.ui.inputs.begin()->first;
        l.cell[0] = l.cell[1] = 0.25f; l.cell[2] = l.cell[3] = 0.5f;
        L->layers.push_back(l);
        g.selLayer = (int)L->layers.size() - 1;
        MarkDirty();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(g.selLayer < 0);
    if (ImGui::Button("Quitar") && g.selLayer >= 0) {
        L->layers.erase(L->layers.begin() + g.selLayer);
        g.selLayer = -1;
        MarkDirty();
    }
    ImGui::SameLine();
    if (ImGui::Button("Delante") && g.selLayer >= 0 && g.selLayer + 1 < (int)L->layers.size()) {
        std::swap(L->layers[g.selLayer], L->layers[g.selLayer + 1]);
        ++g.selLayer;
        MarkDirty();
    }
    ImGui::SameLine();
    if (ImGui::Button("Detrás") && g.selLayer > 0) {
        std::swap(L->layers[g.selLayer], L->layers[g.selLayer - 1]);
        --g.selLayer;
        MarkDirty();
    }
    ImGui::EndDisabled();

    if (g.selLayer >= 0 && g.selLayer < (int)L->layers.size()) {
        LayerConfig& l = L->layers[g.selLayer];
        ImGui::SeparatorText("Capa seleccionada");
        if (ImGui::BeginCombo("Entrada", InputLabel(l.input).c_str())) {
            for (auto& [id, ic] : g.ui.inputs)
                if (ImGui::Selectable(InputLabel(id).c_str(), id == l.input)) { l.input = id; MarkDirty(); }
            ImGui::EndCombo();
        }
        ImGui::Text("Rotación");
        for (int r : {0, 90, 180, 270}) {
            ImGui::SameLine();
            char lab[16];
            snprintf(lab, sizeof(lab), "%d°", r);
            if (ImGui::RadioButton(lab, l.rotation == r)) { l.rotation = r; MarkDirty(); }
        }
        int fit = (int)l.fit;
        const char* fits[] = {"Encajar entera", "Llenar (recorta)", "Estirar"};
        if (ImGui::Combo("Encaje", &fit, fits, 3)) { l.fit = (FitMode)fit; MarkDirty(); }
        float cellPct[4] = {l.cell[0] * 100, l.cell[1] * 100, l.cell[2] * 100, l.cell[3] * 100};
        if (ImGui::DragFloat4("Celda %", cellPct, 0.1f, 0, 100, "%.1f")) {
            for (int k = 0; k < 4; ++k) l.cell[k] = std::clamp(cellPct[k] / 100, 0.0f, 1.0f);
            MarkDirty();
        }
        bool ownCrop = l.cropMode != 0;
        if (ImGui::Checkbox("Recortar una zona de la entrada", &ownCrop)) {
            if (!ownCrop) { l.cropMode = 0; g.editCrop = false; }
            else { l.cropMode = 1; l.crop[0] = l.crop[1] = 0; l.crop[2] = l.crop[3] = 1; g.editCrop = true; }
            MarkDirty();
        }
        ImGui::TextDisabled("Para separar cámaras de un multiview (p. ej. Livegrade)\no quitar los menús de cámara.");
        if (l.cropMode != 0) {
            CropEditor(l, refs);
            if (l.cropMode == 2 && ImGui::DragFloat4("Recorte px", l.crop, 1.0f, 0, 8192, "%.0f")) MarkDirty();
        }
    }

    // ---- salida
    ImGui::SeparatorText("Salida");
    const char* cur = g.ui.output.mode == "auto" ? "Automático (como la primera entrada)" : g.ui.output.mode.c_str();
    if (ImGui::BeginCombo("Formato", cur)) {
        if (ImGui::Selectable("Automático (como la primera entrada)", g.ui.output.mode == "auto")) {
            g.ui.output.mode = "auto";
            MarkDirty();
            g.pending.push_back([] { StartOutput(); });
        }
        for (auto& m : kModes)
            if (ImGui::Selectable(m.name, g.ui.output.mode == m.name)) {
                g.ui.output.mode = m.name;
                MarkDirty();
                g.pending.push_back([] { StartOutput(); });
            }
        ImGui::EndCombo();
    }
    ImGui::Text("Escalado");
    ImGui::SameLine();
    if (ImGui::RadioButton("Lanczos-3", g.ui.output.scaler == 0)) { g.ui.output.scaler = 0; MarkDirty(); }
    ImGui::SameLine();
    if (ImGui::RadioButton("Píxel exacto", g.ui.output.scaler == 1)) { g.ui.output.scaler = 1; MarkDirty(); }
    if (ImGui::SliderFloat("Anti-ringing", &g.ui.output.antiRing, 0, 1, "%.2f")) MarkDirty();
    if (ImGui::SliderFloat("Pre-enfoque", &g.ui.output.sharpen, 0, 2, "%.2f")) MarkDirty();
    int pr = g.ui.output.preroll;
    if (ImGui::SliderInt("Preroll (latencia)", &pr, 1, 4)) {
        g.ui.output.preroll = pr;
        MarkDirty();
        g.pending.push_back([] { StartOutput(); });
    }
    ImGui::TextDisabled("Preroll 2 = baja latencia. Sube a 3 si hay fotogramas tardíos.");
}

static void StatusBar() {
    ImGui::Separator();
    if (g.out)
        ImGui::Text("Salida %s  |  render %.2f ms  |  tardíos %llu  |  perdidos %llu", g.outModeName.c_str(),
                    g.out->LastRenderMs(), (unsigned long long)g.out->Late(), (unsigned long long)g.out->Dropped());
    else
        ImGui::TextDisabled("Sin salida asignada: marca \"Salida\" en un conector. La vista previa funciona igualmente.");
    ImGui::SameLine(ImGui::GetWindowWidth() - 160);
    ImGui::TextDisabled(g.dirty ? "Guardando..." : "Guardado");
}

// ============================================================ ventana y D3D
static HWND gHwnd;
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

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) { gResizeW = LOWORD(lParam); gResizeH = HIWORD(lParam); }
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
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

static void SaveUyvyPpm(const std::string& path, const uint8_t* buf, int w, int h, int rb, int step) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6 %d %d 255\n", w / step, h / step);
    for (int y = 0; y < h / step; ++y)
        for (int x = 0; x < w / step; ++x) {
            float c[3];
            UyvyToRgb(buf, rb, x * step, y * step, c);
            uint8_t o[3];
            for (int k = 0; k < 3; ++k) o[k] = (uint8_t)std::clamp((int)std::lround(c[k] * 255), 0, 255);
            fwrite(o, 1, 3, f);
        }
    fclose(f);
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

static int RunRenderChecks(SelfTest& st) {
    const int W = 1920, H = 1080, RB = W * 2;
    std::vector<uint8_t> buf((size_t)RB * H);
    std::string e;
    g.comp.SetOutputSize(W, H, e);
    auto renderLayout = [&](int idx) {
        g.uiLayout = idx;
        SyncToRender();
        RenderFrame(buf.data(), RB);
    };
    // Layout 3 de las plantillas: 2 apiladas, giradas 90° (A a la derecha, B a la izquierda).
    renderLayout(2);
    SaveUyvyPpm(st.dir + "/salida_2apiladas.ppm", buf.data(), W, H, RB, 4);
    st.Check(IsColor(buf.data(), RB, 960, 540, 0, 0, 0), "2 apiladas: hueco central negro");
    st.Check(IsColor(buf.data(), RB, 40, 540, 0, 0, 0), "2 apiladas: margen izquierdo negro");
    // Giro horario: la esquina superior izquierda de la fuente (roja) va arriba a la derecha.
    st.Check(IsColor(buf.data(), RB, 1744 - 50, 80, 0.9f, 0.1f, 0.1f), "A girada: rojo arriba a la derecha");
    st.Check(IsColor(buf.data(), RB, 1744 - 50, 1000, 0.1f, 0.9f, 0.1f), "A girada: verde abajo a la derecha");
    st.Check(IsColor(buf.data(), RB, 784 - 50, 80, 0.9f, 0.1f, 0.1f), "B girada: rojo arriba a la derecha");
    st.Check(IsColor(buf.data(), RB, 784 - 50, 1000, 0.1f, 0.9f, 0.1f), "B girada: verde abajo a la derecha");

    // Pantalla completa sin giro: la salida debe ser igual a la entrada (ida y vuelta de color).
    auto pat = MakePattern(0, W, H);
    for (int sc = 0; sc < 2; ++sc) {
        g.ui.output.scaler = sc;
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
    g.ui.output.scaler = 0;
    SaveUyvyPpm(st.dir + "/salida_completa.ppm", buf.data(), W, H, RB, 4);

    // Recorte por capa: mitad derecha de la entrada B a pantalla completa (debe salir el verde arriba a la derecha).
    LayoutConfig lc{"prueba recorte", {}};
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
    renderLayout(2);
    return st.fails;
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

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    SetUnhandledExceptionFilter(CrashHandler);
    ImGui_ImplWin32_EnableDpiAwareness();
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;

    // ---- argumentos: --demo (entradas de prueba), --selftest <carpeta> (CI)
    SelfTest st;
    for (int i = 1; i < __argc; ++i) {
        std::string a = __argv[i];
        if (a == "--demo") g.demo = true;
        if (a == "--selftest" && i + 1 < __argc) { st.dir = __argv[++i]; g.demo = true; }
    }
    if (!st.dir.empty()) {
        CreateDirectoryA(st.dir.c_str(), nullptr);
        st.log = fopen((st.dir + "/resultado.txt").c_str(), "w");
        if (!st.log) return 3;
        gNoDialogs = true;
    }

    // ---- configuración
    g.cfgPath = ExeDir() + (g.demo ? "rotato_demo.ini" : "rotato.ini");
    std::string err;
    if (!LoadConfig(g.cfgPath, g.ui, err) || !st.dir.empty()) {
        g.ui = AppConfig();
        g.ui.layouts = DefaultLayouts();
    }
    if (g.demo)
        for (int k = 0; k < 3; ++k)
            if (!g.ui.inputs.count(k)) {
                InputConfig ic;
                ic.name = std::string("Demo ") + (char)('A' + k);
                g.ui.inputs[k] = ic;
            }
    g.uiLayout = std::clamp(g.ui.startLayout, 0, (int)g.ui.layouts.size() - 1);
    SyncToRender();

    // ---- GPU
    if (!g.comp.Init(err)) {
        if (st.log) { fprintf(st.log, "FALLO  GPU: %s\n", err.c_str()); fclose(st.log); return 2; }
        MessageBoxA(nullptr, ("No se pudo iniciar la GPU: " + err).c_str(), "Rotato", MB_ICONERROR);
        return 1;
    }
    if (st.log) st.Check(true, "Direct3D 11 iniciado y shaders compilados");
    g.comp.SetOutputSize(1920, 1080, err);

    // ---- ventana
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0, 0, hInst, nullptr, LoadCursor(nullptr, IDC_ARROW),
                      nullptr, nullptr, L"Rotato", nullptr};
    RegisterClassExW(&wc);
    gHwnd = CreateWindowW(wc.lpszClassName, L"Rotato", WS_OVERLAPPEDWINDOW, 80, 60, 1600, 940, nullptr, nullptr,
                          hInst, nullptr);
    if (!CreateSwapChain()) {
        if (st.log) { fprintf(st.log, "FALLO  no se pudo crear la ventana Direct3D\n"); fclose(st.log); return 2; }
        MessageBoxA(nullptr, "No se pudo crear la ventana Direct3D.", "Rotato", MB_ICONERROR);
        return 1;
    }
    ShowWindow(gHwnd, SW_SHOWMAXIMIZED);
    UpdateWindow(gHwnd);

    // ---- ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    static std::string iniPath = ExeDir() + "rotato_ventana.ini";
    io.IniFilename = iniPath.c_str();
    ImGui::StyleColorsDark();
    float dpi = ImGui_ImplWin32_GetDpiScaleForHwnd(gHwnd);
    ImGui::GetStyle().ScaleAllSizes(dpi);
    ImGui::GetStyle().FrameRounding = 3 * dpi;
    if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f * dpi);
    else
        io.FontGlobalScale = dpi;
    ImGui_ImplWin32_Init(gHwnd);
    ImGui_ImplDX11_Init(g.comp.Device(), g.comp.Context());

    // ---- dispositivos
    {
        IDeckLinkIterator* it = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator, (void**)&it))) {
            IDeckLink* dl = nullptr;
            while (it->Next(&dl) == S_OK) g.devs.push_back(dl);
            it->Release();
        }
    }
    g.driverVer = DriverVersion();
    RefreshInfo();
    // Reabre lo que estaba asignado la última vez (si un conector está ocupado, se avisa en la lista).
    for (auto& [id, ic] : std::map<int, InputConfig>(g.ui.inputs))
        if (ic.device >= 0 && ic.device < (int)g.devs.size()) OpenInput(id);
    if (g.ui.output.device >= (int)g.devs.size()) g.ui.output.device = -1;
    SyncToRender();
    StartOutput();
    if (st.log) {
        RunRenderChecks(st);
        g.selLayer = 0;
    }

    double lastPreview = 0, lastAutoCheck = 0;
    bool done = false;
    int frameNo = 0;
    while (!done) {
        WaitForSingleObjectEx(gWait, 50, TRUE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        // Acciones de dispositivos (sin bloqueos tomados)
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
        double t = Now();
        if (t - g.infoTime > 1.0) RefreshInfo();
        // Formato automático: si la primera entrada cambia de formato, la salida la sigue.
        if (g.out && g.ui.output.mode == "auto" && t - lastAutoCheck > 1.0) {
            lastAutoCheck = t;
            BMDDisplayMode m = AutoMode();
            if (m != g.outMode && HdEquivalent(m) != g.outMode) StartOutput();
        }
        // Sin salida, la vista previa se compone desde aquí (~30 fps).
        if (!g.out && t - lastPreview > 1.0 / 30) {
            lastPreview = t;
            RenderFrame(nullptr, 0);
        }
        if (g.dirty && t - g.dirtyTime > 1.0) Save();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        std::vector<ID3D11ShaderResourceView*> refs;

        if (!io.WantTextInput)
            for (int k = 0; k < 9; ++k)
                if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + k), false) && k < (int)g.ui.layouts.size()) {
                    g.uiLayout = k;
                    g.selLayer = -1;
                    MarkDirty();
                }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("Rotato", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus);
        // Paneles laterales proporcionales: en pantallas pequeñas la vista previa sigue siendo grande.
        float fullW = ImGui::GetContentRegionAvail().x;
        float leftW = std::clamp(fullW * 0.2f, 220 * dpi, 330 * dpi);
        float rightW = std::clamp(fullW * 0.24f, 280 * dpi, 380 * dpi);
        float bodyH = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 1.4f;
        ImGui::BeginChild("izq", ImVec2(leftW, bodyH), ImGuiChildFlags_Borders);
        DevicesPanel(refs);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("centro", ImVec2(ImGui::GetContentRegionAvail().x - rightW - ImGui::GetStyle().ItemSpacing.x, bodyH),
                          ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        OutputPanel(refs);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("dcha", ImVec2(0, bodyH), ImGuiChildFlags_Borders);
        SidePanel(refs);
        ImGui::EndChild();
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
            if (st.log && ++frameNo == 45) {  // captura de la ventana y fin de la autoprueba
                ID3D11Texture2D* bb = nullptr;
                gSwap->GetBuffer(0, IID_PPV_ARGS(&bb));
                SaveBackbuffer(st.dir + "/ventana.ppm", bb);
                bb->Release();
                st.Check(true, "interfaz dibujada durante 45 fotogramas");
                done = true;
            }
            gSwap->Present(1, 0);
        }
        for (auto* r : refs) r->Release();
    }

    // ---- cierre
    if (!st.log) Save();
    StopOutput();
    std::vector<int> ids;
    for (auto& [id, in] : g.inputs) ids.push_back(id);
    for (int id : ids) CloseInput(id);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (gRTV) gRTV->Release();
    if (gSwap) gSwap->Release();
    for (auto* d : g.devs) d->Release();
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

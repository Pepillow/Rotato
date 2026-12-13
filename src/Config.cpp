#include "Config.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <cstdio>

static std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string Lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

static bool ParseLayer(const std::string& v, LayerConfig& l, std::string& err) {
    std::istringstream ss(v);
    if (!(ss >> l.input >> l.cell[0] >> l.cell[1] >> l.cell[2] >> l.cell[3])) {
        err = "capa mal formada: '" + v + "' (formato: entrada x y w h [rot=90] [crop=..|croppx=..] [fit|fill|stretch])";
        return false;
    }
    std::string tok;
    while (ss >> tok) {
        tok = Lower(tok);
        if (tok.rfind("rot=", 0) == 0) {
            int r = atoi(tok.c_str() + 4);
            r = ((r % 360) + 360) % 360;
            if (r % 90 != 0) { err = "rotación no válida: " + tok; return false; }
            l.rotation = r;
        } else if (tok.rfind("crop=", 0) == 0 || tok.rfind("croppx=", 0) == 0) {
            bool px = tok.rfind("croppx=", 0) == 0;
            std::string v2 = tok.substr(px ? 7 : 5);
            for (auto& ch : v2) if (ch == ',') ch = ' ';
            std::istringstream cs(v2);
            if (!(cs >> l.crop[0] >> l.crop[1] >> l.crop[2] >> l.crop[3]) || l.crop[2] <= 0 || l.crop[3] <= 0) {
                err = "recorte mal formado: " + tok + " (usa crop=x,y,w,h o croppx=x,y,w,h)";
                return false;
            }
            l.cropMode = px ? 2 : 1;
        } else if (tok.rfind("id=", 0) == 0) {
            l.id = atoi(tok.c_str() + 3);
        } else if (tok == "free") {
            l.cropLock = false;
        } else if (tok == "cropoff") {
            l.cropOn = false;
        } else if (tok == "fit") l.fit = FitMode::Fit;
        else if (tok == "fill") l.fit = FitMode::Fill;
        else if (tok == "stretch") l.fit = FitMode::Stretch;
        else { err = "opción de capa desconocida: " + tok; return false; }
    }
    return true;
}

bool LoadConfig(const std::string& path, AppConfig& cfg, std::string& err) {
    std::ifstream f(path);
    if (!f) { err = "no se puede abrir " + path; return false; }
    AppConfig c;
    std::string line, section;
    int sectionId = -1, lineNo = 0;
    while (std::getline(f, line)) {
        ++lineNo;
        size_t cpos = line.find_first_of(";#");
        if (cpos != std::string::npos) line = line.substr(0, cpos);
        line = Trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            std::istringstream ss(line.substr(1, line.size() - 2));
            ss >> section;
            section = Lower(section);
            sectionId = -1;
            ss >> sectionId;
            if (section == "layout") {
                c.layouts.push_back({});
                c.layouts.back().name = "Layout " + std::to_string(c.layouts.size());
            } else if (section == "template") {
                c.templates.push_back({});
                c.templates.back().name = "Plantilla " + std::to_string(c.templates.size());
            } else if (section == "input") {
                if (sectionId < 0) { err = "línea " + std::to_string(lineNo) + ": [input N] necesita número"; return false; }
                c.inputs[sectionId];
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) { err = "línea " + std::to_string(lineNo) + ": falta '='"; return false; }
        std::string key = Lower(Trim(line.substr(0, eq)));
        std::string val = Trim(line.substr(eq + 1));
        std::string e;
        if (section == "output") {
            if (key == "device") c.output.device = atoi(val.c_str());
            else if (key == "connector") c.output.conn = val;
            else if (key == "mode") c.output.mode = Lower(val);
            else if (key == "preroll") c.output.preroll = std::max(1, atoi(val.c_str()));
            else if (key == "sharpen") c.output.sharpen = std::clamp((float)atof(val.c_str()), 0.0f, 2.0f);
            else if (key == "bits") c.output.tenBit = atoi(val.c_str()) != 8;
            else if (key == "antiring") c.output.antiRing = std::clamp((float)atof(val.c_str()), 0.0f, 1.0f);
            else if (key == "scaler") {
                std::string v = Lower(val);
                if (v == "lanczos") c.output.scaler = 0;
                else if (v == "pixel") c.output.scaler = 1;
                else if (v == "lanczos4") c.output.scaler = 2;
                else { err = "línea " + std::to_string(lineNo) + ": scaler debe ser lanczos, lanczos4 o pixel"; return false; }
            }
        } else if (section == "input") {
            InputConfig& in = c.inputs[sectionId];
            if (key == "device") in.device = atoi(val.c_str());
            else if (key == "connector") in.conn = val;
            else if (key == "name") in.name = val;
            else if (key == "levels") in.fullLevels = Lower(val) == "full";
            else if (key == "crop") {
                std::istringstream ss(val);
                if (!(ss >> in.crop[0] >> in.crop[1] >> in.crop[2] >> in.crop[3])) {
                    err = "línea " + std::to_string(lineNo) + ": crop necesita x y w h"; return false;
                }
            } else if (key == "zoom") {
                // atajo: zoom = 1.1 recorta un 10% centrado (útil para quitar menús)
                float z = std::max(1.0f, (float)atof(val.c_str()));
                float w = 1.0f / z;
                in.crop[0] = in.crop[1] = (1 - w) / 2;
                in.crop[2] = in.crop[3] = w;
            }
        } else if (section == "layout" || section == "template") {
            LayoutConfig& L = section == "layout" ? c.layouts.back() : c.templates.back();
            if (key == "name") L.name = val;
            else if (key == "preset") L.preset = atoi(val.c_str());
            else if (key == "layer" || key == "saved") {
                LayerConfig l;
                if (!ParseLayer(val, l, e)) { err = "línea " + std::to_string(lineNo) + ": " + e; return false; }
                (key == "layer" ? L.layers : L.saved).push_back(l);
            }
        } else if (section == "general") {
            if (key == "start_layout") c.startLayout = std::max(0, atoi(val.c_str()) - 1);
            else if (key == "autopreview") c.autoPreview = atoi(val.c_str()) != 0;
            else if (key == "released") {
                std::istringstream rs(val);
                int d;
                while (rs >> d) c.released.push_back(d);
            }
        }
    }
    if (c.layouts.empty()) c.layouts = DefaultLayouts();
    for (auto& L : c.layouts) {
        for (auto& l : L.layers) ClampCell(l.cell);
        for (auto& l : L.layers)
            if (l.id <= 0) l.id = NextLayerId(L);
    }
    if (c.startLayout >= (int)c.layouts.size()) c.startLayout = 0;
    cfg = c;
    return true;
}

bool PlaceLayer(const LayerConfig& layer, const InputConfig& input,
                int srcW, int srcH, int outW, int outH, LayerPlacement& o) {
    if (srcW <= 0 || srcH <= 0) return false;
    float crop[4];
    const int cm = layer.cropOn ? layer.cropMode : 0;
    for (int i = 0; i < 4; ++i) crop[i] = cm ? layer.crop[i] : input.crop[i];
    if (cm == 2) {  // píxeles -> normalizado
        crop[0] /= srcW; crop[2] /= srcW;
        crop[1] /= srcH; crop[3] /= srcH;
    }
    // no salirse de la imagen
    crop[0] = std::clamp(crop[0], 0.0f, 1.0f);
    crop[1] = std::clamp(crop[1], 0.0f, 1.0f);
    crop[2] = std::clamp(crop[2], 1e-4f, 1.0f - crop[0]);
    crop[3] = std::clamp(crop[3], 1e-4f, 1.0f - crop[1]);
    if (crop[2] <= 1e-4f || crop[3] <= 1e-4f) return false;
    bool swap = layer.rotation == 90 || layer.rotation == 270;

    float cx = layer.cell[0] * outW, cy = layer.cell[1] * outH;
    float cw = layer.cell[2] * outW, ch = layer.cell[3] * outH;

    // tamaño del contenido (recortado y girado) en píxeles de fuente
    // (se asume píxel cuadrado: 1920x1080, 3840x2160...)
    float contentW = crop[2] * srcW, contentH = crop[3] * srcH;
    if (swap) std::swap(contentW, contentH);

    float dx = cx, dy = cy, dw = cw, dh = ch;
    if (layer.fit == FitMode::Fit) {
        float s = std::min(cw / contentW, ch / contentH);
        dw = contentW * s; dh = contentH * s;
        dx = cx + (cw - dw) / 2; dy = cy + (ch - dh) / 2;
    } else if (layer.fit == FitMode::Fill) {
        // recorta la fuente para que tenga el aspecto de la celda
        float cellAspect = cw / ch, contAspect = contentW / contentH;
        // en espacio girado: si sobra ancho, recorta ancho
        float keepW = 1, keepH = 1;
        if (contAspect > cellAspect) keepW = cellAspect / contAspect;
        else keepH = contAspect / cellAspect;
        if (swap) std::swap(keepW, keepH);  // volver a ejes de la fuente
        float nw = crop[2] * keepW, nh = crop[3] * keepH;
        crop[0] += (crop[2] - nw) / 2; crop[1] += (crop[3] - nh) / 2;
        crop[2] = nw; crop[3] = nh;
    }
    // redondea a píxeles enteros
    float x0 = std::round(dx), y0 = std::round(dy);
    float x1 = std::round(dx + dw), y1 = std::round(dy + dh);
    o.dest[0] = x0; o.dest[1] = y0; o.dest[2] = x1 - x0; o.dest[3] = y1 - y0;
    if (o.dest[2] < 1 || o.dest[3] < 1) return false;
    for (int i = 0; i < 4; ++i) o.crop[i] = crop[i];
    o.rotation = layer.rotation;
    // eje s de la fuente se dibuja a lo largo de x (0/180) o de y (90/270) en la salida
    float destS = swap ? o.dest[3] : o.dest[2];
    float destT = swap ? o.dest[2] : o.dest[3];
    o.kscale[0] = std::max(1.0f, crop[2] * srcW / destS);
    o.kscale[1] = std::max(1.0f, crop[3] * srcH / destT);
    return true;
}

static const char* FitName(FitMode f) {
    return f == FitMode::Fill ? "fill" : f == FitMode::Stretch ? "stretch" : "fit";
}

bool SaveConfig(const std::string& path, const AppConfig& c) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return false;
    fprintf(f, "; Rotato - configuración (se guarda sola desde la aplicación)\n\n");
    fprintf(f, "[general]\nstart_layout = %d\nautopreview = %d\nreleased =", c.startLayout + 1, c.autoPreview ? 1 : 0);
    for (int d : c.released) fprintf(f, " %d", d);
    fprintf(f, "\n\n");
    const char* scaler = c.output.scaler == 1 ? "pixel" : c.output.scaler == 2 ? "lanczos4" : "lanczos";
    fprintf(f, "[output]\ndevice = %d\nconnector = %s\nmode = %s\npreroll = %d\nsharpen = %.2f\nscaler = %s\nantiring = %.2f\nbits = %d\n\n",
            c.output.device, c.output.conn.c_str(), c.output.mode.c_str(), c.output.preroll, c.output.sharpen, scaler, c.output.antiRing,
            c.output.tenBit ? 10 : 8);
    for (auto& [id, in] : c.inputs) {
        fprintf(f, "[input %d]\ndevice = %d\n", id, in.device);
        if (!in.conn.empty()) fprintf(f, "connector = %s\n", in.conn.c_str());
        if (!in.name.empty()) fprintf(f, "name = %s\n", in.name.c_str());
        fprintf(f, "crop = %.5f %.5f %.5f %.5f\nlevels = %s\n\n", in.crop[0], in.crop[1], in.crop[2], in.crop[3],
                in.fullLevels ? "full" : "video");
    }
    auto writeLayer = [&](const char* key, const LayerConfig& l) {
        fprintf(f, "%s = %d  %.5f %.5f %.5f %.5f  rot=%d %s id=%d", key, l.input, l.cell[0], l.cell[1], l.cell[2],
                l.cell[3], l.rotation, FitName(l.fit), l.id);
        if (l.cropMode == 1) fprintf(f, " crop=%.5f,%.5f,%.5f,%.5f", l.crop[0], l.crop[1], l.crop[2], l.crop[3]);
        if (l.cropMode == 2) fprintf(f, " croppx=%.1f,%.1f,%.1f,%.1f", l.crop[0], l.crop[1], l.crop[2], l.crop[3]);
        if (!l.cropLock) fprintf(f, " free");
        if (l.cropMode && !l.cropOn) fprintf(f, " cropoff");
        fprintf(f, "\n");
    };
    auto writeLayout = [&](const char* section, const LayoutConfig& L) {
        fprintf(f, "[%s]\nname = %s\npreset = %d\n", section, L.name.c_str(), L.preset);
        for (auto& l : L.layers) writeLayer("layer", l);
        for (auto& l : L.saved) writeLayer("saved", l);
        fprintf(f, "\n");
    };
    for (auto& L : c.layouts) writeLayout("layout", L);
    for (auto& L : c.templates) writeLayout("template", L);
    fclose(f);
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

void ClampCell(float* c) {
    const float minS = 0.02f;
    c[2] = std::clamp(c[2], minS, 1.0f);
    c[3] = std::clamp(c[3], minS, 1.0f);
    c[0] = std::clamp(c[0], 0.0f, 1.0f - c[2]);
    c[1] = std::clamp(c[1], 0.0f, 1.0f - c[3]);
}

static LayerConfig L(int in, float x, float y, float w, float h, int rot = 0) {
    LayerConfig l;
    l.input = in;
    l.cell[0] = x; l.cell[1] = y; l.cell[2] = w; l.cell[3] = h;
    l.rotation = rot;
    return l;
}

static const char* kPresetNames[] = {"Side by side", "Quad", "2 apiladas (monitor vertical)",
                                     "3 apiladas (monitor vertical)", "Pantalla completa"};
int PresetCount() { return 5; }
const char* PresetName(int k) { return (k >= 0 && k < 5) ? kPresetNames[k] : "Propio"; }

LayoutConfig PresetLayout(int k) {
    LayoutConfig v;
    v.name = PresetName(k);
    v.preset = k;
    const float t = 1 / 3.f;
    switch (k) {
        case 0: v.layers = {L(0, 0, 0, .5f, 1), L(1, .5f, 0, .5f, 1)}; break;
        case 1: v.layers = {L(0, 0, 0, .5f, .5f), L(1, .5f, 0, .5f, .5f), L(2, 0, .5f, .5f, .5f), L(3, .5f, .5f, .5f, .5f)}; break;
        // Monitor girado 90° a la izquierda: la parte de arriba del monitor queda a la derecha de la señal.
        case 2: v.layers = {L(0, .5f, 0, .5f, 1, 90), L(1, 0, 0, .5f, 1, 90)}; break;
        case 3: v.layers = {L(0, 2 * t, 0, t, 1, 90), L(1, t, 0, t, 1, 90), L(2, 0, 0, t, 1, 90)}; break;
        default: v.layers = {L(0, 0, 0, 1, 1)}; break;
    }
    for (size_t i = 0; i < v.layers.size(); ++i) v.layers[i].id = (int)i + 1;
    std::reverse(v.layers.begin(), v.layers.end());  // la Capa 1 queda delante (primera de la lista)
    return v;
}

bool SameLayers(const std::vector<LayerConfig>& a, const std::vector<LayerConfig>& b) {
    if (a.size() != b.size()) return false;
    auto eq = [](float x, float y, float tol) { return std::fabs(x - y) <= tol; };
    for (size_t i = 0; i < a.size(); ++i) {
        const LayerConfig &p = a[i], &q = b[i];
        if (p.input != q.input || p.rotation != q.rotation || p.fit != q.fit || p.cropMode != q.cropMode || p.cropOn != q.cropOn) return false;
        for (int k = 0; k < 4; ++k) {
            if (!eq(p.cell[k], q.cell[k], 1e-4f)) return false;
            if (p.cropMode && !eq(p.crop[k], q.crop[k], p.cropMode == 2 ? 0.5f : 1e-4f)) return false;
        }
    }
    return true;
}

int NextLayerId(const LayoutConfig& L) {
    int m = 0;
    for (auto& l : L.layers) m = std::max(m, l.id);
    return m + 1;
}

LayoutConfig GridLayout(int cols, int rows, bool vertical, const std::vector<int>& inputs) {
    LayoutConfig v;
    v.name = std::to_string(cols) + "x" + std::to_string(rows) + (vertical ? " vertical" : "");
    v.preset = -1;
    int n = cols * rows;
    for (int i = 0; i < n; ++i) {
        float u0 = (float)(i % cols) / cols, v0 = (float)(i / cols) / rows, w = 1.0f / cols, h = 1.0f / rows;
        LayerConfig l;
        l.input = inputs.empty() ? i : inputs[i % inputs.size()];
        l.id = i + 1;
        if (!vertical) {
            l.cell[0] = u0; l.cell[1] = v0; l.cell[2] = w; l.cell[3] = h;
        } else {
            // (u, v) en la pantalla vertical -> señal: x = 1 - v, y = u (monitor girado a la izquierda)
            l.cell[0] = 1 - (v0 + h); l.cell[1] = u0; l.cell[2] = h; l.cell[3] = w;
            l.rotation = 90;
        }
        v.layers.push_back(l);
    }
    std::reverse(v.layers.begin(), v.layers.end());  // la Capa 1 queda delante (primera de la lista)
    return v;
}

void GridGeometry(std::vector<LayerConfig>& layers) {
    int n = (int)layers.size();
    if (!n) return;
    int cols = (int)std::ceil(std::sqrt((double)n)), rows = (n + cols - 1) / cols;
    for (int i = 0; i < n; ++i) {
        LayerConfig& l = layers[i];
        l.cell[0] = (float)(i % cols) / cols; l.cell[1] = (float)(i / cols) / rows;
        l.cell[2] = 1.0f / cols; l.cell[3] = 1.0f / rows;
        l.rotation = 0; l.fit = FitMode::Fit;
    }
}

std::vector<LayoutConfig> DefaultLayouts() {
    std::vector<LayoutConfig> v;
    for (int k = 0; k < PresetCount(); ++k) v.push_back(PresetLayout(k));
    return v;
}

#include "Config.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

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
            else if (key == "mode") c.output.mode = Lower(val);
            else if (key == "preroll") c.output.preroll = std::max(1, atoi(val.c_str()));
            else if (key == "sharpen") c.output.sharpen = std::clamp((float)atof(val.c_str()), 0.0f, 2.0f);
            else if (key == "antiring") c.output.antiRing = std::clamp((float)atof(val.c_str()), 0.0f, 1.0f);
            else if (key == "scaler") {
                std::string v = Lower(val);
                if (v == "lanczos") c.output.scaler = 0;
                else if (v == "pixel") c.output.scaler = 1;
                else { err = "línea " + std::to_string(lineNo) + ": scaler debe ser lanczos o pixel"; return false; }
            }
        } else if (section == "input") {
            InputConfig& in = c.inputs[sectionId];
            if (key == "device") in.device = atoi(val.c_str());
            else if (key == "name") in.name = val;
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
        } else if (section == "layout") {
            LayoutConfig& L = c.layouts.back();
            if (key == "name") L.name = val;
            else if (key == "layer") {
                LayerConfig l;
                if (!ParseLayer(val, l, e)) { err = "línea " + std::to_string(lineNo) + ": " + e; return false; }
                L.layers.push_back(l);
            }
        } else if (section == "general") {
            if (key == "start_layout") c.startLayout = std::max(0, atoi(val.c_str()) - 1);
        }
    }
    for (auto& L : c.layouts)
        for (auto& l : L.layers)
            if (!c.inputs.count(l.input)) {
                err = "el layout '" + L.name + "' usa la entrada " + std::to_string(l.input) + ", que no existe";
                return false;
            }
    if (c.layouts.empty()) { err = "no hay ningún [layout]"; return false; }
    if (c.startLayout >= (int)c.layouts.size()) c.startLayout = 0;
    cfg = c;
    return true;
}

bool PlaceLayer(const LayerConfig& layer, const InputConfig& input,
                int srcW, int srcH, int outW, int outH, LayerPlacement& o) {
    if (srcW <= 0 || srcH <= 0) return false;
    float crop[4];
    for (int i = 0; i < 4; ++i) crop[i] = layer.cropMode ? layer.crop[i] : input.crop[i];
    if (layer.cropMode == 2) {  // píxeles -> normalizado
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

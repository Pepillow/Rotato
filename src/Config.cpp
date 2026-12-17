#include "Config.h"
#include "FalseColor.h"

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

bool SameScope(const ScopeConfig& a, const ScopeConfig& b) {
    return a.type == b.type && a.mode == b.mode && a.scale == b.scale && a.grid == b.grid && a.afterLut == b.afterLut &&
           std::fabs(a.intensity - b.intensity) < 1e-3f && std::fabs(a.bg - b.bg) < 1e-3f && a.zoom == b.zoom &&
           a.skin == b.skin && a.boxes75 == b.boxes75 && std::fabs(a.gridAlpha - b.gridAlpha) < 1e-3f && a.rotate == b.rotate &&
           a.peaks == b.peaks && a.zone == b.zone && a.cieCheck == b.cieCheck;
}

// scope=tipo,modo,escala,opciones,intensidad,fondo,zoom,retícula  (opciones: 1 retícula, 2 después del LUT, 4 piel,
// 8 cajas 75 %, 16 no gira con su capa)
static std::string ScopeText(const ScopeConfig& s) {
    char b[128];
    snprintf(b, sizeof(b), "%d,%d,%d,%d,%.3f,%.3f,%d,%.3f,%d,%d", s.type, s.mode, s.scale,
             (s.grid ? 1 : 0) | (s.afterLut ? 2 : 0) | (s.skin ? 4 : 0) | (s.boxes75 ? 8 : 0) | (s.rotate ? 0 : 16) | (s.peaks ? 0 : 32),
             s.intensity, s.bg,
             s.zoom, s.gridAlpha, s.zone, s.cieCheck);
    return b;
}

static bool ParseScope(std::string v, ScopeConfig& s) {
    for (auto& ch : v) if (ch == ',') ch = ' ';
    std::istringstream cs(v);
    int fl = 0;
    if (!(cs >> s.type >> s.mode >> s.scale >> fl >> s.intensity >> s.bg >> s.zoom)) return false;
    if (s.type < 0 || s.type >= kScopeTypes) return false;
    s.scale = std::clamp(s.scale, 0, 5);
    s.grid = fl & 1; s.afterLut = fl & 2; s.skin = fl & 4; s.boxes75 = fl & 8; s.rotate = !(fl & 16); s.peaks = !(fl & 32);
    float ga;
    if (cs >> ga) s.gridAlpha = std::clamp(ga, 0.0f, 1.0f);  // versiones anteriores: sin este campo
    int zn;
    if (cs >> zn) s.zone = std::clamp(zn, 0, 3);
    int ck;
    if (cs >> ck) s.cieCheck = std::clamp(ck, 0, 3);
    s.intensity = std::clamp(s.intensity, 0.0f, 1.0f);
    s.bg = std::clamp(s.bg, 0.0f, 1.0f);
    s.zoom = s.zoom == 2 ? 2 : 1;
    return true;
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
        } else if (tok.rfind("lut=", 0) == 0) {
            l.lut = tok.substr(4);
        } else if (tok.rfind("fc=", 0) == 0) {
            l.fc = tok.substr(3);
        } else if (tok == "legend") {
            l.kind = 1;
        } else if (tok == "scope") {
            l.kind = 2;
        } else if (tok.rfind("scope=", 0) == 0) {
            l.kind = 2;
            if (!ParseScope(tok.substr(6), l.scope)) { err = "scope mal formado: " + tok; return false; }
        } else if (tok.rfind("legendof=", 0) == 0) {  // versiones anteriores
            l.parent = atoi(tok.c_str() + 9);
        } else if (tok.rfind("parent=", 0) == 0) {
            l.parent = atoi(tok.c_str() + 7);
        } else if (tok.rfind("rel=", 0) == 0) {
            std::string v2 = tok.substr(4);
            for (auto& ch : v2) if (ch == ',') ch = ' ';
            std::istringstream cs(v2);
            if (!(cs >> l.rel[0] >> l.rel[1] >> l.rel[2] >> l.rel[3]) || l.rel[2] <= 0 || l.rel[3] <= 0) {
                err = "posición de subcapa mal formada: " + tok;
                return false;
            }
        } else if (tok.rfind("pin=", 0) == 0) {
            float u = 0, v = 0;
            if (sscanf(tok.c_str() + 4, "%f,%f", &u, &v) == 2 && l.pins.size() < 16) {
                l.pins.push_back(std::clamp(u, 0.0f, 1.0f));
                l.pins.push_back(std::clamp(v, 0.0f, 1.0f));
            }
        } else if (tok == "gamut") {
            l.gamut = true;
        } else if (tok == "scopelores") {
            l.scopeHiRes = false;
        } else if (tok == "scopehires") {
            l.scopeHiRes = true;
        } else if (tok == "fcafterlut") {
            l.fcAfterLut = true;
        } else if (tok == "unanchored") {
            l.anchored = false;
        } else if (tok == "hidden") {
            l.hidden = true;
        } else if (tok.rfind("scale=", 0) == 0) {
            l.scale = tok.substr(6);
        } else if (tok.rfind("scalecustom=", 0) == 0) {
            std::string v2 = tok.substr(12);
            for (auto& ch : v2) if (ch == ',') ch = ' ';
            std::istringstream cs(v2);
            std::string sc;
            if (!(cs >> sc >> l.custom.antiRing >> l.custom.sharpen)) { err = "escalado mal formado: " + tok; return false; }
            l.custom.scaler = sc == "pixel" ? 1 : sc == "lanczos4" ? 2 : 0;
            l.scaleCustom = true;
        } else if (tok == "fit" || tok == "fill" || tok == "stretch") {
            l.fit = FitMode::Fit;  // siempre "encajar entera" (llenar se hace con el recorte)
        } else { err = "opción de capa desconocida: " + tok; return false; }
    }
    return true;
}

bool LoadConfig(const std::string& path, AppConfig& cfg, std::string& err) {
    std::ifstream f(path);
    if (!f) { err = "no se puede abrir " + path; return false; }
    AppConfig c;
    std::string line, section;
    int sectionId = -1, lineNo = 0;
    int version = 1;  // versión del formato: 2 = encaje único (los layouts anteriores se reinician)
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
            } else if (section == "lut") {  // [lut id]
                std::istringstream ps(line.substr(1, line.size() - 2));
                std::string s0, id;
                ps >> s0 >> id;
                LutEntry e2;
                e2.id = Lower(id);
                c.luts.push_back(e2);
            } else if (section == "false_color") {  // [false_color id]
                std::istringstream ps(line.substr(1, line.size() - 2));
                std::string s0, id;
                ps >> s0 >> id;
                FcScale fs;
                fs.id = Lower(id);
                fs.bands.clear();
                c.fcScales.push_back(fs);
            } else if (section == "scale_preset") {  // [scale_preset id]
                std::istringstream ps(line.substr(1, line.size() - 2));
                std::string s0, id;
                ps >> s0 >> id;
                ScalePreset p;
                p.id = Lower(id);
                c.scalePresets.push_back(p);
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
            else if (key == "preroll") {}  // la latencia la ajusta el programa solo (AutoLatency)
            else if (key == "bits") {}  // siempre 10 bits
            // sharpen / antiring / scaler: de versiones anteriores (ahora van por capa); se ignoran
        } else if (section == "input") {
            InputConfig& in = c.inputs[sectionId];
            if (key == "device") in.device = atoi(val.c_str());
            else if (key == "connector") in.conn = val;
            else if (key == "name") in.name = val;
            else if (key == "levels") in.fullLevels = Lower(val) == "full";
            else if (key == "curve") in.curve = FcCurveFromKey(Lower(val));
            else if (key == "ei") in.ei = std::max(1, atoi(val.c_str()));
            else if (key == "cam") in.camera = std::max(0, atoi(val.c_str()));
            else if (key == "camera_name") in.cameraName = val;
            else if (key == "camera") in.camera = -1 - std::max(0, atoi(val.c_str()));  // versión anterior, ver abajo
            else if (key == "boost") in.mode = atoi(val.c_str()) != 0;
            else if (key == "clip_boost") in.measures[FcMeasureKey(in.ei, true)].clipV = (float)atof(val.c_str());
            else if (key == "floor_boost") in.measures[FcMeasureKey(in.ei, true)].floorV = (float)atof(val.c_str());
            else if (key == "clip_rgb" || key == "clip_rgb_boost") {
                float* d = in.measures[FcMeasureKey(in.ei, key != "clip_rgb")].clipCh;
                std::istringstream vs(val);
                vs >> d[0] >> d[1] >> d[2];
            }
            else if (key == "mode") in.mode = atoi(val.c_str()) != 0;
            else if (key == "measure") {  // EI modo quemado ruido R G B
                std::istringstream vs(val);
                int ei = 0, md = 0;
                FcMeasure m;
                if (vs >> ei >> md >> m.clipV >> m.floorV >> m.clipCh[0] >> m.clipCh[1] >> m.clipCh[2])
                    in.measures[FcMeasureKey(ei, md != 0)] = m;
            }
            // versiones anteriores: medidas sin EI (se asignan al EI guardado)
            else if (key == "clip") in.measures[FcMeasureKey(in.ei, false)].clipV = (float)atof(val.c_str());
            else if (key == "floor") in.measures[FcMeasureKey(in.ei, false)].floorV = (float)atof(val.c_str());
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
            else if (key == "auto") L.autoLayout = atoi(val.c_str()) != 0;
            else if (key == "layer" || key == "saved") {
                LayerConfig l;
                if (!ParseLayer(val, l, e)) { err = "línea " + std::to_string(lineNo) + ": " + e; return false; }
                (key == "layer" ? L.layers : L.saved).push_back(l);
            }
        } else if (section == "lut") {
            if (key == "path" && !c.luts.empty()) {  // ';' y '#' van codificados (son comentarios en el .ini)
                std::string p;
                for (size_t i = 0; i < val.size(); ++i) {
                    if (val[i] == '%' && i + 2 < val.size() && (val.compare(i, 3, "%3B") == 0 || val.compare(i, 3, "%23") == 0 ||
                                                                val.compare(i, 3, "%25") == 0)) {
                        p += val[i + 2] == 'B' ? ';' : val[i + 2] == '3' ? '#' : '%';
                        i += 2;
                    } else {
                        p += val[i];
                    }
                }
                c.luts.back().path = p;
            }
        } else if (section == "false_color") {
            FcScaleSetKey(c.fcScales.back(), key, key == "mode" ? Lower(val) : val);
        } else if (section == "scale_preset") {
            ScalePreset& p = c.scalePresets.back();
            if (key == "name") p.name = val;
            else if (key == "scaler") { std::string v = Lower(val); p.s.scaler = v == "pixel" ? 1 : v == "lanczos4" ? 2 : 0; }
            else if (key == "antiring") p.s.antiRing = std::clamp((float)atof(val.c_str()), 0.0f, 1.0f);
            else if (key == "sharpen") p.s.sharpen = std::clamp((float)atof(val.c_str()), 0.0f, 1.5f);
        } else if (section == "general") {
            if (key == "version") version = atoi(val.c_str());
            else if (key == "start_layout") c.startLayout = std::max(0, atoi(val.c_str()) - 1);
            else if (key == "autopreview") c.autoPreview = atoi(val.c_str()) != 0;
            else if (key == "fc_default_stops") c.fcDefaultStops = Lower(val);
            else if (key == "fc_default_ire") c.fcDefaultIre = Lower(val);
            else if (key == "ext_open") c.extOpen = atoi(val.c_str()) != 0;
            else if (key == "ext_layout") c.extLayout = val;
            else if (key == "ext_window") {  // abierta (0/1) y el nombre del layout
                ExtWindowConfig w;
                w.open = !val.empty() && val[0] == '1';
                const size_t sp = val.find(' ');
                w.layout = sp == std::string::npos ? std::string() : val.substr(sp + 1);
                c.extWindows.push_back(w);
            }
            else if (key == "scope_default") {
                ScopeConfig sc;
                if (ParseScope(val, sc)) c.scopeDefaults[sc.type] = sc;
            }
            else if (key == "released") {
                std::istringstream rs(val);
                int d;
                while (rs >> d) c.released.push_back(d);
            }
        }
    }
    if (c.layouts.empty() || version < 2) {  // versión anterior: layouts de partida
        c.layouts = DefaultLayouts();
        c.startLayout = 0;
    }
    for (auto& L : c.layouts) {
        for (auto& l : L.layers) ClampCell(l.cell);
        for (auto& l : L.layers)
            if (l.id <= 0) l.id = NextLayerId(L);
    }
    if (c.startLayout >= (int)c.layouts.size()) c.startLayout = 0;
    // Presets de escalado: se descartan los mal formados y se añaden los de serie que falten.
    c.scalePresets.erase(std::remove_if(c.scalePresets.begin(), c.scalePresets.end(),
                                        [](const ScalePreset& p) { return p.id.empty(); }),
                         c.scalePresets.end());
    EnsureScalePresets(c);
    c.fcScales.erase(std::remove_if(c.fcScales.begin(), c.fcScales.end(),
                                    [](const FcScale& s2) { return s2.id.empty() || s2.bands.empty(); }),
                     c.fcScales.end());
    FcEnsureScales(c);
    // Versiones anteriores tenían una sola ventana externa
    if (c.extWindows.empty() && !c.extLayout.empty()) c.extWindows.push_back({c.extLayout, c.extOpen});
    c.extOpen = false;
    c.extLayout.clear();
    // Versiones anteriores tenían una cámara "Genérica" delante en estas curvas: el índice baja uno.
    for (auto& [id, in] : c.inputs)
        if (in.camera < 0) {
            const int n = -1 - in.camera;
            const bool hadGeneric = in.curve == kCurveSLog3 || in.curve == kCurveVLog || in.curve == kCurveDLog || in.curve == kCurveFLog2;
            in.camera = std::max(0, hadGeneric ? n - 1 : n);
        }
    for (auto& [id, in] : c.inputs)
        if (!in.cameraName.empty()) {
            in.camera = std::max(0, FcCameraIndex(in.curve, in.cameraName));
            in.cameraName.clear();
        }
    for (FcScale& fs : c.fcScales) FcSortBands(fs);
    for (auto* v : {&c.layouts, &c.templates})
        for (LayoutConfig& L : *v) {
            SyncSubLayers(L);
            LayoutConfig S;
            S.layers = L.saved;
            SyncSubLayers(S);
            L.saved = S.layers;
        }
    c.luts.erase(std::remove_if(c.luts.begin(), c.luts.end(), [](const LutEntry& e2) { return e2.id.empty() || e2.path.empty(); }),
                 c.luts.end());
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
    o.zoom = 0.5f * (destS / (crop[2] * srcW) + destT / (crop[3] * srcH));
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
    fprintf(f, "[general]\nversion = 2\nstart_layout = %d\nautopreview = %d\nfc_default_stops = %s\nfc_default_ire = %s",
            c.startLayout + 1, c.autoPreview ? 1 : 0, c.fcDefaultStops.c_str(), c.fcDefaultIre.c_str());
    for (const ExtWindowConfig& w : c.extWindows) fprintf(f, "\next_window = %d %s", w.open ? 1 : 0, w.layout.c_str());
    for (const auto& [t, sc] : c.scopeDefaults) fprintf(f, "\nscope_default = %s", ScopeText(sc).c_str());
    fprintf(f, "\nreleased =");
    for (int d : c.released) fprintf(f, " %d", d);
    fprintf(f, "\n\n");
    fprintf(f, "[output]\ndevice = %d\nconnector = %s\nmode = %s\npreroll = %d\nbits = %d\n\n",
            c.output.device, c.output.conn.c_str(), c.output.mode.c_str(), c.output.preroll, c.output.tenBit ? 10 : 8);
    auto scalerName = [](int s) { return s == 1 ? "pixel" : s == 2 ? "lanczos4" : "lanczos"; };
    for (auto& e2 : c.luts) {
        std::string p;
        for (char ch : e2.path) p += ch == ';' ? "%3B" : ch == '#' ? "%23" : ch == '%' ? "%25" : std::string(1, ch);
        fprintf(f, "[lut %s]\npath = %s\n\n", e2.id.c_str(), p.c_str());
    }
    for (auto& p : c.scalePresets)
        fprintf(f, "[scale_preset %s]\nname = %s\nscaler = %s\nantiring = %.2f\nsharpen = %.3f\n\n", p.id.c_str(),
                p.name.c_str(), scalerName(p.s.scaler), p.s.antiRing, p.s.sharpen);
    for (auto& fs : c.fcScales) {
        fprintf(f, "[false_color %s]\nname = %s\nmode = %s\nclip = %d %.4f %.4f %.4f %.4f\nfloor = %d %.4f %.4f %.4f %.4f\n",
                fs.id.c_str(), fs.name.c_str(), fs.stops ? "stops" : "ire", fs.clipOn ? 1 : 0, fs.clipMargin, fs.clipRgb[0],
                fs.clipRgb[1], fs.clipRgb[2], fs.floorOn ? 1 : 0, fs.floorMargin, fs.floorRgb[0], fs.floorRgb[1], fs.floorRgb[2]);
        for (auto& b : fs.bands)
            fprintf(f, "band = %.5g %.4f %.4f %.4f %d %.5g %.3f\n", b.lo, b.rgb[0], b.rgb[1], b.rgb[2],
                    (b.blend ? 1 : 0) + (b.gray ? 2 : 0) + (b.fromClip ? 4 : 0), b.hi, b.blendW);
        fprintf(f, "\n");
    }
    for (auto& [id, in] : c.inputs) {
        fprintf(f, "[input %d]\ndevice = %d\n", id, in.device);
        if (!in.conn.empty()) fprintf(f, "connector = %s\n", in.conn.c_str());
        if (!in.name.empty()) fprintf(f, "name = %s\n", in.name.c_str());
        fprintf(f, "crop = %.5f %.5f %.5f %.5f\nlevels = %s\ncurve = %s\nei = %d\n", in.crop[0], in.crop[1], in.crop[2],
                in.crop[3], in.fullLevels ? "full" : "video", FcCurveKey(in.curve), in.ei);
        if (!FcCameras(in.curve).empty() && FcCameraOf(in).name[0]) fprintf(f, "camera_name = %s\n", FcCameraOf(in).name);
        if (in.mode) fprintf(f, "mode = 1\n");
        for (auto& [k, m] : in.measures) {
            if (m.clipV < 0 && m.floorV < 0) continue;
            const int ei = atoi(k.c_str());
            const bool md = k.size() > 2 && k.substr(k.size() - 2) == ":1";
            fprintf(f, "measure = %d %d %.6f %.6f %.6f %.6f %.6f\n", ei, md ? 1 : 0, m.clipV, m.floorV, m.clipCh[0], m.clipCh[1],
                    m.clipCh[2]);
        }
        fprintf(f, "\n");
    }
    auto writeLayer = [&](const char* key, const LayerConfig& l) {
        fprintf(f, "%s = %d  %.5f %.5f %.5f %.5f  rot=%d %s id=%d", key, l.input, l.cell[0], l.cell[1], l.cell[2],
                l.cell[3], l.rotation, FitName(l.fit), l.id);
        if (l.cropMode == 1) fprintf(f, " crop=%.5f,%.5f,%.5f,%.5f", l.crop[0], l.crop[1], l.crop[2], l.crop[3]);
        if (l.cropMode == 2) fprintf(f, " croppx=%.1f,%.1f,%.1f,%.1f", l.crop[0], l.crop[1], l.crop[2], l.crop[3]);
        if (!l.cropLock) fprintf(f, " free");
        if (l.cropMode && !l.cropOn) fprintf(f, " cropoff");
        if (l.scale != "auto") fprintf(f, " scale=%s", l.scale.c_str());
        if (!l.lut.empty()) fprintf(f, " lut=%s", l.lut.c_str());
        if (!l.fc.empty()) fprintf(f, " fc=%s", l.fc.c_str());
        if (l.fcAfterLut) fprintf(f, " fcafterlut");
        if (!l.scopeHiRes) fprintf(f, " scopelores");  // por defecto, alta resolución
        if (l.gamut) fprintf(f, " gamut");
        for (size_t k = 0; k + 1 < l.pins.size(); k += 2) fprintf(f, " pin=%.5f,%.5f", l.pins[k], l.pins[k + 1]);
        if (l.kind == 1) fprintf(f, " legend");
        if (l.kind == 2) fprintf(f, " scope=%s", ScopeText(l.scope).c_str());
        if (l.parent) {
            fprintf(f, " parent=%d", l.parent);
            if (l.rel[2] > 0) fprintf(f, " rel=%.5f,%.5f,%.5f,%.5f", l.rel[0], l.rel[1], l.rel[2], l.rel[3]);
            if (!l.anchored) fprintf(f, " unanchored");
        }
        if (l.hidden) fprintf(f, " hidden");
        if (l.scaleCustom)
            fprintf(f, " scalecustom=%s,%.2f,%.3f", l.custom.scaler == 1 ? "pixel" : l.custom.scaler == 2 ? "lanczos4" : "lanczos",
                    l.custom.antiRing, l.custom.sharpen);
        fprintf(f, "\n");
    };
    auto writeLayout = [&](const char* section, const LayoutConfig& L) {
        fprintf(f, "[%s]\nname = %s\npreset = %d\n", section, L.name.c_str(), L.preset);
        if (L.autoLayout) fprintf(f, "auto = 1\n");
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
        if (p.scale != q.scale || p.scaleCustom != q.scaleCustom || p.lut != q.lut || p.fc != q.fc || p.kind != q.kind) return false;
        if (p.kind == 2 && !SameScope(p.scope, q.scope)) return false;
        if (p.parent != q.parent || p.hidden != q.hidden || p.anchored != q.anchored || p.fcAfterLut != q.fcAfterLut ||
            p.scopeHiRes != q.scopeHiRes || p.gamut != q.gamut || p.pins != q.pins)
            return false;
        if (p.scaleCustom && (p.custom.scaler != q.custom.scaler || !eq(p.custom.antiRing, q.custom.antiRing, 1e-3f) ||
                              !eq(p.custom.sharpen, q.custom.sharpen, 1e-3f)))
            return false;
        for (int k = 0; k < 4; ++k) {
            if (!eq(p.cell[k], q.cell[k], 1e-4f)) return false;
            if (p.parent && !eq(p.rel[k], q.rel[k], 1e-4f)) return false;
            if (p.cropMode && !eq(p.crop[k], q.crop[k], p.cropMode == 2 ? 0.5f : 1e-4f)) return false;
        }
    }
    return true;
}

int LayerIndexById(const std::vector<LayerConfig>& layers, int id) {
    for (int i = 0; i < (int)layers.size(); ++i)
        if (layers[i].id == id) return i;
    return -1;
}

// La posición de una subcapa anclada (rel) va en el marco de su capa tal como se ve en pantalla, derecha: así una
// leyenda "abajo de la imagen" sigue abajo aunque la capa esté girada (monitor vertical). Estas dos pasan de ese marco
// al rectángulo en la salida, relativo a la celda de la capa, y al revés (mismo convenio que el sombreador PSLayer).
static void LocalToCellRel(const float* r, int rot, float* c) {
    if (rot == 90) { c[0] = 1 - (r[1] + r[3]); c[1] = r[0]; c[2] = r[3]; c[3] = r[2]; }
    else if (rot == 270) { c[0] = r[1]; c[1] = 1 - (r[0] + r[2]); c[2] = r[3]; c[3] = r[2]; }
    else if (rot == 180) { c[0] = 1 - (r[0] + r[2]); c[1] = 1 - (r[1] + r[3]); c[2] = r[2]; c[3] = r[3]; }
    else { for (int k = 0; k < 4; ++k) c[k] = r[k]; }
}
static void CellRelToLocal(const float* c, int rot, float* r) {
    if (rot == 90) { r[0] = c[1]; r[1] = 1 - (c[0] + c[2]); r[2] = c[3]; r[3] = c[2]; }
    else if (rot == 270) { r[0] = 1 - (c[1] + c[3]); r[1] = c[0]; r[2] = c[3]; r[3] = c[2]; }
    else if (rot == 180) { r[0] = 1 - (c[0] + c[2]); r[1] = 1 - (c[1] + c[3]); r[2] = c[2]; r[3] = c[3]; }
    else { for (int k = 0; k < 4; ++k) r[k] = c[k]; }
}

void ComputeRel(LayerConfig& sub, const LayerConfig& o) {
    const float w = std::max(o.cell[2], 1e-4f), h = std::max(o.cell[3], 1e-4f);
    const float c[4] = {(sub.cell[0] - o.cell[0]) / w, (sub.cell[1] - o.cell[1]) / h, sub.cell[2] / w, sub.cell[3] / h};
    CellRelToLocal(c, o.rotation, sub.rel);
    sub.rel[2] = std::max(sub.rel[2], 1e-3f);
    sub.rel[3] = std::max(sub.rel[3], 1e-3f);
}

bool SyncSubLayers(LayoutConfig& L) {
    bool changed = false;
    // scopes que eran subcapas: capas propias, delante de la suya, midiendo lo mismo
    for (bool again = true; again;) {
        again = false;
        for (int k = 0; k < (int)L.layers.size(); ++k) {
            if (L.layers[k].kind != 2 || !L.layers[k].parent) continue;
            LayerConfig s = L.layers[k];
            const int ownerId = s.parent;
            const int oi = LayerIndexById(L.layers, ownerId);
            if (oi >= 0) {
                const LayerConfig& o = L.layers[oi];
                s.input = o.input;
                s.cropMode = o.cropMode;
                s.cropOn = o.cropOn;
                s.cropLock = o.cropLock;
                for (int q = 0; q < 4; ++q) s.crop[q] = o.crop[q];
                s.rotation = o.rotation;
                s.lut = o.lut;
                s.scopeHiRes = o.scopeHiRes;
            }
            s.parent = 0;
            s.anchored = true;
            L.layers.erase(L.layers.begin() + k);
            const int own = LayerIndexById(L.layers, ownerId);
            L.layers.insert(L.layers.begin() + (own >= 0 ? own + 1 : (int)L.layers.size()), s);
            changed = again = true;
            break;
        }
    }
    for (int k = (int)L.layers.size() - 1; k >= 0; --k) {
        if (!L.layers[k].parent) continue;
        const int oi = LayerIndexById(L.layers, L.layers[k].parent);
        const LayerConfig* o = oi >= 0 && L.layers[oi].kind == 0 && !L.layers[oi].parent ? &L.layers[oi] : nullptr;
        if (!o || (L.layers[k].kind == 1 && o->fc.empty())) {
            L.layers.erase(L.layers.begin() + k);
            changed = true;
        }
    }
    for (LayerConfig& s : L.layers) {
        if (!s.parent) continue;
        const LayerConfig& o = L.layers[LayerIndexById(L.layers, s.parent)];
        if (!s.anchored) { s.anchored = true; s.rel[2] = -1; changed = true; }  // la leyenda va siempre anclada
        if (s.input != o.input) { s.input = o.input; changed = true; }
        if (s.kind == 1 && s.fc != o.fc) { s.fc = o.fc; changed = true; }
        const bool after = o.fcAfterLut && !o.lut.empty();  // la leyenda, como mide su capa
        if (s.kind == 1 && s.fcAfterLut != after) { s.fcAfterLut = after; changed = true; }
        if (s.rel[2] <= 0 || s.rel[3] <= 0) ComputeRel(s, o);
        if (s.anchored) {  // gira con su capa y se coloca en su marco derecho
            if (s.rotation != o.rotation) { s.rotation = o.rotation; changed = true; }
            float r[4];
            LocalToCellRel(s.rel, o.rotation, r);
            const float c[4] = {o.cell[0] + r[0] * o.cell[2], o.cell[1] + r[1] * o.cell[3], r[2] * o.cell[2], r[3] * o.cell[3]};
            for (int k = 0; k < 4; ++k)
                if (std::fabs(c[k] - s.cell[k]) > 1e-6f) { s.cell[k] = c[k]; changed = true; }
        }
    }
    return changed;
}

void TileLayers(LayoutConfig& L) {
    // en el orden de la lista (de la de delante a la del fondo): la primera, arriba a la izquierda. Las ocultas no
    // ocupan hueco (se quedan donde estaban).
    std::vector<int> top;
    for (int i = (int)L.layers.size() - 1; i >= 0; --i)
        if (!L.layers[i].parent && !L.layers[i].hidden) top.push_back(i);
    const int n = (int)top.size();
    if (!n) return;
    bool vertical = true;
    for (int i : top) vertical = vertical && (L.layers[i].rotation == 90 || L.layers[i].rotation == 270);
    int c, r;  // columnas y filas en la pantalla
    if (n == 1) { c = 1; r = 1; }
    else if (n <= 3) { c = n; r = 1; }
    else if (n == 4) { c = 2; r = 2; }
    else if (n <= 6) { c = 3; r = 2; }
    else if (n <= 9) { c = 3; r = 3; }
    else if (n <= 12) { c = 4; r = 3; }
    else { c = (int)std::ceil(std::sqrt((double)n)); r = (n + c - 1) / c; }
    if (vertical) std::swap(c, r);  // monitor vertical: 2 y 3 apiladas, 2x3...
    for (int k = 0; k < n; ++k) {
        LayerConfig& l = L.layers[top[k]];
        const float u0 = (float)(k % c) / c, v0 = (float)(k / c) / r, w = 1.0f / c, h = 1.0f / r;
        if (!vertical) {
            l.cell[0] = u0; l.cell[1] = v0; l.cell[2] = w; l.cell[3] = h;
        } else {  // (u, v) en la pantalla vertical -> señal: x = 1 - v, y = u (monitor girado a la izquierda)
            l.cell[0] = 1 - (v0 + h); l.cell[1] = u0; l.cell[2] = h; l.cell[3] = w;
        }
    }
    SyncSubLayers(L);
}

std::vector<int> DrawOrder(const std::vector<LayerConfig>& layers) {
    // Del fondo al frente, en el orden del vector. Una subcapa anclada va justo delante de su capa; una suelta tiene
    // su propio sitio en el orden, como cualquier capa.
    std::vector<int> o;
    std::vector<char> done(layers.size(), 0);
    for (int i = 0; i < (int)layers.size(); ++i) {
        if (layers[i].parent && layers[i].anchored) continue;
        o.push_back(i);
        done[i] = 1;
        if (layers[i].parent) continue;
        for (int j = 0; j < (int)layers.size(); ++j)
            if (layers[j].parent == layers[i].id && layers[j].anchored && !done[j]) { o.push_back(j); done[j] = 1; }
    }
    for (int i = 0; i < (int)layers.size(); ++i)
        if (!done[i]) o.push_back(i);  // subcapa sin su capa (no debería quedar ninguna)
    return o;
}

int NextLayerId(const LayoutConfig& L) {  // el número libre más bajo (al borrar la Capa 1, la siguiente vuelve a ser la 1)
    for (int id = 1;; ++id) {
        bool used = false;
        for (auto& l : L.layers) used = used || l.id == id;
        if (!used) return id;
    }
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

// ---------------------------------------------------------------- presets de escalado
// Valores medidos simulando el filtro de Rotato (respuesta en frecuencia de senos a distintas
// frecuencias, ampliando y reduciendo de x0,5 a x3):
//  - Al ampliar, Lanczos pierde detalle solo en el tramo más fino (al 80 % del límite de la
//    fuente queda en 0,79). Nitidez 0,2 la deja plana (0,97-1,03) sin pasarse; Lanczos-4
//    llega un poco más arriba (1,01 al 80 %).
//  - Al reducir, el filtro antialiasing pierde algo en el último tramo: 0,1 lo compensa.
//  - A 1:1 no se pierde nada: cualquier nitidez exagera (hasta 1,2), así que va a cero.
//  - El anti-ringing deja el halo de un borde fuerte en un 2 % (sin él, un 9 %).
std::vector<ScalePreset> BuiltinScalePresets() {
    std::vector<ScalePreset> v;
    auto add = [&](const char* id, const char* name, int scaler, float ar, float sh) {
        ScalePreset p;
        p.id = id;
        p.name = name;
        p.s.scaler = scaler;
        p.s.antiRing = ar;
        p.s.sharpen = sh;
        p.builtin = true;
        v.push_back(p);
    };
    add("neutro", "Neutro (1:1)", 0, 0.8f, 0.0f);
    add("reduccion", "Reducción", 0, 0.8f, 0.1f);
    add("ampliacion", "Ampliación", 2, 0.8f, 0.2f);
    add("pixel", "Píxel exacto", 1, 0.0f, 0.0f);
    return v;
}

void EnsureScalePresets(AppConfig& c) {
    std::vector<ScalePreset> out;
    for (const ScalePreset& b : BuiltinScalePresets()) {
        ScalePreset p = b;
        for (const ScalePreset& q : c.scalePresets)
            if (q.id == b.id) { p.s = q.s; break; }  // de serie, con los ajustes del usuario
        out.push_back(p);
    }
    for (const ScalePreset& q : c.scalePresets) {
        bool builtin = false;
        for (const ScalePreset& b : out)
            if (b.id == q.id) builtin = true;
        if (!builtin) {
            ScalePreset p = q;
            p.builtin = false;
            if (p.name.empty()) p.name = p.id;
            out.push_back(p);
        }
    }
    c.scalePresets = out;
}

const ScalePreset* FindScalePreset(const AppConfig& c, const std::string& id) {
    for (const ScalePreset& p : c.scalePresets)
        if (p.id == id) return &p;
    return nullptr;
}

const char* AutoScalePresetId(float zoom) {
    if (zoom > 1.03f) return "ampliacion";
    if (zoom < 0.97f) return "reduccion";
    return "neutro";
}

ScaleSettings ResolveScale(const AppConfig& c, const LayerConfig& l, float zoom, std::string* usedId) {
    if (l.scaleCustom) {
        if (usedId) usedId->clear();
        return l.custom;
    }
    const bool autoMode = l.scale == "auto" || !FindScalePreset(c, l.scale);
    std::string id = autoMode ? AutoScalePresetId(zoom) : l.scale;
    if (usedId) *usedId = id;
    auto get = [&](const std::string& pid) {
        if (const ScalePreset* p = FindScalePreset(c, pid)) return p->s;
        for (const ScalePreset& b : BuiltinScalePresets())
            if (b.id == pid) return b.s;
        return ScaleSettings();
    };
    if (!autoMode) return get(id);
    // Automático, continuo: de Neutro (1:1) a Reducción o Ampliación según cuánto se escala de verdad. El efecto
    // completo llega a la mitad o al doble; a x0,97 casi no hay nitidez y a x0,03, toda la de Reducción.
    const ScaleSettings n = get("neutro"), t = get(zoom >= 1 ? "ampliacion" : "reduccion");
    const float k = std::clamp(std::fabs(std::log2(std::max(zoom, 1e-4f))), 0.0f, 1.0f);
    ScaleSettings r;
    r.scaler = id == "neutro" ? n.scaler : t.scaler;
    r.sharpen = n.sharpen + (t.sharpen - n.sharpen) * k;
    r.antiRing = n.antiRing + (t.antiRing - n.antiRing) * k;
    return r;
}

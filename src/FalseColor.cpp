#include "FalseColor.h"
#include "Levels.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>

// ------------------------------------------------------------------ curvas
// Fórmulas publicadas por cada fabricante (las mismas que implementa colour-science 0.4.7, con la
// que se han contrastado los valores de las autopruebas).

namespace {
struct CurveDef {
    const char* key;
    const char* name;
    bool code10;  // la curva está definida en códigos de 10 bits (ver FcSignalToCurve)
};
const CurveDef kCurves[kCurveCount] = {
    {"rec709", "Rec 709 (IRE)", false},
    {"logc3", "ARRI LogC3", false},
    {"logc4", "ARRI LogC4", false},
    {"slog3", "Sony S-Log3", true},
    {"vlog", "Panasonic V-Log", true},
    {"clog2", "Canon Log 2", true},
    {"clog3", "Canon Log 3", true},
    {"log3g10", "RED Log3G10", false},
    {"applelog", "Apple Log", false},
    {"dlog", "DJI D-Log", true},
    {"bmdgen5", "Blackmagic Film Gen 5", false},
};

// ARRI LogC3 (SUP 3.x, "Linear Scene Exposure Factor"): cut, a, b, c, d, e, f por EI.
// Fuente: ARRI, "ALEXA Log C Curve - Usage in VFX".
struct LogC3Params { int ei; double cut, a, b, c, d, e, f, clip; };
const LogC3Params kLogC3[] = {
    {160, 0.005561, 5.555556, 0.080216, 0.269036, 0.381991, 5.842037, 0.092778, 0.8128},
    {200, 0.006208, 5.555556, 0.076621, 0.266007, 0.382478, 5.776265, 0.092782, 0.8341},
    {250, 0.006871, 5.555556, 0.072941, 0.262978, 0.382966, 5.710494, 0.092786, 0.8549},
    {320, 0.007622, 5.555556, 0.068768, 0.259627, 0.383508, 5.637732, 0.092791, 0.8773},
    {400, 0.008318, 5.555556, 0.064901, 0.256598, 0.383999, 5.571960, 0.092795, 0.8968},
    {500, 0.009031, 5.555556, 0.060939, 0.253569, 0.384493, 5.506188, 0.092800, 0.9158},
    {640, 0.009840, 5.555556, 0.056443, 0.250219, 0.385040, 5.433426, 0.092805, 0.9362},
    {800, 0.010591, 5.555556, 0.052272, 0.247190, 0.385537, 5.367655, 0.092809, 0.9539},
    {1000, 0.011361, 5.555556, 0.047996, 0.244161, 0.386036, 5.301883, 0.092814, 0.9711},
    {1280, 0.012235, 5.555556, 0.043137, 0.240810, 0.386590, 5.229121, 0.092819, 0.9895},
    {1600, 0.013047, 5.555556, 0.038625, 0.237781, 0.387093, 5.163350, 0.092824, 1.0000},
};

// ARRI LogC4 (ALEXA 35): la curva no depende del EI, el quemado y el ruido sí.
// Fuente: ARRI, "LogC4 Specification", tablas de falso color (códigos de 12 bits): límite inferior del
// rojo (1/3 de diafragma por debajo del quemado) y límite superior del morado (ruido de fondo).
struct LogC4Bounds { int ei; int red12, purple12; };
const LogC4Bounds kLogC4[] = {
    {160, 2860, 384}, {200, 2946, 385}, {250, 3031, 386}, {320, 3125, 387}, {400, 3211, 389},
    {500, 3296, 391}, {640, 3391, 394}, {800, 3476, 398}, {1000, 3561, 402}, {1280, 3656, 408},
    {1600, 3741, 415}, {2000, 3827, 423}, {2560, 3921, 434}, {3200, 4007, 446},
};

// DJI Zenmuse X9 (Ronin 4D), D-Log: el quemado según el EI, en códigos de 10 bits. Por debajo del EI
// nativo la curva es la misma con la entrada escalada (el gris sigue en 408) y el quemado baja; por
// encima, ganancia analógica con la curva nativa. Fuente: DJI, "White Paper on D-Log and D-Gamut,
// DJI Zenmuse X9 6K & 8K" (2022). Comprobado: cada código de la tabla cae a los diafragmas que
// separan su EI del nativo (error < 0,02).
struct DLogClip { int ei; int code6k, code8k; };
const DLogClip kX9[] = {
    {200, 789, 789}, {250, 816, 816}, {320, 842, 842}, {400, 868, 868}, {500, 895, 895}, {640, 921, 921},
    {800, 948, 948}, {1000, 948, 948}, {1250, 948, 948}, {1600, 948, 948}, {2000, 948, 948}, {2500, 948, 948},
    {3200, 948, 948}, {4000, 921, 948}, {5000, 948, 948}, {6400, 948, 948}, {8000, 948, 948}, {10000, 948, 948},
    {12800, 948, 948},
};

const LogC3Params& LogC3For(int ei) {
    const LogC3Params* best = &kLogC3[7];
    for (const auto& p : kLogC3)
        if (std::abs(p.ei - ei) < std::abs(best->ei - ei)) best = &p;
    return *best;
}
const LogC4Bounds& LogC4For(int ei) {
    const LogC4Bounds* best = &kLogC4[7];
    for (const auto& p : kLogC4)
        if (std::abs(p.ei - ei) < std::abs(best->ei - ei)) best = &p;
    return *best;
}
}  // namespace

const char* FcCurveName(int c) { return c >= 0 && c < kCurveCount ? kCurves[c].name : "?"; }
const char* FcCurveKey(int c) { return c >= 0 && c < kCurveCount ? kCurves[c].key : "rec709"; }
int FcCurveFromKey(const std::string& k) {
    for (int c = 0; c < kCurveCount; ++c)
        if (k == kCurves[c].key) return c;
    return 0;
}
bool FcCurveIsLog(int c) { return c > kCurveRec709 && c < kCurveCount; }

const std::vector<std::string>& FcCameras(int c) {
    static const std::vector<std::string> none,
        dlog = {"Genérica", "DJI Zenmuse X9 6K (Ronin 4D 6K)", "DJI Zenmuse X9 8K (Ronin 4D 8K)"};
    return c == kCurveDLog ? dlog : none;
}

const std::vector<int>& FcCurveEIs(int c, int camera) {
    static const std::vector<int> none, c3 = [] {
        std::vector<int> v;
        for (auto& p : kLogC3) v.push_back(p.ei);
        return v;
    }(), c4 = [] {
        std::vector<int> v;
        for (auto& p : kLogC4) v.push_back(p.ei);
        return v;
    }(), x9 = [] {
        std::vector<int> v;
        for (auto& p : kX9) v.push_back(p.ei);
        return v;
    }();
    if (c == kCurveDLog) return camera >= 1 ? x9 : none;
    return c == kCurveLogC3 ? c3 : c == kCurveLogC4 ? c4 : none;
}

double FcDecode(int curve, int ei, double y) {
    switch (curve) {
    case kCurveLogC3: {
        const LogC3Params& p = LogC3For(ei);
        return y > p.e * p.cut + p.f ? (std::pow(10.0, (y - p.d) / p.c) - p.b) / p.a : (y - p.f) / p.e;
    }
    case kCurveLogC4: {
        const double a = (std::pow(2.0, 18) - 16) / 117.45, b = (1023.0 - 95) / 1023, c = 95.0 / 1023;
        const double s = 7 * std::log(2.0) * std::pow(2.0, 7 - 14 * c / b) / (a * b);
        const double t = (std::pow(2.0, 14 * (-c / b) + 6) - 64) / a;
        return y >= 0 ? (std::pow(2.0, 14 * (y - c) / b + 6) - 64) / a : y * s + t;
    }
    case kCurveSLog3:
        return y >= 171.2102946929 / 1023 ? std::pow(10.0, (y * 1023 - 420) / 261.5) * 0.19 - 0.01
                                          : (y * 1023 - 95) * 0.01125 / (171.2102946929 - 95);
    case kCurveVLog:
        return y < 0.181 ? (y - 0.125) / 5.6 : std::pow(10.0, (y - 0.598206) / 0.241514) - 0.00873;
    case kCurveCLog2: {
        const double x = y < 0.092864125 ? -(std::pow(10.0, (0.092864125 - y) / 0.24136077) - 1) / 87.09937546
                                         : (std::pow(10.0, (y - 0.092864125) / 0.24136077) - 1) / 87.09937546;
        return x * 0.9;
    }
    case kCurveCLog3: {
        double x;
        if (y < 0.097465473) x = -(std::pow(10.0, (0.12783901 - y) / 0.36726845) - 1) / 14.98325;
        else if (y <= 0.15277891) x = (y - 0.12512219) / 1.9754798;
        else x = (std::pow(10.0, (y - 0.12240537) / 0.36726845) - 1) / 14.98325;
        return x * 0.9;
    }
    case kCurveLog3G10:
        return y < 0 ? y / 15.1927 - 0.01 : (std::pow(10.0, y / 0.224282) - 1) / 155.975327 - 0.01;
    case kCurveAppleLog: {
        const double R0 = -0.05641088, Rt = 0.01, sigma = 47.28711236, beta = 0.00964052, gamma = 0.08550479,
                     delta = 0.69336945;
        const double Pt = sigma * (Rt - R0) * (Rt - R0);
        return y >= Pt ? std::pow(2.0, (y - delta) / gamma) - beta : y >= 0 ? std::sqrt(y / sigma) + R0 : R0;
    }
    case kCurveDLog:
        return y <= 0.14 ? (y - 0.0929) / 6.025 : (std::pow(10.0, 3.89616 * y - 2.27752) - 0.0108) / 0.9892;
    case kCurveBMDGen5: {
        const double A = 0.08692876065491224, B = 0.005494072432257808, C = 0.5300133392291939,
                     D = 8.283605932402494, E = 0.09246575342465753;
        return y < D * 0.005 + E ? (y - E) / D : std::exp((y - C) / A) - B;
    }
    default:
        return y;  // Rec 709: no se usa en diafragmas
    }
}

double FcEncode(int curve, int ei, double lin) {
    double a = -0.3, b = 1.5;
    for (int i = 0; i < 80; ++i) {
        const double m = 0.5 * (a + b);
        (FcDecode(curve, ei, m) < lin ? a : b) = m;
    }
    return 0.5 * (a + b);
}

double FcSignalToCurve(int curve, bool full, double v) {
    if (!full && curve >= 0 && curve < kCurveCount && kCurves[curve].code10) return (64.0 + 876.0 * v) / 1023.0;
    return v;
}
double FcCurveToSignal(int curve, bool full, double e) {
    if (!full && curve >= 0 && curve < kCurveCount && kCurves[curve].code10) return (e * 1023.0 - 64.0) / 876.0;
    return e;
}

double FcStopsAt(int curve, int ei, bool full, double v) {
    const double lin = FcDecode(curve, ei, FcSignalToCurve(curve, full, v));
    if (lin <= 0.18 * std::pow(2.0, -30)) return -30;
    return std::min(30.0, std::log2(lin / 0.18));
}

double FcSignalAtStops(int curve, int ei, bool full, double stops) {
    return FcCurveToSignal(curve, full, FcEncode(curve, ei, 0.18 * std::pow(2.0, stops)));
}

FcLimits FcInputLimits(const InputConfig& in) {
    FcLimits L;
    const int c = in.curve;
    // Sin dato publicado ni medida: el máximo que puede llevar la señal (código 1019), es decir, el
    // aviso de canal no salta hasta que se mide el quemado de esa cámara.
    L.clipV = c == kCurveRec709 ? 1.0 : in.fullLevels ? 1019.0 / 1023.0 : (1019.0 - 64.0) / 876.0;
    if (c == kCurveLogC3) {
        L.clipV = FcCurveToSignal(c, in.fullLevels, LogC3For(in.ei).clip);
        L.clipFrom = 1;
    } else if (c == kCurveLogC4) {
        const LogC4Bounds& b = LogC4For(in.ei);
        const double red = b.red12 / 4095.0;
        const double clipE = FcEncode(c, in.ei, FcDecode(c, in.ei, red) * std::pow(2.0, 1.0 / 3.0));
        L.clipV = FcCurveToSignal(c, in.fullLevels, std::min(1.0, clipE));
        L.clipFrom = 1;
        L.floorV = FcCurveToSignal(c, in.fullLevels, b.purple12 / 4095.0);
        L.floorFrom = 1;
    } else if (c == kCurveDLog && (in.camera == 1 || (in.camera == 2 && in.boost))) {
        // X9 8K: la tabla de DJI es con "Dynamic Range Expansion" activado (EI nativos 800/4000; sin él
        // son 320/1600 y no hay datos). X9 6K: no tiene ese modo.
        const DLogClip* best = &kX9[6];
        for (const auto& p : kX9)
            if (std::abs(p.ei - in.ei) < std::abs(best->ei - in.ei)) best = &p;
        L.clipV = FcCurveToSignal(c, in.fullLevels, (in.camera == 1 ? best->code6k : best->code8k) / 1023.0);
        L.clipFrom = 1;
    }
    const bool publishedWithBoost = c == kCurveDLog && in.camera == 2;
    if (in.boost && publishedWithBoost) {
        if (in.clipVBoost >= 0) { L.clipV = in.clipVBoost; L.clipFrom = 2; }
        if (in.floorVBoost >= 0) { L.floorV = in.floorVBoost; L.floorFrom = 2; }
        return L;
    }
    if (in.boost && FcCurveIsLog(c)) {
        // Los demás datos publicados son sin el modo de rango ampliado: con él, solo vale lo medido.
        L.clipV = in.fullLevels ? 1019.0 / 1023.0 : (1019.0 - 64.0) / 876.0;
        L.clipFrom = 0;
        L.floorV = -1;
        L.floorFrom = 0;
        if (in.clipVBoost >= 0) { L.clipV = in.clipVBoost; L.clipFrom = 2; }
        if (in.floorVBoost >= 0) { L.floorV = in.floorVBoost; L.floorFrom = 2; }
        return L;
    }
    if (in.clipV >= 0) { L.clipV = in.clipV; L.clipFrom = 2; }
    if (in.floorV >= 0) { L.floorV = in.floorV; L.floorFrom = 2; }
    return L;
}

// ------------------------------------------------------------------ escalas

static FcBand Band(float lo, float r, float g, float b, bool gray = false, bool blend = false) {
    FcBand x;
    x.lo = lo;
    x.rgb[0] = r; x.rgb[1] = g; x.rgb[2] = b;
    x.gray = gray;
    x.blend = blend;
    return x;
}

std::vector<FcScale> FcBuiltinScales() {
    std::vector<FcScale> v;
    FcScale s;
    s.id = "rotato";
    s.name = "Rotato · diafragmas";
    s.stops = true;
    s.builtin = true;
    s.bands = {
        Band(-1e9f, 0.20f, 0.05f, 0.35f),          // por debajo de -6
        Band(-6, 0.45f, 0.15f, 0.75f),
        Band(-5, 0.10f, 0.15f, 0.70f),
        Band(-4, 0.15f, 0.45f, 0.95f),
        Band(-3, 0.20f, 0.75f, 0.90f),
        Band(-2, 0.5f, 0.5f, 0.5f, true),          // de -2 a -1/3: la imagen en gris
        Band(-1.0f / 3, 0.15f, 0.85f, 0.20f),      // gris medio ± 1/3
        Band(1.0f / 3, 0.5f, 0.5f, 0.5f, true),
        Band(1, 0.95f, 0.55f, 0.70f),              // +1 a +2
        Band(2, 0.5f, 0.5f, 0.5f, true),
        Band(3, 0.95f, 0.90f, 0.15f),
        Band(4, 1.00f, 0.55f, 0.05f),
        Band(5, 0.5f, 0.5f, 0.5f, true),           // de +5 al aviso de quemado: en gris
    };
    v.push_back(s);

    FcScale r;
    r.id = "ire";
    r.name = "Rotato · IRE";
    r.stops = false;
    r.builtin = true;
    r.clipMargin = 3;  // puntos IRE
    r.bands = {
        Band(-1e9f, 0.40f, 0.10f, 0.60f),          // por debajo de 2 %
        Band(2, 0.10f, 0.30f, 0.90f),
        Band(10, 0.5f, 0.5f, 0.5f, true),
        Band(38, 0.15f, 0.85f, 0.20f),             // gris medio en Rec 709
        Band(46, 0.5f, 0.5f, 0.5f, true),
        Band(55, 0.95f, 0.55f, 0.70f),             // piel
        Band(65, 0.5f, 0.5f, 0.5f, true),
        Band(90, 0.95f, 0.90f, 0.15f),
    };
    v.push_back(r);
    return v;
}

void FcEnsureScales(AppConfig& c) {
    for (const FcScale& b : FcBuiltinScales()) {
        bool have = false;
        for (FcScale& s : c.fcScales)
            if (s.id == b.id) { have = true; s.builtin = true; }
        if (!have) c.fcScales.insert(c.fcScales.begin() + std::min<size_t>(c.fcScales.size(), b.id == "ire" ? 1 : 0), b);
    }
}

const FcScale* FcFindScale(const AppConfig& c, const std::string& id) {
    for (const FcScale& s : c.fcScales)
        if (s.id == id) return &s;
    return nullptr;
}

// Coloca el quemado y el ruido sobre los tramos de la escala (en las unidades de la escala).
static std::vector<FcBand> Effective(const FcScale& s, double clipX, double floorX, bool floorKnown) {
    std::vector<FcBand> in = s.bands, out;
    if (in.empty()) in.push_back(Band(-1e9f, 0.5f, 0.5f, 0.5f, true));
    std::sort(in.begin(), in.end(), [](const FcBand& a, const FcBand& b) { return a.lo < b.lo; });
    in[0].lo = -1e9f;
    const double top = s.clipOn ? clipX - s.clipMargin : 1e9;
    const double bottom = s.floorOn && floorKnown ? floorX + s.floorMargin : -1e9;
    if (bottom > -1e9) {
        FcBand f = Band(-1e9f, s.floorRgb[0], s.floorRgb[1], s.floorRgb[2]);
        out.push_back(f);
    }
    for (size_t i = 0; i < in.size(); ++i) {
        const double lo = in[i].lo, hi = i + 1 < in.size() ? in[i + 1].lo : 1e9;
        if (hi <= bottom || lo >= top) continue;
        FcBand b = in[i];
        b.lo = (float)std::max(lo, bottom);
        if (out.empty()) b.lo = -1e9f;
        out.push_back(b);
    }
    if (out.empty()) out.push_back(Band(-1e9f, 0.5f, 0.5f, 0.5f, true));
    if (s.clipOn) {
        FcBand c = Band((float)top, s.clipRgb[0], s.clipRgb[1], s.clipRgb[2]);
        while (out.size() > 1 && out.back().lo >= c.lo) out.pop_back();
        if (out.back().lo >= c.lo) c.lo = -1e9f, out.clear();  // todo por encima del aviso
        out.push_back(c);
    }
    if ((int)out.size() > kFcMaxBands) out.resize(kFcMaxBands);
    return out;
}

static bool UseStops(const FcScale& s, const InputConfig& in) { return s.stops && FcCurveIsLog(in.curve); }

std::vector<FcBand> FcEffectiveBands(const FcScale& s, const InputConfig& in) {
    const FcLimits L = FcInputLimits(in);
    if (s.stops) {
        const int c = FcCurveIsLog(in.curve) ? in.curve : kCurveLogC4;
        return Effective(s, FcStopsAt(c, in.ei, in.fullLevels, L.clipV), L.floorV >= 0 ? FcStopsAt(c, in.ei, in.fullLevels, L.floorV) : 0,
                         L.floorV >= 0);
    }
    return Effective(s, L.clipV * 100.0, L.floorV * 100.0, L.floorV >= 0);
}

FcBuilt FcBuild(const FcScale& scale, const InputConfig& in, const FcScale* ireFallback) {
    FcBuilt b;
    const FcScale* s = &scale;
    if (scale.stops && !FcCurveIsLog(in.curve)) {
        b.note = "La entrada está en Rec 709: una escala por diafragmas necesita la curva log de la cámara. "
                 "Se usa la escala IRE.";
        if (ireFallback) s = ireFallback;
    }
    const bool stops = UseStops(*s, in);
    const FcLimits L = FcInputLimits(in);
    std::vector<FcBand> bands;
    if (stops) {
        bands = Effective(*s, FcStopsAt(in.curve, in.ei, in.fullLevels, L.clipV),
                          L.floorV >= 0 ? FcStopsAt(in.curve, in.ei, in.fullLevels, L.floorV) : 0, L.floorV >= 0);
        b.table.resize(kFcTableSize);
        for (int i = 0; i < kFcTableSize; ++i) {
            const double v = kFcTableMin + (kFcTableMax - kFcTableMin) * i / (kFcTableSize - 1);
            b.table[i] = (float)FcDecode(in.curve, in.ei, FcSignalToCurve(in.curve, in.fullLevels, v));
        }
    } else {
        bands = Effective(*s, L.clipV * 100.0, L.floorV * 100.0, L.floorV >= 0);
        b.table.assign(2, 0.0f);
    }
    FcParams& p = b.p;
    p.tab[0] = kFcTableMin;
    p.tab[1] = kFcTableMax;
    p.tab[2] = (float)b.table.size();
    p.tab[3] = (float)bands.size();
    p.misc[0] = stops ? 1.0f : 0.0f;
    p.misc[1] = (float)L.clipV;
    p.misc[2] = s->clipOn ? 1.0f : 0.0f;
    for (int k = 0; k < 3; ++k) p.clipRgb[k] = s->clipRgb[k];
    p.clipRgb[3] = 1;
    for (size_t i = 0; i < bands.size(); ++i) {
        p.band[i][0] = bands[i].lo;
        p.band[i][1] = (float)((bands[i].blend ? 1 : 0) + (bands[i].gray ? 2 : 0));
        for (int k = 0; k < 3; ++k) p.col[i][k] = bands[i].rgb[k];
        p.col[i][3] = 1;
    }
    return b;
}

// Igual que PSFalseColor (Shaders.h): mismas operaciones en float.
static float TableStops(const FcBuilt& b, float a) {
    const FcParams& p = b.p;
    float x = (a - p.tab[0]) / (p.tab[1] - p.tab[0]) * (p.tab[2] - 1.0f);
    x = std::clamp(x, 0.0f, p.tab[2] - 1.0f);
    const int i = std::min((int)x, (int)p.tab[2] - 2);
    const float f = x - (float)i;
    const float lin = b.table[i] + (b.table[i + 1] - b.table[i]) * f;
    return std::log2(std::max(lin, 1e-9f) / 0.18f);
}

static void BandColor(const FcParams& p, int i, float a, float out[3]) {
    if ((int)p.band[i][1] & 2) {
        const float g = std::clamp(a, 0.0f, 1.0f);
        out[0] = out[1] = out[2] = g;
    } else {
        for (int k = 0; k < 3; ++k) out[k] = p.col[i][k];
    }
}

void FcShade(const FcBuilt& b, const float c[3], float out[3]) {
    const FcParams& p = b.p;
    const float a = c[0] * 0.2126f + c[1] * 0.7152f + c[2] * 0.0722f;
    const float x = p.misc[0] > 0.5f ? TableStops(b, a) : a * 100.0f;
    const int n = (int)p.tab[3];
    int i = 0;
    for (int k = 1; k < n; ++k)
        if (x >= p.band[k][0]) i = k;
    BandColor(p, i, a, out);
    if (((int)p.band[i][1] & 1) && i + 1 < n) {
        const float lo = std::max(p.band[i][0], p.band[i + 1][0] - 1.0f);  // primer tramo: sin inicio
        float t = (x - lo) / (p.band[i + 1][0] - lo);
        t = std::clamp(t, 0.0f, 1.0f);
        float o2[3];
        BandColor(p, i + 1, a, o2);
        for (int k = 0; k < 3; ++k) out[k] = out[k] + (o2[k] - out[k]) * t;
    }
    if (p.misc[2] > 0.5f && std::max(c[0], std::max(c[1], c[2])) >= p.misc[1])
        for (int k = 0; k < 3; ++k) out[k] = p.clipRgb[k];
}

// ------------------------------------------------------------------ JSON mínimo (.tfc4)
namespace {
struct JVal {
    enum T { Null, Str, Num, Bool, Arr, Obj } t = Null;
    std::string s;
    double n = 0;
    bool b = false;
    std::vector<JVal> a;
    std::vector<std::pair<std::string, JVal>> o;
    const JVal* get(const char* k) const {
        for (auto& kv : o)
            if (kv.first == k) return &kv.second;
        return nullptr;
    }
    double num() const { return t == Num ? n : t == Str ? atof(s.c_str()) : t == Bool ? (b ? 1 : 0) : 0; }
    bool truthy() const { return t == Bool ? b : t == Str ? (s == "true" || s == "1") : t == Num ? n != 0 : false; }
};

struct JParser {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    explicit JParser(const std::string& x) : s(x) {}
    void ws() { while (i < s.size() && isspace((unsigned char)s[i])) ++i; }
    JVal parse() {
        ws();
        JVal v;
        if (i >= s.size()) { ok = false; return v; }
        const char c = s[i];
        if (c == '{') {
            v.t = JVal::Obj;
            ++i; ws();
            if (i < s.size() && s[i] == '}') { ++i; return v; }
            while (ok) {
                ws();
                JVal k = parse();
                if (k.t != JVal::Str) { ok = false; break; }
                ws();
                if (i >= s.size() || s[i] != ':') { ok = false; break; }
                ++i;
                v.o.emplace_back(k.s, parse());
                ws();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == '}') { ++i; break; }
                ok = false;
            }
        } else if (c == '[') {
            v.t = JVal::Arr;
            ++i; ws();
            if (i < s.size() && s[i] == ']') { ++i; return v; }
            while (ok) {
                v.a.push_back(parse());
                ws();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == ']') { ++i; break; }
                ok = false;
            }
        } else if (c == '"') {
            v.t = JVal::Str;
            ++i;
            while (i < s.size() && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < s.size()) ++i;
                v.s += s[i++];
            }
            if (i >= s.size()) ok = false;
            ++i;
        } else if (s.compare(i, 4, "true") == 0) { v.t = JVal::Bool; v.b = true; i += 4; }
        else if (s.compare(i, 5, "false") == 0) { v.t = JVal::Bool; i += 5; }
        else if (s.compare(i, 4, "null") == 0) { i += 4; }
        else {
            size_t j = i;
            while (j < s.size() && (isdigit((unsigned char)s[j]) || strchr("+-.eE", s[j]))) ++j;
            if (j == i) { ok = false; return v; }
            v.t = JVal::Num;
            v.n = atof(s.substr(i, j - i).c_str());
            i = j;
        }
        return v;
    }
};

}  // namespace

bool FcParseTfc4(const std::string& text, const std::string& name, int curve, int ei, FcScale& out, std::string& err) {
    JParser P(text);
    JVal root = P.parse();
    const JVal* ranges = root.get("ranges");
    if (!P.ok || root.t != JVal::Obj || !ranges || ranges->t != JVal::Arr || ranges->a.size() < 2) {
        err = "no es un archivo de falso color de OmniScope (.tfc4)";
        return false;
    }
    struct Key { double pos; float rgb[3]; bool sharpUp, sharpDown, grayUp, grayDown; };
    std::vector<Key> keys;
    for (const JVal& r : ranges->a) {
        Key k = {};
        const JVal* pos = r.get("pos");
        const JVal* c = r.get("rgba");
        if (!pos || !c) continue;
        k.pos = pos->num();
        const char* ch[3] = {"r", "g", "b"};
        for (int q = 0; q < 3; ++q) k.rgb[q] = c->get(ch[q]) ? (float)c->get(ch[q])->num() : 0.0f;
        auto flag = [&](const char* n) { const JVal* x = r.get(n); return x && x->truthy(); };
        k.sharpUp = flag("sharp_up");
        k.sharpDown = flag("sharp_down");
        k.grayUp = flag("grayscale_up");
        k.grayDown = flag("grayscale_down");
        keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.pos < b.pos; });
    if (keys.size() < 2) { err = "la escala no tiene tramos"; return false; }
    // Cada punto de OmniScope es un color en una posición (% IRE). Entre dos puntos, el color pasa del
    // uno al otro en degradado salvo que uno de los dos lo corte ("sharp"); "grayscale" deja ese tramo
    // con la imagen en gris.
    const bool stops = FcCurveIsLog(curve);
    FcScale s;
    s.name = name;
    s.stops = stops;
    s.clipOn = false;   // la escala de OmniScope ya trae su propio color de quemado
    s.floorOn = false;
    for (size_t i = 0; i + 1 < keys.size(); ++i) {
        if (keys[i + 1].pos <= keys[i].pos) continue;
        FcBand b;
        const double v = keys[i].pos / 100.0;
        b.lo = i == 0 ? -1e9f : (float)(stops ? FcStopsAt(curve, ei, false, v) : keys[i].pos);
        for (int q = 0; q < 3; ++q) b.rgb[q] = keys[i].rgb[q];
        b.blend = !(keys[i].sharpUp || keys[i + 1].sharpDown);
        b.gray = keys[i].grayUp || keys[i + 1].grayDown;
        s.bands.push_back(b);
    }
    // El último punto es el color de lo que queda por encima
    {
        FcBand b;
        const Key& k = keys.back();
        b.lo = (float)(stops ? FcStopsAt(curve, ei, false, k.pos / 100.0) : k.pos);
        for (int q = 0; q < 3; ++q) b.rgb[q] = k.rgb[q];
        b.gray = k.grayUp;
        if (s.bands.empty() || b.lo > s.bands.back().lo) s.bands.push_back(b);
    }
    if ((int)s.bands.size() > kFcMaxBands) s.bands.resize(kFcMaxBands);
    out = s;
    return true;
}

static void Appendf(std::string& o, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    o += buf;
}

static void JsonColor(std::string& o, const char* name, const float* rgb, const char* in) {
    Appendf(o, "%s\"%s\": {\n%s    \"r\": \"%.6g\",\n%s    \"g\": \"%.6g\",\n%s    \"b\": \"%.6g\",\n%s    \"a\": \"1\"\n%s}",
            in, name, in, rgb[0], in, rgb[1], in, rgb[2], in, in);
}

bool FcTfc4Text(const FcScale& s, const InputConfig& in, std::string& o, std::string& err) {
    if (s.stops && !FcCurveIsLog(in.curve)) { err = "elige la curva de la cámara para pasar los diafragmas a % IRE"; return false; }
    std::vector<FcBand> bands = FcEffectiveBands(s, in);
    struct Key { double pos; float rgb[3]; bool sharpUp, sharpDown, grayUp; };
    std::vector<Key> keys;
    for (size_t i = 0; i < bands.size(); ++i) {
        double pos = i == 0 ? 0.0
                     : s.stops ? FcSignalAtStops(in.curve, in.ei, false, bands[i].lo) * 100.0 : bands[i].lo;
        pos = std::clamp(pos, 0.0, 100.0);
        Key k = {pos, {bands[i].rgb[0], bands[i].rgb[1], bands[i].rgb[2]}, !bands[i].blend, false, bands[i].gray};
        if (i > 0) k.sharpDown = !bands[i - 1].blend;
        if (!keys.empty() && pos <= keys.back().pos + 1e-6) keys.back() = k;  // tramos que se salen de la señal
        else keys.push_back(k);
    }
    if (keys.back().pos < 100.0) {
        Key k = keys.back();
        k.pos = 100.0;
        keys.push_back(k);
    }
    keys.front().sharpDown = true;
    keys.back().sharpDown = true;
    const float minC[3] = {0, 0, 1}, maxC[3] = {1, 0.8f, 0.2f};
    o = "{\n    \"mode\": \"0\",\n    \"opacity\": \"1\",\n    \"blur\": \"0\",\n    \"use_custom_range\": \"false\",\n";
    JsonColor(o, "custom_min_rgba", minC, "    ");
    o += ",\n";
    JsonColor(o, "custom_max_rgba", maxC, "    ");
    o += ",\n    \"custom_min\": \"40\",\n    \"custom_max\": \"70\",\n    \"scale_type\": \"0\",\n    \"ranges\": [\n";
    for (size_t i = 0; i < keys.size(); ++i) {
        const Key& k = keys[i];
        const bool locked = i == 0 || i + 1 == keys.size();
        Appendf(o, "        {\n            \"pos\": \"%.6f\",\n            \"locked\": \"%s\",\n", k.pos, locked ? "true" : "false");
        JsonColor(o, "rgba", k.rgb, "            ");
        Appendf(o, ",\n            \"grayscale_up\": \"%s\",\n            \"grayscale_down\": \"false\",\n"
                   "            \"sharp_up\": \"%s\",\n            \"sharp_down\": \"%s\"\n        }%s\n",
                k.grayUp && i + 1 < keys.size() ? "true" : "false", k.sharpUp && i + 1 < keys.size() ? "true" : "false",
                k.sharpDown ? "true" : "false", i + 1 < keys.size() ? "," : "");
    }
    o += "    ]\n}\n";
    return true;
}

bool FcCubeText(const FcScale& s, const InputConfig& in, const FcScale* ireFallback, int size, std::string& o,
                std::string& err) {
    if (size < 2 || size > 129) { err = "tamaño de LUT no válido"; return false; }
    const FcBuilt b = FcBuild(s, in, ireFallback);
    std::string ei = FcCurveEIs(in.curve, in.camera).empty() ? "" : " EI " + std::to_string(in.ei);
    o.clear();
    o.reserve((size_t)size * size * size * 28 + 512);
    Appendf(o, "# Falso color de Rotato: %s\n# Curva: %s%s\n# Entrada: la señal 0..1 (niveles %s)\n", s.name.c_str(),
            FcCurveName(in.curve), ei.c_str(), in.fullLevels ? "Full" : "Vídeo");
    Appendf(o, "TITLE \"%s\"\nLUT_3D_SIZE %d\nDOMAIN_MIN 0 0 0\nDOMAIN_MAX 1 1 1\n", s.name.c_str(), size);
    for (int bl = 0; bl < size; ++bl)
        for (int gr = 0; gr < size; ++gr)
            for (int rd = 0; rd < size; ++rd) {
                const float c[3] = {rd / float(size - 1), gr / float(size - 1), bl / float(size - 1)};
                float v[3];
                FcShade(b, c, v);
                Appendf(o, "%.6f %.6f %.6f\n", v[0], v[1], v[2]);
            }
    return true;
}

// ------------------------------------------------------------------ medidas

static LevelHist RgbHist(const uint8_t* p, int w, int h, int rb, int fmt) {
    if (fmt == 3) return HistDPX(p, w, h, rb, 2, 2);
    if (fmt == 2) return HistR210(p, w, h, rb, 2, 2);
    return fmt == 1 ? HistV210(p, w, h, rb, 2).rgb : HistUYVY(p, w, h, rb, 2).rgb;
}

static double CodeToV(int code, bool full) { return full ? code / 1023.0 : (code - 64.0) / 876.0; }

double FcMeasureClip(const uint8_t* p, int w, int h, int rb, int fmt, bool full) {
    if (!p || w <= 0 || h <= 0) return -1;
    const LevelHist H = RgbHist(p, w, h, rb, fmt);
    if (!H.total) return -1;
    // Lo quemado se apila en un código: el más alto donde se acumulan muchas más muestras que en los
    // códigos de justo debajo (un degradado, como un cielo, no se apila) y al menos un 0,05 % del total.
    // En YUV el RGB reconstruido reparte el quemado en dos o tres códigos: se cuentan de 3 en 3.
    const double need = std::max(20.0, H.total * 0.0005);
    for (int c = 1023; c >= 80; --c) {
        const double pile = (double)H.h[c] + H.h[c - 1] + H.h[c - 2];
        double side = 0;
        for (int k = c - 14; k <= c - 6; ++k) side += (double)H.h[k];
        side = side / 9.0 * 3.0;
        if (pile >= need && pile >= 4.0 * side + 10.0) {
            int best = c;
            for (int k = c - 2; k <= c; ++k)
                if (H.h[k] > H.h[best]) best = k;
            return CodeToV(best, full);
        }
    }
    return -1;
}

double FcMeasureFloor(const uint8_t* p, int w, int h, int rb, int fmt, bool full) {
    if (!p || w <= 0 || h <= 0) return -1;
    const LevelHist H = RgbHist(p, w, h, rb, fmt);
    if (!H.total) return -1;
    const double target = H.total * 0.995;
    double acc = 0;
    for (int c = 0; c < 1024; ++c) {
        acc += (double)H.h[c];
        if (acc >= target) return CodeToV(c, full);
    }
    return -1;
}

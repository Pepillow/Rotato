#include "FalseColor.h"
#include "Levels.h"
#include "Scopes.h"

#include <algorithm>
#include <limits>
#include <cmath>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <map>
#include <utility>
#include <memory>
#include <sstream>

// ------------------------------------------------------------------ curvas
// Fórmulas publicadas por cada fabricante (las mismas que implementa colour-science 0.4.7, con la
// que se han contrastado los valores de las autopruebas).

namespace {
struct CurveDef {
    const char* key;
    const char* name;
};
const CurveDef kCurves[kCurveCount] = {
    {"rec709", "Rec 709 (IRE)"},
    {"logc3", "ARRI LogC3"},
    {"logc4", "ARRI LogC4"},
    {"slog3", "Sony S-Log3"},
    {"vlog", "Panasonic V-Log"},
    {"clog2", "Canon Log 2"},
    {"clog3", "Canon Log 3"},
    {"log3g10", "RED Log3G10"},
    {"applelog", "Apple Log"},
    {"dlog", "DJI D-Log"},
    {"bmdgen5", "Blackmagic Film Gen 5"},
    {"llog", "Leica L-Log"},
    {"flog", "Fujifilm F-Log"},
    {"flog2", "Fujifilm F-Log2 / F-Log2 C"},
    {"gplog2", "GoPro GP-Log2"},
    {"gplog", "GoPro GP-Log (HERO)"},
    {"protune", "GoPro Protune Flat (HERO)"},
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

namespace {
std::vector<int> GenericEIs() {
    return {160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 2500, 3200, 4000, 5000, 6400, 8000, 10000, 12800};
}
std::vector<int> Range(const std::vector<int>& v, int lo, int hi) {
    std::vector<int> r;
    for (int e : v)
        if (e >= lo && e <= hi) r.push_back(e);
    return r;
}
}  // namespace

const std::vector<FcCamera>& FcCameras(int c) {
    static const std::vector<FcCamera> none;
    static std::vector<FcCamera> table[kCurveCount];
    static bool built = false;
    if (!built) {
        built = true;
        const std::vector<int> gen = GenericEIs();
        // Curvas sin cámaras con datos: una entrada sin nombre (no se muestra el desplegable de cámara).
        for (int k = 1; k < kCurveCount; ++k) table[k] = {{"", gen, {}, {}, nullptr, 0, 0,
                                                           "Sin datos publicados de saturación: mídela en la entrada."}};
        {
            std::vector<int> e;
            for (auto& p : kLogC3) e.push_back(p.ei);
            table[kCurveLogC3] = {{"ARRI ALEXA (ALEV III)", e, {800}, {}, nullptr, 0, 0,
                                   "Quemado publicado por ARRI para cada EI."}};
        }
        {
            std::vector<int> e;
            for (auto& p : kLogC4) e.push_back(p.ei);
            e.push_back(4000); e.push_back(5000); e.push_back(6400);
            table[kCurveLogC4] = {{"ARRI ALEXA 35", e, {800}, {800}, "Enhanced Sensitivity (ES)", 2560, 6400,
                                   "Quemado y ruido publicados por ARRI para cada EI (el ruido, hasta EI 3200 y sin ES).", "ES"}};
        }
        table[kCurveSLog3].clear();
        table[kCurveVLog].clear();
        table[kCurveDLog].clear();
        table[kCurveFLog2].clear();
        // Sony: todas usan la misma curva S-Log3; cambian el sensor (quemado, sin publicar) y las ISO nativas.
        // VENICE y VENICE 2 6K llevan el mismo sensor: una sola entrada (comparten las medidas)
        table[kCurveSLog3].push_back({"Sony VENICE / VENICE 2 6K", gen, {500, 2500}, {}, nullptr, 0, 0,
                                      "Mismo sensor en las dos. Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony VENICE 2 8K", gen, {800, 3200}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony BURANO", gen, {800, 3200}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony FX9", gen, {800, 4000}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony FX6", gen, {800, 12800}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony FX5", gen, {800, 4000, 12800}, {800}, "Dual Gain", 1, 3200,
                                      "Sin datos publicados de saturación: mídela, con y sin Dual Gain. Con Dual Gain la base es 800 "
                                      "y el EI llega como mucho a 3200."});
        table[kCurveSLog3].push_back({"Sony FX3", gen, {800, 12800}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveSLog3].push_back({"Sony FX30", gen, {800, 2500}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela."});
        table[kCurveVLog].push_back({"Panasonic", gen, {}, {}, "DR Expansion / Boost", 0, 0,
                                     "Sin datos publicados de saturación: mídela (con y sin Dynamic Range Boost si la cámara lo tiene)."});
        {
            std::vector<int> e;
            for (auto& p : kX9) e.push_back(p.ei);
            table[kCurveDLog].push_back({"Zenmuse X9-6K", e, {800, 5000}, {}, nullptr, 0, 0,
                                         "Quemado publicado por DJI para cada EI."});
            // Ronin 4D 8K e Inspire 3 (X9-8K Air): mismo sensor. En el Air el modo va solo según la cadencia
            // (activado a 8K 30 fps o menos).
            table[kCurveDLog].push_back({"Zenmuse X9-8K", Range(e, 200, 6400), {320, 1600}, {800, 4000}, "DR Expansion / Boost", 0, 0,
                                         "Ronin 4D 8K e Inspire 3 (X9-8K Air). Quemado publicado por DJI con DR Expansion "
                                         "activado; sin él, mídelo. En el Inspire 3 el modo va solo: activado a 8K 30 fps o menos."});
        }
        // Cámaras que usan la curva pero no están en la lista
        for (int k : {(int)kCurveLogC4, (int)kCurveSLog3, (int)kCurveDLog, (int)kCurveFLog2})
            table[k].push_back({"Otra cámara", gen, {}, {}, nullptr, 0, 0, "Sin datos publicados de saturación: mídela en la entrada."});
        // GoPro: la ISO es ganancia, la curva es la misma: no se elige EI.
        table[kCurveGPLog] = {{"", {}, {}, {}, nullptr, 0, 0,
                               "Curva de GoPro (base 400), con el gris donde lo pone la LUT \"GoPro GP-Log to Rec709 2EV\" (+2 EV, señal "
                               "49 %, expuesto 2 Stops por debajo para ganar altas luces). La señal al 100 % está a +4,5 Stops del gris. La saturación no está publicada: mídela."}};
        table[kCurveProtune] = {{"", {}, {}, {}, nullptr, 0, 0,
                                 "Curva de GoPro (base 113), con el gris donde lo pone la LUT \"GoPro Protune Flat to Rec709 2EV\" (señal "
                                 "38 %, expuesto 2 Stops por debajo para ganar altas luces). La señal al 100 % está a +4,5 Stops "
                                 "del gris. La saturación no está publicada: mídela."}};
        table[kCurveGPLog2] = {{"", {}, {}, {}, nullptr, 0, 0,
                                "GP-Log2 llega como mucho a +4,3 Stops sobre el gris (señal 100 %); el quemado del sensor "
                                "no está publicado: mídelo."}};
        table[kCurveFLog2].push_back({"Fujifilm GFX ETERNA 55", gen, {800, 3200}, {}, nullptr, 0, 0,
                                      "Sin datos publicados de saturación: mídela."});
    }
    return c > 0 && c < kCurveCount ? table[c] : none;
}

int FcCameraIndex(int curve, const std::string& name) {
    const std::vector<FcCamera>& v = FcCameras(curve);
    for (int k = 0; k < (int)v.size(); ++k)
        if (name == v[k].name) return k;
    // nombres de versiones anteriores
    if (name == "Sony VENICE" || name == "Sony VENICE 2 6K") return FcCameraIndex(curve, "Sony VENICE / VENICE 2 6K");
    return -1;
}

const FcCamera& FcCameraOf(const InputConfig& in) {
    static const FcCamera rec709 = {"Rec 709", {}, {}, {}, nullptr, 0, 0, nullptr};
    const std::vector<FcCamera>& v = FcCameras(in.curve);
    if (v.empty()) return rec709;
    return v[std::clamp(in.camera, 0, (int)v.size() - 1)];
}

bool FcModeActive(const InputConfig& in) {
    const FcCamera& c = FcCameraOf(in);
    if (!in.mode || !c.mode) return false;
    return !c.modeMinEi || (in.ei >= c.modeMinEi && in.ei <= c.modeMaxEi);
}

bool FcIsNativeEI(const InputConfig& in, int ei) {
    const FcCamera& c = FcCameraOf(in);
    const std::vector<int>& n = FcModeActive(in) && !c.nativeOn.empty() ? c.nativeOn : c.nativeOff;
    return std::find(n.begin(), n.end(), ei) != n.end();
}

const FcMeasure* FcCurrentMeasure(const InputConfig& in) {
    auto it = in.measures.find(FcMeasureKey(in.ei, FcModeActive(in)));
    return it == in.measures.end() ? nullptr : &it->second;
}

FcMeasure& FcCurrentMeasureRef(InputConfig& in) { return in.measures[FcMeasureKey(in.ei, FcModeActive(in))]; }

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
    case kCurveLLog:  // Leica, "L-Log Reference Manual"
        return y <= 0.138 ? (y - 0.09) / 8.0 : (std::pow(10.0, (y - 0.6) / 0.27) - 0.0115) / 1.3;
    case kCurveFLog:  // Fujifilm, "F-Log Data Sheet"
        return y < 0.100537775223865 ? (y - 0.092864) / 8.735631
                                     : std::pow(10.0, (y - 0.790453) / 0.344676) / 0.555556 - 0.009468 / 0.555556;
    // GoPro HERO (github.com/xtremestuff/protune-transforms, curvas reconstruidas): L = (B^v - 1) / (B - 1), base 400
    // en GP-Log y 113 en Protune Flat.
    // GP-Log: el gris del 18 % donde lo pone la LUT de GoPro "GoPro GP-Log to Rec709 2EV" (la entrada que sale en el gris de
    // Rec 709, 0,409): señal 0,49043, L = 0,04483. El mismo cálculo con su LUT de GP-Log2 da 0,5415 (GoPro publica 0,5417).
    case kCurveGPLog:
        return (std::pow(400.0, y) - 1.0) / 399.0 * (0.18 / ((std::pow(400.0, 0.49043) - 1.0) / 399.0));
    // Protune Flat: mismo sensor y la misma compensación de +2 EV que GP-Log (la LUT "GoPro Protune Flat to Rec709 2EV"
    // que trae Rotato): gris en L = 0,04483, señal 0,3797. Sin compensar (LUT de GoPro WIDE_Flat_to_Rec709) sería L = 0,18.
    case kCurveProtune:
        return (std::pow(113.0, y) - 1.0) / 112.0 * (0.18 / ((std::pow(400.0, 0.49043) - 1.0) / 399.0));
    case kCurveGPLog2:  // GoPro, "GP-Log2 & Logarithmic Exposure": L = (600^v - 1) / 599, gris del 18 % en L = 0,0517
        return (std::pow(600.0, y) - 1.0) / 599.0 * (0.18 / 0.0517);
    case kCurveFLog2:  // Fujifilm, "F-Log2 Data Sheet" (F-Log2 C usa la misma curva con otro gamut)
        return y < 0.100686685370811 ? (y - 0.092864) / 8.799461
                                     : std::pow(10.0, (y - 0.384316) / 0.245281) / 5.555556 - 0.064829 / 5.555556;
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

// La curva se aplica a la señal tal como la recibe el LUT: ya leída con el rango de la entrada (legal
// o full). Así, si el LUT del fabricante se ve bien, el falso color también. Una Sony que sale en full
// va con la entrada en Full; convertida a legal (en la cámara o en un conversor), en Legal.
double FcSignalToCurve(int, bool, double v) { return v; }
double FcCurveToSignal(int, bool, double e) { return e; }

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
    L.modeOn = FcModeActive(in);
    // Sin dato publicado ni medida: el máximo que puede llevar la señal (código 1019), es decir, el
    // aviso de canal no salta hasta que se mide el quemado de esa cámara.
    L.clipV = c == kCurveRec709 ? 1.0 : in.fullLevels ? 1019.0 / 1023.0 : (1019.0 - 64.0) / 876.0;
    if (c == kCurveLogC3) {
        L.clipV = FcCurveToSignal(c, in.fullLevels, LogC3For(in.ei).clip);
        L.clipFrom = 1;
    } else if (c == kCurveLogC4) {
        // Por encima de EI 3200 ARRI mantiene el rojo y el amarillo del 3200; el ruido (morado) solo está
        // publicado hasta 3200 y sin Enhanced Sensitivity, que lo reduce.
        const LogC4Bounds& b = LogC4For(in.ei);
        const double red = b.red12 / 4095.0;
        const double clipE = FcEncode(c, in.ei, FcDecode(c, in.ei, red) * std::pow(2.0, 1.0 / 3.0));
        L.clipV = FcCurveToSignal(c, in.fullLevels, std::min(1.0, clipE));
        L.clipFrom = 1;
        if (!L.modeOn && in.ei <= 3200) {
            L.floorV = FcCurveToSignal(c, in.fullLevels, b.purple12 / 4095.0);
            L.floorFrom = 1;
        }
    } else if (c == kCurveDLog && (in.camera == 0 || (in.camera == 1 && L.modeOn))) {
        // X9-8K: la tabla de DJI es con DR Expansion activado (EI nativos 800/4000; sin él son 320/1600 y
        // no hay datos). X9-6K: no tiene ese modo.
        const DLogClip* best = &kX9[6];
        for (const auto& p : kX9)
            if (std::abs(p.ei - in.ei) < std::abs(best->ei - in.ei)) best = &p;
        L.clipV = FcCurveToSignal(c, in.fullLevels, (in.camera == 0 ? best->code6k : best->code8k) / 1023.0);
        L.clipFrom = 1;
    }
    for (int k = 0; k < 3; ++k) L.clipCh[k] = L.clipV;
    if (const FcMeasure* m = FcCurrentMeasure(in)) {
        if (m->clipV >= 0) {
            L.clipV = m->clipV;
            L.clipFrom = 2;
            for (int k = 0; k < 3; ++k) L.clipCh[k] = m->clipCh[k] >= 0 ? m->clipCh[k] : m->clipV;
        }
        if (m->floorV >= 0) { L.floorV = m->floorV; L.floorFrom = 2; }
    }
    // Sin nada en este EI: la medida de otro EI. En LogC3 no, porque la curva cambia con el EI (y ARRI publica
    // todos). Se prefiere una ISO nativa; si no, el EI más cercano (en Stops).
    if (c != kCurveLogC3 && (L.clipFrom == 0 || L.floorV < 0)) {
        auto borrow = [&](bool clip) -> std::pair<int, const FcMeasure*> {
            std::pair<int, const FcMeasure*> best{0, nullptr};
            double bestD = 1e9;
            for (const auto& [k, m] : in.measures) {
                const bool md = k.size() > 2 && k.substr(k.size() - 2) == ":1";
                if (md != L.modeOn || (clip ? m.clipV : m.floorV) < 0) continue;
                const int e = atoi(k.c_str());
                const double d = std::fabs(std::log2((double)e / std::max(1, in.ei))) - (FcIsNativeEI(in, e) ? 100.0 : 0.0);
                if (d < bestD) { bestD = d; best = {e, &m}; }
            }
            return best;
        };
        if (L.clipFrom == 0) {
            const auto b = borrow(true);
            if (b.second) {
                L.clipV = b.second->clipV;
                L.clipFrom = 2;
                L.clipFromEi = b.first;
                for (int k = 0; k < 3; ++k) L.clipCh[k] = b.second->clipCh[k] >= 0 ? b.second->clipCh[k] : b.second->clipV;
            }
        }
        if (L.floorV < 0) {
            const auto b = borrow(false);
            if (b.second) { L.floorV = b.second->floorV; L.floorFrom = 2; L.floorFromEi = b.first; }
        }
    }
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
    s.name = "Rotato · Stops";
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
    FcScale r10 = r;  // la misma, con los números en códigos de 10 bits
    r10.id = "ire10";
    r10.name = "Rotato · 10 bits";
    r10.bits10 = true;
    v.push_back(r10);

    // Escalas IRE con los umbrales que publican los fabricantes (para señales Rec 709). Fuera de sus
    // tramos, la imagen en gris, como en las cámaras. El rojo va como aviso de quemado (margen 1 punto:
    // empieza en 99 %), así también avisa de un canal quemado.
    FcScale a;
    a.id = "arri709";
    a.name = "Escala de cámaras ARRI (Rec 709)";  // ARRI: Pu 0-2,5 · B 2,5-4 · G 38-42 · Pk 52-56 · Y 97-99 · R 99-100
    a.stops = false;
    a.builtin = true;
    a.clipMargin = 1;
    a.clipRgb[0] = 0.89f; a.clipRgb[1] = 0; a.clipRgb[2] = 0;
    a.floorOn = false;
    a.bands = {
        Band(-1e9f, 0.68f, 0.0f, 0.87f),           // morado: 0-2,5
        Band(2.5f, 0.0f, 0.0f, 0.87f),             // azul: 2,5-4
        Band(4, 0.5f, 0.5f, 0.5f, true),
        Band(38, 0.0f, 0.87f, 0.0f),               // verde: 38-42
        Band(42, 0.5f, 0.5f, 0.5f, true),
        Band(52, 1.0f, 0.8f, 1.0f),                // rosa: 52-56
        Band(56, 0.5f, 0.5f, 0.5f, true),
        Band(97, 0.87f, 0.87f, 0.0f),              // amarillo: 97-99
    };
    v.push_back(a);

    FcScale rd;
    rd.id = "red709";
    rd.name = "Escala de cámaras RED (modo vídeo)";  // RED: Pu 0-4 · B 5 · T 10-12 · G 41-48 · Pk 61-70 · St 92-93 · Y 94-95 · O 96-98 · R 99-100
    rd.stops = false;
    rd.builtin = true;
    rd.clipMargin = 1;
    rd.clipRgb[0] = 1; rd.clipRgb[1] = 0; rd.clipRgb[2] = 0;
    rd.floorOn = false;
    rd.bands = {
        Band(-1e9f, 0.5f, 0.0f, 0.6f),             // morado: 0-4
        Band(5, 0.0f, 0.0f, 1.0f),                 // azul: 5
        Band(6, 0.5f, 0.5f, 0.5f, true),
        Band(10, 0.0f, 0.6f, 0.6f),                // verde azulado: 10-12
        Band(13, 0.5f, 0.5f, 0.5f, true),
        Band(41, 0.0f, 0.8f, 0.0f),                // verde: 41-48
        Band(49, 0.5f, 0.5f, 0.5f, true),
        Band(61, 1.0f, 0.6f, 0.8f),                // rosa: 61-70
        Band(71, 0.5f, 0.5f, 0.5f, true),
        Band(92, 0.9f, 0.85f, 0.55f),              // paja: 92-93
        Band(94, 1.0f, 1.0f, 0.0f),                // amarillo: 94-95
        Band(96, 1.0f, 0.55f, 0.0f),               // naranja: 96-98
    };
    v.push_back(rd);
    return v;
}

void FcEnsureScales(AppConfig& c) {
    for (FcScale& s : c.fcScales) FcSortBands(s);
    for (const FcScale& b : FcBuiltinScales()) {
        bool have = false;
        for (FcScale& s : c.fcScales)
            if (s.id == b.id) {
                have = true;
                s.builtin = true;
                if (s.name == "Rotato · diafragmas") s.name = b.name;  // nombre de versiones anteriores
            }
        if (!have) {
            size_t at = 0;  // en el orden de serie, delante de las del usuario
            while (at < c.fcScales.size() && c.fcScales[at].builtin) ++at;
            c.fcScales.insert(c.fcScales.begin() + at, b);
        }
    }
}

const FcScale* FcFindScale(const AppConfig& c, const std::string& id) {
    for (const FcScale& s : c.fcScales)
        if (s.id == id) return &s;
    return nullptr;
}

// Pone un tramo [A, B) encima de una lista de tramos (cada uno desde su 'lo' hasta el siguiente). Lo que
// había debajo sigue a partir de B.
static std::vector<FcBand> Overlay(const std::vector<FcBand>& in, double A, double B, FcBand ov) {
    const double eps = 1e-4;
    std::vector<FcBand> out;
    for (const FcBand& b : in)
        if (b.lo < A - eps) out.push_back(b);
    ov.lo = out.empty() ? -1e9f : (float)A;
    ov.fromClip = false;
    out.push_back(ov);
    if (B >= 1e8) return out;
    bool startsAtB = false;
    int cover = -1;  // tramo que había en B
    for (int i = 0; i < (int)in.size(); ++i) {
        if (std::fabs(in[i].lo - B) <= eps) startsAtB = true;
        if (in[i].lo < B - eps) cover = i;
    }
    if (!startsAtB && cover >= 0) {
        FcBand c = in[cover];
        c.lo = (float)B;
        out.push_back(c);
    }
    for (const FcBand& b : in)
        if (b.lo >= B - eps) out.push_back(b);
    return out;
}

// Coloca el quemado y el ruido sobre los tramos de la escala (en las unidades de la escala). Los tramos
// anclados al quemado van de quemado + lo a quemado + hi, encima de los del gris medio.
static std::vector<FcBand> Effective(const FcScale& s, double clipX, double floorX, bool floorKnown) {
    std::vector<FcBand> in, anch, out;
    for (const FcBand& b : s.bands) (b.fromClip ? anch : in).push_back(b);
    if (in.empty()) in.push_back(Band(-1e9f, 0.5f, 0.5f, 0.5f, true));
    std::sort(in.begin(), in.end(), [](const FcBand& a, const FcBand& b) { return a.lo < b.lo; });
    std::sort(anch.begin(), anch.end(), [](const FcBand& a, const FcBand& b) { return a.lo < b.lo; });
    in[0].lo = -1e9f;
    for (const FcBand& a : anch) {
        const double A = clipX + a.lo, B = clipX + std::max(a.hi, a.lo);
        if (B > A) in = Overlay(in, A, B, a);
    }
    in[0].lo = -1e9f;
    const double top = s.clipOn ? clipX - s.clipMargin : 1e9;
    const double bottom = s.floorOn && floorKnown ? floorX + s.floorMargin : -1e9;
    if (bottom > -1e9) out.push_back(Band(-1e9f, s.floorRgb[0], s.floorRgb[1], s.floorRgb[2]));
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

void FcSortBands(FcScale& s) {
    std::stable_sort(s.bands.begin(), s.bands.end(), [](const FcBand& a, const FcBand& b) {
        if (a.fromClip != b.fromClip) return !a.fromClip;
        return a.lo < b.lo;
    });
    // Tramos anclados guardados por versiones anteriores (sin fin): llegaban hasta el siguiente anclado o
    // hasta el quemado. Se les pone ese fin para que se vean igual.
    for (size_t i = 0; i < s.bands.size(); ++i) {
        FcBand& b = s.bands[i];
        if (!std::isnan(b.hi)) continue;
        b.hi = 0;
        if (b.fromClip && i + 1 < s.bands.size() && s.bands[i + 1].fromClip) b.hi = s.bands[i + 1].lo;
        if (b.fromClip && b.hi <= b.lo) b.hi = b.lo + (s.stops ? 1.0f / 3.0f : 1.0f);
    }
    if (!s.bands.empty() && !s.bands[0].fromClip) s.bands[0].lo = -1e9f;
}

static bool UseStops(const FcScale& s, const InputConfig& in) { return s.stops && FcCurveIsLog(in.curve); }

double FcClipX(const FcScale& s, const InputConfig& in) {
    const FcLimits L = FcInputLimits(in);
    if (!s.stops) return L.clipV * 100.0;
    const int c = FcCurveIsLog(in.curve) ? in.curve : kCurveLogC4;
    return FcStopsAt(c, in.ei, in.fullLevels, L.clipV);
}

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
        b.note = "La entrada está en Rec 709: una escala en Stops necesita la curva log de la cámara. "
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
    p.misc[2] = s->clipOn ? 1.0f : 0.0f;
    for (int k = 0; k < 3; ++k) p.clipCh[k] = (float)L.clipCh[k];
    p.clipCh[3] = 0;
    for (int k = 0; k < 3; ++k) p.clipRgb[k] = s->clipRgb[k];
    p.clipRgb[3] = 1;
    for (size_t i = 0; i < bands.size(); ++i) {
        p.band[i][0] = bands[i].lo;
        p.band[i][1] = (float)((bands[i].blend ? 1 : 0) + (bands[i].gray ? 2 : 0));
        p.band[i][2] = std::clamp(bands[i].blendW, 0.02f, 1.0f);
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
        const float lo = std::max(p.band[i][0], p.band[i + 1][0] - (p.misc[0] > 0.5f ? 1.0f : 10.0f));  // primer tramo: sin inicio
        const float s0 = p.band[i + 1][0] - (p.band[i + 1][0] - lo) * p.band[i][2];                 // parte en degradado
        float t = (x - s0) / (p.band[i + 1][0] - s0);
        t = std::clamp(t, 0.0f, 1.0f);
        float o2[3];
        BandColor(p, i + 1, a, o2);
        for (int k = 0; k < 3; ++k) out[k] = out[k] + (o2[k] - out[k]) * t;
    }
    if (p.misc[2] > 0.5f && (c[0] >= p.clipCh[0] || c[1] >= p.clipCh[1] || c[2] >= p.clipCh[2]))
        for (int k = 0; k < 3; ++k) out[k] = p.clipRgb[k];
}

// Una línea "clave = valor" de una escala (archivo propio o sección de rotato.ini).
bool FcScaleSetKey(FcScale& fs, const std::string& key, const std::string& val) {
    std::istringstream vs(val);
    if (key == "name") fs.name = val;
    else if (key == "mode") fs.stops = val != "ire";
    else if (key == "units") fs.bits10 = val == "10bit";
    else if (key == "clip") {
        int on = 1;
        vs >> on >> fs.clipMargin >> fs.clipRgb[0] >> fs.clipRgb[1] >> fs.clipRgb[2];
        fs.clipOn = on != 0;
    } else if (key == "floor") {
        int on = 1;
        vs >> on >> fs.floorMargin >> fs.floorRgb[0] >> fs.floorRgb[1] >> fs.floorRgb[2];
        fs.floorOn = on != 0;
    } else if (key == "band") {
        FcBand b;
        int flags = 0;
        if (!(vs >> b.lo >> b.rgb[0] >> b.rgb[1] >> b.rgb[2] >> flags)) return false;
        b.blend = (flags & 1) != 0;
        b.gray = (flags & 2) != 0;
        b.fromClip = (flags & 4) != 0;
        float hi, w;
        if (vs >> hi) b.hi = hi;
        else b.hi = std::numeric_limits<float>::quiet_NaN();  // versión anterior: se completa en FcSortBands
        if (vs >> w) b.blendW = std::clamp(w, 0.02f, 1.0f);
        if ((int)fs.bands.size() < kFcMaxBands) fs.bands.push_back(b);
    } else return false;
    return true;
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
        err = "no es un archivo de False Color de OmniScope (.tfc4)";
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
    if (s.stops && !FcCurveIsLog(in.curve)) { err = "elige la curva de la cámara para pasar los Stops a % IRE"; return false; }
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
    std::string ei = FcCurveIsLog(in.curve) ? " EI " + std::to_string(in.ei) : "";
    o.clear();
    o.reserve((size_t)size * size * size * 28 + 512);
    Appendf(o, "# False Color de Rotato: %s\n# Curva: %s%s\n# Entrada: la señal 0..1 (niveles %s)\n", s.name.c_str(),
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

// Histograma de cada canal R, G, B en códigos de 10 bits (muestreado: una de cada dos líneas y columnas).
static void ChannelHists(const uint8_t* p, int w, int h, int rb, int fmt, LevelHist H[3]) {
    auto add = [&](double r, double g, double b) {
        const double v[3] = {r, g, b};
        for (int k = 0; k < 3; ++k) H[k].Add((uint32_t)std::clamp((int)std::lround(v[k]), 0, 1023));
    };
    auto yuv = [&](double Y, double cb, double cr) {
        const double Cb = (cb - 512.0) / 896.0 * 876.0, Cr = (cr - 512.0) / 896.0 * 876.0;
        add(Y + 1.5748 * Cr, Y - 0.1873 * Cb - 0.4681 * Cr, Y + 1.8556 * Cb);
    };
    for (int y = 0; y < h; y += 2) {
        const uint8_t* row = p + (size_t)y * rb;
        if (fmt >= 2) {
            for (int x = 0; x < w; x += 2) {
                const uint8_t* q = row + (size_t)x * 4;
                uint32_t v = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
                if (fmt == 3) v >>= 2;
                add((v >> 20) & 1023, (v >> 10) & 1023, v & 1023);
            }
        } else if (fmt == 1) {
            const uint32_t* r = (const uint32_t*)row;
            for (int g = 0; g * 6 + 5 < w; ++g) {
                const uint32_t* q = r + g * 4;
                yuv(q[0] >> 10 & 1023, q[0] & 1023, q[0] >> 20 & 1023);              // Y0 Cb0 Cr0
                yuv(q[2] >> 10 & 1023, q[1] >> 10 & 1023, q[2] & 1023);              // Y3 Cb1 Cr1
            }
        } else {
            for (int x = 0; x + 1 < w; x += 4) {
                const uint8_t* q = row + (size_t)x * 2;
                yuv(q[1] << 2, q[0] << 2, q[2] << 2);
            }
        }
    }
}

static double CodeToV(int code, bool full) { return full ? code / 1023.0 : (code - 64.0) / 876.0; }

// Lo quemado se apila en un código: el más alto donde se acumulan muchas más muestras que en los
// códigos de justo debajo (un degradado, como un cielo, no se apila) y al menos un 0,05 % del total.
// En YUV el RGB reconstruido reparte el quemado en dos o tres códigos: se cuentan de 3 en 3.
static int PileCode(const LevelHist& H) {
    if (!H.total) return -1;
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
            return best;
        }
    }
    return -1;
}

double FcMeasureClip(const uint8_t* p, int w, int h, int rb, int fmt, bool full, double perChannel[3]) {
    if (!p || w <= 0 || h <= 0) return -1;
    LevelHist H[3];
    ChannelHists(p, w, h, rb, fmt, H);
    int best = -1, ch[3];
    for (int k = 0; k < 3; ++k) {
        ch[k] = PileCode(H[k]);
        best = std::max(best, ch[k]);
    }
    if (best < 0) return -1;
    if (perChannel)
        for (int k = 0; k < 3; ++k) perChannel[k] = ch[k] >= 0 ? CodeToV(ch[k], full) : CodeToV(best, full);
    return CodeToV(best, full);
}

double FcMeasureFloor(const uint8_t* p, int w, int h, int rb, int fmt, bool full) {
    if (!p || w <= 0 || h <= 0) return -1;
    LevelHist C[3], H;
    ChannelHists(p, w, h, rb, fmt, C);
    for (int k = 0; k < 3; ++k) {
        for (int c = 0; c < 1024; ++c) H.h[c] += C[k].h[c];
        H.total += C[k].total;
    }
    if (!H.total) return -1;
    const double target = H.total * 0.995;
    double acc = 0;
    for (int c = 0; c < 1024; ++c) {
        acc += (double)H.h[c];
        if (acc >= target) return CodeToV(c, full);
    }
    return -1;
}

// ------------------------------------------------------------------ escala como texto
std::string FcScaleToText(const FcScale& s) {
    std::string o;
    Appendf(o, "; Escala de False Color de Rotato\nname = %s\nmode = %s\n", s.name.c_str(), s.stops ? "stops" : "ire");
    if (!s.stops && s.bits10) Appendf(o, "units = 10bit\n");
    Appendf(o, "clip = %d %.4f %.4f %.4f %.4f\nfloor = %d %.4f %.4f %.4f %.4f\n", s.clipOn ? 1 : 0, s.clipMargin, s.clipRgb[0],
            s.clipRgb[1], s.clipRgb[2], s.floorOn ? 1 : 0, s.floorMargin, s.floorRgb[0], s.floorRgb[1], s.floorRgb[2]);
    for (const FcBand& b : s.bands)
        Appendf(o, "band = %.5g %.4f %.4f %.4f %d %.5g %.3f\n", b.lo, b.rgb[0], b.rgb[1], b.rgb[2],
                (b.blend ? 1 : 0) + (b.gray ? 2 : 0) + (b.fromClip ? 4 : 0), b.hi, b.blendW);
    return o;
}

bool FcScaleFromText(const std::string& text, FcScale& out) {
    FcScale s;
    s.bands.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string x) {
            const size_t a = x.find_first_not_of(" \t"), b = x.find_last_not_of(" \t");
            return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
        };
        const std::string key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        FcScaleSetKey(s, key, val);
    }
    if (s.bands.empty()) return false;
    FcSortBands(s);
    out = s;
    return true;
}

// ------------------------------------------------------------------ leyenda como imagen
namespace {
// Letra de 5 x 7 píxeles: una fila por byte, bit 4 = columna izquierda.
const uint8_t* Glyph(char c) {
    static const uint8_t digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}};
    static const uint8_t plus[7] = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
    static const uint8_t minus[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const uint8_t pct[7] = {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03};
    static const uint8_t blank[7] = {0, 0, 0, 0, 0, 0, 0};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    return c == '+' ? plus : c == '-' ? minus : c == '%' ? pct : blank;
}
}  // namespace

// Geometría de la leyenda a W x H: rango de valores, extremos de la barra, alto de la barra y tamaño de letra (el de
// un scope del mismo ancho, para que se vean iguales; más pequeño si no cabe en el alto).
namespace {
struct LegendGeo { double lo, hi; int x0, x1, barH, s; bool stops; int curve; };
LegendGeo LegendLayout(const FcScale& s, const InputConfig& in, int W, int H) {
    LegendGeo g;
    g.stops = s.stops;
    g.curve = FcCurveIsLog(in.curve) ? in.curve : kCurveLogC4;
    const FcLimits L = FcInputLimits(in);
    if (g.stops) {
        const double clipS = FcStopsAt(g.curve, in.ei, in.fullLevels, L.clipV);
        const double floorS = L.floorV >= 0 ? FcStopsAt(g.curve, in.ei, in.fullLevels, L.floorV) : -8.0;
        g.lo = std::max(-14.0, std::floor(std::min(floorS, -6.0)) - 1);
        g.hi = std::min(16.0, std::ceil(clipS) + 1);
    } else {
        g.lo = 0;
        g.hi = std::max(110.0, L.clipV * 100.0 + 5);
    }
    g.s = std::max(1, (int)std::lround(W * 0.5625f / 230.0f));
    while (g.s > 1 && H - g.s * 12 < H * 0.4) --g.s;  // barra, marca (3), hueco, cifras (7) y margen
    g.barH = std::max(1, H - g.s * 12);
    const int m = ScopeTextWidth("+00", g.s) / 2 + g.s * 2;  // que quepan los números de los extremos
    g.x0 = m;
    g.x1 = std::max(m + 1, W - m);
    return g;
}
}  // namespace

int FcLegendX(const FcScale& s, const InputConfig& in, int W, int H, double v) {
    const LegendGeo g = LegendLayout(s, in, W, H);
    return g.x0 + (int)std::lround((v - g.lo) / (g.hi - g.lo) * (g.x1 - g.x0));
}

std::vector<uint8_t> FcLegendImage(const FcScale& s, const InputConfig& in, int W, int H) {
    std::vector<float> rgb((size_t)W * H * 3, 0.0f);
    auto px = [&](int x, int y, float r, float g, float b) {
        if (x < 0 || y < 0 || x >= W || y >= H) return;
        float* p = &rgb[((size_t)y * W + x) * 3];
        p[0] = r; p[1] = g; p[2] = b;
    };
    const std::vector<FcBand> eff = FcEffectiveBands(s, in);
    const LegendGeo G = LegendLayout(s, in, W, H);
    const bool stops = G.stops;
    const int curve = G.curve;
    double lo = G.lo, hi = G.hi;
    const int scale = G.s, barH = G.barH, x0 = G.x0, x1 = G.x1;
    auto X = [&](double v) { return x0 + (int)std::lround((v - lo) / (hi - lo) * (x1 - x0)); };
    auto colorAt = [&](double v, float out[3]) {
        size_t i = 0;
        for (size_t k = 1; k < eff.size(); ++k)
            if (v >= eff[k].lo) i = k;
        auto bandCol = [&](size_t k, float o[3]) {
            if (eff[k].gray) {
                const double sig = stops ? FcSignalAtStops(curve, in.ei, in.fullLevels, v) : v / 100.0;
                o[0] = o[1] = o[2] = (float)std::clamp(sig, 0.0, 1.0);
            } else {
                for (int q = 0; q < 3; ++q) o[q] = eff[k].rgb[q];
            }
        };
        bandCol(i, out);
        if (eff[i].blend && i + 1 < eff.size()) {
            const double a0 = std::max<double>(eff[i].lo, eff[i + 1].lo - (s.stops ? 1.0 : 10.0));
            const double a = eff[i + 1].lo - (eff[i + 1].lo - a0) * std::clamp(eff[i].blendW, 0.02f, 1.0f);
            const float t = (float)std::clamp((v - a) / (eff[i + 1].lo - a), 0.0, 1.0);
            float o2[3];
            bandCol(i + 1, o2);
            for (int q = 0; q < 3; ++q) out[q] += (o2[q] - out[q]) * t;
        }
    };
    for (int x = x0; x < x1; ++x) {
        const double v = lo + (x - x0 + 0.5) / (double)(x1 - x0) * (hi - lo);
        float c[3];
        colorAt(v, c);
        for (int y = 0; y < barH; ++y) px(x, y, c[0], c[1], c[2]);
    }
    // marcas y números con la letra y los grises de los scopes: cada diafragma (o cada 10 %, o cada 100 códigos en
    // 10 bits); con poco sitio, uno de cada dos
    const float text[3] = {0.62f, 0.62f, 0.62f}, tick[3] = {0.45f, 0.45f, 0.45f}, zeroC[3] = {0.9f, 0.9f, 0.9f};
    const bool b10 = !stops && s.bits10;
    const double step = stops ? 1.0 : b10 ? 100.0 / 8.76 : 10.0;
    if (b10) { lo = (0 - 64) / 8.76; hi = (1023 - 64) / 8.76; }  // de 0 a 1023
    const int labelW = ScopeTextWidth(b10 ? "1000" : "+10", scale) + scale * 3;
    const int every = (x1 - x0) / ((hi - lo) / step) < labelW ? 2 : 1;
    for (double v0 = std::ceil((b10 ? lo + 64 / 8.76 : lo) / step) * step; ; v0 += step) {
        const double v = b10 ? v0 - 64 / 8.76 : v0;  // en 10 bits, las marcas en 0, 100, 200... códigos
        if (v > hi + 1e-9) break;
        const int x = X(v);
        const bool zero = stops && std::fabs(v) < 1e-9;
        const float* tc = zero ? zeroC : tick;
        for (int y = barH; y < barH + scale * 3; ++y)
            for (int dx = 0; dx < std::max(1, scale / 2); ++dx) px(x + dx, y, tc[0], tc[1], tc[2]);
        if (((long)std::lround(v0 / step)) % every != 0) continue;
        char t[16];
        if (stops) snprintf(t, sizeof(t), zero ? "0" : "%+d", (int)std::lround(v));
        else if (b10) snprintf(t, sizeof(t), "%d", (int)std::lround(64 + v * 8.76));
        else snprintf(t, sizeof(t), "%d", (int)std::lround(v));
        const int tw = ScopeTextWidth(t, scale);
        const int tx = std::clamp(x - tw / 2, 0, std::max(0, W - tw));
        ScopeDrawText(rgb, W, H, tx, barH + scale * 4, t, scale, zero ? zeroC : text);
    }
    // a r210: 2 bits libres + R10 G10 B10, big-endian, niveles Full
    const int rb = ((W + 63) / 64) * 256;
    std::vector<uint8_t> out((size_t)rb * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float* p = &rgb[((size_t)y * W + x) * 3];
            auto q = [](float f) { return (uint32_t)std::lround(std::clamp(f, 0.0f, 1.0f) * 1023.0f); };
            const uint32_t v = q(p[0]) << 20 | q(p[1]) << 10 | q(p[2]);
            uint8_t* d = &out[(size_t)y * rb + (size_t)x * 4];
            d[0] = (uint8_t)(v >> 24); d[1] = (uint8_t)(v >> 16); d[2] = (uint8_t)(v >> 8); d[3] = (uint8_t)v;
        }
    return out;
}

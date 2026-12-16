// Falso color: curvas de cámara, escalas por diafragmas o IRE y los datos que necesita la GPU.
// Código portable (sin GPU ni interfaz). La GPU (Shaders.h / ShadersMetal.h) hace exactamente lo
// mismo que FcShade, que sirve de referencia para las autopruebas y para exportar .cube.
#pragma once
#include "Config.h"

#include <cstdint>

#include <string>
#include <vector>

enum FcCurve {
    kCurveRec709 = 0,  // señal de vídeo normal: se mide en IRE
    kCurveLogC3,
    kCurveLogC4,
    kCurveSLog3,
    kCurveVLog,
    kCurveCLog2,
    kCurveCLog3,
    kCurveLog3G10,
    kCurveAppleLog,
    kCurveDLog,
    kCurveBMDGen5,
    kCurveLLog,
    kCurveFLog,
    kCurveFLog2,
    kCurveGPLog2,
    kCurveGPLog,
    kCurveProtune,
    kCurveCount
};

const char* FcCurveName(int curve);      // "ARRI LogC4"...
const char* FcCurveKey(int curve);       // para el archivo de configuración: "logc4"...
int FcCurveFromKey(const std::string& key);
bool FcCurveIsLog(int curve);
// Cámaras de una curva: EI que se pueden elegir, los nativos (sin y con el modo) y el modo que tenga
// (DR Expansion / Boost, Enhanced Sensitivity...). Toda curva log tiene al menos una ("Genérica").
struct FcCamera {
    const char* name;
    std::vector<int> eis;
    std::vector<int> nativeOff, nativeOn;
    const char* mode = nullptr;      // nombre del modo, o nullptr si la cámara no lo tiene
    int modeMinEi = 0, modeMaxEi = 0; // EI en los que existe el modo (0 = todos)
    const char* note = nullptr;      // qué se sabe de esta cámara (para la interfaz)
    const char* modeTag = nullptr;   // sufijo de los EI con el modo ("ES")
};
const std::vector<FcCamera>& FcCameras(int curve);
const FcCamera& FcCameraOf(const InputConfig& in);
int FcCameraIndex(int curve, const std::string& name);  // -1 si no está
bool FcModeActive(const InputConfig& in);   // el modo está marcado, la cámara lo tiene y el EI lo admite
bool FcIsNativeEI(const InputConfig& in, int ei);
// Medida de la entrada para su EI y modo actuales (nullptr si no hay), y para escribirla.
const FcMeasure* FcCurrentMeasure(const InputConfig& in);
FcMeasure& FcCurrentMeasureRef(InputConfig& in);

// Curva -> exposición de escena (reflectancia: el gris medio es 0,18). 'e' es el valor de la curva tal
// como lo define el fabricante (0..1).
double FcDecode(int curve, int ei, double e);
double FcEncode(int curve, int ei, double lin);  // inversa (por bisección; la curva es creciente)

// Señal tal como la lee Rotato (0..1 con el rango de la entrada) -> valor de la curva: es la misma
// señal que recibe el LUT, sin conversiones por fabricante.
double FcSignalToCurve(int curve, bool fullLevels, double v);
double FcCurveToSignal(int curve, bool fullLevels, double e);
// Diafragmas respecto al gris medio de una señal v (-30 si no hay luz).
double FcStopsAt(int curve, int ei, bool fullLevels, double v);
// Señal v que corresponde a 'stops' diafragmas.
double FcSignalAtStops(int curve, int ei, bool fullLevels, double stops);

// Límites de una entrada: dónde se quema el sensor y dónde acaba el ruido, como señal v.
struct FcLimits {
    double clipV = 1.0;        // el más alto de los tres canales
    double clipCh[3] = {1, 1, 1};  // por canal (iguales a clipV si no se han medido por separado)
    int clipFrom = 0;   // 0 = sin medir (valor teórico), 1 = publicado por el fabricante, 2 = medido
    double floorV = -1; // -1 = desconocido
    int floorFrom = 0;
    bool modeOn = false;
    // Sin dato publicado ni medida en este EI: se usa la medida de otro EI de la misma cámara y modo (la nativa
    // si está medida, si no la más cercana). 0 = no hace falta.
    int clipFromEi = 0, floorFromEi = 0;
};
FcLimits FcInputLimits(const InputConfig& in);

// ---- datos para la GPU
static const int kFcMaxBands = 64;
static const int kFcTableSize = 4096;
static const float kFcTableMin = -0.08f, kFcTableMax = 1.10f;  // señal v cubierta por la tabla

// Constantes del shader (cbuffer / constant buffer de Metal): mismo orden en los tres sitios.
struct FcParams {
    float tab[4];               // vMin, vMax, tamaño de la tabla, número de tramos
    float misc[4];              // modo (1 = diafragmas), 0, aviso de canal (0/1), 0
    float clipRgb[4];           // color de quemado
    float clipCh[4];            // quemado de cada canal R, G, B (señal)
    float band[kFcMaxBands][4]; // inicio, opciones (1 = degradado, 2 = gris), parte del tramo en degradado, 0
    float col[kFcMaxBands][4];
};

struct FcBuilt {
    FcParams p = {};
    std::vector<float> table;   // exposición lineal para kFcTableSize valores de señal (solo modo diafragmas);
                                // se interpola en lineal y luego se pasa a diafragmas (exacto también en el pie)
    std::string note;           // aviso para la interfaz (escala que no cuadra con la entrada...)
};

// Prepara una escala para una entrada concreta (curva, EI, niveles, quemado y ruido medidos).
// Si la escala es por diafragmas y la entrada es Rec 709, se usa 'ireFallback'.
FcBuilt FcBuild(const FcScale& s, const InputConfig& in, const FcScale* ireFallback);
// Lo que hace el shader, en la CPU (para comprobarlo y para exportar).
void FcShade(const FcBuilt& b, const float rgb[3], float out[3]);

// Escalas de serie.
std::vector<FcScale> FcBuiltinScales();
void FcEnsureScales(AppConfig& c);
const FcScale* FcFindScale(const AppConfig& c, const std::string& id);
// Tramos efectivos (con el quemado y el ruido ya colocados) para dibujar la leyenda.
std::vector<FcBand> FcEffectiveBands(const FcScale& s, const InputConfig& in);
// Posición del quemado de una entrada en las unidades de la escala (diafragmas o % IRE).
double FcClipX(const FcScale& s, const InputConfig& in);
// Inicio de un tramo en las unidades de la escala, con el quemado de la entrada ya aplicado.
inline double FcBandAbs(const FcBand& b, double clipX) { return b.fromClip ? clipX + b.lo : b.lo; }
// Ordena: primero los anclados al gris (el primero sin inicio), luego los anclados al quemado.
void FcSortBands(FcScale& s);
// Leyenda de la escala (barra de colores con los diafragmas o los % debajo) como imagen RGB 10 bits en
// formato r210 (big-endian, niveles Full), para subirla como una entrada más y dibujarla como capa.
// Con la letra y los grises de los scopes, al tamaño W x H con que se dibuja.
std::vector<uint8_t> FcLegendImage(const FcScale& s, const InputConfig& in, int W, int H);
// Columna de la leyenda (W x H) donde cae el valor v de la escala (Stops o %).
int FcLegendX(const FcScale& s, const InputConfig& in, int W, int H, double v);
// Escala como texto (mismo formato que en rotato.ini) para guardarla en un archivo propio.
std::string FcScaleToText(const FcScale& s);
bool FcScaleFromText(const std::string& text, FcScale& out);
bool FcScaleSetKey(FcScale& s, const std::string& key, const std::string& val);

// ---- importar y exportar
// .tfc4 de Nobe OmniScope: sus posiciones son % IRE de la señal, que se pasan a diafragmas con la
// curva indicada (Rec 709 = la escala queda en IRE). Se trabaja con el texto: la interfaz lee y
// escribe los archivos (rutas con acentos en Windows).
bool FcParseTfc4(const std::string& text, const std::string& name, int curve, int ei, FcScale& out, std::string& err);
bool FcTfc4Text(const FcScale& s, const InputConfig& in, std::string& out, std::string& err);
// LUT 3D .cube (33 o 65 puntos) con la escala para una entrada. Entrada del LUT: la señal 0..1.
bool FcCubeText(const FcScale& s, const InputConfig& in, const FcScale* ireFallback, int size, std::string& out,
                std::string& err);

// Medidas sobre un fotograma (fmt como en Compositor::UploadInput). Devuelven la señal v o -1.
// Quemado: el código más alto en el que se apilan muestras (algo quemado en cuadro).
// Ruido: percentil 99,5 de los canales con la tapa puesta.
double FcMeasureClip(const uint8_t* p, int w, int h, int rb, int fmt, bool fullLevels, double perChannel[3] = nullptr);
double FcMeasureFloor(const uint8_t* p, int w, int h, int rb, int fmt, bool fullLevels);

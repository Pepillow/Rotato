// Configuración y geometría de layouts. Código portable (sin Windows ni DeckLink)
// para que se pueda reutilizar tal cual en la versión macOS.
#pragma once
#include <map>
#include <string>
#include <vector>

// Medida hecha en la propia señal (código normalizado como lo lee Rotato, -1 = sin medir): dónde se
// quema el sensor (y cada canal R, G, B, que el balance de blancos puede dejar en códigos distintos) y
// hasta dónde llega el ruido con la tapa puesta.
struct FcMeasure {
    float clipV = -1;
    float floorV = -1;
    float clipCh[3] = {-1, -1, -1};
};

// Clave de una medida: el quemado depende del EI y del modo de la cámara.
inline std::string FcMeasureKey(int ei, bool mode) { return std::to_string(ei) + (mode ? ":1" : ":0"); }

struct InputConfig {
    int device = -1;               // índice del conector en esta sesión
    std::string conn;              // identificador estable del conector (ver IConnector::Id)
    std::string name;              // etiqueta (solo informativa por ahora)
    float crop[4] = {0, 0, 1, 1};  // x y w h normalizados: zoom para quitar menús de cámara
    bool fullLevels = false;       // entrada en niveles Full (0-1023) en vez de Vídeo (64-940); RGB o YUV
    // False Color: curva de la señal (FcCurve en FalseColor.h; 0 = Rec 709), cámara de esa curva
    // (FcCameras; 0 = la primera), EI y modo de la cámara (DR Expansion / Boost en DJI y Panasonic,
    // Enhanced Sensitivity en ALEXA 35). Las medidas se guardan por EI y modo.
    int curve = 0;
    int camera = 0;
    std::string cameraName;  // solo al leer: la cámara se guarda por su nombre
    int ei = 800;
    bool mode = false;
    std::map<std::string, FcMeasure> measures;
};

// False Color: escala por tramos. Cada tramo empieza en 'lo' (diafragmas respecto al gris medio, o
// % IRE en las escalas IRE) y llega hasta el siguiente. 'blend': degradado hasta el color del
// tramo siguiente; 'gray': el tramo muestra la imagen en gris en vez de un color.
// 'fromClip': el tramo va anclado al quemado de cada cámara en vez de al gris medio; 'lo' es entonces
// la distancia al quemado (negativa: -1/3 = un tercio antes de quemar). Así unas altas luces con varios
// colores caen siempre justo debajo del quemado, también en cámaras con menos margen.
// Un tramo anclado lleva también su fin ('hi', relativo al quemado): conserva su anchura y se coloca
// encima de los del gris medio en cada cámara. 'blendW': qué parte del tramo ocupa el degradado hacia el
// siguiente (1 = todo el tramo, 0,2 = solo el último 20 %).
struct FcBand {
    float lo = 0;
    float hi = 0;
    float rgb[3] = {0.5f, 0.5f, 0.5f};
    bool blend = false;
    float blendW = 1.0f;
    bool gray = false;
    bool fromClip = false;
};

struct FcScale {
    std::string id, name;           // de serie: "rotato", "ire"; del usuario: "f1", "f2"...
    bool stops = true;              // true = diafragmas (curvas log), false = % IRE
    bool bits10 = false;            // escala IRE que se muestra en códigos de 10 bits (0 IRE = 64, 100 IRE = 940)
    std::vector<FcBand> bands;      // ordenados por 'lo'; el primero cubre todo lo que queda por debajo
    // Aviso de quemado: tramo anclado al quemado del sensor de cada entrada, 'margin' por debajo
    // (diafragmas o puntos IRE), y cualquier canal R, G o B quemado en el mismo color.
    bool clipOn = true;
    float clipMargin = 1.0f / 3.0f;
    float clipRgb[3] = {1.0f, 0.0f, 0.0f};
    // Sin información: anclado al ruido de fondo (publicado o medido con la tapa puesta).
    bool floorOn = true;
    float floorMargin = 0;
    float floorRgb[3] = {0.35f, 0.0f, 0.5f};
    bool builtin = false;
};

enum class FitMode { Fit, Fill, Stretch };

// Escalado de una capa: filtro, anti-ringing y nitidez.
//  scaler: 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4.
//  sharpen: compensación de la pérdida de detalle del escalado, integrada en el filtro
//  (0 = ninguna; 0,2 deja plana la respuesta al ampliar, medido; más allá, realza).
struct ScaleSettings {
    int scaler = 0;
    float antiRing = 0.8f;
    float sharpen = 0.0f;
};

// Preset de escalado. Los de serie tienen id fijo; los del usuario, "u1", "u2"...
// Las capas guardan el id: si se cambia un preset, cambian todas las capas que lo usan.
struct ScalePreset {
    std::string id, name;
    ScaleSettings s;
    bool builtin = false;
};

// Scope (subcapa de tipo 2): qué mide y cómo se ve.
enum ScopeType { kScopeWaveform, kScopeVector, kScopeSatLum, kScopeChannel, kScopeSandClock, kScopeCie, kScopeTypes };
struct ScopeConfig {
    int type = kScopeWaveform;
    // Waveform: 0 Luma, 1 RGB, 2 YCbCr (en tres), 3 Parade (RGB en tres). Vectorscopio: 0 YUV, 1 HSL.
    // Channel Plot: 0 R/G, 1 G/B, 2 R/B, 3 Y/Cb, 4 Y/Cr, 5 Cb/Cr. CIE: espacio de la señal 0 Rec 709, 1 P3, 2 Rec 2020.
    int mode = 0;
    int scale = 0;            // Waveform y Sat/Lum: 0 IRE, 1 10 bits, 2 Stops (curva log de la entrada, sin el LUT)
    bool grid = true;         // retícula
    bool afterLut = false;    // mide la imagen con el LUT de su capa
    float intensity = 0.5f;   // brillo de la traza, 0..1
    float bg = 0.7f;          // opacidad del fondo negro, 0..1
    int zoom = 1;             // vectorscopio: 1 o 2
    bool skin = true;         // vectorscopio: indicador de piel
    bool boxes75 = true;      // vectorscopio: cajas al 75 % (si no, al 100 %)
    float gridAlpha = 1.0f;   // opacidad de la retícula, 0..1
    bool rotate = true;       // gira con su capa (monitor girado)
    bool peaks = true;        // Waveform: marcas de máximo y mínimo de cada canal, con su valor
    int zone = 0;             // vectorscopio: 0 toda la imagen, 1 bajas, 2 medias, 3 altas (por tercios de luminancia)
    int cieCheck = 1;         // CIE: en magenta lo que cae fuera de 0 nada, 1 Rec 709, 2 P3, 3 Rec 2020
};
bool SameScope(const ScopeConfig& a, const ScopeConfig& b);

struct LayerConfig {
    int input = 0;                 // id de la entrada ([input N])
    float cell[4] = {0, 0, 1, 1};  // celda en coordenadas normalizadas de la salida
    int rotation = 0;              // 0, 90, 180, 270 (sentido horario)
    FitMode fit = FitMode::Fit;
    // Recorte propio de la capa (sustituye al de la entrada). Permite sacar
    // varias imágenes de una misma señal, p. ej. una señal multiview.
    int cropMode = 0;              // 0 = usa el de la entrada, 1 = normalizado, 2 = píxeles
    float crop[4] = {0, 0, 1, 1};
    int id = 0;                    // número fijo de la capa dentro del layout ("Capa 3"), da su color
    bool cropLock = true;          // el recorte mantiene la proporción de la imagen (zoom sin deformar)
    bool cropOn = true;            // recorte activo (al desactivarlo se recuerda para volver a activarlo)
    // Escalado: preset ("auto" = según cuánto se amplía o reduce la capa) y, si se ha tocado a
    // mano, valores propios de esta capa.
    std::string scale = "auto";
    bool scaleCustom = false;
    ScaleSettings custom;
    std::string lut;               // LUT de la biblioteca ("l1"...), vacío = sin LUT
    std::string fc;                // escala de falso color ("rotato"...), vacío = imagen normal
    bool fcAfterLut = false;       // el falso color mide la imagen ya con el LUT de la capa (si no, la señal de la cámara)
    // 0 = imagen de la entrada; 1 = leyenda del falso color (barra con los colores y los diafragmas de la
    // escala 'fc', con la curva y el quemado de la entrada 'input'); 2 = scope.
    int kind = 0;
    // Subcapa: pertenece a la capa con este id (0 = capa normal). Sigue su entrada (y su escala, la leyenda),
    // se dibuja delante de ella y se va con ella.
    int parent = 0;
    // Anclada: su sitio es 'rel' (x y w h dentro de la celda de su capa, 0..1) y se mueve y escala con la capa.
    // rel[2] < 0: aún sin calcular (se saca de 'cell' la primera vez).
    bool anchored = true;
    float rel[4] = {0, 0, -1, -1};
    bool hidden = false;           // capa deshabilitada (no se dibuja, pero no se borra); en una capa con subcapas, solo su imagen
    ScopeConfig scope;             // kind == 2
    bool scopeHiRes = true;        // sus scopes (o este, si es una capa de scope) a resolución completa
    bool gamut = false;            // aviso fuera de rango: rayas sobre lo que se sale de 0-100 %
    std::vector<float> pins;       // marcadores fijos: pares u v en la imagen de la entrada (0..1), hasta 8
};

struct ExtWindowConfig {
    std::string layout;
    bool open = true;
};

// LUT de la biblioteca: los .cube cargados alguna vez, para elegirlos rápido en cualquier capa.
struct LutEntry {
    std::string id;                // "l1", "l2"...
    std::string path;              // ruta del .cube (UTF-8)
};

struct LayoutConfig {
    std::string name;
    std::vector<LayerConfig> layers;
    int preset = -1;               // plantilla de origen (para "Restablecer"), -1 = propio
    std::vector<LayerConfig> saved;// versión guardada: punto de "Restablecer" (vacío = no guardado)
    int uid = 0;                   // identificador interno (no se guarda), para la interfaz
    // Reparto automático: las capas se reparten el lienzo (izquierda a derecha, arriba abajo) al añadir una. Se
    // desactiva al mover o redimensionar una capa a mano; "Repartir capas" lo vuelve a activar.
    bool autoLayout = false;
};

static const int kMaxInputs = 8;   // entradas globales: Entrada 1..8

struct OutputConfig {
    int device = -1;               // índice del conector en esta sesión
    std::string conn;              // identificador estable del conector
    std::string mode = "auto";     // "auto" = misma cadencia/formato que la primera entrada
    int preroll = 2;               // fotogramas en cola en la tarjeta: lo sube el programa solo si hay tardíos (AutoLatency)
    bool tenBit = true;            // entrada y salida en 10 bits (v210)
};

struct AppConfig {
    OutputConfig output;
    std::map<int, InputConfig> inputs;
    std::vector<LayoutConfig> layouts;
    std::vector<LayoutConfig> templates;  // plantillas del usuario
    int startLayout = 0;
    bool autoPreview = true;       // capturar los conectores libres para ver su imagen
    std::vector<int> released;     // conectores que el usuario ha liberado
    std::vector<ScalePreset> scalePresets;  // de serie (quizá ajustados) y del usuario
    std::vector<LutEntry> luts;             // biblioteca de LUTs
    std::vector<FcScale> fcScales;          // escalas de falso color (de serie y del usuario)
    std::string fcDefaultStops = "rotato";  // escala que sale al activar el falso color (curva log)
    std::string fcDefaultIre = "ire";       // ... y con Rec 709
    // Ventanas virtuales (para otros monitores): el layout que muestra cada una (por nombre) y si está abierta
    std::vector<ExtWindowConfig> extWindows;
    // Último ajuste de cada tipo de scope: el siguiente que se añade sale así (Restablecer vuelve al de fábrica)
    std::map<int, ScopeConfig> scopeDefaults;
    bool extOpen = false;    // versiones anteriores (una sola ventana): solo se leen
    std::string extLayout;
};

// Presets de escalado de serie, con sus valores de fábrica.
std::vector<ScalePreset> BuiltinScalePresets();
// Añade los presets de serie que falten (configuración nueva o antigua).
void EnsureScalePresets(AppConfig& c);
const ScalePreset* FindScalePreset(const AppConfig& c, const std::string& id);
// Id del preset que usa "Automático" para una capa ampliada o reducida 'zoom' veces.
const char* AutoScalePresetId(float zoom);
// Ajustes efectivos de una capa; 'usedId' recibe el preset aplicado ("" si son propios).
ScaleSettings ResolveScale(const AppConfig& c, const LayerConfig& l, float zoom, std::string* usedId = nullptr);

// Geometría de la plantilla k aplicada a 'n' capas (para crear y para restablecer).
LayoutConfig PresetLayout(int k);
const char* PresetName(int k);
int PresetCount();
// Reparte n capas en una rejilla (restablecer un layout propio).
void GridGeometry(std::vector<LayerConfig>& layers);
// Mantiene la celda dentro de la salida y con un tamaño mínimo.
void ClampCell(float* c);
int NextLayerId(const LayoutConfig& L);
// Iguales en lo que se ve (entrada, celda, giro, encaje, recorte)
bool SameLayers(const std::vector<LayerConfig>& a, const std::vector<LayerConfig>& b);
// Rejilla de cols x rows. 'vertical' = monitor girado 90° a la izquierda: la rejilla se
// reparte sobre la pantalla en vertical y cada capa va girada 90°.
LayoutConfig GridLayout(int cols, int rows, bool vertical, const std::vector<int>& inputs);

bool LoadConfig(const std::string& path, AppConfig& cfg, std::string& err);
bool SaveConfig(const std::string& path, const AppConfig& cfg);
// Layouts de partida (side by side, quad, apiladas...) sobre las entradas 0,1,2.
std::vector<LayoutConfig> DefaultLayouts();

// Resultado de colocar una capa: rectángulo destino en píxeles de salida,
// recorte final de la fuente y factor de escala para el filtro Lanczos.
struct LayerPlacement {
    float dest[4];   // x y w h en píxeles de salida (enteros)
    float crop[4];   // recorte normalizado final de la fuente
    float kscale[2]; // píxeles de fuente por píxel de destino en ejes s,t (>=1 cuando se reduce)
    float zoom;      // cuánto se amplía (>1) o reduce (<1) la imagen, media de los dos ejes
    int rotation;
};

// Subcapas (solo la leyenda del False Color): quita las que se han quedado sin su capa (o sin False Color), les pasa
// la entrada y la escala de su capa y las coloca dentro de su celda. Los scopes que eran subcapas (versiones
// anteriores) pasan a ser capas, justo delante de la suya, con su entrada, recorte, giro y LUT.
// Devuelve true si ha cambiado algo.
bool SyncSubLayers(LayoutConfig& L);
// Reparte las capas por el lienzo en una rejilla (1, 2 lado a lado, 3 en columnas, 2x2, 3x2, 3x3...), en el orden
// de la lista (de la de delante a la del fondo), de izquierda a derecha y de arriba abajo. Con las capas giradas (monitor vertical), en vertical.
void TileLayers(LayoutConfig& L);
// Índice de la capa con este id (-1 si no está).
int LayerIndexById(const std::vector<LayerConfig>& layers, int id);
// Orden de dibujo, del fondo al frente: cada capa seguida de sus subcapas ancladas (delante de ella); las subcapas
// sueltas, en su sitio del vector como una capa más.
std::vector<int> DrawOrder(const std::vector<LayerConfig>& layers);
// 'rel' a partir de la celda de la subcapa y la de su capa.
void ComputeRel(LayerConfig& sub, const LayerConfig& owner);

bool PlaceLayer(const LayerConfig& layer, const InputConfig& input,
                int srcW, int srcH, int outW, int outH, LayerPlacement& out);

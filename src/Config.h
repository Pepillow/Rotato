// Configuración y geometría de layouts. Código portable (sin Windows ni DeckLink)
// para que se pueda reutilizar tal cual en la versión macOS.
#pragma once
#include <map>
#include <string>
#include <vector>

struct InputConfig {
    int device = -1;               // índice del conector en esta sesión
    std::string conn;              // identificador estable del conector (ver IConnector::Id)
    std::string name;              // etiqueta (solo informativa por ahora)
    float crop[4] = {0, 0, 1, 1};  // x y w h normalizados: zoom para quitar menús de cámara
    bool fullLevels = false;       // entrada en niveles Full (0-1023) en vez de Vídeo (64-940); RGB o YUV
};

enum class FitMode { Fit, Fill, Stretch };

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
};

struct LayoutConfig {
    std::string name;
    std::vector<LayerConfig> layers;
    int preset = -1;               // plantilla de origen (para "Restablecer"), -1 = propio
    std::vector<LayerConfig> saved;// versión guardada: punto de "Restablecer" (vacío = no guardado)
    int uid = 0;                   // identificador interno (no se guarda), para la interfaz
};

static const int kMaxInputs = 8;   // entradas globales: Entrada 1..8

struct OutputConfig {
    int device = -1;               // índice del conector en esta sesión
    std::string conn;              // identificador estable del conector
    std::string mode = "auto";     // "auto" = misma cadencia/formato que la primera entrada
    int preroll = 2;               // fotogramas en cola en la tarjeta (2 = baja latencia)
    float sharpen = 0.0f;          // pre-enfoque 0..2 (para monitores 4K que reciben 1080)
    int scaler = 0;                // 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4
    float antiRing = 0.8f;         // 0..1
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
};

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
    int rotation;
};

bool PlaceLayer(const LayerConfig& layer, const InputConfig& input,
                int srcW, int srcH, int outW, int outH, LayerPlacement& out);

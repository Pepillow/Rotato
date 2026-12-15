// Lo que Rotato necesita del sistema: ventana con la interfaz (Dear ImGui), diálogos, rutas,
// fuentes y el vigilante. Una implementación por plataforma: PlatformWin.cpp (Windows, Direct3D 11)
// y PlatformMac.mm (macOS, Metal). El resto del programa no sabe en qué sistema está.
#pragma once
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

class Compositor;

// Programa principal (App.cpp), común a todas las plataformas.
int RotatoMain(int argc, char** argv);

namespace plat {

// ---- proceso y archivos
std::string ConfigPath(const char* file);   // carpeta de ajustes del usuario (+ archivo)
std::string BundledPath(const char* name);  // recurso incluido con la app (junto al .exe o dentro del .app)
void MakeDir(const std::string& path);
FILE* OpenFile(const std::string& utf8Path, const char* mode);  // rutas UTF-8 con acentos
void SetNoDialogs(bool on);                 // autoprueba: sin ventanas modales
void ShowError(const std::string& msg);
// Diálogo de abrir archivo; "" si se cancela. 'ext' sin punto ("cube").
// Varias extensiones separadas por ';' ("mov;mp4;png").
std::string ChooseFile(const char* title, const char* filterName, const char* ext);
// Archivos soltados en la ventana principal desde el último fotograma (y dónde, en coordenadas de ImGui).
bool TakeDroppedFiles(std::vector<std::string>& files, float& x, float& y);
void OpenFolder(const std::string& path);  // en el Explorador o el Finder
// Diálogo de guardar; "" si se cancela. Añade la extensión si falta.
std::string ChooseSaveFile(const char* title, const char* filterName, const char* ext, const std::string& defaultName);
// Vigilante: segunda copia sin ventana que, si Rotato muere sin cerrar, deja la salida en negro.
void StartGuardian();

// ---- fuentes del sistema para la interfaz (rutas vacías si no hay)
struct Fonts {
    std::string regular, bold, icons;  // icons: iconos en E700-E900 (Segoe Fluent/MDL2 en Windows)
};
Fonts SystemFonts();

// ---- ventana principal con ImGui
// Crea la ventana y los backends de ImGui (el contexto de ImGui ya debe existir).
bool CreateMainWindow(int w, int h, bool maximized, Compositor& comp, std::string& err);
float WindowDpi();                    // escala de la interfaz (1 = 100 %)
float FontRasterScale();              // resolución a la que dibujar las fuentes (2 en Retina; 1 en Windows)
bool PumpEvents();                    // procesa eventos; false si hay que cerrar
float TakeDpiChange();                // > 0: la escala ha cambiado (otra pantalla, ajustes)
void SetWindowSize(int w, int h);     // autoprueba
void InvalidateFontTexture();         // tras rehacer las fuentes
void BeginFrame(std::mutex& gpu);     // antes de ImGui::NewFrame
// Dibuja la interfaz y la presenta. Con 'screenshot' no vacío guarda la imagen (PPM) ahí.
void EndFrame(std::mutex& gpu, const std::string& screenshot);
void DestroyMainWindow();

// ---- ventana externa: otro layout en otro monitor del ordenador. Se arrastra al monitor y doble clic (o F)
// la pone a pantalla completa; Esc la devuelve a ventana. El lienzo es su tamaño en píxeles.
// Ventanas virtuales (hasta kExtWindows): cada una con su layout, para llevarla a otro monitor.
constexpr int kExtWindows = 4;
bool ExtWindowOpen(int i, const char* title);   // la crea o la muestra
void ExtWindowClose(int i);
bool ExtWindowIsOpen(int i);                    // false si el usuario la ha cerrado
void ExtWindowSize(int i, int& w, int& h);      // píxeles del lienzo (0 si no hay ventana)
bool ExtWindowFullscreen(int i);
void ExtWindowSetFullscreen(int i, bool on);
// Copia la imagen (Compositor::ViewNativeTexture, del tamaño de ExtWindowSize) a la ventana. Con 'gpu' tomado.
void ExtWindowPresent(int i, void* viewTexture, int w, int h);

}  // namespace plat

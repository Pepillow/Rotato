// Rotato: LUT 3D en formato .cube (Resolve/Adobe). Código portable.
#pragma once
#include <string>
#include <vector>

struct Lut3D {
    int size = 0;                   // puntos por eje (17, 33, 65...)
    std::vector<float> rgb;         // size^3 * 3, con R variando más rápido, luego G, luego B
    float domainMin[3] = {0, 0, 0};
    float domainMax[3] = {1, 1, 1};
    std::string title;
    bool from1D = false;            // venía de un LUT 1D (convertido a 3D)
};

// Lee un .cube. Acepta LUT_3D_SIZE (2-129), DOMAIN_MIN/MAX, TITLE y comentarios. Un LUT 1D
// (LUT_1D_SIZE) se convierte a 3D de 33 puntos. 'path' en UTF-8.
bool LoadCube(const std::string& path, Lut3D& out, std::string& err);
// Lee un .cube desde texto (para las pruebas).
bool ParseCube(const std::string& text, Lut3D& out, std::string& err);
// Aplica el LUT en la CPU con interpolación tetraédrica (la misma que la GPU; para pruebas).
void ApplyLut(const Lut3D& lut, const float in[3], float out[3]);
// Nombre de archivo sin carpeta.
std::string LutFileName(const std::string& path);

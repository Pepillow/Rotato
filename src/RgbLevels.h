// Rotato: deducción de los niveles de una señal RGB 10 bits (r210) mirando la imagen.
// Sin dependencias, para poder probarla aparte con imágenes reales.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Devuelve +1 si parece Full (0-1023), -1 si parece Vídeo (64-940) y 0 si no se puede saber.
//
// Full se delata por muestras claramente fuera de 64-940.
// Vídeo se delata porque no hay nada fuera de 64-940 y además algo está recortado justo en
// el borde del rango legal: altas luces apiladas en 940 (un fuego, una ventana, el cielo) o
// negros apilados en 64. En Full ese recorte estaría en 1023 o en 0, no en 940 o 64. Un plano
// sin nada recortado (oscuro, de poco contraste) no permite saberlo.
inline int GuessRgbLevels(const uint8_t* p, int w, int h, int rb, int stepY = 16, int stepX = 4) {
    std::vector<uint32_t> hist(1024, 0);
    size_t total = 0;
    for (int y = 0; y < h; y += stepY) {
        const uint8_t* row = p + (size_t)y * rb;
        for (int x = 0; x < w; x += stepX) {
            const uint8_t* q = row + (size_t)x * 4;
            uint32_t v = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
            ++hist[v & 1023];
            ++hist[(v >> 10) & 1023];
            ++hist[(v >> 20) & 1023];
            total += 3;
        }
    }
    if (!total) return 0;
    auto count = [&](int a, int b) {
        size_t n = 0;
        for (int i = a; i <= b; ++i) n += hist[i];
        return n;
    };
    const double t = (double)total;
    const double outside = count(0, 47) + count(957, 1023);        // claramente fuera de 64-940
    const double fullClip = count(0, 3) + count(1020, 1023);         // recortado en 0 o 1023
    if (outside / t >= 0.02 || (outside / t >= 0.002 && fullClip / t >= 0.001)) return +1;

    // A partir de aquí: ¿hay recorte justo en el borde legal?
    const double over = count(945, 1023), under = count(0, 59);
    if (over / t > 0.0005 || under / t > 0.0005) return 0;          // algo pasa del rango: no es legal limpio

    // Altas luces: densidad por código en 937-940 frente a la de 880-930 justo por debajo.
    const double hiPile = count(937, 940), hiBelow = count(880, 930) / 51.0;
    const bool clipHigh = hiPile / t >= 0.003 && hiPile / 4.0 >= 6.0 * hiBelow + 1;
    // Negros: densidad en 64-67 frente a 70-120.
    const double loPile = count(64, 67), loAbove = count(70, 120) / 51.0;
    const bool clipLow = loPile / t >= 0.003 && loPile / 4.0 >= 6.0 * loAbove + 1;
    return clipHigh || clipLow ? -1 : 0;
}

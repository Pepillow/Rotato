// Rotato: seguimiento de niveles (Full/Vídeo) y profundidad real de una captura, común a
// todos los fabricantes. El análisis (Levels.h) se hace fuera del cerrojo de la captura y el
// resultado se aplica dentro.
#pragma once
#include "Levels.h"
#include "VideoIO.h"

#include <chrono>

struct LevelTracker {
    int guess = 0;   // +1 Full, -1 Vídeo, 0 sin saber (con memoria)
    int age = 0;     // mediciones sin veredicto desde el último
    int fmt = -1;    // formato del último fotograma

    // ¿Toca medir este fotograma? (uno de cada 25)
    static bool Due(uint64_t framesWithSignal) { return framesWithSignal % 25 == 0; }

    // Aplica una medición (o ninguna, measured = nullptr) al estado. Llamar con el cerrojo tomado.
    // Un veredicto se mantiene unas 12 mediciones (≈12 s a 25p) aunque el plano deje de delatarlo
    // (un plano oscuro tras uno con el fuego recortado); un veredicto contrario lo sustituye.
    void Apply(int frameFmt, const FrameLevels* measured, CaptureStatus& st) {
        if (frameFmt != fmt) { guess = 0; age = 0; st.contentBits = 0; }  // cambio de formato: de cero
        fmt = frameFmt;
        if (measured) {
            if (measured->levels != 0) { guess = measured->levels; age = 0; }
            else if (guess != 0 && ++age > 12) guess = 0;
            if (measured->bits) st.contentBits = measured->bits;
        }
        if (frameFmt == 0) st.contentBits = 0;  // captura en 8 bits: no hay nada que medir
        st.looksFull = guess == 1;
        st.looksLegal = guess == -1;
    }
};

// Huella de un fotograma (muestreada: una de cada 4 líneas, una de cada 8 palabras). Dos
// fotogramas con la misma huella son, a efectos prácticos, el mismo: la fuente lo ha repetido.
inline uint64_t FrameFingerprint(const uint8_t* p, int rowBytes, int h) {
    uint64_t f = 1469598103934665603ull;  // FNV-1a
    const int words = rowBytes / 4;
    for (int y = 0; y < h; y += 4) {
        const uint32_t* row = (const uint32_t*)(p + (size_t)y * rowBytes);
        for (int x = (y / 4) % 8; x < words; x += 8) {
            f ^= row[x];
            f *= 1099511628211ull;
        }
    }
    return f;
}

// Cuenta los fotogramas que llegan repetidos (la fuente no da abasto: un reproductor que no
// decodifica a tiempo repite el último fotograma por SDI). Llamar con el cerrojo tomado.
struct RepeatTracker {
    uint64_t last = 0;
    bool has = false;
    int frames = 0, repeats = 0;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();

    void Add(uint64_t fp, CaptureStatus& st) {
        if (has) {
            ++frames;
            repeats += fp == last;
        }
        last = fp;
        has = true;
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - t0).count();
        if (dt >= 2.0) {  // ventana de 2 s
            st.repeatsPerSec = repeats / dt;
            st.repeatFraction = frames ? (double)repeats / frames : 0;
            frames = repeats = 0;
            t0 = now;
        }
    }
    void Reset(CaptureStatus& st) {
        has = false;
        frames = repeats = 0;
        t0 = std::chrono::steady_clock::now();
        st.repeatsPerSec = st.repeatFraction = 0;
    }
};

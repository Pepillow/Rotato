// Rotato: seguimiento de niveles (Full/Vídeo) y profundidad real de una captura, común a
// todos los fabricantes. El análisis (Levels.h) se hace fuera del cerrojo de la captura y el
// resultado se aplica dentro.
#pragma once
#include "Levels.h"
#include "VideoIO.h"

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

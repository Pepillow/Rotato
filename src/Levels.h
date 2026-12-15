// Rotato: deducción de los niveles de una señal (Vídeo 64-940 o Full 0-1023) mirando la imagen.
// Sin dependencias, para poder probarla aparte con imágenes reales.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Histograma de códigos de 10 bits de unas cuantas muestras del cuadro.
struct LevelHist {
    std::vector<uint32_t> h = std::vector<uint32_t>(1024, 0);
    size_t total = 0;
    void Add(uint32_t c) { ++h[c & 1023]; ++total; }
    size_t Count(int a, int b) const {
        size_t n = 0;
        for (int i = a; i <= b; ++i) n += h[i];
        return n;
    }
};

// RGB 10 bits (r210, big-endian): los tres canales.
inline LevelHist HistR210(const uint8_t* p, int w, int h, int rb, int stepY = 16, int stepX = 4) {
    LevelHist H;
    for (int y = 0; y < h; y += stepY) {
        const uint8_t* row = p + (size_t)y * rb;
        for (int x = 0; x < w; x += stepX) {
            const uint8_t* q = row + (size_t)x * 4;
            uint32_t v = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
            H.Add(v);
            H.Add(v >> 10);
            H.Add(v >> 20);
        }
    }
    return H;
}

// RGB 10 bits DPX (AJA, big-endian): R10 G10 B10 y 2 bits libres abajo.
inline LevelHist HistDPX(const uint8_t* p, int w, int h, int rb, int stepY = 16, int stepX = 4) {
    LevelHist H;
    for (int y = 0; y < h; y += stepY) {
        const uint8_t* row = p + (size_t)y * rb;
        for (int x = 0; x < w; x += stepX) {
            const uint8_t* q = row + (size_t)x * 4;
            uint32_t v = ((uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]) >> 2;
            H.Add(v);
            H.Add(v >> 10);
            H.Add(v >> 20);
        }
    }
    return H;
}

// YUV: además de la luma se reconstruye el RGB (Rec.709, leyendo los códigos como Vídeo). Si el
// origen recortó en RGB legal (un fuego con el rojo quemado), el canal recortado se apila en 940
// aunque la luma no llegue: el azul del fuego no está recortado y la luma se queda en 936.
struct YuvHist {
    LevelHist luma, rgb;
    void AddPair(uint32_t y0, uint32_t y1, uint32_t cb, uint32_t cr) {
        y0 &= 1023; y1 &= 1023; cb &= 1023; cr &= 1023;
        luma.Add(y0);
        luma.Add(y1);
        const double Cb = ((double)cb - 512.0) / 896.0 * 876.0, Cr = ((double)cr - 512.0) / 896.0 * 876.0;
        const double dr = 1.5748 * Cr, dg = -0.1873 * Cb - 0.4681 * Cr, db = 1.8556 * Cb;
        for (uint32_t y : {y0, y1})
            for (double d : {dr, dg, db}) {
                double v = (double)y + d;
                rgb.Add((uint32_t)(v < 0 ? 0 : v > 1023 ? 1023 : (int)(v + 0.5)));
            }
    }
};

// YUV 10 bits (v210). Grupo de 6 píxeles en 4 palabras: Cb0 Y0 Cr0 | Y1 Cb1 Y2 | Cr1 Y3 Cb2 | Y4 Cr2 Y5
inline YuvHist HistV210(const uint8_t* p, int w, int h, int rb, int stepY = 16) {
    YuvHist H;
    for (int y = 0; y < h; y += stepY) {
        const uint32_t* row = (const uint32_t*)(p + (size_t)y * rb);
        for (int g = 0; g * 6 + 5 < w; ++g) {
            const uint32_t* q = row + g * 4;
            H.AddPair(q[0] >> 10, q[1], q[0], q[0] >> 20);
            H.AddPair(q[1] >> 20, q[2] >> 10, q[1] >> 10, q[2]);
            H.AddPair(q[3], q[3] >> 20, q[2] >> 20, q[3] >> 10);
        }
    }
    return H;
}

// YUV 8 bits (UYVY), pasado a escala de 10 bits (16 -> 64, 235 -> 940).
inline YuvHist HistUYVY(const uint8_t* p, int w, int h, int rb, int stepY = 16) {
    YuvHist H;
    for (int y = 0; y < h; y += stepY) {
        const uint8_t* q = p + (size_t)y * rb;
        for (int x = 0; x + 1 < w; x += 2, q += 4)
            H.AddPair((uint32_t)q[1] << 2, (uint32_t)q[3] << 2, (uint32_t)q[0] << 2, (uint32_t)q[2] << 2);
    }
    return H;
}

// ¿Hay algo apilado justo en el borde legal? Densidad por código en el borde frente a la de al lado.
inline bool PileAt(const LevelHist& H, int a, int b, int na, int nb, double factor = 6.0, double minFrac = 0.003) {
    const double t = (double)H.total;
    const double pile = (double)H.Count(a, b), side = (double)H.Count(na, nb) / double(nb - na + 1);
    return pile / t >= minFrac && pile / double(b - a + 1) >= factor * side + 1;
}

// +1 si parece Full, -1 si parece Vídeo, 0 si no se puede saber.
//
// Full se delata por muestras claramente fuera de 64-940.
// Vídeo se delata porque no hay nada fuera de 64-940 y además algo está recortado justo en el
// borde legal: luces apiladas en 940 o negros apilados en 64. En Full ese recorte estaría en
// 1023 (1019 en SDI) o en 0. Un plano sin nada recortado no permite saberlo.
inline int ClassifyRgb(const LevelHist& H) {
    if (!H.total) return 0;
    const double t = (double)H.total;
    const double outside = (double)(H.Count(0, 47) + H.Count(957, 1023));
    const double fullClip = (double)(H.Count(0, 7) + H.Count(1016, 1023));
    if (outside / t >= 0.02 || (outside / t >= 0.002 && fullClip / t >= 0.001)) return +1;
    if (H.Count(945, 1023) / t > 0.0005 || H.Count(0, 59) / t > 0.0005) return 0;  // no es legal limpio
    return PileAt(H, 937, 940, 880, 930) || PileAt(H, 64, 67, 70, 120) ? -1 : 0;
}

// En YUV, Full solo se deduce por negros por debajo de 64: muchas cámaras sacan superblancos
// (hasta 1019) en señales de Vídeo, así que unas luces por encima de 940 no prueban nada.
// Vídeo: luma sin nada fuera de 64-940 y recorte en 940 en el RGB reconstruido (con margen,
// porque el croma compartido entre dos píxeles y el redondeo lo emborronan un poco) o en la luma.
inline int ClassifyYuv(const YuvHist& H) {
    const LevelHist& L = H.luma;
    if (!L.total) return 0;
    const double t = (double)L.total, tr = (double)H.rgb.total;
    if (L.Count(0, 39) / t >= 0.005) return +1;  // negros profundos: >0,5 % por debajo de 40
    if (L.Count(945, 1023) / t > 0.0005 || L.Count(0, 59) / t > 0.0005) return 0;
    if (H.rgb.Count(952, 1023) / tr > 0.003) return 0;
    return PileAt(H.rgb, 934, 944, 870, 925, 2.5, 0.0015) || PileAt(L, 937, 940, 880, 930) || PileAt(L, 64, 67, 70, 120) ? -1 : 0;
}

// Profundidad real del contenido: 8, 10 o 0 si no se puede saber.
// Un contenido de 8 bits metido en una señal de 10 solo usa uno de cada cuatro códigos, sea cual sea
// la conversión (añadir dos ceros, escalar x1023/255 o repetir bits): nunca hay dos códigos
// consecutivos ocupados. Un contenido de 10 bits con degradados o ruido sí los tiene.
inline int ContentBits(const LevelHist& H) {
    int used = 0, adj = 0;
    for (int c = 1; c < 1022; ++c)
        if (H.h[c]) {
            ++used;
            adj += H.h[c + 1] != 0;
        }
    if (used < 32) return 0;  // imagen con muy pocos valores (barras, plano liso): no se sabe
    const double f = (double)adj / used;
    return f < 0.08 ? 8 : f > 0.35 ? 10 : 0;
}

struct FrameLevels {
    int levels = 0;  // +1 Full, -1 Vídeo, 0 no se sabe
    int bits = 0;    // 8, 10 o 0
};

// fmt: 0 UYVY 8 bits, 1 v210, 2 r210, 3 DPX.
inline FrameLevels AnalyzeFrame(const uint8_t* p, int w, int h, int rb, int fmt) {
    FrameLevels r;
    if (fmt >= 2) {
        LevelHist H = fmt == 3 ? HistDPX(p, w, h, rb) : HistR210(p, w, h, rb);
        r.levels = ClassifyRgb(H);
        r.bits = ContentBits(H);
    } else {
        YuvHist H = fmt == 1 ? HistV210(p, w, h, rb) : HistUYVY(p, w, h, rb);
        r.levels = ClassifyYuv(H);
        r.bits = fmt == 1 ? ContentBits(H.luma) : 0;
    }
    return r;
}
inline int GuessLevels(const uint8_t* p, int w, int h, int rb, int fmt) { return AnalyzeFrame(p, w, h, rb, fmt).levels; }
inline int GuessRgbLevels(const uint8_t* p, int w, int h, int rb) { return GuessLevels(p, w, h, rb, 2); }

// Códigos de 10 bits (R G B y la luma Y) de un píxel del cuadro, para el cuentagotas y los marcadores.
// En YUV, el RGB es Rec.709 en códigos (Vídeo: 64-940 en los dos lados).
inline bool SampleCodes(const uint8_t* p, int w, int h, int rb, int fmt, int x, int y, float rgb[3], float& luma) {
    if (!p || x < 0 || y < 0 || x >= w || y >= h) return false;
    const uint8_t* row = p + (size_t)y * rb;
    auto be32 = [](const uint8_t* q) { return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
    auto le32 = [](const uint8_t* q) { return (uint32_t)q[3] << 24 | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0]; };
    if (fmt == 2 || fmt == 3) {
        uint32_t v = be32(row + (size_t)x * 4);
        if (fmt == 3) v >>= 2;
        rgb[0] = (float)(v >> 20 & 1023);
        rgb[1] = (float)(v >> 10 & 1023);
        rgb[2] = (float)(v & 1023);
        luma = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
        return true;
    }
    float Y, cb, cr;
    if (fmt == 1) {  // v210: 6 píxeles cada 16 bytes
        const uint8_t* q = row + (size_t)(x / 6) * 16;
        const uint32_t w0 = le32(q), w1 = le32(q + 4), w2 = le32(q + 8), w3 = le32(q + 12);
        const uint32_t Ys[6] = {w0 >> 10 & 1023, w1 & 1023, w1 >> 20 & 1023, w2 >> 10 & 1023, w3 & 1023, w3 >> 20 & 1023};
        const uint32_t Cb[3] = {w0 & 1023, w1 >> 10 & 1023, w2 >> 20 & 1023};
        const uint32_t Cr[3] = {w0 >> 20 & 1023, w2 & 1023, w3 >> 10 & 1023};
        Y = (float)Ys[x % 6];
        cb = (float)Cb[(x % 6) / 2];
        cr = (float)Cr[(x % 6) / 2];
    } else {  // UYVY 8 bits
        const uint8_t* q = row + (size_t)(x / 2) * 4;
        Y = q[x % 2 ? 3 : 1] * 4.0f;
        cb = q[0] * 4.0f;
        cr = q[2] * 4.0f;
    }
    const float k = 876.0f / 896.0f;  // de excursión de croma a la de luma
    const float pb = (cb - 512) * k, pr = (cr - 512) * k;
    rgb[0] = Y + 1.5748f * pr;
    rgb[1] = Y - 0.1873f * pb - 0.4681f * pr;
    rgb[2] = Y + 1.8556f * pb;
    luma = Y;
    return true;
}

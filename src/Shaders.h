// Shaders HLSL (D3D11, SM 5.0). Se compilan en tiempo de ejecución.
// En la versión macOS se traducirán casi línea a línea a Metal Shading Language.
#pragma once

static const char* kShaderSource = R"HLSL(

// Triángulo que cubre toda la pantalla, sin vertex buffer.
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// ---------------------------------------------------------------- decodificar
// Entrada: UYVY 8 bits empaquetado en una textura RGBA8 de ancho W/2
//          (R=U, G=Y0, B=V, A=Y1). Salida: RGB lineal-a-código Rec.709 en float16.
Texture2D<float4> gUYVY : register(t0);
cbuffer DecodeCB : register(b0) {
    int2 gSrcSize;
    int  gInterlaced;
    int  gWords;      // v210: palabras de 32 bits por línea
    int  gFull;       // 1 = niveles Full (0-1023 / 0-255), 0 = Vídeo (64-940 / 16-235)
    int  gDpx;        // RGB 10 bits: 0 = r210 (XX R G B), 1 = DPX (R G B XX), ambos big-endian
    int2 gPad0;
};

float3 YuvToRgb(float y, float u, float v) {
    float Y  = gFull != 0 ? y : (y * 255.0 - 16.0) / 219.0;
    float Cb = (u * 255.0 - 128.0) / (gFull != 0 ? 255.0 : 224.0);
    float Cr = (v * 255.0 - 128.0) / (gFull != 0 ? 255.0 : 224.0);
    return float3(Y + 1.5748 * Cr,
                  Y - 0.1873 * Cb - 0.4681 * Cr,
                  Y + 1.8556 * Cb);
}

float3 FetchSrc(int2 p) {
    p = clamp(p, int2(0, 0), gSrcSize - 1);
    int tx = p.x >> 1;
    float4 t = gUYVY.Load(int3(tx, p.y, 0));
    bool odd = (p.x & 1) != 0;
    float y = odd ? t.a : t.g;
    float u = t.r, v = t.b;
    if (odd) {  // croma interpolado entre muestras (4:2:2 -> 4:4:4)
        int tx2 = min(tx + 1, gSrcSize.x / 2 - 1);
        float4 t2 = gUYVY.Load(int3(tx2, p.y, 0));
        u = 0.5 * (u + t2.r);
        v = 0.5 * (v + t2.b);
    }
    return YuvToRgb(y, u, v);
}

float4 PSDecode(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 c = FetchSrc(p);
    if (gInterlaced != 0) {
        // desentrelazado sencillo para monitorado: filtro vertical que elimina el "peine"
        c = 0.5 * c + 0.25 * (FetchSrc(p + int2(0, -1)) + FetchSrc(p + int2(0, 1)));
    }
    return float4(c, 1);
}

// ---- 10 bits (v210): 6 píxeles en 4 palabras de 32 bits, cada palabra con tres
// muestras de 10 bits. Se sube como textura R10G10B10A2, así cada canal R/G/B es una muestra.
//   palabra 0: Cb0 Y0 Cr0 | 1: Y1 Cb1 Y2 | 2: Cr1 Y3 Cb2 | 3: Y4 Cr2 Y5
Texture2D<float4> gV210 : register(t0);

float3 YuvToRgb10(float y, float u, float v) {  // códigos 0..1023, rango legal o Full
    float Y  = gFull != 0 ? y / 1023.0 : (y - 64.0) / 876.0;
    float Cb = (u - 512.0) / (gFull != 0 ? 1023.0 : 896.0);
    float Cr = (v - 512.0) / (gFull != 0 ? 1023.0 : 896.0);
    return float3(Y + 1.5748 * Cr, Y - 0.1873 * Cb - 0.4681 * Cr, Y + 1.8556 * Cb);
}

float3 FetchV210(int2 p) {
    p = clamp(p, int2(0, 0), gSrcSize - 1);
    int g = p.x / 6, k = p.x - g * 6, base = g * 4;
    float4 w0 = gV210.Load(int3(base, p.y, 0)) * 1023.0;
    float4 w1 = gV210.Load(int3(base + 1, p.y, 0)) * 1023.0;
    float4 w2 = gV210.Load(int3(base + 2, p.y, 0)) * 1023.0;
    float4 w3 = gV210.Load(int3(base + 3, p.y, 0)) * 1023.0;
    float y = k == 0 ? w0.g : k == 1 ? w1.r : k == 2 ? w1.b : k == 3 ? w2.g : k == 4 ? w3.r : w3.b;
    int j = k / 2;
    float cb = j == 0 ? w0.r : j == 1 ? w1.g : w2.b;
    float cr = j == 0 ? w0.b : j == 1 ? w2.r : w3.g;
    if ((k & 1) != 0) {  // croma interpolado con la pareja siguiente
        float cb2, cr2;
        if (j == 0) { cb2 = w1.g; cr2 = w2.r; }
        else if (j == 1) { cb2 = w2.b; cr2 = w3.g; }
        else {
            float4 n0 = gV210.Load(int3(min(base + 4, gWords - 1), p.y, 0)) * 1023.0;
            cb2 = n0.r; cr2 = n0.b;
            if (p.x + 1 >= gSrcSize.x) { cb2 = cb; cr2 = cr; }
        }
        cb = 0.5 * (cb + cb2);
        cr = 0.5 * (cr + cr2);
    }
    return YuvToRgb10(y, cb, cr);
}

float4 PSDecodeV210(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 c = FetchV210(p);
    if (gInterlaced != 0) c = 0.5 * c + 0.25 * (FetchV210(p + int2(0, -1)) + FetchV210(p + int2(0, 1)));
    return float4(c, 1);
}

// ---- RGB 4:4:4 10 bits: un píxel por palabra de 32 bits en big-endian. r210 (Blackmagic):
// 2 bits libres + R10 + G10 + B10. DPX (AJA): R10 + G10 + B10 + 2 bits libres.
Texture2D<uint> gR210 : register(t0);

float3 FetchR210(int2 p) {
    p = clamp(p, int2(0, 0), gSrcSize - 1);
    uint v = gR210.Load(int3(p, 0));
    v = (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);  // big-endian -> little-endian
    if (gDpx != 0) v >>= 2;  // DPX (AJA): R G B en los 30 bits altos
    float3 c = float3((v >> 20) & 1023, (v >> 10) & 1023, v & 1023);
    return gFull != 0 ? c / 1023.0 : (c - 64.0) / 876.0;
}

float4 PSDecodeR210(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 c = FetchR210(p);
    if (gInterlaced != 0) c = 0.5 * c + 0.25 * (FetchR210(p + int2(0, -1)) + FetchR210(p + int2(0, 1)));
    return float4(c, 1);
}

// ---------------------------------------------------------------- LUT 3D
// Se aplica a la imagen de la entrada, a su resolución y antes de escalar (como el LUT de un
// monitor), con interpolación tetraédrica exacta (Load, sin el filtrado de 8 bits de la GPU).
Texture2D<float4> gLutSrc : register(t0);
Texture3D<float4> gLut : register(t1);
cbuffer LutCB : register(b0) {
    float3 gDomMin;
    int    gLutSize;
    float3 gDomMax;
    float  gPad3;
};

float3 LutAt(int r, int g, int b) { return gLut.Load(int4(r, g, b, 0)).rgb; }

float4 PSLut(float4 pos : SV_Position) : SV_Target {
    float3 c = gLutSrc.Load(int3(int2(pos.xy), 0)).rgb;
    float3 x = saturate((c - gDomMin) / (gDomMax - gDomMin)) * (gLutSize - 1);
    int3 i0 = min(int3(x), int3(gLutSize - 2, gLutSize - 2, gLutSize - 2));
    int3 i1 = i0 + 1;
    float3 f = x - float3(i0);
    float3 c000 = LutAt(i0.x, i0.y, i0.z), c111 = LutAt(i1.x, i1.y, i1.z);
    float3 v;
    if (f.x > f.y) {
        if (f.y > f.z)      v = (1 - f.x) * c000 + (f.x - f.y) * LutAt(i1.x, i0.y, i0.z) + (f.y - f.z) * LutAt(i1.x, i1.y, i0.z) + f.z * c111;
        else if (f.x > f.z) v = (1 - f.x) * c000 + (f.x - f.z) * LutAt(i1.x, i0.y, i0.z) + (f.z - f.y) * LutAt(i1.x, i0.y, i1.z) + f.y * c111;
        else                v = (1 - f.z) * c000 + (f.z - f.x) * LutAt(i0.x, i0.y, i1.z) + (f.x - f.y) * LutAt(i1.x, i0.y, i1.z) + f.y * c111;
    } else {
        if (f.z > f.y)      v = (1 - f.z) * c000 + (f.z - f.y) * LutAt(i0.x, i0.y, i1.z) + (f.y - f.x) * LutAt(i0.x, i1.y, i1.z) + f.x * c111;
        else if (f.z > f.x) v = (1 - f.y) * c000 + (f.y - f.z) * LutAt(i0.x, i1.y, i0.z) + (f.z - f.x) * LutAt(i0.x, i1.y, i1.z) + f.x * c111;
        else                v = (1 - f.y) * c000 + (f.y - f.x) * LutAt(i0.x, i1.y, i0.z) + (f.x - f.z) * LutAt(i1.x, i1.y, i0.z) + f.z * c111;
    }
    return float4(v, 1);
}

// ---------------------------------------------------------------- falso color
// Como el LUT: a la resolución de la entrada y antes de escalar. Se mide la luminancia de la señal
// (coeficientes Rec 709 sobre la señal tal cual, como el falso color de ARRI) y se pasa a diafragmas
// con una tabla de la exposición lineal de la curva (4096 puntos, interpolada en lineal: error por
// debajo de 0,002 diafragmas). Los tramos van en orden; cada uno lleva su color, o la imagen en gris,
// y opcionalmente un degradado hasta el siguiente. Un canal R, G o B quemado se pinta del color de
// quemado. FcShade (FalseColor.cpp) hace lo mismo en la CPU.
Texture2D<float4> gFcSrc : register(t0);
Texture2D<float> gFcTable : register(t1);
cbuffer FcCB : register(b0) {
    float4 gFcTab;    // vMin, vMax, tamaño de la tabla, número de tramos
    float4 gFcMisc;   // modo (1 = diafragmas), 0, aviso de canal, 0
    float4 gFcClip;   // color de quemado
    float4 gFcCh;     // quemado de cada canal R, G, B
    float4 gFcBand[64];  // inicio, opciones (1 = degradado, 2 = gris)
    float4 gFcCol[64];
};

float FcStops(float a) {
    float x = (a - gFcTab.x) / (gFcTab.y - gFcTab.x) * (gFcTab.z - 1.0);
    x = clamp(x, 0.0, gFcTab.z - 1.0);
    int i = min((int)x, (int)gFcTab.z - 2);
    float f = x - (float)i;
    float l0 = gFcTable.Load(int3(i, 0, 0)), l1 = gFcTable.Load(int3(i + 1, 0, 0));
    float lin = l0 + (l1 - l0) * f;
    return log2(max(lin, 1e-9) / 0.18);
}

float3 FcBandColor(int i, float a) {
    return (((int)gFcBand[i].y) & 2) != 0 ? saturate(a).xxx : gFcCol[i].rgb;
}

float4 PSFalseColor(float4 pos : SV_Position) : SV_Target {
    float3 c = gFcSrc.Load(int3(int2(pos.xy), 0)).rgb;
    float a = c.r * 0.2126 + c.g * 0.7152 + c.b * 0.0722;
    float x = gFcMisc.x > 0.5 ? FcStops(a) : a * 100.0;
    int n = (int)gFcTab.w;
    int i = 0;
    [loop] for (int k = 1; k < n; ++k)
        if (x >= gFcBand[k].x) i = k;
    float3 o = FcBandColor(i, a);
    if (((((int)gFcBand[i].y) & 1) != 0) && i + 1 < n) {
        float lo = max(gFcBand[i].x, gFcBand[i + 1].x - (gFcMisc.x > 0.5 ? 1.0 : 10.0));  // primer tramo: sin inicio
        float s0 = gFcBand[i + 1].x - (gFcBand[i + 1].x - lo) * gFcBand[i].z;              // parte en degradado
        float t = saturate((x - s0) / (gFcBand[i + 1].x - s0));
        o = o + (FcBandColor(i + 1, a) - o) * t;
    }
    if (gFcMisc.z > 0.5 && (c.r >= gFcCh.r || c.g >= gFcCh.g || c.b >= gFcCh.b)) o = gFcClip.rgb;
    return float4(o, 1);
}

// ---------------------------------------------------------------- capas
// Cada capa se dibuja con scissor = su rectángulo destino. El shader calcula
// qué punto de la fuente corresponde (rotación + recorte) y lo muestrea.
//  - Lanczos-3: al reducir, el núcleo se ensancha (kscale) para evitar aliasing
//    y conservar el detalle fino. Al ampliar, un limitador anti-ringing evita
//    halos en bordes de alto contraste sin inventar detalle.
//  - Píxel exacto: vecino más próximo. Ideal para factores enteros (1080->2160):
//    cada píxel se convierte en un bloque 2x2, sin interpolación.
//  - Nitidez (por capa): compensa la pérdida de detalle del propio escalado, integrada en el
//    núcleo: K(u) = (1+s1-s2) L(u) - s1/2 (L(u-1)+L(u+1)) + s2/2 (L(u-2)+L(u+2)), con
//    s2 = 0,4 min(s1, 0,2), en unidades del núcleo. Hasta 0,2 compensa justo lo que pierde
//    Lanczos en el tramo más fino; por encima, s2 deja de crecer y el realce llega también al
//    detalle medio (5-10 px), que es el que se ve: a ~1,3 equivale al antiguo realce de salida a 2.
Texture2D<float4> gSrc : register(t0);
cbuffer LayerCB : register(b0) {
    float4 gDest;     // x y w h en píxeles de salida
    float4 gCrop;     // x y w h normalizados
    float2 gSize;     // tamaño de la fuente en píxeles
    float2 gKScale;   // ensanchamiento del núcleo en ejes s,t
    int    gRotation; // 0 / 90 / 180 / 270 (horario)
    int    gScaler;   // 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4
    float  gAntiRing; // 0..1
    float  gLayerSharpen;  // 0..1, nitidez de la capa (s1)
};

// Sinc con ventana de Lanczos de orden a (a = 3: 6 taps por eje; a = 4: 8 taps).
float Lanczos(float x, float a) {
    x = abs(x);
    if (x < 1e-5) return 1.0;
    if (x >= a) return 0.0;
    float px = 3.14159265 * x;
    return a * sin(px) * sin(px / a) / (px * px);
}

// Núcleo con la nitidez integrada (ver arriba). Suma 1 igual que Lanczos.
float Kernel(float u, float a, float s1) {
    float k = Lanczos(u, a);
    if (s1 <= 0.0) return k;
    float s2 = 0.4 * min(s1, 0.2);
    return (1.0 + s1 - s2) * k - 0.5 * s1 * (Lanczos(u - 1.0, a) + Lanczos(u + 1.0, a)) +
           0.5 * s2 * (Lanczos(u - 2.0, a) + Lanczos(u + 2.0, a));
}

float4 PSLayer(float4 pos : SV_Position) : SV_Target {
    float2 uv = (pos.xy - gDest.xy) / gDest.zw;
    float2 st;
    if (gRotation == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (gRotation == 180) st = 1.0 - uv;
    else if (gRotation == 270) st = float2(1.0 - uv.y, uv.x);
    else                       st = uv;

    float2 sp = (gCrop.xy + st * gCrop.zw) * gSize;      // posición continua en la fuente
    int2 lim0 = int2(floor(gCrop.xy * gSize));
    int2 lim1 = int2(ceil((gCrop.xy + gCrop.zw) * gSize)) - 1;

    if (gScaler == 1) {
        int2 p = clamp(int2(floor(sp)), lim0, lim1);
        return float4(gSrc.Load(int3(p, 0)).rgb, 1);
    }

    float A = gScaler == 2 ? 4.0 : 3.0;
    float2 r = (A + (gLayerSharpen > 0.0 ? 2.0 : 0.0)) * gKScale;
    int2 lo = int2(floor(sp - r));
    int2 hi = min(int2(ceil(sp + r)), lo + 63);          // tope de seguridad

    float3 acc = 0;
    float wsum = 0;
    [loop] for (int y = lo.y; y <= hi.y; ++y) {
        float wy = Kernel((y + 0.5 - sp.y) / gKScale.y, A, gLayerSharpen);
        if (wy == 0.0) continue;
        int yy = clamp(y, lim0.y, lim1.y);
        [loop] for (int x = lo.x; x <= hi.x; ++x) {
            float w = wy * Kernel((x + 0.5 - sp.x) / gKScale.x, A, gLayerSharpen);
            int xx = clamp(x, lim0.x, lim1.x);
            acc += w * gSrc.Load(int3(xx, yy, 0)).rgb;
            wsum += w;
        }
    }
    float3 c = acc / max(wsum, 1e-5);

    // Anti-ringing (solo al ampliar): limita al rango de los 4 píxeles vecinos, con un margen
    // proporcional a la nitidez para no deshacerla (el realce de una textura es pequeño frente
    // al contraste local; el halo de un borde fuerte sigue limitado).
    if (gAntiRing > 0.0 && gKScale.x <= 1.0 && gKScale.y <= 1.0) {
        int2 b = int2(floor(sp - 0.5));
        float3 n0 = gSrc.Load(int3(clamp(b,              lim0, lim1), 0)).rgb;
        float3 n1 = gSrc.Load(int3(clamp(b + int2(1, 0), lim0, lim1), 0)).rgb;
        float3 n2 = gSrc.Load(int3(clamp(b + int2(0, 1), lim0, lim1), 0)).rgb;
        float3 n3 = gSrc.Load(int3(clamp(b + int2(1, 1), lim0, lim1), 0)).rgb;
        float3 mn = min(min(n0, n1), min(n2, n3));
        float3 mx = max(max(n0, n1), max(n2, n3));
        float3 e = 0.5 * gLayerSharpen * (mx - mn);
        c = lerp(c, clamp(c, mn - e, mx + e), gAntiRing);
    }
    return float4(c, 1);
}

// ---------------------------------------------------------------- escalado en dos pasadas
// El mismo filtro que PSLayer (Lanczos con nitidez integrada, separable), pero en dos pasadas:
// primero a lo largo del eje s de la fuente (filas del recorte -> textura intermedia con el ancho
// de destino) y después a lo largo de t, ya en la salida. Mismo resultado con O(2n) lecturas por
// píxel en vez de O(n^2). El anti-ringing se aplica en cada eje con sus dos vecinos.
Texture2D<float4> gScaleSrc : register(t0);
cbuffer ScaleCB : register(b0) {
    float4 gSDest;    // x y w h en píxeles de salida
    float4 gSCrop;    // recorte normalizado
    float2 gSSize;    // tamaño de la fuente
    float2 gSK;       // ensanchamiento del núcleo en s y t
    int    gSRot;
    int    gSScaler;  // 0 = Lanczos-3, 2 = Lanczos-4
    float  gSAnti;
    float  gSSharp;
    int2   gSLim0;    // píxeles del recorte en la fuente
    int2   gSLim1;
    float2 gSDestST;  // tamaño de destino a lo largo de s y t
    int    gSRows;    // filas de la textura intermedia
    int    gSPad;
};

float2 DestToST(float2 pos) {
    float2 uv = (pos - gSDest.xy) / gSDest.zw;
    if (gSRot == 90)  return float2(uv.y, 1.0 - uv.x);
    if (gSRot == 180) return 1.0 - uv;
    if (gSRot == 270) return float2(1.0 - uv.y, uv.x);
    return uv;
}

float4 PSScaleH(float4 pos : SV_Position) : SV_Target {
    const int i = int(pos.x), y = gSLim0.y + int(pos.y);
    const float sp = (gSCrop.x + (i + 0.5) / gSDestST.x * gSCrop.z) * gSSize.x;
    const float A = gSScaler == 2 ? 4.0 : 3.0;
    const float rad = (A + (gSSharp > 0.0 ? 2.0 : 0.0)) * gSK.x;
    const int lo = int(floor(sp - rad));
    const int hi = min(int(ceil(sp + rad)), lo + 127);
    float3 acc = 0;
    float ws = 0;
    [loop] for (int x = lo; x <= hi; ++x) {
        float w = Kernel((x + 0.5 - sp) / gSK.x, A, gSSharp);
        if (w == 0.0) continue;
        acc += w * gScaleSrc.Load(int3(clamp(x, gSLim0.x, gSLim1.x), y, 0)).rgb;
        ws += w;
    }
    float3 c = acc / max(ws, 1e-5);
    if (gSAnti > 0.0 && gSDestST.x > 1.03 * gSCrop.z * gSSize.x) {
        int b = int(floor(sp - 0.5));
        float3 n0 = gScaleSrc.Load(int3(clamp(b, gSLim0.x, gSLim1.x), y, 0)).rgb;
        float3 n1 = gScaleSrc.Load(int3(clamp(b + 1, gSLim0.x, gSLim1.x), y, 0)).rgb;
        float3 mn = min(n0, n1), mx = max(n0, n1), e = 0.5 * gSSharp * (mx - mn);
        c = lerp(c, clamp(c, mn - e, mx + e), gSAnti);
    }
    return float4(c, 1);
}

float4 PSScaleV(float4 pos : SV_Position) : SV_Target {
    const float2 st = DestToST(pos.xy);
    const int col = clamp(int(st.x * gSDestST.x), 0, int(gSDestST.x) - 1);
    const float sp = (gSCrop.y + st.y * gSCrop.w) * gSSize.y;
    const float A = gSScaler == 2 ? 4.0 : 3.0;
    const float rad = (A + (gSSharp > 0.0 ? 2.0 : 0.0)) * gSK.y;
    const int lo = int(floor(sp - rad));
    const int hi = min(int(ceil(sp + rad)), lo + 127);
    float3 acc = 0;
    float ws = 0;
    [loop] for (int y = lo; y <= hi; ++y) {
        float w = Kernel((y + 0.5 - sp) / gSK.y, A, gSSharp);
        if (w == 0.0) continue;
        acc += w * gScaleSrc.Load(int3(col, clamp(y, gSLim0.y, gSLim1.y) - gSLim0.y, 0)).rgb;
        ws += w;
    }
    float3 c = acc / max(ws, 1e-5);
    if (gSAnti > 0.0 && gSDestST.y > 1.03 * gSCrop.w * gSSize.y) {
        int b = int(floor(sp - 0.5));
        float3 n0 = gScaleSrc.Load(int3(col, clamp(b, gSLim0.y, gSLim1.y) - gSLim0.y, 0)).rgb;
        float3 n1 = gScaleSrc.Load(int3(col, clamp(b + 1, gSLim0.y, gSLim1.y) - gSLim0.y, 0)).rgb;
        float3 mn = min(n0, n1), mx = max(n0, n1), e = 0.5 * gSSharp * (mx - mn);
        c = lerp(c, clamp(c, mn - e, mx + e), gSAnti);
    }
    return float4(c, 1);
}

// ---------------------------------------------------------------- codificar
// Composición RGB -> UYVY 8 bits Rec.709 rango legal (gSharpen: realce global, hoy sin uso: 0).
Texture2D<float4> gComp : register(t0);
cbuffer EncodeCB : register(b0) {
    int2  gOutSize;
    float gSharpen;
    float gPad2;
};

float3 FetchComp(int2 p) {
    p = clamp(p, int2(0, 0), gOutSize - 1);
    return gComp.Load(int3(p, 0)).rgb;
}

float3 Sharpened(int2 p) {
    float3 c = FetchComp(p);
    if (gSharpen <= 0.0) return c;
    float3 b = 0.25 * (FetchComp(p + int2(1, 0)) + FetchComp(p - int2(1, 0)) +
                       FetchComp(p + int2(0, 1)) + FetchComp(p - int2(0, 1)));
    return c + gSharpen * (c - b);
}

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

float4 PSEncode(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    int2 p0 = int2(p.x * 2, p.y);
    float3 c0 = Sharpened(p0);
    float3 c1 = Sharpened(p0 + int2(1, 0));
    float y0 = dot(c0, kLuma), y1 = dot(c1, kLuma);
    float3 a = 0.5 * (c0 + c1);
    float ya = dot(a, kLuma);
    float cb = (a.b - ya) / 1.8556;
    float cr = (a.r - ya) / 1.5748;
    // códigos 0 y 255 están reservados en SDI: se limita a 1..254
    float Y0 = clamp(16.0 + 219.0 * y0, 1.0, 254.0) / 255.0;
    float Y1 = clamp(16.0 + 219.0 * y1, 1.0, 254.0) / 255.0;
    float U  = clamp(128.0 + 224.0 * cb, 1.0, 254.0) / 255.0;
    float V  = clamp(128.0 + 224.0 * cr, 1.0, 254.0) / 255.0;
    return float4(U, Y0, V, Y1);
}

// Composición RGB -> v210 (10 bits). Cada píxel de salida es una palabra de 32 bits.
float4 PSEncodeV210(float4 pos : SV_Position) : SV_Target {
    int i = int(pos.x), y = int(pos.y);
    int g = i / 4, w = i - g * 4, x0 = g * 6;
    float Yc[6];
    float3 c[6];
    [unroll] for (int k = 0; k < 6; ++k) {
        c[k] = Sharpened(int2(min(x0 + k, gOutSize.x - 1), y));
        Yc[k] = clamp(64.0 + 876.0 * dot(c[k], kLuma), 4.0, 1019.0);
    }
    float Cb[3], Cr[3];
    [unroll] for (int j = 0; j < 3; ++j) {
        float3 a = 0.5 * (c[2 * j] + c[2 * j + 1]);
        float ya = dot(a, kLuma);
        Cb[j] = clamp(512.0 + 896.0 * (a.b - ya) / 1.8556, 4.0, 1019.0);
        Cr[j] = clamp(512.0 + 896.0 * (a.r - ya) / 1.5748, 4.0, 1019.0);
    }
    float3 v;
    if (w == 0) v = float3(Cb[0], Yc[0], Cr[0]);
    else if (w == 1) v = float3(Yc[1], Cb[1], Yc[2]);
    else if (w == 2) v = float3(Cr[1], Yc[3], Cb[2]);
    else v = float3(Yc[4], Cr[2], Yc[5]);
    return float4(round(v) / 1023.0, 0);
}

// Vista previa para la interfaz: exactamente lo que sale, en RGB.
float4 PSPreview(float4 pos : SV_Position) : SV_Target {
    return float4(saturate(Sharpened(int2(pos.xy))), 1);
}

// ---------------------------------------------------------------- scopes
// 1) VSScopePts + PSScopePts: un punto por píxel muestreado (y canal), sumando en una textura float (blend aditivo).
//    Dónde cae cada punto: ScopeMap (Scopes.cpp hace lo mismo en la CPU).
// 2) PSScopeShow: la suma a brillo (1 - exp(-cuenta * ganancia)) con la retícula encima y el fondo, premultiplicado.
Texture2D<float4> gScTex : register(t0);   // 1) la imagen que se mide; 2) la acumulación
Texture2D<float4> gScOver : register(t1);  // 2) la retícula (del tamaño de la subcapa)
Texture2D<float4> gScPeak : register(t2);  // 2) máximos (x = 0) y 1 - mínimos (x = 1) de cada canal
cbuffer ScopeCB : register(b0) {
    float4 gScPlot;   // rectángulo del gráfico en píxeles de salida
    float4 gScCrop;   // recorte de la capa, normalizado
    float4 gScSrc;    // ancho y alto de la imagen, columnas y filas muestreadas
    float4 gScAcc;    // ancho y alto de la acumulación, ganancia, fondo
    int4   gScCfg;    // tipo, modo, canales, giro
    float4 gScOpt;    // zoom, origen de la subcapa (x, y), con retícula
    float4 gScM0, gScM1, gScM2;  // CIE: RGB lineal -> XYZ
    float4 gScEx;     // brillo, opacidad de la retícula, giro del scope en la salida
    float4 gScLoc;    // tamaño del scope sin girar (ancho, alto) y de su rectángulo en la salida
    float4 gScPk;     // marcas de pico (1 = sí), escala de sus números, tamaño de letra
};

static const float kScPi = 3.14159265;
float ScCy(float v) { return (64.0 + 876.0 * v) / 1023.0; }
float ScCc(float c) { return (512.0 + 896.0 * c) / 1023.0; }

float ScHue(float3 c, float d, float mx) {
    float h;
    if (mx == c.r)      h = 60.0 * fmod((c.g - c.b) / d + 6.0, 6.0);
    else if (mx == c.g) h = 60.0 * ((c.b - c.r) / d + 2.0);
    else                h = 60.0 * ((c.r - c.g) / d + 4.0);
    return h;
}


// CIE: ¿cae (x, y) fuera del triángulo de 'target' (1 Rec 709, 2 P3, 3 Rec 2020)? Con un margen para el ruido.
bool ScOutsideGamut(float2 p, int target) {
    float2 r = target == 1 ? float2(0.640, 0.330) : target == 2 ? float2(0.680, 0.320) : float2(0.708, 0.292);
    float2 g = target == 1 ? float2(0.300, 0.600) : target == 2 ? float2(0.265, 0.690) : float2(0.170, 0.797);
    float2 b = target == 1 ? float2(0.150, 0.060) : target == 2 ? float2(0.150, 0.060) : float2(0.131, 0.046);
    float2 v[3] = {r, g, b};
    for (int k = 0; k < 3; ++k) {
        float2 a = v[k], e = v[(k + 1) % 3] - a, n = normalize(float2(e.y, -e.x));
        if (dot(p - a, n) > 0.003) return true;  // el triángulo va en sentido antihorario: fuera, a la derecha de cada lado
    }
    return false;
}

// Dónde cae (u, v en 0..1) el canal ch del color c en la columna x0, y con qué color suma. false = no se dibuja.
bool ScopeMap(float3 c, int ch, float x0, out float2 m, out float3 col) {
    int type = gScCfg.x, mode = gScCfg.y;
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    float cb = (c.b - y) / 1.8556, cr = (c.r - y) / 1.5748;
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
    col = mx > 1e-4 ? 0.5 + 0.5 * max(c, 0.0) / mx : float3(1, 1, 1);
    m = float2(0, 0);
    if (type == 0) {  // Waveform
        if (mode == 0) { m = float2(x0, 1.0 - ScCy(y)); col = float3(1, 1, 1); return true; }
        float val;
        if (mode == 2) {
            val = ch == 0 ? ScCy(y) : ScCc(ch == 1 ? cb : cr);
            col = ch == 0 ? float3(1, 1, 1) : (ch == 1 ? float3(0.3, 0.6, 1.0) : float3(1.0, 0.4, 0.3));
        } else {
            val = ScCy(ch == 0 ? c.r : (ch == 1 ? c.g : c.b));
            col = ch == 0 ? float3(1.0, 0.38, 0.22) : (ch == 1 ? float3(0.3, 1.0, 0.38) : float3(0.25, 0.62, 1.0));
        }
        m = float2(mode == 1 ? x0 : (ch + x0) / 3.0, 1.0 - val);
        return true;
    }
    if (type == 1) {  // Vectorscopio
        float z = gScOpt.x;
        if (mode == 0) { m = float2(0.5 + cb * 0.9 * z, 0.5 - cr * 0.9 * z); return true; }
        float d = mx - mn, l = 0.5 * (mx + mn);
        float sat = d <= 1e-6 ? 0.0 : saturate(d / max(1e-6, 1.0 - abs(2.0 * l - 1.0)));
        float h = d <= 1e-6 ? 0.0 : ScHue(c, d, mx);
        float a = (103.0 + h) * kScPi / 180.0, r = sat * 0.45 * z;
        m = float2(0.5 + r * cos(a), 0.5 - r * sin(a));
        return true;
    }
    if (type == 2) { m = float2(ScCy(y), 0.95 - 0.9 * max(0.0, mx - mn)); return true; }  // Sat/Lum
    if (type == 3) {  // Channel Plot
        float v6[6] = {ScCy(c.r), ScCy(c.g), ScCy(c.b), ScCy(y), ScCc(cb), ScCc(cr)};
        int2 ax = mode == 0 ? int2(0, 1) : mode == 1 ? int2(1, 2) : mode == 2 ? int2(0, 2) : mode == 3 ? int2(3, 4) : mode == 4 ? int2(3, 5) : int2(4, 5);
        m = float2(v6[ax.x], 1.0 - v6[ax.y]);
        return true;
    }
    if (type == 4) {  // Sand Clock
        float X = ch == 0 ? c.b - c.g : c.r - c.g, Y = ch == 0 ? c.b + c.g : c.r + c.g;
        m = float2((256.0 + X * 230.0) / 512.0, ch == 0 ? (512.0 - Y * 230.0) / 1024.0 : (512.0 + Y * 230.0) / 1024.0);
        return true;
    }
    if (type == 5) {  // CIE (con signo: un canal negativo cae fuera del triángulo de la señal)
        float3 l = sign(c) * pow(abs(c), 2.4);
        float X = dot(gScM0.xyz, l), Y = dot(gScM1.xyz, l), Z = dot(gScM2.xyz, l);
        float sum = X + Y + Z;
        if (sum <= 1e-5) return false;
        float2 xy = float2(X / sum, Y / sum);
        m = float2(xy.x / 0.8, 1.0 - xy.y / 0.9);
        int target = (int)gScM0.w;  // fuera del espacio elegido: en magenta
        if (target > 0 && ScOutsideGamut(xy, target)) col = float3(1.0, 0.25, 1.0);
        return true;
    }
    return false;
}

struct ScPt { float4 pos : SV_Position; float3 col : COLOR0; };

ScPt VSScopePts(uint id : SV_VertexID) {
    ScPt o;
    int chans = max(gScCfg.z, 1);
    uint pix = id / (uint)chans;
    int ch = (int)(id - pix * (uint)chans);
    int gw = (int)gScSrc.z, gh = (int)gScSrc.w;
    int i = (int)(pix % (uint)gw), j = (int)(pix / (uint)gw);
    float2 uv = float2((i + 0.5) / gw, (j + 0.5) / gh);  // en la orientación de la capa (con su giro)
    float2 st;
    int rot = gScCfg.w;
    if (rot == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (rot == 180) st = 1.0 - uv;
    else if (rot == 270) st = float2(1.0 - uv.y, uv.x);
    else                 st = uv;
    int2 sp = clamp(int2((gScCrop.xy + st * gScCrop.zw) * gScSrc.xy), int2(0, 0), int2(gScSrc.xy) - 1);
    float3 c = gScTex.Load(int3(sp, 0)).rgb;
    float2 m;
    float3 col;
    bool ok = ScopeMap(c, ch, uv.x, m, col);
    int zone = (int)gScPk.w;  // solo una zona de luminancia (bajas, medias, altas)
    if (zone > 0) {
        float yl = dot(c, float3(0.2126, 0.7152, 0.0722));
        ok = ok && (zone == 1 ? yl < 1.0 / 3 : zone == 2 ? (yl >= 1.0 / 3 && yl < 2.0 / 3) : yl >= 2.0 / 3);
    }
    o.pos = ok ? float4(m.x * 2.0 - 1.0, 1.0 - m.y * 2.0, 0, 1) : float4(-9, -9, 0, 1);
    o.col = col;
    return o;
}

float4 PSScopePts(ScPt i) : SV_Target { return float4(i.col, 1); }

// Picos del Waveform: cada píxel muestreado va dos veces a una textura de 2 x 1 con mezcla MAX: en x = 0 la altura de
// cada canal (0..1 en códigos) y en x = 1, 1 - altura. Quedan el máximo y el mínimo de cada canal.
float3 ScChannelHeights(float3 c) {
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    int mode = gScCfg.y;
    if (mode == 0) return ScCy(y).xxx;
    if (mode == 2) return float3(ScCy(y), ScCc((c.b - y) / 1.8556), ScCc((c.r - y) / 1.5748));
    return float3(ScCy(c.r), ScCy(c.g), ScCy(c.b));
}

ScPt VSScopePeaks(uint id : SV_VertexID) {
    ScPt o;
    uint pix = id / 2;
    int which = (int)(id - pix * 2);
    int gw = (int)gScSrc.z, gh = (int)gScSrc.w;
    int i = (int)(pix % (uint)gw), j = (int)(pix / (uint)gw);
    float2 uv = float2((i + 0.5) / gw, (j + 0.5) / gh);
    float2 st;
    int rot = gScCfg.w;
    if (rot == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (rot == 180) st = 1.0 - uv;
    else if (rot == 270) st = float2(1.0 - uv.y, uv.x);
    else                 st = uv;
    int2 sp = clamp(int2((gScCrop.xy + st * gScCrop.zw) * gScSrc.xy), int2(0, 0), int2(gScSrc.xy) - 1);
    float3 h = saturate(ScChannelHeights(gScTex.Load(int3(sp, 0)).rgb));
    // Repartido en un bloque de 64 x 64 píxeles por valor (x 0-63: máximo, 64-127: 1 - mínimo): si todos los puntos
    // fueran al mismo píxel, la GPU tendría que mezclarlos de uno en uno. Luego PSScopePeaksReduce los junta.
    uint cell = pix % 4096u;
    float px = (float)(which * 64 + (int)(cell % 64u)) + 0.5, py = (float)(cell / 64u) + 0.5;
    o.pos = float4(px / 128.0 * 2.0 - 1.0, 1.0 - py / 64.0 * 2.0, 0, 1);
    o.col = which == 0 ? h : 1.0 - h;
    return o;
}

// Picos: de los dos bloques de 64 x 64 a 2 x 1 (máximo de cada bloque)
Texture2D<float4> gPkWide : register(t0);
float4 PSScopePeaksReduce(float4 pos : SV_Position) : SV_Target {
    int x0 = pos.x < 1.0 ? 0 : 64;
    float3 m = 0;
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) m = max(m, gPkWide.Load(int3(x0 + x, y, 0)).rgb);
    return float4(m, 1);
}

// Números de 5 x 7 (bit 4 = columna izquierda), para los valores de las marcas
static const uint kScDigits[70] = {
    0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E,  0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E,
    0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F,  0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E,
    0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02,  0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E,
    0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E,  0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08,
    0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E,  0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C};

// ¿El punto p cae en un píxel del número 'v' (entero >= 0) escrito con su esquina superior derecha en 'tr'?
bool ScNumber(float2 p, float2 tr, int v, float sc) {
    int n = v >= 1000 ? 4 : v >= 100 ? 3 : v >= 10 ? 2 : 1;
    float2 q = (p - float2(tr.x - (n * 6 - 1) * sc, tr.y)) / sc;
    if (q.x < 0 || q.y < 0 || q.y >= 7) return false;
    int cx = (int)q.x, k = cx / 6, col = cx - k * 6;
    if (k >= n || col >= 5) return false;
    int d = v;
    for (int z = 0; z < n - 1 - k; ++z) d /= 10;
    d = d % 10;
    return (kScDigits[d * 7 + (int)q.y] & (0x10u >> col)) != 0;
}

// Valor de una altura (0..1 en códigos) en la escala de los números: IRE, 8 bits o 10 bits
int ScPeakValue(float h) {
    float code = h * 1023.0;
    int sc = (int)gScPk.y;
    if (sc == 0) return (int)round(max(0.0, (code - 64.0) / 8.76));
    if (sc == 3) return (int)round(code / 4.0);
    return (int)round(code);
}

float3 ScAcc(int2 q) { return gScTex.Load(int3(clamp(q, int2(0, 0), int2(gScAcc.xy) - 1), 0)).rgb; }
float3 ScAccLin(float2 p) {  // interpolación bilineal de la acumulación (p en texels, centro en +0,5)
    p -= 0.5;
    int2 i = int2(floor(p));
    float2 f = p - floor(p);
    return lerp(lerp(ScAcc(i), ScAcc(i + int2(1, 0)), f.x), lerp(ScAcc(i + int2(0, 1)), ScAcc(i + int2(1, 1)), f.x), f.y);
}

float4 PSScopeShow(float4 pos : SV_Position) : SV_Target {
    // de la salida al scope sin girar (como PSLayer); el gráfico y la retícula van en esas coordenadas
    float2 d = (pos.xy - gScOpt.yz) / gScLoc.zw;
    int rot = (int)gScEx.z;
    float2 st;
    if (rot == 90)       st = float2(d.y, 1.0 - d.x);
    else if (rot == 180) st = 1.0 - d;
    else if (rot == 270) st = float2(1.0 - d.y, d.x);
    else                 st = d;
    float2 lp = st * gScLoc.xy;
    float2 u = (lp - gScPlot.xy) / gScPlot.zw;
    float3 tr = float3(0, 0, 0);
    if (all(u >= 0.0) && all(u < 1.0)) {
        float2 a0 = u * gScAcc.xy;
        float2 fp = gScAcc.xy / gScPlot.zw;
        float3 sum;
        if (fp.x > 1.01 || fp.y > 1.01) {  // gráfico más pequeño que la acumulación: media del bloque (hasta 4 x 4)
            int2 n = min(int2(ceil(max(fp, float2(1, 1)))), int2(4, 4));
            sum = float3(0, 0, 0);
            for (int y = 0; y < n.y; ++y)
                for (int x = 0; x < n.x; ++x) sum += ScAcc(int2(a0 + float2(x, y) * max(fp, float2(1, 1)) / n));
            sum /= n.x * n.y;
        } else {  // más grande: interpolada y un poco suavizada (traza continua, sin celdas)
            sum = 0.5 * ScAccLin(a0) + 0.125 * (ScAccLin(a0 + float2(0.7, 0.7)) + ScAccLin(a0 + float2(-0.7, 0.7)) +
                                                ScAccLin(a0 + float2(0.7, -0.7)) + ScAccLin(a0 + float2(-0.7, -0.7)));
        }
        // brillo: 1 - e^(-densidad) y la intensidad como una curva que sube sin quemar en blanco plano
        float3 t = 1.0 - exp(-sum * gScAcc.z);
        tr = 1.0 - pow(saturate(1.0 - t), gScEx.x);
    }
    float3 ov = gScOpt.w > 0.5 ? gScOver.Load(int3(int2(lp), 0)).rgb * gScEx.y : float3(0, 0, 0);
    if (gScPk.x > 0.5) {  // marcas de máximo y mínimo de cada canal, con su valor
        float4 pmax = gScPeak.Load(int3(0, 0, 0)), pmin = 1.0 - gScPeak.Load(int3(1, 0, 0));
        int mode = gScCfg.y, n = mode == 0 ? 1 : 3;
        float fs = gScPk.z;
        for (int k = 0; k < n; ++k) {
            float a0 = mode >= 2 ? k / 3.0 : 0.0, a1 = mode >= 2 ? (k + 1) / 3.0 : 1.0;
            float x0 = gScPlot.x + a0 * gScPlot.z, x1 = gScPlot.x + a1 * gScPlot.z;
            float3 mc = mode == 1 ? (k == 0 ? float3(1, 0.35, 0.3) : k == 1 ? float3(0.35, 1, 0.4) : float3(0.4, 0.55, 1)) : float3(1, 0.3, 0.3);
            float hmax = pmax[k], hmin = pmin[k];
            float ymax = gScPlot.y + (1.0 - hmax) * gScPlot.w, ymin = gScPlot.y + (1.0 - hmin) * gScPlot.w;
            bool inX = lp.x >= x0 && lp.x < x1;
            bool on = inX && (abs(lp.y - ymax) < 0.75 || abs(lp.y - ymin) < 0.75);
            float2 trMax = float2(x1 - 3 * fs - (mode == 1 ? (2 - k) * 30 * fs : 0), ymax - 9 * fs);
            float2 trMin = float2(x1 - 3 * fs - (mode == 1 ? (2 - k) * 30 * fs : 0), ymin + 2 * fs);
            on = on || ScNumber(lp, trMax, ScPeakValue(hmax), fs) || ScNumber(lp, trMin, ScPeakValue(hmin), fs);
            if (on) ov = max(ov, mc);
        }
    }
    float3 c = saturate(tr + ov);
    float a = max(gScAcc.w, max(max(c.r, c.g), c.b));
    return float4(c, a);
}

// ---------------------------------------------------------------- aviso fuera de rango
// Rayas sobre lo que se sale de 0-100 % (códigos 64-940): magenta por encima, azul por debajo.
Texture2D<float4> gGamSrc : register(t0);
float4 PSGamut(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 c = gGamSrc.Load(int3(p, 0)).rgb;
    bool stripe = ((p.x + p.y) / 6) % 2 == 0;
    if (stripe && any(c > 1.002)) return float4(1, 0, 1, 1);
    if (stripe && any(c < -0.002)) return float4(0, 0.45, 1, 1);
    return float4(c, 1);
}
)HLSL";

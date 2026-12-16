// Shaders en Metal Shading Language (macOS). Traducción línea a línea de Shaders.h (HLSL): mismos
// algoritmos y constantes; las autopruebas comprueban que dan los mismos códigos que en Windows.
// Se compilan en tiempo de ejecución con newLibraryWithSource.
#pragma once

static const char* kMetalShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VOut { float4 pos [[position]]; };

// Triángulo que cubre toda la pantalla, sin vertex buffer.
vertex VOut VSMain(uint id [[vertex_id]]) {
    float2 uv = float2((id << 1) & 2, id & 2);
    VOut o;
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// ---------------------------------------------------------------- decodificar
struct DecodeCB {
    int2 size;
    int  interlaced;
    int  words;      // v210: palabras de 32 bits por línea
    int  full;       // 1 = niveles Full, 0 = Vídeo
    int  dpx;        // RGB 10 bits: 0 = r210 (XX R G B), 1 = DPX (R G B XX), big-endian
    int2 pad;
};

inline float3 YuvToRgb(float y, float u, float v, constant DecodeCB& c) {
    float Y  = c.full != 0 ? y : (y * 255.0 - 16.0) / 219.0;
    float Cb = (u * 255.0 - 128.0) / (c.full != 0 ? 255.0 : 224.0);
    float Cr = (v * 255.0 - 128.0) / (c.full != 0 ? 255.0 : 224.0);
    return float3(Y + 1.5748 * Cr, Y - 0.1873 * Cb - 0.4681 * Cr, Y + 1.8556 * Cb);
}

inline float3 FetchSrc(texture2d<float, access::read> t, int2 p, constant DecodeCB& c) {
    p = clamp(p, int2(0, 0), c.size - 1);
    int tx = p.x >> 1;
    float4 a = t.read(uint2(tx, p.y));
    bool odd = (p.x & 1) != 0;
    float y = odd ? a.a : a.g;
    float u = a.r, v = a.b;
    if (odd) {  // croma interpolado entre muestras (4:2:2 -> 4:4:4)
        int tx2 = min(tx + 1, c.size.x / 2 - 1);
        float4 a2 = t.read(uint2(tx2, p.y));
        u = 0.5 * (u + a2.r);
        v = 0.5 * (v + a2.b);
    }
    return YuvToRgb(y, u, v, c);
}

fragment float4 PSDecode(VOut in [[stage_in]], texture2d<float, access::read> t [[texture(0)]],
                         constant DecodeCB& c [[buffer(0)]]) {
    int2 p = int2(in.pos.xy);
    float3 r = FetchSrc(t, p, c);
    if (c.interlaced != 0) r = 0.5 * r + 0.25 * (FetchSrc(t, p + int2(0, -1), c) + FetchSrc(t, p + int2(0, 1), c));
    return float4(r, 1);
}

// ---- 10 bits (v210), subido como RGB10A2: cada canal R/G/B es una muestra de 10 bits.
inline float3 YuvToRgb10(float y, float u, float v, constant DecodeCB& c) {
    float Y  = c.full != 0 ? y / 1023.0 : (y - 64.0) / 876.0;
    float Cb = (u - 512.0) / (c.full != 0 ? 1023.0 : 896.0);
    float Cr = (v - 512.0) / (c.full != 0 ? 1023.0 : 896.0);
    return float3(Y + 1.5748 * Cr, Y - 0.1873 * Cb - 0.4681 * Cr, Y + 1.8556 * Cb);
}

inline float4 V210At(texture2d<float, access::read> t, int x, int y) { return t.read(uint2(x, y)) * 1023.0; }

inline float3 FetchV210(texture2d<float, access::read> t, int2 p, constant DecodeCB& c) {
    p = clamp(p, int2(0, 0), c.size - 1);
    int g = p.x / 6, k = p.x - g * 6, base = g * 4;
    float4 w0 = V210At(t, base, p.y);
    float4 w1 = V210At(t, base + 1, p.y);
    float4 w2 = V210At(t, base + 2, p.y);
    float4 w3 = V210At(t, base + 3, p.y);
    float y = k == 0 ? w0.g : k == 1 ? w1.r : k == 2 ? w1.b : k == 3 ? w2.g : k == 4 ? w3.r : w3.b;
    int j = k / 2;
    float cb = j == 0 ? w0.r : j == 1 ? w1.g : w2.b;
    float cr = j == 0 ? w0.b : j == 1 ? w2.r : w3.g;
    if ((k & 1) != 0) {  // croma interpolado con la pareja siguiente
        float cb2, cr2;
        if (j == 0) { cb2 = w1.g; cr2 = w2.r; }
        else if (j == 1) { cb2 = w2.b; cr2 = w3.g; }
        else {
            float4 n0 = V210At(t, min(base + 4, c.words - 1), p.y);
            cb2 = n0.r; cr2 = n0.b;
            if (p.x + 1 >= c.size.x) { cb2 = cb; cr2 = cr; }
        }
        cb = 0.5 * (cb + cb2);
        cr = 0.5 * (cr + cr2);
    }
    return YuvToRgb10(y, cb, cr, c);
}

fragment float4 PSDecodeV210(VOut in [[stage_in]], texture2d<float, access::read> t [[texture(0)]],
                             constant DecodeCB& c [[buffer(0)]]) {
    int2 p = int2(in.pos.xy);
    float3 r = FetchV210(t, p, c);
    if (c.interlaced != 0) r = 0.5 * r + 0.25 * (FetchV210(t, p + int2(0, -1), c) + FetchV210(t, p + int2(0, 1), c));
    return float4(r, 1);
}

// ---- RGB 4:4:4 10 bits, una palabra de 32 bits big-endian por píxel (r210 o DPX).
inline float3 FetchR210(texture2d<uint, access::read> t, int2 p, constant DecodeCB& c) {
    p = clamp(p, int2(0, 0), c.size - 1);
    uint v = t.read(uint2(p)).r;
    v = (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);  // big-endian -> little-endian
    if (c.dpx != 0) v >>= 2;
    float3 r = float3((v >> 20) & 1023, (v >> 10) & 1023, v & 1023);
    return c.full != 0 ? r / 1023.0 : (r - 64.0) / 876.0;
}

fragment float4 PSDecodeR210(VOut in [[stage_in]], texture2d<uint, access::read> t [[texture(0)]],
                             constant DecodeCB& c [[buffer(0)]]) {
    int2 p = int2(in.pos.xy);
    float3 r = FetchR210(t, p, c);
    if (c.interlaced != 0) r = 0.5 * r + 0.25 * (FetchR210(t, p + int2(0, -1), c) + FetchR210(t, p + int2(0, 1), c));
    return float4(r, 1);
}

// ---------------------------------------------------------------- LUT 3D (tetraédrico, exacto)
struct LutCB {
    packed_float3 domMin;
    int           size;
    packed_float3 domMax;
    float         pad;
};

inline float3 LutAt(texture3d<float, access::read> l, int r, int g, int b) { return l.read(uint3(r, g, b)).rgb; }

fragment float4 PSLut(VOut in [[stage_in]], texture2d<float, access::read> src [[texture(0)]],
                      texture3d<float, access::read> lut [[texture(1)]], constant LutCB& c [[buffer(0)]]) {
    float3 col = src.read(uint2(in.pos.xy)).rgb;
    float3 dmin = float3(c.domMin), dmax = float3(c.domMax);
    float3 x = saturate((col - dmin) / (dmax - dmin)) * float(c.size - 1);
    int3 i0 = min(int3(x), int3(c.size - 2));
    int3 i1 = i0 + 1;
    float3 f = x - float3(i0);
    float3 c000 = LutAt(lut, i0.x, i0.y, i0.z), c111 = LutAt(lut, i1.x, i1.y, i1.z);
    float3 v;
    if (f.x > f.y) {
        if (f.y > f.z)      v = (1 - f.x) * c000 + (f.x - f.y) * LutAt(lut, i1.x, i0.y, i0.z) + (f.y - f.z) * LutAt(lut, i1.x, i1.y, i0.z) + f.z * c111;
        else if (f.x > f.z) v = (1 - f.x) * c000 + (f.x - f.z) * LutAt(lut, i1.x, i0.y, i0.z) + (f.z - f.y) * LutAt(lut, i1.x, i0.y, i1.z) + f.y * c111;
        else                v = (1 - f.z) * c000 + (f.z - f.x) * LutAt(lut, i0.x, i0.y, i1.z) + (f.x - f.y) * LutAt(lut, i1.x, i0.y, i1.z) + f.y * c111;
    } else {
        if (f.z > f.y)      v = (1 - f.z) * c000 + (f.z - f.y) * LutAt(lut, i0.x, i0.y, i1.z) + (f.y - f.x) * LutAt(lut, i0.x, i1.y, i1.z) + f.x * c111;
        else if (f.z > f.x) v = (1 - f.y) * c000 + (f.y - f.z) * LutAt(lut, i0.x, i1.y, i0.z) + (f.z - f.x) * LutAt(lut, i0.x, i1.y, i1.z) + f.x * c111;
        else                v = (1 - f.y) * c000 + (f.y - f.x) * LutAt(lut, i0.x, i1.y, i0.z) + (f.x - f.z) * LutAt(lut, i1.x, i1.y, i0.z) + f.z * c111;
    }
    return float4(v, 1);
}

// ---------------------------------------------------------------- falso color (ver Shaders.h)
struct FcCB {
    float4 tab;
    float4 misc;
    float4 clip;
    float4 ch;
    float4 band[64];
    float4 col[64];
};

inline float FcStops(texture2d<float, access::read> table, constant FcCB& c, float a) {
    float x = (a - c.tab.x) / (c.tab.y - c.tab.x) * (c.tab.z - 1.0);
    x = clamp(x, 0.0, c.tab.z - 1.0);
    int i = min((int)x, (int)c.tab.z - 2);
    float f = x - (float)i;
    float l0 = table.read(uint2(i, 0)).r, l1 = table.read(uint2(i + 1, 0)).r;
    float lin = l0 + (l1 - l0) * f;
    return log2(max(lin, 1e-9) / 0.18);
}

inline float3 FcBandColor(constant FcCB& c, int i, float a) {
    return (((int)c.band[i].y) & 2) != 0 ? float3(saturate(a)) : c.col[i].rgb;
}

fragment float4 PSFalseColor(VOut in [[stage_in]], texture2d<float, access::read> src [[texture(0)]],
                             texture2d<float, access::read> table [[texture(1)]], constant FcCB& c [[buffer(0)]]) {
    float3 s = src.read(uint2(in.pos.xy)).rgb;
    float a = s.r * 0.2126 + s.g * 0.7152 + s.b * 0.0722;
    float x = c.misc.x > 0.5 ? FcStops(table, c, a) : a * 100.0;
    int n = (int)c.tab.w;
    int i = 0;
    for (int k = 1; k < n; ++k)
        if (x >= c.band[k].x) i = k;
    float3 o = FcBandColor(c, i, a);
    if (((((int)c.band[i].y) & 1) != 0) && i + 1 < n) {
        float lo = max(c.band[i].x, c.band[i + 1].x - (c.misc.x > 0.5 ? 1.0 : 10.0));  // primer tramo: sin inicio
        float s0 = c.band[i + 1].x - (c.band[i + 1].x - lo) * c.band[i].z;               // parte en degradado
        float t = saturate((x - s0) / (c.band[i + 1].x - s0));
        o = o + (FcBandColor(c, i + 1, a) - o) * t;
    }
    if (c.misc.z > 0.5 && (s.r >= c.ch.r || s.g >= c.ch.g || s.b >= c.ch.b)) o = c.clip.rgb;
    return float4(o, 1);
}

// ---------------------------------------------------------------- capas
inline float Lanczos(float x, float a) {
    x = abs(x);
    if (x < 1e-5) return 1.0;
    if (x >= a) return 0.0;
    float px = 3.14159265 * x;
    return a * sin(px) * sin(px / a) / (px * px);
}

// Núcleo con la nitidez integrada (ver Shaders.h). Suma 1 igual que Lanczos.
inline float Kernel(float u, float a, float s1) {
    float k = Lanczos(u, a);
    if (s1 <= 0.0) return k;
    float s2 = 0.4 * min(s1, 0.2);
    return (1.0 + s1 - s2) * k - 0.5 * s1 * (Lanczos(u - 1.0, a) + Lanczos(u + 1.0, a)) +
           0.5 * s2 * (Lanczos(u - 2.0, a) + Lanczos(u + 2.0, a));
}

struct LayerCB {
    float4 dest;     // x y w h en píxeles de salida
    float4 crop;     // x y w h normalizados
    float2 size;     // tamaño de la fuente en píxeles
    float2 kscale;   // ensanchamiento del núcleo en ejes s,t
    int    rotation; // 0 / 90 / 180 / 270 (horario)
    int    scaler;   // 0 = Lanczos-3, 1 = píxel exacto, 2 = Lanczos-4
    float  antiRing;
    float  sharpen;
};

inline float3 SrcAt(texture2d<float, access::read> s, int2 p) { return s.read(uint2(p)).rgb; }

fragment float4 PSLayer(VOut in [[stage_in]], texture2d<float, access::read> src [[texture(0)]],
                        constant LayerCB& c [[buffer(0)]]) {
    float2 uv = (in.pos.xy - c.dest.xy) / c.dest.zw;
    float2 st;
    if (c.rotation == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (c.rotation == 180) st = 1.0 - uv;
    else if (c.rotation == 270) st = float2(1.0 - uv.y, uv.x);
    else                        st = uv;

    float2 sp = (c.crop.xy + st * c.crop.zw) * c.size;
    int2 lim0 = int2(floor(c.crop.xy * c.size));
    int2 lim1 = int2(ceil((c.crop.xy + c.crop.zw) * c.size)) - 1;

    if (c.scaler == 1) {
        int2 p = clamp(int2(floor(sp)), lim0, lim1);
        return float4(SrcAt(src, p), 1);
    }

    float A = c.scaler == 2 ? 4.0 : 3.0;
    float2 r = (A + (c.sharpen > 0.0 ? 2.0 : 0.0)) * c.kscale;
    int2 lo = int2(floor(sp - r));
    int2 hi = min(int2(ceil(sp + r)), lo + 63);

    float3 acc = 0;
    float wsum = 0;
    for (int y = lo.y; y <= hi.y; ++y) {
        float wy = Kernel((y + 0.5 - sp.y) / c.kscale.y, A, c.sharpen);
        if (wy == 0.0) continue;
        int yy = clamp(y, lim0.y, lim1.y);
        for (int x = lo.x; x <= hi.x; ++x) {
            float w = wy * Kernel((x + 0.5 - sp.x) / c.kscale.x, A, c.sharpen);
            int xx = clamp(x, lim0.x, lim1.x);
            acc += w * SrcAt(src, int2(xx, yy));
            wsum += w;
        }
    }
    float3 col = acc / max(wsum, 1e-5);
    if (c.antiRing > 0.0 && c.kscale.x <= 1.0 && c.kscale.y <= 1.0) {
        int2 b = int2(floor(sp - 0.5));
        float3 n0 = SrcAt(src, clamp(b, lim0, lim1));
        float3 n1 = SrcAt(src, clamp(b + int2(1, 0), lim0, lim1));
        float3 n2 = SrcAt(src, clamp(b + int2(0, 1), lim0, lim1));
        float3 n3 = SrcAt(src, clamp(b + int2(1, 1), lim0, lim1));
        float3 mn = min(min(n0, n1), min(n2, n3));
        float3 mx = max(max(n0, n1), max(n2, n3));
        float3 e = 0.5 * c.sharpen * (mx - mn);
        col = mix(col, clamp(col, mn - e, mx + e), c.antiRing);
    }
    return float4(col, 1);
}

// ---------------------------------------------------------------- escalado en dos pasadas
struct ScaleCB {
    float4 dest;
    float4 crop;
    float2 size;
    float2 k;
    int    rot;
    int    scaler;
    float  anti;
    float  sharp;
    int2   lim0;
    int2   lim1;
    float2 destST;
    int    rows;
    int    pad;
};

inline float2 DestToST(float2 pos, constant ScaleCB& c) {
    float2 uv = (pos - c.dest.xy) / c.dest.zw;
    if (c.rot == 90)  return float2(uv.y, 1.0 - uv.x);
    if (c.rot == 180) return 1.0 - uv;
    if (c.rot == 270) return float2(1.0 - uv.y, uv.x);
    return uv;
}

fragment float4 PSScaleH(VOut in [[stage_in]], texture2d<float, access::read> src [[texture(0)]],
                         constant ScaleCB& c [[buffer(0)]]) {
    const int i = int(in.pos.x), y = c.lim0.y + int(in.pos.y);
    const float sp = (c.crop.x + (i + 0.5) / c.destST.x * c.crop.z) * c.size.x;
    const float A = c.scaler == 2 ? 4.0 : 3.0;
    const float rad = (A + (c.sharp > 0.0 ? 2.0 : 0.0)) * c.k.x;
    const int lo = int(floor(sp - rad));
    const int hi = min(int(ceil(sp + rad)), lo + 127);
    float3 acc = 0;
    float ws = 0;
    for (int x = lo; x <= hi; ++x) {
        float w = Kernel((x + 0.5 - sp) / c.k.x, A, c.sharp);
        if (w == 0.0) continue;
        acc += w * SrcAt(src, int2(clamp(x, c.lim0.x, c.lim1.x), y));
        ws += w;
    }
    float3 col = acc / max(ws, 1e-5);
    if (c.anti > 0.0 && c.destST.x > 1.03 * c.crop.z * c.size.x) {
        int b = int(floor(sp - 0.5));
        float3 n0 = SrcAt(src, int2(clamp(b, c.lim0.x, c.lim1.x), y));
        float3 n1 = SrcAt(src, int2(clamp(b + 1, c.lim0.x, c.lim1.x), y));
        float3 mn = min(n0, n1), mx = max(n0, n1), e = 0.5 * c.sharp * (mx - mn);
        col = mix(col, clamp(col, mn - e, mx + e), c.anti);
    }
    return float4(col, 1);
}

fragment float4 PSScaleV(VOut in [[stage_in]], texture2d<float, access::read> mid [[texture(0)]],
                         constant ScaleCB& c [[buffer(0)]]) {
    const float2 st = DestToST(in.pos.xy, c);
    const int col = clamp(int(st.x * c.destST.x), 0, int(c.destST.x) - 1);
    const float sp = (c.crop.y + st.y * c.crop.w) * c.size.y;
    const float A = c.scaler == 2 ? 4.0 : 3.0;
    const float rad = (A + (c.sharp > 0.0 ? 2.0 : 0.0)) * c.k.y;
    const int lo = int(floor(sp - rad));
    const int hi = min(int(ceil(sp + rad)), lo + 127);
    float3 acc = 0;
    float ws = 0;
    for (int y = lo; y <= hi; ++y) {
        float w = Kernel((y + 0.5 - sp) / c.k.y, A, c.sharp);
        if (w == 0.0) continue;
        acc += w * SrcAt(mid, int2(col, clamp(y, c.lim0.y, c.lim1.y) - c.lim0.y));
        ws += w;
    }
    float3 r = acc / max(ws, 1e-5);
    if (c.anti > 0.0 && c.destST.y > 1.03 * c.crop.w * c.size.y) {
        int b = int(floor(sp - 0.5));
        float3 n0 = SrcAt(mid, int2(col, clamp(b, c.lim0.y, c.lim1.y) - c.lim0.y));
        float3 n1 = SrcAt(mid, int2(col, clamp(b + 1, c.lim0.y, c.lim1.y) - c.lim0.y));
        float3 mn = min(n0, n1), mx = max(n0, n1), e = 0.5 * c.sharp * (mx - mn);
        r = mix(r, clamp(r, mn - e, mx + e), c.anti);
    }
    return float4(r, 1);
}

// ---------------------------------------------------------------- codificar
struct EncodeCB {
    int2  size;
    float sharpen;
    float pad;
};

inline float3 FetchComp(texture2d<float, access::read> t, int2 p, constant EncodeCB& c) {
    p = clamp(p, int2(0, 0), c.size - 1);
    return t.read(uint2(p)).rgb;
}

inline float3 Sharpened(texture2d<float, access::read> t, int2 p, constant EncodeCB& c) {
    float3 col = FetchComp(t, p, c);
    if (c.sharpen <= 0.0) return col;
    float3 b = 0.25 * (FetchComp(t, p + int2(1, 0), c) + FetchComp(t, p - int2(1, 0), c) +
                       FetchComp(t, p + int2(0, 1), c) + FetchComp(t, p - int2(0, 1), c));
    return col + c.sharpen * (col - b);
}

constant float3 kLuma = float3(0.2126, 0.7152, 0.0722);

fragment float4 PSEncode(VOut in [[stage_in]], texture2d<float, access::read> comp [[texture(0)]],
                         constant EncodeCB& c [[buffer(0)]]) {
    int2 p = int2(in.pos.xy);
    int2 p0 = int2(p.x * 2, p.y);
    float3 c0 = Sharpened(comp, p0, c);
    float3 c1 = Sharpened(comp, p0 + int2(1, 0), c);
    float y0 = dot(c0, kLuma), y1 = dot(c1, kLuma);
    float3 a = 0.5 * (c0 + c1);
    float ya = dot(a, kLuma);
    float cb = (a.b - ya) / 1.8556;
    float cr = (a.r - ya) / 1.5748;
    float Y0 = clamp(16.0 + 219.0 * y0, 1.0, 254.0) / 255.0;
    float Y1 = clamp(16.0 + 219.0 * y1, 1.0, 254.0) / 255.0;
    float U  = clamp(128.0 + 224.0 * cb, 1.0, 254.0) / 255.0;
    float V  = clamp(128.0 + 224.0 * cr, 1.0, 254.0) / 255.0;
    return float4(U, Y0, V, Y1);
}

fragment float4 PSEncodeV210(VOut in [[stage_in]], texture2d<float, access::read> comp [[texture(0)]],
                             constant EncodeCB& c [[buffer(0)]]) {
    int i = int(in.pos.x), y = int(in.pos.y);
    int g = i / 4, w = i - g * 4, x0 = g * 6;
    float Yc[6];
    float3 cc[6];
    for (int k = 0; k < 6; ++k) {
        cc[k] = Sharpened(comp, int2(min(x0 + k, c.size.x - 1), y), c);
        Yc[k] = clamp(64.0 + 876.0 * dot(cc[k], kLuma), 4.0, 1019.0);
    }
    float Cb[3], Cr[3];
    for (int j = 0; j < 3; ++j) {
        float3 a = 0.5 * (cc[2 * j] + cc[2 * j + 1]);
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

fragment float4 PSPreview(VOut in [[stage_in]], texture2d<float, access::read> comp [[texture(0)]],
                          constant EncodeCB& c [[buffer(0)]]) {
    return float4(saturate(Sharpened(comp, int2(in.pos.xy), c)), 1);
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

// ---------------------------------------------------------------- scopes (ver Shaders.h)
struct ScopeCB {
    float4 plot;   // rectángulo del gráfico en píxeles de salida
    float4 crop;   // recorte de la capa, normalizado
    float4 src;    // ancho y alto de la imagen, columnas y filas muestreadas
    float4 acc;    // ancho y alto de la acumulación, ganancia, fondo
    int4   cfg;    // tipo, modo, canales, giro
    float4 opt;    // zoom, origen de la subcapa (x, y), con retícula
    float4 m0, m1, m2;
    float4 ex;     // brillo, opacidad de la retícula, giro del scope en la salida
    float4 loc;    // tamaño del scope sin girar (ancho, alto) y de su rectángulo en la salida
    float4 pk;     // marcas de pico (1 = sí), escala de sus números, tamaño de letra
};

inline float ScCy(float v) { return (64.0 + 876.0 * v) / 1023.0; }
inline float ScCc(float c) { return (512.0 + 896.0 * c) / 1023.0; }

inline float ScHue(float3 c, float d, float mx) {
    float h;
    if (mx == c.r)      h = 60.0 * fmod((c.g - c.b) / d + 6.0, 6.0);
    else if (mx == c.g) h = 60.0 * ((c.b - c.r) / d + 2.0);
    else                h = 60.0 * ((c.r - c.g) / d + 4.0);
    return h;
}

inline bool ScopeMap(float3 c, int ch, float x0, thread float2& m, thread float3& col, constant ScopeCB& k) {
    int type = k.cfg.x, mode = k.cfg.y;
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    float cb = (c.b - y) / 1.8556, cr = (c.r - y) / 1.5748;
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
    col = mx > 1e-4 ? 0.5 + 0.5 * max(c, 0.0) / mx : float3(1, 1, 1);
    m = float2(0, 0);
    if (type == 0) {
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
    if (type == 1) {
        float z = k.opt.x;
        if (mode == 0) { m = float2(0.5 + cb * 0.9 * z, 0.5 - cr * 0.9 * z); return true; }
        float d = mx - mn, l = 0.5 * (mx + mn);
        float sat = d <= 1e-6 ? 0.0 : saturate(d / max(1e-6, 1.0 - abs(2.0 * l - 1.0)));
        float h = d <= 1e-6 ? 0.0 : ScHue(c, d, mx);
        float a = (103.0 + h) * M_PI_F / 180.0, r = sat * 0.45 * z;
        m = float2(0.5 + r * cos(a), 0.5 - r * sin(a));
        return true;
    }
    if (type == 2) { m = float2(ScCy(y), 0.95 - 0.9 * max(0.0, mx - mn)); return true; }
    if (type == 3) {
        float v6[6] = {ScCy(c.r), ScCy(c.g), ScCy(c.b), ScCy(y), ScCc(cb), ScCc(cr)};
        int2 ax = mode == 0 ? int2(0, 1) : mode == 1 ? int2(1, 2) : mode == 2 ? int2(0, 2) : mode == 3 ? int2(3, 4) : mode == 4 ? int2(3, 5) : int2(4, 5);
        m = float2(v6[ax.x], 1.0 - v6[ax.y]);
        return true;
    }
    if (type == 4) {
        float X = ch == 0 ? c.b - c.g : c.r - c.g, Y = ch == 0 ? c.b + c.g : c.r + c.g;
        m = float2((256.0 + X * 230.0) / 512.0, ch == 0 ? (512.0 - Y * 230.0) / 1024.0 : (512.0 + Y * 230.0) / 1024.0);
        return true;
    }
    if (type == 5) {  // CIE (con signo: un canal negativo cae fuera del triángulo de la señal)
        float3 l = sign(c) * pow(abs(c), 2.4);
        float X = dot(k.m0.xyz, l), Y = dot(k.m1.xyz, l), Z = dot(k.m2.xyz, l);
        float sum = X + Y + Z;
        if (sum <= 1e-5) return false;
        float2 xy = float2(X / sum, Y / sum);
        m = float2(xy.x / 0.8, 1.0 - xy.y / 0.9);
        int target = (int)k.m0.w;  // fuera del espacio elegido: en magenta
        if (target > 0 && ScOutsideGamut(xy, target)) col = float3(1.0, 0.25, 1.0);
        return true;
    }
    return false;
}

struct ScPt { float4 pos [[position]]; float size [[point_size]]; float3 col; };

vertex ScPt VSScopePts(uint id [[vertex_id]], texture2d<float, access::read> src [[texture(0)]],
                       constant ScopeCB& k [[buffer(0)]]) {
    ScPt o;
    int chans = max(k.cfg.z, 1);
    uint pix = id / (uint)chans;
    int ch = (int)(id - pix * (uint)chans);
    int gw = (int)k.src.z, gh = (int)k.src.w;
    int i = (int)(pix % (uint)gw), j = (int)(pix / (uint)gw);
    float2 uv = float2((i + 0.5) / gw, (j + 0.5) / gh);
    float2 st;
    int rot = k.cfg.w;
    if (rot == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (rot == 180) st = 1.0 - uv;
    else if (rot == 270) st = float2(1.0 - uv.y, uv.x);
    else                 st = uv;
    int2 sp = clamp(int2((k.crop.xy + st * k.crop.zw) * k.src.xy), int2(0, 0), int2(k.src.xy) - 1);
    float3 c = src.read(uint2(sp)).rgb;
    float2 m;
    float3 col;
    bool ok = ScopeMap(c, ch, uv.x, m, col, k);
    int zone = (int)k.pk.w;  // solo una zona de luminancia (bajas, medias, altas)
    if (zone > 0) {
        float yl = dot(c, float3(0.2126, 0.7152, 0.0722));
        ok = ok && (zone == 1 ? yl < 1.0 / 3 : zone == 2 ? (yl >= 1.0 / 3 && yl < 2.0 / 3) : yl >= 2.0 / 3);
    }
    o.pos = ok ? float4(m.x * 2.0 - 1.0, 1.0 - m.y * 2.0, 0, 1) : float4(-9, -9, 0, 1);
    o.size = 1.0;
    o.col = col;
    return o;
}

fragment float4 PSScopePts(ScPt in [[stage_in]]) { return float4(in.col, 1); }

inline float3 ScChannelHeights(float3 c, constant ScopeCB& k) {
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    int mode = k.cfg.y;
    if (mode == 0) return float3(ScCy(y));
    if (mode == 2) return float3(ScCy(y), ScCc((c.b - y) / 1.8556), ScCc((c.r - y) / 1.5748));
    return float3(ScCy(c.r), ScCy(c.g), ScCy(c.b));
}

vertex ScPt VSScopePeaks(uint id [[vertex_id]], texture2d<float, access::read> src [[texture(0)]],
                         constant ScopeCB& k [[buffer(0)]]) {
    ScPt o;
    uint pix = id / 2;
    int which = (int)(id - pix * 2);
    int gw = (int)k.src.z, gh = (int)k.src.w;
    int i = (int)(pix % (uint)gw), j = (int)(pix / (uint)gw);
    float2 uv = float2((i + 0.5) / gw, (j + 0.5) / gh);
    float2 st;
    int rot = k.cfg.w;
    if (rot == 90)       st = float2(uv.y, 1.0 - uv.x);
    else if (rot == 180) st = 1.0 - uv;
    else if (rot == 270) st = float2(1.0 - uv.y, uv.x);
    else                 st = uv;
    int2 sp = clamp(int2((k.crop.xy + st * k.crop.zw) * k.src.xy), int2(0, 0), int2(k.src.xy) - 1);
    float3 h = saturate(ScChannelHeights(src.read(uint2(sp)).rgb, k));
    // Repartido en un bloque de 64 x 64 por valor (ver Shaders.h); PSScopePeaksReduce los junta
    uint cell = pix % 4096u;
    float px = (float)(which * 64 + (int)(cell % 64u)) + 0.5, py = (float)(cell / 64u) + 0.5;
    o.pos = float4(px / 128.0 * 2.0 - 1.0, 1.0 - py / 64.0 * 2.0, 0, 1);
    o.size = 1.0;
    o.col = which == 0 ? h : 1.0 - h;
    return o;
}

// Picos: de los dos bloques de 64 x 64 a 2 x 1 (máximo de cada bloque)
fragment float4 PSScopePeaksReduce(VOut in [[stage_in]], texture2d<float, access::read> wide [[texture(0)]]) {
    uint x0 = in.pos.x < 1.0 ? 0u : 64u;
    float3 m = 0;
    for (uint y = 0; y < 64u; ++y)
        for (uint x = 0; x < 64u; ++x) m = max(m, wide.read(uint2(x0 + x, y)).rgb);
    return float4(m, 1);
}

constant uint kScDigits[70] = {
    0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E,  0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E,
    0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F,  0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E,
    0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02,  0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E,
    0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E,  0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08,
    0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E,  0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C};

inline bool ScNumber(float2 p, float2 tr, int v, float sc) {
    int n = v >= 1000 ? 4 : v >= 100 ? 3 : v >= 10 ? 2 : 1;
    float2 q = (p - float2(tr.x - (n * 6 - 1) * sc, tr.y)) / sc;
    if (q.x < 0 || q.y < 0 || q.y >= 7) return false;
    int cx = (int)q.x, kk = cx / 6, col = cx - kk * 6;
    if (kk >= n || col >= 5) return false;
    int d = v;
    for (int z = 0; z < n - 1 - kk; ++z) d /= 10;
    d = d % 10;
    return (kScDigits[d * 7 + (int)q.y] & (0x10u >> col)) != 0;
}

inline int ScPeakValue(float h, constant ScopeCB& k) {
    float code = h * 1023.0;
    int sc = (int)k.pk.y;
    if (sc == 0) return (int)round(max(0.0, (code - 64.0) / 8.76));
    if (sc == 3) return (int)round(code / 4.0);
    return (int)round(code);
}

inline float3 ScAcc(texture2d<float, access::read> acc, int2 q, constant ScopeCB& k) {
    return acc.read(uint2(clamp(q, int2(0, 0), int2(k.acc.xy) - 1))).rgb;
}
inline float3 ScAccLin(texture2d<float, access::read> acc, float2 p, constant ScopeCB& k) {
    p -= 0.5;
    int2 i = int2(floor(p));
    float2 f = p - floor(p);
    return mix(mix(ScAcc(acc, i, k), ScAcc(acc, i + int2(1, 0), k), f.x), mix(ScAcc(acc, i + int2(0, 1), k), ScAcc(acc, i + int2(1, 1), k), f.x), f.y);
}

fragment float4 PSScopeShow(VOut in [[stage_in]], texture2d<float, access::read> acc [[texture(0)]],
                            texture2d<float, access::read> over [[texture(1)]], texture2d<float, access::read> peak [[texture(2)]],
                            constant ScopeCB& k [[buffer(0)]]) {
    float2 d = (in.pos.xy - k.opt.yz) / k.loc.zw;
    int rot = (int)k.ex.z;
    float2 st;
    if (rot == 90)       st = float2(d.y, 1.0 - d.x);
    else if (rot == 180) st = 1.0 - d;
    else if (rot == 270) st = float2(1.0 - d.y, d.x);
    else                 st = d;
    float2 lp = st * k.loc.xy;
    float2 u = (lp - k.plot.xy) / k.plot.zw;
    float3 tr = float3(0, 0, 0);
    if (all(u >= 0.0) && all(u < 1.0)) {
        float2 a0 = u * k.acc.xy;
        float2 fp = k.acc.xy / k.plot.zw;
        float3 sum;
        if (fp.x > 1.01 || fp.y > 1.01) {
            int2 n = min(int2(ceil(max(fp, float2(1, 1)))), int2(4, 4));
            sum = float3(0, 0, 0);
            for (int y = 0; y < n.y; ++y)
                for (int x = 0; x < n.x; ++x) sum += ScAcc(acc, int2(a0 + float2(x, y) * max(fp, float2(1, 1)) / float2(n)), k);
            sum /= float(n.x * n.y);
        } else {
            sum = 0.5 * ScAccLin(acc, a0, k) + 0.125 * (ScAccLin(acc, a0 + float2(0.7, 0.7), k) + ScAccLin(acc, a0 + float2(-0.7, 0.7), k) +
                                                        ScAccLin(acc, a0 + float2(0.7, -0.7), k) + ScAccLin(acc, a0 + float2(-0.7, -0.7), k));
        }
        float3 t = 1.0 - exp(-sum * k.acc.z);
        tr = 1.0 - pow(saturate(1.0 - t), float3(k.ex.x));
    }
    float3 ov = k.opt.w > 0.5 ? over.read(uint2(clamp(int2(lp), int2(0, 0), int2(over.get_width(), over.get_height()) - 1))).rgb * k.ex.y
                              : float3(0, 0, 0);
    if (k.pk.x > 0.5) {  // marcas de máximo y mínimo de cada canal, con su valor
        float4 pmax = peak.read(uint2(0, 0)), pmin = 1.0 - peak.read(uint2(1, 0));
        int mode = k.cfg.y, n = mode == 0 ? 1 : 3;
        float fs = k.pk.z;
        for (int q = 0; q < n; ++q) {
            float a0 = mode >= 2 ? q / 3.0 : 0.0, a1 = mode >= 2 ? (q + 1) / 3.0 : 1.0;
            float x0 = k.plot.x + a0 * k.plot.z, x1 = k.plot.x + a1 * k.plot.z;
            float3 mc = mode == 1 ? (q == 0 ? float3(1, 0.35, 0.3) : q == 1 ? float3(0.35, 1, 0.4) : float3(0.4, 0.55, 1)) : float3(1, 0.3, 0.3);
            float hmax = pmax[q], hmin = pmin[q];
            float ymax = k.plot.y + (1.0 - hmax) * k.plot.w, ymin = k.plot.y + (1.0 - hmin) * k.plot.w;
            bool inX = lp.x >= x0 && lp.x < x1;
            bool on = inX && (abs(lp.y - ymax) < 0.75 || abs(lp.y - ymin) < 0.75);
            float2 trMax = float2(x1 - 3 * fs - (mode == 1 ? (2 - q) * 30 * fs : 0), ymax - 9 * fs);
            float2 trMin = float2(x1 - 3 * fs - (mode == 1 ? (2 - q) * 30 * fs : 0), ymin + 2 * fs);
            on = on || ScNumber(lp, trMax, ScPeakValue(hmax, k), fs) || ScNumber(lp, trMin, ScPeakValue(hmin, k), fs);
            if (on) ov = max(ov, mc);
        }
    }
    float3 c = saturate(tr + ov);
    float a = max(k.acc.w, max(max(c.r, c.g), c.b));
    return float4(c, a);
}

// ---------------------------------------------------------------- aviso fuera de rango (ver Shaders.h)
fragment float4 PSGamut(VOut in [[stage_in]], texture2d<float, access::read> src [[texture(0)]]) {
    int2 p = int2(in.pos.xy);
    float3 c = src.read(uint2(p)).rgb;
    bool stripe = ((p.x + p.y) / 6) % 2 == 0;
    if (stripe && any(c > 1.002)) return float4(1, 0, 1, 1);
    if (stripe && any(c < -0.002)) return float4(0, 0.45, 1, 1);
    return float4(c, 1);
}
)MSL";

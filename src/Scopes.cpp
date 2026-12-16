// Scopes: nombres, geometría y retícula (ver Scopes.h).
#include "Scopes.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "FalseColor.h"

// Letra de las retículas: la misma fuente que la interfaz, con el rasterizador de ImGui (stb_truetype, en privado)
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"

namespace {
const float kPi = 3.14159265358979f;

struct ScopeFont {
    std::vector<unsigned char> data;
    stbtt_fontinfo info;
    bool ok = false;
};
ScopeFont& Font() {
    static ScopeFont f;
    return f;
}

// Señal (0..1 = 0..100 IRE, niveles de vídeo) a altura en códigos de 10 bits, normalizada 0..1 (0 = código 0)
inline float Cy(float v) { return (64.0f + 876.0f * v) / 1023.0f; }
// Croma (-0,5..0,5) a códigos de 10 bits, normalizada
inline float Cc(float c) { return (512.0f + 896.0f * c) / 1023.0f; }

void Ycc(const float* c, float& y, float& cb, float& cr) {
    y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    cb = (c[2] - y) / 1.8556f;
    cr = (c[0] - y) / 1.5748f;
}

// Tono (grados) y saturación HSL
void Hsl(const float* c, float& h, float& s) {
    const float mx = std::max(c[0], std::max(c[1], c[2])), mn = std::min(c[0], std::min(c[1], c[2]));
    const float d = mx - mn, l = 0.5f * (mx + mn);
    s = d <= 1e-6f ? 0.0f : std::clamp(d / std::max(1e-6f, 1.0f - std::fabs(2.0f * l - 1.0f)), 0.0f, 1.0f);
    if (d <= 1e-6f) { h = 0; return; }
    if (mx == c[0]) h = 60.0f * std::fmod((c[1] - c[2]) / d + 6.0f, 6.0f);
    else if (mx == c[1]) h = 60.0f * ((c[2] - c[0]) / d + 2.0f);
    else h = 60.0f * ((c[0] - c[1]) / d + 4.0f);
}

// Letra de 5 x 7 píxeles (fila por byte, bit 4 = columna izquierda): números, signos y las letras de los colores
const uint8_t* Glyph(char c) {
    static const uint8_t digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}};
    static const uint8_t plus[7] = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
    static const uint8_t minus[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const uint8_t pct[7] = {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03};
    static const uint8_t dot[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
    static const uint8_t R[7] = {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11};
    static const uint8_t G[7] = {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F};
    static const uint8_t B[7] = {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E};
    static const uint8_t C[7] = {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E};
    static const uint8_t M[7] = {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11};
    static const uint8_t Y[7] = {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04};
    static const uint8_t blank[7] = {0, 0, 0, 0, 0, 0, 0};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    switch (c) {
        case '+': return plus;
        case '-': return minus;
        case '%': return pct;
        case '.': return dot;
        case 'R': return R;
        case 'G': return G;
        case 'B': return B;
        case 'C': return C;
        case 'M': return M;
        case 'Y': return Y;
        default: return blank;
    }
}

// Lienzo RGB en float con primitivas sencillas (líneas suaves, texto, círculos)
struct Canvas {
    int W, H;
    std::vector<float> rgb;
    float clip[4] = {0, 0, 0, 0};  // x0 y0 x1 y1: zona donde se puede dibujar
    Canvas(int w, int h) : W(w), H(h), rgb((size_t)w * h * 3, 0.0f) { clip[2] = (float)w; clip[3] = (float)h; }
    void Clip(float x0, float y0, float x1, float y1) { clip[0] = x0; clip[1] = y0; clip[2] = x1; clip[3] = y1; }
    void NoClip() { clip[0] = clip[1] = 0; clip[2] = (float)W; clip[3] = (float)H; }
    void Add(int x, int y, const float* c, float a) {
        if (x < 0 || y < 0 || x >= W || y >= H || x < clip[0] || y < clip[1] || x >= clip[2] || y >= clip[3]) return;
        float* p = &rgb[((size_t)y * W + x) * 3];
        for (int k = 0; k < 3; ++k) p[k] = std::max(p[k], c[k] * a);
    }
    // línea con grosor 'th' (antialias sencillo por distancia)
    void Line(float x0, float y0, float x1, float y1, const float* c, float th = 1.0f) {
        const float minx = std::min(x0, x1) - th - 1, maxx = std::max(x0, x1) + th + 1;
        const float miny = std::min(y0, y1) - th - 1, maxy = std::max(y0, y1) + th + 1;
        const float dx = x1 - x0, dy = y1 - y0, len2 = std::max(1e-6f, dx * dx + dy * dy);
        for (int y = (int)std::floor(miny); y <= (int)std::ceil(maxy); ++y)
            for (int x = (int)std::floor(minx); x <= (int)std::ceil(maxx); ++x) {
                const float px = x + 0.5f, py = y + 0.5f;
                const float t = std::clamp(((px - x0) * dx + (py - y0) * dy) / len2, 0.0f, 1.0f);
                const float ex = x0 + t * dx - px, ey = y0 + t * dy - py;
                const float d = std::sqrt(ex * ex + ey * ey);
                const float a = std::clamp(th * 0.5f + 0.5f - d, 0.0f, 1.0f);
                if (a > 0) Add(x, y, c, a);
            }
    }
    void HLine(float y, float x0, float x1, const float* c) { Line(x0, y, x1, y, c); }
    void VLine(float x, float y0, float y1, const float* c) { Line(x, y0, x, y1, c); }
    void Rect(float x0, float y0, float x1, float y1, const float* c) {
        Line(x0, y0, x1, y0, c); Line(x1, y0, x1, y1, c); Line(x1, y1, x0, y1, c); Line(x0, y1, x0, y0, c);
    }
    void Circle(float cx, float cy, float r, const float* c, float th = 1.0f) {
        const int n = std::max(24, (int)(r * 0.8f));
        for (int i = 0; i < n; ++i) {
            const float a0 = 2 * kPi * i / n, a1 = 2 * kPi * (i + 1) / n;
            Line(cx + r * std::cos(a0), cy - r * std::sin(a0), cx + r * std::cos(a1), cy - r * std::sin(a1), c, th);
        }
    }
    // texto a escala 's' (la altura de un número es de unos 7 s píxeles); ancla: x,y = esquina superior izquierda. Con
    // la fuente de la interfaz si está cargada; si no, con la letra de píxeles de 5x7.
    static float FontPx(int s) { return s * 9.5f; }
    void Text(int x, int y, const char* t, int s, const float* c) {
        ScopeFont& F = Font();
        if (F.ok) {
            const float sc = stbtt_ScaleForPixelHeight(&F.info, FontPx(s));
            int asc, desc, gap;
            stbtt_GetFontVMetrics(&F.info, &asc, &desc, &gap);
            const float base = y + 7.0f * s;  // la línea de base, como en la letra de píxeles (altura de 7)
            float pen = (float)x;
            for (; *t; ++t) {
                int adv, lsb;
                stbtt_GetCodepointHMetrics(&F.info, (unsigned char)*t, &adv, &lsb);
                int x0, y0, x1, y1;
                stbtt_GetCodepointBitmapBox(&F.info, (unsigned char)*t, sc, sc, &x0, &y0, &x1, &y1);
                const int gw = x1 - x0, gh = y1 - y0;
                if (gw > 0 && gh > 0) {
                    std::vector<unsigned char> bm((size_t)gw * gh);
                    stbtt_MakeCodepointBitmap(&F.info, bm.data(), gw, gh, gw, sc, sc, (unsigned char)*t);
                    const int ox = (int)std::lround(pen) + x0, oy = (int)std::lround(base) + y0;
                    for (int yy = 0; yy < gh; ++yy)
                        for (int xx = 0; xx < gw; ++xx)
                            if (bm[(size_t)yy * gw + xx]) Add(ox + xx, oy + yy, c, bm[(size_t)yy * gw + xx] / 255.0f);
                }
                pen += adv * sc;
            }
            return;
        }
        for (; *t; ++t, x += s * 6) {
            const uint8_t* gl = Glyph(*t);
            for (int r = 0; r < 7; ++r)
                for (int col = 0; col < 5; ++col)
                    if (gl[r] & (0x10 >> col))
                        for (int a = 0; a < s; ++a)
                            for (int b = 0; b < s; ++b) Add(x + col * s + b, y + r * s + a, c, 1.0f);
        }
    }
    int TextW(const char* t, int s) const {
        ScopeFont& F = Font();
        if (!F.ok) return (int)strlen(t) * s * 6 - s;
        const float sc = stbtt_ScaleForPixelHeight(&F.info, FontPx(s));
        float w = 0;
        for (; *t; ++t) {
            int adv, lsb;
            stbtt_GetCodepointHMetrics(&F.info, (unsigned char)*t, &adv, &lsb);
            w += adv * sc;
        }
        return (int)std::lround(w);
    }
    std::vector<uint8_t> R210() const {
        const int rb = ((W + 63) / 64) * 256;
        std::vector<uint8_t> out((size_t)rb * H, 0);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float* p = &rgb[((size_t)y * W + x) * 3];
                auto q = [](float f) { return (uint32_t)std::lround(std::clamp(f, 0.0f, 1.0f) * 1023.0f); };
                const uint32_t v = q(p[0]) << 20 | q(p[1]) << 10 | q(p[2]);
                uint8_t* d = &out[(size_t)y * rb + (size_t)x * 4];
                d[0] = (uint8_t)(v >> 24); d[1] = (uint8_t)(v >> 16); d[2] = (uint8_t)(v >> 8); d[3] = (uint8_t)v;
            }
        return out;
    }
};

int FontScaleOf(int W, int H) { return std::max(1, (int)std::lround(std::min(W * 0.6f, (float)H) / 230.0f)); }
}  // namespace

void ScopeDrawText(std::vector<float>& rgb, int W, int H, int x, int y, const char* t, int s, const float c[3]) {
    Canvas cv(1, 1);
    cv.W = W;
    cv.H = H;
    cv.rgb.swap(rgb);
    cv.NoClip();
    cv.Text(x, y, t, s, c);
    cv.rgb.swap(rgb);
}
int ScopeTextWidth(const char* t, int s) {
    Canvas cv(1, 1);
    return cv.TextW(t, s);
}

namespace {

// Lugar espectral CIE 1931 (2°), de 380 a 700 nm
const float kLocus[][2] = {
    {0.1741f, 0.0050f}, {0.1733f, 0.0048f}, {0.1714f, 0.0051f}, {0.1644f, 0.0109f}, {0.1566f, 0.0177f}, {0.1440f, 0.0297f},
    {0.1241f, 0.0578f}, {0.1096f, 0.0868f}, {0.0913f, 0.1327f}, {0.0687f, 0.2007f}, {0.0454f, 0.2950f}, {0.0235f, 0.4127f},
    {0.0082f, 0.5384f}, {0.0039f, 0.6548f}, {0.0139f, 0.7502f}, {0.0389f, 0.8120f}, {0.0743f, 0.8338f}, {0.1142f, 0.8262f},
    {0.1547f, 0.8059f}, {0.1929f, 0.7816f}, {0.2296f, 0.7543f}, {0.2658f, 0.7243f}, {0.3016f, 0.6923f}, {0.3373f, 0.6589f},
    {0.3731f, 0.6245f}, {0.4087f, 0.5896f}, {0.4441f, 0.5547f}, {0.4788f, 0.5202f}, {0.5125f, 0.4866f}, {0.5448f, 0.4544f},
    {0.5752f, 0.4242f}, {0.6029f, 0.3965f}, {0.6270f, 0.3725f}, {0.6658f, 0.3340f}, {0.6915f, 0.3083f}, {0.7079f, 0.2920f},
    {0.7190f, 0.2809f}, {0.7260f, 0.2740f}, {0.7300f, 0.2700f}, {0.7334f, 0.2666f}, {0.7347f, 0.2653f}};
// Primarios (x, y de R, G, B) de cada espacio y blanco D65
const float kPrim[3][6] = {{0.640f, 0.330f, 0.300f, 0.600f, 0.150f, 0.060f},
                           {0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f},
                           {0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f}};
const float kD65[2] = {0.3127f, 0.3290f};
}  // namespace

int ScopeFontScale(int W, int H) { return FontScaleOf(W, H); }

bool ScopeSetFont(const std::vector<unsigned char>& ttf) {
    ScopeFont& F = Font();
    F.data = ttf;
    F.ok = !F.data.empty() && stbtt_InitFont(&F.info, F.data.data(), stbtt_GetFontOffsetForIndex(F.data.data(), 0)) != 0;
    return F.ok;
}

const char* ScopeTypeName(int type) {
    static const char* n[] = {"Waveform", "Vectorscopio", "Sat/Lum", "Channel Plot", "Sand Clock", "CIE"};
    return type >= 0 && type < kScopeTypes ? n[type] : "Scope";
}

int ScopeModeCount(int type) {
    switch (type) {
        case kScopeWaveform: return 4;
        case kScopeVector: return 2;
        case kScopeChannel: return 6;
        case kScopeCie: return 3;
        default: return 1;
    }
}

const char* ScopeModeName(int type, int mode) {
    static const char* wf[] = {"Luma", "RGB", "YCbCr", "Parade"};
    static const char* vs[] = {"YUV", "HSL"};
    static const char* ch[] = {"R/G", "G/B", "R/B", "Y/Cb", "Y/Cr", "Cb/Cr"};
    static const char* cie[] = {"Rec 709", "P3", "Rec 2020"};
    if (mode < 0 || mode >= ScopeModeCount(type)) return "";
    switch (type) {
        case kScopeWaveform: return wf[mode];
        case kScopeVector: return vs[mode];
        case kScopeChannel: return ch[mode];
        case kScopeCie: return cie[mode];
        default: return "";
    }
}

std::string ScopeLabel(const ScopeConfig& s) {
    std::string l = ScopeTypeName(s.type);
    if (ScopeModeCount(s.type) > 1) l += std::string(" · ") + ScopeModeName(s.type, s.mode);
    return l;
}

float ScopeAspect(int type) {
    switch (type) {
        case kScopeVector:
        case kScopeChannel: return 1.0f;
        case kScopeSandClock: return 0.5f;
        case kScopeCie: return 0.8f / 0.9f;
        default: return 0.0f;
    }
}

void ScopePlotRect(const ScopeConfig& s, int W, int H, float out[4]) {
    const int fs = FontScaleOf(W, H);
    const float m = (float)(2 * fs);
    float x0 = m, y0 = m, x1 = W - m, y1 = H - m;
    if (s.type == kScopeWaveform || s.type == kScopeSatLum || s.type == kScopeCie) {
        x0 = (float)(fs * 6 * (s.type == kScopeCie ? 3 : 5) + fs * 4);  // números a la izquierda (hasta 5 cifras)
        y0 = (float)(fs * 5);
        y1 = H - (float)(fs * 5);
        if (s.type != kScopeWaveform) y1 = H - (float)(fs * 12);  // y debajo
    }
    const float a = ScopeAspect(s.type);
    if (a > 0) {
        float w = x1 - x0, h = y1 - y0;
        if (w / std::max(1.0f, h) > a) { const float nw = h * a; x0 += (w - nw) / 2; x1 = x0 + nw; }
        else { const float nh = w / a; y0 += (h - nh) / 2; y1 = y0 + nh; }
    }
    out[0] = x0; out[1] = y0; out[2] = std::max(1.0f, x1 - x0); out[3] = std::max(1.0f, y1 - y0);
}

void ScopeAccumSize(int type, int gridW, int& w, int& h) {
    switch (type) {
        case kScopeWaveform: w = std::max(16, gridW); h = 512; break;
        case kScopeSandClock: w = 512; h = 1024; break;
        case kScopeCie: w = 455; h = 512; break;
        default: w = 512; h = 512; break;
    }
}

int ScopeChannels(const ScopeConfig& s) {
    if (s.type == kScopeWaveform) return s.mode == 0 ? 1 : 3;
    if (s.type == kScopeSandClock) return 2;
    return 1;
}

void ScopeRgbToXyz(int space, float m[9]) {
    const float* p = kPrim[std::clamp(space, 0, 2)];
    // columnas: XYZ de cada primario con Y = 1, escaladas para que R+G+B = blanco D65
    double P[3][3], W[3] = {kD65[0] / kD65[1], 1.0, (1 - kD65[0] - kD65[1]) / kD65[1]};
    for (int c = 0; c < 3; ++c) {
        const double x = p[c * 2], y = p[c * 2 + 1];
        P[0][c] = x / y; P[1][c] = 1; P[2][c] = (1 - x - y) / y;
    }
    // S = P^-1 * W
    const double det = P[0][0] * (P[1][1] * P[2][2] - P[1][2] * P[2][1]) - P[0][1] * (P[1][0] * P[2][2] - P[1][2] * P[2][0]) +
                       P[0][2] * (P[1][0] * P[2][1] - P[1][1] * P[2][0]);
    double I[3][3];
    I[0][0] = (P[1][1] * P[2][2] - P[1][2] * P[2][1]) / det; I[0][1] = (P[0][2] * P[2][1] - P[0][1] * P[2][2]) / det;
    I[0][2] = (P[0][1] * P[1][2] - P[0][2] * P[1][1]) / det; I[1][0] = (P[1][2] * P[2][0] - P[1][0] * P[2][2]) / det;
    I[1][1] = (P[0][0] * P[2][2] - P[0][2] * P[2][0]) / det; I[1][2] = (P[0][2] * P[1][0] - P[0][0] * P[1][2]) / det;
    I[2][0] = (P[1][0] * P[2][1] - P[1][1] * P[2][0]) / det; I[2][1] = (P[0][1] * P[2][0] - P[0][0] * P[2][1]) / det;
    I[2][2] = (P[0][0] * P[1][1] - P[0][1] * P[1][0]) / det;
    double S[3];
    for (int r = 0; r < 3; ++r) S[r] = I[r][0] * W[0] + I[r][1] * W[1] + I[r][2] * W[2];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) m[r * 3 + c] = (float)(P[r][c] * S[c]);
}

bool ScopeMap(const ScopeConfig& s, const float* c, int ch, float x0, float& u, float& v) {
    float y, cb, cr;
    Ycc(c, y, cb, cr);
    switch (s.type) {
        case kScopeWaveform: {
            if (s.mode == 0) { u = x0; v = 1 - Cy(y); return true; }
            const float val = s.mode == 2 ? (ch == 0 ? Cy(y) : Cc(ch == 1 ? cb : cr)) : Cy(c[ch]);
            u = s.mode == 1 ? x0 : (ch + x0) / 3.0f;
            v = 1 - val;
            return true;
        }
        case kScopeVector: {
            if (s.mode == 0) {
                u = 0.5f + cb * 0.9f * s.zoom;
                v = 0.5f - cr * 0.9f * s.zoom;
            } else {
                float h, sat;
                Hsl(c, h, sat);
                const float a = (103.0f + h) * kPi / 180.0f, r = sat * 0.45f * s.zoom;
                u = 0.5f + r * std::cos(a);
                v = 0.5f - r * std::sin(a);
            }
            return true;
        }
        case kScopeSatLum: {
            const float mx = std::max(c[0], std::max(c[1], c[2])), mn = std::min(c[0], std::min(c[1], c[2]));
            u = Cy(y);
            v = 0.95f - 0.9f * std::max(0.0f, mx - mn);
            return true;
        }
        case kScopeChannel: {
            static const int ax[6][2] = {{0, 1}, {1, 2}, {0, 2}, {3, 4}, {3, 5}, {4, 5}};
            auto val = [&](int k) { return k < 3 ? Cy(c[k]) : k == 3 ? Cy(y) : Cc(k == 4 ? cb : cr); };
            const int m = std::clamp(s.mode, 0, 5);
            u = val(ax[m][0]);
            v = 1 - val(ax[m][1]);
            return true;
        }
        case kScopeSandClock: {
            const float X = ch == 0 ? c[2] - c[1] : c[0] - c[1], Y = ch == 0 ? c[2] + c[1] : c[0] + c[1];
            u = (256.0f + X * 230.0f) / 512.0f;
            v = ch == 0 ? (512.0f - Y * 230.0f) / 1024.0f : (512.0f + Y * 230.0f) / 1024.0f;
            return true;
        }
        case kScopeCie: {
            float m[9];
            ScopeRgbToXyz(s.mode, m);
            float l[3];
            for (int k = 0; k < 3; ++k) l[k] = std::copysign(std::pow(std::fabs(c[k]), 2.4f), c[k]);  // con signo, como la GPU
            const float X = m[0] * l[0] + m[1] * l[1] + m[2] * l[2], Y = m[3] * l[0] + m[4] * l[1] + m[5] * l[2],
                        Z = m[6] * l[0] + m[7] * l[1] + m[8] * l[2];
            const float sum = X + Y + Z;
            if (sum <= 1e-5f) return false;
            u = X / sum / 0.8f;
            v = 1 - Y / sum / 0.9f;
            return true;
        }
        default: return false;
    }
}

float ScopeGain(const ScopeConfig&, int accW, int accH, int points) {
    // Lo que se ve depende de la densidad de puntos por celda, no del tamaño: con más celdas o menos puntos, más ganancia
    return 0.6f * (float)accW * (float)accH / (float)std::max(points, 1);
}

// Fija (la antigua intensidad 0): más brillo empasta la zona densa y se pierde el detalle de la traza.
float ScopeBrightness(const ScopeConfig&) { return 1.0f / 3.0f; }

std::vector<uint8_t> ScopeOverlayImage(const ScopeConfig& s0, const InputConfig* curveIn, int W, int H) {
    ScopeConfig s = s0;
    s.zoom = 1;  // el zoom amplía la señal; la retícula y las cajas se quedan donde están
    Canvas cv(std::max(1, W), std::max(1, H));
    W = cv.W; H = cv.H;
    float pr[4];
    ScopePlotRect(s, W, H, pr);
    const int fs = FontScaleOf(W, H);
    const float px0 = pr[0], py0 = pr[1], pw = pr[2], ph = pr[3];
    auto X = [&](float u) { return px0 + u * pw; };
    auto Y = [&](float v) { return py0 + v * ph; };
    const float line[3] = {0.28f, 0.28f, 0.28f}, strong[3] = {0.45f, 0.45f, 0.45f}, text[3] = {0.62f, 0.62f, 0.62f};
    if (!s.grid) return cv.R210();

    // marcas de una escala de señal (Waveform, Sat/Lum): posición (0..1 en códigos) y número
    struct Tick { float pos; std::string t; bool strong; };
    std::vector<Tick> ticks;
    const bool stops = s.scale == 2 && curveIn && FcCurveIsLog(curveIn->curve);
    if (stops) {
        for (int st = -8; st <= 10; ++st) {
            const double sig = FcSignalAtStops(curveIn->curve, curveIn->ei, curveIn->fullLevels, st);
            const float p = Cy((float)sig);
            if (p < 0.005f || p > 0.995f) continue;
            char b[8];
            snprintf(b, sizeof(b), st == 0 ? "0" : "%+d", st);
            ticks.push_back({p, b, st == 0});
        }
    } else if (s.scale == 1) {
        for (int code = 0; code <= 1000; code += 100) ticks.push_back({code / 1023.0f, std::to_string(code), code == 0});
        ticks.push_back({64 / 1023.0f, "", true});   // límites de vídeo
        ticks.push_back({940 / 1023.0f, "", true});
    } else if (s.scale == 3) {  // 8 bits: 0-255 (16 y 235, los límites de vídeo)
        for (int c8 = 0; c8 <= 255; c8 += 32) ticks.push_back({c8 * 4 / 1023.0f, std::to_string(c8), c8 == 0});
        ticks.push_back({255 * 4 / 1023.0f, "255", false});
        ticks.push_back({16 * 4 / 1023.0f, "", true});
        ticks.push_back({235 * 4 / 1023.0f, "", true});
    } else if (s.scale == 4) {  // PQ (SMPTE ST 2084): nits
        const double m1 = 2610.0 / 16384, m2 = 2523.0 / 4096 * 128, c1 = 3424.0 / 4096, c2 = 2413.0 / 4096 * 32, c3 = 2392.0 / 4096 * 32;
        for (double nits : {0.0, 1.0, 10.0, 100.0, 203.0, 500.0, 1000.0, 2000.0, 4000.0, 10000.0}) {
            const double y = std::pow(nits / 10000.0, m1);
            const double e = std::pow((c1 + c2 * y) / (1 + c3 * y), m2);
            char b[16];
            snprintf(b, sizeof(b), "%g", nits);
            ticks.push_back({Cy((float)e), b, nits == 0 || nits == 203});
        }
    } else if (s.scale == 5) {  // HLG (BT.2100): nits en un monitor de 1000 nits (gamma del sistema 1,2)
        const double a = 0.17883277, bb = 0.28466892, c = 0.55991073;
        for (double nits : {0.0, 1.0, 10.0, 50.0, 100.0, 203.0, 500.0, 1000.0}) {
            const double ys = std::pow(nits / 1000.0, 1 / 1.2);
            const double e = ys <= 1.0 / 12 ? std::sqrt(3 * ys) : a * std::log(12 * ys - bb) + c;
            char b[16];
            snprintf(b, sizeof(b), "%g", nits);
            ticks.push_back({Cy((float)e), b, nits == 0 || nits == 203});
        }
    } else {
        for (int ire = 0; ire <= 100; ire += 10) ticks.push_back({Cy(ire / 100.0f), std::to_string(ire), ire == 0 || ire == 100});
    }

    // Marcas por orden de importancia (0 y extremos primero, luego las cercanas al gris): una línea o un número
    // solo si no pisa a uno ya puesto. Devuelve, por marca, 0 = nada, 1 = línea, 2 = línea y número.
    auto place = [&](auto pixelOf, float labGap) {
        std::vector<int> order(ticks.size()), res(ticks.size(), 0);
        for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            if (ticks[a].strong != ticks[b].strong) return ticks[a].strong;
            return std::fabs(ticks[a].pos - 0.4f) < std::fabs(ticks[b].pos - 0.4f);
        });
        std::vector<float> lines, labs;
        for (int i : order) {
            const float p = pixelOf(ticks[i].pos);
            bool ok = true;
            for (float q : lines) ok = ok && std::fabs(q - p) >= fs * 2.5f;
            if (!ok && !ticks[i].strong) continue;
            lines.push_back(p);
            res[i] = 1;
            if (ticks[i].t.empty()) continue;
            bool lab = true;
            for (float q : labs) lab = lab && std::fabs(q - p) >= labGap;
            if (lab) { labs.push_back(p); res[i] = 2; }
        }
        return res;
    };

    switch (s.type) {
        case kScopeWaveform: {
            const std::vector<int> r = place([&](float p) { return Y(1 - p); }, fs * 8.5f);
            for (size_t i = 0; i < ticks.size(); ++i) {
                if (!r[i]) continue;
                const Tick& t = ticks[i];
                const float y = Y(1 - t.pos);
                cv.HLine(y, px0, px0 + pw, t.strong ? strong : line);
                if (r[i] == 2) cv.Text((int)px0 - fs * 3 - cv.TextW(t.t.c_str(), fs), (int)(y - fs * 3.5f), t.t.c_str(), fs, text);
            }
            if (s.mode >= 2) {  // tres partes
                cv.VLine(X(1 / 3.0f), py0, py0 + ph, strong);
                cv.VLine(X(2 / 3.0f), py0, py0 + ph, strong);
                const char* names[2][3] = {{"Y", "CB", "CR"}, {"R", "G", "B"}};
                for (int k = 0; k < 3; ++k) {
                    const char* t = names[s.mode == 3 ? 1 : 0][k];
                    cv.Text((int)(X((k + 0.5f) / 3.0f) - cv.TextW(t, fs) / 2), (int)py0 + fs, t, fs, text);
                }
            }
            cv.Rect(px0, py0, px0 + pw, py0 + ph, line);
            break;
        }
        case kScopeSatLum: {
            const std::vector<int> r = place([&](float p) { return X(p); }, cv.TextW("1000", fs) + fs * 4.0f);
            for (size_t i = 0; i < ticks.size(); ++i) {
                if (!r[i]) continue;
                const Tick& t = ticks[i];
                const float x = X(t.pos);
                cv.VLine(x, py0, py0 + ph, t.strong ? strong : line);
                const int tw = cv.TextW(t.t.c_str(), fs);
                if (r[i] == 2) cv.Text((int)(x - tw / 2), (int)(py0 + ph + fs * 3), t.t.c_str(), fs, text);
            }
            for (int k = 0; k <= 4; ++k) {
                const float y = Y(0.95f - 0.9f * k / 4.0f);
                cv.HLine(y, px0, px0 + pw, k == 0 || k == 4 ? strong : line);
                if (k % 2 == 0) {
                    const std::string t = std::to_string(k * 25);
                    cv.Text((int)px0 - fs * 3 - cv.TextW(t.c_str(), fs), (int)(y - fs * 3.5f), t.c_str(), fs, text);
                }
            }
            break;
        }
        case kScopeVector: {
            cv.Clip(px0, py0, px0 + pw, py0 + ph);
            const float cx = X(0.5f), cy = Y(0.5f), R = 0.45f * s.zoom * pw;
            for (int k = 1; k <= 3; ++k) cv.Circle(cx, cy, R * k / 4.0f, line, 0.8f);  // anillos al 25, 50 y 75 %
            {   // aro exterior con el color de cada tono (el ángulo de cada tono, como en el modo HSL)
                const int n = std::max(90, (int)(R * 1.2f));
                for (int i = 0; i < n; ++i) {
                    const float a0 = 2 * kPi * i / n, a1 = 2 * kPi * (i + 1) / n;
                    float hue = std::fmod((a0 + a1) * 0.5f * 180.0f / kPi - 103.0f + 720.0f, 360.0f) / 60.0f;
                    const float xh = 1 - std::fabs(std::fmod(hue, 2.0f) - 1);
                    float rgb[3] = {0, 0, 0};
                    const int hi = (int)hue % 6;
                    const float tab[6][3] = {{1, xh, 0}, {xh, 1, 0}, {0, 1, xh}, {0, xh, 1}, {xh, 0, 1}, {1, 0, xh}};
                    for (int q = 0; q < 3; ++q) rgb[q] = 0.25f + 0.6f * tab[hi][q];
                    cv.Line(cx + R * std::cos(a0), cy - R * std::sin(a0), cx + R * std::cos(a1), cy - R * std::sin(a1), rgb, 2.5f);
                }
            }
            cv.HLine(cy, cx - R, cx + R, line);
            cv.VLine(cx, cy - R, cy + R, line);
            if (s.skin) {  // línea de piel: 123° (eje I)
                const float a = 123.0f * kPi / 180.0f;
                const float sk[3] = {0.85f, 0.55f, 0.35f};
                cv.Line(cx, cy, cx + R * 1.05f * std::cos(a), cy - R * 1.05f * std::sin(a), sk, 1.5f);
            }
            // YUV: barras al 75 %, como los programas de color; en HSL, al 75 % y al 100 % caen igual (en el borde)
            const float amp = s.mode == 0 ? 0.75f : 1.0f;
            struct Lab { int x, y; const char* t; float c[3]; };
            std::vector<Lab> labs;
            const float cols[6][3] = {{1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {0, 1, 1}, {0, 0, 1}, {1, 0, 1}};
            const char* names[6] = {"R", "Y", "G", "C", "B", "M"};
            for (int k = 0; k < 6; ++k) {
                float rgb[3] = {cols[k][0] * amp, cols[k][1] * amp, cols[k][2] * amp};
                float u, v;
                if (s.mode == 1) {  // HSL: las barras al 75 % también tienen saturación 100 %: cajas en el borde
                    float h, sat;
                    Hsl(rgb, h, sat);
                    const float a = (103.0f + h) * kPi / 180.0f, r = 0.45f * s.zoom;
                    u = 0.5f + r * std::cos(a);
                    v = 0.5f - r * std::sin(a);
                } else {
                    ScopeMap(s, rgb, 0, 0, u, v);
                }
                const float bx = X(u), by = Y(v), b = std::max(3.0f, pw * 0.025f);
                const float bc[3] = {0.35f + 0.5f * cols[k][0], 0.35f + 0.5f * cols[k][1], 0.35f + 0.5f * cols[k][2]};
                cv.Rect(bx - b, by - b, bx + b, by + b, bc);
                cv.Rect(bx - b * 0.4f, by - b * 0.4f, bx + b * 0.4f, by + b * 0.4f, bc);  // caja interior: el punto exacto
                const float dx = bx - cx, dy = by - cy, d = std::max(1.0f, std::sqrt(dx * dx + dy * dy));
                if (bx > px0 && bx < px0 + pw && by > py0 && by < py0 + ph)
                    labs.push_back({(int)(bx - dx / d * b * 2.8f - fs * 2.5f), (int)(by - dy / d * b * 2.8f - fs * 3.5f), names[k],
                                    {bc[0], bc[1], bc[2]}});
            }
            cv.NoClip();
            for (const Lab& lb : labs) cv.Text(lb.x, lb.y, lb.t, fs, lb.c);  // por dentro de la caja, hacia el centro
            break;
        }
        case kScopeChannel: {
            static const int ax[6][2] = {{0, 1}, {1, 2}, {0, 2}, {3, 4}, {3, 5}, {4, 5}};
            static const char* nm[6] = {"R", "G", "B", "Y", "CB", "CR"};
            const int m = std::clamp(s.mode, 0, 5);
            auto pos = [&](int k, float t) { return k < 4 ? Cy(t) : Cc(t - 0.5f); };  // t: 0, 0,5 o 1
            for (int axis = 0; axis < 2; ++axis)
                for (float t : {0.0f, 0.5f, 1.0f}) {
                    const float p = pos(ax[m][axis], t);
                    if (axis == 0) cv.VLine(X(p), py0, py0 + ph, t == 0.5f ? line : strong);
                    else cv.HLine(Y(1 - p), px0, px0 + pw, t == 0.5f ? line : strong);
                }
            if (m < 3) cv.Line(X(Cy(0)), Y(1 - Cy(0)), X(Cy(1)), Y(1 - Cy(1)), line);  // neutros (R=G, Y=Cb...)
            cv.Text((int)(px0 + pw - cv.TextW(nm[ax[m][0]], fs) - fs * 2), (int)(py0 + ph - fs * 9), nm[ax[m][0]], fs, text);
            cv.Text((int)px0 + fs * 2, (int)py0 + fs * 2, nm[ax[m][1]], fs, text);
            cv.Rect(px0, py0, px0 + pw, py0 + ph, line);
            break;
        }
        case kScopeSandClock: {
            auto P = [&](float Xv, float Yv, bool up, float& x, float& y) {
                x = X((256.0f + Xv * 230.0f) / 512.0f);
                y = Y(up ? (512.0f - Yv * 230.0f) / 1024.0f : (512.0f + Yv * 230.0f) / 1024.0f);
            };
            for (int up = 0; up < 2; ++up) {
                float a[2], b[2], c[2], d[2];
                P(0, 0, up, a[0], a[1]);   // negro
                P(-1, 1, up, b[0], b[1]);  // verde solo
                P(0, 2, up, c[0], c[1]);   // blanco
                P(1, 1, up, d[0], d[1]);   // azul (arriba) o rojo (abajo) solo
                // los bordes de fuera (hacia el blanco) en el color del canal que llega al 100 %
                const float gC[3] = {0.25f, 0.75f, 0.3f}, bC[3] = {0.3f, 0.4f, 0.95f}, rC[3] = {0.9f, 0.28f, 0.25f};
                cv.Line(a[0], a[1], b[0], b[1], strong); cv.Line(b[0], b[1], c[0], c[1], gC, 1.5f);
                cv.Line(c[0], c[1], d[0], d[1], up ? bC : rC, 1.5f); cv.Line(d[0], d[1], a[0], a[1], strong);
                float m1[2], m2[2];  // diamante interior al 50 %
                P(-0.5f, 0.5f, up, m1[0], m1[1]); P(0.5f, 0.5f, up, m2[0], m2[1]);
                float cc[2];
                P(0, 1, up, cc[0], cc[1]);
                cv.Line(a[0], a[1], cc[0], cc[1], line);
                cv.Line(b[0], b[1], d[0], d[1], line);
                const char* nl = up ? "B" : "R";
                cv.Text((int)(d[0] + fs * 2), (int)(d[1] - fs * 3.5f), nl, fs, text);
                cv.Text((int)(b[0] - fs * 7), (int)(b[1] - fs * 3.5f), "G", fs, text);
            }
            break;
        }
        case kScopeCie: {
            cv.Clip(px0, py0, px0 + pw, py0 + ph);
            auto P = [&](float x, float y, float& ox, float& oy) { ox = X(x / 0.8f); oy = Y(1 - y / 0.9f); };
            const int n = (int)(sizeof(kLocus) / sizeof(kLocus[0]));
            for (int i = 0; i < n; ++i) {
                float a0, a1, b0, b1;
                P(kLocus[i][0], kLocus[i][1], a0, a1);
                P(kLocus[(i + 1) % n][0], kLocus[(i + 1) % n][1], b0, b1);
                cv.Line(a0, a1, b0, b1, strong);
            }
            for (int sp = 0; sp < 3; ++sp) {
                const float* p = kPrim[sp];
                const bool on = sp == s.mode;
                const float col[3] = {on ? 0.8f : 0.3f, on ? 0.8f : 0.3f, on ? 0.8f : 0.3f};
                for (int k = 0; k < 3; ++k) {
                    float a0, a1, b0, b1;
                    P(p[k * 2], p[k * 2 + 1], a0, a1);
                    P(p[(k + 1) % 3 * 2], p[(k + 1) % 3 * 2 + 1], b0, b1);
                    cv.Line(a0, a1, b0, b1, col, on ? 1.5f : 1.0f);
                }
            }
            float wx, wy;
            P(kD65[0], kD65[1], wx, wy);
            cv.HLine(wy, wx - fs * 3, wx + fs * 3, text);
            cv.VLine(wx, wy - fs * 3, wy + fs * 3, text);
            for (float g = 0.1f; g < 0.85f; g += 0.1f) {  // rejilla cada 0,1
                float a0, a1;
                P(g, 0, a0, a1);
                cv.VLine(a0, py0, py0 + ph, line);
                P(0, g, a0, a1);
                cv.HLine(a1, px0, px0 + pw, line);
            }
            cv.NoClip();
            cv.Rect(px0, py0, px0 + pw, py0 + ph, line);
            for (int k = 0; k <= 9; ++k) {  // números: x abajo (0,0 a 0,8) e y a la izquierda (0,0 a 0,9)
                char t[8];
                snprintf(t, sizeof(t), "0.%d", k);
                float a0, a1;
                if (k <= 8 && (k % 2 == 0 || pw > fs * 160)) {
                    P(k / 10.0f, 0, a0, a1);
                    cv.Text((int)(a0 - cv.TextW(t, fs) / 2), (int)(py0 + ph + fs * 3), t, fs, text);
                }
                if (k % 2 == 0 || ph > fs * 160) {
                    P(0, k / 10.0f, a0, a1);
                    cv.Text((int)px0 - fs * 3 - cv.TextW(t, fs), (int)(a1 - fs * 3.5f), t, fs, text);
                }
            }
            break;
        }
        default: break;
    }
    return cv.R210();
}

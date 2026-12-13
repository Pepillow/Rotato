#include "Lut.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

static std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

bool ParseCube(const std::string& text, Lut3D& out, std::string& err) {
    Lut3D l;
    int size3 = 0, size1 = 0;
    std::vector<float> data;
    std::istringstream ss(text);
    std::string line;
    int lineNo = 0;
    while (std::getline(ss, line)) {
        ++lineNo;
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (isalpha((unsigned char)line[0])) {
            std::istringstream ls(line);
            std::string key;
            ls >> key;
            if (key == "TITLE") {
                size_t q1 = line.find('"'), q2 = line.rfind('"');
                l.title = q1 != std::string::npos && q2 > q1 ? line.substr(q1 + 1, q2 - q1 - 1) : Trim(line.substr(5));
            } else if (key == "LUT_3D_SIZE") {
                ls >> size3;
            } else if (key == "LUT_1D_SIZE") {
                ls >> size1;
            } else if (key == "DOMAIN_MIN") {
                ls >> l.domainMin[0] >> l.domainMin[1] >> l.domainMin[2];
            } else if (key == "DOMAIN_MAX") {
                ls >> l.domainMax[0] >> l.domainMax[1] >> l.domainMax[2];
            } else if (key == "LUT_3D_INPUT_RANGE" || key == "LUT_1D_INPUT_RANGE") {
                float a = 0, b = 1;
                ls >> a >> b;
                for (int k = 0; k < 3; ++k) { l.domainMin[k] = a; l.domainMax[k] = b; }
            }
            // otras palabras clave (p. ej. LUT_IN_VIDEO_RANGE de algunos programas): se ignoran
            continue;
        }
        float r, g, b;
        if (sscanf(line.c_str(), "%f %f %f", &r, &g, &b) != 3) {
            err = "línea " + std::to_string(lineNo) + ": se esperaban tres números";
            return false;
        }
        data.push_back(r);
        data.push_back(g);
        data.push_back(b);
    }
    for (int k = 0; k < 3; ++k)
        if (!(l.domainMax[k] > l.domainMin[k])) { err = "DOMAIN_MIN/MAX no válidos"; return false; }

    if (size3 > 0) {
        if (size3 < 2 || size3 > 129) { err = "LUT_3D_SIZE fuera de rango (2-129)"; return false; }
        const size_t need = (size_t)size3 * size3 * size3 * 3;
        if (data.size() != need) {
            err = "el LUT de " + std::to_string(size3) + " puntos debería tener " + std::to_string(need / 3) +
                  " filas y tiene " + std::to_string(data.size() / 3);
            return false;
        }
        l.size = size3;
        l.rgb = std::move(data);
    } else if (size1 > 0) {
        // LUT 1D: una curva por canal. Se convierte a 3D de 33 puntos (cada canal, su curva).
        if (size1 < 2 || (size_t)size1 * 3 != data.size()) { err = "LUT 1D mal formado"; return false; }
        const int n = 33;
        auto curve = [&](int ch, float x) {  // x en 0..1
            float p = x * (size1 - 1);
            int i = std::min((int)p, size1 - 2);
            float f = p - i;
            return data[(size_t)i * 3 + ch] * (1 - f) + data[(size_t)(i + 1) * 3 + ch] * f;
        };
        l.size = n;
        l.rgb.resize((size_t)n * n * n * 3);
        for (int b = 0; b < n; ++b)
            for (int g = 0; g < n; ++g)
                for (int r = 0; r < n; ++r) {
                    float* o = &l.rgb[((size_t)b * n * n + (size_t)g * n + r) * 3];
                    o[0] = curve(0, r / float(n - 1));
                    o[1] = curve(1, g / float(n - 1));
                    o[2] = curve(2, b / float(n - 1));
                }
        l.from1D = true;
    } else {
        err = "no es un LUT .cube (falta LUT_3D_SIZE)";
        return false;
    }
    out = std::move(l);
    return true;
}

bool LoadCube(const std::string& path, Lut3D& out, std::string& err) {
    FILE* f = nullptr;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n : 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    f = _wfopen(w.c_str(), L"rb");
#else
    f = fopen(path.c_str(), "rb");
#endif
    if (!f) { err = "no se puede abrir el archivo"; return false; }
    std::string text;
    char buf[65536];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, r);
    fclose(f);
    if (text.size() > 64u * 1024 * 1024) { err = "archivo demasiado grande"; return false; }
    return ParseCube(text, out, err);
}

// Interpolación tetraédrica (la estándar en LUTs de color: exacta en los ejes grises y sin el
// desvío de la trilineal). La GPU hace exactamente lo mismo.
void ApplyLut(const Lut3D& lut, const float in[3], float out[3]) {
    const int n = lut.size;
    float p[3];
    int i0[3], i1[3];
    float f[3];
    for (int k = 0; k < 3; ++k) {
        float x = (in[k] - lut.domainMin[k]) / (lut.domainMax[k] - lut.domainMin[k]);
        x = std::clamp(x, 0.0f, 1.0f) * (n - 1);
        i0[k] = std::min((int)x, n - 2);
        i1[k] = i0[k] + 1;
        f[k] = x - i0[k];
        p[k] = x;
    }
    (void)p;
    auto at = [&](int r, int g, int b, int c) { return lut.rgb[(((size_t)b * n + g) * n + r) * 3 + c]; };
    const float fr = f[0], fg = f[1], fb = f[2];
    for (int c = 0; c < 3; ++c) {
        const float c000 = at(i0[0], i0[1], i0[2], c), c111 = at(i1[0], i1[1], i1[2], c);
        float v;
        if (fr > fg) {
            if (fg > fb) {        // r > g > b
                v = (1 - fr) * c000 + (fr - fg) * at(i1[0], i0[1], i0[2], c) + (fg - fb) * at(i1[0], i1[1], i0[2], c) + fb * c111;
            } else if (fr > fb) { // r > b >= g
                v = (1 - fr) * c000 + (fr - fb) * at(i1[0], i0[1], i0[2], c) + (fb - fg) * at(i1[0], i0[1], i1[2], c) + fg * c111;
            } else {              // b >= r > g
                v = (1 - fb) * c000 + (fb - fr) * at(i0[0], i0[1], i1[2], c) + (fr - fg) * at(i1[0], i0[1], i1[2], c) + fg * c111;
            }
        } else {
            if (fb > fg) {        // b > g >= r
                v = (1 - fb) * c000 + (fb - fg) * at(i0[0], i0[1], i1[2], c) + (fg - fr) * at(i0[0], i1[1], i1[2], c) + fr * c111;
            } else if (fb > fr) { // g >= b > r
                v = (1 - fg) * c000 + (fg - fb) * at(i0[0], i1[1], i0[2], c) + (fb - fr) * at(i0[0], i1[1], i1[2], c) + fr * c111;
            } else {              // g >= r >= b
                v = (1 - fg) * c000 + (fg - fr) * at(i0[0], i1[1], i0[2], c) + (fr - fb) * at(i1[0], i1[1], i0[2], c) + fb * c111;
            }
        }
        out[c] = v;
    }
}

std::string LutFileName(const std::string& path) {
    size_t k = path.find_last_of("\\/");
    return k == std::string::npos ? path : path.substr(k + 1);
}

// Scopes: Waveform, Vectorscopio, Sat/Lum, Channel Plot, Sand Clock y CIE. Código portable: nombres, geometría
// (dónde cae cada valor) y la retícula con sus números, que se dibuja en la CPU y se sube como una imagen más.
// La traza se acumula en la GPU (Shaders.h / ShadersMetal.h) con las mismas fórmulas que ScopeMap.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "Config.h"

const char* ScopeTypeName(int type);              // "Waveform"...
int ScopeModeCount(int type);                     // 1 si no tiene modos
const char* ScopeModeName(int type, int mode);    // "Luma", "YUV", "R/G"...
std::string ScopeLabel(const ScopeConfig& s);     // "Waveform · Luma"
// Proporción ancho/alto del gráfico (0 = se estira a la subcapa)
float ScopeAspect(int type);
// Rectángulo del gráfico dentro de la subcapa (W x H píxeles): x y w h. Deja sitio a los números a la izquierda.
void ScopePlotRect(const ScopeConfig& s, int W, int H, float out[4]);
// Tamaño de la textura donde se acumula la traza (gridW: columnas muestreadas de la imagen, para el Waveform).
void ScopeAccumSize(int type, int gridW, int& w, int& h);
// Canales por píxel (1 = un punto por píxel; 3 = uno por canal: RGB, Parade, YCbCr)
int ScopeChannels(const ScopeConfig& s);
// Dónde cae en el gráfico (u, v de 0 a 1, v hacia abajo) el canal 'ch' de un píxel con señal rgb (0..1 = 0..100 IRE)
// en la columna x0 (0..1) de la imagen. Lo mismo que hace la GPU; para las autopruebas.
bool ScopeMap(const ScopeConfig& s, const float rgb[3], int ch, float x0, float& u, float& v);
// Matriz RGB lineal -> XYZ del espacio de la señal (CIE): 0 Rec 709, 1 P3 D65, 2 Rec 2020
void ScopeRgbToXyz(int space, float m[9]);
// Retícula con números a W x H, en r210 (como FcLegendImage). 'curveIn': entrada con curva log para la escala en
// Stops (nullptr = sin Stops).
std::vector<uint8_t> ScopeOverlayImage(const ScopeConfig& s, const InputConfig* curveIn, int W, int H);
// Ganancia de la traza: brillo = (1 - exp(-cuenta * ganancia)) * ScopeBrightness (fijo). Antes, la intensidad subía el brillo de
// toda la traza por igual (sin despertar antes los puntos sueltos).
float ScopeGain(const ScopeConfig& s, int accW, int accH, int points);
float ScopeBrightness(const ScopeConfig& s);
// Tamaño de la letra de los números de la retícula y de las marcas para un scope de W x H
int ScopeFontScale(int W, int H);
// Fuente (TTF) para los números de las retículas; sin ella, letra de píxeles. Devuelve false si no se puede leer.
bool ScopeSetFont(const std::vector<unsigned char>& ttf);
// Texto con la letra de los scopes sobre una imagen RGB (W x H x 3, 0..1), para la leyenda del False Color. 's' es el
// tamaño (el de ScopeFontScale); 'y' es la parte de arriba de las cifras (alto 7 * s).
void ScopeDrawText(std::vector<float>& rgb, int W, int H, int x, int y, const char* t, int s, const float c[3]);
int ScopeTextWidth(const char* t, int s);

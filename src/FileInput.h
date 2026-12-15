// Archivos como entrada: una imagen fija (PNG, JPG, TIFF, DPX) o un vídeo (ProRes, H.264, HEVC) se comporta como
// un conector más: se elige en una entrada y entrega fotogramas como una captura, con su propia reproducción
// (reproducir, pausa, bucle, ir a un punto). Decodifican: AVFoundation en Mac (FileDecoderMac.mm), FFmpeg en
// Windows (FileDecoderFFmpeg.cpp) y aquí mismo los DPX (10 bits tal cual).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "VideoIO.h"

// Fotograma decodificado: v210 (fmt 1), UYVY (fmt 0) o r210 (fmt 2), como las capturas (VideoIO.h).
struct DecodedFrame {
    std::vector<uint8_t> data;
    int w = 0, h = 0, rowBytes = 0, fmt = 1;
    double pts = 0;  // segundos
};

class IFileDecoder {
public:
    virtual ~IFileDecoder() = default;
    virtual bool Open(const std::string& path, std::string& err) = 0;
    virtual bool IsStill() const = 0;       // imagen fija: un solo fotograma
    virtual double Fps() const = 0;
    virtual double Duration() const = 0;    // segundos
    virtual int Width() const = 0;
    virtual int Height() const = 0;
    virtual bool Next(DecodedFrame& f) = 0; // el siguiente fotograma; false al acabar (o si falla)
    virtual bool Seek(double t) = 0;        // el siguiente Next da el fotograma de 't' (o el primero después)
    virtual std::string Codec() const = 0;  // "Apple ProRes 422 HQ"... para la interfaz
};

// Decodificador de la plataforma (nullptr si no hay: p. ej. Windows sin las DLL de FFmpeg).
std::unique_ptr<IFileDecoder> CreatePlatformDecoder();
// DPX de 10 bits (RGB, método A), en cualquier plataforma.
std::unique_ptr<IFileDecoder> CreateDpxDecoder();
// El adecuado para el archivo (por su extensión); nullptr si no se puede leer.
std::unique_ptr<IFileDecoder> OpenMediaFile(const std::string& path, std::string& err);

bool IsMediaFile(const std::string& path);     // por la extensión
bool IsStillImageFile(const std::string& path);
const char* MediaFileExtensions();             // "mov, mp4, ..." para la interfaz
std::string MediaFileName(const std::string& path);  // nombre sin carpeta
std::string FileConnectorId(const std::string& path); // "file:<ruta>"
bool IsFileConnectorId(const std::string& id);
std::string FileConnectorPath(const std::string& id);

// Reproducción de una entrada de archivo (la captura de un conector de archivo la implementa).
class IFilePlayer {
public:
    virtual ~IFilePlayer() = default;
    virtual bool IsStill() const = 0;
    virtual double Duration() const = 0;
    virtual double Position() const = 0;
    virtual double Fps() const = 0;
    virtual bool Playing() const = 0;
    virtual void SetPlaying(bool on) = 0;
    virtual bool Loop() const = 0;
    virtual void SetLoop(bool on) = 0;
    virtual void Seek(double t) = 0;
};

std::unique_ptr<IConnector> CreateFileConnector(const std::string& path);

// v210 a partir de planos 4:2:2 de 10 bits (Y w, Cb y Cr w/2 muestras por línea), para los decodificadores.
void PackV210Line(const uint16_t* y, const uint16_t* cb, const uint16_t* cr, int w, uint8_t* out);
// r210 con códigos de vídeo (0..1 -> 64..940) a partir de RGB de 16 bits por canal (0..65535).
void PackR210VideoLine(const uint16_t* rgb, int w, int stride, uint8_t* out);

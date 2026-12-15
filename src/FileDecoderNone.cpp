// Sin decodificador de vídeo (compilación sin FFmpeg): solo se pueden abrir DPX.
#include "FileInput.h"

std::unique_ptr<IFileDecoder> CreatePlatformDecoder() { return nullptr; }

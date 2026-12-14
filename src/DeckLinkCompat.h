// Lo que cambia entre el SDK de DeckLink de Windows (COM) y el de macOS: cadenas (BSTR /
// CFStringRef), comparación de identificadores de interfaz, booleanos y cómo se crea el iterador.
// El resto de la API es idéntica, así que DeckLinkIO.cpp es el mismo en las dos plataformas.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>  // "interface", COM (por si WIN32_LEAN_AND_MEAN está definido, p. ej. por el SDK de AJA)
#include <oleauto.h>
#include "DeckLinkAPI_h.h"

using DLString = BSTR;
using DLBool = BOOL;
inline void DLStringFree(DLString s) { if (s) SysFreeString(s); }
inline std::string DLStringToUtf8(DLString s) {
    if (!s) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n, nullptr, nullptr);
    return out;
}
inline bool DLSameIID(REFIID a, REFIID b) { return IsEqualGUID(a, b) != 0; }
inline bool DLIsIUnknown(REFIID a) { return DLSameIID(a, IID_IUnknown); }
inline IDeckLinkIterator* DLCreateIterator() {
    IDeckLinkIterator* it = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator, (void**)&it))) return nullptr;
    return it;
}
inline IDeckLinkAPIInformation* DLCreateAPIInformation() {
    IDeckLinkAPIInformation* info = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CDeckLinkAPIInformation, nullptr, CLSCTX_ALL, IID_IDeckLinkAPIInformation, (void**)&info)))
        return nullptr;
    return info;
}

#else  // macOS
#include <CoreFoundation/CoreFoundation.h>
#include "DeckLinkAPI.h"
#include "DeckLinkAPI_v15_3_1.h"
#include "DeckLinkAPIVideoInput_v15_3_1.h"
#include "DeckLinkAPIVideoOutput_v15_3_1.h"

#ifndef STDMETHODCALLTYPE
#define STDMETHODCALLTYPE
#endif
using DLString = CFStringRef;
using DLBool = bool;
inline void DLStringFree(DLString s) { if (s) CFRelease(s); }
inline std::string DLStringToUtf8(DLString s) {
    if (!s) return "";
    const CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out((size_t)n, '\0');
    if (!CFStringGetCString(s, &out[0], n, kCFStringEncodingUTF8)) return "";
    out.resize(strlen(out.c_str()));
    return out;
}
inline bool DLSameIID(REFIID a, REFIID b) { return memcmp(&a, &b, sizeof(REFIID)) == 0; }
inline bool DLIsIUnknown(REFIID a) {
    const CFUUIDBytes u = CFUUIDGetUUIDBytes(IUnknownUUID);
    return memcmp(&a, &u, sizeof(REFIID)) == 0;
}
inline IDeckLinkIterator* DLCreateIterator() { return CreateDeckLinkIteratorInstance(); }
inline IDeckLinkAPIInformation* DLCreateAPIInformation() { return CreateDeckLinkAPIInformationInstance(); }
#endif

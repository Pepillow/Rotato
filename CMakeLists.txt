cmake_minimum_required(VERSION 3.20)
project(Multiview C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Runtime de C++ estático: el .exe funciona sin instalar el redistribuible de Visual C++
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Por defecto usa las cabeceras incluidas en el repositorio (Desktop Video SDK 16.6)
set(DECKLINK_SDK_DIR "${CMAKE_SOURCE_DIR}/third_party/decklink-sdk/Win/include"
    CACHE PATH "Carpeta Win/include del Blackmagic Desktop Video SDK")
if(NOT EXISTS "${DECKLINK_SDK_DIR}/DeckLinkAPI.idl")
    message(FATAL_ERROR
        "No encuentro DeckLinkAPI.idl. Indica la carpeta Win/include del SDK, por ejemplo:\n"
        "  cmake -B build -DDECKLINK_SDK_DIR=\"C:/Blackmagic DeckLink SDK 15.0/Win/include\"")
endif()

# El SDK de Windows trae la API como IDL: se compila con MIDL a cabecera C++.
set(DL_GEN "${CMAKE_BINARY_DIR}/decklink")
file(MAKE_DIRECTORY "${DL_GEN}")
add_custom_command(
    OUTPUT "${DL_GEN}/DeckLinkAPI_h.h" "${DL_GEN}/DeckLinkAPI_i.c"
    COMMAND midl /nologo /env x64 /I "${DECKLINK_SDK_DIR}"
            /h DeckLinkAPI_h.h /iid DeckLinkAPI_i.c /tlb DeckLinkAPI.tlb
            /out "${DL_GEN}" "${DECKLINK_SDK_DIR}/DeckLinkAPI.idl"
    DEPENDS "${DECKLINK_SDK_DIR}/DeckLinkAPI.idl"
    COMMENT "MIDL: DeckLinkAPI.idl")

add_executable(multiview
    src/main.cpp
    src/Config.cpp
    src/Compositor.cpp
    src/DeckLinkIO.cpp
    "${DL_GEN}/DeckLinkAPI_i.c")

target_include_directories(multiview PRIVATE src "${DL_GEN}" "${DECKLINK_SDK_DIR}")
target_compile_definitions(multiview PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(multiview PRIVATE d3d11 d3dcompiler ole32 oleaut32)
if(MSVC)
    target_compile_options(multiview PRIVATE /utf-8 /W3 /O2)
endif()

# Copia la configuración de ejemplo junto al .exe (solo si no existe una ya)
add_custom_command(TARGET multiview POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DSRC="${CMAKE_SOURCE_DIR}/multiview.ini"
            -DDST="$<TARGET_FILE_DIR:multiview>/multiview.ini"
            -P "${CMAKE_SOURCE_DIR}/cmake/copy_if_missing.cmake")

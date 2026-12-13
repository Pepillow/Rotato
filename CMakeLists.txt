cmake_minimum_required(VERSION 3.20)
project(Rotato C CXX)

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

# Dear ImGui (interfaz gráfica), descargado al configurar
include(FetchContent)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)
set(IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)

# AJA (Kona, Corvid, Io...): SDK libajantv2 de código abierto (licencia MIT), descargado al configurar.
option(ROTATO_AJA "Compatibilidad con tarjetas y equipos AJA" ON)
if(ROTATO_AJA)
    set(AJANTV2_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
    set(AJANTV2_DISABLE_TOOLS ON CACHE BOOL "" FORCE)
    set(AJANTV2_DISABLE_TESTS ON CACHE BOOL "" FORCE)
    set(AJANTV2_DISABLE_DRIVER ON CACHE BOOL "" FORCE)
    set(AJANTV2_DISABLE_PLUGIN_LOAD ON CACHE BOOL "" FORCE)
    set(AJANTV2_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(AJA_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    FetchContent_Declare(ajantv2
        GIT_REPOSITORY https://github.com/aja-video/libajantv2.git
        GIT_TAG ntv2_18_0_0
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(ajantv2)
endif()

add_executable(rotato WIN32
    src/App.cpp
    src/PlatformWin.cpp
    src/Config.cpp
    src/CompositorD3D11.cpp
    src/DeckLinkIO.cpp
    src/VideoIO.cpp
    src/Lut.cpp
    "${DL_GEN}/DeckLinkAPI_i.c"
    resources/rotato.rc
    ${IMGUI_SOURCES})

set_target_properties(rotato PROPERTIES OUTPUT_NAME "Rotato")  # Rotato.exe
target_include_directories(rotato PRIVATE src "${DL_GEN}" "${DECKLINK_SDK_DIR}" ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(rotato PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(rotato PRIVATE d3d11 d3dcompiler dxgi ole32 oleaut32 comdlg32)
if(MSVC)
    target_compile_options(rotato PRIVATE /utf-8 /W3 /O2)
endif()
if(ROTATO_AJA)
    target_sources(rotato PRIVATE src/AjaIO.cpp)
    target_compile_definitions(rotato PRIVATE ROTATO_WITH_AJA)
    target_link_libraries(rotato PRIVATE ajantv2)
endif()

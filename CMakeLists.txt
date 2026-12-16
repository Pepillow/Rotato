cmake_minimum_required(VERSION 3.20)

# macOS: una sola app para Apple Silicon e Intel (binario universal), desde macOS 11
if(CMAKE_HOST_APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
    # El SDK de AJA necesita la ruta del SDK de macOS con su versión (MacOSX15.2.sdk, no MacOSX.sdk)
    if(NOT CMAKE_OSX_SYSROOT)
        execute_process(COMMAND xcrun --sdk macosx --show-sdk-path OUTPUT_VARIABLE _sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND xcrun --sdk macosx --show-sdk-version OUTPUT_VARIABLE _ver OUTPUT_STRIP_TRAILING_WHITESPACE)
        get_filename_component(_dir "${_sdk}" DIRECTORY)
        if(NOT _ver MATCHES "\\.")
            set(_ver "${_ver}.0")
        endif()
        if(EXISTS "${_dir}/MacOSX${_ver}.sdk")
            set(_sdk "${_dir}/MacOSX${_ver}.sdk")
        else()
            get_filename_component(_sdk "${_sdk}" REALPATH)
        endif()
        set(CMAKE_OSX_SYSROOT "${_sdk}" CACHE PATH "")
    endif()
endif()

project(Rotato VERSION 0.1.0 LANGUAGES C CXX)
configure_file(resources/version.h.in "${CMAKE_BINARY_DIR}/generated/version.h")
if(APPLE)
    enable_language(OBJC OBJCXX)  # GLFW es Objective-C (.m); nuestras partes de Mac, Objective-C++ (.mm)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Runtime de C++ estático: el .exe funciona sin instalar el redistribuible de Visual C++
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)

# Dear ImGui (interfaz gráfica), descargado al configurar
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)
set(IMGUI_SOURCES
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp)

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

set(COMMON_SOURCES
    src/App.cpp
    src/Config.cpp
    src/VideoIO.cpp
    src/Lut.cpp
    src/FalseColor.cpp
    src/Scopes.cpp
    src/FileInput.cpp)

if(WIN32)
    # ------------------------------------------------------------------ Windows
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

    # FFmpeg (LGPL, compilación "shared"): cabeceras para compilar; las DLL se copian a la carpeta ffmpeg junto al .exe y se cargan al
    # abrir el primer vídeo. Sin FFMPEG_DIR, Rotato compila igual (solo lee DPX como archivo).
    set(FFMPEG_DIR "" CACHE PATH "Carpeta de FFmpeg (con include y bin), p. ej. una compilación win64-lgpl-shared")
    if(FFMPEG_DIR AND EXISTS "${FFMPEG_DIR}/include/libavcodec/avcodec.h")
        set(ROTATO_FILE_DECODER src/FileDecoderFFmpeg.cpp)
        message(STATUS "FFmpeg: ${FFMPEG_DIR}")
    else()
        set(ROTATO_FILE_DECODER src/FileDecoderNone.cpp)
        message(STATUS "FFmpeg: no (sin vídeo como archivo)")
    endif()
    add_executable(rotato WIN32
        ${COMMON_SOURCES}
        ${ROTATO_FILE_DECODER}
        src/PlatformWin.cpp
        src/CompositorD3D11.cpp
        src/DeckLinkIO.cpp
        "${DL_GEN}/DeckLinkAPI_i.c"
        resources/rotato.rc
        ${IMGUI_SOURCES}
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
    set_target_properties(rotato PROPERTIES OUTPUT_NAME "Rotato")  # Rotato.exe
    target_include_directories(rotato PRIVATE "${DL_GEN}" "${DECKLINK_SDK_DIR}")
    target_compile_definitions(rotato PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS ROTATO_WITH_DECKLINK)
    target_link_libraries(rotato PRIVATE d3d11 d3dcompiler dxgi ole32 oleaut32 comdlg32 shell32)
    if(ROTATO_FILE_DECODER STREQUAL "src/FileDecoderFFmpeg.cpp")
        target_include_directories(rotato PRIVATE "${FFMPEG_DIR}/include")
        file(GLOB FFMPEG_DLLS "${FFMPEG_DIR}/bin/*.dll")
        foreach(dll ${FFMPEG_DLLS})
            add_custom_command(TARGET rotato POST_BUILD COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:rotato>/ffmpeg" COMMAND ${CMAKE_COMMAND} -E copy_if_different "${dll}" "$<TARGET_FILE_DIR:rotato>/ffmpeg")
        endforeach()
    endif()
    if(MSVC)
        target_compile_options(rotato PRIVATE /utf-8 /W3 /O2)
    endif()

elseif(APPLE)
    # ------------------------------------------------------------------ macOS
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG 3.4
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(glfw)

    set(MAC_RESOURCES
        resources/Inter-Regular.ttf
        resources/Inter-SemiBold.ttf
        resources/RotatoIcons.ttf
        resources/Inter-LICENSE.txt
        resources/Lucide-LICENSE.txt
        resources/rotato.icns)
    set_source_files_properties(${MAC_RESOURCES} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)

    # DeckLink: las cabeceras de macOS del Desktop Video SDK 16.6 (incluidas en el repositorio). La
    # librería la carga en tiempo de ejecución DeckLinkAPIDispatch.cpp (del driver Desktop Video).
    set(DECKLINK_MAC_SDK_DIR "${CMAKE_SOURCE_DIR}/third_party/decklink-sdk/Mac/include")
    add_executable(rotato MACOSX_BUNDLE
        ${COMMON_SOURCES}
        src/PlatformMac.mm
        src/CompositorMetal.mm
        src/FileDecoderMac.mm
        src/DeckLinkIO.cpp
        "${DECKLINK_MAC_SDK_DIR}/DeckLinkAPIDispatch.cpp"
        ${IMGUI_SOURCES}
        ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_metal.mm
        ${MAC_RESOURCES})
    set_target_properties(rotato PROPERTIES
        OUTPUT_NAME "Rotato"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/resources/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "Rotato"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_COPYRIGHT "@ Edu Pepillow 2027"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.pepillow.rotato")
    set_source_files_properties(src/PlatformMac.mm src/CompositorMetal.mm src/FileDecoderMac.mm
        ${imgui_SOURCE_DIR}/backends/imgui_impl_metal.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_include_directories(rotato PRIVATE "${DECKLINK_MAC_SDK_DIR}")
    target_compile_definitions(rotato PRIVATE ROTATO_WITH_DECKLINK)
    target_link_libraries(rotato PRIVATE glfw "-framework Cocoa" "-framework Metal" "-framework QuartzCore"
        "-framework IOKit" "-framework CoreVideo" "-framework CoreFoundation" "-framework AVFoundation"
        "-framework CoreMedia" "-framework ImageIO" "-framework CoreGraphics")
    target_compile_options(rotato PRIVATE -Wall -Wno-unused-parameter -O2)
endif()

target_include_directories(rotato PRIVATE src "${CMAKE_BINARY_DIR}/generated" ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)

# LUTs de fabricante (de su curva log a Rec 709), incluidas con la app: junto a Rotato.exe en Windows y en
# Contents/Resources del .app en Mac. Van en un zip en el repositorio y se descomprimen al configurar.
set(ROTATO_LUTS_DIR "${CMAKE_BINARY_DIR}/LUTs")
if(EXISTS "${CMAKE_SOURCE_DIR}/resources/LUTs.zip")
    if(NOT EXISTS "${ROTATO_LUTS_DIR}/709")
        file(ARCHIVE_EXTRACT INPUT "${CMAKE_SOURCE_DIR}/resources/LUTs.zip" DESTINATION "${ROTATO_LUTS_DIR}")
    endif()
    if(APPLE)
        add_custom_command(TARGET rotato POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${ROTATO_LUTS_DIR}" "$<TARGET_FILE_DIR:rotato>/../Resources/LUTs")
    else()
        add_custom_command(TARGET rotato POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${ROTATO_LUTS_DIR}" "$<TARGET_FILE_DIR:rotato>/LUTs")
    endif()
endif()
if(ROTATO_AJA)
    target_sources(rotato PRIVATE src/AjaIO.cpp)
    target_compile_definitions(rotato PRIVATE ROTATO_WITH_AJA)
    target_link_libraries(rotato PRIVATE ajantv2)
endif()

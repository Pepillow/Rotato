// Rotato en macOS: ventana (GLFW), interfaz con Metal, diálogos, rutas y vigilante.
// Requiere ARC (-fobjc-arc).
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#define GLFW_INCLUDE_NONE
#define GLFW_EXPOSE_NATIVE_COCOA
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>

#include <csignal>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <spawn.h>
#include <mach-o/dyld.h>
#include <thread>
#include <chrono>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_metal.h"

#include "Compositor.h"
#include "Platform.h"
#include "VideoIO.h"

extern char** environ;

namespace {

GLFWwindow* gWin = nullptr;
id<MTLDevice> gDev;
id<MTLCommandQueue> gQueue;
CAMetalLayer* gLayer;
id<CAMetalDrawable> gDrawable;
MTLRenderPassDescriptor* gPass;
bool gNoDialogs = false;
float gContentScale = 0;  // escala de la pantalla (2 en Retina): para detectar cambios
float gDpiChange = 0;

std::string ExePath() {
    char buf[4096];
    uint32_t n = sizeof(buf);
    if (_NSGetExecutablePath(buf, &n) != 0) return "";
    char real[PATH_MAX];
    return realpath(buf, real) ? std::string(real) : std::string(buf);
}

std::string ResourcePath(const char* name) {
    NSString* p = [[NSBundle mainBundle] pathForResource:@(name) ofType:nil];
    if (p) return p.UTF8String;
    // Fuera de un .app (pruebas): junto al ejecutable o en ../resources
    std::string exe = ExePath();
    std::string dir = exe.substr(0, exe.find_last_of('/') + 1);
    for (std::string c : {dir + name, dir + "../Resources/" + name, dir + "../resources/" + name})
        if (access(c.c_str(), R_OK) == 0) return c;
    return "";
}

// Vigilante: espera a que la copia principal termine y, si terminó sin parar las salidas
// (Forzar salida, fallo), deja la salida en negro y los canales libres (VideoIO).
int RunGuardian(pid_t pid) {
    while (kill(pid, 0) == 0 || errno == EPERM) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    AjaLog("vigilante: Rotato ha terminado, limpieza");
    CleanStaleAja();
    return 0;
}

void LaunchGuardian(pid_t pid) {
    const std::string exe = ExePath();
    if (exe.empty()) return;
    const std::string arg = std::to_string((long)pid);
    char* argv[] = {(char*)exe.c_str(), (char*)"--vigilante", (char*)arg.c_str(), nullptr};
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);  // grupo propio: no muere con la app
    posix_spawnattr_setpgroup(&attr, 0);
    pid_t child = 0;
    posix_spawn(&child, exe.c_str(), nullptr, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
}

float ScaleOf(GLFWwindow* w) {
    float x = 1, y = 1;
    glfwGetWindowContentScale(w, &x, &y);
    return x;
}

void SaveDrawable(const std::string& path, id<MTLCommandBuffer> cb, id<MTLTexture> tex) {
    const NSUInteger w = tex.width, h = tex.height, row = w * 4;
    id<MTLBuffer> buf = [gDev newBufferWithLength:row * h options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:buf destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * h];
    [b endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        if (FILE* f = fopen(path.c_str(), "wb")) {
            fprintf(f, "P6 %lu %lu 255\n", (unsigned long)w, (unsigned long)h);
            const uint8_t* p = (const uint8_t*)buf.contents;
            for (NSUInteger i = 0; i < w * h; ++i) {  // BGRA -> RGB
                const uint8_t rgb[3] = {p[i * 4 + 2], p[i * 4 + 1], p[i * 4 + 0]};
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
        }
    }];
}

}  // namespace

namespace plat {

// ~/Library/Application Support/Rotato (la carpeta estándar de ajustes de cada usuario en macOS)
std::string ConfigPath(const char* file) {
    NSArray* dirs = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES);
    std::string dir = dirs.count ? std::string([dirs[0] UTF8String]) + "/Rotato/" : std::string(getenv("HOME") ?: ".") + "/.rotato/";
    mkdir(dir.c_str(), 0755);
    return dir + file;
}

void MakeDir(const std::string& path) { mkdir(path.c_str(), 0755); }

std::string BundledPath(const char* name) { return ResourcePath(name); }

FILE* OpenFile(const std::string& utf8Path, const char* mode) { return fopen(utf8Path.c_str(), mode); }

void SetNoDialogs(bool on) { gNoDialogs = on; }

void ShowError(const std::string& msg) {
    if (gNoDialogs) { fprintf(stderr, "%s\n", msg.c_str()); return; }
    @autoreleasepool {
        NSAlert* a = [NSAlert new];
        a.messageText = @"Rotato";
        a.informativeText = @(msg.c_str());
        a.alertStyle = NSAlertStyleCritical;
        [a runModal];
    }
}

std::string ChooseFile(const char* title, const char*, const char* ext) {
    @autoreleasepool {
        NSOpenPanel* p = [NSOpenPanel openPanel];
        p.title = @(title);
        p.canChooseFiles = YES;
        p.canChooseDirectories = NO;
        p.allowsMultipleSelection = NO;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        p.allowedFileTypes = @[ @(ext) ];
#pragma clang diagnostic pop
        if ([p runModal] != NSModalResponseOK || !p.URL) return "";
        return p.URL.path.UTF8String;
    }
}

std::string ChooseSaveFile(const char* title, const char*, const char* ext, const std::string& defaultName) {
    @autoreleasepool {
        NSSavePanel* p = [NSSavePanel savePanel];
        p.title = @(title);
        std::string n = defaultName;
        for (char& ch : n)
            if (ch == '/' || ch == ':') ch = '_';
        p.nameFieldStringValue = @((n + "." + ext).c_str());
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        p.allowedFileTypes = @[ @(ext) ];
#pragma clang diagnostic pop
        if ([p runModal] != NSModalResponseOK || !p.URL) return "";
        return p.URL.path.UTF8String;
    }
}

void StartGuardian() { LaunchGuardian(getpid()); }

// Inter (libre, licencia OFL) e iconos propios (Lucide, ISC) incluidos en la app: Segoe UI y sus
// iconos son de Windows. Los iconos ocupan los mismos códigos que en Windows (E700-E900).
Fonts SystemFonts() {
    Fonts f;
    f.regular = ResourcePath("Inter-Regular.ttf");
    f.bold = ResourcePath("Inter-SemiBold.ttf");
    f.icons = ResourcePath("RotatoIcons.ttf");
    return f;
}

bool CreateMainWindow(int w, int h, bool maximized, Compositor& comp, std::string& err) {
    if (!glfwInit()) { err = "GLFW no se pudo iniciar"; return false; }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_MAXIMIZED, maximized ? GLFW_TRUE : GLFW_FALSE);
    gWin = glfwCreateWindow(w, h, "Rotato", nullptr, nullptr);
    if (!gWin) { err = "no se pudo crear la ventana"; return false; }
    glfwSetWindowSizeLimits(gWin, 1000, 640, GLFW_DONT_CARE, GLFW_DONT_CARE);
    gDev = (__bridge id<MTLDevice>)comp.NativeDevice();
    gQueue = (__bridge id<MTLCommandQueue>)comp.NativeQueue();
    ImGui_ImplGlfw_InitForOther(gWin, true);
    ImGui_ImplMetal_Init(gDev);
    NSWindow* nsw = glfwGetCocoaWindow(gWin);
    gLayer = [CAMetalLayer layer];
    gLayer.device = gDev;
    gLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    gLayer.framebufferOnly = NO;  // para las capturas de la autoprueba
    nsw.contentView.layer = gLayer;
    nsw.contentView.wantsLayer = YES;
    gPass = [MTLRenderPassDescriptor new];
    gContentScale = ScaleOf(gWin);
    return true;
}

// En macOS la interfaz trabaja en puntos: la escala de la pantalla la aplica el sistema (Retina).
float WindowDpi() { return 1.0f; }

bool PumpEvents() {
    glfwPollEvents();
    const float s = ScaleOf(gWin);
    if (s != gContentScale) {  // a otra pantalla (Retina o no): rehacer las fuentes a su resolución
        gContentScale = s;
        gDpiChange = 1.0f;
    }
    if (glfwWindowShouldClose(gWin)) return false;
    // Ventana minimizada u oculta: sin dibujar, pero sin bloquear el resto (la salida sigue)
    if (glfwGetWindowAttrib(gWin, GLFW_ICONIFIED)) std::this_thread::sleep_for(std::chrono::milliseconds(30));
    return true;
}

float TakeDpiChange() {
    float d = gDpiChange;
    gDpiChange = 0;
    return d;
}

float FontRasterScale() { return gContentScale > 0 ? gContentScale : 1.0f; }

void SetWindowSize(int w, int h) { glfwSetWindowSize(gWin, w, h); }

void InvalidateFontTexture() {  // fuentes nuevas: textura nueva (el backend de Metal no la rehace solo)
    ImGui_ImplMetal_DestroyFontsTexture();
    ImGui_ImplMetal_CreateFontsTexture(gDev);
}

void BeginFrame(std::mutex&) {
    // Sin el candado de la GPU: nextDrawable puede esperar al refresco de pantalla y la salida
    // no debe esperar a la interfaz.
    int fw = 0, fh = 0;
    glfwGetFramebufferSize(gWin, &fw, &fh);
    gLayer.drawableSize = CGSizeMake(std::max(fw, 1), std::max(fh, 1));
    gLayer.contentsScale = gContentScale;
    gDrawable = [gLayer nextDrawable];
    gPass.colorAttachments[0].texture = gDrawable.texture;
    gPass.colorAttachments[0].loadAction = MTLLoadActionClear;
    gPass.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.09, 1);
    gPass.colorAttachments[0].storeAction = MTLStoreActionStore;
    ImGui_ImplMetal_NewFrame(gPass);
    ImGui_ImplGlfw_NewFrame();
}

void EndFrame(std::mutex& gpu, const std::string& screenshot) {
    std::lock_guard<std::mutex> lk(gpu);
    @autoreleasepool {
        if (!gDrawable) return;
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:gPass];
        ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, e);
        [e endEncoding];
        if (!screenshot.empty()) SaveDrawable(screenshot, cb, gDrawable.texture);
        [cb presentDrawable:gDrawable];
        [cb commit];
        if (!screenshot.empty()) [cb waitUntilCompleted];
        gDrawable = nil;
    }
}

void DestroyMainWindow() {
    ImGui_ImplMetal_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    if (gWin) glfwDestroyWindow(gWin);
    gWin = nullptr;
    glfwTerminate();
}

}  // namespace plat

int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--vigilante") return RunGuardian((pid_t)strtol(argv[i + 1], nullptr, 10));
    signal(SIGPIPE, SIG_IGN);
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp activateIgnoringOtherApps:YES];
        return RotatoMain(argc, argv);
    }
}

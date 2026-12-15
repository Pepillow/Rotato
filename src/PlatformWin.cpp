// Rotato en Windows: ventana Win32, interfaz con Direct3D 11, diálogos, rutas y vigilante.
#include <windows.h>
#include <objbase.h>
#include <commdlg.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>

#include <cstdio>
#include <string>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "Compositor.h"
#include "Platform.h"
#include "VideoIO.h"
#include "version.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

HWND gHwnd = nullptr;
std::vector<std::string> gDropped;  // archivos soltados en la ventana (WM_DROPFILES)
float gDropX = 0, gDropY = 0;
std::string Utf8(const wchar_t* w);
HINSTANCE gInst = nullptr;
bool gNoDialogs = false;
Compositor* gComp = nullptr;
ID3D11Device* gDev = nullptr;
ID3D11DeviceContext* gCtx = nullptr;
IDXGISwapChain2* gSwap = nullptr;
ID3D11RenderTargetView* gRTV = nullptr;
HANDLE gWait = nullptr;
UINT gResizeW = 0, gResizeH = 0;
float gNewDpi = 0;
bool gQuit = false;

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

std::string Utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 1 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

bool Exists(const char* p) { return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }

std::string ExeDir() {
    char p[MAX_PATH];
    GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p);
    size_t k = s.find_last_of("\\/");
    return k == std::string::npos ? "" : s.substr(0, k + 1);
}

LONG WINAPI CrashHandler(EXCEPTION_POINTERS* e) {
    if (gNoDialogs) {
        fprintf(stderr, "excepción 0x%08lX\n", (unsigned long)e->ExceptionRecord->ExceptionCode);
        return EXCEPTION_EXECUTE_HANDLER;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "Rotato ha fallado (excepción 0x%08lX en %p).\nHaz una captura de este mensaje y envíala.",
             (unsigned long)e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    MessageBoxA(nullptr, msg, "Rotato", MB_ICONERROR);
    return EXCEPTION_EXECUTE_HANDLER;
}

void CreateRTV() {
    ID3D11Texture2D* bb = nullptr;
    gSwap->GetBuffer(0, IID_PPV_ARGS(&bb));
    gDev->CreateRenderTargetView(bb, nullptr, &gRTV);
    bb->Release();
}

bool CreateSwapChain() {
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    if (FAILED(gDev->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) return false;
    dxgiDev->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = factory->CreateSwapChainForHwnd(gDev, gHwnd, &sd, nullptr, nullptr, &sc1);
    factory->Release();
    adapter->Release();
    dxgiDev->Release();
    if (FAILED(hr)) return false;
    sc1->QueryInterface(IID_PPV_ARGS(&gSwap));
    sc1->Release();
    gSwap->SetMaximumFrameLatency(1);
    gWait = gSwap->GetFrameLatencyWaitableObject();
    CreateRTV();
    return true;
}

const UINT kAboutCmd = 0x0010;  // menú del icono de la ventana: "Acerca de Rotato..."

// Acerca de: icono, nombre, versión y autor
void ShowAbout(HWND owner) {
    const std::wstring text = Wide(std::string("Rotato\nVersión ") + ROTATO_VERSION +
                                   "\n\nMultiview por software para Blackmagic y AJA.\n\n" + ROTATO_COPYRIGHT);
    MSGBOXPARAMSW p = {};
    p.cbSize = sizeof(p);
    p.hwndOwner = owner;
    p.hInstance = gInst;
    p.lpszText = text.c_str();
    p.lpszCaption = L"Acerca de Rotato";
    p.dwStyle = MB_OK | MB_USERICON;
    p.lpszIcon = MAKEINTRESOURCEW(1);
    MessageBoxIndirectW(&p);
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_DPICHANGED: {  // la ventana pasa a una pantalla con otra escala, o cambia la escala de Windows
            gNewDpi = HIWORD(wParam) / 96.0f;
            const RECT* r = (const RECT*)lParam;  // tamaño que propone Windows para la nueva escala
            SetWindowPos(hWnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) { gResizeW = LOWORD(lParam); gResizeH = HIWORD(lParam); }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.x = 1000;
            mmi->ptMinTrackSize.y = 640;
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == kAboutCmd) { ShowAbout(hWnd); return 0; }
            if ((wParam & 0xfff0) == SC_KEYMENU && lParam != ' ') return 0;  // Alt solo no abre el menú; Alt+Espacio sí
            break;
        case WM_DROPFILES: {  // archivos arrastrados desde el Explorador
            HDROP d = (HDROP)wParam;
            POINT pt = {};
            DragQueryPoint(d, &pt);
            const UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                wchar_t f[2048];
                if (DragQueryFileW(d, i, f, 2048)) gDropped.push_back(Utf8(f));
            }
            gDropX = (float)pt.x;
            gDropY = (float)pt.y;
            DragFinish(d);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void SaveBackbuffer(const std::string& path) {
    ID3D11Texture2D* bb = nullptr;
    gSwap->GetBuffer(0, IID_PPV_ARGS(&bb));
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (SUCCEEDED(gDev->CreateTexture2D(&d, nullptr, &st))) {
        gCtx->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(gCtx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            if (FILE* f = fopen(path.c_str(), "wb")) {
                fprintf(f, "P6 %u %u 255\n", d.Width, d.Height);
                for (UINT y = 0; y < d.Height; ++y) {
                    const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                    for (UINT x = 0; x < d.Width; ++x) fwrite(row + x * 4, 1, 3, f);
                }
                fclose(f);
            }
            gCtx->Unmap(st, 0);
        }
        st->Release();
    }
    bb->Release();
}

// Vigilante: espera a que la copia principal termine. Si terminó sin parar las salidas (Finalizar
// tarea, fallo), deja la salida en negro y los canales libres (VideoIO: CleanStaleAja).
int RunGuardian(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return 0;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    AjaLog("vigilante: Rotato ha terminado, limpieza");
    CleanStaleAja();  // si cerró bien no queda nada suyo y no hace nada
    return 0;
}

// El vigilante no puede ser hijo directo de Rotato: "Finalizar tarea" del Administrador de tareas
// cierra la aplicación con sus hijos, y el vigilante moriría con ella. Se lanza a través de un
// intermediario que termina enseguida: así queda suelto y sobrevive.
void LaunchGuardian(DWORD pid, bool direct) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    std::wstring cmd = L"\"" + std::wstring(exe) + (direct ? L"\" --vigilante " : L"\" --lanzar-vigilante ") + std::to_wstring(pid);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

}  // namespace

namespace plat {

// Configuración en la carpeta estándar de Windows para los ajustes de cada usuario
// (%APPDATA%\Rotato, oculta como la Library de macOS), no junto al programa.
// Si había un rotato.ini junto al exe de versiones anteriores, se traslada allí.
std::string ConfigPath(const char* file) {
    std::string dir;
    if (const char* ad = getenv("APPDATA")) dir = std::string(ad) + "\\Rotato\\";
    if (dir.empty() || (!CreateDirectoryA(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS))
        return ExeDir() + file;  // sin AppData utilizable: como antes
    std::string path = dir + file, old = ExeDir() + file;
    // Solo archivos (los ajustes de versiones que los guardaban junto al programa). Las carpetas no: junto al
    // programa está la carpeta LUTs que trae Rotato, y moverla dejaría la instalación sin sus LUTs.
    const DWORD oa = GetFileAttributesA(old.c_str());
    if (!Exists(path.c_str()) && oa != INVALID_FILE_ATTRIBUTES && !(oa & FILE_ATTRIBUTE_DIRECTORY))
        if (!MoveFileExA(old.c_str(), path.c_str(), MOVEFILE_COPY_ALLOWED)) CopyFileA(old.c_str(), path.c_str(), TRUE);
    return path;
}

void MakeDir(const std::string& path) { CreateDirectoryW(Wide(path).c_str(), nullptr); }

std::string BundledPath(const char* name) {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::string s = Utf8(p);
    const size_t k = s.find_last_of("\\/");
    return (k == std::string::npos ? std::string() : s.substr(0, k + 1)) + name;
}

FILE* OpenFile(const std::string& utf8Path, const char* mode) {
    return _wfopen(Wide(utf8Path).c_str(), Wide(mode).c_str());
}

void SetNoDialogs(bool on) { gNoDialogs = on; }

void ShowError(const std::string& msg) {
    if (gNoDialogs) { fprintf(stderr, "%s\n", msg.c_str()); return; }
    MessageBoxW(gHwnd, Wide(msg).c_str(), L"Rotato", MB_ICONERROR);
}

void OpenFolder(const std::string& path) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n : 1, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    CreateDirectoryW(w.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string ChooseFile(const char* title, const char* filterName, const char* ext) {
    std::string pats;  // "mov;mp4" -> "*.mov;*.mp4"
    for (size_t a = 0; a <= strlen(ext);) {
        size_t b = std::string(ext).find(';', a);
        if (b == std::string::npos) b = strlen(ext);
        if (b > a) pats += (pats.empty() ? "*." : ";*.") + std::string(ext + a, ext + b);
        a = b + 1;
    }
    std::wstring filter = Wide(std::string(filterName) + " (" + pats + ")");
    filter.push_back(L'\0');
    filter += Wide(pats);
    filter.push_back(L'\0');
    filter += L"Todos los archivos";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    const std::wstring t = Wide(title);
    wchar_t file[1024] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = gHwnd;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = file;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = t.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return "";
    return Utf8(file);
}

bool TakeDroppedFiles(std::vector<std::string>& files, float& x, float& y) {
    if (gDropped.empty()) return false;
    files.swap(gDropped);
    gDropped.clear();
    x = gDropX;
    y = gDropY;
    return true;
}

std::string ChooseSaveFile(const char* title, const char* filterName, const char* ext, const std::string& defaultName) {
    std::wstring filter = Wide(std::string(filterName) + " (*." + ext + ")");
    filter.push_back(L'\0');
    filter += Wide(std::string("*.") + ext);
    filter.push_back(L'\0');
    filter.push_back(L'\0');
    const std::wstring t = Wide(title), def = Wide(ext);
    wchar_t file[1024] = L"";
    std::wstring dn = Wide(defaultName);
    for (wchar_t& ch : dn)
        if (wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    wcsncpy_s(file, dn.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = gHwnd;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = file;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = t.c_str();
    ofn.lpstrDefExt = def.c_str();
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return "";
    return Utf8(file);
}

void StartGuardian() { LaunchGuardian(GetCurrentProcessId(), false); }

Fonts SystemFonts() {
    Fonts f;
    if (!Exists("C:\\Windows\\Fonts\\segoeui.ttf")) return f;
    f.regular = "C:\\Windows\\Fonts\\segoeui.ttf";
    if (Exists("C:\\Windows\\Fonts\\seguisb.ttf")) f.bold = "C:\\Windows\\Fonts\\seguisb.ttf";
    else if (Exists("C:\\Windows\\Fonts\\segoeuib.ttf")) f.bold = "C:\\Windows\\Fonts\\segoeuib.ttf";
    // Segoe Fluent Icons en Windows 11, MDL2 en Windows 10
    if (Exists("C:\\Windows\\Fonts\\SegoeIcons.ttf")) f.icons = "C:\\Windows\\Fonts\\SegoeIcons.ttf";
    else if (Exists("C:\\Windows\\Fonts\\segmdl2.ttf")) f.icons = "C:\\Windows\\Fonts\\segmdl2.ttf";
    return f;
}

bool CreateMainWindow(int w, int h, bool maximized, Compositor& comp, std::string& err) {
    gComp = &comp;
    gDev = (ID3D11Device*)comp.NativeDevice();
    gCtx = (ID3D11DeviceContext*)comp.NativeQueue();
    HICON icon = LoadIconW(gInst, MAKEINTRESOURCEW(1));
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0, 0, gInst, icon, LoadCursor(nullptr, IDC_ARROW),
                      nullptr, nullptr, L"Rotato", icon};
    RegisterClassExW(&wc);
    gHwnd = CreateWindowW(wc.lpszClassName, L"Rotato", WS_OVERLAPPEDWINDOW, 0, 0, w, h, nullptr, nullptr, gInst, nullptr);
    if (!gHwnd || !CreateSwapChain()) {
        err = "no se pudo crear la ventana Direct3D";
        return false;
    }
    if (HMENU sys = GetSystemMenu(gHwnd, FALSE)) {  // menú del icono de la ventana (y Alt+Espacio)
        AppendMenuW(sys, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(sys, MF_STRING, kAboutCmd, L"Acerca de Rotato...");
    }
    DragAcceptFiles(gHwnd, TRUE);
    ShowWindow(gHwnd, maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    UpdateWindow(gHwnd);
    ImGui_ImplWin32_Init(gHwnd);
    ImGui_ImplDX11_Init(gDev, gCtx);
    return true;
}

float WindowDpi() { return ImGui_ImplWin32_GetDpiScaleForHwnd(gHwnd); }

float FontRasterScale() { return 1.0f; }  // en Windows la escala ya va en el tamaño (WindowDpi)

bool PumpEvents() {
    WaitForSingleObjectEx(gWait, 50, TRUE);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (msg.message == WM_QUIT) gQuit = true;
    }
    return !gQuit;
}

float TakeDpiChange() {
    float d = gNewDpi;
    gNewDpi = 0;
    return d;
}

void SetWindowSize(int w, int h) { SetWindowPos(gHwnd, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER); }

void InvalidateFontTexture() { ImGui_ImplDX11_InvalidateDeviceObjects(); }

void BeginFrame(std::mutex& gpu) {
    if (gResizeW) {
        std::lock_guard<std::mutex> lk(gpu);
        if (gRTV) { gRTV->Release(); gRTV = nullptr; }
        gSwap->ResizeBuffers(0, gResizeW, gResizeH, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        gResizeW = gResizeH = 0;
        CreateRTV();
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
}

void EndFrame(std::mutex& gpu, const std::string& screenshot) {
    std::lock_guard<std::mutex> lk(gpu);
    const float clear[4] = {0.08f, 0.08f, 0.09f, 1};
    gCtx->OMSetRenderTargets(1, &gRTV, nullptr);
    gCtx->ClearRenderTargetView(gRTV, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    gCtx->OMSetRenderTargets(0, nullptr, nullptr);
    if (!screenshot.empty()) SaveBackbuffer(screenshot);
    gSwap->Present(1, 0);
}

// ---- ventanas virtuales
namespace {
struct ExtWin {
    HWND hwnd = nullptr;
    IDXGISwapChain1* swap = nullptr;
    int w = 0, h = 0;
    bool full = false;
    RECT restore = {};
    LONG style = 0;
};
ExtWin gExt[kExtWindows];

ExtWin* ExtOf(HWND h) {
    for (ExtWin& e : gExt)
        if (e.hwnd == h) return &e;
    return nullptr;
}

void ExtFullscreen(ExtWin& e, bool on) {
    if (!e.hwnd || on == e.full) return;
    if (on) {
        GetWindowRect(e.hwnd, &e.restore);
        e.style = GetWindowLongW(e.hwnd, GWL_STYLE);
        MONITORINFO mi = {sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(e.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(e.hwnd, GWL_STYLE, (e.style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(e.hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongW(e.hwnd, GWL_STYLE, e.style);
        SetWindowPos(e.hwnd, nullptr, e.restore.left, e.restore.top, e.restore.right - e.restore.left,
                     e.restore.bottom - e.restore.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    e.full = on;
}

LRESULT WINAPI ExtProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    ExtWin* e = ExtOf(h);
    switch (msg) {
    case WM_LBUTTONDBLCLK: if (e) ExtFullscreen(*e, !e->full); return 0;
    case WM_KEYDOWN:
        if (e && wp == 'F') ExtFullscreen(*e, !e->full);
        if (e && wp == VK_ESCAPE) ExtFullscreen(*e, false);
        return 0;
    case WM_CLOSE: if (e) ExtFullscreen(*e, false); ShowWindow(h, SW_HIDE); return 0;  // se oculta; Rotato la da por cerrada
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

std::wstring Wide(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}
}  // namespace

bool ExtWindowOpen(int i, const char* title) {
    if (i < 0 || i >= kExtWindows) return false;
    ExtWin& e = gExt[i];
    if (!e.hwnd) {
        static bool registered = false;
        if (!registered) {
            HICON icon = LoadIconW(gInst, MAKEINTRESOURCEW(1));
            WNDCLASSEXW wc = {sizeof(wc), CS_DBLCLKS, ExtProc, 0, 0, gInst, icon, LoadCursor(nullptr, IDC_ARROW),
                              (HBRUSH)GetStockObject(BLACK_BRUSH), nullptr, L"RotatoVentana", icon};
            RegisterClassExW(&wc);
            registered = true;
        }
        e.hwnd = CreateWindowW(L"RotatoVentana", Wide(title).c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720,
                               nullptr, nullptr, gInst, nullptr);
        if (!e.hwnd) return false;
        IDXGIDevice* dxgiDev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory2* factory = nullptr;
        if (FAILED(gDev->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) return false;
        dxgiDev->GetAdapter(&adapter);
        adapter->GetParent(IID_PPV_ARGS(&factory));
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        HRESULT hr = factory->CreateSwapChainForHwnd(gDev, e.hwnd, &sd, nullptr, nullptr, &e.swap);
        factory->Release();
        adapter->Release();
        dxgiDev->Release();
        if (FAILED(hr)) { DestroyWindow(e.hwnd); e.hwnd = nullptr; return false; }
    }
    SetWindowTextW(e.hwnd, Wide(title).c_str());
    ShowWindow(e.hwnd, SW_SHOWNORMAL);
    return true;
}

void ExtWindowClose(int i) {
    if (i < 0 || i >= kExtWindows || !gExt[i].hwnd) return;
    ExtFullscreen(gExt[i], false);
    ShowWindow(gExt[i].hwnd, SW_HIDE);
}

bool ExtWindowIsOpen(int i) { return i >= 0 && i < kExtWindows && gExt[i].hwnd && IsWindowVisible(gExt[i].hwnd); }

void ExtWindowSize(int i, int& w, int& h) {
    w = h = 0;
    if (!ExtWindowIsOpen(i) || IsIconic(gExt[i].hwnd)) return;
    RECT r;
    GetClientRect(gExt[i].hwnd, &r);
    w = r.right - r.left;
    h = r.bottom - r.top;
}

bool ExtWindowFullscreen(int i) { return i >= 0 && i < kExtWindows && gExt[i].full; }
void ExtWindowSetFullscreen(int i, bool on) {
    if (i >= 0 && i < kExtWindows) ExtFullscreen(gExt[i], on);
}

void ExtWindowPresent(int i, void* viewTexture, int w, int h) {
    if (i < 0 || i >= kExtWindows) return;
    ExtWin& e = gExt[i];
    if (!e.swap || !viewTexture || w <= 0 || h <= 0) return;
    if (w != e.w || h != e.h) {
        gCtx->OMSetRenderTargets(0, nullptr, nullptr);
        e.swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
        e.w = w;
        e.h = h;
    }
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(e.swap->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
    gCtx->CopyResource(bb, (ID3D11Texture2D*)viewTexture);
    bb->Release();
    e.swap->Present(0, 0);  // sin esperar al refresco: la interfaz ya marca el ritmo
}

void DestroyMainWindow() {
    for (ExtWin& e : gExt) {
        if (e.swap) { e.swap->Release(); e.swap = nullptr; }
        if (e.hwnd) { DestroyWindow(e.hwnd); e.hwnd = nullptr; }
    }
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    if (gRTV) { gRTV->Release(); gRTV = nullptr; }
    if (gSwap) { gSwap->Release(); gSwap = nullptr; }
    if (gHwnd) DestroyWindow(gHwnd);
    UnregisterClassW(L"Rotato", gInst);
    gHwnd = nullptr;
}

}  // namespace plat

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    gInst = hInst;
    for (int i = 1; i + 1 < __argc; ++i) {
        if (std::string(__argv[i]) == "--vigilante") return RunGuardian((DWORD)strtoul(__argv[i + 1], nullptr, 10));
        if (std::string(__argv[i]) == "--lanzar-vigilante") {
            LaunchGuardian((DWORD)strtoul(__argv[i + 1], nullptr, 10), true);
            return 0;
        }
    }
    SetUnhandledExceptionFilter(CrashHandler);
    ImGui_ImplWin32_EnableDpiAwareness();
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    const int r = RotatoMain(__argc, __argv);
    CoUninitialize();
    return r;
}

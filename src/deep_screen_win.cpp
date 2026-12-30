// Windows: OpenGL ritar i en textur som delas med Direct3D 11, och en DXGI-svit med 10 bitar per färg visar den.
// Kräver WGL_NV_DX_interop2, som Nvidia, AMD och Intel har. Annars används det vanliga fönstret med 8 bitar.
// - Med HDR av kan Windows bara visa 10 bitar när bilden täcker hela skärmen. I ett fönster blandar Windows ihop
//   programmen i 8 bitar. display_bits() svarar vad som gäller just nu.
// - Med HDR på sätts bilden ihop i flyttal. Då visas ytan i flyttal, så att även 12 bitar når skärmen.
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "deep_screen.h"
#include "gl_api.h"
#include <SDL_syswm.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <chrono>
#include <vector>

namespace {
constexpr GLenum WRITE_DISCARD = 2; // WGL_ACCESS_WRITE_DISCARD_NV
template <class T> void drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

const char* const SHADER = R"(
Texture2D<float4> pic : register(t0);
cbuffer Settings : register(b0) { float4 how; };  // x = SDR-vit i scRGB, 0 = skriv värdena som de är. y = höjd
// Hörnen går medurs. Direct3D ritar inte trianglar som går moturs, och då blir fönstret svart.
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); }
float4 ps(float4 at : SV_Position) : SV_Target {
    float3 c = pic.Load(int3(at.x, how.y - 1 - floor(at.y), 0)).rgb;  // OpenGL har första raden längst ner
    if (how.x > 0) c = (c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4)) * how.x;
    return float4(c, 1);
})";

// Hur ljust vitt i vanliga program är när HDR är på. 1,0 = 80 nits.
float sdr_white(const wchar_t* device) {
    UINT32 paths = 0, modes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes)) return 1;
    std::vector<DISPLAYCONFIG_PATH_INFO> p(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> m(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, p.data(), &modes, m.data(), nullptr)) return 1;
    for (UINT32 i = 0; i < paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), p[i].sourceInfo.adapterId, p[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&name.header) || wcscmp(name.viewGdiDeviceName, device)) continue;
        struct { DISPLAYCONFIG_DEVICE_INFO_HEADER header; ULONG level; } white = {};
        white.header = {static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(11), sizeof(white), p[i].targetInfo.adapterId, p[i].targetInfo.id}; // GET_SDR_WHITE_LEVEL
        if (!DisplayConfigGetDeviceInfo(&white.header) && white.level) return static_cast<float>(white.level) / 1000.0f;
    }
    return 1;
}
}

struct DeepScreen::Impl {
    SDL_Window* sdl = nullptr;
    HWND parent = nullptr, child = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain3* chain = nullptr;
    ID3D11RenderTargetView* target = nullptr;
    ID3D11Texture2D* shared = nullptr;
    ID3D11ShaderResourceView* shared_view = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* settings = nullptr;
    HANDLE gl_device = nullptr, gl_object = nullptr;
    GLuint tex = 0, fbo = 0;
    int w = 0, h = 0, bits = 0, chain_w = 0, chain_h = 0;
    bool hdr = false, drawing = false, composed = true;
    int monitor_bits = 0;
    float white = 1;
    std::chrono::steady_clock::time_point checked{};
    IDXGIFactory2* displays = nullptr;   // känner av om skärmarna ändras
    HMONITOR monitor = nullptr;

    HANDLE (WINAPI* open_device)(void*) = nullptr;
    BOOL (WINAPI* close_device)(HANDLE) = nullptr;
    HANDLE (WINAPI* register_object)(HANDLE, void*, GLuint, GLenum, GLenum) = nullptr;
    BOOL (WINAPI* unregister_object)(HANDLE, HANDLE) = nullptr;
    BOOL (WINAPI* lock)(HANDLE, GLint, HANDLE*) = nullptr;
    BOOL (WINAPI* unlock)(HANDLE, GLint, HANDLE*) = nullptr;

    void drop_shared() {
        if (gl_object) { unregister_object(gl_device, gl_object); gl_object = nullptr; }
        if (fbo) { glDeleteFramebuffers(1, &fbo); fbo = 0; }
        if (tex) { glDeleteTextures(1, &tex); tex = 0; }
        drop(shared_view); drop(shared);
        w = h = bits = 0;
    }
    void drop_device() {
        drop_shared();
        if (gl_device) { close_device(gl_device); gl_device = nullptr; }
        drop(target); drop(settings); drop(ps); drop(vs); drop(chain); drop(context); drop(device);
    }
    void close() {
        drop_device();
        drop(displays);
        if (child) { DestroyWindow(child); child = nullptr; }
    }

    // OpenGL och Direct3D måste använda samma grafikkort, så prova dem i tur och ordning.
    bool find_device(IDXGIFactory2* factory) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
            const HRESULT r = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
            adapter->Release();
            if (FAILED(r)) continue;
            gl_device = open_device(device);
            if (gl_device && make_shared(16, 16, 16)) return true;
            drop_device();
        }
        return false;
    }
    bool make_shared(int width, int height, int depth) {
        drop_shared();
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = UINT(width); d.Height = UINT(height); d.MipLevels = d.ArraySize = 1; d.SampleDesc.Count = 1;
        d.Format = depth > 8 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &shared)) || FAILED(device->CreateShaderResourceView(shared, nullptr, &shared_view))) return false;
        glGenTextures(1, &tex);
        gl_object = register_object(gl_device, shared, tex, GL_TEXTURE_2D, WRITE_DISCARD);
        if (!gl_object || !lock(gl_device, 1, &gl_object)) return false;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        const bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        unlock(gl_device, 1, &gl_object);
        w = width; h = height; bits = depth > 8 ? 16 : 8;
        return ok;
    }
    bool make_shaders() {
        HMODULE lib = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // följer med Windows
        const auto compile = lib ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(lib, "D3DCompile"))) : nullptr;
        if (!compile) return false;
        ID3DBlob *v = nullptr, *p = nullptr;
        const bool ok = SUCCEEDED(compile(SHADER, strlen(SHADER), nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &v, nullptr))
            && SUCCEEDED(compile(SHADER, strlen(SHADER), nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &p, nullptr))
            && SUCCEEDED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs))
            && SUCCEEDED(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
        drop(v); drop(p);
        const D3D11_BUFFER_DESC b = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        return ok && SUCCEEDED(device->CreateBuffer(&b, nullptr, &settings));
    }
    bool make_target() {
        ID3D11Texture2D* back = nullptr;
        if (FAILED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return false;
        const HRESULT r = device->CreateRenderTargetView(back, nullptr, &target);
        back->Release();
        return SUCCEEDED(r);
    }
    bool resize_chain(int width, int height) {
        drop(target);
        context->ClearState();
        if (FAILED(chain->ResizeBuffers(0, UINT(width), UINT(height), hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM, 0))) return false;
        chain->SetColorSpace1(hdr ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        chain_w = width; chain_h = height;
        return make_target();
    }
    void read_display() {
        IDXGIAdapter1* adapter = nullptr;
        bool found = false;
        for (UINT a = 0; !found && displays->EnumAdapters1(a, &adapter) == S_OK; ++a) {
            IDXGIOutput* output = nullptr;
            for (UINT o = 0; !found && adapter->EnumOutputs(o, &output) == S_OK; ++o) {
                IDXGIOutput6* six = nullptr;
                DXGI_OUTPUT_DESC1 d = {};
                if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&six))) && SUCCEEDED(six->GetDesc1(&d)) && d.Monitor == monitor) {
                    found = true;
                    monitor_bits = int(d.BitsPerColor);
                    hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    white = hdr ? sdr_white(d.DeviceName) : 1;
                }
                drop(six); drop(output);
            }
            drop(adapter);
        }
    }
    // Skärmen kan bytas och HDR slås av och på medan programmet är igång. Svarar true om ytan måste göras om.
    bool look_at_display() {
        const auto now = std::chrono::steady_clock::now();
        if (now - checked < std::chrono::seconds(1)) return false;
        checked = now;
        const bool before = hdr;
        const HMONITOR on = MonitorFromWindow(parent, MONITOR_DEFAULTTONEAREST);
        if (!displays || !displays->IsCurrent() || on != monitor) {
            monitor = on;
            drop(displays);
            if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&displays)))) return false;
            read_display();
        }
        IDXGISwapChainMedia* media = nullptr;
        if (chain && SUCCEEDED(chain->QueryInterface(__uuidof(IDXGISwapChainMedia), reinterpret_cast<void**>(&media)))) {
            DXGI_FRAME_STATISTICS_MEDIA st = {};
            if (SUCCEEDED(media->GetFrameStatisticsMedia(&st))) composed = st.CompositionMode == DXGI_FRAME_PRESENTATION_MODE_COMPOSED;
            media->Release();
        }
        return hdr != before;
    }
    bool open() {
#define GET(f, name) f = reinterpret_cast<decltype(f)>(SDL_GL_GetProcAddress(name))
        GET(open_device, "wglDXOpenDeviceNV"); GET(close_device, "wglDXCloseDeviceNV");
        GET(register_object, "wglDXRegisterObjectNV"); GET(unregister_object, "wglDXUnregisterObjectNV");
        GET(lock, "wglDXLockObjectsNV"); GET(unlock, "wglDXUnlockObjectsNV");
#undef GET
        if (!open_device || !close_device || !register_object || !unregister_object || !lock || !unlock) return false;
        IDXGIFactory2* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory)))) return false;
        bool ok = find_device(factory) && make_shaders();
        if (ok) {
            look_at_display();
            RECT r; GetClientRect(parent, &r);
            WNDCLASSW c = {};
            c.lpfnWndProc = DefWindowProcW; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"WLCPicture";
            RegisterClassW(&c);
            // Avstängt för inmatning: mus och släppta filer går till SDL:s fönster under.
            child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, c.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, r.right, r.bottom, parent, nullptr, c.hInstance, nullptr);
            DXGI_SWAP_CHAIN_DESC1 d = {};
            d.Width = UINT(std::max<LONG>(1, r.right)); d.Height = UINT(std::max<LONG>(1, r.bottom));
            d.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
            d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3;
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            IDXGISwapChain1* one = nullptr;
            ok = child && SUCCEEDED(factory->CreateSwapChainForHwnd(device, child, &d, nullptr, nullptr, &one))
                && SUCCEEDED(one->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&chain)));
            drop(one);
            if (ok) {
                factory->MakeWindowAssociation(child, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
                ok = resize_chain(int(d.Width), int(d.Height));
            }
        }
        factory->Release();
        return ok;
    }
};

DeepScreen::DeepScreen() : impl(new Impl) {}
DeepScreen::~DeepScreen() { impl->close(); }

void DeepScreen::open(SDL_Window* sdl) {
    impl->sdl = sdl;
    if (!load_gl()) return; // varje källfil har egna funktionspekare
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(sdl, &info) || info.subsystem != SDL_SYSWM_WINDOWS) return;
    impl->parent = info.info.win.window;
    if (!impl->open()) impl->close();
}

void DeepScreen::begin(int w, int h, int depth) {
    Impl& s = *impl;
    s.drawing = false;
    if (!s.chain || w <= 0 || h <= 0) { glBindFramebuffer(GL_FRAMEBUFFER, 0); return; }
    const bool changed = s.look_at_display();
    bool ok = true;
    if (changed || w != s.chain_w || h != s.chain_h) {
        SetWindowPos(s.child, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE);
        ok = s.resize_chain(w, h);
    }
    if (ok && (w != s.w || h != s.h || (depth > 8 ? 16 : 8) != s.bits)) ok = s.make_shared(w, h, depth);
    if (!ok || !s.lock(s.gl_device, 1, &s.gl_object)) { s.close(); glBindFramebuffer(GL_FRAMEBUFFER, 0); return; }
    s.drawing = true;
    glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
}

void DeepScreen::present() {
    Impl& s = *impl;
    if (!s.chain) { SDL_GL_SwapWindow(s.sdl); return; }
    if (!s.drawing) return;
    s.drawing = false;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s.unlock(s.gl_device, 1, &s.gl_object);
    const float how[4] = {s.hdr ? s.white : 0.0f, float(s.h), 0, 0};
    s.context->UpdateSubresource(s.settings, 0, nullptr, how, 0, 0);
    const D3D11_VIEWPORT view = {0, 0, float(s.w), float(s.h), 0, 1};
    s.context->RSSetViewports(1, &view);
    s.context->OMSetRenderTargets(1, &s.target, nullptr);
    s.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.context->VSSetShader(s.vs, nullptr, 0);
    s.context->PSSetShader(s.ps, nullptr, 0);
    s.context->PSSetConstantBuffers(0, 1, &s.settings);
    s.context->PSSetShaderResources(0, 1, &s.shared_view);
    s.context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    s.context->PSSetShaderResources(0, 1, &none);
    if (FAILED(s.chain->Present(1, 0))) s.close(); // grafikkortet försvann: fortsätt i det vanliga fönstret
}

int DeepScreen::surface_bits() const { return !impl->chain ? 8 : impl->hdr ? 16 : 10; }
int DeepScreen::display_bits() const {
    if (!impl->chain) return impl->monitor_bits;
    return impl->composed && !impl->hdr ? std::min(8, impl->monitor_bits) : impl->monitor_bits;
}

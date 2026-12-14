#pragma once
// Zero-copy in-process C ABI bridge between Entropy-DDraw and external GPU renderers (e.g. Quantum.dll).
// Exported from ddraw.dll as: extern "C" const EntropyGpuBridge * __cdecl EntropyGpu_GetBridge(void);

#include <windows.h>

struct IDirect3DDevice9;
struct IDirect3DSurface9;
struct IDirect3DTexture9;

#define ENTROPY_GPU_BRIDGE_VERSION 1u

enum EntropyGpuBackend {
    ENTROPY_GPU_BACKEND_UNKNOWN = 0,
    ENTROPY_GPU_BACKEND_OPENGL  = 1,
    ENTROPY_GPU_BACKEND_GDI     = 2,
    ENTROPY_GPU_BACKEND_D3D9    = 3
};

struct EntropyGpuCallbacks {
    unsigned int structSize;   // sizeof(EntropyGpuCallbacks)
    void *userData;

    // Invoked on Entropy-DDraw's render thread once the D3D9 device is ready (or recreated).
    void (__cdecl *onDeviceReady)(void *userData, IDirect3DDevice9 *dev, int gameW, int gameH);

    // Invoked right before IDirect3DDevice9::Reset (caller must release D3DPOOL_DEFAULT resources).
    void (__cdecl *onDeviceLost)(void *userData);

    // Invoked after IDirect3DDevice9::Reset succeeds and the game render target is recreated.
    void (__cdecl *onDeviceReset)(void *userData, IDirect3DDevice9 *dev, int gameW, int gameH);

    // Invoked right before the D3D9 device is released.
    void (__cdecl *onDeviceDestroy)(void *userData);

    // Invoked inside Pass 1 (BeginScene..EndScene) with RenderTarget 0 = gameRT (1:1 gameW x gameH,
    // no letterboxing/scaling) and DepthStencil = gameDepth (may be NULL if hardware lacks D24S8/D16).
    // Pass 1 has already drawn picTex (CPU primary, active region [0..gameW, 0..gameH] in picTexW x picTexH)
    // onto gameRT. The callback may draw GPU world/overlay passes directly onto gameRT.
    // ddraw resets all D3D9 states before Pass 2.
    void (__cdecl *onRenderPass1)(
        void *userData,
        IDirect3DDevice9 *dev,
        IDirect3DSurface9 *gameRT,
        IDirect3DSurface9 *gameDepth,
        IDirect3DTexture9 *picTex,
        int gameW, int gameH,
        int picTexW, int picTexH);
};

struct EntropyGpuStats {
    unsigned int structSize;   // sizeof(EntropyGpuStats)
    int backendKind;           // EntropyGpuBackend
    int gameW;
    int gameH;
    int clientW;
    int clientH;
    long presentCount;
    double presentFps;         // rolling ~1s present rate
    double uploadMs;           // last present CPU->GPU upload ms
    double drawMs;             // last present GPU draw ms (Pass 1 + callbacks + Pass 2)
    double swapMs;             // last present Present()/SwapBuffers ms
    double totalMs;            // last present total render-thread tick ms
    long deviceLostCount;
    long deviceResetCount;
};

struct EntropyGpuBridge {
    unsigned int version;      // ENTROPY_GPU_BRIDGE_VERSION
    unsigned int structSize;   // sizeof(EntropyGpuBridge)

    // Register or unregister (cb == NULL) GPU callbacks. Thread-safe.
    // Returns 1 on success, 0 on invalid argument.
    int (__cdecl *registerCallbacks)(const EntropyGpuCallbacks *cb);

    // Request D3D9 when ddraw.ini has renderer=auto (call before DirectDrawCreate / render start).
    // Returns 1 if D3D9 is active or will be requested on auto, 0 if explicitly overridden by config.
    int (__cdecl *requestD3d9)(int enable);

    // Wake the render thread to present immediately (e.g. GPU overlay refresh).
    void (__cdecl *kickRender)(void);

    // Thread-safe snapshot of renderer backend & timing statistics.
    void (__cdecl *getStats)(EntropyGpuStats *outStats);

    // Returns 1 if the D3D9 backend currently has a live device.
    int (__cdecl *isD3d9Active)(void);
};

#ifdef __cplusplus
extern "C" {
#endif
const EntropyGpuBridge * __cdecl EntropyGpu_GetBridge(void);
#ifdef __cplusplus
}
#endif

// Internal hooks called by Entropy-DDraw (render.cpp / render_d3d9.cpp)
bool gpu_bridge_wants_d3d9();
void gpu_bridge_set_d3d9_active(bool active);
void gpu_bridge_on_device_ready(IDirect3DDevice9 *dev, int gameW, int gameH);
void gpu_bridge_on_device_lost();
void gpu_bridge_on_device_reset(IDirect3DDevice9 *dev, int gameW, int gameH);
void gpu_bridge_on_device_destroy();
void gpu_bridge_on_render_pass1(
    IDirect3DDevice9 *dev,
    IDirect3DSurface9 *gameRT,
    IDirect3DSurface9 *gameDepth,
    IDirect3DTexture9 *picTex,
    int gameW, int gameH,
    int picTexW, int picTexH);
void gpu_bridge_record_present(
    int backendKind, int gameW, int gameH, int clientW, int clientH,
    double uploadMs, double drawMs, double swapMs, double totalMs,
    long lostCount, long resetCount);

// In-process zero-copy C ABI bridge between Entropy-DDraw and external GPU renderers (Quantum.dll).
#include "gpu_bridge.h"
#include "qdd.h"
#include <string.h>

namespace {

CRITICAL_SECTION s_cs;
INIT_ONCE s_csOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK init_cs_cb(PINIT_ONCE, PVOID, PVOID *)
{
    InitializeCriticalSection(&s_cs);
    return TRUE;
}

void ensure_cs()
{
    InitOnceExecuteOnce(&s_csOnce, init_cs_cb, NULL, NULL);
}

EntropyGpuCallbacks s_cb;
bool s_hasCb = false;
bool s_cbNotifiedReady = false;
bool s_deviceLive = false;
IDirect3DDevice9 *s_lastDev = NULL;
int s_lastGameW = 0;
int s_lastGameH = 0;

volatile LONG s_wantD3d9 = 0;
volatile LONG s_d3d9Active = 0;

// Telemetry snapshot (updated on render thread, read under s_cs)
EntropyGpuStats s_stats;
DWORD s_fpsWindowStart = 0;
long s_fpsWindowFrames = 0;

int __cdecl bridge_register_callbacks(const EntropyGpuCallbacks *cb)
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    if (!cb) {
        if (s_hasCb && s_cbNotifiedReady && s_cb.onDeviceDestroy) {
            s_cb.onDeviceDestroy(s_cb.userData);
        }
        memset(&s_cb, 0, sizeof(s_cb));
        s_hasCb = false;
        s_cbNotifiedReady = false;
        LeaveCriticalSection(&s_cs);
        log_event("gpu_bridge: callbacks unregistered");
        return 1;
    }
    if (cb->structSize < sizeof(EntropyGpuCallbacks)) {
        LeaveCriticalSection(&s_cs);
        return 0;
    }
    if (s_hasCb && s_cbNotifiedReady && s_cb.onDeviceDestroy) {
        s_cb.onDeviceDestroy(s_cb.userData);
    }
    s_cb = *cb;
    s_hasCb = true;
    s_cbNotifiedReady = false;
    LeaveCriticalSection(&s_cs);
    log_event("gpu_bridge: callbacks registered (pass1=%p)", (void *)cb->onRenderPass1);
    return 1;
}

int __cdecl bridge_request_d3d9(int enable)
{
    InterlockedExchange(&s_wantD3d9, enable ? 1 : 0);
    if (enable)
        log_event("gpu_bridge: D3D9 backend requested by client (cfg renderer=%d)", g_cfg.renderer);
    if (InterlockedCompareExchange(&s_d3d9Active, 0, 0))
        return 1;
    return (g_cfg.renderer == RENDERER_AUTO || g_cfg.renderer == RENDERER_D3D9) ? 1 : 0;
}

void __cdecl bridge_kick_render(void)
{
    render_force();
}

void __cdecl bridge_get_stats(EntropyGpuStats *outStats)
{
    if (!outStats || outStats->structSize < sizeof(EntropyGpuStats))
        return;
    ensure_cs();
    EnterCriticalSection(&s_cs);
    *outStats = s_stats;
    outStats->structSize = sizeof(EntropyGpuStats);
    LeaveCriticalSection(&s_cs);
}

int __cdecl bridge_is_d3d9_active(void)
{
    return InterlockedCompareExchange(&s_d3d9Active, 0, 0) ? 1 : 0;
}

const EntropyGpuBridge s_bridge = {
    ENTROPY_GPU_BRIDGE_VERSION,
    sizeof(EntropyGpuBridge),
    bridge_register_callbacks,
    bridge_request_d3d9,
    bridge_kick_render,
    bridge_get_stats,
    bridge_is_d3d9_active
};

} // namespace

extern "C" const EntropyGpuBridge * __cdecl EntropyGpu_GetBridge(void)
{
    ensure_cs();
    return &s_bridge;
}

bool gpu_bridge_wants_d3d9()
{
    return InterlockedCompareExchange(&s_wantD3d9, 0, 0) != 0;
}

void gpu_bridge_set_d3d9_active(bool active)
{
    InterlockedExchange(&s_d3d9Active, active ? 1 : 0);
}

void gpu_bridge_on_device_ready(IDirect3DDevice9 *dev, int gameW, int gameH)
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    s_deviceLive = dev != NULL;
    s_lastDev = dev;
    s_lastGameW = gameW;
    s_lastGameH = gameH;
    if (s_hasCb && s_deviceLive) {
        s_cbNotifiedReady = true;
        if (s_cb.onDeviceReady)
            s_cb.onDeviceReady(s_cb.userData, dev, gameW, gameH);
    }
    LeaveCriticalSection(&s_cs);
}

void gpu_bridge_on_device_lost()
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    if (s_hasCb && s_cbNotifiedReady && s_cb.onDeviceLost)
        s_cb.onDeviceLost(s_cb.userData);
    LeaveCriticalSection(&s_cs);
}

void gpu_bridge_on_device_reset(IDirect3DDevice9 *dev, int gameW, int gameH)
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    s_deviceLive = dev != NULL;
    s_lastDev = dev;
    s_lastGameW = gameW;
    s_lastGameH = gameH;
    if (s_hasCb && s_deviceLive) {
        if (!s_cbNotifiedReady) {
            s_cbNotifiedReady = true;
            if (s_cb.onDeviceReady)
                s_cb.onDeviceReady(s_cb.userData, dev, gameW, gameH);
        } else if (s_cb.onDeviceReset) {
            s_cb.onDeviceReset(s_cb.userData, dev, gameW, gameH);
        }
    }
    LeaveCriticalSection(&s_cs);
}

void gpu_bridge_on_device_destroy()
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    if (s_hasCb && s_cbNotifiedReady && s_cb.onDeviceDestroy)
        s_cb.onDeviceDestroy(s_cb.userData);
    s_cbNotifiedReady = false;
    s_deviceLive = false;
    s_lastDev = NULL;
    LeaveCriticalSection(&s_cs);
}

void gpu_bridge_on_render_pass1(
    IDirect3DDevice9 *dev,
    IDirect3DSurface9 *gameRT,
    IDirect3DSurface9 *gameDepth,
    IDirect3DTexture9 *picTex,
    int gameW, int gameH,
    int picTexW, int picTexH)
{
    ensure_cs();
    EnterCriticalSection(&s_cs);
    if (s_hasCb && dev) {
        s_lastDev = dev;
        s_lastGameW = gameW;
        s_lastGameH = gameH;
        s_deviceLive = true;
        if (!s_cbNotifiedReady) {
            s_cbNotifiedReady = true;
            if (s_cb.onDeviceReady)
                s_cb.onDeviceReady(s_cb.userData, dev, gameW, gameH);
        }
        if (s_cb.onRenderPass1)
            s_cb.onRenderPass1(s_cb.userData, dev, gameRT, gameDepth, picTex, gameW, gameH, picTexW, picTexH);
    }
    LeaveCriticalSection(&s_cs);
}

void gpu_bridge_record_present(
    int backendKind, int gameW, int gameH, int clientW, int clientH,
    double uploadMs, double drawMs, double swapMs, double totalMs,
    long lostCount, long resetCount)
{
    ensure_cs();
    DWORD now = GetTickCount();
    EnterCriticalSection(&s_cs);
    s_stats.structSize = sizeof(EntropyGpuStats);
    s_stats.backendKind = backendKind;
    s_stats.gameW = gameW;
    s_stats.gameH = gameH;
    s_stats.clientW = clientW;
    s_stats.clientH = clientH;
    s_stats.presentCount++;
    s_stats.uploadMs = uploadMs;
    s_stats.drawMs = drawMs;
    s_stats.swapMs = swapMs;
    s_stats.totalMs = totalMs;
    s_stats.deviceLostCount = lostCount;
    s_stats.deviceResetCount = resetCount;
    if (!s_fpsWindowStart)
        s_fpsWindowStart = now;
    s_fpsWindowFrames++;
    DWORD dt = now - s_fpsWindowStart;
    if (dt >= 500) {
        s_stats.presentFps = (double)s_fpsWindowFrames * 1000.0 / (double)dt;
        s_fpsWindowStart = now;
        s_fpsWindowFrames = 0;
    }
    LeaveCriticalSection(&s_cs);
}

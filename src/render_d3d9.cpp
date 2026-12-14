// renderer=d3d9: the picture is presented through a real Direct3D 9 device. d3d9.dll is loaded at run time (no
// import) and the device comes from its own Direct3DCreate9 / IDirect3D9::CreateDevice, so whatever hooks those (the
// IDirect3D9 / IDirect3DDevice9 vtables are shared by every object of the dll - Quantum's PresentHook) sees this
// device and can draw into its frames at EndScene / Present.
//
// Two passes per present: the picture texture is drawn 1:1 into a render target of the game's size (pass 1; its
// EndScene is where such a hook draws - game coordinates, no bars, no scaling), then that target is drawn into the
// back buffer of the client size at the viewport (pass 2: black bars, scale, linear). The device is always windowed:
// windowed=false switches the display mode with ChangeDisplaySettings as with OpenGL, and the window covers the
// monitor. A mode switch or the lock screen loses the device; it is reset on a later tick (the picture texture is
// managed and survives that), the game-sized target (default pool) is released before and made again after.
#include "render_d3d9.h"
#include "gpu_bridge.h"
#include <d3d9.h>
#include <string.h>
#include <stdio.h>

typedef IDirect3D9 *(WINAPI *PFN_Direct3DCreate9)(UINT);

struct Vtx {
    float x, y, z, rhw, u, v;
};
static const DWORD VTX_FVF = D3DFVF_XYZRHW | D3DFVF_TEX1;

static HMODULE s_mod;                 // d3d9.dll, kept loaded for the life of the process
static IDirect3D9 *s_d3d;
static IDirect3DDevice9 *s_dev;
static D3DPRESENT_PARAMETERS s_pp;
static HWND s_wnd;
static UINT s_adapter;
static bool s_pow2;                   // textures must have power-of-two sizes (no NONPOW2CONDITIONAL)
static DWORD s_maxTexW, s_maxTexH;
static bool s_have565;                // R5G6B5 textures: 16 bpp rows are copied as they are
static bool s_lost;                   // Present said D3DERR_DEVICELOST: TestCooperativeLevel until it can be reset
static bool s_broken;                 // a failed re-creation: tried again on the next tick
// the picture (managed: survives Reset) and the game-sized target pass 1 draws into (default pool)
static IDirect3DTexture9 *s_pic;
static D3DFORMAT s_picFmt;
static int s_imgW, s_imgH, s_texW, s_texH;
static IDirect3DTexture9 *s_rt;
static IDirect3DSurface9 *s_rtSurf;
static IDirect3DSurface9 *s_rtDepth;
static int s_rtW, s_rtH;
// counters for the log
static long s_presents, s_presentsTotal, s_lostN, s_resets, s_recreates, s_failRun;

static const char *fmt_name(D3DFORMAT f)
{
    switch (f) {
    case D3DFMT_X8R8G8B8: return "X8R8G8B8";
    case D3DFMT_A8R8G8B8: return "A8R8G8B8";
    case D3DFMT_R5G6B5: return "R5G6B5";
    case D3DFMT_X1R5G5B5: return "X1R5G5B5";
    case D3DFMT_A2R10G10B10: return "A2R10G10B10";
    default: return "other";
    }
}

static int tex_size(int v)
{
    if (!s_pow2)
        return v;
    int p = 1;
    while (p < v) p <<= 1;
    return p;
}

static void rt_release()
{
    if (s_rtDepth) s_rtDepth->Release();
    if (s_rtSurf) s_rtSurf->Release();
    if (s_rt) s_rt->Release();
    s_rtDepth = NULL;
    s_rtSurf = NULL;
    s_rt = NULL;
}

// the game-sized target, in the back buffer's format (what a hook expects to draw on)
static bool rt_create()
{
    rt_release();
    if (!s_dev || s_imgW <= 0 || s_imgH <= 0)
        return false;
    D3DFORMAT fmt = D3DFMT_X8R8G8B8;
    IDirect3DSurface9 *bb = NULL;
    if (SUCCEEDED(s_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(bb->GetDesc(&d)))
            fmt = d.Format;
        bb->Release();
    }
    s_rtW = tex_size(s_imgW);
    s_rtH = tex_size(s_imgH);
    HRESULT hr = s_dev->CreateTexture(s_rtW, s_rtH, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &s_rt, NULL);
    if (FAILED(hr) || !s_rt || FAILED(s_rt->GetSurfaceLevel(0, &s_rtSurf))) {
        log_event("d3d9: render target %dx%d %s could not be created (0x%08lX)", s_rtW, s_rtH, fmt_name(fmt), hr);
        rt_release();
        return false;
    }
    // Optional 1:1 hardware depth-stencil surface for Pass 1 GPU world rendering (D24S8 fallback D16)
    if (FAILED(s_dev->CreateDepthStencilSurface(s_rtW, s_rtH, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &s_rtDepth, NULL))) {
        s_rtDepth = NULL;
        if (FAILED(s_dev->CreateDepthStencilSurface(s_rtW, s_rtH, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, TRUE, &s_rtDepth, NULL)))
            s_rtDepth = NULL;
    }
    s_dev->ColorFill(s_rtSurf, NULL, D3DCOLOR_XRGB(0, 0, 0));
    return true;
}

static void release_all()
{
    gpu_bridge_on_device_destroy();
    rt_release();
    if (s_pic) s_pic->Release();
    s_pic = NULL;
    s_imgW = s_imgH = s_texW = s_texH = 0;
    if (s_dev) s_dev->Release();
    if (s_d3d) s_d3d->Release();
    s_dev = NULL;
    s_d3d = NULL;
}

static bool open_device(char *why, size_t cap)
{
    if (!s_mod)
        s_mod = LoadLibraryA("d3d9.dll");
    if (!s_mod) {
        _snprintf_s(why, cap, _TRUNCATE, "d3d9.dll could not be loaded (error %lu)", GetLastError());
        return false;
    }
    PFN_Direct3DCreate9 create = (PFN_Direct3DCreate9)GetProcAddress(s_mod, "Direct3DCreate9");
    s_d3d = create ? create(D3D_SDK_VERSION) : NULL;
    if (!s_d3d) {
        _snprintf_s(why, cap, _TRUNCATE, "%s", create ? "Direct3DCreate9 returned NULL" : "no Direct3DCreate9 in d3d9.dll");
        return false;
    }
    // the adapter of the monitor the window is on
    HMONITOR mon = MonitorFromWindow(s_wnd, MONITOR_DEFAULTTOPRIMARY);
    s_adapter = D3DADAPTER_DEFAULT;
    for (UINT i = 0; i < s_d3d->GetAdapterCount(); i++)
        if (s_d3d->GetAdapterMonitor(i) == mon) {
            s_adapter = i;
            break;
        }
    D3DADAPTER_IDENTIFIER9 ai;
    memset(&ai, 0, sizeof(ai));
    if (SUCCEEDED(s_d3d->GetAdapterIdentifier(s_adapter, 0, &ai)))
        log_event("d3d9: adapter %u of %u: %s (driver %s %u.%u.%u.%u, vendor 0x%04lX device 0x%04lX)", s_adapter,
                  s_d3d->GetAdapterCount(), ai.Description, ai.Driver, HIWORD(ai.DriverVersion.HighPart),
                  LOWORD(ai.DriverVersion.HighPart), HIWORD(ai.DriverVersion.LowPart), LOWORD(ai.DriverVersion.LowPart),
                  ai.VendorId, ai.DeviceId);
    D3DCAPS9 caps;
    memset(&caps, 0, sizeof(caps));
    HRESULT hr = s_d3d->GetDeviceCaps(s_adapter, D3DDEVTYPE_HAL, &caps);
    if (FAILED(hr)) {
        _snprintf_s(why, cap, _TRUNCATE, "no hardware device on adapter %u (GetDeviceCaps 0x%08lX)", s_adapter, hr);
        release_all();
        return false;
    }
    s_pow2 = (caps.TextureCaps & D3DPTEXTURECAPS_POW2) && !(caps.TextureCaps & D3DPTEXTURECAPS_NONPOW2CONDITIONAL);
    s_maxTexW = caps.MaxTextureWidth;
    s_maxTexH = caps.MaxTextureHeight;
    D3DDISPLAYMODE dm;
    D3DFORMAT desk = SUCCEEDED(s_d3d->GetAdapterDisplayMode(s_adapter, &dm)) ? dm.Format : D3DFMT_X8R8G8B8;
    s_have565 = SUCCEEDED(s_d3d->CheckDeviceFormat(s_adapter, D3DDEVTYPE_HAL, desk, 0, D3DRTYPE_TEXTURE, D3DFMT_R5G6B5));

    RECT cr;
    GetClientRect(s_wnd, &cr);
    memset(&s_pp, 0, sizeof(s_pp));
    s_pp.Windowed = TRUE;
    s_pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    s_pp.hDeviceWindow = s_wnd;
    s_pp.BackBufferWidth = cr.right > 0 ? cr.right : 1;
    s_pp.BackBufferHeight = cr.bottom > 0 ? cr.bottom : 1;
    s_pp.BackBufferFormat = D3DFMT_UNKNOWN;   // windowed: the desktop's format
    s_pp.BackBufferCount = 1;
    s_pp.PresentationInterval = g_cfg.vsync ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;
    // FPU_PRESERVE: the render thread keeps double precision (timing); NOWINDOWCHANGES: the window stays ours (no
    // subclassing / restyling by the runtime); MULTITHREADED: a hook may use the device from another thread
    const DWORD common = D3DCREATE_FPU_PRESERVE | D3DCREATE_NOWINDOWCHANGES | D3DCREATE_MULTITHREADED;
    const DWORD vp[2] = {D3DCREATE_HARDWARE_VERTEXPROCESSING, D3DCREATE_SOFTWARE_VERTEXPROCESSING};
    hr = E_FAIL;
    int used = -1;
    for (int i = 0; i < 2 && used < 0; i++) {
        if (i == 0 && !(caps.DevCaps & D3DDEVCAPS_HWTRANSFORMANDLIGHT))
            continue;
        D3DPRESENT_PARAMETERS pp = s_pp;   // CreateDevice may change the copy it gets
        hr = s_d3d->CreateDevice(s_adapter, D3DDEVTYPE_HAL, s_wnd, common | vp[i], &pp, &s_dev);
        if (SUCCEEDED(hr) && s_dev) {
            s_pp = pp;
            used = i;
        } else {
            s_dev = NULL;
        }
    }
    if (used < 0) {
        _snprintf_s(why, cap, _TRUNCATE, "IDirect3D9::CreateDevice failed (0x%08lX), back buffer %ux%u", hr,
                    s_pp.BackBufferWidth, s_pp.BackBufferHeight);
        release_all();
        return false;
    }
    s_lost = false;
    s_broken = false;
    D3DFORMAT bbFmt = s_pp.BackBufferFormat;
    IDirect3DSurface9 *bb = NULL;
    if (SUCCEEDED(s_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(bb->GetDesc(&d)))
            bbFmt = d.Format;
        bb->Release();
    }
    log_event("d3d9: device created on hwnd %p: back buffer %ux%u %s windowed, %s vertex processing, vsync %s "
              "(presentation interval %s), 16 bpp textures %s, %s textures, max %lux%lu",
              s_wnd, s_pp.BackBufferWidth, s_pp.BackBufferHeight, fmt_name(bbFmt), used == 0 ? "hardware" : "software",
              g_cfg.vsync ? "on" : "off", g_cfg.vsync ? "one" : "immediate",
              s_have565 ? "R5G6B5" : "X8R8G8B8 (converted)", s_pow2 ? "power-of-two" : "any size", s_maxTexW, s_maxTexH);
    gpu_bridge_on_device_ready(s_dev, s_imgW, s_imgH);
    return true;
}

bool d3d9_open(HWND hwnd, char *why, size_t cap)
{
    s_wnd = hwnd;
    s_presents = s_presentsTotal = s_lostN = s_resets = s_recreates = s_failRun = 0;
    return open_device(why, cap);
}

void d3d9_close()
{
    if (s_dev || s_d3d)
        log_event("d3d9: device released (%ld Present calls, lost %ld times, %ld resets, %ld re-creations)", s_presentsTotal,
                  s_lostN, s_resets, s_recreates);
    release_all();
    s_wnd = NULL;
}

bool d3d9_image(int w, int h, int bpp)
{
    rt_release();
    if (s_pic) s_pic->Release();
    s_pic = NULL;
    s_imgW = s_imgH = 0;
    if (!s_dev || w <= 0 || h <= 0)
        return false;
    s_texW = tex_size(w);
    s_texH = tex_size(h);
    if ((s_maxTexW && (DWORD)s_texW > s_maxTexW) || (s_maxTexH && (DWORD)s_texH > s_maxTexH)) {
        log_event("d3d9: picture %dx%d needs a %dx%d texture, the device allows %lux%lu", w, h, s_texW, s_texH, s_maxTexW,
                  s_maxTexH);
        return false;
    }
    s_picFmt = bpp == 16 && s_have565 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
    HRESULT hr = s_dev->CreateTexture(s_texW, s_texH, 1, 0, s_picFmt, D3DPOOL_MANAGED, &s_pic, NULL);
    if (FAILED(hr) || !s_pic) {
        log_event("d3d9: picture texture %dx%d %s could not be created (0x%08lX)", s_texW, s_texH, fmt_name(s_picFmt), hr);
        s_pic = NULL;
        return false;
    }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(s_pic->LockRect(0, &lr, NULL, 0))) {   // parts outside the primary stay black
        for (int y = 0; y < s_texH; y++)
            memset((BYTE *)lr.pBits + (size_t)y * lr.Pitch, 0, (size_t)s_texW * (s_picFmt == D3DFMT_R5G6B5 ? 2 : 4));
        s_pic->UnlockRect(0);
    }
    s_imgW = w;
    s_imgH = h;
    if (!rt_create())
        return false;
    log_event("d3d9: picture %dx%d %dbpp -> texture %dx%d %s, render target %dx%d", w, h, bpp, s_texW, s_texH,
              fmt_name(s_picFmt), s_rtW, s_rtH);
    return true;
}

long long d3d9_upload(const BYTE *shadow, int pitch, int bpp, const DWORD *lut8, const RECT *rects, int n, int imgX, int imgY)
{
    if (!s_pic)
        return 0;
    DWORD lut[256];   // R | G << 8 | B << 16 -> X8R8G8B8
    if (bpp == 8)
        for (int i = 0; i < 256; i++)
            lut[i] = ((lut8[i] & 0xFF) << 16) | (lut8[i] & 0xFF00) | ((lut8[i] >> 16) & 0xFF);
    long long bytes = 0;
    for (int ri = 0; ri < n; ri++) {
        const RECT &u = rects[ri];
        RECT t = {u.left - imgX, u.top - imgY, u.right - imgX, u.bottom - imgY};
        int w = t.right - t.left, h = t.bottom - t.top;
        if (w <= 0 || h <= 0 || t.left < 0 || t.top < 0 || t.right > s_imgW || t.bottom > s_imgH)
            continue;
        D3DLOCKED_RECT lr;
        if (FAILED(s_pic->LockRect(0, &lr, &t, 0)))
            continue;
        for (int y = 0; y < h; y++) {
            const BYTE *src = shadow + (size_t)(u.top + y) * pitch + (size_t)u.left * (bpp / 8);
            BYTE *dst = (BYTE *)lr.pBits + (size_t)y * lr.Pitch;
            if (bpp == 32 || (bpp == 16 && s_picFmt == D3DFMT_R5G6B5)) {
                memcpy(dst, src, (size_t)w * (bpp / 8));
            } else if (bpp == 16) {
                const WORD *s = (const WORD *)src;
                DWORD *d = (DWORD *)dst;
                for (int x = 0; x < w; x++) {
                    DWORD c = s[x], r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
                    d[x] = 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
                }
            } else {
                DWORD *d = (DWORD *)dst;
                for (int x = 0; x < w; x++)
                    d[x] = lut[src[x]];
            }
        }
        s_pic->UnlockRect(0);
        bytes += (long long)w * h * (s_picFmt == D3DFMT_R5G6B5 ? 2 : 4);
    }
    return bytes;
}

// every state the two passes depend on, set before each: a hook drawing at EndScene changes them
static void set_states(bool linear)
{
    IDirect3DDevice9 *d = s_dev;
    d->SetVertexShader(NULL);
    d->SetPixelShader(NULL);
    d->SetFVF(VTX_FVF);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                                                  D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetTexture(1, NULL);
    DWORD f = linear ? D3DTEXF_LINEAR : D3DTEXF_POINT;
    d->SetSamplerState(0, D3DSAMP_MINFILTER, f);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, f);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
}

static void set_viewport(DWORD w, DWORD h)
{
    D3DVIEWPORT9 v = {0, 0, w, h, 0.f, 1.f};
    s_dev->SetViewport(&v);
}

// texture t (u1 / v1 = the used part) onto the target rectangle x0,y0 - x1,y1 (pixel edges; -0.5 maps texel
// centres onto pixel centres in Direct3D 9)
static void draw_quad(IDirect3DTexture9 *t, float x0, float y0, float x1, float y1, float u1, float v1)
{
    Vtx q[4] = {{x0 - 0.5f, y0 - 0.5f, 0.f, 1.f, 0.f, 0.f},
                {x1 - 0.5f, y0 - 0.5f, 0.f, 1.f, u1, 0.f},
                {x0 - 0.5f, y1 - 0.5f, 0.f, 1.f, 0.f, v1},
                {x1 - 0.5f, y1 - 0.5f, 0.f, 1.f, u1, v1}};
    s_dev->SetTexture(0, t);
    s_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vtx));
}

static int recreate(const char *why)
{
    log_event("d3d9: re-creating the device (%s)", why);
    release_all();
    char err[200];
    if (!open_device(err, sizeof(err))) {
        s_broken = true;
        log_event("d3d9: re-creation #%ld failed: %s", s_failRun + 1, err);
        return ++s_failRun >= 3 ? D3D9_FAIL : D3D9_SKIP;
    }
    s_recreates++;
    s_failRun = 0;
    return D3D9_REUPLOAD;
}

// new back buffer size (client resized) or a lost device that can be reset now
static int reset(int cw, int ch, const char *why)
{
    gpu_bridge_on_device_lost();
    rt_release();   // default-pool resources must be gone before Reset
    D3DPRESENT_PARAMETERS pp = s_pp;
    pp.BackBufferWidth = cw;
    pp.BackBufferHeight = ch;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;   // the desktop's format, which a mode switch may have changed
    HRESULT hr = s_dev->Reset(&pp);
    if (hr == D3DERR_DEVICELOST) {
        s_lost = true;
        return D3D9_SKIP;
    }
    if (FAILED(hr)) {
        char r[96];
        _snprintf_s(r, sizeof(r), _TRUNCATE, "Reset to %dx%d failed, 0x%08lX", cw, ch, hr);
        return recreate(r);
    }
    s_pp = pp;
    s_lost = false;
    if (++s_resets <= 20 || s_resets % 100 == 0)
        log_event("d3d9: Reset #%ld (%s): back buffer %dx%d", s_resets, why, cw, ch);
    if (s_imgW > 0 && !rt_create())
        return recreate("render target after Reset");
    gpu_bridge_on_device_reset(s_dev, s_imgW, s_imgH);
    return D3D9_OK;
}

int d3d9_draw(int cw, int ch, const RECT &vp, bool haveImage, bool linear)
{
    if (!s_dev || s_broken)
        return recreate("the last attempt failed");
    if (s_lost) {
        HRESULT hr = s_dev->TestCooperativeLevel();
        if (hr == D3DERR_DEVICELOST)
            return D3D9_SKIP;   // not yet (lock screen, mode switch in progress)
        if (hr == D3DERR_DEVICENOTRESET) {
            int r = reset(cw, ch, "device lost");
            if (r != D3D9_OK)
                return r;
        } else if (FAILED(hr)) {
            char r[64];
            _snprintf_s(r, sizeof(r), _TRUNCATE, "TestCooperativeLevel 0x%08lX", hr);
            return recreate(r);
        } else {
            s_lost = false;
        }
    }
    if ((UINT)cw != s_pp.BackBufferWidth || (UINT)ch != s_pp.BackBufferHeight) {
        int r = reset(cw, ch, "client size");
        if (r != D3D9_OK)
            return r;
    }
    bool image = haveImage && s_pic && s_rtSurf;
    IDirect3DSurface9 *bb = NULL;
    if (FAILED(s_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb)
        return recreate("GetBackBuffer failed");
    if (image) {
        // pass 1: the picture 1:1 into the game-sized target; GPU bridge & hooks draw in game coordinates
        s_dev->SetRenderTarget(0, s_rtSurf);
        s_dev->SetDepthStencilSurface(s_rtDepth);
        set_viewport(s_imgW, s_imgH);
        set_states(false);
        if (SUCCEEDED(s_dev->BeginScene())) {
            draw_quad(s_pic, 0.f, 0.f, (float)s_imgW, (float)s_imgH, (float)s_imgW / s_texW, (float)s_imgH / s_texH);
            gpu_bridge_on_render_pass1(s_dev, s_rtSurf, s_rtDepth, s_pic, s_imgW, s_imgH, s_texW, s_texH);
            s_dev->EndScene();
        }
        s_dev->SetDepthStencilSurface(NULL);
    }
    // pass 2: the target into the back buffer at the viewport, black around it
    s_dev->SetRenderTarget(0, bb);
    bb->Release();
    set_viewport(cw, ch);
    s_dev->Clear(0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.f, 0);
    if (SUCCEEDED(s_dev->BeginScene())) {
        if (image) {
            set_states(linear);
            draw_quad(s_rt, (float)vp.left, (float)vp.top, (float)vp.right, (float)vp.bottom, (float)s_imgW / s_rtW,
                      (float)s_imgH / s_rtH);
            s_dev->SetTexture(0, NULL);
        }
        s_dev->EndScene();
    }
    return D3D9_OK;
}

int d3d9_present()
{
    if (!s_dev)
        return D3D9_SKIP;
    HRESULT hr = s_dev->Present(NULL, NULL, NULL, NULL);
    if (SUCCEEDED(hr)) {
        s_presents++;
        if (++s_presentsTotal == 1)
            log_event("d3d9: first Present ok (back buffer %ux%u, picture %dx%d) - Present hooks see this device from now on",
                      s_pp.BackBufferWidth, s_pp.BackBufferHeight, s_imgW, s_imgH);
        return D3D9_OK;
    }
    if (hr == D3DERR_DEVICELOST) {
        if (!s_lost && ++s_lostN <= 20)
            log_event("d3d9: device lost at Present #%ld - reset when Windows allows it", s_presentsTotal + 1);
        s_lost = true;
        return D3D9_SKIP;
    }
    char r[64];
    _snprintf_s(r, sizeof(r), _TRUNCATE, "Present 0x%08lX", hr);
    return recreate(r);
}

void d3d9_report(double seconds)
{
    log_event("d3d9 %.1fs: %ld Present calls (%.1f/s, %ld in total), device lost %ld times, %ld resets, %ld re-creations%s",
              seconds, s_presents, seconds > 0 ? s_presents / seconds : 0.0, s_presentsTotal, s_lostN, s_resets, s_recreates,
              s_lost ? " - lost now" : "");
    s_presents = 0;
}

void d3d9_counters(long *lost, long *resets)
{
    if (lost) *lost = s_lostN;
    if (resets) *resets = s_resets;
}

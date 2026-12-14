// renderer=d3d9: presentation through a real IDirect3DDevice9 (render_d3d9.cpp). Every call is made by the render
// thread (render.cpp), which keeps doing the dirty tracking, the shadow copy and the pacing for all backends.
#pragma once
#include "qdd.h"

enum D3d9Result {
    D3D9_OK,        // drawn / presented
    D3D9_SKIP,      // nothing shown this tick (device lost, waiting for the reset; tried again on a later tick)
    D3D9_REUPLOAD,  // the device was created again: the picture texture is new, everything must be uploaded
    D3D9_FAIL       // the device cannot be used any more: the caller falls back to GDI
};

bool d3d9_open(HWND hwnd, char *why, size_t cap);   // d3d9.dll (run time) -> Direct3DCreate9 -> CreateDevice; false + reason
void d3d9_close();
bool d3d9_image(int w, int h, int bpp);              // picture texture + game-sized render target for a new image size / bpp
// changed rects of the shadow (primary coords, inside the image at imgX / imgY) -> picture texture; lut8 = 8 bpp palette
// as R | G << 8 | B << 16. Returns the bytes uploaded.
long long d3d9_upload(const BYTE *shadow, int pitch, int bpp, const DWORD *lut8, const RECT *rects, int n, int imgX, int imgY);
// pass 1: picture 1:1 into the game-sized target (what a hook drawing at EndScene / Present sees), pass 2: that target
// into the back buffer (client size cw x ch) at the viewport vp, black bars around it
int d3d9_draw(int cw, int ch, const RECT &vp, bool haveImage, bool linear);
int d3d9_present();
void d3d9_report(double seconds);                    // one log line with the Present / lost / reset counts
void d3d9_counters(long *lost, long *resets);

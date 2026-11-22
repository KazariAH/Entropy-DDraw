#pragma once

struct CursorHold {
    bool on;
    long x, y;
};

int cursor_raises(int counter, int limit);
void cursor_hold_arm(CursorHold *h, long x, long y);
void cursor_hold_clear(CursorHold *h);
bool cursor_hold_step(CursorHold *h, long x, long y);

#include "cursorplan.h"

int cursor_raises(int counter, int limit)
{
    if (counter >= 0 || limit <= 0)
        return 0;
    return -counter < limit ? -counter : limit;
}

void cursor_hold_arm(CursorHold *h, long x, long y)
{
    h->on = true;
    h->x = x;
    h->y = y;
}

void cursor_hold_clear(CursorHold *h)
{
    h->on = false;
}

bool cursor_hold_step(CursorHold *h, long x, long y)
{
    if (h->on && (x != h->x || y != h->y))
        h->on = false;
    return h->on;
}

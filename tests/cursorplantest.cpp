#include "../src/cursorplan.h"
#include <stdio.h>

static int s_pass, s_fail;
static void check(bool ok, const char *what)
{
    if (ok) s_pass++;
    else { s_fail++; printf("FAIL: %s\n", what); }
}

static int s_fakeCounter;
static int fake_show(bool show)
{
    s_fakeCounter += show ? 1 : -1;
    return s_fakeCounter;
}

static int normalize(int start)
{
    s_fakeCounter = start;
    int raised = cursor_raises(s_fakeCounter, 64);
    for (int i = 0; i < raised; i++) fake_show(true);
    return raised;
}

int main()
{
    check(cursor_raises(0, 64) == 0, "counter 0: nothing to raise");
    check(cursor_raises(3, 64) == 0, "counter above 0: nothing to raise");
    check(cursor_raises(-1, 64) == 1, "counter -1: one raise");
    check(cursor_raises(-2, 64) == 2, "counter -2: two raises");
    check(cursor_raises(-100, 64) == 64, "raises are bounded");
    check(cursor_raises(-5, 0) == 0, "no limit: nothing raised");

    for (int start = -70; start <= 5; start++) {
        int raised = normalize(start);
        bool reached = start >= 0 ? s_fakeCounter == start : start < -64 ? s_fakeCounter == start + 64 : s_fakeCounter == 0;
        check(reached, "normalize reaches 0 (or stays where it was at or above 0)");
        for (int i = 0; i < raised; i++) fake_show(false);
        check(s_fakeCounter == start, "giving the raises back restores the counter");
    }

    int raised = normalize(-2);
    int again = cursor_raises(s_fakeCounter, 64);
    check(raised == 2 && again == 0, "a second normalization raises nothing");

    CursorHold h = {};
    check(!cursor_hold_step(&h, 10, 20), "not armed: no hold");
    cursor_hold_arm(&h, 10, 20);
    check(cursor_hold_step(&h, 10, 20), "armed, pointer unmoved: held");
    check(cursor_hold_step(&h, 10, 20), "still unmoved: still held");
    check(!cursor_hold_step(&h, 11, 20), "pointer moved: hold ends");
    check(!cursor_hold_step(&h, 10, 20), "moved back: the hold stays ended");
    cursor_hold_arm(&h, 5, 5);
    check(!cursor_hold_step(&h, 5, 6), "vertical move ends the hold");
    cursor_hold_arm(&h, 5, 5);
    cursor_hold_clear(&h);
    check(!cursor_hold_step(&h, 5, 5), "cleared: no hold");

    printf("cursorplantest: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}

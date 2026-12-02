/* Copyright (C) 2026 Sacrappy */
/* Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md */

/* host/hos_logcut.h: the head and the tail of a log a report carries, and the line between them */
#include "../host/hos_logcut.h"

#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #c); failures++; } } while (0)

/* The cut as host/hos_crash_dialog.c makes it, over a log of n lines of len bytes: the lines it would send, as indexes (-1 for the gap line) */
static int cut(int n, int head_wanted, int tail_n, int *out, int cap, int *gap_lines) {
    const int keep = hos_logcut_head_keep(head_wanted, n, tail_n);
    const int gap = hos_logcut_gap_lines(keep, n, tail_n);
    int k = 0;
    for (int i = 0; i < keep && k < cap; i++) out[k++] = i;
    if (gap > 0 && k < cap) out[k++] = -1;
    for (int i = n - tail_n; i < n && k < cap; i++) out[k++] = i;
    *gap_lines = gap;
    return k;
}

int main(void) {
    int out[1000], gap = 0;
    /* what ends the start-up block */
    CHECK(hos_logcut_play_started("[hos host] map: Market_Child (child)"));
    CHECK(hos_logcut_play_started("map: Market_Child (child)"));
    CHECK(hos_logcut_play_started("[hos host] vk: 181560 presents, 59.9 fps; a frame: 19 draws"));
    CHECK(!hos_logcut_play_started("[hos host] hookshot v0.4.4 (source 9d8795dc)"));
    CHECK(!hos_logcut_play_started("[hos host] vk: device 0: AMD Radeon(TM) Graphics, Vulkan 1.4, driver 0x800161, type 1"));
    CHECK(!hos_logcut_play_started("[hos host] env: RX_VK_ORDER_THREAD=1: a core is kept"));
    CHECK(!hos_logcut_play_started("[hos host] vk: 3 presents, waiting"));   /* (not the periodic line: no "fps;") */

    /* a long log: 100000 lines, head 40, tail 150: head, one gap line, tail; nothing twice, in order */
    int k = cut(100000, 40, 150, out, 1000, &gap);
    CHECK(k == 40 + 1 + 150);
    CHECK(gap == 100000 - 150 - 40);
    CHECK(out[0] == 0 && out[39] == 39 && out[40] == -1 && out[41] == 100000 - 150 && out[k - 1] == 99999);

    /* a short log: the head and the tail meet: no gap line, no line twice */
    k = cut(180, 40, 150, out, 1000, &gap);   /* (the tail starts at 30, the head would reach 40: 30 head lines, then the tail) */
    CHECK(gap == 0);
    CHECK(k == 30 + 150);
    CHECK(out[29] == 29 && out[30] == 30 && out[k - 1] == 179);
    for (int i = 1; i < k; i++) CHECK(out[i] == out[i - 1] + 1);

    /* a log that is all tail: no head, no gap */
    k = cut(100, 40, 100, out, 1000, &gap);
    CHECK(k == 100 && gap == 0 && out[0] == 0 && out[99] == 99);
    /* a tail larger than the log is not possible; a smaller head than the gap leaves a gap of the difference */
    k = cut(1000, 5, 100, out, 1000, &gap);
    CHECK(gap == 895 && k == 5 + 1 + 100);
    /* no head collected (a log with no start-up block): the gap line opens it, saying what the tail lacks */
    k = cut(1000, 0, 100, out, 1000, &gap);
    CHECK(gap == 900 && k == 1 + 100 && out[0] == -1);
    /* an empty log */
    k = cut(0, 0, 0, out, 1000, &gap);
    CHECK(k == 0 && gap == 0);

    /* the gap line says how much was left out */
    char line[200];
    hos_logcut_gap_line(line, sizeof line, 98810, 1534567890LL);
    CHECK(strstr(line, "98810 lines") && strstr(line, "1534567890 bytes") && strstr(line, "left out"));
    CHECK(strlen(line) < 160);

    if (failures) return 1;
    puts("hos_logcut: all checks passed");
    return 0;
}

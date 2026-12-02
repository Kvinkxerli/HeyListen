/* Copyright (C) 2026 Sacrappy */
/* Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md */

/* (heylisten) The log a report carries: its start-up block AND its end, with one line between them that says how much was left out.
   A report that took only the newest lines lost the version and source line, "vk: device 0", "vk: driver", the "env:" lines and
   often every "map:" line (players' reports of 2 Dec 2026: the log of a long run keeps its last minutes). Plain C, no system calls:
   tests/hos_logcut_test.c. Used by host/hos_crash_dialog.c (the crash report's log_tail and the pasted report).

   The head is the lines before the run's play begins: the first "map:" line or the first periodic "N presents, X fps" line,
   at most HOS_LOGCUT_HEAD_LINES of them. The tail is what the report already took (the newest lines). Where the two meet or
   overlap nothing is repeated and no line is put between them. */
#ifndef HOS_LOGCUT_H
#define HOS_LOGCUT_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { HOS_LOGCUT_HEAD_LINES = 200 };

/* Whether this log line says play has begun (the start-up block ends before it): a "map:" line, or the periodic frame-rate line */
static inline int hos_logcut_play_started(const char *line) {
    if (strstr(line, "] map: ") || !strncmp(line, "map: ", 5)) return 1;
    return strstr(line, " presents, ") && strstr(line, " fps;");
}

/* Lines of the head to keep. head_n: the lines collected from the start, pre_lines: the lines the log has before the report's own
   line (a crash's first line), tail_n: the lines of the tail (the newest of those). Head lines that the tail already holds are
   not repeated: the result is at most the lines before the tail starts. */
static inline int hos_logcut_head_keep(int head_n, int pre_lines, int tail_n) {
    const int before_tail = pre_lines - tail_n;
    if (before_tail < 0) return 0;
    return head_n < before_tail ? head_n : before_tail;
}

/* Lines between the head kept and the tail (0: they meet, no gap line) */
static inline int hos_logcut_gap_lines(int head_keep, int pre_lines, int tail_n) {
    const int gap = pre_lines - tail_n - head_keep;
    return gap > 0 ? gap : 0;
}

/* The one line between the head and the tail */
static inline void hos_logcut_gap_line(char *out, size_t cap, int64_t lines, int64_t bytes) {
    snprintf(out, cap, "[... %lld lines (about %lld bytes) of the log left out here: its start above, its newest lines below ...]",
             (long long)lines, (long long)bytes);
}
#endif

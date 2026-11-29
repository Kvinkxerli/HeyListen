/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Sacrappy */
/* (RADEON1, the diagnostic build) RX_VK_V043=1: every behaviour that changed since v0.4.3 and has a switch is given its old value, by
   default, in one line of hookshot_env.txt. RX_VK_V043_GROUPS=<names, comma separated>: only those groups (a group not in the all-in-one
   line, "barriers" and "extra", is taken only when named). A switch the environment or hookshot_env.txt already sets keeps its value.
   Either line also turns the crash report's long log tail on (the "crash report on" in its note, hos_main.c, which hos_crash_dialog.c reads).
   It does NOT turn the markers on (RX_VK_CHECKPOINTS): they serialise the GPU's work and may hide the very loss being looked for (RADEON2).
   A run that wants them says RX_VK_CHECKPOINTS=2 itself (or =0 to be sure of none).
   Plain C, no system calls: tests/test_v043_groups.py. The caller (hos_main.c) applies the plan and logs each line. */
#ifndef HOS_V043_H
#define HOS_V043_H
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct HosV043Entry {
    const char *group;   /* the group's name */
    const char *name;    /* the switch */
    const char *value;   /* what it is set to */
    int in_all;          /* 1: RX_VK_V043=1 takes it; 0: only RX_VK_V043_GROUPS naming its group */
} HosV043Entry;

static const HosV043Entry hos_v043_table[] = {
    /* (the native task / mesh draws and their arguments) */
    {"mesh", "RX_VK_MESH_CONV", "0", 1},              /* c9603f667: the indirect mesh draws' arguments converted one by one */
    {"mesh", "RX_VK_STALE_HEAD_GUARD", "0", 1},       /* c66fa9ee3: a freed bare storage entry no longer left unbound */
    /* (what the translator makes of a program) */
    {"translate", "RX_VK_OLD_MESH_LOAD", "1", 1},     /* 12eb63d85: a mesh shader's global load, the first destination alone */
    {"translate", "RX_VK_HANDLE_TABLE_COUNT", "0", 1},/* 1bd249f12: a handle table bound whole */
    {"translate", "RX_VK_OLD_PIN_LIMIT", "1", 1},     /* 214df57aa: 32 lanes pinned whatever the workgroup */
    {"translate", "RX_VK_OLD_DCE", "1", 1},           /* bdd56f2a7: a vote, ballot or shuffle nothing reads is dropped again */
    /* (the culling results the CPU reads, the readback ring) */
    {"cull", "RX_VK_RB_EARLY", "0", 1},               /* ee611db19 and after */
    {"cull", "HL_RB_LAG", "0", 1},                    /* the readback ring: the old waiting path */
    /* (the order of the work and of the recordings) */
    {"order", "RX_VK_ORDER_THREAD", "0", 1},
    {"order", "RX_VK_MID_SEG", "0", 1},
    {"order", "RX_VK_WRITE_HISTORY", "0", 1},
    /* (the textures' uploads) */
    {"upload", "RX_VK_ASTC_BLOCKS", "0", 1},
    {"upload", "RX_VK_ASTC_ZERO_FILL", "0", 1},
    {"upload", "RX_VK_ASTC_CHUNK_MPX", "0", 1},
    {"upload", "RX_VK_WB_GUESS_GPU", "0", 1},
    /* (the native engine's draw loop) */
    {"native-draw", "HL_GFX_VAR", "0", 1},
    /* (barriers: v0.4.3 had these on as well, so they are tests, not old behaviour) */
    {"barriers", "RX_VK_BARRIER_TRUST", "0", 0},
    {"barriers", "RX_VK_BARRIER_DEDUPE_PAR", "0", 0},
    /* (tests that were never the old behaviour) */
    {"extra", "RX_VK_NULL_WRITE", "1", 0},            /* a written storage buffer that resolves to nothing gets a scratch buffer */
    {"extra", "RX_VK_MESH_OPT", "1", 0},              /* task and mesh programs built with the driver's optimizer */
    {"extra", "RX_VK_TASK_MESH_FALLBACK", "1", 0},    /* task + mesh draws as compute, mesh-only draws native */
};
#define HOS_V043_N (sizeof hos_v043_table / sizeof hos_v043_table[0])

/* whether the comma list names the group ("mesh,cull" names "cull") */
static inline int hos_v043_names(const char *list, const char *group) {
    if (!list) return 0;
    const size_t g = strlen(group);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        if ((size_t)(e - p) == g && !strncmp(p, group, g)) return 1;
        p = e;
    }
    return 0;
}
static inline int hos_v043_flag(const char *v) { return v && *v && atoi(v) != 0; }

/* The entries the lines ask for, in the table's order, out[] up to max. all: RX_VK_V043's value, groups: RX_VK_V043_GROUPS's (NULL: unset).
   Neither asks: none. is_set(name): whether the environment already has the switch (then it is left out). */
static inline size_t hos_v043_plan(const char *all, const char *groups, int (*is_set)(const char *name), const HosV043Entry **out, size_t max) {
    const int a = hos_v043_flag(all), g = groups && *groups;
    size_t n = 0;
    if (!a && !g) return 0;
    for (size_t i = 0; i < HOS_V043_N && n < max; i++) {
        const HosV043Entry *e = &hos_v043_table[i];
        int take;
        if (g) take = hos_v043_names(groups, e->group);
        else take = e->in_all;
        if (take && !(is_set && is_set(e->name))) out[n++] = e;
    }
    return n;
}
#endif

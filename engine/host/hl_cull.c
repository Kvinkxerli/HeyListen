// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* (HeyListen) The culling group's work item 0x8009bb80 (called by f_800998a0, the job of 0x80083960): a measurement, and the
   place of the cuts that follow it. Lift hooks (nx2/hl_gates.py HL_PROBE_HOOK; the item's own block heads are HL_PROBED_HOOK: in the lift only when HL_PROBES=1, RECRUN2: the shipped lift has no call at 541 heads) on the caller 0x800998a0 (the item's calls, the poll's
   sleeps) and on the item (its block heads); everything below is off unless asked:
     HL_CULL_LOG=<file>  a window of the run (HL_CULL_AT seconds from the start, default 75; HL_CULL_SECS, default 6): every call of the
                         item (thread, host ns at its start, ticks, the element's counts) and every poll sleep (host ns, duration, the
                         thread's CPU cycles over it) written to the file, and a summary by thread in the log
     HL_CULL_PROF=1      with the log: hits of the item's 541 block heads and the ticks until the next head (a call's blocks; the time of a
                         callee goes to the block that called it), in the file as "B <label> <hits> <ticks>" */
#include "hl_host.h"
#include "hl_guest.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { CU_BASE = 4000, CU_ITEM = 4100, CU_BLOCKS = 541, CU_THREADS = 24, CU_EVENTS = 1 << 18 };
HL_PROBE_HOOK(800998a0, "ee0ad582d0132db5,4d0f7cc37da30d22", "8009aae8 8009aad8 8009aaa0 8009aba0 8009ac34 8009ac20 8009ac58 8009a448>80099a00 80099a00 *", 4000);
HL_PROBED_HOOK(8009bb80, "13d1ccce9bbd479c,c51a84d5360780ee", "8009bbdc 8009bbec 8009bc54 8009bc5c 8009bc6c 8009bc74 8009bc84 8009bca0 8009be3c 8009be60 8009beb8 8009becc 8009bfe8 8009c000 8009c224 8009c24c 8009c29c 8009c2b8 8009c2d0 8009c344 8009c380 8009c40c 8009c4a0 8009c538 8009c554 8009c5f8 8009c6b4 8009c6c4 8009c6e8 8009c6f8 8009c718 8009c78c 8009c7bc 8009c7c4 8009c818 8009c840 8009c84c 8009c868 8009c878 8009c888 8009c898 8009c8a8 8009c8b8 8009c968 8009c988 8009c9ac 8009ca30 8009ca88 8009cac4 8009cadc 8009cd1c 8009ce60 8009ce78 8009ce90 8009cea8 8009cec0 8009ced8 8009cef0 8009cf08 8009cf20 8009cf38 8009d2a0 8009d518 8009d528 8009d5b0 8009d5e4 8009d840 8009d8d8 8009da08 8009dab8 8009dac4 8009dacc 8009dbe0 8009dbfc 8009dc80 8009de58 8009de64 8009de6c 8009dfc8 8009dfd0 8009dfdc 8009dfe4 8009dfe8 8009dff4 8009e13c 8009e168 8009e16c 8009e174 8009e1bc 8009e1c8 8009e268 8009e2ac 8009e2b4 8009e2c4 8009e2d8 8009e368 8009e394 8009e3e0 8009e458 8009e494 8009e4fc 8009e510 8009e57c 8009e590 8009e5cc 8009e690 8009e69c 8009e6c0 8009e70c 8009e710 8009e748 8009e774 8009e780 8009e7a0 8009e830 8009e8a4 8009e8dc 8009e930 8009e950 8009e9bc 8009e9d4 8009ea20 8009eae8 8009eaf4 8009eb18 8009eb64 8009eb68 8009eb78 8009eba0 8009ebcc 8009ebd8 8009ebf8 8009ecdc 8009ed6c 8009ee54 8009ee80 8009eecc 8009eed4 8009ef34 8009ef78 8009ef80 8009f040 8009f07c 8009f0b0 8009f118 8009f16c 8009f1ac 8009f33c 8009f39c 8009f3fc 8009f430 8009f434 8009f554 8009f570 8009f780 8009f8a0 8009f8ec 8009f910 8009f95c 8009f9dc 8009f9e0 8009fa0c 8009fa10 8009fa20 8009fa28 8009fa30 8009faac 8009fab8 8009faf0 8009fb08 8009fb1c 8009fbac 8009fbd4 8009fbe0 8009fc74 8009fc78 8009fcc8 8009fce8 8009fd24 8009fd44 8009fe44 8009fe78 8009ffb8 8009ffbc 8009ffd0 8009ffd8 8009ffe4 8009fff8 800a0040 800a0088 800a009c 800a00a4 800a00ac 800a00b4 800a00bc 800a00f4 800a0128 800a015c 800a0190 800a01c4 800a01f8 800a030c 800a0320 800a0330 800a0364 800a039c 800a0434 800a04b8 800a04d4 800a054c 800a0564 800a0584 800a05a4 800a05c0 800a0604 800a063c 800a0694 800a06a0 800a06a4 800a0784 800a0864 800a0904 800a0914 800a0940 800a0a30 800a0a40 800a0a54 800a0d34 800a0d80 800a0d88 800a0dec 800a0e30 800a0e38 800a0fb4 800a1000 800a1008 800a10a4 800a10ac 800a10e8 800a10f0 800a1328 800a1374 800a137c 800a13ec 800a1430 800a1438 800a15b4 800a1600 800a1608 800a16a4 800a16ac 800a16e8 800a16f8 800a17a0 800a185c 800a1864 800a1870 800a1924 800a19b8 800a1a34 800a1a84 800a1a8c 800a1acc 800a1c60 800a1c74 800a1ca4 800a1cb8 800a1ce4 800a1d14 800a1d40 800a1d58 800a1d6c 800a1d80 800a1ebc 800a1ed0 800a1efc 800a2000 800a2038 800a2088 800a20a8 800a20e4 800a2100 800a2250 800a2260 800a2284 800a22b8 800a22dc 800a22f4 800a230c 800a2324 800a233c 800a2354 800a236c 800a23c8 800a23ec 800a25e4 800a25f8 800a261c 800a2700 800a2714 800a2724 800a2800 800a2820 800a2840 800a2844 800a2874 800a2884 800a28a4 800a28c8 800a2910 800a293c 800a2948 800a2978 800a299c 800a29e4 800a29e8 800a29ec 800a2a24 800a2a28 800a2ac8 800a2bd4 800a2ce4 800a2d04 800a2d88 800a2e24 800a2e30 800a2e60 800a2e84 800a2f38 800a2f3c 800a2fc4 800a30cc 800a30d4 800a3154 800a3164 800a328c 800a34dc 800a3678 800a376c 800a384c 800a3a34 800a3c84 800a3d30 800a3d38 800a3d44 800a3e2c 800a3e48 800a3ec0 800a4090 800a4098 800a40cc 800a40d8 800a421c 800a4224 800a4230 800a4238 800a4288 800a42a4 800a42c0 800a4300 800a4334 800a4394 800a43a8 800a43b0 800a44fc 800a4520 800a4524 800a452c 800a4578 800a4584 800a4640 800a4690 800a46ac 800a46f8 800a476c 800a47a4 800a47f0 800a4808 800a4870 800a4884 800a48bc 800a4984 800a4990 800a49b4 800a49fc 800a4a00 800a4a38 800a4a64 800a4a70 800a4a8c 800a4b8c 800a4bb4 800a4c00 800a4c08 800a4c6c 800a4cb0 800a4cb8 800a4d58 800a4d94 800a4dc8 800a4e60 800a4e8c 800a4ea8 800a4ec4 800a4ef0 800a4f24 800a4f94 800a4fc4 800a4fc8 800a4fcc 800a4fd8 800a4fe8 800a4ffc 800a50d8 800a514c 800a5184 800a51d0 800a51ec 800a5254 800a526c 800a52a4 800a5374 800a5380 800a53a4 800a53ec 800a53f0 800a5400 800a5428 800a5454 800a5460 800a5484 800a54b8 800a5564 800a55ec 800a5654 800a5684 800a56a0 800a56bc 800a5850 800a58c4 800a593c 800a5940 800a5a64 800a5a80 800a5c1c 800a5c24 800a5e14 800a5e54 800a5e70 800a5ecc 800a5f48 800a5ff8 800a6004 800a600c 800a611c 800a6138 800a61ac 800a6384 800a6390 800a6398 800a64e8 800a64f0 800a64fc 800a6504 800a6508 800a6514 800a665c 800a6688 800a668c 800a6694 800a66dc 800a66e8 800a6788 800a67cc 800a67d4 800a67e4 800a67f8 800a6888 800a68b4 800a6900 800a6978 800a69b4 800a6a10 800a6a24 800a6a8c 800a6aa0 800a6adc 800a6ba0 800a6bac 800a6bd0 800a6c1c 800a6c20 800a6c58 800a6c84 800a6c90 800a6cb0 800a6d40 800a6db4 800a6df0 800a6e58 800a6e74 800a6ef0 800a6f08 800a6f44 800a700c 800a7018 800a703c 800a7088 800a708c 800a709c 800a70c4 800a70f0 800a70fc 800a711c 800a7200 800a7290 800a7378 800a73a4 800a73f0 800a73f8 800a7458 800a749c 800a74a4 800a7564 800a75a0 800a75d4 800a7640 800a7690 800a76ac 800a76c8 800a7854 800a78bc 800a7948 800a794c 800a7a6c 800a7a88 800a7c88 800a7db0 800a7e04 800a7e28 800a7e74", 4100);
static const uint32_t cu_label[CU_BLOCKS] = {
    0x8009bbdc, 0x8009bbec, 0x8009bc54, 0x8009bc5c, 0x8009bc6c, 0x8009bc74, 0x8009bc84, 0x8009bca0,
    0x8009be3c, 0x8009be60, 0x8009beb8, 0x8009becc, 0x8009bfe8, 0x8009c000, 0x8009c224, 0x8009c24c,
    0x8009c29c, 0x8009c2b8, 0x8009c2d0, 0x8009c344, 0x8009c380, 0x8009c40c, 0x8009c4a0, 0x8009c538,
    0x8009c554, 0x8009c5f8, 0x8009c6b4, 0x8009c6c4, 0x8009c6e8, 0x8009c6f8, 0x8009c718, 0x8009c78c,
    0x8009c7bc, 0x8009c7c4, 0x8009c818, 0x8009c840, 0x8009c84c, 0x8009c868, 0x8009c878, 0x8009c888,
    0x8009c898, 0x8009c8a8, 0x8009c8b8, 0x8009c968, 0x8009c988, 0x8009c9ac, 0x8009ca30, 0x8009ca88,
    0x8009cac4, 0x8009cadc, 0x8009cd1c, 0x8009ce60, 0x8009ce78, 0x8009ce90, 0x8009cea8, 0x8009cec0,
    0x8009ced8, 0x8009cef0, 0x8009cf08, 0x8009cf20, 0x8009cf38, 0x8009d2a0, 0x8009d518, 0x8009d528,
    0x8009d5b0, 0x8009d5e4, 0x8009d840, 0x8009d8d8, 0x8009da08, 0x8009dab8, 0x8009dac4, 0x8009dacc,
    0x8009dbe0, 0x8009dbfc, 0x8009dc80, 0x8009de58, 0x8009de64, 0x8009de6c, 0x8009dfc8, 0x8009dfd0,
    0x8009dfdc, 0x8009dfe4, 0x8009dfe8, 0x8009dff4, 0x8009e13c, 0x8009e168, 0x8009e16c, 0x8009e174,
    0x8009e1bc, 0x8009e1c8, 0x8009e268, 0x8009e2ac, 0x8009e2b4, 0x8009e2c4, 0x8009e2d8, 0x8009e368,
    0x8009e394, 0x8009e3e0, 0x8009e458, 0x8009e494, 0x8009e4fc, 0x8009e510, 0x8009e57c, 0x8009e590,
    0x8009e5cc, 0x8009e690, 0x8009e69c, 0x8009e6c0, 0x8009e70c, 0x8009e710, 0x8009e748, 0x8009e774,
    0x8009e780, 0x8009e7a0, 0x8009e830, 0x8009e8a4, 0x8009e8dc, 0x8009e930, 0x8009e950, 0x8009e9bc,
    0x8009e9d4, 0x8009ea20, 0x8009eae8, 0x8009eaf4, 0x8009eb18, 0x8009eb64, 0x8009eb68, 0x8009eb78,
    0x8009eba0, 0x8009ebcc, 0x8009ebd8, 0x8009ebf8, 0x8009ecdc, 0x8009ed6c, 0x8009ee54, 0x8009ee80,
    0x8009eecc, 0x8009eed4, 0x8009ef34, 0x8009ef78, 0x8009ef80, 0x8009f040, 0x8009f07c, 0x8009f0b0,
    0x8009f118, 0x8009f16c, 0x8009f1ac, 0x8009f33c, 0x8009f39c, 0x8009f3fc, 0x8009f430, 0x8009f434,
    0x8009f554, 0x8009f570, 0x8009f780, 0x8009f8a0, 0x8009f8ec, 0x8009f910, 0x8009f95c, 0x8009f9dc,
    0x8009f9e0, 0x8009fa0c, 0x8009fa10, 0x8009fa20, 0x8009fa28, 0x8009fa30, 0x8009faac, 0x8009fab8,
    0x8009faf0, 0x8009fb08, 0x8009fb1c, 0x8009fbac, 0x8009fbd4, 0x8009fbe0, 0x8009fc74, 0x8009fc78,
    0x8009fcc8, 0x8009fce8, 0x8009fd24, 0x8009fd44, 0x8009fe44, 0x8009fe78, 0x8009ffb8, 0x8009ffbc,
    0x8009ffd0, 0x8009ffd8, 0x8009ffe4, 0x8009fff8, 0x800a0040, 0x800a0088, 0x800a009c, 0x800a00a4,
    0x800a00ac, 0x800a00b4, 0x800a00bc, 0x800a00f4, 0x800a0128, 0x800a015c, 0x800a0190, 0x800a01c4,
    0x800a01f8, 0x800a030c, 0x800a0320, 0x800a0330, 0x800a0364, 0x800a039c, 0x800a0434, 0x800a04b8,
    0x800a04d4, 0x800a054c, 0x800a0564, 0x800a0584, 0x800a05a4, 0x800a05c0, 0x800a0604, 0x800a063c,
    0x800a0694, 0x800a06a0, 0x800a06a4, 0x800a0784, 0x800a0864, 0x800a0904, 0x800a0914, 0x800a0940,
    0x800a0a30, 0x800a0a40, 0x800a0a54, 0x800a0d34, 0x800a0d80, 0x800a0d88, 0x800a0dec, 0x800a0e30,
    0x800a0e38, 0x800a0fb4, 0x800a1000, 0x800a1008, 0x800a10a4, 0x800a10ac, 0x800a10e8, 0x800a10f0,
    0x800a1328, 0x800a1374, 0x800a137c, 0x800a13ec, 0x800a1430, 0x800a1438, 0x800a15b4, 0x800a1600,
    0x800a1608, 0x800a16a4, 0x800a16ac, 0x800a16e8, 0x800a16f8, 0x800a17a0, 0x800a185c, 0x800a1864,
    0x800a1870, 0x800a1924, 0x800a19b8, 0x800a1a34, 0x800a1a84, 0x800a1a8c, 0x800a1acc, 0x800a1c60,
    0x800a1c74, 0x800a1ca4, 0x800a1cb8, 0x800a1ce4, 0x800a1d14, 0x800a1d40, 0x800a1d58, 0x800a1d6c,
    0x800a1d80, 0x800a1ebc, 0x800a1ed0, 0x800a1efc, 0x800a2000, 0x800a2038, 0x800a2088, 0x800a20a8,
    0x800a20e4, 0x800a2100, 0x800a2250, 0x800a2260, 0x800a2284, 0x800a22b8, 0x800a22dc, 0x800a22f4,
    0x800a230c, 0x800a2324, 0x800a233c, 0x800a2354, 0x800a236c, 0x800a23c8, 0x800a23ec, 0x800a25e4,
    0x800a25f8, 0x800a261c, 0x800a2700, 0x800a2714, 0x800a2724, 0x800a2800, 0x800a2820, 0x800a2840,
    0x800a2844, 0x800a2874, 0x800a2884, 0x800a28a4, 0x800a28c8, 0x800a2910, 0x800a293c, 0x800a2948,
    0x800a2978, 0x800a299c, 0x800a29e4, 0x800a29e8, 0x800a29ec, 0x800a2a24, 0x800a2a28, 0x800a2ac8,
    0x800a2bd4, 0x800a2ce4, 0x800a2d04, 0x800a2d88, 0x800a2e24, 0x800a2e30, 0x800a2e60, 0x800a2e84,
    0x800a2f38, 0x800a2f3c, 0x800a2fc4, 0x800a30cc, 0x800a30d4, 0x800a3154, 0x800a3164, 0x800a328c,
    0x800a34dc, 0x800a3678, 0x800a376c, 0x800a384c, 0x800a3a34, 0x800a3c84, 0x800a3d30, 0x800a3d38,
    0x800a3d44, 0x800a3e2c, 0x800a3e48, 0x800a3ec0, 0x800a4090, 0x800a4098, 0x800a40cc, 0x800a40d8,
    0x800a421c, 0x800a4224, 0x800a4230, 0x800a4238, 0x800a4288, 0x800a42a4, 0x800a42c0, 0x800a4300,
    0x800a4334, 0x800a4394, 0x800a43a8, 0x800a43b0, 0x800a44fc, 0x800a4520, 0x800a4524, 0x800a452c,
    0x800a4578, 0x800a4584, 0x800a4640, 0x800a4690, 0x800a46ac, 0x800a46f8, 0x800a476c, 0x800a47a4,
    0x800a47f0, 0x800a4808, 0x800a4870, 0x800a4884, 0x800a48bc, 0x800a4984, 0x800a4990, 0x800a49b4,
    0x800a49fc, 0x800a4a00, 0x800a4a38, 0x800a4a64, 0x800a4a70, 0x800a4a8c, 0x800a4b8c, 0x800a4bb4,
    0x800a4c00, 0x800a4c08, 0x800a4c6c, 0x800a4cb0, 0x800a4cb8, 0x800a4d58, 0x800a4d94, 0x800a4dc8,
    0x800a4e60, 0x800a4e8c, 0x800a4ea8, 0x800a4ec4, 0x800a4ef0, 0x800a4f24, 0x800a4f94, 0x800a4fc4,
    0x800a4fc8, 0x800a4fcc, 0x800a4fd8, 0x800a4fe8, 0x800a4ffc, 0x800a50d8, 0x800a514c, 0x800a5184,
    0x800a51d0, 0x800a51ec, 0x800a5254, 0x800a526c, 0x800a52a4, 0x800a5374, 0x800a5380, 0x800a53a4,
    0x800a53ec, 0x800a53f0, 0x800a5400, 0x800a5428, 0x800a5454, 0x800a5460, 0x800a5484, 0x800a54b8,
    0x800a5564, 0x800a55ec, 0x800a5654, 0x800a5684, 0x800a56a0, 0x800a56bc, 0x800a5850, 0x800a58c4,
    0x800a593c, 0x800a5940, 0x800a5a64, 0x800a5a80, 0x800a5c1c, 0x800a5c24, 0x800a5e14, 0x800a5e54,
    0x800a5e70, 0x800a5ecc, 0x800a5f48, 0x800a5ff8, 0x800a6004, 0x800a600c, 0x800a611c, 0x800a6138,
    0x800a61ac, 0x800a6384, 0x800a6390, 0x800a6398, 0x800a64e8, 0x800a64f0, 0x800a64fc, 0x800a6504,
    0x800a6508, 0x800a6514, 0x800a665c, 0x800a6688, 0x800a668c, 0x800a6694, 0x800a66dc, 0x800a66e8,
    0x800a6788, 0x800a67cc, 0x800a67d4, 0x800a67e4, 0x800a67f8, 0x800a6888, 0x800a68b4, 0x800a6900,
    0x800a6978, 0x800a69b4, 0x800a6a10, 0x800a6a24, 0x800a6a8c, 0x800a6aa0, 0x800a6adc, 0x800a6ba0,
    0x800a6bac, 0x800a6bd0, 0x800a6c1c, 0x800a6c20, 0x800a6c58, 0x800a6c84, 0x800a6c90, 0x800a6cb0,
    0x800a6d40, 0x800a6db4, 0x800a6df0, 0x800a6e58, 0x800a6e74, 0x800a6ef0, 0x800a6f08, 0x800a6f44,
    0x800a700c, 0x800a7018, 0x800a703c, 0x800a7088, 0x800a708c, 0x800a709c, 0x800a70c4, 0x800a70f0,
    0x800a70fc, 0x800a711c, 0x800a7200, 0x800a7290, 0x800a7378, 0x800a73a4, 0x800a73f0, 0x800a73f8,
    0x800a7458, 0x800a749c, 0x800a74a4, 0x800a7564, 0x800a75a0, 0x800a75d4, 0x800a7640, 0x800a7690,
    0x800a76ac, 0x800a76c8, 0x800a7854, 0x800a78bc, 0x800a7948, 0x800a794c, 0x800a7a6c, 0x800a7a88,
    0x800a7c88, 0x800a7db0, 0x800a7e04, 0x800a7e28, 0x800a7e74,
};

typedef struct { int64_t t; uint64_t a; uint32_t b, c; char kind; } CuEv;
typedef struct {
    char name[32];
    uint64_t calls, ticks, polls, poll_ns, poll_cyc;
    uint64_t t0_tsc; int64_t t0_ns; uint32_t ca, cb, open;   /* the call in flight */
    uint64_t p0_cyc; int64_t p0_ns; uint32_t p_open;         /* the poll in flight */
    int prev; uint64_t prev_ts;
    uint64_t *bh, *bt;
    CuEv *ev; uint32_t nev, lost;
} CuT;
static CuT *cu_th[CU_THREADS];
static volatile LONG cu_n;
static _Thread_local CuT *cu_me;
static int cu_state;   /* 0 not read, 1 off, 2 on */
static const char *cu_file;
static int cu_prof;
static int64_t cu_t_start, cu_from, cu_to;
static uint64_t cu_tsc0;
static volatile LONG cu_phase;   /* 0 before the window, 1 inside, 2 dumped */

static void cu_init(void) {
    // (CULL, a measurement) HL_CULL_LOG=<file>: the culling group's window (the calls of the item 0x8009bb80 with their ticks, the 20 us poll sleeps of f_800998a0 with their time and thread CPU cycles, the time of each rx_nvn_invalidate), written once to <file>; unset: nothing is measured
    // (CULL) HL_CULL_AT=<s> (75), HL_CULL_SECS=<s> (6): when the window begins, from the start, and how long it lasts; HL_CULL_PROF=1: the item's blocks counted too
    const char *f = getenv("HL_CULL_LOG");
    if (!f || !f[0]) { cu_state = 1; return; }
    cu_file = f;
    const char *at = getenv("HL_CULL_AT"), *secs = getenv("HL_CULL_SECS");
    cu_prof = getenv("HL_CULL_PROF") && atoi(getenv("HL_CULL_PROF")) == 1;
    cu_t_start = hos_now_ns();
    cu_tsc0 = __builtin_ia32_rdtsc();
    cu_from = cu_t_start + (at ? atoll(at) : 75) * 1000000000LL;
    cu_to = cu_from + (secs ? atoll(secs) : 6) * 1000000000LL;
    cu_state = 2;
}
static volatile LONG cu_epoch, cu_waiters;
static int cu_wake;
typedef BOOL (WINAPI *CuWaitFn)(volatile void *, PVOID, SIZE_T, DWORD);
typedef void (WINAPI *CuWakeFn)(PVOID);
static CuWaitFn cu_wait_fn;   /* (KernelBase's WaitOnAddress / WakeByAddressAll: looked up, so that no import library is needed) */
static CuWakeFn cu_wake_fn;
static DWORD cu_wake_ms = 1;
static _Thread_local LONG cu_snap;
__attribute__((constructor)) static void cu_ctor(void) {
    // (CULL) HL_CULL_WAKE=<0|1> (1; 0 is the old 20 us poll): the culling group's wait for the other jobs' items (f_800998a0 polls its views with a 20 us SleepThread, a yield loop that spends a core) waits on an event instead: every atomic of the item's work wakes it, and it looks again at once; the jobs and what they compute are the same, the waiter only runs sooner. HL_CULL_WAKE_US=<us> (1000): the longest a wait lasts, for a store the wake does not see (rounded up to whole ms)
    const char *w = getenv("HL_CULL_WAKE"), *u = getenv("HL_CULL_WAKE_US");
    cu_wake = !(w && atoi(w) == 0);   /* (on unless HL_CULL_WAKE=0) */
    if (cu_wake) {
        HMODULE kb = GetModuleHandleA("kernelbase.dll");
        cu_wait_fn = kb ? (CuWaitFn)GetProcAddress(kb, "WaitOnAddress") : NULL;
        cu_wake_fn = kb ? (CuWakeFn)GetProcAddress(kb, "WakeByAddressAll") : NULL;
        if (!cu_wait_fn || !cu_wake_fn) cu_wake = 0;
    }
    long us = u ? atol(u) : 1000;
    cu_wake_ms = us < 1000 ? 1 : (DWORD)((us + 999) / 1000);
    if (cu_state == 0) cu_init();
}   /* (the window counts from the start, as the job trace's) */
static CuT *cu_thread(void) {
    if (cu_me) return cu_me;
    CuT *t = (CuT *)calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", hos_thread_name(hos_self()));
    t->ev = (CuEv *)calloc(CU_EVENTS, sizeof(CuEv));
    if (cu_prof) { t->bh = (uint64_t *)calloc(CU_BLOCKS + 1, 8); t->bt = (uint64_t *)calloc(CU_BLOCKS + 1, 8); }
    t->prev = -1;
    const LONG n = InterlockedIncrement(&cu_n) - 1;
    if (n < CU_THREADS) cu_th[n] = t;
    cu_me = t;
    return t;
}
static void cu_dump(void) {
    FILE *fp = fopen(cu_file, "w");
    if (!fp) { hos_log("hl cull: cannot write %s", cu_file); return; }
    const int n = cu_n < CU_THREADS ? (int)cu_n : CU_THREADS;
    fprintf(fp, "# window %lld .. %lld ns from the start (host clock hos_now_ns: start %lld)\n", (long long)(cu_from - cu_t_start),
            (long long)(cu_to - cu_t_start), (long long)cu_t_start);
    fprintf(fp, "# tsc_hz %.0f\n", (double)(__builtin_ia32_rdtsc() - cu_tsc0) * 1e9 / (double)(hos_now_ns() - cu_t_start));
    for (int i = 0; i < n; i++) {
        CuT *t = cu_th[i];
        if (!t) continue;
        const uint32_t ne = t->nev;
        for (uint32_t k = 0; k < ne; k++) {
            const CuEv *e = &t->ev[k];
            fprintf(fp, "%c %d %lld %llu %u %u\n", e->kind, i, (long long)e->t, (unsigned long long)e->a, e->b, e->c);
        }
        fprintf(fp, "T %d %s calls %llu ticks %llu polls %llu poll_ns %llu poll_cyc %llu lost %u\n", i, t->name, (unsigned long long)t->calls,
                (unsigned long long)t->ticks, (unsigned long long)t->polls, (unsigned long long)t->poll_ns, (unsigned long long)t->poll_cyc, t->lost);
        hos_log("hl cull: %s: %llu item calls, %.0f ticks a call; %llu poll sleeps, %.1f us each wall, %.0f cycles each (thread CPU)", t->name,
                (unsigned long long)t->calls, t->calls ? (double)t->ticks / t->calls : 0.0, (unsigned long long)t->polls,
                t->polls ? t->poll_ns / 1e3 / t->polls : 0.0, t->polls ? (double)t->poll_cyc / t->polls : 0.0);
    }
    if (cu_prof)
        for (int b = 0; b <= CU_BLOCKS; b++) {
            uint64_t h = 0, tk = 0;
            for (int i = 0; i < n; i++)
                if (cu_th[i] && cu_th[i]->bh) h += cu_th[i]->bh[b], tk += cu_th[i]->bt[b];
            if (h || tk) fprintf(fp, "B %x %llu %llu\n", b < CU_BLOCKS ? cu_label[b] : 0u, (unsigned long long)h, (unsigned long long)tk);
        }
    fclose(fp);
    hos_log("hl cull: window written to %s", cu_file);
}
/* any head of the caller ends a call that is open */
static void cu_close_call(CuT *t, uint64_t tsc) {
    if (!t->open) return;
    t->open = 0;
    const uint64_t d = tsc - t->t0_tsc;
    t->calls++, t->ticks += d;
    if (t->nev < CU_EVENTS) {
        CuEv *e = &t->ev[t->nev++];
        e->kind = 'C', e->t = t->t0_ns, e->a = d, e->b = t->ca, e->c = t->cb;
    } else t->lost++;
    if (cu_prof) {
        if (t->prev >= 0) t->bt[t->prev] += tsc - t->prev_ts;
        else t->bt[CU_BLOCKS] += tsc - t->prev_ts;
        t->prev = -1;
    }
}
void hl_cull_hit(Ctx *c, unsigned i) {
    if (i < CU_ITEM) {
        const unsigned k0 = i - CU_BASE;
        if (k0 == 9) {   /* after an atomic OR / add of the culling loop: whoever waits looks again */
            if (cu_wake) {
                InterlockedIncrement(&cu_epoch);
                if (cu_waiters) cu_wake_fn((PVOID)&cu_epoch);
            }
            return;
        }
        if (k0 == 8 && cu_wake) cu_snap = cu_epoch;   /* (the scan of the views begins: what changes after this ends the wait) */
    }
    if (cu_state != 2) {
        if (cu_state == 0) cu_init();
        if (cu_state != 2) return;
    }
    const int64_t now = hos_now_ns();
    if (cu_phase == 0) {
        if (now < cu_from) return;
        InterlockedCompareExchange(&cu_phase, 1, 0);
    }
    if (cu_phase != 1) return;
    if (now > cu_to) {
        if (InterlockedCompareExchange(&cu_phase, 2, 1) == 1) cu_dump();
        return;
    }
    CuT *t = cu_thread();
    const uint64_t tsc = __builtin_ia32_rdtsc();
    if (i >= CU_ITEM) {   /* a block head inside the item */
        const unsigned b = i - CU_ITEM;
        if (!cu_prof || !t->open) return;
        if (t->prev >= 0) t->bt[t->prev] += tsc - t->prev_ts;
        else t->bt[CU_BLOCKS] += tsc - t->prev_ts;
        t->bh[b]++;
        t->prev = (int)b, t->prev_ts = tsc;
        return;
    }
    const unsigned k = i - CU_BASE;
    if (k == 7) {   /* the head before the poll's SleepThread */
        ULONG64 cyc = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cyc);
        t->p0_cyc = cyc, t->p0_ns = now, t->p_open = 1;
        return;
    }
    if (k == 8) {   /* the outer loop head: the sleep is over */
        if (t->p_open) {
            ULONG64 cyc = 0;
            QueryThreadCycleTime(GetCurrentThread(), &cyc);
            t->p_open = 0;
            t->polls++, t->poll_ns += now - t->p0_ns, t->poll_cyc += cyc - t->p0_cyc;
            if (t->nev < CU_EVENTS) {
                CuEv *e = &t->ev[t->nev++];
                e->kind = 'P', e->t = t->p0_ns, e->a = now - t->p0_ns, e->b = (uint32_t)(cyc - t->p0_cyc), e->c = 0;
            } else t->lost++;
        }
        return;
    }
    cu_close_call(t, tsc);
    if (k == 0 || k == 4) {   /* a call of the item follows */
        const uint64_t el = k == 0 ? c->x[21] : c->x[28];
        t->open = 1, t->t0_tsc = tsc, t->t0_ns = now, t->ca = 0, t->cb = 0;
        if (hl_game_ok(el, 56)) t->ca = G32(el + 48), t->cb = G32(el + 52);
        t->prev = -2, t->prev_ts = tsc;
    }
}

/* the head before the poll's SleepThread (the jump of the hook: 1 = the clock read and the 20 us sleep are skipped, the loop goes on at its head) */
int hl_cull_jump(Ctx *c, unsigned i) {
    hl_cull_hit(c, i);
    if (!cu_wake) return 0;
    LONG snap = cu_snap;
    const int away = hos_vcore_away();
    if (cu_epoch != snap) {   /* (a store since the scan began: look again at once, after the yield the 20 us sleep gave the other threads of the core) */
        SwitchToThread();
        if (away) hos_vcore_back();
        return 1;
    }
    InterlockedIncrement(&cu_waiters);
    HOS_JT(JT_SLEEP_B, 20000, 0x8009a478);
    cu_wait_fn(&cu_epoch, &snap, sizeof snap, cu_wake_ms);
    HOS_JT(JT_SLEEP_E, 20000, 0x8009a478);
    InterlockedDecrement(&cu_waiters);
    if (away) hos_vcore_back();
    return 1;
}

/* rx_nvn_invalidate's time (host/rx_backend.c: the guest's read of a GPU-written block; the culling results' 0x3980 bytes wait for the order thread's recording and the GPU's copy there) */
void hl_cull_inval(uint64_t size, int64_t t0, int64_t t1) {
    if (cu_state != 2 || cu_phase != 1 || t0 < cu_from || t0 > cu_to) return;
    CuT *t = cu_thread();
    if (t->nev < CU_EVENTS) {
        CuEv *e = &t->ev[t->nev++];
        e->kind = 'I', e->t = t0, e->a = (uint64_t)(t1 - t0), e->b = (uint32_t)size, e->c = 0;
    } else t->lost++;
}

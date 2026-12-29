// Display refresh rate queries and vertical blank wait (POCKETNT_REFRESH_RATE).
// link: kernelbase.dll win32u.dll
#include "test.h"

typedef struct { u32 adapter, luid[2], sources, precise; } Adapter;
typedef struct { u32 count; Adapter* list; } Adapters;
typedef struct { u32 adapter, source; void* modes; u32 count; } ModeList;
typedef struct { u32 adapter, device, source; } WaitVBlank;

IMPORT HANDLE NtUserGetDC(HANDLE);
IMPORT i32 NtGdiGetDeviceCaps(HANDLE, i32);
IMPORT i32 NtUserEnumDisplaySettings(void*, u32, void*, u32);
IMPORT u32 NtGdiDdDDIEnumAdapters2(Adapters*);
IMPORT u32 NtGdiDdDDIGetDisplayModeList(ModeList*);
IMPORT u32 NtGdiDdDDIWaitForVerticalBlankEvent(WaitVBlank*);
IMPORT u32 NtUserQueryDisplayConfig(u32, u32*, void*, u32*, void*, u32*, u64);

_Static_assert(__builtin_offsetof(ModeList, modes) == 8 && __builtin_offsetof(ModeList, count) == 0x10, "ModeList layout");

void start(void) {
    HANDLE dc = NtUserGetDC(0);
    i32 caps = NtGdiGetDeviceCaps(dc, 116);  // VREFRESH
    say("caps: %d\n", caps);

    u8 dm[0xDC];
    memset(dm, 0, sizeof dm);
    *(u16*)(dm + 0x44) = sizeof dm;  // dmSize
    i32 es = NtUserEnumDisplaySettings(0, (u32)-1, dm, 0);
    say("settings: %d (status %x)\n", (i32)*(u32*)(dm + 0xB8), (u32)es);

    Adapter adapters[4];
    Adapters a = {4, adapters};
    u32 s = NtGdiDdDDIEnumAdapters2(&a);
    if (s || a.count == 0) {
        say("adapters failed: %x (%d)\n", s, (i32)a.count);
        ExitProcess(1);
    }

    u32 mode[11];
    memset(mode, 0, sizeof mode);
    ModeList ml = {adapters[0].adapter, 0, mode, 1};
    s = NtGdiDdDDIGetDisplayModeList(&ml);
    say("mode: %d (%d/%d, status %x)\n", (i32)mode[3], (i32)mode[4], (i32)mode[5], s);

    u32 path[18];
    u32 qmodes[32];
    memset(path, 0, sizeof path);
    memset(qmodes, 0, sizeof qmodes);
    u32 np = 1, nm = 2;
    s = NtUserQueryDisplayConfig(2 /* QDC_ONLY_ACTIVE_PATHS */, &np, path, &nm, qmodes, 0, 0);
    say("config: path %d/%d, signal %d/%d (status %x)\n", (i32)path[12], (i32)path[13], (i32)qmodes[24], (i32)qmodes[25], s);

    WaitVBlank vb = {adapters[0].adapter, 0, 0};
    u32 t0 = GetTickCount();
    u32 vs = 0;
    for (int i = 0; i < 6; ++i) {
        vs = NtGdiDdDDIWaitForVerticalBlankEvent(&vb);
        if (vs) break;
    }
    u32 elapsed = GetTickCount() - t0;
    say("vblank: %s (status %x)\n", (!vs && elapsed >= 15 && elapsed < 2000) ? "ok" : "bad", vs);

    ExitProcess(0);
}

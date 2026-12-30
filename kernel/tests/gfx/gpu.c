// The Direct3D driver for the phone's GPU (driver/umd, driver/gpu), and WARP beside it. First what is drawn into textures
// that have only alpha, which are red ones on a GPU without VK_KHR_maintenance5. Then two programs, a 64-bit and a 32-bit one
// (tests/arm32/gpu32.c, the same source), with textures that both have: each has to see what the other has drawn, whether its view
// stays bound or not, and whichever of the two draws with the GPU. All numbers are such that no rounding shows.
//   gpu.exe PROGRAM    the test; PROGRAM is the other one
// link: d3d11.dll D3DCompiler_47.dll kernelbase.dll ntdll.dll win32u.dll
#include "../src/test.h"

typedef __SIZE_TYPE__ word;
typedef struct { u32 size; u16 *reserved, *desktop, *title; u32 x[8]; u16 show, cb; void* r2; HANDLE in, out, err; } Startup;
typedef struct { HANDLE process, thread; u32 pid, tid; } ProcessInfo;
IMPORT int CreateProcessW(const u16*, u16*, void*, void*, int, u32, void*, const u16*, Startup*, ProcessInfo*);
IMPORT u16* GetCommandLineW(void);
IMPORT HANDLE CreateEventW(void*, int, int, const u16*);
IMPORT int SetEvent(HANDLE);
IMPORT u32 WaitForSingleObject(HANDLE, u32);
IMPORT int CloseHandle(HANDLE);
IMPORT HANDLE GetModuleHandleW(const u16*);
IMPORT void* VirtualAlloc(void*, word, u32, u32);
IMPORT u32 NtGdiDdDDIEscape(const void*);

typedef i32 HR;
IMPORT HR D3D11CreateDevice(void*, u32 type, HANDLE, u32 flags, const u32*, u32, u32 sdk, void** device, u32* level, void** context);
IMPORT HR D3DCompile(const void*, word, const char*, const void*, void*, const char* entry, const char* target, u32, u32, void** code, void** errors);
typedef struct { u32 w, h, mips, layers, format, samples, quality, usage, bind, cpu, misc; } TextureDesc;
typedef struct { u32 bytes, usage, bind, cpu, misc, stride; } BufferDesc;
typedef struct { u32 enable, src, dst, op, src_alpha, dst_alpha, op_alpha; u8 mask; } Blend;
typedef struct { u32 coverage, independent; Blend target[8]; } BlendDesc;
typedef struct { void* data; u32 row, slice; } Mapped;
typedef struct { float x, y, w, h, near, far; } Viewport;

// The number of a method is its place in the interface of d3d11.h and dxgi.h.
#define CALL(object, number) (*(void***)(object))[number]
#define HRESULT_OF(object, number, types, ...) ((HR(*)types)CALL(object, number))(object, ##__VA_ARGS__)
#define VOID_OF(object, number, types, ...) ((void(*)types)CALL(object, number))(object, ##__VA_ARGS__)
static const GUID kResource = {0x035F3AB4, 0x482E, 0x4E50, {0xB4, 0x1F, 0x8A, 0x7F, 0x8B, 0xD8, 0x96, 0x0B}};    // IDXGIResource
static const GUID kKeyedMutex = {0x9D8E1289, 0xD7B3, 0x465F, {0x81, 0x26, 0x25, 0x0E, 0x34, 0x9A, 0xF8, 0x5D}};  // IDXGIKeyedMutex
static const GUID kTexture = {0x6F15AAF2, 0xD208, 0x4E89, {0x9A, 0xB4, 0x48, 0x95, 0x35, 0xD3, 0x4F, 0x9C}};     // ID3D11Texture2D
enum { RGBA = 28, A8 = 65, BGRA = 87, SEEN = 8, TARGET = 0x20, UAV = 0x80, SHARED = 2, KEYED = 0x100 };

static void *d, *c, *constants, *vs, *flat, *copy, *compute, *none;
static const char kCode[] =
    "cbuffer K : register(b0) { float4 k; }; Texture2D t : register(t0); RWTexture2D<unorm float4> u : register(u0);\n"
    "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(float2((i << 1) & 2, i & 2) * float2(2, -2) + float2(-1, 1), 0, 1); }\n"
    "float4 flat() : SV_Target { return k; }\n"
    "float4 copy(float4 p : SV_Position) : SV_Target { return t.Load(int3(p.xy, 0)); }\n"
    "[numthreads(8, 8, 1)] void compute(uint2 i : SV_DispatchThreadID) { u[i] = k; }\n";

static void check(const char* what, HR e) {
    if (e >= 0) return;
    say("%s: %x\n", what, e);
    ExitProcess(1);
}
static void* shader(const char* entry, const char* target, int create) {
    void *code = 0, *errors = 0, *s = 0;
    check(entry, D3DCompile(kCode, sizeof kCode - 1, 0, 0, 0, entry, target, 0, 0, &code, &errors));
    const void* at = ((void* (*)(void*))CALL(code, 3))(code);
    word size = ((word(*)(void*))CALL(code, 4))(code);
    check(entry, HRESULT_OF(d, create, (void*, const void*, word, void*, void**), at, size, 0, &s));
    return s;
}
static const char* start_device(void) {
    u32 level;
    check("no device", D3D11CreateDevice(0, 1, 0, 0x20, 0, 0, 7, &d, &level, &c));
    if (level < 0xB000) say("the device has only level %x\n", level);
    vs = shader("vs", "vs_4_0", 12), flat = shader("flat", "ps_4_0", 15), copy = shader("copy", "ps_4_0", 15), compute = shader("compute", "cs_5_0", 18);
    BufferDesc b = {16, 0, 4};
    check("no buffer", HRESULT_OF(d, 3, (void*, const BufferDesc*, const void*, void**), &b, 0, &constants));
    VOID_OF(c, 11, (void*, void*, void*, u32), vs, 0, 0);
    VOID_OF(c, 16, (void*, u32, u32, void**), 0, 1, &constants);
    VOID_OF(c, 71, (void*, u32, u32, void**), 0, 1, &constants);
    VOID_OF(c, 24, (void*, u32), 4);
    return GetModuleHandleW(L"d3d10warp.dll") ? "WARP" : "the GPU";
}
static void* texture(u32 format, u32 bind, u32 misc) {
    TextureDesc t = {8, 8, 1, 1, format, 1, 0, 0, bind, 0, misc};
    void* p = 0;
    check("no texture", HRESULT_OF(d, 5, (void*, const TextureDesc*, const void*, void**), &t, 0, &p));
    return p;
}
static void* view(int create, void* of) {  // 7: to read, 8: a UAV, 9: a render target
    void* v = 0;
    check("no view", HRESULT_OF(d, create, (void*, void*, const void*, void**), of, 0, &v));
    return v;
}
static u32 pixel(void* t, u32 format) {
    TextureDesc s = {8, 8, 1, 1, format, 1, 0, 3, 0, 0x20000, 0};
    void* p = 0;
    Mapped m = {0};
    check("no staging texture", HRESULT_OF(d, 5, (void*, const TextureDesc*, const void*, void**), &s, 0, &p));
    VOID_OF(c, 47, (void*, void*, void*), p, t);
    check("not mapped", HRESULT_OF(c, 14, (void*, void*, u32, u32, u32, Mapped*), p, 0, 1, 0, &m));
    const u8* at = (const u8*)m.data + 3 * m.row + 3 * (format == A8 ? 1 : 4);
    u32 v = format == A8 ? *at : *(const u32*)at;
    VOID_OF(c, 15, (void*, void*, u32), p, 0);
    HRESULT_OF(p, 2, (void*));
    return v;
}
static void set_color(float r, float g, float b, float a) {
    float k[4] = {r, g, b, a};
    VOID_OF(c, 48, (void*, void*, u32, const void*, const void*, u32, u32), constants, 0, 0, k, 0, 0);
}
static void draw(void* target, void* with) {
    Viewport p = {0, 0, 8, 8, 0, 1};
    VOID_OF(c, 44, (void*, u32, const Viewport*), 1, &p);
    VOID_OF(c, 33, (void*, u32, void**, void*), 1, &target, 0);
    VOID_OF(c, 9, (void*, void*, void*, u32), with, 0, 0);
    VOID_OF(c, 13, (void*, u32, u32), 3, 0);
}
static void clear(void* target, float r, float g, float b, float a) {
    float k[4] = {r, g, b, a};
    VOID_OF(c, 50, (void*, void*, const float*), target, k);
}

// ---- only alpha ----

static void *alpha, *alpha_seen, *target, *shown;
static void alpha_is(const char* what) {
    VOID_OF(c, 35, (void*, void*, const float*, u32), 0, 0, ~0u);
    VOID_OF(c, 33, (void*, u32, void**, void*), 1, &target, 0);
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &alpha_seen);
    draw(target, copy);
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &none);
    say("  %s: %x, a shader reads %x\n", what, pixel(alpha, A8), pixel(shown, RGBA));
}
static void blended(const char* what, Blend b, float a) {
    BlendDesc desc = {0, 0, {b}};
    void* state = 0;
    static const float constant[4] = {1, 1, 1, .4f};
    check("no blend state", HRESULT_OF(d, 20, (void*, const BlendDesc*, void**), &desc, &state));
    void* to = view(9, alpha);
    clear(to, 1, 1, 1, .2f);
    VOID_OF(c, 35, (void*, void*, const float*, u32), state, constant, ~0u);
    set_color(1, 0, 1, a);
    draw(to, flat);
    alpha_is(what);
}
static void only_alpha(void) {
    shown = texture(RGBA, TARGET, 0), target = view(9, shown);
    alpha = texture(A8, SEEN | TARGET | UAV, 0), alpha_seen = view(7, alpha);
    void *to = view(9, alpha), *any = view(8, alpha);
    clear(to, .2f, .4f, .6f, .8f), alpha_is("cleared, cc");
    set_color(.2f, .4f, .6f, .4f), draw(to, flat), alpha_is("drawn, 66");
    blended("added to .2, 99", (Blend){1, 1, 1, 1, 2, 2, 1, 15}, .4f);
    blended("over .2, ff", (Blend){1, 2, 6, 1, 2, 6, 1, 15}, 1);
    blended("times the target's .2, 33", (Blend){1, 1, 1, 1, 7, 1, 1, 15}, 1);
    blended("times the constant's .4, 66", (Blend){1, 1, 1, 1, 14, 1, 1, 15}, 1);
    blended("only alpha written, 99", (Blend){0, 2, 1, 1, 2, 1, 1, 8}, .6f);
    blended("all but alpha written, 33", (Blend){0, 2, 1, 1, 2, 1, 1, 7}, .6f);
    VOID_OF(c, 33, (void*, u32, void**, void*), 0, 0, 0);
    static const float k[4] = {.2f, .4f, .6f, .8f};
    VOID_OF(c, 52, (void*, void*, const float*), any, k), alpha_is("a view for any order cleared, cc");
    set_color(.2f, .4f, .6f, .4f);
    VOID_OF(c, 33, (void*, u32, void**, void*), 0, 0, 0);
    VOID_OF(c, 69, (void*, void*, void*, u32), compute, 0, 0);
    VOID_OF(c, 68, (void*, u32, u32, void**, const u32*), 0, 1, &any, 0);
    VOID_OF(c, 41, (void*, u32, u32, u32), 1, 1, 1);
    VOID_OF(c, 68, (void*, u32, u32, void**, const u32*), 0, 1, &none, 0);
    alpha_is("written by a compute shader, 66");
}

// ---- shared ----

enum { ROUNDS = 6 };
static HANDLE go, done;
static const char* const kNames[] = {"red", "green", "blue", "white", "yellow", "cyan"};
static u32 color(int i) { return 0xFF000000 | (i == 0 || i == 3 || i == 4 ? 0xFF0000 : 0) | (i == 1 || i > 2 ? 0xFF00 : 0) | (i == 2 || i == 3 || i == 5 ? 0xFF : 0); }
static void paint(void* to, int i, int by_shader) {
    u32 v = color(i);
    float r = (v >> 16 & 255) / 255, g = (v >> 8 & 255) / 255, b = (v & 255) / 255;
    if (!by_shader) return clear(to, r, g, b, 1);
    set_color(r, g, b, 1), draw(to, flat);
}
static void flush(void) { VOID_OF(c, 111, (void*)); }
static void acquire(void* mutex, u64 key) { check("not acquired", HRESULT_OF(mutex, 8, (void*, u64, u32), key, 10000)); }
static void release(void* mutex, u64 key) { check("not released", HRESULT_OF(mutex, 9, (void*, u64), key)); }

static void answer(int ok) {
    if (!ok) say("the other program does not answer\n"), ExitProcess(1);
}
// Without a mutex nothing says when WARP is done with a flush, so the maker reads the pixel first: then it is.
static void make(const u16* other) {
    static u16 line[200];
    void *plain = texture(BGRA, SEEN | TARGET, SHARED), *keyed = texture(BGRA, SEEN | TARGET, KEYED), *of[2] = {plain, keyed}, *mutex;
    void *to = view(9, plain), *to_keyed = view(9, keyed);
    check("no mutex", HRESULT_OF(keyed, 0, (void*, const GUID*, void**), &kKeyedMutex, &mutex));
    int n = 0;
    while (other[n]) line[n] = other[n], ++n;
    for (int k = 0; k < 2; ++k) {
        void* r;
        HANDLE h;
        check("no resource", HRESULT_OF(of[k], 0, (void*, const GUID*, void**), &kResource, &r));
        check("no handle", HRESULT_OF(r, 8, (void*, HANDLE*), &h));
        line[n++] = ' ', line[n++] = '#';
        for (int i = 28; i >= 0; i -= 4) line[n++] = L"0123456789abcdef"[(u32)(word)h >> i & 15];
    }
    line[n] = 0;
    acquire(mutex, 0);
    Startup su = {sizeof su};
    ProcessInfo pi = {0};
    if (!CreateProcessW(0, line, 0, 0, 1, 0, 0, 0, &su, &pi)) say("no second program: %d\n", GetLastError()), ExitProcess(1);
    for (int i = 0; i < ROUNDS; ++i) {
        paint(to, i, i & 1), flush(), pixel(plain, BGRA);
        SetEvent(go);
        answer(!WaitForSingleObject(done, 20000));
    }
    // The other way: the maker of the texture sees what the other program draws into it.
    void *mine = texture(BGRA, TARGET, 0), *to_mine = view(9, mine), *seen = view(7, plain);
    VOID_OF(c, 33, (void*, u32, void**, void*), 0, 0, 0);
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &seen);
    for (int i = 0; i < 3; ++i) {
        SetEvent(go);
        answer(!WaitForSingleObject(done, 20000));
        draw(to_mine, copy);
        say("  the other draws %s, its maker sees it: %s\n", kNames[i], pixel(mine, BGRA) == color(i) ? "yes" : "NO");
    }
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &none);
    // With a mutex there is nothing else to wait for.
    for (int i = 0; i < 3; ++i) {
        paint(to_keyed, i, 1);
        release(mutex, 1), acquire(mutex, 2);
        say("  behind a mutex: the other has answered with %s: %s\n", kNames[i + 3], pixel(keyed, BGRA) == color(i + 3) ? "yes" : "NO");
    }
    release(mutex, 0);
    SetEvent(go);
    if (WaitForSingleObject(pi.process, 20000)) say("the other program does not end\n");
}
static void look(u32 shared, u32 keyed) {
    say("  the other program draws with %s\n", start_device());
    void *t, *k, *mutex, *mine = texture(BGRA, TARGET, 0), *to = view(9, mine);
    check("not opened", HRESULT_OF(d, 28, (void*, HANDLE, const GUID*, void**), (HANDLE)(word)shared, &kTexture, &t));
    check("not opened", HRESULT_OF(d, 28, (void*, HANDLE, const GUID*, void**), (HANDLE)(word)keyed, &kTexture, &k));
    check("no mutex", HRESULT_OF(k, 0, (void*, const GUID*, void**), &kKeyedMutex, &mutex));
    void *seen = view(7, t), *into = view(9, t), *into_keyed = view(9, k);
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &seen);
    for (int i = 0; i < ROUNDS; ++i) {
        answer(!WaitForSingleObject(go, 20000));
        if (i == 2 || i == 3) VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &none), VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &seen);
        if (i < 4) draw(to, copy);
        say("  %s, %s: %s\n", kNames[i], i < 2 ? "the view stays bound" : i < 4 ? "the view is bound again" : "copied",
            pixel(i < 4 ? mine : t, BGRA) == color(i) ? "seen" : "NOT SEEN");
        SetEvent(done);
    }
    VOID_OF(c, 8, (void*, u32, u32, void**), 0, 1, &none);
    for (int i = 0; i < 3; ++i) {
        answer(!WaitForSingleObject(go, 20000));
        paint(into, i, i & 1), flush(), pixel(t, BGRA);
        SetEvent(done);
    }
    for (int i = 0; i < 3; ++i) {
        acquire(mutex, 1);
        say("  behind a mutex: %s: %s\n", kNames[i], pixel(k, BGRA) == color(i) ? "seen" : "NOT SEEN");
        paint(into_keyed, i + 3, 1);
        release(mutex, 2);
    }
    // WARP's threads still draw. A process that ends without them waits for them for ever, as DllMain of d3d10warp.dll does.
    answer(!WaitForSingleObject(go, 20000));
}

// The kernel copies pictures for 32-bit programs (gpu::Escape::Copy). It must not take a range that is not all the program's.
static u32 copied(void* to, const void* from, u32 bytes) {
    u64 args[2] = {(word)to, (word)from};
    struct { u32 magic, op, a, b; u64 p; u32 link, pad; } e = {0x47544E50, 7, bytes, 0, (word)args, 0, 0};
    struct { u32 adapter, device, type, flags; void* data; u32 size, context; } k = {0x40000080, 0, 0, 0, &e, sizeof e, 0};
    u32 s = 0xC000000D;
    for (e.link = 1; e.link < 4 && s == 0xC000000D; ++e.link) s = NtGdiDdDDIEscape(&k);
    return s;
}
static void ranges(void) {
    u8 *a = VirtualAlloc(0, 0x20000, 0x2000, 4), *b = VirtualAlloc(0, 0x20000, 0x3000, 4);
    VirtualAlloc(a, 0x10000, 0x1000, 4);  // the second half is only reserved
    memset(a, 7, 0x10000);
    say("  the kernel copies 64 KB: %x, %d", copied(b, a, 0x10000), b[0xFFFF]);
    say("; one byte more than there is: %x", copied(b, a, 0x10001));
    say("; to where that is too much: %x", copied(a, b, 0x10001));
    say("; to an end beyond all memory: %x\n", copied(b, a, 0xFFFFFFFF));
}

void start(void) {
    const u16* line = GetCommandLineW();
    u32 h[2] = {0}, n = 0;
    while (*line && *line != ' ') ++line;
    while (*line == ' ') ++line;
    const u16* other = line;
    for (; *line && n < 2; ++line)
        if (*line == '#') {
            for (++line; *line && *line != ' '; ++line) h[n] = h[n] * 16 + (*line <= '9' ? *line - '0' : *line - 'a' + 10);
            ++n;
            if (!*line) break;
        }
    go = CreateEventW(0, 0, 0, L"gpu-test-go"), done = CreateEventW(0, 0, 0, L"gpu-test-done");
    if (n == 2) look(h[0], h[1]), ExitProcess(0);
    const char* by = start_device();
    say("drawn by %s\n", by);
    only_alpha();
    if (by[0] == 't') ranges();
    make(other);
    ExitProcess(0);
}

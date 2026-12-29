// What the compiler and <vector> want of a C++ runtime, so that pntd3d.dll needs only kernelbase.dll and ntdll.dll. The
// phone has no kernel32.dll, which the usual runtime is linked with.
#include <stdarg.h>
#include <windows.h>

extern "C" {
__declspec(dllimport) int _vsnprintf(char*, size_t, const char*, va_list);  // ntdll.dll
int vsnprintf(char* to, size_t size, const char* f, va_list a) {
    int n = _vsnprintf(to, size, f, a);
    if (size) to[size - 1] = 0;
    return n;
}
#if defined(_MSC_VER) || defined(_M_ARM)
int _fltused = 1;
int __stdio_common_vsprintf(unsigned long long, char* to, size_t size, const char* f, void*, va_list a) {
    int n = _vsnprintf(to, size, f, a);
    if (size) to[size - 1] = 0;
    return n;
}
void __cdecl _invoke_watson(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    for (;;) __debugbreak();
}
#if defined(__arm__) || defined(_M_ARM)
__attribute__((naked)) void __rt_udiv() {
    // Windows ARM32 ABI: r0 = divisor, r1 = dividend -> r0 = quotient, r1 = remainder.
    asm("cbz  r0, 1f\n"
        "udiv r2, r1, r0\n"
        "mls  r1, r2, r0, r1\n"
        "mov  r0, r2\n"
        "bx   lr\n"
        "1:\n"
        "movs r0, #0\n"
        "movs r1, #0\n"
        "bx   lr\n");
}
#endif
#endif
BOOL WINAPI DllMain(HINSTANCE, DWORD, void*) { return TRUE; }
}

static void* allocate(size_t n) {
    void* p = HeapAlloc(GetProcessHeap(), 0, n);
    if (!p) __debugbreak();
    return p;
}
void* operator new(size_t n) { return allocate(n); }
void* operator new[](size_t n) { return allocate(n); }
void operator delete(void* p) noexcept { if (p) HeapFree(GetProcessHeap(), 0, p); }
void operator delete[](void* p) noexcept { if (p) HeapFree(GetProcessHeap(), 0, p); }
void operator delete(void* p, size_t) noexcept { if (p) HeapFree(GetProcessHeap(), 0, p); }

#if defined(_LIBCPP_VERSION)
namespace std { inline namespace __1 {
[[noreturn]] void __libcpp_verbose_abort(const char*, ...) noexcept { for (;;) __debugbreak(); }
} }
#else
namespace stdext { class exception; }
namespace std {
void (*_Raise_handler)(const stdext::exception&) = nullptr;
[[noreturn]] void _Xlength_error(const char*) { for (;;) __debugbreak(); }
[[noreturn]] void _Xout_of_range(const char*) { for (;;) __debugbreak(); }
[[noreturn]] void _Xbad_alloc() { for (;;) __debugbreak(); }
}
#endif

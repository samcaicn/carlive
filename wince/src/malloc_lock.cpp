// malloc_lock.cpp —— R40 堆锁 + R42 CRT(_REENT) 锁
//
// ===================================================================
// 【R40 假设：newlib malloc 非线程安全】
// CeGCC 工具链基于 newlib，newlib 的 malloc/free 默认非线程安全
// （需 __malloc_lock / __malloc_unlock 钩子）。多线程并发 new/delete
// （std::string / std::vector 内部全走这条路径）损坏 newlib 堆。
// → 重载全局 operator new/delete + 提供锁钩子，递归 CS 串行化堆分配。
//   实测 test27（仅此修复）仍 3/3 崩，假设被削弱但未完全排除。
//
// 【R42 假设：newlib 共享 _REENT（本轮回填）】
// test27 三连崩死亡窗口高度一致：Disc:scanDone → WM:preDiscLog →
// 主线程一条 Log 写完即死；每次死亡都紧跟「两条线程交错 Log」
// （Log 内部走 _snprintf/_vsnprintf）。newlib 所有 CreateThread 线程
// **共享同一个 _REENT（重入结构）**——并发 vsnprintf/snprintf/sscanf
// 会踩坏共享 stdio/reent 状态 → 之后任意点崩。这与 R38 死在 Log:cs、
// test26（crash.log 写最少反而活得最久）、R13 单线程绝不崩全部吻合。
// → 用 ld --wrap 把本工程实际用到的全部 C 格式化/解析函数
//   （snprintf/_snprintf/vsnprintf/_vsnprintf/sscanf）包进一把全局
//   CRT 锁，彻底串行化对共享 _REENT 的访问。
//
// 锁序（全工程统一，无环）：{g_csLog/g_csFile 日志锁} → g_crtCs → g_heapCs
//   · Log()/CrashSetStage 持日志锁后调 _vsnprintf → 进 g_crtCs；
//   · net 探测裸调 snprintf/sscanf → 只进 g_crtCs；
//   · 任何路径的 malloc/free → 只进 g_heapCs。
// g_crtCs 持有期间调 __real_vsnprintf 内部可能 malloc → g_heapCs，
// 方向一致，不会死锁。
// ===================================================================
#include <windows.h>
#include <cstdlib>
#include <cstddef>
#include <cstdarg>

static CRITICAL_SECTION g_heapCs;
static CRITICAL_SECTION g_crtCs;
static volatile LONG g_locksInit = 0;

extern "C" void InitHeapLock() {
    if (InterlockedCompareExchange(&g_locksInit, 1, 0) == 0) {
        InitializeCriticalSection(&g_heapCs);
        InitializeCriticalSection(&g_crtCs);
    }
}

static void ensureInit() {
    if (g_locksInit == 0) InitHeapLock();
}

// ------------------------------------------------------------------
// R40：newlib malloc 锁钩子 + 全局 operator new/delete（TLTP_MALLOC_LOCK）
// ------------------------------------------------------------------
#ifdef TLTP_MALLOC_LOCK

extern "C" void __malloc_lock(void*)   { ensureInit(); EnterCriticalSection(&g_heapCs); }
extern "C" void __malloc_unlock(void*) { LeaveCriticalSection(&g_heapCs); }
extern "C" void _malloc_lock(void*)    { ensureInit(); EnterCriticalSection(&g_heapCs); }
extern "C" void _malloc_unlock(void*)  { LeaveCriticalSection(&g_heapCs); }

void* operator new(std::size_t n) {
    ensureInit(); EnterCriticalSection(&g_heapCs);
    void* p = malloc(n ? n : 1);
    if (!p) p = malloc(1);   // 极端兜底：车机可用内存 ~133MB，OOM 几乎不发生；保证非 NULL
    LeaveCriticalSection(&g_heapCs);
    return p;
}
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete(void* p) {
    if (p) { ensureInit(); EnterCriticalSection(&g_heapCs); free(p); LeaveCriticalSection(&g_heapCs); }
}
void operator delete[](void* p) { operator delete(p); }

#endif // TLTP_MALLOC_LOCK

// ------------------------------------------------------------------
// R42：newlib 共享 _REENT 串行化（TLTP_CRT_LOCK，配合 ld --wrap）
// ------------------------------------------------------------------
#ifdef TLTP_CRT_LOCK

extern "C" void TltpCrtLock()  { ensureInit(); EnterCriticalSection(&g_crtCs); }
extern "C" void TltpCrtUnlock() { LeaveCriticalSection(&g_crtCs); }

// ld --wrap 提供 __real_* 符号（指向 newlib 真身）。只依赖 vsnprintf /
// vsscanf 两个 C99 标准真身——无论本工程调用的是带下划线还是不带下划线
// 的变体，都被 wrap 重定向到这两个标准真身，统一串行，避免猜符号名。
extern "C" int __real_vsnprintf(char*, size_t, const char*, va_list);
extern "C" int __real_vsscanf(const char*, const char*, va_list);

extern "C" int __wrap_vsnprintf(char* s, size_t n, const char* f, va_list ap) {
    TltpCrtLock(); int r = __real_vsnprintf(s, n, f, ap); TltpCrtUnlock(); return r;
}
extern "C" int __wrap__vsnprintf(char* s, size_t n, const char* f, va_list ap) {
    TltpCrtLock(); int r = __real_vsnprintf(s, n, f, ap); TltpCrtUnlock(); return r;
}
extern "C" int __wrap_snprintf(char* s, size_t n, const char* f, ...) {
    va_list ap; va_start(ap, f);
    TltpCrtLock(); int r = __real_vsnprintf(s, n, f, ap); TltpCrtUnlock();
    va_end(ap); return r;
}
extern "C" int __wrap__snprintf(char* s, size_t n, const char* f, ...) {
    va_list ap; va_start(ap, f);
    TltpCrtLock(); int r = __real_vsnprintf(s, n, f, ap); TltpCrtUnlock();
    va_end(ap); return r;
}
extern "C" int __wrap_sscanf(const char* s, const char* f, ...) {
    va_list ap; va_start(ap, f);
    TltpCrtLock(); int r = __real_vsscanf(s, f, ap); TltpCrtUnlock();
    va_end(ap); return r;
}

#endif // TLTP_CRT_LOCK

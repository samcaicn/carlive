// main.cpp - tuptup.top 车机端入口（ARM WinCE 6.0）
// 关键修复：主(GUI)线程**永远**跑消息泵（GetMessage），窗口才能正常绘制/响应；
// 网络发现/连接/收帧/心跳全部在后台线程，避免“启动卡死”（窗口创建后无消息循环→不刷新、点不动）。
// 零配置：手机 App 启动后 UDP 广播自身 IP，本端监听自动连接；USB 共享网络下通过
// 主动探测（本机接口网关推导 + 子网 8686 端口扫描）发现手机，不写死任何地址。
#include "net.h"
#include "renderer.h"
#include "decoder.h"
#include "log.h"
#include "thread.h"
#include "crashlog.h"

#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <string.h>   // R28：WToACharBuf 与 Log 的窄字符缓冲用到 strcpy/memset，显式引入避免依赖间接包含
#include <string>
#include <vector>

extern "C" void InitHeapLock();   // R40：newlib malloc 全局锁初始化（见 malloc_lock.cpp）

static NetClient* g_net = NULL;
static Renderer* g_renderer = NULL;
static Decoder  g_decoder;
static HWND     g_hwnd = NULL;
// R20：必须 volatile —— GUI 线程写、3 个后台线程读。g_active/g_linkAlive 都有 volatile，
//唯独这个漏了，编译器可把循环里的读缓存进寄存器 → 后台线程看不到退出信号 → 线程永不退出。
static volatile bool g_running = true;
static HANDLE   g_hConnThread = NULL;  // 连接线程句柄：退出时必须等它真正结束，否则会在其仍在运行时 delete 它正用的对象
// 窗口是否处于前台激活态：车机上切到导航/音乐等程序后，无需再为看不见的画面做高开销的解码+拉伸。
static volatile bool g_active = true;
// 客户区实际尺寸：窗口带 WS_CAPTION，实际可用高度小于名义的 800x480；握手时上报真实值，
// 手机端才能按车机真实画布缩放编码（省带宽、省车机解码开销），而不是按名义分辨率发更大的帧。
static int g_cliW = 800, g_cliH = 480;

// 链路存活：心跳连续失败 2 次判定断线，避免静默死链
static volatile bool g_linkAlive = true;
static volatile int  g_hbFail = 0;

static std::wstring A2W(const char* s) {
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
    std::wstring w;
    if (n > 0) { w.resize(n); MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n);
                 if (!w.empty() && w.back()==0) w.pop_back(); }
    return w;
}

static wchar_t g_statusText[128] = L"tuptup.top 车机投屏 · 等待手机";

// R28：Windows C 库的 %ls/%S 在 CeGCC(mingw32ce) 下没有保证，宽字符串一律先转窄再交给 Log。
// 非 ASCII 字符统一降级成 '?',宁可读不懂也不让格式串把进程带崩（这是当前排障期的第一原则）。
static void WToACharBuf(const WCHAR* w, char* a, unsigned cap) {
    unsigned i = 0;
    if (!a || cap == 0) return;
    while (w && w[i] && i < cap - 1) {
        unsigned short v = (unsigned short)w[i];
        a[i] = (v < 0x80) ? (char)v : '?';
        i++;
    }
    a[i] = 0;
}

// R28 关键修复：单实例互斥名必须**按 EXE 自身路径**派生，不能写死。
//
// 背景：WinMain 开头的 CreateMutex 用的是固定名 "Tuptup_Mirror_SingleInstance"。
// 这在单车机上没毛病，但只要 SD 卡上放着多个 exe 做 A/B 对比（R27 的三个版本），
// 就会变成致命误导：上一个 exe 若没彻底退出（车机按 HOME 切走、进程残留、
// 上次崩溃后句柄未回收），下一个 exe 一进来就 ERROR_ALREADY_EXISTS 然后静默 return 2，
// 窗口根本不创建 —— 现象与"启动即闪退、连画面都没有"**完全一样**，
// 排障会被彻底带偏（历史上几次"闪退"很可能就是它，而不是代码逻辑崩了）。
//
// 修法：互斥名带上模块完整路径：
//   · 同一个 exe 连开两次 → 路径相同 → 仍然被拦住（保留原有的双开保护）
//   · 不同 exe 同处一张 SD 卡 → 路径不同 → 互不干扰（A/B 对比得以成立）
//   · 旧版 GLOAI/tuptup.exe 仍是老名 → 与新版天然不冲突，新旧可同时比对
// 分隔符/冒号/点统一换成下划线：不同 ROM 对内核对象名里低反斜杠的容忍度不一致，
// 换成 '_' 是唯一对所有 WinCE 版本都安全的写法。
static void BuildSingleInstanceName(WCHAR* out, DWORD cap) {
    const WCHAR* pfx = L"Tuptup_SI_";
    unsigned n = 0;
    while (pfx[n] && (DWORD)n < cap - 1) { out[n] = pfx[n]; n++; }
    WCHAR path[MAX_PATH];
    memset(path, 0, sizeof(path));
    if (GetModuleFileName(NULL, path, MAX_PATH)) {
        for (unsigned i = 0; path[i] && (DWORD)n < cap - 1; i++) {
            WCHAR c = path[i];
            if (c == L'\\' || c == L'/' || c == L':' || c == L'.') c = L'_';
            out[n++] = c;
        }
    } else {
        const WCHAR* fb = L"unknown_module";
        for (unsigned i = 0; fb[i] && (DWORD)n < cap - 1; i++) out[n++] = fb[i];
    }
    out[n] = 0;
}

// R28：变体标记。SD 卡上三个 exe 界面长得一模一样，车机上跑起来根本分不清
// 当前到底在跑哪个 —— 一旦混着测，回来的日志对不上exe，实验等于白做。
// 把标记打进窗口标题与状态首屏，人眼一眼可辨。
#if defined(TLTP_TEST1)
static const char*  EXE_TAG  = "test1";
static const WCHAR* EXE_TAGW = L"test1";
#elif defined(TLTP_TEST2)
static const char*  EXE_TAG  = "test2";
static const WCHAR* EXE_TAGW = L"test2";
#elif defined(TLTP_TEST3)
static const char*  EXE_TAG  = "test3";
static const WCHAR* EXE_TAGW = L"test3";
#elif defined(TLTP_TEST4)
static const char*  EXE_TAG  = "test4";
static const WCHAR* EXE_TAGW = L"test4";
#elif defined(TLTP_TEST5)
static const char*  EXE_TAG  = "test5";
static const WCHAR* EXE_TAGW = L"test5";
#elif defined(TLTP_TEST6)
static const char*  EXE_TAG  = "test6";
static const WCHAR* EXE_TAGW = L"test6";
#elif defined(TLTP_TEST7)
static const char*  EXE_TAG  = "test7";
static const WCHAR* EXE_TAGW = L"test7";
#elif defined(TLTP_TEST8)
static const char*  EXE_TAG  = "test8";
static const WCHAR* EXE_TAGW = L"test8";
#elif defined(TLTP_TEST9)
static const char*  EXE_TAG  = "test9";
static const WCHAR* EXE_TAGW = L"test9";
#elif defined(TLTP_TEST10)
static const char*  EXE_TAG  = "test10";
static const WCHAR* EXE_TAGW = L"test10";
#elif defined(TLTP_TEST11)
static const char*  EXE_TAG  = "test11";
static const WCHAR* EXE_TAGW = L"test11";
#elif defined(TLTP_TEST12)
static const char*  EXE_TAG  = "test12";
static const WCHAR* EXE_TAGW = L"test12";
#elif defined(TLTP_TEST13)
static const char*  EXE_TAG  = "test13";
static const WCHAR* EXE_TAGW = L"test13";
#elif defined(TLTP_TEST14)
static const char*  EXE_TAG  = "test14";
static const WCHAR* EXE_TAGW = L"test14";
#elif defined(TLTP_TEST15)
static const char*  EXE_TAG  = "test15";
static const WCHAR* EXE_TAGW = L"test15";
#elif defined(TLTP_TEST17)
static const char*  EXE_TAG  = "test17";
static const WCHAR* EXE_TAGW = L"test17";
#elif defined(TLTP_TEST18)
static const char*  EXE_TAG  = "test18";
static const WCHAR* EXE_TAGW = L"test18";
#elif defined(TLTP_TEST19)
static const char*  EXE_TAG  = "test19";
static const WCHAR* EXE_TAGW = L"test19";
#elif defined(TLTP_TEST20)
static const char*  EXE_TAG  = "test20";
static const WCHAR* EXE_TAGW = L"test20";
#elif defined(TLTP_TEST24)
static const char*  EXE_TAG  = "test24";
static const WCHAR* EXE_TAGW = L"test24";
#elif defined(TLTP_TEST25)
static const char*  EXE_TAG  = "test25";
static const WCHAR* EXE_TAGW = L"test25";
#elif defined(TLTP_TEST26)
static const char*  EXE_TAG  = "test26";
static const WCHAR* EXE_TAGW = L"test26";
#elif defined(TLTP_TEST27)
static const char*  EXE_TAG  = "test27";
static const WCHAR* EXE_TAGW = L"test27";
#elif defined(TLTP_TEST28)
static const char*  EXE_TAG  = "test28";
static const WCHAR* EXE_TAGW = L"test28";
#elif defined(TLTP_TEST29)
static const char*  EXE_TAG  = "test29";
static const WCHAR* EXE_TAGW = L"test29";
#elif defined(TLTP_TEST30)
static const char*  EXE_TAG  = "test30";
static const WCHAR* EXE_TAGW = L"test30";
#elif defined(TLTP_TEST31)
static const char*  EXE_TAG  = "test31";
static const WCHAR* EXE_TAGW = L"test31";
#elif defined(TLTP_TEST32)
static const char*  EXE_TAG  = "test32";
static const WCHAR* EXE_TAGW = L"test32";
#elif defined(TLTP_TEST33)
static const char*  EXE_TAG  = "test33";
static const WCHAR* EXE_TAGW = L"test33";
#elif defined(TLTP_TEST34)
static const char*  EXE_TAG  = "test34";
static const WCHAR* EXE_TAGW = L"test34";
#elif defined(TLTP_TEST35)
static const char*  EXE_TAG  = "test35";
static const WCHAR* EXE_TAGW = L"test35";
#elif defined(USB_NET_ONLY)
static const char*  EXE_TAG  = "usbnet";
static const WCHAR* EXE_TAGW = L"usbnet";
#else
static const char*  EXE_TAG  = "full";
static const WCHAR* EXE_TAGW = L"full";
#endif

static CRITICAL_SECTION g_csStatus;   // 保护 g_statusText：连接线程写、GUI 线程读，避免读到撕裂文本
static volatile bool g_hasFrame = false;
// resetFrame=true（默认）：非镜像态(连接中/断开/扫描)应清帧改显示文字；
// resetFrame=false：进入稳定镜像态时保留当前帧，避免把刚出的画面闪成状态文字。
static void SetStatus(const wchar_t* s, bool resetFrame = true) {
    EnterCriticalSection(&g_csStatus);
    // R9：状态未变则整路跳过。“未发现手机”分支每秒被调用一次且文本相同，
    // 旧版每次都 SetWindowText+InvalidateRect，白耗 GUI 线程并加速标题栏闪烁。
    bool same = (wcsncmp(g_statusText, s, 127) == 0);
    if (!same) { wcsncpy(g_statusText, s, 127); g_statusText[127] = 0; }
    LeaveCriticalSection(&g_csStatus);
    if (same) return;
    if (resetFrame) g_hasFrame = false;
    if (g_hwnd) {
        // 标题栏只吃一行：多行排障提示里的 \r\n 若交给 SetWindowText，WinCE 会显示成方块/乱码
        // 还可能把标题栏撑变形。这里只把首行写进标题栏，完整多行文本留在客户区由 WM_PAINT 绘制。
        std::wstring first(s);
        size_t cut = first.find(L'\n');
        size_t cutCR = first.find(L'\r');
        if (cutCR != std::wstring::npos && (cut == std::wstring::npos || cutCR < cut)) cut = cutCR;
        if (cut != std::wstring::npos) first.resize(cut);
        // R28：标题栏带上变体标记 [full] / [usbnet]。
        // SD 卡上多个 exe 的界面完全一样，车机屏幕上如果只看得到
        // "tuptup.top 车机投屏 · 等待手机"，根本分不清现在跑的是哪一个 ——
        // 拔卡回来看到三份日志却对不上哪份对应哪次运行，A/B 对比就废了。
        // 只改标题栏，客户区的多行排障提示保持原样。
        std::wstring titled = L"[";
        titled += EXE_TAGW;
        titled += L"] ";
        titled += first;
        SetWindowText(g_hwnd, titled.c_str());
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

// 把车机屏幕坐标归一化到 [0,1]（供手机端乘自身分辨率）。以【letterbox 内容区】为基准：
// 竖屏手机投到横屏车机时屏幕两侧为黑边，点黑边应 clamp 到边缘而非映射到手机屏外。
// 尚未收到首帧（无内容区）时退回全客户区归一化。
static void computeTouchNorm(HWND hwnd, int x, int y, float& nx, float& ny) {
    int cx = 0, cy = 0, cw = 0, ch = 0;
    if (g_renderer) g_renderer->contentRect(cx, cy, cw, ch);
    if (cw > 0 && ch > 0) {
        nx = (float)(x - cx) / cw;
        ny = (float)(y - cy) / ch;
    } else {
        RECT rc; GetClientRect(hwnd, &rc);
        float w = rc.right  ? (float)rc.right  : 1.0f;
        float h = rc.bottom ? (float)rc.bottom : 1.0f;
        nx = (float)x / w;
        ny = (float)y / h;
    }
    if (nx < 0) nx = 0; else if (nx > 1) nx = 1;
    if (ny < 0) ny = 0; else if (ny > 1) ny = 1;
}

// 严格 IPv4 校验：inet_addr 过于宽松，会把 "1234"、"1"、"0x7f.1" 之类也接受为地址。
// config.txt 里的笔误若不在此拦下，会被当成候选排在第一位，每轮重连都白等一次超时。
static bool validIPv4(const char* s) {
    if (!s || !*s) return false;
    unsigned a = 0, b = 0, c = 0, d = 0;
    char rest = 0;
    if (sscanf(s, "%u.%u.%u.%u %c", &a, &b, &c, &d, &rest) != 4) return false;
    return a <= 255 && b <= 255 && c <= 255 && d <= 255;
}

// 读取同目录 config.txt 的显式 IP（可选覆盖）。支持：注释行(#开头)、空行、
// 「host」「host port」「host:port」「host=...」。无有效配置则返回空（纯自动发现）。
// R10：显式端口透传到 g_cfgPort 生效（旧版解析了 pnum 却弃用，写非标端口无效）；
//      host 行非法不再 break（旧版一行笔误会废掉后面所有行）。
static int g_cfgPort = 8686;
// 连接模式：由 config.txt 的 mode= 行决定（默认 usb_net=直连 8686）。
static int g_cfgMode = NetClient::CONN_MODE_USB_NET;
// R27：config.txt 的 noLocalIP=1 —— 跳过 GetAdaptersInfo 网卡枚举（真车 A/B 排障开关）。
// 记在这里是为了能在启动日志里回显实际生效值：SD 卡上的 config.txt 可能被手工改过多轮，
// 日志里没有这行就无法判断某次崩溃是否真的在"跳过枚举"的状态下发生。
static int g_cfgNoLocalIP = 0;
// R-debug（test6）：config.txt 解析出的显式 host IP。改为在 WinMain 读取并缓存到此全局，
// ConnThread 不再调用 readConfig（真车实测 readConfig 从 ConnThread 调用时必闪退，
// 而从 WinMain 调用一切正常 —— 与线程上下文/CRT 初始化强相关）。
static std::string g_cfgIP;
// 模式切换 toast（短暂提示，非镜像态也能看到）
static wchar_t g_toastText[128] = L"";
static DWORD    g_toastUntil = 0;
static std::string readConfig() {
    TLTP_PROBE("readCfg:enter");        // test7：函数体第一条语句前（连局部对象都还没构造）
    std::string ip;
    TLTP_PROBE("readCfg:string");       // test7：std::string 局部对象构造完
    WCHAR path[MAX_PATH] = {0};
    TLTP_PROBE("readCfg:gmf");          // test7：即将调 GetModuleFileName
        if (GetModuleFileName(NULL, path, MAX_PATH)) {
            WCHAR* p = wcsrchr(path, L'\\');
            if (p) wcscpy(p + 1, L"config.txt");
            else wcscpy(path, L"config.txt");   // R15：exe 在根目录（无 \）时回退到当前目录
            TLTP_PROBE("readCfg:path");         // test7：config.txt 全路径已拼好
            TLTP_FINE_STAGE("readCfg:open");    // test4：下面 CreateFile 若死，停在这
            HANDLE hf = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            TLTP_FINE_STAGE("readCfg:read");    // test4：读循环若死，停在这
            char buf[512] = {0}; DWORD rd = 0;
            std::string content;
            while (ReadFile(hf, buf, sizeof(buf) - 1, &rd, NULL) && rd > 0) {
                buf[rd] = 0; content += buf;
            }
            CloseHandle(hf);
            TLTP_FINE_STAGE("readCfg:parse");   // test4：解析循环若死，停在这
            size_t pos = 0;
            while (pos < content.size()) {
                size_t nl = content.find('\n', pos);
                std::string line = content.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                pos = (nl == std::string::npos) ? content.size() : nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                size_t s = line.find_first_not_of(" \t");
                if (s == std::string::npos) continue;   // 空行
                if (line[s] == '#') continue;           // 注释行
                std::string body = line.substr(s);
                // 解析 mode=usb_adb|usb_net（连接模式切换，见 adb.cpp）
                char mbuf[32] = {0};
                if (sscanf(body.c_str(), "mode=%31s", mbuf) == 1) {
                    if (strcmp(mbuf, "usb_adb") == 0) g_cfgMode = NetClient::CONN_MODE_USB_ADB;
                    else if (strcmp(mbuf, "usb_net") == 0) g_cfgMode = NetClient::CONN_MODE_USB_NET;
                    continue;
                }
                // R27：noLocalIP=1 → 完全跳过 GetAdaptersInfo 网卡枚举。
                // 真车 A/B 排障开关：怀疑 GetAdaptersInfo（或其后的 IP_ADAPTER_INFO
                // 链表遍历）在车机 CE 版本上崩溃时，改这一行即可验证，不需重新构建。
                // 代价：本机 IP 相关功能失效（网段变化判定、网关推导候选、写死 IP 同子网校验），
                // 但 UDP 信标发现与子网主动扫描仍可用 —— 连不上时的影响是可接受的。
                int noip = 0;
                if (sscanf(body.c_str(), "noLocalIP=%d", &noip) == 1) {
                    g_cfgNoLocalIP = (noip != 0) ? 1 : 0;
                    NetClient::SetSkipLocalIP(noip != 0);
                    continue;
                }
                char h[64]; int pnum = 0;
                if (sscanf(body.c_str(), "host=%63s", h) == 1) {
                    // 非法的 host 忽略并继续读下一行（R10：不再 break，避免一行笔误废掉全部配置）
                    if (validIPv4(h)) ip = h;
                    continue;
                }
                int n = sscanf(body.c_str(), "%63[^: \t]%*[: \t]%d", h, &pnum);
                if (n >= 1 && validIPv4(h)) {
                    if (n >= 2 && pnum > 1024 && pnum < 65536) g_cfgPort = pnum;  // R10：端口生效
                    ip = h;
                    break;
                }
            }
        }
    }
    TLTP_FINE_STAGE("readCfg:done");        // test4：活着走出 readConfig 的标记
    return ip;
}

// 接收线程：拉视频帧 → 解码 → 渲染
static DWORD WINAPI RecvThread(LPVOID) {
    VideoFrame f;
    std::vector<BYTE> rgb; // 复用：避免每帧重新分配 8MB 级缓冲，降低低内存 WinCE 上的堆碎片与卡顿
    const long myEpoch = NetClient::ConnEpoch(); // 本线程所属“连接世代”
    while (g_running && g_net && g_net->connected() && NetClient::ConnEpoch() == myEpoch) {
        if (!g_net->recvVideoFrame(f)) {
            // R20 致命修复：这里原本"收包失败 = 断链"，但阻塞 socket 的 recv 超时
            // （WSAETIMEDOUT）与对端 FIN 都返回 false，语义完全相反。
            // 手机端【未实现心跳】（NetClient.sendHeartbeat 零调用点）且
            // 【静帧不编码】（MjpegSender 画面不变则 continue，一帧不发），
            // 于是画面一静止就 5s 超时 → 旧代码立刻标记断链 → 重连 → 再静止 5s → 再断，
            // 表现就是"连上 5 秒就断、标题栏反复闪"，用户观感= 永远连不上。
            // 现在：仅"真断链"才置断；"只是超时（对端安静）"继续等，
            // 真正的死链由心跳线程按接收侧活性（LastRecvTick 超阈值）判定。
            bool timeoutOnly = g_net->lastRecvWasTimeout();
            if (g_running && g_net && g_net->connected() && !timeoutOnly) {
                Log("net: 对端关闭/协议错位，判定断链");
                g_linkAlive = false;
            } else if (timeoutOnly) {
                // 静帧期：保持 g_linkAlive，交给心跳线程的活性超时兜底（阈值远大于 15s）
                continue;
            }
            break;
        }
        g_linkAlive = true; // 收到数据，链路活跃
        // 窗口不在前台（用户切到凯立德/音乐等程序）：仍然收包以维持链路与积压控制，
        // 但跳过解码与渲染——这两步是单核 ARM 上最贵的开销，后台时纯属浪费。
        if (!g_active) continue;
        int w = 0, h = 0;
        if (g_decoder.decode((BYTE)g_net->codec(), f.data.data(), (int)f.data.size(), rgb, w, h)) {
            if (g_renderer) g_renderer->present(rgb.data(), w, h);
            if (!g_hasFrame) { g_hasFrame = true; InvalidateRect(g_hwnd, NULL, FALSE); }
        }
    }
    Log("RecvThread exit (myEpoch=%ld cur=%ld connected=%d)", myEpoch, NetClient::ConnEpoch(),
        g_net ? (int)g_net->connected() : -1);
    return 0;
}

// 心跳线程
static DWORD WINAPI HeartbeatThread(LPVOID) {
    const long myEpoch = NetClient::ConnEpoch();
    // R20：接收侧活性阈值。手机端不发动态帧时（静帧）可能几十秒零字节，
    //   这是**正常**的（省流量），因此阈值必须远大于 15s 的 recv 超时；
    //   取 40s 意味着"对端整整 40 秒一个字节都没给"才判定为真死链。
    //   真正的死链（拔线/手机杀进程/崩溃）会在 TCP 层 FIN 或 socket 错误里体现，
    //   RecvThread 也会立即发现，无需靠心跳兜底。
    const DWORD RX_IDLE_LIMIT_MS = 40000;
    while (g_running && g_net && g_net->connected() && NetClient::ConnEpoch() == myEpoch) {
        // R11：投屏前台运行时周期性重置系统空闲计时器，防止车机因“无操作”息屏/挂起——
        // 系统一挂起 socket 被冻结，恢复后必断链重连。仅在【已连接且前台激活】时重置，
        // 不改变未投屏时的正常息屏策略（后台挂起时仍收包维链，但不阻止息屏）。
        if (g_active) SystemIdleTimerReset();
        bool ok = g_net->sendHeartbeat();
        if (!ok) {
            // send 失败：本地 socket 都写不进去，基本可确定链路已死
            if (++g_hbFail >= 2) {
                Log("net: 心跳发送连续失败，断开");
                g_linkAlive = false;
            }
        } else {
            g_hbFail = 0;
        }
        // R20 接收侧活性判定：这是"对端真死"的**可靠**判据。
        //   旧逻辑只看 send 返回值，而 TCP 重传机制下对端已死（拔线/杀进程）时
        //   send 会持续"成功"（数据进本地发送缓冲）→ 永远不判断线，
        //   界面就一直卡在"已连接，镜像中"实则黑屏。
        //   recv 侧则不同：对端真死必然触发 FIN/错误，RecvThread 立即退出；
        //   这里再加一道"长时间零字节"的兜底，覆盖 RecvThread 被帧解析卡住的边角。
        if (ok) {
            DWORD lastRx = NetClient::LastRecvTick();
            DWORD idle = GetTickCount() - lastRx;
            // 注意：刚建链时 lastRx 可能为 0（还没收到任何字节），用 ConnEpoch 有效性兜底：
            // 只要连上超过 RX_IDLE_LIMIT_MS 且一个字节都没收到，才判死。
            if (lastRx != 0 && idle > RX_IDLE_LIMIT_MS) {
                Log("net: 接收侧静默 %lu ms 无任何数据，判定对端失联", idle);
                g_linkAlive = false;
            }
        }
        Sleep(3000);
    }
    Log("HeartbeatThread exit");
    return 0;
}

// 连接管理线程：发现→连接→握手→收发→检测断线→重连。主线程只负责消息泵与 UI。
// R16：判断某 IP 是否在候选列表里（用于判断 config.txt 的 IP 本轮是否真被尝试过）
static bool HasIPIn(const std::vector<std::string>& v, const std::string& ip) {
    for (size_t i = 0; i < v.size(); i++) if (v[i] == ip) return true;
    return false;
}

static DWORD WINAPI ConnThread(LPVOID) {
    // R23 存活哨兵：这是本线程的第一条语句。若日志出现它，说明线程成功启动、
    // 且栈没有在入口就溢出。R23 修复后真车已能稳定打出这一行（此前停在它之前）。
    Log("[stage] ConnThread entered");
    // R37：SAFE_NETCLIENT 模式下 g_net 为 NULL（构造被跳过），直接退出，仅保界面进程存活
    if (!g_net) { Log("ConnThread: g_net=NULL，跳过连接（无网络诊断模式），线程退出"); return 0; }
    // R24：逐行标记当前步骤。R23 把栈从 64KB 提到 128KB 后线程成功进入，
    // 但随即死在下一行 —— 说明栈问题已解决，暴露的是第二个独立故障。
    // 到这里已经连续猜错三次（R21 猜OOM、R22 猜嵌套加锁、R23 猜栈），
    // 不能再靠推断，必须让崩溃现场自己说话：CrashSetStage 写入的步骤名
    // 会由 SetUnhandledExceptionFilter 在崩溃时落到 crash.log 的 stage= 字段。
    int failRounds = 0;   // 连续连接失败轮次（用于退避，成功即清零）
    // R33：干净的 test1-6 诊断矩阵。
    //   · 复现路径（TLTP_REPRO_CONF，test1/3/4/5）：在 ConnThread 内直接调用 readConfig
    //     —— 这是 R32 真车日志定位出的闪退触发点（从子线程调 readConfig 必崩，主线程调则正常）。
    //   · 修复路径（test2/6，默认）：config 已在 WinMain 读取并缓存到全局 g_cfgIP，
    //     ConnThread 直接复用，彻底避开“从子线程调 readConfig”这一触发点。
#if defined(TLTP_REPRO_CONF)
    CrashSetStage("ConnThread:readConfig");
    Log("[dbg] CT: 复现路径——ConnThread 内直接调 readConfig");
    std::string cfg = readConfig();
#else
    Log("[dbg] CT: 取全局 cfgIP='%s' mode=%d", g_cfgIP.c_str(), g_cfgMode);
    std::string cfg = g_cfgIP;
#endif
    CrashSetStage("ConnThread:SetMode");
    if (g_cfgMode != NetClient::GetMode()) NetClient::SetMode(g_cfgMode);
    Log("[dbg] CT: SetMode 完成");
    CrashSetStage("ConnThread:afterSetMode");
    // R16：把本机实际网段打进启动日志。网段问题排查的第一步就是确认"车机到底在哪个网段"，
    // 旧版日志里没有这条，导致只能靠猜（实测踩了 6.8 小时）。
    //
    // R22 曾把这里写成Log(..., LocalIPv4().c_str()) 并归因为"嵌套加锁导致闪退"——
    // 该归因是错的：C++ 实参在进入 Log 函数体、EnterCriticalSection 之前就已求值完毕，
    // 不存在嵌套持锁。真正的崩溃一度是线程栈溢出（见 thread.h），已由 TltpCreateThread 修复。
    // 这里保持"先取值再打日志"的写法（更易读，且避免把 GetAdaptersInfo 塞进实参列表）。
    //
    // R24：LocalIPv4() 内部会真正执行第二次 GetAdaptersInfo 并遍历 IP_ADAPTER_INFO 链表——
    // 这是 QEMU 沙箱结构上永远走不到的路径（沙箱无网卡，GetAdaptersInfo 首次调用即失败，
    // need==0 提前返回），因此"沙箱实测通过"并不能证明这条路径安全。
    CrashSetStage("ConnThread:LocalIPv4");
    std::string localIP = NetClient::LocalIPv4();
    Log("[dbg] CT: LocalIPv4 完成 localIP='%s'", localIP.c_str());
    CrashSetStage("ConnThread:afterLocalIP");
    CrashSetStage("ConnThread:logStart");
    Log("ConnThread start, configIP='%s' port=%d mode=%s localIP=%s noLocalIP=%d",
        cfg.c_str(), g_cfgPort, NetClient::ModeName(), localIP.c_str(),
        g_cfgNoLocalIP ? 1 : 0);
    Log("[dbg] CT: logStart 完成，即将 first GetCandidates");
    // R21 崩溃哨兵：真车实测日志稳定停在上一行，下一条 first GetCandidates 从未出现。
    // 在两者之间逐行打点，下次再闪退时能精确知道死在哪一步（而不是只知道"在 GetCandidates 里"）。
    Log("[stage] sentinel A: 即将进入 first GetCandidates");
    // R14：立刻打第一条候选日志。旧版若 GetCandidates 返回空，会continue 到 Sleep(1000)
    // 再循环，而唯一能看出"卡在哪"的 round 日志在cands.empty() 分支之后——
    // 候选一直为空时日志里只有"未发现手机"，看不出网卡/网关枚举是否成功。
    {
        std::vector<std::string> probe;
        NetClient::GetCandidates(cfg, probe);
        std::string joined;
        for (size_t i = 0; i < probe.size(); i++) { if (i) joined += ", "; joined += probe[i]; }
        Log("[stage] first GetCandidates -> %d 个候选 [%s]", (int)probe.size(), joined.c_str());
        Log("[dbg] CT: first GetCandidates 已返回 (%d 候选)，即将进入主循环", (int)probe.size());
    }
    Log("[stage] sentinel B: first GetCandidates 已返回，进入主循环");

    while (g_running) {
        bool ok = false;
        DWORD emptySince = 0;   // R15：候选连续为空的起始 tick，用于超时给更明确的排障提示
        // R16 网段健壮性：监视本机 IP。网段一变（手机换网络/USB 重新枚举会拿到新网段），
        // 旧的扫描/网关候选全部作废，必须清空并立刻重扫，否则会一直守着旧网段的死地址空转。
        static std::string s_lastLocalIP = NetClient::LocalIPv4();
        std::string curLocalIP = NetClient::LocalIPv4();
        if (curLocalIP != s_lastLocalIP) {
            Log("net: 本机地址变化 %s -> %s，清空候选并重扫", s_lastLocalIP.c_str(), curLocalIP.c_str());
            s_lastLocalIP = curLocalIP;
            NetClient::ClearScanned();
        }
        while (g_running && !ok) {
            std::vector<std::string> cands;
            NetClient::GetCandidates(cfg, cands);
            if (cands.empty()) {
                // 还没有任何候选：后台轻量扫描在跑，提示“正在扫描”但不要卡住 UI/系统
                if (emptySince == 0) emptySince = GetTickCount();
                // R15：连续 30s 仍无任何候选，说明车机根本没发现手机（多为车机未识别 USB 网络共享），
                // 给出可操作的排障清单，而不是永远停在“正在扫描”。
                if (GetTickCount() - emptySince > 30000) {
                    if (NetClient::GetMode() == NetClient::CONN_MODE_USB_ADB) {
                        SetStatus(TEXT("tuptup.top · ADB 模式长时间未发现手机\r\n"
                            "1.手机已开启「USB 调试」且 adbd 在 TCP 5555 监听（adb tcpip 5555）\r\n"
                            "2.车机已通过 USB 网络共享连上手机同一网段\r\n"
                            "3.tuptup.top App 已打开并点「启动投屏服务」\r\n"
                            "4.首次连接请点手机弹出的「允许 USB 调试」"));
                    } else {
                        // R16：附上本机真实网段。空候选时最关键的判断依据就是
                        // "车机拿到的 IP 是多少、跟手机是否同段"，不给这个用户只能盲猜。
                        std::wstring w = TEXT("tuptup.top · 长时间未发现手机\r\n");
                        w += L"本车机地址："; w += A2W(NetClient::LocalIPv4().c_str()); w += L"\r\n\r\n";
                        w += TEXT("1.手机已开启「USB网络共享」且车机已识别该网络\r\n"
                                  "2.手机与车机需在同一网段（手机 IP 前三段应与上面一致）\r\n"
                                  "3.tuptup.top App 已打开并点「启动投屏服务」\r\n"
                                  "4.如手机换了网络/热点，需重启投屏让其重新发现");
                        SetStatus(w.c_str());
                    }
                } else {
                    SetStatus(TEXT("tuptup.top 车机投屏 · 未发现手机，正在扫描网络…\r\n请在手机打开 tuptup.top App 并点「启动投屏服务」+允许录屏"));
                }
                Sleep(1000);
                continue;
            }
            emptySince = 0;   // 有候选即重置计时
            // 有高可信候选（信标/网关/.129/.1）：快速逐个连接，几乎秒连，不依赖全段扫描
            // R8 日志节流：旧版每 0.5s 一条 try/FAIL 把 256KB 日志 2 分钟刷满，改成每 10s 记一轮
            static DWORD s_lastCandLog = 0;
            bool logRound = (GetTickCount() - s_lastCandLog > 10000);
            if (logRound) {
                s_lastCandLog = GetTickCount();
                std::string joined;
                for (size_t i = 0; i < cands.size(); i++) { if (i) joined += ", "; joined += cands[i]; }
                Log("round: %d 候选 [%s]", (int)cands.size(), joined.c_str());
            }
            for (size_t i = 0; i < cands.size() && !ok; i++) {
                if (cands[i].empty()) continue;  // R8：双保险，空候选直接跳过
                std::wstring w = L"tuptup.top [";
                w += A2W(NetClient::ModeName());
                w += L"] 正在连接 ";
                w += A2W(cands[i].c_str());
                w += L"…";
                SetStatus(w.c_str());
                if (logRound) Log("try connect %s:%d", cands[i].c_str(), g_cfgPort);
                if (g_net->connectTimeout(A2W(cands[i].c_str()), g_cfgPort, 1500)) ok = true;
                else if (logRound) Log("connect FAIL %s:%d (手机端未监听/未启动App?)", cands[i].c_str(), g_cfgPort);
            }
            // R16：把"是不是 config.txt 那个 IP 连上了"反馈给候选层，
            // 让连续失败的写死 IP 自动让位给自动发现（否则它每轮独占 1.5s 超时）。
            if (!cfg.empty() && !HasIPIn(cands, cfg)) {
                NetClient::NoteConfigIPResult(false);   // 已被让位，视作本轮未使用
            } else if (ok) {
                NetClient::NoteConfigIPResult(true);
            } else {
                NetClient::NoteConfigIPResult(false);
            }
            if (!ok) {
                // 退避：连续失败轮次越多间隔越久（500ms 起步，上限 3s）。手机 App 未启动时，
                // 原本每 500ms 就把全部候选连一遍，白占单核 CPU 与 USB 网络；成功即清零，不影响正常重连。
                failRounds++;
                // R12：连续失败≥3 轮后本轮起忽略 known IP——手机换网络（IP 变了）时，
                // 失效的 known IP 不再每轮排最前白等 1.5s×N，让信标/网关探测先命中。
                NetClient::SetDeferKnown(failRounds >= 3);
                int k = failRounds < 6 ? failRounds : 6;
                Sleep(500 * k);
            }
        }
        if (!g_running) break;
        failRounds = 0;         // 连接成功：退避清零
        NetClient::SetDeferKnown(false);   // R12：连上了，known 恢复正常优先级

        g_linkAlive = true; g_hbFail = 0;
        g_net->sendHandshakeHeadunit(g_cliW, g_cliH);   // 上报真实客户区而非名义的 800x480
        NetClient::SetLinkUp(true);   // 通知探测线程：已连上，暂停主动扫描
        NetClient::ClearScanned();    // 清掉已采纳之外的旧候选，避免重连时白等失效 IP
        SetStatus(TEXT("tuptup.top 车机投屏 · 已连接，等待手机画面…"));
        Log("connected -> handshake sent, spawning recv/heartbeat");
        // R20：新连接建立后重置接收侧活性基准 —— 否则心跳线程会拿上一条连接的
        //   LastRecvTick 计算静默时长，进门就误判"对端静默超时"而立刻断链。
        NetClient::ResetRecvTick();

        HANDLE hRecv = TltpCreateThread(RecvThread, NULL);
        HANDLE hHb   = TltpCreateThread(HeartbeatThread, NULL);

        // 等待断线（对端关闭 或 心跳连续失败）。连上后若 6s 内未收到任何视频帧，
        // 明确提示“手机未发送画面”（多为 tuptup.top App 未授权录屏/未在前台），避免用户
        // 误以为已镜像却黑屏、无从排障。
        DWORD t0 = GetTickCount();
        bool shownMirroring = false;
        while (g_running && g_net->connected() && g_linkAlive) {
            if (!shownMirroring) {
                if (g_hasFrame) {
                    SetStatus(TEXT("tuptup.top 车机投屏 · 已连接，镜像中"), false); // 稳定镜像态：保留画面，不闪文字
                    shownMirroring = true;
                } else if (GetTickCount() - t0 > 10000) {
                    // 措辞中性：手机从点启动到真正出帧（授权弹窗+MediaProjection 初始化）可能 >6s，
                    // 不宜武断判定“未发送画面”，仅作信息性提示。
                    SetStatus(TEXT("tuptup.top 车机投屏 · 已连接，正在等待手机画面…\r\n（若长时间黑屏，请确认手机 tuptup.top App 已允许录屏并在前台运行）"));
                    shownMirroring = true;
                }
            }
            Sleep(200);
        }

        Log("disconnect detected (connected=%d linkAlive=%d)",
            g_net ? (int)g_net->connected() : -1, (int)g_linkAlive);
        g_net->sendControl(0x04);
        g_net->close();
        NetClient::SetLinkUp(false);  // 通知探测线程：已断开，恢复主动扫描
        // 等待两条后台线程真正退出再重连：close() 已让 recv 立即返回，线程会很快退出；
        // 以 4s 为上限兜底，避免极端情况下新旧 recv 线程并发读同一 socket 造成协议错位/双重解码。
        if (hRecv) { WaitForSingleObject(hRecv, 4000); CloseHandle(hRecv); hRecv = NULL; }
        if (hHb)   { WaitForSingleObject(hHb,   4000); CloseHandle(hHb);   hHb = NULL; }
        if (g_renderer) g_renderer->resetContentRect(); // 断开后清空内容区，避免重连间隙用上一台手机的宽高比映射触摸
        SetStatus(TEXT("tuptup.top 车机投屏 · 连接断开，重新发现…"));
        Sleep(500);
    }
    Log("ConnThread exit");
    return 0;
}

// 触摸按下状态：拖动中手指可能移出窗口，不 SetCapture 则 MOVE/UP 都收不到，
// 手机端会停在“按住不放”的状态（表现为某个点一直被压住、后续操作全部错乱）。
static bool  s_touchDown = false;
static POINT s_lastPt = {0, 0};

// 右上角模式徽标热区（点按切换 usb_adb / usb_net）
static void GetModeBadgeRect(HWND hwnd, RECT& r) {
    RECT rc; GetClientRect(hwnd, &rc);
    int w = rc.right > 0 ? rc.right : 800;
    r.left = w - 150; r.top = 4; r.right = w - 4; r.bottom = 26;
}
// 原子写回 config.txt 的 mode= 行（保留其他行，如 host=）
static void WriteConfigMode(int mode) {
    WCHAR path[MAX_PATH] = {0};
    if (GetModuleFileName(NULL, path, MAX_PATH)) {
        WCHAR* p = wcsrchr(path, L'\\');
        if (p) wcscpy(p + 1, L"config.txt"); else wcscpy(path, L"config.txt");
    }
    std::string content;
    HANDLE hf = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        char buf[512]; DWORD rd = 0;
        while (ReadFile(hf, buf, sizeof(buf) - 1, &rd, NULL) && rd > 0) { buf[rd] = 0; content += buf; }
        CloseHandle(hf);
    }
    std::string out; size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        std::string line = content.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? content.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() >= 5 && strncmp(line.c_str(), "mode=", 5) == 0) continue;
        out += line + "\n";
    }
    out += (mode == NetClient::CONN_MODE_USB_ADB) ? "mode=usb_adb\n" : "mode=usb_net\n";
    WCHAR tmp[MAX_PATH]; wcsncpy(tmp, path, MAX_PATH - 1); wcscat(tmp, L".tmp");
    HANDLE hf2 = CreateFile(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (hf2 != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        if (WriteFile(hf2, out.c_str(), (DWORD)out.size(), &wr, NULL)
            && wr == (DWORD)out.size() && FlushFileBuffers(hf2)) {
            CloseHandle(hf2);
            DeleteFile(path);
            if (!MoveFile(tmp, path)) { Log("WriteConfigMode: rename 失败"); DeleteFile(tmp); }
            else Log("WriteConfigMode: 写入 mode=%s", mode ? "usb_adb" : "usb_net");
        } else { CloseHandle(hf2); DeleteFile(tmp); Log("WriteConfigMode: 写失败"); }
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        // 视频帧与状态文字都会自行铺满整窗，不需要系统再用背景刷擦一遍：
        // 否则每次重绘都是「擦背景 → 再铺满」，连续出帧时肉眼可见闪烁。
        return 1;
    case WM_ACTIVATE:
        // 转入后台时暂停解码渲染（仍收包维链），切回前台立即恢复——省下车机上宝贵的单核 CPU。
        g_active = (LOWORD(wp) != WA_INACTIVE);
        Log("window activate active=%d", (int)g_active);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
        if (g_hasFrame && g_renderer) {
            g_renderer->blit(hdc);
        } else {
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            wchar_t txt[128];
            EnterCriticalSection(&g_csStatus);
            wcsncpy(txt, g_statusText, 127); txt[127] = 0;
            LeaveCriticalSection(&g_csStatus);
            SetTextColor(hdc, RGB(0, 200, 255));
            SetBkMode(hdc, TRANSPARENT);
            // 支持多行状态文本（含 \r\n 的排障提示）：DT_SINGLELINE 会忽略 \r\n，
            // 故先以 DT_CALCRECT 量出文本高度，再整体垂直居中绘制。
            RECT tr = rc;
            DrawText(hdc, txt, -1, &tr, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
            int th = tr.bottom - tr.top;
            RECT dr = rc; dr.top += (rc.bottom - th) / 2;
            DrawText(hdc, txt, -1, &dr, DT_CENTER | DT_WORDBREAK);
        }
        // 右上角模式徽标（常驻，点按切换；叠加在视频之上也可见）
        {
            RECT br; GetModeBadgeRect(hwnd, br);
            bool adb = (NetClient::GetMode() == NetClient::CONN_MODE_USB_ADB);
            HBRUSH bg = CreateSolidBrush(adb ? RGB(0, 140, 90) : RGB(40, 90, 160));
            FillRect(hdc, &br, bg); DeleteObject(bg);
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkMode(hdc, TRANSPARENT);
            wchar_t btxt[64];
            wsprintf(btxt, L"模式:%s ▸", adb ? L"ADB" : L"网络");
            DrawText(hdc, btxt, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        // 模式切换 toast（短暂提示，覆盖在最上层）
        if (g_toastUntil && GetTickCount() < g_toastUntil) {
            RECT rc; GetClientRect(hwnd, &rc);
            RECT tb = { rc.left + 40, rc.bottom / 2 - 24, rc.right - 40, rc.bottom / 2 + 24 };
            HBRUSH bg = CreateSolidBrush(RGB(20, 20, 20));
            FillRect(hdc, &tb, bg); DeleteObject(bg);
            SetTextColor(hdc, RGB(120, 255, 160));
            SetBkMode(hdc, TRANSPARENT);
            DrawText(hdc, g_toastText, -1, &tb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (g_toastUntil && GetTickCount() >= g_toastUntil) {
            g_toastUntil = 0;
            KillTimer(hwnd, 1);
            InvalidateRect(hwnd, NULL, FALSE);   // 清除 toast
        }
        return 0;
    case WM_LBUTTONDOWN: {
        // 右上角模式徽标热区：点按在镜像/非镜像态都能切换 usb_adb ↔ usb_net，并触发重连。
        // 命中热区时不转发触摸给手机，避免误触。
        {
            RECT br; GetModeBadgeRect(hwnd, br);
            int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);
            if (mx >= br.left && mx <= br.right && my >= br.top && my <= br.bottom) {
                int nm = (NetClient::GetMode() == NetClient::CONN_MODE_USB_ADB)
                         ? NetClient::CONN_MODE_USB_NET : NetClient::CONN_MODE_USB_ADB;
                NetClient::SetMode(nm);
                g_cfgMode = nm;
                WriteConfigMode(nm);
                if (g_net) g_net->close();   // 强制断开，ConnThread 会用新模式重连
                g_linkAlive = false;
                wcscpy(g_toastText, nm == NetClient::CONN_MODE_USB_ADB
                       ? L"已切换：USB 调试 (ADB 隧道)" : L"已切换：USB 网络共享");
                g_toastUntil = GetTickCount() + 2500;
                SetTimer(hwnd, 1, 400, NULL);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
        }
        // 首帧到达前 letterbox 内容区尚未确立，此刻映射出的坐标与画面比例不符（手机竖屏时偏差很大），直接忽略
        if (!g_hasFrame) break;
        int x = (int)(short)LOWORD(lp);
        int y = (int)(short)HIWORD(lp);
        // 捕获鼠标：手指滑出窗口后仍继续收到 MOVE/UP，避免抬起事件丢失
        SetCapture(hwnd);
        s_touchDown = true;
        s_lastPt.x = x; s_lastPt.y = y;
        float nx = 0, ny = 0;
        computeTouchNorm(hwnd, x, y, nx, ny);
        if (g_net) g_net->sendTouch(0x00, nx, ny);   // DOWN
        break;
    }
    case WM_MOUSEMOVE:
        if ((wp & MK_LBUTTON) && g_hasFrame) {
            // 限流：OS 可能每秒产生上千次 MOVE，全部发送会洪泛网络并加剧抖动；
            // 限到 ~120Hz 足够顺滑，且最后的落点由 WM_LBUTTONUP 保证送达。
            static DWORD s_lastMove = 0;
            DWORD now = GetTickCount();
            if (now - s_lastMove >= 8) {
                s_lastMove = now;
                int x = (int)(short)LOWORD(lp);
                int y = (int)(short)HIWORD(lp);
                s_lastPt.x = x; s_lastPt.y = y;
                float nx = 0, ny = 0;
                computeTouchNorm(hwnd, x, y, nx, ny);
                if (g_net) g_net->sendTouch(0x01, nx, ny); // MOVE
            }
        }
        break;
    case WM_LBUTTONUP: {
        // R10：即使此刻无帧（断连/切后台中）也照发 UP——松手事件丢失会让手机一直停在
        // “按住”状态，后续所有触摸全部错乱；比“可能发出一个无意义 UP”严重得多。
        int x = (int)(short)LOWORD(lp);
        int y = (int)(short)HIWORD(lp);
        float nx = 0, ny = 0;
        computeTouchNorm(hwnd, x, y, nx, ny);
        if (g_net) g_net->sendTouch(0x02, nx, ny);   // UP
        s_touchDown = false;
        ReleaseCapture();
        break;
    }
    case WM_CAPTURECHANGED: {
        // 捕获被系统剥夺（来电/系统弹窗/其他窗口抢焦点）：手指多半已经离开却收不到 UP，
        // 用最后落点补发一次 UP，避免手机端一直停留在“按住”状态。
        if (s_touchDown) {
            s_touchDown = false;
            float nx = 0, ny = 0;
            computeTouchNorm(hwnd, (int)s_lastPt.x, (int)s_lastPt.y, nx, ny);
            if (g_net) g_net->sendTouch(0x02, nx, ny);
            Log("capture lost -> 补发 TOUCH UP");
        }
        break;
    }
    case WM_DESTROY:
        // 退出时若手指还“按着”，补发一次 UP：否则车机端进程已退出、手机端却仍停留在按下状态，
        // 表现为回到手机界面后有一处触摸点一直被压住。
        if (s_touchDown && g_net) {
            float nx = 0, ny = 0;
            computeTouchNorm(hwnd, (int)s_lastPt.x, (int)s_lastPt.y, nx, ny);
            g_net->sendTouch(0x02, nx, ny);
            s_touchDown = false;
        }
        g_running = false;
        PostQuitMessage(0);
        break;
    default:
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    return 0;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPTSTR, int) {
#ifdef TLTP_MALLOC_LOCK
    InitHeapLock();   // R40：最早（多线程启动前）初始化堆分配全局锁，根治 newlib malloc 非线程安全导致的堆损坏崩溃
#endif
    LogInit();
    // R24：尽早装上崩溃捕获。必须早于一切可能崩的调用——
    // 此前连续三次闪退（R21/R22/R23）都只能靠排除法猜，猜错三次。
    CrashLogInit();
    CrashSetStage("WinMain:init");
    InitializeCriticalSection(&g_csStatus);
    Log("WinMain enter");
    Log("build %s %s variant=%s", __DATE__, __TIME__, EXE_TAG);   // R11：启动日志带构建时间，排障先对版本
    // R28：把"这次到底是从哪个路径被启动的"写进日志。
    // SD 卡上的 exe 可能被改名、被挪到别的目录、或车机实际加载的是另一张卡上的旧副本，
    // 没有这行就无法确认车机跑的真的是我以为的那个文件（A/B 对比的前提条件）。
    {
        WCHAR path[MAX_PATH] = {0};
        char  apath[MAX_PATH];
        memset(apath, 0, sizeof(apath));
        if (GetModuleFileName(NULL, path, MAX_PATH)) WToACharBuf(path, apath, sizeof(apath));
        else  strcpy(apath, "<GetModuleFileName failed>");
        Log("exe path = %s", apath);
    }
    // R28：启动时打印可用物理内存。WinCE 车机是固定内存 + 常驻导航进程的封闭环境，
    // "某个版本闪退"很可能是它在 RAM 紧张时段恰好要开更大窗口/更大解码缓冲，
    // 而旧版在同一时刻因为占用小而侥幸通过 —— 有了这行的前后对比才能区分
    // "代码问题"与"资源问题"。成本极低（一次系统调用），但能省掉一轮猜测。
    {
        MEMORYSTATUS ms;
        memset(&ms, 0, sizeof(ms));
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatus(&ms);
        Log("mem: totalPhys=%uKB availPhys=%uKB totalePage=%uKB",
            (unsigned)((ms.dwTotalPhys  + 1023) / 1024),
            (unsigned)((ms.dwAvailPhys  + 1023) / 1024),
            (unsigned)((ms.dwTotalPageFile + 1023) / 1024));
    }

    // R10：单实例保护。双开会让两份 ConnThread 同时连手机、触摸双发、信标端口/日志互踩。
    // R28：互斥名改为按 EXE 路径派生（详见 BuildSingleInstanceName 的说明），
    //      并且**不再静默退出** —— 旧写法 return 2 连窗口都不建，现象跟"闪退"一模一样，
    //      排障时会被当成崩溃去查，白白绕远路。
    WCHAR  szMutexName[MAX_PATH + 16] = {0};
    BuildSingleInstanceName(szMutexName, MAX_PATH + 16);
    HANDLE hSingle = CreateMutex(NULL, TRUE, szMutexName);
    if (!hSingle || GetLastError() == ERROR_ALREADY_EXISTS) {
        char amutex[MAX_PATH + 16];
        memset(amutex, 0, sizeof(amutex));
        WToACharBuf(szMutexName, amutex, sizeof(amutex));
        Log("already running -> exit (single instance guard), mutex=%s", amutex);
        // 必须给出可见反馈：否则用户只看到"点了没反应"，与真闪退无法区分。
        // 标志做成"缺哪个宏就自动降级"：不同版本 WinCE 的 winuser.h 对
        // MB_SETFOREGROUND / MB_TOPMOST 的定义并不一致，硬写会让 CI 直接编译失败，
        // 而为了一个提示框多吃一轮 CI 完全不划算。
#ifndef MB_SETFOREGROUND
#define MB_SETFOREGROUND 0
#endif
#ifndef MB_TOPMOST
#define MB_TOPMOST 0
#endif
        MessageBox(NULL,
            TEXT("tuptup.top 已在运行（或上次没有完全退出）。\r\n")
            TEXT("请先彻底退出后再启动本程序。\r\n\r\n")
            TEXT("若反复出现，请用任务管理器结束残留进程。"),
            TEXT("tuptup.top 单实例保护"),
            MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
        if (hSingle) CloseHandle(hSingle);
        return 2;
    }

    // R14：崩溃定位哨兵。实测车机上日志只有启动横幅就断了，说明进程在 WinMain 早期
    // （窗口创建/消息泵之前）就死了，而那阶段日志全在缓冲区没落盘，什么都看不到。
    // 下面每一步都强制 flush（log.cpp 在启动 3s 内本就逐条flush），断在哪一步一目了然。
    Log("[stage] single-instance ok, pid-ish=%u", (unsigned)GetCurrentProcessId());

    WNDCLASS wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance   = hInst;
    wc.lpszClassName = TEXT("TuptupWinCE");
    wc.hbrBackground = NULL;   // 自行铺满整窗（见 WM_ERASEBKGND），不交给系统擦背景，避免多余擦除导致闪烁
    if (!RegisterClass(&wc)) { Log("RegisterClass failed"); return 1; }
    Log("[stage] RegisterClass ok");

    // R11：窗口铺满物理屏（不再写死 800x480）。800x480 车机行为与旧版一致（客户区=屏高-标题栏）；
    // 更大分辨率的车机（如 1024x600）也能自动铺满，握手上报真实客户区，手机按它出图。
    int scrW = GetSystemMetrics(SM_CXSCREEN);
    int scrH = GetSystemMetrics(SM_CYSCREEN);
    if (scrW < 100 || scrH < 100) { scrW = 800; scrH = 480; }  // 度量异常兜底
    Log("[stage] screen metrics %dx%d", scrW, scrH);
    // R14：全屏窗口创建失败时降级重试。WinCE 车机若正在跑导航/音乐等占内存的程序，
    //全屏 WS_VISIBLE 窗口可能因内存不足创建失败（实测车机日志在此之前就断了，
    // 却因缓冲区未落盘而看不到任何线索）。与其直接退出，不如先试小窗，
    // 仍不行再报错——保证一定能看到带错误码的日志。
    for (int attempt = 0; attempt < 2 && !g_hwnd; attempt++) {
        if (attempt == 0) {
            g_hwnd = CreateWindowEx(0, TEXT("TuptupWinCE"), TEXT("tuptup.top 车机投屏 · 等待手机"),
                WS_VISIBLE | WS_CAPTION | WS_SYSMENU, 0, 0, scrW, scrH, NULL, NULL, hInst, NULL);
        } else {
            Log("[stage] fullscreen window failed (err=%u), retry smaller 640x480",
                (unsigned)GetLastError());
            g_hwnd = CreateWindowEx(0, TEXT("TuptupWinCE"), TEXT("tuptup.top 车机投屏 · 等待手机"),
                WS_VISIBLE | WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, 640, 480,
                NULL, NULL, hInst, NULL);
        }
    }
    if (!g_hwnd) {
        // R14：把 WinCE 最后一个错误码也记下来。WinCE 上 CreateWindowEx 失败最常见是
        // 内存不足（车机 RAM 紧张 + 前台导航程序占用）或窗口类注册问题，
        // 只记 "failed" 完全无法区分。
        DWORD err = GetLastError();
        Log("CreateWindowEx failed, GetLastError=%u (%s), screen=%dx%d",
            (unsigned)err,
            err == ERROR_NOT_ENOUGH_MEMORY ? "ERROR_NOT_ENOUGH_MEMORY"
            : err == ERROR_CLASS_DOES_NOT_EXIST ? "ERROR_CLASS_DOES_NOT_EXIST"
            : err == ERROR_OUTOFMEMORY ? "ERROR_OUTOFMEMORY" : "other",
            scrW, scrH);
        return 1;
    }
    Log("[stage] CreateWindowEx ok");
    Log("window created");
    RECT crc; GetClientRect(g_hwnd, &crc);
    if (crc.right > 0)  g_cliW = crc.right;
    if (crc.bottom > 0) g_cliH = crc.bottom;
    Log("client area %dx%d (handshake 上报此尺寸)", g_cliW, g_cliH);

#ifndef TLTP_SAFE_RENDERER
    g_renderer = new Renderer(g_hwnd);
#else
    g_renderer = NULL;
    Log("SAFE: Renderer 构造跳过 (g_renderer=NULL)");
#endif
#ifndef TLTP_SAFE_NETCLIENT
    g_net = new NetClient();
#else
    g_net = NULL;
    Log("SAFE: NetClient 构造跳过 (g_net=NULL)");
#endif
    CrashSetStage("WinMain:netInit");
    Log("renderer+net created (WSAStartup done)");
    // 预读 config（IP + mode），使车机启动即应用所选连接模式
    // R-debug：读取结果同时缓存到全局 g_cfgIP，ConnThread 直接复用，避免其内再调 readConfig（真车闪退点）
    g_cfgIP = readConfig();
    if (g_cfgMode != NetClient::GetMode()) NetClient::SetMode(g_cfgMode);
    Log("WinMain: 预读 config -> cfgIP='%s' mode=%s port=%d", g_cfgIP.c_str(), NetClient::ModeName(), g_cfgPort);

    // 启动 UDP 自动发现（监听手机广播的 IP）
    NetClient::StartDiscovery();
    CrashSetStage("WM:preDiscLog");
    Log("discovery started");
    CrashSetStage("WM:postDiscLog");

    // 连接管理放到后台线程，主线程只跑消息泵 → 窗口可正常绘制/关闭，不再“启动卡死”
    // R23 关键修复：显式保留 128KB 线程栈（WinCE 忽略 dwStackSize，默认只有 64KB，
    // ConnThread 栈上有多个 std::string/std::vector，一进去就溢出→ 进程瞬间消失，
    // 日志恰好停在上一行 "discovery started"。详见 thread.h 的完整说明。
    // R22：补 CreateThread 失败检查。此前失败会静默无日志 → 界面正常但永远不连，
    // 与"启动即闪退"症状混淆，排障方向被带偏。
#if defined(TLTP_DELAY_CONN)
    // test8：延迟 3 秒再创建 ConnThread——验证闪退是否与"启动初期系统/驱动仍在忙"的
    // 时序竞争相关（R13 同机同版 13:34 三连通过、15:53 闪退，故障呈状态相关性）。
    Log("[dbg] WinMain: test8 延迟 3s 再创建 ConnThread…");
    Sleep(3000);
    Log("[dbg] WinMain: 延迟结束，创建 ConnThread");
#endif
    CrashSetStage("WM:spawnConn");
    g_hConnThread = TltpCreateThread(ConnThread, NULL);
    if (!g_hConnThread) Log("FATAL: ConnThread CreateThread 失败 (err=%u), 仅界面运行", (unsigned)GetLastError());
    else Log("ConnThread created");
    CrashSetStage("WM:connSpawned");

    // 主线程：永久消息泵
    MSG msg;
    CrashSetStage("WM:pump");
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    Log("message pump exited, cleanup");
    // 退出顺序至关重要：必须让后台线程真正停下来，才能销毁它们仍在使用的对象。
    // R20 致命修复：原代码 WaitForSingleObject 超时后只 Log 一句 warning 就**继续销毁**，
    //   而后台线程确实可能超时：
    //   · ADB 模式单个候选一次 connect 最长阻塞 60s（adb.cpp 的 60s 授权等待窗口）
    //   · SubnetScanThread 一轮全段扫描最坏 254×(60ms+8ms)≈17s，而 StopDiscovery 只等 8s
    //   超时后线程仍在调SetStatus / renderer->present，此时 delete g_renderer、
    //   DeleteCriticalSection(&g_csStatus) 就是 use-after-free → 退出崩溃 / 死锁。
    // 修法：任一线程 join 超时**就不再销毁任何对象**，直接结束进程 ——
    //   进程退出由OS 回收全部内存，比踩 use-after-free 安全得多（宁可少一次正常清理）。
    bool safeToDestroy = true;
    if (g_hConnThread) {
        if (WaitForSingleObject(g_hConnThread, 6000) == WAIT_TIMEOUT) {
            Log("warn: conn thread join timeout — 跳过销毁，直接退出避免 use-after-free");
            safeToDestroy = false;
        }
        CloseHandle(g_hConnThread); g_hConnThread = NULL;
    }
    if (safeToDestroy) {
        NetClient::StopDiscovery();     // 内部等待信标/扫描线程退出并回收句柄
    } else {
        Log("warn: 跳过 StopDiscovery 与对象销毁（后台线程可能仍在运行）");
    }
    if (safeToDestroy) {
        if (g_net) { g_net->close(); delete g_net; g_net = NULL; }
        if (g_renderer) { delete g_renderer; g_renderer = NULL; }
        DeleteCriticalSection(&g_csStatus);
    }
    Log("==== tuptup.top exit ====");
    return 0;
}

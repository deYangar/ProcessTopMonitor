// plugin_main.cpp — ITMPlugin implementation + data pipeline + crash guards
// Skeleton disciplines inherited from PNM (issue-level lessons kept):
//   - VEH + invalid-param handler + WER LocalDumps, all installed in
//     InitOnce BEFORE the first window is created (issue #7). The host's
//     unhandled-exception filter slot is NOT taken (see InitCrashHandlers)
//   - InitOnce double entry (OnInitialize / EI_CONFIG_DIR / first
//     DataRequired) for 1.85/1.86 host differences (issue #12)
//   - TimerQueue tick with CAS re-entrancy guard; cross-thread data only
//     via the m_data_lock snapshot + PostMessage (0xc0000374 lessons)
//   - double-buffered tooltip text (torn-read protection)
#include "plugin_main.h"
#include "options_dialog.h"
#include "utils.h"
#include <shellapi.h>
#include <commctrl.h>
#include <process.h>   // _beginthreadex（退出前先停：停会话放工作线程）

#pragma comment(lib, "comctl32.lib")   // SetWindowSubclass（退出前先停，TM 主窗子类化）

// ============================================================
// crash diagnostics (PNM-inherited, zero-CRT logging path)
// ============================================================

// 崩溃转储开关（设置页「崩溃时自动保存转储」，默认开；settings.json
// "crash_dumps"）。语义对齐 PNM issue #20：开关只管「转储」——本插件自己
// 不写转储（见 InitCrashHandlers），转储只有 WER LocalDumps 一处，随开关
// 登记或撤销；crash.log 是纯文本小日志、定位崩溃原因的底线证据，保持
// 常开不受开关控制。C-1（2026-11-25 审查）：进程内旗标已删——b10dbc6
// 删掉 PtmCrashHandler 后它只剩存和读没有任何消费方，真正生效的状态在
// WER 登记里（设置页读 settings.crash_dumps，不读旗标）

// 进程内异常 hook 的登记句柄（装/摘见 InitCrashHandlers /
// UninstallCrashHandlers）。两类 hook 的归属不同，卸载时的处置也不同：
//
// VEH 挂在进程级链表里。DLL 被 TM FreeLibrary 后若不摘，任何 first-chance
// 异常的分发会跳进已解除映射的代码页——链表里的悬空指针让
// RtlpCallVectoredHandlers 二次 AV 无限循环，进程被 WER 当崩溃收场、落
// dump（pid 33228 退出 dump 实锤：
// <Unloaded_ProcessTopMonitor.dll>+0x42990 in RtlpCallVectoredHandlers）。
// 所以句柄必须留住，显式卸载时按句柄摘。
//
// invalid-parameter handler 不是全进程单槽：/MT 下槽在本 DLL 自己的 CRT
// 数据里，别的模块调不到，卸载后也没人引用——不需要配对还原。
//
// SetUnhandledExceptionFilter（未处理异常过滤器）本插件不装，2026-11-25
// 起（PNM 5331c78 同款，方案 docs/plans/2026-11-25-未处理异常过滤器核对与
// 修法方案.md）。那个槽全进程只有一个，而且是宿主的：TM 启动时就装了
// 自己的（TrafficMonitor.cpp 的 CTrafficMonitorApp 构造调 crashtool.cpp 的
// StartCrashReport，写 %TEMP% 转储 + 弹崩溃对话框）。插件占上去，TM 这套就整个失效——真
// 崩溃时没有对话框、主程序自己的转储也不保存（与 PNM 版本、系统版本都
// 无关）。「存旧值、卸载时还原」也不成立：TM 的 ~CPluginManager 是正序
// 卸载，兄弟插件先卸，旧值多半已是死地址；本机（Win11 26300）实测
// 死地址写不进槽（系统拒收后槽变 NULL），宿主过滤器照样丢
static PVOID s_veh_handle = nullptr;                       // Add 的返回句柄

// 进程正在退出（Win8+，其它线程已被系统结束）——DllMain(DETACH) 置位，
// 声明见 utils.h。EtwFileCollector::StopForUnload 的退出分支据此一个会话
// 都不停（ControlTraceW(STOP) 的系统信息采集会调进已卸载模块，每次托盘
// 退出必崩，PNM issue #20 实锤）。
volatile bool g_ptm_exit_threads_dead = false;

// 「退出前先停」已装上（TM 主窗已子类化）。声明见 utils.h；只在 UI 线程
//（watchdog 心跳 / ExitWatchProc）读写。
std::atomic<bool> g_ptm_exit_watch_armed{ false };

// serious-code gate（VEH 用）
static bool PtIsSeriousCrash(DWORD code) {
    static const DWORD serious[] = {
        0xC0000005, 0xC000001D, 0xC000008C, 0xC0000094, 0xC00000FD,
        0xC0000374, 0xC0000409, 0xC0000139, 0xC0000135, 0xC0000142,
    };
    for (DWORD c : serious) if (code == c) return true;
    return false;
}

// crash.log append (pure Win32 zero-CRT path, VEH 用)
static void PtAppendCrashLog(EXCEPTION_POINTERS* ep, DWORD code,
                             void* const* stack, USHORT nstack) {
    auto hexw = [](wchar_t* out, unsigned long long v, int nd) {
        for (int i = nd - 1; i >= 0; i--) { out[i] = L"0123456789abcdef"[v & 0xF]; v >>= 4; }
        out[nd] = 0;
    };
    auto decw = [](wchar_t* out, unsigned long long v) {
        wchar_t tmp[24]; int i = 0;
        if (v == 0) tmp[i++] = L'0';
        while (v && i < 23) { tmp[i++] = L"0123456789"[v % 10]; v /= 10; }
        for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
        out[i] = 0;
    };
    wchar_t dir[MAX_PATH] = L"";
    if (!PTM_GetDebugDir(dir, MAX_PATH)) return;
    size_t dlen = wcslen(dir);
    static const wchar_t lsuf[] = L"\\crash.log";
    size_t llen = (sizeof(lsuf) / sizeof(wchar_t)) - 1;
    if (dlen + llen >= MAX_PATH) return;
    wchar_t logpath[MAX_PATH];
    memcpy(logpath, dir, dlen * sizeof(wchar_t));
    memcpy(logpath + dlen, lsuf, (llen + 1) * sizeof(wchar_t));
    HANDLE hLog = CreateFileW(logpath, FILE_APPEND_DATA, FILE_SHARE_READ,
                              nullptr, OPEN_ALWAYS, 0, nullptr);
    if (hLog == INVALID_HANDLE_VALUE) return;
    auto wr = [&](const wchar_t* s) {
        DWORD w = 0;
        WriteFile(hLog, s, (DWORD)wcslen(s) * sizeof(wchar_t), &w, nullptr);
    };
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t hh[4], mm[4], ss[4], cx[9], ax[17], th[12];
    decw(hh, st.wHour); decw(mm, st.wMinute); decw(ss, st.wSecond);
    hexw(cx, code, 8);
    hexw(ax, (unsigned long long)ep->ExceptionRecord->ExceptionAddress, 16);
    decw(th, GetCurrentThreadId());
    wr(L"["); wr(hh); wr(L":"); wr(mm); wr(L":"); wr(ss);
    wr(L"] CRASH code=0x"); wr(cx);
    wr(L" addr=0x"); wr(ax);
    wr(L" thread="); wr(th);
    for (USHORT si = 0; si < nstack; si++) {
        wr(L" st=");
        wchar_t sx[17];
        hexw(sx, (unsigned long long)stack[si], 16);
        wr(sx);
    }
    wr(L"\n");
    CloseHandle(hLog);
}

// C-8 治本（2026-11-10 审查）：VEH 第一机会只轻量记 crash.log，不写转储
// ——第一机会能看到一切异常，包括宿主/兄弟插件用 SEH __try 正常消化的
// 0xC0000005（探活类代码、CRT 内部重试），此时写 dump 会把真崩溃现场
// 顶替掉（诊断污染）。本插件自己也不写 dump：未被处理的异常由 TM 自带
// 的崩溃处理落 %TEMP% 转储，另有 WER LocalDumps（见 ApplyWerLocalDumps）
static LONG WINAPI PtmVehHandler(EXCEPTION_POINTERS* ep) {
    // crash.log 常开（开关只管转储，见 s_crash_dumps_on 注释）；有 serious
    // 判定 + 10s 同址去重闸，第一机会高频路径的记录量可控
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!PtIsSeriousCrash(code)) return EXCEPTION_CONTINUE_SEARCH;

    // de-dupe: same code+address within 10s（第一机会高频路径的记录闸）
    static DWORD s_last_code = 0;
    static void* s_last_addr = nullptr;
    static ULONGLONG s_last_tick = 0;
    ULONGLONG now = GetTickCount64();
    if (code == s_last_code && ep->ExceptionRecord->ExceptionAddress == s_last_addr &&
        now - s_last_tick < 10000)
        return EXCEPTION_CONTINUE_SEARCH;
    s_last_code = code;
    s_last_addr = ep->ExceptionRecord->ExceptionAddress;
    s_last_tick = now;

    void* stack[24] = {};
    USHORT nstack = CaptureStackBackTrace(2, 24, stack, nullptr);
    PtAppendCrashLog(ep, code, stack, nstack);
    return EXCEPTION_CONTINUE_SEARCH;
}

// CRT invalid-parameter handler: log + failfast exactly like the CRT would
static void PtmInvalidParamHandler(const wchar_t* expr, const wchar_t* func,
                                   const wchar_t* file, unsigned line, uintptr_t) {
    // crash.log 常开（开关只管转储）；failfast 照旧，保持 CRT 语义不变
    static volatile LONG s_in_handler = 0;
    if (InterlockedIncrement(&s_in_handler) > 1)
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    void* stack[24] = {};
    USHORT nstack = CaptureStackBackTrace(2, 24, stack, nullptr);
    wchar_t path[MAX_PATH] = L"";
    if (PTM_GetDebugDir(path, MAX_PATH) && path[0]) {
        static const wchar_t suffix[] = L"\\crash.log";
        size_t plen = wcslen(path);
        size_t slen = (sizeof(suffix) / sizeof(wchar_t)) - 1;
        if (plen + slen < MAX_PATH) {
            wchar_t full[MAX_PATH];
            memcpy(full, path, plen * sizeof(wchar_t));
            memcpy(full + plen, suffix, (slen + 1) * sizeof(wchar_t));
            HANDLE hFile = CreateFileW(full, FILE_APPEND_DATA, FILE_SHARE_READ,
                                       nullptr, OPEN_ALWAYS, 0, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                auto wr = [&](const wchar_t* s) {
                    DWORD w = 0;
                    WriteFile(hFile, s, (DWORD)wcslen(s) * sizeof(wchar_t), &w, nullptr);
                };
                wr(L"INVALID_PARAM expr=");
                wr(expr ? expr : L"(null)");
                wr(L" func=");
                wr(func ? func : L"(null)");
                wr(L" file=");
                wr(file ? file : L"(null)");
                wchar_t lb[16];
                unsigned v = line;
                int i = 0;
                if (v == 0) lb[i++] = L'0';
                while (v && i < 15) { lb[i++] = L"0123456789abcdef"[v & 0xF]; v >>= 4; }
                wchar_t rb[16]; int j = 0;
                while (i > 0) rb[j++] = lb[--i];
                rb[j] = 0;
                wr(L" line=0x");
                wr(rb);
                for (USHORT si = 0; si < nstack; si++) {
                    wr(L" st=");
                    uintptr_t a = (uintptr_t)stack[si];
                    wchar_t hx[20];
                    int hi = 0;
                    do { hx[hi++] = L"0123456789abcdef"[a & 0xF]; a >>= 4; } while (a && hi < 18);
                    wchar_t hr[20]; int hj = 0;
                    while (hi > 0) hr[hj++] = hx[--hi];
                    hr[hj] = 0;
                    wr(hr);
                }
                wr(L"\n");
                CloseHandle(hFile);
            }
        }
    }
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

// WER LocalDumps: kernel-level dumps independent of in-process handlers.
// 开（on）：注册 DumpFolder=本插件 debug\werdumps（3 份 minidump 滚动）。
// 关（off）：仅当登记是我们写的（DumpFolder 指向本插件目录）时撤销，
// 兄弟插件 PNM 的登记原样保留——登记与归属判定抽在 utils.h（root/key
// 可注入，生产传 HKLM+真实键，自动化验证传 HKCU 临时键不碰真实登记），
// 64 位注册表视图纪律也收在那边（WER 只读 64 位视图，x86 版同登）。
// 返回分支的处置结果，供设置窗「写不进去/删不掉」提示（B-2，2026-11-25
// 审查：开启方向接住 PTM_WerRegister 的返回值，失败不再装作已开启）
static PtmWerUnreg ApplyWerLocalDumps(bool on) {
    wchar_t our_dir[MAX_PATH] = L"";
    if (PTM_GetDebugDir(our_dir, MAX_PATH) && our_dir[0]) {
        // L-1（2026-11-25 审查）：目录路径 227~235 字符时 wcscat_s 固定
        // 缓冲溢出 → invalid-param failfast（启动必走本函数）。放不下就
        // 跳过本次登记/撤销（深层安装目录的 WER 转储如实降级不可用）
        static const wchar_t suf[] = L"\\werdumps";
        size_t len = wcslen(our_dir), slen = (sizeof(suf) / sizeof(wchar_t)) - 1;
        if (len + slen < MAX_PATH)
            memcpy(our_dir + len, suf, (slen + 1) * sizeof(wchar_t));
        else
            our_dir[0] = 0;
    }
    if (on) {
        if (our_dir[0]) {
            CreateDirectoryW(our_dir, nullptr);
            return PTM_WerRegister(HKEY_LOCAL_MACHINE, PTM_WerLocalDumpsKey(), our_dir)
                       ? PTM_WER_REMOVED : PTM_WER_REG_FAILED;
        }
        return PTM_WER_REMOVED;
    }
    return PTM_WerUnregister(HKEY_LOCAL_MACHINE, PTM_WerLocalDumpsKey());
}

// 崩溃转储开关的应用入口（WER 注册同步翻转），启动路径与设置页
// 「确定」路径共用。hint_parent 非空 = 用户刚在设置窗里操作的：开启方向
// 写不进去、关闭方向删不掉（都是非提权进程写不了 HKLM）就明说，不然用户
// 拨了开关状态不动，以为开关坏了（PNM issue #20 同款；B-2 补齐开启方向）
void CProcessTopPlugin::SetCrashDumps(bool on, void* hint_parent) {
    if (on) {
        if (ApplyWerLocalDumps(true) != PTM_WER_REMOVED && hint_parent) {
            MessageBoxW((HWND)hint_parent,
                TR(L"崩溃转储已开启，但写入系统转储登记需要管理员权限，本次未能生效。请以管理员身份运行一次 TrafficMonitor，再回到这里开一次。"),
                TR(L"插件设置"), MB_OK | MB_ICONWARNING);
        }
        return;
    }
    if (ApplyWerLocalDumps(false) == PTM_WER_REMOVE_FAILED && hint_parent) {
        MessageBoxW((HWND)hint_parent,
            TR(L"崩溃转储已关闭，但移除系统里的转储登记需要管理员权限。请以管理员身份运行一次 TrafficMonitor，再回到这里关一次。"),
            TR(L"插件设置"), MB_OK | MB_ICONWARNING);
    }
}

void CProcessTopPlugin::InitCrashHandlers() {
    // 只装两类进程内 hook，不碰宿主的未处理异常过滤器单槽（缘由见
    // s_veh_handle 的注释）。C-8：VEH（第一机会）只记 crash.log；转储
    // 由 TM 自带的崩溃处理和下面的 WER LocalDumps 负责。
    // invalid-param 不存旧值：/MT 下槽在本 DLL 自己的 CRT 里，卸载后没人
    // 引用，不存在「还原给别人」的问题
    s_veh_handle = AddVectoredExceptionHandler(1, PtmVehHandler);
    _set_invalid_parameter_handler(PtmInvalidParamHandler);
    // 默认开；LoadSettings 后 SetCrashDumps 按配置校正。启动语境无 UI 可
    // 提示，登记失败（非提权）在此静默——设置页打开时按实况提示（B-2）
    ApplyWerLocalDumps(true);
}

void CProcessTopPlugin::UninstallCrashHandlers(bool free_library) {
    // VEH 只在显式卸载（FreeLibrary，DllMain DETACH 的 reserved == NULL）
    // 时按句柄摘：DLL 的代码页马上要解除映射，链表里留着它就是死节点。
    // 进程退出分支（reserved != NULL）不摘——所有模块都留到进程结束，
    // 钩子始终有效，摘了反而丢掉退出收尾阶段后续崩溃的 crash.log 记录
    //（PNM 5331c78 同款）。
    // 未处理异常过滤器和 invalid-param 这里都不动：前者本插件没占过；
    // 后者的槽随本 DLL 一起消失
    if (free_library && s_veh_handle) {
        RemoveVectoredExceptionHandler(s_veh_handle);   // by handle，精确摘除
        s_veh_handle = nullptr;
    }
}

// ============================================================
// 「退出前先停」ETW 会话 + 「退出前先收」（PNM issue #20 平移 + X-1 治本）
// ControlTraceW(STOP) 只在进程完好时发出：TM 的手动退出（托盘退出、主窗
// 关闭、「已在运行」对话框的退出）最后都走主窗 WM_CLOSE——那一刻进程完
// 好、系统组件都在、线程都活着。在 TM 主窗上装 comctl32 子类，收到
// WM_CLOSE 先做一轮「退出前先收」（等在飞 tick 收尾 → 停 ETW → 停 GPU →
// 落盘脏设置）再放行；退出阶段（DllMain）由 StopForUnload 的 FreeLibrary
// 分支兜底（X-3 治本：不再解锁消费者，让它留在 ProcessTrace 内核调用里
// 等 ExitProcess 整体回收），正常退出不再被系统记成崩溃、不再每次落 WER
// 转储。关机/注销不走 WM_CLOSE：WM_QUERYENDSESSION 只落盘（关机可能被取消），
// WM_ENDSESSION 确认会话结束后才停定时器 / 采集，同一子类里接住。
//
// 安装时机（PNM 三版演进收口后的形态）：TM 主窗创建晚于插件加载、取数
// 不在主线程，PNM 最终用「插件自己的隐形窗口每秒试装」。PTM 已有等价
// 心跳——watchdog 窗（UI 线程 message-only，1s WM_TIMER，A1 治本产物）
// ——直接在那里调 TryArmExitWatch，不再多建窗口。
// ============================================================
namespace {
// TM 主窗类名：写死在 TrafficMonitor 源码 stdafx.h 的 APP_CLASS_NAME，
// TM 自己也用它找上一实例。类名对不上就装不上，退回「退出时不关、
// 下次启动接管」（不崩，只是留一个会话）。
const wchar_t kTmMainClass[] = L"TrafficMonitor_r7XZaS4p";
constexpr UINT_PTR kExitWatchSubclassId = 0x50544D45;   // 'PTME'
// WM_CLOSE 后停会话的主线程等待上限（X-2，2026-11-25 审查）：必须大于
// Stop() 自身上限（等消费者 3s + join 余量）+ 在飞 tick 的 Start 长尾，
// 两侧对齐后「主线程放弃 × 工作线程还在跑」的赛跑窗口才真正到不了。
// 退出时多等几秒没有代价，丢下线程才有
constexpr DWORD kEtwExitStopMaxWaitMs = 6000;
// 关机/注销（WM_ENDSESSION）语境的等待上限（L-3）：系统给应用的时间有限
//（超时会被强杀），落盘必做、停会话尽力而为，停不完留给下次启动按名接管
constexpr DWORD kEtwExitEndSessionWaitMs = 1500;
HWND g_tm_main_hwnd = nullptr;        // 已装上退出监听的 TM 主窗（UI 线程读写）
HWND g_tm_main_candidate = nullptr;   // 找到的 TM 主窗，省得每次枚举（UI 线程读写）
}

// 是不是本进程的 TM 主窗：同进程 + 类名匹配。句柄值会被系统回收再分配
// 给别的窗口，所以每次用之前都重新认一遍，不凭记下来的句柄直接装。
static bool PtIsTmMainWindow(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return false;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    return wcscmp(cls, kTmMainClass) == 0;
}

// 同进程、类名匹配的顶层窗口（不限线程）
static HWND PtFindTmMainWindow() {
    struct Ctx { HWND found; } ctx{ nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!PtIsTmMainWindow(h)) return TRUE;
        reinterpret_cast<Ctx*>(lp)->found = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

// comctl32 子类，和锚窗跟随同一套框架：GWLP_WNDPROC 链头是通用控件库的
// 中性过程，本方过程地址不被任何一方持有，摘除就是从表里删节点。
static LRESULT CALLBACK ExitWatchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR, DWORD_PTR) {
    if (msg == WM_CLOSE) {
        CProcessTopPlugin::Instance().StopEtwForExit();
    } else if (msg == WM_ENDSESSION) {
        // L-3（2026-11-26 补测修正）：关机/注销不走 WM_CLOSE。系统先发
        // WM_QUERYENDSESSION 询问——之后关机是可能被取消的（别的程序拒绝、
        // 用户取消）；那一刻只落盘。WM_ENDSESSION（wParam 非零）才是「会话
        // 确实要结束」，此刻才停定时器 / 采集：停早了，关机被取消后 TM 还
        // 在跑，本插件却已经不再刷新、会话也不再重启，直到 TM 重启
        if (wp) CProcessTopPlugin::Instance().OnSessionEnding();
    } else if (msg == WM_QUERYENDSESSION) {
        CProcessTopPlugin::Instance().FlushDirtySettings();
    } else if (msg == WM_NCDESTROY) {
        // 窗口销毁：comctl32 随窗口清理子类表，这里只清状态。TM 不重建
        // 主窗；真出现了新主窗，watchdog 心跳重新开始找。
        g_tm_main_hwnd = nullptr;
        g_tm_main_candidate = nullptr;
        g_ptm_exit_watch_armed = false;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void CProcessTopPlugin::TryArmExitWatch() {
    // 只在 UI 线程上被调（watchdog 窗的 1s 心跳）。已装上直接短路：心跳
    // 每秒一次，此处纳秒级
    if (g_ptm_exit_watch_armed.load(std::memory_order_relaxed)) return;
    HWND tm = g_tm_main_candidate;
    if (!tm || !PtIsTmMainWindow(tm)) {
        tm = PtFindTmMainWindow();
        if (!tm) return;
        g_tm_main_candidate = tm;
    }
    // 必须在 TM 主窗属主线程上装（comctl32 子类按窗口+线程生效）；万一
    // watchdog 不在属主线程（理论场景），装不上=退回「退出时不关」，不崩
    if (GetWindowThreadProcessId(tm, nullptr) != GetCurrentThreadId()) return;
    if (!SetWindowSubclass(tm, ExitWatchProc, kExitWatchSubclassId, 0)) return;
    g_tm_main_hwnd = tm;
    g_ptm_exit_watch_armed = true;
    m_etw.LogNote(L"exit watch armed on TM main window (WM_CLOSE stops the ETW session before exit)");
}

void CProcessTopPlugin::RemoveExitWatch() {
    // 从通用控件库的子类表摘本节点；表空自动还原原过程
    HWND tm = g_tm_main_hwnd;
    g_tm_main_hwnd = nullptr;
    if (tm && IsWindow(tm)) RemoveWindowSubclass(tm, ExitWatchProc, kExitWatchSubclassId);
    g_tm_main_candidate = nullptr;
    g_ptm_exit_watch_armed = false;
}

void CProcessTopPlugin::StopEtwForExit() {
    // 幂等单向锁存：TM 主窗 WM_CLOSE 之后没有「取消退出」这条路（OnClose
    // 恒退出），第二次不会来；锁存同时是 RefreshTick 重启抑制的总闸（X-4）
    if (m_etw_exit_stop_started.exchange(true)) return;
    ExitCollect(kEtwExitStopMaxWaitMs);
}

void CProcessTopPlugin::OnSessionEnding() {
    // L-3：WM_ENDSESSION（wParam 非零）——系统已确认会话结束，进程随时可能
    // 被终止。若 WM_CLOSE 已先到（先收已做完）这里直接短路；落盘必做、停
    // 会话尽力而为（系统给应用的时间有限，等待上限压到 1.5s），停不完的
    // 会话留给下次启动按名接管
    if (m_etw_exit_stop_started.exchange(true)) return;
    ExitCollect(kEtwExitEndSessionWaitMs);
}

void CProcessTopPlugin::FlushDirtySettings() {
    // L-3（2026-11-26 补测修正）：WM_QUERYENDSESSION——系统在问「能不能
    // 关机」，关机可能被取消。这里不做任何会让仍在运行的进程停摆的动作
    //（不停定时器、不停采集、不上退出锁存），只把右键菜单改动的脏设置
    // 落盘：万一后面的收尾被强杀来不及做，改动也不丢
    if (g_shutting_down) return;
    if (!m_settings_dirty) return;
    SaveWindowConfigsNow();
    m_settings_dirty = false;
    m_etw.LogNote(L"session end query: dirty settings flushed (timers and collectors left running)");
}

void CProcessTopPlugin::ExitCollect(DWORD etw_wait_ms) {
    if (g_shutting_down) return;   // 已经在卸载收尾里，交给 StopForUnload()
    ULONGLONG t0 = GetTickCount64();
    m_etw.LogNote(L"exit collect: stopping tick/GPU/ETW + saving dirty settings before TM exits (etw budget %u ms)",
                  (unsigned)etw_wait_ms);
    // 1) 停刷新/补拍 timer 并同步等在飞的一拍收尾（X-1 治本主刀）：
    //    DllMain 到来时不再有在飞回调可跑进已解除映射的 DLL 代码。tick
    //    回调只 PostMessage、不依赖 UI 线程，此处同步等待不会互等；回调
    //    各段有界（ETW Start 最坏 ~4.5s、GPU 冷启动 +50ms、PDH 采集 ms 级）。
    //    先停 timer 再停 ETW：停 ETW 的工作线程不再跟在飞 tick 抢
    //    m_lifecycle_mutex（X-2 列举的「tick 在 Start 里持锁 4.5s，停会话
    //    线程在锁上排队」的长尾随之消除）
    StopRefreshTimer(true);
    StopKickTimer(true);
    // 2) 停 ETW 会话（工作线程）：ControlTraceW(STOP) 让系统做一轮信息
    //    采集（显卡、网卡、磁盘、服务……），耗时不确定。等待上限大于
    //    Stop() 自身上限（X-2：主线程先放弃 = 丢下还在跑的停会话线程，
    //    FreeLibrary 后对同一 std::thread 一边 join 一边 detach + 用已
    //    析构的锁，大概率崩）
    HANDLE h = (HANDLE)_beginthreadex(nullptr, 0, EtwEarlyStopThread, this, 0, nullptr);
    if (!h) {
        m_etw.Stop();   // 建线程失败（资源枯竭）：同步停，Stop 自身有界
        m_etw.LogNote(L"ETW session stopped before exit (sync, %llu ms)", GetTickCount64() - t0);
    } else {
        bool finished = WaitForSingleObject(h, etw_wait_ms) == WAIT_OBJECT_0;
        CloseHandle(h);
        if (finished)
            m_etw.LogNote(L"ETW session stopped before exit (%llu ms)", GetTickCount64() - t0);
        else
            // X-2③：如实描述——工作线程还卡在 Stop 里（消费者 3s 未退），
            // 后续 DllMain 的 StopForUnload 兜底（不停会话、不解锁），线程
            // 被丢下，映像解除映射后仍有落进已卸载代码的极窄理论窗口
            m_etw.LogNote(L"ETW stop did not finish within %u ms; unload fallback takes over (worker may be left running)",
                          (unsigned)etw_wait_ms);
    }
    // 3) 停 GPU（X-1 同源）：tick 已死，PDH 查询句柄 / m_fmt_buf 不再有
    //    并发用户后才关
    m_gpu.EnsureStopped();
    // 4) 脏设置落盘（B-1）：右键菜单改动只置脏标志，落盘全靠 watchdog
    //    1s 心跳 + 30s 节流——最后一次改动到节盘点之间退出即丢，退出链
    //    上补最终落盘
    if (m_settings_dirty) {
        SaveWindowConfigsNow();
        m_settings_dirty = false;
    }
}

unsigned __stdcall CProcessTopPlugin::EtwEarlyStopThread(void* param) {
    auto* self = static_cast<CProcessTopPlugin*>(param);
    self->m_etw.Stop();
    return 0;
}

// ============================================================
// CTopItem — taskbar item (CPU Top1)
// ============================================================

wchar_t CTopItem::s_top_name[2][48] = { { L"-" }, { L"-" } };
wchar_t CTopItem::s_top_value[2][32] = { { L"--" }, { L"--" } };
std::atomic<int> CTopItem::s_top_cur{ 0 };
bool CTopItem::s_show_item = true;
COLORREF CTopItem::s_value_color = 0;
bool CTopItem::s_has_value_color = false;

const wchar_t* CTopItem::GetItemName() const { return L"Top"; }
const wchar_t* CTopItem::GetItemId() const { return L"ProcTop01"; }
const wchar_t* CTopItem::GetItemLableText() const { return L""; }
// C-6：前台板指针——下一次发布（≥250ms）前有效，宿主当帧消费契约不变
const wchar_t* CTopItem::GetItemValueText() const {
    return s_top_value[s_top_cur.load(std::memory_order_acquire)];
}
const wchar_t* CTopItem::GetItemValueSampleText() const { return L"chrome.exe 32.4%"; }

int CTopItem::GetItemWidth() const { return 120; }

int CTopItem::GetItemWidthEx(void* hDC) const {
    HDC hdc = (HDC)hDC;
    const wchar_t* sample = L"abcdefghijkl.. 99.9%";
    SIZE sz{};
    GetTextExtentPoint32W(hdc, sample, (int)wcslen(sample), &sz);
    return sz.cx;
}

void CTopItem::DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) {
    HDC hdc = (HDC)hDC;
    COLORREF color = s_has_value_color ? s_value_color
                                       : (dark_mode ? RGB(255, 255, 255) : RGB(0, 0, 0));
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);

    wchar_t name[48];
    wchar_t value[32];
    // C-6：acquire 取前台板快照（单帧内两列读同一板，无撕裂）
    int cur = s_top_cur.load(std::memory_order_acquire);
    wcsncpy_s(name, 48, s_top_name[cur], _TRUNCATE);
    wcsncpy_s(value, 32, s_top_value[cur], _TRUNCATE);

    // 右列：占用，右对齐
    SIZE sz_v{};
    GetTextExtentPoint32W(hdc, value, (int)wcslen(value), &sz_v);
    RECT rc_v = { x + w - sz_v.cx, y, x + w, y + h };
    DrawTextW(hdc, value, -1, &rc_v, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // 左列：Top1 进程名，动态截断防重叠
    int avail = (x + w - sz_v.cx - 3) - x;
    SIZE sz_n{};
    GetTextExtentPoint32W(hdc, name, (int)wcslen(name), &sz_n);
    std::wstring left = name;
    if (sz_n.cx > avail && avail > 0) {
        SIZE sz_dot{};
        GetTextExtentPoint32W(hdc, L"..", 2, &sz_dot);
        while (left.size() > 3) {
            left.pop_back();
            GetTextExtentPoint32W(hdc, left.c_str(), (int)left.size(), &sz_n);
            if (sz_n.cx + sz_dot.cx <= avail) break;
        }
        left += L"..";
    }
    RECT rc_n = { x, y, x + w, y + h };
    DrawTextW(hdc, left.c_str(), (int)left.size(), &rc_n, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

int CTopItem::OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) {
    // M6 §4.3.3（抄 PNM :373-412）：任务栏点击 = pin/unpin；主悬浮窗点击 =
    // hover 态手动切换
    if (type != MT_LCLICKED) return 0;
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    auto& mgr = WindowManager::Instance();
    bool is_taskbar = (flag & MF_TASKBAR_WND) != 0;

    if (is_taskbar) {
        if (plugin.m_settings.popup_mode == 1) {
            // 常驻模式：点任务栏 item = 临时取消常驻（HideGroup），再点
            // 恢复——语义与 hover 模式的 pin 对称（M6 §4.3.3）
            if (mgr.GroupVisible()) {
                mgr.HideGroup();
            } else {
                if (mgr.Count() == 0) plugin.RebuildDefaultWindow();
                mgr.ShowGroupAt(plugin.GetStartupAnchor());
            }
            return 1;
        }
        if (mgr.GroupVisible() && plugin.m_group_pinned) {
            // 再点 = 取消 pin + 收回（回 hover 态）
            plugin.m_group_pinned = false;
            mgr.HideGroup();
        } else {
            if (mgr.Count() == 0) plugin.RebuildDefaultWindow();
            // 锚 = 点击点 ±60px 带（ClientToScreen + GetWindowRect 钳位，
            // PNM :389-397 写法照抄）
            POINT pt = { x, y };
            ClientToScreen((HWND)hWnd, &pt);
            RECT wr;
            GetWindowRect((HWND)hWnd, &wr);
            int half = 60;
            RECT anchor = { pt.x - half, wr.top, pt.x + half, wr.bottom };
            if (anchor.left < wr.left) { anchor.left = wr.left; anchor.right = wr.left + 2 * half; }
            if (anchor.right > wr.right) { anchor.right = wr.right; anchor.left = wr.right - 2 * half; }
            plugin.m_group_pinned = true;
            mgr.ShowGroupAt(anchor);   // pin 态不挂锚跟随、宽限逻辑跳过
        }
        return 1;
    }
    // 主悬浮窗：hover 态手动切换（GroupVisible ? Hide : Show；M6 §4.3.3）
    plugin.m_group_pinned = false;
    if (mgr.GroupVisible()) {
        mgr.HideGroup();
    } else {
        if (mgr.Count() == 0) plugin.RebuildDefaultWindow();
        RECT anchor;
        GetWindowRect((HWND)hWnd, &anchor);
        mgr.ShowGroupAt(anchor, (HWND)hWnd);
    }
    return 1;
}

// ============================================================
// TM window classification (M6 §4.3.1，照抄 PNM plugin_main.cpp:1097-1221)
// ============================================================

// Check if a TrafficMonitor window is the floating main window (not on taskbar)
static bool IsTMMainWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"TrafficMonitor", 14) != 0) return false;

    RECT rc;
    GetWindowRect(hwnd, &rc);

    APPBARDATA abd = { sizeof(abd) };
    UINT state = SHAppBarMessage(ABM_GETTASKBARPOS, &abd);
    if (!state) return true;

    RECT tb = abd.rc;
    switch (abd.uEdge) {
    case ABE_BOTTOM: return rc.top < tb.top;
    case ABE_TOP:    return rc.bottom > tb.bottom;
    case ABE_LEFT:   return rc.right > tb.right;
    case ABE_RIGHT:  return rc.left < tb.left;
    }
    return true;
}

// Check if a TrafficMonitor window is embedded in the taskbar
static bool IsTMTaskbarWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"TrafficMonitor", 14) != 0) return false;

    RECT rc;
    GetWindowRect(hwnd, &rc);

    APPBARDATA abd = { sizeof(abd) };
    UINT state = SHAppBarMessage(ABM_GETTASKBARPOS, &abd);
    if (!state) return false;  // can't determine taskbar position

    // Check if window overlaps with taskbar
    RECT tb = abd.rc;
    RECT inter;
    return IntersectRect(&inter, &rc, &tb) != 0;
}

// Walk the parent chain to find a TrafficMonitor window.
// Dialogs (class #32770) stop the chain: hovering a settings / connection
// dialog (owned by TM) must NOT trigger our popup. The taskbar dialog is
// the exception - its title contains "TrafficMonitorTaskbarWindow" and we
// keep walking up to its parent (the main TM window).
static HWND FindTMWindowInChain(HWND hwnd) {
    for (HWND cur = hwnd; cur; cur = GetParent(cur)) {
        wchar_t cls[64] = {};
        GetClassNameW(cur, cls, 64);
        if (wcsncmp(cls, L"TrafficMonitor", 14) == 0)
            return cur;
        // Popup menu (#32768): hovering any menu (incl. submenus) must NOT
        // trigger our popup - menus are owned by TM but are separate windows
        if (wcscmp(cls, L"#32768") == 0)
            return nullptr;
        if (wcscmp(cls, L"#32770") == 0) {
            wchar_t txt[256] = {};
            GetWindowTextW(cur, txt, 256);
            // Taskbar dialog: keep walking up to its parent (main TM window)
            if (wcsstr(txt, L"TrafficMonitorTaskbarWindow") != nullptr ||
                wcsstr(txt, L"TrafficMonitor") != nullptr)
                continue;
            // Any other dialog (options, connection details, ...): stop
            return nullptr;
        }
    }
    return nullptr;
}

// EnumWindows 找悬浮主窗（常驻启动/pin 恢复的布局锚用；M6 §4.2.4）
static HWND PtFindTMMainWindow() {
    struct Ctx { HWND found = nullptr; } ctx;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        wchar_t cls[64] = {};
        GetClassNameW(hwnd, cls, 64);
        if (wcsncmp(cls, L"TrafficMonitor", 14) == 0 && IsTMMainWindow(hwnd)) {
            c->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.found;
}

// Classify the TM window under the cursor: floating main window or taskbar
// window. Returns nullptr when the cursor is not over any TrafficMonitor
// window. （M6 §4.3.1，照抄 PNM :1187-1218——先查自身再走 parent 链，
// 否则 FindTMWindowInChain 返回 parent（主窗）丢任务栏上下文）
static HWND DetectTMWindow(HWND hover_wnd, bool& is_taskbar) {
    is_taskbar = false;
    if (!hover_wnd) return nullptr;

    // TM's taskbar window is an MFC dialog with class "#32770" and window
    // text "TrafficMonitorTaskbarWindow". Its parent is the main TM window.
    wchar_t wnd_text[256] = {};
    GetWindowTextW(hover_wnd, wnd_text, 256);
    wchar_t hover_cls[64] = {};
    GetClassNameW(hover_wnd, hover_cls, 64);

    if (wcsstr(wnd_text, L"TrafficMonitorTaskbarWindow") != nullptr ||
        (wcscmp(hover_cls, L"#32770") == 0 && wcsstr(wnd_text, L"TrafficMonitor") != nullptr)) {
        HWND parent = GetParent(hover_wnd);
        if (parent) {
            wchar_t pcls[64] = {};
            GetClassNameW(parent, pcls, 64);
            if (wcsncmp(pcls, L"TrafficMonitor", 14) == 0) {
                is_taskbar = true;
                return parent;   // 返回主窗句柄（锚/跟随目标）
            }
        }
    }
    HWND tm = FindTMWindowInChain(hover_wnd);
    if (!tm) return nullptr;
    if (IsTMTaskbarWindow(tm)) { is_taskbar = true; return tm; }
    if (IsTMMainWindow(tm)) return tm;
    return nullptr;
}

// True while a menu opened by this thread (TrafficMonitor's right-click
// menu) is tracking. Our popup windows live on TM's UI thread, so querying
// thread 0 (current) reports exactly TM's menu state - a hard signal that
// does not depend on where the cursor sits. （M6 §4.3.1，抄 PNM :351-356）
static bool IsTMMenuMode() {
    GUITHREADINFO gti = { sizeof(GUITHREADINFO) };
    if (!GetGUIThreadInfo(0, &gti)) return false;
    return (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0 ||
           gti.hwndMenuOwner != nullptr;
}

// Hide TM's native tooltip windows right now (same thing CToolTipCtrl::Pop
// does). Upstream pops them synchronously only in the taskbar window's
// right-click handler; the main window relies on a 1 s timer, so its
// tooltip can sit on top of the context menu for up to a second.
// （M6 §4.3.1，抄 PNM :363-371）
static void PopTMTooltips() {
    HWND hwnd = nullptr;
    while ((hwnd = FindWindowExW(nullptr, hwnd, L"tooltips_class32", nullptr)) != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId())
            SendMessageW(hwnd, TTM_POP, 0, 0);
    }
}

RECT CProcessTopPlugin::GetStartupAnchor() {
    HWND tm = PtFindTMMainWindow();
    if (tm) {
        RECT rc;
        if (GetWindowRect(tm, &rc)) return rc;
    }
    // 兜底：主屏工作区右上虚拟锚（贴顶边 → 组弹下方；常驻用户基本都
    // 有记忆位置，此路径只影响从未拖过的首启）
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    return { wa.right - 200, wa.top, wa.right, wa.top + 40 };
}

// ============================================================
// CProcessTopPlugin
// ============================================================

CProcessTopPlugin CProcessTopPlugin::s_instance;

CProcessTopPlugin::CProcessTopPlugin() {
    // The lock must be valid before ANY code path touches the snapshot:
    // 1.85.x never calls OnInitialize, and the all-zero CRITICAL_SECTION
    // crashes RtlpEnterCriticalSectionContended (PNM issue #12).
    if (!m_lock_inited) {
        InitializeCriticalSection(&m_data_lock);
        m_lock_inited = true;
    }
}

CProcessTopPlugin::~CProcessTopPlugin() {
    StopRefreshTimer();
    StopKickTimer();
    // 进程正在退出（Win8+）时不摘：主窗要么已经销毁，要么随进程一起没，
    // 不必碰通用控件库（PNM 同款纪律）
    if (!g_ptm_exit_threads_dead) RemoveExitWatch();
    if (m_lock_inited) {
        DeleteCriticalSection(&m_data_lock);
        m_lock_inited = false;
    }
}

CProcessTopPlugin& CProcessTopPlugin::Instance() { return s_instance; }
IPluginItem* CProcessTopPlugin::GetItem(int i) {
    if (i == 0) return &m_item;
    return nullptr;
}

const wchar_t* CProcessTopPlugin::GetInfo(PluginInfoIndex i) {
    switch (i) {
    case TMI_NAME: return L"ProcessTopMonitor";
    case TMI_DESCRIPTION: return L"Per-process CPU/memory/disk usage ranking";
    case TMI_AUTHOR: return L"deYangar";
    case TMI_COPYRIGHT: return L"GPL-3.0";   // 与 LICENSE / resource.rc 一致
    case TMI_VERSION: return L"1.1.1";       // 发版时与 resource.rc 的版本四段同步
    case TMI_URL: return L"https://github.com/deYangar/ProcessTopMonitor";
    default: return L"";
    }
}

void CProcessTopPlugin::OnInitialize(ITrafficMonitor* p) {
    m_app = p;
    // B-3 治本（2026-11-10 审查）：call_once——EI_CONFIG_DIR（宿主主
    // 线程）与 DataRequired（宿主 monitor 线程）在 1.85.x 宿主上可能
    // 几乎同时到达，旧检查-置位无锁窗口内双 InitOnce = 双份窗口/定时
    // 器泄漏；call_once 下并发入口阻塞等待首次完成，归零
    std::call_once(m_init_once, [this, p] { InitOnce(p->GetPluginConfigDir()); });
}

void CProcessTopPlugin::EnsureInitialized() {
    std::call_once(m_init_once, [this] {
        InitOnce(m_tm_config_dir.empty() ? nullptr : m_tm_config_dir.c_str());
    });
}

void CProcessTopPlugin::OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) {
    if (index == EI_CONFIG_DIR && data && data[0]) {
        m_tm_config_dir = data;
        // EI_CONFIG_DIR arrives on the host MAIN thread at load time (both
        // 1.85.x and 1.86): init here, not on the first DataRequired (which
        // fires on TM's monitor worker thread — windows created there get
        // no message pump, PNM issue #12).
        EnsureInitialized();
    } else if (index == EI_VALUE_TEXT_COLOR && data && data[0]) {
        CTopItem::s_value_color = (COLORREF)wcstoul(data, nullptr, 10);
        CTopItem::s_has_value_color = true;
    }
}

void CProcessTopPlugin::OnMonitorInfo(const MonitorInfo& mi) {
    // host tick（TM 自己的线程）：整机 GPU 利用率缓存，G3 摘要兜底用；
    // 传感器三件套（M3-3 L0 白拿）——值为 0 表示 TM 未启用该项监控，
    // 窗口端据此自动隐藏传感器段。只写 atomic int，无锁。
    m_tm_gpu_usage.store((int)mi.gpu_usage);
    m_tm_cpu_temp.store((int)mi.cpu_temperature);
    m_tm_gpu_temp.store((int)mi.gpu_temperature);
    m_tm_cpu_freq.store((int)mi.cpu_freq);
}

void CProcessTopPlugin::InitOnce(const wchar_t* cfg_base) {
    InitCrashHandlers();

    // config dir: <plugins>\ProcessTopMonitor (fallback: DLL dir)
    if (cfg_base && cfg_base[0]) {
        m_config_dir = std::wstring(cfg_base) + L"\\ProcessTopMonitor";
    } else {
        wchar_t dll_path[MAX_PATH] = {};
        GetModuleFileNameW(s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(nullptr),
                           dll_path, MAX_PATH);
        std::wstring dll_dir(dll_path);
        size_t slash = dll_dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) dll_dir.resize(slash);
        m_config_dir = dll_dir + L"\\ProcessTopMonitor";
    }

    // settings first: everything below reads them
    PtLoadSettings(m_config_dir, m_settings);
    SetCrashDumps(m_settings.crash_dumps);   // 校正 InitCrashHandlers 的默认开
    ApplySettingsToCollectors();
    EtwFileCollector::SetDebugLogs(m_settings.debug_logs);
    m_gpu.ProbeGrade();   // OS-version gate: menu gray-state on G3 systems

    // 核型分类（核型拆分方案 §3）：启动时一次；拓扑运行期视为不变。
    // 同构机器 heterogeneous=false → CPU 视图形态恒纯总量（合并方案 §3），
    // 设置项不创建、ETW 侧样本通道静默（会话 flags 已带 PROFILE|
    // DISPATCHER，消费端判表跳过）。配置里残留的 kind 7/8 由 Clamp 全机
    // 归 0（2026-11-09 合并前是同构机 InitOnce 矫正，合并后 7/8 全面退役）
    m_core_class = BuildCoreClassMap();
    m_metrics.SetCoreClassMap(&m_core_class);
    m_etw.SetCoreClassMap(&m_core_class);

    // ---- i18n (PNM-inherited): scan <config>\lang\, auto-follow TM ----
    {
        wchar_t dll_path[MAX_PATH] = {};
        GetModuleFileNameW(s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(nullptr),
                           dll_path, MAX_PATH);
        std::wstring dll_dir(dll_path);
        size_t slash = dll_dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) {
            std::wstring lang_dir = dll_dir.substr(0, slash) + L"\\ProcessTopMonitor\\lang";
            CreateDirectoryW(lang_dir.c_str(), nullptr);
            I18n::ScanLangFiles(lang_dir);
            const wchar_t* bcp = (m_app ? m_app->GetStringRes(L"BCP_47", L"general") : nullptr);
            I18n::SetTmLang(bcp && bcp[0] ? bcp : L"zh-CN");
            I18n::SetLang(m_settings.lang);
            I18n::Reload();
        }
    }

    // ETW FileIo 会话按需启停（方案 §4.2/§8.3）：InitOnce 不预先开会话，
    // 由 RefreshTick 按可见窗口绑定位集决定——无磁盘 IO 窗口时零内核开销
    // （会话建立 ~10ms，首次切到 IO 视图时启动，可接受）

    // watchdog 窗先行（A1）：InitOnce 即创建（零窗配置下 tick 也在跑，
    // TICK_SYNC 的落点窗必须先存在），tick 线程的窗口侧动作全部经它
    // 回到 UI 线程执行
    WindowManager::Instance().EnsureWatchdog();

    // high-frequency refresh timer (independent of TM's 1s tick)
    StartRefreshTimer();

    // ranking windows: crash guards are in place, safe to create now.
    // RestoreAll 按 windows[] 恢复（空配置 = 悬浮窗模式退出，不建窗）；
    // 全新用户默认一扇窗，指标 = default_metric（M6 §3.1 默认 CPU）。
    // M6：窗创建后保持隐藏——hover 模式等状态机弹显，常驻模式直接显示
    WindowManager::Instance().RestoreAll(m_settings.windows);
    if (WindowManager::Instance().Count() == 0) {
        WindowCfg def;
        def.kind = m_settings.default_metric;
        def.topn = m_settings.topn;
        def.io_view = m_settings.io_view;
        WindowManager::Instance().AddWindow(def);
    }
    TopListRefreshFromSnapshot();   // 首拍数据就位（隐藏态只保鲜不上屏）
    // 常驻模式（popup_mode=1）：TM 启动即显示——有记忆位置的窗用记忆位
    // 置，其余组布局（锚=TM 主窗 rect，找不到用工作区兜底）；不挂锚子
    // 类化（常驻不跟锚，M6 §4.2.4）
    if (m_settings.popup_mode == 1 && WindowManager::Instance().Count() > 0) {
        WindowManager::Instance().ShowGroupAt(GetStartupAnchor());
    }
}

void CProcessTopPlugin::ApplySettingsToCollectors() {
    m_metrics.SetMemBasisWorkingSet(m_settings.memory_basis == 1);
    m_gpu.Configure(m_settings.GpuScope());
    // System 归因开关（2026-11-10 方案①）：核型通道原子翻转即时生效
    //（consumer 每事件读取，设置页保存后下一窗全量生效，无需重启会话）
    m_etw.SetShowSystemProcs(m_settings.show_system_procs);
    // 外观三件套是全局设置：应用到全部窗口（M3-1 方案 §3.4）
    WindowManager::Instance().ForEach([](CTopListWindow& w, int) {
        w.SetAppearance(CProcessTopPlugin::Instance().m_settings.color_mode,
                        CProcessTopPlugin::Instance().m_settings.popup_effect,
                        CProcessTopPlugin::Instance().m_settings.popup_opacity);
    });
}

void CProcessTopPlugin::ApplyGpuScope(const GpuScopeConfig& cfg) {
    // UI 线程（窗口口径菜单）：settings 持久化 + 采集器即时生效
    if (cfg.all_engines || cfg.engines.empty()) {
        m_settings.gpu_engines = L"all";
    } else {
        std::wstring joined;
        for (size_t i = 0; i < cfg.engines.size(); i++) {
            if (i) joined += L",";
            joined += cfg.engines[i];
        }
        m_settings.gpu_engines = joined;
    }
    m_settings.gpu_cap_100 = cfg.cap_100;
    m_settings.vram_basis = cfg.vram_with_shared ? 1 : 0;
    m_settings_dirty = true;
    m_gpu.Configure(cfg);
}

// ---- 显卡清单（多显卡切换，UI 线程）----

std::vector<GpuAdapterInfo> CProcessTopPlugin::GpuAdapters(bool refresh) {
    return refresh ? m_gpu.RefreshAdapters() : m_gpu.Adapters();
}

void CProcessTopPlugin::ApplyWindowGpu(const std::wstring& key) {
    // 只认单窗（活着的）：多窗时每窗各选各的卡，入口在各自的悬浮窗上；
    // 刚关掉、等收尸的窗不算
    if (auto* w = WindowManager::Instance().OnlyLive()) w->SetGpuKey(key);
}

// ============================================================
// hover 状态机 + pin（M6 §4.3.2/§4.3.3，照抄 PNM :1305-1400 全语义，
// popup→group 替换）
// ============================================================

void CProcessTopPlugin::RebuildDefaultWindow() {
    // 全部窗销毁后 item 点击重建默认窗（kind=default_metric，M6 §4.2.5）
    auto& mgr = WindowManager::Instance();
    if (mgr.Count() != 0) return;
    WindowCfg def;
    def.kind = m_settings.default_metric;
    def.topn = m_settings.topn;
    def.io_view = m_settings.io_view;
    mgr.AddWindow(def);
    m_settings_dirty = true;
}

void CProcessTopPlugin::PinGroup(const RECT* anchor_for_show) {
    // pin 翻转（任务栏 item / 菜单 360 共用，M6 §4.3.3/§4.6）：
    // pinned → 取消 pin + 收回（回 hover 态）；未 pin → pin=true
    // （组不可见时按 anchor 弹出；已可见就地固定并卸锚跟随）
    auto& mgr = WindowManager::Instance();
    if (m_group_pinned) {
        m_group_pinned = false;
        mgr.HideGroup();
    } else {
        m_group_pinned = true;
        if (!mgr.GroupVisible() && anchor_for_show) {
            mgr.ShowGroupAt(*anchor_for_show);   // pin 态不挂锚跟随
        } else {
            mgr.DetachAnchorTracker();   // 已可见：就地固定
        }
    }
}

void CProcessTopPlugin::ApplyTopmostChange() {
    // §3.4 切换链（2026-11-10 方案②）：popup_topmost 改键已在外完成 →
    // 组可见时全组 Hide → Show（复用首显链：每窗重走 ShowAt 按新键决定
    // topmost / 桌面层，组内次序自然正确，免写专门重插逻辑；HideGroup
    // 顺带卸锚子类化——常驻/pin 态本就不挂锚，无副作用）。组不可见只改
    // 键，下次显示生效
    auto& mgr = WindowManager::Instance();
    if (!mgr.GroupVisible()) return;
    mgr.HideGroup();
    mgr.ShowGroupAt(mgr.AnchorRect());
}

void CProcessTopPlugin::HoverTick() {
    // 100ms WM_TIMER（id=2）挂组长窗；组隐藏时窗口 SW_HIDE 不停 timer。
    // 常驻模式（popup_mode==1）无 hover 逻辑——常驻组常显，item 点击的
    // 对称取消语义见 OnMouseEvent
    if (m_settings.popup_mode == 1) return;
    // §2.2（2026-11-10 方案）：PTM 右键菜单开着 → 状态机整体冻结——
    // 纯 hover 态下鼠标移向菜单（窗外）会触发「300ms 宽限后 HideGroup」
    // 把菜单 owner 闪关（次生交互缺陷，与压顶同场景实测撞上）。菜单
    // 关掉（BuildContextMenu RAII 复位）下一 tick 恢复正常判定；常驻态
    // 本就在上面早退，此守卫只服务 hover/pin 态
    if (m_menu_open) return;
    auto& mgr = WindowManager::Instance();
    if (mgr.Count() == 0) return;   // 无窗可弹（hover 无处显示直到 item 重建）

    // 1. TM 右键菜单打开：立即隐藏（无宽限，菜单绝不与弹窗同屏，pin 态
    // 也让位）+ 清 hover 状态 + Pop 原生 tooltip（防其盖菜单）
    if (IsTMMenuMode()) {
        if (mgr.GroupVisible()) {
            m_group_pinned = false;
            mgr.HideGroup();
        }
        m_hover_target = nullptr;
        m_hover_start_tick = 0;
        m_hover_leave_tick = 0;
        PopTMTooltips();   // idempotent；covers the main window's 1s gap
        return;
    }

    ULONGLONG now = GetTickCount64();
    POINT pt;
    GetCursorPos(&pt);
    HWND hover_wnd = WindowFromPoint(pt);

    // 2. over_group：光标窗 == 任一 PTM 窗，或组内 TrackMouseEvent
    //    leave 信号（光标短暂离开窗口矩形时窗口仍是 hover 目标）
    bool over_group = false;
    for (int i = 0; i < mgr.Count() && !over_group; i++) {
        CTopListWindow* w = mgr.At(i);
        if (!w) continue;
        if (hover_wnd && hover_wnd == w->GetHwnd()) over_group = true;
        else if (w->IsHovering()) over_group = true;
    }
    bool is_taskbar = false;
    HWND tm_wnd = DetectTMWindow(hover_wnd, is_taskbar);

    // 3. show / hide 状态机
    if (tm_wnd) {
        // 光标在 TM 窗上：清离开计时；换目标窗重置 hover 起点
        m_hover_leave_tick = 0;
        if (tm_wnd != m_hover_target) {
            m_hover_target = tm_wnd;
            m_hover_is_taskbar = is_taskbar;
            m_hover_start_tick = now;
        }
        if (!mgr.GroupVisible() && !m_group_pinned &&
            now - m_hover_start_tick >= 400) {
            RECT anchor;
            if (is_taskbar) {
                // 任务栏 → 光标 ±60px 锚带（用任务栏对话框 rect——parent
                // 主窗在桌面不在任务栏；PNM :1349-1358 钳位写法照抄）
                RECT wr;
                GetWindowRect(hover_wnd, &wr);
                int half = 60;
                anchor = { pt.x - half, wr.top, pt.x + half, wr.bottom };
                if (anchor.left < wr.left) { anchor.left = wr.left; anchor.right = wr.left + 2 * half; }
                if (anchor.right > wr.right) { anchor.right = wr.right; anchor.left = wr.right - 2 * half; }
            } else {
                GetWindowRect(tm_wnd, &anchor);   // 主悬浮窗 → 整窗 rect
            }
            mgr.ShowGroupAt(anchor, is_taskbar ? nullptr : tm_wnd);
        }
    } else if (!over_group) {
        // 光标在别处：组可见且未 pin → 300ms 宽限后隐藏（宽限期内回去
        // 取消）；组不可见 → 清 hover 目标
        m_hover_start_tick = 0;
        if (mgr.GroupVisible() && !m_group_pinned) {
            if (m_hover_leave_tick == 0) {
                m_hover_leave_tick = now;
            } else if (now - m_hover_leave_tick >= 300) {
                mgr.HideGroup();
                m_hover_target = nullptr;
            }
        } else if (!mgr.GroupVisible()) {
            m_hover_target = nullptr;
        }
    } else {
        // 光标在弹窗上：保持显示
        m_hover_leave_tick = 0;
    }

    // 4. 锚 reconcile：组可见且未 pin 且非任务栏锚 → 子类化锚窗跟随；
    //    否则卸载（pin/换目标在此每 tick 收敛；事件路径经回调同步回写
    //    m_popup_anchor，子类化被注入器剥掉时轮询兜底接管）
    {
        HWND follow_wnd = nullptr;
        if (mgr.GroupVisible() && !m_group_pinned && m_hover_target &&
            !m_hover_is_taskbar && IsWindow(m_hover_target))
            follow_wnd = m_hover_target;
        mgr.SetAnchorFollow(follow_wnd);
    }
    // 5. PNM 秩序兜底轮询（问题④）：WM_PTM_YIELD 消息丢失/时序错乱时
    //    ≤500ms 收敛——只管「PNM 压正位→让位」方向；PNM 收起不归位
    //    （判定与重排在 WindowManager::PnmOrderReconcile，不归位缘由
    //    见其函数头注释；pin/常驻内部自行短路）
    if (now - m_pnm_poll_tick >= 500) {
        m_pnm_poll_tick = now;
        mgr.PnmOrderReconcile();
    }
    // 组可见期间数据刷新：WM_PTM_REFRESH 投递管线不变（轻量：锚没动
    // 不重排）
}

void CProcessTopPlugin::SaveSettingsIfDirty() {
    // UI 线程（watchdog 1s timer 驱动，A2 治本；tick 侧调用点已删）。
    // 先判脏再判钟（C1 修复）：旧序 `<30s && !dirty` 只挡「不脏」分支，
    // 脏标志为真时随时落盘——30s 节流名存实亡，仅靠 RefreshTick 外层
    // 恰好又门了一道才没暴露。两行换序后语义自立，新增调用方无坑
    if (!m_settings_dirty) return;
    ULONGLONG now = GetTickCount64();
    if (now - m_last_save_tick < 30000) return;
    m_last_save_tick = now;
    SaveWindowConfigsNow();
    m_settings_dirty = false;
}

void CProcessTopPlugin::SaveWindowConfigsNow() {
    // 窗口配置（含位置，拖动结束时已写进各自 cfg）全量收走落盘——
    // 缺陷①（M5/A1）的治本路径：不等 30s 节流。全部调用方（拖动结束 /
    // 选项确定 / watchdog 节流）都在 UI 线程，双线程并发写 settings.json
    // 的竞态（A2）随之消除；节流钟同步防「立即落盘后 30s 内又落一次」
    m_settings.windows = WindowManager::Instance().CollectConfigs();
    PtSaveSettings(m_config_dir, m_settings);
    m_last_save_tick = GetTickCount64();
}

// ---- tooltip (double-buffered publish, PNM discipline) ----

static const size_t kTipSize = 2048;

void CProcessTopPlugin::BuildTooltip() {
    MetricsSnapshot snap;
    {
        EnterCriticalSection(&m_data_lock);
        snap = m_snapshot;
        LeaveCriticalSection(&m_data_lock);
    }
    EnterCriticalSection(&m_data_lock);
    wchar_t* tip = TipWriteBuf();
    wchar_t line[256];
    wcscpy_s(tip, kTipSize, L"Process Top Monitor\n");
    if (snap.cpu_total_pct >= 0) {
        swprintf_s(line, 256, L"CPU: %.1f%%", snap.cpu_total_pct);
    } else {
        wcscpy_s(line, 256, L"CPU: --");
    }
    // 核型汇总（§4.5）：异构且系统级核群占用有效时追加 (P xx · E xx)。
    // 标签风格随分类表（Intel P/E、AMD X3D/标准）
    if (m_core_class.heterogeneous && snap.cpu_p_total_pct >= 0
        && snap.cpu_e_total_pct >= 0) {
        wchar_t pe[80];
        // C-4（2026-11-10 审查）：TR() 译文进固定缓冲一律 _TRUNCATE 语义
        //——超长翻译文件截断显示而非 invalid-param failfast 杀宿主
        //（绘制路径每 500ms 走一次，崩不起）
        if (m_core_class.x3d_style)
            _snwprintf_s(pe, 80, _TRUNCATE, TR(L" (X3D %.0f · 标准 %.0f)"),
                         snap.cpu_p_total_pct, snap.cpu_e_total_pct);
        else
            _snwprintf_s(pe, 80, _TRUNCATE, TR(L" (P %.0f · E %.0f)"),
                         snap.cpu_p_total_pct, snap.cpu_e_total_pct);
        wcscat_s(line, 256, pe);
    }
    wcscat_s(tip, kTipSize, line);
    if (snap.mem_total) {
        swprintf_s(line, 256, L"  MEM: %.2f/%.2f GB",
                   snap.mem_used / 1073741824.0,
                   snap.mem_total / 1073741824.0);
        wcscat_s(tip, kTipSize, line);
    }
    wcscat_s(tip, kTipSize, L"\n");
    if (m_etw.Grade() == FileIoGrade::C) {
        // L-2（2026-11-25 审查，11-10 C-4 同族残留）：TR 译文超长（只有
        // 损坏的语言文件能做到，>1900 字符触发）时 wcscat_s 溢出 =
        // invalid-param failfast 杀宿主——先截断进临时缓冲，再按长度拼
        wchar_t io_tip[256];
        _snwprintf_s(io_tip, 256, _TRUNCATE,
                     TR(L"\u26a0 IO 口径：全句柄（含网络）——需要管理员权限获取精确磁盘口径\n"));
        size_t tl = wcslen(tip), wl = wcslen(io_tip);
        if (tl + wl < kTipSize)
            memcpy(tip + tl, io_tip, (wl + 1) * sizeof(wchar_t));
    }
    // CPU top3
    int count = 0;
    for (auto& r : snap.cpu.rows) {
        if (count >= 3) break;
        // C-3 治本（2026-11-10 审查）：进程名是唯一不受控输入（映像名
        // 合法上限 255 字符，超长名可执行文件运行即触发），精度截断
        // %.200s + _TRUNCATE 双保险——旧 swprintf_s 溢出直接 invalid-
        // param failfast 崩宿主，且此路径每拍（500ms）都走
        _snwprintf_s(line, 256, _TRUNCATE, L"  %.200s %.1f%%\n",
                     r.name.c_str(), r.value);
        wcscat_s(tip, kTipSize, line);
        count++;
    }
    PublishTooltip();
    LeaveCriticalSection(&m_data_lock);
}

const wchar_t* CProcessTopPlugin::GetTooltipInfo() {
    return m_tooltip[m_tooltip_cur.load(std::memory_order_acquire)];
}

// ---- tick pipeline (timer-queue thread) ----

void CALLBACK CProcessTopPlugin::RefreshTimerProc(void* param, BOOLEAN) {
    ((CProcessTopPlugin*)param)->RefreshTick();
}

void CProcessTopPlugin::RefreshTick() {
    // C-5 兜底（2026-11-10 审查）：DllMain 停机路径降级异步删 timer 后，
    // 已在飞的回调仍可能被调度——立即短路，不触碰任何状态（DLL 可能
    // 正在/已经解除映射，FreeLibrary 语境下继续跑就是踩空指针）
    if (g_shutting_down) return;
    bool expected = false;
    if (!m_refresh_busy.compare_exchange_strong(expected, true)) return;

    CheckLanguageChange();

    // 1) snapshot: CPU + memory + C-grade IO counters (1-5ms)
    CpuMemIoMetrics m;
    m_metrics.Tick(m);

    // 2) ETW exact file IO (A/B grades); C grade falls back to counters.
    // 完整窗口才接管（方案三）：handoff 窗口短于半个 tick 间隔的交付不置
    // valid，该拍继续全口径 fallback——C→A 切换瞬间数据连续（全口径 →
    // 全口径 → 首个完整窗口的精确值），不闪 0；字节留在 collector 累计
    EtwFileCollector::IoDelta io_delta;
    bool have_etw = false;
    {
        FileIoGrade grade = m_etw.Grade();
        if (m_etw.IsRunning() && (grade == FileIoGrade::A || grade == FileIoGrade::B)) {
            int rms = m_settings.refresh_ms;
            if (rms < 250) rms = 250;
            if (rms > 2000) rms = 2000;
            m_etw.TakeDelta(io_delta, (uint64_t)rms * 500);   // µs = ms*1000/2
            // 双通道独立交付（2026-11-10 闪现治本刀1b）：此前 delta 整包
            // 跟 IO valid 走——拒收拍不进 Build，核型 sample 连坐（切回
            // CPU 必闪根因之二）。Build 内 etw_exact 自带 valid 判定，
            // 拒收拍 IO 行自动回落全口径计数器，IO 语义不变
            have_etw = io_delta.valid || io_delta.sample_valid;
        }
    }

    // 2b) GPU 迟停（问题①A 治本主项，方案 §3.3 语义升级）：绑定集不含
    // GPU/显存 → 不立即停，连续 3 分钟无该维度窗口才停——迟停窗内切回
    // = 0 冷启动（GPU 利用率是 cooked 计数器，冷启动需 2 次采样 + 分频
    // ≈1-2s 的「等待首次采样…」全部来自反复 Start/Stop）。迟停期间
    // m_gpu_last 保留（采集仍在跑，缓存天然新鲜；旧「切走即清缓存」的
    // 正确性前提是「采集器已停」，迟停期不成立）；真停时照清，重开首拍
    // 不拿旧数据冒充。位集语义（M6 §4.2.5）：「存在」（配置内）窗口并集
    ULONGLONG now = GetTickCount64();
    constexpr ULONGLONG kGpuIdleStopMs = 180000;   // 3 分钟
    int mask = WindowManager::Instance().BoundMask();
    bool gpu_bound = mask & (PtKindMask(MetricKind::Gpu) | PtKindMask(MetricKind::Vram));
    if (gpu_bound) {
        bool was_running = m_gpu.IsRunning();
        m_gpu.EnsureStarted();
        m_gpu_idle_since = 0;
        if (!was_running && m_gpu.IsRunning()) {
            // 真冷启动当拍出值（问题①C 收尾，2026-11-06 用户反馈「切到
            // GPU 还是要预热」）：Utilization Percentage 是 cooked 计数器
            // 需两次采样，EnsureStarted 已采基准拍——这里跨时间戳补第 2
            // 次并让 Tick 把解析做完，本拍快照即有 GPU 数据，首帧零 hint
            // （迟停 3 分钟窗内切回本就零冷启动，此处只治真停后场景）。
            // 探针 tools/pdh_warm_probe.cpp 实测：0ms 间隔值全 0（旧注释
            // 「时间戳相同 PDH 会拒」不准——collect 不拒但 rate 算不出），
            // +50ms 出有效值；50ms 一次性成本在 tick 线程无锁段可接受。
            // G2（D3DKMT）首拍自记基准、第二拍差分出值，不走此路径
            if (m_gpu.Grade() == GpuGrade::G1) {
                Sleep(50);
                std::vector<DWORD> pids;
                pids.reserve(m.procs.size());
                for (auto& p : m.procs) pids.push_back(p.pid);
                m_gpu.Tick(m_gpu_last, pids);
            }
            // 相位重置：本拍 ++ 后为 1（非 gpu_tick，沿用刚采的数据），
            // 下一拍 ++ 后为 2 = gpu_tick——正常 2 拍节奏无缝衔接
            m_gpu_tick_div = 0;
        }
    } else if (m_gpu.IsRunning()) {
        if (m_gpu_idle_since == 0) m_gpu_idle_since = now;
        if (now - m_gpu_idle_since >= kGpuIdleStopMs) {
            m_gpu.EnsureStopped();
            m_gpu_last = GpuTickData{};
            m_gpu_idle_since = 0;
        }
    }

    // 2c) ETW 迟停（问题①A，同款语义）：无磁盘 IO 窗口 → 3 分钟后才停
    // 会话；真停走 StopAsync（问题①B——tick 线程零阻塞）。切回时
    // IsRunning 检查幂等启动，C 档会话重试由 ConsumerLoop 自带 10s 循环
    // 承担，不重复 Start。
    // 核型拆分（§4.1 → 合并方案 D4）：启动条件 = io_bound || cpu_split_
    // bound（异构 + 设置「核型分列」+ 绑 CPU 窗——核型数据需要采样会话；
    // 强制「仅总量」不启：画面与 tooltip 明细都不要，省整个会话。IO 窗口
    // 在跑时会话顺路供数，tooltip 白拿）。不做运行期 flag 热切换（内核
    // flag 不可热改，热切 = 会话重启 = IO 数据窗口损失；设置切换 cpu_view
    // 只影响启停判定，下一拍自然生效）
    constexpr ULONGLONG kEtwIdleStopMs = 180000;   // 3 分钟
    bool io_bound = (mask & PtKindMask(MetricKind::DiskIo)) != 0;
    bool cpu_split_bound = m_core_class.heterogeneous
        && m_settings.cpu_view == 1
        && (mask & PtKindMask(MetricKind::Cpu)) != 0;
    // 「退出前先停」重启抑制（X-4 治本，2026-11-25 审查）：WM_CLOSE 触发
    // 过收尾就不再重启会话——TM 主窗 WM_CLOSE 之后没有「取消退出」这条路
    //（OnClose 恒退出），旧 3s 抑制窗一过会话会被重新起来，退出流程一长
    //（存配置/备份流量历史/磁盘慢）就白起一个会话留给 DllMain 兜底。单向
    // 锁存（退出前先收已把 refresh timer 停掉，此处只是防御读）
    bool etw_exit_cooldown = m_etw_exit_stop_started.load(std::memory_order_relaxed);
    // 设置页「重试」请求（C-1/P-3 治本，2026-11-10 审查）：Start 全程
    //（收尸 join ≤3s + 会话接管 ~300ms + 档位等待 ≤1s）在本线程执行，
    // UI 只投递不等待（阻塞的是 tick 语义线程，m_refresh_busy 门闩天然
    // 防重入；期间 UI 消息泵照常跑，设置页由 500ms 轮询看到结果）
    if (m_io_retry_requested.exchange(false) && !etw_exit_cooldown)
        m_etw.Start();
    if (io_bound || cpu_split_bound) {
        if (!m_etw.IsRunning() && !etw_exit_cooldown) m_etw.Start();
        m_etw_idle_since = 0;
        // tid→pid 表转交（§4.2 归因数据源；每拍一次，便宜）
        m_etw.UpdateThreadTable(m_metrics.TakeThreadTable());
    } else if (m_etw.IsRunning()) {
        if (m_etw_idle_since == 0) m_etw_idle_since = now;
        if (now - m_etw_idle_since >= kEtwIdleStopMs) {
            m_etw.StopAsync();
            m_etw_idle_since = 0;
        }
    }

    // 3) aggregate: merge + sort + TopN
    //（IO 速率分母 = ETW handoff 真实窗口，方案三窗口对齐——tick 假 dt
    // 的计算与传参已随旧口径一起移除；CPU/内存速率由 metrics 自带差分）
    AggregateSettings agg;
    // 多窗模式：快照视图按最大行数（15）供数，各窗在自己的
    // UpdateFromSnapshot 里按 cfg.topn 截断——全局 topn 只是新窗默认值
    agg.topn = 15;
    agg.vram_with_shared = (m_settings.vram_basis == 1);
    // GPU 采集单独降频（每 2 拍 ≈1s，方案 §2.4）。非采集拍沿用上一次结果
    // （GPU 数据本就是 1s 档口径），否则快照 valid 位逐拍闪烁。
    GpuTickData gpu_data;
    bool gpu_tick = (++m_gpu_tick_div % 2 == 0);
    if (m_gpu.IsRunning()) {
        if (gpu_tick) {
            // G1 (PDH) 不需要候选表；G2 (D3DKMT) 用快照 pid 做查询候选
            std::vector<DWORD> pids;
            pids.reserve(m.procs.size());
            for (auto& p : m.procs) pids.push_back(p.pid);
            m_gpu.Tick(m_gpu_last, pids);
        }
        gpu_data = m_gpu_last;
    }
    MetricsSnapshot snap;
    m_aggregator.Build(m, have_etw ? &io_delta : nullptr,
                       m_gpu.IsRunning() ? &gpu_data : nullptr,
                       agg, m_metrics, snap);
    if (m_etw.IsRunning()) snap.io_grade = m_etw.Grade();   // true grade (A/B/C)
    // 核型标签风格透传（§5：Intel P核/E核、AMD X3D/标准——分类表在
    // plugin 实例，快照带回窗口层）
    snap.cpu_split_x3d = m_core_class.x3d_style;
    // 核型预热位（闪现治本刀3）：想要核型 + 当前周期无有效交付（会话
    // 停着待重启，或刚启动未交首窗）+ 档位非 C（C=权限不可用，留给 ⚠
    // 真因文案）。!IsRunning 分支让「迟停已落地」的缓存快照也带预热位
    //——切回 CPU 的首帧（SetKind 用缓存快照就地重灌）直接骨架化，
    // 不闪回退态；Off=未探测（首拍 Start 前）同按预热处理
    snap.cpu_split_warmup = m_core_class.heterogeneous
        && m_settings.cpu_view == 1
        && !snap.cpu_split_valid
        && m_etw.Grade() != FileIoGrade::C
        && (!m_etw.IsRunning() || !m_etw.SampleEverDelivered());
    snap.gpu_grade = m_gpu.Grade();                          // true grade even when off
    snap.tm_gpu_usage = m_tm_gpu_usage.load();
    // 宿主传感器（M3-3）：进快照供窗口摘要行取用（0 = 未采集）
    snap.tm_cpu_temp = m_tm_cpu_temp.load();
    snap.tm_gpu_temp = m_tm_gpu_temp.load();
    // 频率优先用自测值（MHz，能出 4.9GHz 一位小数）；宿主 cpu_freq 是
    // 整数 GHz（float 截断），只在自测不可用时兜底 ×1000
    snap.tm_cpu_freq = (m.cpu_freq_mhz > 0) ? m.cpu_freq_mhz
                                            : m_tm_cpu_freq.load() * 1000;

    // 4) publish + taskbar item text (lock)
    {
        EnterCriticalSection(&m_data_lock);
        m_snapshot = snap;
        m_snapshot_valid = true;
        // C-6：写背板后 release 翻转发布（TM 主线程无锁读前台板）
        int wb = 1 - CTopItem::s_top_cur.load(std::memory_order_acquire);
        if (!snap.cpu.rows.empty()) {
            auto& top1 = snap.cpu.rows[0];
            std::wstring nm = top1.name;
            if (nm.size() > 4) {
                std::wstring ext = nm.substr(nm.size() - 4);
                if (ext == L".exe" || ext == L".EXE") nm = nm.substr(0, nm.size() - 4);
            }
            wcsncpy_s(CTopItem::s_top_name[wb], 48, nm.c_str(), _TRUNCATE);
            swprintf_s(CTopItem::s_top_value[wb], 32, L"%.1f%%", top1.value);
        } else {
            wcsncpy_s(CTopItem::s_top_name[wb], 48, L"-", _TRUNCATE);
            wcsncpy_s(CTopItem::s_top_value[wb], 32, L"--", _TRUNCATE);
        }
        CTopItem::s_top_cur.store(wb, std::memory_order_release);
        LeaveCriticalSection(&m_data_lock);
    }

    BuildTooltip();

    // 5) window refresh — 全部转交 UI 线程（A1 治本，2026-11-08 审查）：
    // tick 线程对 m_windows 的三个触点（ReclaimDead 扫描 / PostToAll 遍
    // 历 / Count 读 size）与 UI 增删窗（push_back 扩容/erase 搬移）并发
    // = 堆损坏竞态。投递 TICK_SYNC 给 watchdog 窗（UI 线程），由其消息
    // 处理器代执行收尸 + 刷新广播 + 零窗停表
    WindowManager::Instance().PostTickSync();

    // 6) settings 落盘已收敛 UI 线程（A2 治本）：watchdog 的 1s timer
    // 检查脏标志 + 30s 节流落盘（SaveSettingsIfDirty），debug_logs 同步
    // 一并移入——tick 线程从此不写 settings.json（消除 UI/tick 双线程
    // _wfopen 截断+fprintf 交错的文件损坏竞态）
    m_refresh_busy.store(false);
}

void CProcessTopPlugin::StartRefreshTimer() {
    // C5（2026-11-08 审查）：替换策略——先建新 timer（新周期立即生效），
    // 成功后再异步删旧 timer。旧实现「Stop(wait=true) 再 Create」会让
    // UI 线程（菜单加窗/选项确定改刷新率）同步等待正跑的 RefreshTick
    // 收尾——tick 可能阻塞在 ETW Start（~1s，残留会话 +150ms×2）、
    // reaper join（≤3s）或 GPU 冷启动 Sleep(50)，用户可感知冻结。新 timer
    // 建失败时保留旧 timer（降级不裸奔，旧周期继续跑）
    //（m_refresh_timer 全部触达点在 UI 线程：InitOnce/RestartRefreshTimer
    // 与 watchdog TICK_SYNC 的零窗停表，无并发写）
    int ms = m_settings.refresh_ms;
    if (ms < 250) ms = 250;
    if (ms > 2000) ms = 2000;
    HANDLE h = nullptr;
    if (!CreateTimerQueueTimer(&h, nullptr, RefreshTimerProc, this, ms, ms,
                               WT_EXECUTELONGFUNCTION))
        return;
    HANDLE old = m_refresh_timer;
    m_refresh_timer = h;
    m_refresh_timer_ok = true;
    if (old) {
        DeleteTimerQueueTimer(nullptr, old, nullptr);   // 异步删：不等待旧回调
    }
}

void CProcessTopPlugin::StopRefreshTimer(bool wait) {
    if (m_refresh_timer) {
        // wait=true：DeleteTimerQueueTimer 传 INVALID_HANDLE_VALUE 会等待
        // 正在执行的回调结束——从回调内部（RefreshTick 的「全部隐藏」路径）
        // 调用会等自己，死锁。回调内必须传 nullptr（异步删除）。
        DeleteTimerQueueTimer(nullptr, m_refresh_timer,
                              wait ? INVALID_HANDLE_VALUE : nullptr);
        m_refresh_timer = nullptr;
    }
    m_refresh_timer_ok = false;
}

void CProcessTopPlugin::KickRefreshTick() {
    // 方案一「开窗即拍」：one-shot（due=0, period=0）补一拍。句柄复用式
    // ——CreateTimerQueueTimer 传入非空 *phNewTimer 且为有效句柄时是
    // 「重置既有 timer」而非新建：已触发的 one-shot 被复活重排 due=0，
    // 未触发的重新排队，全程只有一个句柄，零泄漏；也不在回调里删自己
    //（due=0 时回调可能先于 Create 返回执行，自删模式有拿不到句柄的窗口）
    // 只从 UI 线程调用（三个触发点都在 UI 线程），m_kick_timer 无竞争；
    // ShutdownForDllUnload/析构统一删除。并发投递的安全性：RefreshTick
    // 自带 m_refresh_busy CAS 防重入，kick 与周期 timer 撞车最多丢一拍
    //（下个周期补上），不会重入
    if (m_kick_timer) {
        CreateTimerQueueTimer(&m_kick_timer, nullptr, RefreshTimerProc, this,
                              0, 0, WT_EXECUTELONGFUNCTION);
    } else {
        HANDLE h = nullptr;
        if (CreateTimerQueueTimer(&h, nullptr, RefreshTimerProc, this,
                                  0, 0, WT_EXECUTELONGFUNCTION)) {
            m_kick_timer = h;
        }
    }
}

void CProcessTopPlugin::StopKickTimer(bool wait) {
    // A3（2026-11-08 审查）：wait=true 同步等待回调收尾——原实现恒传
    // nullptr 异步删除，DLL 卸载（DllMain DETACH/静态析构）路径若恰有
    // 一次 due=0 的 kick 补拍在飞，DllMain 返回、DLL 解除映射后回调
    // 继续跑已卸载的 RefreshTimerProc → 宿主崩溃（同路径的
    // StopRefreshTimer 一直用 INVALID_HANDLE_VALUE，kick 与之对齐）。
    // kick 是 one-shot，等待上限一拍内；wait=false 保留给回调内自停场景
    //（当前无此调用方，留对称接口）
    if (m_kick_timer) {
        DeleteTimerQueueTimer(nullptr, m_kick_timer,
                              wait ? INVALID_HANDLE_VALUE : nullptr);
        m_kick_timer = nullptr;
    }
}

void CProcessTopPlugin::CheckLanguageChange() {
    const wchar_t* bcp = (m_app ? m_app->GetStringRes(L"BCP_47", L"general") : nullptr);
    std::wstring tm = bcp && bcp[0] ? bcp : L"zh-CN";
    if (I18n::CheckAndReload(tm)) {
        WindowManager::Instance().PostToAll(WM_PTM_LANG_CHANGED, 0, 0);
    }
}

void CProcessTopPlugin::ApplyLanguageNow() {
    // M4 选项对话框「确定」路径：手动语言切换即时生效
    I18n::SetLang(m_settings.lang);
    I18n::Reload();
    WindowManager::Instance().PostToAll(WM_PTM_LANG_CHANGED, 0, 0);
}

void CProcessTopPlugin::RestartRefreshTimer() {
    StartRefreshTimer();
}

void CProcessTopPlugin::ApplyWindowMode() {
    // M6 §4.5：三项生效。多窗开关取消 = 收敛到单窗（保留第一窗，其余
    // 销毁——对话框 OK 的 UI 线程不在被销毁窗的消息栈里，同步 erase 安全）；
    // 默认指标确定 = 重置当前单窗指标（§3.2 持久化语义）；出现方式：
    // 常驻 → 立即显示（记忆位置或组布局，不挂锚），hover → 收起回 hover 态
    auto& mgr = WindowManager::Instance();
    if (!m_settings.multi_window) {
        while (mgr.Count() > 1) mgr.DestroyAt(mgr.Count() - 1);
    }
    if (!m_settings.multi_window && mgr.Count() == 1) {
        if (auto* w = mgr.At(0))
            w->SetKind((MetricKind)m_settings.default_metric);
    }
    if (m_settings.popup_mode == 1) {
        if (!mgr.GroupVisible()) {
            mgr.ShowGroupAt(GetStartupAnchor());
            mgr.DetachAnchorTracker();   // 常驻不跟锚
        }
    } else {
        m_group_pinned = false;
        mgr.HideGroup();
    }
    m_settings_dirty = true;
}

// ---- UI-thread entry points ----

void CProcessTopPlugin::TopListRefreshFromSnapshot() {
    // 锁内拷一次快照 → 逐窗灌数据（每窗 kind/io_view/topn 来自各自 cfg，
    // 不再回写全局 settings——cfg 即配置本体，方案 §3.4）
    MetricsSnapshot snap;
    bool valid;
    {
        EnterCriticalSection(&m_data_lock);
        snap = m_snapshot;
        valid = m_snapshot_valid;
        LeaveCriticalSection(&m_data_lock);
    }
    WindowManager::Instance().RefreshAll(snap, valid, m_settings.topn);
}

ITMPlugin::OptionReturn CProcessTopPlugin::ShowOptionsDialog(void* hParent) {
    return PtShowOptionsDialog((HWND)hParent);
}

// ---- M4 选项对话框接缝 ----

void CProcessTopPlugin::CopySnapshot(MetricsSnapshot& out, bool& valid) {
    EnterCriticalSection(&m_data_lock);
    out = m_snapshot;
    valid = m_snapshot_valid;
    LeaveCriticalSection(&m_data_lock);
}

std::vector<std::wstring> CProcessTopPlugin::EnumerateGpuEnginesForDialog() {
    if (m_gpu.IsRunning()) {
        MetricsSnapshot snap;
        bool valid;
        CopySnapshot(snap, valid);
        if (!snap.gpu_engtypes.empty()) return snap.gpu_engtypes;
    }
    // B-3 兜底（2026-11-25 审查）：采集没在跑（冷态 / GPU 迟停已真停）时
    // 用最后一次拿到的引擎表——两处都空才走一次性 PDH 查询（含 60ms 双
    // 样本睡眠，UI 线程同步）。冷态打开设置页不再空区块，常态也不再卡 UI
    std::vector<std::wstring> last = m_gpu.LastEngtypes();
    if (!last.empty()) return last;
    return m_gpu.EnumerateEngines();
}

void CProcessTopPlugin::GetIoStatusForDialog(wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    FileIoGrade g = m_etw.Grade();
    switch (g) {
    case FileIoGrade::A:
        wcsncpy_s(out, cap, TR(L"√ 正在按文件读写精确统计（不含网络流量）"), _TRUNCATE);
        break;
    case FileIoGrade::B:
        wcsncpy_s(out, cap, TR(L"√ 正在按文件读写精确统计（不含网络流量，兼容模式）"), _TRUNCATE);
        break;
    case FileIoGrade::C: {
        // 2026-11-07 用户反馈重写：不露 A/B/C 档位与 ETW 会话名等内部术语；
        // 面向用户的口径语义 + 中文原因 + 可操作指引（重试）
        wcsncpy_s(out, cap, TR(L"△ 精确统计不可用，已降级为全口径（含网络流量）"), _TRUNCATE);
        // 原因追加（GetStatusText 的 "C: reason" 段 → 中文映射）
        wchar_t base[160];
        m_etw.GetStatusText(base, 160);
        const wchar_t* p = wcschr(base, L':');
        if (p && p[1] == L' ' && p[2]) {
            const wchar_t* reason = p + 2;
            const wchar_t* zh = nullptr;
            if (wcscmp(reason, L"need admin") == 0)
                zh = TR(L"需要管理员权限（用管理员身份重启 TrafficMonitor）");
            else if (wcscmp(reason, L"session collision") == 0)
                zh = TR(L"上次会话残留占用（点「重试」接管）");
            else if (wcscmp(reason, L"StartTrace failed") == 0 ||
                     wcscmp(reason, L"OpenTrace failed") == 0)
                zh = TR(L"系统会话启动失败（点「重试」）");
            else if (wcscmp(reason, L"NT Kernel Logger busy") == 0)
                zh = TR(L"系统会话被其他程序占用");
            else if (wcscmp(reason, L"session ended") == 0)
                zh = TR(L"会话已结束（点「重试」重建）");
            if (zh && wcslen(out) + 4 + wcslen(zh) < cap) {
                wcscat_s(out, cap, TR(L"—— "));
                wcscat_s(out, cap, zh);
            }
        }
        break;
    }
    default:
        wcsncpy_s(out, cap, TR(L"未运行（当前没有磁盘 IO 窗口，自动停止）"), _TRUNCATE);
        break;
    }
}

void CProcessTopPlugin::DataRequired() {
    EnsureInitialized();   // B-3：call_once 幂等（并发入口等待首次完成）
    if (m_refresh_timer_ok) return;   // fast path: the refresh timer owns collection
    // timer could not be created: degrade to TM's 1s tick
    RefreshTick();
}

// ============================================================
// DLL entry + export
// ============================================================

extern "C" BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        s_dll_hinst = (HINSTANCE)hModule;
    } else if (reason == DLL_PROCESS_DETACH) {
        // Mark shutdown BEFORE anything else: window teardown must not
        // DestroyWindow through synchronous callbacks (issue #7 discipline)
        g_shutting_down = true;
        // X-3 注释治本（2026-11-25 审查 §〇，旧注释把两条分支的语境写反了）：
        // reserved == NULL = 显式 FreeLibrary 卸载——这才是 TM 上的常走分支
        //（main 返回 → exit() → ~CTrafficMonitorApp → ~CPluginManager →
        // FreeLibrary，DllMain 到来时 tick/ETW/UI 线程全部活着，所以正常
        // 退出的收尾必须前移到 WM_CLOSE 的「退出前先收」）。
        // reserved != NULL = 进程正在退出（Win8 起 ExitProcess 先结束其它
        // 线程、再按初始化的反序调 DllMain）——这条在 TM 上从来走不到
        //（TM 是 FreeLibrary 正序卸载），g_ptm_exit_threads_dead 的判定
        // 只作宿主行为变化的防御保留。
        DWORD build = 0;
        g_ptm_exit_threads_dead = (reserved != nullptr) && PTM_GetOSBuild(build) && build >= 9200;
        // free_library（reserved == NULL）：代码页即将解除映射，VEH 摘除
        // 排在收尾最后一步（X-5），理由见 ShutdownForDllUnload /
        // UninstallCrashHandlers
        CProcessTopPlugin::Instance().ShutdownForDllUnload(reserved == nullptr);
    }
    return TRUE;
}

extern "C" {
    __declspec(dllexport) ITMPlugin* TMPluginGetInstance() {
        return &CProcessTopPlugin::Instance();
    }
}

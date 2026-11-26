#pragma once
#include <cstdio>
#include <atomic>
#include <windows.h>
#include <shellscalingapi.h>

// DLL's HINSTANCE (captured in plugin_main.cpp DllMain)
extern HINSTANCE s_dll_hinst;

// 进程正在退出（Win8+ 反序卸载语境）且其它线程已被系统结束：DllMain
// (DETACH, reserved != NULL) 时置位，定义在 plugin_main.cpp。
// X-3 注释治本（2026-11-25 审查 §〇）：TM 上这条分支走不到——TM 卸载
// 插件恒为 FreeLibrary（main 返回 → exit() → ~CPluginManager →
// FreeLibrary），reserved 恒为 NULL、本标志恒为 false；reserved != NULL
// 需要 ExitProcess 先杀线程再按反序调 DllMain，而 TM 的 FreeLibrary 发生
// 在 exit() 内部、早于 ExitProcess。判定保留只作宿主行为变化的防御。
// PNM issue #20 的教训仍然有效（万一日落到这条分支）：反序卸载语境下
// ETW 会话绝不能停——ControlTraceW(STOP) 会让系统做一轮信息采集，采集
// 要调的模块此刻都已卸载，Windows 10 上走到「网卡」那项调进 dhcpcsvc6
//（堆句柄已被自己的卸载清零），每次托盘退出必崩（转储逐帧一致）。
extern volatile bool g_ptm_exit_threads_dead;

// 「退出前先停」已装上（TM 主窗已被子类化，WM_CLOSE 会先停 ETW 会话再
// 放行退出）。读写都用原子/主线程纪律，见 plugin_main.cpp。
extern std::atomic<bool> g_ptm_exit_watch_armed;

// Debug output directory: <dll dir>\ProcessTopMonitor\debug\ — everything
// plugin-related stays in one place next to the config folder (settings.json
// lives in <dll dir>\ProcessTopMonitor\). ALL diagnostic outputs go here:
// crash.log, werdumps/, etw_file.log. The plugin writes no dump of its own.
// Pure Win32 + manual loop: safe to call from the zero-CRT invalid-parameter
// handler.
inline bool PTM_GetDebugDir(wchar_t* buf, size_t cap) {
    if (!buf || cap < 64) return false;
    buf[0] = 0;
    HINSTANCE h = s_dll_hinst;
    DWORD n = h ? GetModuleFileNameW(h, buf, (DWORD)cap) : 0;
    if (n == 0 || n >= cap) return false;
    size_t last = (size_t)-1;
    for (size_t i = 0; i < n; i++) if (buf[i] == L'\\') last = i;
    if (last == (size_t)-1) return false;
    // 1) <dll dir>\ProcessTopMonitor (config folder - may not exist yet)
    static const wchar_t sub1[] = L"\\ProcessTopMonitor";
    size_t sub1len = (sizeof(sub1) / sizeof(wchar_t)) - 1;
    if (last + sub1len >= cap) return false;
    memcpy(buf + last, sub1, (sub1len + 1) * sizeof(wchar_t));
    CreateDirectoryW(buf, nullptr);
    // 2) <dll dir>\ProcessTopMonitor\debug
    static const wchar_t sub2[] = L"\\debug";
    size_t sub2len = (sizeof(sub2) / sizeof(wchar_t)) - 1;
    size_t cur = last + sub1len;
    if (cur + sub2len >= cap) return false;
    memcpy(buf + cur, sub2, (sub2len + 1) * sizeof(wchar_t));
    CreateDirectoryW(buf, nullptr);
    return true;
}

// Posted to top-list windows from the refresh timer thread: the window then
// pulls the latest snapshot on ITS OWN (UI) thread — never touch window
// members (std::vector etc.) from another thread (heap corruption risk).
#define WM_PTM_REFRESH (WM_APP + 1)
#define WM_PTM_LANG_CHANGED (WM_APP + 6)
// Posted (possibly from the tick thread) to a live window: run WindowManager
// dead-window reclamation on the UI thread (vector mutation is UI-only)
#define WM_PTM_RECLAIM (WM_APP + 7)
// PNM → PTM 让位通知（问题④不对称秩序，紧接本插件 WM_APP+1..7 段）：
// PNM PositionWindow 定位完成（占住方位公式正位）后 Post 给同进程可见
// PTMTopList_ 窗，PTM 收到即 LayoutGroup 重排让到旁边。只 Post 不 Send
// ——跨 DLL 单向弱通知，PTM 未加载/无窗时自然无人处理；PNM 侧以裸
// 常量 WM_APP+8 对齐（两 DLL 不共享头文件），幂等无副作用
#define WM_PTM_YIELD (WM_APP + 8)
// tick 线程 → watchdog 窗（UI 线程）：代执行窗口侧同步动作（死窗收尸 +
// 刷新广播 + 零窗停表，A1 治本——tick 线程不再触碰 m_windows vector，
// 与 WM_PTM_RECLAIM 同构，触发点也从 tick 侧移到 UI 消息驱动）
#define WM_PTM_TICK_SYNC (WM_APP + 9)

// Measure text width (pixels) with a given font. DPI-native by definition.
inline int PTM_MeasureText(HDC hdc, HFONT hFont, const wchar_t* text) {
    if (!text || !text[0]) return 0;
    HFONT hOld = hFont ? (HFONT)SelectObject(hdc, hFont) : nullptr;
    SIZE sz = {};
    GetTextExtentPoint32W(hdc, text, (int)wcslen(text), &sz);
    if (hOld) SelectObject(hdc, hOld);
    return sz.cx;
}

// ---- shared value formatting (raw values kept, no premature rounding of
// the underlying doubles beyond display units) ----

inline void FormatSpeed(double bps, wchar_t* buf, int n) {
    if (bps < 0.01) wcsncpy_s(buf, n, L"0 B/s", _TRUNCATE);
    else if (bps < 1024) swprintf_s(buf, n, L"%.0f B/s", bps);
    else if (bps < 1048576) swprintf_s(buf, n, L"%.1f KB/s", bps / 1024.0);
    else swprintf_s(buf, n, L"%.2f MB/s", bps / 1048576.0);
}

// Memory amount: MB/GB with the raw fractional value shown
inline void FormatMem(uint64_t bytes, wchar_t* buf, int n) {
    double mb = bytes / 1048576.0;
    if (mb < 1024.0) swprintf_s(buf, n, L"%.0f MB", mb);
    else swprintf_s(buf, n, L"%.2f GB", mb / 1024.0);
}

inline void FormatBytes(uint64_t bytes, wchar_t* buf, int n) {
    if (bytes == 0) wcsncpy_s(buf, n, L"0 B", _TRUNCATE);
    else if (bytes < 1024ULL) swprintf_s(buf, n, L"%llu B", bytes);
    else if (bytes < 1048576ULL) swprintf_s(buf, n, L"%.1f KB", bytes / 1024.0);
    else if (bytes < 1073741824ULL) swprintf_s(buf, n, L"%.2f MB", bytes / 1048576.0);
    else swprintf_s(buf, n, L"%.2f GB", bytes / 1073741824.0);
}

// ============================================================
// OS version gate
// RtlGetVersion via GetProcAddress: the truth-telling API (no
// VerifyVersionInfo compatibility lie), and never enters the import
// table so the DLL keeps loading on any Windows.
// ============================================================

// OS build number (9200 = Win8, 10240 = Win10 1507, 16299 = 1709, ...).
// False only if RtlGetVersion itself is unavailable.
inline bool PTM_GetOSBuild(DWORD& build) {
    typedef LONG(WINAPI* PFN_RtlGetVersion)(PRTL_OSVERSIONINFOW);
    static DWORD cached = 0;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        auto fn = (PFN_RtlGetVersion)GetProcAddress(
            GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        RTL_OSVERSIONINFOW vi = { sizeof(vi) };
        if (fn && fn(&vi) == 0) cached = vi.dwBuildNumber;
    }
    build = cached;
    return cached != 0;
}

// Multiple system logger sessions exist from Win8 (build 9200): our own
// EVENT_TRACE_SYSTEM_LOGGER_MODE FileIo session can coexist with PNM's
// NT Kernel Logger. Below Win8 only the single NT Kernel Logger exists.
inline bool PTM_IsWin8Plus() {
    DWORD build = 0;
    return PTM_GetOSBuild(build) && build >= 9200;
}

// SWCA accent blur/acrylic (ACCENT_ENABLE_BLURBEHIND/ACRYLICBLURBEHIND)
// actually renders starting with Win10 1703 (build 15063). Below that the
// popup's acrylic/blur backdrops silently degrade to plain transparency.
inline bool PTM_IsAccentBlurSupported() {
    DWORD build = 0;
    return PTM_GetOSBuild(build) && build >= 15063;
}

// ============================================================
// DPI / multi-monitor helpers
// Same approach as TrafficMonitor's own DPIFromRect:
// MonitorFromRect + shcore!GetDpiForMonitor(MDT_EFFECTIVE_DPI).
// Works per-monitor regardless of host process DPI awareness.
// ============================================================

typedef HRESULT (WINAPI *PFN_GetDpiForMonitor)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);

inline PFN_GetDpiForMonitor PTM_GetDpiForMonitorProc() {
    static PFN_GetDpiForMonitor pfn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        HMODULE shcore = LoadLibraryW(L"shcore.dll");
        if (shcore)
            pfn = (PFN_GetDpiForMonitor)GetProcAddress(shcore, "GetDpiForMonitor");
    }
    return pfn;
}

// DPI scale (1.0 = 100%) for a given monitor
inline float PTM_GetDpiScaleForMonitor(HMONITOR mon) {
    if (!mon) return 1.0f;
    auto pfn = PTM_GetDpiForMonitorProc();
    if (pfn) {
        UINT dx = 96, dy = 96;
        if (SUCCEEDED(pfn(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dy > 0)
            return (float)dy / 96.0f;
    }
    return 1.0f;
}

// DPI scale for the monitor that contains (or is nearest to) the given rect
inline float PTM_GetDpiScaleForRect(const RECT& rc) {
    return PTM_GetDpiScaleForMonitor(MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST));
}

// Work area of the monitor that contains (or is nearest to) the given rect
inline bool PTM_GetWorkAreaForRect(const RECT& rc, RECT& out_work, RECT& out_monitor) {
    HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &out_work, 0);
        out_monitor = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        return false;
    }
    out_work = mi.rcWork;
    out_monitor = mi.rcMonitor;
    return true;
}

// ============================================================
// 桌面层锚点（2026-11-10 方案② D1=A：置顶关闭时常驻窗落桌面部件层，
// Rainmeter「On desktop」同款手法）。Windows 桌面 Z 序（常态）：
// Progman（壁纸）→ WorkerW（壁纸副本，存在时）→ SHELLDLL_DefView
// （桌面图标宿主）→ 普通窗口带 → 置顶带。目标落点 = DefView 之下、
// WorkerW/Progman 之上。返回应 insert-after 的句柄（即壁纸层 WorkerW，
// SetWindowPos(hwnd, after,...) 把本窗放在 after 之下——after 是
// WorkerW 时本窗在 WorkerW 与 Progman 之间，正好贴壁纸顶）；探测失败
// 返回 nullptr（调用方兜底 HWND_BOTTOM）
// ============================================================
inline HWND PTM_DesktopLayerAnchor() {
    // 1) 发 0x052C 让系统确保 WorkerW 链存在（无壁纸工具时 DefView 直接
    //    挂 Progman 下；消息幂等、无感，Rainmeter 同款）
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman)
        SendMessageTimeoutW(progman, 0x052C, 0, 1, SMTO_ABORTIFHUNG, 200, nullptr);
    // 2) 找 SHELLDLL_DefView，取其 Z 序后继（即壁纸层 WorkerW）
    HWND defview = FindWindowExW(nullptr, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!defview) return nullptr;
    HWND after = GetWindow(defview, GW_HWNDNEXT);   // 通常是 WorkerW
    return after ? after : progman;   // 无后继时兜底 Progman 之上
}

// ============================================================
// WER LocalDumps 登记（本插件唯一的转储来源，插件自己不写 dump；受设置页
// 「崩溃时自动保存转储」开关控制）。root / key_path 可注入：生产环境传
// HKLM + PTM_WerLocalDumpsKey()，自动化验证传 HKCU 临时键，不碰真实登记。
// 登记与移除固定走 64 位注册表视图（KEY_WOW64_64KEY）：WER 只读 64 位
// 视图，崩溃的哪怕是 32 位进程也一样（PNM issue #20 在 Win11 26300 上
// 实测：WOW6432Node 视图里的登记不生效，转储退回 %LOCALAPPDATA%\CrashDumps；
// 同一份登记写到 64 位视图才落进 DumpFolder）。32 位 Windows 上该标志
// 被系统忽略，行为不变。
// ============================================================

inline const wchar_t* PTM_WerLocalDumpsKey() {
    return L"SOFTWARE\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps\\TrafficMonitor.exe";
}

// DumpFolder 指向本插件的 debug\werdumps 才算「我们自己写的登记」——
// 兄弟插件 PNM 登记的是同一个键（后加载者覆盖 DumpFolder），不是我们
// 的一律不动。按路径后缀 + 忽略大小写匹配：portable 目录被整体搬走后
// 旧登记仍认得出。
inline bool PTM_WerFolderIsOurs(const wchar_t* folder) {
    if (!folder) return false;
    size_t len = wcslen(folder);
    while (len > 0 && folder[len - 1] == L'\\') len--;
    static const wchar_t kSuffix[] = L"\\plugins\\ProcessTopMonitor\\debug\\werdumps";
    const size_t slen = (sizeof(kSuffix) / sizeof(kSuffix[0])) - 1;
    if (len < slen) return false;
    return CompareStringOrdinal(folder + len - slen, (int)slen, kSuffix, (int)slen, TRUE) == CSTR_EQUAL;
}

// 写 DumpFolder / DumpType=1（MiniDump）/ DumpCount=3。需要管理员权限，
// 非提权进程写不进 HKLM 时返回 false（WER 转储不可用，插件自己写的
// crash.log 不受影响）。
inline bool PTM_WerRegister(HKEY root, const wchar_t* key_path, const wchar_t* dump_dir) {
    HKEY hk = nullptr;
    REGSAM sam = KEY_SET_VALUE | KEY_WOW64_64KEY;
    if (RegCreateKeyExW(root, key_path, 0, nullptr, 0, sam, nullptr, &hk, nullptr) != ERROR_SUCCESS)
        return false;
    DWORD type = 1;   // MiniDump（全量 dump 单次 300-400MB，PNM 实测教训）
    DWORD count = 3;  // 最多保留 3 份
    bool ok = RegSetValueExW(hk, L"DumpFolder", 0, REG_SZ, (const BYTE*)dump_dir,
                             (DWORD)((wcslen(dump_dir) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS
        && RegSetValueExW(hk, L"DumpType", 0, REG_DWORD, (const BYTE*)&type, sizeof(type)) == ERROR_SUCCESS
        && RegSetValueExW(hk, L"DumpCount", 0, REG_DWORD, (const BYTE*)&count, sizeof(count)) == ERROR_SUCCESS;
    RegCloseKey(hk);
    return ok;
}

enum PtmWerUnreg {
    PTM_WER_REMOVED = 0,     // 登记已移除（或开启方向已成功写入）
    PTM_WER_NOT_FOUND,       // 本来就没有登记
    PTM_WER_NOT_OURS,        // 登记指向别的目录（如 PNM 的），不动
    PTM_WER_REMOVE_FAILED,   // 是我们的登记但删不掉（非提权写不了 HKLM）
    PTM_WER_REG_FAILED,      // 开启方向：登记写不进去（非提权写不了 HKLM）
                             //（B-2，2026-11-25 审查：开启失败与关闭失败
                             // 对称，设置页两边都提示，不再装作已开启）
};

inline PtmWerUnreg PTM_WerUnregister(HKEY root, const wchar_t* key_path) {
    HKEY hk = nullptr;
    REGSAM sam = KEY_QUERY_VALUE | KEY_WOW64_64KEY;
    LSTATUS st = RegOpenKeyExW(root, key_path, 0, sam, &hk);
    if (st == ERROR_FILE_NOT_FOUND) return PTM_WER_NOT_FOUND;
    // 打不开就读不到 DumpFolder，无法判断归属：按「没关干净」上报，不装作已移除
    if (st != ERROR_SUCCESS) return PTM_WER_REMOVE_FAILED;
    wchar_t cur[MAX_PATH] = L"";
    DWORD cb = sizeof(cur);
    bool have = RegQueryValueExW(hk, L"DumpFolder", nullptr, nullptr, (BYTE*)cur, &cb) == ERROR_SUCCESS;
    RegCloseKey(hk);
    if (!have) return PTM_WER_NOT_FOUND;
    if (!PTM_WerFolderIsOurs(cur)) return PTM_WER_NOT_OURS;
    // 是我们的登记：用带 KEY_SET_VALUE 的同一个 64 位视图删三值
    sam = KEY_SET_VALUE | KEY_WOW64_64KEY;
    if (RegOpenKeyExW(root, key_path, 0, sam, &hk) != ERROR_SUCCESS)
        return PTM_WER_REMOVE_FAILED;
    bool ok = RegDeleteValueW(hk, L"DumpFolder") == ERROR_SUCCESS
        && RegDeleteValueW(hk, L"DumpType") == ERROR_SUCCESS
        && RegDeleteValueW(hk, L"DumpCount") == ERROR_SUCCESS;
    RegCloseKey(hk);
    return ok ? PTM_WER_REMOVED : PTM_WER_REMOVE_FAILED;
}

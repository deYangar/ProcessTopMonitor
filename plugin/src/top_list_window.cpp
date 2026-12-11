// top_list_window.cpp — ranking popup: ULW pipeline (PNM-inherited) + N rows
#include "top_list_window.h"
#include "plugin_main.h"    // WM_PTM_REFRESH pulls the snapshot via the plugin
#include "window_manager.h"
#include "options_dialog.h" // 371 右键直达插件设置（2026-11-10 方案）
#include "utils.h"
#include "i18n.h"
#include <shellapi.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <imm.h>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "msimg32.lib")

HINSTANCE s_dll_hinst = nullptr;                 // captured in DllMain (plugin_main.cpp)
volatile bool g_shutting_down = false;

// 显存口径（专用 / 专用+共享，方案 §2.5）：窗口绘制/摘要共用，设置经 plugin
static bool PtVramWithShared() {
    return CProcessTopPlugin::Instance().GpuScope().vram_with_shared;
}

void PtSafeDestroyWindow(HWND hwnd) {
    if (!hwnd) return;
    // Detach IME first (third-party IME hooks must not run in the destroy
    // callback), SEH as the last resort — issue #7 discipline, PNM-inherited.
    ImmAssociateContext(hwnd, nullptr);
    __try {
        DestroyWindow(hwnd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ============================================================
// multi-instance dispatch: HWND -> this
// ============================================================
namespace {
struct WndReg {
    HWND hwnd;
    CTopListWindow* self;
};
std::vector<WndReg>& RegTable() {
    static std::vector<WndReg> t;    // UI-thread only, no lock
    return t;
}
} // namespace

CTopListWindow* CTopListWindow::FromHwnd(HWND hwnd) {
    for (auto& r : RegTable())
        if (r.hwnd == hwnd) return r.self;
    return nullptr;
}

LRESULT CALLBACK CTopListWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (auto* self = FromHwnd(hwnd))
        return self->HandleMessage(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// SWCA (undocumented but stable since Win8) — PNM-inherited verbatim
// ============================================================
namespace {

enum PTM_ACCENT_STATE {
    PTM_ACCENT_ENABLE_BLURBEHIND = 3,
    PTM_ACCENT_ENABLE_ACRYLICBLURBEHIND = 4,
};
struct PTM_ACCENT_POLICY {
    int nAccentState;
    int nFlags;
    UINT nColor;       // ABGR
    int nAnimationId;
};
struct PTM_WINDOWCOMPOSITIONATTRIBDATA {
    int nAttribute;    // 19 = WCA_ACCENT_POLICY
    void* pData;
    ULONG dataSize;
};
typedef BOOL(WINAPI* PFN_SetWindowCompositionAttribute)(HWND, PTM_WINDOWCOMPOSITIONATTRIBDATA*);

PFN_SetWindowCompositionAttribute PtGetSWCA() {
    static PFN_SetWindowCompositionAttribute pfn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32)
            pfn = (PFN_SetWindowCompositionAttribute)GetProcAddress(
                user32, "SetWindowCompositionAttribute");
    }
    return pfn;
}

} // namespace

// ============================================================
// construction / destruction
// ============================================================

CTopListWindow::CTopListWindow() {
    m_dark_mode = true;
    m_text_dark = true;
}

CTopListWindow::~CTopListWindow() {
    if (m_hwnd) {
        if (g_shutting_down || !IsWindow(m_hwnd)) {
            m_hwnd = nullptr;   // DLL unload or already-destroyed HWND (issue #7)
        } else {
            PtSafeDestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
    }
    DestroyBlurLayer();
    HDC dcs[4] = { m_cov_a_dc, m_cov_c_dc, m_ulw_dc, m_snap_dc };
    HBITMAP bmps[4] = { m_cov_a_bmp, m_cov_c_bmp, m_ulw_bmp, m_snap_bmp };
    for (int i = 0; i < 4; i++) {
        if (dcs[i]) DeleteDC(dcs[i]);
        if (bmps[i]) DeleteObject(bmps[i]);
    }
    m_cov_a_dc = m_cov_c_dc = m_ulw_dc = m_snap_dc = nullptr;
    m_cov_a_bmp = m_cov_c_bmp = m_ulw_bmp = m_snap_bmp = nullptr;
    m_cov_a_bits = m_cov_c_bits = m_ulw_bits = m_snap_bits = nullptr;
    for (auto& [k, icon] : m_icon_cache)
        if (icon) DestroyIcon(icon);
    if (m_font_normal) DeleteObject(m_font_normal);
    if (m_font_small) DeleteObject(m_font_small);
    if (m_pen_separator) DeleteObject(m_pen_separator);
    // 不 UnregisterClass：窗口类是 DLL 级共享的（多实例同类名），第一个
    // 实例销毁就注销会让其余实例的消息分发崩——类随进程退出自然清理
    UnregisterDispatch();
}

void CTopListWindow::UnregisterDispatch() {
    // deregister from the dispatch table（UI 线程调用；tick 线程的收尸
    // 转由 WM_PTM_RECLAIM 回到 UI 线程，RegTable 保持 UI 线程私有）
    auto& t = RegTable();
    for (size_t i = 0; i < t.size(); i++)
        if (t[i].self == this) { t.erase(t.begin() + i); break; }
}

bool CTopListWindow::EnsureClassRegistered(HINSTANCE hInst) {
    wchar_t cls[64];
    swprintf_s(cls, 64, L"PTMTopList_%p", hInst);
    WNDCLASSEXW wcExist = {};
    wcExist.cbSize = sizeof(wcExist);
    if (GetClassInfoExW(hInst, cls, &wcExist)) return true;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DefWindowProcW;     // subclassed per-window at Create
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = cls;
    return RegisterClassExW(&wc) != 0;
}

bool CTopListWindow::Create(const POINT* suggested) {
    m_hinst = s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(nullptr);
    if (!EnsureClassRegistered(m_hinst)) return false;

    wchar_t cls[64];
    swprintf_s(cls, 64, L"PTMTopList_%p", m_hinst);
    // M6 §4.1.1：去掉 WS_EX_APPWINDOW——任务栏不该出现 PTM 弹窗按钮
    // （TOOLWINDOW 已足够；APPWINDOW 会强制作业栏按钮）
    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        cls, L"", WS_POPUP,
        0, 0, BASE_WIDTH, 400,
        nullptr, nullptr, m_hinst, nullptr);
    if (!m_hwnd) return false;

    RegTable().push_back({ m_hwnd, this });
    SetWindowLongPtrW(m_hwnd, GWLP_WNDPROC, (LONG_PTR)StaticWndProc);

    // DWM: no system rounding / NC rendering — ULW alpha owns the shape
    // (PNM: DWMWCP_DEFAULT policy rounding would draw a dark halo)
    int corner_pref = 1;   // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(m_hwnd, 33, &corner_pref, sizeof(corner_pref));
    int nc_policy = 2;     // DWMNCRP_DISABLED
    DwmSetWindowAttribute(m_hwnd, 2, &nc_policy, sizeof(nc_policy));

    // 顶部惯性：右上角级联（无持久化位置时），不压任务栏
    POINT pos;
    if (suggested && (suggested->x != INT_MIN)) {
        pos = *suggested;
    } else {
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        pos.x = wa.right - BASE_WIDTH - 40;
        pos.y = wa.top + 60;
    }
    SetWindowPos(m_hwnd, nullptr, pos.x, pos.y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    m_dark_mode = IsDarkMode();
    m_text_dark = m_dark_mode;
    UpdateDpiScale();
    RecreateScaledResources();

    // icon pump timer: fills uncached icons frame-split (draw is cache-only)
    SetTimer(m_hwnd, 1, 200, nullptr);
    return true;
}

void CTopListWindow::Destroy() {
    // blur 层必须先于内容窗销毁（M6 问题②治本）：旧序只销内容窗，点击
    // 穿透的 blur 靠下一拍 ReclaimDead 收尸——最后一窗关闭会先停定时器，
    // blur 滞留桌面成亚克力残影
    DestroyBlurLayer();
    if (m_tip_hwnd) {
        DestroyWindow(m_tip_hwnd);
        m_tip_hwnd = nullptr;
        m_tip_row = -1;
    }
    if (m_hwnd && !g_shutting_down) {
        PtSafeDestroyWindow(m_hwnd);
        // m_hwnd 故意保留死句柄不置空：ReclaimDead 用 GetHwnd() &&
        // !IsWindow(hwnd) 识别待收尸对象——置空会让该窗永远识别不到
        // （M1 老代码同病，× 后对象滞留至进程退出）
    }
    m_visible = false;
    UnregisterDispatch();
    // × 语义 = windows[] 删行（配置不保留，方案 §3.2）：标脏等节流落盘
    CProcessTopPlugin::Instance().m_settings_dirty = true;
    WindowManager::Instance().RecomputeBoundMask();
}

// ============================================================
// 行级 tooltip（核型拆分 §5：CPU/P核/E核 视图行的 P/E 明细）
// 手动 TRACK 模式：mousemove 算命中行并重灌文本，离开收起。文本每拍
// 随 mousemove 刷新（数据更新时 tooltip 跟着新）；位置 = 光标右下。
// ============================================================

void CTopListWindow::EnsureRowTooltip() {
    if (m_tip_hwnd || !m_hwnd) return;
    m_tip_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT,
                                 TOOLTIPS_CLASSW, nullptr,
                                 WS_POPUP | TTS_ALWAYSTIP,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 10, 10,
                                 m_hwnd, nullptr, m_hinst, nullptr);
    if (!m_tip_hwnd) return;
    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_TRACK | TTF_ABSOLUTE | TTF_TRANSPARENT;
    ti.hwnd = m_hwnd;
    ti.uId = 1;
    ti.lpszText = (LPWSTR)L"";
    SendMessageW(m_tip_hwnd, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    SendMessageW(m_tip_hwnd, TTM_SETMAXTIPWIDTH, 0, 360);
}

void CTopListWindow::UpdateRowTooltip(const POINT& client_pt) {
    // 异构机器且通道有效才显示（§5：同构/不可用零侵入；合并方案 D4：
    // 强制「仅总量」→ 采样通道不启 → split_valid=false 自动隐藏；
    // IO 窗口在跑时会话顺路供数 = 白拿场景照样显示明细）
    if (m_kind != MetricKind::Cpu || !m_cpu_split_valid) {
        HideRowTooltip();
        return;
    }
    // 命中行（与 DrawContent 布局一致：PADDING+HEADER+SUMMARY+状态行+行区）
    StatusTone lines[4];
    int nlines = 0;
    ActiveStatusLines(lines, nlines);
    int rows_top = PADDING + HEADER_H + SUMMARY_H + nlines * STATUS_H;
    if (client_pt.y < rows_top || m_rows.empty()) { HideRowTooltip(); return; }
    int row = (client_pt.y - rows_top) / ROW_HEIGHT;
    if (row < 0 || row >= (int)m_rows.size()) { HideRowTooltip(); return; }

    EnsureRowTooltip();
    if (!m_tip_hwnd) return;

    // 文本：进程名 + P/E 明细（行 passthrough）。纯总量形态的行
    // r.value = 全机 CPU%（一并展示）；核型分列形态 r.value = max(P,E)
    // 排序键，再标 CPU 会误导（核型面板时代的误标随合并修正）——只列
    // 两核群明细
    const TopRow& r = m_rows[(size_t)row];
    std::wstring name = r.name;
    if (name.size() > 4) {
        std::wstring ext = name.substr(name.size() - 4);
        if (ext == L".exe" || ext == L".EXE") name = name.substr(0, name.size() - 4);
    }
    wchar_t text[512];
    // C-3/C-4 同型（2026-11-10 审查）：进程名（不受控，%.200s）+ TR 译文
    // 一律 _TRUNCATE 截断语义
    if (SplitDisplayActive()) {
        if (m_cpu_split_x3d)
            _snwprintf_s(text, 512, _TRUNCATE, L"%.200s\nX3D %.1f%% · %s %.1f%%",
                         name.c_str(), r.cpu_p_pct, TR(L"标准"), r.cpu_e_pct);
        else
            _snwprintf_s(text, 512, _TRUNCATE, L"%.200s\n%s %.1f%% · %s %.1f%%",
                         name.c_str(), TR(L"P核"), r.cpu_p_pct, TR(L"E核"), r.cpu_e_pct);
    } else if (m_cpu_split_x3d) {
        _snwprintf_s(text, 512, _TRUNCATE, L"%.200s\n%s %.1f%%\nX3D %.1f%% · %s %.1f%%",
                     name.c_str(), TR(L"CPU"), r.value,
                     r.cpu_p_pct, TR(L"标准"), r.cpu_e_pct);
    } else {
        _snwprintf_s(text, 512, _TRUNCATE, L"%.200s\n%s %.1f%%\n%s %.1f%% · %s %.1f%%",
                     name.c_str(), TR(L"CPU"), r.value,
                     TR(L"P核"), r.cpu_p_pct, TR(L"E核"), r.cpu_e_pct);
    }

    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.hwnd = m_hwnd;
    ti.uId = 1;
    ti.lpszText = text;
    SendMessageW(m_tip_hwnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);

    POINT cursor;
    GetCursorPos(&cursor);
    SendMessageW(m_tip_hwnd, TTM_TRACKPOSITION, 0,
                 MAKELPARAM(cursor.x + 16, cursor.y + 18));
    SendMessageW(m_tip_hwnd, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
    m_tip_row = row;
}

void CTopListWindow::HideRowTooltip() {
    if (!m_tip_hwnd || m_tip_row < 0) return;
    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.hwnd = m_hwnd;
    ti.uId = 1;
    SendMessageW(m_tip_hwnd, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
    m_tip_row = -1;
}

void CTopListWindow::ApplyCfg(const WindowCfg& c) {
    m_cfg = c;
    m_kind = (MetricKind)c.kind;
    m_io_view = c.io_view;
    m_topn = c.topn;
    if (m_hwnd) RecalcAndRepaint(true);
}

void CTopListWindow::GetWindowPos(POINT& pt) const {
    pt = { INT_MIN, INT_MIN };
    if (!m_hwnd) return;
    RECT rc;
    if (GetWindowRect(m_hwnd, &rc)) {
        pt.x = rc.left;
        pt.y = rc.top;
    }
}

// ============================================================
// dark mode / colors
// ============================================================

bool CTopListWindow::IsDarkMode() {
    if (m_color_mode == 1) return true;
    if (m_color_mode == 2) return false;
    ULONGLONG now = GetTickCount64();
    if (now - m_dark_mode_tick < 5000) return m_dark_mode_cached;
    m_dark_mode_tick = now;
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD val = 1, size = sizeof(DWORD);
        RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, nullptr, (BYTE*)&val, &size);
        RegCloseKey(hKey);
        m_dark_mode_cached = (val == 0);
    }
    return m_dark_mode_cached;
}

COLORREF CTopListWindow::GetBgColor() {
    return UseTextTheme() ? RGB(32, 32, 32) : RGB(249, 249, 249);
}

COLORREF CTopListWindow::GetTextColor() {
    return UseTextTheme() ? RGB(240, 240, 240) : RGB(30, 30, 30);
}

// 指标 accent 色板单变体（浅/深）。CPU 青蓝 / 内存 紫 / IO 橙 /
// GPU 绿 / 显存 天蓝（一眼辨指标）
COLORREF CTopListWindow::AccentVariant(bool light) {
    switch (m_kind) {
    case MetricKind::Mem:
        return light ? RGB(200, 150, 255) : RGB(160, 100, 220);
    case MetricKind::DiskIo:
        return light ? RGB(230, 150, 40) : RGB(230, 126, 34);
    case MetricKind::Gpu:
        return light ? RGB(60, 190, 100) : RGB(80, 200, 120);
    case MetricKind::Vram:
        return light ? RGB(70, 160, 230) : RGB(100, 180, 240);
    default:
        return light ? RGB(90, 190, 255) : RGB(60, 160, 230);
    }
}

// 指标 accent 色（排行数值/标题用）。三段：
// 1) 深浅变体跟文字主题（UseTextTheme）起底；
// 2) 右值区独立翻转（PNM m_speed_flip 适配）：数值列背景亮度与左列
//    不同（透明/低浓度档透出的桌面内容左右各异），RefreshBackdrop 按
//    右值区中位亮度独立判定要不要用另一变体——标题与数值同调用同
//    翻转，颜色恒一致（PNM 2026-10-18 拍板同款）；
// 3) 对比保障推离（PNM 2026-10-18 顺修）：背景亮度落在所选变体 ±45
//    内（中灰过渡带——低浓度+系统压暗后的典型产物）时彩字发灰「没有
//    高亮」。等比缩放 RGB（色相/饱和度不变，只动亮度）推离背景到差
//    ≥45；背景亮于字 → 压到比背景暗 45（无上限），暗于字 → 提到比
//    背景亮 45（单通道 clamp 255 后如实到顶）。基准优先右值区 sbg
//    （数值实际所在背景），无独立判定数据时退整窗 m_bg_lum
COLORREF CTopListWindow::GetAccentColor() {
    bool light = UseTextTheme();
    if (m_accent_flip) light = !light;
    COLORREF c = AccentVariant(light);

    double base = m_accent_bg_lum >= 0.0 ? m_accent_bg_lum : m_bg_lum;
    if (base >= 0.0) {
        double cl = (299.0 * GetRValue(c) + 587.0 * GetGValue(c)
                     + 114.0 * GetBValue(c)) / 1000.0;
        double diff = base - cl;
        if (fabs(diff) < 45.0) {
            double target = (diff >= 0.0) ? base - 45.0 : base + 45.0;
            double k = target / cl;
            c = RGB((int)std::min(255.0, GetRValue(c) * k + 0.5),
                    (int)std::min(255.0, GetGValue(c) * k + 0.5),
                    (int)std::min(255.0, GetBValue(c) * k + 0.5));
        }
    }
    return c;
}

const wchar_t* CTopListWindow::MetricTitle() const {
    switch (m_kind) {
    case MetricKind::Mem: return TR(L"内存");
    case MetricKind::DiskIo: return TR(L"磁盘 IO");
    case MetricKind::Gpu: return TR(L"GPU");
    case MetricKind::Vram: return TR(L"显存");
    // CPU 视图形态自适应（合并方案 §3）：核型分列时列前缀 P核/E核 或
    // X3D/标准已区分（§0 拍板不统一叫法），标题恒 CPU
    default: return TR(L"CPU");
    }
}

// ============================================================
// DPI
// ============================================================

void CTopListWindow::UpdateDpiScale() {
    RECT rc;
    float s = 1.0f;
    if (m_hwnd && GetWindowRect(m_hwnd, &rc))
        s = PTM_GetDpiScaleForRect(rc);
    else if (m_hwnd)
        s = PTM_GetDpiScaleForMonitor(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST));
    if (s < 0.5f) s = 1.0f;
    if (m_dpi_inited && fabsf(s - m_dpi_scale) < 0.01f) return;
    m_dpi_scale = s;
    m_dpi_inited = true;
    PADDING = (int)(BASE_PADDING * s);
    ROW_HEIGHT = (int)(BASE_ROW_HEIGHT * s);
    ICON_SIZE = (int)(BASE_ICON_SIZE * s);
    CORNER_RADIUS = std::max(1, (int)(BASE_CORNER_RADIUS * s));
    HEADER_H = (int)(BASE_HEADER_H * s);
    SUMMARY_H = (int)(BASE_SUMMARY_H * s);
    STATUS_H = (int)(BASE_STATUS_H * s);
    VALUE_AREA_W = (int)(BASE_VALUE_AREA_W * s);
    IDX_W = (int)(BASE_IDX_W * s);
    RecreateScaledResources();
}

void CTopListWindow::RecreateScaledResources() {
    if (m_font_normal) DeleteObject(m_font_normal);
    if (m_font_small) DeleteObject(m_font_small);
    if (m_pen_separator) DeleteObject(m_pen_separator);
    m_font_normal = CreateFontW((int)(-14 * m_dpi_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");
    m_font_small = CreateFontW((int)(-13 * m_dpi_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei");
    m_pen_separator = CreatePen(PS_SOLID, 1, UseTextTheme() ? RGB(45, 45, 45) : RGB(235, 235, 235));
    m_pen_dark = UseTextTheme();
}

// ============================================================
// message handling
// ============================================================

LRESULT CTopListWindow::HandleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    // 预览实例（LoadDemoSnapshot 置位）：展示窗 + PNM COpacityPreview
    // 同款行为——整窗可拖（挪到一边对照调）、2s 无滑动自动收起、拖动
    // 期间不收起；指标切换/滚轮/右键菜单/命令/刷新广播仍全短路（不在
    // WindowManager 册上理论收不到广播，此为双保险）
    if (m_preview) {
        switch (msg) {
        case WM_NCHITTEST: {
            // 可拖（PNM 预览同款）：DefWindowProc 先过 ULW 透明像素判定，
            // 实心区 HTCLIENT 升级 HTCAPTION——点下即进系统移动循环；
            // 全透明像素不劫持
            LRESULT ht = DefWindowProcW(m_hwnd, msg, wp, lp);
            return (ht == HTCLIENT) ? HTCAPTION : ht;
        }
        case WM_TIMER:
            if (wp == PREVIEW_AUTOHIDE_TIMER) {
                KillTimer(m_hwnd, PREVIEW_AUTOHIDE_TIMER);   // 到期即收（周期重复触发无意义）
                Hide();
            }
            return 0;
        case WM_ENTERSIZEMOVE:
            KillTimer(m_hwnd, PREVIEW_AUTOHIDE_TIMER);   // 拖预览期间不收起
            return 0;
        case WM_EXITSIZEMOVE:
            SetTimer(m_hwnd, PREVIEW_AUTOHIDE_TIMER, 2000, NULL);   // 松手重计 2s
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_NCRBUTTONUP:
        case WM_CONTEXTMENU:
        case WM_MOUSEWHEEL:
        case WM_COMMAND:
        case WM_PTM_REFRESH:
            return 0;
        default: break;
        }
    }
    switch (msg) {
    case WM_PAINT:
        OnPaint();
        return 0;

    case WM_TIMER:
        if (wp == 1) {
            ResolvePendingPaths();
            // 全量泵（2026-11-10 实测「图标逐个蹦太慢」治本）：
            // icon_latency_probe 实测 12 个 exe 提取共 25ms——帧分片
            // 每拍 2 个是 PNM 防几十进程首次风暴的旧设计，TopN=10
            // 场景下一拍清空 pending 即「唰」全亮，稳态零成本
            if (PumpIconExtraction((int)m_icon_pending.size()))
                InvalidateRect(m_hwnd, nullptr, FALSE);
        } else if (wp == 2) {
            // hover 状态机 tick（挂组长窗，M6 §4.3.2；组隐藏不停 timer）
            CProcessTopPlugin::Instance().HoverTick();
        }
        return 0;

    case WM_PTM_REFRESH:
        // pull the latest snapshot on the UI thread (posted by the refresh
        // timer thread — same discipline as PNM's PopupRefreshFromSnapshot)
        CProcessTopPlugin::Instance().TopListRefreshFromSnapshot();
        // 数据拍立即泵（2026-11-10）：路径解析+提取与数据同拍完成，
        // 不等下个 200ms timer 拍——冷启动图标随首帧全亮、新上榜
        // 行 ≤1 数据拍出图；稳态 pending 空、无路径行为 0 开销
        ResolvePendingPaths();
        if (PumpIconExtraction((int)m_icon_pending.size()))
            InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;

    case WM_PTM_LANG_CHANGED:
        // 运行期语言变化：重绘（文本绘制时 TR 实时取词）
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;

    case WM_PTM_RECLAIM:
        // tick 线程发现死窗，转交 UI 线程做 vector 清理（M3-1）
        WindowManager::Instance().ReclaimDead();
        return 0;

    case WM_PTM_YIELD: {
        // PNM 占位通知（问题④不对称秩序）：PNM 已弹出到方位公式正位，
        // 本组让位重排——LayoutGroup 内 AvoidPNMPopups 枚举到 PNM 窗
        // 自然让到旁边。pin/常驻手放位置不响应；组不可见无需重排；
        // 消息幂等（布局同输入同输出，PNM 对每扇窗都 Post 亦无副作用）
        if (!CProcessTopPlugin::Instance().GroupDraggable()) {
            auto& mgr = WindowManager::Instance();
            if (mgr.GroupVisible())
                mgr.LayoutGroup(mgr.AnchorRect());
        }
        return 0;
    }

    case WM_SIZING:
        // §5.1③：本次 sizemove 是 resize（WM_EXITSIZEMOVE 落盘 w/h 的
        // 判定位）；矩形本身全交系统拖拽循环，不干预
        m_saw_sizing = true;
        return DefWindowProcW(m_hwnd, msg, wp, lp);

    case WM_ENTERSIZEMOVE:
        // §2.2 冻结：拖动/resize 系统模态循环期间 Reposition 早退——
        // 防刷新拍的 CalcLayout 把用户正在拖的尺寸打回公式值
        m_sizemove = true;
        m_saw_sizing = false;   // 清残留（纯移动不写 w/h）
        return 0;

    case WM_EXITSIZEMOVE: {
        // 拖动/resize 结束（常驻/pin 态才可拖，M6 §4.1.4）：位置立即写
        // cfg 并落盘——缺陷①（M5/A1）治本路径保留，不等 30s 节流。记忆
        // 位置语义 = 拖过（下次常驻/pin 恢复用）；hover 态不可拖不会到这里。
        // resize（§5.1③，方案③）：w/h 落盘（物理像素）+ 同拍重灌——可视
        // 行数按新高度生效；纯移动不写 w/h（保持「0 = 未自定义」语义）
        RECT rc;
        if (GetWindowRect(m_hwnd, &rc)) {
            m_cfg.x = rc.left;
            m_cfg.y = rc.top;
            if (m_saw_sizing) {
                m_cfg.w = rc.right - rc.left;
                m_cfg.h = rc.bottom - rc.top;
            }
        }
        if (m_saw_sizing) {
            m_saw_sizing = false;
            m_topn = CalcVisibleRows();   // 高度反推行数（D2=A）
            {
                MetricsSnapshot snap;
                bool valid = false;
                CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
                ApplySnapshotForCurrentView(snap);
            }
            RecalcAndRepaint(true);
        }
        m_sizemove = false;
        CProcessTopPlugin::Instance().SaveWindowConfigsNow();
        // 松手强制终判（PNM 2026-10 实测经验）：同步矩形基准——拖动最后
        // 一帧位置没进过静止期路径的 m_last_snap_rect，不同步的话下一拍
        // 走「矩形不等→重置计时」分支把下面的 tick=0 覆盖掉（自伤 bug，
        // 2026-11-07 修复），最坏再等两拍。同步后下一拍矩形相等 + tick=0
        // 直接进判定分支
        RECT rc2;
        if (GetWindowRect(m_hwnd, &rc2)) m_last_snap_rect = rc2;
        m_last_refresh_tick = 0;
        m_steady_probe_fast = true;
        return 0;
    }

    case WM_DPICHANGED: {
        // C2（2026-11-08 审查）：按系统建议矩形重定位（lp 指向新 DPI 下
        // 的建议窗口矩形）——旧实现忽略它，跨 DPI 屏拖动时窗口靠后续
        // Reposition 工作区 clamp 兜底，切屏瞬间半拍偏位；另删掉旧
        //「条件调用+无条件调用」连写（前者恒冗余，UpdateDpiScale 自带
        // m_dpi_inited 与 0.01 容差幂等）。SetWindowPos 触发
        // WM_WINDOWPOSCHANGED，blur 层同帧成对跟随
        RECT* prc = (RECT*)lp;
        if (prc) {
            SetWindowPos(m_hwnd, nullptr, prc->left, prc->top,
                         prc->right - prc->left, prc->bottom - prc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            // §5.2⑨：自定义大小按建议矩形重记（w/h 存物理像素，跨屏
            // 缩放自然闭环）；未自定义不动
            if (m_cfg.w > 0) m_cfg.w = prc->right - prc->left;
            if (m_cfg.h > 0) m_cfg.h = prc->bottom - prc->top;
        }
        UpdateDpiScale();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!m_tracking) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, m_hwnd, 0 };
            TrackMouseEvent(&tme);
            m_tracking = true;
        }
        m_hovering = true;   // HoverTick over_group 信号（M6 §4.3.2）
        // 行级 tooltip（合并方案）：CPU 视图的行 P/E 明细
        if (!m_preview && m_kind == MetricKind::Cpu) {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            UpdateRowTooltip(pt);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        m_tracking = false;
        m_hovering = false;
        HideRowTooltip();
        return 0;

    case WM_WINDOWPOSCHANGED: {
        // M6 问题①治本：系统拖动模态循环期间每帧发本消息——blur 与内容
        // 同帧成对移动。旧序 blur 只在刷新周期 Reposition() 里同步，拖动
        // 期间亚克力面板与内容分家（PNM tooltip_popup.cpp:231-235 同手法
        // 用于锚跟随路径）。§5.3⑩（方案③）：resize 期间（SWP_NOSIZE 未设）
        // blur 尺寸全跟（位置+尺寸），否则只跟位置
        WINDOWPOS* p = (WINDOWPOS*)lp;
        if (p && m_blur_hwnd && !(p->flags & SWP_NOMOVE) && IsWindowVisible(m_hwnd)) {
            if (p->flags & SWP_NOSIZE) {
                SetWindowPos(m_blur_hwnd, nullptr, p->x, p->y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(m_blur_hwnd, nullptr, p->x, p->y, p->cx, p->cy,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        // §5.3⑪ ULW 视觉尺寸同步（方案③最大技术风险，单列）：系统
        // resize 循环改的是窗口 rect（hit test/布局全正常），但 ULW 窗口
        // 的画面尺寸由最后一次 ULW 提交的表面尺寸决定——尺寸变化帧强制
        // invalidate → OnPaint → EnsureLayeredSurface(新 w,h)（按参数重建
        // 表面）→ ULW 提交新尺寸，拖拽过程画面跟随 rect（否则显示旧尺寸
        // 画面黑边/错位）。数据静止期不 Reposition，本路径只在数据变化拍
        // 与拖拽帧触发，静止画面零重绘不受影响
        if (p && !(p->flags & SWP_NOSIZE) && !(p->flags & SWP_HIDEWINDOW)
            && IsWindowVisible(m_hwnd)) {
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        // 不透明档的窗口区域固定在窗口坐标里：窗口尺寸一变就得跟着重建
        //（2026-12-11 实测：创建时按 300x400 建的区域，窗口放大到 450x564
        // 后右下整块被裁掉——150% 缩放下不透明档只显示左上角）
        if (p && !(p->flags & SWP_NOSIZE) && m_rgn_w > 0) {
            RECT rc;
            GetClientRect(m_hwnd, &rc);
            if (rc.right != m_rgn_w || rc.bottom != m_rgn_h)
                ApplyOpaqueRegion(rc.right, rc.bottom);
        }
        // 拖动/跟随移动中的实时反色（PNM AnchorJudgeThrottled 同款语义，
        // 2026-11-07 用户反馈「拖动自动反转颜色」补齐）：移动事件流上
        // 150ms 节流截屏判定——否则静止期路径在拖动中每拍都走「矩形
        // 变了→重置计时」分支，永远进不了判定，颜色纹丝不动。覆盖自身
        // HTCAPTION 拖动与锚跟随 GroupDeltaMove 两种移动；截屏剔自身后
        // 判的是当时位置的纯背景，拖动中天然成立
        if (m_acrylic_active && m_affinity_ok && IsWindowVisible(m_hwnd)) {
            ULONGLONG now = GetTickCount64();
            if (now - m_last_refresh_tick >= 150) {
                m_last_refresh_tick = now;
                bool d0 = m_text_dark, a0 = m_text_adaptive, f0 = m_accent_flip;
                RECT cur;
                if (GetWindowRect(m_hwnd, &cur)) {
                    RefreshBackdrop(cur);
                    m_last_snap_rect = cur;   // 拖动基准同步，静止期衔接
                    if (m_text_dark != d0 || m_text_adaptive != a0
                        || m_accent_flip != f0) {
                        m_cov_dirty = true;   // 翻转改变文字/面板色=双底内容变化
                        InvalidateRect(m_hwnd, nullptr, FALSE);
                    }
                }
            }
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(m_hwnd, &pt);
            // 指标区手型：可点击切换（仅单窗模式，M6 §4.1.2）；显卡切换
            // 控件手型（单窗 / 多窗都可点——切的是本窗的子视图）
            bool hand = !CProcessTopPlugin::Instance().m_settings.multi_window
                        && PtInRect(&m_rc_metric, pt);
            hand = hand || (GpuSwitchVisible() && PtInRect(&m_rc_gpu_switch, pt));
            SetCursor(LoadCursor(nullptr, hand ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);

    case WM_GETMINMAXINFO: {
        // §5.1②（方案③）：系统拖拽循环自动钳制——min = 最小可读尺寸公式
        //（与 CalcLayout 用户尺寸优先分支共用小函数），max = 工作区（防
        // 拉出屏幕）
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        if (mmi) {
            mmi->ptMinTrackSize.x = MinTrackWidth();
            mmi->ptMinTrackSize.y = MinTrackHeight();
            RECT rc, wa, mon;
            GetWindowRect(m_hwnd, &rc);
            PTM_GetWorkAreaForRect(rc, wa, mon);
            mmi->ptMaxTrackSize.x = wa.right - wa.left;
            mmi->ptMaxTrackSize.y = wa.bottom - wa.top;
        }
        return 0;
    }

    case WM_NCHITTEST: {
        // 常驻/pin 态：头部条 = 拖动柄（HTCAPTION 系统托管拖动，ULW 下
        // 同样工作），单窗模式指标区让给点击切换、多窗模式整头部条可拖
        // （本窗固定指标，无切换控件）。hover 态（未 pin）：恒 HTCLIENT
        // ——不可拖，跟锚（M6 §4.1.3）。§5.1①（方案③）：边缘带 resize
        // 命中加在头部条判定之前——角部与头部条重叠时 resize 优先（拖动
        // 走中部头部条足够）；穿透开启时本消息根本收不到（输入漏走），
        // 正交无冲突
        if (!CProcessTopPlugin::Instance().GroupDraggable())
            return HTCLIENT;
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        ScreenToClient(m_hwnd, &pt);
        RECT rc;
        GetClientRect(m_hwnd, &rc);
        int edge = std::max(5, (int)(5 * m_dpi_scale));   // 边带宽
        bool left = pt.x < edge, right = pt.x >= rc.right - edge;
        bool top = pt.y < edge, bottom = pt.y >= rc.bottom - edge;
        if (left || right || top || bottom) {
            if (top && left)    return HTTOPLEFT;
            if (top && right)   return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right)return HTBOTTOMRIGHT;
            if (left)  return HTLEFT;
            if (right) return HTRIGHT;
            if (top)   return HTTOP;
            return HTBOTTOM;
        }
        // 显卡切换控件：头部条上让出 HTCAPTION（点击是弹菜单不是拖窗，
        // 与指标区同款处理）
        if (GpuSwitchVisible() && PtInRect(&m_rc_gpu_switch, pt)) return HTCLIENT;
        bool multi = CProcessTopPlugin::Instance().m_settings.multi_window;
        if (PtInRect(&m_rc_header, pt) && (multi || !PtInRect(&m_rc_metric, pt)))
            return HTCAPTION;
        return HTCLIENT;
    }

    case WM_LBUTTONDOWN: {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        // 显卡切换控件：弹显卡列表（单窗 / 多窗都可点）
        if (GpuSwitchVisible() && PtInRect(&m_rc_gpu_switch, pt)) {
            ClientToScreen(m_hwnd, &pt);
            ShowGpuSwitchMenu(pt);
            return 0;
        }
        // 指标区点击 = 切下一指标（循环，与滚轮同调 SetKind；仅单窗
        // 模式，M6 §4.1.3：多窗每窗固定指标不可切换）
        if (!CProcessTopPlugin::Instance().m_settings.multi_window) {
            if (PtInRect(&m_rc_metric, pt)) CycleKind(1);
        }
        return 0;
    }

    case WM_NCRBUTTONUP:
        if (wp == HTCAPTION) {
            POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
            BuildContextMenu(pt);
            return 0;
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);

    case WM_CONTEXTMENU: {
        // 右键客户区（行区等）同样弹菜单
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        if (lp == (LPARAM)-1) GetCursorPos(&pt);
        BuildContextMenu(pt);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        // 滚轮循环切换指标（方案 §6.2）：零额外采集，只换快照子集；
        // 仅单窗模式（M6 §4.1.3：多窗每窗固定指标，滚轮无动作）
        if (!CProcessTopPlugin::Instance().m_settings.multi_window) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            CycleKind(delta > 0 ? 1 : -1);
        }
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= 100 && id <= 199) {
            // 指标切换菜单（CPU 视图合并后 5 枚：核型分列并入 CPU 视图
            // 形态自适应，2026-11-09 合并方案；id 105 退役）
            static const MetricKind kinds[] = {
                MetricKind::Cpu, MetricKind::Mem, MetricKind::DiskIo,
                MetricKind::Gpu, MetricKind::Vram
            };
            int sel = id - 100;
            if (sel >= 0 && sel < 5) SetKind(kinds[sel]);
        } else if (id >= 200 && id <= 202) {
            m_io_view = id - 200;
            m_cfg.io_view = m_io_view;
            // 同拍重灌（问题②同类缺陷）：行数据/摘要立即按新视图重选，
            // 不等下一拍——值区宽度随视图联动（问题③），走 Recalc 重排
            {
                MetricsSnapshot snap;
                bool valid = false;
                CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
                ApplySnapshotForCurrentView(snap);
            }
            RecalcAndRepaint(true);
            CProcessTopPlugin::Instance().m_settings_dirty = true;
        } else if (id >= 600 && id <= 602) {
            // 行数（每窗独立，方案 §2.4）：600/601/602 → 5/10/15。
            // §5.2⑦（D2=A）：显式选行数 → 清高度记忆，回行数驱动
            m_cfg.topn = 5 * (id - 599);
            m_cfg.h = 0;
            m_topn = m_cfg.topn;
            // 同拍重灌（问题②同类缺陷）：立即按新行数截断/补齐（快照供
            // 15 行），重画不再用旧行集
            {
                MetricsSnapshot snap;
                bool valid = false;
                CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
                ApplySnapshotForCurrentView(snap);
            }
            RecalcAndRepaint(true);
            CProcessTopPlugin::Instance().m_settings_dirty = true;
        } else if (id == 365) {
            // 窗口置顶开关（2026-11-10 方案② §3.1）：翻转 + 全组切换链
            //（§3.4 HideGroup→ShowGroupAt 复用首显链按新键决定层）
            auto& plugin = CProcessTopPlugin::Instance();
            plugin.m_settings.popup_topmost = !plugin.m_settings.popup_topmost;
            plugin.ApplyTopmostChange();
            plugin.m_settings_dirty = true;
        } else if (id == 366) {
            // 鼠标穿透（2026-11-10 方案④ §4.1）：只能「从关到开」——开着
            // 穿透的窗收不到右键（自锁，D4=A 取消入口唯一 = 设置面板）。
            // 逐窗即时生效（读-改-写 ex-style，无需重显），落盘走节流
            auto& plugin = CProcessTopPlugin::Instance();
            plugin.m_settings.popup_click_through = true;
            WindowManager::Instance().ForEach([](CTopListWindow& w, int) {
                w.ApplyClickThrough(true);
            });
            plugin.m_settings_dirty = true;
        } else if (id == 370) {
            // 恢复默认大小（方案③ §5.2⑧，D3=A 仅自定义过才显示）：清
            // w/h 记忆 + 行数回 cfg.topn 记忆值 + 同拍重灌（360 pin 同构）
            m_cfg.w = m_cfg.h = 0;
            m_topn = m_cfg.topn;
            {
                MetricsSnapshot snap;
                bool valid = false;
                CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
                ApplySnapshotForCurrentView(snap);
            }
            RecalcAndRepaint(true);
            CProcessTopPlugin::Instance().SaveWindowConfigsNow();
        } else if (id >= 320 && id <= 324) {
            // 添加窗口（M6 §4.6）：kind 映射 320..324 → Cpu/Mem/DiskIo/
            // Gpu/Vram（CPU 视图合并后 325 核型退役，异构机 CPU 窗形态
            // 走 cpu_view 设置）；当前单窗且窗数将 >1 → 自动进入多窗；
            // 组可见时重排全组让新窗上屏
            static const int kinds[] = { 0, 1, 2, 5, 6 };
            auto& plugin = CProcessTopPlugin::Instance();
            auto& mgr = WindowManager::Instance();
            int sel = id - 320;
            if (sel < 0 || sel >= 5) return 0;   // 越界防御
            WindowCfg c;
            c.kind = kinds[sel];
            c.topn = plugin.m_settings.topn;       // 新窗默认行数/视图
            c.io_view = plugin.m_settings.io_view; // （x/y=INT_MIN：组布局摆位）
            if (mgr.AddWindow(c) >= 0) {
                if (!plugin.m_settings.multi_window && mgr.Count() > 1)
                    plugin.m_settings.multi_window = true;   // 自动转多窗
                plugin.m_settings_dirty = true;
                if (mgr.GroupVisible())
                    mgr.ShowGroupAt(mgr.AnchorRect());
            }
        } else if (id == 350 || id == 300) {
            // 移除此窗口（350，多窗且窗数>1）与关闭悬浮窗（300）：单窗
            // 模式 300 = 销毁整个窗组（单窗组即本窗），多窗 300 = 等同
            // 350 = 销毁本窗——都销毁自己。异步 WM_CLOSE（× 钮同路径）：
            // 窗口自己的消息处理栈里同步 erase 对象是 use-after-free，
            // Destroy() 保留死句柄由 ReclaimDead 收尸（既有安全机制）
            PostMessage(m_hwnd, WM_CLOSE, 0, 0);
            CProcessTopPlugin::Instance().m_settings_dirty = true;
        } else if (id == 360) {
            // 固定/取消固定（M6 §4.6）：与点任务栏 item 同一函数
            CProcessTopPlugin::Instance().PinGroup(nullptr);
        } else if (id == 371) {
            // 插件设置（2026-11-10 方案）：右键直达选项窗（与 TM 菜单路径
            // 同窗同函数）。调用发生在 BuildContextMenu 栈内（m_menu_open
            // 仍置位）→ 模态期间 HoverTick 早退，悬浮窗冻结不闪收
            //（173786a 菜单守卫免费搭车）
            PtShowOptionsDialog(m_hwnd);
        } else if (id == kCmdGpuAll ||
                   (id > kCmdGpuAll && id <= kCmdGpuFirst + kCmdGpuMax)) {
            // 显卡切换（单选，选完即走，不用重开菜单）：700 = 全部 GPU，
            // 701+N = 清单第 N 块
            if (id == kCmdGpuAll) {
                SetGpuKey(kGpuAdapterAll);
            } else {
                int idx = id - kCmdGpuFirst;
                if (idx >= 0 && idx < (int)m_gpu_adapters.size())
                    SetGpuKey(m_gpu_adapters[idx].key);
            }
        }
        // GPU 口径菜单（400 全部 / 410+N 引擎 toggle / 500 截断开关）由
        // BuildContextMenu 直接处理（toggle 后需重开菜单刷新勾选态）
        return 0;
    }

    case WM_CLOSE:
        Destroy();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    default:
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }
}

void CTopListWindow::SetKind(MetricKind k) {
    if (k == m_kind) return;
    m_kind = k;
    m_cfg.kind = (int)k;
    HideRowTooltip();   // 口径变了，行 tooltip 文本立即失效（下次 move 重建）
    // 绑定指标变化 → 重算绑定位集（tick 线程据此按需启停 GPU 采集，
    // 方案 §3.3；cfg 即配置本体，标脏走节流落盘）
    WindowManager::Instance().RecomputeBoundMask();
    CProcessTopPlugin::Instance().m_settings_dirty = true;
    // 同拍重灌（问题②治本）：旧实现直接 RecalcAndRepaint，那一帧
    // m_rows/m_summary_value 还是旧指标的数值、格式化模板却已切新指标
    // ——磁盘 IO 的字节速率被 %.1f%% 画成千万级 %。这里立即用当前快照
    // 按新指标重灌（真冷启动维度 has_value=false 如实显示 hint），
    // 不再出现旧指标数值
    {
        MetricsSnapshot snap;
        bool valid = false;
        CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
        ApplySnapshotForCurrentView(snap);
    }
    // 开窗即拍（方案一）：指标切换后立即补一拍——新维度若是真停维度
    //（GPU 采集停了 3 分钟+），冷启动补拍（EnsureStarted 基准拍 + 二次
    // 采样）在这一拍内完成，「采样预热中」可见时长 0~refresh_ms → ≤50ms
    CProcessTopPlugin::Instance().KickRefreshTick();
    RecalcAndRepaint(true);
}

void CTopListWindow::CycleKind(int step) {
    // 循环切换（滚轮/头部指标区点击共用，M6 §4.1.2/§4.1.3）；
    // 核型分列并入 CPU 视图形态自适应后恒 5 枚（2026-11-09 合并方案）
    static const MetricKind order[] = {
        MetricKind::Cpu, MetricKind::Mem, MetricKind::DiskIo,
        MetricKind::Gpu, MetricKind::Vram
    };
    int n = 5;
    int idx = 0;
    for (int i = 0; i < n; i++) if (order[i] == m_kind) idx = i;
    idx = ((idx + step) % n + n) % n;
    SetKind(order[idx]);
}

// ============================================================
// 多显卡切换（2026-12-11）：头部条右上角的显卡切换控件
// ============================================================

bool CTopListWindow::GpuSwitchVisible() const {
    // GPU / 显存视图、硬件显卡 ≥2 块才显示（单卡机器头部条与改动前一致）
    if (m_kind != MetricKind::Gpu && m_kind != MetricKind::Vram) return false;
    if (m_gpu_grade == GpuGrade::G3) return false;
    return m_gpu_adapters.size() >= 2;
}

void CTopListWindow::SyncGpuAdapters() {
    if (m_kind != MetricKind::Gpu && m_kind != MetricKind::Vram) return;
    auto& plugin = CProcessTopPlugin::Instance();
    // 清单代数变了才重新拷贝（省掉每拍的锁内拷贝）。先读代数再取清单：
    // 中间又变一次只是多拷一遍，不会漏
    uint32_t gen = plugin.GpuAdapterGeneration();
    if (gen != m_gpu_adp_gen) {
        m_gpu_adp_gen = gen;
        m_gpu_adapters = plugin.GpuAdapters(false);
    }
    // 清单还没就位（采集没在跑 / 上次枚举失败）：本窗要看显卡，替它枚举
    // 一次。失败后 5 秒内不重试。G3 档没有这个维度
    ULONGLONG now = GetTickCount64();
    if (m_gpu_adapters.empty() && m_gpu_grade != GpuGrade::G3 &&
        now - m_gpu_enum_retry_tick >= 5000) {
        m_gpu_enum_retry_tick = now;
        m_gpu_adapters = plugin.GpuAdapters(true);
        m_gpu_adp_gen = plugin.GpuAdapterGeneration();
    }
    // 本窗选中下标。配置键未规范化（旧配置无键）或已失效（卡拔了）时
    // 回写新键并标脏——下次落盘就是稳定的值
    std::wstring norm;
    m_gpu_sel = ResolveGpuSelection(m_gpu_adapters, m_cfg.gpu, &norm);
    if (!norm.empty() && norm != m_cfg.gpu) {
        m_cfg.gpu = norm;
        plugin.m_settings_dirty = true;
    }
}

void CTopListWindow::RefreshGpuAdaptersNow() {
    // 弹菜单前同步重枚举（一整轮 0.053 ms）：列表一定是当下系统里的显卡
    auto& plugin = CProcessTopPlugin::Instance();
    m_gpu_adapters = plugin.GpuAdapters(true);
    m_gpu_adp_gen = plugin.GpuAdapterGeneration();
    m_gpu_enum_retry_tick = GetTickCount64();
    std::wstring norm;
    m_gpu_sel = ResolveGpuSelection(m_gpu_adapters, m_cfg.gpu, &norm);
}

const GpuAdapterSnap* CTopListWindow::SelectedGpuSnap(const MetricsSnapshot& snap) const {
    if (m_gpu_sel < 0 || m_gpu_sel >= (int)m_gpu_adapters.size()) return nullptr;
    // 按 LUID 在快照的每卡视图里找，不按下标：清单重枚举后窗口手里的
    // 清单可能比快照新一拍，下标会指到别的卡
    LUID luid = m_gpu_adapters[m_gpu_sel].luid;
    for (auto& s : snap.gpus)
        if (PtLuidEq(s.luid, luid)) return &s;
    return nullptr;   // 该卡不在本拍快照里（刚被拔 / 清单刚变）：退回全部
}

void CTopListWindow::ShowGpuSwitchMenu(POINT screen_pt) {
    RefreshGpuAdaptersNow();
    if (m_gpu_adapters.empty()) return;
    // 菜单守卫同 BuildContextMenu：模态期间 HoverTick 早退（纯 hover 态
    // 鼠标移向菜单不触发离开收窗）、Reposition 冻结
    struct MenuOpenGuard {
        ~MenuOpenGuard() { CProcessTopPlugin::Instance().m_menu_open = false; }
    } menu_open_guard;
    CProcessTopPlugin::Instance().m_menu_open = true;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    int n = (int)m_gpu_adapters.size();
    if (n > kCmdGpuMax) n = kCmdGpuMax;
    for (int i = 0; i < n; i++)
        AppendMenuW(menu, MF_STRING | (i == m_gpu_sel ? MF_CHECKED : 0),
                    kCmdGpuFirst + i, m_gpu_adapters[i].name.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (m_gpu_sel < 0 ? MF_CHECKED : 0),
                kCmdGpuAll, TR(L"全部 GPU"));
    SetForegroundWindow(m_hwnd);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                             screen_pt.x, screen_pt.y, 0, m_hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd) HandleMessage(WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
    // 菜单留下的 hover 状态复位
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void CTopListWindow::SetGpuKey(const std::wstring& key) {
    // 规范化成正式键（all 原样）；清单为空时无卡可选，原样保留
    std::wstring norm;
    ResolveGpuSelection(m_gpu_adapters, key, &norm);
    std::wstring want = norm.empty() ? key : norm;
    if (want == m_cfg.gpu) return;
    m_cfg.gpu = want;
    CProcessTopPlugin::Instance().m_settings_dirty = true;
    // 同拍重灌（问题②治本同款）：行集与摘要立即按新选中的卡切换——
    // 所有卡的数据每拍都在采，切换没有冷启动
    MetricsSnapshot snap;
    bool valid = false;
    CProcessTopPlugin::Instance().CopySnapshot(snap, valid);
    ApplySnapshotForCurrentView(snap);
    RecalcAndRepaint(true);
}

// ============================================================
// context menu (指标 / IO 视图 / GPU 口径 / 关闭)
// ============================================================

void CTopListWindow::BuildContextMenu(POINT pt) {
    // §2.2（2026-11-10 方案）：RAII 置 m_menu_open 覆盖 for(;;) 重开与
    // 全部退出路径——TrackPopupMenu 模态循环期间继续 dispatch 投递消息
    //（WM_PTM_REFRESH 照常执行），Reposition 冻结早退（数据照收、重绘照
    // 走，只冻结窗口几何），plugin::HoverTick 菜单期早退（纯 hover 态鼠标
    // 移向菜单不触发离开收窗——owner 闪关）
    struct MenuOpenGuard {
        ~MenuOpenGuard() { CProcessTopPlugin::Instance().m_menu_open = false; }
    } menu_open_guard;
    CProcessTopPlugin::Instance().m_menu_open = true;

    // GPU 口径 toggle 后要重开菜单刷新勾选态（多选交互）；
    // 其余命令一次即走。
    // 右键不频繁：显卡视图先把清单重枚举一次，切换子菜单里是新列表
    if ((m_kind == MetricKind::Gpu || m_kind == MetricKind::Vram) && !m_preview)
        RefreshGpuAdaptersNow();
    for (;;) {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        // 指标组（M2：CPU/内存/磁盘 IO/GPU/显存；不可用维度灰显并标注
        // 原因）——仅单窗模式（M6 §4.6：多窗每窗固定指标，不显示本组）
        bool multi = CProcessTopPlugin::Instance().m_settings.multi_window;
        if (!multi) {
            bool gpu_hidden = (m_gpu_grade == GpuGrade::G3);
            struct { UINT id; MetricKind kind; const wchar_t* label; bool gray; } kinds[] = {
                { 100, MetricKind::Cpu, L"CPU", false },
                { 101, MetricKind::Mem, L"内存", false },
                { 102, MetricKind::DiskIo, L"磁盘 IO", false },
                { 103, MetricKind::Gpu, L"GPU", gpu_hidden },
                { 104, MetricKind::Vram, L"显存", gpu_hidden },
                // 核型分列已并入 CPU 视图形态自适应（2026-11-09 合并
                // 方案）：105「核型」退役，异构机 CPU 窗由设置切换形态
            };
            for (auto& k : kinds) {
                UINT flags = MF_STRING;
                if (k.kind == m_kind) flags |= MF_CHECKED;
                if (k.gray) flags |= MF_GRAYED;
                AppendMenuW(menu, flags, k.id, TR(k.label));
            }
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (m_kind == MetricKind::DiskIo) {
            // IO 视图子菜单：合计/读/写（方案 §1.2 子视图）
            HMENU sub = CreatePopupMenu();
            const wchar_t* views[] = { L"读+写", L"仅读", L"仅写" };
            for (int i = 0; i < 3; i++) {
                UINT flags = MF_STRING;
                if (m_io_view == i) flags |= MF_CHECKED;
                AppendMenuW(sub, flags, 200 + i, TR(views[i]));
            }
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub, TR(L"IO 视图"));
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        bool toggle_taken = false;
        if (m_kind == MetricKind::Gpu && m_gpu_grade != GpuGrade::G3) {
            // GPU 口径子菜单：全部引擎 + 动态引擎类型多选 + 截断开关
            // （方案 §2.4：设置内自定义，列表动态枚举当前系统实际存在的 engtype）
            GpuScopeConfig scope = CProcessTopPlugin::Instance().GpuScope();
            HMENU sub = CreatePopupMenu();
            UINT flags_all = MF_STRING | (scope.all_engines ? MF_CHECKED : 0);
            AppendMenuW(sub, flags_all, 400, TR(L"全部引擎"));
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            for (size_t i = 0; i < m_gpu_engtypes.size() && i < 16; i++) {
                bool on = false;
                for (auto& e : scope.engines)
                    if (e == m_gpu_engtypes[i]) { on = true; break; }
                UINT flags = MF_STRING | (on ? MF_CHECKED : 0);
                AppendMenuW(sub, flags, 410 + (UINT)i, m_gpu_engtypes[i].c_str());
            }
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            // 口径说明（2026-10-26 用户反馈修正：求和会把并发引擎叠成
            // 100%，改为每进程取最忙引擎；截断开关随之取消）
            AppendMenuW(sub, MF_STRING | MF_GRAYED, 0,
                        TR(L"口径：每个进程取最忙引擎"));
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub, TR(L"GPU 口径"));
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        // 显卡切换子菜单（多显卡，GPU / 显存视图）：与头部条控件等价的
        // 入口——头部名称被截断时在这里看全名，键盘也能到达
        if (GpuSwitchVisible()) {
            HMENU sub = CreatePopupMenu();
            int n = (int)m_gpu_adapters.size();
            if (n > kCmdGpuMax) n = kCmdGpuMax;
            for (int i = 0; i < n; i++)
                AppendMenuW(sub, MF_STRING | (i == m_gpu_sel ? MF_CHECKED : 0),
                            kCmdGpuFirst + i, m_gpu_adapters[i].name.c_str());
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(sub, MF_STRING | (m_gpu_sel < 0 ? MF_CHECKED : 0),
                        kCmdGpuAll, TR(L"全部 GPU"));
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub, TR(L"切换显卡"));
        }
        // 行数（每窗独立，恒显；M6 §4.6）。§5.2⑦（D2=A）：勾选态按
        // CalcVisibleRows——自定义高度下反推值非 5/10/15 时全不勾（如实）
        {
            HMENU sub_rows = CreatePopupMenu();
            const int rows_n[3] = { 5, 10, 15 };
            int vis_rows = CalcVisibleRows();
            for (int i = 0; i < 3; i++) {
                wchar_t lab[16];
                swprintf_s(lab, 16, L"%d \x884c", rows_n[i]);
                UINT flags = MF_STRING;
                if (vis_rows == rows_n[i]) flags |= MF_CHECKED;
                AppendMenuW(sub_rows, flags, 600 + i, TR(lab));
            }
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub_rows, TR(L"行数"));
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        // 添加窗口子菜单（恒显；达 6 窗灰显整组，M6 §4.6）：当前单窗且
        // 添加后窗数 >1 → 自动进入多窗
        {
            auto& mgr = WindowManager::Instance();
            bool full = mgr.Count() >= CTopListWindow::MAX_WINDOWS;
            HMENU sub_add = CreatePopupMenu();
            struct { UINT id; const wchar_t* label; } adds[] = {
                { 320, L"CPU" },
                { 321, L"内存" },
                { 322, L"磁盘 IO" },
                { 323, L"GPU" },
                { 324, L"显存" },
                // 核型分列已并入 CPU 视图（2026-11-09 合并方案）：325 退役
            };
            for (auto& a : adds)
                AppendMenuW(sub_add, MF_STRING | (full ? MF_GRAYED : 0),
                            a.id, TR(a.label));
            AppendMenuW(menu, MF_POPUP | (full ? MF_GRAYED : 0),
                        (UINT_PTR)sub_add, TR(L"添加窗口"));
        }
        // 移除此窗口（多窗且窗数 >1；M6 §4.6 350）
        if (multi && WindowManager::Instance().Count() > 1)
            AppendMenuW(menu, MF_STRING, 350, TR(L"移除此窗口"));
        // 关闭悬浮窗（恒显；M6 §4.6 300）：单窗 = 销毁整个窗组（windows
        // 清空→采集停，item 可重建）；多窗 = 等同 350
        AppendMenuW(menu, MF_STRING, 300, TR(L"关闭悬浮窗"));
        // 固定/取消固定（恒显；M6 §4.6 360）：与点任务栏 item 同一函数
        AppendMenuW(menu, MF_STRING, 360,
                    TR(CProcessTopPlugin::Instance().GroupPinned()
                           ? L"取消固定" : L"固定"));
        // 窗口置顶 / 鼠标穿透（2026-11-10 方案②④：仅常驻/pin 态显示——
        // hover 弹窗恒置顶且穿透对弹窗无意义，§3.2/§4.1）；恢复默认大小
        //（方案③ §5.2⑧，D3=A：仅自定义过 w/h 才显示）
        if (CProcessTopPlugin::Instance().GroupDraggable()) {
            auto& plugin = CProcessTopPlugin::Instance();
            AppendMenuW(menu,
                        MF_STRING | (plugin.m_settings.popup_topmost ? MF_CHECKED : 0),
                        365, TR(L"窗口置顶"));
            AppendMenuW(menu,
                        MF_STRING | (plugin.m_settings.popup_click_through ? MF_CHECKED : 0),
                        366, TR(L"鼠标穿透"));
            if (m_cfg.w > 0 || m_cfg.h > 0)
                AppendMenuW(menu, MF_STRING, 370, TR(L"恢复默认大小"));
        }
        // 插件设置（2026-11-10 方案）：恒显（hover/常驻两形态都能直达；
        // 选项窗自带防重入），与 TM「选项设置→插件→插件设置」同窗
        AppendMenuW(menu, MF_STRING, 371, TR(L"插件设置"));
        // 「关闭」任何窗数可用：最后一窗 × = 退出悬浮窗模式（item 保留），
        // 单窗/多窗同一语义（方案 §3.2 关闭语义表）
        SetForegroundWindow(m_hwnd);
        int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                 pt.x, pt.y, 0, m_hwnd, nullptr);
        DestroyMenu(menu);
        if (cmd) {
            auto& plugin = CProcessTopPlugin::Instance();
            if (cmd == 400 ||
                (cmd >= 410 && cmd < 410 + (int)m_gpu_engtypes.size())) {
                // GPU 口径 toggle：改 settings + 通知采集器，重开菜单
                GpuScopeConfig scope = plugin.GpuScope();
                if (cmd == 400) {
                    scope.all_engines = true;
                    scope.engines.clear();
                } else {
                    const std::wstring& eng = m_gpu_engtypes[cmd - 410];
                    size_t at = scope.engines.size();
                    for (size_t i = 0; i < scope.engines.size(); i++)
                        if (scope.engines[i] == eng) { at = i; break; }
                    if (at < scope.engines.size()) scope.engines.erase(scope.engines.begin() + at);
                    else scope.engines.push_back(eng);
                    if (scope.engines.empty()) scope.all_engines = true;
                    else scope.all_engines = false;
                }
                plugin.ApplyGpuScope(scope);
                toggle_taken = true;
            } else {
                // WM_COMMAND 语义复用（TrackPopupMenu TPM_RETURNCMD 不投递）
                HandleMessage(WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
            }
        }
        // 菜单留下的 hover 状态复位（区域可能已变）
        InvalidateRect(m_hwnd, nullptr, FALSE);
        if (!toggle_taken) return;
        // 重开：光标位置不变，勾选态已刷新
    }
}

// ============================================================
// backdrop (PNM-inherited)
// ============================================================

void CTopListWindow::SetAppearance(int color_mode, int effect, int opacity) {
    m_color_mode = color_mode;
    ApplyBackdrop(effect, opacity);
    // §4.2 协调兜底（2026-11-10 方案四）：效果档热切换（尤其 opaque↔
    // layered）会动 WS_EX_LAYERED 位，穿透按当前设置重校（幂等）——
    // opaque↔layered 切换若不重校，穿透位会因 LAYERED 位增删而静默
    // 失效/复活
    ApplyClickThrough(CProcessTopPlugin::Instance().m_settings.popup_click_through
                      && CProcessTopPlugin::Instance().GroupDraggable());
}

void CTopListWindow::ApplyBackdrop(int effect, int opacity) {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;   // 死句柄（Destroy 后待收尸）
    if (opacity < 10) opacity = 10;
    if (opacity > 100) opacity = 100;
    if (effect < 0 || effect > 3) effect = 0;
    // SWCA acrylic/blur renders only from Win10 1703: degrade to transparent
    if ((effect == 0 || effect == 2) && !PTM_IsAccentBlurSupported())
        effect = 1;

    bool want_layered = (effect != 3);
    int target = want_layered ? 1 : 0;
    bool dark = IsDarkMode();
    int prev_mode = m_backdrop_mode, prev_effect = m_backdrop_effect;
    bool prev_acrylic_dark = m_acrylic_dark;
    if (target == m_backdrop_mode &&
        (target != 1 || (effect == m_backdrop_effect &&
                         dark == m_acrylic_dark &&
                         opacity == m_backdrop_opacity)))
        return;   // idempotent

    if (m_backdrop_mode == 1 && target != 1) {
        m_acrylic_active = false;
        LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_LAYERED)
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    }

    if (target == 1) {
        SetWindowRgn(m_hwnd, nullptr, FALSE);
        m_rgn_w = m_rgn_h = 0;
        LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        m_noise_acrylic = (effect == 0);
        if (effect == 0 || effect == 2) {
            EnsureBlurLayer();
            // 可见窗效果热切换（选项对话框即时预览/预览实例会话内翻档）：
            // blur 层新建默认不可见，上屏本由 ShowAt 成对负责——但窗口
            // 已可见时不走 ShowAt，必须在此立即同 rect 显示，否则磨砂档
            // 无模糊层（存量缺陷，2026-11-07 顺修）。insert-after 本窗
            // 保 Z 序（HWND_TOPMOST 会把 blur 提到内容层之上反序——PNM
            // 预览窗实测同坑）
            if (m_blur_hwnd && IsWindowVisible(m_hwnd)) {
                RECT rc;
                GetWindowRect(m_hwnd, &rc);
                SetWindowPos(m_blur_hwnd, m_hwnd, rc.left, rc.top, 0, 0,
                             SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        } else {
            DestroyBlurLayer();
        }
        m_acrylic_active = true;
        m_acrylic_dark = dark;
    } else {
        RECT rc;
        GetClientRect(m_hwnd, &rc);
        ApplyOpaqueRegion(rc.right, rc.bottom);
        DestroyBlurLayer();
    }

    m_backdrop_mode = target;
    m_backdrop_effect = effect;
    m_backdrop_opacity = opacity;
    // 预览缓存置脏：仅双底内容相关输入（mode/主题/效果档）变化才置
    // ——opacity-only 变化（拖滑条 60Hz）只影响合成 pass，双底缓存有效
    bool content_change = (target != prev_mode || dark != prev_acrylic_dark ||
                           effect != prev_effect);
    if (content_change) m_cov_dirty = true;
    m_last_snap_rect = {};
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void CTopListWindow::ApplyOpaqueRegion(int w, int h) {
    if (!m_hwnd || w <= 0 || h <= 0) return;
    HRGN rgn = CreateRoundRectRgn(0, 0, w, h, CORNER_RADIUS * 2, CORNER_RADIUS * 2);
    if (!rgn) return;
    if (SetWindowRgn(m_hwnd, rgn, FALSE)) {
        // 成功后区域归系统所有；失败要自己收，否则每次调用泄漏一个
        m_rgn_w = w;
        m_rgn_h = h;
        return;
    }
    DeleteObject(rgn);
}

void CTopListWindow::ApplyClickThrough(bool on) {
    // §4.2（2026-11-10 方案四）：内容窗对鼠标完全「不存在」（点击/拖选/
    // 滚轮全落下层，纯显示 HUD）。技术前提：WS_EX_TRANSPARENT 只对带
    // WS_EX_LAYERED 的窗口的鼠标输入生效——layered 档（acrylic/transparent/
    // blur，effect≠3）本就 LAYERED 只动 TRANSPARENT 位；opaque 档（普通
    // 窗口）开穿透 = 同时借 layered 路径（加 LAYERED + SLWA(255) 完全
    // 不透明，GDI 绘制照常显示；layered 窗未设 alpha 前不显示，SLWA 必
    // 须跟上）；关 = 视效果档归还（opaque 档去两个位恢复普通窗口）。
    // 读-改-写保其它位。即时生效无需重显；幂等（SetAppearance 效果档
    // 切换后 / ShowAt 首显均重调兜底——ApplyBackdrop 的 LAYERED 位写入
    // 点已核查为读-改-写，穿透位不会被擦，重调仅防御初建窗口）
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
    LONG_PTR want = ex;
    if (on) {
        want |= WS_EX_TRANSPARENT;
        if (!(want & WS_EX_LAYERED)) want |= WS_EX_LAYERED;   // 借路径
    } else {
        want &= ~WS_EX_TRANSPARENT;
        if (m_backdrop_effect == 3) want &= ~WS_EX_LAYERED;   // opaque 档归还
    }
    if (want != ex)
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, want);
    // 本次新借的 LAYERED 位必须补 SLWA(255)（已 layered 的窗口走 ULW/
    // 既有 SLWA，不动）。opaque 档借路径后绘制照走 WM_PAINT 双缓冲
    if (on && !(ex & WS_EX_LAYERED))
        SetLayeredWindowAttributes(m_hwnd, 0, 255, LWA_ALPHA);

    // blur 层同步让路（2026-11-10 实测反馈修复）：亚克力/模糊档的
    // blur 窗（PTMBlurTL_）本就 WS_EX_TRANSPARENT 但**无 WS_EX_LAYERED
    // ——hit-test 不跳过它**。平时点击先命中内容窗轮不到 blur；穿透一
    // 开内容窗被跳过，blur 成了挡在最上面的「看不见的玻璃」吃掉全部
    // 点击（点不下下层窗口，实测「根本点不下去」；探针复现：T 无
    // L 拦截 → +LAYERED+SLWA(255) 放行）。开 = blur 同款借 layered 路径
    //（SLWA(255) 完全不透明，SWCA 磨砂照常）；关 = 去 LAYERED 位还原现
    // 状形态（blur 无别处设 LAYERED，无条件去安全）
    if (m_blur_hwnd && IsWindow(m_blur_hwnd)) {
        LONG_PTR bex = GetWindowLongPtrW(m_blur_hwnd, GWL_EXSTYLE);
        LONG_PTR bwant = bex;
        if (on) {
            if (!(bwant & WS_EX_LAYERED)) bwant |= WS_EX_LAYERED;
        } else {
            bwant &= ~WS_EX_LAYERED;
        }
        if (bwant != bex)
            SetWindowLongPtrW(m_blur_hwnd, GWL_EXSTYLE, bwant);
        if (on && !(bex & WS_EX_LAYERED))
            SetLayeredWindowAttributes(m_blur_hwnd, 0, 255, LWA_ALPHA);
    }
    // 穿透开启时收起行 tooltip（懒创建窗 TOPMOST|TRANSPARENT 无 LAYERED，
    // 残留会以同款机制挡点击；开启后无 mousemove 不会再弹）
    if (on) HideRowTooltip();
}

void CTopListWindow::EnsureBlurLayer() {
    if (m_blur_hwnd) return;
    wchar_t className[64];
    swprintf_s(className, 64, L"PTMBlurTL_%p", m_hinst);
    WNDCLASSEXW wcExist = {};
    wcExist.cbSize = sizeof(wcExist);
    if (!GetClassInfoExW(m_hinst, className, &wcExist)) {
        WNDCLASSEXW wcB = {};
        wcB.cbSize = sizeof(wcB);
        wcB.lpfnWndProc = DefWindowProcW;
        wcB.hInstance = m_hinst;
        wcB.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wcB.lpszClassName = className;
        RegisterClassExW(&wcB);
    }
    m_blur_hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,   // click-through
        className, L"", WS_POPUP,
        0, 0, 300, 400, nullptr, nullptr, m_hinst, nullptr);
    if (!m_blur_hwnd) return;

    int corner_pref = 2;   // DWMWCP_ROUND — blur corner must match the ULW shape
    DwmSetWindowAttribute(m_blur_hwnd, 33, &corner_pref, sizeof(corner_pref));
    MARGINS glass = { -1, -1, -1, -1 };
    DwmExtendFrameIntoClientArea(m_blur_hwnd, &glass);

    // No DWMSBT: on plain-black GDI windows it renders tint color only
    // (measured on 26300, PNM). SWCA ACRYLICBLURBEHIND + near-invisible tint
    // is the real blur-behind channel.
    PTM_ACCENT_POLICY policy = {};
    policy.nAccentState = PTM_ACCENT_ENABLE_ACRYLICBLURBEHIND;
    policy.nColor = 0x01000000;   // alpha=1: system blur only, no tint
    PTM_WINDOWCOMPOSITIONATTRIBDATA data = {};
    data.nAttribute = 19;
    data.pData = &policy;
    data.dataSize = sizeof(policy);
    if (PtGetSWCA()) PtGetSWCA()(m_blur_hwnd, &data);
}

void CTopListWindow::DestroyBlurLayer() {
    if (!m_blur_hwnd) return;
    if (!g_shutting_down) PtSafeDestroyWindow(m_blur_hwnd);
    m_blur_hwnd = nullptr;
}

// ============================================================
// ULW surfaces — PNM-inherited verbatim (coverage double-pass compose)
// ============================================================

bool CTopListWindow::EnsureLayeredSurface(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (m_ulw_dc && m_ulw_bmp && m_cov_a_dc && m_cov_c_dc && m_snap_dc &&
        w == m_ulw_w_cache && h == m_ulw_h_cache)
        return true;
    m_cov_dirty = true;   // 表面重建（尺寸/DPI 变化）：双底缓存随之作废

    struct { HDC* dc; HBITMAP* bmp; void** bits; int bw, bh; } surfs[4] = {
        { &m_cov_a_dc, &m_cov_a_bmp, &m_cov_a_bits, w, h },
        { &m_cov_c_dc, &m_cov_c_bmp, &m_cov_c_bits, w, h },
        { &m_ulw_dc, &m_ulw_bmp, &m_ulw_bits, w, h },
        { &m_snap_dc, &m_snap_bmp, &m_snap_bits, w, h },
    };
    for (auto& s : surfs) {
        if (*s.dc) { DeleteDC(*s.dc); *s.dc = nullptr; }
        if (*s.bmp) { DeleteObject(*s.bmp); *s.bmp = nullptr; }
        *s.bits = nullptr;
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = s.bw;
        bi.bmiHeader.biHeight = -s.bh;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        *s.bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, s.bits, nullptr, 0);
        if (*s.bmp) {
            *s.dc = CreateCompatibleDC(nullptr);
            if (*s.dc) SelectObject(*s.dc, *s.bmp);
        }
        if (!*s.bmp || !*s.dc) {
            // all-or-nothing: partial surfaces with stale bookkeeping would
            // let a later same-size call skip rebuild and read out of bounds
            for (auto& t : surfs) {
                if (*t.dc) { DeleteDC(*t.dc); *t.dc = nullptr; }
                if (*t.bmp) { DeleteObject(*t.bmp); *t.bmp = nullptr; }
                *t.bits = nullptr;
            }
            m_ulw_w_cache = m_ulw_h_cache = 0;
            return false;
        }
    }
    m_ulw_w_cache = w;
    m_ulw_h_cache = h;
    return true;
}

void CTopListWindow::ComposeLayeredSurface(int w, int h) {
    if (!m_cov_a_bits || !m_cov_c_bits || !m_ulw_bits) return;
    unsigned char* pa = (unsigned char*)m_cov_a_bits;
    unsigned char* pc = (unsigned char*)m_cov_c_bits;
    unsigned char* pw = (unsigned char*)m_ulw_bits;

    COLORREF panel = GetBgColor();
    int pb = GetBValue(panel), pg = GetGValue(panel), pr = GetRValue(panel);
    int op = m_backdrop_opacity < 0 ? 100 : m_backdrop_opacity;
    int bg_a = op * 255 / 100;
    int r = std::max(2, CORNER_RADIUS);

    std::vector<int> frow((size_t)w * 3);          // content color [B,G,R]
    std::vector<int> crow((size_t)w);              // cov255
    std::vector<float> grow((size_t)w);            // corner geometry coverage
    std::vector<unsigned char> drow((size_t)w);    // dead-point mask bit0=B 1=G 2=R

    for (int y = 0; y < h; y++) {
        float cy = y + 0.5f;
        for (int x = 0; x < w; x++) {
            float cov = 1.0f;
            float cx = x + 0.5f, ccx = -1.0f, ccy = -1.0f;
            if (x < r && y < r) { ccx = (float)r; ccy = (float)r; }
            else if (x >= w - r && y < r) { ccx = (float)(w - r); ccy = (float)r; }
            else if (x < r && y >= h - r) { ccx = (float)r; ccy = (float)(h - r); }
            else if (x >= w - r && y >= h - r) { ccx = (float)(w - r); ccy = (float)(h - r); }
            if (ccx >= 0.0f) {
                float dx = cx - ccx, dy = cy - ccy;
                float dist = sqrtf(dx * dx + dy * dy);
                cov = (float)r - dist + 0.5f;
                if (cov < 0.0f) cov = 0.0f;
                if (cov > 1.0f) cov = 1.0f;
            }

            size_t i = ((size_t)y * w + x) * 4;
            int da = (pa[i] - pc[i]) + (pa[i + 1] - pc[i + 1]) + (pa[i + 2] - pc[i + 2]);
            int cov255 = 255 - (da + 1) / 3;
            grow[x] = cov;
            crow[x] = cov255;
            drow[x] = 0;
            if (cov255 >= 255) {
                frow[x * 3 + 0] = pc[i];
                frow[x * 3 + 1] = pc[i + 1];
                frow[x * 3 + 2] = pc[i + 2];
            } else if (cov255 > 0) {
                int ab = 255 - pa[i]     + pc[i];
                int ag = 255 - pa[i + 1] + pc[i + 1];
                int ar = 255 - pa[i + 2] + pc[i + 2];
                int fs = (pc[i] + pc[i + 1] + pc[i + 2]) * 255 / (3 * cov255);
                frow[x * 3 + 0] = ab > 1 ? pc[i]     * 255 / ab : fs;
                frow[x * 3 + 1] = ag > 1 ? pc[i + 1] * 255 / ag : fs;
                frow[x * 3 + 2] = ar > 1 ? pc[i + 2] * 255 / ar : fs;
                drow[x] = (unsigned char)((ab <= 1 ? 1 : 0) | (ag <= 1 ? 2 : 0)
                                        | (ar <= 1 ? 4 : 0));
            } else {
                frow[x * 3 + 0] = frow[x * 3 + 1] = frow[x * 3 + 2] = 0;
            }
        }
        // dead-point backfill: two sweeps chain 2px-wide dead bands closed
        for (int rep = 0; rep < 2; rep++) {
            for (int x = 0; x < w; x++) {
                if (!drow[x] || crow[x] <= 0) continue;
                for (int c = 0; c < 3; c++) {
                    int bit = 1 << c;
                    if (!(drow[x] & bit)) continue;
                    bool got = false;
                    int v = 0;
                    if (x > 0 && crow[x - 1] > 0 && !(drow[x - 1] & bit)) {
                        v = frow[(x - 1) * 3 + c]; got = true;
                    }
                    if (x + 1 < w && crow[x + 1] > 0 && !(drow[x + 1] & bit)) {
                        int rv = frow[(x + 1) * 3 + c];
                        v = got ? std::max(v, rv) : rv; got = true;
                    }
                    if (got) {
                        frow[x * 3 + c] = v;
                        drow[x] = (unsigned char)(drow[x] & ~bit);
                    }
                }
            }
        }
        for (int x = 0; x < w; x++) {
            size_t i = ((size_t)y * w + x) * 4;
            float cov = grow[x];
            int cov255 = crow[x];

            int nz = 0;
            if (m_noise_acrylic) {
                nz = ((x * 73856093) ^ (y * 19349663)) & 7;
                nz = nz - 3;
            }

            int a = cov255 + (bg_a * (255 - cov255) + 127) / 255;
            a = (int)(a * cov + 0.5f);
            if (a <= 0) {
                pw[i] = pw[i + 1] = pw[i + 2] = pw[i + 3] = 0;
                continue;
            }
            if (cov255 >= 255) {
                pw[i]     = (unsigned char)std::min(255, (int)(frow[x * 3 + 0] * cov + 0.5f));
                pw[i + 1] = (unsigned char)std::min(255, (int)(frow[x * 3 + 1] * cov + 0.5f));
                pw[i + 2] = (unsigned char)std::min(255, (int)(frow[x * 3 + 2] * cov + 0.5f));
            } else if (cov255 <= 0) {
                int bb = std::max(0, std::min(255, pb + nz)) * bg_a / 255;
                int bgg = std::max(0, std::min(255, pg + nz)) * bg_a / 255;
                int brr = std::max(0, std::min(255, pr + nz)) * bg_a / 255;
                pw[i]     = (unsigned char)std::min(255, (int)(bb * cov + 0.5f));
                pw[i + 1] = (unsigned char)std::min(255, (int)(bgg * cov + 0.5f));
                pw[i + 2] = (unsigned char)std::min(255, (int)(brr * cov + 0.5f));
            } else {
                int inv = 255 - cov255;
                int fr = frow[x * 3 + 2], fg = frow[x * 3 + 1], fb = frow[x * 3 + 0];
                int pnr = std::max(0, pr + nz), png = std::max(0, pg + nz), pnb = std::max(0, pb + nz);
                int er = fr * cov255 / 255 + pnr * bg_a / 255 * inv / 255;
                int eg = fg * cov255 / 255 + png * bg_a / 255 * inv / 255;
                int eb = fb * cov255 / 255 + pnb * bg_a / 255 * inv / 255;
                pw[i]     = (unsigned char)std::max(0, std::min(255, (int)(eb * cov + 0.5f)));
                pw[i + 1] = (unsigned char)std::max(0, std::min(255, (int)(eg * cov + 0.5f)));
                pw[i + 2] = (unsigned char)std::max(0, std::min(255, (int)(er * cov + 0.5f)));
            }
            pw[i + 3] = (unsigned char)a;
        }
    }

    SIZE size = { w, h };
    POINT src = { 0, 0 };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(m_hwnd, screen, nullptr, &size, m_ulw_dc, &src, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

void CTopListWindow::ClearLayeredSurfaceForCapture() {
    if (!m_hwnd || !m_ulw_dc || !m_ulw_bits || m_ulw_w_cache <= 0 || m_ulw_h_cache <= 0)
        return;
    memset(m_ulw_bits, 0, (size_t)m_ulw_w_cache * m_ulw_h_cache * 4);
    SIZE size = { m_ulw_w_cache, m_ulw_h_cache };
    POINT src = { 0, 0 };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(m_hwnd, screen, nullptr, &size, m_ulw_dc, &src, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

bool CTopListWindow::CaptureSnapNoFlash(const RECT& popup_rect, int w, int h) {
    if (!m_hwnd || !m_snap_dc || !m_snap_bits) return false;
    if (!SetWindowDisplayAffinity(m_hwnd, WDA_EXCLUDEFROMCAPTURE)) {
        m_affinity_ok = false;
        return false;
    }
    // blur 层只在可见时排除（2026-11-10 磨砂旧采样治本，用户报障「呼起
    // 时背景模糊还是上一次的」）：隐藏窗本就不进 BitBlt 抓屏，对它做
    // affinity 开关纯属多余——且实测（tools/blur_resample_probe_20261110）
    // 该开关会把非 LAYERED SWCA 磨砂窗的 DWM 背景采样冻在旧值：呼起链
    // ShowAt 首显判定恰在 blur 隐藏态跑本函数，冻结后重显磨砂=上次背景，
    // 直到可见期周期判定再开关（「过一会才变」）或窗口移动（「拖动后才
    // 变」）才踢活；重调 SWCA/Invalidate 均救不活。跳过后重显走 DWM 原生
    // 逐帧采样（探针基线：无干扰重显即新）。可见期照旧排除——截屏纯度
    // 是 2026-10-19 PNM「先亮后暗」修复的要求，不动
    bool blur_vis = m_blur_hwnd && IsWindowVisible(m_blur_hwnd);
    if (blur_vis && !SetWindowDisplayAffinity(m_blur_hwnd, WDA_EXCLUDEFROMCAPTURE)) {
        SetWindowDisplayAffinity(m_hwnd, 0);
        m_affinity_ok = false;
        return false;
    }
    HDC scr = GetDC(nullptr);
    BitBlt(m_snap_dc, 0, 0, w, h, scr, popup_rect.left, popup_rect.top,
           SRCCOPY | CAPTUREBLT);
    ReleaseDC(nullptr, scr);
    if (blur_vis) SetWindowDisplayAffinity(m_blur_hwnd, 0);
    SetWindowDisplayAffinity(m_hwnd, 0);
    return true;
}

// 文字反色判定（PNM-inherited + 2026-11 数值列独立翻转补齐）：
// 左带（名字/文字主体）中位亮度 → 整窗文字深浅翻转（迟滞带）；
// 右带（数值区）中位亮度 → accent 变体独立翻转 + 推离基准 sbg
void CTopListWindow::RefreshBackdrop(const RECT& popup_rect) {
    bool prev_adaptive = m_text_adaptive;
    m_text_adaptive = false;
    m_text_dark = m_dark_mode;
    m_bg_lum = -1.0;
    m_accent_flip = false;
    m_accent_bg_lum = -1.0;
    if (!m_acrylic_active) return;

    int w = popup_rect.right - popup_rect.left;
    int h = popup_rect.bottom - popup_rect.top;
    if (w <= 0 || h <= 0) return;

    int op = m_backdrop_opacity < 0 ? 100 : m_backdrop_opacity;
    if (op >= 80) return;   // high opacity: panel color dominates, theme text is fine

    if (!EnsureLayeredSurface(w, h)) return;

    if (!CaptureSnapNoFlash(popup_rect, w, h)) {
        if (m_visible) ClearLayeredSurfaceForCapture();
        HDC scr = GetDC(nullptr);
        BitBlt(m_snap_dc, 0, 0, w, h, scr, popup_rect.left, popup_rect.top,
               SRCCOPY | CAPTUREBLT);
        ReleaseDC(nullptr, scr);
    }

    // 左右分带采样（PNM 1381-1396 同款）：右带 = 数值区（值区宽 + 右
    // PADDING 缓冲），名字/文字主体在左带。布局异常时保底半宽
    int judge_w = w - ValueAreaWidth() - PADDING;
    if (judge_w < w / 2) judge_w = w / 2;
    if (judge_w > w) judge_w = w;
    std::vector<unsigned short> lums, lums_r;
    lums.reserve((size_t)((h / 4 + 1) * (judge_w / 4 + 1)));
    lums_r.reserve((size_t)((h / 4 + 1) * ((w - judge_w) / 4 + 1)));
    unsigned char* p8 = (unsigned char*)m_snap_bits;
    for (int y = 0; y < h; y += 4)
        for (int x = 0; x < w; x += 4) {
            size_t i = ((size_t)y * w + x) * 4;
            unsigned short lum = (unsigned short)(
                (299 * p8[i + 2] + 587 * p8[i + 1] + 114 * p8[i]) / 1000);
            if (x < judge_w) lums.push_back(lum);
            else lums_r.push_back(lum);
        }
    if (lums.empty()) return;
    size_t mid = lums.size() / 2;
    std::nth_element(lums.begin(), lums.begin() + mid, lums.end());
    double screen_lum = (double)lums[mid];

    COLORREF panel = GetBgColor();
    double panel_lum = (299.0 * GetRValue(panel) + 587.0 * GetGValue(panel)
                        + 114.0 * GetBValue(panel)) / 1000.0;
    double bg_lum = (op / 100.0) * panel_lum + (1.0 - op / 100.0) * screen_lum;
    double text_lum = m_dark_mode ? 240.0 : 30.0;
    // 迟滞带（PNM）：70 翻转 / 85 翻回，吃掉阈值附近的抖动
    bool flip = (fabs(bg_lum - text_lum) < (prev_adaptive ? 85.0 : 70.0));
    if (flip) {
        m_text_dark = !m_dark_mode;
        m_text_adaptive = true;
    }
    m_bg_lum = bg_lum;

    // 数值列独立翻转（PNM m_speed_flip 适配）：右带中位 sbg 与本窗指标
    // accent 两变体亮度中点比较——背景暗用亮变体、亮用暗变体；IO 双列
    // 读/写同橙共用一个翻转。sbg 同时是 GetAccentColor 推离保障的基准
    if (!lums_r.empty()) {
        size_t mid_r = lums_r.size() / 2;
        std::nth_element(lums_r.begin(), lums_r.begin() + mid_r, lums_r.end());
        double sbg = (op / 100.0) * panel_lum
                   + (1.0 - op / 100.0) * (double)lums_r[mid_r];
        double vl = (299.0 * GetRValue(AccentVariant(true))
                     + 587.0 * GetGValue(AccentVariant(true))
                     + 114.0 * GetBValue(AccentVariant(true))) / 1000.0;
        double vd = (299.0 * GetRValue(AccentVariant(false))
                     + 587.0 * GetGValue(AccentVariant(false))
                     + 114.0 * GetBValue(AccentVariant(false))) / 1000.0;
        bool want_light = sbg < (vl + vd) / 2.0;
        m_accent_flip = (want_light != UseTextTheme());
        m_accent_bg_lum = sbg;
    }
}

// ============================================================
// icons (PNM-inherited frame-split extraction)
// ============================================================

namespace {
bool PtIsNetworkPath(const std::wstring& path) {
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') return true;
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') {
        wchar_t root[4] = { path[0], L':', L'\\', 0 };
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return false;
}
std::wstring PtImageNameFromPath(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}
// 图标缓存键归一（B1）：Windows 路径大小写不敏感，同一 exe 经不同进程
// 查询可能拿到不同大小写形态（C:\Windows vs c:\windows）——小写化后
// 才真正一份 HICON
std::wstring PtIconKey(const std::wstring& path) {
    std::wstring o = path;
    for (auto& c : o) c = (wchar_t)towlower(c);
    return o;
}
} // namespace

// exe 路径懒解析：快照行只带 pid+name，路径在 UI 线程按需查（活进程
// OpenProcess 快），miss 负缓存不重试
void CTopListWindow::ResolvePendingPaths() {
    // P-1 治本（2026-11-10 审查）：路径缓存/负缓存只增不减（常年挂机下
    // pid 生灭数万/月）——每拍先建行集 pid 集，行集外条目累计连续缺席
    // 拍数，超 kPathGoneBeats 即淘汰（死进程条目）；行集内条目计数清零
    std::unordered_set<DWORD> live;
    for (auto& r : m_rows)
        if (r.pid) live.insert(r.pid);
    for (auto it = m_path_missed.begin(); it != m_path_missed.end();) {
        if (live.count(it->first)) { it->second = 0; ++it; }
        else if (++it->second > kPathGoneBeats) it = m_path_missed.erase(it);
        else ++it;
    }
    for (auto it = m_path_cache.begin(); it != m_path_cache.end();) {
        if (live.count(it->first)) { it->second.second = 0; ++it; }
        else if (++it->second.second > kPathGoneBeats) it = m_path_cache.erase(it);
        else ++it;
    }
    for (auto& r : m_rows) {
        // e05f4af 回归修复（2026-11-10 实测全 logo 空）：此处曾丢 `!`
        // 条件反转成「路径为空就跳过」，懒解析主体永不执行，图标链路
        // （LookupIcon→PumpIconExtraction）全部落空
        if (!r.pid || !r.exe_path.empty()) continue;   // resolved already
        auto it = m_path_cache.find(r.pid);
        if (it != m_path_cache.end()) {
            r.exe_path = it->second.first;
            continue;
        }
        // only known-image-name rows resolve; failed lookups go to the
        // negative cache so dead/swept pids don't retry every 200ms.
        // C3：负缓存键改 pid——旧键是映像名，一个受保护/正在退出的同名
        // 进程解析失败会让 svchost.exe/chrome.exe 这类高重名映像的全部
        // pid 永不重试（同名连坐）；pid 键下瞬时失败只影响该 pid 本身
        if (m_path_missed.count(r.pid)) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, r.pid);
        if (!h) {
            m_path_missed[r.pid] = 0;
            continue;
        }
        wchar_t buf[1024] = L"";
        DWORD n = 1024;
        if (QueryFullProcessImageNameW(h, 0, buf, &n) && n) {
            r.exe_path = buf;
            m_path_cache[r.pid] = { r.exe_path, 0 };
        } else {
            m_path_missed[r.pid] = 0;
        }
        CloseHandle(h);
    }
}

HICON CTopListWindow::LookupIcon(const std::wstring& name, DWORD pid) {
    (void)name;
    if (!pid) return nullptr;
    // B1 治本：图标缓存键 = exe 路径（小写归一）——同名 exe 换新 pid
    //（Chrome/Electron 类子进程持续生灭）直接命中既有 HICON，GDI 句柄
    // 不再按 pid 无界增长。路径未解析时挂 pending 等 ResolvePendingPaths
    auto pit = m_path_cache.find(pid);
    if (pit == m_path_cache.end() || pit->second.first.empty()) {
        for (DWORD q : m_icon_pending)
            if (q == pid) return nullptr;
        m_icon_pending.push_back(pid);
        return nullptr;
    }
    auto it = m_icon_cache.find(PtIconKey(pit->second.first));
    if (it != m_icon_cache.end()) return it->second;   // 含 nullptr 负缓存
    for (DWORD q : m_icon_pending)
        if (q == pid) return nullptr;
    m_icon_pending.push_back(pid);
    return nullptr;
}

HICON CTopListWindow::ExtractIconFor(const std::wstring& path, DWORD pid) {
    (void)pid;
    if (path.empty()) return nullptr;

    bool net = PtIsNetworkPath(path);
    int want = std::max(16, ICON_SIZE);
    HICON hIcon = nullptr;

    // 首选：Shell 图像工厂按目标尺寸渲染（PNM 实测：大图下缩保 alpha 抗锯齿）
    if (!net) {
        IShellItemImageFactory* factory = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr,
                                                  IID_PPV_ARGS(&factory)))) {
            SIZE sz = { want, want };
            HBITMAP hbm = nullptr;
            if (SUCCEEDED(factory->GetImage(sz, SIIGBF_ICONONLY, &hbm)) && hbm) {
                BITMAP bm = {};
                int iw = 0;
                if (GetObjectW(hbm, sizeof(bm), &bm)) iw = bm.bmWidth;
                if (iw > 0 && iw <= want * 2) {
                    HBITMAP mask = CreateBitmap(iw, iw, 1, 1, nullptr);
                    ICONINFO ii = { TRUE, 0, 0, mask, hbm };
                    hIcon = CreateIconIndirect(&ii);
                    DeleteObject(mask);
                }
                DeleteObject(hbm);
            }
            factory->Release();
        }
    }
    if (!hIcon) {
        SHFILEINFOW sfi = {};
        if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi),
                           SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES))
            hIcon = sfi.hIcon;
    }
    if (!hIcon && !net) {
        wchar_t path_buf[MAX_PATH] = {};
        wcsncpy_s(path_buf, MAX_PATH, path.c_str(), _TRUNCATE);
        WORD idx = 0;
        hIcon = ExtractAssociatedIconW(m_hinst, path_buf, &idx);
    }
    return hIcon;
}

bool CTopListWindow::PumpIconExtraction(int count) {
    bool produced = false;
    while (count-- > 0 && !m_icon_pending.empty()) {
        DWORD pid = m_icon_pending.front();
        m_icon_pending.erase(m_icon_pending.begin());
        // pending 按 pid 挂、缓存按路径存：同 exe 的另一 pid 已提取过就
        // 直接复用（B1 天然去重）；路径尚未解析（ResolvePendingPaths 是
        // 200ms timer，可能晚于图标 pending）则丢弃本条，LookupIcon 下
        // 轮会带着已就绪的路径重挂
        auto pit = m_path_cache.find(pid);
        if (pit == m_path_cache.end() || pit->second.first.empty()) continue;
        std::wstring key = PtIconKey(pit->second.first);
        if (m_icon_cache.count(key)) continue;
        m_icon_cache[key] = ExtractIconFor(pit->second.first, pid);
        produced = true;
    }
    return produced;
}

// ============================================================
// data plumbing + dirty check
// ============================================================

void CTopListWindow::ApplySnapshotForCurrentView(const MetricsSnapshot& snap) {
    // 快照 → 本窗显示数据灌装（问题②抽取）：kind/io_view/topn 取本窗当前
    // 状态——SetKind/io_view/行数切换的那一拍就地调它重灌，消灭「m_rows
    // 还是旧指标数值、格式化模板已切新指标」的中间态帧（磁盘 IO 字节
    // 速率曾被 %.1f%% 画成 10195756.1%）
    m_cpu_total = snap.cpu_total_pct;
    m_mem_total = snap.mem_total;
    m_mem_used = snap.mem_used;
    m_io_read_total = snap.io_read_total_bps;
    m_io_write_total = snap.io_write_total_bps;
    m_io_grade = snap.io_grade;
    m_gpu_grade = snap.gpu_grade;
    // 显卡清单同步 + 本窗选中下标（先更新档位：G3 档没有这个维度）
    SyncGpuAdapters();
    // 选中某块卡时摘要用该卡的，选「全部 GPU」用顶层汇总
    const GpuAdapterSnap* sel = SelectedGpuSnap(snap);
    m_gpu_total = sel ? sel->total_util_pct : snap.gpu_total_pct;
    m_gpu_total_valid = snap.gpu_total_valid;
    m_vram_sys_ded = sel ? sel->sys_dedicated : snap.vram_sys_dedicated;
    m_vram_sys_shared = sel ? sel->sys_shared : snap.vram_sys_shared;
    m_vram_sys_valid = snap.vram_sys_valid;
    m_gpu_reason = snap.gpu_reason;
    if (!snap.gpu_engtypes.empty() || m_gpu_engtypes.empty())
        m_gpu_engtypes = snap.gpu_engtypes;   // PDH 关闭期保留旧列表供菜单显示
    m_tm_gpu_usage = snap.tm_gpu_usage;
    // 宿主传感器同步（M3-3）：必须与显示同拍，否则脏检查指纹与内容脱节
    m_tm_cpu_temp = snap.tm_cpu_temp;
    m_tm_gpu_temp = snap.tm_gpu_temp;
    m_tm_cpu_freq = snap.tm_cpu_freq;
    // 核型拆分同步（§5）：标签风格/可用性/系统级核群占用率。
    // 形态粘滞（闪现治本刀2，2026-11-10）：单拍 valid=false 多为交付
    // 节律扰动（kick 补拍窗口短/FLUSH 半满缓冲），非真故障——沿用
    // 上一拍形态与行集，连续 kSplitHoldBeats 拍无效才如实回落 ⚠（真
    // 故障可见性不损，只多几拍确认期）。p/e 系统级汇总（NtQSI 口径）
    // 不依赖采样会话，粘滞期照常刷新
    constexpr int kSplitHoldBeats = 5;
    if (snap.cpu_split_valid) {
        m_cpu_split_valid = true;
        m_split_invalid_streak = 0;
    } else if (m_split_invalid_streak < kSplitHoldBeats) {
        m_split_invalid_streak++;   // 粘滞拍：valid 保持 true，行集沿用
    } else {
        m_cpu_split_valid = false;  // 超时回落（真无效）
    }
    m_cpu_p_total = snap.cpu_p_total_pct;
    m_cpu_e_total = snap.cpu_e_total_pct;
    m_cpu_split_x3d = snap.cpu_split_x3d;
    // 预热位组合（刀3）：快照侧「会话未交付首窗」且本窗不在有效/粘滞态
    m_cpu_split_warmup = snap.cpu_split_warmup && !m_cpu_split_valid;

    const MetricView* view = nullptr;
    bool hold_rows = false;   // 粘滞拍：行集沿用 m_rows（snap.cpu_pe 是空的）
    switch (m_kind) {
    case MetricKind::Mem: view = &snap.mem; break;
    case MetricKind::DiskIo: {
        view = (m_io_view == 1) ? &snap.io_read
             : (m_io_view == 2) ? &snap.io_write : &snap.io;
        break;
    }
    case MetricKind::Gpu: view = sel ? &sel->gpu : &snap.gpu; break;
    case MetricKind::Vram: view = sel ? &sel->vram : &snap.vram; break;
    // CPU 视图形态自适应（合并方案 §3）：核型分列时行集走 cpu_pe
    // （max(P,E) 排序，双列值由行内 passthrough 带出）；否则纯总量行
    // （NtQSI 口径恒可用——含 D2 回退/预热骨架：想要核型但数据未就绪
    // 落这里，双列布局下 P/E 值画 -- 占位）残留 kind=7/8（Clamp 已归
    // 0，防御）同落纯总量
    default:
        if (m_cpu_split_valid && !snap.cpu_split_valid) {
            hold_rows = true;   // 粘滞拍：不重灌（沿用上一拍 cpu_pe 行集）
        } else {
            view = SplitDisplayActive() ? &snap.cpu_pe : &snap.cpu;
        }
        break;
    }
    if (hold_rows) {
        // 行集/has_value 原样保留；summary 总量照刷（下方 switch）
    } else {
        m_rows = view->rows;
        // 每窗行数：视图按最大 15 行供数（多窗共享快照），本窗按 cfg.topn 截断
        if ((int)m_rows.size() > m_topn) m_rows.resize(m_topn);
        m_rows_has_value = view->has_value;
    }
    switch (m_kind) {
    case MetricKind::Mem: m_summary_value = (double)m_mem_used; break;
    case MetricKind::DiskIo:
        m_summary_value = (m_io_view == 1) ? m_io_read_total
                        : (m_io_view == 2) ? m_io_write_total
                        : m_io_read_total + m_io_write_total;
        break;
    case MetricKind::Gpu: m_summary_value = m_gpu_total; break;
    case MetricKind::Vram:
        m_summary_value = (double)(PtVramWithShared()
                                   ? m_vram_sys_ded + m_vram_sys_shared
                                   : m_vram_sys_ded);
        break;
    // CPU 视图：核型分列时摘要恒走总量值（DrawSummary 的双列并排分支
    // 直接读 m_cpu_p_total/m_cpu_e_total，不取 m_summary_value——值仅作
    // D2 回退态的落点：数据无效回落总量百分比）
    default: m_summary_value = snap.cpu_total_pct; break;
    }

    // 其余合计行（2026-11-10 方案②）：相对本窗实际显示的行集算（截断
    // 口径）。核型分列形态（2026-11-16 口径统一后）：群总 − Σ行 P/E，
    // 同群内归一基准直接对账，不再 × LP 占比换算；瞬时负值钳 0——群总
    // 走 idle 差分窗、行值走 ETW handoff 窗，两窗滑动错位时的噪声（量级
    // 一两个点），且残差行天然吸收未归因时间（unknown tid/丢缓冲），只会
    // 偏小不会负。纯总量/预热/D2 回退形态：总量 − Σ行值（同源同窗
    // NtQSI，账最齐，残差 = 截断 + 中断/DPC 等不属于任何进程的时间）。
    // 粘滞拍行集沿用、群总照刷，同样成立
    m_rest_value = m_rest_p = m_rest_e = -1;
    if (m_kind == MetricKind::Cpu && m_rows_has_value && !m_rows.empty()) {
        if (SplitDisplayActive()) {
            if (m_cpu_p_total >= 0 && m_cpu_e_total >= 0) {
                double sum_p = 0, sum_e = 0;
                for (const auto& r : m_rows) {
                    sum_p += r.cpu_p_pct;
                    sum_e += r.cpu_e_pct;
                }
                double rp = m_cpu_p_total - sum_p;
                double re = m_cpu_e_total - sum_e;
                m_rest_p = rp > 0 ? rp : 0;
                m_rest_e = re > 0 ? re : 0;
            }
        } else if (m_summary_value >= 0) {
            double sum = 0;
            for (const auto& r : m_rows) sum += r.value;
            double rv = m_summary_value - sum;
            m_rest_value = rv > 0 ? rv : 0;
        }
    }
}

void CTopListWindow::UpdateFromSnapshot(const MetricsSnapshot& snap, MetricKind kind,
                                        int topn, int io_view, bool first_tick) {
    m_kind = kind;
    // §5.2⑥（方案③，D2=A）：自定义高度下可视行数由高度反推（CalcVisible
    // Rows，与 CalcLayout 公式互逆）；h=0 = 行数驱动，即传入 topn（= 各窗
    // cfg.topn）。m_rows 截断点（ApplySnapshotForCurrentView 内 m_topn
    // resize）无需改——它读这里的 m_topn
    m_topn = (m_cfg.h > 0) ? CalcVisibleRows() : topn;
    m_io_view = io_view;
    ApplySnapshotForCurrentView(snap);

    // ---- dirty check: rebuild the (pid,count,value) signature and compare;
    // memory has no delta so its summary also participates (方案 §8.2: an
    // unchanged picture costs zero repaints) ----
    std::vector<std::pair<DWORD, long long>> sig;
    sig.reserve(m_rows.size() + 1);
    // summary 指纹折入传感器值（M3-3）：传感器变化才触发重绘，静止期仍 0 重绘
    sig.push_back({ 0xDEAD, (long long)(m_summary_value * 10.0)
                          + (long long)m_tm_cpu_temp * 1000003LL
                          + (long long)m_tm_gpu_temp * 100000037LL
                          + (long long)m_tm_cpu_freq });
    for (auto& r : m_rows)
        sig.push_back({ r.pid, (long long)(r.value * 10.0) + r.count * 1000003 });
    // rest 行指纹（方案②）：群总变而行集不变时 summary 指纹可能不动
    //（P↑E↓ 抵消），残差变化必须独立触发重绘/重排（行高随 rest 出现）
    sig.push_back({ 0xBEEF, (long long)(m_rest_value * 10.0)
                              + (long long)(m_rest_p * 10.0) * 1000003LL
                              + (long long)(m_rest_e * 10.0) * 100000037LL });
    bool changed = first_tick || !m_rows_has_value || sig != m_dirty_sig;
    m_dirty_sig = std::move(sig);

    if (!m_visible) {
        // 隐藏期：数据已同步保鲜，不上屏——显示的唯一入口是 ShowAt
        // （组布局/锚跟随驱动，M6 §4.1.5）；弹回时 ShowAt 已上屏重画
        return;
    }
    if (changed) {
        RecalcAndRepaint(false);
        return;
    }
    // 静止期反色判定（双档节奏，PNM 同款）
    if (m_acrylic_active && m_affinity_ok) {
        RECT cur;
        GetWindowRect(m_hwnd, &cur);
        if (!EqualRect(&cur, &m_last_snap_rect)) {
            m_last_snap_rect = cur;
            m_last_refresh_tick = GetTickCount64();
            m_steady_probe_fast = true;
        } else if (GetTickCount64() - m_last_refresh_tick
                   >= (m_steady_probe_fast ? 300 : 1000)) {
            bool d0 = m_text_dark, a0 = m_text_adaptive, f0 = m_accent_flip;
            RefreshBackdrop(cur);
            m_last_refresh_tick = GetTickCount64();
            m_steady_probe_fast = false;
            if (m_text_dark != d0 || m_text_adaptive != a0 || m_accent_flip != f0)
                InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    }
}

void CTopListWindow::RecalcAndRepaint(bool reposition) {
    (void)reposition;   // 行数变化必须跟着变尺寸（第二行曾被窗口边缘切断），
                        // 统一走 Reposition：重算尺寸 + 工作区 clamp + 显示
    m_dark_mode = IsDarkMode();
    ApplyBackdrop(m_backdrop_effect, m_backdrop_opacity);   // theme re-check, idempotent
    if (UseTextTheme() != m_pen_dark) RecreateScaledResources();
    RECT rc;
    GetWindowRect(m_hwnd, &rc);
    UpdateDpiScale();
    Reposition();
    InvalidateRect(m_hwnd, nullptr, FALSE);
    if (m_acrylic_active) UpdateWindow(m_hwnd);   // compose synchronously, no blank frame
}

// 预览实例灌装（选项对话框外观反馈）：固定示例数据 + 预览模式置位。
// 行 pid=0——LookupIcon 天然跳过图标提取，不碰真实进程；字段按各指标
// 给足 DrawHeader/Summary/Row 的显示分支（传感器/IO 双列/GPU 有效性）
void CTopListWindow::LoadDemoSnapshot(int kind) {
    m_preview = true;
    m_kind = (MetricKind)kind;
    m_io_view = 0;
    m_io_grade = FileIoGrade::A;   // 正常档：黄警/灰说明状态行全不出
    m_gpu_grade = GpuGrade::G1;
    // 多显卡：预览也演示头部条的切换控件（默认选清单第一块；预览实例
    // 交互全短路，控件只读展示）
    m_gpu_adapters = CProcessTopPlugin::Instance().GpuAdapters(true);
    m_gpu_adp_gen = CProcessTopPlugin::Instance().GpuAdapterGeneration();
    m_gpu_sel = m_gpu_adapters.size() >= 2 ? 0 : -1;
    m_gpu_reason.clear();
    m_gpu_total = 37.5;
    m_gpu_total_valid = true;
    m_vram_sys_ded = 6ULL * 1024 * 1024 * 1024;
    m_vram_sys_shared = 2ULL * 1024 * 1024 * 1024;
    m_vram_sys_valid = true;
    m_mem_total = 32ULL * 1024 * 1024 * 1024;
    m_mem_used = 21ULL * 1024 * 1024 * 1024;
    m_cpu_total = 12.3;
    m_io_read_total = 152.4 * 1024 * 1024;
    m_io_write_total = 86.2 * 1024 * 1024;
    m_tm_cpu_temp = 52;    // 传感器摘要示例：CPU 维度出温度+频率
    m_tm_cpu_freq = 3600;
    m_tm_gpu_temp = 61;    // GPU/显存维度出 GPU 温度

    struct DemoRow { const wchar_t* name; double v; double rd; double wr; };
    static const DemoRow demo[] = {
        { L"chrome.exe",         8.4, 12.5 * 1024 * 1024, 1.2 * 1024 * 1024 },
        { L"Code.exe",           5.1,  3.4 * 1024 * 1024, 0.8 * 1024 * 1024 },
        { L"TrafficMonitor.exe", 2.7,  0.3 * 1024 * 1024, 0.1 * 1024 * 1024 },
        { L"explorer.exe",       1.9,  4.8 * 1024 * 1024, 2.2 * 1024 * 1024 },
        { L"steam.exe",          1.3,  1.1 * 1024 * 1024, 0.4 * 1024 * 1024 },
        { L"python.exe",         0.8,  0.6 * 1024 * 1024, 0.9 * 1024 * 1024 },
        { L"msedge.exe",         0.6,  0.9 * 1024 * 1024, 0.2 * 1024 * 1024 },
        { L"devenv.exe",         0.4,  0.5 * 1024 * 1024, 0.3 * 1024 * 1024 },
    };
    m_rows.clear();
    for (const DemoRow& d : demo) {
        TopRow r;
        r.name = d.name;
        r.value = d.v;
        r.io_read_bps = d.rd;    // IO 合计视图双列示例
        r.io_write_bps = d.wr;
        m_rows.push_back(r);
    }
    // 核型拆分示例（§5）：预览也演示 P/E 列形态（P 群占用 42.7%、E 群
    // 15.2%；行 passthrough 按 CPU 值近似拆分——仅视觉示意）
    m_cpu_p_total = 42.7;
    m_cpu_e_total = 15.2;
    m_cpu_split_valid = true;
    m_cpu_split_x3d = false;
    for (size_t i = 0; i < m_rows.size() && i < 3; i++) {
        m_rows[i].cpu_p_pct = m_rows[i].value * 0.8;
        m_rows[i].cpu_e_pct = m_rows[i].value * 0.2;
    }
    m_rows_has_value = true;
    // summary 值与 ApplySnapshotForCurrentView 同源逻辑（示例值）；
    // CPU 视图核型分列的并排摘要由 DrawSummary 直接读 m_cpu_p_total/
    // m_cpu_e_total，m_summary_value 仅作纯总量落点
    switch (m_kind) {
    case MetricKind::Mem: m_summary_value = (double)m_mem_used; break;
    case MetricKind::DiskIo:
        m_summary_value = m_io_read_total + m_io_write_total; break;
    case MetricKind::Gpu: m_summary_value = m_gpu_total; break;
    case MetricKind::Vram:
        m_summary_value = (double)(PtVramWithShared()
                                   ? m_vram_sys_ded + m_vram_sys_shared
                                   : m_vram_sys_ded);
        break;
    default: m_summary_value = m_cpu_total; break;
    }
    m_dirty_sig.clear();   // 预览不走 UpdateFromSnapshot；清指纹防误比对
    RecalcAndRepaint(true);
}

void CTopListWindow::ShowAt(int x, int y) {
    // M6 §4.1.5：WM 算好组布局后逐窗调——指定位置上屏，blur 先内容后
    // SetWindowPos 成对（SWP_SHOWWINDOW），含首显干净截屏反色判定
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    UpdateDpiScale();
    HDC hdc = GetDC(m_hwnd);
    int pw = 0, ph = 0;
    CalcLayout(hdc, pw, ph);
    ReleaseDC(m_hwnd, hdc);

    RECT probe = { x, y, x + pw, y + ph };
    RECT work, mon;
    PTM_GetWorkAreaForRect(probe, work, mon);
    int margin = std::max(4, (int)(4 * m_dpi_scale));
    if (x + pw > work.right) x = work.right - pw - margin;
    if (x < work.left) x = work.left + margin;
    if (y + ph > work.bottom) y = work.bottom - ph - margin;
    if (y < work.top) y = work.top + margin;

    // 首显判定：未上屏时截屏天然干净（窗口先摆好位置，再走 OnPaint 的
    // 反色判定路径——与 PNM PositionWindow 首显分支语义一致）
    RECT will = { x, y, x + pw, y + ph };
    if (m_acrylic_active && !m_visible) {
        RefreshBackdrop(will);
        m_last_snap_rect = will;
        m_last_refresh_tick = GetTickCount64();
        m_cov_dirty = true;   // 首显判定结果（翻转/面板观感）影响双底内容
    }

    // Z 序纪律（2026-11-10 方案 §2.1 治本）：首显一次进组顶（或按置顶
    // 开关落桌面层，§3.3），已可见重排恒 SWP_NOZORDER——旧实现每拍数据
    // 刷新重排都带 HWND_TOPMOST，已 topmost 的窗再设 TOPMOST = 带内提顶
    // （2026-11-09 闪现治本实测同款机制），置顶组内任何冒头的窗口（PTM
    // 自己右键的菜单 #32768、其他软件的置顶菜单/悬浮窗）最多 500ms 就被
    // 压到本窗之下——常驻右键菜单点不了的根因。修复后数据刷新重排不碰
    // Z 序，其他软件后弹的置顶窗自然在 PTM 之上，谁也不压谁。2026-11-09
    // 闪现治本的成对手法保留：blur 以内容为 insert-after 落正下方（两
    // 分支同款——桌面层分支内容窗已在桌面层，blur 紧随其后仍在普通带
    // 之下，无副作用）
    auto& plugin = CProcessTopPlugin::Instance();
    bool first_show = !m_visible;   // m_visible 在本函数尾才置 true，时点可靠
    // hover 组恒置顶（§3.3：跟随弹出必须置顶，否则弹出来就被盖看不见，
    // GroupDraggable()=false 即 hover 态）；常驻/pin 且开关关 → 桌面层
    bool topmost_show = plugin.m_settings.popup_topmost || !plugin.GroupDraggable();
    if (first_show && !topmost_show) {
        // §3.3（D1=A）：去 topmost 扩展位 + 插桌面部件层（壁纸之上、桌面
        // 图标 SHELLDLL_DefView 之下，Rainmeter「On desktop」同款）；探测
        // 失败兜底 HWND_BOTTOM（Z 序最底同样贴壁纸层，仅可能被图标层盖
        // 住图标区——极端路径可接受）。SetWindowPos(HWND_TOPMOST) 路径
        //（开关开回）会自动恢复 WS_EX_TOPMOST 位，无需手动补
        LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_TOPMOST)
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex & ~WS_EX_TOPMOST);
        HWND anchor = PTM_DesktopLayerAnchor();
        SetWindowPos(m_hwnd, anchor ? anchor : HWND_BOTTOM, x, y, pw, ph,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        SetWindowPos(m_hwnd, first_show ? HWND_TOPMOST : nullptr, x, y, pw, ph,
                     (first_show ? 0u : (UINT)SWP_NOZORDER)
                         | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    if (m_blur_hwnd)
        SetWindowPos(m_blur_hwnd, m_hwnd, x, y, pw, ph,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    m_visible = true;
    // 穿透按当前设置+组形态重校（§4.2：幂等；首显/重显/加窗/切换链全
    // 场景兜底——hover 态恒不穿透，常驻/pin 按键值）
    ApplyClickThrough(plugin.m_settings.popup_click_through
                      && plugin.GroupDraggable());
    if (m_acrylic_active) UpdateWindow(m_hwnd);
}

void CTopListWindow::Hide() {
    // M6 §4.1.5：双窗 SW_HIDE 成对 + 状态复位（blur 与内容同时消失）
    if (m_hwnd && IsWindow(m_hwnd)) ShowWindow(m_hwnd, SW_HIDE);
    if (m_blur_hwnd && IsWindow(m_blur_hwnd)) ShowWindow(m_blur_hwnd, SW_HIDE);
    m_visible = false;
    m_hovering = false;
    m_tracking = false;
}

void CTopListWindow::Reposition() {
    // 内部重排（尺寸变化/指标切换，M6 §4.1.5）：只服务已可见窗。
    // 隐藏窗不上屏——启动链 AddWindow→ApplyCfg→RecalcAndRepaint 曾把
    // 按设计应保持隐藏的窗 SWP_SHOWWINDOW 拉起（级联位≈左上角闪现），
    // hover 状态机 300ms 后又收回。显示只由组显示路径
    // （ShowGroupAt/LayoutGroup → ShowAt 顶层）驱动，与
    // UpdateFromSnapshot 的 !m_visible 早退同一条纪律（问题⑤治本）。
    // 常驻模式不受影响——InitOnce 常驻分支自己走 ShowGroupAt 显示。
    // §2.2（2026-11-10 方案）：交互期几何冻结——菜单模态循环 / 拖动
    // resize 系统模态循环期间早退（数据照收、重绘照走，只冻结几何），
    // 防刷新拍与用户手势打架（resize 中 CalcLayout 打回公式尺寸 / 菜单
    // 被 owner 重排闪动）
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    if (!m_visible) return;
    if (m_sizemove || CProcessTopPlugin::Instance().m_menu_open) return;
    RECT rc;
    GetWindowRect(m_hwnd, &rc);
    ShowAt(rc.left, rc.top);
}

// ============================================================
// layout & draw
// ============================================================

bool CTopListWindow::SplitWanted() const {
    // 用户意图（合并方案 D1/D4）：异构机器 + 设置「核型分列」。
    // 同构机恒 false（形态恒纯 CPU，设置项也不创建）；强制「仅总量」
    // 时 ETW 采样通道不启（plugin_main 按同款条件判定绑定位集），
    // split_valid 随之恒 false，形态自然回落——两处条件保持一致
    return CProcessTopPlugin::Instance().CoreClass().heterogeneous
        && CProcessTopPlugin::Instance().m_settings.cpu_view == 1;
}

bool CTopListWindow::SplitDisplayActive() const {
    return SplitWanted() && m_cpu_split_valid;
}

bool CTopListWindow::SplitLayoutActive() const {
    // 布局层形态判定（闪现治本刀3）：有效（含粘滞）或预热中——窗宽/
    // 列数一步到位双列终态，预热期 P/E 值画 -- 占位；数据真伪由
    // SplitDisplayActive 区分（DrawRow/DrawSummary 占位分支用）
    return SplitWanted() && (m_cpu_split_valid || m_cpu_split_warmup);
}

void CTopListWindow::ActiveStatusLines(StatusTone out[4], int& count) const {
    count = 0;
    if (m_kind == MetricKind::DiskIo && m_io_grade == FileIoGrade::C)
        out[count++] = ToneIoGrade;
    if (m_kind == MetricKind::Gpu && m_gpu_grade == GpuGrade::G2)
        out[count++] = ToneGpuG2;
    if (m_kind == MetricKind::Gpu && m_gpu_grade == GpuGrade::G3 &&
        !m_gpu_reason.empty())
        out[count++] = ToneGpuHidden;
    // 核型明细状态行三分（闪现治本刀2/刀3）：有效/粘滞期 = 无行（粘滞
    // 吸收节律扰动）；预热中（会话未交付首窗）= 中性灰说明（行区骨架
    // 双列 + P/E 值 -- 占位）；连续 5 拍无效 = 真回落 ⚠（合并方案 D2
    // 语义：行区回退纯 CPU 总量——NtQSI 恒可用，警示行如实说明缺的是
    // 核型明细，不显示假 0）
    if (m_kind == MetricKind::Cpu && SplitWanted() && !m_cpu_split_valid)
        out[count++] = m_cpu_split_warmup ? ToneSplitWarmup : ToneSplitNA;
}

int CTopListWindow::ValueAreaWidth() const {
    // 双列值区（IO 合计读+写 / CPU 视图核型分列 P+E，单面板双列同款加宽）。
    // CPU 视图用布局判定 SplitLayoutActive（闪现治本刀3）：预热期同样
    // 双列宽——窗宽一步到位终态，杜绝窄↔宽跳变
    if ((m_kind == MetricKind::DiskIo && m_io_view == 0)
        || (m_kind == MetricKind::Cpu && SplitLayoutActive()))
        return VALUE_AREA_W * 2 + (int)(8 * m_dpi_scale);
    return VALUE_AREA_W;
}

int CTopListWindow::MinTrackWidth() const {
    // §5.1④（方案③）：最小可读宽（WM_GETMINMAXINFO 拖拽钳制与 CalcLayout
    // 用户尺寸优先分支共用）——左右 PADDING + 序号列 + 名字列下限 40px +
    // 值区（双列形态自带加宽，ValueAreaWidth 形态感知）。全部为已 DPI
    // 缩放的运行时成员
    return 2 * PADDING + IDX_W + (int)(40 * m_dpi_scale) + ValueAreaWidth();
}

int CTopListWindow::MinTrackHeight() const {
    // 最小高 = 上下 PADDING + 头部条 + 摘要 + 1 行（状态行按需挤压数据区）
    return PADDING + HEADER_H + SUMMARY_H + ROW_HEIGHT + PADDING;
}

int CTopListWindow::CalcVisibleRows() const {
    // §5.2⑥（方案③，D2=A）：自定义高度 → 可视行数。与 CalcLayout 高度
    // 公式互逆（注释互指）：fixed = 非行区固定高（状态行/rest 行按当前
    // 状态反推——慢变量，一拍内自愈；窗口高恒定，状态行出现时自动挤占
    // 一行数据区）。上限 15 = 快照供数上限（agg.topn），超出部分钳在 15；
    // h=0（未自定义）= 行数驱动，返回 m_topn（每拍与 cfg.topn 同步）
    if (m_cfg.h <= 0) return m_topn;
    StatusTone lines[4]; int n = 0;
    ActiveStatusLines(lines, n);
    int fixed = 2 * PADDING + HEADER_H + SUMMARY_H + n * STATUS_H
              + ((m_rest_value >= 0 || m_rest_p >= 0) ? ROW_HEIGHT : 0);
    int rows = (m_cfg.h - fixed) / ROW_HEIGHT;
    return std::clamp(rows, 1, 15);
}

void CTopListWindow::CalcLayout(HDC hdc, int& out_w, int& out_h) {
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_normal);
    int rows = m_rows_has_value ? (int)m_rows.size() : 1;
    StatusTone lines[4];
    int nlines = 0;
    ActiveStatusLines(lines, nlines);
    int status_lines = nlines;
    SelectObject(hdc, hOld);

    out_w = (int)(BASE_WIDTH * m_dpi_scale);
    // 窗宽自适应（问题③）：双列视图（IO 合计/CPU 核型分列）值区加宽，
    // 名字列宽度不缩——若值区吃名字列（300px 窗只剩 ~40px）进程名不可读。
    // CPU 视图用布局判定 SplitLayoutActive（闪现治本刀3，与
    // ValueAreaWidth 同源）：预热期即双列宽，形态零跳变
    if ((m_kind == MetricKind::DiskIo && m_io_view == 0)
        || (m_kind == MetricKind::Cpu && SplitLayoutActive()))
        out_w += VALUE_AREA_W + (int)(8 * m_dpi_scale);
    out_h = PADDING + HEADER_H + SUMMARY_H
            + status_lines * STATUS_H
            + rows * ROW_HEIGHT
            + PADDING;
    // 其余合计行（方案②）：本拍有值多占一行（消失即缩回）
    if (m_rest_value >= 0 || m_rest_p >= 0) out_h += ROW_HEIGHT;
    if (out_h < HEADER_H + SUMMARY_H + ROW_HEIGHT + 2 * PADDING)
        out_h = HEADER_H + SUMMARY_H + ROW_HEIGHT + 2 * PADDING;
    // §5.2⑤（方案③）：用户尺寸优先——拉过就以用户为准（min 钳防不可
    // 读，与 GETMINMAXINFO 同公式），宽向内容自适应客户区；不随指标
    // 切换/双列形态切换重置。0 = 未自定义 → 完全走上方公式（默认行为
    // 分毫不动）
    if (m_cfg.w > 0) out_w = std::max(m_cfg.w, MinTrackWidth());
    if (m_cfg.h > 0) out_h = std::max(m_cfg.h, MinTrackHeight());
}

void CTopListWindow::DrawHeader(HDC hdc, int w, int y) {
    // M6 §4.1.2 头部条（替代自创标题栏）：左 = 指标区 ‹ 名称 ›（chevron
    // 常显，暗示可切换；指标名 accent 色），右 = 传感器摘要（M3-3 逻辑
    // 原样从摘要行挪入）。rect 记入 m_rc_header/m_rc_metric 供命中测试
    SetBkMode(hdc, TRANSPARENT);
    m_rc_header = { 0, y, w, y + HEADER_H };

    const wchar_t* title = MetricTitle();
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_normal);
    SIZE sz_name{};
    GetTextExtentPoint32W(hdc, title, (int)wcslen(title), &sz_name);
    SelectObject(hdc, m_font_small);
    SIZE sz_cl{}, sz_cr{};
    GetTextExtentPoint32W(hdc, L"\u2039", 1, &sz_cl);   // ‹
    GetTextExtentPoint32W(hdc, L"\u203a", 1, &sz_cr);   // ›
    int gap = (int)(4 * m_dpi_scale);

    COLORREF dim = UseTextTheme() ? RGB(150, 150, 150) : RGB(110, 110, 110);
    int x = PADDING;
    SetTextColor(hdc, dim);
    RECT rl = { x, y, x + sz_cl.cx + gap, y + HEADER_H };
    DrawTextW(hdc, L"\u2039", -1, &rl, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    x += sz_cl.cx + gap;

    SelectObject(hdc, m_font_normal);
    SetTextColor(hdc, GetAccentColor());
    RECT rn = { x, y, x + sz_name.cx + gap * 2, y + HEADER_H };
    DrawTextW(hdc, title, -1, &rn, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    x += sz_name.cx + gap;

    SelectObject(hdc, m_font_small);
    SetTextColor(hdc, dim);
    RECT rr = { x, y, x + sz_cr.cx + gap, y + HEADER_H };
    DrawTextW(hdc, L"\u203a", -1, &rr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    // 指标区 rect：整段（点击切换 / 手型光标；多窗模式不画 chevron 的
    // 分支在 C3 设置项就绪后接入）
    m_rc_metric = { PADDING, y, x + sz_cr.cx, y + HEADER_H };

    // ---- 右：显卡切换控件（多显卡时）+ 传感器摘要（CPU=温度+频率；
    // GPU/显存=GPU 温度；非零才显示，sensor_summary=false 不画；M6 §4.1.2
    // 从摘要行挪入头部条右端）----
    const bool gpu_switch = GpuSwitchVisible();
    wchar_t sensor[48] = L"";
    if (CProcessTopPlugin::Instance().m_settings.sensor_summary) {
        wchar_t seg[32];
        if (m_kind == MetricKind::Cpu) {
            // 频率 MHz 整数 ≥1000 换算 GHz 一位小数（单位换算非精度截断）
            if (m_tm_cpu_temp > 0) {
                swprintf_s(seg, 32, L"%d\x00b0C", m_tm_cpu_temp);
                wcscat_s(sensor, 48, seg);
            }
            if (m_tm_cpu_freq > 0) {
                if (sensor[0]) wcscat_s(sensor, 48, L" ");
                if (m_tm_cpu_freq >= 1000) {
                    int tenths = (m_tm_cpu_freq + 50) / 100;
                    swprintf_s(seg, 32, L"%d.%dGHz", tenths / 10, tenths % 10);
                } else {
                    swprintf_s(seg, 32, L"%dMHz", m_tm_cpu_freq);
                }
                wcscat_s(sensor, 48, seg);
            }
        } else if (m_kind == MetricKind::Gpu || m_kind == MetricKind::Vram) {
            // 多显卡时宿主只报一块卡的温度（硬件监控库规则：NVIDIA 优先，
            // 取第一块）：只有选中的正是那块卡才显示，否则张冠李戴。
            // 单卡机器照显（只可能是它）；选「全部 GPU」不显示
            bool temp_belongs = !gpu_switch;
            if (!temp_belongs) {
                int owner = TmGpuTempOwnerAdapter(m_gpu_adapters);
                temp_belongs = (owner >= 0 && m_gpu_sel == owner);
            }
            if (temp_belongs && m_tm_gpu_temp > 0) {
                swprintf_s(seg, 32, L"%d\x00b0C", m_tm_gpu_temp);
                wcscat_s(sensor, 48, seg);
            }
        }
        // 内存/磁盘维度无对应传感器：不显示（温度与维度无关反而误导）
    }
    int right = w - PADDING;                 // 头部条右端内容边界
    if (gpu_switch) {
        // 量传感器文本宽，交给控件决定「挤不下时谁让位」
        SIZE sz_sensor{};
        HFONT hOldS = (HFONT)SelectObject(hdc, m_font_small);
        if (sensor[0]) GetTextExtentPoint32W(hdc, sensor, (int)wcslen(sensor), &sz_sensor);
        SelectObject(hdc, hOldS);
        bool show_sensor = sensor[0] != 0;
        int sensor_gap = (int)(6 * m_dpi_scale);
        right = DrawGpuSwitch(hdc, w, y,
                              show_sensor ? sz_sensor.cx + sensor_gap * 2 : 0, &show_sensor);
        if (!show_sensor) sensor[0] = 0;
    }
    if (sensor[0]) {
        SetTextColor(hdc, dim);
        RECT rs = { PADDING, y, right, y + HEADER_H };
        InflateRect(&rs, -(int)(8 * m_dpi_scale), 0);
        DrawTextW(hdc, sensor, -1, &rs,
                  DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    SelectObject(hdc, hOld);
}

// 头部条右上角的显卡切换控件：本窗选中的显卡名 + 自绘小三角（不依赖
// 字体里有没有下拉箭头字形）。名称贴着三角、保留开头（厂商在前，
// 「NVIDIA GeForce RTX…」），完整名称在菜单里。空间紧张时先把名称压到
// 下限（48px），再挤不下传感器让位。m_rc_gpu_switch 记整条高度便于点击。
// sensor_w = 传感器文本 + 两侧间距（0 = 没有传感器）；*show_sensor 带回
// 传感器是否还放得下。返回传感器摘要的右边界
int CTopListWindow::DrawGpuSwitch(HDC hdc, int w, int y, int sensor_w, bool* show_sensor) {
    const wchar_t* text = TR(L"全部 GPU");
    if (m_gpu_sel >= 0 && m_gpu_sel < (int)m_gpu_adapters.size())
        text = m_gpu_adapters[m_gpu_sel].name.c_str();
    const int gap = (int)(6 * m_dpi_scale);
    const int arrow_w = std::max(5, (int)(7 * m_dpi_scale));
    const int arrow_h = std::max(3, (int)(4 * m_dpi_scale));
    const int min_text = (int)(48 * m_dpi_scale);    // 名称下限：约 5 个字符
    const int right = w - PADDING;

    HFONT hOld = (HFONT)SelectObject(hdc, m_font_small);
    SIZE sz{};
    GetTextExtentPoint32W(hdc, text, (int)wcslen(text), &sz);
    const int avail = right - (m_rc_metric.right + gap);   // 指标区右侧可用宽
    const int text_full = (int)sz.cx;
    int ctrl_w = text_full + gap + arrow_w;                 // 理想宽：名称全显
    const int ctrl_min = std::min(text_full, min_text) + gap + arrow_w;
    if (ctrl_w + sensor_w > avail) {
        // 挤不下：名称先让（压到下限为止），还挤不下传感器让位
        if (ctrl_min + sensor_w <= avail) {
            ctrl_w = std::max(ctrl_min, avail - sensor_w);
        } else {
            ctrl_w = std::min(ctrl_w, std::max(ctrl_min, avail));
            if (show_sensor) *show_sensor = false;
        }
    }
    m_rc_gpu_switch = { right - ctrl_w, y, right, y + HEADER_H };

    const int text_right = right - arrow_w - gap;        // 名称右端（贴三角）
    const int text_w = std::min(text_full,
                                std::max(0, text_right - (int)m_rc_gpu_switch.left));
    SetTextColor(hdc, GetTextColor());
    RECT rn = { text_right - text_w, y, text_right, y + HEADER_H };
    DrawTextW(hdc, text, -1, &rn, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

    // 自绘小三角：垂直居中，指向下
    COLORREF dim = UseTextTheme() ? RGB(150, 150, 150) : RGB(110, 110, 110);
    POINT tri[3];
    tri[0] = { right - arrow_w, y + (HEADER_H - arrow_h) / 2 };
    tri[1] = { right, y + (HEADER_H - arrow_h) / 2 };
    tri[2] = { right - arrow_w / 2 - (arrow_w % 2), y + (HEADER_H + arrow_h) / 2 };
    HPEN hOldPen = (HPEN)SelectObject(hdc, GetStockObject(NULL_PEN));
    HBRUSH hOldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(DC_BRUSH));
    COLORREF old_brush = SetDCBrushColor(hdc, dim);
    Polygon(hdc, tri, 3);
    SetDCBrushColor(hdc, old_brush);
    SelectObject(hdc, hOldBrush);
    SelectObject(hdc, hOldPen);
    SelectObject(hdc, hOld);
    return m_rc_gpu_switch.left - gap;
}

void CTopListWindow::DrawSummary(HDC hdc, int w, int y) {
    wchar_t text[160] = L"";
    wchar_t v[48];
    switch (m_kind) {
    case MetricKind::Mem: {
        wchar_t t[48];
        FormatMem(m_mem_total, t, 48);
        FormatMem(m_mem_used, v, 48);
        swprintf_s(text, 160, L"%s / %s", v, t);
        break;
    }
    case MetricKind::DiskIo:
        if (m_io_view == 0) {
            wchar_t r[32], wr[32];
            FormatSpeed(m_io_read_total, r, 32);
            FormatSpeed(m_io_write_total, wr, 32);
            // 读/写文字前缀（2026-11-06 用户反馈：↓↑ 分不清哪边是读）。
            // C-4（2026-11-10 审查）：TR() 译文进固定缓冲一律 _TRUNCATE
            // 截断语义——超长翻译文件截断显示而非 failfast 崩宿主
            _snwprintf_s(text, 160, _TRUNCATE, L"%s%s %s%s",
                         TR(L"读"), r, TR(L"写"), wr);
        } else {
            FormatSpeed(m_summary_value, v, 48);
            swprintf_s(text, 160, L"%s", v);
        }
        break;
    case MetricKind::Cpu:
        if (SplitLayoutActive()) {
            // 核型分列摘要 = 两核群各自容量占用率并排（§4.5：P 38 读作
            // P 核群忙 38%；-1 = 无效/采样未就绪 → --）。布局判定含预热
            // 骨架（刀3）：p/e 汇总走 NtQSI（不依赖采样会话），预热期
            // 通常已有真值；真无效才 -- 占位
            const wchar_t* pl = m_cpu_split_x3d ? TR(L"X3D") : TR(L"P核");
            const wchar_t* el = m_cpu_split_x3d ? TR(L"标准") : TR(L"E核");
            if (m_cpu_p_total >= 0 && m_cpu_e_total >= 0)
                _snwprintf_s(text, 160, _TRUNCATE, L"%s %.1f%% · %s %.1f%%",
                             pl, m_cpu_p_total, el, m_cpu_e_total);   // C-4: _TRUNCATE
            else
                wcscpy_s(text, 160, L"--");
        } else {
            // 纯总量形态（含 D2 回退：想要核型但数据无效，警示行已说明）
            if (m_summary_value < 0)
                swprintf_s(text, 160, L"--");
            else
                swprintf_s(text, 160, L"%.1f%%", m_summary_value);
        }
        break;
    case MetricKind::Gpu:
        // G3（Win7/无 GPU）：维度隐藏，摘要回落宿主整机值（方案 §2.4 G3 行）
        if (m_gpu_grade == GpuGrade::G3 && m_tm_gpu_usage >= 0)
            _snwprintf_s(text, 160, _TRUNCATE, L"%d%% %s",
                         m_tm_gpu_usage, TR(L"(整机)"));   // C-4: _TRUNCATE
        else if (m_gpu_total_valid)
            swprintf_s(text, 160, L"%.1f%%", m_gpu_total);
        else
            wcscpy_s(text, 160, L"--");
        break;
    case MetricKind::Vram:
        if (m_vram_sys_valid) {
            uint64_t used = PtVramWithShared() ? m_vram_sys_ded + m_vram_sys_shared
                                               : m_vram_sys_ded;
            FormatMem(used, v, 48);
            swprintf_s(text, 160, L"%s", v);
        } else {
            wcscpy_s(text, 160, L"--");
        }
        break;
    default:
        if (m_summary_value < 0)
            swprintf_s(text, 160, L"--");
        else
            swprintf_s(text, 160, L"%.1f%%", m_summary_value);
        break;
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, GetTextColor());
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_small);
    RECT rc = { PADDING, y, w - PADDING, y + SUMMARY_H };
    DrawTextW(hdc, text, -1, &rc, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    // 传感器摘要已挪头部条右端（M6 §4.1.2），摘要行只留数值
    SelectObject(hdc, hOld);
}

void CTopListWindow::DrawStatusLine(HDC hdc, int w, int y, StatusTone tone) {
    // 黄色警示：档位如实标注（口径不冒充，方案 §2.3）；
    // 灰色：信息性档位说明（G2 无引擎命名）
    wchar_t text[256] = L"";
    // C-4（2026-11-10 审查）：TR() 译文进固定缓冲一律 _TRUNCATE 截断
    // 语义——超长翻译文件（第三方/手改）截断显示而非 invalid-param
    // failfast 崩宿主；绘制路径每拍都走，崩不起
    if (tone == ToneIoGrade) {
        _snwprintf_s(text, 256, _TRUNCATE,
                     TR(L"\u26a0 IO 口径：全句柄（含网络）——需要管理员权限获取精确磁盘口径"));
    } else if (tone == ToneGpuG2) {
        _snwprintf_s(text, 256, _TRUNCATE,
                     TR(L"GPU 口径：全部节点求和（本系统无引擎类型细分）"));
    } else if (tone == ToneGpuHidden) {
        _snwprintf_s(text, 256, _TRUNCATE,
                     TR(L"\u26a0 GPU 排行不可用：%s"), m_gpu_reason.c_str());
    } else if (tone == ToneSplitWarmup) {
        _snwprintf_s(text, 256, _TRUNCATE, TR(L"核型采样预热中…"));
    } else if (tone == ToneSplitNA) {
        _snwprintf_s(text, 256, _TRUNCATE,
                     TR(L"\u26a0 核型排行不可用——需要管理员权限的内核采样"));
    }
    if (!text[0]) return;
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, (tone == ToneGpuG2 || tone == ToneSplitWarmup)
                          ? (UseTextTheme() ? RGB(150, 150, 150) : RGB(110, 110, 110))
                          : (UseTextTheme() ? RGB(255, 200, 80) : RGB(190, 120, 0)));
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_small);
    RECT rc = { PADDING, y, w - PADDING, y + STATUS_H };
    DrawTextW(hdc, text, -1, &rc, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    SelectObject(hdc, hOld);
}

void CTopListWindow::DrawRow(HDC hdc, int y, int idx, const TopRow& row) {
    RECT client;
    GetClientRect(m_hwnd, &client);
    int w = client.right;

    int x = PADDING;
    // 1) 序号
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, GetTextColor());
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_normal);
    wchar_t idxs[8];
    swprintf_s(idxs, 8, L"%d", idx + 1);
    RECT rc_idx = { x, y, x + IDX_W, y + ROW_HEIGHT };
    DrawTextW(hdc, idxs, -1, &rc_idx, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    x += IDX_W;

    // 2) 图标（缓存 miss 画空位，泵提取后重绘）
    HICON hIcon = LookupIcon(row.name, row.pid);
    if (hIcon)
        DrawIconEx(hdc, x, y + (ROW_HEIGHT - ICON_SIZE) / 2, hIcon,
                   ICON_SIZE, ICON_SIZE, 0, nullptr, DI_NORMAL);
    x += ICON_SIZE + (int)(6 * m_dpi_scale);

    // 3) 进程名（.exe 后缀剥除 + 省略号截断；同名合并显示 ×N）
    std::wstring name = row.name;
    if (name.size() > 4) {
        std::wstring ext = name.substr(name.size() - 4);
        if (ext == L".exe" || ext == L".EXE") name = name.substr(0, name.size() - 4);
    }
    if (row.count > 1) {
        wchar_t cnt[16];
        swprintf_s(cnt, 16, L" \u00d7%d", row.count);
        name += cnt;
    }
    int value_w = ValueAreaWidth();
    int max_name_w = w - PADDING - value_w - x;
    SetTextColor(hdc, GetTextColor());
    SIZE sz;
    GetTextExtentPoint32W(hdc, name.c_str(), (int)name.size(), &sz);
    if (sz.cx > max_name_w && max_name_w > 0) {
        while (name.size() > 3 && sz.cx > max_name_w) {
            name.pop_back();
            name.back() = L'\u2026';
            GetTextExtentPoint32W(hdc, name.c_str(), (int)name.size(), &sz);
        }
    }
    RECT rc_name = { x, y, x + max_name_w, y + ROW_HEIGHT };
    DrawTextW(hdc, name.c_str(), -1, &rc_name, DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    // 4) 数值（右对齐 accent；双列视图 文字前缀——问题③，2026-11-06
    //    用户反馈箭头 ↓↑ 分不清方向后改文字前缀；CPU 视图核型分列 P/E
    //    双列同款（IO 合计同形态），列标签随分类表（§0 拍板：Intel
    //    P核/E核、AMD X3D/标准））
    SetTextColor(hdc, GetAccentColor());
    if (m_rows_has_value && m_kind == MetricKind::Cpu && SplitLayoutActive()) {
        const wchar_t* pl = m_cpu_split_x3d ? TR(L"X3D") : TR(L"P核");
        const wchar_t* el = m_cpu_split_x3d ? TR(L"标准") : TR(L"E核");
        wchar_t pv[48], ev[48];
        if (SplitDisplayActive()) {
            _snwprintf_s(pv, 48, _TRUNCATE, L"%s%.1f%%", pl, row.cpu_p_pct);   // C-4: _TRUNCATE
            _snwprintf_s(ev, 48, _TRUNCATE, L"%s%.1f%%", el, row.cpu_e_pct);
        } else {
            // 预热骨架（刀3）：列头在、值占位——会话首窗未交付，行集是
            // NtQSI 总量行（passthrough 为 0），画 0.0% 即假值
            _snwprintf_s(pv, 48, _TRUNCATE, L"%s--", pl);   // C-4: _TRUNCATE
            _snwprintf_s(ev, 48, _TRUNCATE, L"%s--", el);
        }
        int col_gap = (int)(8 * m_dpi_scale);
        RECT rc_e = { w - PADDING - VALUE_AREA_W, y, w - PADDING, y + ROW_HEIGHT };
        DrawTextW(hdc, ev, -1, &rc_e, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        RECT rc_p = { rc_e.left - col_gap - VALUE_AREA_W, y,
                      rc_e.left - col_gap, y + ROW_HEIGHT };
        DrawTextW(hdc, pv, -1, &rc_p, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    } else if (m_rows_has_value && m_kind == MetricKind::DiskIo && m_io_view == 0) {
        wchar_t rv[32], wv[32];
        FormatSpeed(row.io_read_bps, rv, 32);
        FormatSpeed(row.io_write_bps, wv, 32);
        wchar_t rd[48], wd[48];
        _snwprintf_s(rd, 48, _TRUNCATE, L"%s%s", TR(L"读"), rv);   // C-4: _TRUNCATE
        _snwprintf_s(wd, 48, _TRUNCATE, L"%s%s", TR(L"写"), wv);
        int col_gap = (int)(8 * m_dpi_scale);
        RECT rc_write = { w - PADDING - VALUE_AREA_W, y, w - PADDING, y + ROW_HEIGHT };
        DrawTextW(hdc, wd, -1, &rc_write, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        RECT rc_read = { rc_write.left - col_gap - VALUE_AREA_W, y,
                         rc_write.left - col_gap, y + ROW_HEIGHT };
        DrawTextW(hdc, rd, -1, &rc_read, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    } else {
        wchar_t val[64] = L"--";
        if (m_rows_has_value) {
            switch (m_kind) {
            case MetricKind::Mem:
                FormatMem((uint64_t)row.value, val, 64);
                break;
            case MetricKind::DiskIo:
                FormatSpeed(row.value, val, 64);
                break;
            case MetricKind::Vram:
                FormatMem((uint64_t)row.value, val, 64);
                break;
            default:
                swprintf_s(val, 64, L"%.1f%%", row.value);
                break;
            }
        }
        RECT rc_val = { w - PADDING - value_w, y, w - PADDING, y + ROW_HEIGHT };
        DrawTextW(hdc, val, -1, &rc_val, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    }

    // 5) 分隔线
    HPEN hOldPen = (HPEN)SelectObject(hdc, m_pen_separator);
    MoveToEx(hdc, PADDING + IDX_W, y + ROW_HEIGHT - 1, nullptr);
    LineTo(hdc, w - PADDING, y + ROW_HEIGHT - 1);
    SelectObject(hdc, hOldPen);

    SelectObject(hdc, hOld);
}

void CTopListWindow::DrawRestRow(HDC hdc, int y) {
    // 其余合计行（2026-11-10 方案②）：未进显示行的其余进程 + 未归因
    // 时间的合计，账面闭合行。灰字（hint 文案同款次要色）；无序号无
    // 图标（不是进程，也不参与命中/tooltip——UpdateRowTooltip 的
    // row >= m_rows.size() 边界天然排除）；分隔线同款收底
    RECT client;
    GetClientRect(m_hwnd, &client);
    int w = client.right;

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, UseTextTheme() ? RGB(120, 120, 120) : RGB(160, 160, 160));
    HFONT hOld = (HFONT)SelectObject(hdc, m_font_normal);

    // 标签对齐进程名列起点（序号+图标占位之后）
    int name_x = PADDING + IDX_W + ICON_SIZE + (int)(6 * m_dpi_scale);
    RECT rc_name = { name_x, y, w - PADDING - ValueAreaWidth(),
                     y + ROW_HEIGHT };
    DrawTextW(hdc, TR(L"其余合计"), -1, &rc_name,
              DT_LEFT | DT_SINGLELINE | DT_VCENTER);

    // 值：核型分列形态 P/E 双列（DrawRow 同款布局/前缀，灰字），
    // 其余（纯总量/预热/D2 回退）单值右对齐
    if (SplitDisplayActive()) {
        const wchar_t* pl = m_cpu_split_x3d ? TR(L"X3D") : TR(L"P核");
        const wchar_t* el = m_cpu_split_x3d ? TR(L"标准") : TR(L"E核");
        wchar_t pv[48], ev[48];
        _snwprintf_s(pv, 48, _TRUNCATE, L"%s%.1f%%", pl, m_rest_p);   // C-4: _TRUNCATE
        _snwprintf_s(ev, 48, _TRUNCATE, L"%s%.1f%%", el, m_rest_e);
        int col_gap = (int)(8 * m_dpi_scale);
        RECT rc_e = { w - PADDING - VALUE_AREA_W, y, w - PADDING,
                      y + ROW_HEIGHT };
        DrawTextW(hdc, ev, -1, &rc_e, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        RECT rc_p = { rc_e.left - col_gap - VALUE_AREA_W, y,
                      rc_e.left - col_gap, y + ROW_HEIGHT };
        DrawTextW(hdc, pv, -1, &rc_p, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    } else {
        wchar_t val[32];
        swprintf_s(val, 32, L"%.1f%%", m_rest_value);
        RECT rc_val = { w - PADDING - ValueAreaWidth(), y, w - PADDING,
                        y + ROW_HEIGHT };
        DrawTextW(hdc, val, -1, &rc_val, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    }

    // 分隔线（DrawRow 同款）
    HPEN hOldPen = (HPEN)SelectObject(hdc, m_pen_separator);
    MoveToEx(hdc, PADDING + IDX_W, y + ROW_HEIGHT - 1, nullptr);
    LineTo(hdc, w - PADDING, y + ROW_HEIGHT - 1);
    SelectObject(hdc, hOldPen);

    SelectObject(hdc, hOld);
}

void CTopListWindow::DrawContent(HDC dc, int w, int h, bool content_only) {
    // 边框参与 coverage 双底解算（背景由 ULW 合成提供）
    if (m_acrylic_active) {
        HPEN hPen = CreatePen(PS_SOLID, 1, UseTextTheme() ? RGB(55, 55, 55) : RGB(220, 220, 220));
        HPEN hOldPen = (HPEN)SelectObject(dc, hPen);
        HBRUSH hOldBrush = (HBRUSH)SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, 0, 0, w, h);
        SelectObject(dc, hOldBrush);
        SelectObject(dc, hOldPen);
        DeleteObject(hPen);
    } else {
        if (content_only) return;
        HBRUSH hBrush = CreateSolidBrush(GetBgColor());
        HPEN hPen = CreatePen(PS_SOLID, 1, UseTextTheme() ? RGB(55, 55, 55) : RGB(220, 220, 220));
        HBRUSH hOldBrush = (HBRUSH)SelectObject(dc, hBrush);
        HPEN hOldPen = (HPEN)SelectObject(dc, hPen);
        RoundRect(dc, 0, 0, w, h, CORNER_RADIUS * 2, CORNER_RADIUS * 2);
        SelectObject(dc, hOldBrush);
        SelectObject(dc, hOldPen);
        DeleteObject(hBrush);
        DeleteObject(hPen);
    }

    int y = PADDING;
    DrawHeader(dc, w, y);
    y += HEADER_H;
    DrawSummary(dc, w, y);
    y += SUMMARY_H;
    // 状态行（清单与 CalcLayout 共用，顺序一致）
    StatusTone lines[4];
    int nlines = 0;
    ActiveStatusLines(lines, nlines);
    for (int i = 0; i < nlines; i++) {
        DrawStatusLine(dc, w, y, lines[i]);
        y += STATUS_H;
    }

    if (m_rows.empty()) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, UseTextTheme() ? RGB(120, 120, 120) : RGB(160, 160, 160));
        HFONT hOld = (HFONT)SelectObject(dc, m_font_normal);
        // hint 细分（问题①D）：GPU 利用率是 cooked 计数器、需 2 次采样——
        // 迟停落地后冷启动极少出现，出现时如实说明预热中
        const wchar_t* hint;
        if (m_rows_has_value) hint = TR(L"暂无进程");
        else if (m_kind == MetricKind::Gpu) hint = TR(L"GPU 采样预热中…");
        else hint = TR(L"等待首次采样…");
        RECT rc = { PADDING + 2, y, w - PADDING, y + ROW_HEIGHT };
        DrawTextW(dc, hint, -1, &rc, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, hOld);
        return;
    }
    for (size_t i = 0; i < m_rows.size(); i++) {
        DrawRow(dc, y, (int)i, m_rows[i]);
        y += ROW_HEIGHT;
    }
    // 其余合计行（方案②）：收尾灰字行（ApplySnapshotForCurrentView
    // 算值，-1 = 本拍不显示）
    if (m_rest_value >= 0 || m_rest_p >= 0) {
        DrawRestRow(dc, y);
        y += ROW_HEIGHT;
    }
}

void CTopListWindow::OnPaint() {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(m_hwnd, &ps);
    RECT client;
    GetClientRect(m_hwnd, &client);
    int w = client.right - client.left;
    int h = client.bottom - client.top;

    if (m_acrylic_active) {
        // ULW：内容在白底/黑底各画一遍解覆盖率，合成后 UpdateLayeredWindow。
        // 预览实例双底缓存（PNM COpacityPreview m_cov_dirty 同款）：内容
        // 恒定（示例数据），拖滑条 60Hz 只变浓度——双底仅脏时重画，合成
        // pass 每次全量（浓度/噪声/翻转只影响合成段）。真窗口不缓存
        //（数据每拍变，双底必然重画，缓存无收益）
        if (EnsureLayeredSurface(w, h)) {
            if (!m_preview || m_cov_dirty) {
                RECT rc_all = { 0, 0, w, h };
                HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
                FillRect(m_cov_a_dc, &rc_all, white);
                DeleteObject(white);
                HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
                FillRect(m_cov_c_dc, &rc_all, black);
                DeleteObject(black);
                DrawContent(m_cov_a_dc, w, h, true);
                DrawContent(m_cov_c_dc, w, h, true);
                m_cov_dirty = false;
            }
            ComposeLayeredSurface(w, h);
        }
        EndPaint(m_hwnd, &ps);
        return;
    }

    // 普通窗口：双缓冲
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, memBmp);
    DrawContent(memDC, w, h, false);
    BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
    EndPaint(m_hwnd, &ps);
}

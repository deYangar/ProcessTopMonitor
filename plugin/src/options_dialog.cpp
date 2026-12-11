// options_dialog.cpp — 插件选项对话框实现（M4，方案 §9 全量配置项）
// 骨架纪律逐条照搬 PNM：InitCommonControlsEx(trackbar)、RegisterClassW、
// WS_EX_DLGMODALFRAME 模态窗、父窗工作区 clamp 居中、模态消息循环、
// lfMessageFont 全控件统一、打开时外观快照供取消还原。
#include "options_dialog.h"
#include "plugin_main.h"
#include "window_manager.h"
#include "utils.h"
#include "i18n.h"
#include <commctrl.h>
#include <shellapi.h>   // ShellExecuteW：崩溃记录目录查看入口
#include <algorithm>

#pragma comment(lib, "comctl32.lib")

// ---- 控件 ID ----
enum {
    IDC_REFRESH_CBO = 1000,   // 刷新间隔
    IDC_TOPN_CBO,             // 默认行数（新窗默认）
    IDC_LANG_CBO,             // 语言
    IDC_MEM_PRIVATE = 1010,   // 内存口径：专用提交
    IDC_MEM_WS,               // 内存口径：工作集
    IDC_VRAM_DED = 1012,      // 显存口径：专用
    IDC_VRAM_SHARED,          // 显存口径：专用+共享
    IDC_IOVIEW_CBO = 1014,    // IO 默认视图（新窗默认）
    IDC_ENG_CHK0 = 1020,      // 引擎 checkbox 起点（连续 16 个）
    IDC_PRESET_ALL = 1040,    // 预设：全部引擎
    IDC_PRESET_D3D,           // 预设：3D
    IDC_PRESET_COMPUTE,       // 预设：计算
    IDC_IO_STATUS = 1050,     // IO 档位状态行
    IDC_IO_RETRY,             // IO 重试按钮
    IDC_CRASHDUMP_CHK = 1054, // 崩溃自动保存转储开关（2026-11-07 需求）
    IDC_OPENDEBUG_BTN,        // 打开日志目录（调试/崩溃记录共用）
    IDC_EFFECT_CBO = 1060,    // 效果
    IDC_OPACITY_TRK,          // 不透明度滑条
    IDC_OPACITY_VAL,          // 不透明度数值
    IDC_OPACITY_LBL,          // 不透明度标签（不透明档随滑条置灰）
    IDC_COLOR_CBO,            // 颜色模式
    IDC_SENSOR_CHK,           // 传感器摘要
    IDC_DEBUG_CHK,            // 调试日志
    IDC_POPUPMODE_CBO = 1070, // 出现方式（M6 §4.5）
    IDC_DEFMETRIC_CBO,        // 默认指标
    IDC_MULTIWINDOW_CHK,      // 多窗口并排
    IDC_SHOWSYS_CHK,          // System 归因（方案①：仅异构机器创建）
    IDC_CPUVIEW_CBO,          // CPU 视图形态（合并方案 D1：仅异构机器创建）
    IDC_TOPMOST_CHK = 1075,   // 常驻悬浮窗置顶（2026-11-10 方案②）
    IDC_CLICKTHRU_CHK,        // 鼠标穿透（方案④；取消穿透唯一入口在此）
    IDC_GPU_ADAPTER_CBO = 1080,   // 显示哪块显卡（多显卡；仅单窗时启用）
    IDC_GPU_ADAPTER_HINT,         // 禁用时的提示（多窗 / 零窗）
};

// ---- 对话框会话状态（单开，模态期内独占）----
namespace {
// 宽度锚点（issue #2 方案 D）：窗口可拖宽，子控件按锚点重排
enum PtAnchor { PA_LEFT = 0, PA_RIGHT = 1, PA_STRETCH = 2 };
struct PtDlgItem {
    HWND h;
    RECT r;        // 基线客户区 rect（y_off=0、内容宽=GW 时采集）
    int anchor;
};

struct PtDlgState {
    HWND dlg = nullptr;
    HFONT font = nullptr;
    HFONT font_title = nullptr;   // 组框标题：微软雅黑 13px（2026-11-07 定稿）
    float dpi = 1.0f;
    int eng_rows = 0;                       // 引擎 checkbox 行数（动态）
    std::vector<std::wstring> engtypes;     // 打开时快照（确定时以此为准）
    std::vector<I18n::LangInfo> langs;      // 语言列表副本（CB_SETITEMDATA 存其元素指针，模态期内稳定）
    // 外观三项打开时快照：取消还原用（方案 §6 定案）。置顶/穿透同款
    //（2026-11-10 方案②④：checkbox 无即时预览，快照为防御性还原位）
    int snap_color_mode = 0, snap_effect = 0, snap_opacity = 100;
    bool snap_popup_topmost = true, snap_popup_click_through = false;
    int preview_color = -1;   // 预览实例当前颜色模式（变化时置双底脏）
    ULONGLONG retry_tick = 0; // IO 重试请求发出时刻（轮询刷新计时用，C-1/P-3）
    int wheel_carry = 0;      // 滚轮不足一档的余量（U-2：高分辨率滚轮/触控板）
    // 滚动与锚点重排（issue #2 方案 A+D，2026-11-19）
    int content_h = 0;             // 滚动内容总高（基线坐标，按钮行上缘+余量）
    int y_off = 0;                 // 当前垂直滚动偏移（0=顶部）
    std::vector<PtDlgItem> items;  // 子控件基线与锚点（WM_CREATE 尾部采集）
    // 显示哪块显卡（多显卡）：打开时的显卡清单与那扇窗当前的键，确定时
    // 比对；enabled 仅在单个悬浮窗 + 硬件显卡 ≥2 块时为 true
    std::vector<GpuAdapterInfo> gpu_adapters;
    std::wstring gpu_sel_orig;
    bool gpu_cbo_enabled = false;
    bool changed = false;
} g_st;

int Sc(int v) { return (int)(v * g_st.dpi); }

// 低系统保存/预览校正（PNM OptionsClampEffectForOS 同款）：亚克力/模糊
// 在 <Win10 1703 上 SWCA 磨砂不渲染，统一落透明档——与 ApplyBackdrop
// 生效降级同规则，配置与观感永远一致
int PtClampEffectForOS(int eff) {
    if ((eff == 0 || eff == 2) && !PTM_IsAccentBlurSupported()) return 1;
    return eff;
}

// 不透明档无浓度概念：滑条行整体置灰（PNM OptionsUpdateOpacityEnabled
// 同款——拖了无效的控件不如禁用，状态可见）
void PtUpdateOpacityEnabled(HWND hwnd, int eff) {
    BOOL enable = (eff != 3);
    EnableWindow(GetDlgItem(hwnd, IDC_OPACITY_TRK), enable);
    EnableWindow(GetDlgItem(hwnd, IDC_OPACITY_VAL), enable);
    EnableWindow(GetDlgItem(hwnd, IDC_OPACITY_LBL), enable);
}

// ---- 预览实例（无可见悬浮窗时的外观反馈，PNM COpacityPreview 的 PTM
// 形态）：SWCA/ULW 是窗口级效果，预览必须自立门户；但呈现代码不二
// 份——直接用 CTopListWindow 本类画固定示例数据（LoadDemoSnapshot）。
// 已有可见悬浮窗时真窗口预览更直观，走 PtApplyAppearanceToAll ----
CTopListWindow* g_preview = nullptr;

void PtPreviewHide() {
    delete g_preview;   // 析构含 blur 层成对销毁（shutdown 短路纪律同款）
    g_preview = nullptr;
}

void PtPreviewEnsure(HWND hDlg, int color_mode, int effect, int opacity) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    if (!g_preview) {
        g_preview = new CTopListWindow();
        if (!g_preview->Create(nullptr)) {
            delete g_preview;
            g_preview = nullptr;
            return;
        }
        g_preview->LoadDemoSnapshot(plugin.m_settings.default_metric);
    }
    // 颜色模式变化 → 面板/文字色变 = 双底内容变化，置脏（浓度/效果档
    // 由 ApplyBackdrop 自己置）
    if (g_st.preview_color != color_mode) {
        g_st.preview_color = color_mode;
        g_preview->MarkContentDirty();
    }
    g_preview->SetAppearance(color_mode, effect, opacity);
    if (!g_preview->IsVisible()) {
        // 定位（PNM 预览同款）：对话框右侧、与滑条行同水平线；右侧放不
        // 下退左侧，越界兜底交给 ShowAt 工作区 clamp。仅本次显示会话首
        // 帧定位——2s 自灭后重建重新定位，会话内（连续滑动/被拖走）不
        // 重定位，用户拖放的位置保持到本会话结束
        RECT rd, rt;
        GetWindowRect(hDlg, &rd);
        int line_cy = rd.top + (rd.bottom - rd.top) / 2;
        HWND hTrack = GetDlgItem(hDlg, IDC_OPACITY_TRK);
        if (hTrack && GetWindowRect(hTrack, &rt))
            line_cy = (rt.top + rt.bottom) / 2;
        int pw = (int)(300 * g_st.dpi);   // 粗算宽（IO 双列略宽，clamp 兜住）
        int ph = (int)(316 * g_st.dpi);   // demo 8 行固定高的 96-DPI 基准
        int gap = Sc(12);
        int px = rd.right + gap;
        int py = line_cy - ph / 2;
        HMONITOR mon = MonitorFromWindow(hDlg, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) {
            const RECT& wa = mi.rcWork;
            if (px + pw > wa.right) px = rd.left - gap - pw;
            if (py + ph > wa.bottom) py = wa.bottom - ph;
            if (py < wa.top) py = wa.top;
            if (px < wa.left) px = wa.left;   // 两侧都放不下：贴左，宽交给 ShowAt clamp
        }
        g_preview->ShowAt(px, py);
    }
    // 每次滑动续 2s 自动收起（PNM TIMER_AUTOHIDE 同款语义；收起动作由
    // 预览窗自己的 WM_TIMER 执行，拖动期间 KillTimer 也在窗口侧）
    SetTimer(g_preview->GetHwnd(), CTopListWindow::PREVIEW_AUTOHIDE_TIMER,
             2000, NULL);
}

void PtApplyAppearanceToAll(int color_mode, int effect, int opacity) {
    WindowManager::Instance().ForEach([color_mode, effect, opacity](CTopListWindow& w, int) {
        w.SetAppearance(color_mode, effect, opacity);
    });
}

// 组框：WS_GROUPBOX 按钮。标题挂 13px 雅黑标题字体（此前组框漏设字体，
// 板块名称显示为老式 System 字体，与其他控件不协调）
HWND PtGroup(HWND parent, const wchar_t* text, int x, int y, int w, int h) {
    HWND gb = CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
                            x, y, w, h, parent, nullptr, nullptr, nullptr);
    if (gb && g_st.font_title) SendMessageW(gb, WM_SETFONT, (WPARAM)g_st.font_title, TRUE);
    return gb;
}
HWND PtLabel(HWND parent, const wchar_t* text, int x, int y, int w, int h) {
    return CreateWindowW(L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                         x, y, w, h, parent, nullptr, nullptr, nullptr);
}
HWND PtCombo(HWND parent, int id, int x, int y, int w) {
    return CreateWindowW(L"COMBOBOX", L"",
                         WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                         x, y, w, Sc(24) + 4, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
}
void PtFont(HWND ctrl) {
    if (ctrl && g_st.font) SendMessageW(ctrl, WM_SETFONT, (WPARAM)g_st.font, TRUE);
}
int PtCboSel(HWND dlg, int id) { return (int)SendMessageW(GetDlgItem(dlg, id), CB_GETCURSEL, 0, 0); }
void PtCboAdd(HWND dlg, int id, const wchar_t* text, int data) {
    HWND c = GetDlgItem(dlg, id);
    int at = (int)SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)text);
    SendMessageW(c, CB_SETITEMDATA, at, (LPARAM)data);
}

// ---- 滚动 + 锚点重排（issue #2 方案 A+D，2026-11-19）----
// 内容高度超客户区时垂直滚动，确定/取消固定底部；宽度可拖大，子控件按
// 锚点重排：组框/宽说明行拉伸，右缘控件（预设/重试/打开目录/颜色模式/
// 确定取消）随右缘平移，其余左锚不动。宽度不可拖小于内容宽（控件全部
// SS_LEFTNOWORDWRAP 不换行，压窄必截断）。

// 锚点自动判定（基线采集时逐控件跑一遍；新增控件无需登记，规则兜底）
// 阈值 GW-140：STRETCH 集合（G3 reason/G2 说明/IO 状态行/IO 说明/日志
// 路径/穿透说明，基线宽 ≥ GW-140）与 LEFT 集合（最宽 checkbox 440）之间
// 的安全带
int PtAnchorOf(HWND ctrl, int ctrl_w) {
    int id = GetDlgCtrlID(ctrl);
    LONG_PTR style = GetWindowLongPtrW(ctrl, GWL_STYLE);
    if ((style & BS_GROUPBOX) == BS_GROUPBOX) return PA_STRETCH;
    if (id == IDOK || id == IDCANCEL || id == IDC_PRESET_ALL || id == IDC_PRESET_D3D ||
        id == IDC_PRESET_COMPUTE || id == IDC_IO_RETRY || id == IDC_OPENDEBUG_BTN ||
        id == IDC_COLOR_CBO)
        return PA_RIGHT;
    if (id == IDC_IO_STATUS) return PA_STRETCH;
    // C-1（2026-11-25 审查）：32 够装 msctls_trackbar32（17 字符）——16 会
    // 被安全截断（结果恰好正确，但以后往里加类名判断就是坑）
    wchar_t cls[32];
    if (GetClassNameW(ctrl, cls, 32) && wcscmp(cls, L"STATIC") == 0 &&
        ctrl_w >= Sc(660) - 2 * Sc(16) - Sc(140))
        return PA_STRETCH;
    return PA_LEFT;
}

// 基线采集：WM_CREATE 尾部（控件全建完、y_off=0、内容宽=GW）跑一次
void PtCollectItems(HWND hwnd) {
    g_st.items.clear();
    struct Helper {   // EnumChildWindows 回调走静态中转
        static BOOL CALLBACK OnItem(HWND h, LPARAM lp) {
            RECT r;
            GetWindowRect(h, &r);
            MapWindowPoints(HWND_DESKTOP, (HWND)lp, (LPPOINT)&r, 2);
            g_st.items.push_back({ h, r, PtAnchorOf(h, r.right - r.left) });
            return TRUE;
        }
    };
    EnumChildWindows(hwnd, Helper::OnItem, (LPARAM)hwnd);
    // 滚动内容高 = 按钮行上缘 + 按钮行高 + 滚到底留缝（含在内容账里，
    // 保证滚到底时最后一组底与固定底部的按钮栏之间不重叠；按钮自身 y
    // 不参与滚动）。配套 dock 公式 y = ch - Sc(26) - Sc(14)：无滚动时与
    // 基线位逐像素一致（客户高 = rb.bottom + Sc(14)）
    HWND bok = GetDlgItem(hwnd, IDOK);
    RECT rb = {};   // C-1（2026-11-25 审查）：GetDlgItem/GetWindowRect 失败
                    //（资源枯竭）时不留垃圾值——content_h 落 0+Sc(30)，
                    // 无滚动需求，布局安全
    if (bok && GetWindowRect(bok, &rb))
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rb, 2);
    g_st.content_h = rb.top + Sc(30);
}

// 滚动条是否可见（GWL_STYLE 的 WS_VSCROLL 位由 ShowScrollBar 维护）
bool PtVScrollVisible(HWND hwnd) {
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VSCROLL) != 0;
}

// 统一布局（WM_SIZE / 滚动条显隐切换 / 复位）：全量重排，低频路径
void PtLayout(HWND hwnd) {
    RECT crc;
    GetClientRect(hwnd, &crc);
    int ch = crc.bottom;
    bool need = g_st.content_h > ch;
    if (need != PtVScrollVisible(hwnd)) {
        ShowScrollBar(hwnd, SB_VERT, need);   // 触发 WM_SIZE 重入，态已一致即收敛
        GetClientRect(hwnd, &crc);
    }
    // ew = 客户宽（GetClientRect 对 WS_VSCROLL 窗口已扣滚动条宽，不再重复
    // 减——2026-11-19 实测钉死：964+26(SM_CXVSCROLL@150%)=990=Sc(660)）
    int ew = crc.right;
    int max_off = need ? g_st.content_h - ch : 0;
    if (g_st.y_off > max_off) g_st.y_off = max_off;
    if (need) {
        SCROLLINFO si = { sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS };
        si.nMin = 0;
        si.nMax = g_st.content_h - 1;
        si.nPage = (UINT)ch;
        si.nPos = g_st.y_off;
        SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
    }
    // 拉伸量基准 = 基线窗口客户宽 Sc(660)：无滚动时 delta=0 布局与旧版逐
    // 像素一致；滚动条出现吃掉的宽由创建期 +Sc(20) 补偿（见重设块）
    int delta_w = ew - Sc(660);
    for (auto& it : g_st.items) {
        int x = it.r.left, w = it.r.right - it.r.left;
        if (it.anchor == PA_RIGHT) x += delta_w;
        else if (it.anchor == PA_STRETCH) w += delta_w;
        int y = it.r.top - g_st.y_off;
        int id = GetDlgCtrlID(it.h);
        if (id == IDOK || id == IDCANCEL) y = ch - Sc(26) - Sc(14);   // 固定底部
        SetWindowPos(it.h, nullptr, x, y, w, it.r.bottom - it.r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
    InvalidateRect(hwnd, nullptr, TRUE);
}

// 垂直滚动快路径（滚轮/键盘/拖滚动条）：ScrollWindowEx 位搬运 + 按钮回位
void PtScrollBy(HWND hwnd, int dy) {
    RECT crc;
    GetClientRect(hwnd, &crc);
    int ch = crc.bottom;
    if (g_st.content_h <= ch) {   // 无滚动需求（防御）：复位即返
        if (PtVScrollVisible(hwnd)) PtLayout(hwnd);
        return;
    }
    int max_off = g_st.content_h - ch;
    int new_off = g_st.y_off + dy;
    if (new_off < 0) new_off = 0;
    if (new_off > max_off) new_off = max_off;
    int actual = new_off - g_st.y_off;
    if (!actual) return;
    g_st.y_off = new_off;
    ScrollWindowEx(hwnd, 0, -actual, nullptr, nullptr, 0, nullptr,
                   SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
    // 滚动条位置（SetScrollInfo 不回发 WM_VSCROLL，无递归）
    SCROLLINFO si = { sizeof(si), SIF_POS };
    si.nPos = new_off;
    SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
    // 确定取消被 SW_SCROLLCHILDREN 带走，拉回底部固定位（水平位不动：
    // 基线采集/PtLayout 已按当前宽度落定）
    HWND bok = GetDlgItem(hwnd, IDOK), bcan = GetDlgItem(hwnd, IDCANCEL);
    RECT rb, rc;
    GetWindowRect(bok, &rb);
    MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rb, 2);
    GetWindowRect(bcan, &rc);
    MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
    int y = crc.bottom - Sc(26) - Sc(14);
    SetWindowPos(bok, nullptr, rb.left, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(bcan, nullptr, rc.left, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// U-1（2026-11-25 审查）：Tab / Shift+Tab 把焦点移到可视区外时滚入。
// 可视下界扣掉固定底部的按钮栏（Sc(26)+Sc(14)+底缝）；按钮自身不在滚动
// 内容里、永远可见，跳过。调用时机 = IsDialogMessageW 消化完**键盘**消息
//（Tab 消化在它内部，截不到消息本身），此时焦点已落位。鼠标消息（滚轮 /
// 拖滚动条 / 点击）之后不调：用户刚把页面滚走，焦点控件出了上缘是正常的，
// 再滚回来就成了「滚不下去、一滚就被拽回」（2026-12-11 修）
void PtEnsureFocusedVisible(HWND hwnd) {
    if (!PtVScrollVisible(hwnd)) return;
    HWND f = GetFocus();
    if (!f || !IsChild(hwnd, f)) return;
    int id = GetDlgCtrlID(f);
    if (id == IDOK || id == IDCANCEL) return;
    RECT rc;
    if (!GetWindowRect(f, &rc)) return;
    MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
    // 控件矩形是滚动后的客户坐标（PtLayout / ScrollWindowEx 已减过 y_off），
    // 可视区按内容坐标算——先把控件换回内容坐标再比（2026-12-11 修：原先
    // 两套坐标直接比，焦点控件只要落在「已滚出上缘」那段高度里就被判成滚出
    // 上缘、页面被拉回顶部；滚入时阈值又偏掉一个 y_off，只滚进半截）
    OffsetRect(&rc, 0, g_st.y_off);
    RECT crc;
    GetClientRect(hwnd, &crc);
    int vis_top = g_st.y_off;
    int vis_bottom = g_st.y_off + crc.bottom - Sc(40);   // 按钮栏高 + 底缝
    if (rc.top >= vis_top && rc.bottom <= vis_bottom) return;
    PtScrollBy(hwnd, rc.top < vis_top ? rc.top - vis_top
                                      : rc.bottom - vis_bottom);
}

// ---- IO 状态行文案（方案 §5）----
void PtFillIoStatus(HWND dlg) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    wchar_t text[256];
    plugin.GetIoStatusForDialog(text, 256);
    SetWindowTextW(GetDlgItem(dlg, IDC_IO_STATUS), text);
}

// ---- GPU 引擎区：可用性 + 勾选还原（方案 §4）----
void PtFillEngines(HWND dlg, bool enable) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    GpuScopeConfig scope = plugin.GpuScope();
    for (int i = 0; i < g_st.eng_rows; i++) {
        HWND chk = GetDlgItem(dlg, IDC_ENG_CHK0 + i);
        if (!chk) continue;
        EnableWindow(chk, enable);
        bool on = false;
        for (auto& e : scope.engines)
            if (e == g_st.engtypes[i]) { on = true; break; }
        SendMessageW(chk, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    HWND buttons[] = { GetDlgItem(dlg, IDC_PRESET_ALL), GetDlgItem(dlg, IDC_PRESET_D3D),
                       GetDlgItem(dlg, IDC_PRESET_COMPUTE) };
    for (HWND b : buttons) if (b) EnableWindow(b, enable);
}

void PtPresetEngines(HWND dlg, int preset) {
    // 0=全部（回 all 态：清空多选）1=D3D（engtype 含 3D 的项）2=计算（Compute/Cuda）
    for (int i = 0; i < g_st.eng_rows; i++) {
        HWND chk = GetDlgItem(dlg, IDC_ENG_CHK0 + i);
        if (!chk) continue;
        bool on;
        if (preset == 0) on = false;
        else {
            const std::wstring& e = g_st.engtypes[i];
            if (preset == 1)
                on = (e.find(L"3D") != std::wstring::npos);
            else
                on = (e.find(L"Compute") != std::wstring::npos ||
                      e.find(L"Cuda") != std::wstring::npos);
        }
        SendMessageW(chk, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    }
}

// ---- GPU 显示哪块显卡（多显卡）：填下拉 + 启用态 ----
// 仅单个悬浮窗时启用可改（改的就是那扇窗）；多个悬浮窗时禁用并提示去
// 对应悬浮窗上右键改——每窗各选各的卡，这里说不清改的是哪个窗
void PtFillGpuAdapter(HWND dlg) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    HWND cbo = GetDlgItem(dlg, IDC_GPU_ADAPTER_CBO);
    HWND hint = GetDlgItem(dlg, IDC_GPU_ADAPTER_HINT);
    if (!cbo || !hint) return;
    // 开设置页前同步重枚举：列表是当下系统里的显卡
    g_st.gpu_adapters = plugin.GpuAdapters(true);
    SendMessageW(cbo, CB_RESETCONTENT, 0, 0);
    int n = (int)g_st.gpu_adapters.size();
    if (n > CTopListWindow::kCmdGpuMax) n = CTopListWindow::kCmdGpuMax;
    for (int i = 0; i < n; i++)
        SendMessageW(cbo, CB_ADDSTRING, 0, (LPARAM)g_st.gpu_adapters[i].name.c_str());
    SendMessageW(cbo, CB_ADDSTRING, 0, (LPARAM)TR(L"全部 GPU"));
    // 光标 = 那扇窗当前的键（未设置 / 失效按解析结果）。按活窗数判单窗：
    // 刚关掉的窗要等下一拍才收走，按对象数会数到它
    auto& mgr = WindowManager::Instance();
    int count = mgr.LiveCount();
    int cur = n;                                  // 默认停在「全部 GPU」
    g_st.gpu_sel_orig = kGpuAdapterAll;
    if (auto* w = mgr.OnlyLive()) {
        std::wstring norm;
        int idx = ResolveGpuSelection(g_st.gpu_adapters, w->m_cfg.gpu, &norm);
        if (idx >= 0) cur = idx;
        g_st.gpu_sel_orig = (idx >= 0) ? g_st.gpu_adapters[idx].key
                                       : std::wstring(kGpuAdapterAll);
    }
    SendMessageW(cbo, CB_SETCURSEL, cur, 0);
    // 启用条件：单个悬浮窗 + 硬件显卡 ≥2 块（单卡机器切换没有意义，
    // 悬浮窗上也不显示切换控件）
    g_st.gpu_cbo_enabled = (count == 1 && n >= 2);
    EnableWindow(cbo, g_st.gpu_cbo_enabled);
    const wchar_t* text = L"";
    if (count == 0)
        text = TR(L"打开悬浮窗后可在此切换显卡");
    else if (count > 1)
        text = TR(L"多个悬浮窗时，请在对应悬浮窗上右键切换显卡");
    SetWindowTextW(hint, text);
}

// ---- 布局与控件创建 ----
void PtCreateControls(HWND hwnd) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    PtSettings& st = plugin.m_settings;

    int M = Sc(16);            // 边距
    int GW = Sc(660) - 2 * M;  // 组宽
    int y = Sc(12);

    // ---- 通用 ----
    PtGroup(hwnd, TR(L"通用"), M, y, GW, Sc(92));
    {
        int iy = y + Sc(24);
        PtFont(PtLabel(hwnd, TR(L"刷新间隔"), M + Sc(12), iy + Sc(4), Sc(60), Sc(20)));
        HWND c1 = PtCombo(hwnd, IDC_REFRESH_CBO, M + Sc(80), iy, Sc(110));
        const int rms[] = { 250, 500, 1000, 2000 };
        const wchar_t* rmt[] = { L"0.25 秒", L"0.5 秒", L"1 秒", L"2 秒" };
        for (int i = 0; i < 4; i++) {
            PtCboAdd(hwnd, IDC_REFRESH_CBO, TR(rmt[i]), rms[i]);
            if (st.refresh_ms == rms[i])
                SendMessageW(c1, CB_SETCURSEL, i, 0);
        }
        PtFont(c1);
        PtFont(PtLabel(hwnd, TR(L"默认行数"), M + Sc(210), iy + Sc(4), Sc(60), Sc(20)));
        HWND c2 = PtCombo(hwnd, IDC_TOPN_CBO, M + Sc(280), iy, Sc(80));
        const int tns[] = { 5, 10, 15 };
        for (int i = 0; i < 3; i++) {
            wchar_t t[8];
            swprintf_s(t, 8, L"%d", tns[i]);
            PtCboAdd(hwnd, IDC_TOPN_CBO, t, tns[i]);
            if (st.topn == tns[i]) SendMessageW(c2, CB_SETCURSEL, i, 0);
        }
        PtFont(c2);
        PtFont(PtLabel(hwnd, TR(L"语言"), M + Sc(390), iy + Sc(4), Sc(40), Sc(20)));
        HWND c3 = PtCombo(hwnd, IDC_LANG_CBO, M + Sc(440), iy, Sc(160));
        int auto_at = (int)SendMessageW(c3, CB_ADDSTRING, 0, (LPARAM)TR(L"跟随 TrafficMonitor"));
        SendMessageW(c3, CB_SETITEMDATA, auto_at, 0);
        int cur = 0;
        g_st.langs = I18n::GetLangList();
        for (auto& li : g_st.langs) {
            int at = (int)SendMessageW(c3, CB_ADDSTRING, 0, (LPARAM)li.display_name.c_str());
            SendMessageW(c3, CB_SETITEMDATA, at, (LPARAM) & li);
        }
        // 选中：手动模式精确匹配 BCP-47，否则 auto
        if (st.lang != L"auto") {
            for (size_t i = 0; i < g_st.langs.size(); i++)
                if (g_st.langs[i].bcp47 == st.lang) cur = 1 + (int)i;
        }
        SendMessageW(c3, CB_SETCURSEL, cur, 0);
        PtFont(c3);
    }
    y += Sc(92) + Sc(12);

    // ---- 指标口径 ----
    PtGroup(hwnd, TR(L"指标口径"), M, y, GW, Sc(104));
    {
        int iy = y + Sc(24);
        HWND r1 = CreateWindowW(L"BUTTON", TR(L"内存口径：专用提交"),
            WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP,
            M + Sc(12), iy, Sc(220), Sc(20), hwnd, (HMENU)(INT_PTR)IDC_MEM_PRIVATE, nullptr, nullptr);
        HWND r2 = CreateWindowW(L"BUTTON", TR(L"工作集"),
            WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
            M + Sc(240), iy, Sc(110), Sc(20), hwnd, (HMENU)(INT_PTR)IDC_MEM_WS, nullptr, nullptr);
        SendMessageW(r1, BM_SETCHECK, st.memory_basis == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(r2, BM_SETCHECK, st.memory_basis == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(r1); PtFont(r2);
        int iy2 = iy + Sc(30);
        HWND r3 = CreateWindowW(L"BUTTON", TR(L"显存口径：专用"),
            WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP,
            M + Sc(12), iy2, Sc(220), Sc(20), hwnd, (HMENU)(INT_PTR)IDC_VRAM_DED, nullptr, nullptr);
        HWND r4 = CreateWindowW(L"BUTTON", TR(L"专用+共享"),
            WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
            M + Sc(240), iy2, Sc(110), Sc(20), hwnd, (HMENU)(INT_PTR)IDC_VRAM_SHARED, nullptr, nullptr);
        SendMessageW(r3, BM_SETCHECK, st.vram_basis == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(r4, BM_SETCHECK, st.vram_basis == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(r3); PtFont(r4);
        PtFont(PtLabel(hwnd, TR(L"IO 默认视图"), M + Sc(390), iy2 + Sc(4), Sc(80), Sc(20)));
        HWND c4 = PtCombo(hwnd, IDC_IOVIEW_CBO, M + Sc(470), iy2, Sc(130));
        const wchar_t* iov[] = { L"读+写", L"仅读", L"仅写" };
        for (int i = 0; i < 3; i++) {
            PtCboAdd(hwnd, IDC_IOVIEW_CBO, TR(iov[i]), i);
            if (st.io_view == i) SendMessageW(c4, CB_SETCURSEL, i, 0);
        }
        PtFont(c4);
    }
    y += Sc(104) + Sc(12);

    // ---- GPU（引擎列表动态高度）----
    GpuGrade ggrade = plugin.GpuCollectorGrade();
    // 引擎列表来源（方案 §4）：接缝内部 = 运行中取快照，否则一次性枚举
    if (ggrade != GpuGrade::G3) g_st.engtypes = plugin.EnumerateGpuEnginesForDialog();
    if (g_st.engtypes.size() > 16) g_st.engtypes.resize(16);
    g_st.eng_rows = (int)g_st.engtypes.size();
    int eng_area = std::max(1, g_st.eng_rows) * Sc(20) + (ggrade == GpuGrade::G3 ? Sc(20) : 0);
    // 「显示显卡」一行（多显卡；G3 没有这个维度不建）+ 其下独占一行的提示
    int gpu_row = (ggrade == GpuGrade::G3) ? 0 : Sc(26) + Sc(20);
    int gpu_h = Sc(24) + gpu_row + eng_area + Sc(30);
    PtGroup(hwnd, TR(L"GPU"), M, y, GW, gpu_h);
    {
        int iy = y + Sc(24);
        bool gpu_ok = (ggrade != GpuGrade::G3);
        if (!gpu_ok) {
            // G3：整组灰显 + 原因一行（快照同源文本）。C-7：reason 锁内
            // 拷入缓冲（旧 c_str() 指针在 tick 侧重探测后失效）；C-4：
            // _TRUNCATE 截断语义（超长翻译免疫 failfast）
            wchar_t reason[160];
            wchar_t rbuf[160];
            plugin.GpuGradeReason(rbuf, 160);
            _snwprintf_s(reason, 160, _TRUNCATE, TR(L"GPU 排行不可用：%s"), rbuf);
            HWND rl = PtLabel(hwnd, reason, M + Sc(12), iy, GW - Sc(24), Sc(20));
            PtFont(rl);
        } else {
            // 显示哪块显卡（多显卡）：仅单个悬浮窗时启用可改，多个悬浮窗
            // 时禁用并提示（PtFillGpuAdapter）。提示独占下拉框下面一行——
            // 放在下拉框右边时默认宽度下连中文都放不下（2026-12-11 实测截成
            // 「…右键切」），英文更长；整行宽度够宽，锚点自动判为跟随拉伸
            iy += gpu_row;
            int ay = y + Sc(24);
            PtFont(PtLabel(hwnd, TR(L"显示显卡"), M + Sc(12), ay + Sc(4), Sc(72), Sc(20)));
            HWND gc = PtCombo(hwnd, IDC_GPU_ADAPTER_CBO, M + Sc(90), ay, Sc(300));
            PtFont(gc);
            HWND gh = CreateWindowW(L"STATIC", L"",
                WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                M + Sc(12), ay + Sc(27), GW - Sc(24), Sc(18), hwnd,
                (HMENU)(INT_PTR)IDC_GPU_ADAPTER_HINT, nullptr, nullptr);
            PtFont(gh);
            PtFillGpuAdapter(hwnd);
            for (int i = 0; i < g_st.eng_rows; i++) {
                HWND chk = CreateWindowW(L"BUTTON", g_st.engtypes[i].c_str(),
                    WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                    M + Sc(12), iy, Sc(300), Sc(20), hwnd,
                    (HMENU)(INT_PTR)(IDC_ENG_CHK0 + i), nullptr, nullptr);
                PtFont(chk);
                iy += Sc(20);
            }
            if (ggrade == GpuGrade::G2) {
                // G2 无引擎命名：列表灰显 + 说明（口径为全部节点求和）
                HWND gl = PtLabel(hwnd, TR(L"本系统无引擎类型细分（口径：全部节点求和）"),
                                  M + Sc(12), iy, GW - Sc(24), Sc(20));
                PtFont(gl);
                iy += Sc(20);
            }
            // 预设按钮（右上）
            HWND p1 = CreateWindowW(L"BUTTON", TR(L"全部"),
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                M + GW - Sc(300), y + Sc(24) + gpu_row, Sc(84), Sc(24), hwnd,
                (HMENU)(INT_PTR)IDC_PRESET_ALL, nullptr, nullptr);
            HWND p2 = CreateWindowW(L"BUTTON", TR(L"3D"),
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                M + GW - Sc(210), y + Sc(24) + gpu_row, Sc(84), Sc(24), hwnd,
                (HMENU)(INT_PTR)IDC_PRESET_D3D, nullptr, nullptr);
            HWND p3 = CreateWindowW(L"BUTTON", TR(L"计算"),
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                M + GW - Sc(120), y + Sc(24) + gpu_row, Sc(84), Sc(24), hwnd,
                (HMENU)(INT_PTR)IDC_PRESET_COMPUTE, nullptr, nullptr);
            PtFont(p1); PtFont(p2); PtFont(p3);
            // 口径说明（2026-10-26 用户反馈修正：求和会叠成 100%，改为
            // 每进程取最忙引擎，与任务管理器一致；不再提供截断开关）
            HWND cap = CreateWindowW(L"STATIC", TR(L"口径：每个进程取最忙引擎（与任务管理器一致）"),
                WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                M + Sc(12), y + gpu_h - Sc(28), Sc(380), Sc(20), hwnd,
                nullptr, nullptr, nullptr);
            PtFont(cap);
            PtFillEngines(hwnd, ggrade != GpuGrade::G2);
        }
    }
    y += gpu_h + Sc(12);

    // ---- 磁盘 IO 采集 ----
    // 2026-11-07 用户反馈：状态行原样暴露 A/B/C 档位与 ETW 会话名，用户
    // 看不懂也看不出「这是什么设置」。改法：文案口语化（见
    // GetIoStatusForDialog）+ 板块内补一行口径说明，讲清「统计什么、
    // 什么时候降级、重试干什么」
    PtGroup(hwnd, TR(L"磁盘 IO 采集"), M, y, GW, Sc(72));
    {
        int iy = y + Sc(22);
        HWND stc = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                                 M + Sc(12), iy, GW - Sc(140), Sc(20), hwnd,
                                 (HMENU)(INT_PTR)IDC_IO_STATUS, nullptr, nullptr);
        PtFont(stc);
        HWND rb = CreateWindowW(L"BUTTON", TR(L"重试"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
            M + GW - Sc(110), iy - Sc(4), Sc(84), Sc(24), hwnd,
            (HMENU)(INT_PTR)IDC_IO_RETRY, nullptr, nullptr);
        PtFont(rb);
        HWND cap = CreateWindowW(L"STATIC",
            TR(L"说明：按文件读写精确统计（不含网络）；系统不允许时自动降级为全口径（含网络），点「重试」恢复"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
            M + Sc(12), iy + Sc(26), GW - Sc(24), Sc(20), hwnd,
            nullptr, nullptr, nullptr);
        PtFont(cap);
        PtFillIoStatus(hwnd);
    }
    y += Sc(72) + Sc(12);

    // ---- 日志与诊断（2026-11-08 合并：调试日志开关并入，一个目录入口管全部）----
    PtGroup(hwnd, TR(L"日志与诊断"), M, y, GW, Sc(100));
    {
        int iy = y + Sc(24);
        HWND chk = CreateWindowW(L"BUTTON",
            TR(L"崩溃时自动保存转储（用于定位崩溃原因，推荐开启）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(12), iy, Sc(420), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_CRASHDUMP_CHK, nullptr, nullptr);
        SendMessageW(chk, BM_SETCHECK, st.crash_dumps ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(chk);
        HWND dchk = CreateWindowW(L"BUTTON", TR(L"调试日志"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(12), iy + Sc(24), Sc(420), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_DEBUG_CHK, nullptr, nullptr);
        SendMessageW(dchk, BM_SETCHECK, st.debug_logs ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(dchk);
        wchar_t dbg_dir[MAX_PATH] = L"";
        if (PTM_GetDebugDir(dbg_dir, MAX_PATH) && dbg_dir[0]) {
            HWND pl = CreateWindowW(L"STATIC", dbg_dir,
                WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                M + Sc(110), iy + Sc(52), GW - Sc(230), Sc(20), hwnd,
                nullptr, nullptr, nullptr);
            PtFont(pl);
        }
        HWND plbl = CreateWindowW(L"STATIC", TR(L"记录保存在："),
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            M + Sc(12), iy + Sc(52), Sc(96), Sc(20), hwnd,
            nullptr, nullptr, nullptr);
        PtFont(plbl);
        HWND ob = CreateWindowW(L"BUTTON", TR(L"打开目录"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
            M + GW - Sc(100), iy + Sc(48), Sc(84), Sc(24), hwnd,
            (HMENU)(INT_PTR)IDC_OPENDEBUG_BTN, nullptr, nullptr);
        PtFont(ob);
    }
    y += Sc(100) + Sc(12);

    // ---- 显示（M6 §4.5：出现方式/默认指标/多窗口并排三行）----
    // System 归因开关（2026-11-10 方案①）仅异构机器追加一行（同构机核型
    // 通道不启，开关无意义——CPU 视图 combo 同款零变化原则）。
    // 置顶/穿透（方案②④）恒显两行 + 一行说明（hover 模式灰显提示不适用）
    bool hetero = plugin.CoreClass().heterogeneous;
    PtGroup(hwnd, TR(L"显示"), M, y, GW,
            Sc(88) + (hetero ? Sc(24) : 0) + Sc(72));
    {
        int iy = y + Sc(26);
        PtFont(PtLabel(hwnd, TR(L"出现方式"), M + Sc(12), iy + Sc(4), Sc(60), Sc(20)));
        HWND c8 = PtCombo(hwnd, IDC_POPUPMODE_CBO, M + Sc(80), iy, Sc(110));
        const wchar_t* pms[] = { L"悬停显示", L"常驻显示" };
        for (int i = 0; i < 2; i++) {
            PtCboAdd(hwnd, IDC_POPUPMODE_CBO, TR(pms[i]), i);
            if (st.popup_mode == i) SendMessageW(c8, CB_SETCURSEL, i, 0);
        }
        PtFont(c8);
        PtFont(PtLabel(hwnd, TR(L"默认指标"), M + Sc(220), iy + Sc(4), Sc(60), Sc(20)));
        HWND c9 = PtCombo(hwnd, IDC_DEFMETRIC_CBO, M + Sc(290), iy, Sc(110));
        const int dmk[] = { 0, 1, 2, 5, 6 };   // MetricKind 原值（itemdata）
        const wchar_t* dmt[] = { L"CPU", L"内存", L"磁盘 IO", L"GPU", L"显存" };
        // 核型分列并入 CPU 视图形态自适应（2026-11-09 合并方案）：
        // 「核型」项退役，形态走下方 CPU 视图 combo
        for (int i = 0; i < 5; i++) {
            PtCboAdd(hwnd, IDC_DEFMETRIC_CBO, TR(dmt[i]), dmk[i]);
            if (st.default_metric == dmk[i]) SendMessageW(c9, CB_SETCURSEL, i, 0);
        }
        PtFont(c9);
        // CPU 视图形态（合并方案 D1）：核型分列（默认）/仅总量，仅异构
        // 机器创建——同构机形态恒纯总量且无数据，选项整行缺席（零变化
        // 原则）；保存路径按控件存在性判定，缺席不覆写
        if (plugin.CoreClass().heterogeneous) {
            PtFont(PtLabel(hwnd, TR(L"CPU 视图"), M + Sc(430), iy + Sc(4),
                           Sc(60), Sc(20)));
            HWND cv = PtCombo(hwnd, IDC_CPUVIEW_CBO, M + Sc(500), iy, Sc(110));
            const int cvv[] = { 1, 0 };   // itemdata = PtSettings.cpu_view 值
            const wchar_t* cvt[] = { L"核型分列", L"仅总量" };
            for (int i = 0; i < 2; i++) {
                PtCboAdd(hwnd, IDC_CPUVIEW_CBO, TR(cvt[i]), cvv[i]);
                if (st.cpu_view == cvv[i]) SendMessageW(cv, CB_SETCURSEL, i, 0);
            }
            PtFont(cv);
        }
        HWND mw = CreateWindowW(L"BUTTON",
            TR(L"多窗口并排（每窗固定指标，增删走右键菜单）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(12), iy + Sc(34), Sc(420), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_MULTIWINDOW_CHK, nullptr, nullptr);
        SendMessageW(mw, BM_SETCHECK, st.multi_window ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(mw);
        // System 归因（方案①）：仅异构机器创建（核型通道存在才有意义）；
        // 保存路径按控件存在性判定，同构机缺席不覆写
        if (hetero) {
            HWND ss = CreateWindowW(L"BUTTON",
                TR(L"核型视图归因 System 进程（P/E 账含内核线程时间）"),
                WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                M + Sc(12), iy + Sc(58), Sc(420), Sc(20), hwnd,
                (HMENU)(INT_PTR)IDC_SHOWSYS_CHK, nullptr, nullptr);
            SendMessageW(ss, BM_SETCHECK,
                         st.show_system_procs ? BST_CHECKED : BST_UNCHECKED, 0);
            PtFont(ss);
        }
        // 常驻悬浮窗置顶 / 鼠标穿透（2026-11-10 方案②④）：仅常驻/pin 态
        // 生效（hover 弹窗恒置顶且穿透对弹窗无意义）——hover 模式下两项
        // 灰显提示当前形态不适用，键值保留（切回常驻即生效）。穿透自锁
        // 特性如实入文案：开启后悬浮窗收不到任何鼠标输入，取消唯一入口
        // = 本设置面板（D4=A）
        int ct_y = iy + Sc(58) + (hetero ? Sc(24) : 0);
        HWND tchk = CreateWindowW(L"BUTTON", TR(L"常驻悬浮窗置顶"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(12), ct_y, Sc(300), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_TOPMOST_CHK, nullptr, nullptr);
        SendMessageW(tchk, BM_SETCHECK,
                     st.popup_topmost ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(tchk);
        HWND cchk = CreateWindowW(L"BUTTON",
            TR(L"鼠标穿透（开启后悬浮窗不再响应鼠标，关闭需回此设置）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(12), ct_y + Sc(24), Sc(440), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_CLICKTHRU_CHK, nullptr, nullptr);
        SendMessageW(cchk, BM_SETCHECK,
                     st.popup_click_through ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(cchk);
        HWND cth = PtLabel(hwnd,
            TR(L"（仅常驻/固定显示生效；置顶关闭时窗口贴桌面层；悬停弹出恒置顶）"),
            M + Sc(12), ct_y + Sc(48), GW - Sc(24), Sc(20));
        PtFont(cth);
        if (st.popup_mode == 0) {
            EnableWindow(tchk, FALSE);   // hover 模式：当前形态不适用
            EnableWindow(cchk, FALSE);
        }
    }
    y += Sc(88) + (hetero ? Sc(24) : 0) + Sc(72) + Sc(12);

    // ---- 窗口与外观 ----
    PtGroup(hwnd, TR(L"窗口与外观"), M, y, GW, Sc(88));
    {
        int iy = y + Sc(24);
        PtFont(PtLabel(hwnd, TR(L"效果"), M + Sc(12), iy + Sc(4), Sc(40), Sc(20)));
        HWND c5 = PtCombo(hwnd, IDC_EFFECT_CBO, M + Sc(60), iy, Sc(110));
        // 低系统（<Win10 1703，SWCA 磨砂不渲染）给亚克力/模糊两项加需求
        // 标注——仍可选择，预览与保存处统一降级透明档（PNM 同款）
        bool blur_ok = PTM_IsAccentBlurSupported();
        const wchar_t* effs[] = {
            blur_ok ? L"亚克力" : L"亚克力（需 Win10 1703+）",
            L"透明",
            blur_ok ? L"模糊" : L"模糊（需 Win10 1703+）",
            L"不透明",
        };
        for (int i = 0; i < 4; i++) {
            PtCboAdd(hwnd, IDC_EFFECT_CBO, TR(effs[i]), i);
            if (st.popup_effect == i) SendMessageW(c5, CB_SETCURSEL, i, 0);
        }
        PtFont(c5);
        HWND olbl = PtLabel(hwnd, TR(L"不透明度"), M + Sc(190), iy + Sc(4), Sc(56), Sc(20));
        SetWindowLongPtrW(olbl, GWL_ID, IDC_OPACITY_LBL);   // 不透明档随滑条置灰
        HWND trk = CreateWindowW(TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP,
            M + Sc(250), iy - Sc(2), Sc(160), Sc(26), hwnd,
            (HMENU)(INT_PTR)IDC_OPACITY_TRK, nullptr, nullptr);
        SendMessageW(trk, TBM_SETRANGE, TRUE, MAKELPARAM(10, 100));
        SendMessageW(trk, TBM_SETPOS, TRUE, st.popup_opacity);
        PtFont(trk);
        wchar_t ov[8];
        swprintf_s(ov, 8, L"%d%%", st.popup_opacity);
        HWND ovl = CreateWindowW(L"STATIC", ov, WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                                 M + Sc(416), iy + Sc(4), Sc(44), Sc(20), hwnd,
                                 (HMENU)(INT_PTR)IDC_OPACITY_VAL, nullptr, nullptr);
        PtFont(ovl);
        PtFont(PtLabel(hwnd, TR(L"颜色模式"), M + Sc(470), iy + Sc(4), Sc(56), Sc(20)));
        HWND c6 = PtCombo(hwnd, IDC_COLOR_CBO, M + GW - Sc(100), iy, Sc(100));
        const wchar_t* cols[] = { L"自动", L"深色", L"浅色" };
        for (int i = 0; i < 3; i++) {
            PtCboAdd(hwnd, IDC_COLOR_CBO, TR(cols[i]), i);
            if (st.color_mode == i) SendMessageW(c6, CB_SETCURSEL, i, 0);
        }
        PtFont(c6);
        int iy2 = iy + Sc(34);
        // 停靠边已随 dock_manager 移除（M6 §4.4）；传感器摘要挪头部条
        HWND s1 = CreateWindowW(L"BUTTON", TR(L"标题栏显示温度/频率（来自 TrafficMonitor）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
            M + Sc(190), iy2, Sc(340), Sc(20), hwnd,
            (HMENU)(INT_PTR)IDC_SENSOR_CHK, nullptr, nullptr);
        SendMessageW(s1, BM_SETCHECK, st.sensor_summary ? BST_CHECKED : BST_UNCHECKED, 0);
        PtFont(s1);
    }
    y += Sc(88) + Sc(16);

    // 初始滑条行状态：不透明档无浓度概念，整行置灰（PNM 同款）
    PtUpdateOpacityEnabled(hwnd, st.popup_effect);

    // ---- 确定 / 取消 ----
    HWND bok = CreateWindowW(L"BUTTON", TR(L"确定"),
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
        M + GW - Sc(190), y, Sc(84), Sc(26), hwnd, (HMENU)IDOK, nullptr, nullptr);
    HWND bcan = CreateWindowW(L"BUTTON", TR(L"取消"),
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
        M + GW - Sc(96), y, Sc(84), Sc(26), hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
    PtFont(bok); PtFont(bcan);
}

// ---- 外观即时预览（效果/不透明度/颜色：控件态 → 全部窗口，方案 §3）----
void PtPreviewAppearance(HWND hwnd) {
    int effect = PtCboSel(hwnd, IDC_EFFECT_CBO);
    if (effect >= 0) {
        int clamped = PtClampEffectForOS(effect);
        if (clamped != effect)   // 低系统降级：下拉同步跳到透明档，让降级可见（PNM 同款）
            SendMessageW(GetDlgItem(hwnd, IDC_EFFECT_CBO), CB_SETCURSEL, clamped, 0);
        effect = clamped;
    }
    int color = PtCboSel(hwnd, IDC_COLOR_CBO);
    int opacity = (int)SendMessageW(GetDlgItem(hwnd, IDC_OPACITY_TRK), TBM_GETPOS, 0, 0);
    if (effect < 0) effect = g_st.snap_effect;
    if (color < 0) color = g_st.snap_color_mode;
    if (opacity < 10) opacity = g_st.snap_opacity;
    // 不透明档：滑条行置灰 + 预览收起（无浓度可预览，PNM 同款）
    PtUpdateOpacityEnabled(hwnd, effect);
    if (effect == 3) {
        if (g_preview) PtPreviewHide();
        PtApplyAppearanceToAll(color, effect, opacity);   // 真窗口照常热切
        return;
    }
    if (WindowManager::Instance().GroupVisible()) {
        PtApplyAppearanceToAll(color, effect, opacity);
        if (g_preview) PtPreviewHide();   // 真窗口接管反馈，预览实例退场
    } else {
        PtPreviewEnsure(hwnd, color, effect, opacity);   // hover 隐藏期：预览反馈
    }
}

// ---- 确定：写回 + 生效管线（方案 §6）----
void PtOnOk(HWND hwnd) {
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    PtSettings& st = plugin.m_settings;
    int old_refresh = st.refresh_ms;
    std::wstring old_lang = st.lang;
    GpuScopeConfig old_scope = plugin.GpuScope();
    bool old_topmost = st.popup_topmost;          // 方案②④：变化才走生效链
    bool old_click_through = st.popup_click_through;

    int rms = PtCboSel(hwnd, IDC_REFRESH_CBO);
    HWND rc = GetDlgItem(hwnd, IDC_REFRESH_CBO);
    if (rms >= 0) st.refresh_ms = (int)SendMessageW(rc, CB_GETITEMDATA, rms, 0);
    int tns = PtCboSel(hwnd, IDC_TOPN_CBO);
    HWND tc = GetDlgItem(hwnd, IDC_TOPN_CBO);
    if (tns >= 0) st.topn = (int)SendMessageW(tc, CB_GETITEMDATA, tns, 0);
    int li = PtCboSel(hwnd, IDC_LANG_CBO);
    if (li >= 0) {
        if (li == 0) st.lang = L"auto";
        else {
            LPARAM pd = SendMessageW(GetDlgItem(hwnd, IDC_LANG_CBO), CB_GETITEMDATA, li, 0);
            if (pd) st.lang = ((I18n::LangInfo*)pd)->bcp47;
        }
    }
    st.memory_basis = (SendMessageW(GetDlgItem(hwnd, IDC_MEM_WS), BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    st.vram_basis = (SendMessageW(GetDlgItem(hwnd, IDC_VRAM_SHARED), BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    int iov = PtCboSel(hwnd, IDC_IOVIEW_CBO);
    if (iov >= 0) st.io_view = iov;
    // M6 显示三行：出现方式 / 默认指标 / 多窗口并排
    int pms = PtCboSel(hwnd, IDC_POPUPMODE_CBO);
    if (pms >= 0) st.popup_mode = pms;
    int dmi = PtCboSel(hwnd, IDC_DEFMETRIC_CBO);
    if (dmi >= 0) {
        LPARAM dm = SendMessageW(GetDlgItem(hwnd, IDC_DEFMETRIC_CBO),
                                 CB_GETITEMDATA, dmi, 0);
        if (dm) st.default_metric = (int)dm;
    }
    // CPU 视图形态（合并方案 D1）：同构机不创建控件（GetDlgItem=NULL 时
    // CB_GETCURSEL 也返 0，必须先判存在再读——缺席不覆写存量值）
    if (IsWindow(GetDlgItem(hwnd, IDC_CPUVIEW_CBO))) {
        int cvi = PtCboSel(hwnd, IDC_CPUVIEW_CBO);
        if (cvi >= 0) {
            LPARAM cvv = SendMessageW(GetDlgItem(hwnd, IDC_CPUVIEW_CBO),
                                      CB_GETITEMDATA, cvi, 0);
            st.cpu_view = (int)cvv;   // itemdata 即 0/1，无选中返 CB_ERR=-1 不进
        }
    }
    st.multi_window = SendMessageW(GetDlgItem(hwnd, IDC_MULTIWINDOW_CHK),
                                   BM_GETCHECK, 0, 0) == BST_CHECKED;
    // System 归因（方案①）：同构机控件缺席不覆写（IsWindow 判定，
    // cpu_view combo 同款）
    if (IsWindow(GetDlgItem(hwnd, IDC_SHOWSYS_CHK))) {
        st.show_system_procs =
            SendMessageW(GetDlgItem(hwnd, IDC_SHOWSYS_CHK),
                         BM_GETCHECK, 0, 0) == BST_CHECKED;
    }
    // 置顶/穿透（方案②④）：hover 模式灰显但值照存（模态打开期间模式
    // 不变；灰显只是「当前形态不生效」提示，切回常驻即生效）
    st.popup_topmost = SendMessageW(GetDlgItem(hwnd, IDC_TOPMOST_CHK),
                                    BM_GETCHECK, 0, 0) == BST_CHECKED;
    st.popup_click_through = SendMessageW(GetDlgItem(hwnd, IDC_CLICKTHRU_CHK),
                                          BM_GETCHECK, 0, 0) == BST_CHECKED;
    st.sensor_summary = SendMessageW(GetDlgItem(hwnd, IDC_SENSOR_CHK), BM_GETCHECK, 0, 0) == BST_CHECKED;
    st.debug_logs = SendMessageW(GetDlgItem(hwnd, IDC_DEBUG_CHK), BM_GETCHECK, 0, 0) == BST_CHECKED;
    // 崩溃转储开关：读回 + 即时生效（旗标/WER 注册当场翻转，不等重启）；
    // 传父窗——登记是我们的却删不掉（非提权写不了 HKLM）时在此弹提示
    st.crash_dumps = SendMessageW(GetDlgItem(hwnd, IDC_CRASHDUMP_CHK), BM_GETCHECK, 0, 0) == BST_CHECKED;
    plugin.SetCrashDumps(st.crash_dumps, hwnd);
    int eff = PtCboSel(hwnd, IDC_EFFECT_CBO);
    if (eff >= 0) st.popup_effect = PtClampEffectForOS(eff);   // 低系统存档降级透明档
    int col = PtCboSel(hwnd, IDC_COLOR_CBO);
    if (col >= 0) st.color_mode = col;
    int opa = (int)SendMessageW(GetDlgItem(hwnd, IDC_OPACITY_TRK), TBM_GETPOS, 0, 0);
    if (opa >= 10) st.popup_opacity = opa;
    st.Clamp();

    // GPU scope：勾选集 → gpu_engines（空集回 all，方案 §4）
    GpuScopeConfig scope = st.GpuScope();
    scope.vram_with_shared = (st.vram_basis == 1);
    {
        std::vector<std::wstring> sel;
        for (int i = 0; i < g_st.eng_rows; i++) {
            if (SendMessageW(GetDlgItem(hwnd, IDC_ENG_CHK0 + i), BM_GETCHECK, 0, 0) == BST_CHECKED)
                sel.push_back(g_st.engtypes[i]);
        }
        if (sel.empty()) {
            scope.all_engines = true;
            scope.engines.clear();
        } else {
            scope.all_engines = false;
            scope.engines = sel;
        }
    }

    // 生效管线：口径 → 窗口形态（M6）→ 定时器 → 语言 → 立即落盘
    plugin.ApplySettingsToCollectors();
    plugin.ApplyWindowMode();   // popup_mode/multi_window/default_metric 生效
    // 显示哪块显卡（仅单窗时下拉启用）：选中项变了 → 应用到那扇窗。
    // 放在 ApplyWindowMode 之后——多窗收敛只动第 2 扇起的窗，单窗那扇不变
    if (g_st.gpu_cbo_enabled && IsWindow(GetDlgItem(hwnd, IDC_GPU_ADAPTER_CBO))) {
        int gcur = PtCboSel(hwnd, IDC_GPU_ADAPTER_CBO);
        int gn = (int)g_st.gpu_adapters.size();
        if (gcur >= 0) {
            std::wstring gkey = (gcur < gn) ? g_st.gpu_adapters[gcur].key
                                            : std::wstring(kGpuAdapterAll);
            if (gkey != g_st.gpu_sel_orig) plugin.ApplyWindowGpu(gkey);
        }
    }
    // 置顶切换链（方案② §3.4，右键 365 同款）：放 ApplyWindowMode 之后
    // ——出现方式若同时改到常驻，ShowGroupAt 首显已按新键落层，此处幂等
    if (st.popup_topmost != old_topmost) plugin.ApplyTopmostChange();
    // 穿透（方案④ §4.2）：逐窗即时应用；hover 态不穿透（判定在调用点，
    // 与 ShowAt 首显兜底同源）
    if (st.popup_click_through != old_click_through) {
        bool ct_on = st.popup_click_through && plugin.GroupDraggable();
        WindowManager::Instance().ForEach([ct_on](CTopListWindow& w, int) {
            w.ApplyClickThrough(ct_on);
        });
    }
    if (!(scope == old_scope)) plugin.ApplyGpuScope(scope);
    if (st.refresh_ms != old_refresh) plugin.RestartRefreshTimer();
    EtwFileCollector::SetDebugLogs(st.debug_logs);
    if (st.lang != old_lang) plugin.ApplyLanguageNow();
    plugin.SaveWindowConfigsNow();   // 设置面改动低频：立即落盘不等节流
                                       //（ApplyWindowMode 内已置 dirty）
    g_st.changed = true;
    DestroyWindow(hwnd);
}

// ---- 取消：外观三项还原打开时快照（方案 §6 定案）----
void PtOnCancel(HWND hwnd) {
    PtApplyAppearanceToAll(g_st.snap_color_mode, g_st.snap_effect, g_st.snap_opacity);
    // 置顶/穿透还原打开时快照（2026-11-10 方案②④，外观三项同款模式；
    // checkbox 无即时预览，正常路径值未动 = no-op，防御性还原位）
    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    if (plugin.m_settings.popup_topmost != g_st.snap_popup_topmost) {
        plugin.m_settings.popup_topmost = g_st.snap_popup_topmost;
        plugin.ApplyTopmostChange();
    }
    if (plugin.m_settings.popup_click_through != g_st.snap_popup_click_through) {
        plugin.m_settings.popup_click_through = g_st.snap_popup_click_through;
        bool ct_on = plugin.m_settings.popup_click_through
                     && plugin.GroupDraggable();
        WindowManager::Instance().ForEach([ct_on](CTopListWindow& w, int) {
            w.ApplyClickThrough(ct_on);
        });
    }
    DestroyWindow(hwnd);
}

LRESULT CALLBACK PtOptionsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        PtCreateControls(hwnd);
        PtCollectItems(hwnd);   // 基线与锚点采集（issue #2 滚动/重排的地基）
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        int code = HIWORD(wp);
        if (id == IDOK) { PtOnOk(hwnd); return 0; }
        if (id == IDCANCEL) { PtOnCancel(hwnd); return 0; }
        if (id == IDC_IO_RETRY) {
            // C-1/P-3 治本（2026-11-10 审查）：重试请求投递 tick 线程执行
            //（RetryFileIoSession 内部置位 + Kick 立即补拍），UI 即刻返回
            // 显示「重试中…」——Start 全程（收尸 join ≤3s + 会话接管 +
            // 档位等待 ≤1s）不再冻结设置页。500ms 轮询刷新状态行，档位
            // 变化自动上屏（√ 精确 / △ 降级+原因），12s 上限停轮询
            //（重试最坏 ~5s，含余量；对话框销毁 timer 随窗自动回收）
            CProcessTopPlugin::Instance().RetryFileIoSession();
            SetWindowTextW(GetDlgItem(hwnd, IDC_IO_STATUS), TR(L"重试中…"));
            g_st.retry_tick = GetTickCount64();
            SetTimer(hwnd, 4, 500, nullptr);
            return 0;
        }
        if (id == IDC_OPENDEBUG_BTN) {
            // 日志查看入口：资源管理器打开 debug 目录（etw_file.log /
            // crash.log / werdumps 都在这里），选中方便用户定位
            wchar_t dbg_dir[MAX_PATH] = L"";
            if (PTM_GetDebugDir(dbg_dir, MAX_PATH) && dbg_dir[0])
                ShellExecuteW(hwnd, L"open", dbg_dir, nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == IDC_PRESET_ALL || id == IDC_PRESET_D3D || id == IDC_PRESET_COMPUTE) {
            PtPresetEngines(hwnd, id - IDC_PRESET_ALL);
            return 0;
        }
        // 效果/颜色 combo：即时预览
        if ((id == IDC_EFFECT_CBO || id == IDC_COLOR_CBO) && code == CBN_SELCHANGE) {
            PtPreviewAppearance(hwnd);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_TIMER:
        // IO 重试结果轮询（C-1/P-3）：状态行 500ms 刷新，12s 上限即停
        if (wp == 4) {
            PtFillIoStatus(hwnd);
            if (GetTickCount64() - g_st.retry_tick >= 12000)
                KillTimer(hwnd, 4);
        }
        return 0;
    case WM_HSCROLL: {
        if ((HWND)lp == GetDlgItem(hwnd, IDC_OPACITY_TRK)) {
            int v = (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0);
            wchar_t ov[8];
            swprintf_s(ov, 8, L"%d%%", v);
            SetWindowTextW(GetDlgItem(hwnd, IDC_OPACITY_VAL), ov);
            PtPreviewAppearance(hwnd);
        }
        return 0;
    }
    case WM_VSCROLL: {
        // 拖滚动条/点击箭头与滑槽（issue #2 方案 A）
        int dy = 0;
        RECT crc;
        GetClientRect(hwnd, &crc);
        switch (LOWORD(wp)) {
        case SB_LINEUP: dy = -Sc(20); break;
        case SB_LINEDOWN: dy = Sc(20); break;
        case SB_PAGEUP: dy = -(crc.bottom - Sc(60)); break;
        case SB_PAGEDOWN: dy = crc.bottom - Sc(60); break;
        case SB_THUMBTRACK: {
            SCROLLINFO si = { sizeof(si), SIF_TRACKPOS };
            if (GetScrollInfo(hwnd, SB_VERT, &si)) {
                int new_off = si.nTrackPos;
                if (new_off < 0) new_off = 0;
                dy = new_off - g_st.y_off;
            }
            break;
        }
        default: break;
        }
        if (dy) PtScrollBy(hwnd, dy);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        // 滚轮一档滚三行（combo 焦点截胡见模态循环——comctl 会自翻选中项）。
        // U-2（2026-11-25 审查）：高分辨率滚轮/触控板一条 WM_MOUSEWHEEL 的
        // delta 可小于 WHEEL_DELTA——按实际幅值换算步长，不足一档的余量
        // 累加（旧实现每条消息固定滚 60px，触控板轻扫连发小幅消息滚过头）
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        g_st.wheel_carry += delta;
        int steps = g_st.wheel_carry / WHEEL_DELTA;   // 向零取整：正负各自成档
        g_st.wheel_carry -= steps * WHEEL_DELTA;
        if (steps) PtScrollBy(hwnd, -steps * Sc(60));
        return 0;
    }
    case WM_SIZE:
        PtLayout(hwnd);   // 拖拽缩放/滚动条显隐切换：锚点重排 + 滚动参数更新
        return 0;
    case WM_GETMINMAXINFO: {
        // 最小尺寸钳（方案 D）：宽=内容宽+滚动条补偿（不换行设计，只能拉
        // 大不能压窄；内容按锚点弹性拉伸，拉大不留白）；高=约两个半组
        //（再小滚动操作本身失去意义）
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        RECT r = { 0, 0, Sc(680), Sc(420) };
        AdjustWindowRectEx(&r,
                           (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE),
                           FALSE, (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        mmi->ptMinTrackSize.x = r.right - r.left;
        mmi->ptMinTrackSize.y = r.bottom - r.top;
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_RETURN) { PtOnOk(hwnd); return 0; }
        if (wp == VK_ESCAPE) { PtOnCancel(hwnd); return 0; }
        // PgUp/PgDn 滚一页（焦点控件不消费键盘导航键，模态循环截胡投来）
        if (wp == VK_PRIOR || wp == VK_NEXT) {
            RECT crc;
            GetClientRect(hwnd, &crc);
            PtScrollBy(hwnd, (wp == VK_PRIOR ? -1 : 1) * (crc.bottom - Sc(60)));
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_CLOSE:
        PtOnCancel(hwnd);
        return 0;
    case WM_DESTROY:
        PtPreviewHide();   // 预览实例随对话框销毁（OK/取消/ESC/关闭全路径）
        if (g_st.font) { DeleteObject(g_st.font); g_st.font = nullptr; }
        if (g_st.font_title) { DeleteObject(g_st.font_title); g_st.font_title = nullptr; }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

ITMPlugin::OptionReturn PtShowOptionsDialog(HWND hParent) {
    // 防重入（2026-11-10 方案 §3.3）：g_st 是全局单例状态，函数开头会整体
    // 清空——两个实例并存（TM 菜单路径 × 右键直达路径交叉）会互相毁掉
    // 未保存状态且双层模态循环嵌套。已开实例 → 拉起前台即返回
    HWND existing = FindWindowW(L"ProcessTopMonitorOptionsDlg", nullptr);
    if (existing) {
        ShowWindow(existing, SW_SHOWNORMAL);
        SetForegroundWindow(existing);
        return ITMPlugin::OR_OPTION_UNCHANGED;
    }
    static bool registered = false;
    if (!registered) {
        // trackbar 属 comctl32 通用控件，首用前显式注册（幂等）
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_WIN95_CLASSES };
        InitCommonControlsEx(&icc);
        WNDCLASSW wc = {};
        wc.lpfnWndProc = PtOptionsWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ProcessTopMonitorOptionsDlg";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        RegisterClassW(&wc);
        registered = true;
    }

    CProcessTopPlugin& plugin = CProcessTopPlugin::Instance();
    g_st = PtDlgState{};
    g_st.snap_color_mode = plugin.m_settings.color_mode;
    g_st.snap_effect = plugin.m_settings.popup_effect;
    g_st.snap_opacity = plugin.m_settings.popup_opacity;
    g_st.snap_popup_topmost = plugin.m_settings.popup_topmost;
    g_st.snap_popup_click_through = plugin.m_settings.popup_click_through;

    // DPI：屏幕 DC 口径（96 基准）；布局常量全部经 Sc() 缩放
    HDC sdc = GetDC(nullptr);
    g_st.dpi = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, sdc);
    if (g_st.dpi < 1.0f || g_st.dpi > 3.0f) g_st.dpi = 1.0f;

    // 字体：lfMessageFont 全控件统一（WM_CREATE 前建好）
    NONCLIENTMETRICSW ncm = { sizeof(ncm) };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g_st.font = CreateFontIndirectW(&ncm.lfMessageFont);
    // 组框标题字体：微软雅黑 13px，随 DPI 缩放（96 基准，与其他控件 9pt
    // 正文拉开层级；找不到雅黑时系统自动 fallback 近似字体）
    g_st.font_title = CreateFontW(-(int)(13 * g_st.dpi + 0.5f), 0, 0, 0, FW_NORMAL,
                                  FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                  L"Microsoft YaHei UI");

    int dlg_w = Sc(660), dlg_h = Sc(700);
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"ProcessTopMonitorOptionsDlg",
        TR(L"插件设置"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,   // 可拖拽缩放（issue #2 方案 D）
        0, 0, dlg_w, dlg_h,
        hParent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) {
        if (g_st.font) DeleteObject(g_st.font);
        if (g_st.font_title) DeleteObject(g_st.font_title);
        return ITMPlugin::OR_OPTION_NOT_PROVIDED;
    }

    // 高度自适应：引擎行数动态 → 按控件实际底缘重设（±Sc 余量）；
    // 超目标屏工作区时 clamp 到工作区（issue #2 方案 A：超高不再出屏，
    // 内容改走垂直滚动，确定/取消固定底部）。clamp 生效 = 滚动条将出现，
    // 窗口宽补 Sc(20)：滚动条吃掉 ~17 逻辑客户宽，组框右缘不被压
    {
        HWND last = GetDlgItem(hwnd, IDOK);
        if (last) {
            RECT rc;
            GetWindowRect(last, &rc);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
            int need_client = rc.bottom + Sc(14);   // 理想客户高（与旧公式同源）
            DWORD style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
            DWORD ex = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            RECT adj = { 0, 0, dlg_w, need_client };
            AdjustWindowRectEx(&adj, style, FALSE, ex);
            int win_w = adj.right - adj.left;
            int win_h = adj.bottom - adj.top;
            bool clamped = false;
            HMONITOR mon = MonitorFromWindow(hParent ? hParent : hwnd,
                                             MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi = { sizeof(mi) };
            if (GetMonitorInfoW(mon, &mi)) {
                int wa_h = mi.rcWork.bottom - mi.rcWork.top;
                if (win_h > wa_h) { win_h = wa_h; clamped = true; }
            }
            if (clamped) {
                RECT wadj = { 0, 0, dlg_w + Sc(20), need_client };
                AdjustWindowRectEx(&wadj, style, FALSE, ex);
                win_w = wadj.right - wadj.left;
            }
            SetWindowPos(hwnd, nullptr, 0, 0, win_w, win_h,
                         SWP_NOMOVE | SWP_NOZORDER);   // 触发 WM_SIZE→PtLayout
        }
    }

    // 父窗工作区 clamp 居中（PNM 同款：父窗在屏幕角落也不出屏）
    if (hParent) {
        RECT rcParent, rcDlg;
        GetWindowRect(hParent, &rcParent);
        GetWindowRect(hwnd, &rcDlg);
        int w = rcDlg.right - rcDlg.left, h = rcDlg.bottom - rcDlg.top;
        int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
        int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;
        HMONITOR hMon = MonitorFromWindow(hParent, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi)) {
            const RECT& wa = mi.rcWork;
            if (x > wa.right - w) x = wa.right - w;
            if (y > wa.bottom - h) y = wa.bottom - h;
            if (x < wa.left) x = wa.left;
            if (y < wa.top) y = wa.top;
        }
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    // 模态循环（PNM 同款）+ 输入截胡（issue #2 滚动配套）：
    // ① 滚轮默认路由到焦点控件——焦点在 combo 上时 comctl 会自翻选中项
    //   （把「刷新间隔」滚成别的值），下拉未展开时改投主窗走页面滚动；
    //   展开中的下拉是独立 popup 窗口，IsChild 为 FALSE 不进分支（归列表）
    // ② PgUp/PgDn 键盘消息发给焦点控件，主窗收不到——改投主窗滚一页
    HWND hPar = hParent;
    if (hPar) EnableWindow(hPar, FALSE);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsWindow(hwnd)) break;
        bool redirected = false;
        if (IsChild(hwnd, msg.hwnd)) {
            if (msg.message == WM_MOUSEWHEEL) {
                HWND f = GetFocus();
                bool combo_open = f && SendMessageW(f, CB_GETDROPPEDSTATE, 0, 0) != 0;
                if (!combo_open) { msg.hwnd = hwnd; redirected = true; }
            } else if (msg.message == WM_KEYDOWN &&
                       (msg.wParam == VK_PRIOR || msg.wParam == VK_NEXT)) {
                msg.hwnd = hwnd;
                redirected = true;
            }
        }
        if (redirected) {
            // 截胡消息不走 IsDialogMessage（防它把 PgUp 当导航键消化掉）
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else if (IsDialogMessageW(hwnd, &msg)) {
            // U-1（2026-11-25 审查）：Tab/Shift+Tab 的导航消化在这里——
            // 焦点可能已落到可视区外（滚出上缘 / 被底部按钮栏盖住），滚回。
            // 只认键盘消息：IsDialogMessageW 对滚轮、WM_VSCROLL 等一样返回
            // TRUE，原先每条都跟一次「焦点滚入」，用户一滚页面就被拽回焦点
            // 控件处（2026-12-11 修）
            if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN)
                PtEnsureFocusedVisible(hwnd);
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (hPar) {
        EnableWindow(hPar, TRUE);
        SetForegroundWindow(hPar);
    }
    return g_st.changed ? ITMPlugin::OR_OPTION_CHANGED : ITMPlugin::OR_OPTION_UNCHANGED;
}

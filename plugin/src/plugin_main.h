#pragma once
#include <windows.h>
#include "PluginInterface.h"
#include "metrics_collector.h"
#include "etw_file_collector.h"
#include "core_class_mapper.h"
#include "top_aggregator.h"
#include "top_list_window.h"
#include "window_manager.h"
#include "settings.h"
#include "i18n.h"
#include <atomic>
#include <memory>
#include <mutex>

// 任务栏 item：CPU Top1 进程名 + 占用（方案 §1.1.5，PNM CProcessNetItem 缩编）
// 自绘两段式：进程名左对齐 + 占用右对齐，点击切换排行悬浮窗显隐
class CTopItem : public IPluginItem {
public:
    int OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) override;
    const wchar_t* GetItemName() const override;
    const wchar_t* GetItemId() const override;
    const wchar_t* GetItemLableText() const override;
    const wchar_t* GetItemValueText() const override;
    const wchar_t* GetItemValueSampleText() const override;

    bool IsCustomDraw() const override { return true; }
    int GetItemWidth() const override;
    int GetItemWidthEx(void* hDC) const override;
    void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) override;

    // tick 线程写（m_data_lock 内背板 + release 翻转），TM 主线程读
    //（acquire 取前台板）。C-6 治本（2026-11-10 审查）：旧单缓冲
    // 「tick 锁内写 / TM 主线程无锁读」有 null 终止竞争窗口（撕裂
    // 显示，理论越界读）——双缓冲序列号归零，手法同 CProcessTopPlugin
    // tooltip 的 TipWriteBuf/PublishTooltip。前台指针在下一次发布
    //（≥250ms 后）前持续有效，宿主当帧消费契约不变
    static wchar_t s_top_name[2][48];
    static wchar_t s_top_value[2][32];
    static std::atomic<int> s_top_cur;   // 当前前台板下标（0/1）
    static bool s_show_item;      // master switch（M1 恒 true，留 schema 位）
    static COLORREF s_value_color;
    static bool s_has_value_color;
};

class CProcessTopPlugin : public ITMPlugin {
public:
    CProcessTopPlugin();
    static CProcessTopPlugin& Instance();

    IPluginItem* GetItem(int index) override;
    void DataRequired() override;
    const wchar_t* GetInfo(PluginInfoIndex index) override;
    const wchar_t* GetTooltipInfo() override;
    OptionReturn ShowOptionsDialog(void* hParent) override;
    void OnInitialize(ITrafficMonitor* pApp) override;
    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override;
    void OnMonitorInfo(const MonitorInfo& monitor_info) override;
    ~CProcessTopPlugin();

    // DllMain DLL_PROCESS_DETACH: stop the timer + ETW consumer thread
    // before unload (private members; this wrapper is the public seam).
    // free_library = (reserved == NULL)。X-3 注释治本（2026-11-25 审查 §〇）：
    // TM 卸载插件恒为这条路——main 返回 → exit() → ~CTrafficMonitorApp →
    // ~CPluginManager → FreeLibrary，DllMain 到来时 tick/ETW/UI 线程全部
    // 活着；「进程退出反序卸载」（reserved != NULL，ExitProcess 已杀其它
    // 线程）在 TM 上从来走不到。X-1 治本后正常退出已由「退出前先收」
    // （ExitCollect，WM_CLOSE 挂点）把在飞 tick / ETW / GPU 全部收完，这里
    // 只剩「没装上 / 没赶上」的兜底收尾，能少跑就少跑
    void ShutdownForDllUnload(bool free_library) {
        // C-5 治本（2026-11-10 审查）：DllMain 零等待——wait=true 的
        // 同步等回调在 DllMain（持 loader lock）里有互等风险（回调内
        // PDH 首次 collect 惰性加载 perfgpu.dll 需要 loader lock）。
        // 正常退出的同步收尾已前移到 ExitCollect（进程完好、无 loader
        // lock）；这里的异步删除只兜「没赶上」的窗口，RefreshTick 入口
        // 的 g_shutting_down 短路兜底「尚未解除映射但已标记停机」窗口
        StopRefreshTimer(false);
        StopKickTimer(false);
        // A4：DllMain 路径走「尽力而为停」——Stop 的 SetStatus/join
        // 在 DllMain 里零锁零等待，见 StopForUnload（X-3 治本后
        // FreeLibrary 分支不再解锁消费者：让它留在 ProcessTrace 内核
        // 调用里等 ExitProcess 整体回收，而不是唤醒它跑已卸载的收尾）
        m_etw.StopForUnload();
        m_gpu.EnsureStopped();
        // 锚窗子类化还原：TM 主窗通常活得比本 DLL 久，留着 AnchorProc
        // 会在 DLL 卸载后炸宿主（PNM 同款纪律）
        WindowManager::Instance().DetachAnchorTracker();
        // X-5（2026-11-25 审查）：VEH 摘除是最后一步——DLL 自己的代码
        // 跑完之前钩子都在，收尾期间（停会话、关 PDH 句柄）的异常仍进
        // crash.log；摘除之后只剩静态析构。free_library 分支摘（代码页
        // 即将解除映射，不摘 = first-chance 异常分发跳进消失的代码页，
        // pid 33228 退出 dump 实锤）；reserved != NULL 的进程退出分支
        // 不摘（TM 上到不了，防御保留）。未处理异常过滤器本插件不占，
        // invalid-param 的槽在本 DLL 自己的 CRT 里随映像消失，两者都
        // 无需还原（9556584 的「还原旧值」依赖反序卸载，2026-11-25 已撤）
        UninstallCrashHandlers(free_library);
    }

    // ---- UI thread entry points (called from the top-list window) ----
    void TopListRefreshFromSnapshot();   // WM_PTM_REFRESH handler
    void SaveSettingsIfDirty();
    void ApplySettingsToCollectors();    // memory basis / GPU scope / debug logs
    void SaveWindowConfigsNow();         // 拖动结束等即时落盘路径（缺陷①修复）
    // watchdog TICK_SYNC 处理器调用（UI 线程）：全部窗口销毁 → 停刷新
    // 定时器。异步删除（不等待正跑的 tick 回调），与回调内自停同语义
    void StopRefreshTimerFromUi() { StopRefreshTimer(false); }
    // M4 选项对话框生效管线用的接缝（刷新率重启/语言切换/立即落盘）
    void RestartRefreshTimer();
    void ApplyLanguageNow();
    // M6 §4.5：popup_mode/multi_window/default_metric 三项的生效函数
    //（选项对话框「确定」管线集中调用，UI 线程）
    void ApplyWindowMode();

    // 方案一「开窗即拍」（2026-11-08 IO/GPU 预热提速）：在「用户刚要看」
    // 的时刻（AddWindow / 指标切换 / ShowGroupAt 弹回）用 one-shot
    // timer（due=0）立即补一拍 RefreshTick——首帧到首拍的 0~refresh_ms
    // 间隙由此消除，GPU「采样预热中」可见时长 500ms → ≤50ms（冷启动
    // 补拍在触发的这一拍内完成）。UI 线程调用；与周期 timer 的并发投递
    // 由 RefreshTick 的 m_refresh_busy CAS 防重入兜住
    void KickRefreshTick();

    // GPU 口径（窗口口径菜单读写，均 UI 线程）
    GpuScopeConfig GpuScope() const { return m_settings.GpuScope(); }
    void ApplyGpuScope(const GpuScopeConfig& cfg);

    // ---- 显卡清单（多显卡切换，UI 线程）----
    // 当前清单副本；refresh=true 先同步重枚举（弹菜单 / 开设置页前用，
    // 保证列表是当下系统里的显卡）。枚举一整轮实测 0.053 ms
    std::vector<GpuAdapterInfo> GpuAdapters(bool refresh);
    uint32_t GpuAdapterGeneration() const { return m_gpu.AdapterGeneration(); }
    // 单窗时把那扇窗切到指定显卡（设置页下拉用）：key = 持久化键或
    // kGpuAdapterAll。多窗时无操作（设置页此时该控件禁用）
    void ApplyWindowGpu(const std::wstring& key);

    // ---- M4 选项对话框接缝（对话框只经这些通道访问插件内部）----
    GpuGrade GpuCollectorGrade() const { return m_gpu.Grade(); }
    // C-7 治本（2026-11-10 审查）：reason 是 wstring，tick 重探测写 /
    // UI 读无同步（撕裂读可堆损坏）——锁内拷入调用方缓冲，不再返回
    // 生命周期不受控的 c_str() 指针
    void GpuGradeReason(wchar_t* out, size_t cap) const { m_gpu.Reason(out, cap); }
    void CopySnapshot(MetricsSnapshot& out, bool& valid);          // 锁内拷贝
    std::vector<std::wstring> EnumerateGpuEnginesForDialog();      // 运行中取快照，否则临时查询
    // 幂等重试。C-1/P-3 治本（2026-11-10 审查）：不再 UI 线程直调
    // Start——join 收尸（≤3s）+ 残留会话接管（~300ms）+ 档位等待
    //（≤1s）最坏 ~4.5s 同步冻结设置页与全部 PTM 窗口，且与 tick 侧
    // StopAsync 无互斥（C-1）。请求转交 tick 线程执行：置位 + Kick
    // 立即补拍（RefreshTick 2c 段消费，Start 全程在 tick 语义线程），
    // UI 即刻返回；设置页 500ms 轮询刷新状态行（重试中… → 档位文案）
    FileIoGrade RetryFileIoSession() {
        m_io_retry_requested.store(true);
        KickRefreshTick();
        return m_etw.Grade();
    }
    void GetIoStatusForDialog(wchar_t* out, size_t cap);           // 档位文案 + 中文原因
    // 崩溃诊断开关（设置页）：WER LocalDumps 注册/撤销即时生效。
    // hint_parent 非空 = 用户刚在设置窗里操作的：登记写不进去（开启方向，
    // 非提权写不了 HKLM）或删不掉（关闭方向）就弹一次提示，不静默吞掉
    //（PNM issue #20 同款）。B-2（2026-11-25 审查）：开启方向的提示补齐，
    // 原先只有关闭方向有
    void SetCrashDumps(bool on, void* hint_parent = nullptr);

    // ---- 「退出前先停」ETW 会话 + 退出前先收（PNM issue #20 平移 + X-1
    // 治本，2026-11-25 审查）----
    // TM 的手动退出最后都走主窗 WM_CLOSE。在 TM 主窗上装 comctl32 子类，
    // 收到 WM_CLOSE 先做一轮「退出前先收」再放行 DefSubclassProc：停刷新/
    // 补拍 timer 并等在飞的一拍收尾（X-1：DllMain 不再有在飞回调可跑进
    // 已解除映射的代码）→ 停 ETW 会话（工作线程，主线程等待上限大于
    // Stop() 自身上限，X-2）→ 停 GPU → 脏设置落盘（B-1）→ 放行。
    // ControlTraceW(STOP) 只在进程完好时发出，退出阶段（DllMain）零
    // ControlTraceW，正常退出不再被系统记成崩溃。安装由 watchdog 窗的
    // 1s 心跳驱动（window_manager.cpp，UI 线程），装上即停。
    void TryArmExitWatch();                             // UI 线程上试装
    void RemoveExitWatch();                             // 卸载前摘掉监听
    void StopEtwForExit();                              // WM_CLOSE：先收再放行
    // L-3（2026-11-26 补测修正）：关机/注销两步走。WM_QUERYENDSESSION 只是
    // 系统在询问，关机可能被取消——只落盘；WM_ENDSESSION（wParam 非零）
    // 才是会话确实要结束，届时才停定时器 / 采集（同 ExitCollect，等待上限
    // 压到 1.5s）。停早了，关机被取消后 TM 还在跑而本插件已不再刷新
    void OnSessionEnding();                             // WM_ENDSESSION：先收，等系统结束进程
    void FlushDirtySettings();                          // WM_QUERYENDSESSION：只落盘
    static unsigned __stdcall EtwEarlyStopThread(void* param);

    // ---- M6 hover 状态机 + pin（UI 线程；§4.3.2 状态字段照 PNM 命名）----
    bool GroupPinned() const { return m_group_pinned; }
    // 常驻/pin 态弹窗可拖（§4.1.3：hover 态恒 HTCLIENT 跟锚不可拖）
    bool GroupDraggable() const { return m_settings.popup_mode == 1 || m_group_pinned; }
    HWND m_hover_target = nullptr;       // 当前 hover 的 TM 窗（主窗句柄）
    bool m_hover_is_taskbar = false;     // 目标是否任务栏上下文（锚带跟随）
    ULONGLONG m_hover_start_tick = 0;    // hover 计时起点（400ms 阈值）
    ULONGLONG m_hover_leave_tick = 0;    // 离开宽限起点（300ms）
    bool m_group_pinned = false;         // pin：hover/常驻间临时切换
    bool m_menu_open = false;            // §2.2（2026-11-10 方案）：PTM 右键
                                        // 菜单模态循环中（RAII 置位/复位，
                                        // BuildContextMenu）——HoverTick 早退
                                        //（hover 态菜单开着鼠标去窗外不收
                                        // 窗）+ Reposition 冻结共用
    void HoverTick();                    // 100ms 状态机（组长窗 timer id=2 驱动）
    void PinGroup(const RECT* anchor_for_show);   // pin 翻转（item/菜单 360 共用）
    void RebuildDefaultWindow();         // windows 空时 item 点击重建默认窗
    // 置顶切换链（2026-11-10 方案② §3.4，右键 365 与设置面板 PtOnOk 共调）：
    // 改键已在外 → 全组 HideGroup → ShowGroupAt(AnchorRect)——每窗重走
    // ShowAt 首显分支按新键决定层（topmost / 桌面层），组内次序自然正确；
    // 组不可见只改键（下次显示生效）。切换是显式操作，全组闪一下可接受
    void ApplyTopmostChange();
    // 常驻启动/pin 恢复的布局锚：TM 主窗 rect（枚举查找），找不到用
    // 主屏工作区兜底（M6 §4.2.4）
    RECT GetStartupAnchor();

    // settings live here; the window reads a copy on push
    PtSettings m_settings;
    std::wstring m_config_dir;           // <plugins>\ProcessTopMonitor
    bool m_settings_dirty = false;
    // 核型分类只读视图（窗口/选项层：菜单项/默认指标/标签风格的条件依据）
    const CoreClassMap& CoreClass() const { return m_core_class; }

private:
    CTopItem m_item;
    ITrafficMonitor* m_app = nullptr;

    MetricsCollector m_metrics;
    EtwFileCollector m_etw;
    GpuCollector m_gpu;
    GpuTickData m_gpu_last;              // GPU 上一次采集结果（tick 线程私有）
    CoreClassMap m_core_class;           // 核型分类（InitOnce 一次；tick/UI 读）
    TopAggregator m_aggregator;
    MetricsSnapshot m_snapshot;          // guarded by m_data_lock
    bool m_snapshot_valid = false;

    // 宿主整机 GPU 利用率（OnMonitorInfo 回调缓存；G3 摘要兜底）
    std::atomic<int> m_tm_gpu_usage{ -1 };
    // 宿主传感器缓存（M3-3 L0 白拿：宿主线程写，tick/任意线程读；0 = TM 未采集）
    std::atomic<int> m_tm_cpu_temp{ 0 };
    std::atomic<int> m_tm_gpu_temp{ 0 };
    std::atomic<int> m_tm_cpu_freq{ 0 };
    // 窗口实例集合（多窗模式，M3-1）：WindowManager 单例持有，plugin 经
    // WindowManager::Instance() 访问——窗口侧也要直达，成员+单例二选一
    // 取单例（方案 §2.1 Instance 与 §6 m_wmgr 的矛盾在此定案：单例）

    CRITICAL_SECTION m_data_lock;
    bool m_lock_inited = false;
    std::atomic<bool> m_refresh_busy{false};
    // B-3 治本（2026-11-10 审查）：InitOnce 双入口（EI_CONFIG_DIR 宿主
    // 主线程 / DataRequired 宿主 monitor 线程）无锁竞态窗口（双份窗口/
    // 定时器泄漏）→ once_flag 归零；并发入口阻塞等待首次完成
    std::once_flag m_init_once;
    // 设置页「重试」请求（C-1/P-3，2026-11-10 审查）：UI 置位 + Kick，
    // tick 线程 RefreshTick 2c 段消费执行 m_etw.Start()
    std::atomic<bool> m_io_retry_requested{false};
    // 「退出前先停/先收」状态（ExitWatchProc 写，RefreshTick 读）：WM_CLOSE
    // 触发过一次收尾后不再重启会话（X-4 治本，2026-11-25 审查）——TM 主窗
    // WM_CLOSE 之后没有「取消退出」这条路（OnClose 恒退出），旧 3s 抑制窗
    // 一过会把会话重新起来，退出流程一长（存配置/备份流量历史/磁盘慢）就
    // 白起一个会话留给 DllMain 兜底。单向锁存与 StopEtwForExit 的幂等位是
    // 同一个标志；refresh timer 已被 ExitCollect 停掉，此标志只是兜底
    std::atomic<bool> m_etw_exit_stop_started{false};
    HANDLE m_refresh_timer = nullptr;
    bool m_refresh_timer_ok = false;
    HANDLE m_kick_timer = nullptr;   // 方案一：one-shot 补拍 timer（复用式，
                                     // 仅 UI 线程触达；Shutdown/析构统一删除）
    int m_tick_count = 0;
    int m_gpu_tick_div = 0;              // GPU 采集分频（每 2 拍 ≈1s）
    // 迟停计时（问题①A，tick 线程私有）：0 = 绑定中/未启动；非 0 = 空闲
    // 起点打点。连续 kXxxIdleStopMs 无该维度窗口才真停（GPU 冷启动 1-2s、
    // ETW 冷启动 ~1s 且伴口径闪变——切换循环全部落在冷启动窗内）
    ULONGLONG m_gpu_idle_since = 0;
    ULONGLONG m_etw_idle_since = 0;
    // PNM 秩序兜底轮询节流（问题④，UI 线程）：0 = 从未检查
    ULONGLONG m_pnm_poll_tick = 0;
    ULONGLONG m_last_save_tick = 0;

    std::wstring m_tm_config_dir;

    void InitOnce(const wchar_t* cfg_base);
    void EnsureInitialized();
    void InitCrashHandlers();
    void UninstallCrashHandlers(bool free_library);   // DllMain DETACH：仅显式卸载时摘 VEH
    // 退出前先收（X-1/X-2/B-1，2026-11-25 审查）：UI 线程（ExitWatchProc
    // 的 WM_CLOSE / WM_ENDSESSION 上下文，进程完好、不持 loader lock）。
    // etw_wait_ms 是停 ETW 工作线程的等待上限，必须大于 Stop() 自身上限
    //（等 3s + join 余量）——丢下还在跑的停会话线程，FreeLibrary 后必崩
    void ExitCollect(DWORD etw_wait_ms);
    void RefreshTick();
    static void CALLBACK RefreshTimerProc(void* param, BOOLEAN timer_or_wait);
    void StartRefreshTimer();
    void StopRefreshTimer(bool wait = true);   // wait=false：定时器回调内自停（防自死锁）
    // A3：wait=true（默认，DllMain/析构路径）传 INVALID_HANDLE_VALUE 同步
    // 等待回调收尾——异步删除在 DLL 卸载场景下回调可能跑已解除映射的
    // 代码（kick 是 one-shot，等待上限一拍内）；wait 语义与
    // StopRefreshTimer 对齐
    void StopKickTimer(bool wait = true);
    void CheckLanguageChange();
    void BuildTooltip();                 // 双缓冲 tooltip 文本
    wchar_t m_tooltip[2][2048] = { L"", L"" };
    std::atomic<int> m_tooltip_cur{ 0 };
    wchar_t* TipWriteBuf() { return m_tooltip[1 - m_tooltip_cur.load(std::memory_order_acquire)]; }
    void PublishTooltip() { m_tooltip_cur.store(1 - m_tooltip_cur.load(std::memory_order_acquire), std::memory_order_release); }

    static CProcessTopPlugin s_instance;
};

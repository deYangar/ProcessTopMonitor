#pragma once
// ============================================================
// gpu_collector — per-process GPU utilization + video memory
// (技术方案 §2.4/§2.5, M2)
//
// Grade state machine (方案 §2.4 三级降级链):
//   G1 (Win10 1709+, build 16299+): PDH "GPU Engine" / "GPU Process Memory"
//        / "GPU Adapter Memory" counters — the Task-Manager-grade main line.
//   G2 (Win8 ~ Win10 1607): D3DKMTQueryStatistics (gdi32 dynamic, WDK DDI);
//        no engtype naming -> engine scope degrades to "all nodes summed",
//        honestly annotated (implemented in the G2 path below).
//   G3 (Win7 / no GPU / RDP without counters): dimension hidden; the
//        title-bar summary falls back to the host TM's whole-GPU value.
//
// PDH counter paths are added via PdhAddEnglishCounterW (locale-proof).
// Instances:
//   GPU Engine:          pid_1234_luid_0x..._phys_0_eng_0_engtype_3D
//   GPU Process Memory:  pid_1234_luid_0x..._phys_0
//   GPU Adapter Memory:  luid_0x..._phys_0 (system-wide, summary line)
// Parsing is loose (pid_/engtype_ anchors, rest ignored — 方案 §10 风险 8).
//
// Scope (方案 §2.4，2026-10-26 修正): engines selectable by engtype (dynamic
// list from live instances, "all" = consider every engine); per-process
// utilization = the busiest selected engine (Task Manager semantics).
// 早期实现按引擎求和再截断，会把并发引擎叠成 100%（用户实测 WorkBuddy
// 长期顶格），已废弃；gpu_cap_100 字段保留但不再影响口径。
//
// 多显卡（2026-12-11）：实例名里的 LUID 段标识数据属于哪块显卡。清单
//（gpu_adapter.h，硬件渲染适配器）非空时采集按 LUID 分桶，每块卡各出
// 一份 GpuAdapterData；清单外适配器（NPU、软件渲染器）的实例不计入任何
// 桶。清单为空（枚举不了 / 这台机器没有硬件渲染适配器）时不过滤，等同
// 改动前的行为。顶层的 util_by_pid 等字段 = 清单内全部显卡的汇总。
//
// Threads: PDH query handles live on the tick thread only (EnsureStarted /
// Tick / EnsureStopped all called there). Configure() may be called from the
// UI thread (options/menu) — guarded by a critical section. 显卡清单
// m_adapters 是 tick 写（RefreshAdapters）/ UI 读（画控件、弹菜单）的
// 跨线程触点，m_adp_mutex 包住；D3DKMT 枚举调用在锁外做。
// ============================================================
#include <windows.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <atomic>
#include <cstdint>
#include "gpu_adapter.h"

enum class GpuGrade { G1, G2, G3 };

// 口径配置（settings 映射，方案 §2.4 引擎类型多选 + §2.5 显存口径）
struct GpuScopeConfig {
    bool all_engines = true;
    std::vector<std::wstring> engines;   // engtype list when !all_engines
    bool cap_100 = true;                 // >100% 截断开关（默认开）
    bool vram_with_shared = false;       // 显存口径：0 专用 / 1 专用+共享

    bool operator==(const GpuScopeConfig& o) const {
        return all_engines == o.all_engines && cap_100 == o.cap_100 &&
               vram_with_shared == o.vram_with_shared && engines == o.engines;
    }
};

// 一块显卡的采集结果。GpuTickData::adapters 与采集器的显卡清单同下标
//（同拍内取同一份清单快照），下标即切换控件里的选项序号。没有独立的
// valid 位——数据有效性沿用 GpuTickData 顶层的三个 valid 位
struct GpuAdapterData {
    LUID luid = {};
    std::unordered_map<DWORD, double> util_by_pid;                        // %
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> mem_by_pid;  // (dedicated, shared)
    double total_util_pct = 0;            // 本卡系统级，clamped
    uint64_t sys_dedicated = 0;           // 本卡 adapter memory
    uint64_t sys_shared = 0;
};

// One collection result (tick thread -> snapshot via the aggregator).
struct GpuTickData {
    bool util_valid = false;             // needs 2 collections (range counter)
    bool mem_valid = false;              // raw counter: valid from the 1st collection
    bool sys_mem_valid = false;          // adapter-memory counters present
    // per-pid values with the scope + clamp already applied. 清单非空时 =
    // 清单内全部显卡的汇总（利用率跨卡取 max，显存跨卡相加）；清单为空
    // 时 = 全部实例（改动前的行为）
    std::unordered_map<DWORD, double> util_by_pid;                       // %
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> mem_by_pid; // (dedicated, shared)
    double total_util_pct = 0;           // system-wide, same scope, clamped
    uint64_t sys_dedicated = 0;          // adapter memory (summary line)
    uint64_t sys_shared = 0;
    std::vector<std::wstring> known_engtypes;   // 本拍计入的引擎类型（排序）
    GpuGrade grade = GpuGrade::G3;
    std::wstring unsupported_reason;     // G3 display reason
    // 每块显卡一份；清单为空时为空表
    std::vector<GpuAdapterData> adapters;
};

class MetricsCollector;
struct ProcMetric;

class GpuCollector {
public:
    GpuCollector() = default;
    ~GpuCollector();

    // UI thread (menu/options). Takes effect on the next Tick.
    void Configure(const GpuScopeConfig& cfg);
    GpuScopeConfig Scope() const;

    // OS-version gate only (no PDH resources): run once at init so the
    // metric menu can gray the dimension on G3 systems before any GPU view.
    void ProbeGrade() { std::wstring why; DetectGrade(why); }
    // C-7 治本（2026-11-10 审查）：m_grade_reason 是 std::wstring，tick
    // 写（EnsureStarted 冷启动重探测）/ UI 读（设置页）无同步——撕裂读
    // 可堆损坏。独立小 mutex 包全部跨线程触点（低频路径零成本）；Reason
    // 锁内拷入调用方缓冲（旧 c_str() 指针在下次重探测后失效）
    void Reason(wchar_t* out, size_t cap) const;

    // Tick thread. Starts the PDH query (grade detection happens here:
    // OS build gate + counter presence). Returns false when the dimension
    // is unavailable (G3).
    bool EnsureStarted();
    // Tick thread. Zero-residue shutdown when no window binds GPU/VRAM
    // (方案 §4 设计决策 2: PDH 全关).
    void EnsureStopped();
    bool IsRunning() const { return m_running.load(); }
    GpuGrade Grade() const;   // C-7：锁内读（cpp 定义）

    // Tick thread, every 2nd tick (~1s). Fills out; safe to call when not
    // running (returns immediately with grade=G3).
    // procs: current snapshot pid list — G2 (D3DKMT) needs candidate pids;
    // G1 (PDH) ignores it.
    void Tick(GpuTickData& out, const std::vector<DWORD>& pid_candidates);

    // UI thread (options dialog). One-shot engtype enumeration with a
    // throwaway PDH query — independent of the tick-thread query, ~几 ms,
    // only names collected, no values (M4 方案 §4).
    std::vector<std::wstring> EnumerateEngines();
    // B-3（2026-11-25 审查）：最后一次 Tick 拿到的引擎表（采集停了也保留
    // ——EnsureStopped/迟停真停不清这份）。设置页 GPU 区块兜底用：冷态
    // 打开设置页不再依赖 UI 线程临时 PDH 查询（含 60ms 双样本睡眠）
    std::vector<std::wstring> LastEngtypes() const;

    // ---- 显卡清单（2026-12-11，多显卡切换）----
    // 当前清单副本（UI 线程：画头部控件 / 弹菜单 / 设置页下拉）。锁内拷贝
    std::vector<GpuAdapterInfo> Adapters() const;
    // 同步重枚举并替换清单，返回新清单副本。tick 线程（采集启动时、发现
    // 清单外的 LUID）与 UI 线程（弹菜单前）都会调：D3DKMT 调用在锁外做。
    // 枚举调用失败时保留旧清单（可能是瞬时失败）；枚举成功但为空才清空
    std::vector<GpuAdapterInfo> RefreshAdapters();
    // 清单代数：每次替换清单 +1。窗口层记住上次看到的代数，变了才重新
    // 拷贝清单（省掉每拍的锁内拷贝）
    uint32_t AdapterGeneration() const { return m_adp_generation.load(); }

private:
    // tick 线程私有：本拍的清单 LUID 快照与节流重枚举（Tick 内调）
    bool TakeAdapterLuids(std::vector<LUID>& luids);   // false = 清单为空，不过滤
    void MaybeRefreshAdapters(bool saw_unknown);        // 清单外 LUID / 清单为空
    bool OpenQuery();                  // tick thread (G1)
    void CloseQuery();                 // tick thread (G1)
    bool InitG2();                     // tick thread (G2): gdi32 + adapters
    void StopG2();
    void DetectGrade(std::wstring& reason);   // tick thread / InitOnce 主线程
    bool TickG2(GpuTickData& out, const std::vector<DWORD>& pid_candidates);
    // C-7：档位状态唯一写入通道（锁内）——DetectGrade 尾部提交与
    // EnsureStarted 失败分支共用
    void SetGradeLocked(GpuGrade g, const wchar_t* why);

    mutable std::mutex m_cfg_mutex;
    GpuScopeConfig m_cfg;

    std::atomic<bool> m_running{ false };
    // C-7：跨线程触点（tick 写 / UI 读）全部经 m_grade_mutex；tick 线程
    // 内部自读自写（Tick 出参）不经过锁（无竞争）
    mutable std::mutex m_grade_mutex;
    GpuGrade m_grade = GpuGrade::G3;
    std::wstring m_grade_reason;
    // B-3（2026-11-25 审查）：最后一份引擎表（tick 写 / UI 读，独立小
    // mutex 同 C-7 手法；低频路径零成本）。与 m_engtypes 分开——后者是
    // tick 线程私有缓存，EnsureStopped 生命周期随查询走，这里专门保留
    // 给设置页兜底
    mutable std::mutex m_last_eng_mutex;
    std::vector<std::wstring> m_last_engtypes;

    // 显卡清单：tick 写 / UI 读，m_adp_mutex 包住全部触点。生命周期独立于
    // 采集启停——EnsureStopped 不清（隐藏窗还要画切换控件）
    mutable std::mutex m_adp_mutex;
    std::vector<GpuAdapterInfo> m_adapters;
    std::atomic<uint32_t> m_adp_generation{ 0 };
    // 上次枚举时刻（GetTickCount64）：tick 侧重枚举的节流基准。tick 线程
    // 写 / UI 线程也写，原子
    std::atomic<ULONGLONG> m_adp_enum_tick{ 0 };

    void* m_query = nullptr;                     // PDH_HQUERY
    void* m_cnt_util = nullptr;                  // GPU Engine Utilization Percentage
    void* m_cnt_mem_ded = nullptr;               // GPU Process Memory Dedicated/Local Usage
    void* m_cnt_mem_shared = nullptr;            // GPU Process Memory Shared Usage (optional)
    void* m_cnt_adapt_ded = nullptr;             // GPU Adapter Memory Dedicated Usage (optional)
    void* m_cnt_adapt_shared = nullptr;          // GPU Adapter Memory Shared Usage (optional)
    bool m_mem_ded_is_local = false;             // Local Usage fallback (older builds)
    int m_collections = 0;
    // 2026-11-10 显存口径修复：per-pid 数值源切 D3DKMT（PDH cooked 值是
    // 只增不减的累计假账，虚报百倍级——微软 known-issue 文档在案）。PDH
    // 实例名仍用（pid×LUID 对，内核记账视图天然去重镜像 LUID），数值弃用。
    bool m_se_debug = false;                     // SeDebugPrivilege 状态（EnsureStarted 一次启用）

    // instance-name parse caches (tick thread only): instance -> pid/engtype
    struct EngInst {
        DWORD pid = 0;
        std::wstring eng;
        LUID luid = {};
    };
    std::unordered_map<std::wstring, EngInst> m_eng_cache;
    // instance -> (pid, LUID)。LUID 为 0 表示实例名里没有 luid 段（只按
    // pid 汇总，老格式防御）
    std::unordered_map<std::wstring, std::pair<DWORD, LUID>> m_pid_cache;

    std::vector<BYTE> m_fmt_buf;                 // reused formatted-array buffer

    // ---- G2 (D3DKMTQueryStatistics, Win8~Win10 1607) ----
    // 2026-11-10 修复：旧手抄布局（Result[1024]+Param）尾部参数 union 实际
    // 偏移在 800（官方 sizeof=808，26100 SDK offsetof 实测；WDDM2.1/3.1
    // 编译布局相同），手抄版 Param@1048 从未被内核读到——group/node/segment
    // 参数全部失效（恒 0）。现直接 include SDK 官方 d3dkmthk.h（宏 WDDM2.1），
    // 布局由 SDK 保证。Win8.x 上 RESULT union 可能更小、偏移或有差异：未验证，
    // 如实标注（探针见 tools/vram_probe_20261110/）。
    // 实测定案（2026-11-10 探针双路验证）：PROCESS_NODE/SEGMENT_GROUP
    // 在 26300 上可用，但要求 hProcess 为 PROCESS_QUERY_INFORMATION 权限
    // （LIMITED 被拒 C000000D），且进程在该适配器有 GPU 统计（无上下文进程
    // 同样拒收）——失败按无数据处理；受保护进程（dwm 等）经 SeDebugPrivilege
    // 可达（提权宿主内启用，实测全通）。
    struct G2Adapter {
        LUID luid;
        ULONG node_count = 0;
        ULONG nb_segments = 0;
        std::vector<ULONG> seg_aperture;         // per-segment (0xFF=unknown)
        bool seg_group_ok = false;               // PROCESS_SEGMENT_GROUP 可用(WDDM2.1+)
    };
    std::vector<G2Adapter> m_g2_adapters;
    // per-pid delta 基线：adapter idx -> per-node RunningTime（100ns，WDK
    // 注释写 µs 是错的，实测 G2/G1×10 换算定案）
    std::unordered_map<DWORD, std::vector<std::vector<LONGLONG>>> m_g2_last_rt;
    LONGLONG m_g2_last_wall_us = 0;
};

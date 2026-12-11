#pragma once
// ============================================================
// top_aggregator — merge same-name processes, sort per metric, cut Top N
// (技术方案 §3.4). Pure data plumbing; no windows, no locks.
// ============================================================
#include <windows.h>
#include <string>
#include <vector>
#include "metrics_collector.h"
#include "etw_file_collector.h"
#include "gpu_collector.h"

enum class MetricKind { Cpu, Mem, DiskIo, DiskRead, DiskWrite, Gpu, Vram, CpuP, CpuE };

// 指标绑定位集（bit per MetricKind，M3-1 方案 §2.2）：多窗模式下 GPU 按
// 需启停的判定基础——mask 含 Gpu/Vram 任一位才保采集。
inline int PtKindMask(MetricKind k) { return 1 << (int)k; }

struct TopRow {
    std::wstring name;
    std::wstring exe_path;   // resolved lazily by the window (icon lookup)
    DWORD pid = 0;           // representative pid (largest contributor)
    int count = 1;           // merged process count (chrome.exe × 12 etc.)
    double value = 0;
    // DiskIo 行的读/写速率拆分（问题③合计视图双列显示用；数据层
    // per_pid 本就 {read,write} 独立累计，这里只是 passthrough。
    // 其他维度恒 0；io 合计视图 value = max(read,write)（排序键））
    double io_read_bps = 0;
    double io_write_bps = 0;
    // 核型拆分（§4.3）：进程核型占比 passthrough（CPU 视图行 tooltip 用，
    // io_read_bps 先例同款）——全部样本口径百分比，其他维度恒 0
    double cpu_p_pct = 0;
    double cpu_e_pct = 0;
};

struct MetricView {
    std::vector<TopRow> rows;
    bool has_value = false;  // false on the first tick (needs a delta)
};

// 每块显卡一份的 GPU / 显存视图（多显卡切换）：与采集器的显卡清单同
// 下标，窗口按本窗选中的卡取对应那份。有效性沿用快照顶层的
// gpu_total_valid / vram_sys_valid（整拍同一口径）
struct GpuAdapterSnap {
    LUID luid = {};
    MetricView gpu, vram;
    double total_util_pct = 0;         // 本卡系统级，clamped
    uint64_t sys_dedicated = 0;        // 本卡 adapter memory
    uint64_t sys_shared = 0;
};

struct MetricsSnapshot {
    MetricView cpu, mem, io, io_read, io_write, gpu, vram;
    // 核型拆分视图（§5）：异构机器上随快照构建，同构机器恒
    // has_value=false（窗口列表不含 = 不可选）。cpu_pe = 核型面板
    // （单面板双列，IO 合计视图同款形态，2026-11-09 反馈定稿）：
    // 排序键 max(P,E)（IO 合计 max(r,w) 同款语义——纯单核群大户不被
    // 合计淹没），行内双列值走 TopRow passthrough（cpu_p_pct/cpu_e_pct）
    MetricView cpu_p, cpu_e, cpu_pe;
    // 标题栏摘要
    double cpu_total_pct = -1;
    uint64_t mem_total = 0, mem_used = 0;
    double io_read_total_bps = 0, io_write_total_bps = 0;
    // 系统级核群占用率（§4.5；-1 = 无效/同构）。2026-11-16 全面板口径
    // 统一：本群容量归一、上限 100（time-based busy，非 TM Utility），
    // 与下行进程行同基准——摘要 = Σ行 + 其余合计，直接对账不再换算
    double cpu_p_total_pct = -1, cpu_e_total_pct = -1;
    // 核型列可用性（§6：会话 C 档/窗口不完整 = false → 列不可用态）与
    // 标签风格（true: X3D/标准；false: P核/E核）
    bool cpu_split_valid = false;
    bool cpu_split_x3d = false;
    // 核型预热中（2026-11-10 闪现治本刀3）：想要核型但本会话尚未交付
    // 首个样本窗（会话 3 分钟迟停后重开/进程刚启动）——窗口层画双列
    // 骨架 + 值占位 -- + 中性灰预热行，而非闪回退态 ⚠
    bool cpu_split_warmup = false;
    // GPU/显存摘要
    double gpu_total_pct = 0;            // selected scope, clamped (G1/G2)
    bool gpu_total_valid = false;
    uint64_t vram_sys_dedicated = 0;     // adapter memory (system-wide)
    uint64_t vram_sys_shared = 0;
    bool vram_sys_valid = false;
    GpuGrade gpu_grade = GpuGrade::G3;
    std::wstring gpu_reason;             // G3 display reason
    std::vector<std::wstring> gpu_engtypes;   // dynamic engine list (menu)
    // 顶层 gpu / vram 视图与上面几个汇总值 = 清单内全部显卡的合计（利用率
    // 跨卡取 max、显存跨卡相加），即「全部 GPU」视图；每块显卡单独一份在
    // gpus[]（采集器清单为空时为空表，此时顶层 = 全部实例）
    std::vector<GpuAdapterSnap> gpus;
    int tm_gpu_usage = -1;               // host TM whole-GPU value (G3 summary fallback)
    // 宿主传感器（M3-3 L0 白拿；0 = TM 未启用该项监控 → 摘要行自动隐藏）
    int tm_cpu_temp = 0;
    int tm_gpu_temp = 0;
    int tm_cpu_freq = 0;                 // MHz
    FileIoGrade io_grade = FileIoGrade::C;
    ULONGLONG stamp = 0;
};

struct AggregateSettings {
    int topn = 10;
    bool vram_with_shared = false;       // 显存口径：专用 / 专用+共享（方案 §2.5）
};

class MetricsCollector;

class TopAggregator {
public:
    // Runs on the tick thread. io_delta: this tick's exact ETW increments
    // (valid=true only in grade A/B AND the handoff window is complete,
    // 方案三); when invalid the C-grade all-handle speeds from the snapshot
    // are used and io_grade says so honestly. 精确口径速率分母 =
    // io_delta->window_us（handoff 真实窗口），不再接受 tick 假 dt——
    // 窗口错位（首窗几十 ms / 稳态 handoff ≠ tick 间隔）的低估由此根治。
    // gpu: GPU/VRAM collection (nullptr = dimension off/not bound this tick).
    // mc: name-cache owner for short-lived process fallback naming.
    void Build(const CpuMemIoMetrics& m,
               const EtwFileCollector::IoDelta* io_delta,
               const GpuTickData* gpu,
               const AggregateSettings& cfg,
               MetricsCollector& mc,
               MetricsSnapshot& out);
};

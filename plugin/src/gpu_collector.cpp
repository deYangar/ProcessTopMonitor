// gpu_collector.cpp — PDH GPU Engine / Process Memory / Adapter Memory (G1)
// 2026-11-10 显存口径修复：per-pid 显存数值源切 D3DKMTQueryStatistics
// （任务管理器性能页同款 VidMM 会计）；PDH GPU Process Memory 的 cooked
// 值是只增不减的累计假账（Starward 实测虚报 660 倍且每秒 +750MB，
// 微软 known-issue 文档在案），只保留其实例名作 (pid×LUID) 枚举。
#include "gpu_collector.h"
#include "utils.h"
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <cinttypes>
#include <set>

// SDK 官方 D3DKMT 查询布局（shared 头）。WDDM2.1 起 PROCESS_SEGMENT_GROUP
// 存在且尾部参数 union 偏移恒定（WDDM2.1/3.1 编译布局一致：tail@800，
// 探针实测 26300）。宏必须显式定义——否则条件编译全走最老分支。
// winternl.h 先行：LEAN_AND_MEAN 下 NTSTATUS 未定义（shared 头 typedef
// 全线 C2059——旧手抄版废弃注释里的 C2059 事故同源）
#define DXGKDDI_INTERFACE_VERSION 0x6003
#include <winternl.h>
#include <d3dkmthk.h>

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "gdi32.lib")

// ============================================================
// PDH wrappers (raw fn-typedefs not needed: pdh.h + pdh.lib direct link,
// PdhAddEnglishCounterW is Win7+ — same floor as the plugin itself)
// ============================================================

namespace {

// \GPU Engine(*)\Utilization Percentage etc. — English paths added through
// PdhAddEnglishCounterW so locale never matters (中文系统计数器名不同).
constexpr wchar_t kPathUtil[] = L"\\GPU Engine(*)\\Utilization Percentage";
constexpr wchar_t kPathMemDed[] = L"\\GPU Process Memory(*)\\Dedicated Usage";
constexpr wchar_t kPathMemLocal[] = L"\\GPU Process Memory(*)\\Local Usage";
constexpr wchar_t kPathMemShared[] = L"\\GPU Process Memory(*)\\Shared Usage";
// 2026-11-10 修复：注册表（Perflib\009）注册名带空格，无空格的
// "DedicatedUsage" 自上线起 PdhAddEnglishCounterW 恒失败，系统级汇总
// 从未生效、恒走「进程加总」fallback——假账直接顶到标题栏
constexpr wchar_t kPathAdaptDed[] = L"\\GPU Adapter Memory(*)\\Dedicated Usage";
constexpr wchar_t kPathAdaptShared[] = L"\\GPU Adapter Memory(*)\\Shared Usage";

bool AddCounter(void* query, const wchar_t* path, void** out) {
    PDH_HCOUNTER h = nullptr;
    PDH_STATUS st = PdhAddEnglishCounterW((PDH_HQUERY)query, path, 0, &h);
    if (st != ERROR_SUCCESS) { *out = nullptr; return false; }
    *out = (void*)h;
    return true;
}

// Formatted array fetch. Returns false on hard failure; PDH_MORE_DATA grows
// the shared buffer. Items: name + cooked value (CStatus checked by caller).
bool GetFormattedArray(void* counter, std::vector<BYTE>& buf,
                       std::vector<PDH_FMT_COUNTERVALUE_ITEM_W>& items) {
    if (!counter) return false;
    DWORD size = 0, count = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayW(
        (PDH_HCOUNTER)counter, PDH_FMT_DOUBLE, &size, &count, nullptr);
    if (st != PDH_MORE_DATA || size == 0) return false;
    if (buf.size() < size) buf.resize(size);
    st = PdhGetFormattedCounterArrayW((PDH_HCOUNTER)counter, PDH_FMT_DOUBLE,
                                      &size, &count,
                                      (PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data());
    if (st != ERROR_SUCCESS) return false;
    items.assign((PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data(),
                 (PDH_FMT_COUNTERVALUE_ITEM_W*)buf.data() + count);
    return true;
}

bool ValueOk(const PDH_FMT_COUNTERVALUE& v) {
    return v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA;
}

// 实例名解析在 gpu_adapter.h（PtParseGpuCounterInstance，可单测的纯函数；
// 2026-12-11 起带出 LUID 段——多显卡分桶的依据）

// tick 内按 LUID 找清单下标。清单快照是 tick 线程私有的局部副本
struct AdapterSnap {
    std::vector<LUID> luids;
    bool active = false;    // false = 清单为空：不过滤（改动前的行为）
    int Index(LUID l) const {
        for (size_t i = 0; i < luids.size(); i++)
            if (PtLuidEq(luids[i], l)) return (int)i;
        return -1;
    }
};

// tick 侧重枚举节流：清单非空时只在发现清单外的 LUID 后重枚（热插拔 /
// 驱动重装），间隔 ≥30 秒；清单为空时（枚举失败 / 尚无硬件渲染适配器）
// 每 60 秒重试一次——枚举会打开适配器句柄，不做每拍
constexpr ULONGLONG kAdapterRefreshMs = 30000;
constexpr ULONGLONG kAdapterRetryMs = 60000;

// SeDebugPrivilege 一次性启用（提权宿主内可用；失败=普通进程口径，
// 受保护进程如实缺席）。返回是否成功。token 权限是进程级的，启用后
// 一直有效，EnsureStarted 调一次即可。
bool EnableSeDebug() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    LUID lid;
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &lid)) {
        TOKEN_PRIVILEGES tp;
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = lid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        ok = GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

// per-pid per-adapter 的 LOCAL/NON_LOCAL Usage（VidMM 会计，任务管理器
// 性能页同款）。hProcess 需 PROCESS_QUERY_INFORMATION；该 (pid,LUID) 无
// GPU 上下文时内核拒收（C000000D），返回 false 按无数据处理。
bool QueryProcessSegmentUsage(HANDLE hp, LUID luid,
                              uint64_t& local, uint64_t& non_local) {
    local = non_local = 0;
    bool any = false;
    for (int g = 0; g < 2; g++) {
        D3DKMT_QUERYSTATISTICS q = {};
        q.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT_GROUP;
        q.AdapterLuid = luid;
        q.hProcess = hp;
        q.QueryProcessSegmentGroup =
            (D3DKMT_MEMORY_SEGMENT_GROUP)g;   // 0=LOCAL 1=NON_LOCAL
        if (D3DKMTQueryStatistics(&q) != 0) return false;
        uint64_t usage = q.QueryResult.ProcessSegmentGroupInformation.Usage;
        if (g == 0) local = usage; else non_local = usage;
        any = true;
    }
    return any;
}

} // namespace

// ============================================================
// lifecycle
// ============================================================

GpuCollector::~GpuCollector() { CloseQuery(); }

void GpuCollector::Configure(const GpuScopeConfig& cfg) {
    std::lock_guard<std::mutex> lk(m_cfg_mutex);
    m_cfg = cfg;
}

GpuScopeConfig GpuCollector::Scope() const {
    std::lock_guard<std::mutex> lk(m_cfg_mutex);
    return m_cfg;
}

void GpuCollector::SetGradeLocked(GpuGrade g, const wchar_t* why) {
    // C-7：档位状态唯一写入通道（m_grade_mutex 内）
    std::lock_guard<std::mutex> lk(m_grade_mutex);
    m_grade = g;
    m_grade_reason = why ? why : L"";
}

GpuGrade GpuCollector::Grade() const {
    // C-7：UI 线程（设置页/菜单）与 tick 线程并发读——锁内取
    std::lock_guard<std::mutex> lk(m_grade_mutex);
    return m_grade;
}

void GpuCollector::Reason(wchar_t* out, size_t cap) const {
    // C-7：锁内拷入调用方缓冲（tick 侧重探测并发时读者拿到完整串）
    if (!out || cap == 0) return;
    std::lock_guard<std::mutex> lk(m_grade_mutex);
    wcsncpy_s(out, cap, m_grade_reason.c_str(), _TRUNCATE);
}

void GpuCollector::DetectGrade(std::wstring& reason) {
    // 局部变量结算，结尾一次锁内提交（C-7）——函数体不再直写成员，
    // 调用方（EnsureStarted/ProbeGrade）拿返回的 reason 做后续分支
    GpuGrade g = GpuGrade::G3;
    DWORD build = 0;
    if (!PTM_GetOSBuild(build)) {
        reason = L"OS version unavailable";
        SetGradeLocked(g, reason.c_str());
        return;
    }
    if (build < 9200) {
        // G3: Win7 has no reliable per-process GPU path (方案 §2.4 G3)
        reason = L"Windows 7";
        SetGradeLocked(g, reason.c_str());
        return;
    }
    // 测试开关：PTM_GPU_FORCE_G2=1 在现代 build 上强制走 G2 路径——
    // 26300 实测系统拒收 Win8+ 时代查询类型，恰好验证「查询被拒 → 如实
    // 空态」的回退行为（不伪造数据）。
    wchar_t force[4] = L"";
    bool forced = GetEnvironmentVariableW(L"PTM_GPU_FORCE_G2", force, 4) > 0;
    if (build < 16299 || forced) {
        // G2 range (Win8 ~ Win10 1607): D3DKMTQueryStatistics path.
        g = GpuGrade::G2;
        reason.clear();
        SetGradeLocked(g, reason.c_str());
        return;
    }
    // G1: PDH GPU Engine exists since 1709; counter add failure below is
    // the RDP / no-GPU detector.
    g = GpuGrade::G1;
    reason.clear();
    SetGradeLocked(g, reason.c_str());
}

bool GpuCollector::EnsureStarted() {
    if (m_running.load()) return true;
    std::wstring why;
    DetectGrade(why);
    GpuGrade g = Grade();
    // 2026-11-10：per-pid 显存走 D3DKMT（PROCESS_QUERY_INFORMATION），
    // SeDebug 一次启用（提权宿主内成功；非提权=dwm 等受保护进程缺席）
    if (!m_se_debug) m_se_debug = EnableSeDebug();
    // 显卡清单首次就位要在第一拍 Tick 之前——否则首拍的实例分不了桶。
    // 已有清单（上次采集留下的）不重枚举；G3 档没有这个维度
    if (g != GpuGrade::G3 && Adapters().empty()) RefreshAdapters();
    if (g == GpuGrade::G1) {
        if (!OpenQuery()) {
            // C-7：失败分支经锁内写入通道
            SetGradeLocked(GpuGrade::G3, L"GPU counters unavailable (RDP / no GPU?)");
            m_running.store(false);
            return false;
        }
        // 启动预热（问题①C）：Utilization Percentage 是 cooked 计数器，
        // 需要 2 次采样才有值。这里采基准拍（m_collections=1）；第 2 次
        // 由 plugin_main RefreshTick 冷启动分支跨时间戳（+50ms Sleep）补
        // 齐——探针实测 0ms 间隔第二次 collect 不拒但值全 0。首拍出值
        // 全链路见 RefreshTick 2b 段注释
        m_collections = (PdhCollectQueryData((PDH_HQUERY)m_query) == ERROR_SUCCESS)
                            ? 1 : 0;
        m_running.store(true);
        return true;
    }
    if (g == GpuGrade::G2) {
        if (!InitG2()) {
            // C-7：失败分支经锁内写入通道
            SetGradeLocked(GpuGrade::G3, L"D3DKMT adapters unavailable");
            m_running.store(false);
            return false;
        }
        m_g2_last_wall_us = 0;
        m_running.store(true);
        return true;
    }
    m_running.store(false);
    return false;
}

void GpuCollector::EnsureStopped() {
    if (!m_running.exchange(false)) return;
    CloseQuery();
    StopG2();
    m_eng_cache.clear();
    m_pid_cache.clear();
    // 显卡清单 m_adapters 不清：生命周期独立于采集启停（迟停 / 真停后
    // 隐藏窗还要画切换控件），下次 EnsureStarted 直接复用
    m_fmt_buf.clear();
    m_fmt_buf.shrink_to_fit();
    m_collections = 0;
}

bool GpuCollector::OpenQuery() {
    CloseQuery();
    PDH_HQUERY q = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &q) != ERROR_SUCCESS) return false;
    m_query = (void*)q;
    bool have_util = AddCounter(m_query, kPathUtil, &m_cnt_util);
    // Dedicated Usage on newer builds; Local Usage is the pre-~19H1 name —
    // try both, keep which one worked (方案 §2.5 两种命名兼容).
    bool have_mem = AddCounter(m_query, kPathMemDed, &m_cnt_mem_ded);
    m_mem_ded_is_local = false;
    if (!have_mem) {
        have_mem = AddCounter(m_query, kPathMemLocal, &m_cnt_mem_ded);
        m_mem_ded_is_local = have_mem;
    }
    // optional counters (missing on some builds): fine to run without
    AddCounter(m_query, kPathMemShared, &m_cnt_mem_shared);
    AddCounter(m_query, kPathAdaptDed, &m_cnt_adapt_ded);
    AddCounter(m_query, kPathAdaptShared, &m_cnt_adapt_shared);
    // the dimension is real only with the utilization counter present
    if (!have_util) {
        CloseQuery();
        return false;
    }
    return true;
}

void GpuCollector::CloseQuery() {
    if (m_query) {
        PdhCloseQuery((PDH_HQUERY)m_query);
        m_query = nullptr;
    }
    m_cnt_util = m_cnt_mem_ded = m_cnt_mem_shared = nullptr;
    m_cnt_adapt_ded = m_cnt_adapt_shared = nullptr;
}

// ============================================================
// G2 — D3DKMTQueryStatistics (Win8 ~ Win10 1607)
// 2026-11-10：手抄最小布局废弃（尾部参数 union 实际偏移 800，
// 手抄版 Param@1048 内核读不到，group/node/segment 参数全部失效），
// 改用文件头 include 的 SDK 官方 d3dkmthk.h 类型直调（gdi32 静态链接，
// D3DKMTQueryStatistics/D3DKMTEnumAdapters 自 Vista 起 gdi32 导出）。
// ============================================================

bool GpuCollector::InitG2() {
    if (!m_g2_adapters.empty()) return true;
    D3DKMT_ENUMADAPTERS ea = {};
    ea.NumAdapters = MAX_ENUM_ADAPTERS;
    if (D3DKMTEnumAdapters(&ea) != 0 || ea.NumAdapters == 0) return false;
    m_g2_adapters.clear();
    for (ULONG i = 0; i < ea.NumAdapters; i++) {
        G2Adapter a;
        a.luid = ea.Adapters[i].AdapterLuid;
        // 适配器统计：NbSegments/NodeCount（无 hProcess）
        D3DKMT_QUERYSTATISTICS q = {};
        q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
        q.AdapterLuid = a.luid;
        if (D3DKMTQueryStatistics(&q) != 0) continue;
        a.nb_segments = q.QueryResult.AdapterInformation.NbSegments;
        a.node_count = q.QueryResult.AdapterInformation.NodeCount;
        if (!a.node_count || !a.nb_segments) continue;
        // 段属性（Aperture）：WDDM2.1+ 用 SEGMENT_GROUP，不需要；老系统
        // 专用/共享拆分依赖它——探针一次，存档（0xFF=unknown）
        a.seg_aperture.assign(a.nb_segments > 32 ? 32 : a.nb_segments, 0xFF);
        for (ULONG s = 0; s < a.seg_aperture.size(); s++) {
            D3DKMT_QUERYSTATISTICS qs = {};
            qs.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
            qs.AdapterLuid = a.luid;
            qs.QuerySegment.SegmentId = s;
            if (D3DKMTQueryStatistics(&qs) == 0)
                a.seg_aperture[s] =
                    qs.QueryResult.SegmentInformation.Aperture ? 1 : 0;
        }
        // SEGMENT_GROUP 类型可用性（WDDM2.1+ = Win10 1607+）：空 hProcess
        // 的探测调用，接受即走新路径（Win8~1511 落到逐段求和）
        D3DKMT_QUERYSTATISTICS qg = {};
        qg.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT_GROUP;
        qg.AdapterLuid = a.luid;
        qg.QueryProcessSegmentGroup = D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL;
        a.seg_group_ok = (D3DKMTQueryStatistics(&qg) == 0);
        m_g2_adapters.push_back(a);
    }
    return !m_g2_adapters.empty();
}

void GpuCollector::StopG2() {
    m_g2_adapters.clear();
    m_g2_last_rt.clear();
    m_g2_last_wall_us = 0;
}

// G2 一拍：候选 pid × 适配器 × 节点查询 + delta 换算（方案 §2.4 G2 行）
bool GpuCollector::TickG2(GpuTickData& out,
                          const std::vector<DWORD>& pid_candidates) {
    if (m_g2_adapters.empty()) return false;

    // 本拍的清单快照：非空 = 按适配器分桶（桶下标 = 清单下标），清单外的
    // 适配器整块跳过；为空 = 不过滤（改动前的行为）
    AdapterSnap snap;
    snap.active = TakeAdapterLuids(snap.luids);
    const size_t nbuckets = snap.luids.size();
    std::vector<int> bi(m_g2_adapters.size(), -1);   // G2 适配器 ai → 清单下标
    for (size_t ai = 0; ai < m_g2_adapters.size(); ai++)
        bi[ai] = snap.active ? snap.Index(m_g2_adapters[ai].luid) : -1;
    if (snap.active) {
        out.adapters.resize(nbuckets);
        for (size_t k = 0; k < nbuckets; k++) out.adapters[k].luid = snap.luids[k];
    }
    std::vector<double> util_by;                       // 当前 pid 在各桶的分量
    std::vector<uint64_t> ded_by, shr_by;

    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    LONGLONG wall_us = (LONGLONG)(t.QuadPart * 1000000.0 / f.QuadPart);
    double dt_us = m_g2_last_wall_us ? (double)(wall_us - m_g2_last_wall_us) : 0.0;
    m_g2_last_wall_us = wall_us;

    // per-pid 逐适配器采集
    std::unordered_set<DWORD> seen;
    bool util_any = false, mem_any = false;
    for (DWORD pid : pid_candidates) {
        if (!pid || seen.count(pid)) continue;
        HANDLE hp = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
        if (!hp) continue;    // 受保护进程：如实缺席
        seen.insert(pid);
        auto& state = m_g2_last_rt[pid];   // [adapter][node]

        double util_pct = 0;
        uint64_t ded = 0, shr = 0;
        bool pid_util_ok = false, pid_mem_ok = false;
        if (state.size() < m_g2_adapters.size())
            state.resize(m_g2_adapters.size());
        if (snap.active) {
            util_by.assign(nbuckets, 0.0);
            ded_by.assign(nbuckets, 0);
            shr_by.assign(nbuckets, 0);
        }

        for (size_t ai = 0; ai < m_g2_adapters.size(); ai++) {
            G2Adapter& a = m_g2_adapters[ai];
            if (snap.active && bi[ai] < 0) continue;   // 清单外的适配器不计
            const int k = snap.active ? bi[ai] : -1;
            // 本适配器的分量（顶层沿用现状的跨适配器累加；桶只记自己这一份）
            double util_ai = 0;
            uint64_t ded_ai = 0, shr_ai = 0;
            if (a.seg_group_ok) {
                // ---- 显存：SEGMENT_GROUP LOCAL/NON_LOCAL（WDDM2.1+）----
                for (int g = 0; g < 2; g++) {
                    D3DKMT_QUERYSTATISTICS qg = {};
                    qg.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT_GROUP;
                    qg.AdapterLuid = a.luid;
                    qg.hProcess = hp;
                    qg.QueryProcessSegmentGroup =
                        (D3DKMT_MEMORY_SEGMENT_GROUP)g;
                    if (D3DKMTQueryStatistics(&qg) == 0) {
                        ULONGLONG usage =
                            qg.QueryResult.ProcessSegmentGroupInformation.Usage;
                        if (g == 0) { ded_ai += usage; pid_mem_ok = true; }
                        else shr_ai += usage;
                    }
                }
            } else {
                // ---- 老路径：PROCESS_SEGMENT 逐段求和（Win8~1511）----
                for (ULONG s = 0; s < a.seg_aperture.size(); s++) {
                    if (a.seg_aperture[s] == 0xFF) continue;
                    D3DKMT_QUERYSTATISTICS qp = {};
                    qp.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT;
                    qp.AdapterLuid = a.luid;
                    qp.hProcess = hp;
                    qp.QueryProcessSegment.SegmentId = s;
                    if (D3DKMTQueryStatistics(&qp) == 0) {
                        ULONGLONG committed =
                            qp.QueryResult.ProcessSegmentInformation.BytesCommitted;
                        if (a.seg_aperture[s]) shr_ai += committed;
                        else { ded_ai += committed; pid_mem_ok = true; }
                    }
                }
            }

            // ---- 利用率：PROCESS_NODE 逐节点 RunningTime delta ----
            if (dt_us > 0 && state[ai].size() < a.node_count)
                state[ai].resize(a.node_count, -1);
            for (ULONG n = 0; n < a.node_count && dt_us > 0; n++) {
                D3DKMT_QUERYSTATISTICS qn = {};
                qn.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
                qn.AdapterLuid = a.luid;
                qn.hProcess = hp;
                qn.QueryProcessNode.NodeId = n;
                if (D3DKMTQueryStatistics(&qn) != 0) { state[ai][n] = -1; continue; }
                LONGLONG rt =
                    qn.QueryResult.ProcessNodeInformation.RunningTime.QuadPart;
                // 实测定案：RunningTime 单位是 100ns（NT 时间惯例），WDK 头里
                // "micro-second" 注释是错的——强制 G2 实测 G2 值恰为 G1(PDH)
                // 的 10 倍，除以 10 后逐进程吻合
                LONGLONG& prev = state[ai][n];
                if (prev >= 0 && rt >= prev) {
                    // util% = ΣΔ_100ns / (wall_100ns × node_count) × 100（每适配器独立归一）
                    double wall_100ns = dt_us * 10.0;
                    util_ai += (double)(rt - prev) / (wall_100ns * (double)a.node_count) * 100.0;
                    pid_util_ok = true;
                }
                prev = rt;
            }
            util_pct += util_ai;
            ded += ded_ai;
            shr += shr_ai;
            if (k >= 0) { util_by[k] = util_ai; ded_by[k] = ded_ai; shr_by[k] = shr_ai; }
        }
        if (pid_util_ok) {
            if (util_pct < 0) util_pct = 0;
            // 与 G1 同口径：多适配器/多节点取 max，不做跨适配器相加
            double& slot = out.util_by_pid[pid];
            if (util_pct > slot) slot = util_pct;
            if (util_pct > out.total_util_pct) out.total_util_pct = util_pct;
            util_any = true;
            for (size_t k = 0; k < nbuckets; k++) {
                double v = util_by[k] < 0 ? 0 : util_by[k];
                double& bs = out.adapters[k].util_by_pid[pid];
                if (v > bs) bs = v;
                if (v > out.adapters[k].total_util_pct) out.adapters[k].total_util_pct = v;
            }
        }
        if (pid_mem_ok) {
            out.mem_by_pid[pid] = { ded, shr };
            out.sys_dedicated += ded;
            out.sys_shared += shr;
            mem_any = true;
            for (size_t k = 0; k < nbuckets; k++) {
                out.adapters[k].mem_by_pid[pid] = { ded_by[k], shr_by[k] };
                out.adapters[k].sys_dedicated += ded_by[k];
                out.adapters[k].sys_shared += shr_by[k];
            }
        }
        CloseHandle(hp);
    }

    // 退场 pid 的基线清理
    for (auto it = m_g2_last_rt.begin(); it != m_g2_last_rt.end();) {
        if (!seen.count(it->first)) it = m_g2_last_rt.erase(it);
        else ++it;
    }

    // 截断 + valid 位（顶层与各桶同口径）
    GpuScopeConfig cfg = Scope();
    auto cap = [&](double v) { return (cfg.cap_100 && v > 100.0) ? 100.0 : v; };
    for (auto& kv : out.util_by_pid) kv.second = cap(kv.second);
    out.total_util_pct = cap(out.total_util_pct);
    for (auto& b : out.adapters) {
        for (auto& kv : b.util_by_pid) kv.second = cap(kv.second);
        b.total_util_pct = cap(b.total_util_pct);
    }
    out.util_valid = util_any;
    out.mem_valid = mem_any;
    out.sys_mem_valid = mem_any;
    // tick 侧节流重枚举（清单为空 = 定期重试；本路径不解析实例名，发现
    // 不了新 LUID，热插拔靠 UI 线程弹菜单前的重枚举与下次采集启动）
    if (!snap.active) MaybeRefreshAdapters(false);
    return util_any || mem_any;
}



// ============================================================
// collection — G1 PDH main path (G2 dispatched inside)
// ============================================================

void GpuCollector::Tick(GpuTickData& out,
                        const std::vector<DWORD>& pid_candidates) {
    // 关键：out 是调用方复用的 m_gpu_last。每拍必须先清零，否则
    // util_by_pid/sys_dedicated 会跨拍累加（实测症状：GPU 占用率逐拍
    // 涨到 100% 封顶、显存总量无上限上涨——2026-10-26 用户反馈修复）
    out.util_by_pid.clear();
    out.mem_by_pid.clear();
    out.total_util_pct = 0;
    out.sys_dedicated = 0;
    out.sys_shared = 0;
    out.known_engtypes.clear();
    out.adapters.clear();              // 桶随拍重建（TickG2 / 下方 G1 各自填）
    out.grade = m_grade;              // tick 线程自读（写者同线程，C-7 无竞争）
    out.unsupported_reason = m_grade_reason;
    out.util_valid = out.mem_valid = out.sys_mem_valid = false;
    if (!m_running.load()) return;

    if (m_grade == GpuGrade::G2) {
        TickG2(out, pid_candidates);
        return;
    }
    if (!m_query) return;

    // P-1 治本（2026-11-10 审查）：实例名解析缓存只增不减（GPU 视图
    // 常开时随进程生灭月级累积）——本拍出现的 pid 集作清理依据，Tick
    // 末尾淘汰已消失 pid 的实例键
    std::unordered_set<DWORD> seen_pids;

    // 本拍的显卡清单快照：非空 = 实例按 LUID 分桶，清单外的 LUID（NPU、
    // 软件渲染器）不计；为空 = 不过滤（改动前的行为）
    AdapterSnap snap;
    snap.active = TakeAdapterLuids(snap.luids);
    const size_t nbuckets = snap.luids.size();
    if (snap.active) {
        out.adapters.resize(nbuckets);
        for (size_t k = 0; k < nbuckets; k++) out.adapters[k].luid = snap.luids[k];
    }

    if (PdhCollectQueryData((PDH_HQUERY)m_query) != ERROR_SUCCESS)
        return;
    m_collections++;
    out.mem_valid = true;                 // raw counters: 1st collection suffices
    if (m_collections < 2) return;        // utilization needs 2 collections
    out.util_valid = true;

    GpuScopeConfig cfg = Scope();

    auto in_scope = [&](const std::wstring& eng) {
        if (cfg.all_engines || eng.empty()) return true;
        for (auto& e : cfg.engines)
            if (e == eng) return true;
        return false;
    };
    auto cap = [&](double v) {
        return (cfg.cap_100 && v > 100.0) ? 100.0 : v;
    };

    // ---- GPU Engine utilization: per (pid × engtype) instances ----
    // 本拍计入的引擎类型（现收，不再历史累积——显卡清单变化后不残留
    // 已消失的引擎；清单外适配器的引擎类型也不进设置页的口径列表）
    std::set<std::wstring> now_eng;
    bool saw_unknown = false;   // 本拍出现清单外的 LUID（有新卡出现）
    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items;
    if (GetFormattedArray(m_cnt_util, m_fmt_buf, items)) {
        for (auto& it : items) {
            if (!ValueOk(it.FmtValue)) continue;
            std::wstring inst = it.szName ? it.szName : L"";
            auto cached = m_eng_cache.find(inst);
            if (cached == m_eng_cache.end()) {
                EngInst parsed;
                if (!PtParseGpuCounterInstance(inst.c_str(), &parsed.pid, &parsed.luid,
                                               &parsed.eng)) {
                    m_eng_cache[inst] = EngInst{};   // negative cache
                    continue;
                }
                cached = m_eng_cache.emplace(inst, std::move(parsed)).first;
            }
            const DWORD pid = cached->second.pid;
            if (pid) seen_pids.insert(pid);
            if (!pid) continue;
            int k = -1;
            if (snap.active) {
                k = snap.Index(cached->second.luid);
                if (k < 0) { saw_unknown = true; continue; }
            }
            if (!in_scope(cached->second.eng)) continue;
            double v = it.FmtValue.doubleValue;
            if (v < 0) v = 0;
            // 口径（2026-10-26 用户反馈修正）：任务管理器 GPU 列是「该进程
            // 最忙引擎」的利用率，不是各引擎相加。求和会把 3D+Copy+Video
            // 并发引擎叠成 >100%，再被截断成 100%——WorkBuddy 等 Electron
            // 应用因此长期顶格。改为逐进程取 max；系统总量同样取 max。
            double& slot = out.util_by_pid[pid];
            if (v > slot) slot = v;
            if (v > out.total_util_pct) out.total_util_pct = v;
            if (k >= 0) {   // 本卡桶：同口径取 max
                GpuAdapterData& b = out.adapters[k];
                double& bs = b.util_by_pid[pid];
                if (v > bs) bs = v;
                if (v > b.total_util_pct) b.total_util_pct = v;
            }
            if (!cached->second.eng.empty()) now_eng.insert(cached->second.eng);
        }
        for (auto& kv : out.util_by_pid) kv.second = cap(kv.second);
        out.total_util_pct = cap(out.total_util_pct);
        for (auto& b : out.adapters) {
            for (auto& kv : b.util_by_pid) kv.second = cap(kv.second);
            b.total_util_pct = cap(b.total_util_pct);
        }
    }

    // known engtypes (本拍现收，set 自带排序) for the scope UI
    out.known_engtypes.assign(now_eng.begin(), now_eng.end());
    // B-3（2026-11-25 审查）：留档最后一份引擎表（锁内拷贝，十几个字符串，
    // 1s 一拍）——采集停了设置页还能用，见 LastEngtypes
    {
        std::lock_guard<std::mutex> lk(m_last_eng_mutex);
        m_last_engtypes = out.known_engtypes;
    }

    // ---- GPU Process Memory: (pid×LUID) 枚举 + D3DKMT 真值 ----
    // 2026-11-10 口径修复：PDH 这组 per-pid 计数器的 cooked 值是只增不减
    // 的累计假账（Starward 实测虚报 660 倍、每秒 +750MB；微软 known-issue
    // 文档在案——任务管理器详情页同源同病，性能页口径才是真值）。PDH 实例
    // 名保留：它是内核记账的 (pid×LUID) 视图清单，天然只含活跃视图（镜像
    // LUID 不会重复出现，DXGI 全枚举会双计）；数值改走 D3DKMT
    // PROCESS_SEGMENT_GROUP 的 Usage（VidMM 会计，与任务管理器性能页同源）。
    // 多显卡下实例名同时给出「该进程在哪块卡上有记账」，按 LUID 归桶。
    struct PidLuid { DWORD pid; LUID luid; int bucket; };
    std::vector<PidLuid> gpu_pairs;
    auto collect_mem = [&](void* counter) {
        if (!counter) return false;
        if (!GetFormattedArray(counter, m_fmt_buf, items)) return false;
        for (auto& it : items) {
            if (!ValueOk(it.FmtValue)) continue;
            std::wstring inst = it.szName ? it.szName : L"";
            auto cached = m_pid_cache.find(inst);
            if (cached == m_pid_cache.end()) {
                DWORD p2 = 0;
                LUID l2 = {};
                if (!PtParseGpuCounterInstance(inst.c_str(), &p2, &l2, nullptr)) {
                    m_pid_cache[inst] = { 0, LUID{} };   // negative cache
                    continue;
                }
                cached = m_pid_cache.emplace(inst, std::pair<DWORD, LUID>{ p2, l2 }).first;
            }
            const DWORD pid = cached->second.first;
            const LUID luid = cached->second.second;
            if (pid) seen_pids.insert(pid);
            if (!pid) continue;
            int k = -1;
            if (snap.active) {
                k = snap.Index(luid);
                if (k < 0) continue;   // 清单外的适配器：不计
            }
            bool dup = false;
            for (auto& x : gpu_pairs)
                if (x.pid == pid && PtLuidEq(x.luid, luid)) { dup = true; break; }
            if (!dup) gpu_pairs.push_back({ pid, luid, k });
        }
        return true;
    };
    bool mem_enum_any = collect_mem(m_cnt_mem_ded);
    if (!mem_enum_any && m_cnt_mem_shared)
        mem_enum_any = collect_mem(m_cnt_mem_shared);
    // 无 LUID 实例（ded 与 shared 计数器都缺席）也照常走 D3DKMT 吗——
    // 不：无清单则无 per-pid 维度，按无数据（mem_valid 维持 false 语义
    // 由调用方判定，这里仅不产数据）
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> mem;
    // 每块卡自己的 per-pid 显存（桶）；顶层 mem 仍是跨卡求和
    std::vector<std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>>> mem_by(nbuckets);
    for (auto& pl : gpu_pairs) {
        // per tick open/close：几十次内核调用，微秒级；SeDebug 未启用时
        // 受保护进程（dwm 等）拒开，如实缺席
        HANDLE hp = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pl.pid);
        if (!hp) continue;
        uint64_t lo = 0, nl = 0;
        if (QueryProcessSegmentUsage(hp, pl.luid, lo, nl)) {
            auto& slot = mem[pl.pid];
            slot.first += lo;    // 跨 LUID 求和（进程在多 GPU 各有记账）
            slot.second += nl;
            if (pl.bucket >= 0) {
                auto& bs = mem_by[pl.bucket][pl.pid];
                bs.first += lo;
                bs.second += nl;
            }
        }
        CloseHandle(hp);
    }
    for (auto& kv : mem)
        out.mem_by_pid[kv.first] = { kv.second.first, kv.second.second };
    for (size_t k = 0; k < nbuckets; k++)
        out.adapters[k].mem_by_pid = std::move(mem_by[k]);

    // ---- GPU Adapter Memory (system-wide, summary line) ----
    // adapter 级计数器是 gauge 真值（与任务管理器性能页一致，实测无假账）。
    // 实例名 luid_*_phys_N 无 pid_ 前缀——按 LUID 归桶，清单外的不计。
    auto collect_adapter = [&](void* counter, uint64_t& dst, uint64_t GpuAdapterData::*field) {
        if (!counter) return false;
        if (!GetFormattedArray(counter, m_fmt_buf, items)) return false;
        for (auto& it : items) {
            if (!ValueOk(it.FmtValue)) continue;
            double v = it.FmtValue.doubleValue;
            if (v <= 0) continue;
            LUID luid = {};
            PtParseGpuCounterInstance(it.szName ? it.szName : L"", nullptr, &luid, nullptr);
            int k = snap.active ? snap.Index(luid) : -1;
            if (snap.active && k < 0) continue;   // NPU / 软件渲染器的适配器显存
            dst += (uint64_t)v;
            if (k >= 0) out.adapters[k].*field += (uint64_t)v;
        }
        return true;
    };
    uint64_t adapt_ded = 0, adapt_shr = 0;
    bool adapt_ok = collect_adapter(m_cnt_adapt_ded, adapt_ded, &GpuAdapterData::sys_dedicated);
    if (m_cnt_adapt_shared)
        collect_adapter(m_cnt_adapt_shared, adapt_shr, &GpuAdapterData::sys_shared);
    if (adapt_ok) {
        out.sys_mem_valid = true;
        out.sys_dedicated += adapt_ded;
        out.sys_shared += adapt_shr;
    } else {
        // fallback: sum the per-process view (still an honest system total)
        for (auto& kv : mem) {
            out.sys_dedicated += kv.second.first;
            out.sys_shared += kv.second.second;
        }
        for (auto& b : out.adapters)
            for (auto& kv : b.mem_by_pid) {
                b.sys_dedicated += kv.second.first;
                b.sys_shared += kv.second.second;
            }
        out.sys_mem_valid = out.mem_valid;
    }

    // P-1 治本收尾：清掉本拍未出现的 pid 实例键（PDH 实例随进程退出即
    // 消失，键继续挂着只会积灰）；负缓存项（pid=0，解析失败）保留——
    // 清了每拍重新解析失败再负缓存，纯抖动
    for (auto it = m_eng_cache.begin(); it != m_eng_cache.end();)
        it = (it->second.pid && !seen_pids.count(it->second.pid))
                 ? m_eng_cache.erase(it) : ++it;
    for (auto it = m_pid_cache.begin(); it != m_pid_cache.end();)
        it = (it->second.first && !seen_pids.count(it->second.first))
                 ? m_pid_cache.erase(it) : ++it;

    // 清单维护：出现了清单外的 LUID（eGPU 热插拔 / 驱动重装后 LUID 变了）
    // → 节流重枚举；清单为空 → 定期重试。枚举会打开适配器句柄，不每拍做
    MaybeRefreshAdapters(snap.active && saw_unknown);
}

// ============================================================
// EnumerateEngines — one-shot engtype list for the options dialog (M4)
// Independent throwaway query: safe to run from the UI thread while the
// tick-thread query is live (PDH supports concurrent queries).
// ============================================================
std::vector<std::wstring> GpuCollector::EnumerateEngines() {
    std::vector<std::wstring> out;
    DWORD build = 0;
    if (!PTM_GetOSBuild(build) || build < 16299) return out;   // G2/G3：无引擎命名
    PDH_HQUERY q = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &q) != ERROR_SUCCESS) return out;
    PDH_HCOUNTER c = nullptr;
    if (AddCounter(q, kPathUtil, (void**)&c)) {
        // Utilization Percentage 是 rate 型：PDH formatted array 首拍整体
        // PDH_INVALID_DATA，实例名绑在 cooked 数组里一起拿不到——冷启动
        // （GPU tick 未跑过）直接开设置页 GPU 区块空白的根因。2026-11-19
        // 探针实测：首拍 rc=0xc0000bba，双样本后 1095 实例/13 engtype 全齐。
        // 首拍只作预热，+60ms 双样本即取（同 tick 侧 +50ms 有效实测）。
        PdhCollectQueryData(q);
        Sleep(60);
        PdhCollectQueryData(q);
        std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> items;
        std::vector<BYTE> buf;
        if (GetFormattedArray(c, buf, items)) {
            // 清单外适配器（NPU / 软件渲染器）的引擎类型不进列表——与 tick
            // 侧 known_engtypes 同口径；清单为空时不过滤
            std::vector<GpuAdapterInfo> list = Adapters();
            std::set<std::wstring> set;   // set 自带排序
            for (auto& it : items) {
                std::wstring inst = it.szName ? it.szName : L"";
                DWORD pid = 0;
                LUID luid = {};
                std::wstring eng;
                PtParseGpuCounterInstance(inst.c_str(), &pid, &luid, &eng);
                if (!pid || eng.empty()) continue;
                if (!list.empty() && PtLuidIndex(list, luid) < 0) continue;
                set.insert(eng);
            }
            out.assign(set.begin(), set.end());
        }
    }
    if (q) PdhCloseQuery(q);
    return out;
}

// B-3（2026-11-25 审查）：最后一份引擎表（tick 写 / UI 读，独立小 mutex
// 同 C-7 手法）。设置页 GPU 区块的兜底数据源，见 plugin_main 的
// EnumerateGpuEnginesForDialog
std::vector<std::wstring> GpuCollector::LastEngtypes() const {
    std::lock_guard<std::mutex> lk(m_last_eng_mutex);
    return m_last_engtypes;
}

// ============================================================
// 显卡清单（2026-12-11，多显卡切换）
// ============================================================

std::vector<GpuAdapterInfo> GpuCollector::Adapters() const {
    std::lock_guard<std::mutex> lk(m_adp_mutex);
    return m_adapters;
}

std::vector<GpuAdapterInfo> GpuCollector::RefreshAdapters() {
    // D3DKMT 枚举在锁外做（持锁路径不做重活；实测一整轮 0.053 ms）
    bool enum_ok = false;
    std::vector<GpuAdapterInfo> list = QueryGpuAdapterList(&enum_ok);
    m_adp_enum_tick.store(GetTickCount64());
    std::lock_guard<std::mutex> lk(m_adp_mutex);
    // 枚举调用失败：保留旧清单（可能是瞬时失败，清了控件会闪没）；
    // 成功但为空：这台机器上确实没有硬件渲染适配器了（卡拔光 / 只剩
    // 软件渲染器），如实清空
    if (enum_ok) {
        m_adapters = std::move(list);
        m_adp_generation.fetch_add(1);   // tick 与 UI 并发替换也不丢通知
    }
    return m_adapters;
}

// tick 线程取本拍的清单 LUID 快照。返回 false = 清单为空，调用方不过滤
bool GpuCollector::TakeAdapterLuids(std::vector<LUID>& luids) {
    std::vector<GpuAdapterInfo> list = Adapters();
    luids.clear();
    for (auto& a : list) luids.push_back(a.luid);
    return !luids.empty();
}

// tick 侧节流重枚举：saw_unknown = 本拍出现了清单外的 LUID（有新卡出现，
// 热插拔 / 驱动重装），间隔 ≥30 秒；否则只在清单为空时定期重试（60 秒）
void GpuCollector::MaybeRefreshAdapters(bool saw_unknown) {
    ULONGLONG now = GetTickCount64();
    ULONGLONG last = m_adp_enum_tick.load();
    ULONGLONG interval = saw_unknown ? kAdapterRefreshMs : kAdapterRetryMs;
    if (now - last < interval) return;
    RefreshAdapters();
}

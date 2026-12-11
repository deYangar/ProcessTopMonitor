#pragma once
// ============================================================
// gpu_adapter — 显卡适配器清单（GPU 多显卡切换功能的单一事实源）
//
// 清单 = 系统里的「硬件渲染适配器」：RenderSupported，且不是软件设备、
// 不是 ComputeOnly。排除项的实例在 PDH GPU Engine 计数器里与显卡混在
// 一起（2026-12-11 实测：NPU 的 Neural 引擎、Microsoft Basic Render
// Driver 的 3D 引擎都有 pid_ 实例），采集层按本清单过滤。
//
// 名称：KMTQAITYPE_ADAPTERREGISTRYINFO 的 AdapterString（与 DXGI 描述
// 逐字一致）。KMTQAITYPE_DRIVER_DESCRIPTION 本机不支持（0xC000000D）、
// KMTQAITYPE_QUERYREGISTRY 不可用（0xC0000034），均不用。
// 枚举：D3DKMTEnumAdapters2 + D3DKMTOpenAdapterFromLuid（官方最低
// Windows 8；Win7 是 G3 档，没有这个维度）。全部在 gdi32，零新依赖。
//
// ADAPTERTYPE 位按 Value 解析：ComputeOnly 是 bit 11（WDDM2_6 起内核
// 才填，老系统恒 0）。不改 DXGKDDI_INTERFACE_VERSION 0x6003 宏——那个
// 宏管着 D3DKMT_QUERYSTATISTICS 的布局（见 gpu_collector.cpp）。
// ============================================================
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

struct GpuAdapterInfo {
    LUID luid = {};
    std::wstring name;         // 显示名（重名时带「 #N」后缀）
    std::wstring key;          // 持久化键（PNP 硬件实例路径；取不到退化为 name）
    UINT type_flags = 0;       // D3DKMT_ADAPTERTYPE.Value 原始位
    UINT vendor_id = 0;        // PCI VendorID（取不到 = 0）
};

// ADAPTERTYPE 位（d3dkmthk.h 位序）
constexpr UINT kGpuAdpRender      = 0x001;
constexpr UINT kGpuAdpDisplay     = 0x002;
constexpr UINT kGpuAdpSoftware    = 0x004;
constexpr UINT kGpuAdpHybridDisc  = 0x010;
constexpr UINT kGpuAdpHybridInt   = 0x020;
constexpr UINT kGpuAdpIndirect    = 0x040;
constexpr UINT kGpuAdpComputeOnly = 0x800;

// 「全部 GPU」视图的持久化键值（WindowCfg.gpu）；空串 = 未设置 = 清单第一块
const wchar_t* const kGpuAdapterAll = L"all";

// 枚举到的原始适配器（API 层输出；清单构建的输入）
struct RawGpuAdapter {
    LUID luid = {};
    UINT type_flags = 0;
    bool type_ok = false;          // ADAPTERTYPE 查询是否成功
    std::wstring adapter_string;   // ADAPTERREGISTRYINFO.AdapterString
    std::wstring driver_desc;      // 软件注册表键 DriverDesc（AdapterString 为空时用）
    UINT vendor_id = 0;
    std::wstring pnp_key;          // 规范化后的 PNP 硬件实例路径（取不到为空）
};

// 纯函数：原始枚举 → 清单。入选 = 查到类型 && RenderSupported &&
// !SoftwareDevice && !ComputeOnly（类型查不到 = 判不了，不进清单）。
// 重名加「 #N」；生成持久化键。
std::vector<GpuAdapterInfo> BuildGpuAdapterList(const std::vector<RawGpuAdapter>& raw);

// 调 API 枚举全部适配器（含被排除的）。API 不可用 / 调用失败返回 false。
bool EnumRawGpuAdapters(std::vector<RawGpuAdapter>& raw);

// 枚举 + 构建。返回空表 = 调用方判定「不过滤、不显示控件」（等同改动前
// 的行为）。enum_ok 区分两种空：false = 枚举调用失败（API 不可用 / 瞬时
// 失败，调用方应保留旧清单）；true = 枚举成功但这台机器上确实没有硬件
// 渲染适配器（卡被拔光 / 只有软件渲染器）。
std::vector<GpuAdapterInfo> QueryGpuAdapterList(bool* enum_ok = nullptr);

// PDH GPU 计数器实例名解析（格式无官方文档，为社区逆向 + 2026-12-11
// 实测；各段按关键字锚定，前缀里的多余段容忍）：
//   GPU Engine:         pid_1234_luid_0x00000000_0x000151B3_phys_0_eng_0_engtype_3D
//   GPU Process Memory: pid_1234_luid_0x00000000_0x000151B3_phys_0
//   GPU Adapter Memory: luid_0x00000000_0x000151B3_phys_0
// luid 段是「高 32 位在前」（与 D3DKMT 的 LUID 一一对应，实测核对）；
// engtype 是实例名的末段。
// 返回是否拿到了非零 pid（没有 pid_ 段或 pid 为 0 = false）。三个出参
// 都可传空；实例没有 luid 段时 *luid_out 归零。
bool PtParseGpuCounterInstance(const wchar_t* inst, DWORD* pid_out, LUID* luid_out,
                               std::wstring* engtype_out);

// 清单里按持久化键找下标：键精确匹配 → 名称唯一匹配 → -1。
// key 为空或等于 kGpuAdapterAll 同样返回 -1。
int FindGpuAdapter(const std::vector<GpuAdapterInfo>& list, const std::wstring& key);

// 窗口配置的持久化键 → 选中下标（多显卡切换，每窗一份配置）：
//   空串（未设置 / 旧配置）= 清单第一块；kGpuAdapterAll = -1（全部 GPU）；
//   键匹配不上（卡拔了 / 换了插槽）= 回落第一块；清单为空恒 -1。
// normalized 非空时带回「应写回配置的键」：当前键与正式键不一致（未
// 设置、键失效、靠名称回退命中）时给出该项的正式键，调用方据此回写
// 配置并落盘；无需回写时原样带回当前键。清单为空时带回空（配置原样
// 保留，等清单就绪再解析）
int ResolveGpuSelection(const std::vector<GpuAdapterInfo>& list, const std::wstring& key,
                        std::wstring* normalized);

// TrafficMonitor 报的 GPU 温度属于清单里哪块卡（宿主硬件监控库规则：
// NVIDIA 优先 → AMD → Intel，各取监控库枚举到的第一块）。返回清单
// 下标；归属确定不了（优先厂商有多张、厂商判不出、一家都没有）= -1。
int TmGpuTempOwnerAdapter(const std::vector<GpuAdapterInfo>& list);

// ---- LUID 小工具 ----
inline bool PtLuidEq(LUID a, LUID b) {
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}
inline uint64_t PtLuidKey(LUID l) {
    return ((uint64_t)(uint32_t)l.HighPart << 32) | (uint32_t)l.LowPart;
}
inline LUID PtLuidOf(uint64_t k) {
    LUID l;
    l.HighPart = (LONG)(uint32_t)(k >> 32);
    l.LowPart = (DWORD)(uint32_t)k;
    return l;
}
// 清单里按 LUID 找下标，找不到 -1
inline int PtLuidIndex(const std::vector<GpuAdapterInfo>& list, LUID l) {
    for (size_t i = 0; i < list.size(); i++)
        if (PtLuidEq(list[i].luid, l)) return (int)i;
    return -1;
}

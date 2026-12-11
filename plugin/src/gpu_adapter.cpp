// gpu_adapter.cpp — 显卡适配器清单：API 枚举 + 纯函数构建
// 接口与取舍见 gpu_adapter.h 头注释。探针/对拍产物：
// tools/gpu_adapter_probe_20261211/（枚举形态、API 可用性、结构大小对拍）。
#include "gpu_adapter.h"
#include <winternl.h>   // NTSTATUS（LEAN_AND_MEAN 下 d3dkmthk.h 需要）
#define DXGKDDI_INTERFACE_VERSION 0x6003
#include <d3dkmthk.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <map>

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

// 模板查询封装（与 gpu_collector.cpp 的 Q 同构；那边是文件内 static，
// 这边独立一份——两处结构随各自查询类型走，不共享）
template <typename T>
NTSTATUS QueryAdapter(D3DKMT_HANDLE h, KMTQUERYADAPTERINFOTYPE t, T& out) {
    D3DKMT_QUERYADAPTERINFO q = {};
    q.hAdapter = h;
    q.Type = t;
    q.pPrivateDriverData = &out;
    q.PrivateDriverDataSize = (UINT)sizeof(out);
    return D3DKMTQueryAdapterInfo(&q);
}

// KMTQAITYPE_PHYSICALADAPTERPNPKEY（= 41，WDDM2_2 起）在 0x6003 宏下
// 既没有枚举值也没有结构定义——枚举值用数值，结构手写镜像。布局与 SDK
// 真实 D3DKMT_QUERY_PHYSICAL_ADAPTER_PNP_KEY 对拍一致：x64 = 24、x86 = 16
//（tools/gpu_adapter_probe_20261211/sizecheck_hi.cpp / compile_check.cpp）
struct PnpKeyQueryMirror {
    UINT PhysicalAdapterIndex;
    int PnPKeyType;       // 1 = D3DKMT_PNP_KEY_HARDWARE, 2 = SOFTWARE
    WCHAR* pDest;
    UINT* pCchDest;
};
static_assert(sizeof(PnpKeyQueryMirror) == (sizeof(void*) == 8 ? 24u : 16u),
              "PNP key query layout must match d3dkmthk.h");
constexpr int kKmtqaiPhysicalAdapterPnpKey = 41;
constexpr int kPnpKeyHardware = 1;
constexpr int kPnpKeySoftware = 2;

// PNP 键原始形态（2026-12-11 实测）：
//   \REGISTRY\MACHINE\SYSTEM\ControlSet001\Enum\PCI\VEN_8086&DEV_7D67&
//   SUBSYS_50001D05&REV_06\3&11583659&0&10\Device Parameters
// 规范化 = 只留 \Enum\ 之后的设备节点路径：ControlSetNNN 会变（系统
// 重装 / LastKnownGood），「\Device Parameters」是查询目标的子键不是设备
// 身份的一部分。规范化后的路径跨重启稳定，作持久化键。
std::wstring NormalizePnpKey(const wchar_t* s) {
    std::wstring w = s ? s : L"";
    const wchar_t* tail = L"\\Device Parameters";
    size_t t = w.rfind(tail);
    if (t != std::wstring::npos && t + wcslen(tail) == w.size()) w.resize(t);
    size_t e = w.find(L"\\Enum\\");
    if (e != std::wstring::npos) return w.substr(e + 6);
    return w;
}

// PNP SOFTWARE 键指向驱动软件注册表键，原始形态带 \REGISTRY\MACHINE\
// 前缀（注册表 API 不认这种根）——转成 HKLM 下的相对路径读值
std::wstring ReadRegUnderMachine(const std::wstring& pnp_key, const wchar_t* value) {
    const wchar_t* machine = L"\\REGISTRY\\MACHINE\\";
    if (pnp_key.rfind(machine, 0) != 0) return {};
    std::wstring sub = pnp_key.substr(wcslen(machine));
    HKEY h;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, sub.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS)
        return {};
    wchar_t buf[512];
    DWORD size = sizeof(buf), type = 0;
    std::wstring out;
    if (RegQueryValueExW(h, value, nullptr, &type, (BYTE*)buf, &size) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && size >= sizeof(wchar_t)) {
        out.assign(buf, size / sizeof(wchar_t));
        while (!out.empty() && out.back() == L'\0') out.pop_back();
    }
    RegCloseKey(h);
    return out;
}

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// 显卡厂商（TrafficMonitor 硬件监控库的三分类）
enum { kVendorNone = 0, kVendorNvidia, kVendorAmd, kVendorIntel };

int VendorOf(const GpuAdapterInfo& a) {
    // PCI VendorID 优先：NVIDIA / AMD(含 ATI) / Intel
    switch (a.vendor_id) {
    case 0x10DE: return kVendorNvidia;
    case 0x1002: case 0x1022: return kVendorAmd;
    case 0x8086: return kVendorIntel;
    case 0: break;            // 没取到（老系统无此查询 / 驱动不支持）：看名称
    default: return kVendorNone;
    }
    std::wstring n = ToLower(a.name);
    auto has = [&](const wchar_t* sub) { return n.find(sub) != std::wstring::npos; };
    if (has(L"nvidia") || has(L"geforce") || has(L"quadro") || has(L"tesla") ||
        has(L"rtx") || has(L"nvs "))
        return kVendorNvidia;
    if (has(L"radeon") || has(L"amd") || has(L"ati ") || has(L"firepro"))
        return kVendorAmd;
    if (has(L"intel"))
        return kVendorIntel;
    return kVendorNone;
}

// 测试钩子（与 PTM_GPU_FORCE_G2 同类）：PTM_GPU_TEST_KEEP=<名称子串,名称子串…>
// 让清单只保留名称含任一子串的项——「只有一块卡」「三块卡」这些界面分支
// 在双卡机器上无法自然出现，靠它验证。正常启动不设 = 零影响。环境变量
// 在进程启动后不变，只读一次。
void ApplyTestKeep(std::vector<GpuAdapterInfo>& list) {
    static const std::vector<std::wstring> keep = [] {
        std::vector<std::wstring> out;
        wchar_t buf[512];
        DWORD n = GetEnvironmentVariableW(L"PTM_GPU_TEST_KEEP", buf, 512);
        if (n == 0 || n >= 512) return out;
        std::wstring s(buf, n);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t c = s.find(L',', pos);
            if (c == std::wstring::npos) c = s.size();
            std::wstring one = s.substr(pos, c - pos);
            size_t b = one.find_first_not_of(L" \t");
            size_t e = one.find_last_not_of(L" \t");
            if (b != std::wstring::npos) out.push_back(ToLower(one.substr(b, e - b + 1)));
            pos = c + 1;
        }
        return out;
    }();
    if (keep.empty()) return;
    std::vector<GpuAdapterInfo> kept;
    for (auto& a : list) {
        std::wstring low = ToLower(a.name);
        bool hit = false;
        for (auto& k : keep)
            if (low.find(k) != std::wstring::npos) { hit = true; break; }
        if (hit) kept.push_back(a);
    }
    list.swap(kept);
}

} // namespace

// ============================================================
// API 枚举
// ============================================================

bool EnumRawGpuAdapters(std::vector<RawGpuAdapter>& raw) {
    raw.clear();
    // 官方两次调用约定：pAdapters = nullptr 取适配器上限，再带缓冲取全量
    D3DKMT_ENUMADAPTERS2 probe = {};
    probe.pAdapters = nullptr;
    if (D3DKMTEnumAdapters2(&probe) != 0) return false;
    ULONG cap = probe.NumAdapters;
    if (cap == 0) return false;
    if (cap > 64) cap = 64;   // 防御：dxgkrn 适配器链表上限 16
    std::vector<D3DKMT_ADAPTERINFO> buf(cap);
    D3DKMT_ENUMADAPTERS2 e = {};
    e.NumAdapters = cap;
    e.pAdapters = buf.data();
    if (D3DKMTEnumAdapters2(&e) != 0) return false;
    if (e.NumAdapters > cap) e.NumAdapters = cap;
    raw.reserve(e.NumAdapters);

    for (ULONG i = 0; i < e.NumAdapters; i++) {
        D3DKMT_OPENADAPTERFROMLUID oa = {};
        oa.AdapterLuid = buf[i].AdapterLuid;
        // 打不开（适配器刚被移除 / LUID 失效）：如实缺席，不进清单
        if (D3DKMTOpenAdapterFromLuid(&oa) != 0) continue;
        D3DKMT_HANDLE h = oa.hAdapter;
        RawGpuAdapter r;
        r.luid = buf[i].AdapterLuid;
        {
            D3DKMT_ADAPTERTYPE at = {};
            if (QueryAdapter(h, KMTQAITYPE_ADAPTERTYPE, at) == 0) {
                r.type_ok = true;
                r.type_flags = at.Value;
            }
        }
        {
            D3DKMT_ADAPTERREGISTRYINFO ri = {};
            if (QueryAdapter(h, KMTQAITYPE_ADAPTERREGISTRYINFO, ri) == 0)
                r.adapter_string.assign(ri.AdapterString,
                                        wcsnlen(ri.AdapterString, MAX_PATH));
        }
        {
            // KMTQAITYPE_PHYSICALADAPTERDEVICEIDS（WDDM2_0 起；Win8 取不到）
            D3DKMT_QUERY_DEVICE_IDS di = {};
            di.PhysicalAdapterIndex = 0;
            if (QueryAdapter(h, KMTQAITYPE_PHYSICALADAPTERDEVICEIDS, di) == 0)
                r.vendor_id = di.DeviceIds.VendorID;
        }
        {   // PNP 键（Win10 1703 起；更老系统查询失败 → 键退化为名称）
            wchar_t pbuf[512] = {};
            UINT cch = 512;
            PnpKeyQueryMirror pk = { 0, kPnpKeyHardware, pbuf, &cch };
            if (QueryAdapter(h, static_cast<KMTQUERYADAPTERINFOTYPE>(kKmtqaiPhysicalAdapterPnpKey),
                             pk) == 0 && pbuf[0])
                r.pnp_key = NormalizePnpKey(pbuf);
            wchar_t sbuf[512] = {};
            cch = 512;
            PnpKeyQueryMirror sk = { 0, kPnpKeySoftware, sbuf, &cch };
            if (QueryAdapter(h, static_cast<KMTQUERYADAPTERINFOTYPE>(kKmtqaiPhysicalAdapterPnpKey),
                             sk) == 0 && sbuf[0])
                r.driver_desc = ReadRegUnderMachine(sbuf, L"DriverDesc");
        }
        D3DKMT_CLOSEADAPTER ca = {};
        ca.hAdapter = h;
        D3DKMTCloseAdapter(&ca);
        raw.push_back(std::move(r));
    }
    return true;
}

// ============================================================
// 纯函数：清单构建 / 查找 / 温度归属
// ============================================================

std::vector<GpuAdapterInfo> BuildGpuAdapterList(const std::vector<RawGpuAdapter>& raw) {
    std::vector<GpuAdapterInfo> out;
    std::map<std::wstring, int> name_count;
    for (const auto& r : raw) {
        // 类型查不到 = 判不了是不是显卡（软件设备/计算专用设备都可能
        // 查失败），不进清单——宁可不显示切换，不把 NPU 当显卡
        if (!r.type_ok) continue;
        if (!(r.type_flags & kGpuAdpRender)) continue;
        if (r.type_flags & kGpuAdpComputeOnly) continue;   // NPU 等计算专用设备
        if (r.type_flags & kGpuAdpSoftware) continue;      // Basic Render Driver
        GpuAdapterInfo a;
        a.luid = r.luid;
        a.type_flags = r.type_flags;
        a.vendor_id = r.vendor_id;
        if (!r.adapter_string.empty()) a.name = r.adapter_string;
        else if (!r.driver_desc.empty()) a.name = r.driver_desc;
        else {
            // 名称全取不到：序号占位（按清单顺序，1 起）
            wchar_t tmp[32];
            swprintf_s(tmp, 32, L"GPU %d", (int)out.size() + 1);
            a.name = tmp;
        }
        name_count[a.name]++;
        out.push_back(std::move(a));
    }
    // 重名（多张同型号卡）加「 #N」，全部都加（两张同型号：#1 / #2）
    std::map<std::wstring, int> seen;
    for (auto& a : out) {
        if (name_count[a.name] <= 1) continue;
        wchar_t suf[16];
        swprintf_s(suf, 16, L" #%d", ++seen[a.name]);
        a.name += suf;
    }
    // 持久化键：PNP 硬件实例路径优先（跨重启稳定；LUID 每次开机可能变）
    for (auto& a : out) {
        a.key = a.name;
        for (const auto& r : raw) {
            if (!PtLuidEq(r.luid, a.luid)) continue;
            if (!r.pnp_key.empty()) a.key = r.pnp_key;
            break;
        }
    }
    return out;
}

std::vector<GpuAdapterInfo> QueryGpuAdapterList(bool* enum_ok) {
    std::vector<RawGpuAdapter> raw;
    if (!EnumRawGpuAdapters(raw)) {
        if (enum_ok) *enum_ok = false;
        return {};
    }
    if (enum_ok) *enum_ok = true;
    std::vector<GpuAdapterInfo> list = BuildGpuAdapterList(raw);
    ApplyTestKeep(list);
    return list;
}

bool PtParseGpuCounterInstance(const wchar_t* inst, DWORD* pid_out, LUID* luid_out,
                               std::wstring* engtype_out) {
    if (pid_out) *pid_out = 0;
    if (luid_out) luid_out->HighPart = luid_out->LowPart = 0;
    if (engtype_out) engtype_out->clear();
    if (!inst) return false;
    std::wstring s(inst);
    size_t p = s.find(L"pid_");
    size_t from = (p == std::wstring::npos) ? 0 : p;
    bool has_pid = false;
    if (p != std::wstring::npos) {
        DWORD pid = (DWORD)wcstoul(s.c_str() + p + 4, nullptr, 10);
        if (pid_out) *pid_out = pid;
        has_pid = pid != 0;
    }
    size_t l = s.find(L"luid_0x", from);
    if (l != std::wstring::npos && luid_out) {
        // "luid_0x" 共 7 个字符；偏移少一位会读到 'x'，高 32 位恒为 0
        //（双卡机器 LUID 高位恰好都是 0，实机对拍发现不了，单测抓到）
        LUID luid = {};
        luid.HighPart = (LONG)wcstoul(s.c_str() + l + 7, nullptr, 16);
        size_t u = s.find(L"_0x", l + 7);
        if (u != std::wstring::npos)
            luid.LowPart = (DWORD)wcstoul(s.c_str() + u + 3, nullptr, 16);
        *luid_out = luid;
    }
    size_t e = s.find(L"engtype_", from);
    // engtype 是实例名的末段（实测格式如此），值本身可含下划线与数字
    //（Video_Processing、JPEG_Decode_1）——取到末尾
    if (e != std::wstring::npos && engtype_out) *engtype_out = s.substr(e + 8);
    return has_pid;
}

int FindGpuAdapter(const std::vector<GpuAdapterInfo>& list, const std::wstring& key) {
    if (key.empty() || key == kGpuAdapterAll) return -1;
    for (size_t i = 0; i < list.size(); i++)
        if (list[i].key == key) return (int)i;
    // 回退：键对不上（PNP 路径变了 / 卡换了插槽）时按名称找，唯一命中才算
    int hit = -1;
    for (size_t i = 0; i < list.size(); i++) {
        if (list[i].name != key) continue;
        if (hit >= 0) return -1;   // 重名：对不上号
        hit = (int)i;
    }
    return hit;
}

int ResolveGpuSelection(const std::vector<GpuAdapterInfo>& list, const std::wstring& key,
                        std::wstring* normalized) {
    if (normalized) normalized->clear();
    if (list.empty()) return -1;
    if (key == kGpuAdapterAll) {
        if (normalized) *normalized = key;
        return -1;
    }
    int idx = FindGpuAdapter(list, key);
    if (idx < 0) idx = 0;
    if (normalized) *normalized = list[idx].key;
    return idx;
}

int TmGpuTempOwnerAdapter(const std::vector<GpuAdapterInfo>& list) {
    // 宿主规则（OpenHardwareMonitorImp.cpp GetHardwareInfo）：NVIDIA 有
    // 就取第一块 NVIDIA，没有才看 AMD，再没有才看 Intel
    static const int order[] = { kVendorNvidia, kVendorAmd, kVendorIntel };
    for (int v : order) {
        int first = -1, count = 0;
        for (size_t i = 0; i < list.size(); i++) {
            if (VendorOf(list[i]) != v) continue;
            if (first < 0) first = (int)i;
            count++;
        }
        if (count == 1) return first;
        // 该厂商多张：宿主取的是监控库枚举的第一块，与本清单顺序无关，
        // 对不上号——归「确定不了」
        if (count > 1) return -1;
    }
    return -1;
}

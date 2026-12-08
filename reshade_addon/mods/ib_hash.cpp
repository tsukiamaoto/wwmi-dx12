// ib_hash.cpp -- see ib_hash.h. GPU crc32c of the char VB prefix (in-place SRV read, slice CRCs read
// back and combined here) + CPU desc chain = 3dmigoto's ini `hash=`. Bounded: a pair of dispatches per distinct
// (res,offset,byteLen), cached.
#include "ib_hash.h"
#include "wwmi_runtime.h" // WwmiReadFile / WwmiMakeBuffer
#include "../migoto/port_api.h"
#include "../instrumentation/diag_gate.h"
#include "../addon/addon.h"
#include "mods_toggles.h"
#include "../instrumentation/gpu_timer.h"
#include "../hooks/resource_tracker.h" // ResourceTracker::StateOf: the state the game's barriers left a buffer in
#include "../migoto/dx12_bridge.h" // kResStateUnknown
#include "../core/log.h"
#include "../core/d3d12_barrier.h"
#include "../core/frame_clock.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <wrl.h>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <atomic>

ModsToggles g_mods_toggles;

using Microsoft::WRL::ComPtr;

namespace {
std::shared_mutex g_mtx; // shared for the per-draw cache read, exclusive for every change
bool g_ready = false;
bool g_failed = false;
std::atomic<bool> g_ready_fast{ false }; // g_ready, readable without g_mtx
ComPtr<ID3D12RootSignature> g_rs;
ComPtr<ID3D12PipelineState> g_pso;
ComPtr<ID3D12Resource> g_out; // DEFAULT UAV
ComPtr<ID3D12Resource> g_rb; // READBACK
ID3D12Fence* g_fence = nullptr; // the present pass's fence and the value that completes the recorded list
UINT64 g_fv = 0;

struct Job {
    ID3D12Resource* ib;
    ID3D12Resource* vb;
    uint32_t ib_off;
    uint32_t ib_bytes;
    uint32_t idx_size;
    uint32_t vb_off;
    uint32_t vb_stride;
    uint64_t vb_va;
    bool priority = false;
    bool small_mesh = false;
};
struct InflightSlot {
    Job job = {};
    bool stale = false; // its region was rewritten while it computed: do not cache
    uint64_t out_offset = 0;
    uint32_t groups = 0;
    uint64_t ext = 0; // vb view extent (vbW - vb_off)
};
std::vector<Job> g_pending;
std::vector<Job> g_small_pending; // LookupSmall's jobs: recorded when g_pending is empty
std::unordered_set<uint64_t> g_small_queued; // their vb_va
struct Cached {
    uint32_t hash;
    uint32_t ib_bytes; // the index extent the hash was taken over
    uint32_t recheck_frame = 0; // a small mesh's take still unconfirmed: hashed again from this frame
    uint32_t changes = 0; // how often the takes of this small mesh disagreed in a row
    bool small_mesh = false;
};
std::map<uint64_t, Cached> g_cache;
// A memo entry stands while the generation of its address's bucket is the one it was taken under: a change to one
// cached mesh resets the memos of the meshes in its bucket only.
constexpr size_t kGenBuckets = 4096;
std::atomic<uint32_t> g_bucket_gen[kGenBuckets] = {};

std::atomic<uint32_t>& GenOf(uint64_t vb_va)
{
    return g_bucket_gen[((vb_va >> 8) ^ (vb_va >> 20) ^ (vb_va >> 32)) & (kGenBuckets - 1)];
}
enum MemoWait : uint8_t { kWaitNone, kWaitLookup, kWaitPriority, kWaitSmall };
struct LookupMemo {
    uint64_t vb_va;
    uint32_t hash;
    uint32_t ib_bytes;
    uint32_t gen;
    uint32_t recheck_frame;
    uint32_t frame; // a waiting entry stands for this frame only
    MemoWait wait; // the hash is queued or in flight: the answer meanwhile, as that lookup gave it
};
constexpr uint32_t kSmallRecheckFrames = 30;
constexpr uint32_t kSmallRecheckDoublings = 7;

bool RecheckDue(uint32_t recheck_frame)
{
    return recheck_frame && g_frame_id >= recheck_frame;
}
constexpr size_t kMemoSlots = 4096;
thread_local std::unique_ptr<LookupMemo[]> t_memo;

LookupMemo& MemoFor(uint64_t vb_va)
{
    if (!t_memo) t_memo = std::make_unique<LookupMemo[]>(kMemoSlots);
    return t_memo[(size_t)(((vb_va >> 8) * 0x9E3779B97F4A7C15ull) >> 52)];
}

bool MemoStands(const LookupMemo& m, uint64_t vb_va, uint32_t gen, MemoWait wait)
{
    if (m.vb_va != vb_va || m.gen != gen) return false;
    const bool same_wait = m.wait == wait || (wait == kWaitLookup && m.wait == kWaitPriority);
    return m.wait == kWaitNone || (same_wait && m.frame == g_frame_id);
}

void MemoWaiting(LookupMemo& m, uint64_t vb_va, uint32_t meanwhile, uint32_t ib_bytes, uint32_t gen, MemoWait wait)
{
    m = LookupMemo{ vb_va, meanwhile, ib_bytes, gen, 0, g_frame_id, wait };
}
enum BumpCause { kBumpChanged, kBumpRecheck, kBumpFreed, kBumpCauses };
#ifdef WWMI_DEBUG
enum MissCause { kMissEmpty, kMissOtherMesh, kMissStale, kMissWider, kMissRecheck, kMissUncached, kMissCauses };
std::atomic<uint32_t> g_rate_misses[kMissCauses] = {};
std::atomic<uint32_t> g_rate_bumps[kBumpCauses] = {};
#endif

void BumpGen(uint64_t vb_va, BumpCause cause)
{
    GenOf(vb_va).fetch_add(1, std::memory_order_acq_rel);
#ifdef WWMI_DEBUG
    g_rate_bumps[cause].fetch_add(1, std::memory_order_relaxed);
#else
    (void)cause;
#endif
}

#ifdef WWMI_DEBUG
MissCause MemoMiss(const LookupMemo& m, uint64_t vb_va, uint32_t gen, MissCause last)
{
    if (m.vb_va != vb_va) return m.vb_va ? kMissOtherMesh : kMissEmpty;
    return m.gen != gen ? kMissStale : last;
}

void NoteMiss(MissCause memo, bool cached)
{
    g_rate_misses[cached ? memo : kMissUncached].fetch_add(1, std::memory_order_relaxed);
}
#endif

bool MemoGoesStale(const Cached& was, const Cached& now)
{
    if (was.hash != now.hash || now.ib_bytes < was.ib_bytes) return true;
    return now.recheck_frame && (!was.recheck_frame || now.recheck_frame < was.recheck_frame);
}

void StoreLocked(uint64_t vb_va, const Cached& c)
{
    const auto [it, fresh] = g_cache.try_emplace(vb_va, c);
    if (fresh) return;
    const Cached was = it->second;
    it->second = c;
    if (!MemoGoesStale(was, c)) return;
    BumpGen(vb_va, was.hash != c.hash || c.ib_bytes < was.ib_bytes ? kBumpChanged : kBumpRecheck);
}
// Up to kBatchMax hashes in flight per present (NON-BLOCKING: dispatch, read results once fence passes).
static constexpr uint32_t kBatchMax = 8;
bool g_inflight = false;
UINT64 g_inflight_fv = 0;
std::vector<InflightSlot> g_inflight_slots;
bool g_recorded = false; // Record wrote dispatches this frame; Submitted names their fence
LARGE_INTEGER g_inflight_t0 = {};

bool InflightHasLocked(uint64_t vb_va)
{
    if (!g_inflight) return false;
    for (const InflightSlot& s : g_inflight_slots)
        if (s.job.vb_va == vb_va) return true;
    return false;
}
std::atomic<uint32_t> g_ibhash_slow_logged{ 0 };
std::atomic<uint32_t> g_ibhash_skip_logged{ 0 };
LARGE_INTEGER g_rate_t0 = {};
uint32_t g_rate_jobs = 0;
uint32_t g_rate_slow = 0;
uint64_t g_rate_bytes = 0;
double g_rate_max_ms = 0.0;

double QpcMs(const LARGE_INTEGER& a, const LARGE_INTEGER& b)
{
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)fq.QuadPart;
}

// THE SHADER'S OUTPUT: a header and one (crc, bytes) per thread of the slice pass. See IbVbHash.hlsl.
static constexpr uint32_t kThreads = 1024;
static constexpr uint64_t kSlice = 4096;

uint32_t SliceGroups(uint64_t vb_extent)
{
    const uint64_t bytes = (std::min)(vb_extent, (uint64_t)0xFFFFFFFFu);
    const uint64_t per_group = kThreads * kSlice;
    return (uint32_t)(std::max)((bytes + per_group - 1) / per_group, (uint64_t)1);
}

uint64_t OutBytes(uint32_t slices)
{
    return 8 + (uint64_t)slices * 8;
}

uint64_t g_out_bytes = 0;
uint64_t g_inflight_bytes = 0;

bool EnsureOut(ID3D12Device* dev, uint64_t bytes)
{
    if (bytes <= g_out_bytes) return true;
    ComPtr<ID3D12Resource> out = WwmiMakeBuffer(dev, bytes, D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> rb =
        WwmiMakeBuffer(dev, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!out || !rb) return false;
    g_out = out;
    g_rb = rb;
    g_out_bytes = bytes;
    return true;
}

uint32_t gf2_times(const uint32_t* mat, uint32_t vec)
{
    uint32_t sum = 0;
    for (; vec; vec >>= 1, ++mat)
        if (vec & 1u) sum ^= *mat;
    return sum;
}

void gf2_square(uint32_t* square, const uint32_t* mat)
{
    for (int n = 0; n < 32; ++n) square[n] = gf2_times(mat, mat[n]);
}

struct CombineOp {
    uint64_t len = 0;
    uint32_t m[32] = {};

    uint32_t operator()(uint32_t crc1, uint32_t crc2, uint64_t len2)
    {
        if (len2 == 0) return crc1;
        if (len2 != len) {
            len = len2;
            build(len2);
        }
        return gf2_times(m, crc1) ^ crc2;
    }

    void build(uint64_t bytes)
    {
        uint32_t base[32];
        uint32_t sq[32];
        uint32_t acc[32];
        base[0] = 0x82F63B78u; // one zero bit: the reflected polynomial
        for (int n = 1; n < 32; ++n) base[n] = 1u << (n - 1);
        for (int k = 0; k < 3; ++k) { // 8 bits
            gf2_square(sq, base);
            for (int n = 0; n < 32; ++n) base[n] = sq[n];
        }
        for (int n = 0; n < 32; ++n) m[n] = 1u << n; // identity
        for (;;) {
            if (bytes & 1u) {
                for (int n = 0; n < 32; ++n) acc[n] = gf2_times(base, m[n]);
                for (int n = 0; n < 32; ++n) m[n] = acc[n];
            }
            bytes >>= 1;
            if (!bytes) break;
            gf2_square(sq, base);
            for (int n = 0; n < 32; ++n) base[n] = sq[n];
        }
    }
};

uint32_t chain_desc(uint32_t data_crc, uint32_t byteWidth)
{
    uint32_t desc[6] = { byteWidth, 0u, 0x9u, 0u, 0u, 0u };
    return PortApi::Crc32c(data_crc, desc, sizeof(desc));
}
}

namespace IbHash {

bool Init(ID3D12Device* dev)
{
    if (g_ready_fast.load(std::memory_order_acquire)) return true;
    std::unique_lock l(g_mtx);
    if (g_ready) return true;
    if (g_failed || !dev) return false;
    D3D12_ROOT_PARAMETER rp[4] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.Num32BitValues = 7;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[1].Descriptor.ShaderRegister = 0; // t0 = IB
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[2].Descriptor.ShaderRegister = 1; // t1 = VB
    rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[3].Descriptor.ShaderRegister = 0; // u0 = out (crc,vbBytes)
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 4;
    rsd.pParameters = rp;
    ComPtr<ID3DBlob> bl;
    ComPtr<ID3DBlob> er;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &bl, &er))) {
        logger::write("IbHash: rootsig fail");
        g_failed = true;
        return false;
    }
    if (FAILED(dev->CreateRootSignature(0, bl->GetBufferPointer(), bl->GetBufferSize(), IID_PPV_ARGS(&g_rs)))) {
        g_failed = true;
        return false;
    }
    auto cso = WwmiReadFile((g_addon.cso_dir + L"\\IbVbHash.cso").c_str());
    if (cso.empty()) {
        logger::write("IbHash: IbVbHash.cso missing");
        g_failed = true;
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_rs.Get();
    pd.CS.pShaderBytecode = cso.data();
    pd.CS.BytecodeLength = cso.size();
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso)))) {
        logger::write("IbHash: PSO fail");
        g_failed = true;
        return false;
    }
    if (!EnsureOut(dev, OutBytes(kThreads))) {
        g_failed = true;
        return false;
    }
    g_ready = true;
    g_ready_fast.store(true, std::memory_order_release);
    logger::write("IbHash: initialized (GPU crc32c, batched up to %u per present)", kBatchMax);
    return true;
}

uint32_t Lookup(ID3D12Resource* ib_res, uint32_t ib_off, uint32_t ib_bytes, uint32_t idx_size, ID3D12Resource* vb_res,
    uint32_t vb_off, uint32_t vb_stride, bool grow)
{
    if (!ib_res || !vb_res || !ib_bytes || !idx_size || !vb_stride) return 0;
    if (!Init(g_addon.d3d12_device)) return 0;
    uint64_t vb_va = vb_res->GetGPUVirtualAddress() + vb_off; // UNIQUE per char (pooled VBs)
    LookupMemo& m = MemoFor(vb_va);
    const uint32_t gen = GenOf(vb_va).load(std::memory_order_acquire);
    const bool priority = !grow; // matched mod component lookups jump ahead of background probes
    const MemoWait lookup_wait = priority ? kWaitPriority : kWaitLookup;
    if (MemoStands(m, vb_va, gen, lookup_wait) && !(grow && (m.hash || m.wait) && ib_bytes > m.ib_bytes))
        return m.hash;
#ifdef WWMI_DEBUG
    const MissCause memo_miss = MemoMiss(m, vb_va, gen, kMissWider);
#endif
    uint32_t meanwhile = 0;
    {
        std::shared_lock l(g_mtx); // the hot path: a cached hash, read in parallel
        auto it = g_cache.find(vb_va);
#ifdef WWMI_DEBUG
        NoteMiss(memo_miss, it != g_cache.end());
#endif
        const bool further = grow && it != g_cache.end() && it->second.hash && ib_bytes > it->second.ib_bytes;
        if (it != g_cache.end() && !further) {
            m = LookupMemo{ vb_va, it->second.hash, it->second.ib_bytes, gen, it->second.recheck_frame, 0, kWaitNone };
            return it->second.hash;
        }
        meanwhile = further ? it->second.hash : 0;
        if (InflightHasLocked(vb_va)) { // being computed
            MemoWaiting(m, vb_va, meanwhile, ib_bytes, gen, lookup_wait);
            return meanwhile;
        }
    }
    std::unique_lock l(g_mtx);
    if (InflightHasLocked(vb_va)) {
        MemoWaiting(m, vb_va, meanwhile, ib_bytes, gen, lookup_wait);
        return meanwhile;
    }
    for (size_t i = 0; i < g_pending.size(); ++i) {
        if (g_pending[i].vb_va == vb_va) { // dedup pending; a queued job may still widen or promote
            if (grow && ib_bytes > g_pending[i].ib_bytes) g_pending[i].ib_bytes = ib_bytes;
            if (priority && !g_pending[i].priority) {
                Job promoted = g_pending[i];
                promoted.priority = true;
                g_pending.erase(g_pending.begin() + (ptrdiff_t)i);
                auto pos = g_pending.begin();
                while (pos != g_pending.end() && pos->priority) ++pos;
                g_pending.insert(pos, promoted);
            }
            MemoWaiting(m, vb_va, meanwhile, ib_bytes, gen, lookup_wait);
            return meanwhile;
        }
    }
    if (g_pending.size() < (priority ? 64u : 32u)) {
        ib_res->AddRef();
        vb_res->AddRef();
        Job job{ ib_res, vb_res, ib_off, ib_bytes, idx_size, vb_off, vb_stride, vb_va, priority };
        if (priority) {
            auto pos = g_pending.begin();
            while (pos != g_pending.end() && pos->priority) ++pos;
            g_pending.insert(pos, job);
        } else {
            g_pending.push_back(job);
        }
    }
    MemoWaiting(m, vb_va, meanwhile, ib_bytes, gen, lookup_wait);
    return meanwhile;
}

uint32_t LookupSmall(ID3D12Resource* ib_res, uint32_t ib_off, uint32_t ib_bytes, uint32_t idx_size,
    ID3D12Resource* vb_res, uint32_t vb_off, uint32_t vb_stride)
{
    if (!ib_res || !vb_res || !ib_bytes || !idx_size || !vb_stride) return 0;
    if (!Init(g_addon.d3d12_device)) return 0;
    const uint64_t vb_va = vb_res->GetGPUVirtualAddress() + vb_off;
    LookupMemo& m = MemoFor(vb_va);
    const uint32_t gen = GenOf(vb_va).load(std::memory_order_acquire);
    if (MemoStands(m, vb_va, gen, kWaitSmall) && (m.wait || !RecheckDue(m.recheck_frame))) return m.hash;
#ifdef WWMI_DEBUG
    const MissCause memo_miss = MemoMiss(m, vb_va, gen, kMissRecheck);
#endif
    uint32_t kept = 0;
    {
        std::shared_lock l(g_mtx);
        const bool busy = InflightHasLocked(vb_va) || g_small_queued.count(vb_va);
        auto it = g_cache.find(vb_va);
#ifdef WWMI_DEBUG
        NoteMiss(memo_miss, it != g_cache.end());
#endif
        if (it != g_cache.end()) {
            if (busy && RecheckDue(it->second.recheck_frame)) {
                MemoWaiting(m, vb_va, it->second.hash, ib_bytes, gen, kWaitSmall);
                return it->second.hash;
            }
            m = LookupMemo{ vb_va, it->second.hash, it->second.ib_bytes, gen, it->second.recheck_frame, 0, kWaitNone };
            if (!RecheckDue(it->second.recheck_frame)) return it->second.hash;
            kept = it->second.hash;
        } else if (busy) {
            MemoWaiting(m, vb_va, 0, ib_bytes, gen, kWaitSmall);
            return 0;
        }
    }
    D3D12_HEAP_PROPERTIES hp = {};
    D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
    const bool cpu_written = SUCCEEDED(vb_res->GetHeapProperties(&hp, &hf)) && hp.Type != D3D12_HEAP_TYPE_DEFAULT;
    std::unique_lock l(g_mtx);
    if (InflightHasLocked(vb_va) || g_small_queued.count(vb_va)) {
        MemoWaiting(m, vb_va, kept, ib_bytes, gen, kWaitSmall);
        return kept;
    }
    auto it = g_cache.find(vb_va);
    if (it != g_cache.end() && !RecheckDue(it->second.recheck_frame)) return it->second.hash;
    if (it == g_cache.end() && cpu_written) {
        StoreLocked(vb_va, Cached{ 0, ib_bytes });
        return 0;
    }
    MemoWaiting(m, vb_va, kept, ib_bytes, gen, kWaitSmall);
    for (const Job& j : g_pending)
        if (j.vb_va == vb_va) return kept;
    ib_res->AddRef();
    vb_res->AddRef();
    g_small_pending.push_back({ ib_res, vb_res, ib_off, ib_bytes, idx_size, vb_off, vb_stride, vb_va, false, true });
    g_small_queued.insert(vb_va);
    return kept;
}

#ifdef WWMI_DEBUG
std::string PoisonSmall(uint64_t vb_va)
{
    std::unique_lock l(g_mtx);
    auto it = g_cache.find(vb_va);
    if (it == g_cache.end() || !it->second.small_mesh) return "ERR no small-mesh hash kept for that address";
    const uint32_t was = it->second.hash;
    it->second.hash = ~was;
    it->second.recheck_frame = g_frame_id + kSmallRecheckFrames;
    it->second.changes = 0;
    BumpGen(vb_va, kBumpChanged);
    char out[160];
    std::snprintf(out, sizeof out, "%llx: kept %08x, now %08x until its re-hash from frame %u",
        (unsigned long long)vb_va, was, ~was, it->second.recheck_frame);
    logger::write("PIPE: smallpoison %s", out);
    return out;
}
#endif

void ForgetRange(uint64_t va, uint64_t bytes)
{
    if (!va || !bytes) return;
    {
        std::shared_lock l(g_mtx);
        bool hit = g_cache.lower_bound(va) != g_cache.lower_bound(va + bytes);
        for (size_t i = 0; i < g_inflight_slots.size() && !hit; ++i)
            hit = g_inflight_slots[i].job.vb_va >= va && g_inflight_slots[i].job.vb_va < va + bytes;
        for (size_t i = 0; i < g_pending.size() && !hit; ++i)
            hit = g_pending[i].vb_va >= va && g_pending[i].vb_va < va + bytes;
        for (size_t i = 0; i < g_small_pending.size() && !hit; ++i)
            hit = g_small_pending[i].vb_va >= va && g_small_pending[i].vb_va < va + bytes;
        if (!hit) return;
    }
    std::vector<Job> dropped;
    {
        std::unique_lock l(g_mtx);
        const auto first = g_cache.lower_bound(va);
        const auto last = g_cache.lower_bound(va + bytes);
        for (auto it = first; it != last; ++it) BumpGen(it->first, kBumpFreed);
        g_cache.erase(first, last);
        for (InflightSlot& s : g_inflight_slots)
            if (s.job.vb_va >= va && s.job.vb_va < va + bytes) s.stale = true;
        for (size_t i = 0; i < g_pending.size();) {
            if (g_pending[i].vb_va >= va && g_pending[i].vb_va < va + bytes) {
                dropped.push_back(g_pending[i]);
                g_pending.erase(g_pending.begin() + i);
            } else {
                ++i;
            }
        }
        for (size_t i = 0; i < g_small_pending.size();) {
            if (g_small_pending[i].vb_va >= va && g_small_pending[i].vb_va < va + bytes) {
                dropped.push_back(g_small_pending[i]);
                g_small_queued.erase(g_small_pending[i].vb_va);
                g_small_pending.erase(g_small_pending.begin() + i);
            } else {
                ++i;
            }
        }
    }
    for (const Job& j : dropped) {
        j.ib->Release();
        j.vb->Release();
    }
}

void DrainQueue()
{
    std::vector<InflightSlot> slots;
    uint64_t readback_bytes = 0;
    LARGE_INTEGER started{};
    {
        std::shared_lock l(g_mtx);
        if (!g_inflight || g_recorded || !g_fence || g_fence->GetCompletedValue() < g_inflight_fv) return;
        slots = g_inflight_slots;
        readback_bytes = g_inflight_bytes;
        started = g_inflight_t0;
    }

    struct Result {
        uint32_t vb_bytes = 0;
        uint32_t data_crc = 0;
        uint32_t full = 0;
#ifdef WWMI_DEBUG
        uint32_t replaced = 0;
        uint32_t retry_in = 0;
#endif
    };
    std::vector<Result> results(slots.size());
    void* mapped = nullptr;
    const D3D12_RANGE read_range{ 0, static_cast<SIZE_T>(readback_bytes) };
    if (SUCCEEDED(g_rb->Map(0, &read_range, &mapped)) && mapped) {
        const auto* data = static_cast<const uint8_t*>(mapped);
        CombineOp combine;
        for (size_t i = 0; i < slots.size(); ++i) {
            const InflightSlot& slot = slots[i];
            const auto* words = reinterpret_cast<const uint32_t*>(data + slot.out_offset);
            Result& result = results[i];
            result.vb_bytes = words[0];
            const uint64_t slices = (static_cast<uint64_t>(result.vb_bytes) + kSlice - 1) / kSlice;
            if (!slices || slices > static_cast<uint64_t>(slot.groups) * kThreads || result.vb_bytes > slot.ext) {
                result.vb_bytes = 0;
                continue;
            }
            for (uint64_t k = 0; k < slices; ++k)
                result.data_crc = combine(result.data_crc, words[2 + k * 2], words[3 + k * 2]);
            result.full = chain_desc(result.data_crc, result.vb_bytes);
        }
        const D3D12_RANGE written{ 0, 0 };
        g_rb->Unmap(0, &written);
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double ms = QpcMs(started, now);
    for (size_t i = 0; i < slots.size(); ++i) {
        const InflightSlot& slot = slots[i];
        const Job& job = slot.job;
        const Result& result = results[i];
        if (!result.vb_bytes)
            logger::write("IBHASH-ZERO: no valid hash read back | ib_off=%u ibBytes=%u idx=%u stride=%u vbExtent=%llu vb_va=%llx",
                job.ib_off, job.ib_bytes, job.idx_size, job.vb_stride, (unsigned long long)slot.ext,
                (unsigned long long)job.vb_va);
        if (g_debug) {
            const bool slow = ms >= 100.0 || result.vb_bytes >= (1u << 20);
            ++g_rate_jobs;
            g_rate_bytes += result.vb_bytes;
            g_rate_slow += slow;
            g_rate_max_ms = (std::max)(g_rate_max_ms, ms);
            if (slow && g_ibhash_slow_logged.fetch_add(1, std::memory_order_relaxed) < 2000)
                logger::write("IBHASH-SLOW %.1f ms dispatch-to-seen | vbBytes=%u (%u vertices x stride %u) vbExtent=%llu B"
                              " | ib_off=%u ibBytes=%u idx=%u (%u indices) vb_va=%llx",
                    ms, result.vb_bytes, result.vb_bytes / job.vb_stride, job.vb_stride, (unsigned long long)slot.ext,
                    job.ib_off, job.ib_bytes, job.idx_size, job.ib_bytes / job.idx_size, (unsigned long long)job.vb_va);
        }
        logger::trace("IBHASH vb_va=%llx ibBytes=%u idx=%u stride=%u vbBytes=%u dataCrc=%08x FULL(vbHash)=%08x",
            (unsigned long long)job.vb_va, job.ib_bytes, job.idx_size, job.vb_stride, result.vb_bytes, result.data_crc,
            result.full);
    }
    if (g_debug) {
        if (!g_rate_t0.QuadPart) g_rate_t0 = now;
        const double seconds = QpcMs(g_rate_t0, now) / 1000.0;
        if (seconds >= 10.0) {
            char memo[384] = "";
#ifdef WWMI_DEBUG
            uint32_t miss[kMissCauses];
            uint32_t misses = 0;
            for (int i = 0; i < kMissCauses; ++i) {
                miss[i] = g_rate_misses[i].exchange(0, std::memory_order_relaxed);
                misses += miss[i];
            }
            std::snprintf(memo, sizeof memo,
                "; %u lookups past the per-thread memo (%u first on the thread, %u another mesh in the slot, %u "
                "stale, %u a wider extent, %u a small mesh's recheck due, %u not hashed yet); bucket resets: %u by "
                "a changed hash, %u by a small mesh's recheck, %u by a freed buffer",
                misses, miss[kMissEmpty], miss[kMissOtherMesh], miss[kMissStale], miss[kMissWider],
                miss[kMissRecheck], miss[kMissUncached], g_rate_bumps[kBumpChanged].exchange(0, std::memory_order_relaxed),
                g_rate_bumps[kBumpRecheck].exchange(0, std::memory_order_relaxed),
                g_rate_bumps[kBumpFreed].exchange(0, std::memory_order_relaxed));
#endif
            logger::write(
                "IBHASH-RATE last %.0f s: %u hashes, %llu VB bytes, slowest %.1f ms, %u slow (>=100 ms or >=1 MB)%s",
                seconds, g_rate_jobs, (unsigned long long)g_rate_bytes, g_rate_max_ms, g_rate_slow, memo);
            g_rate_t0 = now;
            g_rate_jobs = 0;
            g_rate_slow = 0;
            g_rate_bytes = 0;
            g_rate_max_ms = 0.0;
        }
    }

    {
        std::unique_lock l(g_mtx);
        for (size_t i = 0; i < g_inflight_slots.size(); ++i) {
            const InflightSlot& slot = g_inflight_slots[i];
            const Job& job = slot.job;
            Result& result = results[i];
            if (!result.vb_bytes || slot.stale) continue;
            Cached c{ result.full, job.ib_bytes };
            c.small_mesh = job.small_mesh;
            if (c.small_mesh) {
                const auto it = g_cache.find(job.vb_va);
                const bool earlier = it != g_cache.end() && it->second.recheck_frame;
                if (!earlier || it->second.hash != result.full) {
                    c.changes = earlier ? it->second.changes + 1 : 0;
                    c.recheck_frame = g_frame_id + (kSmallRecheckFrames << (std::min)(c.changes, kSmallRecheckDoublings));
#ifdef WWMI_DEBUG
                    if (earlier) {
                        result.replaced = it->second.hash;
                        result.retry_in = c.recheck_frame - g_frame_id;
                    }
#endif
                }
            }
            StoreLocked(job.vb_va, c);
        }
        g_inflight_slots.clear();
        g_inflight = false;
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        const Job& job = slots[i].job;
#ifdef WWMI_DEBUG
        const Result& result = results[i];
        if (result.retry_in)
            logger::write("SMALLHASH-CHANGED vb_va=%llx: %08x taken again as %08x; kept unconfirmed, re-hashed in %u frames",
                (unsigned long long)job.vb_va, result.replaced, result.full, result.retry_in);
#endif
        job.ib->Release();
        job.vb->Release();
    }
}

static D3D12_RESOURCE_STATES SrvStateOf(ID3D12Resource* res)
{
    const uint32_t s = g_resources.StateOf(res);
    if (s == MigotoPort::kResStateUnknown || s == (uint32_t)D3D12_RESOURCE_STATE_COMMON || s == kTrackedCommon)
        return D3D12_RESOURCE_STATE_COMMON;
    return (D3D12_RESOURCE_STATES)s;
}

bool Record(ID3D12GraphicsCommandList* cl)
{
    if (!cl) return false;
    std::vector<InflightSlot> batch;
    batch.reserve(kBatchMax);
    std::vector<Job> skipped;
    uint64_t batch_bytes = 0;
    {
        std::unique_lock l(g_mtx);
        if (!g_ready || g_inflight) return false;
        while (batch.size() < kBatchMax && (!g_pending.empty() || !g_small_pending.empty())) {
            auto& pending = g_pending.empty() ? g_small_pending : g_pending;
            const Job job = pending.front();
            pending.erase(pending.begin());
            const bool was_small_queued = g_small_queued.erase(job.vb_va) != 0;
            if (!job.small_mesh && was_small_queued) {
                const auto queued = std::find_if(g_small_pending.begin(), g_small_pending.end(),
                    [&](const Job& small_job) { return small_job.vb_va == job.vb_va; });
                if (queued != g_small_pending.end()) {
                    skipped.push_back(*queued);
                    g_small_pending.erase(queued);
                }
            }

            const uint64_t ib_width = job.ib->GetDesc().Width;
            const uint64_t vb_width = job.vb->GetDesc().Width;
            const bool valid_range = static_cast<uint64_t>(job.ib_off) + job.ib_bytes <= ib_width && job.vb_off < vb_width;
            if (!valid_range || g_mods_toggles.ibhash_gpu_skip) {
                if (valid_range && g_debug && g_ibhash_skip_logged.fetch_add(1, std::memory_order_relaxed) < 50)
                    logger::write("IBHASH-SKIP vb_va=%llx ibBytes=%u idx=%u stride=%u vbExtent=%llu B -- X35 on, cached 0",
                        (unsigned long long)job.vb_va, job.ib_bytes, job.idx_size, job.vb_stride,
                        (unsigned long long)(vb_width - job.vb_off));
                StoreLocked(job.vb_va, Cached{ 0, job.ib_bytes });
                skipped.push_back(job);
                continue;
            }

            const uint64_t extent = vb_width - job.vb_off;
            const uint32_t groups = SliceGroups(extent);
            batch.push_back({ job, false, batch_bytes, groups, extent });
            // Each root UAV in the shared output buffer starts at an aligned address.
            batch_bytes += (OutBytes(groups * kThreads) + 15) & ~15ull;
        }
        if (!batch.empty()) {
            g_inflight_slots = batch;
            g_inflight_bytes = batch_bytes;
            g_inflight = true;
            g_recorded = true;
            QueryPerformanceCounter(&g_inflight_t0);
        }
    }
    for (const Job& job : skipped) {
        job.ib->Release();
        job.vb->Release();
    }
    if (batch.empty()) return false;
    if (!EnsureOut(g_addon.d3d12_device, batch_bytes)) {
        logger::report("IBHASH: no room for a %llu-byte batch output; retry on a later draw", (unsigned long long)batch_bytes);
        {
            std::unique_lock l(g_mtx);
            g_inflight_slots.clear();
            g_inflight = false;
            g_recorded = false;
        }
        for (const InflightSlot& slot : batch) {
            slot.job.ib->Release();
            slot.job.vb->Release();
        }
        return false;
    }

    // Shared IBs and VBs only need one transition each across the batch.
    struct ResTrans {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES orig;
    };
    std::vector<ResTrans> trans;
    trans.reserve(batch.size() * 2);
    auto note_res = [&](ID3D12Resource* res) {
        for (const ResTrans& t : trans)
            if (t.res == res) return;
        const D3D12_RESOURCE_STATES state = SrvStateOf(res);
        if (state != D3D12_RESOURCE_STATE_COMMON && !(state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
            trans.push_back({ res, state });
    };
    for (const InflightSlot& slot : batch) {
        note_res(slot.job.ib);
        note_res(slot.job.vb);
    }
    for (const ResTrans& t : trans)
        TransitionBarrier(cl, t.res, t.orig, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    cl->SetPipelineState(g_pso.Get());
    cl->SetComputeRootSignature(g_rs.Get());
    const UINT64 out_base = g_out->GetGPUVirtualAddress();
    D3D12_RESOURCE_BARRIER header{};
    header.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    header.UAV.pResource = g_out.Get();
    const int gt = g_gpu_timer.Begin(cl, GT_IbHash);
    void* const hp = HotPath::GpuBracketBegin(cl, GT_IbHash);
    for (const InflightSlot& slot : batch) {
        const Job& job = slot.job;
        const uint64_t ib_va = job.ib->GetGPUVirtualAddress() + job.ib_off;
        const uint64_t vb_va = job.vb->GetGPUVirtualAddress() + job.vb_off;
        // Align raw root SRVs down. The shader applies the intra-word byte offsets.
        const uint32_t consts[7] = { job.ib_bytes, job.idx_size, job.vb_stride,
            static_cast<uint32_t>((std::min)(slot.ext, 0xFFFFFFFCull)), static_cast<uint32_t>(ib_va & 3ull),
            static_cast<uint32_t>(vb_va & 3ull), 0u };
        cl->SetComputeRoot32BitConstants(0, 7, consts, 0);
        cl->SetComputeRootShaderResourceView(1, ib_va & ~3ull);
        cl->SetComputeRootShaderResourceView(2, vb_va & ~3ull);
        cl->SetComputeRootUnorderedAccessView(3, out_base + slot.out_offset);
        cl->Dispatch(1, 1, 1); // reduce the index buffer and write the output header
        cl->ResourceBarrier(1, &header);
        cl->SetComputeRoot32BitConstant(0, 1u, 6);
        cl->Dispatch(slot.groups, 1, 1); // CRC32C over fixed-size slices
    }
    HotPath::GpuBracketEnd(cl, hp);
    g_gpu_timer.End(cl, gt);
    for (const ResTrans& t : trans)
        TransitionBarrier(cl, t.res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, t.orig);
    CopyAsSource(cl, g_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        [&] { cl->CopyBufferRegion(g_rb.Get(), 0, g_out.Get(), 0, batch_bytes); });
    return true;
}

void Submitted(ID3D12Fence* fence, uint64_t value)
{
    std::unique_lock l(g_mtx);
    if (!g_recorded) return;
    g_recorded = false;
    if (!g_inflight) return;
    g_fence = fence; // read the result once this value passes
    g_inflight_fv = value;
}

void LogInflight(const char* why)
{
    std::shared_lock l(g_mtx);
    if (!g_inflight || g_inflight_slots.empty()) {
        logger::write("IBHASH-INFLIGHT (%s): no hash dispatch was in flight", why);
        return;
    }
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    const Job& ij = g_inflight_slots.front().job;
    logger::write("IBHASH-INFLIGHT (%s): %zu hash(es) dispatched %.1f ms earlier and never collected | first ib_off=%u "
                  "ibBytes=%u idx=%u (%u indices) stride=%u vbExtent=%llu B vb_va=%llx",
        why, g_inflight_slots.size(), QpcMs(g_inflight_t0, t1), ij.ib_off, ij.ib_bytes, ij.idx_size,
        ij.idx_size ? ij.ib_bytes / ij.idx_size : 0u, ij.vb_stride, (unsigned long long)g_inflight_slots.front().ext,
        (unsigned long long)ij.vb_va);
}

} // namespace IbHash

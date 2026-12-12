#include "px/world.h"

#include <immintrin.h>

#include <PxPhysicsAPI.h>

#include <windows.h>

#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#include "core/log.h"

using namespace physx;

namespace px {

namespace {

std::atomic<bool> g_failed{false};
bool g_gpu = false;  // the current scene runs on the GPU
// the second scene (MakeOther), and whose errors this thread makes
bool g_otherGpu = false;
std::atomic<bool> g_otherFailed{false};
thread_local bool t_othersErrors = false;

class ErrorLog : public PxErrorCallback {
public:
    void reportError(PxErrorCode::Enum code, const char* message, const char* file, int line) override {
        // warnings have their own, smaller allowance
        if (code == PxErrorCode::eDEBUG_WARNING || code == PxErrorCode::ePERF_WARNING) {
            if (std::strstr(message, "oblong shape")) {  // every level has a few (reported as a fault in issue #2)
                if (!slivers_.exchange(true))
                    LOG("physx: a piece too thin for collisions on the GPU: PhysX does those on the CPU (normal)");
            } else if (++warnings_ <= 5) {
                LOG("physx warning %d: %s (%s:%d)", int(code), message, file, line);
            }
        } else if (++count_ <= 200) {
            LOG("physx error %d: %s (%s:%d)", int(code), message, file, line);
        }
        // the GPU pipeline reports CUDA failures as internal errors, then refuses to simulate (abort)
        const bool others = t_othersErrors;
        if (code == PxErrorCode::eABORT || ((others ? g_otherGpu : g_gpu) && code == PxErrorCode::eINTERNAL_ERROR) ||
            (others && code == PxErrorCode::eOUT_OF_MEMORY))
            (others ? g_otherFailed : g_failed).store(true);
    }

private:
    int count_ = 0, warnings_ = 0;
    std::atomic<bool> slivers_{false};
};

PxDefaultAllocator g_alloc;
ErrorLog g_errors;
PxFoundation* g_foundation = nullptr;
PxPhysics* g_physics = nullptr;
PxDefaultCpuDispatcher* g_dispatcher = nullptr;
PxScene* g_scene = nullptr;
PxScene* g_other = nullptr;
PxMaterial* g_material = nullptr;
PxCudaContextManager* g_cuda = nullptr;  // kept once made, like the foundation
std::atomic<bool> g_cudaFailed{false};   // no CUDA context to be had, or its scene failed: the CPU from then on

// Everything collides that the game's collision filter lets collide (kFilterGame, world.h); PhysX itself skips
// static-static and kinematic-kinematic pairs. Pairs with a simulated dynamic actor also report contacts above
// that actor's force threshold (impacts), with their contact points.
bool g_reportImpacts = false;
bool g_noKinematicContacts = false;
PxFilterFlags FilterAll(PxFilterObjectAttributes a0, PxFilterData d0, PxFilterObjectAttributes a1, PxFilterData d1,
                        PxPairFlags& pairFlags, const void*, PxU32) {
    if (g_noKinematicContacts && (PxFilterObjectIsKinematic(a0) || PxFilterObjectIsKinematic(a1)))
        return PxFilterFlag::eKILL;
    if ((d0.word3 & kFilterGame) && (d1.word3 & kFilterGame)) {
        if (!(d0.word0 & d1.word1) || !(d0.word1 & d1.word0)) return PxFilterFlag::eKILL;
        if (d0.word2 != 0 && d0.word2 == d1.word2) return PxFilterFlag::eKILL;
        // static-only shapes meet static blocks, not debris, proxies (the game's dynamic bodies) or frozen pieces
        const bool static0 = PxGetFilterObjectType(a0) == PxFilterObjectType::eRIGID_STATIC;
        const bool static1 = PxGetFilterObjectType(a1) == PxFilterObjectType::eRIGID_STATIC;
        if (((d0.word3 & kFilterStaticOnly) && !static1) || ((d1.word3 & kFilterStaticOnly) && !static0))
            return PxFilterFlag::eKILL;
    }
    pairFlags = PxPairFlag::eCONTACT_DEFAULT;
    auto simulated = [](PxFilterObjectAttributes a) {
        return PxGetFilterObjectType(a) == PxFilterObjectType::eRIGID_DYNAMIC && !PxFilterObjectIsKinematic(a);
    };
    if (g_reportImpacts && (simulated(a0) || simulated(a1)))
        pairFlags |= PxPairFlag::eNOTIFY_THRESHOLD_FORCE_FOUND | PxPairFlag::eNOTIFY_CONTACT_POINTS;
    return PxFilterFlag::eDEFAULT;
}

// PhysX looks its GPU module up by name (GetModuleHandle, then the DLL search path, which starts at the game's
// folder): load it from the plugin's own folder first.
std::wstring GpuModulePath() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&GpuModulePath), &self);
    wchar_t path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    while (n > 0 && path[n - 1] != L'\\') --n;
    wcscpy_s(path + n, std::size(path) - n, L"PhysXGpu_64.dll");
    return path;
}
bool LoadGpuModule() {
    if (GetModuleHandleW(L"PhysXGpu_64.dll")) return true;
    const std::wstring path = GpuModulePath();
    if (LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return true;
    LOG("physx: GPU: could not load %ls (error %lu)", path.c_str(), GetLastError());
    return false;
}

// The CUDA context, created on first use (~0.3 s); null when there is no usable NVIDIA GPU (the scene then runs on
// the CPU).
PxCudaContextManager* Cuda(bool sync) {
    if (g_cuda || g_cudaFailed.load()) return g_cuda;
    if (!LoadGpuModule()) {
        g_cudaFailed.store(true);
        return nullptr;
    }
    PxCudaContextManagerDesc desc;
    g_cuda = PxCreateCudaContextManager(*g_foundation, desc, PxGetProfilerCallback(), sync);
    if (g_cuda && !g_cuda->contextIsValid()) {
        g_cuda->release();
        g_cuda = nullptr;
    }
    if (!g_cuda) {
        LOG("physx: GPU: no CUDA context (no NVIDIA GPU or driver too old)");
        g_cudaFailed.store(true);
        return nullptr;
    }
    int driver = g_cuda->getDriverVersion();
    LOG("physx: GPU: %s, %d SMs at %u MHz, %.1f GB, CUDA driver %d.%d%s", g_cuda->getDeviceName(),
        g_cuda->getMultiprocessorCount(), g_cuda->getClockRate() / 1000, double(g_cuda->getDeviceTotalMemBytes()) / 1e9,
        driver / 1000, driver % 1000 / 10, sync ? ", synchronous launches" : "");
    return g_cuda;
}

// A scene on the CPU or the GPU (p.gpu), or null.
PxScene* NewScene(const WorldParams& p) {
    PxSceneDesc sd(g_physics->getTolerancesScale());
    sd.gravity = PxVec3(0.0f, p.gravity, 0.0f);
    sd.cpuDispatcher = g_dispatcher;
    sd.filterShader = FilterAll;
    sd.simulationEventCallback = p.events;
    sd.broadPhaseType = PxBroadPhaseType::ePABP;
    sd.solverType = p.tgs ? PxSolverType::eTGS : PxSolverType::ePGS;
    sd.flags |= PxSceneFlag::eENABLE_PCM | PxSceneFlag::eENABLE_ACTIVE_ACTORS;  // (5.12: patch friction only)
    if (p.stabilization) sd.flags |= PxSceneFlag::eENABLE_STABILIZATION;
    if (p.killKinematicPairs) sd.kineKineFilteringMode = sd.staticKineFilteringMode = PxPairFilteringMode::eKILL;
    sd.sceneQueryUpdateMode = PxSceneQueryUpdateMode::eBUILD_DISABLED_COMMIT_DISABLED;  // nothing raycasts this scene
    if (p.gpu) {
        if (!Cuda(p.gpuSync)) return nullptr;
        sd.cudaContextManager = g_cuda;
        sd.flags |= PxSceneFlag::eENABLE_GPU_DYNAMICS;
        if (p.gpuBroadphase) sd.broadPhaseType = PxBroadPhaseType::eGPU;
        PxGpuDynamicsMemoryConfig& m = sd.gpuDynamicsConfig;
        m.maxRigidContactCount = p.gpuContacts;
        m.maxRigidPatchCount = p.gpuPatches;
        m.foundLostPairsCapacity = p.gpuPairs;
        // aggregates are for the CPU's broadphase (shadow.cpp: StaticAggregates): their buffers on the GPU stay small
        const bool aggregates = p.gpuBroadphase && p.gpuAggregates;
        m.foundLostAggregatePairsCapacity = aggregates ? p.gpuPairs : 1024;
        m.totalAggregatePairsCapacity = aggregates ? p.gpuAggregatePairs : 1024;
        // nothing deformable or particle-based in this scene
        m.maxDeformableSurfaceContacts = m.maxDeformableVolumeContacts = m.maxParticleContacts = 1024;
        sd.gpuMaxNumPartitions = std::clamp(PxNextPowerOfTwo(std::max(p.gpuPartitions, 1u) - 1), 1u, 32u);
    }
    PxScene* s = g_physics->createScene(sd);
    if (!s) return nullptr;
    LOG("physx: %d.%d.%d scene created (%s, %d CPU threads, %s, gravity %.2f, friction %.2f/%.2f, restitution %.2f)",
        PX_PHYSICS_VERSION_MAJOR, PX_PHYSICS_VERSION_MINOR, PX_PHYSICS_VERSION_BUGFIX,
        !p.gpu ? "CPU" : sd.broadPhaseType == PxBroadPhaseType::eGPU ? "GPU dynamics + GPU broadphase" : "GPU dynamics",
        p.threads, p.tgs ? "TGS" : "PGS", p.gravity, p.staticFriction, p.dynamicFriction, p.restitution);
    if (p.gpu)
        LOG("physx: GPU buffers: %u contacts, %u patches, %u found/lost pairs, %u aggregate pairs, %u partitions",
            sd.gpuDynamicsConfig.maxRigidContactCount, sd.gpuDynamicsConfig.maxRigidPatchCount,
            sd.gpuDynamicsConfig.foundLostPairsCapacity, sd.gpuDynamicsConfig.totalAggregatePairsCapacity,
            sd.gpuMaxNumPartitions);
    return s;
}

}  // namespace

bool CreateWorld(const WorldParams& p) {
    if (g_scene) return true;
    if (!g_foundation) g_foundation = PxCreateFoundation(PX_PHYSICS_VERSION, g_alloc, g_errors);
    if (!g_foundation) {
        LOG("physx: PxCreateFoundation failed");
        return false;
    }
    if (!g_physics) g_physics = PxCreatePhysics(PX_PHYSICS_VERSION, *g_foundation, PxTolerancesScale(), false, nullptr);
    if (!g_physics) {
        LOG("physx: PxCreatePhysics failed");
        return false;
    }
    g_dispatcher = PxDefaultCpuDispatcherCreate(PxU32(p.threads > 0 ? p.threads : 1));
    g_reportImpacts = p.events != nullptr && p.reportContacts;
    g_noKinematicContacts = p.noKinematicContacts;
    g_gpu = p.gpu;
    g_scene = NewScene(p);
    if (!g_scene && p.gpu) {
        LOG("physx: no scene on the GPU, trying the CPU");
        WorldParams cpu = p;
        cpu.gpu = false;
        g_gpu = false;
        g_failed.store(false);  // (the GPU's failure, not the CPU scene's)
        g_scene = NewScene(cpu);
    }
    if (!g_scene) {
        LOG("physx: createScene failed");
        return false;
    }
    g_material = g_physics->createMaterial(p.staticFriction, p.dynamicFriction, p.restitution);
    return true;
}

bool MakeOther(const WorldParams& p) {
    if (g_other || !g_physics || !g_dispatcher) return false;
    ErrorsAreOthers(true);
    g_otherFailed.store(false);
    g_otherGpu = p.gpu;
    g_other = NewScene(p);
    if (g_other && g_otherFailed.load()) DropOther();
    if (!g_other && p.gpu) {  // (out of video memory, or CUDA broke)
        if (g_cuda) g_cuda->release();
        g_cuda = nullptr;
        g_cudaFailed.store(true);
    }
    ErrorsAreOthers(false);
    if (!g_other) LOG("physx: no second scene on the %s", p.gpu ? "GPU" : "CPU");
    return g_other != nullptr;
}

PxScene* Other() { return g_other; }

void SwapToOther() {
    PxScene* old = g_scene;
    g_scene = g_other;
    g_gpu = g_otherGpu;
    g_other = nullptr;
    if (old) old->release();
}

void DropOther() {
    if (!g_other) return;
    if (g_otherGpu && g_otherFailed.load()) {  // left alone: releasing it would run into the broken GPU state
        g_cuda = nullptr;
        g_cudaFailed.store(true);
    } else {
        g_other->release();
    }
    g_other = nullptr;
}

void ErrorsAreOthers(bool on) { t_othersErrors = on; }
bool OtherFailed() { return g_otherFailed.load(); }

bool GpuPossible() {
    if (g_cudaFailed.load()) return false;
    static const bool present = [] {
        wchar_t path[MAX_PATH + 32];
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n >= MAX_PATH) return false;
        wcscpy_s(path + n, std::size(path) - n, L"\\nvcuda.dll");
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
        return GetModuleHandleW(L"PhysXGpu_64.dll") || GetFileAttributesW(GpuModulePath().c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    return present;
}

void DestroyWorld() {
    DropOther();
    if (g_scene) g_scene->release();
    g_scene = nullptr;
    if (g_material) g_material->release();
    g_material = nullptr;
    if (g_dispatcher) g_dispatcher->release();
    g_dispatcher = nullptr;
    g_gpu = false;
    // physics and foundation stay for the next level
}

namespace {

// The DXGI adapter of the CUDA device (by LUID), or the one with the most dedicated memory; kept for the process's
// lifetime. The system's dxgi.dll by its path: the one in the game's folder is the ASI loader.
IDXGIAdapter3* Adapter() {
    static IDXGIAdapter3* adapter = nullptr;
    static bool tried = false;
    if (tried) return adapter;
    tried = true;
    LUID cudaLuid{};
    bool haveLuid = false;
    if (g_cuda)
        if (HMODULE nv = GetModuleHandleW(L"nvcuda.dll")) {
            using LuidFn = int(__stdcall*)(char*, unsigned*, int);
            unsigned mask = 0;
            if (auto luid = reinterpret_cast<LuidFn>(GetProcAddress(nv, "cuDeviceGetLuid")))
                haveLuid = luid(reinterpret_cast<char*>(&cudaLuid), &mask, int(g_cuda->getDevice())) == 0;
        }
    wchar_t path[MAX_PATH + 16];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n >= MAX_PATH) return nullptr;
    wcscpy_s(path + n, std::size(path) - n, L"\\dxgi.dll");
    HMODULE dxgi = LoadLibraryW(path);
    using FactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    auto create = dxgi ? reinterpret_cast<FactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* factory = nullptr;
    if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
    IDXGIAdapter1* a = nullptr;
    SIZE_T most = 0;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        IDXGIAdapter3* a3 = nullptr;
        if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(a->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3)))) {
            const bool cudas = haveLuid && std::memcmp(&d.AdapterLuid, &cudaLuid, sizeof(LUID)) == 0;
            if (cudas || (d.DedicatedVideoMemory > most && most != SIZE_MAX)) {
                if (adapter) adapter->Release();
                adapter = a3;
                most = cudas ? SIZE_MAX : d.DedicatedVideoMemory;
            } else {
                a3->Release();
            }
        }
        a->Release();
    }
    factory->Release();
    return adapter;
}

}  // namespace

uint64_t g_pretendBudget = 0;
void PretendVideoBudget(uint64_t bytes) { g_pretendBudget = bytes; }

bool VideoMemory(uint64_t& used, uint64_t& budget) {
    IDXGIAdapter3* a = Adapter();
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!a || FAILED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return false;
    used = info.CurrentUsage;
    budget = g_pretendBudget ? g_pretendBudget : info.Budget;
    return true;
}

std::string VideoCard() {
    IDXGIAdapter3* a = Adapter();
    DXGI_ADAPTER_DESC1 d{};
    if (!a || FAILED(a->GetDesc1(&d))) return "unknown";
    char name[256] = {}, out[320];
    WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, int(sizeof(name)) - 1, nullptr, nullptr);
    std::snprintf(out, sizeof(out), "%s, %.0f MB", name, double(d.DedicatedVideoMemory) / 1048576.0);
    return out;
}

int VideoCardGb() {
    IDXGIAdapter3* a = Adapter();
    DXGI_ADAPTER_DESC1 d{};
    if (!a || FAILED(a->GetDesc1(&d))) return 0;
    return int((d.DedicatedVideoMemory + (SIZE_T(1) << 29)) >> 30);  // 24,138 MB on an RTX 4090
}

void ReleaseCuda() {
    if (!g_cuda || (g_scene && g_gpu) || (g_other && g_otherGpu)) return;
    g_cuda->release();
    g_cuda = nullptr;
}

PxPhysics* Physics() { return g_physics; }
PxScene* Scene() { return g_scene; }
PxMaterial* Material() { return g_material; }
bool GpuActive() { return g_scene && g_gpu; }
bool GpuBroadphase() { return g_scene && g_gpu && g_scene->getBroadPhaseType() == PxBroadPhaseType::eGPU; }
bool Failed() { return g_failed.load(); }

void AbandonWorld() {
    LOG("physx: the failed scene is abandoned%s", g_gpu ? "; the GPU is not used again in this session" : "");
    g_scene = nullptr;
    g_material = nullptr;
    g_dispatcher = nullptr;
    if (g_gpu) {
        g_cuda = nullptr;
        g_cudaFailed.store(true);
    }
    g_gpu = false;
    g_failed.store(false);
}

namespace {

// One slice of a ParallelFor; the dispatcher's worker runs it and then calls release().
class SliceTask final : public PxBaseTask {
public:
    const std::function<void(size_t, size_t)>* fn = nullptr;
    size_t begin = 0, end = 0;
    std::atomic<int>* left = nullptr;
    void run() override { (*fn)(begin, end); }
    const char* getName() const override { return "tdpx.slice"; }
    void addReference() override {}
    void removeReference() override {}
    int32_t getReference() const override { return 1; }
    void release() override { left->fetch_sub(1, std::memory_order_acq_rel); }
};
SliceTask g_slices[64];

}  // namespace

void ParallelFor(size_t n, size_t minSlice, const std::function<void(size_t, size_t)>& fn) {
    uint32_t workers = g_dispatcher ? g_dispatcher->getWorkerCount() : 0;
    minSlice = minSlice ? minSlice : 1;
    size_t slices = std::min<size_t>({size_t(workers) + 1, (n + minSlice - 1) / minSlice, std::size(g_slices)});
    if (slices < 2) {
        if (n) fn(0, n);
        return;
    }
    size_t per = (n + slices - 1) / slices;
    std::atomic<int> left{int(slices - 1)};
    for (size_t s = 1; s < slices; ++s) {
        SliceTask& t = g_slices[s];
        t.fn = &fn;
        t.begin = std::min(n, s * per);
        t.end = std::min(n, (s + 1) * per);
        t.left = &left;
        g_dispatcher->submitTask(t);
    }
    fn(0, std::min(n, per));  // this thread takes the first slice
    while (left.load(std::memory_order_acquire) > 0) _mm_pause();
}

}  // namespace px

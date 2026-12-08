// probe.cpp -- Stage 1 of the SSR plugin: a READ-ONLY probe.
// It hooks nothing and changes nothing. On frame 1 and frame 120 it writes ssr_probe.log with:
//   - what the ScriptHookV present callback hands us (is it a real swap chain? which dylib owns it?)
//   - the D3D11 device / immediate context behind it and which dylib their methods live in
//   - the back buffer size/format
//   - whether the memory page holding the context's vtable is writable (decides how Stage 2 can hook)
// Built as SSRProbe.shv.dylib / SSRProbe.asi by build.yml.

#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <dlfcn.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

extern "C" {
// ScriptHookV SDK (exported by ScriptHookV.dylib)
typedef void (*PresentCallback)(void* swapChain);
void presentCallbackRegister(PresentCallback cb);
}

struct GUID_ { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
static const GUID_ IID_ID3D11Device    = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
static const GUID_ IID_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};

static FILE* g_log = nullptr;
static int   g_frame = 0;

static void logf_(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char* fmt, ...)
{
    if (!g_log) return;
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

static void open_log()
{
    const char* home = getenv("HOME");
    std::string dir = std::string(home ? home : "") + "/Documents/Rockstar Games/GTA V/";
    g_log = fopen((dir + "ssr_probe.log").c_str(), "w");
    if (!g_log) {
        const char* tmp = getenv("TMPDIR");
        g_log = fopen((std::string(tmp ? tmp : "/tmp/") + "/ssr_probe.log").c_str(), "w");
    }
}

// Reads 8 bytes without crashing if the address is bad.
static bool safe_read_ptr(const void* addr, void** out)
{
#ifdef __APPLE__
    vm_size_t got = 0;
    kern_return_t kr = vm_read_overwrite(mach_task_self(), (vm_address_t)addr, sizeof(void*),
                                         (vm_address_t)out, &got);
    return kr == KERN_SUCCESS && got == sizeof(void*);
#else
    memcpy(out, addr, sizeof(void*));
    return true;
#endif
}

static std::string owner(void* fn)
{
    Dl_info di;
    if (fn && dladdr(fn, &di) && di.dli_fname) {
        const char* base = strrchr(di.dli_fname, '/');
        return std::string(base ? base + 1 : di.dli_fname);
    }
    return "?";
}

static void page_protection(void* addr)
{
#ifdef __APPLE__
    vm_address_t a = (vm_address_t)addr;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&info, &cnt, &obj);
    if (kr == KERN_SUCCESS)
        logf_("  vtable page: protection=%c%c%c max=%c%c%c",
              (info.protection & VM_PROT_READ) ? 'r' : '-', (info.protection & VM_PROT_WRITE) ? 'w' : '-',
              (info.protection & VM_PROT_EXECUTE) ? 'x' : '-',
              (info.max_protection & VM_PROT_READ) ? 'r' : '-', (info.max_protection & VM_PROT_WRITE) ? 'w' : '-',
              (info.max_protection & VM_PROT_EXECUTE) ? 'x' : '-');
    else
        logf_("  vtable page: vm_region failed %d", kr);
#else
    (void)addr;
#endif
}

typedef long (*GetDeviceFn)(void* self, const GUID_* iid, void** out);
typedef void (*GetImmCtxFn)(void* self, void** ctx);
typedef long (*GetBufferFn)(void* self, uint32_t idx, const GUID_* iid, void** out);
typedef void (*GetDescFn)(void* self, uint32_t* desc14);
typedef uint32_t (*ReleaseFn)(void* self);

static void release(void* obj)
{
    void** vt; if (obj && safe_read_ptr(obj, (void**)&vt)) ((ReleaseFn)vt[2])(obj);
}

static void probe(void* sc)
{
    logf_("== frame %d  swapChain=%p", g_frame, sc);

    void** scVt = nullptr;
    if (!sc || !safe_read_ptr(sc, (void**)&scVt) || !scVt) { logf_("  swapChain not readable, stopping"); return; }

    void* getDevice = nullptr; void* getBuffer = nullptr;
    safe_read_ptr(scVt + 7, &getDevice);
    safe_read_ptr(scVt + 9, &getBuffer);
    logf_("  swapchain vtable=%p  GetDevice=%p (%s)  GetBuffer=%p (%s)", (void*)scVt,
          getDevice, owner(getDevice).c_str(), getBuffer, owner(getBuffer).c_str());

    std::string o = owner(getDevice);
    if (o == "?" || (o.find("dxgi") == std::string::npos && o.find("d3d11") == std::string::npos &&
                     o.find("winemetal") == std::string::npos)) {
        logf_("  GetDevice does not live in dxgi/d3d11/winemetal -> the callback argument is not a swap chain, stopping");
        return;
    }

    void* dev = nullptr;
    long hr = ((GetDeviceFn)getDevice)(sc, &IID_ID3D11Device, &dev);
    logf_("  GetDevice hr=0x%lx device=%p", hr, dev);
    if (hr < 0 || !dev) return;

    void** devVt = nullptr; safe_read_ptr(dev, (void**)&devVt);
    void* getImm = nullptr; if (devVt) safe_read_ptr(devVt + 40, &getImm);
    void* ctx = nullptr;
    if (getImm) ((GetImmCtxFn)getImm)(dev, &ctx);
    logf_("  GetImmediateContext=%p (%s) context=%p", getImm, owner(getImm).c_str(), ctx);

    if (ctx) {
        void** ctxVt = nullptr; safe_read_ptr(ctx, (void**)&ctxVt);
        logf_("  context vtable=%p", (void*)ctxVt);
        // indices follow the public d3d11.h order of ID3D11DeviceContext
        struct { const char* name; int idx; } m[] = {
            {"PSSetShaderResources", 8}, {"PSSetShader", 9}, {"DrawIndexed", 12}, {"Draw", 13},
            {"DrawIndexedInstanced", 20}, {"DrawInstanced", 21}, {"OMSetRenderTargets", 33},
            {"OMSetRenderTargetsAndUAVs", 34}, {"CopySubresourceRegion", 46}, {"CopyResource", 47},
            {"ClearRenderTargetView", 50}, {"ClearDepthStencilView", 53},
        };
        for (auto& e : m) {
            void* fn = nullptr; if (ctxVt) safe_read_ptr(ctxVt + e.idx, &fn);
            logf_("    ctx[%2d] %-26s %p (%s)", e.idx, e.name, fn, owner(fn).c_str());
        }
        if (ctxVt) page_protection((void*)(ctxVt + 33));
        release(ctx);
    }

    void* bb = nullptr;
    if (((GetBufferFn)getBuffer)(sc, 0, &IID_ID3D11Texture2D, &bb) >= 0 && bb) {
        void** bbVt = nullptr; safe_read_ptr(bb, (void**)&bbVt);
        void* getDesc = nullptr; if (bbVt) safe_read_ptr(bbVt + 10, &getDesc);
        if (getDesc) {
            uint32_t d[14] = {0};
            ((GetDescFn)getDesc)(bb, d);
            logf_("  backbuffer %ux%u mips=%u array=%u format=%u samples=%u usage=%u bind=0x%x misc=0x%x",
                  d[0], d[1], d[2], d[3], d[4], d[5], d[7], d[8], d[10]);
        }
        release(bb);
    }
    release(dev);
    logf_("== probe done");
}

static void onPresent(void* swapChain)
{
    ++g_frame;
    if (g_frame == 1 || g_frame == 120) probe(swapChain);
}

extern "C" __attribute__((visibility("default")))
int DllMain(void* hModule, uint32_t reason, void* reserved)
{
    (void)hModule; (void)reserved;
    if (reason == 1) {   // DLL_PROCESS_ATTACH
        open_log();
        logf_("SSRProbe loaded, registering present callback");
        presentCallbackRegister(onPresent);
    }
    return 1;
}

// probe.cpp -- v2 of the SSR plugin probe. READ-ONLY: hooks nothing, changes nothing.
//
// What v1 taught us: the object ScriptHookV hands to the present callback is a real swap chain,
// but it is implemented inside the GTA5 executable itself (MtlStub_IDXGISwapChain), not in a
// dxgi/d3d11 dylib. This version accepts that, and writes ssr_probe.log with:
//   - the swap chain / device / immediate-context method tables as "GTA5+0xOFFSET", which can be
//     matched against the executable's symbol table to see which methods are really implemented
//   - the back buffer description
//   - the engine's own depth / back-buffer render-target globals (CRenderTargets::ms_*), with the
//     first 16 words of each object, to find the ID3D11 texture inside it
// Built as SSRProbe.shv.dylib by build.yml.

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
static uintptr_t g_exeBase = 0;                    // runtime address of the GTA5 Mach-O header
static const uintptr_t kFileBase = 0x100000000ull; // __TEXT vmaddr of GTA5 in the file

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

static std::string base_name(const char* p)
{
    const char* b = p ? strrchr(p, '/') : nullptr;
    return std::string(b ? b + 1 : (p ? p : "?"));
}

static std::string owner(void* fn)
{
    Dl_info di;
    if (fn && dladdr(fn, &di) && di.dli_fname) return base_name(di.dli_fname);
    return "?";
}

// "GTA5+0x1234" for anything that lives inside a loaded image, "-" otherwise.
static std::string describe(void* p)
{
    Dl_info di;
    if (p && dladdr(p, &di) && di.dli_fbase && di.dli_fname) {
        char buf[200];
        snprintf(buf, sizeof buf, "%s+0x%lx", base_name(di.dli_fname).c_str(),
                 (unsigned long)((uintptr_t)p - (uintptr_t)di.dli_fbase));
        return buf;
    }
    return "-";
}

static void dump_vtable(const char* label, void** vt, int from, int to)
{
    for (int i = from; i <= to; ++i) {
        void* fn = nullptr;
        if (!vt || !safe_read_ptr(vt + i, &fn)) { logf_("    %s[%3d] unreadable", label, i); break; }
        logf_("    %s[%3d] %p  %s", label, i, fn, describe(fn).c_str());
    }
}

static void dump_global(const char* name, uintptr_t fileAddr)
{
    if (!g_exeBase) { logf_("  %s: exe base unknown", name); return; }
    void** slot = (void**)(g_exeBase + (fileAddr - kFileBase));
    void* obj = nullptr;
    if (!safe_read_ptr(slot, &obj)) { logf_("  %s: slot %p unreadable", name, (void*)slot); return; }
    logf_("  %s: slot=%p value=%p", name, (void*)slot, obj);
    if (!obj) return;
    for (int i = 0; i < 16; ++i) {
        void* q = nullptr;
        if (!safe_read_ptr((char*)obj + 8 * i, &q)) { logf_("    +0x%02x unreadable", 8 * i); break; }
        logf_("    +0x%02x %p  %s", 8 * i, q, describe(q).c_str());
    }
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

static void probe_globals()
{
    logf_("== engine render-target globals (frame %d)", g_frame);
    // file addresses from the GTA5 symbol table: CRenderTargets::ms_*
    dump_global("ms_DepthBuffer",          0x102ced698);
    dump_global("ms_DepthBufferCopy",      0x102ced6a0);
    dump_global("ms_DepthBuffer_Resolved", 0x102dbab50);
    dump_global("ms_BackBuffer",           0x102dbaa78);
    dump_global("ms_BackBufferCopy",       0x102dbab10);
    dump_global("ms_BackBuffer_Resolved",  0x102dbab48);
}

static void probe(void* sc)
{
    logf_("== frame %d  swapChain=%p", g_frame, sc);

    void** scVt = nullptr;
    if (!sc || !safe_read_ptr(sc, (void**)&scVt) || !scVt) { logf_("  swapChain not readable, stopping"); return; }

    void* getDevice = nullptr; void* getBuffer = nullptr;
    safe_read_ptr(scVt + 7, &getDevice);
    safe_read_ptr(scVt + 9, &getBuffer);
    std::string o = owner(getDevice);
    logf_("  swapchain vtable=%p  GetDevice owner=%s", (void*)scVt, o.c_str());

    bool known = o.find("GTA5") != std::string::npos || o.find("dxgi") != std::string::npos ||
                 o.find("d3d11") != std::string::npos || o.find("winemetal") != std::string::npos;
    if (!known) { logf_("  unknown owner, stopping"); return; }

    if (o.find("GTA5") != std::string::npos) {
        Dl_info di;
        if (dladdr(getDevice, &di) && di.dli_fbase) {
            g_exeBase = (uintptr_t)di.dli_fbase;
            logf_("  GTA5 header at %p (slide 0x%lx)", di.dli_fbase, (unsigned long)(g_exeBase - kFileBase));
        }
    }

    logf_("  IDXGISwapChain methods:");
    dump_vtable("sc", scVt, 0, 17);
    page_protection((void*)scVt);

    void* dev = nullptr;
    long hr = ((GetDeviceFn)getDevice)(sc, &IID_ID3D11Device, &dev);
    logf_("  GetDevice hr=0x%lx device=%p", hr, dev);
    if (hr < 0 || !dev) return;

    void** devVt = nullptr; safe_read_ptr(dev, (void**)&devVt);
    void* getImm = nullptr; if (devVt) safe_read_ptr(devVt + 40, &getImm);
    void* ctx = nullptr;
    if (getImm) ((GetImmCtxFn)getImm)(dev, &ctx);
    logf_("  GetImmediateContext -> context=%p", ctx);

    if (g_frame >= 120) {
        logf_("  ID3D11Device methods:");
        dump_vtable("dev", devVt, 0, 42);
        if (ctx) {
            void** ctxVt = nullptr; safe_read_ptr(ctx, (void**)&ctxVt);
            logf_("  ID3D11DeviceContext methods (vtable=%p):", (void*)ctxVt);
            dump_vtable("ctx", ctxVt, 0, 120);
            if (ctxVt) page_protection((void*)(ctxVt + 33));
        }
    }
    if (ctx) release(ctx);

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
    if (g_frame == 120 || g_frame == 600) probe_globals();
}

extern "C" __attribute__((visibility("default")))
int DllMain(void* hModule, uint32_t reason, void* reserved)
{
    (void)hModule; (void)reserved;
    if (reason == 1) {   // DLL_PROCESS_ATTACH
        open_log();
        logf_("SSRProbe v2 loaded, registering present callback");
        presentCallbackRegister(onPresent);
    }
    return 1;
}

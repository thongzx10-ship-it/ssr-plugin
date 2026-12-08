// probe.cpp -- v3 of the SSR plugin probe.  Hooks nothing and draws nothing.
//
// What v2 taught us (all confirmed against the executable's symbol table):
//   - the swap chain / device / context are MtlSwapChain / MtlDevice / MtlContext, implemented
//     inside GTA5 with the standard D3D11 method order, so plain vtable calls are safe
//   - the engine's render targets are rage::grcRenderTargetDX11 objects:
//       +0x38 = the ID3D11 texture, +0x88 = its shader-resource view, +0x70/+0x72 = width/height
// This version checks those facts at run time, reads the depth texture's description, and copies
// the depth into a CPU-readable texture to look at real values (depth convention, is it readable
// at Present time at all?).  Output: ssr_probe.log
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
typedef void (*PresentCallback)(void* swapChain);
void presentCallbackRegister(PresentCallback cb);   // ScriptHookV SDK, exported by ScriptHookV.dylib
}

struct GUID_ { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
static const GUID_ IID_ID3D11Device    = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
static const GUID_ IID_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a,0xb4,0x48,0x95,0x35,0xd3,0x4f,0x9c}};

static FILE* g_log = nullptr;
static int   g_frame = 0;
static uintptr_t g_exeBase = 0;                    // runtime address of the GTA5 Mach-O header
static const uintptr_t kFileBase = 0x100000000ull; // __TEXT vmaddr of GTA5 in the file
static const uintptr_t kMtlTexture2D_vptr = 0x102885938ull + 16;   // vtable for MtlTexture2D (+16 = object vptr)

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

static bool safe_read(const void* addr, void* out, size_t n)
{
#ifdef __APPLE__
    vm_size_t got = 0;
    kern_return_t kr = vm_read_overwrite(mach_task_self(), (vm_address_t)addr, n, (vm_address_t)out, &got);
    return kr == KERN_SUCCESS && got == n;
#else
    memcpy(out, addr, n);
    return true;
#endif
}
static bool safe_read_ptr(const void* addr, void** out) { return safe_read(addr, out, sizeof(void*)); }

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

// ---- raw D3D11 calls (method indices verified against the executable's symbols) ----
typedef long     (*GetDeviceFn)(void* self, const GUID_* iid, void** out);          // IDXGISwapChain[7]
typedef long     (*GetBufferFn)(void* self, uint32_t idx, const GUID_* iid, void** out); // [9]
typedef void     (*GetImmCtxFn)(void* self, void** ctx);                            // ID3D11Device[40]
typedef long     (*CreateTex2DFn)(void* dev, const uint32_t* desc, const void* init, void** out); // [5]
typedef void     (*GetDescFn)(void* self, uint32_t* desc);                          // Texture2D[10], view[8]
typedef void     (*ViewGetResFn)(void* view, void** res);                           // view[7]
typedef void     (*CopyResFn)(void* ctx, void* dst, void* src);                     // ctx[47]
struct MapRes { void* pData; uint32_t RowPitch, DepthPitch; };
typedef long     (*MapFn)(void* ctx, void* res, uint32_t sub, uint32_t type, uint32_t flags, MapRes* out); // [14]
typedef void     (*UnmapFn)(void* ctx, void* res, uint32_t sub);                    // [15]
typedef uint32_t (*ReleaseFn)(void* self);                                          // [2]

static void** vtable_of(void* obj)
{
    void** vt = nullptr;
    if (!obj || !safe_read_ptr(obj, (void**)&vt)) return nullptr;
    return vt;
}
static void* vslot(void* obj, int idx)
{
    void** vt = vtable_of(obj); void* fn = nullptr;
    if (vt) safe_read_ptr(vt + idx, &fn);
    return fn;
}
static void release(void* obj) { void* fn = vslot(obj, 2); if (fn) ((ReleaseFn)fn)(obj); }

static void log_tex_desc(const char* what, const uint32_t* d)
{
    logf_("    %s: %ux%u mips=%u array=%u format=%u samples=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x",
          what, d[0], d[1], d[2], d[3], d[4], d[5], d[7], d[8], d[9], d[10]);
}

// Copies the depth texture into a staging texture and logs a grid of raw texel values.
static void readback(void* dev, void* ctx, void* tex, const uint32_t* d)
{
    if (d[5] != 1) { logf_("    readback skipped: MSAA depth (%u samples)", d[5]); return; }
    uint32_t sd[14]; memcpy(sd, d, sizeof sd);
    sd[7] = 3;        // D3D11_USAGE_STAGING
    sd[8] = 0;        // no bind flags
    sd[9] = 0x20000;  // D3D11_CPU_ACCESS_READ
    sd[10] = 0;
    void* stg = nullptr;
    void* createTex = vslot(dev, 5);
    long hr = createTex ? ((CreateTex2DFn)createTex)(dev, sd, nullptr, &stg) : -1;
    logf_("    CreateTexture2D(staging) hr=0x%lx tex=%p", hr, stg);
    if (hr < 0 || !stg) return;

    void* copyRes = vslot(ctx, 47);
    if (copyRes) ((CopyResFn)copyRes)(ctx, stg, tex);
    logf_("    CopyResource done");

    MapRes m = {nullptr, 0, 0};
    void* mapFn = vslot(ctx, 14);
    hr = mapFn ? ((MapFn)mapFn)(ctx, stg, 0, 1 /*D3D11_MAP_READ*/, 0, &m) : -1;
    logf_("    Map hr=0x%lx pData=%p rowPitch=%u", hr, m.pData, m.RowPitch);
    if (hr >= 0 && m.pData) {
        uint32_t bpt = (d[4] == 20 || d[4] == 19) ? 8 : 4;   // R32G8X24 formats are 8 bytes per texel
        logf_("    depth samples (raw first 32 bits of each texel; x = 10%%..90%% across, y = 10%%..90%% down):");
        for (int yi = 1; yi <= 9; yi += 2) {
            char line[512]; int n = 0;
            uint32_t y = d[1] * yi / 10;
            for (int xi = 1; xi <= 9; xi += 2) {
                uint32_t x = d[0] * xi / 10;
                uint32_t raw = 0;
                if (!safe_read((const char*)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpt, &raw, 4)) raw = 0xdeadbeef;
                float f; memcpy(&f, &raw, 4);
                n += snprintf(line + n, sizeof line - n, " %08x(%.5g)", raw, f);
            }
            logf_("      y=%3u%%:%s", yi * 10, line);
        }
        void* unmap = vslot(ctx, 15);
        if (unmap) ((UnmapFn)unmap)(ctx, stg, 0);
    }
    release(stg);
}

// Looks at one rage::grcRenderTargetDX11 global.
static void analyze_rt(const char* name, uintptr_t fileAddr, void* dev, void* ctx, bool doReadback)
{
    void** slot = (void**)(g_exeBase + (fileAddr - kFileBase));
    void* obj = nullptr;
    if (!safe_read_ptr(slot, &obj) || !obj) { logf_("  %s: null", name); return; }

    uint64_t wh = 0; safe_read((char*)obj + 0x70, &wh, 8);
    void* tex = nullptr;  safe_read_ptr((char*)obj + 0x38, &tex);
    void* view = nullptr; safe_read_ptr((char*)obj + 0x88, &view);
    logf_("  %s: obj=%p  %ux%u  texture=%p  view=%p", name, obj, (unsigned)(wh & 0xffff), (unsigned)((wh >> 16) & 0xffff), tex, view);

    uint32_t td[14] = {0};
    bool texOk = false;
    if (tex) {
        void** vt = vtable_of(tex);
        texOk = (uintptr_t)vt == g_exeBase + (kMtlTexture2D_vptr - kFileBase);
        logf_("    texture vptr=%p (%s) -> %s", (void*)vt, describe((void*)vt).c_str(),
              texOk ? "is MtlTexture2D" : "NOT MtlTexture2D");
        if (texOk) {
            void* getDesc = vslot(tex, 10);
            if (getDesc) { ((GetDescFn)getDesc)(tex, td); log_tex_desc("texture", td); }
        }
    }
    if (view) {
        void** vvt = vtable_of(view);
        std::string vo = describe((void*)vvt);
        logf_("    view vptr=%p (%s)", (void*)vvt, vo.c_str());
        if (vo.find("GTA5") != std::string::npos) {
            void* res = nullptr;
            void* getRes = vslot(view, 7);
            if (getRes) ((ViewGetResFn)getRes)(view, &res);
            logf_("    view->GetResource = %p (%s the texture above)", res, res == tex ? "SAME as" : "different from");
            if (res) release(res);
            uint32_t vd[16] = {0};
            void* getDesc = vslot(view, 8);
            if (getDesc) {
                ((GetDescFn)getDesc)(view, vd);
                logf_("    view desc: format=%u dimension=%u  w2=%u w3=%u w4=%u", vd[0], vd[1], vd[2], vd[3], vd[4]);
            }
        }
    }
    if (doReadback && texOk) readback(dev, ctx, tex, td);
}

static void probe(void* sc)
{
    logf_("== frame %d  swapChain=%p", g_frame, sc);
    void** scVt = vtable_of(sc);
    void* getDevice = nullptr; void* getBuffer = nullptr;
    if (scVt) { safe_read_ptr(scVt + 7, &getDevice); safe_read_ptr(scVt + 9, &getBuffer); }
    std::string o = owner(getDevice);
    if (o.find("GTA5") == std::string::npos) { logf_("  swap chain is not in GTA5 (%s), stopping", o.c_str()); return; }

    Dl_info di;
    if (dladdr(getDevice, &di) && di.dli_fbase) g_exeBase = (uintptr_t)di.dli_fbase;
    logf_("  GTA5 header at %p (slide 0x%lx)", (void*)g_exeBase, (unsigned long)(g_exeBase - kFileBase));

    void* dev = nullptr;
    long hr = ((GetDeviceFn)getDevice)(sc, &IID_ID3D11Device, &dev);
    void* getImm = dev ? vslot(dev, 40) : nullptr;
    void* ctx = nullptr;
    if (getImm) ((GetImmCtxFn)getImm)(dev, &ctx);
    logf_("  GetDevice hr=0x%lx device=%p context=%p", hr, dev, ctx);
    if (!dev || !ctx) { if (ctx) release(ctx); if (dev) release(dev); return; }

    void* bb = nullptr;
    if (((GetBufferFn)getBuffer)(sc, 0, &IID_ID3D11Texture2D, &bb) >= 0 && bb) {
        uint32_t d[14] = {0};
        void* gd = vslot(bb, 10);
        if (gd) { ((GetDescFn)gd)(bb, d); log_tex_desc("swap chain buffer 0", d); }
        release(bb);
    }

    if (g_frame >= 120) {
        logf_("  -- engine render targets --");
        bool rb = true;   // read depth back on every full probe
        analyze_rt("ms_DepthBuffer",     0x102ced698, dev, ctx, rb);
        analyze_rt("ms_DepthBufferCopy", 0x102ced6a0, dev, ctx, false);
        analyze_rt("ms_BackBuffer",      0x102dbaa78, dev, ctx, false);
        analyze_rt("ms_BackBufferCopy",  0x102dbab10, dev, ctx, false);
    }
    release(ctx);
    release(dev);
    logf_("== probe done");
}

static void onPresent(void* swapChain)
{
    ++g_frame;
    if (g_frame == 1 || g_frame == 120 || g_frame == 600) probe(swapChain);
}

extern "C" __attribute__((visibility("default")))
int DllMain(void* hModule, uint32_t reason, void* reserved)
{
    (void)hModule; (void)reserved;
    if (reason == 1) {   // DLL_PROCESS_ATTACH
        open_log();
        logf_("SSRProbe v3 loaded, registering present callback");
        presentCallbackRegister(onPresent);
    }
    return 1;
}

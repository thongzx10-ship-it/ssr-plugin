// probe.cpp -- v4 of the SSR plugin probe.
//
// What v3 showed (all verified): the engine's depth texture is R32G8X24_TYPELESS 2390x1100 with a
// ready-made R32_FLOAT SRV, the HDR scene target is R16G16B16A16_FLOAT with an SRV, and Map/Copy
// work.  But the depth read back as all zeros at Present time.  Two possible reasons:
//   (a) the depth is already cleared by the time Present is called, or
//   (b) the game was not in the 3D world yet (frame 600 is only ~30 s after launch), or the
//       copy/readback path itself returns zeros.
// v4 separates these:
//   * several probe "windows" over a few minutes (frames 600, 1500, 3000, 5000, 8000), so one of
//     them lands in the world
//   * a CONTROL readback of the swap chain buffer (the final image, certainly not black)
//   * in each window, a one-frame TRACE: the context's vtable slots for Draw*, OMSetRenderTargets,
//     ClearDepthStencilView, ClearRenderTargetView and CopyResource are temporarily replaced by
//     wrappers that log the sequence of passes (which target, which depth, clear values, number of
//     draws in between) for exactly one frame, then restored.
// Output: ssr_probe.log   Built as SSRProbe.shv.dylib by build.yml.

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

static bool is_mtl_texture2d(void* tex)
{
    return g_exeBase && (uintptr_t)vtable_of(tex) == g_exeBase + (kMtlTexture2D_vptr - kFileBase);
}
static bool tex_desc(void* tex, uint32_t* d)
{
    if (!is_mtl_texture2d(tex)) return false;
    void* gd = vslot(tex, 10);
    if (!gd) return false;
    ((GetDescFn)gd)(tex, d);
    return true;
}
static void log_tex_desc(const char* what, const uint32_t* d)
{
    logf_("    %s: %ux%u mips=%u array=%u format=%u samples=%u usage=%u bind=0x%x cpu=0x%x misc=0x%x",
          what, d[0], d[1], d[2], d[3], d[4], d[5], d[7], d[8], d[9], d[10]);
}

// Copies a texture into a staging texture and logs a grid of raw texel values.
// Returns true if at least one sampled value was non-zero.
static bool readback(void* dev, void* ctx, void* tex, const uint32_t* d, uint32_t bytesPerTexel, const char* label)
{
    if (d[5] != 1) { logf_("    %s readback skipped: MSAA (%u samples)", label, d[5]); return false; }
    uint32_t sd[14]; memcpy(sd, d, sizeof sd);
    sd[7] = 3;        // D3D11_USAGE_STAGING
    sd[8] = 0;        // no bind flags
    sd[9] = 0x20000;  // D3D11_CPU_ACCESS_READ
    sd[10] = 0;
    void* stg = nullptr;
    void* createTex = vslot(dev, 5);
    long hr = createTex ? ((CreateTex2DFn)createTex)(dev, sd, nullptr, &stg) : -1;
    if (hr < 0 || !stg) { logf_("    %s: CreateTexture2D(staging) hr=0x%lx", label, hr); return false; }

    void* copyRes = vslot(ctx, 47);
    if (copyRes) ((CopyResFn)copyRes)(ctx, stg, tex);

    MapRes m = {nullptr, 0, 0};
    void* mapFn = vslot(ctx, 14);
    hr = mapFn ? ((MapFn)mapFn)(ctx, stg, 0, 1 /*D3D11_MAP_READ*/, 0, &m) : -1;
    bool nonzero = false;
    if (hr >= 0 && m.pData) {
        logf_("    %s: Map ok, rowPitch=%u; raw first 32 bits (x = 10%%..90%% across, y = 10%%..90%% down):", label, m.RowPitch);
        for (int yi = 1; yi <= 9; yi += 2) {
            char line[512]; int n = 0;
            uint32_t y = d[1] * yi / 10;
            for (int xi = 1; xi <= 9; xi += 2) {
                uint32_t x = d[0] * xi / 10;
                uint32_t raw = 0;
                if (!safe_read((const char*)m.pData + (size_t)y * m.RowPitch + (size_t)x * bytesPerTexel, &raw, 4)) raw = 0xdeadbeef;
                if (raw) nonzero = true;
                float f; memcpy(&f, &raw, 4);
                n += snprintf(line + n, sizeof line - n, " %08x(%.5g)", raw, f);
            }
            logf_("      y=%3u%%:%s", yi * 10, line);
        }
        void* unmap = vslot(ctx, 15);
        if (unmap) ((UnmapFn)unmap)(ctx, stg, 0);
    } else {
        logf_("    %s: Map hr=0x%lx", label, hr);
    }
    release(stg);
    return nonzero;
}

// ---- engine render targets (rage::grcRenderTargetDX11: +0x38 texture, +0x88 view) ----
static void* g_known[4] = {nullptr, nullptr, nullptr, nullptr};
static const char* kKnownName[4] = {"DEPTH", "HDR(ms_BackBuffer)", "HDR copy", "SWAPCHAIN"};

static void* rt_texture(uintptr_t fileAddr)
{
    void** slot = (void**)(g_exeBase + (fileAddr - kFileBase));
    void* obj = nullptr; safe_read_ptr(slot, &obj);
    void* tex = nullptr;
    if (obj) safe_read_ptr((char*)obj + 0x38, &tex);
    return tex;
}

// ---- one-frame trace through temporary vtable hooks ----
static bool     g_capture = false;
static uint32_t g_draws = 0, g_drawsTotal = 0, g_events = 0, g_traceLines = 0;
static const uint32_t kMaxTrace = 700;
static void*    g_seen[64]; static int g_nseen = 0;
static void*    g_lastRt0 = (void*)1; static void* g_lastDsv = (void*)1; static uint32_t g_lastN = 99;

static void trace(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void trace(const char* fmt, ...)
{
    if (!g_log) return;
    if (g_traceLines >= kMaxTrace) { if (g_traceLines == kMaxTrace) { fputs("T: (trace truncated)\n", g_log); ++g_traceLines; } return; }
    ++g_traceLines;
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log);
    if ((g_traceLines & 15) == 0) fflush(g_log);
}

static void* view_resource(void* view)
{
    if (!view) return nullptr;
    void* gr = vslot(view, 7);
    if (!gr) return nullptr;
    void* res = nullptr;
    ((ViewGetResFn)gr)(view, &res);
    if (res) release(res);       // GetResource AddRefs; we only want the identity
    return res;
}

static const char* tex_name(void* tex)
{
    if (!tex) return "none";
    for (int i = 0; i < 4; ++i) if (g_known[i] == tex) return kKnownName[i];
    for (int i = 0; i < g_nseen; ++i) if (g_seen[i] == tex) return "other";
    if (g_nseen < 64) {
        g_seen[g_nseen++] = tex;
        uint32_t d[14] = {0};
        if (tex_desc(tex, d))
            trace("T:   new target %p: %ux%u fmt=%u samples=%u bind=0x%x", tex, d[0], d[1], d[4], d[5], d[8]);
        else
            trace("T:   new target %p: (not a MtlTexture2D)", tex);
    }
    return "other";
}

typedef void (*DrawFn)(void*, uint32_t, uint32_t);
typedef void (*DrawIdxFn)(void*, uint32_t, uint32_t, int32_t);
typedef void (*DrawIdxInstFn)(void*, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*DrawInstFn)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*OMSetFn)(void*, uint32_t, void* const*, void*);
typedef void (*ClearRtvFn)(void*, void*, const float*);
typedef void (*ClearDsvFn)(void*, void*, uint32_t, float, uint8_t);

static DrawFn        o_Draw;
static DrawIdxFn     o_DrawIndexed;
static DrawIdxInstFn o_DrawIndexedInstanced;
static DrawInstFn    o_DrawInstanced;
static OMSetFn       o_OMSet;
static ClearRtvFn    o_ClearRtv;
static ClearDsvFn    o_ClearDsv;
static CopyResFn     o_CopyRes;

static void H_Draw(void* s, uint32_t a, uint32_t b)                                  { ++g_draws; ++g_drawsTotal; o_Draw(s, a, b); }
static void H_DrawIndexed(void* s, uint32_t a, uint32_t b, int32_t c)                { ++g_draws; ++g_drawsTotal; o_DrawIndexed(s, a, b, c); }
static void H_DrawIndexedInstanced(void* s, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
                                                                                     { ++g_draws; ++g_drawsTotal; o_DrawIndexedInstanced(s, a, b, c, d, e); }
static void H_DrawInstanced(void* s, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { ++g_draws; ++g_drawsTotal; o_DrawInstanced(s, a, b, c, d); }

static void H_OMSet(void* s, uint32_t n, void* const* rtvs, void* dsv)
{
    if (g_capture) {
        void* rtv0 = nullptr;
        if (n && rtvs) safe_read_ptr(rtvs, &rtv0);
        void* t0 = view_resource(rtv0);
        void* td = view_resource(dsv);
        if (t0 != g_lastRt0 || td != g_lastDsv || n != g_lastN) {
            const char* a = tex_name(t0);
            const char* b = tex_name(td);
            trace("T: OMSET n=%u rt0=%s(%p) dsv=%s(%p)  draws=%u", n, a, t0, b, td, g_draws);
            g_draws = 0; ++g_events;
            g_lastRt0 = t0; g_lastDsv = td; g_lastN = n;
        }
    }
    o_OMSet(s, n, rtvs, dsv);
}

static void H_ClearRtv(void* s, void* rtv, const float* color)
{
    if (g_capture) {
        float c[4] = {0, 0, 0, 0};
        if (color) safe_read(color, c, sizeof c);
        trace("T: CLEAR_RT %s  color=(%g,%g,%g,%g)  draws=%u", tex_name(view_resource(rtv)), c[0], c[1], c[2], c[3], g_draws);
        g_draws = 0; ++g_events;
    }
    o_ClearRtv(s, rtv, color);
}

static void H_ClearDsv(void* s, void* dsv, uint32_t flags, float z, uint8_t st)
{
    if (g_capture) {
        trace("T: CLEAR_DEPTH %s  flags=%u z=%g stencil=%u  draws=%u", tex_name(view_resource(dsv)), flags, z, (unsigned)st, g_draws);
        g_draws = 0; ++g_events;
    }
    o_ClearDsv(s, dsv, flags, z, st);
}

static void H_CopyRes(void* s, void* dst, void* src)
{
    if (g_capture) {
        trace("T: COPY %s <- %s  draws=%u", tex_name(dst), tex_name(src), g_draws);
        g_draws = 0; ++g_events;
    }
    o_CopyRes(s, dst, src);
}

struct HookDef { int idx; void* hook; void** orig; };
static HookDef g_hooks[] = {
    {12, (void*)H_DrawIndexed,          (void**)&o_DrawIndexed},
    {13, (void*)H_Draw,                 (void**)&o_Draw},
    {20, (void*)H_DrawIndexedInstanced, (void**)&o_DrawIndexedInstanced},
    {21, (void*)H_DrawInstanced,        (void**)&o_DrawInstanced},
    {33, (void*)H_OMSet,                (void**)&o_OMSet},
    {47, (void*)H_CopyRes,              (void**)&o_CopyRes},
    {50, (void*)H_ClearRtv,             (void**)&o_ClearRtv},
    {53, (void*)H_ClearDsv,             (void**)&o_ClearDsv},
};
static const int kNumHooks = (int)(sizeof g_hooks / sizeof g_hooks[0]);
static void** g_hookVt = nullptr;
static bool   g_hooked = false;

static bool write_slot(void** slot, void* val)
{
#ifdef __APPLE__
    vm_address_t page = (vm_address_t)slot & ~((vm_address_t)vm_page_size - 1);
    kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE,
                                  VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr != KERN_SUCCESS) { logf_("  vm_protect failed: %d", kr); return false; }
    __atomic_store_n(slot, val, __ATOMIC_RELEASE);
    return true;
#else
    (void)slot; (void)val;
    return false;
#endif
}

static void uninstall_hooks()
{
    if (!g_hooked || !g_hookVt) return;
    for (int i = 0; i < kNumHooks; ++i)
        if (*g_hooks[i].orig) write_slot(g_hookVt + g_hooks[i].idx, *g_hooks[i].orig);
    g_hooked = false;
}

static bool install_hooks(void* ctx)
{
    g_hookVt = vtable_of(ctx);
    if (!g_hookVt) return false;
    for (int i = 0; i < kNumHooks; ++i) {
        void* cur = nullptr;
        safe_read_ptr(g_hookVt + g_hooks[i].idx, &cur);
        *g_hooks[i].orig = cur;
    }
    g_hooked = true;
    for (int i = 0; i < kNumHooks; ++i) {
        if (!write_slot(g_hookVt + g_hooks[i].idx, g_hooks[i].hook)) { uninstall_hooks(); return false; }
    }
    return true;
}

static void begin_capture(void* ctx)
{
    g_draws = g_drawsTotal = g_events = g_traceLines = 0;
    g_nseen = 0; g_lastRt0 = g_lastDsv = (void*)1; g_lastN = 99;
    if (install_hooks(ctx)) {
        g_capture = true;
        logf_("  trace armed: hooks installed, the next frame will be traced");
    } else {
        logf_("  trace NOT armed: hook install failed");
    }
}

static void end_capture()
{
    if (!g_hooked) return;
    g_capture = false;
    uninstall_hooks();
    logf_("T: end of frame: %u draws total, %u logged events (%u log lines)", g_drawsTotal, g_events, g_traceLines);
    if (g_events == 0) logf_("T: no calls seen through MtlContext's vtable -> the engine may call another context class");
    fflush(g_log);
}

// ---- probe window ----
static int g_window = 0;

static void window(void* sc)
{
    ++g_window;
    logf_("== window %d at frame %d", g_window, g_frame);
    void** scVt = vtable_of(sc);
    void* getDevice = nullptr; void* getBuffer = nullptr;
    if (scVt) { safe_read_ptr(scVt + 7, &getDevice); safe_read_ptr(scVt + 9, &getBuffer); }
    if (owner(getDevice).find("GTA5") == std::string::npos) { logf_("  swap chain is not in GTA5, stopping"); return; }
    Dl_info di;
    if (dladdr(getDevice, &di) && di.dli_fbase) g_exeBase = (uintptr_t)di.dli_fbase;

    void* dev = nullptr;
    long hr = ((GetDeviceFn)getDevice)(sc, &IID_ID3D11Device, &dev);
    void* getImm = dev ? vslot(dev, 40) : nullptr;
    void* ctx = nullptr;
    if (getImm) ((GetImmCtxFn)getImm)(dev, &ctx);
    logf_("  GetDevice hr=0x%lx device=%p context=%p", hr, dev, ctx);
    if (!dev || !ctx) { if (ctx) release(ctx); if (dev) release(dev); return; }

    g_known[0] = rt_texture(0x102ced698);   // ms_DepthBuffer
    g_known[1] = rt_texture(0x102dbaa78);   // ms_BackBuffer
    g_known[2] = rt_texture(0x102dbab10);   // ms_BackBufferCopy

    // CONTROL: the swap chain buffer is the final image; if this reads back as zeros the readback path is broken
    void* bb = nullptr;
    if (((GetBufferFn)getBuffer)(sc, 0, &IID_ID3D11Texture2D, &bb) >= 0 && bb) {
        g_known[3] = bb;
        uint32_t d[14] = {0};
        if (tex_desc(bb, d)) {
            log_tex_desc("swap chain buffer", d);
            bool nz = readback(dev, ctx, bb, d, 4, "CONTROL swap chain buffer");
            logf_("  CONTROL result: %s", nz ? "non-zero (readback works)" : "ALL ZERO (readback path suspect)");
        }
        release(bb);
    }

    uint32_t dd[14] = {0};
    if (g_known[0] && tex_desc(g_known[0], dd)) {
        log_tex_desc("depth texture", dd);
        bool nz = readback(dev, ctx, g_known[0], dd, (dd[4] == 19 || dd[4] == 20) ? 8 : 4, "DEPTH at Present");
        logf_("  DEPTH result at Present: %s", nz ? "non-zero (depth survives to Present)" : "ALL ZERO");
    }
    uint32_t hd[14] = {0};
    if (g_known[1] && tex_desc(g_known[1], hd)) log_tex_desc("HDR target", hd);

    begin_capture(ctx);
    release(ctx);
    release(dev);
}

static void onPresent(void* swapChain)
{
    ++g_frame;
    if (g_capture) end_capture();    // the frame that just ended was the traced one
    if (g_frame == 600 || g_frame == 1500 || g_frame == 3000 || g_frame == 5000 || g_frame == 8000)
        window(swapChain);
}

extern "C" __attribute__((visibility("default")))
int DllMain(void* hModule, uint32_t reason, void* reserved)
{
    (void)hModule; (void)reserved;
    if (reason == 1) {   // DLL_PROCESS_ATTACH
        open_log();
        logf_("SSRProbe v4 loaded, registering present callback");
        presentCallbackRegister(onPresent);
    }
    return 1;
}

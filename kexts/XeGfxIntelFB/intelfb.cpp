// XeGfxIntelFramebuffer: an IOFramebuffer subclass with "Intel" in its class name. CoreDisplay picks the GPU vendor
// from the IOFramebuffer class name, and a vendorless name turns IOPresentment off for WindowServer (I-108). The
// class name is unchanged by the base class below, so that fix still holds.
// The base is IOFramebuffer, not IONDRVFramebuffer: this framebuffer is published as a child nub of the iGPU with no
// ndrv controller under it, and IONDRVFramebuffer::start() expects one. IOFramebuffer::start() is also what NMIntelFB
// calls, and that is the framebuffer in this tree WindowServer's newUserClient() works with on this guest.
// <wtl> fork: nvgfx | author: watchthelight </wtl>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <mach/mach_time.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOPlatformExpert.h>

#define XIFBLOG(fmt, ...) IOLog("XeGfxIntelFB: " fmt "\n", ##__VA_ARGS__)
/* Kept in step with CFBundleShortVersionString so a rebuild is visible in the log AND in the
   binary's own bytes: only a changed binary gets a new LC_UUID, and without one the AuxKC diff
   is skipped and a plist-only fix never reaches the kernel. */
#define XIFB_VERSION "0.28+vmfix20"

// Boot guard as in NMIntelFB: each start counts in NVRAM, 120 s of uptime after start clears it, and two counted starts
// in a row make probe decline so IONDRVFramebuffer drives the panel again. Boot-arg -xeintelfboff declines always.
#define XIFB_GUARD_VAR "xeintelfb-starts"
// About This Mac shows "model" followed by the VRAM size; name the chip generation and graphics architecture
static const char *xifbModelName(uint16_t dev)
{
    switch (dev) {
    case 0x7d67: case 0x7d41: return "Intel Arrow Lake Xe-LPG";
    case 0x7d51: case 0x7dd1: return "Intel Arrow Lake Xe-LPG+";
    case 0x7d40: case 0x7d45: case 0x7d55: case 0x7dd5: return "Intel Meteor Lake Xe-LPG";
    case 0xa7ab: return "Intel Graphics (RPL-P)";   /* the part this project passes through */
    default: return "Intel Xe Graphics";
    }
}
static unsigned xifbGuardStarts(IORegistryEntry *o)
{
    OSObject *v = o->copyProperty(XIFB_GUARD_VAR); OSData *d = OSDynamicCast(OSData, v);
    unsigned n = (d && d->getLength() >= 1) ? *(const unsigned char *)d->getBytesNoCopy() : 0;
    if (v) v->release();
    return n;
}
static bool xifbGuardTripped()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return false;
    bool t = xifbGuardStarts(o) >= 2; o->release(); return t;
}
static void xifbGuardCount()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    unsigned char n = (unsigned char)(xifbGuardStarts(o) + 1);
    if (OSData *d = OSData::withBytes(&n, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard: start %u without WindowServer so far (off after 2)", n); d->release(); }
    o->release();
}
static void xifbGuardClear()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    // removeProperty did not reach NVRAM (N-283); a zero count does, the same way the count itself is written
    // every start arms its own clear: a once-per-boot clear left a second start of the same boot counted (I-141)
    unsigned char z = 0;
    if (OSData *d = OSData::withBytes(&z, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard cleared: still up 120 s after start"); d->release(); }
    o->release();
}

// kmutil places a kext in a kernel collection only with a _kmod_info symbol (Xcode generates it; this build does not)
#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(org.watchthelight.XeGfxIntelFB, "0.9.20", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }


// The panel's EDID over the eDP AUX channel (AUX A, display version 14 layout), which the firmware left powered for
// its own modeset. Without it macOS sees "Unknown Display" and none of the panel's overrides (name, HiDPI sizes) apply.
#define XIFB_AUX_CTL  0x64010
#define XIFB_AUX_DATA 0x64014
static volatile uint32_t *gRegs;
static uint32_t xr(uint32_t o) { return gRegs[o / 4]; }
static void xw(uint32_t o, uint32_t v) { gRegs[o / 4] = v; }
static int xifbAux(const uint8_t *tx, int ntx, uint8_t *rx, int nrx)
{
    for (int i = 0; i < 100 && (xr(XIFB_AUX_CTL) & (1u << 31)); i++) IODelay(100);
    if (xr(XIFB_AUX_CTL) & (1u << 31)) return -1;
    for (int i = 0; i < ntx; i += 4) {
        uint32_t v = 0;
        for (int j = 0; j < 4 && i + j < ntx; j++) v |= (uint32_t)tx[i + j] << (24 - 8 * j);
        xw(XIFB_AUX_DATA + i, v);
    }
    // send busy, done, irq, timeout/receive error clears, max timeout, size, sync pulses 18 and 32, power request kept
    uint32_t ctl = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28) | (3u << 26) | (1u << 25) | ((uint32_t)ntx << 20) |
                   ((18u - 1) << 5) | (32u - 1) | (1u << 19);
    xw(XIFB_AUX_CTL, ctl);
    uint32_t st = 0;
    for (int i = 0; i < 200; i++) { st = xr(XIFB_AUX_CTL); if (!(st & (1u << 31))) break; IODelay(50); }
    xw(XIFB_AUX_CTL, st | (1u << 30) | (1u << 28) | (1u << 25));
    if ((st & (1u << 31)) || (st & ((1u << 28) | (1u << 25)))) return -1;
    int n = (st >> 20) & 0x1f; if (n > nrx) n = nrx;
    for (int i = 0; i < n; i++) rx[i] = (uint8_t)(xr(XIFB_AUX_DATA + (i & ~3)) >> (24 - 8 * (i & 3)));
    return n;
}
// one I2C-over-AUX transfer to the EDID address 0x50, retried while the sink defers
static int xifbI2c(uint8_t req, const uint8_t *data, int nd, uint8_t *rx, int nrx)
{
    uint8_t tx[20] = { (uint8_t)(req << 4), 0, 0x50, (uint8_t)(nd ? nd - 1 : (nrx > 1 ? nrx - 2 : 0)) };
    int ntx = (nd || nrx > 1) ? 4 : 3;
    for (int i = 0; i < nd; i++) tx[ntx++] = data[i];
    for (int t = 0; t < 7; t++) {
        int n = xifbAux(tx, ntx, rx, nrx);
        if (n >= 1 && !(rx[0] & 0xf0)) return n;
        IODelay(500);
    }
    return -1;
}
/* This panel's EDID (Samsung ATNA40HQ01-0, base block + CTA extension), read over i915 sysfs on
 * the host. Fallback for when the AUX A read fails: after i915 probe the display power domain is
 * down, so the I2C-over-AUX transfer gets no answer on bare metal or passthrough alike, and the
 * panel stays unnamed -- CoreDisplay then may never converge a mode (DisplayPipe::Commit hangs)
 * and picks a wrong colour profile (blue-tinted login screen). */
static const uint8_t xifbEmbeddedEdid[256] = {
    0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x4c,0x83,0x03,0x42,0x00,0x00,0x00,0x00,
    0x00,0x22,0x01,0x04,0xb5,0x1e,0x13,0x78,0x03,0x66,0x85,0xae,0x51,0x38,0xb9,0x24,
    0x0a,0x50,0x54,0x00,0x00,0x00,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0xfd,0xff,0x40,0x58,0xb0,0x08,0x28,0x70,0x30,0x20,
    0x20,0x01,0x2c,0xbe,0x00,0x00,0x1e,0x00,0x00,0x00,0x00,0xfd,0x00,0x1e,0x78,0xe6,
    0xe6,0x47,0x01,0x0a,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xfe,0x00,0x53,
    0x44,0x43,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xfc,
    0x00,0x41,0x54,0x4e,0x41,0x34,0x30,0x48,0x51,0x30,0x31,0x2d,0x30,0x20,0x02,0xca,
    0x02,0x03,0x23,0x00,0xe3,0x05,0x80,0x00,0xe6,0x06,0x05,0x01,0x8f,0x6a,0x01,0x73,
    0x1a,0x00,0x00,0x03,0x0b,0x1e,0x78,0x00,0xa0,0x8f,0x01,0x6a,0x02,0x78,0x00,0x00,
    0x00,0x00,0x8d,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xb2,
};
static bool xifbReadEdid(uint8_t *edid, int *len)
{
    uint8_t off = 0, rx[17];
    if (xifbI2c(0x4, &off, 1, rx, 1) < 1) return false;    // write, middle of transaction: offset 0
    int want = 128;
    for (int pos = 0; pos < want; pos += 16) {
        if (xifbI2c(0x5, nullptr, 0, rx, 17) != 17) return false;
        bcopy(rx + 1, edid + pos, 16);
        if (pos == 112) want = edid[126] ? 256 : 128;       // base block plus at most one extension (no segment pointer)
    }
    xifbI2c(0x1, nullptr, 0, rx, 1);                        // stop
    static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (memcmp(edid, hdr, 8)) return false;
    for (int b = 0; b < want; b += 128) { uint8_t c = 0; for (int i = 0; i < 128; i++) c += edid[b + i]; if (c) return false; }
    *len = want;
    return true;
}
// pipe A's frame counter over about half a second: the refresh rate the firmware's mode runs at, in 16.16
static uint32_t xifbMeasureHz()
{
    const uint32_t fc = 0x70040;
    uint32_t a = xr(fc), b = a;
    for (int i = 0; i < 100 && (b = xr(fc)) == a; i++) IODelay(500);
    if (b == a) return 0;
    uint64_t t0 = mach_absolute_time(); IOSleep(500);
    uint32_t c = xr(fc); for (int i = 0; i < 100 && xr(fc) == c; i++) IODelay(100);
    uint64_t t1 = mach_absolute_time(), ns; absolutetime_to_nanoseconds(t1 - t0, &ns);
    uint32_t frames = xr(fc) - b;
    return ns ? (uint32_t)(((uint64_t)frames << 16) * 1000000000ull / ns) : 0;
}
// the EDID detailed timing nearest the measured rate, so the reported refresh is the panel's exact one
static uint32_t xifbSnapHz(const uint8_t *e, int len, uint32_t meas)
{
    uint32_t best = meas, bd = ~0u;
    auto dtd = [&](const uint8_t *d) {
        uint32_t clk = (d[0] | d[1] << 8) * 10000u; if (!clk) return;
        uint32_t ht = d[2] | (d[4] & 0xf0) << 4, hb = d[3] | (d[4] & 0x0f) << 8;
        uint32_t vt = d[5] | (d[7] & 0xf0) << 4, vb = d[6] | (d[7] & 0x0f) << 8;
        uint64_t tot = (uint64_t)(ht + hb) * (vt + vb); if (!tot) return;
        uint32_t hz = (uint32_t)(((uint64_t)clk << 16) / tot), d0 = hz > meas ? hz - meas : meas - hz;
        if (d0 < bd) { bd = d0; best = hz; }
    };
    for (int i = 0; i < 4; i++) dtd(e + 54 + 18 * i);
    if (len >= 256 && e[128] == 0x02) for (int o = e[130]; o >= 4 && o + 18 <= 127; o += 18) dtd(e + 128 + o);
    return (meas && bd > meas / 50) ? meas : best;    // more than 2 % off: keep the measurement
}


// Hardware cursor on pipe A's cursor plane. Without one IOFramebuffer draws a software cursor, every move damages a
// rect around it, and WindowServer recomposites blurred window backdrops there (the I-119 square).
// The GOP maps a GGTT block for its framebuffer (0xff000000 on the Legion, 0xff600000 on another laptop's firmware, so
// the address is read from PLANE_SURF, not assumed). Our 64 pages at XIFB_CUR_GGTT lie in i915's reserved top of GGTT, so
// pointing them at our own pages leaves everything else alone as long as the GOP block ends below them (curSetup checks).
#define XIFB_CUR_DIM   256u
#define XIFB_CUR_GGTT  0xfffa0000u
#define XIFB_GSM       0x800000u                     // GGTT PTEs in BAR0
#define XIFB_CUR_CTL   0x70080
#define XIFB_CUR_BASE  0x70084
#define XIFB_CUR_POS   0x70088
#define XIFB_CUR_WM0   0x70140
#define XIFB_CUR_SAGV  0x70158
#define XIFB_CUR_BUF   0x7017c
#define XIFB_P1_BUF    0x7027c
#define XIFB_P1_SURF   0x7019c
// PLANE_CTL_1_A, PLANE_STRIDE_1_A and PLANE_SIZE_1_A (i915 intel_display_regs.h; same offsets as REG_PLANE_*_1A in
// shim/include/xg_fbreloc.h). Used only to find where the firmware framebuffer ends.
#define XIFB_P1_CTL    0x70180
#define XIFB_P1_STRIDE 0x70188
#define XIFB_P1_SIZE   0x70190

/* The synthetic panel timing, used only when the display engine is dark and the plane registers carry no mode.
   This machine's eDP is 2880x1800; it is native 120 Hz (60 Hz is also available), so the synchronisation
   values modelled here are the panel's own rather than the firmware's. */
#define XIFB_SYNTH_W   2880u
#define XIFB_SYNTH_H   1800u

// The two power states NVRMFB registers: off, and on + usable. Without an immediate acknowledge a power change
// queues on IOFramebuffer's controller thread and waits (45 s timeout), which froze every display on restart.
static IOPMPowerState xifbPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

class XeGfxIntelFramebuffer : public IOFramebuffer {
    OSDeclareDefaultStructors(XeGfxIntelFramebuffer)
    uint8_t fEdid[256]; int fEdidLen = 0; uint32_t fHz16 = 0;
    IOMemoryMap *fMmio = nullptr; volatile uint32_t *fR = nullptr;
    IOBufferMemoryDescriptor *fCurMem = nullptr; IOMemoryMap *fCurMap = nullptr; uint32_t *fCurKva = nullptr;
    uint64_t fCurPte[XIFB_CUR_DIM * XIFB_CUR_DIM * 4 / 4096] = {};
    IOSimpleLock *fCurLock = nullptr; bool fCurReady = false, fCurDdb = false, fCurOn = false;
    // The scan-out surface this framebuffer publishes. It is our own physically contiguous system memory, not a
    // BAR2/GGTT window: the accelerator maps this aperture and copies composited frames into it.
    IOBufferMemoryDescriptor *fVBuf = nullptr;
    IOMemoryMap *fSurfMap = nullptr;
    IOPhysicalAddress fApertureBase = 0; IOPhysicalLength fApertureLen = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0; bool fFromGop = false;
    // transcoder timing (active, total, sync start/end) for getTimingInfoForDisplayMode
    uint32_t fHT = 0, fVT = 0, fHSS = 0, fHSE = 0, fVSS = 0, fVSE = 0;
    uint64_t fPclk = 0;
    // WindowServer paces an accelerated display on its VBL interrupt. Without one the first frame never completed and
    // WindowServer stalled every display (NMIntelFB's note), so a timer supplies the panel's VBL.
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl, fConnect;
    thread_call_t fVblTimer = nullptr;
    thread_call_t fCfgTimer = nullptr;
    bool fCfgFixed = false;
    uintptr_t fWSAA = 0;
    bool fixIOFBConfigOnce();
    uint64_t fVblNext = 0, fFrameNs = 16666667ull;
    volatile bool fStopping = false;
    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        XeGfxIntelFramebuffer *me = (XeGfxIntelFramebuffer *)p0;
        if (me->fStopping) return;
        if (me->fVbl.proc) me->fVbl.proc(me->fVbl.target, me->fVbl.ref);
        uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
        uint64_t now = mach_absolute_time();
        me->fVblNext = (me->fVblNext && me->fVblNext + period > now) ? me->fVblNext + period : now + period;
        thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
    }
    void armVbl() {
        fVblTimer = thread_call_allocate(vblFire, this);
        if (fVblTimer) {
            uint64_t d; clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
            fVblNext = d; thread_call_enter_delayed(fVblTimer, d);
        }
        XIFBLOG("vbl timer %s", fVblTimer ? "armed" : "ALLOCATE FAILED");
    }
    uint32_t rd(uint32_t o) { return fR[o / 4]; }
    void wr(uint32_t o, uint32_t v) { fR[o / 4] = v; }
    void waitFrame() { uint32_t a = rd(0x70040); for (int i = 0; i < 50 && rd(0x70040) == a; i++) IODelay(500); }
    // our PTEs, rewritten when anything else changed them; PAT index 2 (uncached) like i915 gives scanout on MTL
    void curPtes() {
        volatile uint64_t *g = (volatile uint64_t *)((volatile uint8_t *)fR + XIFB_GSM) + (XIFB_CUR_GGTT >> 12);
        bool chg = false;
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) if (g[i] != fCurPte[i]) { g[i] = fCurPte[i]; chg = true; }
        if (chg) { wr(0x101008, 1); (void)rd(0x101008); }
    }
    // The plane geometry this framebuffer reports, and where it came from. A VFIO pass-through can leave the
    // display engine dark -- the live VM logs cur/surf/buf/ctl all 00000000, so PIPE_A and PLANE_1_A read zero --
    // and answering 0 x 0 makes IOAccelDisplayPipe::init_framebuffer_resource bail before the scanout is ever
    // examined. So when the plane registers carry no usable linear mode, the panel's own timing is synthesised
    // instead: 2880x1800, row bytes 2880*4 = 11520. It is logged as synthesised so the two cases can
    // never be confused, and -xeintelfbnosynth restores the old refuse-to-guess behaviour in one boot-arg.
    struct XifbGeom { uint32_t stride; uint32_t width; uint32_t height; bool fromGop; };
    XifbGeom geom();
    // what the framebuffer reports as its system aperture: the scan-out buffer allocated in start(), so the
    // accelerator can map it and copy frames into it (NMIntelFB builds the same kind of range for its panel).
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;

    bool curSetup() {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfbnohwc", &off, sizeof off) || !fR) return false;
        // Accept the GOP's framebuffer wherever the firmware put it, as long as it ends below our cursor pages. The block
        // is PLANE_SURF (page aligned base) for PLANE_STRIDE (64 byte units, linear) times PLANE_SIZE height (field is
        // height - 1, bits 31:16) bytes, the same arithmetic as fbr_target_scanned() in xg_fbreloc.h. A tiled plane has
        // another stride unit, so it is refused rather than guessed at. The idea of not pinning the address comes from a
        // public fork's 0.9.5 (a laptop whose GOP sits at 0xff600000); this check is our own.
        // PLANE_BUF_CFG stays pinned (start 0, end 0x7ff: all 2048 DBUF blocks): curDdb() carves the cursor's 32 blocks
        // out of exactly that allocation and writes plane 1 back as 0x07df0000. A different split would be overwritten
        // blindly. That depends on the display engine's DBUF, not on a GGTT address, so it is not machine specific here.
        const uint32_t surf = rd(XIFB_P1_SURF), pctl = rd(XIFB_P1_CTL);
        const uint64_t fbBytes = ((uint64_t)(rd(XIFB_P1_STRIDE) & 0x7ffu) * 64u) * (((rd(XIFB_P1_SIZE) >> 16) & 0xffffu) + 1u);
        const uint64_t fbEnd = (uint64_t)surf + ((fbBytes + 0xfffu) & ~0xfffull);
        const bool tiled = (pctl & (7u << 10)) != 0;                       // PLANE_CTL_TILED bits 12:10, 0 is linear
        const bool overlap = !fbBytes || fbEnd > XIFB_CUR_GGTT;      // the block must end at or below our 64 pages (also refuses one above)
        if (rd(XIFB_CUR_CTL) || !surf || (surf & 0xfffu) || tiled || overlap || rd(XIFB_P1_BUF) != 0x07ff0000u) {
            XIFBLOG("hw cursor off: display not as the GOP left it (cur %08x surf %08x end %llx buf %08x ctl %08x)", rd(XIFB_CUR_CTL),
                    surf, (unsigned long long)fbEnd, rd(XIFB_P1_BUF), pctl);
            return false;
        }
        const size_t bytes = XIFB_CUR_DIM * XIFB_CUR_DIM * 4;
        fCurMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes, 0x7ffffff000ull);
        if (!fCurMem || fCurMem->prepare() != kIOReturnSuccess) { XIFBLOG("hw cursor off: no memory"); return false; }
        fCurMap = fCurMem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!fCurMap) { XIFBLOG("hw cursor off: no mapping"); return false; }
        fCurKva = (uint32_t *)fCurMap->getVirtualAddress();
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) {
            IOByteCount len = 0; addr64_t pa = fCurMem->getPhysicalSegment((IOByteCount)i * 4096, &len, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfff)) { XIFBLOG("hw cursor off: page %u at %llx", i, (unsigned long long)pa); return false; }
            fCurPte[i] = pa | 1 | (1ull << 53);
        }
        bzero(fCurKva, bytes); __asm__ __volatile__("sfence" ::: "memory");
        fCurLock = IOSimpleLockAlloc();
        fCurReady = fCurLock != nullptr;
        XIFBLOG("hw cursor ready: %ux%u ARGB at GGTT %08x, firmware framebuffer %08x-%llx", XIFB_CUR_DIM, XIFB_CUR_DIM,
                XIFB_CUR_GGTT, surf, (unsigned long long)fbEnd);
        return fCurReady;
    }
    // the GOP gave plane 1 all 2048 DBUF blocks; the cursor takes the last 32 (i915's single-pipe cursor share)
    void curDdb() {
        if (fCurDdb) return;
        wr(XIFB_P1_BUF, 0x07df0000u); wr(XIFB_P1_SURF, rd(XIFB_P1_SURF)); waitFrame(); waitFrame();
        wr(XIFB_CUR_BUF, 0x07ff07e0u);
        wr(XIFB_CUR_WM0, (1u << 31) | (3u << 14) | 8u);
        wr(XIFB_CUR_SAGV, (1u << 31) | (6u << 14) | 16u);
        fCurDdb = true;
    }
    void curRegs(SInt32 x, SInt32 y, bool on) {
        uint32_t pos = (x < 0 ? (1u << 15) | (uint32_t)(-x & 0xfff) : (uint32_t)(x & 0xfff)) |
                       (y < 0 ? (1u << 31) | ((uint32_t)(-y & 0xfff) << 16) : ((uint32_t)(y & 0xfff) << 16));
        wr(XIFB_CUR_POS, pos);
        wr(XIFB_CUR_CTL, on ? (1u << 14) | 0x23u : 0);  // trickle feed off, 256x256 ARGB (0x27 is 64x64)
        wr(XIFB_CUR_BASE, XIFB_CUR_GGTT);                // arms CTL, POS, WM and BUF_CFG
    }
    SInt32 fCurX = 0, fCurY = 0; bool fCurVis = false, fCurImg = false;
public:
    // WindowServer reaches these through IOFramebufferUserClient::externalMethod() ->
    // IOFramebuffer::extGetAttribute(). extGetAttribute gates the framebuffer before it ever
    // dispatches here, and a stale/stopped frame can have a NULL IOFramebuffer::__private there.
    // 0.18 answers the attributes this synthetic framebuffer really has and refuses the rest
    // instead of letting WindowServer run through IOFramebuffer's private default paths.
    IOReturn getAttribute(IOSelect attr, uintptr_t *value) override {
        if (!value) return kIOReturnBadArgument;
        switch (attr) {
        case kIOHardwareCursorAttribute:
            *value = fCurReady;
            return kIOReturnSuccess;
        case kIOWindowServerActiveAttribute:   // 'wsrv': echo stored WSAA (was constant 1; CGX sets 0x80000013 then checks)
            { static unsigned n; if (++n <= 20) XIFBLOG("getAttribute wsrv -> %#llx (vmfix20)", (unsigned long long)fWSAA); }
            *value = fWSAA;
            return kIOReturnSuccess;
        case kIOMirrorAttribute:
            *value = 0;
            return kIOReturnSuccess;
        case kIOFBRedGammaScaleAttribute:
        case kIOFBGreenGammaScaleAttribute:
        case kIOFBBlueGammaScaleAttribute: {
            // vmfix11: unity gamma scale. Unsupported here made WS thermal
            // compensation fail (e00002ce) and the GPU display pipe spin in
            // CombineLUTs/CurrentHeadroom (round20 sample, WS 390% CPU).
            { static unsigned n; if (++n <= 20) XIFBLOG("getAttribute gamma-scale %#x -> 65536 (vmfix20)", (unsigned)attr); }
            *value = 65536;
            return kIOReturnSuccess; }
        case kIOMirrorDefaultAttribute:   // 'mrdf' queried 12x/boot (round22 serial)
        case kIOVRAMSaveAttribute:        // 'vrsv'
        case kIODeferCLUTSetAttribute:    // 'vclt': 0 = apply CLUT now
            *value = 0;
            return kIOReturnSuccess;
        case kIOClamshellStateAttribute:  // 'clam': 0 = clamshell open
            *value = 0;
            return kIOReturnSuccess;
        default:
            XIFBLOG("getAttribute %#x unsupported", (unsigned)attr);
            return kIOReturnUnsupported;
        }
    }
    // Also refuse the connection before IOFramebuffer::newUserClient() if this instance is not the
    // live published framebuffer: after stop() our scan-out buffer is gone, so returning a user
    // client for it lets WindowServer call ext* methods on a frame whose __private may be freed.
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override {
        if (!getProvider() || !fApertureBase) {
            XIFBLOG("newUserClient: refusing type 0x%x on an unpublished framebuffer", (unsigned)type);
            return kIOReturnOffline;
        }
        return IOFramebuffer::newUserClient(owningTask, securityID, type, handler);
    }
    IOReturn setCursorImage(void *img) override {
        if (!fCurReady) return IOFramebuffer::setCursorImage(img);
        const size_t bytes = XIFB_CUR_DIM * XIFB_CUR_DIM * 4;
        uint32_t *st = (uint32_t *)IOMalloc(bytes); if (!st) return kIOReturnNoMemory;
        bzero(st, bytes);
        IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
        d.majorVersion = kHardwareCursorDescriptorMajorVersion; d.minorVersion = kHardwareCursorDescriptorMinorVersion;
        d.width = XIFB_CUR_DIM; d.height = XIFB_CUR_DIM; d.bitDepth = 32; d.supportedSpecialEncodings = kTransparentEncodedPixel;
        IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
        ci.majorVersion = kHardwareCursorInfoMajorVersion; ci.minorVersion = kHardwareCursorInfoMinorVersion;
        ci.hardwareCursorData = (UInt8 *)st;
        bool ok = convertCursorImage(img, &d, &ci) && ci.cursorWidth && ci.cursorHeight &&
                  ci.cursorWidth <= XIFB_CUR_DIM && ci.cursorHeight <= XIFB_CUR_DIM;
        if (ok) {
            // premultiplied ARGB, rows of 256 pixels
            for (unsigned y = 0; y < XIFB_CUR_DIM; y++)
                for (unsigned x = 0; x < XIFB_CUR_DIM; x++) {
                    uint32_t p = (y < ci.cursorHeight && x < ci.cursorWidth) ? st[y * ci.cursorWidth + x] : 0, a = p >> 24;
                    uint32_t r = (((p >> 16) & 255) * a + 127) / 255, g = (((p >> 8) & 255) * a + 127) / 255, b = ((p & 255) * a + 127) / 255;
                    fCurKva[y * XIFB_CUR_DIM + x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            __asm__ __volatile__("sfence" ::: "memory");
        }
        IOFree(st, bytes);
        static unsigned n; if (++n <= 4) XIFBLOG("hw cursor image %u: %s %ux%u", n, ok ? "ok" : "declined", (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight);
        if (!ok) return kIOReturnUnsupported;
        curDdb();   // once: waits two frames, so here (thread context) and not in setCursorState
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        curPtes(); fCurImg = true; if (fCurDdb) curRegs(fCurX, fCurY, fCurVis);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        return kIOReturnSuccess;
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (!fCurReady) return IOFramebuffer::setCursorState(x, y, visible);
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        fCurX = x; fCurY = y; fCurVis = visible;
        if (fCurDdb) curRegs(x, y, visible && fCurImg);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        static unsigned n; if (++n <= 3) XIFBLOG("hw cursor state %u: %d,%d %s", n, (int)x, (int)y, visible ? "shown" : "hidden");
        return kIOReturnSuccess;
    }
    IOService *probe(IOService *provider, SInt32 *score) override {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfboff", &off, sizeof off)) { XIFBLOG("off by boot-arg"); return nullptr; }
        if (xifbGuardTripped()) { XIFBLOG("boot guard tripped (two starts without WindowServer): declining"); return nullptr; }
        return IOFramebuffer::probe(provider, score);
    }
    bool start(IOService *provider) override {
        xifbGuardCount();
        XIFBLOG("start step1: guard counted");
        // System Profiler names the GPU from the PCI device's "model"; without it About This Mac shows a bare "Display"
        if (!provider->getProperty("model")) {
            IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
            const char *model = xifbModelName(pci ? pci->configRead16(kIOPCIConfigDeviceID) : 0);
            if (OSData *m = OSData::withBytes(model, (unsigned)strlen(model) + 1)) { provider->setProperty("model", m); m->release(); }
        }
        // System Profiler shows VRAM,totalMB of an Intel PCI device as "VRAM (Dynamic, Max)", else the 15 MB GOP
        // framebuffer. Same size ANV gives its heap: 3/4 of RAM above 4 GB, half below. xeintelfbvram=<MB> overrides.
        if (!provider->getProperty("VRAM,totalMB")) {
            uint32_t mb = 0;
            if (!PE_parse_boot_argn("xeintelfbvram", &mb, sizeof mb)) {
                uint64_t ram = 0; size_t len = sizeof ram;
                if (!sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) && ram)
                    mb = (uint32_t)((ram <= (4ull << 30) ? ram / 2 : ram / 4 * 3) >> 20);
            }
            if (mb) { provider->setProperty("VRAM,totalMB", (unsigned long long)mb, 32); XIFBLOG("VRAM,totalMB %u", mb); }
        }
        // the guard is for boots that hang: still running 120 s after start clears it. IOGraphics keeps the
        // WindowServer-active attribute and WindowServer's connection skips newUserClient here (N-282 to N-284)
        static thread_call_t tc;
        if (!tc) tc = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { xifbGuardClear(); }, nullptr);
        if (tc) { uint64_t dl; clock_interval_to_deadline(120, kSecondScale, &dl); thread_call_enter_delayed(tc, dl); }
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            XIFBLOG("start step2: pci cast ok, EDID read next");
            int off = 0;
            if (!PE_parse_boot_argn("-xeintelfbnoedid", &off, sizeof off))
                if (IOMemoryMap *m = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
                    gRegs = (volatile uint32_t *)m->getVirtualAddress();
                    if (xifbReadEdid(fEdid, &fEdidLen))
                        XIFBLOG("EDID %d B, maker %02x%02x product %02x%02x, %ux%u mm", fEdidLen, fEdid[8], fEdid[9], fEdid[11],
                                fEdid[10], fEdid[21] * 10, fEdid[22] * 10);
                    else {
                        fEdidLen = 0;
                        do {
                            unsigned c0 = 0, c1 = 0;
                            for (int i = 0; i < 128; i++) { c0 += xifbEmbeddedEdid[i]; c1 += xifbEmbeddedEdid[128 + i]; }
                            if ((c0 & 0xff) || (c1 & 0xff)) break;
                            memcpy(fEdid, xifbEmbeddedEdid, sizeof(xifbEmbeddedEdid));
                            fEdidLen = (int)sizeof(xifbEmbeddedEdid);
                            XIFBLOG("EDID: AUX A read failed, using embedded panel EDID (%d B, %ux%u mm)", fEdidLen,
                                    fEdid[21] * 10, fEdid[22] * 10);
                        } while (0);
                        if (!fEdidLen) XIFBLOG("EDID: AUX A read failed, the display stays unnamed");
                    }
                    if (fEdidLen >= 128) {
                        // CoreDisplay dedups displays by EDID identity: the GOP .Display_boot
                        // framebuffer enumerates first with this panel's identical EDID and wins
                        // the claim, leaving ours without a display pipe -- WindowServer then
                        // software-composites and never presents (pipe_perform stays 0). Registry
                        // identity (DisplaySerialNumber, prefs suffix) ignores the header serial,
                        // so distinct-ify every identity field this panel shares with the GOP
                        // copy: header serial, FE serial text ("SDC"), FC name (last char).
                        unsigned sum = 0;
                        fEdid[8] = 0xa6; fEdid[9] = 0x60;        /* maker PNP XEF (was SDC 0x4c83) */
                        fEdid[10] = 0x42; fEdid[11] = 0x42;      /* product 0x4242 (was 0x4203) */
                        fEdid[12] = 0x58; fEdid[13] = 0x46; fEdid[14] = 0x65; fEdid[15] = 0x58; /* "XeFX" */
                        memcpy(fEdid + 95, "SDC-XeFX     ", 13); /* FE descriptor @90, text @+5 */
                        fEdid[124] = 0x58; /* FC name @108: ATNA40HQ01-0 -> ATNA40HQ01-X */
                        for (int i = 0; i < 127; i++) sum += fEdid[i];
                        fEdid[127] = (uint8_t)(-sum);
                        XIFBLOG("EDID: maker/product/serial/name distinct-ified to defeat GOP display dedup");
                    }
                    uint32_t meas = xifbMeasureHz();
                    fHz16 = fEdidLen ? xifbSnapHz(fEdid, fEdidLen, meas) : meas;
                    XIFBLOG("refresh measured %u.%02u Hz, reported %u.%02u Hz", meas >> 16, ((meas & 0xffff) * 100) >> 16,
                            fHz16 >> 16, ((fHz16 & 0xffff) * 100) >> 16);
                    XIFBLOG("start step3: EDID+tweak done, fR set");
                    gRegs = nullptr; fMmio = m; fR = (volatile uint32_t *)m->getVirtualAddress();
                }
        }
        if (!curSetup()) fCurReady = false;

        // Resolve the mode once, here: the aperture below is sized from it, so every later answer describes this
        // buffer, not whatever the plane registers happen to read at that moment.
        const XifbGeom g = geom();
        if (!g.stride || !g.width || !g.height || (g.stride & 63u) || g.width * 4u > g.stride) {
            XIFBLOG("declining: no GOP plane with a usable pitch (linear, X- or Y-tiled) and synthesis disabled");
            return false;
        }
        XIFBLOG("start step4: geom resolved %ux%u stride %u fromGop %d", g.width, g.height, g.stride, (int)g.fromGop);
        fWidth = g.width; fHeight = g.height; fRowBytes = g.stride; fFromGop = g.fromGop;
        // This panel's own vertical timing, measured on the machine (MotoBook60 Pro, Samsung 2880x1800
        // eDP, from kern_display13_panel_timing.hpp: RefreshRate 120, VerticalBlanking 80+16+24,
        // VerticalSyncOffset 80). The CTA-861-shaped figures this used to invent (VT = height+75, 60 Hz)
        // describe a different monitor than the one attached: CoreDisplay could not converge a mode
        // change against them, DisplayPipe::Commit never returned, performTransaction stayed at 0
        // calls and WindowServer burned >50% CPU in CombineLUTs/CurrentHeadroom (igpu-20261207-215856).
        fHT = fWidth + 232; fVT = fHeight + 120;                  /* 3112 x 1920: vblank 120 */
        fHSS = fWidth + 80; fHSE = fWidth + 128;
        fVSS = fHeight + 80; fVSE = fHeight + 96;                 /* vsync offset 80, width 16 */
        fPclk = (uint64_t)fHT * fVT * 120;                        /* derived, so the rate stays exact */
        fFrameNs = fHz16 ? (1000000000ull / ((fHz16 + 0x8000) >> 16)) : 8333333ull;   /* 120 Hz VBL */
        // AGDC K5 reads NVRMTiming (13 words, the layout NVRMFB publishes). Without it AGDC falls back to a
        // 2560x1600@165 Hz panel, which is not this 2880x1800 panel; publish the mode we report to WindowServer.
        uint32_t nvrmTiming[13] = { 0x4b350001u, (uint32_t)fPclk, fWidth, fHSS, fHSE, fHT,
                                    fHeight, fVSS, fVSE, fVT, 120000, 0, 1 };
        if (OSData *t = OSData::withBytes(nvrmTiming, sizeof nvrmTiming)) {
            setProperty("NVRMTiming", t);
            t->release();
        }

        // <gop-aperture> On bare metal the GOP leaves PIPE_A/PLANE_1_A scanning the firmware framebuffer in stolen
        // memory. WindowServer renders into the aperture this framebuffer publishes, so publish that same physical
        // buffer: an owned fVBuf would be written while the still-live plane kept scanning the old GOP pages (a
        // frozen boot logo). The accelerator's copy path then writes the exact pages the plane reads. In VFIO the
        // display engine is dark (geom() synthesises), so this path is skipped and fVBuf remains the scan-out target.
        bool gopAperture = false;
        if (g.fromGop) {
            // killgop8: PE console v_baseAddr is NOT reliable physical here. After
            // the GOP/WhateverXe framebuffer opens, IOFramebuffer::doSetup writes
            // console info with v_baseAddr = kernel VA of its vramMap. A VA passed
            // to IOMemoryDescriptor physical creation fails initWithOptions
            // (atop_64(addr+len+PAGE_MASK) > UINT_MAX -> false -> NULL descriptor:
            // killgop4/5 append failures). True phys from the plane's GGTT PTE:
            // PLANE_SURF_1_A holds the GGTT offset the plane scans; GSM PTE there
            // holds the physical page (fbreloc moved entry to 0x80000000, pages
            // still stolen phys 0x4c800000). Fallback to PE base only when it
            // looks physical (< 2^44).
            PE_Video v; bzero(&v, sizeof v);
            IOReturn ci = getPlatform() ? getPlatform()->getConsoleInfo(&v) : kIOReturnUnsupported;
            uint64_t ptePhys = 0; bool ptePresent = false; uint32_t surf = 0;
            if (fR) {
                XIFBLOG("start step5: PTE read next, fR %p", (void *)fR);
                surf = rd(XIFB_P1_SURF);
                volatile uint64_t *gsm = (volatile uint64_t *)((volatile uint8_t *)fR + XIFB_GSM);
                // killgop10: PTE index is surf>>12 (curPtes pattern). surf>>3
                // walked off the BAR0 map -> publish panic CR2 wild (04:17:57).
                uint64_t pte = ((surf >> 12) < 0x100000u) ? gsm[surf >> 12] : 0;
                ptePresent = (pte & 1) != 0;
                ptePhys = pte & 0x0000FFFFFFFFF000ull;
            }
            XIFBLOG("scan-out: surf %u ptePresent %d physHi %llu physLo %llu peRet %d peHi44 %llu peDepth %lu peRow %lu", (unsigned)surf, ptePresent ? 1 : 0,
                    (unsigned long long)(ptePhys >> 28), (unsigned long long)((ptePhys >> 12) & 0xffff), (int)ci,
                    (unsigned long long)(((uint64_t)v.v_baseAddr >> 44) & 0xfff), (unsigned long)v.v_depth, (unsigned long)v.v_rowBytes);
            if (ptePhys && ptePresent) {
                fApertureBase = (IOPhysicalAddress)ptePhys;
                fApertureLen = (IOPhysicalLength)((uint64_t)g.stride * g.height);
                gopAperture = true;
                XIFBLOG("scan-out: live GOP aperture from GGTT PTE, aperture %llu B (no fVBuf, PE console ignored)", (unsigned long long)fApertureLen);
            } else if (ci == kIOReturnSuccess && v.v_baseAddr && ((uint64_t)v.v_baseAddr >> 44) == 0 && v.v_depth == 32 &&
                v.v_rowBytes == g.stride && v.v_height == g.height &&
                (!v.v_width || v.v_width == g.width) &&
                (!v.v_length || v.v_length >= (uint64_t)g.stride * g.height)) {
                fApertureBase = (IOPhysicalAddress)v.v_baseAddr;
                fApertureLen = (IOPhysicalLength)((uint64_t)g.stride * g.height);
                gopAperture = true;
                XIFBLOG("scan-out: live GOP console (PE phys fallback), aperture %llu B (no fVBuf)", (unsigned long long)fApertureLen);
            } else {
                XIFBLOG("scan-out: no PTE phys and PE console unusable; using an owned buffer");
            }
        }
        XIFBLOG("start step6: aperture resolved gop %d base %llx len %llu", (int)gopAperture, (unsigned long long)fApertureBase, (unsigned long long)fApertureLen);
        if (!gopAperture) {
            // Our own physically contiguous scan-out memory. Nothing scans it out here (the display engine is dark in
            // this VM), but the accelerator's copy path maps this aperture and writes composited frames into it.
            fVBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                        (mach_vm_size_t)fRowBytes * fHeight, 0xFFFFFFFFFFFFF000ull);
            if (!fVBuf || fVBuf->prepare() != kIOReturnSuccess) {
                XIFBLOG("declining: no %u-byte contiguous scan-out buffer", fRowBytes * fHeight);
                OSSafeReleaseNULL(fVBuf);
                return false;
            }
            bzero(fVBuf->getBytesNoCopy(), fVBuf->getLength());
            fApertureBase = fVBuf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
            fApertureLen = fVBuf->getLength();
            if (!fApertureBase) {
                XIFBLOG("declining: scan-out buffer has no physical address");
                fVBuf->complete(); OSSafeReleaseNULL(fVBuf);
                return false;
            }
        }
        // killgop4: append the stolen aperture range to the provider's device-memory
        // array when no existing range contains it (21:15 log: "no parent (count 3)").
        // WS userspace map of a parentless withRange() descriptor fails BadArgument;
        // IONDRV maps because its makeSubRange finds a containing device-memory range
        // (IGPUConsoleRange pattern, WTLIntelGfx issue 14). Append-only: existing
        // indices 0..n-1 unchanged for GOP/accel BAR users.
        if (gopAperture) {
            bool contained = false;
            IOItemCount n0 = provider->getDeviceMemoryCount();
            for (IOItemCount i = 0; i < n0 && !contained; i++) {
                IODeviceMemory *m = provider->getDeviceMemoryWithIndex((unsigned)i);
                if (!m) continue;
                IOPhysicalAddress a = m->getPhysicalAddress();
                if (fApertureBase >= a && fApertureBase - a + fApertureLen <= m->getLength()) contained = true;
            }
            if (contained) {
                XIFBLOG("device-memory: aperture already contained (count %d)", (int)n0);
            } else if (OSArray *na = OSArray::withCapacity(n0 + 1)) {
                for (IOItemCount i = 0; i < n0; i++) {
                    IODeviceMemory *m = provider->getDeviceMemoryWithIndex((unsigned)i);
                    if (m) na->setObject(m);
                }
                // killgop6: page-align length (20736000 % 4096 = 2048; both
                // withRange and withAddressRange returned NULL unaligned).
                IOPhysicalLength alignedLen = (fApertureLen + 4095) & ~4095ull;
                IODeviceMemory *range = (IODeviceMemory *)IOMemoryDescriptor::withAddressRange(fApertureBase, alignedLen, kIODirectionNone | kIOMemoryMapperNone, NULL);
                XIFBLOG("device-memory: create basehi %llu baselo %llu len %llu aligned %llu ok %d", (unsigned long long)(fApertureBase >> 28), (unsigned long long)((fApertureBase >> 12) & 0xffff), (unsigned long long)fApertureLen, (unsigned long long)alignedLen, range ? 1 : 0);
                if (range) {
                    na->setObject(range);
                    range->release();
                    provider->setDeviceMemory(na);
                    XIFBLOG("device-memory: appended aperture range, count %d -> %d", (int)n0, (int)n0 + 1);
                } else {
                    XIFBLOG("device-memory: range create failed, not appended (count %d)", (int)n0);
                }
                na->release();
            }
        }
        // IOFramebuffer::start() creates the controller (and its workloop) only when IOFBDependentID is already set.
        // powerStateWillChangeTo() gates on __private->controller->fWl, so both properties must exist before the base start.
        // NOTE: joining the GOP framebuffer's controller (0.27) was reverted in 0.28: the GOP FB publishes no
        // DependentID here, so the join always fell back to the fake ID below while its child-iterator walk
        // introduced a new panic inside start() during publish. The getAttributeExt panic is fixed in
        // XeGfxAccel 0.10 (NVDisplayPipe::displayModeDidChange override) instead.
        setProperty("IOFBDependentID", 0x4E56524D00000004ull, 64);   // vmfix20: unique controller id (GOP FB has none -> family defaults it to slot (0,0), colliding with our Index 0: "already known" refusal)
        // 0.19: this framebuffer is the only member of the NVRM controller in this VM. IOFramebuffer::extGetAttribute
        // ('wsup' = kIOFBWSStartAttribute) clears fWsWait and then dereferences controller->fFbs[0]->messaged; with
        // index 4 that slot is NULL. Occupying slot 0 makes fb0 this framebuffer. NVAccel still slots us as head 4
        // (NMX_XEGFX forces idx = 4 in fbPublished), so the display-pipe mapping is unchanged.
        setProperty("IOFBDependentIndex", 0ull, 32);
        // vmfix19: NMIntelFB parity -- publish "built-in" (absent on ours per fb-props2; CGX discovery reads it
        // when creating the SessionMonConfig entry; without it our display is created disabled/offline).
        setProperty("built-in", kOSBooleanTrue);
        XIFBLOG("start step7: calling IOFramebuffer::start");
        if (!IOFramebuffer::start(provider)) {
            if (fVBuf) { fVBuf->complete(); OSSafeReleaseNULL(fVBuf); }
            return false;
        }
        // vmfix9: rewrite IOFBConfig deferred (it is not yet published when
        // base start returns) + lazily on first mode queries. See
        // fixIOFBConfigOnce() for the why (rounds 9-15 shared-client lookup).
        {
            fCfgTimer = thread_call_allocate([](thread_call_param_t p0, thread_call_param_t) {
                XeGfxIntelFramebuffer *me = (XeGfxIntelFramebuffer *)p0;
                if (!me->fStopping) me->fixIOFBConfigOnce();
            }, this);
            if (fCfgTimer) {
                uint64_t dl; clock_interval_to_deadline(500, kMillisecondScale, &dl);
                thread_call_enter_delayed(fCfgTimer, dl);
            }
            XIFBLOG("start: IOFBConfig rewrite scheduled (vmfix20)");
        }
        XIFBLOG("start step8: base start returned");
        // vmfix14: CoreDisplay plane gamma capability comes from these FB
        // properties; without them the GPU pipe spins ("plane with no gamma").
        setProperty("IOFBGammaWidth", 1024u, 32);
        setProperty("IOFBGammaCount", 1024u, 32);
        XIFBLOG("start: IOFBGammaWidth/Count published 1024 (vmfix20)");
        fSurfMap = fVBuf ? fVBuf->map() : nullptr;
        armVbl();
        registerPowerDriver(this, xifbPowerStates, 2);
        XIFBLOG("%s published (%u x %u, row bytes %u, %s, %u.%02u Hz, aperture 0x%llx len %llu %s, workloop %p)",
                XIFB_VERSION, fWidth, fHeight, fRowBytes, fFromGop ? "GOP plane" : "synthesised",
                fHz16 >> 16, ((fHz16 & 0xffff) * 100) >> 16, (unsigned long long)fApertureBase,
                (unsigned long long)fApertureLen, gopAperture ? "live GOP" : "owned", (void *)getWorkLoop());
        return true;
    }
    void stop(IOService *provider) override;
    bool hasDDCConnect(IOIndex ci) override { return fEdidLen ? true : IOFramebuffer::hasDDCConnect(ci); }
    IOReturn getDDCBlock(IOIndex ci, UInt32 block, IOSelect type, IOOptionBits opt, UInt8 *data, IOByteCount *len) override {
        if (!fEdidLen) return IOFramebuffer::getDDCBlock(ci, block, type, opt, data, len);
        if (!data || !len || block < 1 || (int)(block * 128) > fEdidLen) return kIOReturnUnsupported;
        IOByteCount n = *len < 128 ? *len : 128; bcopy(fEdid + (block - 1) * 128, data, n); *len = n;
        return kIOReturnSuccess;
    }
    IOReturn getAttributeForConnection(IOIndex ci, IOSelect attr, uintptr_t *value) override {
        if (ci != 0 || !value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = 1; return kIOReturnSuccess;
        case kConnectionFlags: *value = kIOConnectionBuiltIn; return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        case kIOWindowServerActiveAttribute: {   // 'wsrv' at connection level (SDK fourCC; prior round used the wrong fourCC)
            { static unsigned n; if (++n <= 20) XIFBLOG("getAttributeForConnection wsrv -> %#llx (vmfix20)", (unsigned long long)fWSAA); }
            *value = fWSAA; return kIOReturnSuccess; }
        case kConnectionRedGammaScale: case kConnectionGreenGammaScale: case kConnectionBlueGammaScale: case kConnectionGammaScale: {
            // vmfix13: WS thermal compensation queries connection gamma scales
            // (rounds 21-23 e00002ce); FB-level gslr/gslg/gslb never dispatched.
            { static unsigned n; if (++n <= 20) XIFBLOG("getAttributeForConnection gamma %#x -> 65536 (vmfix20)", (unsigned)attr); }
            *value = 65536; return kIOReturnSuccess; }
        default: break;
        }
        if (fEdidLen && attr == kConnectionSupportsHLDDCSense) return kIOReturnSuccess;
        return IOFramebuffer::getAttributeForConnection(ci, attr, value);
    }
    // the panel's size and refresh, and ValidForHiRes so the 2x sizes reach Displays settings (I-059 on NVRMFB)
    // LAB: synthesised mode answers, so NMXDisplayPipe can describe a scanout. Apple's IONDRVFramebuffer
    // has no current mode, which is why getPixelInformation failed and init_framebuffer_resource bailed.
    // LAB: the full IOFramebuffer driver contract, taken from NMIntelFB (kexts/NMIntelFB/intelfb.cpp:127-285)
    // which is the framebuffer in this tree that NVDisplayPipe works with. IOFramebuffer is an abstract base:
    // every pure virtual below has to be answered here, and the interrupt/gamma/power calls are the ones
    // WindowServer makes while it brings the display up.
    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return true; }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { static unsigned n; if (++n <= 50) XIFBLOG("getDisplayModeCount req"); return 2; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        // vmfix6: also publish ID 0. WS queries modeID 0 (IOFBSetDisplayModeAndDepth
        // "Setting mode 0x0") and the shared-userclient IOFBConfig lookup by ID
        // missed our sole ID=1 entry without ever dispatching to the override.
        { static unsigned n; if (++n <= 20) XIFBLOG("getDisplayModes req"); }
        if (modes) { modes[0] = 0; modes[1] = 1; }
        return kIOReturnSuccess; }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { return getCurrentDisplayMode(mode, depth); }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        { static unsigned n; if (++n <= 50) XIFBLOG("setDisplayMode req mode %u depth %u", (unsigned)mode, (unsigned)depth); }
        return ((mode == 1 || mode == 0) && depth == 0) ? kIOReturnSuccess : kIOReturnUnsupported; }
    IOItemCount getConnectionCount() override { return 1; }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32 ch, UInt32 count, UInt32, void *) override {
        { static unsigned n; if (++n <= 10) XIFBLOG("setGammaTable ch %u count %u (vmfix20)", ch, count); }
        return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32 ch, UInt32 count, UInt32, void *, bool) override {
        { static unsigned n; if (++n <= 10) XIFBLOG("setGammaTable[5] ch %u count %u (vmfix20)", ch, count); }
        return kIOReturnSuccess; }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                      void **iref) override {
        if (type == kIOFBVBLInterruptType) { fVbl = { proc, target, ref }; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if ((mode != 1 && mode != 0) || !info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        if (!fPclk || fHT <= fWidth || fVT <= fHeight) return kIOReturnSuccess;
        IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
        d.pixelClock = d.minPixelClock = d.maxPixelClock = fPclk;
        d.horizontalActive = fWidth; d.horizontalBlanking = fHT - fWidth;
        d.horizontalSyncOffset = fHSS > fWidth ? fHSS - fWidth : 0; d.horizontalSyncPulseWidth = fHSE > fHSS ? fHSE - fHSS : 0;
        d.verticalActive = fHeight; d.verticalBlanking = fVT - fHeight;
        d.verticalSyncOffset = fVSS > fHeight ? fVSS - fHeight : 0; d.verticalSyncPulseWidth = fVSE > fVSS ? fVSE - fVSS : 0;
        info->flags = kIODetailedTimingValid;
        return kIOReturnSuccess;
    }
    // Left to IOFramebuffer's base class, a power change queues on the controller thread and waits for an
    // acknowledge; NVRMFB acknowledges at once and answers the power attributes itself (NMIntelFB's note).
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        if (attribute == kIOWindowServerActiveAttribute) { fWSAA = value; if (value) xifbGuardClear(); { static unsigned n; if (++n <= 20) XIFBLOG("setAttribute wsrv = %#llx (vmfix20)", (unsigned long long)value); } return kIOReturnSuccess; }   // 'wsrv' store+echo
        if (attribute == kIOFBRedGammaScaleAttribute || attribute == kIOFBGreenGammaScaleAttribute || attribute == kIOFBBlueGammaScaleAttribute)
            return kIOReturnSuccess;   // vmfix11: accept unity gamma scales (no-op)
        if (attribute == kIOPowerAttribute) {
            if (value) { IOReturn r = IOFramebuffer::setAttribute(attribute, value); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        switch (attribute) {
        case kConnectionPower: case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
        case kConnectionRedGammaScale: case kConnectionGreenGammaScale: case kConnectionBlueGammaScale: case kConnectionGammaScale:
            return kIOReturnSuccess;
        case kIOWindowServerActiveAttribute:   // 'wsrv': store WSAA (0x80000013 = bit31|Transactional|To_Accelerated)
            fWSAA = value;
            { static unsigned n; if (++n <= 20) XIFBLOG("setAttributeForConnection wsrv = %#llx (vmfix20)", (unsigned long long)value); }
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override;
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *pi) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        // LAB: answer from the geometry fixed at start(), not IONDRVFramebuffer's NVRAM/DDC-derived (and empty)
        // mode list. NMIntelFB:454's shape.
        // killgop2: sole-display WS (CGXMappedDisplayStart) queries mode 0 first
        // ("Setting mode 0x0 ... Failed to obtain mode info", then MemoryMapFramebuffer
        // BadArgument, 20:41 WS-B crash loop). Alias 0 to our sole mode 1.
        { static unsigned n; if (++n <= 100) XIFBLOG("getInformationForDisplayMode req mode %u info %p", (unsigned)mode, (void *)info); }
        if ((mode != 1 && mode != 0) || !info) return kIOReturnBadArgument;
        if (!fWidth || !fHeight) { static unsigned n; if (++n <= 20) XIFBLOG("getInformationForDisplayMode NOT READY w %u h %u", fWidth, fHeight); return kIOReturnNotReady; }
        bzero(info, sizeof(*info));
        info->maxDepthIndex = 0;
        info->nominalWidth   = fWidth;
        info->nominalHeight  = fHeight;
        info->refreshRate    = fHz16 ? fHz16 : (120u << 16);
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        if (fEdidLen && fEdid[21] && fEdid[22]) {
            info->imageWidth  = fEdid[21] * 10;
            info->imageHeight = fEdid[22] * 10;
        }
        XIFBLOG("display mode info: %u x %u @ %u.%02u Hz (%s), edid %s", info->nominalWidth, info->nominalHeight,
                info->refreshRate >> 16, ((info->refreshRate & 0xffff) * 100) >> 16,
                fFromGop ? "GOP plane" : "synthesised",
                (fEdidLen && fEdid[21] && fEdid[22]) ? "geometry" : "none");
        return kIOReturnSuccess;
    }
};

/* LAB loader: matches the iGPU PCI device (see Info.plist), so it starts even though the kext itself arrives
   late from the AuxKC, and it only registers the sysctl. It publishes nothing until debug.xeintelfbfb=1 --
   see the design note at the end of this file. The sysctl OID is what the whole trigger hinges on: a
   SYSCTL_PROC OID only exists once sysctl_register_oid() runs, so if the loader never starts the trigger is
   simply unknown to the kernel ("unknown oid"), which is exactly what an IOResources match gave here. */
class XeGfxIntelFBLoader : public IOService {
    OSDeclareDefaultStructors(XeGfxIntelFBLoader)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};
OSDefineMetaClassAndStructors(XeGfxIntelFBLoader, IOService)

OSDefineMetaClassAndStructors(XeGfxIntelFramebuffer, IOFramebuffer)

/*
 * ---------------------------------------------------------------------------
 * LAB: publish a REAL framebuffer as a child nub of the iGPU.
 *
 * The PCI personality above (IOMatchCategory IOFramebuffer on IOPCIDevice) can
 * never attach: macOS's own IONDRVFramebuffer already holds that one-driver-
 * per-provider slot from the BootKC match round, so our IOProbeScore 20001 never
 * earns a probe() call -- which is what every AuxKC and Kernel->Add run showed.
 *
 * Two ways out were considered and both are worse than this one:
 *   - terminate() on Apple's framebuffer: it delivers a framebuffer notification
 *     and AppleUpstreamUserClientDriver::fbNotificationOccurred dereferenced NULL
 *     there -- a reproducible CR2 0x0 panic (the stage-8 experiment).
 *   - detach AppleUpstreamUserClient: it is Apple's driver, reactING to that
 *     notification. The fault is in triggering the chain, not in the client.
 *
 * So this never competes for the slot at all. XeGfxIntelFBLoader matches
 * IOResources (the pattern NVDAGDCLoader and NMIntelFB's attach already use),
 * and on the trigger it allocates a XeGfxIntelFramebuffer, attaches it to the
 * 0x8086:0xa7ab nub and registerService()s it. Apple's driver, its user client
 * and its notification path are all left untouched.
 *
 * The reason this is worth doing at all: NMXDisplayPipe needs a framebuffer that
 * can ANSWER getPixelInformation. Apple's stub has no mode, which is exactly why
 * IOAccelDisplayPipe::init_framebuffer_resource failed ("getPixelInformation for
 * framebuffer 0 failed") and why WindowServer kept failing on it with
 * 0xe00002be. getPixelInformation/getCurrentDisplayMode below synthesize that
 * from the GOP plane geometry, the way NMIntelFB does (intelfb.cpp:463) rather
 * than delegating.
 *
 * Default off: the loader always loads and registers the sysctl, but publishes
 * nothing until debug.xeintelfbfb=1. -xeintelfboff forces it off, and the
 * xeintelfb-starts two-strike guard is still the backstop.
 * ---------------------------------------------------------------------------
 */
#define XIFB_FBCTL_NAME "debug.xeintelfbfb"

static int gXifbFb = 0;

/* The sysctl trigger is the only publisher now: the 0.17 Info.plist has no IOPCIDevice
   IOFramebuffer personality, because Apple's IONDRVFramebuffer already owns that slot. Check the
   iGPU's children before allocating anything; an attached instance may not have started yet. */
static bool xifbFbStarted(IOService *gpu)
{
    if (OSIterator *it = gpu->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject()) {
            if (OSDynamicCast(XeGfxIntelFramebuffer, o)) { it->release(); return true; }
        }
        it->release();
    }
    return false;
}

static bool xifbFbOffByBootArg(void)
{
    int off = 0;
    if (PE_parse_boot_argn("-xeintelfboff", &off, sizeof off)) return true;
    return false;
}

/* the 0x8086:0xa7ab IOPCIDevice nub, which BaseAddress0 is the MMIO BAR */
static IOService *xifbFindIgpuNub(void)
{
    OSDictionary *m = IOService::serviceMatching("IOPCIDevice");
    IOService *found = nullptr;

    if (m == nullptr) return nullptr;
    if (OSIterator *it = IOService::getMatchingServices(m)) {
        while (OSObject *o = it->getNextObject()) {
            IOPCIDevice *p = OSDynamicCast(IOPCIDevice, o);
            if (p == nullptr) continue;
            if (p->configRead16(kIOPCIConfigVendorID) != 0x8086) continue;
            if (p->configRead16(kIOPCIConfigDeviceID) != 0xa7ab) continue;
            found = p;
            found->retain();
            break;
        }
        it->release();
    }
    m->release();
    return found;
}

static int xifbFb_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gXifbFb, err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr || v != 1 || gXifbFb == 1) return err;
    if (xifbFbOffByBootArg()) { XIFBLOG("%s ignored: -xeintelfboff is set", XIFB_FBCTL_NAME); return err; }

    IOService *gpu = xifbFindIgpuNub();
    if (gpu == nullptr) { XIFBLOG("publish: no 0x8086:0xa7ab IOPCIDevice nub"); return ENODEV; }
    if (xifbGuardTripped()) {
        XIFBLOG("publish: boot guard tripped (two starts without WindowServer) -- declining");
        gpu->release();
        return EPERM;
    }
    // 0.16 learned the hard way that IOKit will not probe a second IOFramebuffer on IOPCIDevice:
    // Apple's IONDRVFramebuffer already owns that slot, so the stage-7 registerService() match never
    // happened. 0.17 therefore has no PCI personality; this sysctl is the only publisher.
    if (xifbFbStarted(gpu)) {
        XIFBLOG("publish: an XeGfxIntelFramebuffer is already started; not publishing a second");
        gpu->release();
        gXifbFb = 1;
        return 0;
    }

    XeGfxIntelFramebuffer *fb = OSTypeAlloc(XeGfxIntelFramebuffer);
    if (fb == nullptr || !fb->init()) {
        XIFBLOG("publish: could not allocate a XeGfxIntelFramebuffer");
        if (fb) fb->release();
        gpu->release();
        return ENOMEM;
    }
    if (!fb->attach(gpu)) {
        XIFBLOG("publish: attach to %s failed", gpu->getName());
        fb->release();
        gpu->release();
        return EIO;
    }
    if (!fb->start(gpu)) {
        XIFBLOG("publish: start failed");
        fb->detach(gpu);
        fb->release();
        gpu->release();
        return EIO;
    }
    gpu->release();
    fb->registerService();
    fb->release();
    gXifbFb = 1;
    XIFBLOG("published XeGfxIntelFramebuffer as a child of the iGPU nub (Apple's IONDRVFramebuffer left in place)");
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, xeintelfbfb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            xifbFb_sysctl, "I", "1 = publish XeGfxIntelFramebuffer as a child nub of the iGPU (default 0)");

/* killgop (local experiment, nmx-intel test 0030 pattern): terminate foreign IOFramebuffer
 * children of the iGPU (the GOP .Display_boot) via explicit IOService::terminate().
 * IOFramebuffer::terminate() delivers kIOFBNotifyTerminated, which panics
 * AppleUpstreamUserClientDriver::fbNotificationOccurred (CR2 0, nmx test 29 / stage-8);
 * the base-class call skips that notification entirely. Only act on a framebuffer that has
 * been opened (has a display0 child): terminating an unopened one freezes on its NULL
 * IOFBController (nmx test 28). Opt-in only: the boot script writes this after setting
 * nvram xegfx-auto-pending=1, so a panic/hang auto-parks the next boot on the GOP display. */
static bool xifbHasDisplay0(IOService *fb)
{
    if (OSIterator *it = fb->getChildIterator(gIOServicePlane)) {
        bool found = false;
        while (OSObject *o = it->getNextObject()) {
            IOService *child = OSDynamicCast(IOService, o);
            if (child && child->getName() && !strcmp(child->getName(), "display0")) { found = true; break; }
        }
        it->release();
        return found;
    }
    return false;
}

static int xifbKillGop_sysctl SYSCTL_HANDLER_ARGS
{
    int v = 0, err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr || v != 1) return err;
    IOService *gpu = xifbFindIgpuNub();
    if (!gpu) { XIFBLOG("killgop: no 0x8086:0xa7ab IOPCIDevice nub"); return ENODEV; }
    IOFramebuffer *targets[8];
    unsigned nTarget = 0;
    if (OSIterator *it = gpu->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject()) {
            IOFramebuffer *fb = OSDynamicCast(IOFramebuffer, o);
            if (!fb || OSDynamicCast(XeGfxIntelFramebuffer, fb)) continue;
            if (nTarget < 8) { fb->retain(); targets[nTarget++] = fb; }
        }
        it->release();
    }
    for (unsigned i = 0; i < nTarget; i++) {
        IOFramebuffer *fb = targets[i];
        // vmfix3: VM GOP FB is never opened (no display0 child) and force-terminate
        // froze the guest (nmx test28). Open it first so it gains a display0 child
        // + controller, then terminate via the bare-metal-proven path.
        // vmfix4: open() creates the controller (test28 freeze was NULL controller
        // pre-open), so terminate right after a successful open even without a
        // display0 child. NEVER call IOFramebuffer::close() here: it panics
        // "not sys gated" from a sysctl thread (round7 panic, IOFramebuffer.cpp:10811).
        if (!xifbHasDisplay0(fb)) {
            XIFBLOG("killgop: %s id %#llx unopened, opening before terminate", fb->getName(), fb->getRegistryEntryID());
            if (!fb->open()) {
                XIFBLOG("killgop: open(%s) failed, skipping terminate", fb->getName());
                fb->release();
                continue;
            }
            XIFBLOG("killgop: open(%s) ok (display0=%d), terminating without close", fb->getName(), xifbHasDisplay0(fb) ? 1 : 0);
        }
        XIFBLOG("killgop: terminating %s (%s) id %#llx via IOService::terminate", fb->getName(), fb->getMetaClass()->getClassName(), fb->getRegistryEntryID());
        bool ok = fb->IOService::terminate();
        XIFBLOG("killgop: IOService::terminate(%s) -> %d", fb->getName(), ok);
        fb->release();
    }
    XIFBLOG("killgop: done, %u foreign framebuffer(s) seen", nTarget);
    gpu->release();
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, xeintelfbkillgop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,
            xifbKillGop_sysctl, "I", "1 = terminate foreign (GOP) IOFramebuffer children of the iGPU via IOService::terminate (default 0)");

/* The synthesised mode answers. GetPixelInformation is the one NMXDisplayPipe needs: Apple's IONDRVFramebuffer
   has no current mode, so it cannot describe a scanout and init_framebuffer_resource fails. Geometry comes from
   the plane registers the GOP left running, which curSetup() already reads in start(); the physical size and the
   refresh come from the EDID read over DP AUX A there. */
/* The mode this framebuffer reports. Normally the plane the firmware left running (this machine's 2880x1800
   panel at its own timing); with the display engine dark the same 2880x1800 @ 60 Hz timing is synthesised, so
   the display machine still gets an answer instead of a 0 x 0 that ends init_framebuffer_resource. */
XeGfxIntelFramebuffer::XifbGeom XeGfxIntelFramebuffer::geom()
{
    XifbGeom g;
    g.stride = 0; g.width = 0; g.height = 0; g.fromGop = false;
    if (fR) {
        const uint32_t pconf = rd(0x70008), pctl = rd(XIFB_P1_CTL);
        // 0.20: the enable bits matter. A stale plane register set (pipe off) is not a live scan-out,
        // and adopting its console would leave WindowServer drawing into a buffer nothing scans.
        // PLANE_CTL tiling [12:10]: 0 linear (STRIDE in 64-byte units), 1 Tile-X (512), 4 Gen12
        // Tile-Y (128). An unknown field has no stride unit, so the mode is not guessed at.
        const uint32_t tile = (pctl >> 10) & 7u;
        const uint32_t unit = tile == 1 ? 512u : tile == 4 ? 128u : tile == 0 ? 64u : 0u;
        if ((pconf & (1u << 31)) && (pctl & (1u << 31)) && unit) {
            const uint32_t s = (rd(XIFB_P1_STRIDE) & 0x7ffu) * unit;
            const uint32_t h = ((rd(XIFB_P1_SIZE) >> 16) & 0xffffu) + 1u;
            const uint32_t wreg = rd(XIFB_P1_SIZE) & 0xffffu;
            const uint32_t w = wreg ? wreg + 1u : s / 4u;   // PLANE_SIZE width is width - 1
            // the pitch must be 64-byte aligned (every unit is), cover the visible width, and be non-zero
            if (s && h && w && (s & 63u) == 0 && (uint64_t)w * 4u <= s) {
                g.stride = s; g.width = w; g.height = h; g.fromGop = true;
                XIFBLOG("plane geometry: %ux%u stride %u tiling %u", w, h, s, tile);
            } else {
                XIFBLOG("plane geometry unusable: %ux%u stride %u tiling %u ctl %08x", w, h, s, tile, pctl);
            }
        }
    }
    if (g.fromGop) return g;
    int off = 0;
    if (PE_parse_boot_argn("-xeintelfbnosynth", &off, sizeof off)) {
        g.stride = 0; g.width = 0; g.height = 0; return g;
    }
    g.stride = XIFB_SYNTH_W * 4u;                          // 32 bpp linear, 11520 = 0x2d00
    g.width = XIFB_SYNTH_W; g.height = XIFB_SYNTH_H;
    return g;
}

IODeviceMemory *XeGfxIntelFramebuffer::getApertureRange(IOPixelAperture aperture)
{
    // killgop5 (WTLIntelGfx/IONDRV/NVRMFB pattern): WS MemoryMapFramebuffer
    // fails BadArgument for this FB. Root: IODeviceMemory::withRange(base,len)
    // returns NULL here (21:27 log "withRange failed, not appended"), so
    // getVRAMRange() is NULL -> clientMemoryForType BadArgument. Apple's
    // IONDRVFramebuffer::makeSubRange and NVRMFB instead return
    // IOSubMemoryDescriptor::withSubRange of a containing provider range, or
    // fallback IOMemoryDescriptor::withAddressRange(base, len,
    // kIODirectionNone|kIOMemoryMapperNone, NULL). Mirror both, log parent
    // choice (ints only: phys addresses are redacted <private> in unified log).
    if (aperture != kIOFBSystemAperture || !fApertureBase) return nullptr;
    // vmfix1: owned scan-out buffer (VM path, no GOP aperture). Return the buffer
    // descriptor itself: a parentless withAddressRange descriptor over its RAM
    // pages fails createMappingInTask in WindowServer (BadArgument), same class
    // of failure as the bare-metal GOP aperture (killgop3/4 logs).
    if (fVBuf) {
        XIFBLOG("getApertureRange: owned buffer descriptor len %llu", (unsigned long long)fVBuf->getLength());
        fVBuf->retain();
        return (IODeviceMemory *)fVBuf;
    }
    IOService *prov = getProvider();
    IOItemCount nMem = prov ? prov->getDeviceMemoryCount() : 0;
    for (IOItemCount i = 0; i < nMem; i++) {
        IODeviceMemory *mem = prov->getDeviceMemoryWithIndex((unsigned)i);
        if (!mem) continue;
        IOPhysicalAddress a = mem->getPhysicalAddress();
        IOPhysicalLength l = mem->getLength();
        IOPhysicalLength subLen = fApertureLen;
        { IOPhysicalLength al = (fApertureLen + 4095) & ~4095ull; if (fApertureBase >= a && fApertureBase - a + al <= l) subLen = al; }
        if (fApertureBase >= a && fApertureBase - a + subLen <= l) {
            IODeviceMemory *sub = (IODeviceMemory *)IOSubMemoryDescriptor::withSubRange(mem, (IOByteCount)(fApertureBase - a), (IOByteCount)subLen, kIODirectionNone);
            { static unsigned n; if (++n <= 12) XIFBLOG("getApertureRange: subrange parent %d count %d len %llu ok %d", (int)i, (int)nMem, (unsigned long long)fApertureLen, sub ? 1 : 0); }
            if (sub) return sub;
        }
    }
    IOPhysicalLength alignedLen = (fApertureLen + 4095) & ~4095ull;
    IODeviceMemory *fb = (IODeviceMemory *)IOMemoryDescriptor::withAddressRange(fApertureBase, alignedLen, kIODirectionNone | kIOMemoryMapperNone, NULL);
    { static unsigned n; if (++n <= 12) XIFBLOG("getApertureRange: no parent (count %d), fallback aligned len %llu ok %d", (int)nMem, (unsigned long long)alignedLen, fb ? 1 : 0); }
    return fb;
}

void XeGfxIntelFramebuffer::stop(IOService *provider)
{
    fStopping = true;
    // thread_call_cancel_wait is not exported to kexts: cancel and retry the free until the callback is out (as NVRMFB)
    if (fVblTimer) { thread_call_cancel(fVblTimer); while (!thread_call_free(fVblTimer)) { thread_call_cancel(fVblTimer); IOSleep(5); } fVblTimer = nullptr; }
    if (fCfgTimer) { thread_call_cancel(fCfgTimer); while (!thread_call_free(fCfgTimer)) { thread_call_cancel(fCfgTimer); IOSleep(5); } fCfgTimer = nullptr; }
    OSSafeReleaseNULL(fSurfMap);
    if (fVBuf) { fVBuf->complete(); OSSafeReleaseNULL(fVBuf); }
    IOFramebuffer::stop(provider);
}

bool XeGfxIntelFramebuffer::fixIOFBConfigOnce()
{
    if (fStopping) return false;
    if (fCfgFixed) {
        // Publication may have overwritten our rewrite: verify ID=0 present.
        OSDictionary *c2 = OSDynamicCast(OSDictionary, getProperty("IOFBConfig"));
        OSArray *m2 = c2 ? OSDynamicCast(OSArray, c2->getObject("IOFBModes")) : nullptr;
        bool has0 = false;
        if (m2) for (unsigned mi = 0; mi < m2->getCount(); mi++) {
            OSDictionary *e = OSDynamicCast(OSDictionary, m2->getObject(mi));
            OSNumber *idn = e ? OSDynamicCast(OSNumber, e->getObject("ID")) : nullptr;
            if (idn && idn->unsigned32BitValue() == 0) { has0 = true; break; }
        }
        if (has0) return true;
        fCfgFixed = false;
    }
    OSDictionary *cfg = OSDynamicCast(OSDictionary, getProperty("IOFBConfig"));
    OSArray *modes = cfg ? OSDynamicCast(OSArray, cfg->getObject("IOFBModes")) : nullptr;
    if (!cfg || !modes || modes->getCount() == 0) return false;
    OSArray *nm = OSArray::withCapacity(modes->getCount() + 1);
    if (!nm) return false;
    bool added0 = false, have1 = false;
    for (unsigned mi = 0; mi < modes->getCount(); mi++) {
        OSDictionary *e = OSDynamicCast(OSDictionary, modes->getObject(mi));
        if (!e) continue;
        uint32_t eid = 0xFFFFFFFFu;
        if (OSNumber *idn = OSDynamicCast(OSNumber, e->getObject("ID"))) eid = idn->unsigned32BitValue();
        if (eid == 0) added0 = true;
        if (eid == 1) have1 = true;
        if (!added0 && eid == 1) {
            OSDictionary *e0 = OSDictionary::withCapacity(4);
            OSData *dm = OSDynamicCast(OSData, e->getObject("DM"));
            OSData *tm = OSDynamicCast(OSData, e->getObject("TM"));
            OSNumber *df = OSDynamicCast(OSNumber, e->getObject("DF"));
            if (e0 && dm && tm) {
                OSData *tmFix = nullptr;
                if (tm->getLength() >= 8) {
                    uint32_t *w = (uint32_t *)IOMallocZero(tm->getLength());
                    if (w) {
                        memcpy(w, tm->getBytesNoCopy(), tm->getLength());
                        w[0] = 0; w[1] |= 0x80000000u;
                        tmFix = OSData::withBytes(w, tm->getLength());
                        IOFree(w, tm->getLength());
                    }
                }
                e0->setObject("ID", OSNumber::withNumber((uint32_t)0, 32));
                e0->setObject("DM", dm);
                if (df) e0->setObject("DF", df);
                e0->setObject("TM", tmFix ? tmFix : tm);
                nm->setObject(e0);
                added0 = true;
                OSSafeReleaseNULL(tmFix);
                e0->release();
            }
        }
        nm->setObject(e);
    }
    bool ok = added0 && have1;
    if (ok) {
        // Never mutate the registry-owned dictionary in place (OSCollection
        // panic, round16/17): publish a cloned dictionary via setProperty.
        OSDictionary *ncfg = OSDictionary::withDictionary(cfg);
        if (ncfg) {
            ncfg->setObject("IOFBModes", nm);
            setProperty("IOFBConfig", ncfg);
            ncfg->release();
            fCfgFixed = true;
            XIFBLOG("start: IOFBConfig rewritten ID=0 + TM flags fix (vmfix20)");
        } else {
            ok = false;
        }
    } else {
        XIFBLOG("fixIOFBConfigOnce: modes=%u added0=%d have1=%d (retry later)", (unsigned)modes->getCount(), added0 ? 1 : 0, have1 ? 1 : 0);
    }
    nm->release();
    return ok;
}

IOReturn XeGfxIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
    { static unsigned n; if (++n <= 50) XIFBLOG("getCurrentDisplayMode req"); }
    if (!fCfgFixed) fixIOFBConfigOnce();
    if (mode == nullptr || depth == nullptr) return kIOReturnBadArgument;
    *mode = 1;                       /* the one mode start() published */
    *depth = 0;                       /* kIOFBSystemAperture only */
    return kIOReturnSuccess;
}

IOReturn XeGfxIntelFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth,
                                                    IOPixelAperture aperture, IOPixelInformation *pi)
{
    if (!fCfgFixed) fixIOFBConfigOnce();
    if ((mode != 1 && mode != 0) || depth != 0 || aperture != kIOFBSystemAperture || pi == nullptr)
        return kIOReturnUnsupportedMode;
    if (!fWidth || !fHeight || !fApertureBase) return kIOReturnNotReady;

    bzero(pi, sizeof(*pi));
    pi->bytesPerRow       = fRowBytes;
    pi->bytesPerPlane     = 0;
    pi->bitsPerPixel      = 32;
    pi->pixelType         = kIORGBDirectPixels;
    pi->componentCount    = 3;
    pi->bitsPerComponent  = 8;
    pi->componentMasks[0] = 0x00FF0000;
    pi->componentMasks[1] = 0x0000FF00;
    pi->componentMasks[2] = 0x000000FF;
    strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
    pi->activeWidth       = fWidth;                   /* 32 bpp linear scanout */
    pi->activeHeight      = fHeight;
    /* physical size is not an IOPixelInformation field: getInformationForDisplayMode()
       already reports it from this same EDID, in 0.1 mm. */
    XIFBLOG("mode 1: %u x %u, row bytes %u, %u.%02u Hz (%s, %s)", pi->activeWidth, pi->activeHeight, fRowBytes,
            fHz16 >> 16, ((fHz16 & 0xffff) * 100) >> 16, fFromGop ? "GOP plane" : "synthesised",
            (fEdidLen && fEdid[21] && fEdid[22]) ? "EDID geometry" : "no EDID");
    return kIOReturnSuccess;
}

/* Loader: matches the iGPU PCI device, so the trigger exists as soon as the kext is on the machine. */
bool XeGfxIntelFBLoader::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    sysctl_register_oid(&sysctl__debug_xeintelfbfb);
    sysctl_register_oid(&sysctl__debug_xeintelfbkillgop);
    XIFBLOG("XeGfxIntelFBLoader %s started on the iGPU nub, %s is now settable", XIFB_VERSION, XIFB_FBCTL_NAME);
    return true;
}

void XeGfxIntelFBLoader::stop(IOService *provider)
{
    sysctl_unregister_oid(&sysctl__debug_xeintelfbfb);
    sysctl_unregister_oid(&sysctl__debug_xeintelfbkillgop);
    IOService::stop(provider);
}

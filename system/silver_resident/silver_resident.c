#include "hb_barrier.h"
/* silver_resident — the resident system daemon. It stays in the OS address
#include "hb_barrier.h"
 * space to host every homebrew app on the home screen.
 *
 * It is a relocatable .hbapp (/Library/resident.hbapp) that the firmware bootstrap
 * (system/disk_bootstrap) loads into its own OS-heap block, once per boot. It
 * owns NO fixed DRAM: 0x0910xxxx-0x094xxxxx is all live OS heap, so every
 * trampoline, vtable copy, timer object, flag and the trace ring lives in this
 * image's .bss, and the state apps share is one hb_shared_t (hb_shared.h)
 * passed to each app's entry.
 *
 * It installs a small set of OS hooks:
 *   - home controller action dispatch slot (vtable 0x087cb9dc, +0x190): runs in
 *     UI-task context; (re)registers the on-disk app pack (/Library/AllApps.pack)
 *     and builds the launch registry. Forwards to the original 0x082ae8dd.
 *   - raw message hook: claims our "sbitem.hb." taps and launches the app.
 *   - the resource-DB lookup trampoline: serves our compiled screen DB for our
 *     id range, forwarding everything else.
 *   - the touch manager's touch-posting entry: latches a touch mailbox the surface indev reads.
 *   - triple click Home: screenshot / screen-record.
 *   - the template's layer-creation hook: injects the app's framebuffer surface.
 *
 * On launch the resident provides the surface (framebuffer + present + touch +
 * clock); the app's statically-linked SDK runtime owns its own loop. Per-app
 * identity (ids, screen/layout, label, icon) comes from the pack's launch
 * records, so nothing here is hardcoded per app.
 */
#include "hb_sdk.h"
#include "compat_fixes.h"
#include "hb_silver_res.h"
#include "hb_silver_uitask.h"
#include "hb_silver_icon.h"
#include "hb_silver_app.h"
#include "hb_silver_gfx.h"
#include "hb_reloc.h"
#include "hb_app_api.h"
#include "hb_touch_mb.h"
#include "hb_heap.h"
#include "hb_record.h"
#include "hb_app_bundle.h"
#include "hb_app_catalog.h"
#include "hb_shared.h"
#include "hb_sysfx.h"

#define HB_MAX_APPS 64   /* registrar arrays + pagination cap (6/page x 10 pages) */

/* ---- nano 6G port status -----------------------------------------------
 * The 6G (S5L8723) firmware is the same Silver framework, but most nano 7 OS
 * addresses in this file have no derived 6G analog yet. Patching firmware at
 * the 7G addresses would corrupt the 6G OS, so every block that depends on
 * an unverified address is compiled out behind these guards. The resident
 * that remains installs ONLY the vtable hooks whose 6G analogs are verified
 * (home MSG/RAWMSG/ACTION slots, template layers slot) and is otherwise a
 * no-op — a controlled "does it even boot" milestone. Re-enable pieces as
 * each 6G analog is found on device. */
#define HB_6G_PORT          1
#define HB_6G_HAVE_RESDB     0   /* sdk/hb_silver_res.c: getresource/resdb chain */
#define HB_6G_HAVE_ICONREG   1   /* sdk/hb_silver_icon.c: icon bitmap-cache hooks */
#define HB_6G_HAVE_GFX       0   /* hb_silver_gfx.c + A_TGFX_*: view blit path */
#define HB_6G_HAVE_SCREENSHOT 0  /* A_HOME_TRIPLE/A_SCREENSHOT_KEY/A_GET_CUR_SBVIEW/A_ACCESS_* */
#define HB_6G_HAVE_TIMER     0   /* A_TIMER_*: surface refresh + wake-lock + record */
#define HB_6G_HAVE_SCREEN    0   /* hb_silver_push_screen_id: factory + nav-push */
#define HB_6G_HAVE_FS        0   /* sdk/hb_fs.c: OS file I/O */

/* With HB_6G_HAVE_FS == 0 every hb_fs_* call would jump to a 7G address, so all
 * of them are compiled out. Registration then uses an HBPK pack the host staged
 * in RAM (see hb_app_catalog_from_ram). 0x09490000-0x09500000 is a 448 KB
 * all-zero run in the boot RAM dump, clear of the resident's own 1.1 MB hole at
 * 0x09350000; the resident copies the pack into its arena before registering,
 * so the hole is only borrowed for the duration of the deploy. */
#if !HB_6G_HAVE_FS
/* The stage address is a *boot-specific* free hole, not a constant: the 6G OS
 * heap moves between boots. Override it per deploy (Makefile PACK_STAGE=0x...)
 * after checking the hole is zero on the live device. The default is the last
 * observed hole and is only a fallback. */
#ifndef HB_6G_PACK_STAGE
#define HB_6G_PACK_STAGE     0x09490000u
#endif
#define HB_6G_PACK_MAX       (448u * 1024u)
#endif
#define HB_6G_HAVE_BATT      0   /* A_BATT_LEVEL/A_BATT_STATUS */
#define HB_6G_HAVE_DTTS      0   /* A_DTTS: date/time string hook (clock app) */
#define HB_6G_HAVE_SWIPEBACK 0   /* A_SWIPEBACK_INSTANCE_PTR */
#define HB_6G_HAVE_RECLIST   0   /* A_GLOBAL_CNTLR_GET + record timer */
#define HB_6G_HAVE_ICONPOLL  0   /* TOUCH_LIST_HEAD mailbox poll */
/* The Bluetooth-timestamp and dock-ID compat patches are 7G-derived (their
 * patch sites and the callees inside dock_id_writer are 7G addresses). Both
 * self-check their stock bytes and so cannot mis-patch a 6G, but until each
 * site is re-derived for the 6G they must not run at all. */
#define HB_6G_HAVE_COMPAT_FIXES 0

/* Template-view layer hook. NOT ready on the 6G:
 *   - the Silver template vtable base is 0x086a75fc (offset-to-top 0,
 *     typeinfo 0x08682c78) so the ap is 0x086a7604, and the 7G slot offset
 *     0x168 lands on 0x086a776c, which is ZERO in the 6G image;
 *   - the stock function the port used (0x081bdf18) is a one-argument method
 *     in the 6G (it ignores r1-r3), not the 4-argument layer-creation hook.
 * Screen injection is gated off anyway (HB_6G_HAVE_SCREEN/GFX), so install
 * nothing until the real 6G layer fn is derived. */
#define HB_6G_HAVE_TEMPLATE_HOOK 0

/* The direct-cave boot candidate leaves a read-only C6 reporter at this
 * firmware-owned address.  Guard every write with its magic so this resident
 * remains harmless when launched by an older/public bootstrap. */
#define BOOT_REPORT_BASE             0x086c9b84u
#define BOOT_REPORT_MAGIC_OFFSET     0x2cu
#define BOOT_REPORT_MAGIC            0x32505452u
#define BOOT_REPORT_RESIDENT_OFFSET  0x50u
#define BOOT_REPORT_REGISTER_OFFSET  0x54u
#define BOOT_REPORT_APP_COUNT_OFFSET 0x58u
#define BOOT_REPORT_PRELOAD_OFFSET   0x5cu
#define BOOT_REPORT_FAILMASK_OFFSET  0x60u
#define BOOT_REPORT_LAUNCH_OFFSET    0x64u
#define BOOT_REPORT_APP_ID_OFFSET    0x68u
#define BOOT_REPORT_APP_KIND_OFFSET  0x6cu
#define BOOT_REPORT_ENTRY_OFFSET     0x70u
#define BOOT_REPORT_HEAP_BOOT_FREE_OFFSET    0xa0u
#define BOOT_REPORT_HEAP_BOOT_LARGEST_OFFSET 0xa4u
#define BOOT_REPORT_LAUNCH_COUNT_OFFSET      0xa8u
#define BOOT_REPORT_LAUNCH_LOG_OFFSET        0xacu
#define BOOT_REPORT_LAUNCH_LOG_WORDS         5u
#define BOOT_REPORT_LAUNCH_LOG_CAPACITY      8u

static int hb_boot_report_live(void)
{
    return *(volatile uint32_t *)(BOOT_REPORT_BASE + BOOT_REPORT_MAGIC_OFFSET) ==
           BOOT_REPORT_MAGIC;
}

static void hb_boot_report(uint32_t offset, uint32_t value)
{
    if (!hb_boot_report_live())
        return;
    *(volatile uint32_t *)(BOOT_REPORT_BASE + offset) = value;
    hb_dsb();
}

enum hb_launch_report_result {
    HB_LAUNCH_LOAD_FAILED = 1,
    HB_LAUNCH_NEW_STARTED = 2,
    HB_LAUNCH_REUSED_STARTED = 3,
    HB_LAUNCH_NEW_ENTRY_FAILED = 4,
    HB_LAUNCH_REUSED_ENTRY_FAILED = 5,
};

static uint32_t s_launch_report_count;

/* Each bounded record is: sequence, app id, result, free heap, largest block. */
static void hb_report_launch_memory(uint32_t app_id, uint32_t result)
{
    if (!hb_boot_report_live())
        return;
    uint32_t sequence = ++s_launch_report_count;
    uint32_t index = (sequence - 1u) % BOOT_REPORT_LAUNCH_LOG_CAPACITY;
    uint32_t offset = BOOT_REPORT_LAUNCH_LOG_OFFSET +
        index * BOOT_REPORT_LAUNCH_LOG_WORDS * 4u;
    hb_boot_report(BOOT_REPORT_LAUNCH_COUNT_OFFSET, sequence);
    hb_boot_report(offset + 0u, sequence);
    hb_boot_report(offset + 4u, app_id);
    hb_boot_report(offset + 8u, result);
    hb_boot_report(offset + 12u, hb_os_heap_free());
    hb_boot_report(offset + 16u, hb_os_heap_largest());
}

/* The state apps share with us (touch mailbox, aux block, Screenshot toggles,
 * trace logger). hb_shared points here from the first line of payload_entry. */
static hb_shared_t s_shared;

/* The apps come from the on-disk pack — ids, labels, and icons live in each
 * launch record, not here. Setup runs in the (proven-stable) ACTION hook; the
 * RAW-MESSAGE hook claims our taps; the icon registrar EXTENDS the bitmap cache
 * table and serves our bitmaps at appended ids past the OS range. */
static uint8_t s_hooks_patched;   /* firmware function patches applied (action_hook) */

/* The trace ring lives in our .bss and is published through the C6/98 boot
 * report for host reads. On the next boot, entry can also find
 * the PREVIOUS boot's ring by scanning DRAM (DRAM survives a panic reboot),
 * copy it here, and let action_hook write the copy to disk — one write per boot,
 * never on the UI event path. Decode with tools/decode_lasttrace.py. */
#define LASTTRACE_PATH  "/Library/lasttrace.bin"
static uint32_t s_trace_ring[HB_TRACE_BYTES / 4u] __attribute__((aligned(16)));
static uint32_t s_prev_ring[HB_TRACE_BYTES / 4u] __attribute__((aligned(16)));
static uint8_t  s_prev_found;     /* s_prev_ring holds the previous boot's ring */

static void save_last_trace(void)
{
    /* This candidate has a host-readable boot reporter, so avoid the legacy
     * one-write-per-boot trace file during the controlled untether test. */
    if (hb_boot_report_live())
        return;
    if (!s_prev_found)
        return;
    s_prev_found = 0;
#if HB_6G_HAVE_FS
    hb_fs_write(LASTTRACE_PATH, s_prev_ring, HB_TRACE_BYTES);
    s_prev_ring[0] = 0;           /* a stale copy must not win a later scan */
#endif
    /* Without the fs API the previous ring stays in DRAM; the next boot's
     * hb_trace_find_previous picks it up directly. */
}

/* Our OWN screen: a precompiled resource DB (SCRN/SCST/SLst/...) for
 * HBCustom_Screen, injected into the chain so the factory can build it (the
 * template's canvas is empty, so our injected view is the only content). The DB
 * ships inside the app pack; hb_app_register_pack registers it using the object
 * + chain-node storage below. */
static uint8_t s_silverdb_obj[0x100]  __attribute__((aligned(8)));  /* resource-db object */
static uint8_t s_silverdb_node[0x100] __attribute__((aligned(8)));  /* its chain node     */
#define SILVERDB_OBJ   ((void *)s_silverdb_obj)
#define SILVERDB_NODE  ((void *)s_silverdb_node)

/* Function-patch trampolines (the callable originals): the relocated stock
 * prologue plus a jump back. Code, in our .bss — this heap block is where the
 * OS already runs every app from. */
static uint8_t s_getres_tramp[32]      __attribute__((aligned(8)));
static uint8_t s_posttouch_tramp[32]   __attribute__((aligned(8)));
static uint8_t s_dtts_tramp[24]        __attribute__((aligned(8)));
static uint8_t s_batt_level_tramp[16]  __attribute__((aligned(8)));
static uint8_t s_batt_status_tramp[16] __attribute__((aligned(8)));
#define TRAMP(t)  ((uint32_t)(uintptr_t)(t) | 1u)

/* Screen/layout ids come from each app's launch record (the bundle), so the
   resident doesn't hardcode them. The compiled resource DB (tools/screens) has one
   surface screen 229474306 / layout 229474305. */
#define OUR_ID_BASE    0x0dad8000u   /* our resource id base (above OS's range)*/

/* The screen factory reads SCRN/SCST/template from the main SilverDB
 * (the resource-DB lookup), not the UI-task chain we publish into, so our
 * screen is invisible to it. the resource getter is a direct bl, no
 * vtable slot, so we patch its entry (function trampoline) to serve our ids
 * from our injected DB. Its prologue (0x08409e86: push;mov;ldrb;mov;mov) is
 * position-independent for 10 bytes (first branch at +0x0e). */
#define ADDR_GETRESOURCE   0x08409e86u
#define GETRES_PROLOGUE0   0xb5f8u    /* 'push {r3-r7,lr}' — unpatched marker  */
static const uint8_t GETRES_STOCK[10] = {
    0xf8, 0xb5, 0x04, 0x46, 0x00, 0x78, 0x1d, 0x46, 0x0e, 0x46
};

typedef const void *(*getres_t)(void *db, uint32_t type, long id, uint32_t *size);

__attribute__((section(".text.hook"), used, noinline))
static const void *getres_hook(void *db, uint32_t type, long id, uint32_t *size)
{
    /* serve our compiled screen's resources (our id range) from our injected DB
     * — which the main SilverDB lacks; forward everything else unchanged. */
    if ((uint32_t)id >= OUR_ID_BASE) {
        const void *r = ((getres_t)TRAMP(s_getres_tramp))(SILVERDB_OBJ, type, id, size);
        if (r)
            return r;
    }
    return ((getres_t)TRAMP(s_getres_tramp))(db, type, id, size);
}

/* Event-path touch: hook the touch manager's touch-posting entry (called for EVERY touch event,
 * before it drains the hardware touch list). We read the raw touch list at
 * that moment and LATCH a mailbox the LVGL surface indev reads — so a tap is
 * never missed (vs polling the transient list, which only caught ~1/4 of taps).
 * Mailbox: [magic, x, y, pressed] in s_shared.touch (read by hb_touch_mb.c). */
#define ADDR_POSTTOUCH     0x084a27f6u
#define POSTTOUCH_PROLOGUE 0xe92du        /* 'stmdb sp!,{r1-r9,lr}' — unpatched   */
static const uint8_t POSTTOUCH_STOCK[12] = {
    0x2d, 0xe9, 0xfe, 0x43, 0x04, 0x46, 0x00, 0x68,
    0xd0, 0xf8, 0xc4, 0x10
};
#define TOUCH_LIST_HEAD    0x089a5298u
#define TOUCH_MB_MAGIC     HB_TOUCH_MB_MAGIC
typedef int (*posttouch_t)(void *self);

__attribute__((section(".text.hook"), used, noinline))
static int hb_posttouch_hook(void *self)
{
    volatile uint32_t *head = (volatile uint32_t *)TOUCH_LIST_HEAD;
    volatile int32_t  *mb   = s_shared.touch;
    if (head[5] != 0) {
        uint32_t end_node = head[4], first;
        if (end_node >= 0x08000000u && end_node < 0x10000000u) {
            first = *(volatile uint32_t *)end_node;
            if (first >= 0x08000000u && first < 0x10000000u) {
                volatile int32_t *v = (volatile int32_t *)(first + 8);
                uint8_t st = *((volatile uint8_t *)(first + 8) + 4);
                mb[1] = (int32_t)(int16_t)v[2];      /* x */
                mb[2] = (int32_t)(int16_t)v[3];      /* y */
                mb[3] = (st != 1) ? 1 : 0;           /* pressed unless the touch ended (status 1) */
                mb[0] = (int32_t)TOUCH_MB_MAGIC;
            }
        }
    } else {
        mb[3] = 0;                                   /* no touch -> released */
        mb[0] = (int32_t)TOUCH_MB_MAGIC;
    }
    return ((posttouch_t)TRAMP(s_posttouch_tramp))(self);
}

/* System-wide screenshot on triple-click Home.
 *
 * The OS already has a display-capture entry at 0x08240860: it grabs the display
 * and writes /screenshotNNNN.bmp. Home triple-click lands in a handler at 0x08241750
 * that routes to Accessibility. We re-aim that handler's entry at the hook below:
 * when the RAM toggle is set, capture a screenshot (the handler's `self` is the
 * global home controller, so we invoke the capturer at 0x08240860 on it directly);
 * otherwise we fall back to the stock Accessibility path.
 *
 * We reimplement the original rather than forward through a trampoline because its
 * prologue (push {r4,lr}; bl …; cbz …) has PC-relative ops that can't be relocated
 * verbatim. The reimplementation follows the disassembled original: read the current
 * springboard view (0x083f4dfc); if there is none, or it is not in edit mode (its
 * vtable slot at +0x268 reports false), invoke the OS accessibility-shortcut
 * handler. The toggle is s_shared.screenshot_mode, which the Screenshot app
 * writes (screenshot mode again after every boot). */
#define A_HOME_TRIPLE         0x08241750u  /* Home triple-click handler entry             */
#define A_SCREENSHOT_KEY      0x08240860u  /* display-capture entry (self = controller)   */
#define A_GET_CUR_SBVIEW      0x083f4dfcu  /* read the current springboard view           */
#define SBVIEW_EDITING_OFF 0x268u       /* slot we read as the edit mode flag (the original gates on its false return) */
#define A_ACCESS_GETINST      0x082a80f4u  /* OS accessibility-shortcut handler getter    */
#define A_ACCESS_ON_TRIPLE    0x082a82a0u  /* accessibility triple-click handler(self)    */

typedef void *(*getvoid_t)(void);
typedef int   (*int_self_t)(void *self);
typedef void  (*void_self_t)(void *self);

/* Screen-recording capture hooks the singleton's message handler — a hot path
 * (every system message). Set HB_REC_INTERCEPT to 0 to compile out the intercept
 * entirely (the timer hook, its install, and the record branch below); screenshots
 * still work, recording just becomes unavailable. */
#ifndef HB_REC_INTERCEPT
#define HB_REC_INTERCEPT 0
#endif

#if HB_REC_INTERCEPT
static void hb_rec_timer_arm(void);   /* defined below (with the capture timer)     */
#endif

#if HB_6G_HAVE_SCREENSHOT
__attribute__((section(".text.hook"), used, noinline))
static void hb_home_triple_hook(void *self)
{
    uint8_t mode = s_shared.screenshot_mode;  /* 0 off,1 shot,2 rec */
    if (mode == 1u) {
        ((void_self_t)(A_SCREENSHOT_KEY | 1u))(self);   /* /screenshotNNNN.bmp */
        return;
    }
#if HB_REC_INTERCEPT
    if (mode == 2u) {                                   /* toggle a screen recording */
        if (hb_record_active())
            hb_record_stop();
        else if (hb_record_start())
            hb_rec_timer_arm();
        return;
    }
#endif
    {
        void *cur_view = ((getvoid_t)(A_GET_CUR_SBVIEW | 1u))();
        int editing = 0;
        if (cur_view) {
            uint32_t *vt = *(uint32_t **)cur_view;
            editing = ((int_self_t)(vt[SBVIEW_EDITING_OFF / 4u] | 1u))(cur_view);
        }
        if (!cur_view || editing == 0) {
            void *acc = ((getvoid_t)(A_ACCESS_GETINST | 1u))();
            if (acc)
                ((void_self_t)(A_ACCESS_ON_TRIPLE | 1u))(acc);
        }
    }
}
#endif /* HB_6G_HAVE_SCREENSHOT */

/* "Demo bar" 9:41 status-bar clock (a Screenshot-app toggle, for pretty shots).
 * The springboard status-bar clock is text drawn by an OS date/time-to-string
 * formatter (out, size, fmt, dt) for the short-time
 * formats. When the toggle is on we SWAP the date-time arg for a fixed 9:41 and let
 * the original format it (so encoding/locale stay correct); fmt is r3 (4th arg).
 * The status bar uses the 0x084a9adc overload, whose prologue has a PC-relative ldr
 * at +6. Its trampoline redirects that literal load to an adjacent copy, then
 * returns with an absolute jump. Runs per clock re-format (~per minute). */
#define A_DTTS              0x084a9adcu    /* OS date/time-to-string formatter: out buffer, size, format, date-time */
#define DTTS_PROLOGUE       0xe92du        /* stmdb sp!,{...} — unpatched marker               */
static const uint8_t DTTS_RELOCATED[8] = {
    0x2d, 0xe9, 0xff, 0x5f, 0x04, 0x46, 0x02, 0x48
}; /* push; mov r4,r0; ldr r0,[pc,#8] -> trampoline+16 */
#define DTTS_LITERAL 0x084a9c5cu
#define CLOCK_FMT_A         19   /* the two format ids that render the short HH:MM clock     */
#define CLOCK_FMT_B         20   /* string; pinned by watching which id reaches this call    */
typedef int (*dtts_t)(void *self, void *out, unsigned size, int fmt, const void *dt);

/* date-time struct { u8 sec,min,hour,day,mon; u16 year; u8 wday }; the year reads
 * at +6 (the u16 is 2-byte aligned, so +5 is an unused byte). 9:41 AM. */
static const struct { uint8_t s, mi, h, d, mo; uint16_t y; uint8_t w; } k_dt941 =
    { 0, 41, 9, 1, 1, 2026, 1 };

__attribute__((section(".text.hook"), used, noinline))
static int hb_dtts_hook(void *self, void *out, unsigned size, int fmt, const void *dt)
{
    if (s_shared.statusbar_demo && (fmt == CLOCK_FMT_A || fmt == CLOCK_FMT_B))
        dt = &k_dt941;
    return ((dtts_t)TRAMP(s_dtts_tramp))(self, out, size, fmt, dt);
}

/* Same "Demo bar" toggle: 100% battery, not charging. the power-status view's update
 * routine draws a level bitmap (chosen from a battery level index) plus a status
 * overlay (chosen from a power-status index — the charging bolt; the 'unknown'
 * status draws no overlay). Plugged into the host the iPod is charging, so it shows
 * full + a bolt. So we force the level to its maximum (full) and the status to
 * 'unknown' (no bolt). Both getters have eight position-independent entry bytes;
 * an eight-byte absolute jump leaves their following branches/literals in place.
 * Like the clock, the icon re-picks on the next power-status update (battery poll). */
#define A_BATT_LEVEL        0x08215684u   /* returns a level index into battery artwork */
#define A_BATT_STATUS       0x08215600u   /* returns a status index for overlay select       */
#define BATT_PROLOGUE       0xb570u       /* push {r4,r5,r6,lr} — unpatched marker     */
static const uint8_t BATT_LEVEL_STOCK[8] = {
    0x70, 0xb5, 0x1e, 0x24, 0xd0, 0xf8, 0x9c, 0x01
};
static const uint8_t BATT_STATUS_STOCK[8] = {
    0x70, 0xb5, 0x05, 0x46, 0x1e, 0x24, 0x95, 0x20
};
#define BATT_LEVEL_FULL     22   /* level index that renders as a full battery (observed)  */
#define BATT_STATUS_NONE    30   /* status index that draws no charge overlay (observed)   */
typedef int (*batt_t)(void *self);

__attribute__((section(".text.hook"), used, noinline))
static int hb_batt_level_hook(void *self)
{
    if (s_shared.statusbar_demo)
        return BATT_LEVEL_FULL;
    return ((batt_t)TRAMP(s_batt_level_tramp))(self);
}

__attribute__((section(".text.hook"), used, noinline))
static int hb_batt_status_hook(void *self)
{
    if (s_shared.statusbar_demo)
        return BATT_STATUS_NONE;
    return ((batt_t)TRAMP(s_batt_status_tramp))(self);
}

typedef int (*rawmsg_t)(void *self, void *msg);
typedef int (*dispatch_t)(void *self, const char *name, void *msg);

/* ---- custom-draw surface on our screen ----
 * Override our view's draw callback (vtable slot +0xbc) so we control its pixels:
 * draw a gradient with the OS gfx primitives (a gfx context, the view's inner
 * focus-rect, a filled rect). This is the foundation for blitting an
 * LVGL/GL buffer here. We can't swap a single slot on the shared view vtable
 * (it'd affect every view), so we copy the vtable, patch draw callback in the copy,
 * and point our view at the copy. */
#define DRAW_SLOT_OFF  0xbcu       /* draw-callback slot (found by overriding it and
                                     watching the view repaint); other slots unmapped */
#define VTABLE_COPY_SIZE   0x800u        /* generous (over-copy is safe; under is not) */
static uint32_t s_vtable_copy[VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
#define VTABLE_COPY_ADDR   ((uint32_t)(uintptr_t)s_vtable_copy)   /* our patched vtable copy */
#define A_TGFX_CTOR        0x00000000u   /* TODO(device): 6G analog (7G: 0x084243dc) */
#define A_TGFX_DTOR        0x00000000u   /* TODO(device): 6G analog (7G: 0x0841abfc) */
#define A_FOCUS_EXBORDER   0x00000000u   /* TODO(device): 6G analog (7G: 0x084035e4) */
#define A_LOCALBOUNDS      0x00000000u   /* TODO(device): 6G analog (7G: 0x084035b6) */
#define A_SETPENMODE       0x00000000u   /* TODO(device): 6G analog (7G: 0x0841c0e0) */
#define A_VIEW_INVAL       0x00000000u   /* TODO(device): 6G analog (7G: 0x08423b44) */

/* Silver UI-task animation heartbeat (the marquee / animated-bitmap view
 * pattern): an OS timer object bound to our view posts a timer-message to the
 * view's message handler on the ui task (safe, unlike a raw OS init timer callback,
 * which runs off-task and crashed). The handler runs lv_timer_handler + Inval +
 * re-arm. An OS timer object is essentially a timer plus a user-data word. */
#define A_TIMER_CTOR       0x0841bdd0u   /* OS timer object ctor (timer, then 3 ptrs we pass) */
#define A_TIMER_SET        0x0841cd7au   /* event server set timer(t, longlong ms)  */
#define A_TIMER_START      0x0842484cu   /* event server start timer(t)             */
#define A_TIMER_STOP       0x0841c42cu   /* event server stop timer(t)              */
#define A_TIMER_DESTROY    0x0841cd68u   /* event server destroy timer(t), unregister */
static uint8_t  s_timer[128] __attribute__((aligned(8)));   /* OS timer object storage */
static uint32_t s_timer_magic;           /* TIMER_MAGIC while our timer is live    */
#define TIMER_ADDR         ((void *)s_timer)
#define TIMER_MAGIC        0x54494d52u   /* 'TIMR' */
#define TIMER_PERIOD_MS    8u           /* ~60 fps redraw heartbeat                */
#define CLTIMERMSG         16u           /* timer message type (the message type field, NOT timer message) */
#define MSG_FTYPE_OFF      4u            /* the message type field (after the vtable ptr)      */
#define MSG_SLOT_OFF 0x40u         /* view message-handler slot (we patch it to catch messages) */
#define DTOR0_SLOT_OFF     0x00u         /* two adjacent teardown-like slots at +0x00/+0x04; we save */
#define DTOR1_SLOT_OFF     0x04u         /* and chain both rather than guess which one the OS calls  */
#define VIS_SLOT_OFF  0xecu         /* show/hide slot (bool arg; we stop on hide) */
#define EXIT_SLOT_OFF 0x104u

/* The custom-draw surface: an ARGB-8888 framebuffer WE own, blitted into the view each
 * draw via the native image-view copy path (hb_silver_gfx). The launched app's
 * LVGL/GL/raw backend renders into this buffer; if no app blob is active we fall
 * back to a test pattern (the blit is clipped + animated by the OS regardless).
 *
 * CRITICAL: the buffer is allocated from the OS HEAP (the OS allocator), not a
 * hand-picked DRAM address. SDRAM 0x08000000..0x0A000000 is one heap that grows
 * upward; a fixed high address like 0x092xxxxx is live heap the OS hands to
 * transition layers, so writing a framebuffer there corrupts the compositor and
 * crashes on the next composite (e.g. the quit zoom). The allocator never hands
 * the same block out twice, so a heap buffer is safe while the OS UI is live.
 * The small source device/context live in our zeroed .bss (inside the loaded
 * resident region, which is safe). */
#define FB_W            240
#define FB_H            240       /* nano 6g screen is 240x240 */
/* ADDR_OP_NEW was the OS heap alloc entry; the 6G port uses the resident's self-contained
 * arena heap (sdk/hb_heap.c) instead, so no OS heap address is needed. */
typedef void (*gfx0_t)(void *o);
typedef void (*gfx1p_t)(void *o, void *p);
typedef void (*gfx1i_t)(void *o, int v);
typedef void *(*opnew_t)(unsigned int size);

static uint8_t   s_gfx_dev[HB_GFX_DEVICE_BYTES];   /* source draw-device storage */
static uint8_t   s_gfx_ctx[HB_GFX_CONTEXT_BYTES];  /* source draw-context storage */
static uint32_t *s_fb;                             /* heap framebuffer (NULL until built) */
static uint8_t   s_gfx_ready;                      /* surface built this deploy */

/* Fill the custom-draw framebuffer with a recognisable 2D gradient (R across, G down,
 * B fixed) so the blit's geometry + channel order are obvious on screen. */
static void hb_fill_test_pattern(uint32_t *fb)
{
    int x, y;
    for (y = 0; y < FB_H; y++)
        for (x = 0; x < FB_W; x++) {
            uint32_t rr = (uint32_t)(x * 255 / (FB_W - 1));
            uint32_t gg = (uint32_t)(y * 255 / (FB_H - 1));
            fb[y * FB_W + x] = 0xff000000u | (rr << 16) | (gg << 8) | 0x40u;
        }
}

/* The current CUSTOM_SCREEN app (set on launch). 0 = built-in gradient. */
static uint32_t s_surface_code;
static uint32_t s_surface_code_len;
/* The entry returned by hb_reloc_load_file after the .hbapp is rebased into its
 * own retained heap arena. s_surface_arena points at the current app's arena;
 * the per-app owner remains in s_app_arena[] until reboot. */
static void    *s_surface_reloc_entry;
static void    *s_surface_arena;
/* Executable app arenas are retained for the boot. Only app-owned auxiliary
 * data is deferred until the next launch so the GPU can finish the exit frame. */
static void    *s_pending_free_aux;
/* ADDR_OP_DELETE was the OS heap free entry; the 6G port frees to the resident arena. */
static uint32_t s_cur_app_id;       /* app whose binary is currently in the slot */
static uint16_t s_cur_app_kind = HB_APP_KIND_CUSTOM_SCREEN;
static uint8_t  s_cur_exec_load_state; /* 1 = newly loaded, 2 = retained/reused */

/* Reclaim a deferred arena (hb_surface_teardown stashes it here at quit). Only
 * safe once the exit transition that was in flight at quit has finished — i.e. at
 * the next launch, by which point the GPU has flushed the quit app's last frame. */
/* Free the unloading app's HB_APP_AUX_BLOCK (see hb_heap.h) with its arena. */
static void hb_free_app_aux(void)
{
    if (HB_APP_AUX_BLOCK) {
        hb_os_free(HB_APP_AUX_BLOCK);
        HB_APP_AUX_BLOCK = 0;
    }
}

static void hb_surface_drain_pending(void)
{
    if (s_pending_free_aux) {
        hb_os_free(s_pending_free_aux);
        s_pending_free_aux = 0;
    }
}

/* Per-frame function the surface blob returns (e.g. lv_timer_handler) — the
 * resident calls it each draw to advance animations + input, then re-blits. */
typedef void (*surface_frame_t)(void);
static surface_frame_t s_surface_frame;

/* A GL_SURFACE app's per-frame draw fn, returned by its .hbapp entry and called by
 * gl_draw_hook inside the GL view's begin-scene/end-scene. 0 = no GL app loaded
 * (fall back to the built-in cube). The app's code lives in s_surface_arena (the
 * same arena slot LVGL surface apps use — freed on the next app switch). */
typedef void (*gl_frame_fn_t)(int w, int h, uint32_t frame);
static gl_frame_fn_t s_gl_frame_fn;
static void *s_surface_view;            /* the custom-draw view (for the timer to Inval)    */
static uint8_t s_timer_started;         /* per-deploy: heartbeat timer set up      */

typedef void (*timer1_t)(void *t);
typedef void (*timer_ctor_t)(void *t, void *a1, void *a2, void *a3);
typedef void (*timer_set_t)(void *t, long long ms);
typedef int  (*msg_fn_t)(void *self, void *msg);

/* The view's real message handler, captured from its vtable +0x40 before we patch the
 * slot (this view's class may override the message handler). */
static msg_fn_t s_orig_msg;

/* Our view's message handler override (UI task). On our heartbeat timer's timer message:
 * advance LVGL (lv_timer_handler) + Inval the view (-> draw callback blits s_fb) +
 * re-arm the one shot timer. Forward everything else to the real message handler. */
static uint32_t s_ds_dbg;       /* bound the per-frame draw traces (anti-flood)  */

__attribute__((section(".text.hook"), used, noinline))
static int hb_msg_hook(void *self, void *msg)
{
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG) {
#if HB_6G_HAVE_TIMER || HB_6G_HAVE_GFX
        /* A posted tick can outlive stop/destroy while a cached view exits. */
        if (s_timer_magic != TIMER_MAGIC || self != s_surface_view) return 1;
        /* Timer context (possibly off the draw task): do ONLY cheap, safe work —
         * mark the view dirty + re-arm. The heavy lv_timer_handler + blit runs in
         * draw_hook on the OS's draw task (where it's proven safe at init).
         * (No per-tick trace here, it flooded the ring.) */
#if HB_6G_HAVE_GFX
        ((gfx0_t)(A_VIEW_INVAL | 1u))(self);                /* schedule a redraw   */
#endif
#if HB_6G_HAVE_TIMER
        ((timer1_t)(A_TIMER_START | 1u))(TIMER_ADDR);           /* repeat          */
#endif
#endif
        return 1;
    }
    return s_orig_msg ? s_orig_msg(self, msg) : 0;
}

static void hb_surface_start_timer(void *view)
{
#if HB_6G_HAVE_TIMER
    void *t = TIMER_ADDR;
    uint32_t i;
    for (i = 0; i < sizeof s_timer; i++)                    /* zero the timer obj  */
        ((uint8_t *)t)[i] = 0;
    s_surface_view = view;
    ((timer_ctor_t)(A_TIMER_CTOR | 1u))(t, view, 0, 0);     /* bind to our view    */
    ((timer_set_t)(A_TIMER_SET | 1u))(t, (long long)TIMER_PERIOD_MS);
    ((timer1_t)(A_TIMER_START | 1u))(t);
    s_timer_magic = TIMER_MAGIC;
    hb_trace_log("TIMRSTRT", (uint32_t)(uintptr_t)view, TIMER_PERIOD_MS);
#else
    (void)view;
#endif
}

/* Stop the heartbeat so it can't fire into a freed view. Reset the per-view
 * arming flag so the NEXT launch starts a fresh timer. */
static void hb_surface_stop_timer(void)
{
#if HB_6G_HAVE_TIMER
    if (s_timer_magic == TIMER_MAGIC) {
        ((timer1_t)(A_TIMER_STOP | 1u))(TIMER_ADDR);             /* disarm        */
        ((timer1_t)(A_TIMER_DESTROY | 1u))(TIMER_ADDR);          /* unregister    */
        s_timer_magic = 0;
    }
#endif
    s_timer_started = 0;
    s_surface_view = 0;
}

/* The view's real destructors, captured before we patch slots 0/1 of the copy. */
typedef void (*dtor_t)(void *self);
static dtor_t s_orig_dtor0, s_orig_dtor1;

/* the view's visibility handler — the OS calls it with false when hiding the view
 * (quit transition), before destruction. We do it so the heartbeat can't fire into 
 * a hidden/freed view. */
typedef void (*vis_fn_t)(void *self, int show);
static vis_fn_t s_orig_visibility;

__attribute__((section(".text.hook"), used, noinline))
static void hb_visibility_hook(void *self, int show)
{
    hb_trace_log("XSHOW   ", (uint32_t)(uintptr_t)self, (uint32_t)show);
    if (!show)
        hb_surface_stop_timer();
    if (s_orig_visibility) s_orig_visibility(self, show);
}

#if HB_REC_INTERCEPT
/* ---- system-wide capture timer (screen recording) ----
 * An OS timer object bound to the singleton fires every ~33 ms; its
 * timer message lands in the singleton's message handler, which we hook. We act
 * ONLY on OUR timer (msg type == timer-message type AND the timer-message's timer field == our timer
 * object) and forward everything else to the stock message handler, so the OS's own
 * timers/messages are untouched. The stock message handler is persisted at a fixed DRAM
 * slot so a resident redeploy reaims safely (a patched slot points into our
 * region; an OS address means the slot is still pristine). */
#define A_GLOBAL_CNTLR_GET   0x083fb524u  /* the singleton getter */
static uint8_t  s_rec_timer[128] __attribute__((aligned(8)));  /* OS timer object */
static uint32_t s_rec_orig_hm;            /* stock global-cntlr message handler */
#define REC_TIMER_ADDR       ((void *)s_rec_timer)
#define REC_PERIOD_MS        12u           /* +~25ms msg latency +capture -> ~25 fps */
#define TMSG_TIMER_TYPE      16u           /* the message type field for timer-message */
#define TMSG_FTIMER_OFF      8u            /* the timer-message's timer field (str r4,[r0,#8]) */

static msg_fn_t s_orig_gc_msg;

__attribute__((section(".text.hook"), used, noinline))
static int hb_rec_gc_msg_hook(void *self, void *msg)
{
    if (msg
        && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == TMSG_TIMER_TYPE
        && *(void **)((char *)msg + TMSG_FTIMER_OFF) == REC_TIMER_ADDR) {
        if (hb_record_active()) {
            hb_record_tick();                                       /* capture frame */
            ((timer1_t)(A_TIMER_START | 1u))(REC_TIMER_ADDR);          /* re-arm     */
        }
        return 1;                                       /* consume our timer message */
    }
    return s_orig_gc_msg ? s_orig_gc_msg(self, msg) : 0;
}

/* Install the singleton-controller message handler filter once per boot (no timer
 * yet). Re-install safe: only a slot that isn't already our hook is saved. */
static void hb_rec_install(void)
{
    void *g = ((getvoid_t)(A_GLOBAL_CNTLR_GET | 1u))();
    uint32_t *gvt, slot;
    if (!g) return;
    gvt = *(uint32_t **)g;
    slot = gvt[MSG_SLOT_OFF / 4u];
    if (slot != (((uint32_t)(uintptr_t)&hb_rec_gc_msg_hook) | 1u))
        s_rec_orig_hm = slot;
    s_orig_gc_msg = (msg_fn_t)(uintptr_t)s_rec_orig_hm;
    gvt[MSG_SLOT_OFF / 4u] =
        ((uint32_t)(uintptr_t)&hb_rec_gc_msg_hook) | 1u;
    hb_icache_invalidate((uint32_t)(uintptr_t)gvt, MSG_SLOT_OFF + 8u);
    hb_trace_log("RECINST ", (uint32_t)(uintptr_t)g, s_rec_orig_hm);
}

/* Arm the capture timer (bound to the singleton). Called on record START;
 * the hook re-arms each tick while recording and lets it lapse when it stops. */
static void hb_rec_timer_arm(void)
{
    void *g = ((getvoid_t)(A_GLOBAL_CNTLR_GET | 1u))();
    void *t = REC_TIMER_ADDR;
    uint32_t i;
    if (!g) return;
    for (i = 0; i < sizeof s_rec_timer; i++) ((uint8_t *)t)[i] = 0;
    ((timer_ctor_t)(A_TIMER_CTOR | 1u))(t, g, 0, 0);     /* (timer, singleton cntlr, 0, 0) */
    ((timer_set_t)(A_TIMER_SET | 1u))(t, (long long)REC_PERIOD_MS);
    ((timer1_t)(A_TIMER_START | 1u))(t);
}
#endif /* HB_REC_INTERCEPT */

/* Destructor hooks: stop the timer before the view is torn down, then chain to
 * the real dtor. Without this, the fixed-address timer outlives the view and
 * fires a timer message into freed memory -> crash on quit/home. */
__attribute__((section(".text.hook"), used, noinline))
static void hb_dtor_hook0(void *self)
{
    hb_trace_log("XDTOR0  ", (uint32_t)(uintptr_t)self, 0);
    hb_surface_stop_timer();
    if (s_orig_dtor0) s_orig_dtor0(self);
}

__attribute__((section(".text.hook"), used, noinline))
static void hb_dtor_hook1(void *self)
{
    hb_trace_log("XDTOR1  ", (uint32_t)(uintptr_t)self, 0);
    hb_surface_stop_timer();
    if (s_orig_dtor1) s_orig_dtor1(self);
}

/* The OS's global edge swipe-back singleton. Its pointer lives in this .data
 * slot, and the controller's swipe-back-enabled byte is at +0xD4 inside the
 * object. RE: the ctor at 0x0825ac84 stores this to [0x0881592c] and inits the
 * byte (strb #1,[r0,#0xd4]); the enable/disable setter writes the same byte
 * (strb r1,[r0,#0xd4]) then cancels any in-flight drag. When the byte is 0 the
 * gesture pre-handler's swipe-back-allowed check returns false immediately, so a
 * horizontal swipe no longer pops our screen. We do this for surface apps so an
 * LVGL/GL app owns all of its in-app gestures; the hardware Home button still
 * exits. */
#define A_SWIPEBACK_INSTANCE_PTR  0x0881592cu  /* edge swipe-back singleton slot */
#define SWIPEBACK_ENABLED_OFF     0xD4u        /* swipe-back enabled byte in the object */

static void hb_nav_backswipe_set(int enabled)
{
#if HB_6G_HAVE_SWIPEBACK
    void *cntlr = *(void **)A_SWIPEBACK_INSTANCE_PTR;
    if (!cntlr)
        return;                                /* not constructed yet, nothing to do */
    *((volatile uint8_t *)cntlr + SWIPEBACK_ENABLED_OFF) = enabled ? 1u : 0u;
    hb_trace_log("BSWIPE  ", (uint32_t)(uintptr_t)cntlr, (uint32_t)enabled);
#else
    (void)enabled;
#endif
}

/* Full surface teardown — proper quit/exit for BOTH surface kinds (LVGL + GL). Stop
 * the heartbeat, stop calling the app's per-frame fn, free the app's code arena, and
 * reset the current-app id so the next launch reloads fresh. Driven from exit-begin handler
 * (below): the app stops drawing the instant its screen leaves for home, and its
 * memory is reclaimed. */
static void hb_surface_teardown(void)
{
    /* Restore the OS edge-swipe-to-go-back our surface suppressed (once, on quit).
     * Safe here now that the disable is asserted on EVERY launch (templ_hook, incl.
     * the cached-view reuse path): a edge-swipe-back can never START inside a surface app,
     * so exit-begin handler only ever fires on a committed Home exit — never mid-gesture. (The
     * earlier long-swipe bug was a reused cached view coming up with edge-swipe-back still
     * enabled; re-enabling at exit-begin handler then fed the in-progress drag.) */
    hb_nav_backswipe_set(1);
    hb_surface_stop_timer();
    s_gl_frame_fn   = 0;
    s_surface_frame = 0;
    /* Executable arenas stay allocated and are reused without rewriting for
     * the rest of this boot. Defer only the app's auxiliary data until the GPU
     * has finished the exit transition. */
    hb_surface_drain_pending();
    s_pending_free_aux = HB_APP_AUX_BLOCK;
    HB_APP_AUX_BLOCK = 0;
    s_surface_arena = 0;
    s_cur_app_id = 0;
}

/* the view's exit-begin handler (its one arg identifies the incoming screen) — the
 * OS calls this on our view when its screen transitions away (to home or another
 * app). Tear the app down here, then forward. This is the callback the visibility
 * handler could not provide for a screen transition. */
typedef void (*exit_fn_t)(void *self, int dst);
static exit_fn_t s_orig_exit;

__attribute__((section(".text.hook"), used, noinline))
static void hb_exit_hook(void *self, int dst)
{
    hb_trace_log("XEXIT   ", (uint32_t)(uintptr_t)self, (uint32_t)dst);
    hb_surface_teardown();
    if (s_orig_exit) s_orig_exit(self, dst);
}


/* Run the current surface app: hb_reloc_load_file already copied + rebased the
 * image into its own heap arena (and flushed its I-cache), so just call the
 * entry with our framebuffer and shared block; it returns the per-frame fn. */
static int hb_run_surface_blob(void)
{
    if (!s_fb || !s_surface_code || !s_surface_reloc_entry)
        return 0;
    hb_trace_log("SURFRELO", (uint32_t)(uintptr_t)s_surface_reloc_entry, s_surface_code_len);
    s_surface_frame = (surface_frame_t)(uintptr_t)
        ((hb_surface_entry_t)s_surface_reloc_entry)(0, s_fb, FB_W, FB_H, &s_shared);
    hb_trace_log("SURFRUN ", (uint32_t)(uintptr_t)s_surface_frame, 0);
    if (s_surface_frame) {
        hb_boot_report(BOOT_REPORT_LAUNCH_OFFSET, 1);
        hb_boot_report(BOOT_REPORT_APP_ID_OFFSET, s_cur_app_id);
        hb_boot_report(BOOT_REPORT_APP_KIND_OFFSET, s_cur_app_kind);
        hb_boot_report(BOOT_REPORT_ENTRY_OFFSET,
                       (uint32_t)(uintptr_t)s_surface_reloc_entry);
    }
    hb_report_launch_memory(s_cur_app_id,
        s_surface_frame
            ? (s_cur_exec_load_state == 1u ? HB_LAUNCH_NEW_STARTED
                                           : HB_LAUNCH_REUSED_STARTED)
            : (s_cur_exec_load_state == 1u ? HB_LAUNCH_NEW_ENTRY_FAILED
                                           : HB_LAUNCH_REUSED_ENTRY_FAILED));
    return s_surface_frame ? 1 : 0;
}

/* Allocate the heap framebuffer + build the reusable source context over it,
 * once per deploy. Safe to call on the UI task (screen-build / draw). */
static void hb_gfx_ensure(void)
{
    if (s_gfx_ready)
        return;
    if (!s_fb)
        s_fb = (uint32_t *)hb_os_alloc(FB_W * FB_H * 4u);   /* nothrow: NULL -> no surface */
    if (!s_fb)
        return;
    if (!hb_run_surface_blob())          /* LVGL/GL blob renders into s_fb, else: */
        hb_fill_test_pattern(s_fb);
    hb_silver_gfx_argb_surface(s_gfx_dev, s_gfx_ctx, s_fb, FB_W, FB_H);
    s_gfx_ready = 1;
    hb_trace_log("XPALLOC ", (uint32_t)(uintptr_t)s_fb, FB_W * FB_H * 4u);
}

__attribute__((section(".text.hook"), used, noinline))
static void draw_hook(void *view, void *model, const void *r)
{
#if HB_6G_HAVE_GFX
    uint8_t  gc[348];
    int32_t  lb[4];                 /* rect {top,left,bottom,right} */
#endif
    (void)view; (void)model; (void)r;

#if HB_6G_HAVE_GFX
    hb_gfx_ensure();                /* heap framebuffer + source context (one-time) */
    if (!s_gfx_ready)
        return;

    /* Start the animation heartbeat once. The timer's message handler only Invals (re-
     * schedules a draw) + re-arms; the heavy LVGL work happens HERE, on the OS's
     * draw task, where lv_refr is proven safe (calling it in the timer context
     * crashed — different task/stack). */
    if (s_surface_frame && !s_timer_started) {
        s_timer_started = 1;
        hb_surface_start_timer(view);
    }
    if (s_ds_dbg < 8u) hb_trace_log("DSFRAME ", (uint32_t)(uintptr_t)s_surface_frame, s_ds_dbg);
    if (s_surface_frame)
        s_surface_frame();                  /* lv_timer_handler: advance + render */

    ((gfx0_t)(A_TGFX_CTOR | 1u))(gc);
    ((gfx1p_t)(A_FOCUS_EXBORDER | 1u))(view, gc);
    ((gfx1p_t)(A_LOCALBOUNDS | 1u))(view, lb);
    ((gfx1i_t)(A_SETPENMODE | 1u))(gc, 37);          /* mode 37: opaque copy */

    /* blit our whole framebuffer into the view's local bounds. During the
     * zoom-down quit the OS re-renders us at shrinking bounds, so the copy
     * SCALES — skip degenerate rects (a 0/1-px dest divides-by-zero in the
     * scaler) so quitting doesn't crash. */
    {
        int32_t dw = lb[3] - lb[1], dh = lb[2] - lb[0];
        if (s_ds_dbg < 8u) {
            s_ds_dbg++;
            hb_trace_log("XPDRAW  ", ((uint32_t)(dw & 0xffff) << 16) | (uint32_t)(dh & 0xffff),
                         (uint32_t)(uintptr_t)view);
        }
        if (dw >= 2 && dh >= 2)
            hb_silver_gfx_blit(gc, s_gfx_ctx, FB_W, FB_H, lb, 0xff);
    }

    ((gfx0_t)(A_TGFX_DTOR | 1u))(gc);
#endif
}

/* Point `view` at a copy of its OWN vtable whose draw callback slot runs
 * draw_hook, so the OS renders our custom pixels for this view. Copies the
 * view's actual class vtable (works for view / composite view / etc.). */
static void hb_install_custom_draw(void *view)
{
    uint32_t *src = *(uint32_t **)view;               /* the view's current vtable */
    uint32_t *dst = (uint32_t *)VTABLE_COPY_ADDR;
    unsigned i;
    for (i = 0; i < VTABLE_COPY_SIZE / 4u; i++)
        dst[i] = src[i];
    dst[DRAW_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&draw_hook) | 1u;
    /* override message handler (vtable slot +0x40) so our heartbeat timer's timer-message
     * drives LVGL on the UI task. Capture the class's real message handler to forward
     * non-timer messages (it may be a subclass override, not view message handler). */
    s_orig_msg = (msg_fn_t)(uintptr_t)src[MSG_SLOT_OFF / 4u];
    dst[MSG_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_msg_hook) | 1u;
    hb_trace_log("HMINSTL ", (uint32_t)(uintptr_t)s_orig_msg,
                 (uint32_t)(uintptr_t)view);
    /* override both destructors so we stop the heartbeat before the view dies */
    s_orig_dtor0 = (dtor_t)(uintptr_t)src[DTOR0_SLOT_OFF / 4u];
    s_orig_dtor1 = (dtor_t)(uintptr_t)src[DTOR1_SLOT_OFF / 4u];
    dst[DTOR0_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook0) | 1u;
    dst[DTOR1_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook1) | 1u;
    /* visibility handler(false) on hide -> stop the heartbeat before the view is freed */
    s_orig_visibility = (vis_fn_t)(uintptr_t)src[VIS_SLOT_OFF / 4u];
    dst[VIS_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_visibility_hook) | 1u;
    /* exit-begin handler -> full teardown when the screen leaves for home (the real signal) */
    s_orig_exit = (exit_fn_t)(uintptr_t)src[EXIT_SLOT_OFF / 4u];
    dst[EXIT_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_exit_hook) | 1u;
    hb_icache_invalidate(VTABLE_COPY_ADDR, VTABLE_COPY_SIZE);
    *(uint32_t *)view = VTABLE_COPY_ADDR;             /* swap this view's vtable */
}

/* GL surface: a real GL view injected into the blank canvas for HB_APP_KIND_GL_SURFACE
 * apps. Its draw callback (run between the GL view draw's begin-scene/end-scene) renders GL into
 * the view's own GPU pixel buffer on the GPU; the OS composites it into the view tree
 * (sub-rect, clipped, z-ordered) — GL embedded in an app view, not a fullscreen overlay. */
static uint32_t s_gl_vtable_copy[VTABLE_COPY_SIZE / 4u] __attribute__((aligned(8)));
#define GL_VTABLE_COPY_ADDR ((uint32_t)(uintptr_t)s_gl_vtable_copy)  /* separate from the custom-draw view's copy */
#define GLVIEW_CTX_OFF      0x260u        /* the GL view's context field                */

static uint32_t s_gl_frame;

__attribute__((section(".text.hook"), used, noinline))
static void gl_draw_hook(void *view, void *model, const void *r)
{
    void *ctx = *(void **)((char *)view + GLVIEW_CTX_OFF);   /* GL-context field (set by the view's draw) */
    (void)model; (void)r;
    if (!ctx)
        return;
    /* animation heartbeat: reuse the LVGL timer (timer-message -> Inval -> the GL view's draw
       -> here). hb_msg_hook only Invals (s_surface_frame is 0 for GL apps). */
    if (!s_timer_started) {
        s_timer_started = 1;
        hb_surface_start_timer(view);
    }
    s_gl_frame++;
    /* Run the loaded GL app's per-frame draw fn into the current view context
       (between its begin-scene/end-scene). The app owns the content; the resident
       only drives the view + heartbeat. No app loaded -> nothing to draw. */
    if (s_gl_frame_fn) {
        (void)ctx;
        s_gl_frame_fn(FB_W, FB_H, s_gl_frame);
        return;
    }
}

/* Copy the view's GL view vtable + patch draw callback (GL) + the heartbeat message handler and
 * the timer-lifecycle (dtor/visibility handler) slots — same hooks as the custom-draw view, so the timer
 * drives the GL view's animation and stops cleanly on hide. Draw stays the GL view's draw
 * (its begin-scene/end-scene wraps our draw callback). */
static void hb_install_gl_draw(void *view)
{
    uint32_t *src = *(uint32_t **)view;
    uint32_t *dst = (uint32_t *)GL_VTABLE_COPY_ADDR;
    unsigned i;
    for (i = 0; i < VTABLE_COPY_SIZE / 4u; i++)
        dst[i] = src[i];
    dst[DRAW_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&gl_draw_hook) | 1u;
    s_orig_msg = (msg_fn_t)(uintptr_t)src[MSG_SLOT_OFF / 4u];
    dst[MSG_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_msg_hook) | 1u;
    s_orig_dtor0 = (dtor_t)(uintptr_t)src[DTOR0_SLOT_OFF / 4u];
    s_orig_dtor1 = (dtor_t)(uintptr_t)src[DTOR1_SLOT_OFF / 4u];
    dst[DTOR0_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook0) | 1u;
    dst[DTOR1_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_dtor_hook1) | 1u;
    s_orig_visibility = (vis_fn_t)(uintptr_t)src[VIS_SLOT_OFF / 4u];
    dst[VIS_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_visibility_hook) | 1u;
    /* exit-begin handler -> full teardown when the screen leaves for home (the real signal) */
    s_orig_exit = (exit_fn_t)(uintptr_t)src[EXIT_SLOT_OFF / 4u];
    dst[EXIT_SLOT_OFF / 4u] = ((uint32_t)(uintptr_t)&hb_exit_hook) | 1u;
    hb_icache_invalidate(GL_VTABLE_COPY_ADDR, VTABLE_COPY_SIZE);
    *(uint32_t *)view = GL_VTABLE_COPY_ADDR;
}

/* The kind of the app currently presenting our screen — selects which view the
 * layer-creation hook injection adds (custom-draw LVGL surface vs a hardware-GL GL view). */

/* Inject our own view into a screen the OS PRESENTS, so the OS's layer
 * pass composites it natively (post-hoc injection onto an existing screen builds
 * the view fine but it never gets a composited layer, so it doesn't draw). When
 * the presenter presents a screen it calls the layer-creation hook on the screen's
 * Silver template view, which recurses + layers every child. We hook that slot:
 * if armed, add-child our view to the template's canvas BEFORE the original runs,
 * so our view rides the same layer pass. */
/* nano 6G (S5L8723): template vtable base 0x086a75fc, Itanium ap = base+8 =
 * 0x086a7604 (ti 0x08682c78 "TSilverTemplateView"). The layer-creation hook slot
 * is at ap+0x160 = 0x086a7764 -> 0x081bdf19 (one-argument method on the 6G).
 * The old 7G slot offset +0x168 pointed at a NULL entry.  Since the hook is
 * disabled for now (HB_6G_HAVE_TEMPLATE_HOOK 0), the exact 4-arg fn is unknown. */
#define TEMPLATE_VTABLE    0x086a7604u  /* Silver template view class vtable (ap) */
#define TEMPLATE_LAYERS_SLOT  0x168u       /* layer-creation hook slot offset */
#define TEMPLATE_LAYERS_ORIG  0x081bdf19u  /* composite view layer-creation hook (stock) */
#define A_ADDCHILD         0x00000000u  /* TODO(device): 6G composite child-attach; 7G had 0x0802dee8 */
#define A_VIEW_PARENTSHOW  0x00000000u  /* TODO(device): 6G analog; 7G had 0x0847b274 */
#define A_ZORDER_RAISE     0x00000000u  /* TODO(device): 6G analog; 7G had 0x080372b8 */
#define VIEW_ZORDER_OFF   0x238u       /* the view's z-order field byte offset                 */

typedef void (*cml_t)(void *self, void *holder, int tt, int b);
typedef void (*addchild_t)(void *composite, void *child);
typedef void (*show1_t)(void *self, int on);

/* The custom-screen canvas is ONE persistent cached object shared by all custom-
 * screen apps. We cache one child view PER KIND — the custom-draw LVGL surface and the
 * hardware-GL GL view — and on each launch re-show the one matching the launching
 * app's kind while hiding the other. So switching between an LVGL app and a GL app
 * on the shared canvas shows the right view, with no per-launch accumulation. */
static uint8_t s_inject_armed;      /* one-shot: inject into the next present */
static void *s_inject_lvgl_child;   /* custom-draw color / LVGL surface view */
static void *s_inject_gl_child;     /* hardware-GL GL view           */
static void *s_inject_canvas;

#if HB_6G_HAVE_TEMPLATE_HOOK
__attribute__((section(".text.hook"), used, noinline))
static void templ_hook(void *self, void *holder, int tt, int b)
{
    /* When armed (tt==enter key=0), inject our own view into the incoming screen's
     * canvas during the layer pass: the custom-draw surface (LVGL) or a real
     * GL view (GL), per the launching app's kind. */
    if (s_inject_armed && tt == 0) {
        s_inject_armed = 0;
#if HB_6G_HAVE_GFX || HB_6G_HAVE_SCREEN
        void *canvas = hb_silver_template_canvas(self);
        hb_trace_log("TMPLCML ", (uint32_t)(uintptr_t)self, (uint32_t)(uintptr_t)canvas);
        if (canvas) {
            /* Suppress the OS edge-swipe-to-go-back for THIS surface launch. Done
             * here (per launch, when armed) — NOT only at view install — because the
             * custom-screen canvas is a cached view reused via parent-show, so install
             * runs only once; without re-asserting here a relaunch would inherit the
             * enabled state teardown last restored, letting a edge-swipe-back start and tear
             * us down mid-gesture (the freeze). Set once per launch here; teardown
             * (exit-begin handler) restores it on quit. NEVER in the per-frame draw hooks —
             * that's a hot path (panics). */
            hb_nav_backswipe_set(0);
            int gl = (s_cur_app_kind == HB_APP_KIND_GL_SURFACE);
            void **slot, *other;
            /* a different canvas object -> our cached children belong to a dead
               canvas; forget them so we build fresh on this one. */
            if (canvas != s_inject_canvas) {
                s_inject_lvgl_child = 0;
                s_inject_gl_child = 0;
                s_inject_canvas = canvas;
            }
            slot  = gl ? &s_inject_gl_child   : &s_inject_lvgl_child;
            other = gl ?  s_inject_lvgl_child :  s_inject_gl_child;
            if (other)   /* hide the other-kind child (visibility handler(false) stops its work) */
                ((show1_t)(A_VIEW_PARENTSHOW | 1u))(other, 0);
            if (*slot) {
                /* reuse the matching child: re-show + bring to top + repaint */
                ((show1_t)(A_VIEW_PARENTSHOW | 1u))(*slot, 1);
                ((show1_t)(A_ZORDER_RAISE | 1u))((char *)*slot + VIEW_ZORDER_OFF, 1);
                ((gfx0_t)(A_VIEW_INVAL | 1u))(*slot);
                hb_trace_log("TMPLREU ", (uint32_t)(uintptr_t)*slot, (uint32_t)gl);
            } else if (gl) {
                /* a real GL view filling the whole 240x432 canvas — hardware GL
                 * composited fullscreen by the OS via the view's own pixmap (no
                 * window-surface rotation/clipping; the OS sizes the pixmap to the
                 * view bounds and composites it at the right place/orientation). */
                void *v = hb_silver_make_gl_view(canvas, self, 0, 0, FB_W, FB_H);
                if (v) {
                    ((addchild_t)(A_ADDCHILD | 1u))(canvas, v);
                    hb_install_gl_draw(v);
                    hb_silver_realize_view(v, canvas);
                    *slot = v;
                }
                hb_trace_log("GLINJ   ", (uint32_t)(uintptr_t)v, 0);
            } else {
                void *v = hb_silver_make_color_view(canvas, self, 0, 0, FB_W, FB_H,
                                                    0xff2030e0u);
                if (v) {
                    *(uint32_t *)((char *)v + 0x1b0u) |= 1u;  /* flags field |= hit-test flag */
                    ((addchild_t)(A_ADDCHILD | 1u))(canvas, v);
                    hb_install_custom_draw(v);
                    hb_silver_realize_view(v, canvas);
                    *slot = v;
                }
                hb_trace_log("TMPLINJ ", (uint32_t)(uintptr_t)v, 0);
            }
        }
    }
#else
        (void)self; (void)holder; (void)tt; (void)b;
#endif
    }
    ((cml_t)(TEMPLATE_LAYERS_ORIG | 1u))(self, holder, tt, b);   /* forward */
}
#endif /* HB_6G_HAVE_TEMPLATE_HOOK */

/* ---- bundle-driven app registry ----
 * Apps are no longer a hardcoded table: a staged .app PACK (HBPK) is parsed by
 * hb_app_register_pack, which registers every app's icon (one batched cache-table
 * extension), label, and home item, and fills g_launch[] with each app's launch
 * info. The tap router looks an app up by index and launches it by kind. The
 * pack is read from disk into an exact-size heap block that stays allocated (the
 * icon bitmaps it contains become cache entries). */
#ifndef APP_DISK_PATH                                /* optional legacy catalog input */
#define APP_DISK_PATH  "/Library/AllApps.pack"          /* installed app manifest on disk */
#endif
#define DEVCOLOR_PATH  "/Library/devcolor"      /* optional colour override index */
static hb_app_launch_t g_launch[HB_MAX_APPS];
static int             g_launch_count;
static uint32_t        s_resident_version;
static void           *s_live_pack, *s_retired_pack;
static hb_app_files_t   s_files[HB_MAX_APPS], s_next_files[HB_MAX_APPS];
static uint8_t         s_refreshing;
static uint8_t         s_apps_loaded;     /* block 3 runs once */
static void           *s_app_entry[HB_MAX_APPS];
static void           *s_app_arena[HB_MAX_APPS];
static uint32_t        s_app_code_len[HB_MAX_APPS];
static uint32_t        s_app_fail_mask;

static void hb_app_executable_path(char path[96], const hb_app_launch_t *L,
                                   const hb_app_files_t *files)
{
    int bundled = files->standalone;
    const char *pre = bundled ? "/Apps/" : "/Apps/Executables/";
    const char *suffix = bundled ? "/app.hbapp" : ".hbapp";
    const char *name = bundled ? files->folder : L->name;
    int i = 0, j;
    for (j = 0; pre[j]; j++) path[i++] = pre[j];
    for (j = 0; name[j]; j++) path[i++] = name[j];
    for (j = 0; suffix[j]; j++) path[i++] = suffix[j];
    path[i] = 0;
}

/* Load on first launch, retaining published bytes until unload/live refresh. */
static int hb_ensure_app_executable(int slot, const hb_app_launch_t *L)
{
    char path[96];
    if (s_app_entry[slot])
        return 2;
    hb_app_executable_path(path, L, &s_files[slot]);
    if (hb_fs_size(path) != s_files[slot].executable_size)
        return 0;
    s_app_entry[slot] = s_files[slot].standalone ?
        hb_reloc_load_file_verified(path, &s_app_arena[slot], &s_app_code_len[slot],
                                    s_files[slot].executable_hash) :
        hb_reloc_load_file(path, &s_app_arena[slot], &s_app_code_len[slot], 0, 0);
    hb_trace_log("APPLAZY ", (uint32_t)slot,
                 (uint32_t)(uintptr_t)s_app_entry[slot]);
    return s_app_entry[slot] ? 1 : 0;
}

/* ---- App executable lifetime -------------------------------------
 * Launching an app first unloads every OTHER loaded app: its executable arena (code,
 * data, bss) goes back to the OS heap, so two big games never sit in memory together.
 * The catch: this task cannot invalidate the instruction cache (SVC #70 publishes the
 * data cache only), and the next app may be loaded where the old one's code ran, so
 * stale instruction lines could execute. Before entering code loaded after any unload,
 * run a 512 KB straight-line sled: every L1 I-cache set (32 KB) is refilled ~64 times
 * with sled lines, which evicts stale lines with overwhelming probability. The sled is
 * allocated once, at the first launch after boot (memory no app code has used), and
 * never changes or moves, so its own cached lines are always correct. */
#define HB_SLED_BYTES (512u * 1024u)
static uint32_t *s_sled;
static uint8_t   s_sled_failed;
static uint8_t   s_any_unloaded;

static void hb_sled_init(void)
{
    uint32_t i, n = HB_SLED_BYTES / 4u;
    if (s_sled || s_sled_failed)
        return;
    s_sled = (uint32_t *)hb_os_alloc(HB_SLED_BYTES + 32u);
    if (!s_sled) {
        s_sled_failed = 1;
        hb_trace_log("SLEDFAIL", HB_SLED_BYTES, 0);
        return;
    }
    s_sled = (uint32_t *)(((uintptr_t)s_sled + 31u) & ~(uintptr_t)31u);
    for (i = 0; i + 1u < n; i++)
        s_sled[i] = 0xE1A00000u;      /* ARM: mov r0, r0 */
    s_sled[n - 1u] = 0xE12FFF1Eu;     /* ARM: bx lr       */
    hb_icache_invalidate((uint32_t)(uintptr_t)s_sled, HB_SLED_BYTES);
    hb_trace_log("SLEDINIT", (uint32_t)(uintptr_t)s_sled, HB_SLED_BYTES);
}

static void hb_icache_sweep(void)
{
    if (!s_sled)
        return;
    ((void (*)(void))(uintptr_t)s_sled)();   /* even address: BLX enters ARM state */
    hb_trace_log("SWEEP   ", (uint32_t)(uintptr_t)s_sled, 0);
}

/* Free every loaded app except `keep` (the one being launched). */
static void hb_unload_other_apps(int keep)
{
    int i;
    if (!s_sled)
        return;                         /* no sweep available: keep the old retain-all rule */
    for (i = 0; i < g_launch_count; i++) {
        if (i == keep || !s_app_arena[i])
            continue;
        if (s_surface_arena == s_app_arena[i]) {
            s_surface_arena = 0;
            s_surface_reloc_entry = 0;
            s_surface_code = 0;
            s_surface_frame = 0;
            s_gl_frame_fn = 0;
        }
        hb_trace_log("UNLOAD  ", (uint32_t)i, (uint32_t)(uintptr_t)s_app_arena[i]);
        hb_os_free(s_app_arena[i]);
        s_app_arena[i] = 0;
        s_app_entry[i] = 0;
        s_app_code_len[i] = 0;
        s_any_unloaded = 1;
    }
}

/* Launch app record `L` from the home controller `self` (UI task). */
/* 6G direct framebuffer writes (cached 0x089c0000 and uncached 0x889c0000)
 * crash/reboot on current 6G. Launch is confirmed via trace until the 6G
 * screen/GFX path is ported. */

__attribute__((used, noinline))
/* 6G: hb_os_alloc(0x08178df4) crashes in this context; use fixed RAM hole. */
static void *hb6_fixed_alloc(uint32_t size)
{
    /* 64KB window in known-zero DRAM hole 0x08a00000..0x08b00000 */
    (void)size;
    return (void *)(uintptr_t)0x08a10000u;
}

static volatile int s_calc_ui_active = 0;
#define CALC_UI_BACKUP ((uint32_t *)(uintptr_t)0x09420000u)
#define CALC_UI_FB     ((uint32_t *)(uintptr_t)0x0bf85280u)  /* CLCD R_BASE - actual scanout */
#define CALC_UI_WORDS  (240u*240u)

/* Simple interactive calc state (6G resident-side). */
static int32_t  s_calc_acc = 0;
static int32_t  s_calc_cur = 0;
static uint8_t  s_calc_op = 0;      /* 0 none, 1 +, 2 -, 3 *, 4 / */
static uint8_t  s_calc_entering = 1;
static uint8_t  s_calc_touch_was_down = 0;

static void hb_calc_fill(int x,int y,int w,int h,uint32_t c){
    if(x<0){w+=x;x=0;} if(y<0){h+=y;y=0;}
    if(x+w>240) w=240-x; if(y+h>240) h=240-y;
    for(int yy=y;yy<y+h;yy++) for(int xx=x;xx<x+w;xx++) CALC_UI_BACKUP[yy*240+xx]=c;
}

static const unsigned char CALC_FONT[10][7]={
{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E},
{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
};
static const unsigned char CALC_G_P[7]={0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
static const unsigned char CALC_G_M[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
static const unsigned char CALC_G_T[7]={0x00,0x11,0x0A,0x04,0x0A,0x11,0x00};
static const unsigned char CALC_G_D[7]={0x01,0x02,0x04,0x08,0x10,0x00,0x00};
static const unsigned char CALC_G_E[7]={0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
static const unsigned char CALC_G_C[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
static const unsigned char CALC_G_X[7]={0x00,0x11,0x0A,0x04,0x0A,0x11,0x00}; /* use X as multiply */

static const unsigned char *hb_calc_glyph(char c){
    if(c>='0'&&c<='9') return CALC_FONT[c-'0'];
    if(c=='+') return CALC_G_P;
    if(c=='-') return CALC_G_M;
    if(c=='*') return CALC_G_T;
    if(c=='/') return CALC_G_D;
    if(c=='=') return CALC_G_E;
    if(c=='C') return CALC_G_C;
    return 0;
}
static void hb_calc_text(int x,int y,const char *s,int sc,uint32_t col){
    int cx=x;
    for(;*s;s++){
        const unsigned char *g=hb_calc_glyph(*s);
        if(g){ for(int ry=0;ry<7;ry++) for(int rx=0;rx<5;rx++) if(g[ry]&(1<<(4-rx))) hb_calc_fill(cx+rx*sc,y+ry*sc,sc,sc,col); }
        cx+=6*sc;
    }
}
static void hb_calc_i32str(int32_t v, char *o){
    char t[12]; int n=0, neg=0;
    if(v<0){ neg=1; v=-v; }
    if(!v){o[0]='0';o[1]=0;return;}
    while(v>0 && n<11){ t[n++]='0'+(v%10); v/=10; }
    int i=0; if(neg) o[i++]='-';
    for(int j=n-1;j>=0;j--) o[i++]=t[j];
    o[i]=0;
}

static void hb_calc_draw(void){
    hb_calc_fill(0,0,240,240,0xFF202020u);
    hb_calc_fill(8,8,224,50,0xFF000000u);
    char buf[24]; hb_calc_i32str(s_calc_entering ? s_calc_cur : s_calc_acc, buf);
    /* show op indicator */
    if(s_calc_op && s_calc_entering){
        char line[32]; int k=0;
        char ab[16]; hb_calc_i32str(s_calc_acc, ab);
        for(char*p=ab;*p;p++) line[k++]=*p;
        line[k++] = (s_calc_op==1)?'+':(s_calc_op==2)?'-':(s_calc_op==3)?'*':'/';
        line[k]=0;
        hb_calc_text(12,12,line,2,0xFFAAAAAAu);
        hb_calc_text(16,30,buf,3,0xFF00FF00u);
    } else {
        hb_calc_text(16,18,buf,3,0xFF00FF00u);
    }
    const char *keys="789+456-123*C0=/";
    for(int i=0;i<16;i++){
        int col=i&3,row=i>>2; int bx=8+col*57, by=66+row*42;
        hb_calc_fill(bx,by,52,37,0xFF505050u);
        char tmp[2]={keys[i],0};
        hb_calc_text(bx+18,by+10,tmp,2,0xFFFFFFFFu);
    }
}

static void hb_calc_ui_blit(void){
    if(!s_calc_ui_active) return;
    volatile uint32_t *dst=CALC_UI_FB, *src=CALC_UI_BACKUP;
    for(uint32_t i=0;i<CALC_UI_WORDS;i++) dst[i]=src[i];
}

static void hb_calc_apply_op(void){
    int32_t a=s_calc_acc, b=s_calc_cur, r=b;
    if(s_calc_op==1) r=a+b;
    else if(s_calc_op==2) r=a-b;
    else if(s_calc_op==3) r=a*b;
    else if(s_calc_op==4) r=(b!=0)?(a/b):0;
    s_calc_acc=r; s_calc_cur=r;
}

static void hb_calc_press(char k){
    if(k>='0'&&k<='9'){
        int d=k-'0';
        if(s_calc_entering){ s_calc_cur = s_calc_cur*10 + d; }
        else { s_calc_cur = d; s_calc_entering = 1; }
    } else if(k=='C'){
        s_calc_acc=0; s_calc_cur=0; s_calc_op=0; s_calc_entering=1;
    } else if(k=='='){
        if(s_calc_op){ hb_calc_apply_op(); s_calc_op=0; s_calc_entering=0; }
    } else {
        uint8_t op = (k=='+')?1:(k=='-')?2:(k=='*')?3:(k=='/')?4:0;
        if(!op) return;
        if(s_calc_op && s_calc_entering){ hb_calc_apply_op(); }
        else if(s_calc_entering || s_calc_op==0){ s_calc_acc=s_calc_cur; }
        s_calc_op=op; s_calc_entering=0; s_calc_cur=0;
    }
    hb_calc_draw();
    hb_calc_ui_blit();
}

static int hb_calc_touch_read(int *x, int *y, int *down){
    /* Read touch list head at 0x089a5298 (6G). */
    volatile uint32_t *head = (volatile uint32_t *)(uintptr_t)0x089a5298u;
    if(head[5] == 0){ *down=0; return 0; }
    uint32_t end_node = head[4];
    if(end_node < 0x08000000u || end_node >= 0x10000000u){ *down=0; return 0; }
    uint32_t first = *(volatile uint32_t *)(uintptr_t)end_node;
    if(first < 0x08000000u || first >= 0x10000000u){ *down=0; return 0; }
    volatile int32_t *v = (volatile int32_t *)(uintptr_t)(first + 8);
    uint8_t st = *((volatile uint8_t *)(uintptr_t)(first + 8) + 4);
    *x = (int)(int16_t)v[2];
    *y = (int)(int16_t)v[3];
    *down = (st != 1) ? 1 : 0;
    return 1;
}

static void hb_calc_handle_touch(void){
    if(!s_calc_ui_active) return;
    int x=0,y=0,down=0;
    if(!hb_calc_touch_read(&x,&y,&down)) { s_calc_touch_was_down=0; return; }
    if(down){ s_calc_touch_was_down=1; return; }
    if(!s_calc_touch_was_down) return;
    s_calc_touch_was_down=0;
    /* Map tap to button */
    if(y < 66 || y >= 66+4*42) return;
    if(x < 8) return;
    int col = (x - 8) / 57;
    int row = (y - 66) / 42;
    if(col<0||col>3||row<0||row>3) return;
    const char *keys="789+456-123*C0=/";
    char k = keys[row*4+col];
    hb_calc_press(k);
}

static const unsigned char EMBED_CALC[] = {
  0x48,0x52,0x4c,0x31,0x00,0x00,0x00,0x00,0x63,0x02,0x00,0x00,
  0x64,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x04,0x00,0x00,0x00,
  0xf0,0xb5,0x00,0x28,0x13,0xda,0x12,0x18,0x00,0x20,0x00,0x29,
  0x11,0xdb,0xcb,0x18,0xf0,0x2b,0x00,0xdd,0xf0,0x23,0xf0,0x24,
  0xa4,0x00,0xa4,0x46,0x12,0x18,0x99,0x42,0x18,0xda,0x64,0x46,
  0x4c,0x43,0x0c,0x4d,0x06,0x00,0x64,0x19,0x0e,0xe0,0x00,0x29,
  0x01,0xda,0x5b,0x18,0x00,0x21,0x84,0x18,0xf0,0x2c,0xe8,0xdd,
  0xf0,0x22,0x12,0x1a,0xe5,0xe7,0x05,0x9d,0xb7,0x00,0xe7,0x19,
  0x01,0x36,0x3d,0x60,0xb2,0x42,0xf8,0xdc,0x01,0x31,0xe4,0xe7,
  0xf0,0xbd,0xc0,0x46,0x00,0x00,0x42,0x09,0xf0,0xb5,0x1d,0x00,
  0x06,0x23,0x17,0x00,0x1a,0x00,0x6a,0x43,0x89,0xb0,0x04,0x90,
  0x07,0x91,0x05,0x92,0x3b,0x78,0x00,0x2b,0x01,0xd1,0x09,0xb0,
  0xf0,0xbd,0x1a,0x00,0x30,0x3a,0x11,0x06,0x09,0x0e,0x09,0x29,
  0x24,0xd8,0x07,0x23,0x53,0x43,0x20,0x4c,0xe4,0x18,0x07,0x9b,
  0x02,0x93,0xe3,0x1d,0x06,0x93,0x04,0x9b,0x04,0x26,0x03,0x93,
  0x23,0x78,0x01,0x22,0x33,0x41,0x13,0x42,0x07,0xd0,0x0e,0x9b,
  0x02,0x99,0x00,0x93,0x03,0x98,0x2b,0x00,0x2a,0x00,0xff,0xf7,
  0xa5,0xff,0x03,0x9b,0x5b,0x19,0x03,0x93,0x01,0x3e,0xed,0xd2,
  0x02,0x9b,0x01,0x34,0x5b,0x19,0x02,0x93,0x06,0x9b,0xa3,0x42,
  0xe3,0xd1,0x0c,0xe0,0x2b,0x2b,0x11,0xd0,0x2d,0x2b,0x11,0xd0,
  0x2a,0x2b,0x11,0xd0,0x2f,0x2b,0x11,0xd0,0x3d,0x2b,0x11,0xd0,
  0x0a,0x4c,0x43,0x2b,0xd1,0xd0,0x05,0x9a,0x04,0x9b,0x94,0x46,
  0x63,0x44,0x01,0x37,0x04,0x93,0xbb,0xe7,0x06,0x4c,0xc8,0xe7,
  0x06,0x4c,0xc6,0xe7,0x06,0x4c,0xc4,0xe7,0x06,0x4c,0xc2,0xe7,
  0x06,0x4c,0xc0,0xe7,0x1d,0x02,0x00,0x00,0xfa,0x01,0x00,0x00,
  0xf3,0x01,0x00,0x00,0x16,0x02,0x00,0x00,0x0f,0x02,0x00,0x00,
  0x08,0x02,0x00,0x00,0x01,0x02,0x00,0x00,0x24,0x4b,0x25,0x4a,
  0xf0,0xb5,0x85,0xb0,0x1a,0x60,0x24,0x4b,0x00,0x21,0x18,0x60,
  0x23,0x4b,0x08,0x00,0x00,0x93,0xf0,0x23,0x1a,0x00,0xff,0xf7,
  0x5d,0xff,0xff,0x23,0x08,0x21,0x1b,0x06,0x08,0x00,0xe0,0x22,
  0x00,0x93,0x32,0x23,0xff,0xf7,0x54,0xff,0x1c,0x4b,0x1d,0x4a,
  0x00,0x93,0x12,0x21,0x03,0x23,0x10,0x20,0xff,0xf7,0x7a,0xff,
  0x00,0x24,0x03,0x25,0x25,0x40,0x39,0x23,0x6b,0x43,0x2a,0x26,
  0x1d,0x00,0xa3,0x10,0x5e,0x43,0x16,0x4b,0x31,0x00,0x28,0x00,
  0x42,0x31,0x08,0x30,0x34,0x22,0x00,0x93,0x25,0x23,0xff,0xf7,
  0x39,0xff,0x12,0x4b,0x03,0xaa,0x1b,0x5d,0x00,0x27,0x13,0x70,
  0x01,0x23,0x5b,0x42,0x31,0x00,0x28,0x00,0x57,0x70,0x4c,0x31,
  0x00,0x93,0x1a,0x30,0x03,0x33,0x01,0x34,0xff,0xf7,0x56,0xff,
  0x10,0x2c,0xda,0xd1,0x38,0x00,0x05,0xb0,0xf0,0xbd,0xc0,0x46,
  0x00,0x01,0xa0,0x88,0x02,0x00,0xde,0xc0,0x04,0x01,0xa0,0x88,
  0x20,0x20,0x20,0xff,0x00,0xff,0x00,0xff,0xdc,0x01,0x00,0x00,
  0x50,0x50,0x50,0xff,0xe2,0x01,0x00,0x00,0x31,0x32,0x33,0x34,
  0x35,0x00,0x37,0x38,0x39,0x2b,0x34,0x35,0x36,0x2d,0x31,0x32,
  0x33,0x2a,0x43,0x30,0x3d,0x2f,0x00,0x00,0x04,0x04,0x1f,0x04,
  0x04,0x00,0x0e,0x11,0x10,0x10,0x10,0x11,0x0e,0x00,0x00,0x1f,
  0x00,0x1f,0x00,0x00,0x01,0x02,0x04,0x08,0x10,0x00,0x00,0x00,
  0x11,0x0a,0x04,0x0a,0x11,0x00,0x00,0x00,0x00,0x1f,0x00,0x00,
  0x00,0x0e,0x11,0x13,0x15,0x19,0x11,0x0e,0x04,0x0c,0x04,0x04,
  0x04,0x04,0x0e,0x0e,0x11,0x01,0x02,0x04,0x08,0x1f,0x1e,0x01,
  0x01,0x0e,0x01,0x01,0x1e,0x02,0x06,0x0a,0x12,0x1f,0x02,0x02,
  0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e,0x06,0x08,0x10,0x1e,0x11,
  0x11,0x0e,0x1f,0x01,0x02,0x04,0x08,0x08,0x08,0x0e,0x11,0x11,
  0x0e,0x11,0x11,0x0e,0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c,0x00,
};
static const unsigned int EMBED_CALC_LEN = 636;

static void hb_app_launch(void *self, const hb_app_launch_t *L)
{
    if (L && L->app_id != 0x7000u) s_calc_ui_active = 0;
#if !HB_6G_HAVE_SCREEN
    {
        extern void *hb_silver_push_screen_id(void *push_cntlr, long screen_id, long layout_id);
        static const long k_stock[3][2] = {
            {0x0dad0964L, 0x0dad077fL}, /* Wallpaper Grid */
            {0x0dad096aL, 0x0dad0786L}, /* WatchSettings */
            {0x0dad0964L, 0x0dad077fL}, /* Wallpaper Grid */
        };
        void *c = 0;
        int slot = L ? (int)(L - g_launch) : -1;
        hb_trace_log("LAUNCH  ", L ? L->app_id : 0, (uint32_t)slot);
        if (L && L->app_id == 0x7000u) {
            volatile uint32_t *bc = (volatile uint32_t *)(uintptr_t)0x88a00400u;
            bc[0]=0xB0010001u; bc[1]=0x7000u; bc[2]=0; bc[3]=0;
            s_calc_acc=0; s_calc_cur=0; s_calc_op=0; s_calc_entering=1; s_calc_touch_was_down=0;
            hb_calc_draw();
            volatile uint32_t *src=(volatile uint32_t *)(uintptr_t)0x09420000u;
            volatile uint32_t *dst=(volatile uint32_t *)(uintptr_t)0x0bf85280u;
            int touch_down = 0;
            int touch_start_x = 0, touch_start_y = 0;
            int touch_last_x = 0, touch_last_y = 0;
            uint32_t frame = 0;
            while (1) {
                /* blit */
                for (uint32_t i = 0; i < 240u*240u; i++) dst[i] = src[i];

                /* touch read - 6G touch list head at 0x089a5298 */
                int tx=0, ty=0, tdown=0;
                {
                    volatile uint32_t *head = (volatile uint32_t *)(uintptr_t)0x089a5298u;
                    uint32_t h5 = head[5];
                    if (h5 != 0) {
                        uint32_t end_node = head[4];
                        if (end_node >= 0x08000000u && end_node < 0x10000000u) {
                            uint32_t first = *(volatile uint32_t *)(uintptr_t)end_node;
                            if (first >= 0x08000000u && first < 0x10000000u) {
                                volatile int16_t *v16 = (volatile int16_t *)(uintptr_t)(first + 8);
                                uint8_t st = *((volatile uint8_t *)(uintptr_t)(first + 8) + 4);
                                tx = (int)v16[4];
                                ty = (int)v16[5];
                                tdown = (st != 1) ? 1 : 0;
                                if (tx < 0) tx = 0; if (tx > 239) tx = 239;
                                if (ty < 0) ty = 0; if (ty > 239) ty = 239;
                            }
                        }
                    }
                }

                if (tdown && !touch_down) {
                    touch_down = 1;
                    touch_start_x = tx; touch_start_y = ty;
                    touch_last_x = tx; touch_last_y = ty;
                } else if (tdown && touch_down) {
                    touch_last_x = tx; touch_last_y = ty;
                } else if (!tdown && touch_down) {
                    touch_down = 0;
                    int dx = touch_last_x - touch_start_x;
                    int dy = touch_last_y - touch_start_y;
                    /* back swipe: start near left edge, swipe right */
                    if (touch_start_x < 40 && dx > 60 && (dy < 60 && dy > -60)) {
                        bc[4]=0xB001BACEu;
                        return;
                    }
                    /* tap on calc button */
                    if (dx < 20 && dx > -20 && dy < 20 && dy > -20) {
                        int x = touch_last_x, y = touch_last_y;
                        if (y >= 66 && y < 66+4*42 && x >= 8) {
                            int col = (x - 8) / 57;
                            int row = (y - 66) / 42;
                            if (col>=0 && col<4 && row>=0 && row<4) {
                                const char *keys="789+456-123*C0=/";
                                char k = keys[row*4+col];
                                /* inline calc press + redraw */
                                if(k>='0'&&k<='9'){
                                    int d=k-'0';
                                    if(s_calc_entering){ s_calc_cur = s_calc_cur*10 + d; }
                                    else { s_calc_cur = d; s_calc_entering = 1; }
                                } else if(k=='C'){
                                    s_calc_acc=0; s_calc_cur=0; s_calc_op=0; s_calc_entering=1;
                                } else if(k=='='){
                                    if(s_calc_op){ hb_calc_apply_op(); s_calc_op=0; s_calc_entering=0; }
                                } else {
                                    uint8_t op = (k=='+')?1:(k=='-')?2:(k=='*')?3:(k=='/')?4:0;
                                    if(op){
                                        if(s_calc_op && s_calc_entering){ hb_calc_apply_op(); }
                                        else if(s_calc_entering || s_calc_op==0){ s_calc_acc=s_calc_cur; }
                                        s_calc_op=op; s_calc_entering=0; s_calc_cur=0;
                                    }
                                }
                                hb_calc_draw();
                                bc[5] = 0xB001CA1Cu; bc[6] = (uint32_t)(unsigned char)k;
                            }
                        }
                    }
                }

                frame++;
                if ((frame & 0x3Fu) == 0) { bc[7] = 0xB001FEEEu; bc[8] = frame; }
                for (volatile int d = 0; d < 20000; d++) {}
            }
        }
        {
            const void *code = (L && L->code_addr) ? (const void *)(uintptr_t)L->code_addr : 0;
            uint32_t code_len = L ? L->code_len : 0;
            if (code && code_len >= sizeof(uint32_t) * 6) {
                volatile uint32_t *bc = (volatile uint32_t *)(uintptr_t)0x88a00400u;
                bc[0] = 0xB0010001u; bc[1] = L->app_id; bc[2] = (uint32_t)(uintptr_t)code; bc[3] = code_len;
                void *arena = 0;
                void *entry = hb_reloc_load(code, hb6_fixed_alloc, &arena);
                bc[4] = 0xB0010002u; bc[5] = (uint32_t)(uintptr_t)entry; bc[6] = (uint32_t)(uintptr_t)arena;
                hb_trace_log("APPRELOC", (uint32_t)(uintptr_t)entry, (uint32_t)(uintptr_t)arena);
                if (entry) {
                    bc[7] = 0xB0010003u;
                    ((void (*)(void *))entry)(self);
                    bc[8] = 0xB0010004u;
                    hb_trace_log("APPRAN  ", L->app_id, 0);
                    bc[9] = 0xB0010005u;
                    if (L->app_id == 0x7003u) {
                        typedef void *(*str_ctor_t)(void *out, const char *s);
                        typedef void (*str_dtor_t)(void *s);
                        typedef void (*action_t)(void *self, void *str, int a2);
                        char strbuf[16];
                        void *str = ((str_ctor_t)(uintptr_t)0x0817fd6du)(strbuf, "GotoTesting");
                        if (str) {
                            uint32_t obj = *(uint32_t *)self;
                            uint32_t fn = *(uint32_t *)(obj + 0x180u + 0x10u);
                            ((action_t)(uintptr_t)(fn | 1u))(self, str, 0);
                            ((str_dtor_t)(uintptr_t)0x081892c1u)(str);
                        }
                        return;
                    }
                }
            }
        }

        if (L && L->screen_id)
            c = hb_silver_push_screen_id(self, L->screen_id, L->layout_id);
        if (!c && slot >= 0)
            c = hb_silver_push_screen_id(self, k_stock[slot % 3][0], k_stock[slot % 3][1]);
        hb_trace_log("SCRNPUSH", (uint32_t)(uintptr_t)c, L ? L->screen_id : 0);
        return;
    }
#endif
    int slot = (int)(L - g_launch);
    int load_state = 0;
    if (slot < 0 || slot >= g_launch_count)
        return;
    if (s_refreshing) return;
    hb_trace_log("LAUNCH  ", L->app_id, L->app_kind);
    if (s_shared.prepare_unload && !s_shared.prepare_unload()) {
        hb_trace_log("APPBUSY ", L->app_id, 0);
        return; /* Never free audio-owned memory; a later tap retries the launch. */
    }
    s_shared.prepare_unload = 0;
    s_cur_app_kind = L->app_kind;     /* selects the injected view (templ_hook) */
    hb_surface_drain_pending();
    hb_free_app_aux();

    if (L->app_kind == HB_APP_KIND_CUSTOM_SCREEN ||
        L->app_kind == HB_APP_KIND_GL_SURFACE) {
        hb_sled_init();                 /* first launch: before any app code exists */
        hb_unload_other_apps(slot);
        load_state = hb_ensure_app_executable(slot, L);
        if (load_state == 1 && s_any_unloaded)
            hb_icache_sweep();          /* new code may sit where freed code ran */
        if (!load_state) {
            if (slot < 32)
                s_app_fail_mask |= 1u << slot;
            hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, s_app_fail_mask);
            hb_report_launch_memory(L->app_id, HB_LAUNCH_LOAD_FAILED);
            return;
        }
        if (slot < 32)
            s_app_fail_mask &= ~(1u << slot);
        hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, s_app_fail_mask);
        s_cur_exec_load_state = (uint8_t)load_state;
    }

    if (L->app_kind == HB_APP_KIND_GL_SURFACE) {
        /* The GL executable was copied once during registration and is never
         * rewritten or freed during this boot. Its entry resets per-launch state. */
        s_surface_frame = 0;
        s_gl_frame_fn = 0;
        s_surface_arena = s_app_arena[slot];
        s_cur_app_id = L->app_id;
        hb_trace_log("GLAPPBIN", s_app_code_len[slot], (uint32_t)L->app_id);
        if (s_app_entry[slot]) {
            s_gl_frame_fn = (gl_frame_fn_t)(uintptr_t)
                ((hb_surface_entry_t)s_app_entry[slot])(0, 0, FB_W, FB_H, &s_shared);
        }
        hb_trace_log("GLAPPFN ", (uint32_t)(uintptr_t)s_gl_frame_fn, (uint32_t)L->app_id);
        if (s_gl_frame_fn) {
            hb_boot_report(BOOT_REPORT_LAUNCH_OFFSET, 1);
            hb_boot_report(BOOT_REPORT_APP_ID_OFFSET, L->app_id);
            hb_boot_report(BOOT_REPORT_APP_KIND_OFFSET, L->app_kind);
            hb_boot_report(BOOT_REPORT_ENTRY_OFFSET,
                           (uint32_t)(uintptr_t)s_app_entry[slot]);
        }
        hb_report_launch_memory(L->app_id,
            s_gl_frame_fn
                ? (load_state == 1 ? HB_LAUNCH_NEW_STARTED
                                   : HB_LAUNCH_REUSED_STARTED)
                : (load_state == 1 ? HB_LAUNCH_NEW_ENTRY_FAILED
                                   : HB_LAUNCH_REUSED_ENTRY_FAILED));
        s_inject_armed = 1;
        hb_trace_log("PUSHSCR ", (uint32_t)L->screen_id, (uint32_t)L->layout_id);
        hb_silver_push_screen_id(self, L->screen_id, L->layout_id);
        hb_trace_log("PUSHED  ", L->app_id, 0);
        return;
    }

    if (L->app_kind == HB_APP_KIND_CUSTOM_SCREEN) {
        /* Select the executable retained during registration; never reload it
         * into a freed arena. The app entry reinitializes its BSS each launch. */
        s_surface_frame = 0;
        s_surface_arena = s_app_arena[slot];
        s_surface_reloc_entry = s_app_entry[slot];
        s_surface_code_len = s_app_code_len[slot];
        s_surface_code = s_surface_reloc_entry ? 1u : 0u;
        s_cur_app_id = L->app_id;
        hb_trace_log("APPBIN  ", s_surface_code_len, (uint32_t)L->app_id);
        hb_trace_log("APPRELO ", (uint32_t)(uintptr_t)s_surface_reloc_entry,
                     (uint32_t)L->app_id);
        s_gfx_ready = 0;                /* hb_gfx_ensure re-runs the (new) app   */
        s_surface_frame = 0;
        s_inject_armed = 1;            /* arm the custom-draw surface inject */
        hb_trace_log("PUSHSCR ", (uint32_t)L->screen_id, (uint32_t)L->layout_id);
        hb_silver_push_screen_id(self, L->screen_id, L->layout_id);
        hb_trace_log("PUSHED  ", L->app_id, 0);
    } else {
        hb_trace_log("FIREHND ", L->app_id, (uint32_t)L->os_handler);
        hb_silver_fire_handler(self, L->os_handler, (void *)1);
    }
}

static int hb_same_bytes(const void *a, const void *b, uint32_t n)
{
    const uint8_t *p = a, *q = b;
    while (n--) if (*p++ != *q++) return 0;
    return 1;
}

static uint32_t hb_pack_size(const void *pack)
{
    const hb_app_pack_t *h = pack;
    const uint32_t *off = (const uint32_t *)((const uint8_t *)pack + 12u);
    if (!h->count) return 12u;
    const hb_app_bundle_t *last = (const hb_app_bundle_t *)((const uint8_t *)pack + off[h->count - 1u]);
    return off[h->count - 1u] + last->bundle_len;
}

/* Home's model refresh notification runs after USB eject/disconnect. A tap
 * checks again before routing, so a missed notification never exposes stale code.
 * All disk reads finish before Home/resource mutation. Nested callbacks are
 * consumed while refreshing, including callbacks caused by yielding file I/O.
 * Defer while an app is active or audio teardown is busy. Hide removed or
 * incompatible apps through the stock Home model, update labels/icons and drop
 * cached executables. Label nodes and icon extension are reused; retain at most
 * the current and one retired catalog for queued UI teardown. App file changes
 * need no reboot; replacing the resident itself still requires a restart. */
static int hb_refresh_apps(int returning_home)
{
#if (HB_6G_HAVE_RESDB || HB_6G_HAVE_ICONREG || HB_6G_HAVE_SCREEN) && HB_6G_HAVE_FS
    void *next;
    uint32_t i, j, count;
    int changed;
    if (s_refreshing || !s_apps_loaded || !hb_fs_is_dir("/iPod_Control")) return 0;
    if (s_cur_app_id || (s_shared.prepare_unload && !s_shared.prepare_unload())) return 0;
    s_refreshing = 1;
    next = hb_app_catalog_load(APP_DISK_PATH, s_resident_version, s_next_files, hb_trace_log);
    if (!next) { s_refreshing = 0; return 0; }
    count = ((const hb_app_pack_t *)next)->count;
    changed = !s_live_pack || hb_pack_size(next) != hb_pack_size(s_live_pack) ||
        !hb_same_bytes(next, s_live_pack, hb_pack_size(next)) ||
        !hb_same_bytes(s_files, s_next_files, count * sizeof(s_files[0]));
    if (changed || returning_home) {
        int loaded = 0;
        for (i = 0; i < (uint32_t)g_launch_count; i++) if (s_app_arena[i]) loaded = 1;
        if (loaded) {
            hb_sled_init();
            if (!s_sled) { hb_os_free(next); s_refreshing = 0; return 0; }
            hb_surface_drain_pending();
            hb_free_app_aux();
        }
        s_shared.prepare_unload = 0;
        hb_unload_other_apps(-1);
    }
    if (!changed) {
        if (returning_home) {
            hb_silver_icon_refresh();
            hb_silver_home_reload();
        }
        hb_os_free(next); s_refreshing = 0; return 1;
    }
    const uint32_t *off = (const uint32_t *)((const uint8_t *)next + 12u);
    for (i = 0; i < (uint32_t)g_launch_count; i++) {
        for (j = 0; j < count; j++) {
            const hb_app_bundle_t *b = (const hb_app_bundle_t *)((const uint8_t *)next + off[j]);
            const char *a = g_launch[i].sbid, *p = (const char *)b + b->sbid_off;
            while (*a && *a == *p) { a++; p++; }
            if (!*a && !*p) break;
        }
        if (j == count) hb_silver_home_hide_item(g_launch[i].sbid);
    }
    for (i = 0; i < count; i++) s_files[i] = s_next_files[i];
    g_launch_count = hb_app_register_pack(next, hb_os_alloc, hb_trace_log,
        g_launch, HB_MAX_APPS, SILVERDB_OBJ, SILVERDB_NODE,
        /* A changed catalog means new icon bytes: re-publish them (the 6G pin
         * path re-points the entries at fresh copies). An unchanged catalog
         * keeps the icons we already own. */
        (hb_silver_icon_live() && !changed) ? 2 : 1, s_files);
    /* Resource objects now reference next. Retain one previous catalog through
     * the following Home cycle as well, so queued cell teardown can finish. */
    if (s_retired_pack) hb_os_free(s_retired_pack);
    s_retired_pack = s_live_pack;
    s_live_pack = next;
    s_app_fail_mask = 0;
    hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, 0);
    hb_boot_report(BOOT_REPORT_APP_COUNT_OFFSET, (uint32_t)g_launch_count);
    hb_trace_log("APPREF  ", (uint32_t)g_launch_count, 0);
    s_refreshing = 0;
    return 1;
#else
    /* 6G has no FS catalog to refresh; the staged RAM pack is static. */
    (void)returning_home;
    return 1;
#endif
}

/* Let the USB/navigation message finish, including cached-view teardown,
 * before rebuilding Home. A one-shot timer posts back to the Home controller's
 * UI message queue; no UI mutation runs on the timer/USB task. */
static uint8_t s_refresh_timer[128] __attribute__((aligned(8)));
static uint8_t s_refresh_timer_initialized, s_refresh_pending;

static void hb_schedule_app_refresh(void *self)
{
#if HB_6G_HAVE_TIMER
    if (s_refresh_pending) return;
    s_refresh_pending = 1;
    if (!s_refresh_timer_initialized) {
        ((timer_ctor_t)(A_TIMER_CTOR | 1u))(s_refresh_timer, self, 0, 0);
        s_refresh_timer_initialized = 1;
    }
    ((timer_set_t)(A_TIMER_SET | 1u))(s_refresh_timer, (long long)500);
    ((timer1_t)(A_TIMER_START | 1u))(s_refresh_timer);
#else
    /* 6G: A_TIMER_* are still 7G addresses. Stock Home rebuilds itself on USB
     * return through model notifications, and the next ACTION (a tap) runs the
     * same registration anyway, so dropping the deferred refresh is safe. */
    (void)self;
#endif
}

__attribute__((section(".text.hook"), used, noinline))
static int hb_home_message_hook(void *self, void *msg)
{
#if HB_6G_HAVE_TIMER
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == CLTIMERMSG &&
        *(void **)((char *)msg + 8u) == (void *)s_refresh_timer) {
        if (s_refresh_pending) {
            s_refresh_pending = 0;
            hb_refresh_apps(1);
        }
        return 1;
    }
#endif
    return ((msg_fn_t)HB_SILVER_HOME_MESSAGE_ORIG)(self, msg);
}

__attribute__((used, noinline))
static void hb_register_apps_once(void)
{
    if (s_apps_loaded) return;
        hb_trace_log("APPLOAD ", 0, 0);
        s_apps_loaded = 1;
        s_refreshing = 1; /* registration may yield to a nested USB notice */

        /* Read the optional colour override before publishing Home items.
         * hb_silver_home_reload may render disk-backed icons immediately, and
         * those reads share hb_fs's deliberately single-operation cache. */
        int dc_idx = -1;
#if HB_6G_HAVE_FS
        char dc[4] = {0};
        if (hb_fs_read(DEVCOLOR_PATH, dc, sizeof dc - 1) > 0 &&
            dc[0] >= '0' && dc[0] <= '9') {
            dc_idx = dc[0] - '0';
            if (dc[1] >= '0' && dc[1] <= '9')
                dc_idx = dc_idx * 10 + (dc[1] - '0');
        }
#endif

        /* OS-mutating registration (icon table extension, labels, screen, home
         * items) is gated on whether our bitmap-cache entries are already LIVE
         * (hb_silver_icon_live): never extend the cache twice. The untethered
         * loader runs us once per boot, when the cache has just been reset. */
        int reg = !hb_silver_icon_live();
        /* Merge independent disk manifests before the single batched registrar
         * call. No shared catalog rewrite is needed to install a prebuilt app. */
#if HB_6G_HAVE_FS
        const void *pack = hb_app_catalog_load(APP_DISK_PATH, s_resident_version, s_files, hb_trace_log);
        const hb_app_files_t *pack_files = s_files;
#else
        /* No 6G fs API yet: adopt the HBPK pack the host staged in RAM. */
        const void *pack = hb_app_catalog_from_ram((const void *)(uintptr_t)HB_6G_PACK_STAGE,
                                                   HB_6G_PACK_MAX);
        const hb_app_files_t *pack_files = 0;
        if (!pack)
            hb_trace_log("NOPACK  ", HB_6G_PACK_STAGE, 0);
#endif
        s_live_pack = (void *)pack;
        if (pack)
            g_launch_count = hb_app_register_pack(pack,
                                hb_os_alloc,    /* nothrow; every callee NULL-checks */
                                (void (*)(const char *, uint32_t, uint32_t))&hb_trace_log,
                                g_launch, HB_MAX_APPS,
                                SILVERDB_OBJ, SILVERDB_NODE, reg, pack_files);
        hb_trace_log("APPSREG ", (uint32_t)g_launch_count, (uint32_t)reg);
        hb_boot_report(BOOT_REPORT_REGISTER_OFFSET, 1);
        hb_boot_report(BOOT_REPORT_APP_COUNT_OFFSET,
                       (uint32_t)g_launch_count);
        hb_boot_report(BOOT_REPORT_PRELOAD_OFFSET, 0);
        hb_boot_report(BOOT_REPORT_FAILMASK_OFFSET, 0);
        hb_boot_report(BOOT_REPORT_HEAP_BOOT_FREE_OFFSET,
                       hb_os_heap_free());
        hb_boot_report(BOOT_REPORT_HEAP_BOOT_LARGEST_OFFSET,
                       hb_os_heap_largest());

        /* Optional device-colour override: /Library/devcolor holds an index
         * (0 = Space Gray .. 11). RAM only, re-applied each boot; delete the file
         * to go back to the factory colour. */
        if (dc_idx >= 0 && dc_idx < hb_devcolor_count())
            hb_devcolor_set(dc_idx);
        if (dc_idx >= 0)
            hb_trace_log("DEVCOLOR", (uint32_t)dc_idx,
                         (uint32_t)hb_devcolor_get());
        s_refreshing = 0;
}

/* RAW-MESSAGE slot (+0x188): taps arrive here. Translate the message EXACTLY
 * once; if it's one of our custom items ("sbitem.hb.<folder>.clicked"), route it
 * and consume; otherwise the helper dispatches it directly (no re-forward,
 * which would translate the same message twice). */
__attribute__((section(".text.hook"), used, noinline))
static int rawmsg_hook(void *self, void *msg)
{
    /* calc blit disabled - scanout writes from rawmsg hook were unstable on 6G */
#if !HB_SILVER_HAVE_MSG_TRANSLATE
    /* 6G: the translator is not derived yet, so nothing can be claimed. The
     * stock handler IS this slot's original owner and carries taps, scroll and
     * swipe, so forward the untouched message to it. On the USB-return model
     * notification (type 30, sub == HB_SILVER_HOME_REFRESH_NOTICE) kick the
     * one-time pack registration before forwarding, so the raw-msg hook is a
     * working boot-time loader without waiting for a Main action. */
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == 30u) {
        const uint32_t *payload = *(const uint32_t **)((char *)msg + 8u);
        uint32_t sub = payload ? payload[1] : 0u;
        if (sub == HB_SILVER_HOME_REFRESH_NOTICE)
            hb_register_apps_once();
    }
    return ((msg_fn_t)HB_SILVER_HOME_RAWMSG_ORIG)(self, msg);
#else
    char ev[64];
    int refresh_home = 0;
    /* Snapshot before forwarding: stock handlers can release message payloads.
     * USB return rebuilds Home via model notifications, not a Main action. */
    if (msg && *(uint32_t *)((char *)msg + MSG_FTYPE_OFF) == 30u) {
        const uint32_t *payload = *(const uint32_t **)((char *)msg + 8u);
        refresh_home = payload && payload[1] == HB_SILVER_HOME_REFRESH_NOTICE;
    }
    int r = hb_silver_rawmsg(self, msg, "sbitem.hb.", ".clicked", ev, sizeof ev);
    if (r == HB_SILVER_RAWMSG_CLAIMED) {
        if (!hb_refresh_apps(0)) return 1;
        /* ev = "sbitem.<sbid>.clicked"; sbid ("hb.<folder>") begins after "sbitem."
         * (7 chars) and runs to ".clicked". Match it against the registry by sbid
         * STRING (never a numeric index) — an app keeps its identity + home-screen
         * position as others are added/removed. The '.' guard after the sbid
         * prevents a prefix collision (hb.pong vs hb.pong2). */
        const char *sb = ev + 7;
        int k;
        for (k = 0; k < g_launch_count; k++) {
            const char *a = g_launch[k].sbid, *p = sb;
            while (*a && *a == *p) { a++; p++; }
            if (*a == 0 && *p == '.') {       /* full sbid matched, then ".clicked" */
                hb_trace_log("HBTAP   ", (uint32_t)k, g_launch[k].app_id);
                hb_app_launch(self, &g_launch[k]);
                break;
            }
        }
        return 1;                            /* our app handled the tap */
    }
    /* Queue after stock notification handling; cached native views may still
     * be completing the USB transition when this inner handler returns. */
    if (refresh_home) hb_schedule_app_refresh(self);
    return r;
#endif
}

/* ACTION slot: setup runs here, in the proven-stable dispatch context. */
__attribute__((section(".text.hook"), used, noinline))
static int action_hook(void *self, const char *name, void *msg)
{
    /* (2) Once per boot: build every forwarding trampoline (in our .bss) from
     * the verified 39A10023 stock prologue, then point the firmware entry at our
     * hook. Always from the stock bytes, so a firmware entry a previous boot
     * left patched in DRAM is simply overwritten. */
    if (!s_hooks_patched) {
        s_hooks_patched = 1;
#if HB_6G_HAVE_RESDB || HB_6G_HAVE_ICONREG || HB_6G_HAVE_SCREENSHOT || HB_6G_HAVE_DTTS || HB_6G_HAVE_BATT || HB_6G_HAVE_RECLIST || HB_6G_HAVE_RESDB_TOUCH_ENABLED   /* 6G: no-op until analogs are found */
#if HB_6G_HAVE_COMPAT_FIXES
        int bt_fix = hb_bluetooth_fix();
        int dock_fix = hb_dock_fix();
        hb_trace_log("BTFIX   ", (uint32_t)bt_fix, 0);
        hb_trace_log("DOCKFIX ", (uint32_t)dock_fix, 0);
        hb_boot_report(0x154u, (uint32_t)bt_fix);
        hb_boot_report(0x158u, (uint32_t)dock_fix);
#endif
#if HB_6G_HAVE_RESDB
        hb_silver_patch_function_stock(ADDR_GETRESOURCE, (void *)&getres_hook,
                                       s_getres_tramp,
                                       GETRES_STOCK, sizeof GETRES_STOCK);
        hb_trace_log("GRPATCH ", *(uint32_t *)(uintptr_t)ADDR_GETRESOURCE, 0);
#endif
#if HB_6G_HAVE_RESDB_TOUCH_ENABLED
        hb_silver_patch_function_stock(ADDR_POSTTOUCH, (void *)&hb_posttouch_hook,
                                       s_posttouch_tramp,
                                       POSTTOUCH_STOCK, sizeof POSTTOUCH_STOCK);
        hb_trace_log("PTPATCH ", *(uint32_t *)(uintptr_t)ADDR_POSTTOUCH, 0);
#endif
#if HB_6G_HAVE_SCREENSHOT
        hb_silver_repoint_function(A_HOME_TRIPLE, (void *)&hb_home_triple_hook);
        hb_trace_log("SHOTPCH ", *(uint32_t *)(uintptr_t)A_HOME_TRIPLE, 0);
#endif
#if HB_6G_HAVE_DTTS
        for (unsigned i = 0; i < sizeof DTTS_RELOCATED; i++)
            s_dtts_tramp[i] = DTTS_RELOCATED[i];
        *(uint32_t *)(s_dtts_tramp + 16) = *(const uint32_t *)DTTS_LITERAL;
        hb_silver_repoint_function_abs((uint32_t)(uintptr_t)(s_dtts_tramp + 8),
                                       (void *)(uintptr_t)(A_DTTS + 8));
        hb_icache_invalidate((uint32_t)(uintptr_t)s_dtts_tramp, 20);
        hb_silver_repoint_function_abs(A_DTTS, (void *)&hb_dtts_hook);
        hb_trace_log("DTTSPCH ", *(uint32_t *)(uintptr_t)A_DTTS, 0);
#endif
#if HB_6G_HAVE_BATT
        hb_silver_patch_function_abs_stock(A_BATT_LEVEL, (void *)&hb_batt_level_hook,
                                           s_batt_level_tramp,
                                           BATT_LEVEL_STOCK, sizeof BATT_LEVEL_STOCK);
        hb_silver_patch_function_abs_stock(A_BATT_STATUS, (void *)&hb_batt_status_hook,
                                           s_batt_status_tramp,
                                           BATT_STATUS_STOCK, sizeof BATT_STATUS_STOCK);
        hb_trace_log("BATTPCH ", *(uint32_t *)(uintptr_t)A_BATT_LEVEL,
                                 *(uint32_t *)(uintptr_t)A_BATT_STATUS);
#endif
#if HB_REC_INTERCEPT
        hb_rec_install();       /* singleton-controller message handler filter for the capture timer */
#endif

        /* File I/O yields to other tasks, so it must not run until the firmware
         * entries above point at this image. */
        save_last_trace();
#endif
    }

    /* (3) Once per boot: register every app from the on-disk .app PACK. The pack
     * is read into an exact-size heap block that stays allocated (the icon bitmaps
     * it contains become bitmap-cache entries). The registrar does the batched
     * icon cache-table extension, adds the home items, and fills g_launch[]. */
#if HB_6G_HAVE_RESDB || HB_6G_HAVE_ICONREG || HB_6G_HAVE_SCREEN   /* 6G: skip until analogs found */
    hb_register_apps_once();
    if (name) {
#else
    if (name) {
#endif
        const char *p = name, *want = "HandleGotoMainScreen";
        while (*want && *want == *p) { want++; p++; }
        if (!*want && !*p) hb_schedule_app_refresh(self);
    }
    if (name) {
        const char *p = name, *want = "NanoAppsInitialize";
        while (*want && *want == *p) { want++; p++; }
        if (!*want && !*p) return 1;
    }
    return ((dispatch_t)HB_SILVER_HOME_DISPATCH_ORIG)(self, name, msg);
}

/* Entry, called once per boot by the heap bootstrap after it has loaded,
 * rebased and zeroed this image. Installs the home-controller hooks; the
 * bootstrap checks they point into this allocation before handing over. */
/* The 7G boot stub zeroes .bss before calling us, but a bare SCSI push (the 6G
 * bring-up path) calls payload_entry with whatever the target block happened to
 * hold. A garbage static is not cosmetic: hb_heap's `s_inited` would make the
 * arena skip its own initialisation and hand out a wild free-list pointer, and
 * the resident's saved-state flags would skip required setup.
 *
 * Decide from the OS vtable, not from our own memory: a reboot restores the
 * stock handlers, so "the vtable slots already point at this image's hooks"
 * proves this exact image ran earlier in THIS boot (a no-reboot re-push at the
 * same address), where live state — icon registry, trace ring, shared block —
 * must be kept. Any other case zeroes the whole .bss first. */
static int hb_hooks_are_ours(void)
{
    uint32_t raw = *(volatile uint32_t *)(uintptr_t)
                       (HB_SILVER_HOME_VTABLE + HB_SILVER_HOME_RAWMSG_SLOT);
    uint32_t act = *(volatile uint32_t *)(uintptr_t)
                       (HB_SILVER_HOME_VTABLE + HB_SILVER_HOME_DISPATCH_SLOT);
    return raw == (((uint32_t)(uintptr_t)&rawmsg_hook) | 1u)
        && act == (((uint32_t)(uintptr_t)&action_hook) | 1u);
}

static void hb_bss_init_once(void)
{
    extern unsigned int __bss_start__[], __bss_end__[];

    if (hb_hooks_are_ours())
        return;
    for (unsigned int *p = __bss_start__; p < __bss_end__; p++)
        *p = 0;
}

/* Forward decl for the full entry (called by boot stub with args). */
__attribute__((used, noinline))
void payload_entry_full(void *image_base, uint32_t image_span, uint32_t resident_version);

/* SCSI tethered deploy entry: called with no args via SCSI op 3.
 * Sets up the correct image_base/image_span for the staged resident.
 * This IS the payload_entry symbol (linker ENTRY point). */
__attribute__((section(".text.entry"), used, noinline))
void payload_entry(void)
{
    /* Tethered deploy stages resident at 0x093c1000 (cached) / 0x893c1000 (uncached).
     * text=6560, bss=10984, total span ≈ 17544 (0x4488). Use 0x5000 for safety. */
    payload_entry_full((void *)0x093c1000u, 0x5000u, 0x20261127u);
}

/* Real implementation (called by boot stub with args). NOT in .text.entry. */
__attribute__((used, noinline))
void payload_entry_full(void *image_base, uint32_t image_span, uint32_t resident_version)
{
    const void *prev;
    uint32_t seq;
    int same_boot;

    hb_bss_init_once();
    s_resident_version = resident_version;

    hb_boot_report(BOOT_REPORT_RESIDENT_OFFSET, 1);
    hb_boot_report(0x15cu, resident_version);
    hb_boot_report(0x160u, HB_APP_MANIFEST_ABI);
    hb_boot_report(0x16cu, 0x4c495645u); /* LIVE: app-only installs need no restart */
    s_shared.magic   = HB_SHARED_MAGIC;
    s_shared.version = HB_SHARED_VERSION;
    s_shared.trace   = hb_trace_log;
    s_shared.screenshot_mode = 1;      /* default Screenshot; the app sets mode 0/1/2 */
    hb_shared = &s_shared;

    /* Find the previous boot's ring (DRAM survives a panic reboot) before our
     * own ring is stamped; action_hook writes the copy to disk. */
    /* The prior-ring scan covers ordinary heap, including the address where
     * this image may have just landed. Exclude this allocator-owned block so
     * code/data bytes can never be misidentified as a surviving old ring. */
    if ((uintptr_t)image_base > (uintptr_t)&payload_entry ||
        image_span > 0x100000u ||
        (uintptr_t)&payload_entry - (uintptr_t)image_base >= image_span) {
        image_base = 0;
        image_span = 0;
    }
    prev = hb_trace_find_previous(&seq, image_base, image_span);
    if (prev) {
        const uint32_t *src = (const uint32_t *)prev;
        for (uint32_t i = 0; i < HB_TRACE_BYTES / 4u; i++)
            s_prev_ring[i] = src[i];
        s_prev_found = 1;
    }
    hb_trace_attach(s_trace_ring, seq + 1u);
    hb_boot_report(0x150u, (uint32_t)(uintptr_t)s_trace_ring);
    hb_trace_log("RESENTRY", (uint32_t)(uintptr_t)&payload_entry, seq + 1u);
    hb_trace_log("PREVRING", (uint32_t)(uintptr_t)prev, seq);

    hb_silver_rawmsg_trace = hb_trace_log;

    /* Our bitmap-cache entries can only be live if this image ran before in
     * this boot (not expected: the loader runs us once). If the cache was reset
     * by a reboot, clear any stale resolver pointer; registration re-installs it. */
#if HB_6G_HAVE_ICONREG
    same_boot = hb_silver_icon_live();
    hb_trace_log("BOOTLIVE", (uint32_t)same_boot, 0);
    if (same_boot)
        hb_silver_icon_rearm();
    else
        hb_silver_icon_reset_resolver();
#else
    (void)same_boot;
#endif
    /* Zeroed, heap-owned timer state never refers to an OS timer from a previous boot. */

    hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE, HB_SILVER_HOME_MESSAGE_SLOT, (void *)&hb_home_message_hook);
    uint32_t p1 = hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE,
                                        HB_SILVER_HOME_RAWMSG_SLOT, (void *)&rawmsg_hook);
    uint32_t p2 = hb_silver_uitask_hook(HB_SILVER_HOME_VTABLE,
                                        HB_SILVER_HOME_DISPATCH_SLOT, (void *)&action_hook);
    /* Hook the template view's layer-creation hook slot (forwards to the
     * hardcoded original). */
#if HB_6G_HAVE_TEMPLATE_HOOK
    uint32_t p3 = hb_silver_uitask_hook(TEMPLATE_VTABLE, TEMPLATE_LAYERS_SLOT,
                                        (void *)&templ_hook);
#else
    uint32_t p3 = 0;
#endif
    hb_trace_log("ARMED   ", p1, p2);
    hb_trace_log("ARMEDCML", p3, 0);

#if HB_REC_INTERCEPT
    hb_rec_install();
#endif
}

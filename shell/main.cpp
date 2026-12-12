/* psp2xmb.suprx (under *main): the XMB home screen, inside SceShell.
 *
 * 0.2: loads our RCO as a paf plugin, opens the XMB page (category bar for
 * now) and hides SceShell's bubble layer. Wave, status bar, Quick Menu,
 * LiveAreas and the PS button stay SceShell's own.
 *
 * Bootstrap as in PSVshellPlus / Vita JP Overlay: SceShell calls
 * sceAVConfigRegisterCallback late in startup, when paf is fully running;
 * our RCO is loaded from that call. All UI work runs on paf's main thread
 * (MainThreadCallList).
 *
 * SceShell home screen (from xmbprobe, FW 3.65):
 *   topmenu_plugin page 5E9535B3 ... Group 18411BF4
 *     ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚ÂÃƒÆ’Ã¢â‚¬Â¦ÃƒÂ¢Ã¢â€šÂ¬Ã…â€œ Group CBD8EDA5  bubble pages    <- hidden
 *     ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚ÂÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â Group 39BDA15F  page dots       <- hidden
 */
#include <limits> /* before paf.h: its vector uses numeric_limits */
/* paf keeps the surface pools private; we only read them. */
#define private public
#define protected public
#include <paf.h>
#undef private
#undef protected
#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>
#include <psp2/touch.h>
#include <stdarg.h>

#include "png.h"

using namespace paf;

#define RCO_PATH "ur0:data/psp2xmb/psp2xmb.rco"
/* Icons of a PSP theme, if the user put them here (file names as the theme's
 * own extracted textures, e.g. tex_game.32bit.png). Never shipped with
 * psp2xmb: the user's own files. */
#define THEME_DIR "ux0:data/psp2xmb/theme/"
#define THEME_DIR_UR0 "ur0:data/psp2xmb/theme/"
#define LOG_PATH "ur0:data/psp2xmb/psp2xmb.log"
#define LOG_PATH_OLD "ur0:data/psp2xmb/psp2xmb.old.log"
#define GUARD_PATH "ux0:data/psp2xmb.boot"

#define HASH_HOME_PAGE 0x5E9535B3u
#define HASH_BUBBLES 0xCBD8EDA5u
#define HASH_PAGE_DOTS 0x39BDA15Fu
#define HASH_HOME_SCROLLER 0x9CC405A3u

/* paf text info classes have virtual destructors whose deleting variants
 * reference sized delete; no C++ runtime is linked. */
void operator delete(void *p, unsigned int) { sce_paf_free(p); }

/* ---------- log ---------- */

static ui::Widget *s_statusbar; /* SceShell's status bar page (indicator_plugin) */
static int s_input_owned;

/* Log lines go to ur0:data/psp2xmb/psp2xmb.log, next to the RCO. Until the
 * log thread runs (after `theme done`) each line is written at once, so a
 * boot crash still leaves its trail. After that, lines collect in a 4 KB
 * heap buffer and the log thread writes them once a second: no file I/O on
 * paf's main thread. */
#define LOG_RING 4096
static char *s_log_buf[2]; /* [0] filling, [1] being written */
static volatile int s_log_len, s_log_lock, s_log_dropped;
/* release default (user): after boot only lines that report a problem are
 * kept; XMB Settings > Display > Debug log: On keeps everything */
static int s_log_verbose;
static int log_important(const char *l) {
    static const char *const k[] = {"fail", "error", "crash", "cannot", "missing", "not loaded", "disabled",
                                    "X gate", "####", "boot:", "crash", " 0x8", "dropped", "custom category", "store row", "ps: switcher", "ps: store", "folder crumb", "focus: home", "triangle menu", "status bar: taps", "oled:", "launch:", "focus: LiveArea", "pool:", "cards:", "icon style", "not converted yet", "own shape", "ps1:", "icons:", "cache:", "apps:", "names.txt:", "stack:", "mem:"};
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++)
        if (sceClibStrstr(l, k[i])) return 1;
    return 0;
}

static void log_write(const char *buf, int n) {
    SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, buf, n);
        sceIoClose(fd);
    }
}
/* each boot starts a new log; the last one stays as psp2xmb.old.log, so a
 * session that crashed and rebooted the Vita is still there to attach */
extern "C" void xs_log_new_session(void) {
    sceIoRemove(LOG_PATH_OLD);
    sceIoRename(LOG_PATH, LOG_PATH_OLD);
}

extern "C" void xs_log(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = sceClibVsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    if (!s_log_buf[0]) { /* boot: everything, so a boot crash leaves its trail */
        log_write(line, n);
        return;
    }
    line[n] = 0;
    if (!s_log_verbose && !log_important(line)) return;
    while (__sync_lock_test_and_set(&s_log_lock, 1)) sceKernelDelayThread(50);
    if (s_log_len + n <= LOG_RING) sceClibMemcpy(s_log_buf[0] + s_log_len, line, n), s_log_len += n;
    else s_log_dropped++;
    __sync_lock_release(&s_log_lock);
}

static int log_thread(SceSize, void *) {
    for (;;) {
        sceKernelDelayThread(1000 * 1000);
        while (__sync_lock_test_and_set(&s_log_lock, 1)) sceKernelDelayThread(50);
        char *full = s_log_buf[0];
        int n = s_log_len, dropped = s_log_dropped;
        s_log_buf[0] = s_log_buf[1], s_log_buf[1] = full;
        s_log_len = 0, s_log_dropped = 0;
        __sync_lock_release(&s_log_lock);
        if (n) log_write(full, n);
        if (dropped) {
            char note[48];
            int k = sceClibSnprintf(note, sizeof note, "log: %d lines dropped\n", dropped);
            log_write(note, k);
        }
    }
    return 0;
}

static SceUID s_tid_log = -1, s_tid_pf = -1; /* phase 1: stack use line */
static void start_log_thread(void) {
    char *a = (char *)sce_paf_malloc(LOG_RING), *b = (char *)sce_paf_malloc(LOG_RING);
    SceUID t = a && b ? sceKernelCreateThread("psp2xmb_log", log_thread, 0xA0, 0x2000, 0, 0, NULL) : -1;
    s_tid_log = t;
    if (t < 0) {
        if (a) sce_paf_free(a);
        if (b) sce_paf_free(b);
        xs_log("log thread: not started 0x%08X (writing directly)", t);
        return;
    }
    s_log_buf[1] = b;
    s_log_buf[0] = a; /* last: xs_log switches to the buffer from here on */
    sceKernelStartThread(t, 0, NULL);
    xs_log("log thread: started (1 s flush), %s", s_log_verbose ? "debug log on" : "quiet: problems only (Debug log: Off)");
}

/* Boot trail: each step is appended to the boot guard file. If the Vita
 * crashes, the next boot renames it to ux0:data/psp2xmb.crash.txt, and its
 * last line is the step that crashed. */
extern "C" void xs_stage(const char *step) {
    SceUID fd = sceIoOpen(GUARD_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) return;
    int n = 0;
    while (step[n]) n++;
    sceIoWrite(fd, step, n);
    sceIoWrite(fd, "\n", 1);
    sceIoClose(fd);
}

/* ---------- state ---------- */

static Plugin *s_plugin;
static ui::Scene *s_page;
#define NCAT_FIXED 8 /* Settings Photo Music Video Game Network Utilities Emulators
                      (indices stay put: categories.txt stores them) */
#define NCAT 12 /* + 4 custom category slots (8..11), stored as '0' + index */
static ui::Widget *s_cat[NCAT];
static intrusive_ptr<graph::Surface> *s_cat_lo; /* the rco's 64 px category textures, NCAT_FIXED of them (cat_hd_update) */
static ui::Text *s_label;
static ui::Widget *volatile s_home; /* SceShell's home scene */
static int s_bubbles_hidden;
static int s_selected = 4; /* Game */

static const wchar_t *const k_cat_names[NCAT_FIXED] = {L"Settings", L"Photo", L"Music", L"Video", L"Game", L"Network", L"Utilities", L"Emulators"};
/* categories the user hid (XMB Settings); Settings and Game always stay */
static char s_cat_hidden[NCAT];
/* custom categories (XMB Settings > Custom categories): slots 8..11, there
 * while named. Names on the paf heap (allocated on first use); the icon is a
 * built-in category's texture */
#define UCATS (NCAT - NCAT_FIXED)
#define UCAT_NAME 21
static char (*s_ucat_name)[UCAT_NAME];
static uint8_t s_ucat_icon[UCATS] = {4, 4, 4, 4};
static int cat_exists(int c) {
    return c >= 0 && c < NCAT && (c < NCAT_FIXED || (s_ucat_name && s_ucat_name[c - NCAT_FIXED][0]));
}
static int cat_off(int c) { return s_cat_hidden[c] || !cat_exists(c); } /* not on the bar */
/* XMB Settings > Select button: NULL = Arrange categories (as before), "-" =
 * off, else the title ID it starts. Paf heap, allocated when first set */
static char *s_select_act;
static int ucat_alloc(void) {
    if (!s_ucat_name && (s_ucat_name = (char (*)[UCAT_NAME])sce_paf_malloc(UCATS * UCAT_NAME)) != NULL)
        sce_paf_memset(s_ucat_name, 0, UCATS * UCAT_NAME);
    return s_ucat_name != NULL;
}
static int s_start_cat = -1; /* XMB Settings "Start in": -1 the last used category, else that category */
static int s_sort_az;      /* XMB Settings "Sort": 0 recently played first, 1 A-Z */
static int s_vol_level = 2; /* XMB Settings "Sound volume": 0 low, 1 mid, 2 high */
static int s_bat_on = 1;   /* XMB Settings "Battery %" next to the clock */
static int s_clock_force;  /* redraw the clock line now */
static int s_idle_opt = 1; /* XMB Settings "Idle dim": index into k_idle_s */
static int s_la_skip; /* XMB Settings > Display > X button (user): 1 = X starts games and apps directly, no LiveArea */
static int s_icon_card = 1; /* XMB Settings > Display > Icon style (user): 1 = XMB Style (default): every app an 80x45 card; 0 = Vita Style, exactly as main */
static int s_oled; /* XMB Settings > Display > OLED care (user, PCH-1000 burn-in): clock drifts and fades, Idle dim never Off */
static const int k_idle_s[5] = {0, 30, 60, 300, 600};
static const char *const k_idle_name[5] = {"Off", "30 seconds", "1 minute", "5 minutes", "10 minutes"};

/* confirm / back follow the system setting (Japan: Circle confirms) */
extern "C" int sceRegMgrGetKeyInt(const char *category, const char *name, int *buf);
static unsigned s_btn_ok = SCE_CTRL_CROSS, s_btn_back = SCE_CTRL_CIRCLE;
static void read_button_assign(void) {
    int v = 1;
    if (sceRegMgrGetKeyInt("/CONFIG/SYSTEM", "button_assign", &v) < 0) v = 1;
    s_btn_ok = v == 0 ? SCE_CTRL_CIRCLE : SCE_CTRL_CROSS;
    s_btn_back = v == 0 ? SCE_CTRL_CROSS : SCE_CTRL_CIRCLE;
}
/* position on the bar, counting only shown categories */
/* the user's category order (XMB Settings > Arrange categories): rank =
 * place on the bar, saved as "order 01234567" */
static uint8_t s_cat_rank[NCAT] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static int cat_vpos(int c) {
    int v = 0;
    for (int i = 0; i < NCAT; i++) v += i != c && !cat_off(i) && s_cat_rank[i] < s_cat_rank[c];
    return v;
}
static int cat_at_rank(int r) {
    for (int i = 0; i < NCAT; i++)
        if (s_cat_rank[i] == r) return i;
    return -1;
}
/* the next shown category left (-1) or right (+1) of c on the bar, or -1 */
static int cat_next(int c, int step) {
    for (int r = s_cat_rank[c] + step; r >= 0 && r < NCAT; r += step) {
        int n = cat_at_rank(r);
        if (n >= 0 && !cat_off(n)) return n;
    }
    return -1;
}
static int s_arrange; /* 0 off, 1 choosing, 2 carrying the selected category */
static float s_cat_slide[NCAT]; /* swap animation: offset in bar steps, eased to 0 */
static uint64_t s_swap_t;
static void arrange_begin(void);
static void w_cat_ascii(wchar_t *d, int n, const char *a);
static const char *const k_cat_names_a[NCAT_FIXED] = {"Settings", "Photo", "Music", "Video", "Game", "Network", "Utilities", "Emulators"};
static const char *cat_name(int c) { return c >= 0 && c < NCAT_FIXED ? k_cat_names_a[c] : cat_exists(c) ? s_ucat_name[c - NCAT_FIXED] : "?"; }

/* XMB geometry from the PS3's own (firmware / RPCS3-measured values, as
 * collected by xmb-web), 1920x1080 scaled to 960x544, in paf coordinates
 * (centre origin, y up): x' = x/2 - 480, y' = 272 - y * 544/1080. */
#define PS3_X(x) ((x) * 0.5f - 480.0f)
#define PS3_Y(y) (272.0f - (y) * (544.0f / 1080.0f))
#define SEL_X PS3_X(566.0f)            /* CAT_X / ITEM_ICON_X */
#define BAR_Y PS3_Y(300.0f)            /* inactive icon centre: bar at ~28% from the top */
#define BAR_Y_ACTIVE PS3_Y(290.0f)     /* active icon 10 px higher */
#define STEP_X (203.0f * 0.5f)         /* CAT_SPACING */
/* label ~15 px under the active icon's edge: the PS3's icon art has more
 * padding than ours, so its 342 sat on top of our icon */
#define CAT_LABEL_Y (BAR_Y_ACTIVE - 48.0f - 12.0f) /* between the category icon and the selected item's icon */
#define CAT_ICON_PX 96.0f              /* our category plane; the selected one gets the 96 px PS3 icon (cat_hd_update) */
#define CAT_SCALE_ACTIVE (96.0f / CAT_ICON_PX)   /* p31 user: 76 too small, "see less on the screen" */
#define CAT_SCALE_INACTIVE (66.0f / CAT_ICON_PX) /* was 53 */
#define CAT_ANIM_MS 250
#define ITEM_ANIM_MS 200

/* ---------- SceShell widget search ---------- */

static ui::Widget *find_hash(ui::Widget *w, uint32_t hash, int depth) {
    if (!w || depth > 16) return NULL;
    if (w->GetName().GetIDHash() == hash) return w;
    int n = w->GetChildrenNum();
    for (int i = 0; i < n; i++) {
        ui::Widget *r = find_hash(w->GetChild(i), hash, depth + 1);
        if (r) return r;
    }
    return NULL;
}

/* Transient scratch on paf's heap, freed when it goes out of scope. File
 * parsing used ~120 KB of static buffers that stayed in SceShell for good,
 * next to every running game. */
struct Scratch {
    char *p;
    int n;
    explicit Scratch(int size) : p((char *)sce_paf_malloc(size)), n(p ? size : 0) {}
    ~Scratch() {
        if (p) sce_paf_free(p);
    }
};

/* whole small file into s (NUL-terminated); bytes read, or <= 0 */
static int read_file(const char *path, Scratch &s) {
    if (!s.p) return -1;
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return fd;
    int n = sceIoRead(fd, s.p, s.n - 1);
    sceIoClose(fd);
    if (n < 0) n = 0;
    s.p[n] = 0;
    return n;
}

static void write_file(const char *path, const char *buf, int len) {
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) {
        xs_log("cannot write %s 0x%08X", path, fd);
        return;
    }
    sceIoWrite(fd, buf, len);
    sceIoClose(fd);
}

/* ---------- per frame, on paf's main thread ---------- */

static float fabs_(float v) { return v < 0 ? -v : v; }
/* nearest whole pixel (no libm): text between pixels renders blurred */
static float snapf(float v) { return (float)(int)(v + (v >= 0 ? 0.5f : -0.5f)); }

/* ---------- PS3 motion: time-based critically damped spring (no overshoot) ----------
 * A new target keeps the current velocity, so a held D-pad glides instead of
 * restarting a slide on every step. Stepped from now_us(), so the speed does not
 * depend on the frame rate. */
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }
struct Anim {
    float pos, vel, to;
    uint64_t t;
    float w; /* stiffness, 1/s: ~99% of the way after 6500/w ms */
};
/* e^-y for y >= 0 without libm: 1/(1+y+y²/2+y³/6), < 0.2% off for y <= 0.5 */
static float exp_neg(float y) { return 1.0f / (1.0f + y + y * y * 0.5f + y * y * y * (1.0f / 6.0f)); }
static float anim_val(Anim *a) {
    uint64_t now = now_us();
    if (a->w <= 0 || !a->t) return a->t = now, a->pos;
    uint64_t dus = now - a->t;
    a->t = now;
    if (dus > 100000) { /* hidden for a while (game, overlay): just arrive */
        a->pos = a->to, a->vel = 0;
        return a->pos;
    }
    float dt = dus * 1e-6f;
    while (dt > 0) { /* closed-form step, sliced so exp_neg stays accurate */
        float h = dt > 0.016f ? 0.016f : dt;
        dt -= h;
        float x = a->pos - a->to, e = exp_neg(a->w * h), k = (a->vel + a->w * x) * h;
        a->pos = a->to + (x + k) * e;
        a->vel = (a->vel - a->w * k) * e;
    }
    if (fabs_(a->pos - a->to) < 0.0005f && fabs_(a->vel) < 0.01f) a->pos = a->to, a->vel = 0;
    return a->pos;
}
static void anim_go(Anim *a, float to, int ms) {
    anim_val(a); /* bring pos/vel up to now; velocity carries over */
    a->to = to;
    a->w = 6500.0f / (float)(ms > 0 ? ms : 1); /* 99% there after ms, like the old ease-out */
}
/* a nudge that springs back to where it is (list ends) */
static void anim_kick(Anim *a, float dv, int ms) {
    anim_val(a);
    if (a->w <= 0) a->w = 6500.0f / (float)ms;
    a->pos += dv;
}
static void anim_snap(Anim *a, float v) {
    a->pos = a->to = v;
    a->vel = 0;
    a->t = now_us();
}
static Anim s_cat_anim = {4.0f, 0.0f, 4.0f, 0, 0.0f}, s_item_anim;
static Anim s_fold_anim; /* 0 = category list, 1 = a folder open */
#define FOLD_ANIM_MS 250
/* C2: 0..1 while the Options panel is open: dims the background and fades
 * everything but the selected item, category and the panel itself */
static float s_dim;
static int s_opt_open; /* the Options / XMB Settings panel is up */
#define DIM_FADE 0.65f /* unselected icons/text keep 35% of their alpha at full dim */

/* ---------- Game: installed apps (ux0:app) ---------- */

#define MAX_APPS 448 /* p28: 160 ROMs filled the old 256 with ~46 apps; +~105 KB paf heap (App ~550 B) */
#define ITEM_SLOTS 9 /* 1 above the bar, the selected one, 7 below */
#define ITEMS_ABOVE 1 /* a 2nd one would sit under the Vita's status bar */
struct App {
    char id[10];
    char cat;     /* XMB category it is listed under */
    char system;  /* from vs0:app (system app) */
    char user_cat; /* category the user moved it to, or -1 */
    char hidden;   /* hidden by the user (Options > Hide) */
    char icon_failed, bg_failed, card_failed; /* don't retry images that won't load */
    wchar_t stitle[64]; /* short title: the bubble's label */
    char version[8];    /* APP_VER */
    int played;         /* order of last use (higher = more recent), 0 = never */
    int pdate;          /* day of last use, yyyymmdd (0 = unknown) */
    wchar_t title[64];
};
static App *s_apps;
static int s_app_count;
static int s_app_cap; /* phase 1: s_apps holds this many (what was found + room), not always MAX_APPS (448 x 284 B = 124 KB) */
/* ROMs from ux0:roms (XMB Settings > ROMs, off by default): system 3 entries
 * in Emulators, started in RetroArch (RETROVITA) with the core picked by the
 * ROM's folder or extension. Paths kept apart: s_rom_path[s_rom_of[app]] */
#define MAX_ROMS 360 /* p28: the user's 5 console folders ran past 160 (GBA, scanned last, got none) */
static int s_roms_on;
static int s_roms_rescan; /* ROMs toggled: lists again on leaving XMB Settings */
#define ROM_PATH 160 /* "ux0:/roms/Nintendo - Game Boy Advance/<No-Intro name>.zip" */
static char (*s_rom_path)[ROM_PATH];
static short s_rom_core[MAX_ROMS];
static short s_rom_of[MAX_APPS];
static int s_item; /* selected position in the current category's list */
static short *s_list[NCAT];    /* per category: app indices, sorted by title */
static int s_list_n[NCAT];
static int s_item_cat[NCAT];   /* remembered selection per category */
static int s_lists_gen;        /* bumped whenever the lists are rebuilt */
/* ---------- custom folders ----------
 * Folder k (slot 0..15) has id k+1; id 0 = in no folder. Kept in state.txt
 * by title ID, so they survive reboots and reinstalls. 784 bytes resident.
 * s_folder_id is indexed like s_apps: anything that rebuilds s_apps must
 * call load_state() again (it reads the assignments by title ID). */
#define MAX_FOLDERS 16
#define FOLDER_NAME 32
static uint8_t s_folder_id[MAX_APPS];
static uint8_t s_folder_cat[MAX_FOLDERS];
static char s_folder_name[MAX_FOLDERS][FOLDER_NAME]; /* "" = slot unused */

#define FOLDER_CFG (MAX_FOLDERS + 1) /* XMB Settings, open in place */
static int folder_exists(int id) { return id == FOLDER_CFG || (id >= 1 && id <= MAX_FOLDERS && s_folder_name[id - 1][0]); }

/* list entries >= MAX_APPS are folders: ENTRY_FOLDER(id) */
#define ENTRY_FOLDER(id) (MAX_APPS + (id))
/* Step 7: XMB Settings opens in place like a folder; its rows are entries */
#define ENTRY_CFG(r) (MAX_APPS + 64 + (r))
static int s_cfg_group = -1; /* XMB Settings group open in place, -1: the top level */
static int cfg_top_rows(short *out);
static int cfg_group_rows(int g, short *out);
static int s_icon_restart; /* back to PS3 from the theme folder: shown after a restart */
static int s_icon_set; /* XMB Settings > Theme > Icons: 0 the built-in PS3 icons (rco), 1 the theme folder's files */
static void load_theme_icons(void);
static void cat_hd_update(void);
static int s_sub_off; /* user: no "Last played / Version" line under the selected item */
#define CFG_ROWS 25 /* + Icon style (24) */ /* + X button (23) */ /* + OLED care (22) */ /* + Debug log (21) */ /* + Icons (theme folder / PS3) */ /* Start in, Wave colour, 6 categories, Hidden apps, Sounds, Sort, Volume, Battery, Idle dim, Arrange, ROMs, Custom categories, Select button, Wave on/off, Game info line */
#define ROM_CONSOLES 30 /* k_cores; new consoles only ever go at the end (settings save "emu <index>") */
#define EMU_LEN 24 /* "@mednafen_pce_fast" (Emu4Vita++ core) + NUL */
/* with ROMs shown, one "<console> emulator" row per console follows */
static int cfg_rows(void);
static void emu_line(int c, wchar_t *line);
static void emu_pick_open(int c);
static void ucat_panel_open(int sel_cat);
static int ucat_app_at(int r);
static int ucat_app_count(void);
static void name_cat_begin(int c);
static void ucat_tex(int c);
static void ucat_delete(int c);
static int s_cfg_dirty; /* a setting changed: rebind the rows' text */
static int s_open_folder;      /* folder shown instead of the category list, 0 = none */
static int s_folder_ret;       /* category list position to return to */
static short *s_flist;         /* the open folder's apps (heap, like s_list) */
static int s_flist_n;
static ui::Text *s_items[ITEM_SLOTS];
static ui::Widget *s_item_icons[ITEM_SLOTS];
static ui::Widget *s_glow; /* soft glow behind the selected icon (RCO xmb_focus_glow) */
static ui::Text *s_sub, *s_empty; /* PS3 grey line under the selected item; empty-list message */
static float s_item_scroll;

/* UTF-8 to UTF-16 (BMP only, which covers app titles) */
static void utf8_to_w(const char *in, int in_len, wchar_t *out, int out_size) {
    int o = 0;
    for (int i = 0; i < in_len && in[i] && o < out_size - 1;) {
        unsigned c = (unsigned char)in[i];
        unsigned w;
        int n;
        if (c < 0x80) w = c, n = 1;
        else if ((c & 0xE0) == 0xC0) w = c & 0x1F, n = 2;
        else if ((c & 0xF0) == 0xE0) w = c & 0x0F, n = 3;
        else w = '?', n = (c & 0xF8) == 0xF0 ? 4 : 1;
        for (int k = 1; k < n && n < 4; k++) w = (w << 6) | ((unsigned char)in[i + k] & 0x3F);
        i += n;
        if (w == '\n' || w == '\r') w = ' ';
        out[o++] = (wchar_t)w;
    }
    out[o] = 0;
}

/* A param.sfo text field. Adrenaline bubbles store theirs as UTF-16LE: read
 * as UTF-8 they stopped at the first character ("T", "G"...). A UTF-8 title
 * never has a 0 as its second byte unless it is one character long. */
static void sfo_text(const char *in, int in_len, wchar_t *out, int out_size) {
    if (in_len >= 2 && in[0] && !in[1]) {
        int o = 0;
        for (int i = 0; i + 1 < in_len && o < out_size - 1; i += 2) {
            wchar_t w = (wchar_t)((unsigned char)in[i] | (unsigned char)in[i + 1] << 8);
            if (!w) break;
            if (w == '\n' || w == '\r') w = ' ';
            out[o++] = w;
        }
        out[o] = 0;
        return;
    }
    utf8_to_w(in, in_len, out, out_size);
}

/* TITLE (and STITLE) from a param.sfo */
static char *s_sfo_version; /* where sfo_title puts APP_VER, if set */
static int sfo_title(const char *path, wchar_t *title, int size, wchar_t *stitle, Scratch &sbuf) {
    char *buf = sbuf.p;
    int n = read_file(path, sbuf);
    if (n < 20 || sceClibMemcmp(buf, "\0PSF", 4) != 0) return 0;
    uint32_t keys = *(uint32_t *)(buf + 8), data = *(uint32_t *)(buf + 12), count = *(uint32_t *)(buf + 16);
    int found = 0;
    for (uint32_t i = 0; i < count && 20 + i * 16 + 16 <= (uint32_t)n; i++) {
        const char *e = buf + 20 + i * 16;
        uint16_t key_off = *(const uint16_t *)e;
        uint32_t len = *(const uint32_t *)(e + 4), max_len = *(const uint32_t *)(e + 8), data_off = *(const uint32_t *)(e + 12);
        if (keys + key_off + 6 > (uint32_t)n || data + data_off + len > (uint32_t)n) continue;
        /* text fields: read up to max_len (some ABM bubbles store a UTF-16
         * title with a too-short len: "Dr. Slump" showed as "D"); the text
         * stops at its 0 anyway */
        uint32_t tlen = max_len > len && data + data_off + max_len <= (uint32_t)n ? max_len : len;
        if (sceClibStrcmp(buf + keys + key_off, "APP_VER") == 0 && s_sfo_version) {
            int k = 0;
            for (; k < 7 && k < (int)len && buf[data + data_off + k]; k++) s_sfo_version[k] = buf[data + data_off + k];
            s_sfo_version[k] = 0;
        }
        if (sceClibStrcmp(buf + keys + key_off, "STITLE") == 0 && stitle)
            sfo_text(buf + data + data_off, (int)tlen, stitle, 64);
        if (sceClibStrcmp(buf + keys + key_off, "TITLE") == 0) {
            sfo_text(buf + data + data_off, (int)tlen, title, size);
            found = 1;
            if (title[0] && !title[1]) { /* one character: log the raw bytes */
                const unsigned char *d = (const unsigned char *)buf + data + data_off;
                xs_log("sfo %s: 1-char title, len %u max %u bytes %02X %02X %02X %02X %02X %02X", path, len, max_len, d[0], d[1],
                       d[2], d[3], d[4], d[5]);
            }
        }
    }
    return found;
}

static int wless(const wchar_t *a, const wchar_t *b) {
    for (;; a++, b++) {
        wchar_t x = *a >= 'a' && *a <= 'z' ? *a - 32 : *a;
        wchar_t y = *b >= 'a' && *b <= 'z' ? *b - 32 : *b;
        if (x != y || !x) return x < y;
    }
}

/* case-insensitive "contains" on a title */
static int wcontains(const wchar_t *s, const char *needle) {
    for (; *s; s++) {
        int i = 0;
        while (needle[i]) {
            wchar_t c = s[i];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (c != (wchar_t)needle[i]) break;
            i++;
        }
        if (!needle[i]) return 1;
    }
    return 0;
}

/* vs0:app holds ~56 entries, most of them system services with a title.
 * Only the apps that have a bubble on a stock Vita are listed. */
static int system_listed(const char *id, const wchar_t *t) {
    /* background parts whose names match a real app's (from apps.txt on a 3.65 Vita) */
    static const char *const junk[] = {"NPXS10023" /* PhotoExport */,        "NPXS10024" /* NearAutoPositioning */,
                                       "NPXS10025" /* NearAutoCheckin */,    "NPXS10032" /* NearUtilBG */,
                                       "NPXS10035" /* Store (inGame) */,     "NPXS10073" /* Email BG */,
                                       "NPXS10092" /* Calendar BG */,        "NPXS10101" /* BG Copy Result Browser */, NULL};
    for (int i = 0; junk[i]; i++)
        if (!sceClibStrncmp(id, junk[i], 9)) return 0;
    static const char *const k[] = {"settings", "content manager", "photo", "camera", "music", "video", "browser",
                                    "store", "party", "message", "near", "friends", "trophies", "calendar", "email",
                                    "welcome park", "ps4 link", "remote play", NULL};
    for (int i = 0; k[i]; i++)
        if (wcontains(t, k[i])) return 1;
    return 0;
}

static int wequal_ci(const wchar_t *a, const wchar_t *b) {
    for (;; a++, b++) {
        wchar_t x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

/* XMB category of a system app, from its (English) name */
static int system_cat(const wchar_t *t) {
    if (wcontains(t, "troph")) return 4; /* Trophy Collection: Game, on top (PS3) */
    if (wcontains(t, "settings") || wcontains(t, "content manager") || wcontains(t, "parental")) return 0;
    if (wcontains(t, "photo") || wcontains(t, "camera")) return 1;
    if (wcontains(t, "music")) return 2;
    if (wcontains(t, "video") || wcontains(t, "tv") || wcontains(t, "movie")) return 3;
    return 5; /* store, browser, friends, messages...: Network, as on the PS3 */
}

static int s_ux0_dirs; /* folders in ux0:app at the last scan */

static int count_dirs(const char *base) {
    SceUID d = sceIoDopen(base);
    if (d < 0) return -1;
    SceIoDirent e;
    int n = 0;
    for (;;) {
        sce_paf_memset(&e, 0, sizeof e);
        if (sceIoDread(d, &e) <= 0) break;
        if (SCE_S_ISDIR(e.d_stat.st_mode)) n++;
    }
    sceIoDclose(d);
    return n;
}

/* where an installed app goes by default (the user's Move to wins): emulators
 * and utilities by name or title ID, everything else Game */
#define CAT_UTILITIES 6
#define CAT_EMULATORS 7
static int homebrew_cat(const char *id, const wchar_t *t) {
    static const char *const emu[] = {"retroarch", "adrenaline", "mgba", "gpsp", "ppsspp", "daedalus", "emu", "snes",
                                      "pcsx", "fceu", "gambatte", "yabause", "scummvm", "mame", "fba", "neogeo",
                                      "dosbox", "retroflow", "gb vita", "vitagb", NULL};
    static const char *const util[] = {"vitashell", "autoplugin", "pkgj", "neovitadb", "yamt", "shell", "ftp",
                                       "downloader", "manager", "plugin", "tool", "installer", "backup", "checkpoint",
                                       "savemgr", "account", "browser", "explorer", NULL};
    if (!sceClibStrncmp(id, "RETROVITA", 9) || !sceClibStrncmp(id, "PSPEMUCFW", 9) || !sceClibStrncmp(id, "RETROLNCR", 9))
        return CAT_EMULATORS;
    for (int i = 0; emu[i]; i++)
        if (wcontains(t, emu[i])) return CAT_EMULATORS;
    for (int i = 0; util[i]; i++)
        if (wcontains(t, util[i])) return CAT_UTILITIES;
    static const char *const music[] = {"music", "mp3", "audio", "radio", "spotify", "podcast", NULL};
    static const char *const video[] = {"iptv", "video", "movie", "player", "tube", "stream", "kodi", "anime", "netflix", "twitch", NULL};
    for (int i = 0; music[i]; i++)
        if (wcontains(t, music[i])) return 2;
    for (int i = 0; video[i]; i++)
        if (wcontains(t, video[i])) return 3;
    return 4; /* Game */
}

static void scan_dir(const char *base, int system, Scratch &sfo) {
    SceUID d = sceIoDopen(base);
    if (d < 0) {
        xs_log("apps: cannot open %s 0x%08X", base, d);
        return;
    }
    SceIoDirent e;
    int added = 0;
    while (s_app_count < s_app_cap) {
        sce_paf_memset(&e, 0, sizeof e);
        if (sceIoDread(d, &e) <= 0) break;
        if (!SCE_S_ISDIR(e.d_stat.st_mode) || sceClibStrnlen(e.d_name, 256) != 9) {
            /* not a title-ID folder: log it, a missing app is usually here */
            if (!system) xs_log("apps: skipped %s/%s (%s)", base, e.d_name, SCE_S_ISDIR(e.d_stat.st_mode) ? "name not 9 chars" : "not a folder");
            continue;
        }
        App *a = &s_apps[s_app_count];
        sce_paf_memset(a, 0, sizeof *a);
        sceClibMemcpy(a->id, e.d_name, 9);
        char path[64];
        sceClibSnprintf(path, sizeof path, "%s/%s/sce_sys/param.sfo", base, a->id);
        s_sfo_version = a->version;
        int got = sfo_title(path, a->title, 64, a->stitle, sfo);
        s_sfo_version = NULL;
        if (!got) {
            if (system) continue; /* background services have no title: not apps */
            utf8_to_w(a->id, 9, a->title, 64);
        }
        if (system) {
            if (!system_listed(a->id, a->title)) continue;
            /* several system entries share a name (Settings, Music...): keep one */
            int dup = 0;
            for (int j = 0; j < s_app_count && !dup; j++)
                if (s_apps[j].system && wequal_ci(s_apps[j].title, a->title)) dup = 1;
            if (dup) continue;
        }
        a->system = (char)system;
        a->user_cat = -1;
        a->cat = (char)(system ? system_cat(a->title) : homebrew_cat(a->id, a->title));
        s_app_count++;
        added++;
    }
    sceIoDclose(d);
    xs_log("apps: %d in %s", added, base);
}

/* ---------- the user's own placement: ux0:data/psp2xmb/categories.txt ---------- */
/* one line per moved app: "<TITLEID> <category 0-7>", or "<TITLEID> h" for hidden */

#define CATS_PATH "ux0:data/psp2xmb/categories.txt"

static void load_user_cats(void) {
    Scratch s(16384);
    char *buf = s.p;
    if (read_file(CATS_PATH, s) <= 0) return;
    int applied = 0;
    for (char *l = buf; *l;) {
        char *e = l;
        while (*e && *e != '\n') e++;
        if (e - l >= 11 && l[9] == ' ' && ((l[10] >= '0' && l[10] < '0' + NCAT) || l[10] == 'h'))
            for (int i = 0; i < s_app_count; i++)
                if (sceClibMemcmp(s_apps[i].id, l, 9) == 0) {
                    if (l[10] == 'h') {
                        s_apps[i].hidden = 1;
                    } else if (cat_exists(l[10] - '0')) { /* a deleted custom category: default place */
                        s_apps[i].user_cat = (char)(l[10] - '0');
                        s_apps[i].cat = s_apps[i].user_cat;
                    }
                    applied++;
                    break;
                }
        l = *e ? e + 1 : e;
    }
    xs_log("categories.txt: %d apps placed", applied);
}

/* user: own names, ux0:data/psp2xmb/names.txt, one line per app:
 * "<TITLEID>=<name>" (UTF-8, e.g. PSPEMU007=Policenauts). Read with
 * categories.txt in the same scan; apps.bin keeps the real titles. */
#define NAMES_PATH "ux0:data/psp2xmb/names.txt"
static void load_names(void) {
    Scratch s(8192);
    if (!s.p || read_file(NAMES_PATH, s) <= 0) return;
    int applied = 0;
    for (char *l = s.p; *l;) {
        char *e = l;
        while (*e && *e != '\n') e++;
        char *end = e;
        while (end > l && (end[-1] == '\r' || end[-1] == ' ')) end--;
        if (end - l >= 11 && l[9] == '=')
            for (int i = 0; i < s_app_count; i++)
                if (s_apps[i].system != 3 && sceClibMemcmp(s_apps[i].id, l, 9) == 0) {
                    utf8_to_w(l + 10, (int)(end - l - 10), s_apps[i].title, 64);
                    applied++;
                    break;
                }
        l = *e ? e + 1 : e;
    }
    xs_log("names.txt: %d apps renamed", applied);
}

/* writes every moved app; lines for apps not installed right now are kept */
static void save_user_cats(void) {
    Scratch so(16384), sout(16384);
    if (!so.p || !sout.p) return;
    char *old = so.p, *out = sout.p;
    int on = 0;
    if (read_file(CATS_PATH, so) < 0) old[0] = 0;
    for (char *l = old; *l;) {
        char *e = l;
        while (*e && *e != '\n') e++;
        int installed = 0;
        for (int i = 0; i < s_app_count && e - l >= 9; i++)
            if (sceClibMemcmp(s_apps[i].id, l, 9) == 0) installed = 1;
        if (!installed && e - l >= 11 && on + (e - l) + 2 < sout.n) {
            sceClibMemcpy(out + on, l, e - l);
            on += (int)(e - l);
            out[on++] = '\n';
        }
        l = *e ? e + 1 : e;
    }
    for (int i = 0; i < s_app_count; i++) {
        if (s_apps[i].system == 2) continue;
        if (s_apps[i].user_cat >= 0 && on + 14 < sout.n)
            on += sceClibSnprintf(out + on, sout.n - on, "%s %c\n", s_apps[i].id, (char)('0' + s_apps[i].user_cat)); /* one char: 10, 11 too */
        if (s_apps[i].hidden && on + 14 < sout.n) on += sceClibSnprintf(out + on, sout.n - on, "%s h\n", s_apps[i].id);
    }
    sceIoMkdir("ux0:data/psp2xmb", 0777);
    write_file(CATS_PATH, out, on);
}

/* ---------- last played: ux0:data/psp2xmb/played.txt, "<TITLEID> <order>" ---------- */

#define PLAYED_PATH "ux0:data/psp2xmb/played.txt"
static int s_played_max;

static void load_played(void) {
    Scratch s(16384);
    char *buf = s.p;
    if (read_file(PLAYED_PATH, s) <= 0) return;
    for (char *l = buf; *l;) {
        char *e = l;
        while (*e && *e != '\n') e++;
        if (e - l >= 11 && l[9] == ' ') {
            int v = 0, d = 0;
            char *c = l + 10;
            for (; c < e && *c >= '0' && *c <= '9'; c++) v = v * 10 + (*c - '0');
            if (c < e && *c == ' ') /* third field: yyyymmdd */
                for (c++; c < e && *c >= '0' && *c <= '9'; c++) d = d * 10 + (*c - '0');
            for (int i = 0; i < s_app_count; i++)
                if (sceClibMemcmp(s_apps[i].id, l, 9) == 0) s_apps[i].played = v, s_apps[i].pdate = d;
            if (v > s_played_max) s_played_max = v;
        }
        l = *e ? e + 1 : e;
    }
}

static void save_played(void) {
    Scratch s(16384);
    if (!s.p) return;
    int on = 0;
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].played > 0 && on + 34 < s.n)
            on += sceClibSnprintf(s.p + on, s.n - on, "%s %d %d\n", s_apps[i].id, s_apps[i].played, s_apps[i].pdate);
    write_file(PLAYED_PATH, s.p, on);
}

/* the suspended app, listed first in its category (-1: none) */
static int s_running_app = -1;
/* list order: most recently used first, then by title */
static int app_before(int a, int b) {
    if ((s_apps[a].system == 2) != (s_apps[b].system == 2)) return s_apps[a].system == 2; /* XMB Settings on top */
    int ta = s_apps[a].system == 1 && wcontains(s_apps[a].title, "troph"), tb = s_apps[b].system == 1 && wcontains(s_apps[b].title, "troph");
    if (ta != tb) return ta; /* Trophy Collection always first, as on the PS3 */
    if ((a == s_running_app) != (b == s_running_app)) return a == s_running_app;
    if (!s_sort_az && s_apps[a].played != s_apps[b].played) return s_apps[a].played > s_apps[b].played;
    return wless(s_apps[a].title, s_apps[b].title);
}

/* ux0:data/psp2xmb/apps.txt: every app found, to vet the lists:
 * "<TITLEID> <category> <u|s> <title>" (u = ux0:app, s = system) */
void w_copy(wchar_t *d, int n, const wchar_t *a);
static void dump_apps(void) {
    Scratch s(32768);
    if (!s.p) return;
    int on = 0;
    for (int i = 0; i < s_app_count && on < s.n - 120; i++) {
        const App *a = &s_apps[i];
        if (a->system == 2) continue;
        char t[64];
        int k = 0;
        for (; a->title[k] && k < 63; k++) t[k] = a->title[k] < 128 ? (char)a->title[k] : '?';
        t[k] = 0;
        on += sceClibSnprintf(s.p + on, s.n - on, "%s %-9s %s %s%s\n", a->id, cat_name(a->cat),
                              a->system ? "s" : "u", t, a->hidden ? "  (hidden)" : "");
    }
    write_file("ux0:data/psp2xmb/apps.txt", s.p, on);
}

/* per-category lists: last played first, then by title */
static void rebuild_flist(void) {
    s_flist_n = 0;
    if (!s_open_folder) return;
    if (!s_flist) s_flist = (short *)sce_paf_malloc(sizeof(short) * MAX_APPS);
    if (!s_flist) return;
    if (s_open_folder == FOLDER_CFG) {
        short rows[48];
        int n = s_cfg_group < 0 ? cfg_top_rows(rows) : cfg_group_rows(s_cfg_group, rows);
        for (int r = 0; r < n; r++) s_flist[s_flist_n++] = (short)ENTRY_CFG(rows[r]);
        return;
    }
    for (int i = 0; i < s_app_count; i++) {
        if (s_folder_id[i] != s_open_folder || s_apps[i].hidden) continue;
        int j = s_flist_n++;
        while (j > 0 && app_before(i, s_flist[j - 1])) {
            s_flist[j] = s_flist[j - 1];
            j--;
        }
        s_flist[j] = (short)i;
    }
}

static void build_lists(void) {
    for (int c = 0; c < NCAT; c++) {
        if (!s_list[c] && cat_exists(c)) s_list[c] = (short *)sce_paf_malloc(sizeof(short) * (MAX_APPS + MAX_FOLDERS));
        s_list_n[c] = 0;
    }
    for (int i = 0; i < s_app_count; i++) {
        int c = s_apps[i].cat;
        if (c < 0 || c >= NCAT || !s_list[c] || s_apps[i].hidden) continue;
        if (folder_exists(s_folder_id[i])) continue; /* listed inside its folder */
        int j = s_list_n[c]++;
        while (j > 0 && app_before(i, s_list[c][j - 1])) {
            s_list[c][j] = s_list[c][j - 1];
            j--;
        }
        s_list[c][j] = (short)i;
    }
    /* folders first, in slot order */
    for (int c = 0; c < NCAT; c++) {
        if (!s_list[c]) continue;
        int nf = 0;
        for (int k = 0; k < MAX_FOLDERS; k++) nf += s_folder_name[k][0] && s_folder_cat[k] == c;
        if (!nf) continue;
        for (int j = s_list_n[c] - 1; j >= 0; j--) s_list[c][j + nf] = s_list[c][j];
        int f = 0;
        for (int k = 0; k < MAX_FOLDERS; k++)
            if (s_folder_name[k][0] && s_folder_cat[k] == c) s_list[c][f++] = (short)ENTRY_FOLDER(k + 1);
        s_list_n[c] += nf;
    }
    rebuild_flist();
    s_lists_gen++;
    for (int c = 0; c < NCAT; c++) {
        if (s_item_cat[c] >= s_list_n[c]) s_item_cat[c] = s_list_n[c] ? s_list_n[c] - 1 : 0;
    }
}

/* RetroArch Vita cores, by folder name or file extension */
/* cores: candidates in order, the first one in ux0:app/RETROVITA is used.
 * ids: standalone emulators' title IDs and how they take a ROM, from
 * RetroFlow's launchers (psgm:play?titleid=<id>&param=<rom>). Folder names
 * are RetroArch / No-Intro / RetroFlow ones ("Sega - Dreamcast"); the
 * longest keyword in the folder name wins. */
struct RomCore { const char *name; const char *cores; const char *words; const char *apps; /* standalone emulators: title words */ const char *ids; };
static const RomCore k_cores[] = {
    {"NES", "fceumm nestopia quicknes", "nes fc famicom nintendonintendoentertainment nintendoentertainmentsystem .nes .fds .unf", "nes", ""},
    {"SNES", "snes9x2005 snes9x2010 snes9x2002 snes9x", "snes sfc superfamicom supernintendo .smc .sfc .swc .fig", "snes9x snes", ""},
    {"Game Boy", "gambatte mgba tgbdual", "gb gbc gameboy gameboycolor .gb .gbc .dmg", "gambatte", ""},
    {"Game Boy Advance", "mgba gpsp vba_next", "gba advance gameboyadvance .gba", "mgba gpsp", ""},
    {"Mega Drive", "genesis_plus_gx picodrive", "genesis megadrive md sega .md .gen .smd", "picodrive genesis", ""},
    {"PlayStation", "pcsx_rearmed", "psx ps1 playstation .cue .pbp .chd .m3u", "pcsx", ""},
    {"PC Engine", "mednafen_pce_fast mednafen_supergrafx", "pce pcengine turbografx tg16 supergrafx .pce .sgx", "pce", ""},
    {"Neo Geo Pocket", "mednafen_ngp", "ngp ngpc neogeopocket .ngp .ngc", "ngp", ""},
    {"WonderSwan", "mednafen_wswan", "wonderswan ws wsc .ws .wsc", "wonderswan", ""},
    {"Atari 2600", "stella2014 stella", "atari2600 a2600 2600 .a26", "stella", ""},
    {"Arcade", "fbalpha2012 fbneo mame2003_plus mame2003 mame2000 fbalpha", "arcade fba fbneo mame cps1 cps2 cps3 .zip", "mame fba fbneo", ""},
    {"Nintendo 64", "parallel_n64 mupen64plus_next mupen64plus", "n64 nintendo64 .n64 .z64 .v64", "daedalus mupen", "DEDALOX64"},
    /* added from p28: one row each in ROMs & Emulators once their folder has ROMs */
    {"Dreamcast", "", "dreamcast dc .cdi .gdi", "flycast reicast", "FLYCASTDC"},
    {"Nintendo DS", "", "nds nintendods .nds", "dsvita drastic", "DSVITA000"},
    {"Master System", "smsplus genesis_plus_gx picodrive", "mastersystem sms markiii .sms", "", ""},
    {"Game Gear", "smsplus genesis_plus_gx", "gamegear gg .gg", "", ""},
    {"Sega CD", "genesis_plus_gx picodrive", "segacd megacd", "", ""},
    {"32X", "picodrive", "32x sega32x .32x", "", ""},
    {"Atari Lynx", "handy mednafen_lynx", "lynx atarilynx .lnx", "", ""},
    {"Atari 7800", "prosystem", "atari7800 7800 .a78", "", ""},
    {"Atari 5200", "atari800", "atari5200 5200 .a52", "", ""},
    {"MSX", "fmsx bluemsx", "msx msx2 .mx1 .mx2", "", ""},
    {"ColecoVision", "bluemsx", "colecovision coleco .col", "", ""},
    {"Commodore 64", "vice_x64 vice", "commodore64 c64 .d64 .t64 .prg", "", ""},
    {"Amiga", "puae uae4arm", "amiga commodoreamiga .adf", "", ""},
    {"ZX Spectrum", "fuse", "zxspectrum spectrum .tzx", "", ""},
    {"DOS", "dosbox_pure", "dos msdos dosbox", "", ""},
    {"Vectrex", "vecx", "vectrex .vec", "", ""},
    {"Neo Geo", "fbalpha2012_neogeo fbneo", "neogeo", "", ""},
    {"Nintendo 3DS", "", "3ds nintendo3ds .3ds .cci", "azahar citra", "AZAHARPSV"},
};
/* Emu4Vita++ (EMU4VPLUS) cores, as RetroFlow names them without "eboot_" */
static const char k_emu4_cores[] = " atari800 bluemsx chimerasnes dosbox_pure fba_lite fbalpha2012 fbneo fceumm fmsx fuse gambatte genesis_plus_gx gpsp handy mame2000 mame2003 mame2003_plus mednafen_lynx mednafen_ngp mednafen_pce_fast mednafen_supafaust mednafen_supergrafx mednafen_wswan mgba nestopia pcsx_rearmed picodrive prosystem snes9x snes9x2005_plus stella2014 tgbdual uae4arm vba_next vecx vice ";
static int s_rom_seen[ROM_CONSOLES]; /* ROMs found per console this scan (Off ones too): which rows Settings shows */
/* the user's emulator per console (XMB Settings): "" = the first RetroArch
 * core found, "core" = that RetroArch core, "#TITLEID" = a standalone app
 * (started with psgm:play?titleid=<id>&param=<rom>). Saved as "emu <c> <x>" */
static char s_emu[ROM_CONSOLES][EMU_LEN];
static void lower_copy_w(char *d, int n, const wchar_t *s);
/* the choices for console c: installed cores, then installed apps whose
 * title has one of the console's words (mGBA, DaedalusX64...) */
static int app_installed(const char *id) {
    for (int i = 0; i < s_app_count; i++)
        if (!s_apps[i].system && !sceClibStrncmp(s_apps[i].id, id, 9)) return i;
    return -1;
}
static int emu_options(int c, char out[][EMU_LEN], int max) {
    int n = 0;
    for (const char *p = k_cores[c].cores; *p && n < max;) {
        const char *e = p;
        while (*e && *e != ' ') e++;
        char path[80];
        sceClibSnprintf(path, sizeof path, "ux0:app/RETROVITA/%.*s_libretro.self", (int)(e - p), p);
        SceIoStat st;
        if (sceIoGetstat(path, &st) >= 0) sceClibSnprintf(out[n++], EMU_LEN, "%.*s", (int)(e - p), p);
        p = *e ? e + 1 : e;
    }
    /* known standalone emulators by title ID (RetroFlow's list) */
    for (const char *p = k_cores[c].ids; *p && n < max;) {
        const char *e = p;
        while (*e && *e != ' ') e++;
        char id[10];
        sceClibSnprintf(id, sizeof id, "%.*s", (int)(e - p), p);
        if (app_installed(id) >= 0) sceClibSnprintf(out[n++], EMU_LEN, "#%s", id);
        p = *e ? e + 1 : e;
    }
    /* p30: apps matched by their title (mGBA MGBA00001, MGBAVitaEX) opened
     * without the game - only title IDs known to take &param= are offered */
    /* Emu4Vita++: the console's cores it has (RetroFlow's &core=&rom= launch) */
    if (app_installed("EMU4VPLUS") >= 0)
        for (const char *p = k_cores[c].cores; *p && n < max;) {
            const char *e = p;
            while (*e && *e != ' ') e++;
            char k[EMU_LEN + 2];
            sceClibSnprintf(k, sizeof k, " %.*s ", (int)(e - p), p);
            if ((int)(e - p) < EMU_LEN - 1 && sceClibStrstr(k_emu4_cores, k))
                sceClibSnprintf(out[n++], EMU_LEN, "@%.*s", (int)(e - p), p);
            p = *e ? e + 1 : e;
        }
    return n;
}
/* Show / Hide Categories: every category but Settings and Game (always on the bar) */
static int showhide_cat(int r) {
    for (int c = 1; c < NCAT; c++)
        if (c != 4 && cat_exists(c) && r-- == 0) return c;
    return -1;
}
static int showhide_count(void) {
    int n = 0;
    while (showhide_cat(n) >= 0) n++;
    return n;
}
static int cfg_rows(void) { return CFG_ROWS + (s_roms_on ? ROM_CONSOLES : 0) + 1; } /* + Reset XMB Settings, always last */
static int cfg_reset_row(void) { return cfg_rows() - 1; }
/* XMB Settings, PS3-style (user): the top level lists groups that open their
 * own list in place (as a folder does), plus Select button, Hidden apps and
 * Reset straight on it. A group row is ENTRY_CFG(CFG_GROUP0 + g); inside a
 * group the rows are the same row ids as before. */
#define CFG_GROUP0 100
enum { G_THEME, G_CATS, G_DISPLAY, G_SOUND, G_ROMS, NGROUPS };
static const wchar_t *const k_grp_name[NGROUPS] = {L"Theme", L"Categories", L"Display", L"Sound", L"ROMs & Emulators"};
static int cfg_group_rows(int g, short *out) {
    static const signed char rows[NGROUPS][8] = {
        {1, 20, -1},          /* Wave colour, Icons (Wave on/off removed: user, test10, it never worked) */
        {0, 14, 2, 16, -1},   /* Start in, Arrange, Show / Hide, Custom categories */
        {10, 19, 12, 13, 23, 24, 22, 21}, /* Sort, Game info line, Battery, Idle dim, X button, Icon style, OLED care, Debug log */
        {9, 11, -1},          /* Sounds, Volume */
        {15, -1}};            /* ROMs, then one emulator row per console */
    int n = 0;
    for (int i = 0; i < 8 && rows[g][i] >= 0; i++) out[n++] = (short)rows[g][i];
    if (g == G_ROMS && s_roms_on) {
        int any = 0;
        for (int c = 0; c < ROM_CONSOLES; c++) any |= s_rom_seen[c] > 0;
        for (int c = 0; c < ROM_CONSOLES; c++)
            if (any ? s_rom_seen[c] > 0 || s_emu[c][0] == '-' : c < 12) out[n++] = (short)(CFG_ROWS + c);
    }
    return n;
}
static int cfg_top_rows(short *out) {
    static const short top[] = {CFG_GROUP0 + G_THEME, CFG_GROUP0 + G_CATS, CFG_GROUP0 + G_DISPLAY, CFG_GROUP0 + G_SOUND,
                                17 /* Select button: a row, not a group (user) */, 8 /* Hidden apps */, CFG_GROUP0 + G_ROMS};
    int n = 0;
    for (unsigned i = 0; i < sizeof top / sizeof top[0]; i++) out[n++] = top[i];
    out[n++] = (short)cfg_reset_row();
    return n;
}
/* an emulator choice as the user knows it: the app's own title, or "RetroArch <core>" */
static void emu_name(const char *x, char *b, int n) {
    if (x[0] == '-') {
        sceClibSnprintf(b, n, "Off");
        return;
    }
    if (x[0] == '@') {
        sceClibSnprintf(b, n, "Emu4Vita++ %s", x + 1);
        return;
    }
    if (x[0] != '#') {
        sceClibSnprintf(b, n, "RetroArch %s", x);
        return;
    }
    int app = -1;
    for (int i = 0; i < s_app_count && app < 0; i++)
        if (!sceClibStrncmp(s_apps[i].id, x + 1, 9)) app = i;
    int k = 0;
    if (app >= 0)
        for (; s_apps[app].title[k] && k < n - 1; k++) b[k] = s_apps[app].title[k] < 128 ? (char)s_apps[app].title[k] : '?';
    b[k] = 0;
    if (!k) sceClibSnprintf(b, n, "%s", x + 1);
}
static void emu_line(int c, wchar_t *line) {
    char b[64], name[40];
    const char *x = s_emu[c];
    char opt[1][EMU_LEN];
    if (!x[0]) x = emu_options(c, opt, 1) ? opt[0] : "";
    if (!x[0]) sceClibSnprintf(b, sizeof b, "%s:  none installed", k_cores[c].name);
    else emu_name(x, name, sizeof name), sceClibSnprintf(b, sizeof b, "%s:  %s", k_cores[c].name, name);
    w_copy(line, 64, L""), w_cat_ascii(line, 64, b);
}
static void save_settings(void);
/* the side panel's emulator list: looked up once when it opens (paf heap,
 * freed on close), never per draw */
#define EMU_MAX 12
static char (*s_emu_opts)[EMU_LEN];
static int s_emu_n, s_emu_console;
static short *s_sel_opts; /* the Select button list while it is open (paf heap) */
static int s_sel_n;
/* the app Select starts, or -1 (Arrange / Off / not installed) */
static int select_app(void) {
    if (!s_select_act || s_select_act[0] == '-') return -1;
    for (int i = 0; i < s_app_count; i++)
        if (!sceClibStrncmp(s_apps[i].id, s_select_act, 9)) return i;
    return -1;
}
static void select_pick_open(void);
static char s_core_file[ROM_CONSOLES][40]; /* found core; "" = not looked yet, "-" = none */
static const char *rom_core_file(int c) {
    if (s_core_file[c][0] == 0) {
        s_core_file[c][0] = '-'; /* looked: none */
        for (const char *p = k_cores[c].cores; *p;) {
            const char *e = p;
            while (*e && *e != ' ') e++;
            char f[40], path[80];
            sceClibSnprintf(f, sizeof f, "%.*s_libretro.self", (int)(e - p), p);
            sceClibSnprintf(path, sizeof path, "ux0:app/RETROVITA/%s", f);
            SceIoStat st;
            if (sceIoGetstat(path, &st) >= 0) {
                sceClibStrncpy(s_core_file[c], f, sizeof s_core_file[c]);
                break;
            }
            p = *e ? e + 1 : e;
        }
        xs_log("roms: %s core %s", k_cores[c].name, s_core_file[c][0] == '-' ? "not found" : s_core_file[c]);
    }
    return s_core_file[c][0] == '-' ? NULL : s_core_file[c];
}
#define NCORES ((int)(sizeof k_cores / sizeof k_cores[0]))
static_assert(sizeof k_cores / sizeof k_cores[0] == ROM_CONSOLES, "k_cores and ROM_CONSOLES differ");
static void lower_copy_w(char *d, int n, const wchar_t *s) {
    int i = 0;
    for (; s[i] && i < n - 1; i++) d[i] = s[i] >= 'A' && s[i] <= 'Z' ? (char)(s[i] + 32) : s[i] < 128 ? (char)s[i] : '?';
    d[i] = 0;
}
static int word_in(const char *words, const char *w) { /* w is lower case */
    int n = sceClibStrnlen(w, 32);
    if (!n) return 0;
    for (const char *p = words; *p;) {
        const char *e = p;
        while (*e && *e != ' ') e++;
        if (e - p == n && !sceClibStrncmp(p, w, n)) return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}
static void lower_copy(char *d, int n, const char *s) {
    int i = 0;
    for (; s[i] && i < n - 1; i++) d[i] = s[i] >= 'A' && s[i] <= 'Z' ? s[i] + 32 : s[i];
    d[i] = 0;
}
/* p28: the user's folders are RetroArch / No-Intro names ("Nintendo - Game
 * Boy Advance", "Sega - Genesis"): none matched a whole word, so every .zip
 * in them fell to Arcade by its extension. The folder name is now reduced to
 * lower-case letters and digits and the LONGEST keyword (3+ letters) found
 * inside it wins: "gameboyadvance" beats "gameboy", "snes" beats "nes". */
static int rom_core_folder(const char *folder) {
    char w[64];
    int n = 0;
    for (const char *p = folder; *p && n < 63; p++) {
        char c = *p >= 'A' && *p <= 'Z' ? *p + 32 : *p;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) w[n++] = c;
    }
    w[n] = 0;
    int best = -1, best_len = 2;
    for (int c = 0; c < NCORES; c++)
        for (const char *p = k_cores[c].words; *p;) {
            const char *e = p;
            while (*e && *e != ' ') e++;
            int len = (int)(e - p);
            if (*p != '.' && len > best_len && len < 32) {
                char k[32];
                sceClibSnprintf(k, sizeof k, "%.*s", len, p);
                if (sceClibStrstr(w, k)) best = c, best_len = len;
            }
            p = *e ? e + 1 : e;
        }
    return best;
}
static int rom_core(const char *folder, const char *file) {
    char w[32];
    if (folder) {
        int c = rom_core_folder(folder);
        if (c >= 0) return c;
    }
    const char *dot = NULL;
    for (const char *p = file; *p; p++)
        if (*p == '.') dot = p;
    if (!dot) return -1;
    lower_copy(w, sizeof w, dot);
    for (int c = 0; c < NCORES; c++)
        if (word_in(k_cores[c].words, w)) return c;
    return -1;
}
static int s_rom_n;
static int s_rom_off_skipped;
static void add_rom(const char *dir, const char *folder, const char *file) {
    if (s_rom_n >= MAX_ROMS || s_app_count >= s_app_cap - 1) return;
    int core = rom_core(folder, file);
    if (core < 0) return;
    s_rom_seen[core]++;
    if (s_emu[core][0] == '-') { /* this console is Off (XMB Settings > ROMs & Emulators) */
        s_rom_off_skipped++;
        return;
    }
    int k = s_rom_n++;
    sceClibSnprintf(s_rom_path[k], ROM_PATH, "ux0:/%s/%s", dir + 4, file); /* ux0:/roms/... as RetroArch launchers pass it */
    s_rom_core[k] = (short)core;
    int i = s_app_count++;
    App *a = &s_apps[i];
    sce_paf_memset(a, 0, sizeof *a);
    unsigned h = 2166136261u; /* FNV-1a of the path: the same ID every scan, so folders/moves stick */
    for (const char *p = s_rom_path[k]; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    sceClibSnprintf(a->id, sizeof a->id, "R%08X", h);
    int t = 0;
    for (; file[t] && t < 63; t++) a->title[t] = (unsigned char)file[t];
    while (t > 0 && a->title[t] != '.') t--; /* no extension */
    a->title[t > 0 ? t : 63] = 0;
    w_copy(a->stitle, 64, a->title);
    a->system = 3;
    a->cat = 7; /* Emulators */
    a->user_cat = -1;
    a->icon_failed = a->bg_failed = a->card_failed = 1; /* the placeholder icon */
    s_rom_of[i] = (short)k;
}
static void scan_roms(void) {
    s_rom_n = 0;
    SceIoStat st;
    if (sceIoGetstat("ux0:app/RETROVITA/eboot.bin", &st) < 0) {
        xs_log("roms: RetroArch (RETROVITA) not installed, not listing");
        return;
    }
    if (!s_rom_path) s_rom_path = (char (*)[ROM_PATH])sce_paf_malloc(ROM_PATH * MAX_ROMS);
    if (!s_rom_path) return;
    SceUID d = sceIoDopen("ux0:roms");
    if (d < 0) {
        xs_log("roms: no ux0:roms (0x%08X)", d);
        return;
    }
    s_rom_off_skipped = 0;
    sce_paf_memset(s_rom_seen, 0, sizeof s_rom_seen);
    /* p30: 322 SNES ROMs, read first, left GBA 38 of the 360. Each console
     * folder now gets a fair share of what is left (left / folders to go);
     * a folder whose console is Off isn't read at all (faster scan). */
    SceIoDirent e;
    int folders = 0;
    while (sceIoDread(d, &e) > 0)
        if (e.d_name[0] != '.' && SCE_S_ISDIR(e.d_stat.st_mode)) {
            int c = rom_core_folder(e.d_name);
            folders += !(c >= 0 && s_emu[c][0] == '-');
        }
    sceIoDclose(d);
    d = sceIoDopen("ux0:roms");
    if (d < 0) return;
    char sub[96];
    int capped = 0;
    while (sceIoDread(d, &e) > 0 && s_rom_n < MAX_ROMS) {
        if (e.d_name[0] == '.') continue;
        if (!SCE_S_ISDIR(e.d_stat.st_mode)) {
            add_rom("ux0:roms", NULL, e.d_name);
            continue;
        }
        int c = rom_core_folder(e.d_name);
        if (c >= 0 && s_emu[c][0] == '-') { /* Off: its row stays in Settings */
            s_rom_seen[c]++;
            continue;
        }
        int cap = s_rom_n + (MAX_ROMS - s_rom_n) / (folders > 0 ? folders : 1);
        folders--;
        sceClibSnprintf(sub, sizeof sub, "ux0:roms/%s", e.d_name);
        SceUID d2 = sceIoDopen(sub);
        if (d2 < 0) continue;
        SceIoDirent f;
        while (sceIoDread(d2, &f) > 0)
            if (f.d_name[0] != '.' && !SCE_S_ISDIR(f.d_stat.st_mode)) {
                if (s_rom_n >= cap) { /* p32: counting the rest took the scan to 11 s */
                    capped++;
                    break;
                }
                add_rom(sub, e.d_name, f.d_name);
            }
        sceIoDclose(d2);
    }
    sceIoDclose(d);
    if (capped) xs_log("roms: %d console folders cut at their fair share of %d", capped, MAX_ROMS);
    xs_log("roms: %d listed%s, %d skipped (console Off)", s_rom_n, s_rom_n >= MAX_ROMS ? " (limit)" : "", s_rom_off_skipped);
    { /* per console, so a missing one shows */
        char b[400];
        int n = 0;
        for (int c = 0; c < NCORES && n < (int)sizeof b - 40; c++) {
            int k = 0;
            for (int r = 0; r < s_rom_n; r++) k += s_rom_core[r] == c;
            if (k) n += sceClibSnprintf(b + n, sizeof b - n, "%s %d, ", k_cores[c].name, k);
        }
        if (n) b[n - 2] = 0, xs_log("roms: %s", b);
    }
}
static void icons_boot_check(void);
/* user (faster boot): the scanned apps saved in apps.bin, keyed on every
 * ux0:app folder's name and modified time; while nothing was installed,
 * updated or removed, boot reads that one file instead of 54 param.sfo files */
#define APPS_CACHE "ux0:data/psp2xmb/apps.bin"
#define APPS_CACHE_MAGIC 0x31505841u /* "AXP1" */
static uint32_t apps_key(void) {
    uint32_t h = 2166136261u;
    SceUID d = sceIoDopen("ux0:app");
    if (d < 0) return 0;
    SceIoDirent e;
    for (;;) {
        sce_paf_memset(&e, 0, sizeof e);
        if (sceIoDread(d, &e) <= 0) break;
        const uint8_t *k[2] = {(const uint8_t *)e.d_name, (const uint8_t *)&e.d_stat.st_mtime};
        int kn[2] = {(int)sceClibStrnlen(e.d_name, 256), (int)sizeof e.d_stat.st_mtime};
        uint32_t x = 2166136261u; /* each entry hashed alone, then summed: the folder order doesn't matter */
        for (int j = 0; j < 2; j++)
            for (int i = 0; i < kn[j]; i++) x = (x ^ k[j][i]) * 16777619u;
        h += x;
    }
    sceIoDclose(d);
    return h ? h : 1;
}
static int apps_cache_load(uint32_t key) {
    SceUID fd = sceIoOpen(APPS_CACHE, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint32_t hd[4] = {0, 0, 0, 0}; /* magic, App size, key, count */
    int ok = sceIoRead(fd, hd, sizeof hd) == (int)sizeof hd && hd[0] == APPS_CACHE_MAGIC && hd[1] == sizeof(App) && hd[2] == key &&
             hd[3] > 0 && hd[3] <= (uint32_t)s_app_cap;
    if (ok) ok = sceIoRead(fd, s_apps, (int)(hd[3] * sizeof(App))) == (int)(hd[3] * sizeof(App));
    sceIoClose(fd);
    s_app_count = ok ? (int)hd[3] : 0;
    return ok;
}
static void apps_cache_save(uint32_t key) {
    SceUID fd = sceIoOpen(APPS_CACHE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    uint32_t hd[4] = {APPS_CACHE_MAGIC, sizeof(App), key, (uint32_t)s_app_count};
    sceIoWrite(fd, hd, sizeof hd);
    sceIoWrite(fd, s_apps, (int)(s_app_count * sizeof(App)));
    sceIoClose(fd);
}
/* user: a game deleted from the XMB is dropped from apps.bin by its title ID
 * (no 300-400 ms param.sfo rescan); s_apps_key is the key apps.bin was saved under */
static uint32_t s_apps_key;
static char s_drop_id[12];
static int apps_cache_drop(uint32_t key) {
    if (!s_drop_id[0] || !key || !s_apps_key || !apps_cache_load(s_apps_key)) return 0;
    int n = 0;
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].system || sceClibStrncmp(s_apps[i].id, s_drop_id, 9)) {
            if (n != i) s_apps[n] = s_apps[i];
            n++;
        }
    if (n != s_app_count - 1) return s_app_count = 0, 0; /* not exactly one gone: scan */
    s_app_count = n;
    apps_cache_save(key);
    return 1;
}
static void scan_apps(void) {
    uint64_t t0 = now_us();
    s_ux0_dirs = count_dirs("ux0:app");
    { /* phase 1: room for what is there (+16 for installs before the next rescan), not 448 */
        static int vs0 = -1;
        if (vs0 < 0) vs0 = count_dirs("vs0:app");
        int cap = (s_ux0_dirs > 0 ? s_ux0_dirs : 0) + (vs0 > 0 ? vs0 : 32) + (s_roms_on ? MAX_ROMS : 0) + 1 + 16;
        if (cap > MAX_APPS) cap = MAX_APPS;
        if (!s_apps || cap > s_app_cap) {
            if (s_apps) sce_paf_free(s_apps);
            s_apps = (App *)sce_paf_malloc(sizeof(App) * cap);
            s_app_cap = s_apps ? cap : 0;
            xs_log("apps: room for %d (%d KB, was always %d KB for %d)", s_app_cap, (int)(sizeof(App) * cap) >> 10, (int)(sizeof(App) * MAX_APPS) >> 10, MAX_APPS);
        }
    }
    if (!s_apps) return;
    s_app_count = 0;
    uint32_t key = apps_key();
    int dropped = apps_cache_drop(key);
    s_drop_id[0] = 0;
    if (dropped)
        xs_log("apps: deleted game dropped from apps.bin (no rescan), %d left, %d ms", s_app_count, (int)((now_us() - t0) / 1000));
    else if (key && apps_cache_load(key))
        xs_log("apps: %d from apps.bin (nothing in ux0:app changed), %d ms", s_app_count, (int)((now_us() - t0) / 1000));
    else {
        Scratch sfo(8192); /* param.sfo reads, freed after the scan */
        if (!sfo.p) return;
        scan_dir("ux0:app", 0, sfo);
        scan_dir("vs0:app", 1, sfo);
        if (key && s_app_count < s_app_cap) apps_cache_save(key);
        else key = 0;
        xs_log("apps: %d scanned from param.sfo, %d ms, saved to apps.bin", s_app_count, (int)((now_us() - t0) / 1000));
    }
    s_apps_key = key;
    if (s_roms_on) scan_roms();
    else if (s_rom_path) { /* phase 1: ROMs turned off - their paths (56 KB) go, no ROM entry is left to use them */
        sce_paf_free(s_rom_path), s_rom_path = NULL, s_rom_n = 0;
        xs_log("roms: off, %d KB of ROM paths freed", (ROM_PATH * MAX_ROMS) >> 10);
    }
    if (s_app_count >= s_app_cap) xs_log("apps: list full at %d, some apps not shown", s_app_cap);
    if (s_app_count < s_app_cap) {
        /* our own entry in Settings: the XMB's settings */
        App *a = &s_apps[s_app_count++];
        sce_paf_memset(a, 0, sizeof *a);
        sceClibMemcpy(a->id, "PSP2XMB0", 10);
        w_copy(a->title, 64, L"XMB Settings");
        a->system = 2;
        a->cat = 0;
        a->user_cat = -1;
    }
    load_user_cats();
    load_names();
    load_played();
    build_lists();
    icons_boot_check();
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].system == 1 && wcontains(s_apps[i].title, "troph")) xs_log("trophies: %s in category %d", s_apps[i].id, s_apps[i].cat);
    dump_apps();
    xs_log("lists: settings %d photo %d music %d video %d game %d network %d utilities %d emulators %d", s_list_n[0], s_list_n[1],
           s_list_n[2], s_list_n[3], s_list_n[4], s_list_n[5], s_list_n[6], s_list_n[7]);
}

/* app shown at position pos of the current category, or -1 */
static short *view_list(void) { return s_open_folder ? s_flist : s_list[s_selected]; }
static int view_n(void) { return s_open_folder ? s_flist_n : s_list_n[s_selected]; }
/* raw entry (app index or ENTRY_FOLDER) at pos of the list on screen, or -1 */
static int cur_entry(int pos) {
    short *l = view_list();
    return l && pos >= 0 && pos < view_n() ? l[pos] : -1;
}
static int cur_app(int pos) {
    int e = cur_entry(pos);
    return e >= MAX_APPS ? -1 : e;
}
static int cur_folder(int pos) { /* folder id at pos, or 0 */
    int e = cur_entry(pos);
    return e >= MAX_APPS && e < ENTRY_CFG(0) ? e - MAX_APPS : 0;
}
static int cur_cfg(int pos) { /* XMB Settings row at pos, or -1 */
    int e = cur_entry(pos);
    return e >= ENTRY_CFG(0) ? e - ENTRY_CFG(0) : -1;
}
static void cfg_line(int r, wchar_t *line);

/* Retail games' own sce_sys files are encrypted: LiveArea's plain copy in
 * ur0:appmeta comes first (as VitaXMB does), then the app's own folder. */
/* PS3 icons for Sony's apps (user): ur0:data/psp2xmb/icons/sys_<name>.png
 * (tools/ps3_icons.py) when on the card, else the app's own icon. Looked up
 * once per app; a missing file is logged once. */
static const char *const k_sys_ps3[][2] = {{"settings", "settings"}, {"friends", "friends"}, {"remote play", "remoteplay"},
                                            {"ps4 link", "remoteplay"}, {"store", "store"}, {"message", "messages"},
                                            {"browser", "browser"}, {"photo", "photos"}, {"music", "music"}, {"video", "videos"},
                                            {"calendar", "calendar"}, {"email", "email"}, {"troph", "trophies"}, {"welcome park", "welcomepark"},
                                            {"near", "near"}, {"party", "party"}, {"content manager", "contentmanager"}}; /* user's picks (tools/ps3_icons.py SYS) */
static int s_xmbset_icon = -1; /* cat_xmbsettings.png on the card (checked once) */
static const char *sys_ps3_name(int app) {
    if (s_apps[app].system == 2) {
        if (s_xmbset_icon < 0) {
            SceIoStat st;
            s_xmbset_icon = sceIoGetstat("ur0:data/psp2xmb/icons/cat_xmbsettings.gxt", &st) >= 0;
        }
        return s_xmbset_icon ? "xmbsettings" : NULL;
    }
    if (!s_apps[app].system || s_apps[app].system >= 2) return NULL;
    for (unsigned i = 0; i < sizeof k_sys_ps3 / sizeof k_sys_ps3[0]; i++)
        if (wcontains(s_apps[app].title, k_sys_ps3[i][0])) {
            static unsigned have, known; /* per name: bit = file there / looked */
            unsigned b = 1u << i;
            if (!(known & b)) {
                char p[64];
                sceClibSnprintf(p, sizeof p, "ur0:data/psp2xmb/icons/sys_%s.gxt", k_sys_ps3[i][1]);
                SceIoStat st;
                known |= b;
                if (sceIoGetstat(p, &st) >= 0) have |= b;
                /* missing: the built-in icon; reported once in icons_boot_check() */
            }
            return have & b ? k_sys_ps3[i][1] : NULL;
        }
    return NULL;
}
/* user: missing PS3 icon files reported exactly once, at boot, in one line */
static void icons_boot_check(void) {
    static int done;
    if (done++) return;
    static const char *const f[] = {"cat_xmbsettings", "sys_settings", "sys_friends", "sys_remoteplay", "sys_store", "sys_messages",
                                    "sys_browser", "sys_photos", "sys_music", "sys_videos", "sys_calendar", "sys_email", "sys_trophies",
                                    "sys_welcomepark", "sys_near", "sys_party", "sys_contentmanager",
                                    "cat_settings", "cat_photo", "cat_music", "cat_video", "cat_game", "cat_network", "cat_utilities", "cat_emulators"};
    char miss[200], p[64];
    int n = 0, k = 0;
    miss[0] = 0;
    for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) {
        sceClibSnprintf(p, sizeof p, "ur0:data/psp2xmb/icons/%s.gxt", f[i]);
        SceIoStat st;
        if (sceIoGetstat(p, &st) >= 0) continue;
        k++;
        if (n < (int)sizeof miss - 20) n += sceClibSnprintf(miss + n, sizeof miss - n, "%s%s", n ? " " : "", f[i]);
    }
    if (k) xs_log("icons: %d of %d PS3 icon files missing in ur0:data/psp2xmb/icons/, using built-in: %s", k, (int)(sizeof f / sizeof f[0]), miss);
    else xs_log("icons: all %d PS3 icon files found", (int)(sizeof f / sizeof f[0]));
}
static void icon_src_path(int app, char *out, int size) {
    const char *ps3 = sys_ps3_name(app);
    if (ps3) {
        /* user: the XMB Settings row has its own icon (n48), the category the wrench */
        if (s_apps[app].system == 2) sceClibSnprintf(out, size, "ur0:data/psp2xmb/icons/cat_xmbsettings.gxt");
        else sceClibSnprintf(out, size, "ur0:data/psp2xmb/icons/sys_%s.gxt", ps3);
        return;
    }
    sceClibSnprintf(out, size, "ur0:appmeta/%s/icon0.png", s_apps[app].id);
    SceIoStat st;
    if (sceIoGetstat(out, &st) >= 0) return;
    sceClibSnprintf(out, size, "%s/%s/sce_sys/icon0.png", s_apps[app].system ? "vs0:app" : "ux0:app", s_apps[app].id);
}

/* System apps refuse a launch by title ID (C2-12570-5); they open through
 * their own URI schemes (list from VitaXMB / vita-uriCaller). */
static const char *system_uri(const wchar_t *t) {
    /* not "settings_dlg:": that is SceShell's built-in settings window, where
     * Settings plugins (vitaflux's page) don't load; the real app first */
    if (wcontains(t, "settings")) return "psgm:play?titleid=NPXS10015";
    if (wcontains(t, "browser")) return "wbapp0:";
    if (wcontains(t, "store")) return "psns:";
    if (wcontains(t, "party")) return "pspy:";
    if (wcontains(t, "message")) return "psnmsg:";
    if (wcontains(t, "near")) return "near:";
    if (wcontains(t, "photo")) return "photo:";
    if (wcontains(t, "music")) return "music:";
    if (wcontains(t, "video")) return "video:";
    return NULL;
}

#define CAT_GAME 4
#define ITEM_TEXT_X (SEL_X + (s_icon_card ? 114.0f : 78.0f)) /* item names: the same ~34 px right of the 88 px focus box (cards: of the 160 px card) */
#define ITEM_W 600.0f
#define ITEM_SEL_Y PS3_Y(560.0f)        /* focus row: clear of the category label */
/* row pitch at 1080p: the PS3 table's 80 left the 41 px boxes touching on
 * the Vita (user: "bubbles too close together") - 100 gives a ~9 px gap */
#define ITEM_SPACING 100.0f
#define ITEM_BELOW1_Y PS3_Y(560.0f + 87.0f + ITEM_SPACING) /* + ITEM_ACTIVE_PAD + ITEM_SPACING */
#define ITEM_STEP (s_icon_card ? 58.0f : ITEM_SPACING * 544.0f / 1080.0f) /* cards: 45 px tall, 13 px apart */
#define CARD_W 80.0f /* LiveArea Start cards: 80x45, 160x90 when selected (PS3 ICON0 at Vita size) */
#define CARD_H 45.0f
#define ITEM_ABOVE_Y PS3_Y(120.0f)      /* item-above-1, above the bar */
#define ITEM_ICON_PX 80.0f
/* PS3 layout_grid_table: a square box, 194/81 px at 1080p -> 97/41 at 544p.
 * Each icon keeps its own aspect inside the box (the quad is sized, the
 * texture isn't padded). */
#define ITEM_BOX_FOCUS 88.0f /* user: 97 (the PS3 194 at 1080p) felt too big */
#define ITEM_BOX_UNFOCUS 38.0f /* user: was 41 */
#define ITEM_TEXT_ACTIVE (34.0f / 30.0f)            /* ITEM_TEXT_ACTIVE_SIZE / ITEM_TEXT_SIZE */

static intrusive_ptr<graph::Surface> load_cached(const char *cache_name);
static int s_gxt_bad, s_gxt_ok; /* paf refused a zero-decode gxt icon (PNGs from then on) / loaded one fine */
static void gxt_write_rgba(const char *png_path, const uint8_t *px, int w, int h);
static uint8_t *read_whole(const char *path, int *len, int max);
static void icon_cache_name(int app, char *out, int size);
static void bg_cache_name(int app, char *out, int size);
static volatile int s_cache_gen;  /* bumped by the cache thread after each finished file */
static volatile int s_cache_done; /* all apps processed */

/* App icons (ur0:appmeta/<id>/icon0.png), decoded on demand: a small cache
 * keeps the ones around the selection. Zeroed memory is a valid empty
 * intrusive_ptr, so no constructors are needed. */
#define CACHE_DIR "ux0:data/psp2xmb/cache/"
#define ICON_CACHE 10 /* 64x64 icons, 16 KB each: the 9 rows on screen + 1 ahead. p42 log: with 12, 47 KB of the 512 KB pool free while browsing (11 KB at worst), so 10 (user) */
static int s_icon_app[ICON_CACHE];
static int s_icon_gen[ICON_CACHE];
static intrusive_ptr<graph::Surface> *s_icon_surf;
static float s_icon_ar[ICON_CACHE]; /* width / height of the cached icon */
static float s_row_ar[ITEM_SLOTS];  /* aspect of what each row shows (0 = square) */
static float icon_aspect(int app) {
    for (int i = 0; i < ICON_CACHE; i++)
        if (s_icon_app[i] == app && s_icon_surf && s_icon_surf[i].get()) return s_icon_ar[i];
    return 1.0f;
}

/* ---------- SceShell's hidden bubbles (only hidden, never borrowed: rule 3) ---------- */

static ui::Widget *s_bubble_root;

static int contains(const char *s, const char *needle) {
    for (; *s; s++) {
        int i = 0;
        while (needle[i] && s[i] == needle[i]) i++;
        if (!needle[i]) return 1;
    }
    return 0;
}

/* how far an app is from the selection, in rows of the current list */
static int icon_distance(int app) {
    if (app < 0) return 1 << 30;
    int n = view_n();
    short *l = view_list();
    for (int i = 0; l && i < n; i++)
        if (l[i] == app) return i > s_item ? i - s_item : s_item - i;
    return 1 << 29; /* other category */
}

/* Main-thread icon loads (file read + decode) are the scroll hitches: at most
 * one per frame, none while the list moves. layout_items sets the budget. */
static int s_icon_budget;
static uint64_t s_icon_hold_until; /* no icon loads before this (just back home) */
static graph::SurfacePool *surface_pool(void);
#define ICON_BYTES (16 * 1024) /* one 64x64 RGBA icon in the pool */

/* Icon prefetch (user: scroll stutter; p27 log: a frame with an icon load
 * took 15-28 ms, the rest ~0.1 ms). A small thread reads the cached icon
 * file into the paf heap; the main thread then decodes it from memory
 * (paf MemFile), so the card read is never on the UI thread. 4 slots,
 * made on first use (paf heap, ~1 KB + the files while in flight). */
static int s_theme_loaded; /* theme icons done: threads may start (rule 6) */
enum { PF_FREE, PF_WANT, PF_READY, PF_FAIL };
struct IconPf { volatile int state; int app; uint64_t t; uint8_t *buf; int size; char path[96]; };
#define ICON_PF 4
static IconPf *s_pf;
static volatile int s_pf_thread; /* 0 none, 1 running */
static unsigned s_pf_hits, s_pf_direct;
static int pf_thread(SceSize, void *) {
    for (;;) {
        int busy = 0;
        for (int i = 0; i < ICON_PF; i++) {
            IconPf *p = &s_pf[i];
            if (p->state != PF_WANT) continue;
            busy = 1;
            SceUID fd = sceIoOpen(p->path, SCE_O_RDONLY, 0);
            int size = fd >= 0 ? (int)sceIoLseek(fd, 0, SCE_SEEK_END) : -1;
            uint8_t *b = size > 0 && size < 256 * 1024 ? (uint8_t *)sce_paf_malloc(size) : NULL;
            if (b) {
                sceIoLseek(fd, 0, SCE_SEEK_SET);
                if (sceIoRead(fd, b, size) != size) sce_paf_free(b), b = NULL;
            }
            if (fd >= 0) sceIoClose(fd);
            p->buf = b, p->size = size;
            p->state = b ? PF_READY : PF_FAIL;
        }
        sceKernelDelayThread(busy ? 1000 : 8000);
    }
    return 0;
}
/* 1: the file is in memory (buf/size handed over), 0: wait, -1: load it directly */
/* take = 0: only make sure the file is being read (rows coming on screen
 * while the list moves); a finished read stays for the frame that decodes it */
static int pf_take(int app, const char *cache, uint8_t **buf, int *size, int take = 1) {
    if (!s_theme_loaded) return -1; /* rule 6: no thread before the theme */
    if (!s_pf) {
        s_pf = (IconPf *)sce_paf_malloc(sizeof(IconPf) * ICON_PF);
        if (!s_pf) return -1;
        sce_paf_memset(s_pf, 0, sizeof(IconPf) * ICON_PF);
    }
    if (!s_pf_thread) {
        SceUID t = sceKernelCreateThread("psp2xmb_iconpf", pf_thread, 0xA0, 0x2000, 0, 0, NULL);
        s_tid_pf = t;
        s_pf_thread = t >= 0 && sceKernelStartThread(t, 0, NULL) >= 0 ? 1 : -1;
        xs_log("icons: prefetch thread %s (0x%08X), icon files read off the UI thread", s_pf_thread > 0 ? "started" : "failed", t);
    }
    if (s_pf_thread < 0) return -1;
    int fr = -1;
    for (int i = 0; i < ICON_PF; i++) {
        IconPf *p = &s_pf[i];
        if (p->state != PF_FREE && p->app == app && sceClibStrcmp(p->path + sizeof CACHE_DIR - 1, cache) != 0) {
            if (p->state == PF_WANT) return 0; /* the other icon style's file, still being read */
            if (p->buf) sce_paf_free(p->buf), p->buf = NULL;
            p->state = PF_FREE; /* the other icon style's file: dropped */
        }
        if (p->state != PF_FREE && p->app == app) {
            if (p->state == PF_READY) {
                if (!take) return 0;
                *buf = p->buf, *size = p->size, p->buf = NULL, p->state = PF_FREE;
                s_pf_hits++;
                return 1;
            }
            if (p->state == PF_FAIL) return p->state = PF_FREE, -1;
            /* p28: the 400 ms fallback read 39 icons on the UI thread while the
             * card was busy (ROM rescan + cache thread): 0.4-1.4 s each. The row
             * waits for the prefetch instead, however long */
            return 0;
        }
        if (p->state == PF_FREE && fr < 0) fr = i;
    }
    if (fr < 0) { /* all busy: drop a finished one nobody took */
        for (int i = 0; i < ICON_PF && fr < 0; i++)
            if (s_pf[i].state == PF_READY || s_pf[i].state == PF_FAIL) {
                if (s_pf[i].buf) sce_paf_free(s_pf[i].buf), s_pf[i].buf = NULL;
                s_pf[i].state = PF_FREE, fr = i;
            }
        if (fr < 0) return 0;
    }
    IconPf *p = &s_pf[fr];
    sceClibSnprintf(p->path, sizeof p->path, CACHE_DIR "%s", cache);
    p->app = app, p->t = now_us(), p->buf = NULL;
    p->state = PF_WANT;
    return 0;
}
static intrusive_ptr<graph::Surface> load_png_mem(uint8_t *buf, int size);

static unsigned s_rebinds; /* rows given a new entry (title + icon) */
/* the failure flag of the icon kind shown now (cards: PS3 system icons stay icons) */
static int icon_bad(int app) { return s_icon_card && !s_apps[app].card_failed && !sys_ps3_name(app) ? 0 : s_apps[app].icon_failed; } /* no card at all: the main icon's flag */
static int s_icon_fresh; /* app_icon read this icon from the card just now */
static unsigned s_icon_loads; /* icons decoded on this thread, ever */
static uint64_t s_icons_first_t; /* the first screen of icons is up */
static int s_cache_skipped;
static graph::Surface *app_icon(int app) {
    s_icon_fresh = 0;
    if (!s_icon_surf) {
        s_icon_surf = (intrusive_ptr<graph::Surface> *)sce_paf_malloc(sizeof(intrusive_ptr<graph::Surface>) * ICON_CACHE);
        if (!s_icon_surf) return NULL;
        sce_paf_memset(s_icon_surf, 0, sizeof(intrusive_ptr<graph::Surface>) * ICON_CACHE);
        for (int i = 0; i < ICON_CACHE; i++) s_icon_app[i] = -1;
    }
    int victim = 0, far = -1;
    for (int i = 0; i < ICON_CACHE; i++) {
        if (s_icon_app[i] == app) {
            /* not converted yet when last tried: try again once the cache thread moved on */
            if (s_icon_surf[i].get() || s_icon_gen[i] == s_cache_gen || icon_bad(app)) return s_icon_surf[i].get();
            victim = i;
            far = 1 << 30;
            break;
        }
        int d = icon_distance(s_icon_app[i]);
        if (d > far) far = d, victim = i;
    }
    /* never evict a nearer icon for a farther one: 8 slots, 9 rows on screen
     * would otherwise swap the last two rows' icons every frame */
    if (far < (1 << 30) && s_icon_app[victim] >= 0 && icon_distance(app) >= far) return NULL;
    char cache[32];
    icon_cache_name(app, cache, sizeof cache);
    if (icon_bad(app)) s_icon_surf[victim] = intrusive_ptr<graph::Surface>();
    else {
        if (s_icon_budget <= 0) { /* no decode this frame: start the file read now, so it is ready when one comes */
            uint8_t *pb = NULL;
            int ps = 0;
            pf_take(app, cache, &pb, &ps, 0);
            return NULL; /* next frame: the row stays pending */
        }
        uint8_t *pbuf = NULL;
        int psize = 0, pf = pf_take(app, cache, &pbuf, &psize);
        if (pf == 0) return NULL; /* being read off the UI thread: next frame */
        if (pf < 0 && !s_cache_done && s_pf_thread > 0) {
            /* test3(2) log: the cache being rebuilt (39 icons) made every missing
             * file fall back to a read here, 152 of them, 25-157 ms each with the
             * card busy. Until the cache thread is done: wait for the next file
             * it finishes and try the prefetch again, never read on this thread */
            s_icon_surf[victim] = intrusive_ptr<graph::Surface>();
            s_icon_gen[victim] = s_cache_gen;
            s_icon_app[victim] = app;
            static int waited;
            if (!waited++) xs_log("icons: %s not converted yet, waiting for the cache thread (no read on the UI thread)", cache);
            return NULL;
        }
        s_icon_budget--;
        s_icon_surf[victim] = intrusive_ptr<graph::Surface>(); /* free the slot's old icon first */
        /* pool full (it holds about 13 icons after the theme): free the
         * farthest off-screen icon first, instead of failing the load */
        graph::SurfacePool *pool = surface_pool();
        if (pool && pool->GetFreeSize() < ICON_BYTES) {
            int ev = -1, evd = ITEM_SLOTS;
            for (int i = 0; i < ICON_CACHE; i++) {
                if (i == victim || !s_icon_surf[i].get()) continue;
                int d = icon_distance(s_icon_app[i]);
                if (d > evd) evd = d, ev = i;
            }
            if (ev >= 0) s_icon_surf[ev] = intrusive_ptr<graph::Surface>(), s_icon_app[ev] = -1;
        }
        uint64_t lt = now_us();
        if (pf == 1) s_icon_surf[victim] = load_png_mem(pbuf, psize), sce_paf_free(pbuf);
        else s_icon_surf[victim] = load_cached(cache), s_pf_direct++;
        lt = now_us() - lt;
        {
            int cn = sceClibStrnlen(cache, sizeof cache);
            int gx = !sys_ps3_name(app) && cn > 4 && !sceClibMemcmp(cache + cn - 4, ".gxt", 4);
            if (gx && s_icon_surf[victim].get() && !s_gxt_ok++)
                xs_log("icons: zero-decode gxt icons on (%s, %u us to load, %d x %d)", cache, (unsigned)lt, s_icon_surf[victim]->GetWidth(), s_icon_surf[victim]->GetHeight());
            if (gx && !s_icon_surf[victim].get() && !s_gxt_ok && !s_gxt_bad) { /* paf refuses them: PNGs from now on */
                s_gxt_bad = 1;
                xs_log("icons: paf refused %s, PNG icons from now on", cache);
                icon_cache_name(app, cache, sizeof cache);
                s_icon_surf[victim] = load_cached(cache);
            }
        }
        static int slow;
        if (lt > 25000 && slow++ < 10) xs_log("icon %s: %u ms to load", cache, (unsigned)(lt / 1000));
        s_icon_fresh = s_icon_surf[victim].get() != NULL;
        s_icon_loads++;
        if (!s_icon_surf[victim].get() && s_cache_done) {
            /* texture memory full: drop every icon that isn't on screen, try once more */
            int freed = 0;
            for (int i = 0; i < ICON_CACHE; i++)
                if (i != victim && s_icon_surf[i].get() && icon_distance(s_icon_app[i]) > ITEM_SLOTS) {
                    s_icon_surf[i] = intrusive_ptr<graph::Surface>();
                    s_icon_app[i] = -1;
                    freed++;
                }
            if (freed) s_icon_surf[victim] = load_cached(cache);
            static int fails;
            if (!s_icon_surf[victim].get() && fails++ < 20) xs_log("icon %s: not loaded (texture memory full, %d freed)", cache, freed);
        }
    }
    s_icon_gen[victim] = s_cache_gen;
    s_icon_app[victim] = app;
    graph::Surface *sv = s_icon_surf[victim].get();
    s_icon_ar[victim] = sv && sv->GetHeight() > 0 ? (float)sv->GetWidth() / (float)sv->GetHeight() : 1.0f;
    return sv;
}
/* Icon style changed: the cache empties and every row binds again (the rows
 * drop their old textures then) */
static void icons_restyle(void) {
    if (s_icon_surf)
        for (int i = 0; i < ICON_CACHE; i++) s_icon_surf[i] = intrusive_ptr<graph::Surface>(), s_icon_app[i] = -1;
    s_cfg_dirty = 1;
}


/* the grey line under the selected item, PS3 style */
static void sub_line(int e, wchar_t *w) {
    char b[48];
    b[0] = 0;
    if (e >= ENTRY_CFG(0)) {
    } else if (e >= MAX_APPS) {
        int id = e - MAX_APPS, n = 0;
        for (int i = 0; i < s_app_count; i++) n += s_folder_id[i] == id && !s_apps[i].hidden;
        if (n) sceClibSnprintf(b, sizeof b, "%d item%s", n, n == 1 ? "" : "s");
        else sceClibSnprintf(b, sizeof b, "No items");
    } else if (e >= 0) {
        const App *a = &s_apps[e];
        int d = a->pdate;
        if (e == s_running_app) sceClibSnprintf(b, sizeof b, "Suspended");
        else if (d) sceClibSnprintf(b, sizeof b, "Last played %d/%d/%d", d / 100 % 100, d % 100, d / 10000);
        else if (a->version[0] && a->system != 2) sceClibSnprintf(b, sizeof b, "Version %s", a->version);
    }
    int i = 0;
    for (; b[i] && i < 47; i++) w[i] = (wchar_t)(unsigned char)b[i];
    w[i] = 0;
}

static int s_layout_gen; /* bumped when the page is opened again: redraw everything */
static intrusive_ptr<graph::Surface> *s_folder_tex; /* the RCO folder textures, shared by every folder row: [0] folder, [1] Game, [2] Emulators */
static intrusive_ptr<graph::Surface> *folder_tex(void) { /* user: Games and Emulators folders have their own icon */
    if (!s_folder_tex) return NULL;
    int c = s_selected == CAT_GAME ? 1 : s_selected == CAT_EMULATORS ? 2 : 0;
    return c && s_folder_tex[c].get() ? &s_folder_tex[c] : s_folder_tex;
}
static ui::Text *s_crumb; /* open folder's name */
static ui::Widget *s_crumb_icon;
static int s_crumb_cfg; /* the crumb shows XMB Settings' icon: back to the folder once it has faded */
static void set_label(void);
/* the list's widgets see-through by m (meta alpha: their own colours stay) */
static void list_meta(float m, float label) {
    for (int k = 0; k < ITEM_SLOTS; k++) {
        if (s_items[k]) s_items[k]->SetMetaAlpha(m);
        if (s_item_icons[k]) s_item_icons[k]->SetMetaAlpha(m);
    }
    if (s_sub) s_sub->SetMetaAlpha(m);
    if (s_glow) s_glow->SetMetaAlpha(m);
    if (s_empty) s_empty->SetMetaAlpha(m);
    if (s_label) s_label->SetMetaAlpha(label);
}
static void layout_items(void) {
    static int bound[ITEM_SLOTS];
    static char icon_ok[ITEM_SLOTS]; /* the row shows its own app's icon */
    static uint64_t fade_t[ITEM_SLOTS]; /* PS3: a freshly read icon fades in over 150 ms */
    static int fading;
    uint64_t tnow = now_us();
    static int init, gen = -1;
    if (gen != s_layout_gen) gen = s_layout_gen, init = 0;
    static float drawn = -1.0f;
    static int drawn_cat = -1;
    static float drawn_dim = -1.0f, drawn_fa = -1.0f;
    static int drawn_open = -1;
    if (!init) {
        for (int k = 0; k < ITEM_SLOTS; k++) bound[k] = -2;
        init = 1;
        drawn = -1.0f;
        drawn_cat = -1;
    }
    s_item_scroll = anim_val(&s_item_anim);
    float fa = anim_val(&s_fold_anim);
    int show = view_n() > 0;
    if (drawn_open != s_open_folder) { /* other list: rebind every slot */
        drawn_open = s_open_folder;
        for (int k = 0; k < ITEM_SLOTS; k++) bound[k] = -2;
        drawn = -1.0f;
    }
    static int seen_lists = -1;
    if (seen_lists != s_lists_gen || s_cfg_dirty) {
        seen_lists = s_lists_gen;
        s_cfg_dirty = 0;
        for (int k = 0; k < ITEM_SLOTS; k++) bound[k] = -2;
        drawn = -1.0f;
    }
    /* one icon load per frame, none while the list scrolls; rows still
     * waiting retry here (texture only, no text relayout) */
    static float last_scroll = -1.0f;
    /* moving: one every other frame (p42: a decode is 2.5-6 ms of a 16 ms
     * frame), so rows coming on screen get their icon during the scroll */
    static unsigned parity;
    s_icon_budget = fabs_(s_item_scroll - last_scroll) < 0.01f ? 1 : (++parity & 1);
    static int moving_logged;
    if (!moving_logged && s_icon_budget && fabs_(s_item_scroll - last_scroll) >= 0.01f) moving_logged = 1, xs_log("scroll: icons load while the list moves (1 per 2 frames, file reads queued ahead)");
    /* just back home (switcher, an app): SceShell is still loading its own
     * pages and an icon read then took 442 ms (p16 log); wait 0.8 s */
    if (now_us() < s_icon_hold_until) s_icon_budget = 0;
    last_scroll = s_item_scroll;
    for (int kk = 0; kk < ITEM_SLOTS && s_icon_budget > 0; kk++) {
        int k = ((s_item + kk) % ITEM_SLOTS + ITEM_SLOTS) % ITEM_SLOTS; /* the selected row's icon first (ring slots: its slot is s_item mod 9) */
        int a = bound[k];
        if (a < 0 || a >= MAX_APPS || icon_ok[k] || !s_item_icons[k]) continue;
        graph::Surface *surf = app_icon(a);
        if (surf) {
            intrusive_ptr<graph::Surface> p(surf, true);
            s_item_icons[k]->SetTexture(p);
            icon_ok[k] = 1;
            fade_t[k] = tnow; /* PS3: a late icon fades in (150 ms), it doesn't pop */
            s_row_ar[k] = icon_aspect(a);
            drawn = -1.0f; /* re-lay this row with the icon's own shape */
        } else if (icon_bad(a)) icon_ok[k] = 1; /* keeps the placeholder */
    }
    /* user (slow icons after a reboot): how long the first screen of icons
     * takes, from the first frame with rows bound to the last row's icon */
    if (!s_icons_first_t) {
        static uint64_t t0;
        static unsigned loads0;
        int rows = 0, waiting = 0;
        for (int k = 0; k < ITEM_SLOTS; k++)
            if (bound[k] >= 0 && bound[k] < MAX_APPS) rows++, waiting += !icon_ok[k];
        if (rows && !t0) t0 = tnow, loads0 = s_icon_loads;
        if (t0 && !waiting) {
            s_icons_first_t = tnow;
            xs_log("icons: first screen done in %u ms (%d rows, %u loads, %u prefetched; cache pass %s)", (unsigned)((tnow - t0) / 1000), rows,
                   s_icon_loads - loads0, s_pf_hits, s_cache_skipped ? "skipped" : s_cache_done ? "done" : "still running");
        }
    }
    /* #11, PS3 category switch (video 0:52.3): the old list fades out
     * (SW_OUT_US), then the new one fades in sliding from the side it came
     * from (SW_IN_US). It swapped in one frame. Same widgets, meta alpha only. */
#define SW_OUT_US 60000
#define SW_IN_US 110000
#define SW_SLIDE 40.0f
    static int sw_cat = -1, sw_phase; /* 1 = old list going, 2 = new one coming */
    static uint64_t sw_t;
    static float sw_m = 1.0f, sw_from = 1.0f, sw_dir;
    if (sw_cat < 0 || s_open_folder) { /* folders open/close with their own slide */
        if (sw_cat != s_selected) set_label();
        sw_cat = s_selected;
        if (sw_phase == 1) sw_phase = 2, sw_t = tnow; /* never left see-through */
    }
    if (sw_cat != s_selected) {
        if (sw_phase != 1) {
            sw_phase = 1, sw_t = tnow, sw_from = sw_m;
            sw_dir = cat_vpos(s_selected) > cat_vpos(sw_cat) ? 1.0f : -1.0f;
            static int logged;
            if (!logged++) xs_log("category switch: fade out %d ms, slide+fade in %d ms", SW_OUT_US / 1000, SW_IN_US / 1000);
        }
        float p = (float)(tnow - sw_t) / (SW_OUT_US * sw_from + 1.0f);
        if (p < 1.0f) {
            sw_m = sw_from * (1.0f - p);
            list_meta(sw_m, sw_m); /* the old label fades out with its list */
            return; /* old rows stay bound and where they were */
        }
        sw_cat = s_selected, sw_phase = 2, sw_t = tnow, sw_m = 0.0f;
        set_label(); /* the new name, fading in with its list */
    }
    float sw_x = 0.0f;
    if (sw_phase == 2) {
        float p = (float)(tnow - sw_t) / SW_IN_US;
        if (p >= 1.0f) p = 1.0f, sw_phase = 0;
        float e = p * p * (3.0f - 2.0f * p);
        sw_m = e;
        sw_x = sw_dir * SW_SLIDE * (1.0f - e);
        list_meta(e, e);
        drawn = -1.0f; /* lay out every frame of the slide */
    }
    if (drawn_cat != s_selected) {
        for (int k = 0; k < ITEM_SLOTS; k++) bound[k] = -2;
    }
    if (fading) drawn = -1.0f, fading = 0; /* set again below while an icon still fades */
    if (drawn == s_item_scroll && drawn_cat == s_selected && drawn_dim == s_dim && drawn_fa == fa) return;
    drawn = s_item_scroll;
    drawn_dim = s_dim;
    drawn_fa = fa;
    /* opening a folder slides its apps in from the right, closing slides the
     * category list back in from the left */
    float xo = (s_open_folder ? 125.0f * (1.0f - fa) : -125.0f * fa) + sw_x;
    drawn_cat = s_selected;

    int glow_set = 0, sub_set = 0;
    static int sub_entry = -2, sub_gen = -1;
    if (s_empty) { /* PS3: an empty category says so */
        static int empty_shown = -1;
        int e = !show;
        if (e != empty_shown) {
            empty_shown = e;
            if (e) s_empty->SetString(paf::wstring(L"There are no items."));
            static int logged;
            if (e && !logged++) xs_log("empty list message shown");
        }
        s_empty->SetPos(snapf(ITEM_TEXT_X + ITEM_W / 2 + xo), snapf(ITEM_SEL_Y), 0.0f);
        s_empty->SetColor(1.0f, 1.0f, 1.0f, e ? 0.8f : 0.0f);
    }
    for (int k = 0; k < ITEM_SLOTS; k++) {
        ui::Text *t = s_items[k];
        ui::Widget *ic = s_item_icons[k];
        /* H9 ring slots (user): slot k always holds the entry at a position
         * == k (mod 9), so a scroll step re-binds one row (title, icon),
         * not all nine */
        int base = s_item - ITEMS_ABOVE;
        int pos = base + ((k - base) % ITEM_SLOTS + ITEM_SLOTS) % ITEM_SLOTS;
        int i = show ? cur_entry(pos) : -1;
        int valid = i >= 0;
        if (!valid) {
            if (bound[k] != -1) {
                if (t) t->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
                if (ic) ic->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
                /* test3(2) pool lines: a hidden row kept a 96 px category icon (36 KB, the
                 * 43 KB-free dip) or evicted cards (28 KB): it holds the rco folder instead */
                if (ic && s_folder_tex && s_folder_tex->get()) ic->SetTexture(*s_folder_tex);
                icon_ok[k] = 0;
                bound[k] = -1;
            }
            continue;
        }
        if (bound[k] != i) {
            s_rebinds++;
            fade_t[k] = 0;
            if (i >= ENTRY_CFG(0)) { /* an XMB Settings row: its text, the category's icon */
                s_row_ar[k] = 1.0f;
                wchar_t w[64];
                cfg_line(i - ENTRY_CFG(0), w);
                if (t) t->SetString(paf::wstring(w));
                if (ic && s_cat[s_selected]) {
                    intrusive_ptr<graph::Surface> c;
                    s_cat[s_selected]->GetTexture(c);
                    if (c.get()) ic->SetTexture(c);
                }
            } else if (i >= MAX_APPS) { /* a folder: its name, the shared RCO folder texture */
                s_row_ar[k] = 1.0f;
                wchar_t w[FOLDER_NAME];
                const char *n = s_folder_name[i - MAX_APPS - 1];
                int q = 0;
                for (; n[q] && q < FOLDER_NAME - 1; q++) w[q] = (wchar_t)(unsigned char)n[q];
                w[q] = 0;
                if (t) t->SetString(paf::wstring(w));
                if (s_folder_tex && !s_folder_tex->get() && s_crumb_icon) s_crumb_icon->GetTexture(*s_folder_tex); /* loaded late? */
                if (ic && s_folder_tex && s_folder_tex->get()) ic->SetTexture(*folder_tex());
                else if (ic && s_cat[s_selected]) { /* no folder art: the category's icon, never a stale game icon */
                    intrusive_ptr<graph::Surface> c;
                    s_cat[s_selected]->GetTexture(c);
                    if (c.get()) ic->SetTexture(c);
                }
            } else {
                if (t) t->SetString(paf::wstring(s_apps[i].title));
                graph::Surface *surf = ic ? app_icon(i) : NULL;
                icon_ok[k] = surf || icon_bad(i);
                if (surf && s_icon_fresh) fade_t[k] = tnow; /* just read: fade in; already cached: there at once */
                s_row_ar[k] = surf ? icon_aspect(i) : 1.0f;
                if (ic && surf) {
                    intrusive_ptr<graph::Surface> p(surf, true);
                    ic->SetTexture(p);
                } else if (ic && s_cat_lo && s_selected < NCAT_FIXED && s_cat_lo[s_selected].get()) {
                    ic->SetTexture(s_cat_lo[s_selected]); /* not loaded yet: the rco's 64 px category icon (never the 96 px copy, never the last app's) */
                } else if (ic && s_cat[s_selected]) {
                    intrusive_ptr<graph::Surface> c;
                    s_cat[s_selected]->GetTexture(c);
                    if (c.get()) ic->SetTexture(c);
                }
            }
            if (i >= MAX_APPS) icon_ok[k] = 1;
            bound[k] = i;
        }
        /* r: position relative to the selection, animated. PS3 carousel:
         * selected at ITEM_FOCUS_Y, the next ones below after a bigger gap,
         * the previous one above the category bar. */
        float r = pos - s_item_scroll;
        float y;
        if (r >= 1.0f) y = ITEM_BELOW1_Y - (r - 1.0f) * ITEM_STEP;
        else if (r >= 0.0f) y = ITEM_SEL_Y + (ITEM_BELOW1_Y - ITEM_SEL_Y) * r;
        else if (r > -1.0f) y = ITEM_SEL_Y + (ITEM_ABOVE_Y - ITEM_SEL_Y) * (-r);
        else y = ITEM_ABOVE_Y + (-r - 1.0f) * ITEM_STEP;
        float d = r < 0 ? -r : r;
        float f = d > 1.0f ? 0.0f : 1.0f - d; /* 1 = selected */
        float box = ITEM_BOX_UNFOCUS + (ITEM_BOX_FOCUS - ITEM_BOX_UNFOCUS) * f;
        float scale = box / ITEM_ICON_PX; /* the glow: the square box */
        float ar = 1.0f; /* every icon the same round shape in the PS3 box */
        float sx = (ar >= 1.0f ? box : box * ar) / ITEM_ICON_PX, sy = (ar >= 1.0f ? box / ar : box) / ITEM_ICON_PX;
        float gx = scale, gy = scale; /* the glow */
        if (s_icon_card) { /* XMB Style: every app row the same 80x45 card on the same 16:9 quad, 2x when selected */
            float cw = CARD_W + CARD_W * f, ch = cw * (CARD_H / CARD_W);
            if (s_row_ar[k] > 1.3f) sx = gx = cw / ITEM_ICON_PX, sy = gy = ch / ITEM_ICON_PX;
            else sx = sy = gx = gy = ch / ITEM_ICON_PX; /* folders, settings rows (rco squares): the card's height, one scale */
        }
        /* PS3 (user's screenshot): focus 1, the rows below an even ~55% grey,
         * fading after the third; above the bar 0.45 */
        float alpha;
        if (r < 0.0f) alpha = 0.45f + 0.55f * f;
        else if (d <= 1.0f) alpha = 0.55f + 0.45f * f;
        else if (d <= 3.0f) alpha = 0.55f;
        else if (d <= 4.0f) alpha = 0.55f - 0.2f * (d - 3.0f);
        else alpha = 0.35f;
        if (pos != s_item) alpha *= 1.0f - DIM_FADE * s_dim;
        if (t) {
            float ts = 1.0f + (ITEM_TEXT_ACTIVE - 1.0f) * f;
            /* scaling is about the widget's centre: keep the left edge put */
            t->SetPos(snapf(ITEM_TEXT_X + ITEM_W / 2 * ts + xo), snapf(y), 0.0f);
            t->SetScale(ts, ts, 1.0f);
            t->SetColor(1.0f, 1.0f, 1.0f, alpha);
        }
        if (ic) {
            float fi = 1.0f;
            if (fade_t[k]) {
                fi = (float)(tnow - fade_t[k]) / 150000.0f;
                if (fi >= 1.0f) fi = 1.0f, fade_t[k] = 0;
                else fading = 1;
            }
            ic->SetPos(snapf(SEL_X + xo), snapf(y), 0.0f); /* whole pixels, as the titles: no half-pixel wobble between them */
            ic->SetScale(sx, sy, 1.0f);
            /* #8, PS3: no stand-in icon while it is read, and none fading in:
             * nothing until the real icon is there, then it is there */
            ic->SetColor(1.0f, 1.0f, 1.0f, icon_ok[k] ? 0.92f * alpha * fi * fi * (3.0f - 2.0f * fi) : 0.0f); /* PS3: icons never fully solid */
        }
        if (s_sub && pos == s_item && !s_sub_off) {
            if (i != sub_entry || s_lists_gen != sub_gen) {
                wchar_t w[48];
                sub_line(i, w);
                s_sub->SetString(paf::wstring(w));
                if (sub_entry == -2) xs_log("sub line: on");
                sub_entry = i, sub_gen = s_lists_gen;
            }
            s_sub->SetPos(snapf(ITEM_TEXT_X + ITEM_W / 2 + xo), snapf(y - 26.0f), 0.0f);
            s_sub->SetColor(0.92f, 0.92f, 0.92f, f * f);
            sub_set = 1;
        }
        if (s_glow && pos == s_item) { /* follows the selected row; fades out as it scrolls away */
            s_glow->SetPos(snapf(SEL_X + xo), snapf(y), 0.0f);
            s_glow->SetScale(gx, gy, 1.0f);
            s_glow->SetColor(1.0f, 1.0f, 1.0f, icon_ok[k] ? 0.55f * f * (1.0f - DIM_FADE * s_dim) : 0.0f); /* #8: no glow blob before its icon */
            glow_set = 1;
        }
    }
    if (s_sub && !sub_set) s_sub->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    static int fade_logged;
    if (!fade_logged++) xs_log("icons: no stand-in, late icons fade in 150 ms, selected row read first");
    if (s_glow) { /* Hide(), not alpha 0: a hidden plane costs no fill */
        static int glow_shown = -1;
        if (glow_set != glow_shown) glow_set ? s_glow->Show() : s_glow->Hide(), glow_shown = glow_set;
    }
}

static int s_launch_frames; /* >0 while a launch is under way */
/* #19: PS3 launch handoff - the XMB fades out (it was cut in one frame, both
 * clocks seen together for a frame on the video); frame() finishes the fade
 * and hides the page, even once SceShell has left the home screen */
#define LAUNCH_FADE_US 200000
static uint64_t s_launch_fade_t;
#define RETURN_FADE_US 200000
static uint64_t s_return_fade_t; /* #20: the fade-in back home */
static int s_intro_done; /* the coldboot intro has run: later shows fade in */
static int s_intro_fading; /* the intro has begun: before it the XMB is invisible, so no input */
static void launch_fade_out(void) {
    if (s_page) s_launch_fade_t = now_us();
}
static void launch_failed(void) { /* the XMB back at once, solid */
    s_launch_fade_t = 0, s_launch_frames = 0;
    if (s_page) s_page->SetMetaAlpha(1.0f), s_page->Show();
}

/* an installed app must have something to run: without eboot.bin the Vita
 * shows "could not find the application" */
static int app_runnable(int app) {
    if (s_apps[app].system) return 1;
    char p[64];
    SceIoStat st;
    sceClibSnprintf(p, sizeof p, "ux0:app/%s/eboot.bin", s_apps[app].id);
    return sceIoGetstat(p, &st) >= 0;
}

/* One documented flag, one request: retrying with other flags showed the
 * system's error dialog for the first try and could stack launches. */
static int s_la_app = -1; /* app whose LiveArea the XMB opened */

/* Back to the XMB when a title the XMB started closes (Return-to-Launcher's
 * method: the title's process, which stays alive while it is suspended).
 * Gone for 1.5 s = closed (RetroArch restarts itself once at launch). */
#define WATCH_POLL_US 200000
#define WATCH_GONE_US 1500000
#define WATCH_START_US 60000000 /* it must start within 60 s (LiveArea first) */
static const char *s_watch_id; /* 9-char title ID, or NULL */
static int s_watch_seen, s_watch_cancel;
static uint64_t s_watch_t, s_watch_gone;
static void watch_arm(const char *id) {
    s_watch_id = id, s_watch_seen = 0, s_watch_cancel = 0;
    s_watch_t = now_us(), s_watch_gone = 0;
    xs_log("watch: %.9s started from the XMB", id);
}

static int try_uri(const char *uri) {
    int r = sceAppMgrLaunchAppByUri(0x20000, uri);
    xs_log("uri %s: 0x%08X", uri, r);
    return r;
}

/* direct: start the app. Otherwise open its LiveArea, as tapping a bubble
 * does (picture, Start, trophies, update), and the app starts from there. */
static void cfg_inplace_open(void);
/* Emu4Vita++'s encoding (RetroFlow emu4_uri_encode): all but A-Z a-z 0-9 - _ . ~ : / as %XX */
static int uri_encode(char *d, int n, const char *s) {
    int k = 0;
    for (; *s && k < n - 4; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~' || c == ':' || c == '/')
            d[k++] = (char)c;
        else
            k += sceClibSnprintf(d + k, n - k, "%%%02X", c);
    }
    d[k] = 0;
    return k;
}
static void launch_app(int app, int direct) {
    if (app < 0) return;
    if (s_apps[app].system == 2) {
        cfg_inplace_open();
        return;
    }
    { /* test3(2): direct starts failed (the LiveArea opened) while VitaShell was suspended: what runs at each start, read once */
        SceInt32 ids[8];
        int n = sceAppMgrGetRunningAppIdListForShell(ids, 8), m = 0;
        char names[64];
        names[0] = 0;
        for (int k = 0; k < n && k < 8; k++) {
            char tid[16] = {0};
            if (sceAppMgrGetNameById(ids[k], tid) < 0) continue;
            m += sceClibSnprintf(names + m, sizeof names - m, "%s%.9s", m ? " " : "", tid);
            if (m >= (int)sizeof names - 12) break;
        }
        xs_log("launch: %s (%s), running now: %s", s_apps[app].id, direct ? "direct" : "LiveArea", m ? names : "nothing");
    }
    if (s_apps[app].system == 3) { /* a ROM: RetroArch with core + content */
        int k = s_rom_of[app];
        const char *pick = s_emu[s_rom_core[k]];
        if (pick[0] == '#' && !sceClibStrstr(k_cores[s_rom_core[k]].ids, pick + 1))
            pick = ""; /* an app saved before p31 that doesn't take a game: the default instead */
        char first[1][EMU_LEN];
        if (!pick[0] && !rom_core_file(s_rom_core[k]) && emu_options(s_rom_core[k], first, 1))
            pick = first[0]; /* no RetroArch core (Dreamcast, DS...): the first emulator installed */
        if (pick[0] == '#' || pick[0] == '@') { /* a standalone emulator: the ROM as its parameter */
            char u[384];
            const char *tid = pick[0] == '@' ? "EMU4VPLUS" : pick + 1;
            if (pick[0] == '@') { /* RetroFlow: core and rom percent-encoded */
                int n = sceClibSnprintf(u, sizeof u, "psgm:play?titleid=EMU4VPLUS&core=");
                n += uri_encode(u + n, sizeof u - n, pick + 1);
                n += sceClibSnprintf(u + n, sizeof u - n, "&rom=");
                uri_encode(u + n, sizeof u - n, s_rom_path[k]);
            } else
                sceClibSnprintf(u, sizeof u, "psgm:play?titleid=%.9s&param=%s", tid, s_rom_path[k]);
            /* suspended, it would only resume and drop the game: closed first */
            if (s_running_app >= 0 && !sceClibStrncmp(s_apps[s_running_app].id, tid, 9)) {
                int d = sceAppMgrDestroyOtherApp();
                xs_log("rom: %s was suspended, closed 0x%08X", tid, d);
                sceKernelDelayThread(300 * 1000);
            }
            launch_fade_out();
            s_launch_frames = 1;
            int r = sceAppMgrLaunchAppByUri(0xFFFFF, u);
            xs_log("rom %s: 0x%08X", u, r);
            if (r < 0) launch_failed();
            if (r >= 0) watch_arm(tid);
            return;
        }
        char cf[40];
        if (pick[0]) sceClibSnprintf(cf, sizeof cf, "%s_libretro.self", pick);
        const char *core = pick[0] ? cf : rom_core_file(s_rom_core[k]);
        if (!core) {
            xs_log("rom %s: no %s core in ux0:app/RETROVITA", s_rom_path[k], k_cores[s_rom_core[k]].name);
            return;
        }
        char u[256];
        sceClibSnprintf(u, sizeof u, "psgm:play?titleid=RETROVITA&param=app0:/%s&param2=%s", core, s_rom_path[k]);
        /* a suspended RetroArch only resumes and drops the parameters: closed first */
        if (s_running_app >= 0 && !sceClibStrncmp(s_apps[s_running_app].id, "RETROVITA", 9)) {
            int d = sceAppMgrDestroyOtherApp();
            xs_log("rom: RetroArch was suspended, closed 0x%08X", d);
            sceKernelDelayThread(300 * 1000);
        }
        launch_fade_out();
        s_launch_frames = 1;
        int r = sceAppMgrLaunchAppByUri(0xFFFFF, u); /* the flags RetroArch launchers (RetroFlow) use */
        xs_log("rom %s: 0x%08X", u, r);
        if (r < 0) launch_failed();
        if (r >= 0) watch_arm("RETROVITA");
        return;
    }
    if (!app_runnable(app)) {
        xs_log("launch %s: no eboot.bin, not launching", s_apps[app].id);
        return;
    }
    char uri[64];
    const char *sys = s_apps[app].system ? system_uri(s_apps[app].title) : NULL;
    /* fades out (#19); input stays off until SceShell has left the home screen */
    launch_fade_out();
    s_launch_frames = 1;
    int r = -1;
    if (sys && sceClibStrcmp(sys, "psgm:play?titleid=NPXS10015") == 0) {
        /* SceShell's own launch call, as its Settings bubble does: plain apps
         * can't start system apps (C2-12570-5), SceShell can */
        /* (its C2-12828-1 crash came from our old ScePaf hook, now gone) */
        r = sceAppMgrLaunchAppByName2ForShell("NPXS10015", NULL, NULL);
        xs_log("settings ForShell: 0x%08X", r);
        if (r < 0) r = try_uri("settings_dlg:");
        else if (!direct) s_la_app = app; /* lands on its LiveArea (p18): X there presses Start */
    } else if (sys) {
        r = try_uri(sys);
    } else if (!sceClibStrncmp(s_apps[app].id, "NPXS", 4)) {
        /* Sony's built-in apps (Friends, Calendar, Email...): psgm:open gives
         * "This operation is temporarily unavailable"; SceShell's own call
         * opens them, as for Settings. Some (Email, Calendar) land on their
         * LiveArea: X there must start them, so it is armed for this app.
         * Never psgm:play from that LiveArea: C2-12570-5 (p16, user). */
        r = sceAppMgrLaunchAppByName2ForShell(s_apps[app].id, NULL, NULL);
        xs_log("launch %s ForShell%s: 0x%08X", s_apps[app].id, direct ? " (from its LiveArea)" : "", r);
        if (r < 0 && !direct) {
            sceClibSnprintf(uri, sizeof uri, "psgm:play?titleid=%s", s_apps[app].id);
            r = try_uri(uri);
        }
        if (r >= 0 && !direct) s_la_app = app; /* X on its LiveArea starts it */
    } else {
        if (!direct) {
            sceClibSnprintf(uri, sizeof uri, "psgm:open?titleid=%s", s_apps[app].id);
            r = try_uri(uri);
        }
        if (r < 0) {
            sceClibSnprintf(uri, sizeof uri, "psgm:play?titleid=%s", s_apps[app].id);
            r = try_uri(uri);
        }
        if (r < 0 && direct) { /* a direct start refused (updating, no card...): its LiveArea says why */
            xs_log("launch: %s refused a direct start 0x%08X, opening its LiveArea", s_apps[app].id, r);
            sceClibSnprintf(uri, sizeof uri, "psgm:open?titleid=%s", s_apps[app].id);
            r = try_uri(uri);
        }
    }
    if (r < 0) launch_failed();
    if (r >= 0) watch_arm(s_apps[app].id);
}

static float s_scroll;
static void set_label(void);
#define STATE_PATH "ux0:data/psp2xmb/state.txt"
/* category steps only mark the state dirty; frame() writes it once the XMB
 * has been still for a moment (no file write on the UI thread per press) */
static int s_state_dirty;
static uint64_t s_state_t; /* time of the last move */
#define STATE_FLUSH_US 1500000

/* state.txt:
 *   "<category> <item>"            (first line, as before)
 *   "F <id> <category> <name>"     one per folder
 *   "A <TITLEID> <id>"             one per app in a folder */
static void save_state(void) {
    s_state_dirty = 0;
    Scratch s(16384); /* one "A <id> <folder>" line per filed app / ROM */
    if (!s.p) return;
    int n = sceClibSnprintf(s.p, s.n, "%d %d\n", s_selected, s_open_folder ? s_folder_ret : s_item);
    for (int k = 0; k < MAX_FOLDERS; k++)
        if (s_folder_name[k][0] && n + FOLDER_NAME + 16 < s.n)
            n += sceClibSnprintf(s.p + n, s.n - n, "F %d %d %s\n", k + 1, s_folder_cat[k], s_folder_name[k]);
    for (int i = 0; i < s_app_count; i++)
        if (folder_exists(s_folder_id[i]) && n + 20 < s.n) n += sceClibSnprintf(s.p + n, s.n - n, "A %s %d\n", s_apps[i].id, s_folder_id[i]);
    write_file(STATE_PATH, s.p, n);
}

static int parse_int(const char **p) {
    int v = 0;
    while (**p >= '0' && **p <= '9') v = v * 10 + (*(*p)++ - '0');
    return v;
}

/* ROMs in no folder go to their console's folder in Emulators, made when
 * missing ("NES", "SNES"...). Folders the user makes, renames or moves ROMs
 * into are kept: only unfiled ROMs are placed. */
static int folder_create(int cat, const char *name);
static void folders_changed(void);
static int console_folder(int id) { /* an auto-made console folder (named after a console, in Emulators) */
    if (id < 1 || id > MAX_FOLDERS || !s_folder_name[id - 1][0] || s_folder_cat[id - 1] != 7) return 0;
    for (int c = 0; c < NCORES; c++)
        if (!sceClibStrncmp(s_folder_name[id - 1], k_cores[c].name, FOLDER_NAME)) return 1;
    return 0;
}
static void rom_folders(void) {
    int made = 0, refiled = 0, dropped = 0;
    /* p28: a ROM filed in another console's folder (the old detection put
     * every .zip in Arcade) goes to its own; user folders are kept */
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].system == 3 && console_folder(s_folder_id[i]) &&
            sceClibStrncmp(s_folder_name[s_folder_id[i] - 1], k_cores[s_rom_core[s_rom_of[i]]].name, FOLDER_NAME))
            s_folder_id[i] = 0, refiled++;
    for (int i = 0; i < s_app_count; i++) {
        if (s_apps[i].system != 3 || s_folder_id[i]) continue;
        const char *name = k_cores[s_rom_core[s_rom_of[i]]].name;
        int id = 0;
        for (int k = 0; k < MAX_FOLDERS && !id; k++)
            if (s_folder_cat[k] == 7 && !sceClibStrncmp(s_folder_name[k], name, FOLDER_NAME)) id = k + 1;
        if (!id) id = folder_create(7, name), made += id != 0;
        if (id) s_folder_id[i] = (uint8_t)id;
    }
    for (int k = 1; k <= MAX_FOLDERS; k++) { /* console folders left empty (Arcade after p28) go */
        if (!console_folder(k)) continue;
        int n = 0;
        for (int i = 0; i < s_app_count && !n; i++) n = s_folder_id[i] == k;
        if (!n) s_folder_name[k - 1][0] = 0, dropped++;
    }
    if (made || refiled || dropped) xs_log("roms: %d console folders made, %d ROMs re-filed, %d empty console folders removed", made, refiled, dropped);
    if (s_roms_on) return;
    /* ROMs off: their console folders go when empty */
    for (int k = 0; k < MAX_FOLDERS; k++) {
        if (!s_folder_name[k][0] || s_folder_cat[k] != 7) continue;
        int console = 0, used = 0;
        for (int c = 0; c < ROM_CONSOLES; c++) console |= !sceClibStrncmp(s_folder_name[k], k_cores[c].name, FOLDER_NAME);
        for (int i = 0; i < s_app_count && !used; i++) used = s_folder_id[i] == k + 1;
        if (console && !used) s_folder_name[k][0] = 0, made = 1;
    }
    if (made) folders_changed();
}
static void load_state(void) {
    Scratch s(16384); /* one "A <id> <folder>" line per filed app / ROM */
    if (read_file(STATE_PATH, s) <= 0) return;
    const char *b = s.p;
    int c = parse_int(&b);
    if (*b == ' ') b++;
    int it = parse_int(&b);
    /* folders and their apps (lines after the first) */
    sce_paf_memset(s_folder_id, 0, sizeof s_folder_id);
    sce_paf_memset(s_folder_name, 0, sizeof s_folder_name);
    for (const char *l = b; *l;) {
        const char *e = l;
        while (*e && *e != '\n') e++;
        if (l[0] == 'F' && l[1] == ' ') {
            const char *q = l + 2;
            int id = parse_int(&q);
            if (*q == ' ') q++;
            int fc = parse_int(&q);
            if (*q == ' ') q++;
            if (id >= 1 && id <= MAX_FOLDERS && fc >= 0 && fc < NCAT && q < e) {
                int k = 0;
                for (; q + k < e && k < FOLDER_NAME - 1 && q[k] != '\r'; k++) s_folder_name[id - 1][k] = q[k];
                s_folder_name[id - 1][k] = 0;
                s_folder_cat[id - 1] = (uint8_t)fc;
            }
        } else if (l[0] == 'A' && l[1] == ' ' && e - l >= 13 && l[11] == ' ') {
            const char *q = l + 12;
            int id = parse_int(&q);
            for (int i = 0; i < s_app_count; i++)
                if (sceClibMemcmp(s_apps[i].id, l + 2, 9) == 0) {
                    s_folder_id[i] = (uint8_t)id;
                    break;
                }
        }
        l = *e ? e + 1 : e;
    }
    /* assignments to folders that don't exist are dropped */
    for (int i = 0; i < s_app_count; i++)
        if (s_folder_id[i] && !folder_exists(s_folder_id[i])) s_folder_id[i] = 0;
    rom_folders();
    build_lists(); /* folders on top, their apps out of the category lists */
    /* the cursor (first line), as before */
    if (c < 0 || c >= NCAT) return;
    if (s_start_cat >= 0) c = s_start_cat, it = 0; /* the chosen category, top row */
    if (cat_off(c)) c = 4;
    s_selected = c;
    s_item = it < s_list_n[c] ? it : 0;
    anim_snap(&s_item_anim, (float)s_item);
    anim_snap(&s_cat_anim, (float)cat_vpos(c));
    set_label();
}

/* folder changes are saved through the debounced state write */
static void folders_changed(void) {
    s_state_dirty = 1;
    s_state_t = now_us();
}

/* new folder in category cat; its id, or 0 when all 16 are in use */
static int folder_create(int cat, const char *name) {
    if (cat < 0 || cat >= NCAT) return 0;
    for (int k = 0; k < MAX_FOLDERS; k++)
        if (!s_folder_name[k][0]) {
            if (name && name[0]) {
                int i = 0;
                for (; name[i] && name[i] != '\n' && i < FOLDER_NAME - 1; i++) s_folder_name[k][i] = name[i];
                s_folder_name[k][i] = 0;
            } else {
                sceClibSnprintf(s_folder_name[k], FOLDER_NAME, "Folder %d", k + 1);
            }
            s_folder_cat[k] = (uint8_t)cat;
            folders_changed();
            return k + 1;
        }
    return 0;
}

static void folder_rename(int id, const char *name) {
    if (!folder_exists(id) || !name || !name[0]) return;
    int i = 0;
    for (; name[i] && name[i] != '\n' && i < FOLDER_NAME - 1; i++) s_folder_name[id - 1][i] = name[i];
    s_folder_name[id - 1][i] = 0;
    folders_changed();
}

/* app into folder id, or out of any folder with id 0 */
static void folder_assign(int app, int id) {
    if (app < 0 || app >= s_app_count || (id && !folder_exists(id))) return;
    s_folder_id[app] = (uint8_t)id;
    folders_changed();
}

/* the folder goes; its apps go back to folder 0 (their category's list) */
static void folder_delete(int id) {
    if (!folder_exists(id)) return;
    for (int i = 0; i < s_app_count; i++)
        if (s_folder_id[i] == id) s_folder_id[i] = 0;
    s_folder_name[id - 1][0] = 0;
    s_folder_cat[id - 1] = 0;
    folders_changed();
}

static int folder_items(int id) {
    int n = 0;
    for (int i = 0; i < s_app_count; i++) n += s_folder_id[i] == id;
    return n;
}

/* the app goes to the top of its list, cursor with it */
static void mark_played(int app) {
    if (app < 0 || s_apps[app].system == 2) return;
    s_apps[app].played = ++s_played_max;
    {
        alignas(8) char raw[64]; /* as update_clock: plain integers, no destructor */
        sce_paf_memset(raw, 0, sizeof raw);
        datetime::DateTime &dt = *reinterpret_cast<datetime::DateTime *>(raw);
        dt.Now();
        s_apps[app].pdate = (dt.year * 100 + dt.month) * 100 + dt.day;
    }
    save_played();
    build_lists();
    short *l = view_list();
    for (int i = 0; l && i < view_n(); i++)
        if (l[i] == app) s_item = i;
    anim_snap(&s_item_anim, (float)s_item);
}

static void folder_open(int id) {
    if (!folder_exists(id) || s_open_folder) return;
    if (s_crumb_icon && s_folder_tex && s_folder_tex->get()) s_crumb_icon->SetTexture(*folder_tex()), s_crumb_cfg = 0; /* this category's folder */
    s_folder_ret = s_item;
    s_open_folder = id;
    rebuild_flist();
    s_item = 0;
    anim_snap(&s_item_anim, 0.0f);
    anim_go(&s_fold_anim, 1.0f, FOLD_ANIM_MS);
    if (s_crumb) {
        wchar_t w[FOLDER_NAME];
        const char *n = s_folder_name[id - 1];
        int q = 0;
        for (; n[q] && q < FOLDER_NAME - 1; q++) w[q] = (wchar_t)(unsigned char)n[q];
        w[q] = 0;
        s_crumb->SetString(paf::wstring(w));
    }
    xs_log("folder %d open (%d apps), other categories fade out", id, s_flist_n);
}

static void cfg_inplace_open(void) {
    if (s_open_folder) return;
    s_folder_ret = s_item;
    if (s_crumb_icon) { /* user: XMB Settings' own icon on the crumb, not the folder (the focused row's, ring slot s_item mod 9) */
        intrusive_ptr<graph::Surface> c;
        ui::Widget *ic = s_item_icons[(s_item % ITEM_SLOTS + ITEM_SLOTS) % ITEM_SLOTS];
        if (ic) ic->GetTexture(c);
        if (c.get()) s_crumb_icon->SetTexture(c), s_crumb_cfg = 1;
        xs_log("xmb settings: crumb icon %s", c.get() ? "is the XMB Settings icon" : "missing, folder kept");
    }
    s_open_folder = FOLDER_CFG;
    s_cfg_group = -1;
    rebuild_flist();
    s_item = 0;
    anim_snap(&s_item_anim, 0.0f);
    anim_go(&s_fold_anim, 1.0f, FOLD_ANIM_MS);
    if (s_crumb) s_crumb->SetString(paf::wstring(L"XMB Settings"));
    xs_log("xmb settings: open in place (%d rows)", s_flist_n);
}

static void folder_close(void) {
    if (!s_open_folder) return;
    if (s_open_folder == FOLDER_CFG && s_cfg_group >= 0) { /* back to the groups, on this one */
        int g = s_cfg_group;
        s_cfg_group = -1;
        rebuild_flist();
        s_item = 0;
        for (int i = 0; i < s_flist_n; i++)
            if (s_flist[i] == ENTRY_CFG(CFG_GROUP0 + g)) s_item = i;
        anim_snap(&s_item_anim, (float)s_item);
        s_layout_gen++; /* p27: same row index, new contents - rebind every row */
        if (s_crumb) s_crumb->SetString(paf::wstring(L"XMB Settings"));
        xs_log("xmb settings: back to the groups");
        return;
    }
    int id = s_open_folder;
    s_open_folder = 0;
    s_flist_n = 0;
    /* back on the folder's own row */
    s_item = s_folder_ret;
    for (int i = 0; i < s_list_n[s_selected]; i++)
        if (s_list[s_selected][i] == ENTRY_FOLDER(id)) s_item = i;
    if (s_item >= s_list_n[s_selected]) s_item = s_list_n[s_selected] ? s_list_n[s_selected] - 1 : 0;
    anim_snap(&s_item_anim, (float)s_item);
    anim_go(&s_fold_anim, 0.0f, FOLD_ANIM_MS);
}

static void cfg_activate(int r);
static void launch_selected(void) {
    int c = cur_cfg(s_item);
    if (c >= 0) {
        cfg_activate(c);
        return;
    }
    int f = cur_folder(s_item);
    if (f) {
        folder_open(f);
        return;
    }
    int app = cur_app(s_item);
    if (app < 0) return;
    s_la_app = s_apps[app].system ? -1 : app; /* launch_app arms it for Sony's NPXS apps too */
    /* user: X on the suspended game resumes it at once. psgm:play on a
     * suspended title resumes it (launch_app: RetroArch "only resumes");
     * its LiveArea's Continue only took a finger */
    if (!s_apps[app].system && app == s_running_app) {
        xs_log("launch: %s is suspended, X resumes it (no LiveArea)", s_apps[app].id);
        launch_app(app, 1);
        mark_played(app);
        save_state();
        return;
    }
    /* X button: Starts the game (user) - ux0 games and apps only; Sony's
     * apps keep their own path (ForShell, X armed on their LiveArea) */
    if (s_la_skip && !s_apps[app].system) {
        static int logged;
        if (!logged++) xs_log("launch: X starts %s directly (LiveArea skipped)", s_apps[app].id);
        launch_app(app, 1);
    } else launch_app(app, 0);
    mark_played(app);
    save_state();
}

/* s_scroll: animated position of the bar, in icons (declared above) */

static void set_label(void) {
    wchar_t w[48];
    if (s_arrange == 2) w_copy(w, 48, L"<  "), w_cat_ascii(w, 48, cat_name(s_selected)), w_cat_ascii(w, 48, "  >");
    else if (s_arrange == 1) w_copy(w, 48, L"Arrange: "), w_cat_ascii(w, 48, cat_name(s_selected));
    else w_copy(w, 48, L""), w_cat_ascii(w, 48, cat_name(s_selected));
    if (s_label) s_label->SetString(paf::wstring(w));
}

/* Called every frame: eases the bar toward the selected category. The
 * selected icon is full size and bright, the others smaller and dimmed, as
 * on the PSP. */
static void layout_bar(void) {
    static float drawn = -1.0f; /* position last applied to the widgets */
    static int gen = -1;
    if (gen != s_layout_gen) gen = s_layout_gen, drawn = -1.0f;
    s_scroll = anim_val(&s_cat_anim);
    static float drawn_dim = -1.0f, drawn_fa = -1.0f;
    float fa = anim_val(&s_fold_anim);
    /* a swap in Arrange: the neighbour slides across in 150 ms */
    float sk = 0.0f;
    if (s_swap_t) {
        float t = (float)(now_us() - s_swap_t) / 150000.0f;
        if (t >= 1.0f) s_swap_t = 0, drawn = -1.0f;
        else sk = 1.0f - t * t * (3.0f - 2.0f * t), drawn = -1.0f;
    }
    static int drawn_arr = -1;
    if (s_arrange != drawn_arr) drawn_arr = s_arrange, drawn = -1.0f;
    if (s_scroll == drawn && s_dim == drawn_dim && fa == drawn_fa) return; /* nothing moved: leave the widgets alone */
    drawn = s_scroll;
    drawn_dim = s_dim;
    drawn_fa = fa;
    for (int i = 0; i < NCAT; i++) {
        if (!s_cat[i]) continue;
        if (cat_off(i)) {
            s_cat[i]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
            continue;
        }
        float vi = (float)cat_vpos(i) + s_cat_slide[i] * sk;
        float d = fabs_(vi - s_scroll);
        float f = d > 1.0f ? 0.0f : 1.0f - d; /* 1 = selected */
        float scale = CAT_SCALE_INACTIVE + (CAT_SCALE_ACTIVE - CAT_SCALE_INACTIVE) * f;
        float y = BAR_Y + (BAR_Y_ACTIVE - BAR_Y) * f;
        /* PS3 (user's screenshot): the selected category nearly solid, every
         * other one see-through grey, the far ones fading out */
        float alpha = d <= 1.0f ? 0.5f + 0.42f * f : d <= 3.0f ? 0.5f : d <= 4.0f ? 0.5f - 0.25f * (d - 3.0f) : 0.25f;
        /* #10, PS3: in a folder / XMB Settings the other categories fade out
         * (only the parent stays, stepped left); they stayed at 50% */
        if (i != s_selected) alpha *= (1.0f - DIM_FADE * s_dim) * (1.0f - fa);
        float fx = 0.0f; /* in a folder: the category steps 128 px left, 0.83x */
        if (i == s_selected) fx = -128.0f * fa, scale *= 1.0f - 0.17f * fa;
        if (s_arrange == 2 && i == s_selected) scale *= 1.15f, y += 8.0f, alpha = 1.0f; /* lifted: being carried */
        else if (s_arrange && i != s_selected) alpha *= 0.7f;
        s_cat[i]->SetPos(SEL_X + (vi - s_scroll) * STEP_X + fx, y, 0.0f);
        s_cat[i]->SetScale(scale, scale, 1.0f);
        s_cat[i]->SetColor(1.0f, 1.0f, 1.0f, alpha);
    }
    if (s_label) s_label->SetPos(snapf(SEL_X), snapf(CAT_LABEL_Y), 0.0f), s_label->SetColor(1.0f, 1.0f, 1.0f, 1.0f - fa);
    /* breadcrumb (user): the folder icon keeps the focused row's size and
     * slides from its row (SEL_X) to screen x 158, on the opened list's
     * focus line, so it lines up with the first item; no "<" */
    {
        float cx = SEL_X + (158.0f - 480.0f - SEL_X) * fa, cs = ITEM_BOX_FOCUS / 64.0f;
        static int logged;
        if (fa >= 1.0f && !logged++) xs_log("folder crumb: %d px at x %d, no chevron", (int)ITEM_BOX_FOCUS, (int)cx);
        if (s_crumb_cfg && fa < 0.01f && s_crumb_icon && s_folder_tex && s_folder_tex->get()) s_crumb_icon->SetTexture(*folder_tex()), s_crumb_cfg = 0;
        if (s_crumb_icon) s_crumb_icon->SetPos(cx, ITEM_SEL_Y, 0.0f), s_crumb_icon->SetScale(cs, cs, 1.0f), s_crumb_icon->SetColor(1.0f, 1.0f, 1.0f, 0.92f * fa);
        if (s_crumb) s_crumb->SetPos(cx, ITEM_SEL_Y - ITEM_BOX_FOCUS / 2 - 12.0f, 0.0f), s_crumb->SetColor(1.0f, 1.0f, 1.0f, fa);
    }
}

/* ---------- PS3-style background: the selected game's pic0 ---------- */

static ui::Widget *s_bg;
static intrusive_ptr<graph::Surface> *s_bg_surf;
static int s_bg_app = -1;     /* app whose picture is on s_bg */
static float s_bg_alpha, s_bg_drawn = -1.0f;
static int s_rest_frames;     /* frames the selection has not moved */
static int s_bg_wait_gen = -1, s_bg_wait_app = -1;

static ui::Widget *s_dim_plane;
static void update_dim(void) {
    static uint64_t t_last;
    static float drawn = -1.0f;
    uint64_t now = now_us();
    float dt = t_last ? (now - t_last) * 1e-6f : 0.0f;
    t_last = now;
    if (dt > 0.05f) dt = 0.05f;
    float target = s_opt_open ? 1.0f : 0.0f;
    s_dim += (target - s_dim) * (1.0f - exp_neg(dt * (1.0f / 0.07f))); /* tau 70 ms */
    if (fabs_(target - s_dim) < 0.01f) s_dim = target;
    if (s_dim_plane && s_dim != drawn) {
        drawn = s_dim;
        s_dim_plane->SetColor(0.0f, 0.0f, 0.0f, 0.45f * s_dim);
    }
}

/* C1: PS3-style date and time, top right under the Vita's own status bar
 * (which stays: hiding it would touch launch/Quick Menu ordering). Polled
 * every 2 s, SetString only when the minute changes. */
extern "C" int scePowerGetBatteryLifePercent(void);
/* sfx.cpp: PS3 sounds, played by their own thread (never blocks a frame) */
enum { SFX_CURSOR, SFX_DECIDE, SFX_CANCEL, SFX_OPTION, SFX_CATEGORY, SFX_OK, SFX_NG };
extern "C" void sfx_play(int id);
extern "C" void sfx_start(void);
extern "C" void sfx_enable(int on);
extern "C" void sfx_volume(int level);
static int s_sfx_on = 1;
static ui::Text *s_clock;
static void wave_clock_tick(int month, int day, int hour, int minute);
static ui::Widget *s_clock_line;
/* OLED care: the clock band (text + line) steps around an 8-step loop, one
 * step a minute, at most 3 px each way, so its glyph edges never sit on
 * the same pixels for hours. Off: the base place (text ends at screen x 944). */
static void clock_place(int minute_of_day) {
    static const signed char k_drift[8][2] = {{0, 0}, {2, 1}, {3, 0}, {2, -1}, {0, -2}, {-2, -1}, {-3, 0}, {-2, 1}};
    static int placed = -2;
    int i = s_oled ? minute_of_day & 7 : -1;
    if (i == placed) return;
    if (s_oled && placed < 0) xs_log("oled: clock drift on, step %d", i);
    placed = i;
    float dx = i >= 0 ? (float)k_drift[i][0] : 0.0f, dy = i >= 0 ? (float)k_drift[i][1] : 0.0f;
    if (s_clock) s_clock->SetPos(944.0f - 140.0f - 480.0f + dx, 272.0f - 52.0f + dy, 0.0f);
    if (s_clock_line) s_clock_line->SetPos(944.0f - 110.0f - 480.0f + dx, 272.0f - 66.0f + dy, 0.0f);
}
static void update_clock(void) {
    static uint64_t next;
    static int shown = -1;
    if (!s_clock) return;
    uint64_t now = now_us();
    if (now < next && !s_clock_force) return;
    next = now + 2000000;
    /* a plain stack buffer, room to spare in case paf's object is bigger
     * than the header says; its fields are plain integers (no destructor run) */
    alignas(8) char raw[64];
    sce_paf_memset(raw, 0, sizeof raw);
    datetime::DateTime &dt = *reinterpret_cast<datetime::DateTime *>(raw);
    dt.Now();
    int bat = scePowerGetBatteryLifePercent(); /* user-approved ScePower */
    if (bat < 0 || bat > 100) bat = -1;
    if (!s_bat_on) bat = -1;
    int key = (((dt.month * 32 + dt.day) * 24 + dt.hour) * 60 + dt.minute) * 128 + (bat + 1);
    if (key == shown && !s_clock_force) return;
    s_clock_force = 0;
    if (shown == -1) xs_log("clock: battery %d%%", bat);
    shown = key;
    wave_clock_tick(dt.month, dt.day, dt.hour, dt.minute);
    clock_place(dt.hour * 60 + dt.minute);
    int h = dt.hour % 12;
    char b[32];
    int n = sceClibSnprintf(b, sizeof b, "%d/%d  %d:%02d %s", dt.month, dt.day, h ? h : 12, dt.minute, dt.hour < 12 ? "AM" : "PM");
    if (bat >= 0 && n > 0 && n < (int)sizeof b) sceClibSnprintf(b + n, sizeof b - n, "  %d%%", bat);
    wchar_t w[32];
    int i = 0;
    for (; b[i] && i < 31; i++) w[i] = (wchar_t)(unsigned char)b[i];
    w[i] = 0;
    s_clock->SetString(paf::wstring(w));
}

static void update_background(void) {
    if (!s_bg) return;
    /* backgrounds parked for now (480x272 didn't show; 240x136 too blurry) */
    int want = -1;
    float target = want >= 0 && want == s_bg_app ? 0.85f : 0.0f;
    /* new picture only once the old one has faded out; one try per app */
    if (want >= 0 && want != s_bg_app && s_bg_alpha < 0.02f && (s_bg_wait_gen != s_cache_gen || s_bg_wait_app != want)) {
        s_bg_wait_app = want;
        if (!s_bg_surf) {
            s_bg_surf = (intrusive_ptr<graph::Surface> *)sce_paf_malloc(sizeof *s_bg_surf);
            if (s_bg_surf) sce_paf_memset(s_bg_surf, 0, sizeof *s_bg_surf);
        }
        if (s_bg_surf) {
            char cache[32];
            bg_cache_name(want, cache, sizeof cache);
            *s_bg_surf = intrusive_ptr<graph::Surface>(); /* the plane keeps the old one until replaced */
            *s_bg_surf = load_cached(cache);
        }
        if (s_bg_surf && s_bg_surf->get()) {
            s_bg->SetTexture(*s_bg_surf);
            s_bg_app = want;
        } else {
            /* not converted yet: try again once the cache thread moved on */
            s_bg_app = -1;
            s_bg_wait_gen = s_cache_gen;
        }
    }
    /* time-based ease: tau 130 ms (= the old 0.12 per frame at 60 fps) */
    static uint64_t bg_t;
    uint64_t now = now_us();
    float dt = bg_t ? (now - bg_t) * 1e-6f : 0.0f;
    bg_t = now;
    if (dt > 0.05f) dt = 0.05f;
    s_bg_alpha += (target - s_bg_alpha) * (1.0f - exp_neg(dt * (1.0f / 0.13f)));
    if (fabs_(target - s_bg_alpha) < 0.005f) s_bg_alpha = target;
    if (s_bg_alpha != s_bg_drawn) {
        s_bg->SetColor(1.0f, 1.0f, 1.0f, s_bg_alpha);
        s_bg_drawn = s_bg_alpha;
    }
}

/* ---------- Options panel (Triangle): "Move to" a category ---------- */

#define OPT_ROWS 10 /* Start, Information, Move to x8 */
static ui::Widget *s_opt_bg;
static ui::Text *s_opt_title, *s_opt_rows[OPT_ROWS];
/* PS3 list focus: rows never shift; a soft white glow (RCO xmb_opt_glow)
 * sits behind the selected one and breathes. opt_draw places it; the frame
 * only changes its alpha (opt_glow_pulse). */
static ui::Widget *s_opt_glow;
static float s_opt_glow_y = -1000.0f; /* < -999: hidden */
static void opt_glow_pulse(void) {
    if (!s_opt_glow || s_opt_glow_y < -999.0f) return;
    /* breathing: smoothstep of a triangle wave, 1.6 s period, alpha .16 .. .34 */
    float t = (float)(now_us() % 1600000) / 1600000.0f, tri = t < 0.5f ? t * 2.0f : 2.0f - t * 2.0f;
    float s = tri * tri * (3.0f - 2.0f * tri);
    s_opt_glow->SetColor(1.0f, 1.0f, 1.0f, 0.16f + 0.18f * s);
}
static int s_opt_sel, s_opt_app = -1; /* s_opt_open: declared with s_dim */

void w_copy(wchar_t *d, int n, const wchar_t *a) {
    int i = 0;
    for (; a && a[i] && i < n - 1; i++) d[i] = a[i];
    d[i] = 0;
}
static void w_cat_ascii(wchar_t *d, int n, const char *a) {
    int i = 0;
    while (d[i]) i++;
    for (int k = 0; a[k] && i < n - 1; k++) d[i++] = (wchar_t)(unsigned char)a[k];
    d[i] = 0;
}

/* ---------- the side panel: Options (Triangle) and XMB Settings ----------
 * modes: OPT_MENU (Start / Information / Move to... / Hide), OPT_INFO,
 * OPT_MOVE (the categories), OPT_CFG (XMB Settings), OPT_HIDDEN (hidden apps) */
enum { OPT_MENU, OPT_INFO, OPT_MOVE, OPT_CFG, OPT_HIDDEN, OPT_FOLDER, OPT_WAVE, OPT_NAME, OPT_EMU, OPT_UCAT, OPT_UCAT_ITEM, OPT_SELECT, OPT_WAVE_EDIT, OPT_WAVE_RGB, OPT_RESET, OPT_SHOWHIDE, OPT_UCAT_ICON, OPT_UCAT_APPS };
/* OPT_MENU rows depend on what Triangle was pressed on */
enum { A_START, A_INFO, A_MOVE, A_TO_FOLDER, A_OUT_FOLDER, A_HIDE, A_OPEN, A_RENAME, A_NEW_FOLDER, A_DEL_FOLDER, A_DELETE, A_DEL_CAT, A_LIVEAREA };
static int s_opt_folder; /* folder the panel is about (Triangle on a folder row), 0 = an app */
static int menu_actions(int *a) {
    int n = 0;
    if (s_opt_folder) a[n++] = A_OPEN, a[n++] = A_RENAME, a[n++] = A_NEW_FOLDER, a[n++] = A_DEL_FOLDER;
    else if (s_open_folder) a[n++] = A_START, a[n++] = A_INFO, a[n++] = A_OUT_FOLDER, a[n++] = A_HIDE;
    else a[n++] = A_START, a[n++] = A_INFO, a[n++] = A_MOVE, a[n++] = A_TO_FOLDER, a[n++] = A_HIDE;
    /* X skips the LiveArea (user): Triangle still opens it, games and apps only */
    if (s_la_skip && !s_opt_folder && s_opt_app >= 0 && s_apps[s_opt_app].system == 0) {
        for (int i = n; i > 1; i--) a[i] = a[i - 1];
        a[1] = A_LIVEAREA, n++; /* right under Start */
    }
    /* ux0:app games and homebrew only, never Sony's apps or the suspended one */
    if (!s_opt_folder && s_opt_app >= 0 && s_apps[s_opt_app].system == 0 && s_opt_app != s_running_app) a[n++] = A_DELETE;
    /* user: a custom category can be deleted from the XMB itself */
    if (!s_open_folder && s_selected >= NCAT_FIXED && cat_exists(s_selected)) a[n++] = A_DEL_CAT;
    return n;
}
static const wchar_t *const k_action_names[] = {L"Start", L"Information", L"Move to...", L"Move to Folder...", L"Remove from Folder",
                                                L"Hide", L"Open", L"Rename", L"Create Folder", L"Delete Folder", L"Delete", L"Delete Category", L"Open LiveArea"};
/* OPT_FOLDER rows: "Create Folder", then this category's folders */
static int folder_at(int k) {
    for (int i = 0; i < MAX_FOLDERS; i++)
        if (s_folder_name[i][0] && s_folder_cat[i] == s_selected && k-- == 0) return i + 1;
    return 0;
}
static int folders_in_cat(void) {
    int n = 0;
    for (int i = 0; i < MAX_FOLDERS; i++) n += s_folder_name[i][0] && s_folder_cat[i] == s_selected;
    return n;
}
/* Folder naming: the XMB's own on-screen keyboard in the side panel
 * (OPT_NAME). SceShell has no text_box widget (RCO and factory both 0x0 on
 * hardware), so its IME can't be opened from here. */
static int s_name_folder; /* folder being named, 0 = keyboard down */
static int s_name_cat = -1; /* custom category slot being named, -1 = none */
#define OSK_MAX 20
static char s_osk_buf[OSK_MAX + 1];
static int s_osk_len, s_osk_col, s_osk_upper;
static const char *const k_osk[5] = {"ABCDEFGHI", "JKLMNOPQR", "STUVWXYZ.", "123456789", "0-'&!?/+:"};
static const char *const k_osk_keys[4] = {"Space", "a / A", "Delete", "Done"};
static int osk_cols(int r) { return r < 5 ? 9 : 4; }
static void lists_changed(void);
/* Rename cycles the preset names: "Folder N", Games, Homebrew, PSP / PS1, Favorites */
static void folder_cycle_name(int id) {
    static const char *const presets[] = {"Games", "Homebrew", "PSP / PS1", "Favorites"};
    char deflt[16];
    sceClibSnprintf(deflt, sizeof deflt, "Folder %d", id);
    const char *cur = s_folder_name[id - 1];
    int at = -1; /* -1 = "Folder N" or anything else */
    for (int i = 0; i < 4; i++)
        if (!sceClibStrncmp(cur, presets[i], FOLDER_NAME)) at = i;
    folder_rename(id, at + 1 < 4 ? presets[at + 1] : deflt);
}
static int s_opt_mode, s_opt_top; /* s_opt_top: first row shown (scrolling lists) */

/* (s_cat_hidden: declared with the category bar) */
#define XS_SETTINGS_PATH "ux0:data/psp2xmb/settings.txt"
/* wave colorways (wave.cpp k_tints): 0 = Silver (default); XMB Settings > Wave */
extern "C" int wave_apply(int preset, float secs);
extern "C" void wave_set_ribbon_off(int off);
extern "C" void wave_custom_rgb(int slot, int part, float *rgb);
extern "C" unsigned scePafGraphicsCurrentWave; /* paf_wave_stub.S: >= 0x20 = no wave up yet */
extern "C" int wave_preset_count(void);
extern "C" const char *wave_preset_key(int i);
extern "C" const char *wave_preset_name(int i);
extern "C" int wave_preset_stock(int i);
extern "C" int wave_preset_auto(int i);
extern "C" void wave_set_clock(int month, int day, int hour, int minute);
extern "C" void wave_preset_rgb(int i, float *rgb);
static int s_wave_preset = 1; /* PS3 Black; 0 = Original (Sony), 2.. months, then Custom 1-3 */
extern "C" void wave_custom_set(const uint8_t *rgb27);
extern "C" const uint8_t *wave_custom_default(int slot);
extern "C" int wave_preset_custom(int i); /* its slot 0-2, or -1 */
/* Custom 1-3 colours: 3 x (sky, horizon, ribbon) RGB, paf heap, made when
 * first edited or loaded; settings.txt "wavec <slot> <26 hex>" (18: old,
 * colours only). A slot: sky, horizon, ribbon RGB, then shine, glow,
 * height, speed (128 = the PS3 Black shape; glow 0 = none) */
#define WC 14 /* + saturation (byte 13) */
static uint8_t *s_wavec;
static int s_wpart; /* OPT_WAVE_RGB: 0 sky, 1 horizon, 2 ribbon */
static int s_wave_applied = -1; /* slots our preset is on, < 0: none */
static int s_wedit = -1, s_wedit_dirty; /* slot in the editor; a value moved, not applied yet */
static uint64_t s_wedit_t;
static uint8_t *wavec(void) {
    if (!s_wavec && (s_wavec = (uint8_t *)sce_paf_malloc(3 * WC)) != NULL) {
        for (int k = 0; k < 3; k++) {
            sceClibMemcpy(s_wavec + k * WC, wave_custom_default(k), 9);
            s_wavec[k * WC + 9] = 128, s_wavec[k * WC + 10] = 0, s_wavec[k * WC + 11] = 128, s_wavec[k * WC + 12] = 128;
            s_wavec[k * WC + 13] = 128;
        }
        wave_custom_set(s_wavec);
    }
    return s_wavec;
}
/* settings.txt is written once the XMB has rested 1.5 s, or on leaving home:
 * no card write on the UI thread per toggle / Colour step */
static int s_settings_dirty;
static uint64_t s_settings_t;
static void save_settings_now(void);
static void save_settings(void) { s_settings_dirty = 1, s_settings_t = now_us(); }
static void save_settings_now(void) {
    s_settings_dirty = 0;
    char b[1024]; /* + one emu line per console, + custom categories */
    int n = 0;
    for (int c = 0; c < NCAT; c++)
        if (s_cat_hidden[c]) n += sceClibSnprintf(b + n, sizeof b - n, "hide %c\n", (char)('0' + c));
    if (s_start_cat < 0) n += sceClibSnprintf(b + n, sizeof b - n, "start_cat -1\n");
    else n += sceClibSnprintf(b + n, sizeof b - n, "start_cat %c\n", (char)('0' + s_start_cat));
    for (int j = 0; j < UCATS; j++) /* "ucat <slot> <icon> <name>" */
        if (cat_exists(NCAT_FIXED + j))
            n += sceClibSnprintf(b + n, sizeof b - n, "ucat %c %c %s\n", (char)('0' + NCAT_FIXED + j), (char)('0' + s_ucat_icon[j]), s_ucat_name[j]);
    n += sceClibSnprintf(b + n, sizeof b - n, "wave %s\n", wave_preset_key(s_wave_preset));
    for (int k = 0; k < 3 && s_wavec; k++) {
        n += sceClibSnprintf(b + n, sizeof b - n, "wavec %d ", k);
        for (int j = 0; j < WC; j++) n += sceClibSnprintf(b + n, sizeof b - n, "%02x", s_wavec[k * WC + j]);
        b[n++] = 10;
    }
    if (s_sub_off) n += sceClibSnprintf(b + n, sizeof b - n, "subline 0\n");
    if (s_oled) n += sceClibSnprintf(b + n, sizeof b - n, "oled 1\n");
    if (s_la_skip) n += sceClibSnprintf(b + n, sizeof b - n, "laskip 1\n");
    if (!s_icon_card) n += sceClibSnprintf(b + n, sizeof b - n, "iconvita 1\n");
    if (s_icon_set) n += sceClibSnprintf(b + n, sizeof b - n, "icons theme\n");
    if (s_log_verbose) n += sceClibSnprintf(b + n, sizeof b - n, "log debug\n");
    n += sceClibSnprintf(b + n, sizeof b - n, "sfx %d\n", s_sfx_on);
    n += sceClibSnprintf(b + n, sizeof b - n, "sort %d\nvolume %d\nbattery %d\nidle %d\n", s_sort_az, s_vol_level, s_bat_on, s_idle_opt);
    n += sceClibSnprintf(b + n, sizeof b - n, "roms %d\n", s_roms_on);
    if (s_select_act) n += sceClibSnprintf(b + n, sizeof b - n, "select %s\n", s_select_act);
    for (int c = 0; c < ROM_CONSOLES; c++)
        if (s_emu[c][0]) n += sceClibSnprintf(b + n, sizeof b - n, "emu %d %s\n", c, s_emu[c]);
    n += sceClibSnprintf(b + n, sizeof b - n, "order ");
    for (int r = 0; r < NCAT; r++) b[n++] = (char)('0' + cat_at_rank(r));
    b[n++] = '\n';
    SceUID fd = sceIoOpen(XS_SETTINGS_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) sceIoWrite(fd, b, n), sceIoClose(fd);
}
static void load_settings(void) {
    char b[1024] = {0}; /* as written: it was 384, the end (order) got cut */
    SceUID fd = sceIoOpen(XS_SETTINGS_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    sceIoRead(fd, b, sizeof b - 1);
    sceIoClose(fd);
    for (char *l = b; *l; l++)
        if (l[0] == 'h' && l[1] == 'i' && l[2] == 'd' && l[3] == 'e' && l[4] == ' ' && l[5] >= '0' && l[5] < '0' + NCAT &&
            l[5] != '0' && l[5] != '4')
            s_cat_hidden[l[5] - '0'] = 1;
    for (char *l = b; *l; l++)
        if (sceClibStrncmp(l, "start_last 0", 12) == 0) s_start_cat = 4; /* old key: Game */
        else if (sceClibStrncmp(l, "start_cat ", 10) == 0) s_start_cat = l[10] >= '0' && l[10] < '0' + NCAT ? l[10] - '0' : -1;
    for (char *l = b; *l; l++)
        if (sceClibStrncmp(l, "sfx ", 4) == 0) s_sfx_on = l[4] != '0';
    for (char *l = b; *l; l++) {
        if (sceClibStrncmp(l, "sort ", 5) == 0) s_sort_az = l[5] == '1';
        if (sceClibStrncmp(l, "volume ", 7) == 0 && l[7] >= '0' && l[7] <= '2') s_vol_level = l[7] - '0';
        if (sceClibStrncmp(l, "battery ", 8) == 0) s_bat_on = l[8] != '0';
        if (sceClibStrncmp(l, "idle ", 5) == 0 && l[5] >= '0' && l[5] <= '4') s_idle_opt = l[5] - '0';
        if (sceClibStrncmp(l, "roms ", 5) == 0) s_roms_on = l[5] == '1';
        if (sceClibStrncmp(l, "subline 0", 9) == 0) s_sub_off = 1;
        if (sceClibStrncmp(l, "oled 1", 6) == 0) s_oled = 1;
        if (sceClibStrncmp(l, "laskip 1", 8) == 0) s_la_skip = 1;
        if (sceClibStrncmp(l, "iconvita 1", 10) == 0) s_icon_card = 0;
        if (sceClibStrncmp(l, "icons theme", 11) == 0) s_icon_set = 1;
        if (sceClibStrncmp(l, "log debug", 9) == 0) s_log_verbose = 1;
        if (sceClibStrncmp(l, "wavec ", 6) == 0 && l[6] >= '0' && l[6] <= '2' && l[7] == ' ' && wavec()) {
            uint8_t v[WC];
            int ok = 1, nv = 9;
            for (int j = 0; j < WC && ok; j++) {
                int x = 0;
                for (int h = 0; h < 2; h++) {
                    char c = l[8 + j * 2 + h];
                    int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                    if (d < 0) ok = 0;
                    x = x * 16 + d;
                }
                if (!ok && j >= 9) ok = 1, j = WC; /* older line (18 or 26 hex): the rest keep their defaults */
                else v[j] = (uint8_t)x, nv = j + 1;
            }
            if (ok) sceClibMemcpy(s_wavec + (l[6] - '0') * WC, v, nv);
        }
        if (sceClibStrncmp(l, "select ", 7) == 0 && (s_select_act || (s_select_act = (char *)sce_paf_malloc(12)) != NULL)) {
            int k = 0;
            for (; l[7 + k] > ' ' && k < 11; k++) s_select_act[k] = l[7 + k];
            s_select_act[k] = 0;
            if (!k) sce_paf_free(s_select_act), s_select_act = NULL;
        }
        if (sceClibStrncmp(l, "emu ", 4) == 0) {
            const char *q = l + 4;
            int c = 0;
            while (*q >= '0' && *q <= '9') c = c * 10 + (*q++ - '0');
            if (*q == ' ' && c < ROM_CONSOLES) {
                int k = 0;
                for (q++; q[k] && q[k] != '\n' && q[k] != '\r' && k < EMU_LEN - 1; k++) s_emu[c][k] = q[k];
                s_emu[c][k] = 0;
            }
        }
        if (sceClibStrncmp(l, "order ", 6) == 0) { /* a permutation of 0..11 (or of 0..7, older), or ignored */
            uint8_t rk[NCAT];
            int seen = 0, ok = 1, r = 0;
            for (; r < NCAT && ok && l[6 + r] >= '0' && l[6 + r] < '0' + NCAT; r++) {
                int c = l[6 + r] - '0';
                if (seen & (1 << c)) ok = 0;
                else seen |= 1 << c, rk[c] = (uint8_t)r;
            }
            if (ok && r == NCAT_FIXED && seen == (1 << NCAT_FIXED) - 1) /* old 8: custom slots at the end */
                for (int c = NCAT_FIXED; c < NCAT; c++) rk[c] = (uint8_t)c;
            if (ok && (r == NCAT || r == NCAT_FIXED) && (r == NCAT_FIXED ? seen == (1 << NCAT_FIXED) - 1 : seen == (1 << NCAT) - 1))
                sceClibMemcpy(s_cat_rank, rk, NCAT);
        }
        if (sceClibStrncmp(l, "ucat ", 5) == 0 && l[6] == ' ' && l[8] == ' ') {
            int c = l[5] - '0', ic = l[7] - '0';
            if (c >= NCAT_FIXED && c < NCAT && ic >= 0 && ic < NCAT_FIXED && ucat_alloc()) {
                int k = 0;
                for (const char *q = l + 9; q[k] && q[k] != 10 && q[k] != 13 && k < UCAT_NAME - 1; k++) s_ucat_name[c - NCAT_FIXED][k] = q[k];
                s_ucat_name[c - NCAT_FIXED][k] = 0;
                s_ucat_icon[c - NCAT_FIXED] = (uint8_t)ic;
            }
        }
    }
    sfx_enable(s_sfx_on);
    sfx_volume(s_vol_level);
    int nu = 0;
    for (int c = NCAT_FIXED; c < NCAT; c++) nu += cat_exists(c);
    xs_log("settings: sort %s, volume %d, battery %d, %d custom categories", s_sort_az ? "a-z" : "recent", s_vol_level, s_bat_on, nu);
    for (char *l = b; *l; l++)
        if (sceClibStrncmp(l, "wave ", 5) == 0)
            for (int i = 0; i < wave_preset_count(); i++) {
                const char *k = wave_preset_key(i);
                int n = 0;
                while (k[n] && l[5 + n] == k[n]) n++;
                char e = l[5 + n];
                if (!k[n] && (e == '\n' || e == '\r' || e == ' ' || !e)) s_wave_preset = i;
            }
}

static int hidden_count(void) {
    int n = 0;
    for (int i = 0; i < s_app_count; i++) n += s_apps[i].hidden != 0;
    return n;
}
static int hidden_app(int k) { /* k-th hidden app */
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].hidden && k-- == 0) return i;
    return -1;
}

/* the XMB Settings rows: categories that can be hidden, then the hidden apps */
static const int k_cfg_cats[6] = {1, 2, 3, 5, 6, 7};

static int move_count(void) {
    int n = 0;
    for (int c = 0; c < NCAT; c++) n += cat_exists(c);
    return n;
}
static int move_cat_at(int r) {
    for (int c = 0; c < NCAT; c++)
        if (cat_exists(c) && r-- == 0) return c;
    return -1;
}
static int move_row_of(int c) {
    int r = 0;
    for (int i = 0; i < c && i < NCAT; i++) r += cat_exists(i);
    return r;
}
/* Custom categories panel: the named slots, then "Create Category" while one is free */
static int s_ucat_cur = -1, s_ucat_del; /* slot being edited; Delete pressed once */
static int ucat_count(void) {
    int n = 0;
    for (int c = NCAT_FIXED; c < NCAT; c++) n += cat_exists(c);
    return n;
}
static int ucat_at(int r) { /* slot of row r, -1 = the Create row */
    for (int c = NCAT_FIXED; c < NCAT; c++)
        if (cat_exists(c) && r-- == 0) return c;
    return -1;
}
static int opt_count(void) {
    switch (s_opt_mode) {
    case OPT_MENU: {
        int a[8];
        return menu_actions(a);
    }
    case OPT_FOLDER: return 1 + folders_in_cat();
    case OPT_INFO: return 4;
    case OPT_MOVE: return move_count();
    case OPT_UCAT: return ucat_count() + (ucat_count() < UCATS);
    case OPT_UCAT_ITEM: return 4;
    case OPT_UCAT_ICON: return NCAT_FIXED;
    case OPT_UCAT_APPS: return ucat_app_count();
    case OPT_SELECT: return s_sel_opts ? s_sel_n + 2 : 0;
    case OPT_RESET: return 2;
    case OPT_SHOWHIDE: return showhide_count();
    case OPT_WAVE_EDIT: return 15;
    case OPT_WAVE_RGB: return 3;
    case OPT_CFG: return cfg_rows();
    case OPT_HIDDEN: return hidden_count();
    case OPT_WAVE: return wave_preset_count();
    case OPT_NAME: return 6;
    case OPT_EMU: return s_emu_opts ? s_emu_n : 0;
    }
    return 0;
}

/* Last used -> each shown category in bar order -> Last used */
static void start_cat_next(void) {
    do s_start_cat = s_start_cat >= NCAT - 1 ? -1 : s_start_cat + 1;
    while (s_start_cat >= 0 && cat_off(s_start_cat));
    xs_log("settings: start in %d", s_start_cat);
}

/* back on the home screen: an app installed or deleted while away (VitaShell,
 * a store) shows up without a reboot. One directory count per return home;
 * waits for the first icon pass (the cache thread reads s_apps). */
static void load_state(void);
static void opt_close(void);
static void start_cache_thread(void);
static void rescan_if_installed(void) {
    if (!s_app_count || !s_cache_done) return;
    int n = count_dirs("ux0:app");
    if (n < 0 || n == s_ux0_dirs) return;
    if (s_ux0_dirs == -2) xs_log("apps: lists again (%d folders in ux0:app)", n);
    else xs_log("apps: ux0:app changed (%d -> %d folders), scanning again", s_ux0_dirs, n);
    if (s_opt_open) opt_close();
    save_state(); /* folder contents by title ID: indexes move */
    int sel = s_selected, it = s_item;
    if (s_icon_surf)
        for (int i = 0; i < ICON_CACHE; i++) s_icon_surf[i] = intrusive_ptr<graph::Surface>(), s_icon_app[i] = -1;
    s_running_app = -1;
    s_watch_id = NULL; /* it may point into s_apps */
    s_open_folder = 0, anim_snap(&s_fold_anim, 0.0f);
    uint64_t rt = now_us();
    scan_apps();
    load_state();
    xs_log("apps: rescan held the UI %d ms", (int)((now_us() - rt) / 1000));
    s_selected = sel;
    s_item = it < s_list_n[sel] ? it : 0;
    anim_snap(&s_item_anim, (float)s_item);
    set_label();
    s_cache_done = 0;
    start_cache_thread(); /* the new app's icon */
}

/* back on the home screen: which app is suspended (once per return, not per frame) */
static void update_running_app(void) {
    SceInt32 ids[8];
    int n = sceAppMgrGetRunningAppIdListForShell(ids, 8), found = -1;
    for (int k = 0; k < n && k < 8 && found < 0; k++) {
        char tid[16] = {0};
        if (sceAppMgrGetNameById(ids[k], tid) < 0) continue;
        for (int i = 0; i < s_app_count; i++)
            if (s_apps[i].system != 2 && !sceClibStrncmp(s_apps[i].id, tid, 9)) {
                found = i;
                break;
            }
    }
    if (found == s_running_app) return;
    s_running_app = found;
    xs_log("running app: %s (%d running)", found >= 0 ? s_apps[found].id : "none", n);
    if (s_app_count) build_lists();
}

static void cfg_line(int r, wchar_t *line) {
    line[0] = 0;
    if (r >= CFG_GROUP0) {
        w_copy(line, 64, k_grp_name[(r - CFG_GROUP0) % NGROUPS]);
        return;
    }
    if (r == 2) { /* the 6 category rows became one panel (user) */
        w_copy(line, 64, L"Show / Hide Categories");
        return;
    }
    if (r == cfg_reset_row()) {
        w_copy(line, 64, L"Reset XMB Settings");
        return;
    }
    if (r >= CFG_ROWS) {
        emu_line(r - CFG_ROWS, line);
        return;
    }
    if (r == 0) {
        w_copy(line, 64, L"Start in:  ");
        if (s_start_cat < 0) w_cat_ascii(line, 64, "Last used");
        else w_cat_ascii(line, 64, cat_name(s_start_cat));
    } else if (r == 1) {
        w_copy(line, 64, L"Wave colour:  ");
        w_cat_ascii(line, 64, wave_preset_name(s_wave_preset));
    } else if (r < 8) {
        int c = k_cfg_cats[r - 2];
        w_copy(line, 64, k_cat_names[c]);
        w_cat_ascii(line, 64, s_cat_hidden[c] ? ":  Hidden" : ":  Shown");
    } else if (r == 9) {
        w_copy(line, 64, L"Sounds:  ");
        w_cat_ascii(line, 64, s_sfx_on ? "On" : "Off");
    } else if (r == 10) {
        w_copy(line, 64, L"Sort:  ");
        w_cat_ascii(line, 64, s_sort_az ? "A-Z" : "Recently played");
    } else if (r == 11) {
        static const char *const v[3] = {"Low", "Medium", "High"};
        w_copy(line, 64, L"Sound volume:  ");
        w_cat_ascii(line, 64, v[s_vol_level]);
    } else if (r == 12) {
        w_copy(line, 64, L"Battery %:  ");
        w_cat_ascii(line, 64, s_bat_on ? "Shown" : "Hidden");
    } else if (r == 13) {
        w_copy(line, 64, L"Idle dim:  ");
        w_cat_ascii(line, 64, k_idle_name[s_idle_opt]);
    } else if (r == 14) {
        w_copy(line, 64, L"Arrange categories");
    } else if (r == 15) {
        w_copy(line, 64, L"ROMs (ux0:roms):  ");
        w_cat_ascii(line, 64, s_roms_on ? "Shown" : "Hidden");
    } else if (r == 24) {
        w_copy(line, 64, L"Icon style:  ");
        w_cat_ascii(line, 64, s_icon_card ? "PS3 Style" : "Vita Style");
    } else if (r == 23) {
        w_copy(line, 64, L"X button:  ");
        w_cat_ascii(line, 64, s_la_skip ? "Starts the game" : "Opens LiveArea");
    } else if (r == 22) {
        w_copy(line, 64, L"OLED care:  ");
        w_cat_ascii(line, 64, s_oled ? "On" : "Off");
    } else if (r == 21) {
        w_copy(line, 64, L"Debug log:  ");
        w_cat_ascii(line, 64, s_log_verbose ? "On" : "Off");
    } else if (r == 20) {
        w_copy(line, 64, L"Icons:  ");
        w_cat_ascii(line, 64, s_icon_set ? "Theme folder" : s_icon_restart ? "PS3 (after a restart)" : "PS3");
    } else if (r == 19) {
        w_copy(line, 64, L"Game info line:  ");
        w_cat_ascii(line, 64, s_sub_off ? "Hidden" : "Shown");
    } else if (r == 17) {
        w_copy(line, 64, L"Select button:  ");
        int app = select_app();
        if (app >= 0) {
            int k = 0;
            while (line[k]) k++;
            for (int q = 0; s_apps[app].title[q] && k < 63; q++) line[k++] = s_apps[app].title[q];
            line[k] = 0;
        } else w_cat_ascii(line, 64, s_select_act && s_select_act[0] == '-' ? "Off" : s_select_act ? s_select_act : "Arrange categories");
    } else if (r == 16) {
        int n = 0;
        for (int c = NCAT_FIXED; c < NCAT; c++) n += cat_exists(c);
        char b[40];
        sceClibSnprintf(b, sizeof b, "Custom categories (%d/%d)", n, UCATS);
        w_copy(line, 64, L""), w_cat_ascii(line, 64, b);
    } else {
        char b[32];
        sceClibSnprintf(b, sizeof b, "Hidden apps (%d)", hidden_count());
        w_copy(line, 64, L""), w_cat_ascii(line, 64, b);
    }
}

static int s_del_armed, s_del_row; /* folder waiting for its second Delete press */
static int s_del_app = -1;         /* app waiting for its second Delete press */
/* app deletion: Sony's promoter (as VitaShell / the LiveArea delete), on its
 * own thread; frame() rescans when it is done */
static volatile int s_uninst_state; /* 0 idle, 1 running, 2 finished */
static volatile int s_uninst_res;
static char s_uninst_id[12];
static int uninst_thread(SceSize, void *) {
    /* each step logged: p177 got 0x80103A07 twice without knowing from which */
    int r = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    xs_log("delete %s: load promoter 0x%08X", s_uninst_id, r);
    int loaded = r >= 0; /* SceShell may have it loaded already: try anyway */
    int ri = scePromoterUtilityInit();
    xs_log("delete %s: init 0x%08X", s_uninst_id, ri);
    r = ri;
    if (ri >= 0) {
        int ex = -1, rc = scePromoterUtilityCheckExist(s_uninst_id, &ex);
        xs_log("delete %s: check exist 0x%08X (%d)", s_uninst_id, rc, ex);
        r = scePromoterUtilityDeletePkg(s_uninst_id);
        xs_log("delete %s: delete 0x%08X", s_uninst_id, r);
        /* p18: 0x80103A07 at once; the call may be asynchronous: its state
         * and result, polled for up to 20 s */
        int st = 0, res = 0;
        for (int k = 0; k < 100; k++) {
            if (scePromoterUtilityGetState(&st) < 0 || !st) break;
            sceKernelDelayThread(200 * 1000);
        }
        int rr = scePromoterUtilityGetResult(&res);
        xs_log("delete %s: state %d, result 0x%08X (0x%08X)", s_uninst_id, st, res, rr);
        if (r < 0 && rr >= 0 && res == 0 && !st) {
            int ex2 = -1;
            scePromoterUtilityCheckExist(s_uninst_id, &ex2);
            if (ex2 != ex) r = 0; /* gone after all */
            xs_log("delete %s: exists now %d", s_uninst_id, ex2);
        }
        scePromoterUtilityExit();
    }
    if (loaded) sceSysmoduleUnloadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL);
    s_uninst_res = r;
    s_uninst_state = 2;
    return sceKernelExitDeleteThread(0);
}
static void app_uninstall(int app) {
    if (s_uninst_state || app < 0 || s_apps[app].system) return;
    sceClibMemcpy(s_uninst_id, s_apps[app].id, 10);
    s_uninst_id[9] = 0;
    s_uninst_state = 1;
    SceUID t = sceKernelCreateThread("psp2xmb_delete", uninst_thread, 0xA0, 0x4000, 0, 0, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) s_uninst_state = 0, xs_log("delete %s: thread 0x%08X", s_uninst_id, t);
    else xs_log("delete %s: started", s_uninst_id);
}
static void opt_line(int r, wchar_t *line) {
    line[0] = 0;
    const App *a = s_opt_app >= 0 ? &s_apps[s_opt_app] : NULL;
    switch (s_opt_mode) {
    case OPT_MENU: {
        int acts[12], n = menu_actions(acts);
        if (r < n) w_copy(line, 64, k_action_names[acts[r]]);
        if (r < n && acts[r] == A_DEL_FOLDER && s_del_armed == s_opt_folder && s_del_row == r && s_opt_sel == r)
            w_copy(line, 64, L"Delete Folder: press again");
        if (r < n && acts[r] == A_DELETE && s_del_app == s_opt_app && s_del_row == r && s_opt_sel == r)
            w_copy(line, 64, L"Delete app and its data? Press again");
        break;
    }
    case OPT_FOLDER:
        if (r == 0) w_copy(line, 64, L"Create Folder");
        else {
            int id = folder_at(r - 1);
            line[0] = 0;
            if (id) w_cat_ascii(line, 64, s_folder_name[id - 1]);
        }
        break;
    case OPT_INFO:
        if (!a) break;
        if (r == 0) w_copy(line, 64, a->title);
        if (r == 1) w_copy(line, 64, L"ID  "), w_cat_ascii(line, 64, a->id);
        if (r == 2) w_copy(line, 64, L"Version  "), w_cat_ascii(line, 64, a->version[0] ? a->version : "-");
        if (r == 3) w_copy(line, 64, L"Location  "), w_cat_ascii(line, 64, a->system ? "vs0:app" : "ux0:app");
        break;
    case OPT_MOVE:
        w_copy(line, 64, L""), w_cat_ascii(line, 64, cat_name(move_cat_at(r))); /* PS3: no mark, opens on the current category */
        break;
    case OPT_UCAT: {
        int c = ucat_at(r);
        w_copy(line, 64, L"");
        w_cat_ascii(line, 64, c >= 0 ? cat_name(c) : "Create Category");
        break;
    }
    case OPT_WAVE_EDIT: { /* PS3: plain names; a colour swatch or a slider bar beside them (slider_draw) */
        static const wchar_t *const n[15] = {L"Sky Red", L"Sky Green", L"Sky Blue", L"Horizon Red", L"Horizon Green", L"Horizon Blue",
                                             L"Ribbon Red", L"Ribbon Green", L"Ribbon Blue", L"Saturation", L"Shine", L"Glow",
                                             L"Wave Height", L"Wave Speed", L"Reset to Default"};
        w_copy(line, 64, n[r < 15 ? r : 0]);
        break;
    }
    case OPT_WAVE_RGB: {
        static const wchar_t *const n[3] = {L"Red", L"Green", L"Blue"};
        w_copy(line, 64, n[r < 3 ? r : 0]);
        break;
    }
    case OPT_RESET:
        w_copy(line, 64, r == 0 ? L"Yes" : L"No");
        break;
    case OPT_SHOWHIDE: {
        int c = showhide_cat(r);
        w_copy(line, 64, L"");
        if (c >= 0) w_cat_ascii(line, 64, cat_name(c)), w_cat_ascii(line, 64, s_cat_hidden[c] ? ":  Hidden" : ":  Shown");
        break;
    }
    case OPT_SELECT:
        if (r == 0) w_copy(line, 64, L"Arrange categories");
        else if (r == 1) w_copy(line, 64, L"Off");
        else if (s_sel_opts && r - 2 < s_sel_n) w_copy(line, 64, s_apps[s_sel_opts[r - 2]].title);
        break;
    case OPT_UCAT_ITEM:
        w_copy(line, 64, L"");
        if (r == 0) w_cat_ascii(line, 64, "Rename");
        if (r == 1) w_cat_ascii(line, 64, "Icon:  "), w_cat_ascii(line, 64, s_ucat_cur >= NCAT_FIXED ? cat_name(s_ucat_icon[s_ucat_cur - NCAT_FIXED]) : "");
        if (r == 2) w_cat_ascii(line, 64, "Add / remove apps");
        if (r == 3) w_cat_ascii(line, 64, s_ucat_del && s_opt_sel == 3 ? "Delete: press again (apps go back)" : "Delete");
        break;
    case OPT_UCAT_ICON: /* the built-in categories whose icon it can borrow */
        w_copy(line, 64, L""), w_cat_ascii(line, 64, cat_name(r));
        break;
    case OPT_UCAT_APPS: { /* every app; the ones in this category say so */
        int i = ucat_app_at(r);
        if (i < 0) break;
        w_copy(line, 64, s_apps[i].title);
        if (s_apps[i].cat == s_ucat_cur) w_cat_ascii(line, 64, "   (added)");
        break;
    }
    case OPT_CFG: cfg_line(r, line); break;
    case OPT_WAVE: w_copy(line, 64, L""), w_cat_ascii(line, 64, wave_preset_name(r)); break;
    case OPT_EMU: {
        if (!s_emu_opts || r >= s_emu_n) break;
        char b[40];
        emu_name(s_emu_opts[r], b, sizeof b);
        w_copy(line, 64, L""), w_cat_ascii(line, 64, b); /* PS3: no mark, the list opens on the one in use */
        break;
    }
    case OPT_HIDDEN: {
        int app = hidden_app(r);
        if (app >= 0) w_copy(line, 64, s_apps[app].title);
        break;
    }
    case OPT_NAME: { /* the key under the cursor in [ ] */
        char b[64];
        int n = 0;
        for (int k = 0; k < osk_cols(r); k++) {
            int sel = r == s_opt_sel && k == s_osk_col;
            b[n++] = sel ? '[' : ' ';
            if (r < 5) {
                char c = k_osk[r][k];
                b[n++] = !s_osk_upper && c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
            } else {
                for (const char *q = k_osk_keys[k]; *q; q++) b[n++] = *q;
            }
            b[n++] = sel ? ']' : ' ';
            if (r == 5) b[n++] = ' ';
        }
        b[n] = 0;
        w_cat_ascii(line, 64, b);
        break;
    }
    }
}

#define OPT_VISIBLE OPT_ROWS
static void swatch_draw(void);
static void opt_draw(void) {
    float a = s_opt_open ? 1.0f : 0.0f;
    if (s_opt_bg) {
        s_opt_bg->SetPos(480.0f - 210.0f, 0.0f, 0.0f); /* 420 wide: right edge on the screen's */
        /* the texture carries the panel's alpha; RGB x4, tinted to the colorway
         * (the one being previewed while the Colour panel is open) */
        int wp = s_opt_mode == OPT_WAVE ? s_opt_sel : s_wave_preset;
        float c[3] = {0.25f, 0.25f, 0.25f};
        if (!wave_preset_stock(wp) && wp != 1 /* PS3 Black: grey */) {
            wave_preset_rgb(wp, c); /* the sky's horizon colour */
            for (int i = 0; i < 3; i++) c[i] = c[i] * 0.9f;
        }
        s_opt_bg->SetColor(c[0], c[1], c[2], a);
    }
    if (s_opt_title) {
        static const wchar_t *const titles[7] = {L"Options", L"Information", L"Move to", L"XMB Settings", L"Hidden apps", L"Move to Folder", L"Colour"};
        s_opt_title->SetPos(480.0f - 190.0f, 200.0f, 0.0f);
        s_opt_title->SetColor(1.0f, 1.0f, 1.0f, a); /* header: pure white, a little larger */
        s_opt_title->SetScale(1.15f, 1.15f, 1.0f);
        if (s_opt_mode == OPT_NAME) {
            wchar_t t[48];
            w_copy(t, 48, L"Name:  ");
            w_cat_ascii(t, 48, s_osk_buf);
            w_cat_ascii(t, 48, "_");
            s_opt_title->SetString(paf::wstring(t));
        } else if (s_opt_mode == OPT_SELECT) {
            s_opt_title->SetString(paf::wstring(L"Select button"));
        } else if (s_opt_mode == OPT_SHOWHIDE) {
            s_opt_title->SetString(paf::wstring(L"Show / Hide Categories"));
        } else if (s_opt_mode == OPT_RESET) {
            s_opt_title->SetString(paf::wstring(L"Reset all XMB settings?"));
        } else if (s_opt_mode == OPT_WAVE_EDIT) {
            wchar_t t[48];
            char d[8];
            sceClibSnprintf(d, sizeof d, "%d", s_wedit + 1);
            w_copy(t, 48, L"Custom "), w_cat_ascii(t, 48, d);
            s_opt_title->SetString(paf::wstring(t));
        } else if (s_opt_mode == OPT_WAVE_RGB) {
            static const wchar_t *const n[3] = {L"Sky", L"Horizon", L"Ribbon"};
            s_opt_title->SetString(paf::wstring(n[s_wpart]));
        } else if (s_opt_mode == OPT_UCAT || s_opt_mode == OPT_UCAT_ITEM || s_opt_mode == OPT_UCAT_ICON || s_opt_mode == OPT_UCAT_APPS) {
            wchar_t t[48];
            w_copy(t, 48, L"");
            w_cat_ascii(t, 48, s_opt_mode == OPT_UCAT ? "Custom categories" : cat_name(s_ucat_cur));
            s_opt_title->SetString(paf::wstring(t));
        } else if (s_opt_mode == OPT_EMU) { /* the console the list is for */
            wchar_t t[48];
            w_copy(t, 48, L"");
            w_cat_ascii(t, 48, k_cores[s_emu_console].name);
            s_opt_title->SetString(paf::wstring(t));
        } else {
            s_opt_title->SetString(paf::wstring(titles[s_opt_mode]));
        }
    }
    int n = opt_count();
    float glow_y = -1000.0f, glow_x = 0.0f;
    int shown = s_opt_mode == OPT_WAVE ? 8 : OPT_VISIBLE; /* Colour: one row per swatch plane */
    if (s_opt_sel < s_opt_top) s_opt_top = s_opt_sel;
    if (s_opt_sel >= s_opt_top + shown) s_opt_top = s_opt_sel - shown + 1;
    for (int k = 0; k < OPT_ROWS; k++) {
        ui::Text *t = s_opt_rows[k];
        if (!t) continue;
        int r = s_opt_top + k;
        if (!s_opt_open || r >= n || k >= shown) {
            t->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
            continue;
        }
        wchar_t line[64];
        opt_line(r, line);
        if (s_opt_mode == OPT_HIDDEN && n == 0) w_copy(line, 64, L"(none)");
        t->SetString(paf::wstring(line));
        int sel = s_opt_mode != OPT_INFO && r == s_opt_sel;
        float rx = 480.0f - 190.0f + (s_opt_mode == OPT_WAVE || s_opt_mode == OPT_WAVE_EDIT ? 44.0f : 0.0f), ry = 140.0f - k * 40.0f;
        t->SetPos(rx, ry, 0.0f); /* fixed X: no shift on focus */
        t->SetColor(1.0f, 1.0f, 1.0f, s_opt_mode == OPT_INFO ? (r == 0 ? 1.0f : 0.8f) : sel ? 1.0f : 0.65f);
        if (sel) glow_y = ry, glow_x = rx;
    }
    s_opt_glow_y = s_opt_open ? glow_y : -1000.0f;
    if (s_opt_glow) {
        if (s_opt_glow_y > -999.0f) s_opt_glow->SetPos(glow_x, glow_y, 0.0f);
        else s_opt_glow->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    }
    swatch_draw();
}

/* XMB Settings > Wave: PS3 'Colour' swatches, stacked by the rows */
static ui::Widget *s_swatch[8], *s_swatch_sel;
/* Custom wave editor: PS3 slider bars, one per slider row on screen */
#define SLIDERS 10 /* every row on screen can be one */
#define SL_L (480.0f - 180.0f) /* track's left end, 140 wide, right of the names */
#define SL_W 140.0f
static ui::Widget *s_sl_track[SLIDERS], *s_sl_fill[SLIDERS], *s_sl_knob[SLIDERS];
static uint8_t *wedit_val(int r) { /* the value a row edits, or NULL (a colour row) */
    if (!s_wavec || s_wedit < 0) return NULL;
    if (s_opt_mode == OPT_WAVE_RGB && r >= 0 && r < 3) return &s_wavec[s_wedit * WC + s_wpart * 3 + r];
    if (s_opt_mode != OPT_WAVE_EDIT) return NULL;
    if (r >= 0 && r < 9) return &s_wavec[s_wedit * WC + r]; /* sky, horizon, ribbon RGB: first (user) */
    if (r == 9) return &s_wavec[s_wedit * WC + 13];                /* Saturation */
    if (r >= 10 && r < 14) return &s_wavec[s_wedit * WC + 9 + (r - 10)]; /* Shine, Glow, Height, Speed */
    return NULL;
}
static void slider_draw(void) {
    int used = 0;
    for (int k = 0; k < OPT_ROWS && used < SLIDERS && s_opt_open; k++) {
        int r = s_opt_top + k;
        uint8_t *v = r < opt_count() ? wedit_val(r) : NULL;
        if (!v || !s_sl_track[used] || !s_sl_fill[used] || !s_sl_knob[used]) continue;
        float f = *v / 255.0f, y = 140.0f - k * 40.0f, a = r == s_opt_sel ? 1.0f : 0.6f;
        float c[3] = {1.0f, 1.0f, 1.0f};
        int ch = s_opt_mode == OPT_WAVE_RGB ? r : s_opt_mode == OPT_WAVE_EDIT && r < 9 ? r % 3 : -1;
        if (ch >= 0) /* the channel's own colour, softened */
            for (int i = 0; i < 3; i++) c[i] = i == ch ? 1.0f : 0.35f;
        s_sl_track[used]->SetPos(SL_L + SL_W * 0.5f, y, 0.0f);
        s_sl_track[used]->SetColor(1.0f, 1.0f, 1.0f, 0.22f * a);
        s_sl_fill[used]->SetScale(f > 0.004f ? f : 0.004f, 1.0f, 1.0f);
        s_sl_fill[used]->SetPos(SL_L + SL_W * f * 0.5f, y, 0.0f);
        s_sl_fill[used]->SetColor(c[0], c[1], c[2], 0.9f * a);
        s_sl_knob[used]->SetPos(SL_L + SL_W * f, y, 0.0f);
        s_sl_knob[used]->SetColor(1.0f, 1.0f, 1.0f, a);
        used++;
    }
    for (; used < SLIDERS; used++) {
        if (s_sl_track[used]) s_sl_track[used]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
        if (s_sl_fill[used]) s_sl_fill[used]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
        if (s_sl_knob[used]) s_sl_knob[used]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    }
}
static void swatch_draw(void) {
    slider_draw();
    if (s_opt_open && s_opt_mode == OPT_WAVE_EDIT && s_wavec && s_wedit >= 0) { /* Sky, Horizon, Ribbon: their colours */
        for (int k = 0; k < 8; k++) {
            if (!s_swatch[k]) continue;
            int r = s_opt_top + k;
            if (r >= 9 || r % 3 || k >= OPT_VISIBLE) {
                s_swatch[k]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
                continue;
            }
            float v[3]; /* as the wave shows it: Saturation applied (user) */
            wave_custom_rgb(s_wedit, r / 3, v);
            float y = 140.0f - k * 40.0f;
            s_swatch[k]->SetPos(480.0f - 345.0f, y, 0.0f);
            s_swatch[k]->SetColor(v[0], v[1], v[2], 1.0f);
            if (s_swatch_sel && r == s_opt_sel - s_opt_sel % 3) s_swatch_sel->SetPos(480.0f - 345.0f, y, 0.0f);
        }
        if (s_swatch_sel) /* ring on the colour being changed */
            s_swatch_sel->SetColor(1.0f, 1.0f, 1.0f, s_opt_sel < 9 && s_opt_sel - s_opt_sel % 3 >= s_opt_top ? 1.0f : 0.0f);
        return;
    }
    int on = s_opt_open && s_opt_mode == OPT_WAVE;
    for (int k = 0; k < 8; k++) {
        if (!s_swatch[k]) continue;
        int r = s_opt_top + k;
        if (!on || r >= wave_preset_count()) {
            s_swatch[k]->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
            continue;
        }
        float c[3];
        wave_preset_rgb(r, c);
        float y = 140.0f - k * 40.0f;
        s_swatch[k]->SetPos(480.0f - 345.0f, y, 0.0f);
        s_swatch[k]->SetColor(c[0], c[1], c[2], 1.0f);
        if (s_swatch_sel && r == s_opt_sel) s_swatch_sel->SetPos(480.0f - 345.0f, y, 0.0f);
    }
    if (s_swatch_sel) s_swatch_sel->SetColor(1.0f, 1.0f, 1.0f, on ? 1.0f : 0.0f);
}

static void opt_set_mode(int m) {
    s_opt_mode = m;
    s_opt_sel = s_opt_top = 0;
    s_del_armed = 0, s_del_app = -1;
    if (m == OPT_MOVE && s_opt_app >= 0) s_opt_sel = move_row_of(s_apps[s_opt_app].cat);
    s_ucat_del = 0;
    opt_draw();
}

static int s_ucat_from_xmb; /* the category panel came from Triangle on the XMB: closes after a delete */
static void ucat_item_open(int c, int arm_delete);
static void opt_open(void) {
    s_opt_folder = cur_folder(s_item);
    s_opt_app = cur_app(s_item);
    if (!s_opt_folder && s_opt_app < 0 && !s_open_folder && s_selected >= NCAT_FIXED && cat_exists(s_selected)) {
        ucat_item_open(s_selected, 0); /* an empty custom category: its own panel (Rename, Icon, apps, Delete) */
        return;
    }
    if (!s_opt_folder && (s_opt_app < 0 || s_apps[s_opt_app].system == 2)) return; /* XMB Settings has no Options */
    s_opt_open = 1;
    opt_set_mode(OPT_MENU);
}

static void cfg_open(void) {
    s_opt_app = -1;
    s_opt_folder = 0;
    s_opt_open = 1;
    opt_set_mode(OPT_CFG);
}

static void opt_close(void) {
    s_opt_open = 0;
    s_name_folder = 0;
    opt_draw();
    if (s_emu_opts) sce_paf_free(s_emu_opts), s_emu_opts = NULL, s_emu_n = 0;
    if (s_sel_opts) sce_paf_free(s_sel_opts), s_sel_opts = NULL, s_sel_n = 0;
}

/* X on "Select button": Arrange, Off, then every game and app by title */
static void select_pick_open(void) {
    if (s_sel_opts) sce_paf_free(s_sel_opts);
    s_sel_opts = (short *)sce_paf_malloc(sizeof(short) * (s_app_count + 1));
    if (!s_sel_opts) return;
    s_sel_n = 0;
    for (int i = 0; i < s_app_count; i++) {
        if (s_apps[i].system == 2 || s_apps[i].system == 3) continue; /* XMB Settings, ROMs */
        int j = s_sel_n++;
        while (j > 0 && wless(s_apps[i].title, s_apps[s_sel_opts[j - 1]].title)) s_sel_opts[j] = s_sel_opts[j - 1], j--;
        s_sel_opts[j] = (short)i;
    }
    s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
    opt_set_mode(OPT_SELECT);
    int app = select_app();
    if (s_select_act && s_select_act[0] == '-') s_opt_sel = 1;
    for (int k = 0; k < s_sel_n && app >= 0; k++)
        if (s_sel_opts[k] == app) s_opt_sel = k + 2;
    opt_draw();
    xs_log("settings: select button list (%d apps)", s_sel_n);
}

/* X on a "<console>: <emulator>" row: the installed choices in the side panel */
static void emu_pick_open(int c) {
    if (!s_emu_opts) s_emu_opts = (char (*)[EMU_LEN])sce_paf_malloc(EMU_LEN * EMU_MAX);
    if (!s_emu_opts) return;
    s_emu_n = emu_options(c, s_emu_opts, EMU_MAX - 1);
    sceClibStrncpy(s_emu_opts[s_emu_n++], "-", EMU_LEN); /* Off: this console's ROMs aren't listed */
    if (!s_emu_n) {
        sce_paf_free(s_emu_opts), s_emu_opts = NULL;
        xs_log("settings: %s: no emulator installed", k_cores[c].name);
        return;
    }
    s_emu_console = c;
    s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
    opt_set_mode(OPT_EMU);
    for (int k = 0; k < s_emu_n; k++)
        if (s_emu[c][0] && !sceClibStrncmp(s_emu_opts[k], s_emu[c], EMU_LEN)) s_opt_sel = k;
    opt_draw();
    xs_log("settings: %s emulator list (%d choices, opens on %d)", k_cores[c].name, s_emu_n, s_opt_sel + 1);
}

/* moving in the Colour panel previews the colorway (not Original: Sony's
 * values come back only with a restart) */
static void wave_preview(void) {
    if (s_opt_mode == OPT_WAVE && !wave_preset_stock(s_opt_sel)) wave_apply(s_opt_sel, 0.4f);
}

/* XMB Settings > Reset XMB Settings > Yes (user): every setting back to
 * its default - start category, wave colour + custom colours + on/off,
 * sounds, sort, volume, battery, idle dim, ROMs, Select button, emulators,
 * category order and hidden categories, game info line. Kept: custom
 * categories and the apps in them, folders, hidden apps (user content). */
static void reset_all_settings(void) {
    int roms = s_roms_on;
    s_start_cat = -1, s_sort_az = 0, s_vol_level = 2, s_bat_on = 1, s_idle_opt = 1, s_roms_on = 0, s_sfx_on = 1;
    s_sub_off = 0, s_wave_preset = 1, s_log_verbose = 0, s_oled = 0, s_la_skip = 0;
    if (!s_icon_card) s_icon_card = 1, icons_restyle();
    if (s_icon_set) s_icon_set = 0, s_icon_restart = 1;
    wave_set_ribbon_off(0);
    if (s_wavec)
        for (int k = 0; k < 3; k++) {
            uint8_t *v = &s_wavec[k * WC];
            sceClibMemcpy(v, wave_custom_default(k), 9);
            v[9] = 128, v[10] = 0, v[11] = 128, v[12] = 128, v[13] = 128;
        }
    if (s_select_act) sce_paf_free(s_select_act), s_select_act = NULL;
    sce_paf_memset(s_emu, 0, sizeof s_emu);
    sce_paf_memset(s_cat_hidden, 0, sizeof s_cat_hidden);
    for (int c = 0; c < NCAT; c++) s_cat_rank[c] = (uint8_t)c;
    save_settings_now();
    s_wave_applied = wave_apply(s_wave_preset, 0.4f);
    if (roms) s_roms_rescan = 1; /* ROMs leave the lists */
    if (s_open_folder == FOLDER_CFG) rebuild_flist();
    s_layout_gen++, s_cfg_dirty = 1;
    xs_log("settings: reset to defaults (custom categories, folders, hidden apps kept)");
}

/* X on an in-place XMB Settings row */
static void cfg_activate(int r) {
    if (r >= CFG_GROUP0) { /* a group: its list, in place */
        s_cfg_group = (r - CFG_GROUP0) % NGROUPS;
        rebuild_flist();
        s_item = 0;
        anim_snap(&s_item_anim, 0.0f);
        s_layout_gen++; /* p27: rows kept the top level until Down was pressed */
        if (s_crumb) s_crumb->SetString(paf::wstring(k_grp_name[s_cfg_group]));
        xs_log("xmb settings: group %d open (%d rows)", s_cfg_group, s_flist_n);
        return;
    }
    if (r == 2) { /* Show / Hide Categories: one panel, every category (custom ones too) */
        s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
        opt_set_mode(OPT_SHOWHIDE);
        xs_log("xmb settings: show / hide panel (%d categories)", opt_count());
        return;
    }
    if (r == cfg_reset_row()) { /* PS3: a Yes / No question first, No selected */
        s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
        opt_set_mode(OPT_RESET);
        s_opt_sel = 1;
        opt_draw();
        xs_log("settings: reset asked");
        return;
    }
    if (r >= CFG_ROWS) {
        emu_pick_open(r - CFG_ROWS); /* a list, not X-cycling (user) */
        return;
    }
    if (r == 0) {
        start_cat_next();
        save_settings();
    } else if (r == 1) { /* the Colour panel: swatches, live preview */
        s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
        opt_set_mode(OPT_WAVE);
        s_opt_sel = s_wave_preset;
        opt_draw();
        xs_log("xmb settings: colour panel (%s)", wave_preset_key(s_wave_preset));
    } else if (r < 8) {
        int c = k_cfg_cats[r - 2];
        s_cat_hidden[c] = !s_cat_hidden[c];
        save_settings();
        s_layout_gen++; /* the bar closes up / opens */
    } else if (r == 9) {
        s_sfx_on = !s_sfx_on;
        sfx_enable(s_sfx_on);
        save_settings();
        xs_log("settings: sfx %s", s_sfx_on ? "on" : "off");
    } else if (r == 10) {
        s_sort_az = !s_sort_az;
        save_settings();
        build_lists(); /* not lists_changed: that would close the Settings list we're in */
        xs_log("settings: sort %s", s_sort_az ? "a-z" : "recent");
    } else if (r == 11) {
        s_vol_level = (s_vol_level + 1) % 3;
        sfx_volume(s_vol_level);
        save_settings();
        sfx_play(SFX_DECIDE); /* hear the new level */
        xs_log("settings: volume %d", s_vol_level);
    } else if (r == 12) {
        s_bat_on = !s_bat_on;
        s_clock_force = 1;
        save_settings();
        xs_log("settings: battery %d", s_bat_on);
    } else if (r == 13) {
        s_idle_opt = (s_idle_opt + 1) % 5;
        save_settings();
        xs_log("settings: idle dim %d s", k_idle_s[s_idle_opt]);
    } else if (r == 14) {
        arrange_begin();
    } else if (r == 15) {
        s_roms_on = !s_roms_on;
        save_settings();
        xs_log("settings: roms %d", s_roms_on);
        s_roms_rescan = 1; /* after the panel: the lists change under it */
        if (s_open_folder == FOLDER_CFG) rebuild_flist(); /* the emulator rows come / go */
    } else if (r == 16) {
        ucat_panel_open(0);
    } else if (r == 17) {
        select_pick_open();
    } else if (r == 21) {
        s_log_verbose = !s_log_verbose;
        save_settings();
        xs_log("debug log %s", s_log_verbose ? "on" : "off - problems only from here");
    } else if (r == 24) {
        s_icon_card = !s_icon_card;
        save_settings();
        icons_restyle();
        xs_log("settings: icon style %s", s_icon_card ? "PS3 Style (80x45 cards, 2x when selected)" : "Vita Style (as main)");
    } else if (r == 23) {
        s_la_skip = !s_la_skip;
        save_settings();
        xs_log("settings: X button %s", s_la_skip ? "starts games directly (Triangle > Open LiveArea for the LiveArea)" : "opens the LiveArea");
    } else if (r == 22) {
        s_oled = !s_oled;
        save_settings();
        s_clock_force = 1; /* the clock moves to its place at once */
        xs_log("settings: OLED care %s", s_oled ? "on (clock drifts 3 px, softer, fades after 15 s; Idle dim at least 1 minute)" : "off");
    } else if (r == 20) { /* the theme folder at once; the rco's PS3 icons come back with a restart */
        s_icon_set = !s_icon_set;
        save_settings();
        if (s_icon_set) load_theme_icons(), s_icon_restart = 0;
        else s_icon_restart = 1;
    } else if (r == 19) {
        s_sub_off = !s_sub_off;
        save_settings();
        s_layout_gen++;
        xs_log("settings: game info line %s", s_sub_off ? "hidden" : "shown");
    } else {
        s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
        opt_set_mode(OPT_HIDDEN);
    }
    s_cfg_dirty = 1;
}

/* after a change to the lists: keep the cursor in range */
static void lists_changed(void) {
    if (s_open_folder && !folder_exists(s_open_folder)) s_open_folder = 0, anim_snap(&s_fold_anim, 0.0f);
    if (!s_open_folder) s_item_cat[s_selected] = s_item;
    build_lists();
    if (!s_open_folder) s_item = s_item_cat[s_selected];
    int vn = view_n();
    if (s_item >= vn) s_item = vn ? vn - 1 : 0;
    anim_snap(&s_item_anim, (float)s_item);
    dump_apps();
}

static int name_edit_begin(int id) {
    if (!folder_exists(id) || id == FOLDER_CFG) return 0;
    const char *cur = s_folder_name[id - 1];
    s_osk_len = 0;
    if (sceClibStrncmp(cur, "Folder ", 7)) /* "Folder N" starts empty */
        for (; cur[s_osk_len] && s_osk_len < OSK_MAX; s_osk_len++) s_osk_buf[s_osk_len] = cur[s_osk_len];
    s_osk_buf[s_osk_len] = 0;
    s_osk_upper = s_osk_len == 0;
    s_osk_col = 0;
    s_name_folder = id;
    s_opt_app = -1, s_opt_folder = id, s_opt_open = 1;
    opt_set_mode(OPT_NAME);
    xs_log("folder %d: keyboard open", id);
    return 1;
}
static void name_cat_begin(int c) {
    const char *cur = cat_exists(c) ? s_ucat_name[c - NCAT_FIXED] : "";
    s_osk_len = 0;
    for (; cur[s_osk_len] && s_osk_len < OSK_MAX; s_osk_len++) s_osk_buf[s_osk_len] = cur[s_osk_len];
    s_osk_buf[s_osk_len] = 0;
    s_osk_upper = s_osk_len == 0;
    s_osk_col = 0;
    s_name_cat = c, s_name_folder = 0;
    s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
    opt_set_mode(OPT_NAME);
    xs_log("custom category %d: keyboard open", c);
}
/* a custom category's icon: the texture of the built-in category it borrows */
static void ucat_tex(int c) {
    if (c < NCAT_FIXED || c >= NCAT || !s_cat[c]) return;
    ui::Widget *src = s_cat[s_ucat_icon[c - NCAT_FIXED]];
    if (!src) return;
    intrusive_ptr<graph::Surface> t;
    src->GetTexture(t);
    if (t.get()) s_cat[c]->SetTexture(t);
}
/* Add / remove apps: installed apps and Sony's (no ROMs, not XMB Settings) */
static int ucat_app_at(int r) {
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].system != 2 && s_apps[i].system != 3 && r-- == 0) return i;
    return -1;
}
static int ucat_app_count(void) {
    int n = 0;
    while (ucat_app_at(n) >= 0) n++;
    return n;
}
static void ucat_panel_open(int sel_cat) {
    s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1, s_ucat_from_xmb = 0;
    opt_set_mode(OPT_UCAT);
    for (int r = 0; r < ucat_count(); r++)
        if (ucat_at(r) == sel_cat) s_opt_sel = r;
    opt_draw();
    xs_log("custom categories: %d of %d", ucat_count(), UCATS);
}
/* where an app goes without a user choice (as the scan places it) */
static int default_cat(int i) {
    const App *a = &s_apps[i];
    if (a->system == 3) return 7; /* a ROM: Emulators */
    if (a->system == 2) return 0;
    return a->system ? system_cat(a->title) : homebrew_cat(a->id, a->title);
}
/* its apps and folders back where they came from (folders: Game) */
/* a custom category's panel straight from the XMB (Triangle), Delete armed
 * when picked from the menu: one more X confirms */
static void ucat_item_open(int c, int arm_delete) {
    s_opt_app = -1, s_opt_folder = 0, s_opt_open = 1;
    s_ucat_cur = c, s_ucat_from_xmb = 1;
    opt_set_mode(OPT_UCAT_ITEM);
    if (arm_delete) s_opt_sel = 3, s_ucat_del = 1;
    opt_draw();
    xs_log("custom category %d: Triangle on the XMB%s", c, arm_delete ? ", Delete Category - X to confirm" : "");
}
static void ucat_delete(int c) {
    if (!cat_exists(c)) return;
    int moved = 0;
    for (int i = 0; i < s_app_count; i++)
        if (s_apps[i].cat == c || s_apps[i].user_cat == c) s_apps[i].user_cat = -1, s_apps[i].cat = (char)default_cat(i), moved++;
    for (int k = 0; k < MAX_FOLDERS; k++)
        if (s_folder_name[k][0] && s_folder_cat[k] == c) s_folder_cat[k] = 4;
    xs_log("custom category %d \"%s\" deleted, %d apps back", c, cat_name(c), moved);
    s_ucat_name[c - NCAT_FIXED][0] = 0;
    s_cat_hidden[c] = 0;
    if (s_start_cat == c) s_start_cat = -1;
    if (s_open_folder) folder_close();
    if (s_selected == c) s_selected = 4, s_item = s_item_cat[4];
    save_user_cats();
    save_state(); /* folder categories */
    save_settings();
    lists_changed();
    anim_snap(&s_cat_anim, (float)cat_vpos(s_selected));
    s_layout_gen++;
    set_label();
}
static void osk_finish(int keep) {
    if (s_name_cat >= 0) { /* a custom category's name */
        int c = s_name_cat, was = cat_exists(c);
        s_name_cat = -1;
        while (s_osk_len > 0 && s_osk_buf[s_osk_len - 1] == ' ') s_osk_buf[--s_osk_len] = 0;
        const char *b = s_osk_buf;
        while (*b == ' ') b++;
        if (keep && *b && ucat_alloc()) {
            sceClibStrncpy(s_ucat_name[c - NCAT_FIXED], b, UCAT_NAME - 1);
            s_ucat_name[c - NCAT_FIXED][UCAT_NAME - 1] = 0;
            if (!was) s_cat_hidden[c] = 0, s_ucat_icon[c - NCAT_FIXED] = 4; /* Game's icon to start */
            ucat_tex(c);
            save_settings();
            lists_changed();
            anim_snap(&s_cat_anim, (float)cat_vpos(s_selected));
            s_layout_gen++; /* on the bar */
            set_label();
            xs_log("custom category %d %s \"%s\"", c, was ? "renamed" : "created", s_ucat_name[c - NCAT_FIXED]);
        }
        if (was) {
            s_ucat_cur = c;
            s_opt_app = -1, s_opt_open = 1;
            opt_set_mode(OPT_UCAT_ITEM);
        } else {
            ucat_panel_open(c);
        }
        return;
    }
    int id = s_name_folder;
    while (s_osk_len > 0 && s_osk_buf[s_osk_len - 1] == ' ') s_osk_buf[--s_osk_len] = 0;
    const char *b = s_osk_buf;
    while (*b == ' ') b++;
    if (keep && *b) folder_rename(id, b);
    opt_close();
    lists_changed();
    xs_log("folder %d named \"%s\"%s", id, s_folder_name[id - 1], keep && *b ? "" : " (kept)");
}
static void osk_key(char c) {
    if (s_osk_len >= OSK_MAX) return;
    if (s_osk_upper && c >= 'A' && c <= 'Z' && s_osk_len == 0) s_osk_upper = 0; /* capital first letter, then small */
    else if (!s_osk_upper && c >= 'A' && c <= 'Z') c = (char)(c + 32);
    s_osk_buf[s_osk_len++] = c;
    s_osk_buf[s_osk_len] = 0;
}
static void osk_back(void) {
    if (s_osk_len) s_osk_buf[--s_osk_len] = 0;
}
/* D-pad moves, X types, Square deletes, Triangle = space, Start = done, Circle = cancel */
static void osk_input(unsigned pressed) {
    int r = s_opt_sel, n = osk_cols(r);
    if (pressed & (SCE_CTRL_UP | SCE_CTRL_DOWN)) {
        r += pressed & SCE_CTRL_UP ? -1 : 1;
        if (r < 0 || r > 5) return;
        s_opt_sel = r;
        if (s_osk_col >= osk_cols(r)) s_osk_col = osk_cols(r) - 1;
        sfx_play(SFX_CURSOR);
    } else if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) {
        s_osk_col = (s_osk_col + (pressed & SCE_CTRL_LEFT ? n - 1 : 1)) % n;
        sfx_play(SFX_CURSOR);
    } else if (pressed & s_btn_ok) {
        sfx_play(SFX_DECIDE);
        if (r < 5) osk_key(k_osk[r][s_osk_col]);
        else if (s_osk_col == 0) osk_key(' ');
        else if (s_osk_col == 1) s_osk_upper = !s_osk_upper;
        else if (s_osk_col == 2) osk_back();
        else return osk_finish(1);
    } else if (pressed & SCE_CTRL_SQUARE) {
        sfx_play(SFX_CURSOR), osk_back();
    } else if (pressed & SCE_CTRL_TRIANGLE) {
        sfx_play(SFX_CURSOR), osk_key(' ');
    } else if (pressed & SCE_CTRL_START) {
        sfx_play(SFX_OK);
        return osk_finish(1);
    } else if (pressed & s_btn_back) {
        sfx_play(SFX_CANCEL);
        return osk_finish(0);
    } else {
        return;
    }
    opt_draw();
}

static void opt_back(void);
static void opt_apply(void) {
    int app = s_opt_app, r = s_opt_sel;
    switch (s_opt_mode) {
    case OPT_MENU: {
        int acts[12], n = menu_actions(acts), f = s_opt_folder;
        if (r >= n) return;
        switch (acts[r]) {
        case A_START:
            opt_close();
            mark_played(app);
            save_state();
            launch_app(app, 1);
            break;
        case A_INFO: opt_set_mode(OPT_INFO); break;
        case A_LIVEAREA:
            opt_close();
            s_la_app = app; /* X on it starts the game, as when X opened it */
            xs_log("launch: %s LiveArea from the Triangle menu", s_apps[app].id);
            launch_app(app, 0);
            mark_played(app);
            save_state();
            break;
        case A_MOVE:
            opt_set_mode(OPT_MOVE);
            xs_log("move: %s is in %d", s_apps[app].id, s_apps[app].cat);
            break;
        case A_TO_FOLDER: opt_set_mode(OPT_FOLDER); break;
        case A_DEL_CAT: ucat_item_open(s_selected, 1); break;
        case A_OUT_FOLDER:
            folder_assign(app, 0);
            lists_changed();
            xs_log("%s out of its folder", s_apps[app].id);
            opt_close();
            break;
        case A_HIDE:
            s_apps[app].hidden = 1;
            save_user_cats();
            lists_changed();
            xs_log("hid %s", s_apps[app].id);
            opt_close();
            break;
        case A_OPEN:
            opt_close();
            folder_open(f);
            break;
        case A_RENAME:
            if (name_edit_begin(f)) break;
            folder_cycle_name(f);
            lists_changed(); /* the row shows the new name */
            opt_draw();
            break;
        case A_NEW_FOLDER: {
            int id = folder_create(s_selected, NULL);
            xs_log("folder %d created", id);
            lists_changed();
            opt_close();
            name_edit_begin(id);
            break;
        }
        case A_DELETE:
            /* first press only asks; deleting can't be undone */
            if (s_del_app != app || s_del_row != r) {
                s_del_app = app, s_del_row = r;
                opt_draw();
                break;
            }
            s_del_app = -1;
            opt_close();
            app_uninstall(app);
            break;
        case A_DEL_FOLDER:
            /* first press only asks: the folder's apps go back to the category */
            if (s_del_armed != f || s_del_row != r) {
                s_del_armed = f, s_del_row = r;
                xs_log("folder %d: delete armed", f);
                opt_draw();
                break;
            }
            s_del_armed = 0;
            folder_delete(f);
            xs_log("folder %d deleted", f);
            lists_changed();
            opt_close();
            break;
        }
        return;
    }
    case OPT_FOLDER: {
        int id = r == 0 ? folder_create(s_selected, NULL) : folder_at(r - 1);
        if (id && app >= 0) {
            folder_assign(app, id);
            lists_changed();
            xs_log("%s into folder %d", s_apps[app].id, id);
        }
        opt_close();
        if (r == 0 && id) name_edit_begin(id);
        return;
    }
    case OPT_INFO:
        opt_set_mode(OPT_MENU);
        return;
    case OPT_MOVE:
        r = move_cat_at(r);
        if (app >= 0 && r >= 0 && r < NCAT && s_apps[app].cat != r) {
            s_apps[app].cat = (char)r;
            s_apps[app].user_cat = (char)r;
            save_user_cats();
            lists_changed();
            xs_log("moved %s to %d", s_apps[app].id, r);
        } else {
            xs_log("move: nothing done (app %d, row %d)", app, r);
        }
        opt_close();
        return;
    case OPT_CFG:
        if (r == 0) {
            start_cat_next();
            save_settings();
            opt_draw();
        } else if (r == 1) { /* next colorway, blended in live */
            s_wave_preset = (s_wave_preset + 1) % wave_preset_count();
            save_settings();
            int res = wave_apply(s_wave_preset, 1.5f);
            xs_log("settings: wave %s (%d)", wave_preset_key(s_wave_preset), res);
            opt_draw();
        } else if (r < 8) {
            int c = k_cfg_cats[r - 2];
            s_cat_hidden[c] = !s_cat_hidden[c];
            save_settings();
            s_layout_gen++; /* the bar closes up / opens */
            opt_draw();
        } else if (r >= 9) {
            cfg_activate(r);
            opt_draw();
        } else {
            opt_set_mode(OPT_HIDDEN);
        }
        return;
    case OPT_SHOWHIDE: { /* X toggles; the panel stays open */
        int c = showhide_cat(r);
        if (c >= 0) {
            s_cat_hidden[c] = !s_cat_hidden[c];
            save_settings();
            s_layout_gen++; /* the bar closes up / opens */
            xs_log("settings: category %d %s", c, s_cat_hidden[c] ? "hidden" : "shown");
            opt_draw();
        }
        return;
    }
    case OPT_RESET:
        if (r == 0) reset_all_settings();
        else xs_log("settings: reset cancelled");
        opt_close();
        return;
    case OPT_SELECT:
        if (r == 0) {
            if (s_select_act) sce_paf_free(s_select_act), s_select_act = NULL;
        } else if (s_select_act || (s_select_act = (char *)sce_paf_malloc(12)) != NULL) {
            if (r == 1) sceClibStrncpy(s_select_act, "-", 12);
            else if (s_sel_opts && r - 2 < s_sel_n) sceClibSnprintf(s_select_act, 12, "%.9s", s_apps[s_sel_opts[r - 2]].id);
        }
        save_settings();
        xs_log("settings: select button %s", s_select_act ? s_select_act : "arrange");
        s_cfg_dirty = 1;
        opt_close();
        return;
    case OPT_UCAT: {
        int c = ucat_at(r);
        if (c >= 0) {
            s_ucat_cur = c;
            opt_set_mode(OPT_UCAT_ITEM);
        } else { /* Create: the first free slot, named on the keyboard */
            for (c = NCAT_FIXED; c < NCAT && cat_exists(c); c++) {
            }
            if (c < NCAT) name_cat_begin(c);
        }
        return;
    }
    case OPT_UCAT_ITEM: {
        int c = s_ucat_cur;
        if (!cat_exists(c)) return opt_close();
        if (r == 0) {
            name_cat_begin(c);
        } else if (r == 1) { /* user: a list to pick from, not X cycling */
            opt_set_mode(OPT_UCAT_ICON);
            s_opt_sel = s_ucat_icon[c - NCAT_FIXED];
            opt_draw();
        } else if (r == 2) { /* user: put apps in it (it was empty: "0 apps back") */
            opt_set_mode(OPT_UCAT_APPS);
            s_opt_sel = 0;
            opt_draw();
            xs_log("custom category %d: app list (%d apps)", c, ucat_app_count());
        } else if (!s_ucat_del) {
            s_ucat_del = 1;
            opt_draw();
        } else {
            ucat_delete(c);
            if (s_ucat_from_xmb) s_ucat_from_xmb = 0, opt_close(); /* from the XMB: done */
            else ucat_panel_open(0);
        }
        return;
    }
    case OPT_UCAT_ICON: { /* commits the pick, back to the category's panel */
        int c = s_ucat_cur;
        if (cat_exists(c) && r >= 0 && r < NCAT_FIXED) {
            s_ucat_icon[c - NCAT_FIXED] = (uint8_t)r;
            ucat_tex(c);
            save_settings();
            xs_log("custom category %d: icon of %s (picked from the list)", c, cat_name(r));
        }
        opt_set_mode(OPT_UCAT_ITEM);
        s_opt_sel = 1;
        opt_draw();
        return;
    }
    case OPT_UCAT_APPS: { /* X adds the app, or takes it back to where it came from */
        int c = s_ucat_cur, i = ucat_app_at(r);
        if (!cat_exists(c) || i < 0) return;
        if (s_apps[i].cat == c) s_apps[i].user_cat = -1, s_apps[i].cat = (char)default_cat(i);
        else s_apps[i].user_cat = (char)c, s_apps[i].cat = (char)c;
        save_user_cats();
        lists_changed();
        xs_log("custom category %d: %s %s", c, s_apps[i].id, s_apps[i].cat == c ? "added" : "taken out");
        opt_draw();
        return;
    }
    case OPT_EMU:
        if (s_emu_opts && r < s_emu_n) {
            int was_off = s_emu[s_emu_console][0] == '-';
            sceClibStrncpy(s_emu[s_emu_console], s_emu_opts[r], EMU_LEN);
            save_settings();
            if (was_off != (s_emu[s_emu_console][0] == '-')) s_roms_rescan = 1; /* its ROMs come / go */
            xs_log("settings: %s emulator %s (picked from the list)", k_cores[s_emu_console].name, s_emu[s_emu_console]);
            s_cfg_dirty = 1; /* the row shows it */
        }
        opt_close();
        return;
    case OPT_WAVE: /* keep the previewed colorway */
        s_wave_preset = r;
        save_settings();
        xs_log("settings: wave %s", wave_preset_key(r));
        s_cfg_dirty = 1;
        if (wave_preset_custom(r) >= 0 && wavec()) { /* a custom one: its RGB sliders */
            s_wedit = wave_preset_custom(r);
            opt_set_mode(OPT_WAVE_EDIT);
            xs_log("wave: custom %d editor open (swatches after saturation)", s_wedit + 1);
            return;
        }
        opt_close();
        return;
    case OPT_WAVE_EDIT:
        if (r == 14 && s_wavec && s_wedit >= 0) { /* Reset to Default: this slot's colours and sliders */
            uint8_t *v = &s_wavec[s_wedit * WC];
            sceClibMemcpy(v, wave_custom_default(s_wedit), 9);
            v[9] = 128, v[10] = 0, v[11] = 128, v[12] = 128, v[13] = 128;
            s_wedit_dirty = 1;
            save_settings();
            opt_draw();
            xs_log("wave: custom %d reset to default", s_wedit + 1);
        }
        return;
    case OPT_WAVE_RGB:
        opt_back();
        return;
    case OPT_HIDDEN: {
        int h = hidden_app(r);
        if (h >= 0) {
            s_apps[h].hidden = 0;
            save_user_cats();
            lists_changed();
            xs_log("unhid %s", s_apps[h].id);
            int n = hidden_count();
            if (s_opt_sel >= n) s_opt_sel = n ? n - 1 : 0;
            opt_draw();
        }
        return;
    }
    }
}

/* Circle: back one level, or close */
static void opt_back(void) {
    if (s_opt_mode == OPT_INFO || s_opt_mode == OPT_MOVE || s_opt_mode == OPT_FOLDER) {
        int m = s_opt_mode == OPT_MOVE ? 2 : s_opt_mode == OPT_FOLDER ? 3 : 1;
        opt_set_mode(OPT_MENU);
        s_opt_sel = m;
        opt_draw();
    } else if (s_opt_mode == OPT_WAVE) { /* back: the saved colorway again */
        wave_apply(s_wave_preset, 0.4f);
        opt_close();
    } else if (s_opt_mode == OPT_UCAT_ICON || s_opt_mode == OPT_UCAT_APPS) { /* back to the category's panel, on that row */
        int row = s_opt_mode == OPT_UCAT_ICON ? 1 : 2;
        opt_set_mode(OPT_UCAT_ITEM);
        s_opt_sel = row;
        opt_draw();
    } else if (s_opt_mode == OPT_UCAT_ITEM) {
        if (s_ucat_from_xmb) s_ucat_from_xmb = 0, opt_close(); /* opened from the XMB: back is back to it */
        else ucat_panel_open(s_ucat_cur);
    } else if (s_opt_mode == OPT_WAVE_RGB) { /* back to Custom N, on this colour */
        int p = s_wpart;
        opt_set_mode(OPT_WAVE_EDIT);
        s_opt_sel = p;
        opt_draw();
    } else if (s_opt_mode == OPT_WAVE_EDIT) { /* back to the colour list, on this custom swatch */
        if (s_wedit_dirty) s_wedit_dirty = 0, s_wave_applied = wave_apply(s_wave_preset, 0.0f);
        xs_log("wave: custom %d saved", s_wedit + 1);
        opt_set_mode(OPT_WAVE);
        s_opt_sel = s_wave_preset;
        opt_draw();
    } else {
        opt_close();
    }
}

/* one category left (-1) or right (+1), skipping hidden ones; 1 if it moved */
static int move_cat(int step) {
    int sel = cat_next(s_selected, step);
    if (sel < 0) return 0;
    s_item_cat[s_selected] = s_item;
    s_selected = sel;
    s_item = s_item_cat[sel];
    anim_snap(&s_item_anim, (float)s_item);
    anim_go(&s_cat_anim, (float)cat_vpos(sel), CAT_ANIM_MS);
    s_state_dirty = 1; /* written by frame() once still (launch paths save at once) */
    if (s_arrange) set_label(); /* else layout_items names it as the new list comes in (#11) */
    return 1;
}

/* list cursor to it (clamped); 1 if it moved */
static int move_item(int it) {
    int n = view_n();
    if (it > n - 1) it = n - 1;
    if (it < 0) it = 0;
    if (it == s_item) return 0;
    s_item = it;
    anim_go(&s_item_anim, (float)it, ITEM_ANIM_MS);
    return 1;
}

/* ---------- front touch panel: swipe and tap ----------
 * Horizontal drag: a category per 70 px. Vertical drag: a row per row
 * height, and a flick carries on. Tap: the selected row launches, another
 * row or a category icon is selected. In a folder, a drag to the right or a
 * tap on the breadcrumb goes back. The top 32 px stay the system's (tray). */
#define TOUCH_CAT_PX 70
/* SceShell's home strip follows a sideways drag too (it never gets switched
 * off: SetActivate(false) on it, even briefly, broke the PS button later).
 * After a sideways drag on the XMB, the strip is snapped back home. */
static int s_strip_snap;
#define TOUCH_ROW_PX ITEM_STEP /* screen px per row */
static void touch_input(void) {
    static int down, sx, sy, ly, axis, applied, start_item;
    static uint64_t t0, tl;
    static float vy; /* px/s, smoothed */
    SceTouchData td;
    sce_paf_memset(&td, 0, sizeof td);
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) < 0) return;
    int on = td.reportNum > 0;
    int x = on ? td.report[0].x / 2 : 0, y = on ? td.report[0].y / 2 : 0; /* panel 1920x1088 -> screen */
    uint64_t now = now_us();
    if (on && !down) {
        if (y < 32) { /* the status bar's edge: not ours */
            down = 2;
            return;
        }
        down = 1, sx = x, sy = ly = y, axis = 0, applied = 0, start_item = s_item, t0 = tl = now, vy = 0.0f;
        static int logged;
        if (!logged) logged = 1, xs_log("touch: first press at %d,%d", x, y);
        return;
    }
    if (down == 2) {
        if (!on) down = 0;
        return;
    }
    if (!down) return;
    if (on) {
        int dx = x - sx, dy = y - sy;
        int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
        if (!axis && (ax > 18 || ay > 18)) axis = ax > ay ? 1 : 2;
        if (now > tl) {
            float inst = (float)(y - ly) * 1e6f / (float)(now - tl);
            vy = vy * 0.6f + inst * 0.4f;
        }
        ly = y, tl = now;
        if (axis == 1) {
            if (s_open_folder) {
                if (dx > TOUCH_CAT_PX) folder_close(), down = 2; /* drag right: back */
                return;
            }
            s_strip_snap = 1; /* SceShell's strip must not follow this drag */
            int want = -dx / TOUCH_CAT_PX; /* finger left = next category */
            while (applied < want) move_cat(1), applied++;
            while (applied > want) move_cat(-1), applied--;
            s_rest_frames = 0, s_state_t = now;
        } else if (axis == 2) {
            move_item(start_item + (int)(-dy / TOUCH_ROW_PX)); /* finger up = further down the list */
            s_rest_frames = 0, s_state_t = now;
        }
        return;
    }
    /* released */
    down = 0;
    if (axis == 1) s_strip_snap = 1;
    if (axis == 2) {
        if (now - tl > 80000) vy = 0.0f; /* the finger stopped before lifting */
        if (vy > 700.0f || vy < -700.0f) {
            int extra = (int)(-vy / 500.0f);
            if (extra > 12) extra = 12;
            if (extra < -12) extra = -12;
            move_item(s_item + extra);
        }
        return;
    }
    if (axis || now - t0 > 400000) return; /* a drag, or a long press: no tap */
    /* tap, in screen px (paf y up -> screen y down) */
    float bar_y = 272.0f - BAR_Y, sel_x = SEL_X + 480.0f;
    float row_sel = 272.0f - ITEM_SEL_Y, row_below1 = 272.0f - ITEM_BELOW1_Y, row_above = 272.0f - ITEM_ABOVE_Y;
    if (s_open_folder && x < 250) { /* the breadcrumb */
        folder_close();
        return;
    }
    if (y > bar_y - 45.0f && y < bar_y + 45.0f) { /* the category bar */
        if (s_open_folder) {
            folder_close();
            return;
        }
        float f = ((float)x - sel_x) / STEP_X;
        int steps = (int)(f + (f >= 0 ? 0.5f : -0.5f));
        for (; steps > 0; steps--) move_cat(1);
        for (; steps < 0; steps++) move_cat(-1);
        return;
    }
    if (x < sel_x - 60.0f) return; /* left of the list */
    if (y > row_sel - 30.0f && y < row_sel + 30.0f) {
        launch_selected();
        return;
    }
    if (y > row_sel + 30.0f) {
        float f = ((float)y - row_below1) / TOUCH_ROW_PX;
        move_item(s_item + 1 + (int)(f + (f >= 0 ? 0.5f : -0.5f)));
    } else if (y > row_above - 25.0f && y < row_above + 25.0f) {
        move_item(s_item - 1);
    }
    s_rest_frames = 0, s_state_t = now;
}

/* D-pad with key repeat when held; X launches. */
static uint64_t s_bounce_t;
/* PS3 idle dim: after 30 s without input the icons and text fade out and
 * only the wave moves; the press that wakes it does nothing else */
static uint64_t s_last_input;
static int s_idle, s_idle_swallow;
static ui::Widget *s_root;
static void idle_tick(int active) {
    static float a = 1.0f, set = -1.0f;
    static uint64_t t;
    uint64_t now = now_us();
    float dt = t ? (float)(now - t) * 1e-6f : 0.0f;
    t = now;
    if (!active || s_opt_open || s_name_folder || !s_last_input) s_last_input = now, s_idle = 0;
    int io = s_oled && !s_idle_opt ? 2 : s_idle_opt; /* OLED care: Idle dim Off counts as 1 minute */
    if (!s_idle && k_idle_s[io] && now - s_last_input > (uint64_t)k_idle_s[io] * 1000000ull) {
        s_idle = 1;
        xs_log("idle: XMB dimmed after %d s", k_idle_s[io]);
    }
    /* OLED care: the clock band softer (80%) and gone after 15 s without
     * input (0.6 s out, back in 0.25 s with any button or touch) */
    static float ca = 1.0f, cset = -1.0f;
    float ct = !s_oled ? 1.0f : active && now - s_last_input > 15000000ull ? 0.0f : 0.8f;
    if (ca > ct) ca -= dt / 0.6f, ca = ca < ct ? ct : ca;
    else if (ca < ct) ca += dt / 0.25f, ca = ca > ct ? ct : ca;
    if (ca != cset) {
        static int logged;
        if (ct == 0.0f && ca == 0.0f && !logged++) xs_log("oled: clock faded after 15 s idle");
        cset = ca;
        if (s_clock) s_clock->SetColor(1.0f, 1.0f, 1.0f, ca);
        if (s_clock_line) s_clock_line->SetColor(1.0f, 1.0f, 1.0f, 0.25f * ca);
    }
    if (!active) a = 1.0f; /* away: back at once */
    else if (s_idle) a -= dt / 1.0f; /* 1 s out */
    else a += dt / 0.25f; /* 0.25 s back */
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    if (s_root && a != set) set = a, s_root->SetMetaAlpha(a * a * (3.0f - 2.0f * a));
}
/* key repeat for the side panel and the keyboard (the XMB lists have their
 * own, with the stick): D-pad held = a move now, again after 300 ms, then
 * every 200 ms speeding up 1.4x per step to 70 ms (PS3 feel) */
static unsigned panel_repeat(unsigned buttons, unsigned pressed) {
    static unsigned held;
    static uint64_t next;
    static int step_ms;
    unsigned dir = buttons & (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT);
    uint64_t t = now_us();
    unsigned fire = 0;
    if (dir != held || (pressed & dir)) {
        fire = pressed & dir;
        next = t + 300000, step_ms = 200;
    } else if (dir && t >= next) {
        fire = dir;
        next = t + (uint64_t)step_ms * 1000;
        step_ms = (int)(step_ms / 1.4f);
        if (step_ms < 70) step_ms = 70;
    }
    held = dir;
    return fire;
}
/* Arrange categories: Left/Right picks one, X lifts it, Left/Right then
 * carries it along the bar (swapping, no list rebuild), X sets it down,
 * Circle / Triangle / Start finish. The order is saved with the settings. */
static void arrange_begin(void) {
    if (s_open_folder) folder_close();
    if (s_open_folder) folder_close(); /* from a settings group: the groups, then out */
    s_arrange = 1;
    set_label();
    xs_log("arrange: on");
}
static void arrange_input(unsigned pressed) {
    if (pressed & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) {
        int step = pressed & SCE_CTRL_LEFT ? -1 : 1;
        if (s_arrange == 1) {
            if (move_cat(step)) sfx_play(SFX_CURSOR);
        } else {
            int n = cat_next(s_selected, step);
            if (n < 0) return;
            uint8_t t = s_cat_rank[n];
            s_cat_rank[n] = s_cat_rank[s_selected], s_cat_rank[s_selected] = t;
            for (int i = 0; i < NCAT; i++) s_cat_slide[i] = 0.0f;
            s_cat_slide[n] = (float)step; /* drawn from where it was, sliding over */
            s_swap_t = now_us();
            anim_go(&s_cat_anim, (float)cat_vpos(s_selected), 150);
            sfx_play(SFX_CURSOR);
        }
        set_label();
    } else if (pressed & s_btn_ok) {
        s_arrange = s_arrange == 1 ? 2 : 1;
        if (s_arrange == 1) save_settings();
        sfx_play(SFX_DECIDE);
        set_label();
    } else if (pressed & (s_btn_back | SCE_CTRL_TRIANGLE | SCE_CTRL_START)) {
        s_arrange = 0;
        save_settings();
        sfx_play(SFX_CANCEL);
        set_label();
        char o[NCAT + 1];
        for (int r = 0; r < NCAT; r++) o[r] = (char)('0' + cat_at_rank(r));
        o[NCAT] = 0;
        xs_log("arrange: done, order %s", o);
    }
}
/* left stick as a D-pad (dead zone around the centre, 128). The stick
 * needs analog sampling (per process, set once); 0/0 = no stick data.
 * Dominant axis with hysteresis: a direction engages past +-78 from the
 * centre and holds until back inside +-50, so a stick resting near the
 * edge doesn't flicker (each flicker would restart the key repeat).
 * Read once per frame (it keeps state): the lists and the Triangle menu. */
static unsigned stick_dir(const SceCtrlData &pad) {
    static int analog_set;
    if (!analog_set) analog_set = 1, sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    static unsigned stick;
    if (pad.lx == 0 && pad.ly == 0) stick = 0;
    else {
        int dx = (int)pad.lx - 128, dy = (int)pad.ly - 128;
        int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
        int held_mag = stick & (SCE_CTRL_UP | SCE_CTRL_DOWN) ? ay : stick ? ax : 0;
        int held_sign = stick & (SCE_CTRL_UP | SCE_CTRL_DOWN) ? (stick == SCE_CTRL_DOWN) == (dy > 0)
                                                              : (stick == SCE_CTRL_RIGHT) == (dx > 0);
        if (!(stick && held_mag > 50 && held_sign)) {
            if (ay >= ax && ay > 78) stick = dy < 0 ? SCE_CTRL_UP : SCE_CTRL_DOWN;
            else if (ax > ay && ax > 78) stick = dx < 0 ? SCE_CTRL_LEFT : SCE_CTRL_RIGHT;
            else stick = 0;
        }
    }
    return stick;
}
static void handle_input(void) {
    static unsigned held, old_buttons;
    static uint64_t next_repeat;
    static int repeat_ms;
    SceCtrlData pad;
    sce_paf_memset(&pad, 0, sizeof pad);
    sceCtrlPeekBufferPositive(0, &pad, 1);
    unsigned pressed = pad.buttons & ~old_buttons;
    old_buttons = pad.buttons;
    {   /* idle dim: any button, stick or touch counts; a wake press is swallowed until released */
        SceTouchData td;
        sce_paf_memset(&td, 0, sizeof td);
        int touching = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) >= 0 && td.reportNum > 0;
        int dx = (int)pad.lx - 128, dy = (int)pad.ly - 128;
        int stick = (pad.lx || pad.ly) && (dx * dx + dy * dy > 60 * 60);
        int any = pad.buttons || touching || stick;
        if (any) {
            if (s_idle) s_idle = 0, s_idle_swallow = 1, xs_log("idle: woken");
            s_last_input = now_us();
        }
        if (s_idle_swallow) {
            if (any) return;
            s_idle_swallow = 0;
        }
    }
    /* a launch is under way (or its error dialog is up): the buttons belong to it */
    if (s_launch_frames) return;
    /* the stick, once per frame; its new direction counts as a press */
    static unsigned stick_old;
    unsigned stick = stick_dir(pad), stick_new = stick & ~stick_old;
    stick_old = stick;
    if (s_opt_open) { /* D-pad and stick (user): held keys repeat in the panel and the keyboard; the panel returns below, so the XMB behind never moves */
        /* colour sliders: Left/Right change values, so the stick only moves between rows there */
        unsigned sm = s_opt_mode == OPT_WAVE_EDIT || s_opt_mode == OPT_WAVE_RGB ? (SCE_CTRL_UP | SCE_CTRL_DOWN) : ~0u;
        static int logged;
        if ((stick_new & sm) && !logged++) xs_log("triangle menu: left stick browses it (mode %d)", s_opt_mode);
        pressed = (pressed & ~(SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) | panel_repeat(pad.buttons | (stick & sm), pressed | (stick_new & sm));
    }
    if (s_opt_open && s_opt_mode == OPT_NAME) {
        osk_input(pressed);
        return;
    }
    if (s_opt_open) {
        if (pressed & s_btn_ok) sfx_play(s_opt_mode == OPT_WAVE ? SFX_OK : SFX_DECIDE), opt_apply();
        else if (pressed & s_btn_back) sfx_play(SFX_CANCEL), opt_back();
        else if (pressed & SCE_CTRL_TRIANGLE) sfx_play(SFX_CANCEL), s_opt_mode == OPT_WAVE || s_opt_mode == OPT_WAVE_EDIT || s_opt_mode == OPT_WAVE_RGB ? opt_back() : opt_close();
        else if (wedit_val(s_opt_sel) && (pressed & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER))) {
            int d = pressed & SCE_CTRL_LEFT ? -5 : pressed & SCE_CTRL_RIGHT ? 5 : pressed & SCE_CTRL_LTRIGGER ? -32 : 32;
            uint8_t *v = wedit_val(s_opt_sel);
            int x = *v + d;
            *v = (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
            s_wedit_dirty = 1;
            save_settings(); /* debounced write */
            sfx_play(SFX_CURSOR), opt_draw();
        }
        else if (pressed & SCE_CTRL_UP && s_opt_sel > 0) s_opt_sel--, sfx_play(SFX_CURSOR), opt_draw(), wave_preview();
        else if (pressed & SCE_CTRL_DOWN && s_opt_sel < opt_count() - 1) s_opt_sel++, sfx_play(SFX_CURSOR), opt_draw(), wave_preview();
        return;
    }
    if (s_arrange) {
        arrange_input(pressed | panel_repeat(pad.buttons, pressed));
        return;
    }
    if (pressed & SCE_CTRL_SELECT) { /* XMB Settings > Select button */
        int app = select_app();
        if (app >= 0) {
            xs_log("select: starting %s", s_apps[app].id);
            sfx_play(SFX_DECIDE);
            mark_played(app);
            save_state();
            launch_app(app, 1);
            return;
        }
        if (!s_select_act && !s_open_folder) { /* default: Arrange */
            arrange_begin();
            return;
        }
    }
    if (pressed & SCE_CTRL_TRIANGLE) {
        sfx_play(SFX_OPTION);
        opt_open();
        return;
    }
    touch_input();
    if (s_launch_frames) return; /* a tap launched */
    if (pressed & s_btn_ok) {
        int f0 = s_open_folder, c0 = s_cfg_dirty;
        launch_selected();
        /* a folder / XMB Settings opened: the category sound; a settings row toggled: OK */
        sfx_play(s_open_folder != f0 ? SFX_CATEGORY : s_cfg_dirty != c0 && !s_opt_open ? SFX_OK : SFX_DECIDE);
    }
    if (pressed & s_btn_back && s_open_folder) {
        sfx_play(SFX_CANCEL);
        folder_close();
        return;
    }

    if (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) {
        int n = view_n();
        int it = s_item + ((pressed & SCE_CTRL_RTRIGGER) ? 5 : -5);
        if (it < 0) it = 0;
        if (it > n - 1) it = n > 0 ? n - 1 : 0;
        if (it != s_item) s_item = it, s_rest_frames = 0, anim_go(&s_item_anim, (float)it, ITEM_ANIM_MS), sfx_play(SFX_CURSOR);
        return;
    }
    unsigned dir = pad.buttons & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_UP | SCE_CTRL_DOWN);
    dir |= stick;
    /* PS3 key repeat: 300 ms, then 200 ms, faster by 1.4x each time, down to 50 ms */
    int move = 0;
    uint64_t t = now_us();
    if (dir && dir != held) {
        move = 1;
        next_repeat = t + 300000;
        repeat_ms = 200;
    } else if (dir && t >= next_repeat) {
        move = 1;
        next_repeat = t + (uint64_t)repeat_ms * 1000;
        repeat_ms = (int)(repeat_ms / 1.4f);
        if (repeat_ms < 50) repeat_ms = 50;
    }
    held = dir;
    if (!move) {
        s_rest_frames++;
        return;
    }
    s_rest_frames = 0;
    s_state_t = t; /* any move postpones a pending state write */
    if ((dir & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) && s_open_folder) {
        if (dir & SCE_CTRL_LEFT) sfx_play(SFX_CANCEL), folder_close(); /* left goes back, as on the PS3 */
        return;
    }
    int c0 = s_selected, i0 = s_item;
    if (dir & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) move_cat((dir & SCE_CTRL_RIGHT) ? 1 : -1);
    else move_item(s_item + ((dir & SCE_CTRL_DOWN) ? 1 : -1));
    if (s_selected != c0 || s_item != i0) sfx_play(SFX_CURSOR); /* at an end: silent, as on the PS3 */
    else if (t - s_bounce_t > 250000) { /* at an end: the list nudges and settles (once per 250 ms when held) */
        s_bounce_t = t;
        float k = (dir & (SCE_CTRL_DOWN | SCE_CTRL_RIGHT)) ? 0.14f : -0.14f;
        if (dir & (SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) anim_kick(&s_cat_anim, k, ITEM_ANIM_MS);
        else if (view_n() > 0) anim_kick(&s_item_anim, k, ITEM_ANIM_MS);
        static int logged;
        if (!logged++) xs_log("bounce at list end");
    }
}

static int s_overlays; /* pages open over the home screen */
static void crash_checks(int home_shown, int qm);
static void notice_probe(ui::Widget *home);
static void load_theme_icons(void);
static void start_cache_thread(void);

/* SceShell's status bar (and its notification bubble) invisible while the
 * XMB has the screen, as on the PS3: alpha only, never Hide(), so the tray
 * and the notification logic keep running. Back to full alpha as soon as
 * the XMB lets go (launch, Quick Menu, LiveArea, no home page). */
static void set_focus_tree(ui::Widget *w, bool on, int depth);
static void statusbar_fade(int faded) {
    static ui::Widget *w;
    static int cur;
    static float saved = 1.0f; /* Sony's meta alpha, put back as it was */
    if (w != s_statusbar) w = s_statusbar, cur = 0; /* a new bar starts visible */
    if (!w || cur == faded) return;
    cur = faded;
    /* meta alpha multiplies down the whole tree (SetColor stopped at the
     * root: the bar's planes and the bubble stayed) */
    if (faded) saved = w->GetMetaAlpha(), w->SetMetaAlpha(0.0f);
    else w->SetMetaAlpha(saved);
    xs_log("status bar %s (meta alpha %d%%)", faded ? "faded" : "shown", (int)(saved * 100.0f));
}

/* the status bar's taps and focus: off while it is faded (statusbar_fade) */
static void statusbar_quiet(int quiet) {
    static ui::Widget *w;
    static int cur;
    if (w != s_statusbar) w = s_statusbar, cur = 0; /* a new bar starts active */
    if (!w || cur == quiet) return;
    cur = quiet;
    w->SetActivate(!quiet);
    set_focus_tree(w, !quiet, 0);
    static int logs;
    if (logs++ < 6) xs_log("status bar: taps %s", quiet ? "off (faded)" : "on");
}

/* one-time dump of the status bar's widgets (hash, children), to find
 * the bar's background and the notification bubble if the page-wide alpha
 * doesn't reach them */
static void sb_dump(ui::Widget *w, int depth, int *lines) {
    if (!w || depth > 6 || *lines >= 80) return;
    int n = w->GetChildrenNum();
    xs_log("sb %*s%08X kids %d", depth * 2, "", (unsigned)w->GetName().GetIDHash(), n);
    (*lines)++;
    for (int i = 0; i < n; i++) sb_dump(w->GetChild(i), depth + 1, lines);
}

/* user (blue frames): Sony's focus frame was drawn around the hidden bubble
 * grid and the LiveArea strip's hidden edge button after the XMB handed the
 * buttons back. Turned on again, focus now goes to visible widgets only: a
 * hidden one (and all under it) stays unfocusable, so no frame on it. */
static int s_focus_kept_off;
static void set_focus_tree(ui::Widget *w, bool on, int depth) {
    if (!w || depth > 24) return;
    if (on && !w->IsVisible()) {
        s_focus_kept_off++;
        return;
    }
    w->EnableFocusEvent(on);
    int n = w->GetChildrenNum();
    for (int i = 0; i < n; i++) set_focus_tree(w->GetChild(i), on, depth + 1);
}

/* SceShell's home is a horizontal strip (ScrollView 9CC405A3): the bubble
 * page at x 0, each open LiveArea one screen further right. Its first child
 * holds them all and moves: x 0 = home page, -960 = a LiveArea. */
#define HASH_HOME_SCROLL 0x9CC405A3u
/* Widget::m_pos is at 0x28 (x first) */
static float pos_x(ui::Widget *w) { return *(const float *)((const char *)w + 0x28); }
static float pos_y(ui::Widget *w) { return *(const float *)((const char *)w + 0x2C); } /* paf: up is + */


/* Quick Menu (SceShell's impose_plugin) on screen? It opens no page through
 * PageOpen(id); paf keeps every plugin's pages in draw_order, but 3 of them
 * are "visible" all the time. So: the state at boot (Quick Menu closed) is
 * the baseline, and any change from it means the Quick Menu is up. */
#define QM_MAX 8
static int quick_menu_open(void) {
    static Plugin *impose;
    static int tries, base_n = -1;
    static ui::Scene *base_pg[QM_MAX];
    static int base_vis[QM_MAX];
    if (!impose) {
        if (tries > 600) return 0;
        tries++;
        impose = Plugin::Find("impose_plugin");
        if (!impose) return 0;
    }
    int n = (int)impose->draw_order.size();
    if (base_n < 0) {
        base_n = n < QM_MAX ? n : QM_MAX;
        for (int i = 0; i < base_n; i++) {
            base_pg[i] = impose->draw_order[i].page;
            base_vis[i] = base_pg[i] && ((ui::Widget *)base_pg[i])->IsVisible();
            xs_log("impose page %d: %08X visible %d", i, base_pg[i] ? (unsigned)((ui::Widget *)base_pg[i])->GetName().GetIDHash() : 0,
                   base_vis[i]);
        }
    }
    int open = n != base_n;
    for (int i = 0; i < n && i < QM_MAX && !open; i++) {
        ui::Scene *pg = impose->draw_order[i].page;
        int v = pg && ((ui::Widget *)pg)->IsVisible();
        if (pg != base_pg[i] || v != base_vis[i]) open = 1;
    }
    static int last = -1;
    if (open != last) {
        xs_log("quick menu %s (%d pages)", open ? "open" : "closed", n);
        if (open)
            for (int i = 0; i < n && i < QM_MAX; i++) {
                ui::Scene *pg = impose->draw_order[i].page;
                xs_log("  page %d: %08X visible %d", i, pg ? (unsigned)((ui::Widget *)pg)->GetName().GetIDHash() : 0,
                       pg && ((ui::Widget *)pg)->IsVisible());
            }
        last = open;
    }
    return open;
}

struct HandlerMask : ui::Handler {
    static uint32_t &bits(ui::Handler *h) { return static_cast<HandlerMask *>(h)->m_event_enable; }
};
static ui::Widget *s_strip; /* found again whenever SceShell opens a new home page */
/* PS on home opens SceShell's app switcher. From that press the XMB is
 * hidden and takes no input or touch (no snapping either), until PS again,
 * the strip leaving for a LiveArea / app, or the strip resting back at home
 * (x 0) for 400 ms after it had moved. */
static int s_ps_switch;
static int s_row_vis, s_row_bad;
static int s_row_trusted; /* seen SceShell hide the store row on close: visible = switcher, always */
static void ps_switch_poll(float x0) {
    static unsigned old;
    static int moved;
    static uint64_t home_t;
    SceCtrlData pad;
    sce_paf_memset(&pad, 0, sizeof pad);
    sceCtrlPeekBufferPositive(0, &pad, 1);
    unsigned ps = pad.buttons & 0x00010000u, edge = ps & ~old;
    old = ps;
    uint64_t now = now_us();
    /* closing the switcher on its Home card (X, O or a tap) leaves the strip
     * at x 0 without a PS press: remember the pick, check where the strip is */
    static unsigned old_pick;
    static uint64_t pick_t;
    static int touching, tx0, ty0, tmoved;
    unsigned pick = pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE);
    int tapped = 0;
    {
        SceTouchData td;
        sce_paf_memset(&td, 0, sizeof td);
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1);
        if (td.reportNum > 0) {
            int x = td.report[0].x, y = td.report[0].y;
            if (!touching) tx0 = x, ty0 = y, tmoved = 0;
            else if ((x - tx0) * (x - tx0) + (y - ty0) * (y - ty0) > 40 * 40) tmoved = 1; /* a swipe through the cards */
            touching = 1;
        } else {
            tapped = touching && !tmoved;
            touching = 0;
        }
    }
    if (s_ps_switch && ((pick & ~old_pick) || tapped)) pick_t = now;
    old_pick = pick;
    if (edge) {
        s_ps_switch = !s_ps_switch, moved = 0, home_t = now, pick_t = 0;
        xs_log("ps: switcher %s (strip x %d)", s_ps_switch ? "on, XMB hidden" : "off", (int)x0);
        return;
    }
    if (!s_ps_switch) return;
    /* p42 log: with a trusted row up, these guesses and the row fought every
     * frame ("off (left home)" / "on (store row still up)", dozens a second).
     * The row is the authority: the switcher stays on until it is gone or PS */
    if (s_row_trusted && s_row_vis) return;
    if (x0 <= -480.0f || !s_home->IsVisible()) {
        s_ps_switch = 0;
        xs_log("ps: switcher off (left home)");
    } else if (x0 <= -3.0f) {
        moved = 1, home_t = now;
    } else if (moved && now - home_t > 400000) {
        s_ps_switch = 0;
        xs_log("ps: switcher off (back home)");
    } else if (pick_t && now - pick_t > 700000) {
        /* a card was picked 0.7 s ago and the strip is still home: the Home card */
        s_ps_switch = 0, pick_t = 0;
        xs_log("ps: switcher off (Home card picked)");
    }
}

/* user: the PS Store row at the bottom of the PS-button switcher. The
 * switcher dump (p40): plane 7D744DC2, 960x170 at y 459, three 282x108
 * plane_buttons, a direct child of the home strip 9CC405A3. Hidden whenever
 * SceShell shows it (looked up each time, never held). */
#define HASH_STORE_ROW 0x7D744DC2u
/* The row is also the switcher signal: SceShell shows it each time the
 * switcher opens (p41: our Hide() was undone on every open). So it is made
 * see-through (meta alpha, rule 4) and untouchable instead of hidden, and
 * while it is visible the XMB stays off, whatever the PS-press count says
 * (user: PS on the switcher sometimes left the XMB drawn over the cards).
 * If it is still visible 1 s after the switcher closed, SceShell doesn't
 * hide it on close: stop trusting it. */
static void hide_store_row(ui::Widget *strip) {
    s_row_vis = 0;
    for (int i = 0; i < strip->GetChildrenNum(); i++) {
        ui::Widget *w = strip->GetChild(i);
        if (!w || w->GetName().GetIDHash() != HASH_STORE_ROW || !w->IsVisible()) continue;
        s_row_vis = 1;
        w->SetMetaAlpha(0.0f);
        HandlerMask::bits(w) &= ~(uint32_t)(ui::EV_TOUCH | ui::EV_POINT);
        for (int k = 0; k < w->GetChildrenNum(); k++)
            if (ui::Widget *c = w->GetChild(k)) HandlerMask::bits(c) &= ~(uint32_t)(ui::EV_TOUCH | ui::EV_POINT);
        static int logged;
        if (logged++ < 2) xs_log("switcher: store row %08X see-through", HASH_STORE_ROW);
    }
}
static int on_home_page(void) {
    if (!s_home) return 0;
    if (!s_strip) s_strip = find_hash(s_home, HASH_HOME_SCROLL, 0);
    ui::Widget *strip = s_strip;
    if (strip) hide_store_row(strip);
    if (!strip || strip->GetChildrenNum() < 1) return 1;
    float x0 = pos_x(strip->GetChild(0));
    ps_switch_poll(x0);
    {
        static int was_vis;
        static uint64_t off_t;
        uint64_t t = now_us();
        if (!s_row_bad) {
            if (s_row_vis && !s_ps_switch && !off_t && !was_vis) {
                s_ps_switch = 1;
                xs_log("ps: switcher on (store row shown)");
            }
            int &trusted = s_row_trusted;
            if (trusted && s_row_vis && !s_ps_switch) {
                s_ps_switch = 1;
                xs_log("ps: switcher on (store row still up)");
            }
            if (!s_row_vis && was_vis) {
                s_ps_switch = 0, off_t = 0;
                if (!trusted++) xs_log("ps: switcher off (store row gone), row trusted");
            }
            /* not trusted yet: switcher closed by PS / a card while the row stays up */
            if (!trusted && s_row_vis && !s_ps_switch) {
                if (!off_t) off_t = t;
                else if (t - off_t > 1000000) {
                    s_row_bad = 1;
                    xs_log("ps: store row stays after the switcher, not used");
                }
            } else off_t = 0;
        }
        was_vis = s_row_vis;
    }
    if (s_ps_switch) return 0;
    if (x0 <= -480.0f) return 0; /* scrolled to a LiveArea */
    /* SceShell's app switcher (PS on home: glowing Home + fanned cards)
     * keeps page 0 near x 0, so also: pages packed closer than a screen,
     * or page 0 parked left of 0 for 250 ms (home rests at 0). */
    if (strip->GetChildrenNum() > 1) {
        float gap = pos_x(strip->GetChild(1)) - x0;
        if (gap > 0.0f && gap < 600.0f) return 0;
    }
    static float last = 0.0f;
    static uint64_t since;
    uint64_t now = now_us();
    if (x0 != last) last = x0, since = now;
    if (x0 <= -3.0f && now - since > 250000) return 0;
    return 1;
}

/* Touch on the XMB must never slide SceShell's strip to the running app
 * (user, locked.md). Only the strip's and home page's touch bit is masked
 * while the XMB owns input: no SetActivate (rule 11), no DisableEvent (its
 * inline code also turns focus off). Our touch reads the panel directly. */
static void strip_touch(int owned) {
    static ui::Widget *w[2];
    static uint32_t saved[2];
    static int masked;
    ui::Widget *now_w[2] = {s_strip, s_home};
    if (masked && (!owned || now_w[0] != w[0] || now_w[1] != w[1])) { /* give it back as it was */
        /* a replaced strip/home page may be freed already: only restore the same widgets */
        if (now_w[0] == w[0] && now_w[1] == w[1])
            for (int k = 0; k < 2; k++)
                if (w[k]) HandlerMask::bits(w[k]) |= saved[k];
        masked = 0;
    }
    if (owned && !masked && s_strip) {
        for (int k = 0; k < 2; k++) {
            w[k] = now_w[k];
            if (!w[k]) continue;
            saved[k] = HandlerMask::bits(w[k]) & (ui::EV_TOUCH | ui::EV_POINT);
            HandlerMask::bits(w[k]) &= ~(uint32_t)(ui::EV_TOUCH | ui::EV_POINT);
        }
        masked = 1;
        static int logged;
        if (logged++ < 3) xs_log("strip touch off (strip had 0x%X, home 0x%X)", (unsigned)saved[0], (unsigned)saved[1]);
    }
}

/* Back on a LiveArea: SceShell's strip scrolls to its first page (home) */
static void strip_to_home(void) {
    if (!s_strip) return;
    const char *type = s_strip->GetTypeName();
    static int logged;
    if (!logged) logged = 1, xs_log("strip type %s", type ? type : "?");
    if (!type || sceClibStrncmp(type, "ScrollView", 10) != 0) return;
    ui::ScrollViewBase *sv = (ui::ScrollViewBase *)s_strip;
    static float zero[4] __attribute__((aligned(16))); /* a math::v2 of 0,0 */
    int id = sv->FindSnapID(ui::ScrollViewSnapPoint(*reinterpret_cast<const math::v2 *>(zero)));
    if (logged++ < 4) xs_log("strip snap to home: id %d", id);
    sv->SetPreferredSnapPoint(id >= 0 ? id : 0, 0.3f, 0);
}

/* On the LiveArea of an app the XMB opened: confirm starts it (as the gate
 * does on touch), back returns to the XMB. Edge-triggered, after a short
 * delay so the press that opened it doesn't count. */
/* one-time look at a Sony app's LiveArea (Email: X must press its Start
 * gate, ForShell only re-opens the LiveArea): page tree with widget types */
static void la_dump(ui::Widget *w, int depth, int *lines) {
    if (!w || depth > 12 || *lines >= 120) return;
    int n = w->GetChildrenNum();
    const char *ty = w->GetTypeName();
    const float *sz = (const float *)w->GetSize(0);
    xs_log("la %*s%08X %s %dx%d kids %d%s", depth * 2, "", (unsigned)w->GetName().GetIDHash(), ty ? ty : "?", sz ? (int)sz[0] : -1, sz ? (int)sz[1] : -1, n,
           w->IsVisible() ? "" : " (hidden)");
    (*lines)++;
    for (int i = 0; i < n; i++) la_dump(w->GetChild(i), depth + 1, lines);
}
static void la_dump_vis(ui::Widget *w, int depth, int *lines) {
    if (!w || !w->IsVisible() || depth > 9 || *lines >= 120) return;
    int n = w->GetChildrenNum();
    const char *ty = w->GetTypeName();
    const float *sz = (const float *)w->GetSize(0);
    xs_log("la %*s%08X %s x %d size %dx%d kids %d", depth * 2, "", (unsigned)w->GetName().GetIDHash(), ty ? ty : "?",
           (int)pos_x(w), sz ? (int)sz[0] : -1, sz ? (int)sz[1] : -1, n);
    (*lines)++;
    for (int i = 0; i < n; i++) la_dump_vis(w->GetChild(i), depth + 1, lines);
}
/* the blue haze that stays in every colorway: SceShell's home layers, once */
static void home_probe(void) {
    static int done;
    if (done || !s_home) return;
    done = 1;
    int lines = 0;
    ui::Widget *root = s_home;
    for (int up = 0; up < 2 && root->GetParent(); up++) root = root->GetParent();
    xs_log("hp: home %08X, dumping from %08X", (unsigned)s_home->GetName().GetIDHash(), (unsigned)root->GetName().GetIDHash());
    la_dump(root, 0, &lines);
}
static void livearea_probe(void) {
    static int done;
    if (done || !s_strip) return;
    done = 1;
    int lines = 0;
    /* p18: the strip's own children are its content (scroll_view_parent) and
     * two plane_buttons at x -450 / 450 (the page arrows): the LiveArea is in
     * the content. Visible widgets only, with x */
    if (s_strip->GetChildrenNum() > 0) la_dump_vis(s_strip->GetChild(0), 0, &lines);
}
/* the LiveArea's Start gate (p34 tree: group 3C5B4927, 292x158, on the card
 * in view). p34: the 80x78 plane_button at x 0 only turned the page (strip
 * -960 -> -1920); p32: the 840x150 button_base is the link frame (browser).
 * The gate: a widget of gate size (250-340 x 120-180) whose type has
 * "button", searched under hidden parents too (the gate's child isn't
 * reported visible). */
static float s_gate_x, s_gate_y;
static ui::Environment *s_tap_env;
static int s_tap_x, s_tap_y, s_tap_release;
static void la_find_button(ui::Widget *w, int depth, ui::Widget **best, float *best_area, float x, float y) {
    if (!w || depth > 12) return;
    x += pos_x(w); /* screen x of this widget (paf: 0 = the screen centre) */
    y += pos_y(w);
    const char *ty = w->GetTypeName();
    const float *sz = (const float *)w->GetSize(0);
    if (ty && sz && sceClibStrstr(ty, "button")) {
        int gate = sz[0] >= 250.0f && sz[0] <= 340.0f && sz[1] >= 120.0f && sz[1] <= 180.0f;
        int on_screen = x > -480.0f && x < 480.0f; /* the card in view, not a neighbour's */
        xs_log("livearea: button %08X %s size %dx%d at x %d%s%s", (unsigned)w->GetName().GetIDHash(), ty, (int)sz[0], (int)sz[1], (int)x,
               on_screen ? "" : " (other card)", gate ? " (gate size)" : "");
        if (gate && on_screen && sz[0] * sz[1] > *best_area) *best = w, *best_area = sz[0] * sz[1], s_gate_x = x, s_gate_y = y;
    }
    for (int i = 0; i < w->GetChildrenNum(); i++) la_find_button(w->GetChild(i), depth + 1, best, best_area, x, y);
}
static int livearea_press(void) {
    if (!s_strip || s_strip->GetChildrenNum() < 1) return 0;
    ui::Widget *best = NULL;
    float area = 0.0f;
    la_find_button(s_strip->GetChild(0), 0, &best, &area, 0.0f, 0.0f); /* as the card formula: the content x is the scroll */
    if (!best) {
        static int dumped;
        xs_log("livearea: no Start gate found (gate-size button on the card in view)");
        if (!dumped++) { /* every widget of the strip content, hidden ones too, once */
            int lines = 0;
            la_dump(s_strip->GetChild(0), 0, &lines);
        }
        return 0;
    }
    /* user p35: DoButtonEvent on the gate crashed Settings and Friends
     * (C2-12828-1); a finger on it works. A tap on its centre instead, seen
     * by SceShell's own touch reads. paf y is up from the centre; a centre
     * off the gate's usual band (y 0 +-150) is taken as the screen middle */
    int tx = 480 + (int)s_gate_x, ty = 272 - (int)s_gate_y;
    if (tx < 0 || tx > 959) tx = 480;
    if (ty < 122 || ty > 422) ty = 272;
    /* p36: SceShell itself never reads the touch panel (paf does, in
     * ScePaf - not hookable, shared). paf's own entry for a touch is
     * wutil::PostTouchScreenEvent into the widgets' Environment: a press
     * now, the release 2 frames later (livearea_input), as a finger */
    s_tap_env = best->GetEnvironment();
    if (!s_tap_env) {
        xs_log("livearea: gate %08X has no environment - not pressed, tap Start", (unsigned)best->GetName().GetIDHash());
        return 0;
    }
    s_tap_x = tx, s_tap_y = ty;
    xs_log("livearea: tapping %08X at %d,%d (paf %d,%d)", (unsigned)best->GetName().GetIDHash(), tx, ty, (int)s_gate_x, (int)s_gate_y);
    ui::wutil::PostTouchScreenEvent(s_tap_env, ui::EV_TOUCH_PRESS, inputdevice::touchscreen::Data::STATE_PRESS, tx, ty, 128, 0);
    s_tap_release = 2;
    return 1;
}
#define GATE_PENDING "ux0:data/psp2xmb/la_gate.pending"
#define GATE_OFF "ux0:data/psp2xmb/la_gate.off"
static uint64_t s_gate_t, s_gate_gone;
static char s_gate_id[10];
static void gate_disable(const char *why) {
    write_file(GATE_OFF, why, sceClibStrnlen(why, 64));
    sceIoRemove(GATE_PENDING);
    s_gate_t = 0;
    xs_log("livearea: X gate crash, disabled (%s)", why);
}
/* after a gate tap: the app alive 8 s -> the gate stays on; gone for 2 s
 * within 10 s -> it crashed: off */
static void gate_tick(void) {
    if (!s_gate_t) return;
    uint64_t n = now_us();
    SceUID pid = -1;
    int alive = sceAppMgrGetIdByName(&pid, s_gate_id) >= 0 && pid > 0;
    if (alive) s_gate_gone = 0;
    else if (!s_gate_gone) s_gate_gone = n;
    if (s_gate_gone && n - s_gate_gone > 2000000) {
        gate_disable("the app closed within 10 s of the tap");
    } else if (alive && n - s_gate_t > 8000000) {
        sceIoRemove(GATE_PENDING);
        s_gate_t = 0;
        xs_log("livearea: X gate ok - %s running 8 s after the tap", s_gate_id);
    } else if (n - s_gate_t > 10000000) {
        gate_disable("the app never ran after the tap");
    }
}
static void livearea_input(int on_la) {
    if (s_tap_release && --s_tap_release == 0 && s_tap_env) { /* the finger lifts */
        ui::wutil::PostTouchScreenEvent(s_tap_env, ui::EV_TOUCH_RELEASE, inputdevice::touchscreen::Data::STATE_RELEASE, s_tap_x, s_tap_y, 0, 0);
        xs_log("livearea: tap released");
    }
    static int frames;
    static unsigned old;
    if (!on_la || s_la_app < 0) {
        frames = 0;
        return;
    }
    SceCtrlData pad;
    sce_paf_memset(&pad, 0, sizeof pad);
    sceCtrlPeekBufferPositive(0, &pad, 1);
    unsigned pressed = pad.buttons & ~old;
    old = pad.buttons;
    if (++frames < 20) return;
    /* a start that never left the LiveArea (Adrenaline right after it closed
     * itself: play returns 0, nothing starts) must not leave X dead here:
     * the home-visible timeout in frame() never runs on a LiveArea */
    static int waited;
    if (s_launch_frames) {
        if (++waited < 30) return; /* 0.5 s */
        s_launch_frames = 0, waited = 0;
        xs_log("livearea: start didn't leave, X armed again");
    }
    waited = 0;
    /* bug P0-4: the XMB opens a title's LiveArea as the card next to home
     * (strip x -960); swiped to another card, X would have started the
     * XMB's title, not the one in view. Only that card starts it now; on the
     * others X is left alone (a tap on Start works as always) */
    int card = s_strip && s_strip->GetChildrenNum() > 0 ? (int)((-pos_x(s_strip->GetChild(0)) + 480.0f) / 960.0f) : 1;
    if ((pressed & s_btn_ok) && card != 1) {
        xs_log("livearea: X on card %d, the XMB opened card 1 (%s): not started", card, s_apps[s_la_app].id);
    } else if (pressed & s_btn_ok) {
        xs_log("livearea: start %s (card %d)", s_apps[s_la_app].id, card);
        if (!sceClibStrncmp(s_apps[s_la_app].id, "NPXS", 4)) {
            /* user (p38): the C2-12828-1 crashes were the font hooks; X taps
             * the gate again (paf touch event, as a finger). Guarded: an app
             * that dies within 10 s of the tap, or a tap whose app was never
             * seen running (SceShell crash), turns it off for good. */
            SceIoStat st;
            if (sceIoGetstat(GATE_OFF, &st) >= 0) {
                xs_log("livearea: X gate off (crashed before; delete " GATE_OFF " to retry) - tap Start");
                return;
            }
            if (sceIoGetstat(GATE_PENDING, &st) >= 0) {
                gate_disable("the last tap's app never ran 8 s");
                return;
            }
            xs_log("livearea: X gate on, start via finger tap");
            if (livearea_press()) {
                write_file(GATE_PENDING, "1", 1);
                s_gate_t = now_us(), s_gate_gone = 0;
                sceClibStrncpy(s_gate_id, s_apps[s_la_app].id, 9);
                mark_played(s_la_app);
                save_state();
                s_launch_frames = 1;
                watch_arm(s_apps[s_la_app].id);
                return;
            }
            /* p32: falling back to our launch re-ran ForShell, which only
             * re-opens this LiveArea ("started" -> "closed, staying there") */
            xs_log("livearea: %s has no Start gate in view - left to a tap", s_apps[s_la_app].id);
            return;
        }
        mark_played(s_la_app);
        save_state();
        launch_app(s_la_app, 1);
    } else if (pressed & s_btn_back) {
        strip_to_home();
    }
}

/* the watched title's process (running or suspended) still exists */
static int watch_alive(void) {
    char id[10], n[16];
    sce_paf_memset(id, 0, sizeof id);
    sce_paf_memset(n, 0, sizeof n);
    sceClibStrncpy(id, s_watch_id, 9);
    SceUID pid = -1;
    if (sceAppMgrGetIdByName(&pid, id) < 0 || pid <= 0) return 0;
    return sceAppMgrGetNameById(pid, n) >= 0;
}

/* vis: the XMB is up; on_la: a LiveArea is up on the home scene. A title the
 * XMB started that closes (from its LiveArea, a quit or a crash) leaves the
 * user on its LiveArea: the strip goes back home, as O does there. A new
 * press or touch 0.4 s after the close keeps the LiveArea. */
static void watch_tick(int vis, int on_la) {
    if (!s_watch_id) return;
    uint64_t now = now_us();
    if (s_watch_gone && !s_watch_cancel && now - s_watch_gone > 400000) {
        static unsigned old;
        static int touched;
        static uint64_t base; /* the close these samples belong to */
        SceCtrlData pad;
        sce_paf_memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        SceTouchData td;
        sce_paf_memset(&td, 0, sizeof td);
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1);
        int touch = td.reportNum > 0;
        if (base == s_watch_gone && ((pad.buttons & ~old) || (touch && !touched))) {
            s_watch_cancel = 1;
            xs_log("watch: %.9s closed, input on the LiveArea: staying there", s_watch_id);
        }
        base = s_watch_gone, old = pad.buttons, touched = touch; /* held from before: not new */
    }
    static uint64_t next;
    if (now < next) return;
    next = now + WATCH_POLL_US;
    int alive = watch_alive();
    if (!s_watch_seen) {
        if (alive) {
            s_watch_seen = 1;
            xs_log("watch: %.9s running", s_watch_id);
        } else if ((vis && !s_launch_frames && now - s_watch_t > 3000000) || now - s_watch_t > WATCH_START_US) {
            xs_log("watch: %.9s never started, off", s_watch_id);
            s_watch_id = NULL;
        }
        return;
    }
    if (alive) {
        if (s_watch_gone) xs_log("watch: %.9s back after %d ms (restart)", s_watch_id, (int)((now - s_watch_gone) / 1000));
        s_watch_gone = 0, s_watch_cancel = 0;
        return;
    }
    if (!s_watch_gone) {
        s_watch_gone = now;
        return;
    }
    if (now - s_watch_gone < WATCH_GONE_US) return;
    if (vis) xs_log("watch: %.9s closed, XMB already up", s_watch_id);
    else if (on_la && !s_watch_cancel) {
        xs_log("watch: %.9s closed, back to the XMB", s_watch_id);
        strip_to_home();
    } else if (!s_watch_cancel)
        xs_log("watch: %.9s closed, not on a LiveArea: left alone", s_watch_id);
    s_watch_id = NULL;
}

/* The plugin is loaded once and stays: unloading it under a live SceShell
 * crashed when apps closed. It keeps a small fixed texture pool instead. */
static int s_last_vis = -1;
static int s_show_next; /* >0: show the page after a frame of layout */
/* s_theme_loaded: defined with the icon prefetch */
volatile int s_xmb_front; /* the XMB is on screen: background work may run */
/* PS3 Auto: the sky follows date and hour. The clock calls this each minute;
 * applied on the first call (boot) and every 10 minutes after (3 s blend). */
static void wave_clock_tick(int month, int day, int hour, int minute) {
    static int first = 1;
    wave_set_clock(month, day, hour, minute);
    if (!wave_preset_auto(s_wave_preset) || s_wave_applied < 0) return;
    if (first || minute % 10 == 0) wave_apply(s_wave_preset, first ? 0.0f : 3.0f);
    first = 0;
}
#define WAVE_LATCH "ux0:data/psp2xmb/wave.try"
/* Step 4 wave preset, inside the boot guard plus its own latch: if a boot
 * died in it, the latch file stays and the wave is never tried again (until
 * the user deletes ux0:data/psp2xmb/wave.try). First tried at plugin start,
 * before the home screen, so the boot shows the preset rather than a fade. */
static void wave_boot_apply(float secs) {
    static int latched;
    if (latched) return;
    SceUID lf = sceIoOpen(WAVE_LATCH, SCE_O_RDONLY, 0);
    if (lf >= 0) {
        sceIoClose(lf);
        latched = 1;
        xs_log("wave: a boot crashed in the wave preset before: presets off (delete " WAVE_LATCH ")");
        return;
    }
    if (wave_preset_stock(s_wave_preset)) return;
    lf = sceIoOpen(WAVE_LATCH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (lf >= 0) sceIoClose(lf);
    xs_stage("wave preset");
    s_wave_applied = wave_apply(s_wave_preset, secs);
    sceIoRemove(WAVE_LATCH);
}
/* Step 0 measurement: layout cost per frame while the XMB is up (no I/O per frame) */
static unsigned s_lt_count, s_lt_worst, s_lt_over8, s_lt_worst_icons;
static uint64_t s_lt_sum, s_lt_t0;

/* Who holds the own pool (user: name what eats it, don't guess). The rco's
 * textures are fixed: 8 category icons 64 px (128 KB), folder 128 px (64),
 * focus glow (16), swatches, knob, slider, row glow, panel: 236 KB from the
 * rco files, 512 - 275 at boot. Everything else psp2xmb holds a reference to
 * is counted here once each; what is left over is not ours (paf's). */
#define RCO_TEX_KB 109 /* gxt: 8 categories 64 px DXT5 4 KB each, 3 folders 128 px 16 KB each, focus glow 4 + row glow 1, + the PNGs (24) */
static int s_cat_hd_gxt; /* the selected category's icon came from a DXT5 .gxt (1 byte a pixel) */
static int surf_kb(graph::Surface *t) { return t ? (t->GetWidth() * t->GetHeight() * 4 + 512) >> 10 : 0; }
static void log_pool_owners(int used_kb) {
    graph::Surface *seen[48];
    int ns = 0, kb[4] = {0, 0, 0, 0}, cnt[4] = {0, 0, 0, 0}; /* list cache, category 96 px, rows outside the cache, crumb */
    for (int i = 0; i < NCAT_FIXED && s_cat_lo; i++)
        if (s_cat_lo[i].get() && ns < 48) seen[ns++] = s_cat_lo[i].get(); /* rco */
    for (int i = 0; i < 3 && s_folder_tex; i++)
        if (s_folder_tex[i].get() && ns < 48) seen[ns++] = s_folder_tex[i].get(); /* rco */
    if (!s_cat_lo) /* before cat_hd_update ran: the category icons are still the rco's (test3(2): a row's placeholder counted as 16 KB "outside the cache") */
        for (int i = 0; i < NCAT_FIXED; i++) {
            intrusive_ptr<graph::Surface> c;
            if (s_cat[i]) s_cat[i]->GetTexture(c);
            if (c.get() && ns < 48) seen[ns++] = c.get();
        }
    int rco = ns;
    /* DXT5 gxt (1 byte a pixel): Sony apps' list icons, wherever they show (a row, the
     * crumb: test8's -11 KB), and the selected category's gxt */
    auto dxt = [&](graph::Surface *t, int who) {
        if (who == 1) return s_cat_hd_gxt;
        for (int i = 0; i < ICON_CACHE && s_icon_surf; i++)
            if (s_icon_surf[i].get() == t) return s_icon_app[i] >= 0 && s_icon_app[i] < s_app_count && sys_ps3_name(s_icon_app[i]) ? 1 : 0;
        return 0;
    };
    auto add = [&](graph::Surface *t, int who) {
        if (!t) return;
        for (int j = 0; j < ns; j++)
            if (seen[j] == t) return;
        if (ns < 48) seen[ns++] = t;
        kb[who] += dxt(t, who) ? (t->GetWidth() * t->GetHeight() + 512) >> 10 : surf_kb(t), cnt[who]++;
    };
    for (int i = 0; i < ICON_CACHE && s_icon_surf; i++) add(s_icon_surf[i].get(), 0);
    intrusive_ptr<graph::Surface> t;
    for (int i = 0; i < NCAT_FIXED && s_cat_lo; i++)
        if (s_cat[i]) s_cat[i]->GetTexture(t), add(t.get(), 1);
    for (int k = 0; k < ITEM_SLOTS; k++)
        if (s_item_icons[k]) s_item_icons[k]->GetTexture(t), add(t.get(), 2);
    if (s_crumb_icon) s_crumb_icon->GetTexture(t), add(t.get(), 3);
    t = intrusive_ptr<graph::Surface>();
    int ours = RCO_TEX_KB + kb[0] + kb[1] + kb[2] + kb[3];
    xs_log("pool: %d KB used = rco %d + list icons %d (%d) + category 96 px %d (%d) + rows' textures outside the cache %d (%d) + crumb %d + not held by psp2xmb %d (%d rco refs known)",
           used_kb, RCO_TEX_KB, kb[0], cnt[0], kb[1], cnt[1], kb[2], cnt[2], kb[3], used_kb - ours, rco);
}

/* Step 1 measurement (read only, allocates nothing): free memory at boot, on
 * every leave/return home (+2 s and +10 s later), and every 10 s on the XMB
 * when something moved by 32 KB or more. (System free memory was dropped:
 * in SceShell it is global, in 1 MiB steps, and goes negative.) */
/* phase 1 (v0.2 audit): the lowest free paf heap, sampled at each decode and
 * encode's peak (cache thread) and every mem line; test10 dipped to 1265 KB
 * once and only a lucky mem line saw it */
static volatile int s_heap_low = 1 << 30;
static const char *volatile s_heap_low_at = "";
static int heap_free_kb(void) {
    memory::HeapAllocator *g = memory::GetGlobalHeapAllocator();
    return g ? (int)(g->GetFreeSize() >> 10) : -1;
}
extern "C" void xs_heap_sample(void) {
    int f = heap_free_kb();
    if (f >= 0 && f < s_heap_low) s_heap_low = f, s_heap_low_at = "a decode";
}
/* phase 1: each thread's stack, free bytes never touched (SceThreadMgr), once a
 * session on the first trip away from home; the cache thread logs its own */
extern "C" int sceKernelGetThreadStackFreeSize(SceUID thid);
extern "C" int sfx_thread_id(void);
static void stack_report(void) {
    SceUID id[3] = {s_tid_log, s_tid_pf, (SceUID)sfx_thread_id()};
    int kb[3] = {8, 8, 12}, fr[3];
    for (int i = 0; i < 3; i++) fr[i] = id[i] >= 0 ? sceKernelGetThreadStackFreeSize(id[i]) : -1;
    xs_log("stack: free of each stack - log %d of %d KB, icon prefetch %d of %d KB, sounds %d of %d KB (bytes: %d %d %d)", fr[0] >> 10, kb[0],
           fr[1] >> 10, kb[1], fr[2] >> 10, kb[2], fr[0], fr[1], fr[2]);
}
static int s_mem_last[3];
static void log_mem(const char *tag, int force) {
    Framework *fw = Framework::Instance();
    memory::HeapAllocator *g = memory::GetGlobalHeapAllocator();
    graph::SurfacePool *own = s_plugin ? s_plugin->surface_pool : NULL;
    graph::SurfacePool *sh = fw ? fw->surface_pool : NULL;
    int v[3] = {
        g ? (int)(g->GetFreeSize() >> 10) : -1,
        own ? (int)(own->GetFreeSize() >> 10) : -1,
        sh && sh != own ? (int)(sh->GetFreeSize() >> 10) : -1,
    };
    int moved = force;
    for (int i = 0; i < 3; i++) {
        int d = v[i] - s_mem_last[i];
        if (d >= 32 || d <= -32) moved = 1;
    }
    if (!moved) return;
    sceClibMemcpy(s_mem_last, v, sizeof v);
    if (v[0] >= 0 && v[0] < s_heap_low) s_heap_low = v[0], s_heap_low_at = tag;
    static int stacks;
    if (!stacks && !sceClibStrncmp(tag, "away", 4)) stacks = 1, stack_report();
    xs_log("mem %s: paf heap %d (lowest %d, at %s) | pool own %d shared %d KB", tag, v[0], s_heap_low, s_heap_low_at, v[1], v[2]);
    if (s_heap_low < 1536) xs_log("mem: warning, paf heap went down to %d KB (at %s)", s_heap_low, s_heap_low_at);
    s_heap_low = v[0], s_heap_low_at = tag; /* the next line reports the lowest since this one */
    if (own) log_pool_owners(512 - v[1]);
}
static uint64_t s_mem_due[2]; /* +2 s and +10 s samples after a home change */
static uint64_t s_mem_tick;

/* one-time list of the hidden bubble tree: hash, children, all widgets below */
static int count_widgets(ui::Widget *w, int depth) {
    if (!w || depth > 16) return 0;
    int n = w->GetChildrenNum(), t = 1;
    for (int i = 0; i < n; i++) t += count_widgets(w->GetChild(i), depth + 1);
    return t;
}
static void bubble_dump(ui::Widget *w, int depth, int *lines) {
    if (!w || depth > 3 || *lines >= 40) return;
    int n = w->GetChildrenNum();
    xs_log("bub %*s%08X kids %d widgets %d", depth * 2, "", (unsigned)w->GetName().GetIDHash(), n, count_widgets(w, 0));
    (*lines)++;
    for (int i = 0; i < n; i++) bubble_dump(w->GetChild(i), depth + 1, lines);
}

/* Boot flash: the home page is veiled (meta alpha 0) from PageOpen until its
 * bubbles exist and are hidden, at most 3 s. */
static ui::Widget *s_home_veil;
static uint64_t s_veil_t;
static void hide_bubbles(const char *when) {
    if (!s_bubbles_hidden && s_home) {
        ui::Widget *bubbles = find_hash(s_home, HASH_BUBBLES, 0);
        if (bubbles) {
            xs_stage("hide bubbles");
            bubbles->Hide();
            bubbles->SetActivate(false); /* hidden bubbles must not take X or touch */
            s_bubble_root = bubbles;
            ui::Widget *dots = find_hash(s_home, HASH_PAGE_DOTS, 0);
            if (dots) dots->Hide();
            s_bubbles_hidden = 1;
            xs_log("home: bubbles hidden %s", when);
            int lines = 0;
            if (s_log_verbose) bubble_dump(bubbles, 0, &lines);
        }
    }
    if (s_home_veil && (s_bubbles_hidden || now_us() - s_veil_t > 1500000)) { /* was 3 s: the bubbles are only found once it lifts */
        if (s_home_veil == s_home) s_home_veil->SetMetaAlpha(1.0f);
        xs_log("home veil off after %d ms (bubbles %s)", (int)((now_us() - s_veil_t) / 1000), s_bubbles_hidden ? "hidden" : "not found");
        s_home_veil = NULL;
    }
}

/* The boot "WARNING: BEFORE USING, READ PRODUCT DOCUMENTATION..." notice is
 * coldboot_plugin's page 9910C239 (probe v3 log); coldboot closes it itself
 * ~2 s after home. Faded the frame it is seen (meta alpha only: coldboot
 * still owns and closes it). */
static void hide_boot_notice(void) {
    static int done, tries;
    static uint64_t t0;
    if (done) return;
    if (!t0) t0 = now_us();
    if (++tries > 1800) { /* 30 s: boot is long over */
        done = 1;
        return;
    }
    Plugin *pl = Plugin::Find("coldboot_plugin");
    if (!pl) return;
    int n = (int)pl->draw_order.size();
    for (int i = 0; i < n; i++) {
        ui::Scene *sc = pl->draw_order[i].page;
        if (sc && (uint32_t)sc->GetName().GetIDHash() == 0x9910C239u) {
            sc->SetMetaAlpha(0.0f);
            done = 1;
            xs_log("boot notice hidden (%d ms after the first frame)", (int)((now_us() - t0) / 1000));
            return;
        }
    }
}

static void frame(void *arg) {
    (void)arg;
    hide_boot_notice();
    hide_bubbles("in frame");
    /* first boot: the lists, a moment after the home screen is up */
    static int frames, boot_done;
    if (s_bubbles_hidden && !boot_done && ++frames >= 8) { /* was 30 frames */
        boot_done = 1;
        uint64_t t0 = now_us();
        load_settings();
        read_button_assign();
        uint64_t t1 = now_us();
        scan_apps();
        uint64_t t2 = now_us();
        load_state();
        start_cache_thread();
        /* SceShell's own boot spinner ran 47 s on the video (roms on, 160 listed):
         * how long our part on its main thread takes */
        xs_log("boot: settings %d ms, app+rom scan %d ms, state %d ms (%d roms)", (int)((t1 - t0) / 1000),
               (int)((t2 - t1) / 1000), (int)((now_us() - t2) / 1000), s_rom_n);
    }
    if (boot_done && s_page && !s_theme_loaded) {
        s_theme_loaded = 1;
        load_theme_icons();
        for (int c = NCAT_FIXED; c < NCAT; c++) ucat_tex(c); /* after the theme: they borrow its icons */
        xs_stage("theme done");
        wave_boot_apply(0.0f); /* again: SceShell reloads its wave values after plugin start (a4b9f00 log) */
        sceIoRemove(GUARD_PATH); /* all steps passed: clear the boot guard */
        log_mem("boot", 1);
        start_log_thread();
        sfx_start();
    }
    { /* the boot apply ran before SceShell had a wave up (log: current wave 32):
       * SceShell then loads its own (blue) wave, so the preset is shown again
       * once that wave is up (current wave < 32, as a Settings change sees it) */
        static int wave_wait = -1;
        if (wave_wait < 0 && s_theme_loaded) wave_wait = s_wave_applied > 0 && scePafGraphicsCurrentWave >= 0x20;
        if (wave_wait == 1 && scePafGraphicsCurrentWave < 0x20) {
            wave_wait = 0;
            xs_log("wave: SceShell's wave %u is up, preset shown again", scePafGraphicsCurrentWave);
            s_wave_applied = wave_apply(s_wave_preset, 0.0f);
        }
    }
    if (!s_page) return; /* the XMB page failed to open */
    if (!s_home) {
        /* SceShell closed its home page (e.g. after Adrenaline exits) and
         * hasn't opened the new one yet: nothing of it may be touched, and
         * the XMB must not stay in front of whatever comes next. */
        if (s_last_vis != 0) {
            s_page->Hide();
            s_last_vis = 0;
            s_show_next = 0;
            xs_log("home visible 0 (no home page)");
            log_mem("no home", 1);
        }
        /* the status bar lives on: give it its input back */
        statusbar_quiet(0);
        s_input_owned = 0;
        statusbar_fade(0);
        s_xmb_front = 0;
        return;
    }
    int home_shown = s_home->IsVisible() && on_home_page();

    /* home scene shown, and its strip on the bubble page (not a LiveArea) */
    static int vis_frames, armed;
    int qm = quick_menu_open();
    int vis = home_shown && !s_overlays && !qm;
    crash_checks(home_shown, qm);
    { /* Step 8 (try): PS3-style coldboot - the XMB fades in over the wave the
       * first time it shows after boot (eased, 1.4 s) */
        static uint64_t intro_t, first_vis;
        if (vis && !s_intro_done && s_page && !s_launch_fade_t) {
            uint64_t n = now_us();
            if (!first_vis) first_vis = n;
            /* #18, PS3: the wave first, then the XMB fades in over it. The
             * fade ran out before SceShell's wave was up (video 1:29-1:34);
             * it waits for the wave now (at most 10 s: 5 ran out ~1 s before
             * the wave on the p25 log) */
            /* user (p27: 3.7-5.4 s of nothing bothered them): no wait for the
             * wave any more; the XMB fades in 0.3 s after home is up and the
             * wave arrives behind it whenever SceShell has it */
            /* user (p34): "don't fade in xmb before wave starts" - back to
             * waiting for SceShell's wave (at most 10 s), then the fade */
            if (!intro_t && n - first_vis >= 300000 && (scePafGraphicsCurrentWave < 0x20 || n - first_vis >= 4000000)) {
                intro_t = n, s_intro_fading = 1;
                xs_log("coldboot intro: fading in %d ms after home, wave %s", (int)((n - first_vis) / 1000), scePafGraphicsCurrentWave < 0x20 ? "up" : "not up yet");
            }
            static int wave_seen;
            if (!wave_seen && scePafGraphicsCurrentWave < 0x20) wave_seen = 1, xs_log("coldboot intro: wave %u up %d ms after home", scePafGraphicsCurrentWave, (int)((n - first_vis) / 1000));
            if (intro_t) {
                float q = (float)(n - intro_t) / 1400000.0f;
                if (q >= 1.0f) q = 1.0f, s_intro_done = 1, xs_log("coldboot intro: done");
                s_page->SetMetaAlpha(q * q * (3.0f - 2.0f * q));
            }
        }
    }
    if (s_launch_fade_t) {
        float p = (float)(now_us() - s_launch_fade_t) / LAUNCH_FADE_US;
        if (p >= 1.0f) {
            s_launch_fade_t = 0;
            s_page->Hide();
            s_page->SetMetaAlpha(1.0f); /* solid again for the return */
            static int logged;
            if (!logged++) xs_log("launch: XMB faded out over %d ms", LAUNCH_FADE_US / 1000);
        } else s_page->SetMetaAlpha(1.0f - p * p * (3.0f - 2.0f * p));
    }
    /* a LiveArea up on the home scene (not over an app or the Quick Menu) */
    int on_la = s_home->IsVisible() && !on_home_page() && !s_overlays && !qm;
    livearea_input(on_la);
    gate_tick();
    watch_tick(vis, on_la); /* a title the XMB started closed: back home */
    /* a launch that never left home (failed): show the XMB again */
    if (s_launch_frames && vis && ++s_launch_frames > 240) {
        s_launch_frames = 0;
        s_page->Show();
    }
    if (vis != s_last_vis) {
        if (!vis && s_settings_dirty) save_settings_now(); /* leaving home: an app may never give it back */
        if (!vis) s_launch_frames = 0;
        if (vis) read_button_assign(); /* the setting may have changed */
        if (vis) s_icon_hold_until = now_us() + 800000;
        if (vis) rescan_if_installed();
        if (vis) update_running_app();
        xs_log("home visible %d", vis);
        if (vis && s_log_verbose) notice_probe(s_home); /* widget dumps: Debug log only */
        if (vis && s_app_count && s_log_verbose) home_probe();
        log_mem(vis ? "home" : "away", 1);
        s_mem_due[0] = now_us() + 2000000, s_mem_due[1] = now_us() + 10000000;
        if (s_lt_count) {
            /* Step 0: cost of layout_bar() + layout_items() while the XMB was up */
            uint64_t el = now_us() - s_lt_t0;
            xs_log("layout: icons %u prefetched, %u read on the UI thread; %u rows re-bound (ring slots)", s_pf_hits, s_pf_direct, s_rebinds);
            s_rebinds = 0;
            xs_log("layout: %u frames, avg %u us, worst %u us (%u icon loads in it), %u over 8 ms; %u.%u fps", s_lt_count,
                   (unsigned)(s_lt_sum / s_lt_count), s_lt_worst, s_lt_worst_icons, s_lt_over8,
                   el ? (unsigned)(s_lt_count * 1000000ull / el) : 0, el ? (unsigned)(s_lt_count * 10000000ull / el % 10) : 0);
            s_lt_count = s_lt_worst = s_lt_over8 = s_lt_worst_icons = 0;
            s_lt_sum = 0;
        }
        /* the XMB belongs to the home screen only: off over apps and LiveAreas.
         * Shown next frame, after this frame's layout */
        if (vis) s_show_next = 1;
        else if (!s_launch_fade_t) s_page->Hide(), s_show_next = 0; /* a launch fade hides it when done */
        else s_show_next = 0;
        s_last_vis = vis;
        vis_frames = 0, armed = 0;
    }
    s_xmb_front = vis && !s_launch_frames;
    {
        uint64_t t = now_us();
        for (int i = 0; i < 2; i++)
            if (s_mem_due[i] && t >= s_mem_due[i]) {
                s_mem_due[i] = 0;
                log_mem(vis ? (i ? "home +10s" : "home +2s") : (i ? "away +10s" : "away +2s"), 1);
            }
        if (vis && t >= s_mem_tick) {
            s_mem_tick = t + 10000000;
            log_mem("xmb", 0);
        }
    }
    /* input only on the home screen, never under a LiveArea or a game */
    /* after coming home: 6 frames, then wait for every button to be up, so a
     * button still held from the LiveArea or game (O, X) is not a press here.
     * Was a flat 30 frames (0.5 s of dead input). */
    if (vis && ++vis_frames > 6) {
        if (!armed) {
            SceCtrlData pad;
            sce_paf_memset(&pad, 0, sizeof pad);
            sceCtrlPeekBufferPositive(0, &pad, 1);
            armed = !(pad.buttons & (SCE_CTRL_SELECT | SCE_CTRL_START | SCE_CTRL_UP | SCE_CTRL_RIGHT | SCE_CTRL_DOWN |
                                     SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_TRIANGLE |
                                     SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE));
            if (armed) xs_log("input armed after %d frames", vis_frames);
        }
        if (armed && s_intro_fading) handle_input(); /* nothing pressed on an XMB not yet seen */
    }
    idle_tick(vis && armed && !s_launch_frames);
    /* While the XMB has the buttons, SceShell's status bar is off for
     * input (as the hidden bubbles are): the D-pad selected the
     * notification corner under the XMB. */
    int owned = vis && !s_launch_frames;
    if (owned != s_input_owned) {
        /* The D-pad moves SceShell's focus cursor (to the notification
         * corner): no focus anywhere in the status bar or the hidden home
         * page while the XMB has the buttons. */
        s_focus_kept_off = 0;
        set_focus_tree(s_home, !owned, 0);
        xs_log("status bar input %s", owned ? "off" : "on");
        if (!owned) xs_log("focus: home handed back, %d hidden widgets kept unfocusable (no blue frame)", s_focus_kept_off);
    }
    s_input_owned = owned;
    /* user (p43): the D-pad on a LiveArea still drew Sony's blue focus frame.
     * X there is ours (livearea_input), so the home tree keeps no focus on a
     * LiveArea either; it comes back when a title or overlay takes over */
    {
        static int la_focus_off;
        int lf = on_la && !owned;
        if (lf != la_focus_off) {
            la_focus_off = lf;
            if (lf) set_focus_tree(s_home, false, 0);
            else if (!owned) s_focus_kept_off = 0, set_focus_tree(s_home, true, 0);
            static int logs;
            if (logs++ < 6) xs_log("focus: LiveArea %s", lf ? "unfocusable (no blue frame on the D-pad)" : "left, focus back");
        }
    }
    strip_touch(owned);
    if (s_strip_snap) { /* a sideways drag on the XMB moved SceShell's strip: back home (at most every 100 ms) */
        static uint64_t snap_t;
        s_strip_snap = 0;
        if (owned && s_strip && s_strip->GetChildrenNum() > 0 && pos_x(s_strip->GetChild(0)) < -1.0f && now_us() - snap_t > 100000) {
            snap_t = now_us();
            xs_log("swipe: strip followed to x %d, snapping home", (int)pos_x(s_strip->GetChild(0)));
            strip_to_home();
        }
    }
    /* diagnostics: where SceShell's strip is (PS button, swipes), and any
     * button bits beyond the usual ones (PS?) */
    if (s_strip && s_strip->GetChildrenNum() > 0) {
        static int last_x = 1 << 30;
        static uint64_t last_t;
        int x = (int)pos_x(s_strip->GetChild(0));
        int d = x - last_x;
        if ((d >= 16 || d <= -16) && now_us() - last_t > 250000) {
            int gap = s_strip->GetChildrenNum() > 1 ? (int)(pos_x(s_strip->GetChild(1)) - pos_x(s_strip->GetChild(0))) : 0;
            xs_log("strip: x %d, gap %d, %d pages, home %d, xmb %d", x, gap, s_strip->GetChildrenNum(), on_home_page(), vis);
            last_x = x, last_t = now_us();
        }
    }
    {
        static unsigned last_extra;
        SceCtrlData pad;
        sce_paf_memset(&pad, 0, sizeof pad);
        sceCtrlPeekBufferPositive(0, &pad, 1);
        unsigned extra = pad.buttons & 0xFFFF0000u;
        if (extra != last_extra) xs_log("buttons extra 0x%08X", extra), last_extra = extra;
    }
    /* user: the black status bar off on LiveAreas too. Faded = no taps
     * either (review: on a LiveArea the invisible bar still opened Sony's
     * notifications), and vis (not owned) keeps it off while a launch starts */
    statusbar_quiet(vis || on_la);
    statusbar_fade(vis || on_la);
    static int dumped;
    if (owned && !dumped && s_statusbar && s_log_verbose) {
        int lines = 0;
        dumped = 1;
        sb_dump(s_statusbar, 0, &lines);
    }
    /* debounced state.txt write: XMB in front and ~1.5 s without a move */
    if (s_state_dirty && s_xmb_front && now_us() - s_state_t > STATE_FLUSH_US) save_state();
    if (s_settings_dirty && now_us() - s_settings_t > STATE_FLUSH_US) save_settings_now();
    if (s_wedit_dirty && now_us() - s_wedit_t > 120000) { /* custom colour editor: live, throttled */
        s_wedit_dirty = 0, s_wedit_t = now_us();
        s_wave_applied = wave_apply(s_wave_preset, 0.0f);
    }
    if (s_roms_rescan && !s_open_folder) {
        s_roms_rescan = 0;
        s_ux0_dirs = -2;
        rescan_if_installed();
    }
    if (s_uninst_state == 2) { /* an app was deleted: the lists again */
        s_uninst_state = 0;
        xs_log("delete %s: 0x%08X", s_uninst_id, s_uninst_res);
        if (s_uninst_res >= 0) sceClibMemcpy(s_drop_id, s_uninst_id, sizeof s_drop_id);
        s_ux0_dirs = -2; /* forces the rescan */
        rescan_if_installed();
    }
    update_dim();
    update_clock();
    opt_glow_pulse();
    cat_hd_update();
    uint64_t lt0 = now_us();
    unsigned il0 = s_icon_loads;
    layout_bar();
    layout_items();
    if (vis) {
        unsigned lt = (unsigned)(now_us() - lt0);
        if (!s_lt_count) s_lt_t0 = now_us();
        s_lt_count++;
        s_lt_sum += lt;
        if (lt > s_lt_worst) s_lt_worst = lt, s_lt_worst_icons = s_icon_loads - il0;
        if (lt > 8000) s_lt_over8++;
    }
    update_background();
    if (s_show_next && ++s_show_next > 2) {
        s_show_next = 0, s_page->Show();
        /* #20, PS3: back from a game or LiveArea the XMB fades in (it was cut in) */
        if (s_intro_done) s_page->SetMetaAlpha(0.0f), s_return_fade_t = now_us();
    }
    if (s_return_fade_t) {
        float p = (float)(now_us() - s_return_fade_t) / RETURN_FADE_US;
        if (p >= 1.0f || s_launch_fade_t) {
            s_return_fade_t = 0;
            if (!s_launch_fade_t) s_page->SetMetaAlpha(1.0f);
            static int logged;
            if (!logged++) xs_log("return: XMB faded in over %d ms", RETURN_FADE_US / 1000);
        } else s_page->SetMetaAlpha(p * p * (3.0f - 2.0f * p));
    }
}

/* ---------- user theme icons ---------- */

static const char *const k_theme_icons[NCAT_FIXED] = {"tex_system", "tex_photo", "tex_music",
                                             "tex_video", "tex_game", "tex_network", "tex_utilities", "tex_emulators"};

/* Texture pool: our plugin has none of its own (NULL, which crashed the
 * decoder), so use paf's shared pool, as SceShell's own plugins do. */
static graph::SurfacePool *surface_pool(void) {
    graph::SurfacePool *pool = s_plugin ? s_plugin->surface_pool : NULL;
    if (!pool && Framework::Instance()) pool = Framework::Instance()->surface_pool;
    return pool;
}

/* First existing theme file for an icon; 0 if none. */
static int find_theme_file(const char *name, char *path, int size) {
    static const char *const dirs[2] = {THEME_DIR_UR0, THEME_DIR};
    static const char *const exts[2] = {".32bit.png", ".png"};
    if (!s_icon_set) return 0; /* PS3: the rco's own icons */
    for (int d = 0; d < 2; d++)
        for (int e = 0; e < 2; e++) {
            sceClibSnprintf(path, size, "%s%s%s", dirs[d], name, exts[e]);
            SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
            if (fd >= 0) {
                sceIoClose(fd);
                return 1;
            }
        }
    return 0;
}

/* the prefetched bytes through a paf MemFile (a File, as LocalFile: the
 * same Surface::Load path; never the (buf, size, option) overload) */
static intrusive_ptr<graph::Surface> load_png_mem(uint8_t *buf, int size) {
    intrusive_ptr<graph::Surface> surf;
    graph::SurfacePool *pools[2] = {surface_pool(), Framework::Instance() ? Framework::Instance()->surface_pool : NULL};
    for (int i = 0; i < 2 && !surf.get(); i++) {
        if (!pools[i] || (i == 1 && pools[1] == pools[0])) continue;
        int32_t err = 0;
        common::SharedPtr<MemFile> file = MemFile::Open(buf, size, &err);
        if (err < 0 || !file.get()) return surf;
        surf = graph::Surface::Load(pools[i], *reinterpret_cast<common::SharedPtr<File> *>(&file));
    }
    return surf;
}
static intrusive_ptr<graph::Surface> load_png_file(const char *path) {
    intrusive_ptr<graph::Surface> surf;
    graph::SurfacePool *pools[2] = {surface_pool(), Framework::Instance() ? Framework::Instance()->surface_pool : NULL};
    for (int i = 0; i < 2 && !surf.get(); i++) {
        if (!pools[i] || (i == 1 && pools[1] == pools[0])) continue;
        int32_t err = 0;
        common::SharedPtr<LocalFile> file = LocalFile::Open(path, SCE_O_RDONLY, 0, &err);
        if (err < 0 || !file.get()) return surf;
        /* never a LoadOption: with ours paf refuses every file (0x80AF5500) */
        surf = graph::Surface::Load(pools[i], *reinterpret_cast<common::SharedPtr<File> *>(&file));
    }
    return surf;
}



/* A PNG into a texture. paf only takes plain (non-palette, non-interlaced)
 * PNGs, and the system's icons are palette PNGs: those are converted once
 * by png.cpp into CACHE_DIR/<cache_name> and loaded from there. shrink
 * halves the image (backgrounds: 960x544 -> 480x272, stretched back). */
/* Converts path into CACHE_DIR/cache_name (decode, shrink, re-encode).
 * Runs on the cache thread only. 1 = cache file ready, 0 = impossible. */
/* Icon shape, decided per icon (user, 2026-12-09): the Vita draws every
 * icon0 in a round bubble, so one fixed crop is wrong for some of them.
 *  - transparent corners (Taiko, VitaGrafix): kept as drawn
 *  - 4 corners one flat colour, art at the edge midpoints (Email: a circle
 *    on black): circle crop
 *  - anything else (PS1 covers, NFS U2): kept square/rectangular
 * Returns 1 when the circle crop applies. */
static int s_icons_kept;
/* the bubbles' round crop, with a 1.5 px soft edge (restored from 106452b^) */
static void round_mask(uint8_t *px, int w, int h) {
    float cx = (w - 1) * 0.5f, cy = (h - 1) * 0.5f, r = (w < h ? w : h) * 0.5f;
    float lo = (r - 1.5f) * (r - 1.5f), hi = r * r;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
            if (d2 <= lo) continue;
            float a = d2 >= hi ? 0.0f : 1.0f - (d2 - lo) / (hi - lo); /* linear in d2, no sqrt */
            uint8_t *q = px + (y * w + x) * 4;
            q[3] = (uint8_t)(q[3] * a);
        }
}
/* user (Dr Slump, a PS1 bubble): an icon with see-through corners already has
 * its own shape (PS1 case, Taiko): never cut into the circle, either style.
 * 3 of the 4 corners (3x3 px each) mostly see-through. */
static int icon_shaped(const uint8_t *px, int w, int h) {
    if (w < 8 || h < 8) return 0;
    int clear = 0;
    for (int c = 0; c < 4; c++) {
        int x0 = c & 1 ? w - 3 : 0, y0 = c & 2 ? h - 3 : 0;
        unsigned a = 0;
        for (int y = y0; y < y0 + 3; y++)
            for (int x = x0; x < x0 + 3; x++) a += px[(y * w + x) * 4 + 3];
        clear += a / 9 < 64;
    }
    return clear >= 3;
}
static int s_shaped_logged;
static int s_convert_round; /* set by the caller for icons */

static int convert_to_cache(const char *path, const char *cache_name, int shrink) {
    char cache[96];
    sceClibSnprintf(cache, sizeof cache, CACHE_DIR "%s", cache_name);
    SceIoStat st;
    if (sceIoGetstat(cache, &st) >= 0) return 1;
    /* raw icons (3408eae, paf refused them on hw): back to PNG, straight from
     * the raw pixels, already cropped, no decode */
    if (s_convert_round) {
        char raw[96];
        sceClibSnprintf(raw, sizeof raw, "%s", cache);
        int n = sceClibStrnlen(raw, sizeof raw);
        if (n > 13) {
            sceClibSnprintf(raw + n - 13, sizeof raw - (n - 13), "_r64.raw"); /* <id>_round64b.png -> <id>_r64.raw */
            SceUID rf = sceIoOpen(raw, SCE_O_RDONLY, 0);
            if (rf >= 0) {
                uint8_t hdr[8];
                int w = 0, h = 0, ok = 0;
                if (sceIoRead(rf, hdr, 8) == 8 && hdr[0] == 'X' && hdr[1] == 'R') w = hdr[4] | hdr[5] << 8, h = hdr[6] | hdr[7] << 8;
                uint8_t *px = w > 0 && h > 0 && w <= 128 && h <= 128 ? (uint8_t *)sce_paf_malloc(w * h * 4) : NULL;
                if (px && sceIoRead(rf, px, w * h * 4) == w * h * 4) ok = png_write_rgba(cache, px, w, h) == 0;
                if (ok) gxt_write_rgba(cache, px, w, h);
                sceIoClose(rf);
                if (px) sce_paf_free(px);
                if (ok) {
                    sceIoRemove(raw);
                    s_icons_kept++;
                    return 1;
                }
            }
        }
    }
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    int size = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *data = size > 0 && size < 8 * 1024 * 1024 ? (uint8_t *)sce_paf_malloc(size) : NULL;
    int ok = data && sceIoRead(fd, data, size) == size;
    sceIoClose(fd);
    if (!ok) {
        if (data) sce_paf_free(data);
        return 0;
    }
    int w = 0, h = 0;
    uint8_t *px = png_decode_rgba(data, size, &w, &h, shrink);
    sce_paf_free(data);
    if (!px) {
        xs_log("png %s: cannot decode", path);
        return 0;
    }
    if (shrink == 1 && (w > 64 || h > 64)) { /* a PS1 ICON0 (80 px): 64 px like every list icon (16 KB in the pool, not 25) */
        int rw = 64, rh = (h * 64 + w / 2) / w;
        if (rh > 64) rh = 64, rw = (w * 64 + h / 2) / h;
        uint8_t *t = (uint8_t *)sce_paf_malloc(rw * rh * 4);
        if (t) rgba_resize(px, w, h, t, rw, rh), sce_paf_free(px), px = t, w = rw, h = rh;
    }
    if (s_convert_round) {
        if (icon_shaped(px, w, h)) {
            if (s_shaped_logged++ < 10) xs_log("icons: %s keeps its own shape (see-through corners), no circle", path);
        } else
            round_mask(px, w, h); /* the bubble circle, as before the rounded-square change (106452b^) */
        s_icons_kept++;
    }
    int r = png_write_rgba(cache, px, w, h);
    if (r == 0) gxt_write_rgba(cache, px, w, h);
    sce_paf_free(px);
    return r == 0;
}

/* The PNG's pixels as an uncompressed gxt beside it (<name>.gxt): format
 * U8U8U8U8_ARGB (bytes B G R A), linear, one mip. Width padded to 8 texels
 * (transparent, image centred) for the GPU's linear stride. Cache thread only. */
static void gxt_write_rgba(const char *png_path, const uint8_t *px, int w, int h) {
    char p[96];
    int n = sceClibSnprintf(p, sizeof p, "%s", png_path);
    if (n < 5 || sceClibMemcmp(p + n - 4, ".png", 4)) return;
    sceClibMemcpy(p + n - 4, ".gxt", 4);
    int pw = (w + 7) & ~7, ox = (pw - w) / 2, data = pw * h * 4;
    uint8_t *b = (uint8_t *)sce_paf_malloc(64 + data);
    if (!b) return;
    sceClibMemset(b, 0, 64 + data);
    uint32_t hd[16] = {0x00545847u /* "GXT\0" */, 0x10000003u, 1, 64, (uint32_t)data, 0, 0, 0,
                       64, (uint32_t)data, 0xFFFFFFFFu, 0, 0x60000000u /* linear */, 0x0C001000u /* U8U8U8U8_ARGB */,
                       (uint32_t)pw | (uint32_t)h << 16, 1 /* mips */};
    sceClibMemcpy(b, hd, 64);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *s = px + (y * w + x) * 4;
            uint8_t *d = b + 64 + (y * pw + x + ox) * 4;
            d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = s[3];
        }
    write_file(p, (const char *)b, 64 + data);
    sce_paf_free(b);
}
/* Loads a converted image from the cache. Main thread; never converts
 * (that is the cache thread's job), so it never stalls the UI. */
static intrusive_ptr<graph::Surface> load_cached(const char *cache_name) {
    char cache[96];
    sceClibSnprintf(cache, sizeof cache, CACHE_DIR "%s", cache_name);
    return load_png_file(cache);
}

/* ---------- LiveArea Start cards (Icon style test) ----------
 * The app's <gate><startup-image> (280x158), else startup.png, else its
 * icon0 on a dark card: 80x45 PNGs, made once on the cache thread. All the
 * decoding is in paf's heap (sce_paf_malloc); the texture pool only ever
 * sees the finished 80x45 card (14 KB), loaded like any icon. */
#define CARD_PX_W 80
#define CARD_PX_H 45
static int s_cards_gate, s_cards_failed;
static uint8_t *read_whole(const char *path, int *len, int max) { /* + a NUL after the data */
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    int n = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *b = n > 0 && n <= max ? (uint8_t *)sce_paf_malloc(n + 1) : NULL;
    if (b && sceIoRead(fd, b, n) != n) sce_paf_free(b), b = NULL;
    sceIoClose(fd);
    if (b) b[n] = 0, *len = n;
    return b;
}
/* the file named by <gate><startup-image> in the app's template.xml (plain in
 * ur0:appmeta for every installed app; retail ux0 copies are encrypted) */
static int gate_path(int app, char *out, int size) {
    static const char *const dirs[3] = {"ur0:appmeta/%s/livearea/contents/", "ux0:app/%s/sce_sys/livearea/contents/", "vs0:app/%s/sce_sys/livearea/contents/"};
    char dir[64], p[96];
    SceIoStat st;
    for (int d = 0; d < 3; d++) {
        if ((d == 1 && s_apps[app].system) || (d == 2 && !s_apps[app].system)) continue;
        sceClibSnprintf(dir, sizeof dir, dirs[d], s_apps[app].id);
        sceClibSnprintf(p, sizeof p, "%stemplate.xml", dir);
        int n = 0;
        char *x = (char *)read_whole(p, &n, 64 * 1024);
        if (x) {
            const char *g = sceClibStrstr(x, "<gate");
            const char *s = g ? sceClibStrstr(g, "<startup-image") : NULL;
            while (s && *s && *s != '>') s++;
            int found = 0;
            if (s && *s == '>') {
                s++;
                while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
                const char *e = s;
                while (*e && *e != '<' && *e != ' ' && *e != '\r' && *e != '\n') e++;
                int len = (int)(e - s);
                if (len > 0 && len < 40) {
                    sceClibSnprintf(out, size, "%s%.*s", dir, len, s);
                    found = sceIoGetstat(out, &st) >= 0;
                }
            }
            sce_paf_free(x);
            if (found) return 1;
        }
        sceClibSnprintf(out, size, "%sstartup.png", dir);
        if (sceIoGetstat(out, &st) >= 0) return 1;
    }
    return 0;
}
/* a PNG decoded about 1.5x bigger than tw x th (the box shrink keeps
 * the heap small: a 280x158 gate is decoded at 140x79) */
static uint8_t *decode_near(const char *path, int tw, int th, int *w, int *h) {
    int n = 0;
    uint8_t *data = read_whole(path, &n, 2 * 1024 * 1024);
    if (!data) return NULL;
    int f = 1;
    if (n > 24 && !sceClibMemcmp(data + 12, "IHDR", 4)) {
        int iw = data[16] << 24 | data[17] << 16 | data[18] << 8 | data[19], ih = data[20] << 24 | data[21] << 16 | data[22] << 8 | data[23];
        int fw = iw / (tw * 3 / 2), fh = ih / (th * 3 / 2);
        f = fw < fh ? fw : fh;
        if (f < 1) f = 1;
    }
    uint8_t *px = png_decode_rgba(data, n, w, h, f);
    sce_paf_free(data);
    return px;
}
/* w x h fitted inside bw x bh, one scale for both axes (never stretched) */
static void fit_box(int w, int h, int bw, int bh, int *rw, int *rh) {
    *rw = bw, *rh = (h * bw + w / 2) / w;
    if (*rh > bh) *rh = bh, *rw = (w * bh + h / 2) / h;
    if (*rw < 1) *rw = 1;
    if (*rh < 1) *rh = 1;
}
static int s_cards_odd; /* logged images that are not 16:9 */
static int card_from_gate(const char *path, uint8_t *card) {
    int w = 0, h = 0;
    uint8_t *px = decode_near(path, CARD_PX_W, CARD_PX_H, &w, &h);
    if (!px) return 0;
    /* fit, never stretched (user: Browser is the reference); see-through parts stay see-through */
    int rw, rh;
    fit_box(w, h, CARD_PX_W, CARD_PX_H, &rw, &rh);
    if ((rw < CARD_PX_W - 2 || rh < CARD_PX_H - 2) && s_cards_odd++ < 10) xs_log("cards: %s is %dx%d (not 16:9), fitted %dx%d, centred, not stretched", path, w, h, rw, rh);
    uint8_t *t = (uint8_t *)sce_paf_malloc(rw * rh * 4);
    if (t) {
        rgba_resize(px, w, h, t, rw, rh);
        int ox = (CARD_PX_W - rw) / 2, oy = (CARD_PX_H - rh) / 2;
        for (int y = 0; y < rh; y++) sceClibMemcpy(card + ((oy + y) * CARD_PX_W + ox) * 4, t + y * rw * 4, rw * 4);
        sce_paf_free(t);
    }
    sce_paf_free(px);
    return t != NULL;
}
/* no gate image: the app's own icon, 41 px (not enlarged), centred on a dark
 * card. Vita icon0s get the bubble circle; PS3 icon files keep their shape.
 * A non-square icon is fitted inside the 41 px square, never squashed. */
static int card_from_icon(const char *path, uint8_t *card, int circle, int backing) {
#define CARD_ICON 41 /* the icon at 1:1, 2 px inside the card's height */
    int w = 0, h = 0;
    uint8_t *px = decode_near(path, CARD_ICON, CARD_ICON, &w, &h);
    if (!px) return 0;
    uint8_t *t = (uint8_t *)sce_paf_malloc(CARD_ICON * CARD_ICON * 4);
    int rw, rh;
    fit_box(w, h, CARD_ICON, CARD_ICON, &rw, &rh);
    uint8_t *f = (uint8_t *)sce_paf_malloc(rw * rh * 4);
    if (!t || !f) {
        if (t) sce_paf_free(t);
        if (f) sce_paf_free(f);
        sce_paf_free(px);
        return 0;
    }
    rgba_resize(px, w, h, f, rw, rh);
    sce_paf_free(px);
    sceClibMemset(t, 0, CARD_ICON * CARD_ICON * 4);
    int fx = (CARD_ICON - rw) / 2, fy = (CARD_ICON - rh) / 2;
    for (int y = 0; y < rh; y++) sceClibMemcpy(t + ((fy + y) * CARD_ICON + fx) * 4, f + y * rw * 4, rw * 4);
    sce_paf_free(f);
    if (rw != rh && s_cards_odd++ < 10) xs_log("cards: %s is %dx%d (not square), fitted %dx%d inside the %d px icon", path, w, h, rw, rh, CARD_ICON);
    if (circle && !icon_shaped(t, CARD_ICON, CARD_ICON)) round_mask(t, CARD_ICON, CARD_ICON); /* the bubble circle, as the icon is drawn on the Vita (own-shape icons: as drawn) */
    for (int y = 0; y < CARD_PX_H && backing; y++) /* the dark card: black 40%, a faint light edge */
        for (int x = 0; x < CARD_PX_W; x++) {
            uint8_t *q = card + (y * CARD_PX_W + x) * 4;
            int edge = x == 0 || y == 0 || x == CARD_PX_W - 1 || y == CARD_PX_H - 1;
            q[0] = q[1] = q[2] = edge ? 255 : 0;
            q[3] = edge ? 36 : 102;
        }
    int ox = (CARD_PX_W - CARD_ICON) / 2, oy = (CARD_PX_H - CARD_ICON) / 2;
    for (int y = 0; y < CARD_ICON; y++)
        for (int x = 0; x < CARD_ICON; x++) { /* the icon over the card */
            const uint8_t *sp = t + (y * CARD_ICON + x) * 4;
            uint8_t *d = card + ((oy + y) * CARD_PX_W + ox + x) * 4;
            unsigned sa = sp[3], da = d[3] * (255 - sa) / 255, oa = sa + da;
            if (!oa) continue;
            for (int c = 0; c < 3; c++) d[c] = (uint8_t)((sp[c] * sa + d[c] * da) / oa);
            d[3] = (uint8_t)oa;
        }
    sce_paf_free(t);
    return 1;
}
static int s_cards_icon, s_bubbles_logged;
/* an Adrenaline bubble (PSP / PS1 game): PSPEMU title ID, or ABM's boot file */
static int is_bubble(int app) {
    if (s_apps[app].system) return 0;
    if (!sceClibStrncmp(s_apps[app].id, "PSPEMU", 6)) return 1;
    char bb[64];
    SceIoStat st;
    sceClibSnprintf(bb, sizeof bb, "ux0:app/%s/data/boot.bin", s_apps[app].id);
    if (sceIoGetstat(bb, &st) >= 0) return 1;
    sceClibSnprintf(bb, sizeof bb, "ux0:app/%s/data/boot.inf", s_apps[app].id);
    return sceIoGetstat(bb, &st) >= 0;
}
/* ---------- PS1 bubbles: the game's own ICON0 (the case) ----------
 * user: a PS1 bubble's icon0.png is the bubble manager's remake; the real
 * pictures are inside the game's EBOOT.PBP. The bubble's data/boot.bin (or
 * boot.inf) names that file: its first "<dev>:/...pbp" text. CATEGORY "ME" in
 * its PARAM.SFO = PS1. ICON0 is a PNG in the PBP, copied as it is to
 * CACHE_DIR <id>_ps1i.png; both styles show it uncut. Cache thread only. */
static int bubble_pbp(int app, char *out, int size) {
    static const char *const f[2] = {"ux0:app/%s/data/boot.bin", "ux0:app/%s/data/boot.inf"};
    char p[64];
    for (int i = 0; i < 2; i++) {
        sceClibSnprintf(p, sizeof p, f[i], s_apps[app].id);
        int n = 0;
        char *b = (char *)read_whole(p, &n, 8192);
        if (!b) continue;
        int found = 0;
        for (int k = 0; k + 5 < n && !found; k++) {
            if (b[k] < 'a' || b[k] > 'z') continue;
            int d = k;
            while (d < n && d - k < 5 && b[d] >= 'a' && b[d] <= 'z') d++;
            while (d < n && d - k < 6 && b[d] >= '0' && b[d] <= '9') d++;
            if (d >= n || b[d] != ':' || (k && b[k - 1] >= 'a' && b[k - 1] <= 'z')) continue;
            int e = d;
            while (e < n && b[e] && b[e] != '\r' && b[e] != '\n' && b[e] != '"') e++;
            int len = e - k;
            if (len < 8 || len > 200) continue;
            const char *x = b + e - 4;
            if (x[0] != '.' || (x[1] | 32) != 'p' || (x[2] | 32) != 'b' || (x[3] | 32) != 'p') continue;
            /* ms0: is Adrenaline's memory stick: ux0:pspemu (or uma0 / imc0) */
            const char *rest = b + d + 1;
            int rl = e - d - 1;
            static const char *const roots[3] = {"ux0:pspemu", "uma0:pspemu", "imc0:pspemu"};
            SceIoStat st;
            if (d - k == 3 && !sceClibMemcmp(b + k, "ms0", 3)) {
                for (int r = 0; r < 3 && !found; r++) {
                    sceClibSnprintf(out, size, "%s%s%.*s", roots[r], *rest == '/' ? "" : "/", rl, rest);
                    found = sceIoGetstat(out, &st) >= 0;
                }
            } else {
                sceClibSnprintf(out, size, "%.*s", len, b + k);
                found = sceIoGetstat(out, &st) >= 0;
            }
        }
        sce_paf_free(b);
        if (found) return 1;
    }
    return 0;
}
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void pbp_copy(SceUID fd, uint32_t off, uint32_t end, const char *to) {
    if (end <= off || end - off > 512 * 1024) return;
    uint8_t *b = (uint8_t *)sce_paf_malloc(end - off);
    if (!b) return;
    sceIoLseek(fd, off, SCE_SEEK_SET);
    if (sceIoRead(fd, b, end - off) == (int)(end - off) && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') write_file(to, (const char *)b, (int)(end - off));
    sce_paf_free(b);
}
static int s_ps1_logged;
/* 1: a PS1 bubble; its ICON0 in the cache */
static int ps1_extract(int app) {
    if (!is_bubble(app)) return 0;
    char icon[64], pbp[200];
    sceClibSnprintf(icon, sizeof icon, CACHE_DIR "%s_ps1i.png", s_apps[app].id);
    SceIoStat st;
    if (sceIoGetstat(icon, &st) >= 0) return 1;
    char no[64]; /* checked before, not PS1: an empty marker, so its boot file is read once, not every boot */
    sceClibSnprintf(no, sizeof no, CACHE_DIR "%s_notps1", s_apps[app].id);
    if (sceIoGetstat(no, &st) >= 0) return 0;
    if (!bubble_pbp(app, pbp, sizeof pbp)) {
        if (s_ps1_logged++ < 12) xs_log("ps1: %s: no .pbp named in its data/boot.bin or boot.inf (PSP ISO, or not found), remembered", s_apps[app].id);
        write_file(no, "", 0);
        return 0;
    }
    SceUID fd = sceIoOpen(pbp, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint8_t h[40], sfo[2048];
    int ps1 = 0;
    if (sceIoRead(fd, h, 40) == 40 && !h[0] && h[1] == 'P' && h[2] == 'B' && h[3] == 'P') {
        uint32_t o[8];
        for (int i = 0; i < 8; i++) o[i] = le32(h + 8 + i * 4);
        int sl = o[1] > o[0] && o[1] - o[0] <= sizeof sfo ? (int)(o[1] - o[0]) : 0;
        sceIoLseek(fd, o[0], SCE_SEEK_SET);
        if (sl >= 20 && sceIoRead(fd, sfo, sl) == sl && sfo[1] == 'P' && sfo[2] == 'S' && sfo[3] == 'F') {
            uint32_t kt = le32(sfo + 8), dt = le32(sfo + 12), ne = le32(sfo + 16);
            for (uint32_t i = 0; i < ne && 20 + i * 16 + 16 <= (uint32_t)sl; i++) {
                const uint8_t *e = sfo + 20 + i * 16;
                uint32_t ko = kt + (e[0] | e[1] << 8), dofs = dt + le32(e + 12);
                if (ko + 9 <= (uint32_t)sl && dofs + 2 <= (uint32_t)sl && !sceClibMemcmp(sfo + ko, "CATEGORY", 9))
                    ps1 = sfo[dofs] == 'M' && sfo[dofs + 1] == 'E';
            }
        }
        if (ps1) pbp_copy(fd, o[1], o[2], icon);
    }
    sceIoClose(fd);
    if (!ps1) write_file(no, "", 0);
    if (s_ps1_logged++ < 12)
        xs_log("ps1: %s -> %s: %s", s_apps[app].id, pbp, ps1 ? (sceIoGetstat(icon, &st) >= 0 ? "PS1, ICON0 copied" : "PS1, no ICON0 in it") : "not PS1 (PSP)");
    return ps1 && sceIoGetstat(icon, &st) >= 0;
}

/* XMB Style: every app gets an 80x45 card, its gate image or its icon on a
 * dark card; 0 only when neither decodes (then main's icon) */
static int card_convert(int app, int ps1) {
    char cache[96], path[96];
    sceClibSnprintf(cache, sizeof cache, CACHE_DIR "%s_xmb80i.png", s_apps[app].id);
    SceIoStat st;
    if (sceIoGetstat(cache, &st) >= 0) return 1;
    char no[64]; /* test9: OPBA00001 retried on every pass (failed 1 -> 5): an empty marker, tried once */
    sceClibSnprintf(no, sizeof no, CACHE_DIR "%s_nocard", s_apps[app].id);
    if (sceIoGetstat(no, &st) >= 0) return 0;
    if (ps1) { /* user: PS1 games in PS3 Style exactly as in Vita Style: the game's case icon, uncut, no card */
        char ic[64];
        sceClibSnprintf(ic, sizeof ic, CACHE_DIR "%s_round64e.png", s_apps[app].id);
        int n = 0;
        uint8_t *b = read_whole(ic, &n, 64 * 1024);
        if (!b) return 0;
        write_file(cache, (const char *)b, n), sce_paf_free(b);
        { /* and its zero-decode gxt */
            char cg[96];
            int cl = sceClibSnprintf(cg, sizeof cg, "%s", cache), il = sceClibStrnlen(ic, sizeof ic);
            sceClibMemcpy(cg + cl - 4, ".gxt", 4), sceClibMemcpy(ic + il - 4, ".gxt", 4);
            uint8_t *g = read_whole(ic, &n, 64 * 1024);
            if (g) write_file(cg, (const char *)g, n), sce_paf_free(g);
        }
        if (s_bubbles_logged++ < 12) xs_log("cards: %s PS1: its case icon, as in Vita Style (no card)", s_apps[app].id);
        return sceIoGetstat(cache, &st) >= 0;
    }
    uint8_t *card = (uint8_t *)sce_paf_malloc(CARD_PX_W * CARD_PX_H * 4);
    if (!card) return 0;
    sceClibMemset(card, 0, CARD_PX_W * CARD_PX_H * 4);
    uint64_t t0 = now_us();
    int kind = 0;
    char ip[96];
    icon_src_path(app, ip, sizeof ip);
    int bubble = is_bubble(app);
    if (bubble && gate_path(app, path, sizeof path) && card_from_gate(path, card)) kind = 1; /* PSP: its rectangle */
    else if (bubble && card_from_gate(ip, card)) kind = 3, sceClibSnprintf(path, sizeof path, "%s", ip);
    else if (!s_apps[app].system && gate_path(app, path, sizeof path) && card_from_gate(path, card)) kind = 1;
    else { /* no gate, and Sony's apps (user: their gates are the icon enlarged): the Browser look, the icon at 41 px on the card */
        sceClibMemset(card, 0, CARD_PX_W * CARD_PX_H * 4);
        sceClibSnprintf(path, sizeof path, "%s", ip);
        if (card_from_icon(path, card, !sys_ps3_name(app), 1)) kind = 2;
    }
    if (bubble && s_bubbles_logged++ < 12)
        xs_log("cards: %s bubble: %s", s_apps[app].id, kind == 1 ? "PSP, its gate" : kind == 3 ? "its own icon" : "fallback");
    int ok = kind && png_write_rgba(cache, card, CARD_PX_W, CARD_PX_H) == 0;
    if (ok) gxt_write_rgba(cache, card, CARD_PX_W, CARD_PX_H);
    sce_paf_free(card);
    if (!kind) write_file(no, "", 0);
    if (!ok && !s_cards_failed++) xs_log("cards: %s not made (last tried %s), main's icon instead, remembered", s_apps[app].id, path);
    else if (ok && kind == 1 && !s_cards_gate++) xs_log("cards: first from %s, %u ms", path, (unsigned)((now_us() - t0) / 1000));
    else if (ok && kind == 2 && !s_cards_icon++) xs_log("cards: first icon card from %s (no gate image)", path);
    return ok;
}

/* ---------- cache thread: converts every app's icon and background once ---------- */

static void icon_cache_name_png(int app, char *out, int size);
/* user (test): game icons and cards as uncompressed gxt next to their PNG, so the
 * list copies the pixels instead of unpacking a PNG (test8: 5-6 ms worst frames) */
static void icon_cache_name(int app, char *out, int size) {
    icon_cache_name_png(app, out, size);
    int n = sceClibStrnlen(out, size);
    if (!s_gxt_bad && !sys_ps3_name(app) && n > 4 && !sceClibMemcmp(out + n - 4, ".png", 4)) sceClibMemcpy(out + n - 4, ".gxt", 4);
}
static void icon_cache_name_png(int app, char *out, int size) {
    if (sys_ps3_name(app)) sceClibSnprintf(out, size, "%s_ps3.gxt", s_apps[app].id); /* user: Sony's apps = their PS3 icon, as Sony does: a 64 px DXT5 gxt (4 KB), both styles, no circle, no card */
    else if (s_icon_card && !s_apps[app].card_failed) sceClibSnprintf(out, size, "%s_xmb80i.png", s_apps[app].id); /* PS3 Style card (same name card_convert writes) */
    else sceClibSnprintf(out, size, "%s_round64e.png" /* the bubble circle; PS1 bubbles: their case icon uncut (e: made again once for that) */, s_apps[app].id);
}
/* the Vita Style icon's file, whatever style is on (the cache thread makes both) */
static void round_cache_name(int app, char *out, int size) { sceClibSnprintf(out, size, "%s_round64e.png", s_apps[app].id); }
static void bg_cache_name(int app, char *out, int size) { sceClibSnprintf(out, size, "%s_pic480.png", s_apps[app].id); }

/* the cache's layout version: a build that changes cached files bumps it, and
 * the old files are all deleted once (not ~10 removes per app every boot) */
#define CACHE_VERSION "2" /* 2: icons and cards also as gxt */
static void cache_wipe_if_old(void) {
    int n = 0;
    char *v = (char *)read_whole(CACHE_DIR "version.txt", &n, 16);
    int same = v && n == (int)sizeof CACHE_VERSION - 1 && !sceClibMemcmp(v, CACHE_VERSION, n);
    if (v) sce_paf_free(v);
    if (same) return;
    int gone = 0;
    SceUID d = sceIoDopen(CACHE_DIR);
    if (d >= 0) {
        SceIoDirent e;
        char p[96];
        while (sceIoDread(d, &e) > 0) {
            if (SCE_S_ISDIR(e.d_stat.st_mode)) continue;
            sceClibSnprintf(p, sizeof p, CACHE_DIR "%s", e.d_name);
            gone += sceIoRemove(p) >= 0;
        }
        sceIoDclose(d);
    }
    write_file(CACHE_DIR "version.txt", CACHE_VERSION, sizeof CACHE_VERSION - 1);
    xs_log("cache: layout %s, %d old files deleted once", CACHE_VERSION, gone);
}
/* user (test10 reboot: 4 icons up 10 s after home): with nothing changed the
 * pass only asks the card ~250 times whether files exist, while the rows' icon
 * reads wait behind it. A full pass leaves done.txt: the apps.bin key, the cache
 * layout, then "<TITLEID> <icon failed><card failed>" for each app that failed.
 * Same key at boot: the flags come back from it and the pass is skipped. */
#define CACHE_DONE CACHE_DIR "done.txt"
static void cache_done_key(char *k, int n) { sceClibSnprintf(k, n, "%08X %s\n", (unsigned)s_apps_key, CACHE_VERSION); }
static int cache_done_load(void) {
    if (!s_apps_key) return 0;
    char k[32];
    cache_done_key(k, sizeof k);
    int kn = sceClibStrnlen(k, sizeof k), n = 0;
    char *b = (char *)read_whole(CACHE_DONE, &n, 16 * 1024);
    if (!b) return 0;
    int ok = n >= kn && !sceClibMemcmp(b, k, kn), failed = 0;
    for (char *l = b + kn; ok && *l;) {
        char *e = l;
        while (*e && *e != '\n') e++;
        if (e - l >= 12 && l[9] == ' ')
            for (int i = 0; i < s_app_count; i++)
                if (!sceClibMemcmp(s_apps[i].id, l, 9)) {
                    s_apps[i].icon_failed = l[10] == '1', s_apps[i].card_failed = l[11] == '1', failed++;
                    break;
                }
        l = *e ? e + 1 : e;
    }
    sce_paf_free(b);
    if (ok) xs_log("cache: nothing changed since the last full pass, skipped (%d apps' failures remembered)", failed);
    return ok;
}
static void cache_done_save(void) {
    if (!s_apps_key) return;
    Scratch o(8192);
    if (!o.p) return;
    cache_done_key(o.p, o.n);
    int n = sceClibStrnlen(o.p, o.n);
    for (int i = 0; i < s_app_count && n < o.n - 16; i++)
        if (s_apps[i].system != 3 && s_apps[i].system != 2 && (s_apps[i].icon_failed || s_apps[i].card_failed))
            n += sceClibSnprintf(o.p + n, o.n - n, "%.9s %d%d\n", s_apps[i].id, s_apps[i].icon_failed ? 1 : 0, s_apps[i].card_failed ? 1 : 0);
    write_file(CACHE_DONE, o.p, n);
}
static int cache_thread(SceSize, void *) {
    sceIoMkdir("ux0:data/psp2xmb", 0777);
    sceIoMkdir(CACHE_DIR, 0777);
    cache_wipe_if_old();
    if (cache_done_load()) {
        s_cache_skipped = 1;
        s_cache_gen++;
        s_cache_done = 1;
        return sceKernelExitDeleteThread(0);
    }
    s_cache_skipped = 0;
    char path[64], name[32];
    int made = 0;
    /* icons first (small, needed for the list), then backgrounds */
    for (int pass = 0; pass < 1; pass++) /* pass 1 (backgrounds) parked */
        for (int i = 0; i < s_app_count; i++) {
            /* only while the XMB is in front: a conversion takes ~130 KB of
             * SceShell's heap for a moment, never while an app is starting */
            while (!s_xmb_front) sceKernelDelayThread(250 * 1000);
            if (s_apps[i].system == 3) continue; /* ROMs: no icon */
            if (pass == 0) {
                icon_src_path(i, path, sizeof path);
                icon_cache_name(i, name, sizeof name);
                if (sys_ps3_name(i)) { /* the gxt as it is: GPU-ready, nothing to decode or make */
                    char to[64];
                    sceClibSnprintf(to, sizeof to, CACHE_DIR "%s", name);
                    SceIoStat st;
                    int n = 0;
                    uint8_t *b = sceIoGetstat(to, &st) >= 0 ? NULL : read_whole(path, &n, 64 * 1024);
                    if (b) write_file(to, (const char *)b, n), sce_paf_free(b);
                    if (sceIoGetstat(to, &st) < 0) s_apps[i].icon_failed = 1;
                    static int logged;
                    if (!logged++) xs_log("icons: Sony apps use their PS3 gxt (%s -> %s%s)", path, to, s_apps[i].icon_failed ? ", copy failed" : "");
                    s_cache_gen++, made++;
                    continue;
                }
                int ps1 = ps1_extract(i);
                if (ps1) sceClibSnprintf(path, sizeof path, CACHE_DIR "%s_ps1i.png", s_apps[i].id); /* the case, both styles */
                /* test8 log: booted in PS3 Style, icon_cache_name gave the card's name, so the
                 * round icon was written as the card and no card was made (round games) */
                round_cache_name(i, name, sizeof name);
                s_convert_round = !sys_ps3_name(i) && !ps1; /* Vita Style = main, but a PS1 case is never cut */
                if (!convert_to_cache(path, name, ps1 ? 1 : 2)) s_apps[i].icon_failed = 1; /* 128 -> 64, round */
                s_convert_round = 0;
                if (!card_convert(i, ps1)) s_apps[i].card_failed = 1; /* PS3 Style: no card at all (rare): main's icon */
            } else {
                sceClibSnprintf(path, sizeof path, "ur0:appmeta/%s/pic0.png", s_apps[i].id);
                bg_cache_name(i, name, sizeof name);
                if (!convert_to_cache(path, name, 2)) s_apps[i].bg_failed = 1; /* 960x544 -> 480x272 */
            }
            s_cache_gen++;
            made++;
            sceKernelDelayThread(2000); /* stay out of the UI's way */
        }
    cache_done_save();
    xs_log("stack: cache thread %d of 64 KB free after a full pass", sceKernelGetThreadStackFreeSize(0) >> 10);
    s_cache_done = 1;
    xs_log("cache thread: %d files checked (new icons: %d, circle-cropped)", made, s_icons_kept);
    xs_log("cards: %d new from LiveArea Start images, %d new from the app's icon on a dark card, %d failed (80x45 PNG, decoded in paf's heap, never the texture pool)",
           s_cards_gate, s_cards_icon, s_cards_failed);
    return sceKernelExitDeleteThread(0);
}

static void start_cache_thread(void) {
    SceUID t = sceKernelCreateThread("psp2xmb_cache", cache_thread, 0xA0, 0x10000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
    else xs_log("cache thread: create failed 0x%08X", t);
}

/* Decoding from a paf file, as QuickMenuReborn loads its textures (decoding
 * from a memory buffer crashed). Runs on paf's main thread once the home
 * screen is up, not during plugin start. */
/* PS3 icons: the rco holds them at 64 px (16 KB each, all 8 resident);
 * the SELECTED category alone gets its 96 px copy from
 * ur0:data/psp2xmb/icons/ (+36 KB, our own pool only), swapped in once the
 * bar has rested on it for 10 frames, the 64 px one put back on the old */
static const char *const k_cat_hd[NCAT_FIXED] = {"cat_settings", "cat_photo", "cat_music", "cat_video",
                                                 "cat_game", "cat_network", "cat_utilities", "cat_emulators"};
static void cat_hd_update(void) {
    static int hd = -1, want = -1, rest, failed;
    if (s_icon_set || !s_theme_loaded || failed > 3) return;
    if (!s_cat_lo) {
        s_cat_lo = (intrusive_ptr<graph::Surface> *)sce_paf_malloc(sizeof *s_cat_lo * NCAT_FIXED);
        if (!s_cat_lo) {
            failed = 99;
            return;
        }
        sce_paf_memset(s_cat_lo, 0, sizeof *s_cat_lo * NCAT_FIXED);
        for (int i = 0; i < NCAT_FIXED; i++)
            if (s_cat[i]) s_cat[i]->GetTexture(s_cat_lo[i]);
    }
    int c = s_selected < NCAT_FIXED ? s_selected : -1;
    if (c != want) want = c, rest = 0;
    if (want == hd || ++rest < 10) return;
    if (hd >= 0 && s_cat[hd] && s_cat_lo[hd].get()) s_cat[hd]->SetTexture(s_cat_lo[hd]); /* the 96 px one is freed */
    hd = want;
    if (hd < 0 || !s_cat[hd]) return;
    char path[80];
    intrusive_ptr<graph::Surface> surf;
    graph::SurfacePool *pool = s_plugin ? s_plugin->surface_pool : NULL; /* never SceShell's shared pool */
    int32_t err = 0;
    static int gxt_bad; /* paf refused a .gxt file once: PNGs from then on */
    for (int g = gxt_bad ? 1 : 0; g < 2 && !surf.get(); g++) { /* user: the 128 px DXT5 .gxt (16 KB, the 96 px PNG is 36 KB), else the PNG */
        sceClibSnprintf(path, sizeof path, "ur0:data/psp2xmb/icons/%s.%s", k_cat_hd[hd], g ? "png" : "gxt");
        err = 0;
        common::SharedPtr<LocalFile> file = LocalFile::Open(path, SCE_O_RDONLY, 0, &err);
        if (pool && err >= 0 && file.get()) surf = graph::Surface::Load(pool, *reinterpret_cast<common::SharedPtr<File> *>(&file));
        if (!g && !surf.get() && err >= 0) gxt_bad = 1, xs_log("icons: paf did not load %s, the PNGs instead", path);
        s_cat_hd_gxt = !g && surf.get();
    }
    if (!surf.get()) {
        failed++;
        if (err < 0) failed = 99; /* not on the card: no retries (reported once at boot by icons_boot_check) */
        else xs_log("icons: %s.png not loaded (0x%08X), using built-in", k_cat_hd[hd], (unsigned)err);
        return;
    }
    s_cat[hd]->SetTexture(surf);
    static int logged;
    if (!logged++) xs_log("icons: selected category at 96 px (%s, %d x %d)", path, surf->GetWidth(), surf->GetHeight());
}

static void load_theme_icons(void) {
    int loaded = 0;
    char st[96], path[96];
    for (int i = 0; i < NCAT_FIXED; i++) {
        if (!s_cat[i]) continue;
        if (!find_theme_file(k_theme_icons[i], path, sizeof path)) continue;
        graph::SurfacePool *pool = surface_pool();
        if (!pool) {
            xs_log("theme: no surface pool, icons skipped");
            break;
        }
        sceClibSnprintf(st, sizeof st, "theme %d open %s", i, path);
        xs_stage(st);
        int32_t err = 0;
        common::SharedPtr<LocalFile> file = LocalFile::Open(path, SCE_O_RDONLY, 0, &err);
        if (err < 0 || !file.get()) {
            xs_log("theme %s: open failed 0x%08X", path, (unsigned)err);
            continue;
        }
        sceClibSnprintf(st, sizeof st, "theme %d decode (pool %p)", i, pool);
        xs_stage(st);
        /* No LoadOption, as QuickMenuReborn: ours made paf reject every file
         * with 0x80AF5500. */
        intrusive_ptr<graph::Surface> surf = graph::Surface::Load(pool, *reinterpret_cast<common::SharedPtr<File> *>(&file));
        /* our plugin's own pool only fits a few textures: then use paf's
         * shared pool (SceShell's) */
        graph::SurfacePool *shared = Framework::Instance() ? Framework::Instance()->surface_pool : NULL;
        if (!surf.get() && shared && shared != pool) {
            file = LocalFile::Open(path, SCE_O_RDONLY, 0, &err);
            if (err >= 0 && file.get())
                surf = graph::Surface::Load(shared, *reinterpret_cast<common::SharedPtr<File> *>(&file));
            xs_log("theme %s: own pool full, shared pool %s", path, surf.get() ? "ok" : "failed too");
        }
        if (!surf.get()) {
            xs_log("theme %s: decode failed", path);
            continue;
        }
        sceClibSnprintf(st, sizeof st, "theme %d set texture", i);
        xs_stage(st);
        int r = s_cat[i]->SetTexture(surf);
        loaded++;
        xs_log("theme %s: decoded, SetTexture %d", path, r);
    }
    xs_log("theme icons: %s, %d/%d from the theme folder", s_icon_set ? "theme folder" : "PS3 (built in)", loaded, NCAT_FIXED);
}

static void open_page(void) {
    Plugin::PageOpenParam param;
    xs_stage("page open");
    s_page = s_plugin->PageOpen("xmb_page", param);
    if (!s_page) {
        xs_log("xmb_page failed to open");
        return;
    }
    s_page->Hide(); /* shown once laid out (no icons piled in the middle) */
    /* and see-through until the coldboot intro fades it in over the home
     * screen: it flashed over the black boot screen (video 0:40.2, user: bug) */
    s_page->SetMetaAlpha(0.0f);
    xs_log("xmb_page: see-through until the intro (no boot flash)");
    static const char *const ids[NCAT] = {"xmb_cat_0", "xmb_cat_1", "xmb_cat_2", "xmb_cat_3", "xmb_cat_4", "xmb_cat_5",
                                          "xmb_cat_6", "xmb_cat_7", "xmb_cat_8", "xmb_cat_9", "xmb_cat_10", "xmb_cat_11"};
    for (int i = 0; i < NCAT; i++) s_cat[i] = s_page->FindChild(ids[i]);
    s_label = (ui::Text *)s_page->FindChild("xmb_cat_label");
    anim_snap(&s_cat_anim, (float)cat_vpos(s_selected));
    s_opt_bg = s_page->FindChild("xmb_opt_bg");
    s_opt_title = (ui::Text *)s_page->FindChild("xmb_opt_title");
    for (int k = 0; k < OPT_ROWS; k++) {
        char id[16];
        sceClibSnprintf(id, sizeof id, "xmb_opt_%d", k);
        s_opt_rows[k] = (ui::Text *)s_page->FindChild(id);
    }
    opt_draw(); /* hidden */
    s_bg = s_page->FindChild("xmb_bg");
    s_glow = s_page->FindChild("xmb_focus_glow");
    s_root = s_page->FindChild("xmb_root");
    s_sub = (ui::Text *)s_page->FindChild("xmb_item_sub");
    s_empty = (ui::Text *)s_page->FindChild("xmb_empty");
    if (s_sub) s_sub->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    if (s_empty) s_empty->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    xs_log("sub line %s, empty text %s", s_sub ? "found" : "missing (old rco?)", s_empty ? "found" : "missing (old rco?)");
    for (int k = 0; k < 8; k++) {
        char sid[24];
        sceClibSnprintf(sid, sizeof sid, "xmb_swatch_%d", k);
        s_swatch[k] = s_page->FindChild(sid);
    }
    s_swatch_sel = s_page->FindChild("xmb_swatch_sel");
    for (int k = 0; k < SLIDERS; k++) {
        char sid[24];
        sceClibSnprintf(sid, sizeof sid, "xmb_slider_track_%d", k);
        s_sl_track[k] = s_page->FindChild(sid);
        sceClibSnprintf(sid, sizeof sid, "xmb_slider_fill_%d", k);
        s_sl_fill[k] = s_page->FindChild(sid);
        sceClibSnprintf(sid, sizeof sid, "xmb_slider_knob_%d", k);
        s_sl_knob[k] = s_page->FindChild(sid);
    }
    xs_log("wave editor: %d slider bars (saturation) %s", SLIDERS, s_sl_knob[SLIDERS - 1] ? "found" : "missing (old rco?)");
    s_opt_glow = s_page->FindChild("xmb_opt_glow");
    if (s_opt_glow) s_opt_glow->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    xs_log("row glow %s", s_opt_glow ? "found" : "missing (old rco?)");
    xs_log("text shadow: PS3 25%% grey (rco)");
    xs_log("icon cache: %d slots (%d KB)", ICON_CACHE, ICON_CACHE * 16);
    swatch_draw(); /* hidden now: found after opt_draw, they sat at the centre until the Colour panel */
    xs_log("colour swatches %s", s_swatch[0] && s_swatch_sel ? "found" : "missing (old rco?)");
    xs_log("focus glow %s (DXT5 gxt, 4 KB)", s_glow ? "found" : "missing (old rco?)");
    s_dim_plane = s_page->FindChild("xmb_dim");
    s_crumb = (ui::Text *)s_page->FindChild("xmb_crumb");
    s_crumb_icon = s_page->FindChild("xmb_crumb_icon");
    /* the folder rows share the crumb plane's RCO texture: no pool bytes */
    if (s_crumb_icon && !s_folder_tex) {
        s_folder_tex = (intrusive_ptr<graph::Surface> *)sce_paf_malloc(sizeof *s_folder_tex * 3);
        if (s_folder_tex) {
            sce_paf_memset(s_folder_tex, 0, sizeof *s_folder_tex * 3), s_crumb_icon->GetTexture(*s_folder_tex);
            static const char *const fp[2] = {"xmb_folder_game", "xmb_folder_emu"}; /* hidden planes, only for their rco textures */
            for (int i = 0; i < 2; i++) {
                ui::Widget *w = s_page->FindChild(fp[i]);
                if (w) w->GetTexture(s_folder_tex[i + 1]), w->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
            }
            xs_log("icons: folders from the rco (DXT5 gxt, upright art): folder %s, Game %s, Emulators %s", s_folder_tex[0].get() ? "ok" : "missing",
                   s_folder_tex[1].get() ? "ok" : "missing (old rco?)", s_folder_tex[2].get() ? "ok" : "missing (old rco?)");
        }
    }
    if (s_crumb_icon) s_crumb_icon->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    if (s_crumb) s_crumb->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
    /* paf: origin at the screen centre, y up. Text right-aligned, ending at
     * screen x 944; the band spans screen y 38..66 */
    s_clock = (ui::Text *)s_page->FindChild("xmb_clock");
    if (s_clock) s_clock->SetPos(944.0f - 140.0f - 480.0f, 272.0f - 52.0f, 0.0f);
    s_clock_line = s_page->FindChild("xmb_clock_line");
    if (s_clock_line) s_clock_line->SetPos(944.0f - 110.0f - 480.0f, 272.0f - 66.0f, 0.0f), s_clock_line->SetColor(1.0f, 1.0f, 1.0f, 0.25f);
    if (s_dim_plane) s_dim_plane->SetColor(0.0f, 0.0f, 0.0f, 0.0f), s_dim_plane->SetPos(0.0f, 0.0f, 0.0f);
    if (s_bg) {
        s_bg->SetColor(1.0f, 1.0f, 1.0f, 0.0f);
        s_bg->SetPos(0.0f, 0.0f, 0.0f);
    }
    for (int k = 0; k < ITEM_SLOTS; k++) {
        char id[24]; /* room for longer widget names */
        sceClibSnprintf(id, sizeof id, "xmb_item_%d", k);
        s_items[k] = (ui::Text *)s_page->FindChild(id);
        sceClibSnprintf(id, sizeof id, "xmb_item_icon_%d", k);
        s_item_icons[k] = s_page->FindChild(id);
    }
    set_label();
    xs_stage("layout");
    layout_bar();
    xs_stage("page ready");
    xs_log("boot: XMB page ready");
}

static void plugin_start_cb(Plugin *plugin) {
    if (!plugin) {
        xs_log("plugin start: no plugin");
        return;
    }
    xs_stage("plugin started");
    s_plugin = plugin;
    xs_log("boot: plugin started, %s surface pool", surface_pool() ? "own" : "shared");
    load_settings(); /* the wave key, before the home screen; loaded again at boot_done */
    wave_boot_apply(0.0f);
    open_page();
    s_layout_gen++;
    static int registered;
    if (!registered) {
        registered = 1;
        xs_stage("register frame");
        common::MainThreadCallList::Register(frame, NULL);
    }
}

/* paf gives a plugin small default memory: textures ran out after 4 theme
 * icons and every PNG after that was refused. Ask for room for the icons,
 * a background and the theme, and a decode heap for the PNG decoder. */
/* 3 MB froze SceShell (no room next to its own graphics); 1 MB with
 * small images: theme ~100 KB, 64x64 icons 16 KB each, 240x136 background
 * 130 KB. */
#define XS_SURFACE_POOL (512 * 1024) /* p32: 8 x 96 px icons left 115 KB free at boot (paf decodes grey PNGs to RGBA) and spilled into SceShell's pool: 64 px in the rco, 96 px only for the selected one */ /* 1.5 MB left Adrenaline too little to start */

/* Plugin::InitParam2's members are private in the headers; same layout */
struct InitParam2Raw {
    int32_t draw_priority;
    uint32_t surface_pool_size;
    int32_t texture_load_filter;
    int32_t unk_0C;
};

/* Texture memory in KB from ux0:data/psp2xmb/pool.txt (a number), to find
 * what retail games can live with; XS_SURFACE_POOL when the file is absent.
 * 0 = paf's default (no own pool: icons won't load). */
static int pool_kb(void) {
    char b[16] = {0};
    SceUID fd = sceIoOpen("ux0:data/psp2xmb/pool.txt", SCE_O_RDONLY, 0);
    if (fd < 0) return XS_SURFACE_POOL / 1024;
    sceIoRead(fd, b, sizeof b - 1);
    sceIoClose(fd);
    int v = 0;
    for (int i = 0; b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + (b[i] - '0');
    return v;
}

static void plugin_set_param(Plugin::InitParam2 *ip) {
    InitParam2Raw *p = (InitParam2Raw *)ip;
    int kb = pool_kb();
    xs_log("plugin defaults: surface pool %u, draw priority %d; using %d KB", (unsigned)p->surface_pool_size, (int)p->draw_priority, kb);
    if (kb > 0) p->surface_pool_size = (uint32_t)kb * 1024;
}

static void plugin_load(void) {
    Plugin::InitParam param;
    param.name = "psp2xmb_plugin";
    param.resource_file = RCO_PATH;
    param.caller_name = "__main__";
    param.start_func = plugin_start_cb;
    param.set_param_func = plugin_set_param;
    xs_stage("plugin load");
    Plugin::LoadSync(param);
    xs_stage("plugin load returned");
}

/* ---------- called from boot.c (hooks live in C: TAI_CONTINUE is C-only) ---------- */

extern "C" void xs_plugin_load(void) { plugin_load(); }

/* Pages SceShell opens over the home screen (Quick Menu, dialogs...): while
 * one is open, the buttons are its own. The home screen's own pages and
 * SceShell's boot pages don't count. */
#define MAX_OVERLAYS 8
static uint32_t s_overlay[MAX_OVERLAYS];

/* SceShell opens its home page at boot, and may open a new one later (after
 * Adrenaline exits): everything found in the old one is gone with it. */
extern "C" void xs_set_home(void *scene) {
    if (s_home != scene) {
        if (s_home) xs_log("home: SceShell opened a new home page");
        s_strip = NULL;
        s_bubbles_hidden = 0; /* hide the new page's bubbles too */
        s_bubble_root = NULL;
        if (s_overlays) xs_log("overlays: %d left open from before, cleared", s_overlays);
        s_overlays = 0; /* a new home starts clean: a missed close can't hide the XMB for good */
    }
    s_home = (ui::Widget *)scene;
    hide_bubbles("at page open");
    if (!s_bubbles_hidden && s_home) {
        s_home->SetMetaAlpha(0.0f); /* no bubble flash: veiled until they are hidden */
        s_home_veil = s_home, s_veil_t = now_us();
    }
}
extern "C" void xs_set_statusbar(void *scene) { s_statusbar = (ui::Widget *)scene; }

/* SceShell is closing one of its pages: drop every pointer into it BEFORE
 * paf frees it (PageClose hook, paf's main thread, same as frame()). */
extern "C" void xs_page_closing(uint32_t hash) {
    if (hash == HASH_HOME_PAGE) {
        xs_log("home page closing");
        s_home = NULL;
        s_strip = NULL;
        s_bubble_root = NULL;
        s_bubbles_hidden = 0;
        s_home_veil = NULL;
        s_la_app = -1; /* its LiveArea cards go with it */
    } else if (hash == 0xFFD7E3F0u) {
        xs_log("status bar closing");
        s_statusbar = NULL;
    }
}

/* Boot notice probe (user: "Health and Safety" on every boot): once, the
 * scenes beside the home page, and the text inside page 9910C239 (opened
 * before our hooks, closed when the user dismisses it). Read-only. */
static void notice_text(ui::Widget *w, int depth, int *lines) {
    if (!w || depth > 10 || *lines >= 40) return;
    paf::wstring s;
    if (w->GetString(s) >= 0 && s.c_str() && s.c_str()[0]) {
        char b[72];
        int n = 0;
        for (const wchar_t *c = s.c_str(); *c && n < 70; c++) b[n++] = *c >= 0x20 && *c < 0x7F ? (char)*c : (*c == 10 ? '|' : '?');
        b[n] = 0;
        xs_log("notice %*s%08X \"%s\"", depth * 2, "", (unsigned)w->GetName().GetIDHash(), b);
        (*lines)++;
    }
    int k = w->GetChildrenNum();
    for (int i = 0; i < k; i++) notice_text(w->GetChild(i), depth + 1, lines);
}
/* v2: the home page has one sibling only (5E9535B3), so 9910C239 is looked
 * up in the draw list of the plugin that owns the home page (PageOpen hook) */
static Plugin *s_shell_plugin;
extern "C" void xs_set_shell_plugin(void *plugin) { s_shell_plugin = (Plugin *)plugin; }
static void notice_probe(ui::Widget *home) {
    static int done;
    if (done || !home) return;
    done = 1;
    /* v3: 9910C239 is in neither home's siblings nor the shell plugin's list,
     * and closes ~2 s after home with no button: the boot animation's plugin? */
    static const char *const names[] = {"coldboot_plugin", "boot_plugin", "safety_plugin", "notice_plugin"};
    for (int k = 0; k < 4; k++) {
        Plugin *pl = Plugin::Find(names[k]);
        if (!pl) continue;
        int pn = (int)pl->draw_order.size(), pl_lines = 0;
        xs_log("notice probe: %s %p, %d pages", names[k], pl, pn);
        for (int i = 0; i < pn && i < 16; i++) {
            ui::Scene *sc = pl->draw_order[i].page;
            if (!sc) continue;
            xs_log("  page %08X visible %d kids %d", (unsigned)sc->GetName().GetIDHash(), sc->IsVisible() ? 1 : 0, sc->GetChildrenNum());
            notice_text(sc, 1, &pl_lines);
        }
    }
    if (!s_shell_plugin) return xs_log("notice probe: no shell plugin");
    int n = (int)s_shell_plugin->draw_order.size(), lines = 0;
    xs_log("notice probe: shell plugin %p, %d pages", s_shell_plugin, n);
    for (int i = 0; i < n && i < 24; i++) {
        ui::Scene *sc = s_shell_plugin->draw_order[i].page;
        if (!sc) continue;
        uint32_t h = (uint32_t)sc->GetName().GetIDHash();
        xs_log("shell page %08X visible %d kids %d", (unsigned)h, sc->IsVisible() ? 1 : 0, sc->GetChildrenNum());
        if (h == 0x9910C239u) notice_text(sc, 0, &lines);
    }
}

static int is_base_page(uint32_t h) {
    return h == 0xFFD7E3F0u /* status bar */ || h == HASH_HOME_PAGE || h == 0x9F7C030Du /* background */ ||
           h == 0x9910C239u;
}

/* Crash-risk checks (bugs P0-1, P0-6; user asked for them in the log). Every
 * 5 s, read-only:
 *  - P0-1 stale pointers: our s_home must be the home page SceShell's plugin
 *    draws right now, and s_strip must still be found inside it;
 *  - P0-6 stuck overlay: an overlay counted open for 30 s while the home
 *    page is on top and no Quick Menu (the XMB would stay hidden). It is
 *    cleared then, and named. */
static void crash_checks(int home_shown, int qm) {
    static uint64_t next, stuck_since;
    static int oks;
    uint64_t n = now_us();
    if (n < next) return;
    next = n + 5000000;
    int home_ok = -1, strip_ok = -1; /* -1: can't tell */
    if (s_shell_plugin && s_home) {
        home_ok = 0;
        int pn = (int)s_shell_plugin->draw_order.size();
        for (int i = 0; i < pn && i < 32; i++)
            if ((void *)s_shell_plugin->draw_order[i].page == (void *)s_home) home_ok = 1;
        if (home_ok && s_strip) strip_ok = find_hash(s_home, HASH_HOME_SCROLL, 0) == s_strip;
    }
    if (home_ok == 0 || strip_ok == 0) {
        static int warned;
        if (warned++ < 5) /* the home pointer is only reported (nothing would set it again); the strip is found again */
            xs_log("check P0-1: STALE %s%s", home_ok == 0 ? "home " : "", strip_ok == 0 ? "strip: found again" : "");
        if (strip_ok == 0) s_strip = NULL;
    }
    if (s_overlays && home_shown && !qm) {
        if (!stuck_since) stuck_since = n;
        else if (n - stuck_since > 30000000) {
            xs_log("check P0-6: %d overlay(s) stuck 30 s over the home page, first %08X: cleared", s_overlays, (unsigned)s_overlay[0]);
            s_overlays = 0, stuck_since = 0;
        }
    } else stuck_since = 0;
    if (oks < 3 && home_ok != 0 && strip_ok != 0)
        oks++, xs_log("check: home %s, strip %s, overlays %d", home_ok > 0 ? "ok" : "?", strip_ok > 0 ? "ok" : "?", s_overlays);
}

static void *s_close_plugin; /* the plugin of the page being closed (PageClose hook) */
extern "C" void xs_set_close_plugin(void *p) { s_close_plugin = p; }
extern "C" void xs_page_event(uint32_t hash, int open) {
    static int count;
    if (count++ < 200) xs_log("page %s %08X", open ? "open " : "close", hash);
    if (is_base_page(hash)) return;
    if (open) {
        for (int i = 0; i < s_overlays; i++)
            if (s_overlay[i] == hash) return; /* already counted */
        if (s_overlays < MAX_OVERLAYS) s_overlay[s_overlays++] = hash;
        else xs_log("overlays: full, %08X not tracked", hash);
    } else {
        for (int i = s_overlays - 1; i >= 0; i--)
            if (s_overlay[i] == hash) {
                s_overlay[i] = s_overlay[--s_overlays];
                break;
            }
    }
}

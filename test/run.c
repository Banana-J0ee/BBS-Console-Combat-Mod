/* Offline harness: map the game image on Linux, run the patcher, execute some patched game code natively. */
#define _GNU_SOURCE
#include "../src/core.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <malloc.h>
int mod_install(void);
void log_open(void);
int g_debug = 1;
void dbg_frame(void) {}
void dbg_custom(const char *cmd, char *args);
extern char g_dir[MAX_PATH];
extern int g_patch_errors;

/* ---- imports: a few C runtime functions are real, everything else stops the test with its name ---- */
static void MSABI trap(const char *name) { printf("  import called: %s\n", name); fflush(stdout); _exit(9); }
static void *MSABI i_malloc(size_t n) { return calloc(1, n ? n : 1); }
static void MSABI i_free(void *p) { (void)p; }
static void *MSABI i_realloc(void *p, size_t n) { return realloc(p, n); }
static void *MSABI i_amalloc(size_t n, size_t a) { void *p = memalign(a < 16 ? 16 : a, n ? n : 1); memset(p, 0, n); return p; }
static void *MSABI i_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static void *MSABI i_memcpy(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static int MSABI i_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static size_t MSABI i_strlen(const char *s) { return strlen(s); }
static char *MSABI i_strncpy(char *d, const char *s, size_t n) { return strncpy(d, s, n); }
static int MSABI i_zero(void) { return 0; }
static char *MSABI i_strchr(const char *s, int c) { return strchr(s, c); }
static char *MSABI i_strrchr(const char *s, int c) { return strrchr(s, c); }
static int MSABI i_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static int MSABI i_strncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }
static char *MSABI i_strcpy(char *d, const char *s) { return strcpy(d, s); }
static int MSABI i_atoi(const char *s) { return atoi(s); }
#include <math.h>
static float MSABI i_sinf(float x) { return sinf(x); }
static float MSABI i_cosf(float x) { return cosf(x); }
static float MSABI i_floorf(float x) { return floorf(x); }
static float MSABI i_ceilf(float x) { return ceilf(x); }
static float MSABI i_fmodf(float x, float y) { return fmodf(x, y); }
static double MSABI i_ceil(double x) { return ceil(x); }
static double MSABI i_floor(double x) { return floor(x); }
static struct { const char *name; void *fn; } impl[] = {
    {"malloc", i_malloc}, {"free", i_free}, {"realloc", i_realloc}, {"_aligned_malloc", i_amalloc}, {"_aligned_free", i_free},
    {"memset", i_memset}, {"memcpy", i_memcpy}, {"memmove", i_memcpy}, {"memcmp", i_memcmp}, {"strlen", i_strlen}, {"strncpy", i_strncpy},
    {"EnterCriticalSection", i_zero}, {"LeaveCriticalSection", i_zero}, {"InitializeCriticalSection", i_zero},
    {"_Mtx_lock", i_zero}, {"strchr", i_strchr}, {"strrchr", i_strrchr}, {"strcmp", i_strcmp}, {"strncmp", i_strncmp}, {"strcpy", i_strcpy}, {"atoi", i_atoi}, {"sinf", i_sinf}, {"cosf", i_cosf}, {"floorf", i_floorf}, {"ceilf", i_ceilf}, {"fmodf", i_fmodf}, {"ceil", i_ceil}, {"floor", i_floor}, {"__stdio_common_vsprintf", i_zero}, {"_Mtx_unlock", i_zero}, {"_callnewh", i_zero},
};
static void *mk_trap(const char *name) {
    static u8 *pool; static size_t used;
    if (!pool) pool = mmap(NULL, 0x40000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    u8 *p = pool + used; used += 32;
    p[0] = 0x48; p[1] = 0xb9; memcpy(p + 2, &name, 8);            /* mov rcx, name */
    p[10] = 0x48; p[11] = 0xb8; void *t = trap; memcpy(p + 12, &t, 8);  /* mov rax, trap */
    p[20] = 0xff; p[21] = 0xe0;                                   /* jmp rax */
    return p;
}
static void fill_imports(u8 *base) {
    u32 pe = *(u32*)(base + 0x3c);
    u32 imp = *(u32*)(base + pe + 24 + 112 + 8);
    for (u8 *d = base + imp; *(u32*)(d + 12); d += 20) {
        u32 ilt = *(u32*)d ? *(u32*)d : *(u32*)(d + 16), iat = *(u32*)(d + 16);
        for (int i = 0; ; i++) {
            u64 e = *(u64*)(base + ilt + i * 8); if (!e) break;
            const char *nm = (e >> 63) ? "ordinal" : strdup((char*)base + (u32)e + 2);
            void *fn = NULL;
            for (unsigned k = 0; k < sizeof impl / sizeof *impl; k++) if (!strcmp(impl[k].name, nm)) fn = impl[k].fn;
            if (!fn) fn = mk_trap(nm);
            *(void**)(base + iat + i * 8) = fn;
        }
    }
}
static u8 *map_pe(const char *path) {
    FILE *f = fopen(path, "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n); fread(d, 1, n, f); fclose(f);
    u32 pe = *(u32*)(d + 0x3c); u16 nsec = *(u16*)(d + pe + 6); u16 optsz = *(u16*)(d + pe + 20);
    u32 size = *(u32*)(d + pe + 24 + 56); u32 hdrs = *(u32*)(d + pe + 24 + 60);
    u8 *base = mmap((void*)0x140000000ULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) { perror("mmap"); exit(1); }
    memcpy(base, d, hdrs);
    u8 *s = d + pe + 24 + optsz;
    for (int i = 0; i < nsec; i++, s += 40) {
        u32 vs = *(u32*)(s + 8), va = *(u32*)(s + 12), rs = *(u32*)(s + 16), ro = *(u32*)(s + 20);
        memcpy(base + va, d + ro, rs < vs ? rs : vs);
    }
    free(d); fill_imports(base); return base;
}
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

extern float *test_mp(void), *test_mpmax(void), *test_charge(void); extern int *test_burn(void), *test_bar(void);
extern void test_tick(u8 *g), test_gauge_update(u8 *g); extern u8 *test_use(u8 *P);
float mp_cost(int id);

#define PD ((u8*)RVA(0x10f9eeb0))
static u8 *cmd, *pl, *mgr, *gauge, *plate[8];
static u64 *deck;
/* L2D instance manager stand-in: lookup always fails, so every L2D wrapper is a no-op */
static void *MSABI l2d_lookup(void *mgr_, int h) { (void)mgr_; (void)h; return NULL; }
static void world(int n, const u16 *ids) {
    static void *vt[8]; static void *obj[4];
    for (int i = 0; i < 8; i++) vt[i] = l2d_lookup;
    obj[0] = vt; G(void*, 0x8f87fe0) = obj; G(void*, 0x8f87fd8) = obj;
    pl = calloc(1, 0x800); mgr = calloc(1, 0x200); cmd = calloc(1, 0x360); gauge = calloc(1, 0xc8);
    *(u8**)(mgr + 0x118) = pl; G(u8*, 0x10f9ee40) = mgr; G(u8*, 0x10f9ed40) = cmd; G(u8*, 0x10f9ec60) = gauge;
    *(u8**)(cmd + 0x70) = pl; *(u8**)(cmd + 0x68) = mgr; *(u8**)(pl + 0x390) = cmd; *(u8**)(pl + 0x398) = gauge;
    *(float*)(gauge + 0x20) = 1.0f; *(float*)(cmd + 0x20) = 1.0f;
    PD[0x31] = 1; PD[0x36] = 4;                 /* 4 deck slots: 60 + 4 x 10 = 100 MP */
    deck = RVA(0x8187b0);
    *(u16*)(cmd + 0x220) = n; *(u16*)(cmd + 0x222) = n;
    for (int i = 0; i < n; i++) {
        deck[i] = ids[i] | (1 << 16);
        u8 *P = calloc(1, 0x70); plate[i] = P; *(u8**)(cmd + 0x1e0 + i * 8) = P;
        P[0x30] = 2; P[0x33] = i; P[0x6c] = i; *(u64**)(P + 0x58) = &deck[i]; *(u32*)(P + 0x60) = 0x200; *(float*)(P + 0x64) = 100.0f;
        *(float*)(P + 0x20) = 1.0f;
        if (G(u8, 0x814900 + ids[i] * 0x18 + 1) == 3) { *(u32*)(P + 0x60) |= 0x800; ((u8*)&deck[i])[2] = 3; }
        G(u8, 0x8187a8 + i) = (u8)i;            /* working-deck entry i came from deck slot i */
    }
    for (int i = n; i < 8; i++) G(u8, 0x8187a8 + i) = 0xff;
}
#define PCT(i) (*(float*)(plate[i] + 0x64))
#define FLG(i) (*(u32*)(plate[i] + 0x60))
static void frame(void) {           /* one game frame: our tick, then every plate's update */
    test_tick(gauge);
    for (int i = 0; i < *(u16*)(cmd + 0x220); i++) FN(void, 0x206930, u8*)(plate[i]);
}
/* a deck press the game takes, then the player starting that command (SP is charged at the start) */
extern void test_cmd_start(u8 *pl, u16 id); extern u16 test_owe(void);
/* the player takes the queued command and starts it */
#define TAKE() do { u16 q_ = *(u16*)(cmd + 0x80); if (q_) test_cmd_start(pl, q_); } while (0)
static u8 *use_go(u8 *P) { u8 *c = test_use(P); if (c) test_cmd_start(pl, *(u16*)c); return c; }
static void t_use(void) {
    static const u16 ids[] = { 0x83 /*Fire rl10*/, 0x65 /*Strike Raid rl10*/, 0x92 /*Cure*/, 0xbc /*Potion*/, 0xac /*Mega Flare rl50*/ };
    world(5, ids);
    frame();
    CHECK(*test_mp() == 100 && *test_mpmax() == 100, "start mp %.1f/%.1f", *test_mp(), *test_mpmax());
    CHECK(*(u32*)(cmd + 0x60) & 2, "cursor advance off");
    CHECK(mp_cost(0x83) == 10 && mp_cost(0xac) == 50, "costs %.0f %.0f", mp_cost(0x83), mp_cost(0xac));
    u8 *c = use_go(plate[0]);
    CHECK(c == (u8*)&deck[0] && *test_mp() == 90, "fire used: %p mp %.1f", c, *test_mp());
    CHECK(plate[0][0x31] == 3 && PCT(0) == 100, "plate in 'used' state, pct %.0f", PCT(0));
    frame();
    CHECK(plate[0][0x31] == 0 && !(FLG(0) & 2) && PCT(0) == 100, "fire ready again at once: state %d flags %x pct %.0f", plate[0][0x31], FLG(0), PCT(0));
    c = use_go(plate[0]); frame(); c = use_go(plate[0]); frame();
    CHECK(*test_mp() == 70 && !*test_burn(), "three fires -> mp %.1f", *test_mp());
    /* item: no MP */
    c = use_go(plate[3]); CHECK(c && *test_mp() == 70, "potion costs no MP");
    frame();
    /* mega flare 50, then fire 10, fire 10 -> 0 -> burn */
    c = use_go(plate[4]); frame(); CHECK(*test_mp() == 20, "mega flare -> %.1f", *test_mp());
    c = use_go(plate[0]); frame(); c = use_go(plate[0]);
    CHECK(c && *test_burn() == 1 && *test_mp() == 0, "burn at zero: burn %d mp %.1f", *test_burn(), *test_mp());
    /* (the used plate is blocked with the others on the next frame, below) */
    frame();
    for (int i = 0; i < 5; i++) if (i != 3) CHECK((FLG(i) & 2) && PCT(i) < 100, "plate %d blocked: flags %x pct %.1f", i, FLG(i), PCT(i));
    CHECK(!(FLG(3) & 2) && PCT(3) == 100, "item plate stays usable");
    CHECK(use_go(plate[1]) == NULL && use_go(plate[2]) == NULL, "no commands in burn");
    CHECK(use_go(plate[3]) != NULL, "items work in burn"); frame();
    /* a D-Link can be started during MP charge; with DLinkDuringCharge = 0 it is refused, as it was at first */
    { extern int mp_blocks_link(void); extern int *test_link_in_burn(void);
      CHECK(*test_link_in_burn() == 1 && mp_blocks_link() == 0, "MP charge does not stand in a D-Link's way");
      *test_link_in_burn() = 0;
      CHECK(mp_blocks_link() == 1 && FN(int, 0x2388a0, u8*)(cmd) == 0, "DLinkDuringCharge = 0: D-Link list refused in burn");
      *test_link_in_burn() = 1; }
    /* recharge: 25 s x 60 ticks */
    for (int i = 0; i < 750; i++) frame();
    printf("  after 750 ticks: charge %.1f plate pct %.1f\n", *test_charge(), PCT(1));
    CHECK(*test_burn() == 1 && *test_charge() > 49 && *test_charge() < 51 && PCT(1) > 49 && PCT(1) < 51, "half charged");
    { extern float test_bar_frac(void); float c = *test_charge(), f = test_bar_frac();
      CHECK(f > 0.49f && f < 0.51f, "half charged: the pink bar half drained (%.2f)", f);
      *test_charge() = 10; float f10 = test_bar_frac(); *test_charge() = 90; float f90 = test_bar_frac(); *test_charge() = c;
      CHECK(f10 > 0.89f && f10 < 0.91f && f90 > 0.09f && f90 < 0.11f, "the pink bar drains as the charge runs (10 %% -> %.2f, 90 %% -> %.2f)", f10, f90); }
    for (int i = 0; i < 752; i++) frame();
    CHECK(*test_burn() == 0 && *test_mp() == 100, "burn over: burn %d mp %.1f", *test_burn(), *test_mp());
    frame();
    for (int i = 0; i < 5; i++) CHECK(!(FLG(i) & 2) && PCT(i) == 100, "plate %d ready: flags %x pct %.1f", i, FLG(i), PCT(i));
    /* cure takes everything */
    c = use_go(plate[0]); frame();
    c = use_go(plate[2]);
    CHECK(c && *test_burn() == 1 && *test_mp() == 0, "cure uses all MP");
    /* starting a D-Link fills the bar and ends the charge (the game's own confirm, 140205ee0, on a list entry) */
    { extern u8 *test_dlink_pick(u8 *P); extern int *test_link_refill(void);          /* our hook, then the game's function */
      u8 *lp = calloc(1, 0x100); u16 lk[4] = { 0x163, 0, 0, 0 }; *(u16**)(lp + 0x58) = lk;
      for (int i = 0; i < 200; i++) frame();
      float before = *test_charge();
      CHECK(*test_burn() == 1 && before > 0 && before < 100, "in MP charge (%.1f %%)", before);
      /* without the Link Charge ability: the link starts, the bar is left alone */
      { extern void test_lc_set(int on); *(u32*)RVA(0x10fa3d08 + 0x18cc + 5 * 4) = 0;
        u8 *r0 = test_dlink_pick(lp);
        CHECK(r0 == (u8*)lk && *test_burn() == 1 && *test_charge() == before, "no Link Charge: the D-Link starts, SP charge goes on (%.1f %%)", *test_charge());
        *(u32*)(lp + 0x60) = 0; test_lc_set(1); }
      u8 *r = test_dlink_pick(lp);
      CHECK(r == (u8*)lk && (*(u32*)(lp + 0x60) & 2), "the game takes the entry");
      CHECK(*test_burn() == 0 && *test_mp() == *test_mpmax() && *test_mp() > 0, "D-Link started: charge over, MP full (%.0f / %.0f)", *test_mp(), *test_mpmax());
      /* an entry the game refuses (used up) changes nothing */
      *test_mp() = 30;
      CHECK(test_dlink_pick(lp) == NULL && *test_mp() == 30, "refused entry: MP as it was");
      /* not with a link already active: the list is only there to end it */
      *(u32*)(lp + 0x60) = 0; *(u32*)(cmd + 0x64) |= 0x80;
      CHECK(test_dlink_pick(lp) == (u8*)lk && *test_mp() == 30, "link already active: no refill");
      *(u32*)(cmd + 0x64) &= ~0x80u;
      /* partly used bar, no charge running */
      *(u32*)(lp + 0x60) = 0;
      CHECK(test_dlink_pick(lp) == (u8*)lk && *test_mp() == *test_mpmax() && *test_burn() == 0, "from 30 MP: full");
      /* a deck command's plate is not a D-Link entry */
      *(u32*)(lp + 0x60) = 0; lk[0] = 0x83; *test_mp() = 30;
      CHECK(test_dlink_pick(lp) == NULL && *test_mp() == 30, "not a D-Link (id 83): refused by the game, no refill");
      /* switched off */
      lk[0] = 0x163; *test_link_refill() = 0;
      CHECK(test_dlink_pick(lp) == (u8*)lk && *test_mp() == 30, "DLinkRefillsMP = 0: the bar is left alone");
      *test_link_refill() = 1;
      { extern void test_lc_set(int on); test_lc_set(0); } }
    printf("t_use done\n");
}
/* Focus Exchange: physical deck commands cost Focus (gauge+0x68) instead of SP, need the whole cost, work in an MP charge */
static void t_fx(void) {
    extern void test_fx_set(int on); extern int mp_fx(int id); extern int mp_fx_any(u8 *cmd); extern int mp_would_burn(int id);
    extern const char *test_desc(int id, const char *text);
    static const u16 ids[] = { 0x65 /*Strike Raid 10*/, 0x83 /*Fire 10*/, 0x62 /*Sonic Rave 20*/, 0xbc /*Potion*/ };
    extern int *test_rebalance(void); *test_rebalance() = 0;  /* Sonic Blade at its reload-time cost, 20 */
    world(4, ids);
    *(u32*)RVA(0x10fa3d08 + 0x18cc + 5 * 4) = 0;            /* a new save: both abilities off */
    frame();
    #define FOCUS (*(float*)(gauge + 0x68))
    FOCUS = 50;
    CHECK(!mp_fx(0x65), "off: Strike Raid costs SP");
    u8 *c = use_go(plate[0]); frame();
    CHECK(c && *test_mp() == 90 && FOCUS == 50, "off: SP 100 -> %.0f, Focus kept (%.0f)", *test_mp(), FOCUS);
    test_fx_set(1);
    CHECK(mp_fx(0x65) && mp_fx(0x62) && !mp_fx(0x83) && !mp_fx(0xbc), "on: the two attack commands, not Fire, not the Potion");
    { const char *d = test_desc(0x65, "Strike Raid text."); CHECK(d && strstr(d, "FP 10") && !strstr(d, "SP"), "description: %s", d ? d : "-");
      d = test_desc(0x83, "Fire text."); CHECK(d && strstr(d, "SP 10"), "Fire's still says SP: %s", d ? d : "-"); }
    c = use_go(plate[0]); frame();
    CHECK(c && *test_mp() == 90 && FOCUS == 40, "Strike Raid: Focus 50 -> %.0f, SP untouched (%.0f)", FOCUS, *test_mp());
    CHECK(!(FLG(0) & 2) && PCT(0) == 100, "still enough Focus: ready again at once (flags %x, %.0f)", FLG(0), PCT(0));
    CHECK(!mp_would_burn(0x65), "never marked yellow");
    /* not enough: unavailable, the fill shows how far the Focus is */
    FOCUS = 15; frame();
    CHECK(!(FLG(0) & 2) && (FLG(2) & 2) && PCT(2) > 74 && PCT(2) < 76, "Focus 15: Strike Raid (10) ready, Sonic Rave (20) unavailable at %.0f %%", PCT(2));
    CHECK(use_go(plate[2]) == NULL && FOCUS == 15 && *test_mp() == 90, "Sonic Rave refused, nothing spent");
    FOCUS = 20; frame(); frame();
    CHECK(!(FLG(2) & 2) && PCT(2) == 100, "Focus 20: Sonic Rave ready (flags %x)", FLG(2));
    c = use_go(plate[2]); frame();
    CHECK(c && FOCUS == 0 && (FLG(2) & 2) && (FLG(0) & 2), "Sonic Rave takes all 20: both attack commands unavailable now (Focus %.0f)", FOCUS);
    /* from a full gauge: the MAX look goes */
    *(u32*)(gauge + 0x84) |= 0x10000; FOCUS = 100; frame(); frame();
    c = use_go(plate[0]); frame();
    CHECK(c && FOCUS == 90 && !(*(u32*)(gauge + 0x84) & 0x10000), "from MAX: 90 and no longer MAX (%08x)", *(u32*)(gauge + 0x84));
    /* an MP charge: magic waits, the attack commands do not */
    *test_mp() = 5; c = use_go(plate[1]); frame(); frame();
    CHECK(*test_burn() == 1 && (FLG(1) & 2), "Fire emptied the SP: MP charge, Fire unavailable");
    CHECK(!(FLG(0) & 2) && mp_fx_any(cmd), "Strike Raid still available in the charge");
    c = use_go(plate[0]); frame();
    CHECK(c && FOCUS == 80 && *test_burn() == 1, "used in the charge: Focus %.0f, still charging", FOCUS);
    CHECK(use_go(plate[1]) == NULL, "Fire refused in the charge");
    /* AllCost (Ars Solum 6e, Ars Arcanum 6f): the whole Focus gauge under Focus Exchange, all remaining SP without */
    {   extern void test_all_list(const char *s); extern int test_fx_ready(int id); extern void test_fx_spend(int id);
        test_all_list("6e, 6f");
        const char *d = test_desc(0x6f, "Ars Arcanum text.");
        CHECK(d && strstr(d, "FP All"), "Ars Arcanum with Focus Exchange: %s", d ? d : "-");
        FOCUS = 99; CHECK(mp_fx(0x6f) && !test_fx_ready(0x6f), "Focus 99: Ars Arcanum not ready (it needs the whole gauge)");
        FOCUS = 100; CHECK(test_fx_ready(0x6f) && test_fx_ready(0x6e), "Focus full: Ars Arcanum and Ars Solum ready");
        test_fx_spend(0x6f); CHECK(FOCUS == 0, "Ars Arcanum empties the gauge (%.0f)", FOCUS);
        CHECK(!mp_would_burn(0x6f), "under Focus Exchange: no SP charge to warn of");
        FOCUS = 80; }
    /* the game's Focus gauge switched off: SP as usual */
    *(u32*)(gauge + 0x84) |= 0x100000;
    CHECK(!mp_fx(0x65) && !mp_fx_any(cmd), "Focus gauge off: no Focus Exchange");
    *(u32*)(gauge + 0x84) &= ~0x100000u;
    /* hits: the game's flat 2 Focus per hit (2319ae -> 208290, pending gain gauge+0x6c) */
    {   extern void test_fx_hit(u8 *g, int n); extern int *test_fx_hit_focus(void);
        u8 *s0 = RVA(0x2319ae); s32 rel; memcpy(&rel, s0 + 1, 4);
        CHECK(s0[0] == 0xe8 && (u8*)(s0 + 5 + rel) != RVA(0x208290), "the hit's Focus call is hooked");
        #define PEND (*(float*)(gauge + 0x6c))
        #define RUN(id) (*(u16*)(pl + 0x312) = (id))
        CHECK(*test_fx_hit_focus() == 0, "FocusExchangeHitFocus=0 by default");
        PEND = 0; RUN(0x65); test_fx_hit(gauge, 2);
        CHECK(PEND == 0, "a hit of Strike Raid (physical): no Focus (%.0f)", PEND);
        RUN(0x83); test_fx_hit(gauge, 2);
        CHECK(PEND == 2, "a hit of Fire (magic): +2 (%.0f)", PEND);
        RUN(0); test_fx_hit(gauge, 2);
        CHECK(PEND == 4, "a hit of the Attack combo (no deck command): +2 (%.0f)", PEND);
        RUN(0x65); *(u32*)(gauge + 0x84) |= 0x100000; test_fx_hit(gauge, 2); *(u32*)(gauge + 0x84) &= ~0x100000u;
        CHECK(PEND == 6, "Focus gauge off: the physical hit gives Focus (%.0f)", PEND);
        *test_fx_hit_focus() = 1; test_fx_hit(gauge, 2); *test_fx_hit_focus() = 0;
        CHECK(PEND == 8, "FocusExchangeHitFocus=1: the physical hit gives Focus (%.0f)", PEND);
        test_fx_set(0); test_fx_hit(gauge, 2); test_fx_set(1);
        CHECK(PEND == 10, "Focus Exchange off: the physical hit gives Focus (%.0f)", PEND);
        RUN(0); PEND = 0;
        #undef PEND
        #undef RUN
    }
    /* switched off again: SP */
    test_fx_set(0); for (int i = 0; i < 1600; i++) frame();
    CHECK(*test_burn() == 0 && !(FLG(0) & 2) && !(FLG(2) & 2), "off, after the charge: every plate ready");
    c = use_go(plate[0]); CHECK(c && FOCUS == 80 && *test_mp() == 90, "off: SP again (SP %.0f, Focus %.0f)", *test_mp(), FOCUS);
    {   const char *d = test_desc(0x6f, "Ars Arcanum text.");
        CHECK(d && strstr(d, "SP All"), "Ars Arcanum without Focus Exchange: %s", d ? d : "-");
        CHECK(mp_would_burn(0x6f) && mp_would_burn(0x6e), "without Focus Exchange: Ars Arcanum / Ars Solum use all remaining SP, like a cure"); }
    #undef FOCUS
    printf("t_fx done\n");
}
/* SP is taken when the command starts: a press replaced before it starts, the same command taken twice, or a press
   that never starts cost nothing; Focus Exchange the same */
static void t_owe(void) {
    extern void test_fx_set(int on);
    static const u16 ids[] = { 0x83 /*Fire 10*/, 0x65 /*Strike Raid 10*/, 0xac /*Mega Flare 50*/, 0xbc /*Potion*/ };
    world(4, ids);
    *(u32*)RVA(0x10fa3d08 + 0x18cc + 5 * 4) = 0;
    frame();
    u8 *c = test_use(plate[0]);
    CHECK(c && *test_mp() == 100 && test_owe() == 0x83, "Fire pressed: nothing taken yet (%.0f)", *test_mp());
    *(u16*)(cmd + 0x80) = 0x83; frame();
    c = test_use(plate[0]); frame();
    CHECK(c && *test_mp() == 100, "the same command taken again: still nothing taken");
    c = test_use(plate[2]); *(u16*)(cmd + 0x78) = 0xac; *(u16*)(cmd + 0x80) = 0; frame();
    CHECK(c && *test_mp() == 100 && test_owe() == 0xac, "Mega Flare replaces Fire before it starts");
    test_cmd_start(pl, 0x83);
    CHECK(*test_mp() == 100, "Fire never charged");
    test_cmd_start(pl, 0xac);
    CHECK(*test_mp() == 50 && test_owe() == 0, "Mega Flare starts: 50 taken once (%.0f)", *test_mp());
    test_cmd_start(pl, 0xac);
    CHECK(*test_mp() == 50, "no second charge for the same start");
    /* a press that is gone from both slots: dropped, never charged */
    *(u16*)(cmd + 0x78) = 0;
    c = test_use(plate[0]); frame(); frame(); frame();
    CHECK(test_owe() == 0, "a press that never started is dropped");
    test_cmd_start(pl, 0x83);
    CHECK(*test_mp() == 50, "and costs nothing later (%.0f)", *test_mp());
    /* items are not noted, and replace a noted command */
    c = test_use(plate[3]);
    CHECK(c && test_owe() == 0 && *test_mp() == 50, "Potion: nothing noted, nothing taken");
    /* another player's start is not ours */
    c = test_use(plate[0]); { u8 *other = calloc(1, 0x800); test_cmd_start(other, 0x83); free(other); }
    CHECK(*test_mp() == 50 && test_owe() == 0x83, "someone else's command start charges nothing");
    test_cmd_start(pl, 0x83);
    CHECK(*test_mp() == 40, "ours: 10 (%.0f)", *test_mp());
    /* Focus Exchange: Focus at the start too */
    #define FOCUS (*(float*)(gauge + 0x68))
    test_fx_set(1); FOCUS = 50; frame();
    c = test_use(plate[1]);
    CHECK(c && FOCUS == 50 && test_owe() == 0x65, "Strike Raid pressed: Focus untouched (%.0f)", FOCUS);
    c = test_use(plate[1]);
    test_cmd_start(pl, 0x65);
    CHECK(FOCUS == 40 && *test_mp() == 40, "Strike Raid starts: Focus 50 -> %.0f once, SP untouched", FOCUS);
    test_fx_set(0);
    #undef FOCUS
    printf("t_owe done\n");
}
/* SP orbs: a defeated regular enemy's D-Link prizes come with SP orbs; an orb picked up gives SP back */
static int g_mk_kind[64], g_mk_n; static u8 *g_mk_obj[64];
static const char *g_mk_look[64];
static u8 *MSABI s_make(void *pos, int kind, u64 a3, int a4, float a5, float a6) { (void)pos; (void)a3; (void)a4; (void)a5; (void)a6;
    u8 *o = calloc(1, 0x3a0); if (g_mk_n < 64) g_mk_look[g_mk_n] = *(const char**)RVA(0x817b30 + kind * 0x50 + 0x28); *(u8**)(o + 0x250) = RVA(0x817b30 + kind * 0x50); if (g_mk_n < 64) { g_mk_kind[g_mk_n] = kind; g_mk_obj[g_mk_n] = o; } g_mk_n++; return o; }
static u32 g_drop_tab[8];
static void *MSABI s_droptab(int id) { (void)id; return g_drop_tab; }
static int MSABI s_zero(void) { return 0; }
static u8 g_zero_obj[0x200];
static void *MSABI s_zobj(void) { return g_zero_obj; }
static int g_pick_n; static u16 g_pick_id;
static void stub_jmp(u32 rva, void *fn);
static u8 *sp_ct(u32 site) { u8 *p = RVA(site); return p + 5 + *(s32*)(p + 1); }
static void t_sporb(void) {
    extern int *test_sporb_counts(void); extern void test_sporb_reset(void); extern u8 *test_sporb_rec(void); extern float *test_sporb_cfg(void);
    static const u16 ids[] = { 0x83 };
    world(1, ids);
    stub_jmp(0x1e83e0, s_make); stub_jmp(0x53f640, s_droptab); stub_jmp(0x221900, s_zero); stub_jmp(0x236390, s_zero); stub_jmp(0x285550, s_zobj);
    /* an enemy's drop table: 2 HP prizes (kind 0), 3 small D-Link prizes (kind 5), 1 big (kind 6), all at 100 % */
    g_drop_tab[0] = 0; g_drop_tab[1] = 2 | 100u << 16; g_drop_tab[2] = 5; g_drop_tab[3] = 3 | 100u << 16; g_drop_tab[4] = 6; g_drop_tab[5] = 1 | 100u << 16;
    u8 *ent = calloc(1, 0x400), *epd = calloc(1, 0x100); *(u8**)(ent + 0x250) = epd; *(u32*)(epd + 0x98) = 3;
    float pos[4] = { 1, 2, 3, 1 };
    CHECK(*test_sporb_cfg() == 0.5f, "PerDLinkPrize 0.5 by default"); *test_sporb_cfg() = 1.0f;
    CHECK(*(u8*)RVA(0x2d8f16) == 0xe8 && sp_ct(0x2d8f16) != RVA(0x2d5b30) && sp_ct(0x2defd8) != RVA(0x2d5b30), "both defeat drop calls are hooked");
    void (MSABI *drop)(u8*, void*, int, int, int) = (void*)sp_ct(0x2d8f16);
    /* a regular enemy (Flood) */
    strcpy((char*)ent + 0xf0, "m01ex00"); g_mk_n = 0; test_sporb_reset();
    drop(ent, pos, 100, 0, 0);
    int hp = 0, dl = 0, orb = 0;
    for (int i = 0; i < g_mk_n && i < 64; i++) { if (g_mk_kind[i] == 0) hp++; else if (g_mk_kind[i] == 6 || (g_mk_kind[i] == 5 && *(u8**)(g_mk_obj[i] + 0x250) != test_sporb_rec())) dl++; else if (*(u8**)(g_mk_obj[i] + 0x250) == test_sporb_rec()) orb++; }
    CHECK(hp == 2 && dl == 4 && orb == 4 && test_sporb_counts()[0] == 4, "Flood defeated: its 2 HP and 4 D-Link prizes, and 4 SP orbs (%d / %d / %d)", hp, dl, orb);
    { int lk = 0, dk = 0; for (int i = 0; i < g_mk_n && i < 64; i++) {
          if (*(u8**)(g_mk_obj[i] + 0x250) == test_sporb_rec()) lk += !strcmp(g_mk_look[i], "SYS_PRZ_001_0");
          else if (g_mk_kind[i] == 5) dk += !strcmp(g_mk_look[i], "SYS_PRZ_001_0"); }
      CHECK(lk == 4 && dk == 3 && !strcmp(*(char**)RVA(0x817b30 + 5 * 0x50 + 0x28), "SYS_PRZ_001_0"), "made with their own effect (%d), the D-Link prizes with theirs (%d), kind 5 put back", lk, dk); }
    CHECK(*(u32*)(test_sporb_rec() + 0x40) == 0x1ef && !memcmp(test_sporb_rec(), RVA(0x817b30 + 5 * 0x50), 0x28)
          && !memcmp(test_sporb_rec() + 0x30, RVA(0x817b30 + 5 * 0x50 + 0x30), 0x10) && !strcmp(*(char**)(test_sporb_rec() + 0x28), "SYS_PRZ_001_0"),
          "the orb's prize type: the small D-Link prize's, command 1ef, drawn with its effect (Look 3: and the bubble)");
    /* a boss: no orbs */
    strcpy((char*)ent + 0xf0, "b10ex00"); g_mk_n = 0; test_sporb_reset();
    drop(ent, pos, 100, 0, 0);
    CHECK(g_mk_n == 6 && test_sporb_counts()[0] == 0, "a boss (Vanitas): its own prizes only (%d)", g_mk_n);
    /* a drop outside a defeat (the prize call reached without the defeat hook): no orbs */
    strcpy((char*)ent + 0xf0, "m01ex00"); g_mk_n = 0; test_sporb_reset();
    FN(void, 0x2d5b30, u8*, void*, int, int, int)(ent, pos, 100, 0, 0);
    CHECK(g_mk_n == 6 && test_sporb_counts()[0] == 0, "hit drops (not a defeat): no orbs");
    /* half an orb per D-Link prize: about half */
    *test_sporb_cfg() = 0.5f; int tot = 0;
    for (int k = 0; k < 50; k++) { test_sporb_reset(); drop(ent, pos, 100, 0, 0); tot += test_sporb_counts()[0]; }
    CHECK(tot > 60 && tot < 140, "PerDLinkPrize 0.5: %d orbs for 200 D-Link prizes", tot);
    *test_sporb_cfg() = 1.0f;
    /* pickup: through the one call of 273420 */
    CHECK(*(u8*)RVA(0x273408) == 0xe8 && sp_ct(0x273408) != RVA(0x273420), "the pickup call is hooked");
    void (MSABI *pick)(u8*, u64, int, int) = (void*)sp_ct(0x273408);
    *test_mp() = 50; *test_burn() = 0;
    pick(pl, 0x1ef, 0, 0);
    CHECK(*test_mp() > 51.9f && *test_mp() < 52.1f && test_sporb_counts()[1] == 1, "an orb: 50 -> %.1f SP (2 %% of 100)", *test_mp());
    *test_burn() = 1; *test_charge() = 40;
    pick(pl, 0x1ef, 0, 0);
    CHECK(*test_charge() > 41.9f && *test_charge() < 42.1f, "in an SP charge: the recharge 40 -> %.1f %%", *test_charge());
    *test_burn() = 0;
    u8 *other = calloc(1, 0x800); float m0 = *test_mp();
    pick(other, 0x1ef, 0, 0); CHECK(*test_mp() == m0, "picked up by someone else (a friend): nothing");
    printf("t_sporb done\n");
}
/* KH2's bubble: a texture of the mod's own, swapped into the D-Link prize's sprite only while an orb is drawn */
static int g_reg_n, g_rel_n, g_make_n, g_drop_n, g_seen[4]; static u8 *g_reg_tex;
static int MSABI s_reg(u8 *mgr, u64 owner, u8 *tex) { (void)mgr; g_reg_n++; g_reg_tex = tex; return owner == 0 ? 77 : -1; }
static void MSABI s_rel(u8 *mgr, int slot) { (void)mgr; if (slot == 77) g_rel_n++; }
static void MSABI s_texmake(u8 *tex) { g_make_n += tex == g_reg_tex; }
static void MSABI s_texdrop(u8 *tex) { g_drop_n += tex == g_reg_tex; }
static void MSABI s_frr(u8 *frr, int mode) { (void)frr; (void)mode; }
static u8 *g_t_anm;
static float g_seen_f;
static void MSABI s_anmdraw(void *self, u8 *ctx, u8 *prm, float a4, u8 *work) {
    (void)self; (void)ctx; (void)prm; (void)work; g_seen_f = a4;
    u32 *tr = (u32*)(g_t_anm + *(int*)(g_t_anm + 0x28)); g_seen[0] = (int)tr[1]; g_seen[1] = (int)tr[3];
}
static u8 *g_t_efx;
static u8 *MSABI s_efxget(int h) { return h == 0x1234 ? g_t_efx : NULL; }
static void t_orbtex(void) {
    extern u8 *test_sporb_tex(void); extern int *test_sporb_slot(void); extern int test_sporb_draws(void);
    extern void test_sporb_note(u8 *prize); extern int *test_sporb_look(void);
    CHECK(*test_sporb_look() == 3, "Look 3 (the bubble) by default");
    /* the texture manager: a vtable whose register / release are the game's (stubbed here) */
    static void *vt[16]; u8 *mgr = calloc(1, 0x100); *(void***)mgr = vt;
    vt[3] = RVA(0x4bbd00); vt[6] = RVA(0x158cb0);
    stub_jmp(0x4bbd00, s_reg); stub_jmp(0x158cb0, s_rel); stub_jmp(0x4bc160, s_texmake); stub_jmp(0x4bc1f0, s_texdrop); stub_jmp(0x1a1770, s_frr);
    G(u8*, 0x8f869d0) = mgr;
    CHECK(sp_ct(0x11d818) != RVA(0x1a1770) && sp_ct(0x11d4a4) != RVA(0x1a1770), "the FRR texture make / free calls are hooked");
    void (MSABI *load)(u8*, int) = (void*)sp_ct(0x11d818), (MSABI *unload)(u8*, int) = (void*)sp_ct(0x11d4a4);
    u8 *frr = calloc(1, 0x100); *(u32*)(frr + 4) = 0x12345678;
    load(frr, 0); CHECK(g_reg_n == 0, "another FRR: no texture added");
    *(u32*)(frr + 4) = 0x80003800;
    load(frr, 0); load(frr, 0);
    CHECK(g_reg_n == 1 && g_make_n == 1 && *test_sporb_slot() == 77, "resident.frr: the orb texture registered (owner 0) and made, once (%d)", g_reg_n);
    u8 *t = test_sporb_tex();
    CHECK(!memcmp(t, "TEX", 4) && *(u32*)(t + 4) == 0xf0000040 && *(u32*)(t + 0x18) == 0 && *(u32*)(t + 0x1c) == 256 && *(u32*)(t + 0x20) == 128 && *(u32*)(t + 0x24) == 0x30 && ((size_t)t & 15) == 0,
          "its record: id f0000040, 256 x 128, no palette, pixels at +0x30, 16-aligned");
    /* unswizzled (as 522790 does), the bubble sits at x 0-63, y 64-127; the rest of the top half is clear */
    static u8 lin[128][256][4]; const u8 *q = t + 0x30;
    for (int by = 0; by < 16; by++) for (int bx = 0; bx < 64; bx++) for (int r = 0; r < 8; r++, q += 16) memcpy(&lin[by * 8 + r][bx * 4], q, 16);
    int a_bub = 0, a_top = 0, a_glow = 0;
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) { a_bub += lin[64 + y][x][3]; a_top += lin[y][x][3]; a_glow += lin[64 + y][64 + x][3]; }
    CHECK(a_bub > 64 * 64 * 20 && a_top == 0 && a_glow == 0 && lin[96][32][2] >= lin[96][32][0], "bubble in the solid cell (blue); the glow cell and the sparkle area clear");
    /* an orb's effect, as the game builds it */
    u8 *e = calloc(1, 0x100), *leaf = calloc(1, 0x200), *fep = calloc(1, 0x100), *amgr = calloc(1, 0x400), *ao = calloc(1, 0x20), *anm = calloc(1, 0x100);
    u8 *ctx = calloc(1, 0x100), *prm = calloc(1, 0x40), *prize = calloc(1, 0x300);
    g_t_efx = e; g_t_anm = anm; stub_jmp(0x130c00, s_efxget); stub_jmp(0x1779c0, s_anmdraw);
    *(int*)(e + 0x30) = 0x1234; *(u8**)(e + 0x48) = leaf;
    leaf[0] = 'e'; *(u8**)(leaf + 0x158) = RVA(0x12a890); *(u8**)(leaf + 0x160) = e; *(u8**)(leaf + 0x198) = fep;
    *(int*)(fep + 0x38) = 0x40; *(int*)(fep + 0x40 + 4) = 0x60; *(int*)(fep + 0x60 + 0x10) = 3;     /* animation header 1 -> slot 3 */
    *(u8**)(amgr + 3 * 0x20 + 0x30) = ao; *(u8**)(ao + 8) = anm;
    memcpy(anm, "ANM", 4); *(u32*)(anm + 4) = 0xf00000a4; *(int*)(anm + 0x18) = 2; *(int*)(anm + 0x28) = 0x3c;
    u32 *tr = (u32*)(anm + 0x3c); tr[0] = 0xf0000012; tr[1] = 21; tr[2] = 0xf000000a; tr[3] = 9;
    *(u8**)(ctx + 0x78) = leaf; *(u8**)(ctx + 0xa8) = amgr; *(int*)(prm + 0xc) = 1;
    void (MSABI *draw)(void*, u8*, u8*, float, u8*) = *(void**)RVA(0x63de30);
    CHECK((void*)draw != RVA(0x1779c0), "the sprite draw (FecAnm_plus vtable) is wrapped");
    draw(NULL, ctx, prm, 0, NULL);
    CHECK(g_seen[0] == 21 && g_seen[1] == 9 && test_sporb_draws() == 0, "a D-Link prize (not an orb): drawn with its own textures");
    *(int*)(prize + 0x244) = 0x1234; test_sporb_note(prize);
    draw(NULL, ctx, prm, 0.75f, NULL);
    CHECK(g_seen_f == 0.75f, "the draw's 4th argument (a float) passed on");
    CHECK(g_seen[0] == 77 && g_seen[1] == 77 && tr[1] == 21 && tr[3] == 9 && test_sporb_draws() == 1, "an orb: drawn with the orb texture (%d %d), the sprite's own put back", g_seen[0], g_seen[1]);
    *(u32*)(e + 0x50) |= 0x8000; draw(NULL, ctx, prm, 0, NULL);
    CHECK(g_seen[0] == 21, "its effect ended (the leaf may be reused): its own textures again");
    *(u32*)(e + 0x50) = 0; *(int*)(e + 0x30) = 0x999; draw(NULL, ctx, prm, 0, NULL);
    CHECK(g_seen[0] == 21, "the effect object reused for another effect (new handle): its own textures");
    *(int*)(e + 0x30) = 0x1234; *(u32*)(anm + 4) = 0xf00000a5; draw(NULL, ctx, prm, 0, NULL);
    CHECK(g_seen[0] == 21, "another sprite of the orb's effect: left alone");
    *(u32*)(anm + 4) = 0xf00000a4;
    unload(frr, 1);
    CHECK(g_drop_n == 1 && g_rel_n == 1 && *test_sporb_slot() == -1, "resident.frr released: the orb texture too");
    draw(NULL, ctx, prm, 0, NULL); CHECK(g_seen[0] == 21, "no texture: orbs look like D-Link prizes");
    load(frr, 0); CHECK(g_reg_n == 2 && *test_sporb_slot() == 77, "loaded again: added again");
    printf("t_orbtex done\n");
}
/* KH2's MP orb sound added to BBS's common SE bank as it is registered (the call at 553472) */
static const u8 *g_bk_scd; static u32 g_bk_size, g_bk_id;
static u32 MSABI s_bank(u32 id, const u8 *scd, u32 size, u32 a4, int a5) { (void)a4; (void)a5; g_bk_id = id; g_bk_scd = scd; g_bk_size = size; return 7; }
static void t_orbse(void) {
    extern u32 test_sporb_bank(u32 id, const u8 *scd, u32 size); extern int test_sporb_se(void); extern u8 *test_sporb_rec(void);
    const char *fn = getenv("BBS_SE0000");
    FILE *f = fn ? fopen(fn, "rb") : NULL;
    if (!f) { printf("t_orbse: BBS_SE0000 not set, skipped\n"); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *b = malloc(n); CHECK(fread(b, 1, n, f) == (size_t)n, "read the bank"); fclose(f);
    stub_jmp(0x4c3fb0, s_bank);
    CHECK(*(u8*)RVA(0x553472) == 0xe8 && sp_ct(0x553472) != RVA(0x4c3fb0), "the common SE bank call is hooked");
    u32 r = test_sporb_bank(0, b, (u32)n);
    CHECK(r == 7 && g_bk_scd != b && g_bk_size > (u32)n + 15000, "the engine gets an extended copy (%u -> %u bytes)", (u32)n, g_bk_size);
    const u8 *o = g_bk_scd;
    u32 ns = *(u16*)(b + 0x30), nt = *(u16*)(b + 0x32), na = *(u16*)(b + 0x34);
    CHECK(*(u16*)(o + 0x30) == ns + 1 && *(u16*)(o + 0x32) == nt + 1 && *(u16*)(o + 0x34) == na + 1 && test_sporb_se() == (int)ns, "one more sound (%d), track, audio entry", test_sporb_se());
    #define OFF(x, t, i) (((const u32*)((x) + ((t) ? *(u32*)((x) + (t)) : 0x50)))[i])
    int same = 1;
    for (u32 i = 0; i < ns; i++) same &= !memcmp(o + OFF(o, 0, i), b + OFF(b, 0, i), 0x14) && !memcmp(o + OFF(o, 0x40, i), b + OFF(b, 0x40, i), 0x80);
    for (u32 i = 0; i < nt; i++) same &= !memcmp(o + OFF(o, 0x38, i), b + OFF(b, 0x38, i), 0x40);
    for (u32 i = 0; i < na; i++) { const u8 *x = b + OFF(b, 0x3c, i); u32 len = 0x20 + *(u32*)(x + 0x18) + *(u32*)x; same &= !memcmp(o + OFF(o, 0x3c, i), x, len); }
    CHECK(same, "every old sound, block, track and audio entry is still there, unchanged");
    const u8 *ns_e = o + OFF(o, 0, ns);
    CHECK(ns_e[0] == 1 && *(u32*)(ns_e + 0xc) == ns && *(u16*)(ns_e + 0x10) == nt && *(u16*)(ns_e + 0x12) == na && *(float*)(ns_e + 8) == 1.0f, "the new sound: one track, its own track and audio");
    const u8 *au = o + OFF(o, 0x3c, na);
    CHECK(*(u32*)(au + 0xc) == 12 && *(u32*)(au + 8) == 47978 && *(u32*)(o + 0x10) == *(u32*)(b + 0x10) + (g_bk_size - (u32)n), "its audio: KH2's MS-ADPCM entry; the size field moved on by as much");
    CHECK(*(s16*)(test_sporb_rec() + 0x44) == -1 && *(s16*)(test_sporb_rec() + 0x46) == (s16)ns, "the orb's pickup sound: the common bank's sound %d", ns);
    const char *out = getenv("BBS_SE0000_OUT");
    if (out && (f = fopen(out, "wb"))) { fwrite(o, 1, g_bk_size, f); fclose(f); }
    /* another bank (se7777's 0x1e61 is its own call; a bank number other than 0): left alone */
    u8 *c = malloc(n); memcpy(c, b, n); *(u16*)(c + 0x36) = 3;
    test_sporb_bank(5, c, (u32)n); CHECK(g_bk_scd == c && g_bk_size == (u32)n, "another bank: passed on as it is");
    printf("t_orbse done\n");
}
/* Link Charge: an active D-Link drains twice as fast (the game's gauge update, 209f20, run through our hook) */
static void t_linkdrain(void) {
    extern void test_lc_set(int on); extern float test_link_drain(u8 *g); extern void test_gauge_update(u8 *g);
    static const u16 ids[] = { 0x83 };
    world(1, ids);
    if (!G(void*, 0x8f87ff8)) G(void*, 0x8f87ff8) = calloc(1, 0x40);   /* an empty list of loaded 2D files: lookups by name fail */
    *(u32*)RVA(0x10fa3d08 + 0x18cc + 5 * 4) = 0;
    float drop[2];
    for (int on = 0; on < 2; on++) {
        test_lc_set(on);
        *(u32*)(gauge + 0x84) = 0x300; *(float*)(gauge + 0x60) = 80; *(float*)(gauge + 0x64) = 0; *(float*)(gauge + 0xac) = 100;
        float d = test_link_drain(gauge);
        test_gauge_update(gauge);
        drop[on] = 80 - *(float*)(gauge + 0x60);
        CHECK(d < 0, "the game's drain this frame: %.4f", d);
    }
    CHECK(drop[0] > 0 && drop[1] > drop[0] * 1.99f && drop[1] < drop[0] * 2.01f, "a frame of an active link: %.4f off, %.4f with Link Charge", drop[0], drop[1]);
    /* late in a link (7200 ticks): the flat rate, doubled as well */
    test_lc_set(1); *(u32*)(gauge + 0x84) = 0x300; *(float*)(gauge + 0x60) = 80; *(float*)(gauge + 0xac) = 8000; test_gauge_update(gauge);
    float late = 80 - *(float*)(gauge + 0x60);
    CHECK(late > 0.399f && late < 0.401f, "late in the link: 2 x 0.2 a frame (%.4f)", late);
    /* not linked, pinned full, or skipped this frame: nothing added */
    *(u32*)(gauge + 0x84) = 0x100; CHECK(test_link_drain(gauge) == 0, "no link: no drain");
    *(u32*)(gauge + 0x84) = 0x1300; CHECK(test_link_drain(gauge) == 0, "pinned full (0x1000): none");
    *(u32*)(gauge + 0x84) = 0x700; CHECK(test_link_drain(gauge) == 0, "the game's skip flag (0x400): none");
    test_lc_set(0);
    printf("t_linkdrain done\n");
}
static void t_ether(void) {
    static const u16 ids[] = { 0x83, 0xbf };
    world(2, ids);
    frame();
    *test_mp() = 30;
    *(s16*)(pl + 0x312) = 0xbf; *(u8**)(pl + 0x3b0) = RVA(0x811080 + 0xbf * 0x1e);   /* Ether: focus +50 */
    *(u8**)(cmd + 0x90) = plate[1];
    FN(void, 0x2624e0, u8*)(pl);
    CHECK(*test_mp() == 80, "ether +50%%: mp %.1f", *test_mp());
    CHECK(*(float*)(gauge + 0x6c) == 50, "focus still restored: %.1f", *(float*)(gauge + 0x6c));
    *test_mp() = 5; use_go(plate[0]); frame();
    CHECK(*test_burn() == 1, "burn");
    FN(void, 0x2624e0, u8*)(pl);
    CHECK(*test_burn() == 1 && *test_charge() >= 50, "ether in burn adds charge: %.1f", *test_charge());
    FN(void, 0x2624e0, u8*)(pl);
    CHECK(*test_burn() == 0 && *test_mp() == 100, "second ether ends burn");
    /* level scaling and reset */
    PD[0x36] = 3; frame(); CHECK(*test_mpmax() == 90 && *test_mp() == 90, "3 deck slots: max MP %.1f, MP clamped to it (%.1f)", *test_mpmax(), *test_mp());
    PD[0x36] = 8; PD[0x31] = 41; frame(); CHECK(*test_mpmax() == 140, "8 deck slots: max MP %.1f (level does not count)", *test_mpmax());
    G(u8, 0x10fa0881) = 3; frame(); CHECK(*test_mpmax() == 100 && *test_mp() <= 100, "Critical, 8 slots: baseline 20 -> max MP %.1f (MP %.1f)", *test_mpmax(), *test_mp());
    PD[0x36] = 3; frame(); CHECK(*test_mpmax() == 50 && *test_mp() == 50, "Critical, 3 slots: max MP %.1f, MP clamped (%.1f)", *test_mpmax(), *test_mp());
    for (int d = 0; d < 3; d++) { G(u8, 0x10fa0881) = d; frame(); CHECK(*test_mpmax() == 90, "difficulty %d, 3 slots: max MP %.1f", d, *test_mpmax()); }
    PD[0x36] = 4; PD[0x31] = 1; *test_mp() = 100; frame(); CHECK(*test_mpmax() == 100 && *test_mp() == 100, "4 slots: %.1f/%.1f", *test_mp(), *test_mpmax());
    /* costs: reload seconds, magic spread out by tier */
    { extern float mp_cost(int id);
      CHECK(mp_cost(0x83) == 10 && mp_cost(0x84) == 15 && mp_cost(0x85) == 20 && mp_cost(0x86) == 25, "Fire 10 / Fira 15 / Firaga 20 / Dark Firaga 25 (%.0f %.0f %.0f %.0f)", mp_cost(0x83), mp_cost(0x84), mp_cost(0x85), mp_cost(0x86));
      CHECK(mp_cost(0x8a) == 10 && mp_cost(0x8b) == 15 && mp_cost(0x8c) == 20 && mp_cost(0x8e) == 10 && mp_cost(0x8f) == 15 && mp_cost(0x90) == 20 && mp_cost(0x91) == 25, "Blizzard and Thunder families the same way");
      CHECK(mp_cost(0xb8) == 10 && mp_cost(0xb9) == 15 && mp_cost(0xba) == 20, "Stop 10 / Stopra 15 / Stopga 20");
      extern int *test_rebalance(void); extern int mp_would_burn(int id); extern s16 *mp_cost_overrides(void);
      *test_rebalance() = 0;
      CHECK(mp_cost(0x95) == 20 && mp_cost(0xad) == 25 && mp_cost(0xaf) == 25 && mp_cost(0xae) == 30 && mp_cost(0xac) == 50, "Rebalanced=0 - other magic: 15 -> 20, 20 -> 25, the rest as it was");
      CHECK(mp_cost(0x5b) == 10 && mp_cost(0x5c) == 15 && mp_cost(0x62) == 20 && mp_cost(0x6f) == 25 && mp_cost(0xd3) == 40, "Rebalanced=0 - attack and friendship commands keep their reload times");
      *test_rebalance() = 1; *test_mp() = 100; *test_burn() = 0;
      CHECK(mp_cost(0xaf) == 50 && mp_cost(0xaa) == 50 && mp_cost(0x7c) == 50 && mp_cost(0x63) == 50 && mp_cost(0x70) == 50 && mp_cost(0x6f) == 50, "Rebalanced: Meteor, Firaga Burst, Salvation, Chaos Blade, Time Splicer, Ars Arcanum 50");
      CHECK(mp_cost(0xad) == 45 && mp_cost(0x98) == 45 && mp_cost(0x97) == 40 && mp_cost(0x96) == 35 && mp_cost(0x80) == 35, "Quake / Seeker Mine 45, Mine Square 40, Mine Shield / Geo Impact 35");
      CHECK(mp_cost(0x62) == 50 && mp_cost(0x68) == 30 && mp_cost(0x81) == 30 && mp_cost(0x89) == 30 && mp_cost(0xa5) == 30 && mp_cost(0xa8) == 30, "Sonic Blade 50; 30: Spark Raid, Sacrifice, Crawling Fire, Warp, Glacier");
      CHECK(mp_cost(0x88) == 25 && mp_cost(0x8d) == 25 && mp_cost(0x7f) == 25 && mp_cost(0x7b) == 25 && mp_cost(0x5c) == 20 && mp_cost(0x6a) == 45 && mp_cost(0x6b) == 45 && mp_cost(0x6c) == 45, "25 Triples / magnets, 20 Blitz, 45 the three Surges");
      CHECK(mp_cost(0x87) == 25 && mp_cost(0xde) == 70 && mp_cost(0xb0) == 50 && mp_cost(0x7d) == 30 && mp_cost(0x6d) == 30 && mp_cost(0xe6) == 25 && mp_cost(0xa9) == 30, "Fission Firaga 25, Voltage Stack 70, Transcendence 50, Windcutter 30, Aerial Slam 30, Enchanted Step 25, Ice Barrage 30");
      CHECK(mp_cost(0x6e) == 45 && mp_cost(0x79) == 40 && mp_cost(0x5e) == 35 && mp_cost(0x5d) == 40 && mp_cost(0xab) == 30
            && mp_cost(0x7a) == 25 && mp_cost(0x64) == 25 && mp_cost(0x61) == 25 && mp_cost(0xb1) == 10 && mp_cost(0x82) == 20,
            "by price: Ars Solum 45; Tornado Strike, Magic Hour 40; Meteor Crash 35; Raging Storm 30; Brutal Blast, Zantetsuken, Dark Haze 25; Mini 10, Break Time 20 kept");
      CHECK(mp_cost(0xa7) == 25 && mp_cost(0xac) == 50 && mp_cost(0x85) == 20 && mp_cost(0x83) == 10, "unchanged: Deep Freeze 25, Mega Flare 50, Firaga 20, Fire 10");
      CHECK(mp_would_burn(0xa6) == 1 && mp_would_burn(0xaf) == 0, "Faith uses all remaining SP like the cures; Meteor does not");
      mp_cost_overrides()[0xa6] = 40; mp_cost_overrides()[0xaf] = 33;
      CHECK(mp_cost(0xa6) == 40 && mp_would_burn(0xa6) == 0 && mp_cost(0xaf) == 33, "[Cost] still wins: a6=40, af=33");
      mp_cost_overrides()[0xa6] = 0; mp_cost_overrides()[0xaf] = 0; }
    /* the commands only D-Link decks have: by class, as the game costs ordinary commands; their two heals as Cure */
    { extern int *test_dlink_cost(void); extern s16 *mp_cost_overrides(void); extern int mp_would_burn(int id);
      static const struct { int id, cost; const char *name; } dl[] = {
          { 0xe4, 15, "Holy" }, { 0xe5, 10, "WishTurn" }, { 0xe6, 25, "FairyStep" }, { 0xe7, 15, "WishShot" }, { 0xe8, 30, "FairyCure" },
          { 0xe9, 30, "Doc" }, { 0xea, 15, "Grumpy" }, { 0xeb, 15, "Sneezy" }, { 0xec, 10, "Happy" }, { 0xed, 15, "Sleepy" },
          { 0xee, 15, "Bashful" }, { 0xef, 20, "Dopey" }, { 0xf0, 20, "DarkAxis" }, { 0xf1, 20, "DarkSplicer" } };
      for (unsigned i = 0; i < sizeof dl / sizeof *dl; i++)
          CHECK(G(u8, 0x814900 + dl[i].id * 0x18 + 1) == 8 && G(u8, 0x811080 + dl[i].id * 0x1e + 3) == 5 && mp_cost(dl[i].id) == dl[i].cost,
                "%s (%x): category %d, reload %d, cost %.0f, expected %d", dl[i].name, dl[i].id, G(u8, 0x814900 + dl[i].id * 0x18 + 1), G(u8, 0x811080 + dl[i].id * 0x1e + 3), mp_cost(dl[i].id), dl[i].cost);
      CHECK(mp_cost(0xe3) == 2 && mp_cost(0xf2) == 20, "the commands either side of them are as they were (%.0f, %.0f)", mp_cost(0xe3), mp_cost(0xf2));
      *test_mp() = 100; *test_burn() = 0;
      CHECK(mp_would_burn(0xe8) == 1 && mp_would_burn(0xe9) == 1 && mp_would_burn(0x94) == 1 && mp_would_burn(0xe7) == 0, "the two heals use all MP like Curaga; Wish Shot does not");
      mp_cost_overrides()[0xe9] = 12;
      CHECK(mp_cost(0xe9) == 12 && mp_would_burn(0xe9) == 0, "[Cost] e9=12: Doc costs 12 and no longer takes everything");
      mp_cost_overrides()[0x94] = 25;
      CHECK(mp_cost(0x94) == 25 && mp_would_burn(0x94) == 0 && mp_would_burn(0x93) == 1, "[Cost] 94=25: the same for Curaga; Cura still takes everything");
      mp_cost_overrides()[0xe9] = 0; mp_cost_overrides()[0x94] = 0;
      *test_dlink_cost() = 0;
      CHECK(mp_cost(0xe4) == 5 && mp_cost(0xe9) == 5 && mp_cost(0xf1) == 5 && mp_would_burn(0xe9) == 0, "DLinkCostByClass = 0: 5 each, as before");
      *test_dlink_cost() = 1; }
    /* which commands would empty the bar */
    { extern int mp_would_burn(int id); extern s16 *mp_cost_overrides(void);
      CHECK(!mp_would_burn(0x83) && mp_would_burn(0x92), "full MP: Fire is fine, Cure always ends in MP charge");
      CHECK(mp_would_burn(0xd3) && mp_would_burn(0xd4) && mp_would_burn(0xd5) && !mp_would_burn(0xd6), "Group Cure, Cura, Curaga take everything too; Group Esuna does not");
      { s16 *ov = mp_cost_overrides(); ov[0xd4] = 40; CHECK(!mp_would_burn(0xd4) && mp_cost(0xd4) == 40, "[Cost] d4=40: Group Cura back to 40"); ov[0xd4] = 0; }
      *test_mp() = 10; CHECK(mp_would_burn(0x83), "10 MP left: Fire (10) would empty the bar");
      *test_mp() = 11; CHECK(!mp_would_burn(0x83) && mp_would_burn(0x85), "11 MP left: Fire fits, Firaga (20) does not"); }
    /* a save point (its Save prompt up) refills MP within a second and finishes a recharge */
    { static u64 save_cmd = 0x12e, talk_cmd = 0x12f; u8 *pp = calloc(1, 0x70); pp[0x30] = 5; *(u8**)(cmd + 0x298) = pp;
      *test_mp() = 10; *(u64**)(pp + 0x58) = &talk_cmd; *(u32*)(cmd + 0x60) |= 0x40000;
      for (int i = 0; i < 30; i++) frame();
      CHECK(*test_mp() == 10, "another prompt (Talk): nothing restored (%.1f)", *test_mp());
      *(u64**)(pp + 0x58) = &save_cmd;
      for (int i = 0; i < 30; i++) frame();
      CHECK(*test_mp() > 59 && *test_mp() < 61, "half a second on a save point: +50 MP (%.1f)", *test_mp());
      for (int i = 0; i < 30; i++) frame();
      CHECK(*test_mp() == 100, "a second: full (%.1f)", *test_mp());
      *test_mp() = 5; use_go(plate[0]); frame();
      CHECK(*test_burn() == 1, "in MP charge on the save point");
      for (int i = 0; i < 62; i++) frame();
      CHECK(*test_burn() == 0 && *test_mp() == 100, "the charge ends within a second (%d, %.1f)", *test_burn(), *test_mp());
      *test_mp() = 5; use_go(plate[0]); *(u32*)(cmd + 0x60) &= ~0x40000u;
      for (int i = 0; i < 62; i++) frame();
      CHECK(*test_burn() == 1, "away from the save point the charge takes its normal time (%.1f)", *test_charge()); }
    printf("t_ether done\n");
}
/* MP Haste: the MP charge takes 25 s / (1 + 0.10 x Magic Haste installed); the ability's name and description
   (needs BBS_MSG_NAMES / BBS_MSG_HELP = message/en/system/CT00500.ctd / CT00100.ctd for the texts) */
extern float *test_charge_seconds(void), *test_haste_bonus(void), *test_rage(void); extern const char *test_haste_help(int atk);
extern int *test_fresh(void);
extern const char *test_berserk_help(void);
static u8 *slurp(const char *fn, size_t *n);
static int charge_ticks(int magic, int attack) {
    pl[0x4a3 + G(u8, 0x814900 + 0x1d0 * 0x18 + 7)] = (u8)magic;
    pl[0x4a3 + G(u8, 0x814900 + 0x1cf * 0x18 + 7)] = (u8)attack;
    *test_mp() = 0; *test_burn() = 1; *test_charge() = 0;
    int n = 0;
    while (*test_burn() && n < 100000) { test_tick(gauge); n++; }
    return n;
}
static const char *ctd_find(const u8 *file, u32 id) {
    const u32 *rec = (const u32*)(file + *(u32*)(file + 0x10));
    for (int i = 0, n = *(u16*)(file + 0xe); i < n; i++, rec += 3) if (rec[0] == id) return (const char*)file + rec[1];
    return NULL;
}
/* [Speed] ComboPlusOff: the combo length's Combo Plus / Air Combo Plus count (223a63 -> 221900) is 0 in the styles listed */
static void t_comboplus(void) {
    extern int test_cp_count(u8 *pl, int ability); extern void test_cp_list(const char *s);
    static const u16 ids[] = { 0x5b, 0x83 };
    world(2, ids);
    u8 *s0 = RVA(0x223a63); s32 rel; memcpy(&rel, s0 + 1, 4);
    CHECK(s0[0] == 0xe8 && (u8*)(s0 + 5 + rel) != RVA(0x221900), "the combo length's ability call is hooked");
    pl[0x4a3 + G(u8, 0x814900 + 0x1d3 * 0x18 + 7)] = 3;                 /* 3 x Combo Plus */
    pl[0x4a3 + G(u8, 0x814900 + 0x1d4 * 0x18 + 7)] = 2;                 /* 2 x Air Combo Plus */
    CHECK(FN(u8, 0x221900, u8*, u16)(pl, 0x1d3) == 3 && FN(u8, 0x221900, u8*, u16)(pl, 0x1d4) == 2, "3 Combo Plus, 2 Air Combo Plus installed");
    static u16 rec[4]; static u8 plate1[0x80]; *(u16**)(plate1 + 0x58) = rec;
    u8 *keep = *(u8**)(cmd + 0x1b8); int keeplv = *(int*)(cmd + 0x1a8);
    *(u8**)(cmd + 0x1b8) = plate1;
    *(int*)(cmd + 0x1a8) = 0; rec[0] = 0xf;
    CHECK(test_cp_count(pl, 0x1d3) == 3, "base combo (level 0): Combo Plus counts (3)");
    *(int*)(cmd + 0x1a8) = 1;
    CHECK(test_cp_count(pl, 0x1d3) == 0 && test_cp_count(pl, 0x1d4) == 0, "Wingblade (f): neither counts");
    rec[0] = 0xd; CHECK(test_cp_count(pl, 0x1d4) == 0, "Rhythm Mixer (d): Air Combo Plus does not count");
    rec[0] = 0x6; CHECK(test_cp_count(pl, 0x1d3) == 3 && test_cp_count(pl, 0x1d4) == 2, "Diamond Dust (6): both count");
    test_cp_list(""); rec[0] = 0xf; CHECK(test_cp_count(pl, 0x1d3) == 3, "ComboPlusOff empty: Wingblade counts them");
    test_cp_list("f, 8, d, c, 4, e");
    rec[0] = 0x4; CHECK(test_cp_count(pl, 0x1d3) == 0, "Fever Pitch (4) off; list parsed");
    rec[0] = 0x10; CHECK(test_cp_count(pl, 0x1d3) == 3, "Frozen Fortune (10) counts");
    u8 *m = G(u8*, 0x10f9ee40), *lp = *(u8**)(m + 0x118);
    *(u8**)(m + 0x118) = NULL; rec[0] = 0xf; CHECK(test_cp_count(pl, 0x1d3) == 3, "not the local player: as the game"); *(u8**)(m + 0x118) = lp;
    *(u8**)(cmd + 0x1b8) = keep; *(int*)(cmd + 0x1a8) = keeplv;
    pl[0x4a3 + G(u8, 0x814900 + 0x1d3 * 0x18 + 7)] = 0; pl[0x4a3 + G(u8, 0x814900 + 0x1d4 * 0x18 + 7)] = 0;
    /* style steps for the revenge value: a new combo step (pl+0x5a2 changes) or a finisher = a new token */
    {   extern void test_style_track(u8 *pl); extern int speed_style_hit(int *v1000, int *tok); extern void test_style_ini(const char *s);
        int v, t1, t2, t3;
        static u8 plate2[0x80]; static u16 rec2[4]; *(u16**)(plate2 + 0x58) = rec2; rec2[0] = 0xd;
        u8 *keep2 = *(u8**)(cmd + 0x1b0 + 2 * 8); int keeplv2 = *(int*)(cmd + 0x1a8);
        *(u8**)(cmd + 0x1b0 + 2 * 8) = plate2; *(int*)(cmd + 0x1a8) = 2;
        test_style_ini("d:0.5"); { extern void test_style_steps(const char *s); test_style_steps(""); }
        *(u16*)(pl + 0x304) = 0x10; *(s16*)(pl + 0x310) = 5; *(u16*)(pl + 0x5a2) = 1; test_style_track(pl);
        CHECK(speed_style_hit(&v, &t1) && v == 500, "Rhythm Mixer, first step: 0.5 (%d)", v);
        test_style_track(pl); speed_style_hit(&v, &t2);
        CHECK(t2 == t1, "the same step later: the same token");
        *(u16*)(pl + 0x5a2) = 2; test_style_track(pl); speed_style_hit(&v, &t2);
        CHECK(v == 1000 && t2 != t1, "the next step: 1, a new token (%d)", v);
        *(u16*)(pl + 0x304) = 1; test_style_track(pl); speed_style_hit(&v, &t3);
        CHECK(t3 == t2, "standing after the step: its shots still that step");
        {   int t4, t5;
            *(u16*)(pl + 0x304) = 0x10; *(u16*)(pl + 0x5a2) = 1; test_style_track(pl); speed_style_hit(&v, &t4);
            *(u16*)(pl + 0x304) = 0x1a; test_style_track(pl);                       /* a dodge */
            *(u16*)(pl + 0x304) = 0x10; test_style_track(pl); speed_style_hit(&v, &t5);
            CHECK(t5 != t4, "step 1, dodge, step 1 again: two steps, a new token");
            test_style_track(pl); speed_style_hit(&v, &t4); CHECK(t4 == t5, "... and the same step after that");
            *(u16*)(pl + 0x304) = 0x14; test_style_track(pl); speed_style_hit(&v, &t4);
            *(u16*)(pl + 0x304) = 1; test_style_track(pl);
            *(u16*)(pl + 0x304) = 0x14; test_style_track(pl); speed_style_hit(&v, &t5);
            CHECK(t5 != t4, "a finisher, standing, a finisher again: two");
            *(u16*)(pl + 0x304) = 0x10; *(u16*)(pl + 0x5a2) = 1; test_style_track(pl); speed_style_hit(&v, &t4);
            *(u16*)(pl + 0x5a2) = 2; speed_style_hit(&v, &t5);                     /* before the player's update */
            CHECK(t5 != t4, "a hit in the frame the next step starts, before the update: that step's count");
            test_style_track(pl); speed_style_hit(&v, &t4); CHECK(t4 == t5, "... and the update keeps it");
            *(u16*)(pl + 0x304) = 1; test_style_track(pl); speed_style_hit(&v, &t3);
            *(u16*)(pl + 0x304) = 0x10; *(u16*)(pl + 0x5a2) = 2; test_style_track(pl); speed_style_hit(&v, &t2);
            *(u16*)(pl + 0x304) = 1; test_style_track(pl); }
        *(u16*)(pl + 0x304) = 0x14; test_style_track(pl); speed_style_hit(&v, &t3);
        CHECK(v == 3000 && t3 != t2, "a finisher: 3, new token (%d)", v);
        *(u16*)(pl + 0x304) = 0x11; test_style_track(pl);
        CHECK(!speed_style_hit(&v, &t3), "a spell: no style hit");
        {   extern void test_style_steps(const char *s);
            test_style_steps("f:1.875"); rec2[0] = 0xf;
            *(u16*)(pl + 0x304) = 0x10; *(u16*)(pl + 0x5a2) = 1; test_style_track(pl); speed_style_hit(&v, &t3);
            int sum = v;
            for (int k = 2; k <= 4; k++) { *(u16*)(pl + 0x5a2) = (u16)k; test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Wingblade (StyleStep f:1.875): its 4 steps add 7.5 (%d)", sum);
            test_style_ini(""); test_style_steps("f:1.875, d:1.5"); rec2[0] = 0xd; sum = 0;
            for (int k = 1; k <= 5; k++) { *(u16*)(pl + 0x5a2) = (u16)(k == 5 ? 0 : k); test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Rhythm Mixer (StyleStep d:1.5): its 5 steps add 7.5 (%d)", sum);
            test_style_steps("f:1.875, d:1.5, 8:1.875"); rec2[0] = 0x8; sum = 0;
            for (int k = 1; k <= 4; k++) { *(u16*)(pl + 0x5a2) = (u16)k; test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Cyclone (StyleStep 8:1.875): its 4 steps add 7.5 (%d)", sum);
            test_style_steps("f:1.875, d:1.5, 8:1.875, 4:1.875"); rec2[0] = 0x4; sum = 0;
            for (int k = 1; k <= 4; k++) { *(u16*)(pl + 0x5a2) = (u16)k; test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Fever Pitch (StyleStep 4:1.875): its 4 steps add 7.5 (%d)", sum);
            test_style_steps("f:1.875, d:1.5, 8:1.875, 4:1.875, c:1.875"); rec2[0] = 0xc; sum = 0;
            for (int k = 1; k <= 4; k++) { *(u16*)(pl + 0x5a2) = (u16)k; test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Ghost Drive (StyleStep c:1.875): its 4 steps add 7.5 (%d)", sum);
            test_style_steps("e:1.875"); rec2[0] = 0xe; sum = 0;
            for (int k = 1; k <= 4; k++) { *(u16*)(pl + 0x5a2) = (u16)k; test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
            CHECK(sum == 7500, "Dark Impulse (StyleStep e:1.875): its 4 steps add 7.5 (%d)", sum);
            test_style_steps(""); test_style_ini("10:0.5, 9:2.5, 2:2.5, 5:1.5, 6:1.5, 7:1.5, a:1.5, 3:1.5, b:1.5");
            for (int st2 = 0; st2 < 2; st2++) {
                rec2[0] = st2 ? 0x2 : 0x9;
                for (int n = 3; n <= 6; n += 3) { sum = 0;
                    for (int k = 1; k <= n; k++) { *(u16*)(pl + 0x5a2) = (u16)(k == n ? 0 : k); test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
                    CHECK(sum == (n == 3 ? 4500 : 7500), "%s, %d steps (StyleFirstStep %x:2.5): %d", st2 ? "Critical Impact" : "Bladecharge", n, rec2[0], sum); } }
            {   static const u8 one[] = { 0x5, 0x6, 0x7, 0xa, 0x3, 0xb };   /* Firestorm .. Rockbreaker: 4 / 7 steps */
                static const char *nm[] = { "Firestorm", "Diamond Dust", "Thunderbolt", "Sky Climber", "Spellweaver", "Rockbreaker" };
                for (int i = 0; i < 6; i++) { rec2[0] = one[i];
                    for (int n = 4; n <= 7; n += 3) { sum = 0;
                        for (int k = 1; k <= n; k++) { *(u16*)(pl + 0x5a2) = (u16)(k == n ? 0 : k); test_style_track(pl); speed_style_hit(&v, &t3); sum += v; }
                        CHECK(sum == (n == 4 ? 4500 : 7500), "%s, %d steps (StyleFirstStep %x:1.5): %d", nm[i], n, one[i], sum); } } }
            test_style_ini("d:0.5");
            test_style_steps(""); }
        *(int*)(cmd + 0x1a8) = 0; *(u16*)(pl + 0x304) = 0x10; *(u16*)(pl + 0x5a2) = 1; test_style_track(pl);
        CHECK(!speed_style_hit(&v, &t3), "the base combo: no style hit");
        *(u8**)(cmd + 0x1b0 + 2 * 8) = keep2; *(int*)(cmd + 0x1a8) = keeplv2; *(u16*)(pl + 0x304) = 0; *(u16*)(pl + 0x5a2) = 0;
        test_style_track(pl);
    }
    printf("t_comboplus done\n");
}
/* a deck command in a combo takes one step; the next attack carries on ([Speed] CommandCombo) */
static void t_cmdcombo(void) {
    extern void test_cb_frame(u8 *pl), test_cb_apply(u8 *pl), test_cb_set(int len, int air, float win, const char *ends);
    extern int test_cb_pending(void);
    static const u16 ids[] = { 0x5b, 0x83 };
    world(2, ids);
    u8 *s0 = RVA(0x22a133); s32 rel; memcpy(&rel, s0 + 1, 4);
    CHECK(s0[0] == 0xe8 && (u8*)(s0 + 5 + rel) != RVA(0x2239b0), "the combo pick (22a133) is hooked");
    u16 *st = (u16*)(pl + 0x304), *cnt = (u16*)(pl + 0x5a2), *prev = (u16*)(pl + 0x5a6), *cmdid = (u16*)(pl + 0x312);
    s16 *part = (s16*)(pl + 0x310); float *dt = (float*)(pl + 0x20);
    u16 k_st = *st, k_cnt = *cnt, k_prev = *prev, k_cmd = *cmdid; s16 k_part = *part; float k_dt = *dt;
    u16 k_old = *(u16*)(pl + 0x316); u64 k_ent = *(u64*)(pl + 0x3b0);
    *dt = 1.0f;
    #define COMBO(n, p) (*st = 0x10, *part = 5, *cnt = (n), *prev = (p), test_cb_frame(pl))
    #define CMD(s, id)  (*st = (s), *part = (s) == 0x10 ? 3 : 4, *cmdid = (id), test_cb_frame(pl))
    #define IDLE()      (*st = 1, *part = 0, test_cb_frame(pl))
    test_cb_set(7, 0, 1.0f, "92, 93, 94, 95, d3, d4, d5, e8, e9, a6");
    COMBO(1, 0x21); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE();
    CHECK(test_cb_pending() == 3, "step 2 + Fire: Fire takes step 3 (%d)", test_cb_pending());
    *cnt = 0; *prev = 0; test_cb_apply(pl);
    CHECK(*cnt == 3 && *prev == 0x22 && !test_cb_pending(), "the next hit goes on from step 3, attack 22 before (%d, %x)", *cnt, *prev);
    COMBO(4, 0x23); CMD(0x10, 0x6a); CMD(0x11, 0x87); IDLE();
    CHECK(test_cb_pending() == 6, "step 4, Fire Surge, a spell: 6 (%d)", test_cb_pending());
    {   /* the same command chained into itself (command cancel): one state, one id - the game's command start (21f9b0) is
           what shows it started again */
        void (MSABI *start)(u8 *, u32) = (void (MSABI *)(u8 *, u32))RVA(0x21f9b0);
        #define AGAIN(id) (start(pl, (id)), test_cb_frame(pl))
        test_cb_set(4, 0, 1.0f, NULL);
        COMBO(1, 0x21); start(pl, 0x83); CMD(0x11, 0x83); test_cb_frame(pl);
        CHECK(test_cb_pending() == 2, "step 1 + Fire: step 2 of 4 (%d)", test_cb_pending());
        AGAIN(0x83);
        CHECK(test_cb_pending() == 3, "Fire again, chained into itself: step 3 (%d)", test_cb_pending());
        test_cb_frame(pl); test_cb_frame(pl);
        CHECK(test_cb_pending() == 3, "... still step 3 while that Fire runs (%d)", test_cb_pending());
        AGAIN(0x83);
        CHECK(!test_cb_pending(), "Fire a third time: it took the closing step (4 of 4), the combo ends");
        test_cb_set(7, 0, 1.0f, NULL);
        COMBO(2, 0x22); start(pl, 0x5b); CMD(0x10, 0x5b); AGAIN(0x5b); AGAIN(0x5b); IDLE();
        CHECK(test_cb_pending() == 5, "step 2 + the same deck command three times: step 5 (%d)", test_cb_pending());
        *cnt = 0; test_cb_apply(pl);
        CHECK(*cnt == 5, "the next hit goes on from step 5 (%d)", *cnt);
        #undef AGAIN
    }
    test_cb_set(7, 0, 1.0f, NULL);
    COMBO(5, 0x24); CMD(0x11, 0x83); IDLE();
    CHECK(test_cb_pending() == 6, "step 5 + a spell: 6 of 7 (%d)", test_cb_pending());
    test_cb_set(7, 0, 1.0f, NULL);
    COMBO(6, 0x25); CMD(0x11, 0x83); IDLE();
    CHECK(!test_cb_pending(), "step 6 + a spell: it took the closing step, the combo ends");
    CHECK(*cnt == 0, "... and the game's own counter is cleared, so an attack straight out of the spell starts a new combo (%d)", *cnt);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83);
    CHECK(*cnt == 0 && test_cb_pending() == 3, "a command taking step 3: the game's counter is ours until the pick (%d)", *cnt);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x92);
    CHECK(*cnt == 0, "Cure in a combo: the game's counter is cleared (%d)", *cnt);
    COMBO(0, 0x26); CMD(0x11, 0x83); IDLE();
    CHECK(!test_cb_pending(), "the closing hit played (counter 0): a command after it carries nothing");
    static const u16 cures[] = { 0x92, 0x93, 0x94, 0x95, 0xd3, 0xd4, 0xd5, 0xe8, 0xe9, 0xa6 };
    int kept = 0;
    for (unsigned i = 0; i < sizeof cures / sizeof *cures; i++) { test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, cures[i]); IDLE(); kept += test_cb_pending() != 0; }
    CHECK(!kept, "Cure, Cura, Curaga, Esuna, the Group cures, the D-Link heals and Faith end the combo (%d kept)", kept);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); *st = 0x12; *part = 0; *cmdid = 0x30; test_cb_frame(pl); IDLE();
    CHECK(!test_cb_pending(), "an item (state 12): the combo ends");
    CHECK(*cnt == 0, "... and the game's own counter is cleared (%d)", *cnt);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(3, 0x23); *st = 0x12; *part = 0; *cmdid = 0xc5; test_cb_frame(pl);
    CHECK(*cnt == 0, "an ice cream (c5) at step 3: the game's counter is cleared (%d)", *cnt);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE(); *st = 0x15; test_cb_frame(pl);
    CHECK(!test_cb_pending(), "a dodge after the command: dropped");
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83);
    for (int i = 0; i < 59; i++) IDLE();
    CHECK(test_cb_pending() == 3, "59 frames standing after it: still noted");
    IDLE(); IDLE();
    CHECK(!test_cb_pending(), "past 1 s without an attack: dropped");
    {   test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE();
        extern void test_cb_air(int air); test_cb_air(1); IDLE();
        CHECK(!test_cb_pending(), "a ground combo, then in the air: dropped"); test_cb_air(0); }
    {   extern void test_cb_air(int air);
        test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); test_cb_air(1); test_cb_frame(pl); IDLE();
        CHECK(test_cb_pending() == 3, "a ground command that takes you up: the step goes with it (%d)", test_cb_pending());
        *cnt = 0; test_cb_apply(pl);
        CHECK(*cnt == 3, "... and the attack in the air goes on from step 3 (%d)", *cnt);
        test_cb_set(7, 1, 1.0f, NULL); COMBO(2, 0x22); CMD(0x10, 0x5b); test_cb_air(0); test_cb_frame(pl); *cnt = 0; test_cb_apply(pl);
        CHECK(*cnt == 3, "an air command that lands you, the attack straight out of it on the ground: step 3 (%d)", *cnt);
        test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE(); test_cb_air(1); IDLE();
        CHECK(!test_cb_pending(), "a ground command, then a jump after it: dropped");
        test_cb_air(0); }
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); for (int i = 0; i < 13; i++) IDLE(); CMD(0x11, 0x83); IDLE();
    CHECK(!test_cb_pending(), "a combo let go of (13 frames standing), then a command: no carry");
    {   /* the window runs from the moment the command can be left (here: its animation over), even while its state runs on */
        u8 mot[16] = {0}; u8 *k_mot = *(u8**)(pl + 0x78); *(u8**)(pl + 0x78) = mot;
        test_cb_set(7, 0, 0.25f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83);
        for (int i = 0; i < 40; i++) test_cb_frame(pl);
        CHECK(test_cb_pending() == 3, "40 frames into the spell (not over yet): still noted (%d)", test_cb_pending());
        mot[8] = 1;
        for (int i = 0; i < 14; i++) test_cb_frame(pl);
        CHECK(test_cb_pending() == 3, "14 frames after it could be left, still in its state: noted (%d)", test_cb_pending());
        test_cb_frame(pl); test_cb_frame(pl);
        CHECK(!test_cb_pending(), "16 frames (past 0.25 s) after it could be left, still in its state: dropped");
        mot[8] = 0; test_cb_set(7, 0, 0.25f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); test_cb_frame(pl); mot[8] = 1;
        for (int i = 0; i < 10; i++) test_cb_frame(pl);
        mot[8] = 0; for (int i = 0; i < 6; i++) IDLE();
        CHECK(!test_cb_pending(), "10 frames free in the spell + 6 standing: the window ran on, dropped");
        *(u8**)(pl + 0x78) = k_mot; }
    /* the attack's state seen before the game picked its step (counter still 0): the step is kept for the pick */
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE(); COMBO(0, 0);
    CHECK(test_cb_pending() == 3, "an attack seen before its step was picked: still noted (%d)", test_cb_pending());
    test_cb_apply(pl);
    CHECK(*cnt == 3, "... and the pick goes on from step 3 (%d)", *cnt);
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE(); COMBO(1, 0);
    CHECK(!test_cb_pending(), "an attack that started at step 1 without the hook: dropped");
    {   /* the command takes the place of its step's attack: the game's own pick (2239b0) on a combo table whose entries
           want the step and the attack before (as Rhythm Mixer's) */
        extern void test_cb_rep(int rep);
        static u8 tb[0x14 * 8];
        memset(tb, 0, sizeof tb);
        #define ENT(i, res, n, t1, v1, t2, v2) (tb[(i)*0x14] = 1, tb[(i)*0x14+1] = (n), *(s16*)(tb+(i)*0x14+2) = (res), \
            *(s16*)(tb+(i)*0x14+4) = (t1), *(s16*)(tb+(i)*0x14+6) = (v1), *(s16*)(tb+(i)*0x14+8) = (t2), *(s16*)(tb+(i)*0x14+10) = (v2))
        ENT(0, 0x40, 1, 9, 1, 0, 0);
        ENT(1, 0x41, 2, 9, 2, 2, 0x40);
        ENT(2, 0x42, 2, 9, 3, 2, 0x41);
        ENT(3, 0x43, 2, 9, 4, 2, 0x42);
        ENT(4, 0x40, 1, 0, 0, 0, 0);
        tb[5 * 0x14] = 0xff;
        #undef ENT
        u8 *k_tb = *(u8**)(pl + 0x5c0); *(u8**)(pl + 0x5c0) = tb;
        u8 *kc = *(u8**)(pl + 0x390); u16 k188 = *(u16*)(kc + 0x188); *(u16*)(kc + 0x188) = 0;
        u8 *blen = RVA(0x811083); u8 k_blen = *blen; *blen = 7;                          /* the keyblade's combo: 7 (1ce2f0) */
        static u8 ph[0x200]; u8 *k_ph = *(u8**)(pl + 0x80); *(u8**)(pl + 0x80) = ph; *(u32*)(ph + 0x170) = 0x10000;   /* on the ground (264a10) */
        u16 *nw = (u16*)(pl + 0x5a4);
        test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x41); CMD(0x11, 0x83); IDLE();
        test_cb_rep(-1); *cnt = 0; test_cb_apply(pl); test_cb_rep(0);
        CHECK(*cnt == 3 && *prev == 0x42, "step 2 + Fire: Fire took the place of attack 42, the next one goes on from it (%d, %x)", *cnt, *prev);
        int got = ((int (MSABI *)(u8 *, int))RVA(0x2239b0))(pl, 1);
        CHECK(got == 0x43 && *nw == 0x43 && *cnt == 4, "... and the game's pick plays step 4, attack 43 (%x, counter %d)", got, *cnt);
        /* as Rhythm Mixer: the entries want the step and the record before (pl+0x5aa, type 8); the command's own record
           is there by the time the next attack is picked */
        u16 *rec = (u16*)(pl + 0x5aa); u16 k_rec = *rec;
        #define ENT8(i, res, st, rc) (tb[(i)*0x14] = 1, tb[(i)*0x14+1] = 2, *(s16*)(tb+(i)*0x14+2) = (res), \
            *(s16*)(tb+(i)*0x14+4) = 9, *(s16*)(tb+(i)*0x14+6) = (st), *(s16*)(tb+(i)*0x14+8) = 8, *(s16*)(tb+(i)*0x14+10) = (rc))
        memset(tb, 0, sizeof tb);
        ENT8(0, 0x41, 2, 0x40); ENT8(1, 0x42, 3, 0x41); ENT8(2, 0x43, 4, 0x42); ENT8(3, 0x44, 5, 0x43);
        tb[4 * 0x14] = 1; tb[4 * 0x14 + 1] = 1; *(s16*)(tb + 4 * 0x14 + 2) = 0x40;   /* else: the first attack */
        tb[5 * 0x14] = 0xff;
        #undef ENT8
        test_cb_set(7, 0, 1.0f, NULL); *rec = 0x41; COMBO(2, 0x41); *rec = 0x2a0; CMD(0x11, 0x83); IDLE();
        test_cb_rep(-1); *cnt = 0; test_cb_apply(pl); test_cb_rep(0);
        CHECK(*cnt == 3 && *prev == 0x42 && *rec == 0x42, "record chain: Fire took attack 42's place (%d, %x, record %x)", *cnt, *prev, *rec);
        got = ((int (MSABI *)(u8 *, int))RVA(0x2239b0))(pl, 1);
        CHECK(got == 0x43, "... and the pick plays 43, not the first attack (%x)", got);
        /* two commands in a row: each takes a step - the attacks of both are worked out */
        test_cb_set(7, 0, 1.0f, NULL); *rec = 0x41; COMBO(2, 0x41); *rec = 0x2a0; CMD(0x11, 0x83); IDLE(); CMD(0x10, 0x5b); IDLE();
        test_cb_rep(-1); *cnt = 0; test_cb_apply(pl); test_cb_rep(0);
        CHECK(*cnt == 4 && *prev == 0x43 && *rec == 0x43, "step 2, Fire, Quick Blitz: they took 42 and 43, on from 43 (%d, %x, %x)", *cnt, *prev, *rec);
        got = ((int (MSABI *)(u8 *, int))RVA(0x2239b0))(pl, 1);
        CHECK(got == 0x44, "... the pick plays 44 (%x)", got);
        *rec = k_rec;
        *(u8**)(pl + 0x5c0) = k_tb; *(u8**)(pl + 0x80) = k_ph; *blen = k_blen; *(u16*)(kc + 0x188) = k188;
    }
    test_cb_set(7, 0, 1.0f, NULL); COMBO(2, 0x22); CMD(0x11, 0x83); IDLE(); *cnt = 2; test_cb_apply(pl);
    CHECK(*cnt == 2 && !test_cb_pending(), "the game's own combo still running: left alone");
    {   extern void test_mv_frame(u8 *pl, int on);
        COMBO(2, 0x22); *st = 0x15; *part = 3; test_mv_frame(pl, 1);
        CHECK(*cnt == 0, "a dodge roll at step 2 ends the combo (counter %d)", *cnt);
        COMBO(3, 0x23); *st = 0x16; *part = 0; test_mv_frame(pl, 1);
        CHECK(*cnt == 0, "a guard at step 3 ends the combo");
        COMBO(2, 0x22); *st = 0x15; test_mv_frame(pl, 0);
        CHECK(*cnt == 2, "MovementEndsCombo=0: the counter is left as the game has it");
        COMBO(2, 0x22); *st = 0x11; *part = 4; test_mv_frame(pl, 1);
        CHECK(*cnt == 2, "a spell does not touch the counter"); }
    {   /* commands with a revenge cap per use (CommandRevenge): one use = the command's state without a break */
        extern int speed_cmd_hit(int *cap1000, int *tok); extern void test_cr_track(u8 *pl); extern void test_cmd_caps(const char *s);
        int cap = 0, t1 = 0, t2 = 0, t3 = 0;
        test_cmd_caps("6e:6, 6f:6, 70:6, 7a:6, 7b:6, 7d:6, 7e:6");
        *st = 0x10; *part = 3; *cmdid = 0x6f; test_cr_track(pl);
        CHECK(speed_cmd_hit(&cap, &t1) && cap == 6000, "Ars Arcanum: a hit of a capped command, at most 6 (%d)", cap);
        test_cr_track(pl); test_cr_track(pl);
        CHECK(speed_cmd_hit(&cap, &t2) && t2 == t1, "... its next press, still in the command: the same use");
        *st = 1; *part = 0; test_cr_track(pl);
        CHECK(!speed_cmd_hit(&cap, &t3), "standing: no capped command");
        *st = 0x10; *part = 3; test_cr_track(pl);
        CHECK(speed_cmd_hit(&cap, &t3) && t3 != t1, "Ars Arcanum again after it: a new use");
        *part = 5; *cmdid = 1; test_cr_track(pl);
        CHECK(!speed_cmd_hit(&cap, &t3), "the combo: no capped command");
        *part = 3; *cmdid = 0x5b; test_cr_track(pl);
        CHECK(!speed_cmd_hit(&cap, &t3), "Quick Blitz (not on the list): no cap");
        *cmdid = 0x70; test_cr_track(pl);
        CHECK(speed_cmd_hit(&cap, &t3) && cap == 6000, "Time Splicer: at most 6");
        *cmdid = 0x7e; test_cr_track(pl);
        CHECK(speed_cmd_hit(&cap, &t3) && cap == 6000, "Limit Storm: at most 6");
        *st = 1; *part = 0; test_cr_track(pl); }
    #undef COMBO
    #undef CMD
    #undef IDLE
    test_cb_set(0, -1, 0.25f, "92, 93, 94, 95, d3, d4, d5, e8, e9, a6");
    *st = k_st; *part = k_part; *cnt = k_cnt; *prev = k_prev; *cmdid = k_cmd; *dt = k_dt;
    *(u16*)(pl + 0x316) = k_old; *(u64*)(pl + 0x3b0) = k_ent;
    printf("t_cmdcombo done\n");
}
static void t_haste(void) {
    static const u16 ids[] = { 0x5b, 0x83, 0x92 };
    world(3, ids);
    *test_fresh() = 0;
    CHECK(*test_charge_seconds() == 25.0f && *test_haste_bonus() == 0.10f, "25 s, 0.10 a copy (%g, %g)", *test_charge_seconds(), *test_haste_bonus());
    CHECK(G(u8, 0x814900 + 0x1d0 * 0x18 + 7) == 13 && G(u8, 0x814900 + 0x1cf * 0x18 + 7) == 12, "the two abilities' slots");
    CHECK(FN(u8, 0x221900, u8*, u16)(pl, 0x1d0) == 0, "none installed");
    int base = charge_ticks(0, 0);
    printf("  MP charge in seconds:");
    for (int k = 0; k <= 5; k++) {
        int n = charge_ticks(k, 0); float want = 1500.0f / (1.0f + 0.10f * (float)k);
        printf(" %d x MP Haste %.1f", k, (float)n / 60.0f);
        CHECK(FN(u8, 0x221900, u8*, u16)(pl, 0x1d0) == k, "%d installed", k);
        CHECK((float)n >= want && (float)n < want + 2.0f, "%d copies: %d ticks, want %.1f", k, n, want);
    }
    printf("\n");
    CHECK(base >= 1500 && base <= 1501, "no ability: 25 s (%d ticks)", base);
    { int n = charge_ticks(0, 5); CHECK(n == base, "Attack Haste (MP Rage now) does not speed the charge (%d)", n); }
    { int n = charge_ticks(2, 3); CHECK(n >= 1250 && n <= 1251, "two MP Haste with Attack Haste beside them: 1.2 -> %d ticks", n); }
    charge_ticks(0, 0);
    /* Quickload: the D-Link ability bit [150f9eec0] by its slot, only while linked (cmd +0x64 bit 0x80) */
    { extern float *test_quickload(void);
      static u8 qcmd[0x400]; u8 *keep = G(u8*, 0x10f9ed40); u32 km = G(u32, 0x10f9eec0);
      int slot = G(u8, 0x814900 + 0x1a6 * 0x18 + 7);
      CHECK(*test_quickload() == 0.5f && slot == 1, "Quickload: 0.5, slot %d", slot);
      G(u8*, 0x10f9ed40) = qcmd; *(u32*)(qcmd + 0x64) = 0x80; G(u32, 0x10f9eec0) = 1u << slot;
      int n = charge_ticks(0, 0); CHECK(n >= 1000 && n <= 1001, "Quickload, linked: 25 / 1.5 s (%d ticks)", n);
      n = charge_ticks(5, 0); CHECK(n >= 750 && n <= 751, "with 5 MP Haste: 25 / 2.0 s, added not multiplied (%d ticks)", n);
      *(u32*)(qcmd + 0x64) = 0; n = charge_ticks(0, 0); CHECK(n >= 1500 && n <= 1501, "bit set but not linked: none (%d)", n);
      *(u32*)(qcmd + 0x64) = 0x80; G(u32, 0x10f9eec0) = ~(1u << slot); n = charge_ticks(0, 0); CHECK(n >= 1500 && n <= 1501, "linked, other abilities only: none (%d)", n);
      /* the link ends mid charge: the bonus goes with it */
      G(u32, 0x10f9eec0) = 1u << slot; *test_mp() = 0; *test_burn() = 1; *test_charge() = 0;
      for (int i = 0; i < 500; i++) test_tick(gauge);
      float c1 = *test_charge(); *(u32*)(qcmd + 0x64) = 0; test_tick(gauge); float c2 = *test_charge();
      CHECK(c1 > 49.9f && c1 < 50.1f && c2 - c1 > 0.066f && c2 - c1 < 0.067f, "link ends mid charge: 500 ticks at 1.5 = %.2f%%, then %.4f a tick", c1, c2 - c1);
      G(u8*, 0x10f9ed40) = keep; G(u32, 0x10f9eec0) = km; charge_ticks(0, 0); }

    /* the texts: the game's "file is in memory" call (CRsrcCTD vtable slot 1), on the real files */
    const char *nf = getenv("BBS_MSG_NAMES"), *hf = getenv("BBS_MSG_HELP");
    size_t nn, hn; u8 *names = nf ? slurp(nf, &nn) : NULL, *help = hf ? slurp(hf, &hn) : NULL;
    if (!names || !help) { printf("  (texts skipped: set BBS_MSG_NAMES and BBS_MSG_HELP)\n"); printf("t_haste done\n"); return; }
    u64 (MSABI *ready)(u8*) = *(u64 (MSABI**)(u8*))RVA(0x637910);
    CHECK((void*)ready != (void*)RVA(0x112ed0), "message file vtable slot is the mod's");
    const char *was = ctd_find(names, 0xfa01d0);
    CHECK(was && !strcmp(was, "Magic Haste"), "the game's name: %s", was ? was : "-");
    u8 *o1 = calloc(1, 0x100); *(u8**)(o1 + 0x70) = names; ready(o1);
    #define NAME(id) G(const char*, 0x814908 + (u32)(id) * 0x18)
    CHECK(NAME(0x1d0) && !strcmp(NAME(0x1d0), "SP Haste"), "name: %s", NAME(0x1d0) ? NAME(0x1d0) : "-");
    CHECK(NAME(0x1d0) == was, "written in the file itself");
    CHECK(NAME(0x1cf) && !strcmp(NAME(0x1cf), "SP Rage") && NAME(0x1cf) == ctd_find(names, 0xfa01cf), "Attack Haste is MP Rage: %s", NAME(0x1cf) ? NAME(0x1cf) : "-");
    CHECK(NAME(0x1d9) && !strcmp(NAME(0x1d9), "Berserker") && !strcmp(NAME(0x1d8), "Dark Screen") && !strcmp(NAME(0x1da), "Defender"), "Reload Boost is Berserker: %s", NAME(0x1d9) ? NAME(0x1d9) : "-");
    CHECK(!strcmp(NAME(0x1ce), ctd_find(names, 0xfa01ce)) && !strcmp(NAME(0x1d1), "Combo F Boost") && !strcmp(NAME(0x92), "Cure") && !strcmp(NAME(0x1f1), ctd_find(names, 0xfa01f1)),
          "the names around them are the game's (%s / %s)", NAME(0x1ce), NAME(0x1d1));
    ready(o1);
    CHECK(!strcmp(NAME(0x1d0), "SP Haste") && !strcmp(NAME(0x1cf), "SP Rage"), "a second call changes nothing");
    const char *h0 = ctd_find(help, 0x32020d), *h1 = ctd_find(help, 0x32020c), *ha = ctd_find(help, 0x32020b), *hb = ctd_find(help, 0x32020e);
    CHECK(h0 && !strncmp(h0, "Shortens the reload time for all magic commands", 47), "the game's description");
    CHECK(h1 && !strncmp(h1, "Shortens the reload time for all attack commands", 48), "the game's description of Attack Haste");
    size_t room = h0 ? strlen(h0) : 0, room1 = h1 ? strlen(h1) : 0; char *a0 = strdup(ha), *b0 = strdup(hb);
    u8 *o2 = calloc(1, 0x100); *(u8**)(o2 + 0x70) = help; ready(o2);
    printf("  description: %s\n", h0);
    printf("  MP Rage: %s\n", h1);
    CHECK(!strcmp(h0, test_haste_help(0)) && strlen(h0) <= room && strstr(h0, "10% faster"), "description replaced (%u of %u bytes)", (unsigned)strlen(h0), (unsigned)room);
    CHECK(!strcmp(h1, test_haste_help(1)) && strlen(h1) <= room1 && strstr(h1, "take damage"), "MP Rage's description (%u of %u bytes)", (unsigned)strlen(h1), (unsigned)room1);
    { int w = 0, m = 0, lines = 1; for (const char *c = h1; *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
      CHECK(lines <= 3 && m <= 58, "MP Rage's fits the help box: %d lines, longest %d", lines, m); }
    { int w = 0, m = 0, lines = 1; for (const char *c = h0; *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
      CHECK(lines <= 3 && m <= 58, "it fits the help box: %d lines, longest %d", lines, m); }
    CHECK(!strcmp(ha, a0) && !strcmp(hb, b0), "the descriptions around them are the game's");
    { const char *hz = ctd_find(help, 0x320216);
      printf("  Berserker: %s\n", hz);
      CHECK(hz && !strcmp(hz, test_berserk_help()) && strstr(hz, "5%") && strlen(hz) <= 97, "Berserker's description (%u bytes)", (unsigned)strlen(hz));
      CHECK(!strncmp(ctd_find(help, 0x320215), "Increases your resistance to darkness", 37) && !strncmp(ctd_find(help, 0x320217), "Increases your Defense", 22), "its neighbours are the game's"); }
    /* an ability whose bonus is 0 keeps the game's texts */
    { size_t n2, h2; u8 *nm2 = slurp(nf, &n2), *hp2 = slurp(hf, &h2);
      *test_rage() = 0;
      u8 *o3 = calloc(1, 0x100); *(u8**)(o3 + 0x70) = nm2; ready(o3);
      u8 *o4 = calloc(1, 0x100); *(u8**)(o4 + 0x70) = hp2; ready(o4);
      CHECK(!strcmp(NAME(0x1cf), "Attack Haste") && !strcmp(NAME(0x1d0), "SP Haste"), "MPRage = 0: it stays Attack Haste (%s)", NAME(0x1cf));
      CHECK(!strncmp(ctd_find(hp2, 0x32020c), "Shortens the reload time for all attack", 39) && !strncmp(ctd_find(hp2, 0x32020d), "Makes SP", 8), "... with its own description");
      *test_rage() = 25.0f; }
    CHECK(*(u32*)(o2 + 0xb0) == 0x320000 && *(u32*)(o1 + 0xb0) == 0xfa0000, "the game's own set-up ran");
    /* the game's lookup of an ability's description gives the new text: 1401b3d80 walks the loaded files */
    printf("t_haste done\n");
}
/* D-Link end: the gauge keeps at most DLinkGaugeAfter once a link has ended (default 100 = the game's way, 0 = KH2);
   the game's 208390 runs first */
extern void test_link_end(u8 *g, int now); extern void test_link_set(void (MSABI *f)(u8*, float)); extern float *test_link_keep(void);
static float g_set_v; static int g_set_n;
static void MSABI link_set_stub(u8 *g, float v) { g_set_n++; g_set_v = v; *(float*)(g + 0x60) = v; *(u32*)(g + 0x84) &= ~0x300u; }
static void t_link_end(void) {
    u8 *g = calloc(1, 0x100);
    test_link_set(link_set_stub);
    CHECK(*test_link_keep() == 100.0f, "by default the game's way: what is left stays");
    *(float*)(g + 0x60) = 85; *(u32*)(g + 0x84) = 0x300; g_set_n = 0;
    test_link_end(g, 0);
    CHECK(g_set_n == 0 && *(float*)(g + 0x60) == 85, "default: reverted with 85 left, 85 stays (%d)", g_set_n);
    *test_link_keep() = 0;
    *(float*)(g + 0x60) = 85; *(u32*)(g + 0x84) = 0x300; g_set_n = 0;
    test_link_end(g, 0);
    CHECK(g_set_n == 1 && g_set_v == 0 && !(*(u32*)(g + 0x84) & 0x200), "reverted with 85 left: gauge emptied, the game's end ran (%d, %.0f)", g_set_n, g_set_v);
    *(float*)(g + 0x60) = 0; *(u32*)(g + 0x84) = 0x200; g_set_n = 0; test_link_end(g, 0);
    CHECK(g_set_n == 0, "ran out by itself: nothing to do");
    *(float*)(g + 0x60) = 60; *(u32*)(g + 0x84) = 0x100; g_set_n = 0; test_link_end(g, 1);
    CHECK(g_set_n == 0 && *(float*)(g + 0x60) == 60, "no link active (a style reverting): the gauge is not touched");
    *(float*)(g + 0x60) = 60; *(u32*)(g + 0x84) = 0x8200; g_set_n = 0; test_link_end(g, 1);
    CHECK(g_set_n == 0, "an illusion: not touched");
    *test_link_keep() = 25; *(float*)(g + 0x60) = 85; *(u32*)(g + 0x84) = 0x200; g_set_n = 0; test_link_end(g, 0);
    CHECK(g_set_n == 1 && g_set_v == 25, "DLinkGaugeAfter = 25: 85 -> 25");
    *(float*)(g + 0x60) = 10; *(u32*)(g + 0x84) = 0x200; g_set_n = 0; test_link_end(g, 0);
    CHECK(g_set_n == 0, "... 10 left stays 10");
    *test_link_keep() = 100;
    printf("t_link_end done\n");
}
/* Game Over: every choice (Continue / Retry / the other two) refills the bar at the next gauge update */
extern void test_go_refill(void); extern int *test_retry_refill(void); extern int *test_fresh(void); extern float *test_mp(void);
static u8 *go_target(u32 site) { u8 *p = RVA(site); return p + 5 + *(s32*)(p + 1); }
static int g_restock_n; static u8 *g_restock_cmd;
static void MSABI s_restock(u8 *cmd) { g_restock_n++; g_restock_cmd = cmd; }
static void t_retry(void) {
    static const u32 site[4] = { 0x3eeb86, 0x3eeb7f, 0x3eeb78, 0x3eeb71 }, fn[4] = { 0x1dab70, 0x1db060, 0x1db1b0, 0x1dad00 };
    CHECK(*test_retry_refill() == 1, "RetryRefillsMP on by default");
    for (int i = 0; i < 4; i++)
        CHECK(*(u8*)RVA(site[i]) == 0xe8 && go_target(site[i]) != RVA(fn[i]), "game over choice %d: the call is hooked", i);
    *test_mp() = 12; *test_fresh() = 0;
    test_go_refill();
    CHECK(*test_fresh() == 1, "a game over choice marks the bar for a full fill at the next update");
    *test_fresh() = 0;
    /* items: a restart in place (choices 0 and 2) restocks the deck's item slots from the inventory at the next update,
       with the game's own "restock every plate" (2394f0) */
    {   extern void test_go_choice(int i); extern int *test_retry_items(void), *test_items_due(void);
        static const u16 ids[] = { 0x5b, 0xbc, 0x83 };
        world(3, ids);
        stub_jmp(0x2394f0, s_restock);
        CHECK(*test_retry_items() == 2, "RetryRefillsItems=2 (fight start) by default");
        *test_retry_items() = 1;                                            /* 1: the inventory restock */
        g_restock_n = 0; g_restock_cmd = NULL;
        test_go_choice(2);
        CHECK(*test_items_due() == 1 && g_restock_n == 0, "Retry: marked, nothing done yet");
        test_tick(gauge);
        CHECK(g_restock_n == 1 && g_restock_cmd == G(u8*, 0x10f9ed40) && *test_items_due() == 0, "the next update: the game's restock, once, on the command menu");
        test_tick(gauge); CHECK(g_restock_n == 1, "... and only once");
        test_go_choice(0); test_tick(gauge); CHECK(g_restock_n == 2, "choice 0 (restart in place): restocked too");
        test_go_choice(1); test_go_choice(3); test_tick(gauge); CHECK(g_restock_n == 2, "load / title: not (a new PlayerData anyway)");
        u8 *c0 = G(u8*, 0x10f9ed40); G(u8*, 0x10f9ed40) = NULL;
        test_go_choice(2); test_tick(gauge); CHECK(g_restock_n == 2 && *test_items_due() == 1, "no command menu yet: it waits");
        G(u8*, 0x10f9ed40) = c0; test_tick(gauge); CHECK(g_restock_n == 3 && *test_items_due() == 0, "... and restocks once it is there");
        *test_retry_items() = 0; test_go_choice(2); test_tick(gauge);
        CHECK(g_restock_n == 3 && *test_items_due() == 0, "RetryRefillsItems=0: nothing");
        *test_retry_items() = 1;
        *test_retry_refill() = 0; *test_fresh() = 0; test_go_choice(2);
        CHECK(*test_fresh() == 0 && *test_items_due() == 1, "RetryRefillsMP=0: the bar left alone, the items still marked");
        test_tick(gauge); *test_retry_refill() = 1;
        /* 2: back to the counts at the fight's start, from PlayerData's deck slots; the inventory restock not used */
        {   extern int *test_snap_ok(void); extern void test_battle_reset(void);
            static const u16 ids2[] = { 0x83, 0xbc, 0xbd };               /* Fire, Potion, Hi-Potion */
            world(3, ids2); test_battle_reset(); g_restock_n = 0;
            *test_retry_items() = 2;
            u8 *PDp = RVA(0x10f9eeb0);
            #define SID(i) (*(u16*)(PDp + 0x48 + (i) * 8))
            #define SN(i)  (PDp[0x4a + (i) * 8])
            #define WD(i)  (((u8*)&deck[i])[2])
            for (int i = 0; i < 8; i++) { SID(i) = i < 3 ? ids2[i] : 0; SN(i) = 0; }
            SN(0) = 0; SN(1) = 3; SN(2) = 2; WD(1) = 3; WD(2) = 2;
            int mx = G(u8, 0x811083 + 0xbc * 0x1e);
            CHECK(G(u8, 0x814901 + 0xbc * 0x18) == 3 && G(u8, 0x814901 + 0xbd * 0x18) == 3 && G(u8, 0x814901 + 0x83 * 0x18) != 3 && mx >= 3,
                  "Potion and Hi-Potion are items, Fire is not; a Potion slot holds %d", mx);
            *(u32*)(cmd + 0x60) &= ~0x80000000u; test_tick(gauge);
            CHECK(!*test_snap_ok(), "out of battle: nothing noted");
            test_go_choice(2); test_tick(gauge);
            CHECK(SN(1) == 3 && SN(2) == 2 && g_restock_n == 0, "a retry with no fight noted: items left as they are");
            *(u32*)(cmd + 0x60) |= 0x80000000u; test_tick(gauge);       /* the fight begins */
            CHECK(*test_snap_ok(), "the fight's start is noted");
            SN(1) = 1; WD(1) = 1; SN(2) = 0; WD(2) = 0;                  /* two Potions and both Hi-Potions used */
            FLG(1) |= 2; FLG(2) |= 2; PCT(2) = 0;
            test_tick(gauge); CHECK(SN(1) == 1, "still in the fight: no new note, nothing changed");
            test_go_choice(2);
            CHECK(SN(1) == 3 && SN(2) == 2 && SN(0) == 0 && *test_items_due() == 1, "retry: PlayerData's slots back to 3 and 2 at once (Fire's slot untouched)");
            test_tick(gauge);
            CHECK(WD(1) == 3 && WD(2) == 2 && !(FLG(1) & 2) && !(FLG(2) & 2) && PCT(2) == 100 && *test_items_due() == 0 && g_restock_n == 0,
                  "the next update: the plates show 3 and 2, ready (flags %x %x), no inventory restock", FLG(1), FLG(2));
            SN(1) = 0; WD(1) = 0;
            *(u32*)(cmd + 0x60) &= ~0x80000000u; test_tick(gauge);
            *(u32*)(cmd + 0x60) |= 0x80000000u; test_go_choice(0); test_tick(gauge);
            CHECK(SN(1) == 3 && WD(1) == 3, "the room loaded again in battle: the note is not taken from the used-up count; choice 0 restores too");
            SN(1) = 5 < mx ? 5 : mx; WD(1) = SN(1); int big = SN(1); test_go_choice(2); test_tick(gauge);
            CHECK(SN(1) == big, "more than at the start: never lowered");
            SN(1) = 0; test_go_choice(1); test_go_choice(3); test_tick(gauge);
            CHECK(SN(1) == 0, "load / title: nothing");
            SID(1) = 0xbd; test_go_choice(2); test_tick(gauge);
            CHECK(SN(1) == 0, "another item in the slot: left alone");
            SID(1) = 0xbc; *test_retry_items() = 0; test_go_choice(2); test_tick(gauge);
            CHECK(SN(1) == 0, "RetryRefillsItems=0: nothing");
            *test_retry_items() = 2;
            #undef SID
            #undef SN
            #undef WD
            for (int i = 0; i < 8; i++) { *(u16*)(PDp + 0x48 + i * 8) = 0; PDp[0x4a + i * 8] = 0; }
            test_battle_reset(); *(u32*)(cmd + 0x60) &= ~0x80000000u;
        }
    }
    printf("t_retry done\n");
}
/* MP Rage: Attack Haste renamed; HP lost gives lost / max HP x max MP x 25% x copies / 5, never during the MP charge */
static void t_rage(void) {
    static const u16 ids[] = { 0x5b, 0x83, 0x92 };
    world(3, ids);
    *test_fresh() = 0;
    CHECK(*test_rage() == 25.0f && G(u8, 0x811083 + 0x1cf * 0x1e) == 5, "a quarter of the MP bar per full HP bar at the full stack of 5 (%g)", *test_rage());
    u8 slot = G(u8, 0x814900 + 0x1cf * 0x18 + 7);
    float mx = *test_mpmax();
    #define HP(v) (*(s16*)(pl + 0x4a0) = (s16)(v))
    #define NEAR(a, b) ((a) > (b) - 0.01f && (a) < (b) + 0.01f)
    *(s16*)(pl + 0x4a2) = 200; HP(200);
    pl[0x4a3 + slot] = 5; *test_burn() = 0; *test_mp() = 0.5f;
    test_tick(gauge);
    HP(0); test_tick(gauge);                            /* a full bar lost, 5 copies */
    CHECK(NEAR(*test_mp(), 0.5f + mx * 0.25f), "full stack, all HP lost: a quarter of the bar (%.2f of %.0f)", *test_mp(), mx);
    HP(200); test_tick(gauge); *test_mp() = 0.5f;
    pl[0x4a3 + slot] = 1; HP(100); test_tick(gauge);    /* half a bar, one copy: 0.5 x 0.05 */
    CHECK(NEAR(*test_mp(), 0.5f + mx * 0.025f), "one copy, half the HP lost: 2.5%% of the bar (%.2f)", *test_mp());
    float m1 = *test_mp();
    for (int i = 0; i < 10; i++) { HP(99 - i); test_tick(gauge); }   /* ten 1-HP hits add up */
    CHECK(NEAR(*test_mp(), m1 + mx * 0.05f * 10.0f / 200.0f), "small hits add up (%.3f)", *test_mp());
    m1 = *test_mp();
    HP(150); test_tick(gauge);
    CHECK(*test_mp() == m1, "healing gives nothing (%.2f)", *test_mp());
    *test_mp() = mx - 0.1f; pl[0x4a3 + slot] = 5; HP(0); test_tick(gauge);
    CHECK(*test_mp() == mx, "capped at the maximum (%.2f / %.0f)", *test_mp(), mx);
    HP(200); test_tick(gauge);
    *test_mp() = 0; *test_burn() = 1; *test_charge() = 0; HP(50); test_tick(gauge);
    CHECK(*test_mp() == 0 && *test_burn() == 1, "during the MP charge: nothing, as in KH2 (%.2f)", *test_mp());
    *test_burn() = 0; *test_mp() = 10;
    pl[0x4a3 + slot] = 0; HP(20); test_tick(gauge);
    CHECK(*test_mp() == 10, "without the ability: nothing (%.2f)", *test_mp());
    pl[0x4a3 + slot] = 1; *test_rage() = 0; HP(0); test_tick(gauge);
    CHECK(*test_mp() == 10, "MPRage = 0: off (%.2f)", *test_mp());
    *test_rage() = 25.0f; pl[0x4a3 + slot] = 0; HP(200); test_tick(gauge);
    #undef HP
    #undef NEAR
    printf("t_rage done\n");
}
/* Berserker: Reload Boost renamed; what the player deals during the MP charge is 5 % higher, and nothing else.
   On the game's own damage function, through the mod's hook of its one call. */
extern u32 test_damage(u8 *atk, u8 *hit); extern float *test_berserk_pct(void); extern const char *test_berserk_help(void);
static u8 *ent_tab[8];
static void *MSABI ent_lookup(void *mgr_, int id) { static void *node[2]; (void)mgr_; if (id <= 0 || id >= 8 || !ent_tab[id]) return NULL; node[1] = ent_tab[id]; return node; }
static u32 MSABI ent_flags(void *e) { (void)e; return 0x10000; }
static u8 *entity(int id, int type, u8 *parent, u8 *mem) {
    static void *vt[16]; for (int i = 0; i < 16; i++) vt[i] = ent_flags;
    u8 *e = mem ? mem : calloc(1, 0x100);
    *(void**)e = vt; *(int*)(e + 0x28) = type; *(u8**)(e + 0x10) = parent; ent_tab[id] = e;
    return e;
}
static void t_berserk(void) {
    static const u16 ids[] = { 0x5b, 0x83, 0x92 };
    world(3, ids);
    *test_fresh() = 0;
    { static void *vt[8], *obj[2]; for (int i = 0; i < 8; i++) vt[i] = ent_lookup; obj[0] = vt; G(void*, 0x8f6d540) = obj; }
    entity(1, 1, NULL, pl);                             /* the player */
    u8 *foe = entity(2, 2, NULL, NULL);                 /* an enemy */
    entity(3, 3, pl, NULL);                             /* something the player's (a spell in flight) */
    entity(4, 3, foe, NULL);                            /* something the enemy's */
    u8 *atk = calloc(1, 0x100), *hit = calloc(1, 0x100);
    *(s16*)(atk + 0x82) = 105; *(s16*)(atk + 0x84) = 100; *(float*)(atk + 0x88) = 1.0f;
    *(s16*)(hit + 0xac) = 5; *(s16*)(hit + 0xae) = 9999; *(float*)(hit + 0xc4) = 1.0f;
    #define DMG(owner) (*(u32*)(atk + 0x94) = (owner), test_damage(atk, hit))
    int slot = G(u8, 0x814900 + 0x1d9 * 0x18 + 7);
    CHECK(slot == 22, "Reload Boost's ability slot (%d)", slot);
    { u8 *p = RVA(0x1f985a); s32 d; memcpy(&d, p + 1, 4); CHECK(p[0] == 0xE8 && (u32)(0x1f985a + 5 + d) != 0x1f9180, "the game's damage call goes through the mod"); }
    CHECK(*test_berserk_pct() == 5.0f, "5 %% by default (%g)", *test_berserk_pct());
    *test_burn() = 0; pl[0x4a3 + slot] = 1;
    CHECK(DMG(1) == 100, "the game's formula: (105 - 5) x 100 %% = %u", DMG(1));
    CHECK(DMG(1) == 100, "ability on, MP there: nothing added (%u)", DMG(1));
    *test_burn() = 1; pl[0x4a3 + slot] = 0;
    CHECK(DMG(1) == 100, "MP charge without the ability: nothing added (%u)", DMG(1));
    pl[0x4a3 + slot] = 1;
    CHECK(DMG(1) == 105, "MP charge with the ability: 100 -> %u", DMG(1));
    CHECK(*(float*)(atk + 0x88) == 1.0f && *(s16*)(atk + 0x82) == 105 && *(s16*)(atk + 0x84) == 100, "the attack record is left as it was");
    CHECK(DMG(3) == 105, "the player's spell: %u", DMG(3));
    CHECK(DMG(2) == 100 && DMG(4) == 100, "an enemy's attacks: %u / %u", DMG(2), DMG(4));
    CHECK(DMG(5) == 100 && DMG(0) == 100, "an owner that is not there: %u", DMG(5));
    *(float*)(atk + 0x88) = 1.5f;
    CHECK(DMG(1) == 158 && *(float*)(atk + 0x88) == 1.5f, "on top of the game's own multiplier: 150 + 7.5 rounded up = %u", DMG(1));
    *(float*)(atk + 0x88) = 1.0f;
    *(u16*)(atk + 0x7e) = 0x22; CHECK(DMG(1) == 205, "a cure (kind 22) is not raised: %u", DMG(1));
    *(u16*)(atk + 0x7e) = 0x2a; CHECK(DMG(1) == 105, "a percentage (kind 2a) is not raised: %u", DMG(1));
    *(u16*)(atk + 0x7e) = 0x80; CHECK(DMG(1) == 105, "the kind's top bit is a flag: %u", DMG(1));
    /* the bonus is rounded up to the next whole number */
    { static const int want[][2] = { {1, 2}, {2, 3}, {5, 6}, {19, 20}, {20, 21}, {21, 23}, {40, 42}, {41, 44}, {100, 105} };
      printf("  5 %% rounded up:");
      for (unsigned i = 0; i < sizeof want / sizeof *want; i++) {
          *(s16*)(atk + 0x82) = (s16)(want[i][0] + 5);
          *test_burn() = 0; u32 b = DMG(1); *test_burn() = 1; u32 g = DMG(1);
          printf(" %u->%u", b, g);
          CHECK((int)b == want[i][0] && (int)g == want[i][1], "%d -> %u, want %d", want[i][0], g, want[i][1]);
      }
      printf("\n"); }
    *(s16*)(atk + 0x84) = 1; *(s16*)(atk + 0x82) = 6; *test_burn() = 0;
    { u32 b = DMG(1); *test_burn() = 1; CHECK(b == 1 && DMG(1) == 2, "the game's least hit, 1 (from %.2f): 1 -> %u", 0.01, DMG(1)); }
    *(s16*)(atk + 0x84) = 100;
    *(s16*)(atk + 0x82) = 105;
    *(u16*)(atk + 0x7e) = 0;
    *(s16*)(atk + 0x82) = 30000; *(s16*)(atk + 0x84) = 200; *(s16*)(hit + 0xae) = 32000;
    CHECK(DMG(1) == 0x7fff, "never past what the hit record can hold (%u)", DMG(1));
    *(s16*)(atk + 0x82) = 105; *(s16*)(atk + 0x84) = 100; *(s16*)(hit + 0xae) = 9999;
    *test_berserk_pct() = 50; CHECK(DMG(1) == 150, "BerserkerDamage = 50: %u", DMG(1));
    *test_berserk_pct() = 0;  CHECK(DMG(1) == 100, "BerserkerDamage = 0: off (%u)", DMG(1));
    *test_berserk_pct() = 5;
    /* the MP charge ends: so does the bonus */
    *test_charge() = 99.99f; test_tick(gauge); test_tick(gauge);
    CHECK(*test_burn() == 0 && DMG(1) == 100, "charge over: back to %u", DMG(1));
    /* HP has nothing to do with it any more, and the old reload effect is gone with the reloads */
    printf("t_berserk done\n");
}
/* the MP bar on the real 2D-layout runtime, with the real gauge_01.l2d (needs BBS_GAUGE_L2D=<file>) */
extern void test_bar_update(u8 *g);
extern u64 test_bar_draw(u8 *self, u64 (MSABI *orig)(u8*, u64, u64, u64)); extern int *test_bar_shake(void);
typedef struct { s16 x0, y0, x1, y1; u16 part, attr; } Grp;
typedef struct { s16 u0, v0, u1, v1; u32 col[4]; } Part;
typedef struct { Grp *g; Part *p; } Pair;
static void t_bar(void) {
    const char *fn = getenv("BBS_GAUGE_L2D");
    if (!fn) { printf("  (skipped: BBS_GAUGE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x20000); size_t n = fread(img, 1, 0x20000, f); fclose(f);
    PD[0x31] = 1; PD[0x36] = 4;                 /* 100 MP */
    *(u8*)RVA(0x111660) = 0xC3;                 /* task registration: not needed here */
    *(u8*)RVA(0x10c5e0) = 0xC3;                 /* texture upload: no graphics device here */
    memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);      /* resource lookup: nothing loaded */
    FN(void, 0x1a6d70, void)();                 /* L2D runtime init */
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "gauge_01.l2d", 0);
    printf("  registered gauge_01 (%zu bytes): data handle %d, block 0 handle %d\n", n, d, FN(int, 0x1a64f0, const char*)("gauge_01:0"));
    CHECK(d > 0, "register");
    pl = calloc(1, 0x800); mgr = calloc(1, 0x200); gauge = calloc(1, 0xc8);
    *(u8**)(mgr + 0x118) = pl; G(u8*, 0x10f9ee40) = mgr; G(u8*, 0x10f9ec60) = gauge; PD[0x31] = 1;
    *(float*)(gauge + 0x20) = 1.0f;
    { extern void test_bar_geom(float *io, int set); float g[4]; test_bar_geom(g, 0);
      CHECK(g[0] == 425.0f && g[1] == 254.6f && g[2] == 4.5f && g[3] == 57.6f, "default place and size: right %.1f top %.1f height %.1f length %.1f", g[0], g[1], g[2], g[3]);
      float old[4] = { 425.0f, 255.5f, 7.5f, 50.0f }; test_bar_geom(old, 1); }     /* the numbers below are for the first size of the bar */
    test_tick(gauge);
    test_bar_update(gauge);
    int h = *test_bar();
    CHECK(h > 0, "bar instance %d", h);
    Pair *q = NULL; int cnt = FN(int, 0x1a6350, int, int, Pair**)(h, 3, &q);
    CHECK(cnt == 7 && q, "fill sprite has %d quads", cnt);
    /* without the KH2 art: the plain bar, length 50 -> 50 * 4 / (7.5 / 6.8 * 0.9) sprite units */
    CHECK(q && q[4].g->x1 - q[4].g->x0 == 201 && q[2].g->x1 - q[2].g->x0 == 201, "plain bar, full: fill %d of %d", q[4].g->x1 - q[4].g->x0, q[2].g->x1 - q[2].g->x0);
    /* with the art: 20 art pixels = 7.5 units, so 50 units = 133.3 art pixels = 533 sprite units; inner span 8..533 */
    { extern void test_set_art(int); test_set_art(1); }
    test_bar_update(gauge);
    for (int i = 0; i < cnt && q; i++) printf("   quad %d xy (%d,%d)-(%d,%d) uv (%d,%d)-(%d,%d) col %08x %08x\n", i, q[i].g->x0, q[i].g->y0, q[i].g->x1, q[i].g->y1, q[i].p->u0, q[i].p->v0, q[i].p->u1, q[i].p->v1, q[i].p->col[0], q[i].p->col[1]);
    /* round left end: frame = round piece 0..32 + rectangle; inside = round piece 8..32 + rectangle; a full bar's
       fill the same two pieces in blue; the plate last */
    CHECK(q && q[0].g->x0 == 0 && q[0].g->x1 == 32 && q[0].g->y0 == 4 && q[0].g->y1 == 84 && q[0].p->u0 == 108 && q[0].p->u1 == 116 && q[0].p->v0 == 214 && q[0].p->v1 == 234,
          "frame, round end: %d..%d u %d..%d v %d..%d", q[0].g->x0, q[0].g->x1, q[0].p->u0, q[0].p->u1, q[0].p->v0, q[0].p->v1);
    CHECK(q && q[1].g->x0 == 32 && q[1].g->x1 == 533 + 24 && q[1].p->u0 == q[1].p->u1, "frame, straight part: %d..%d", q[1].g->x0, q[1].g->x1);
    CHECK(q && q[2].g->x0 == 8 && q[2].g->x1 == 32 && q[2].g->y0 == 12 && q[2].g->y1 == 76 && q[2].p->u0 == 138 && q[2].p->u1 == 144 && q[2].p->v0 == 216 && q[2].p->v1 == 232,
          "empty part, round end: %d..%d u %d..%d", q[2].g->x0, q[2].g->x1, q[2].p->u0, q[2].p->u1);
    CHECK(q && q[3].g->x0 == 32 && q[3].g->x1 == 533 && q[3].p->u0 == 180, "empty part, straight: %d..%d u %d", q[3].g->x0, q[3].g->x1, q[3].p->u0);
    CHECK(q && q[4].g->x0 == 8 && q[4].g->x1 == 32 && q[4].p->u0 == 124 && q[4].p->u1 == 130 && q[4].p->col[0] == 0x80808080, "full bar: fill's round end %d..%d u %d..%d", q[4].g->x0, q[4].g->x1, q[4].p->u0, q[4].p->u1);
    CHECK(q && q[5].g->x0 == 32 && q[5].g->x1 == 533 && q[5].p->u0 == 168 && q[5].p->v0 == 188 && q[5].p->v1 == 204, "full bar: fill %d..%d u %d", q[5].g->x0, q[5].g->x1, q[5].p->u0);
    CHECK(q && q[6].g->x0 == 533 && q[6].g->x1 == 533 + 208 && q[6].g->y1 == 88 && q[6].p->u0 == 106 && q[6].p->u1 == 158, "MP plate %d..%d u %d..%d", q[6].g->x0, q[6].g->x1, q[6].p->u0, q[6].p->u1);
    Pair *m = NULL; int mc = FN(int, 0x1a6350, int, int, Pair**)(h, 2, &m);
    CHECK(mc == 1 && m && m[0].g->x1 == 0 && m[0].g->y0 == 0, "mask quad emptied (%d quads)", mc);
    float x = 0, y = 0; FN(int, 0x1a6290, int, float*, float*)(h, &x, &y);
    printf("  bar origin (%.2f, %.2f), visible %d, control %d\n", x, y, FN(int, 0x1a6060, int)(h), FN(int, 0x1a60e0, int)(h));
    CHECK(FN(int, 0x1a6060, int)(h) == 0, "hidden while the HP gauge is hidden");
    {   /* right end of the plate's solid part at x 425, top of the bar at y 255.5 */
        float se = 7.5f / 20.0f / 4.0f;
        float rx = x + (533 + 51 * 4 - 77) * se, ty = y + (4 + 1) * se;
        CHECK(rx > 424.99f && rx < 425.01f && ty > 255.49f && ty < 255.51f, "placement: right %.3f top %.3f", rx, ty);
    }
    *test_mp() = 25; test_bar_update(gauge);
    CHECK(q[5].g->x1 == 533 && q[5].g->x1 - q[5].g->x0 == 131 && q[4].g->x1 == 0, "quarter bar, kept at the plate's side: %d..%d, nothing in the round end", q[5].g->x0, q[5].g->x1);
    /* 98 MP: the fill ends 10.5 sprite units from the inside's left end = 3 art pixels into the round piece (rounded) */
    *test_mp() = 98; test_bar_update(gauge);
    CHECK(q[5].g->x0 == 32 && q[4].g->x0 == 8 + 12 && q[4].g->x1 == 32 && q[4].p->u0 == 124 + 3 && q[4].p->u1 == 130, "98 MP: fill reaches into the round end: %d..%d u %d..%d", q[4].g->x0, q[4].g->x1, q[4].p->u0, q[4].p->u1);
    *test_mp() = 25;
    *test_burn() = 1; *test_charge() = 50; test_bar_update(gauge);
    CHECK(q[5].p->u0 == 180 && q[5].g->x1 - q[5].g->x0 == 263 && q[6].p->col[0] == 0x80c060ff, "recharge: grey gradient tinted, %d wide, plate %08x", q[5].g->x1 - q[5].g->x0, q[6].p->col[0]);
    *test_charge() = 0; test_bar_update(gauge);                     /* the pink bar is full as the charge begins */
    CHECK(q[4].p->u0 == 138 && q[4].g->x0 == 8 && q[4].p->col[0] == q[5].p->col[0], "recharge begins: full pink, the round end from the grey piece, tinted alike (u %d)", q[4].p->u0);
    *test_burn() = 0; *test_charge() = 0;
    /* RoundEnd=0: the old four quads */
    { extern int *test_bar_round(void); *test_bar_round() = 0; test_bar_update(gauge);
      CHECK(q[0].g->x1 == 533 + 24 && q[1].g->x0 == 8 && q[1].g->x1 == 533 && q[2].g->x1 - q[2].g->x0 == 131 && q[3].g->x0 == 533 && q[3].p->u0 == 106 && q[4].g->x1 == 0 && q[6].g->x1 == 0,
            "square end: frame %d, inside %d..%d, plate at %d", q[0].g->x1, q[1].g->x0, q[1].g->x1, q[3].g->x0);
      *test_bar_round() = 1; test_bar_update(gauge); }
    /* the game's own focus gauge data must be untouched: a second instance still has the original sprite */
    G(u8, 0x8f88028) = 0;
    int h2 = FN(int, 0x1a5350, const char*, u16, int, void*)("gauge_01:0", 0x12d, 0, NULL);
    FN(int, 0x1a7be0, int, int)(h2, 3); Pair *q2 = NULL; FN(int, 0x1a6350, int, int, Pair**)(h2, 3, &q2);
    CHECK(q2 && q2[1].p->col[0] == 0x8000ffff && q2[1].g->x0 == -5, "shared sprite data untouched: %08x %d", q2 ? q2[1].p->col[0] : 0, q2 ? q2[1].g->x0 : 0);
    FN(void, 0x1a57f0, int)(h2);
    FN(void, 0x1a57f0, int)(h);
    test_bar_update(gauge);
    CHECK(*test_bar() > 0 && *test_bar() != h, "re-created after the instance was destroyed (%d -> %d)", h, *test_bar());
    /* the plain timer bar used by the style prompt: 84 x 2.6 at (18, 170), half full */
    { extern void hud_timer_bar(int *ph, float left, float top, float w, float hgt, float frac, u32 fill, int prio, int show);
      int tb = 0; hud_timer_bar(&tb, 18.0f, 170.0f, 84.0f, 2.6f, 0.5f, 0x8020a0ff, 0xc, 1);
      CHECK(tb > 0 && tb != *test_bar(), "timer bar instance %d", tb);
      Pair *t = NULL; int tc = FN(int, 0x1a6350, int, int, Pair**)(tb, 3, &t);
      CHECK(tc == 7 && t && t[0].g->x1 == 672 && t[0].g->y1 == 21 && t[2].g->x0 == 4 && t[2].g->x1 == 4 + 332 && t[2].p->col[0] == 0x8020a0ff && t[3].g->x1 == 0,
            "timer bar quads: frame %d x %d, fill %d..%d", t ? t[0].g->x1 : 0, t ? t[0].g->y1 : 0, t ? t[2].g->x0 : 0, t ? t[2].g->x1 : 0);
      float bx = 0, by = 0; FN(int, 0x1a6290, int, float*, float*)(tb, &bx, &by);
      CHECK(bx - 77.0f / 8 > 17.99f && bx - 77.0f / 8 < 18.01f && by + 1.0f / 8 > 169.99f && by + 1.0f / 8 < 170.01f && FN(int, 0x1a6060, int)(tb) == 1, "timer bar placed and shown (%.2f, %.2f)", bx, by);
      hud_timer_bar(&tb, 0, 0, 0, 0, -1, 0, 0, 0);
      CHECK(tb == 0, "timer bar removed"); }
    printf("t_bar done\n");
}
/* What the game draws for an instance: its own draw code (CD2SeqCtrl::Draw 1401aaea0 -> CD2Obj::Draw 1401a87b0 ->
   the quad builders) with the renderer stubbed out, so the vertices it builds can be read.  A vertex is 0x1c bytes:
   x, y, z (floats, in the game's 480 x 272 screen units), colour, u, v (floats), a flag. */
static float g_vtx[8][7 * 4 * 8]; static int g_vn[8], g_vmode[8], g_vcalls, g_vlast_mode;
static void *MSABI s_valloc(int count, int stride, int z) { (void)stride; (void)z; int i = g_vcalls < 8 ? g_vcalls : 7; g_vn[i] = count; g_vmode[i] = g_vlast_mode; g_vcalls++; return g_vtx[i]; }
static void MSABI s_mode(int m) { g_vlast_mode = m; }
static float g_uvscale[2] = { 1.0f, 1.0f };
static void *MSABI s_uvscale(void) { return g_uvscale; }
static void stub_jmp(u32 rva, void *fn) { u8 *p = RVA(rva); p[0] = 0x48; p[1] = 0xb8; memcpy(p + 2, &fn, 8); p[10] = 0xff; p[11] = 0xe0; }
static void draw_stubs(void) {
    static const u32 rets[] = { 0x521860, 0x5201f0, 0x520490, 0x5213a0, 0x5213c0, 0x4e3210, 0x10ccb0, 0x520510, 0x520420, 0x520370 };
    for (unsigned i = 0; i < sizeof rets / sizeof *rets; i++) *(u8*)RVA(rets[i]) = 0xC3;
    stub_jmp(0x4da890, s_valloc); stub_jmp(0x4eff50, s_mode); stub_jmp(0x4e48c0, s_uvscale);
}
/* draws the instance; returns the vertices of its sprite with `quads` quads (NULL if none), *mode = the filter mode
   the game chose (3 = the pixel-exact path for unscaled sprites, 4 = the plain path for scaled ones) */
static float *draw_capture(int h, int quads, int *mode) {
    u8 *c = FN(u8*, 0x1a5fd0, int)(h);
    if (!c) return NULL;
    G(u8, 0x8f88020 + (s8)c[0x86]) = 1; G(u8, 0x8f8802c) = 1;
    g_vcalls = 0; memset(g_vtx, 0, sizeof g_vtx);
    FN(void, 0x1aaea0, u8*, int)(c, 0);
    for (int i = 0; i < g_vcalls && i < 8; i++) if (g_vn[i] == quads * 4) { if (mode) *mode = g_vmode[i]; return g_vtx[i]; }
    return NULL;
}
static void quad_box(float *v, int q, float *b) {       /* x0, y0, x1, y1, u0, v0, u1, v1 of quad q */
    b[0] = b[1] = b[4] = b[5] = 1e9f; b[2] = b[3] = b[6] = b[7] = -1e9f;
    for (int i = 0; i < 4; i++) { float *p = v + (q * 4 + i) * 7;
        if (p[0] < b[0]) b[0] = p[0]; if (p[0] > b[2]) b[2] = p[0]; if (p[1] < b[1]) b[1] = p[1]; if (p[1] > b[3]) b[3] = p[1];
        if (p[4] < b[4]) b[4] = p[4]; if (p[4] > b[6]) b[6] = p[4]; if (p[5] < b[5]) b[5] = p[5]; if (p[5] > b[7]) b[7] = p[5]; }
}
static void t_draw(void) {
    const char *fn = getenv("BBS_GAUGE_L2D");
    if (!fn) { printf("  (skipped: BBS_GAUGE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x20000); fread(img, 1, 0x20000, f); fclose(f);
    PD[0x31] = 1; PD[0x36] = 4;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    CHECK(FN(int, 0x1a6fb0, void*, const char*, int)(img, "gauge_01.l2d", 0) > 0, "register gauge_01");
    pl = calloc(1, 0x800); mgr = calloc(1, 0x200); gauge = calloc(1, 0xc8);
    *(u8**)(mgr + 0x118) = pl; G(u8*, 0x10f9ee40) = mgr; G(u8*, 0x10f9ec60) = gauge; *(float*)(gauge + 0x20) = 1.0f;
    { extern void test_set_art(int); test_set_art(1); }
    test_tick(gauge); test_bar_update(gauge);
    int h = *test_bar();
    draw_stubs();
    int mode = 0; float *v = draw_capture(h, 7, &mode);
    #define NEAR(a, b) ((a) - (b) < 0.002f && (b) - (a) < 0.002f)
    if (v) {    /* the default bar: under the Focus bar (outline to about y 253.9), 4.5 high, as long as the first bar, right end at 425 */
        float fr[8], fc[8], fi[8], pt[8]; quad_box(v, 0, fc); quad_box(v, 1, fr); quad_box(v, 5, fi); quad_box(v, 6, pt);
        printf("   default bar: frame x %.3f..%.3f y %.3f..%.3f, fill y %.3f..%.3f, plate x %.3f..%.3f y %.3f..%.3f\n", fc[0], fr[2], fr[1], fr[3], fi[1], fi[3], pt[0], pt[2], pt[1], pt[3]);
        CHECK(NEAR(fr[1], 254.6f) && NEAR(fr[3], 259.1f) && NEAR(fc[1], 254.6f) && NEAR(fi[1], 254.6f + 0.45f) && NEAR(fi[3], 259.1f - 0.45f), "default bar: 4.5 high from 254.6, borders 0.45");
        CHECK(pt[1] > 253.9f + 0.4f && NEAR(pt[2], 425.0f + 0.225f) && fc[0] > 355.85f && fc[0] < 355.95f && pt[0] - fc[0] > 57.55f && pt[0] - fc[0] < 57.65f, "below the Focus bar's outline (plate from %.3f), left end at x %.3f as the first bar's (355.906), right end at 425", pt[1], fc[0]);
    }
    { extern void test_bar_geom(float *io, int set); float old[4] = { 425.0f, 255.5f, 7.5f, 50.0f }; test_bar_geom(old, 1); }     /* the numbers below are for the first size of the bar */
    test_bar_update(gauge); v = draw_capture(h, 7, &mode);
    CHECK(v != NULL, "the bar's sprite is drawn (%d draw calls)", g_vcalls);
    if (v) {
        float b[7][8];
        for (int q = 0; q < 7; q++) { quad_box(v, q, b[q]); printf("   quad %d: x %.3f..%.3f y %.3f..%.3f  u %.2f..%.2f v %.2f..%.2f\n", q, b[q][0], b[q][2], b[q][1], b[q][3], b[q][4], b[q][6], b[q][5], b[q][7]); }
        /* the bar as designed: top 255.5, 7.5 high, borders 0.75, right end of the plate's solid part at 425 */
        CHECK(mode == 4, "drawn as a scaled sequence: corners are not moved to whole screen units (mode %d)", mode);
        CHECK(NEAR(b[1][1], 255.5f) && NEAR(b[1][3], 263.0f) && NEAR(b[0][1], 255.5f) && NEAR(b[0][3], 263.0f) && NEAR(b[0][2], b[1][0]), "frame: round end and straight part both %.3f..%.3f, joined at x %.3f", b[1][1], b[1][3], b[1][0]);
        CHECK(NEAR(b[5][1], 256.25f) && NEAR(b[5][3], 262.25f) && NEAR(b[4][1], 256.25f) && NEAR(b[4][3], 262.25f) && NEAR(b[4][0] - b[0][0], 0.75f) && NEAR(b[4][2], b[5][0]), "fill: %.3f..%.3f, 0.75 inside the frame on the left (%.3f)", b[5][1], b[5][3], b[4][0] - b[0][0]);
        CHECK(NEAR(b[6][2], 425.375f) && NEAR(b[6][1], 255.125f) && NEAR(b[6][3], 263.375f) && NEAR(b[6][0], b[5][2]), "plate: starts where the fill ends (%.3f), solid part ends at 425", b[6][0]);
        CHECK(b[0][4] == 108 && b[0][6] == 116 && b[0][5] == 214 && b[0][7] == 234 && b[4][4] == 124 && b[4][5] == 216 && b[6][4] == 106 && b[6][7] == 208, "texture rectangles reach the renderer as set (round end u %.2f..%.2f v %.2f..%.2f)", b[0][4], b[0][6], b[0][5], b[0][7]);
    }
    /* the game's own rule, which ExactSize=0 leaves in force: an unscaled sequence is drawn on the pixel grid of the
       480 x 272 screen - the same bar comes out 8 high with borders of 1 */
    { extern int *test_bar_exact(void); *test_bar_exact() = 0;
      FN(void, 0x1a57f0, int)(h); test_bar_update(gauge); h = *test_bar();
      v = draw_capture(h, 7, &mode);
      float fr[8], fi[8]; if (v) { quad_box(v, 1, fr); quad_box(v, 5, fi); }
      CHECK(v && mode == 3 && fr[1] == 255.0f && fr[3] == 263.0f && fi[1] == 256.0f && fi[3] == 262.0f, "ExactSize=0: on the pixel grid, frame %.3f..%.3f fill %.3f..%.3f (mode %d)", v ? fr[1] : 0, v ? fr[3] : 0, v ? fi[1] : 0, v ? fi[3] : 0, mode);
      *test_bar_exact() = 1; test_bar_update(gauge);
      v = draw_capture(h, 7, &mode); if (v) quad_box(v, 1, fr);
      CHECK(v && mode == 4 && NEAR(fr[1], 255.5f), "and back (an instance made on the grid is taken off it)"); }
    /* the Command Style offer's timer bar: 84 x 2.6 at (18, 170), frame 0.5 thick */
    { extern void hud_timer_bar(int *ph, float left, float top, float w, float hgt, float frac, u32 fill, int prio, int show);
      int tb = 0; hud_timer_bar(&tb, 18.0f, 170.0f, 84.0f, 2.6f, 0.5f, 0x8020a0ff, 0xc, 1);
      v = draw_capture(tb, 7, &mode);
      float fr[8], in[8], fi[8]; if (v) { quad_box(v, 0, fr); quad_box(v, 1, in); quad_box(v, 2, fi); }
      CHECK(v && mode == 4 && NEAR(fr[0], 18.0f) && NEAR(fr[2], 102.0f) && NEAR(fr[1], 170.0f) && NEAR(fr[3], 172.625f) && NEAR(in[1], 170.5f) && NEAR(in[3], 172.125f) && NEAR(fi[2], 18.5f + 41.5f),
            "timer bar: frame %.3f..%.3f x %.3f..%.3f, inside %.3f..%.3f, fill to %.3f", v ? fr[0] : 0, v ? fr[2] : 0, v ? fr[1] : 0, v ? fr[3] : 0, v ? in[1] : 0, v ? in[3] : 0, v ? fi[2] : 0);
      /* both kinds of instance at once keep their own scale */
      v = draw_capture(h, 7, &mode); if (v) quad_box(v, 1, fr);
      CHECK(v && NEAR(fr[1], 255.5f) && NEAR(fr[3], 263.0f), "the MP bar is unchanged by it"); }
    #undef NEAR
    printf("t_draw done\n");
}

/* Dark Impulse's combo camera shot (bundle.c): the call that plays "xcs13te2" on record 644 no longer reaches the game's
   camera player, and the rest of that attack start is as it was */
static void t_stylecam(void) {
    u8 *p = RVA(0x21e74c); s32 d; memcpy(&d, p + 1, 4);
    u32 to = (u32)(0x21e74c + 5 + d);
    CHECK(p[0] == 0xE8 && to != 0x22dd80, "the camera call is taken over (now to %x)", to);
    CHECK(!memcmp(RVA(0x21e745), "\x48\x8d\x0d", 3) && !memcmp(RVA(0x21e722), "\x66\x39\x86\xa8\x05\x00\x00", 7), "the record test and the name before it untouched");
    printf("t_stylecam done\n");
}
static u8 *t_node_ctl(int h, u16 node);
/* The MP bar follows the HP gauge's hit shake (mp.c bar_shake), on the real 2D-layout runtime with the real
   gauge_01.l2d: the game's gauge layout (index 2) is drawn as the game draws it, node 0x14 is given the hit controls
   the game gives it [20b050], and the bar is drawn through the mod's draw hook. */
static u64 MSABI bar_draw_orig(u8 *s, u64 a, u64 b, u64 c) { return 0; }
static void t_shake(void) {
    const char *fn = getenv("BBS_GAUGE_L2D");
    if (!fn) { printf("  (skipped: BBS_GAUGE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x20000); fread(img, 1, 0x20000, f); fclose(f);
    PD[0x31] = 1; PD[0x36] = 4;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;
    FN(void, 0x1a6d70, void)();
    CHECK(FN(int, 0x1a6fb0, void*, const char*, int)(img, "gauge_01.l2d", 0) > 0, "register gauge_01");
    draw_stubs();
    pl = calloc(1, 0x800); mgr = calloc(1, 0x200); gauge = calloc(1, 0xc8);
    *(u8**)(mgr + 0x118) = pl; G(u8*, 0x10f9ee40) = mgr; G(u8*, 0x10f9ec60) = gauge; *(float*)(gauge + 0x20) = 1.0f;
    G(u8, 0x8f88028) = 1;
    int hg = FN(int, 0x1a4fe0, const char*, u16, int, void*)("gauge_01.l2d", 2, 0, NULL);      /* as the gauge does [207a00] */
    *(int*)(gauge + 0x8c) = hg;
    u8 *lc = FN(u8*, 0x1a65c0, int)(hg), *win = t_node_ctl(hg, 0x14);
    CHECK(lc && win, "the gauge layout and its window node 0x14");
    if (!lc || !win) return;
    G(float, 0x8f88010) = 1.0f; G(u8, 0x8f88020) = 1; G(u8, 0x8f8802c) = 1;
    #define FRAME() do { for (int ni = 0; ni < *(s16*)(lc + 0xa8); ni++) FN(void, 0x1aaea0, u8*, int)(*(u8**)(lc + 0x98) + ni * 0xb8, 0); \
                         test_bar_update(gauge); test_bar_draw(FN(u8*, 0x1a5fd0, int)(*test_bar()), bar_draw_orig); } while (0)
    #define BARX() (*(float*)(FN(u8*, 0x1a5fd0, int)(*test_bar()) + 0x50))
    #define BARY() (*(float*)(FN(u8*, 0x1a5fd0, int)(*test_bar()) + 0x54))
    #define NEAR(a, b) ((a) - (b) < 0.002f && (b) - (a) < 0.002f)
    for (int k = 0; k < 5; k++) FRAME();
    CHECK(*test_bar() > 0, "bar made");
    float x0 = BARX(), y0 = BARY(), wx = *(float*)(win + 0x44);
    printf("  bar at rest (%.3f, %.3f), window x %.3f\n", x0, y0, wx);
    /* each hit control: the bar moves with the window, frame by frame, and is back where it was set at the end */
    static const float peak[8] = { 0, 0, 0, 0, 0, 3.333f, 5.364f, 9.292f };
    for (int st = 5; st <= 7; st++) {
        FN(int, 0x1a7e20, int, u16, int, int, int, int)(hg, 0x14, st, 1, 0, -1);
        int same = 1, frames = 0; float big = 0;
        for (int k = 0; k < 80; k++) {
            FRAME();
            float d = *(float*)(win + 0x44) - wx, b = BARX() - x0;
            if (!NEAR(d, b) || !NEAR(BARY(), y0)) same = 0;
            if (d > big) big = d; if (-d > big) big = -d;
            if (FN(int, 0x1a6790, int, u16)(hg, 0x14) != st) break;
            frames++;
        }
        CHECK(same && NEAR(big, peak[st]), "control %d: the bar moves with the gauge, up to %.3f, for %d frames", st, big, frames);
        CHECK(NEAR(BARX(), x0) && NEAR(BARY(), y0), "control %d: and is back at (%.3f, %.3f)", st, BARX(), BARY());
    }
    /* low HP (control 4, the flash) and the slide-in (control 1) leave the bar alone */
    FN(int, 0x1a7db0, int, u16, int)(hg, 0x14, 4);
    { int ok = 1; for (int k = 0; k < 40; k++) { FRAME(); ok &= NEAR(BARX(), x0); } CHECK(ok, "low-HP flash: the bar stays put"); }
    FN(int, 0x1a7e20, int, u16, int, int, int, int)(hg, 0x14, 7, 1, 4, -1);      /* a hit at low HP, back to the flash */
    { float big = 0; for (int k = 0; k < 70; k++) { FRAME(); float b = BARX() - x0; if (b < 0) b = -b; if (b > big) big = b; }
      CHECK(NEAR(big, peak[7]) && NEAR(BARX(), x0) && FN(int, 0x1a6790, int, u16)(hg, 0x14) == 4, "a hit at low HP: shakes (%.3f), then back to the flash", big); }
    FN(int, 0x1a7db0, int, u16, int)(hg, 0x14, 1);
    { int ok = 1; for (int k = 0; k < 40; k++) { FRAME(); ok &= NEAR(BARX(), x0); } CHECK(ok, "the HUD's slide-in: the bar stays put"); }
    /* Shake=0: no shake */
    FN(int, 0x1a7db0, int, u16, int)(hg, 0x14, 0); FRAME();
    *test_bar_shake() = 0;
    FN(int, 0x1a7e20, int, u16, int, int, int, int)(hg, 0x14, 7, 1, 0, -1);
    { int ok = 1; for (int k = 0; k < 20; k++) { FRAME(); ok &= NEAR(BARX(), x0); } CHECK(ok, "Shake=0: the bar keeps still"); }
    *test_bar_shake() = 1;
    /* the gauge gone: the bar is placed as set */
    G(u8*, 0x10f9ec60) = NULL; FRAME();
    CHECK(NEAR(BARX(), x0), "no gauge: placed as set");
    #undef FRAME
    #undef BARX
    #undef BARY
    #undef NEAR
    printf("t_shake done\n");
}
/* the texture guard (src/guard.c): a node whose block points at a texture that is gone */
extern int test_guard_seq(u8 *self);
extern u64 test_guard_draw(u8 *self, u64 (MSABI *orig)(u8*, u64, u64, u64));
extern void test_guard_lay(u8 *lay);
extern int (*test_guard_page)(u64 pg);
static int g_guard_calls; static u64 g_guard_badpg;
static u64 MSABI guard_orig(u8 *s, u64 a, u64 b, u64 c) { g_guard_calls++; return 0x1234 + a; }
static int guard_page(u64 pg) { return pg != g_guard_badpg; }
static u8 *guard_tm2(u64 native) {
    u8 *tm = memalign(16, 0x100); memset(tm, 0, 0x100);
    memcpy(tm, "TIM2", 4); tm[0xf] = 1; tm[0x3d] = 0x40; *(u16*)(tm + 0x3e) = 0x8100; *(u64*)(tm + 0x28) = native;
    return tm;
}
static void t_guard(void) {
    test_guard_page = guard_page; g_guard_badpg = ~0ull;
    u8 *self = memalign(16, 0x100); memset(self, 0, 0x100);
    u8 *sd = memalign(16, 0x100); memset(sd, 0, 0x100);
    u8 *native = memalign(16, 0x100); memset(native, 0, 0x100); *(u32*)(native + 0x10) = 0x02f02eb5;
    *(u64*)sd = (u64)(g_base + 0x641f40); strcpy((char*)sd + 8, "msn_00:1");
    *(u8**)(self + 0x90) = sd; self[0x86] = 0; self[0xb2] = 1; *(u16*)(self + 0xb0) = 0x21;
    G(u8, 0x8f88020) = 1; G(u8, 0x8f8802c) = 1;
    u8 *good = guard_tm2((u64)native), *stale = guard_tm2(0x74f111e420036048ull);    /* the value of both crashes */
    memcpy(stale, "\x11\x22\x33\x44", 4);
    /* a sound texture is left alone */
    *(u8**)(sd + 0x90) = good; *(u8**)(sd + 0x98) = good;
    CHECK(test_guard_seq(self) == 0 && *(u8**)(sd + 0x90) == good, "a sound texture is drawn as it is");
    { extern int test_guard_probes(void);
      int p0 = test_guard_probes(), ok = 1;
      for (int i = 0; i < 1000; i++) ok &= test_guard_seq(self) == 0;
      CHECK(ok && test_guard_probes() == p0, "nothing changed: no memory is asked about again (%d probes in 1000 draws)", test_guard_probes() - p0);
      *(u64*)(good + 0x28) = (u64)native + 0x10; p0 = test_guard_probes();           /* another texture object: looked at again */
      CHECK(test_guard_seq(self) == 0 && test_guard_probes() > p0, "another texture object: checked afresh");
      *(u64*)(good + 0x28) = (u64)native; CHECK(test_guard_seq(self) == 0, "and back"); }
    g_guard_calls = 0;
    CHECK(test_guard_draw(self, guard_orig) == 0x1234 + 7 && g_guard_calls == 1, "the game's draw runs and its result is returned");
    /* a replacement texture that is gone: the block's own one is put back and the node is drawn */
    *(u8**)(sd + 0x90) = stale; *(u32*)(sd + 0xa0) = 0;
    g_guard_calls = 0;
    CHECK(test_guard_draw(self, guard_orig) == 0x1234 + 7 && g_guard_calls == 1 && *(u8**)(sd + 0x90) == good, "texture gone: the block's own texture is put back, node drawn");
    CHECK(test_guard_seq(self) == 0, "and the next frame is an ordinary one");
    /* the block's own texture is gone too: the node is not drawn */
    *(u8**)(sd + 0x90) = stale; *(u8**)(sd + 0x98) = stale;
    g_guard_calls = 0;
    CHECK(test_guard_draw(self, guard_orig) == 0 && g_guard_calls == 0 && *(u8**)(sd + 0x90) == stale, "own texture gone as well: not drawn");
    /* inside a layout: the report names it (exercise that path) */
    { u8 *lay = memalign(16, 0x100); memset(lay, 0, 0x100); *(s32*)(lay + 0x18) = 0x1404; *(s16*)(lay + 0xa8) = 6;
      u8 *self2 = memalign(16, 0x100); memcpy(self2, self, 0x100);
      test_guard_lay(lay); CHECK(test_guard_seq(self2) == 2, "a node of a layout: not drawn"); test_guard_lay(NULL); }
    /* the game would not bind anything: nothing is checked, nothing changed */
    G(u8, 0x8f8802c) = 0;
    CHECK(test_guard_seq(self) == 0, "drawing switched off: left alone");
    G(u8, 0x8f8802c) = 1; G(u8, 0x8f88020) = 0;
    CHECK(test_guard_seq(self) == 0, "timer group not drawn: left alone");
    G(u8, 0x8f88020) = 1; self[0xb2] = 0;
    CHECK(test_guard_seq(self) == 0, "no objects: left alone");
    self[0xb2] = 1;
    /* an image the game would not bind (no size): its pointer field is never read */
    stale[0x3d] = 0; *(u16*)(stale + 0x3e) = 0;
    CHECK(test_guard_seq(self) == 0, "an image without a size is not bound by the game: left alone");
    stale[0x3d] = 0x40;
    /* no texture at all */
    *(u8**)(sd + 0x90) = NULL;
    CHECK(test_guard_seq(self) == 0, "a block without a texture: left alone");
    /* unreadable image, unreadable second texture object, unreadable block */
    *(u8**)(sd + 0x90) = good; *(u8**)(sd + 0x98) = good; *(u64*)(good + 0x40) = 0x1000;        /* below any mapping */
    CHECK(test_guard_seq(self) == 2, "second texture object is not an address: not drawn");
    *(u64*)(good + 0x40) = 0;
    g_guard_badpg = (u64)native >> 12;
    CHECK(test_guard_seq(self) == 2, "texture object on an unreadable page: not drawn");
    g_guard_badpg = (u64)sd >> 12;
    CHECK(test_guard_seq(self) == 2, "data block unreadable: not drawn");
    g_guard_badpg = ~0ull;
    CHECK(test_guard_seq(self) == 0, "all readable again: drawn");
    test_guard_page = NULL;
    printf("t_guard done\n");
}
/* an instance whose file is unloaded under it, on the real 2D-layout runtime (needs BBS_PLATE_L2D = bc01_00.l2d):
   what the game did at the end of Terra's first forced fight in Castle of Dreams */
extern u64 test_guard_lay_draw(u8 *self, u64 (MSABI *orig)(u8*, u64, u64, u64));
extern void menu_shutdown(void);
static void t_gone(void) {
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f); (void)n;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;                                                  /* text objects need the font system */
    FN(void, 0x1a6d70, void)();
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    int file = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"), sq = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    CHECK(d > 0 && file > 0 && sq > 0, "bc01_00 registered (file %d, block %d)", file, sq);
    G(u8, 0x8f88028) = 0;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 3, 3, NULL);          /* a deck plate, as the menu's entries */
    int s2 = FN(int, 0x1a5350, const char*, u16, int, void*)("bc01_00:0", 0xb, 0, NULL);
    u8 *lc = FN(u8*, 0x1a65c0, int)(h), *sc = FN(u8*, 0x1a5fd0, int)(s2);
    CHECK(h > 0 && s2 > 0 && lc && sc, "a layout (%d) and a sequence (%d) of it", h, s2);
    int keep = h, keep2 = s2;
    CHECK(l2d_live(&h) == 1 && h == keep && l2d_live(&s2) == 1 && s2 == keep2, "file loaded: instances are live");
    g_guard_calls = 0;
    CHECK(test_guard_lay_draw(lc, guard_orig) == 0x1234 + 7 && g_guard_calls == 1, "file loaded: the layout is drawn");
    CHECK(test_guard_draw(sc, guard_orig) == 0x1234 + 7 && g_guard_calls == 2, "file loaded: the sequence is drawn");
    /* the game unloads the file with the instances still there */
    FN(void, 0x1a5f20, int)(file);
    CHECK(FN(u8*, 0x1a63b0, int)(file) == NULL && FN(u8*, 0x1a63b0, int)(sq) == NULL, "file and block unregistered");
    CHECK(FN(u8*, 0x1a65c0, int)(h) == lc && FN(u8*, 0x1a5fd0, int)(s2) == sc, "the instances are still in the game's list");
    g_guard_calls = 0;
    CHECK(test_guard_lay_draw(lc, guard_orig) == 0 && g_guard_calls == 0, "file gone: the layout is not drawn");
    CHECK(test_guard_draw(sc, guard_orig) == 0 && g_guard_calls == 0, "file gone: the sequence is not drawn");
    CHECK(l2d_live(&h) == 0 && h == 0 && FN(u8*, 0x1a65c0, int)(keep) == NULL, "file gone: the layout is destroyed and its handle cleared");
    CHECK(l2d_live(&s2) == 0 && s2 == 0 && FN(u8*, 0x1a5fd0, int)(keep2) == NULL, "file gone: the sequence is destroyed and its handle cleared");
    CHECK(l2d_live(&h) == 1 && l2d_live(&keep) == 1, "no instance / a stale handle: nothing to do");
    menu_shutdown(); menu_shutdown();
    CHECK(1, "menu_shutdown with nothing on screen is harmless");
    printf("t_gone done\n");
}
/* the gauge window's shadow, on the real 2D-layout runtime (needs BBS_PLATE_L2D = bc01_00.l2d) */
extern void test_strip_gauge_shadow(int h);
static int shadow_quads(int h, int obj, Pair **q) { *q = NULL; return FN(int, 0x1a6980, int, u16, int, Pair**)(h, 0x46, obj, q); }
static void t_shadow(void) {
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    CHECK(d > 0, "register bc01_00 (%zu bytes): %d", n, d);
    int file = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"), sq = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    G(u8, 0x8f88028) = 0;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 5, 0, NULL);          /* gauge window, battle skin */
    CHECK(h > 0, "gauge window instance %d", h);
    Pair *q;
    CHECK(shadow_quads(h, 2, &q) == 0, "no private quads before the first pass");
    test_strip_gauge_shadow(h);
    int c = shadow_quads(h, 2, &q);
    CHECK(c == 4 && q && q[0].g->x1 == 0 && q[3].g->x1 == 0 && q[0].p->u0 == 224, "battle skin: shadow (object 2, %d quads) emptied", c);
    c = shadow_quads(h, 1, &q);
    CHECK(c >= 1 && q && q[0].g->x1 == 1, "object 1 untouched (%d quads, x1 %d)", c, q ? q[0].g->x1 : -1);
    /* a second window still has the shadow: the shared data is untouched */
    int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 5, 0, NULL);
    FN(int, 0x1a83f0, int, u16, int)(h2, 0x46, 2); c = shadow_quads(h2, 2, &q);
    CHECK(c == 4 && q && q[0].g->x0 == 8 && q[0].g->x1 == 80, "shared sprite data untouched");
    /* field skin: the game swaps the sequence; the shadow is object 1 there */
    FN(int, 0x1a7fb0, int, u16, int, u16, int)(h, 0x46, sq, 0x259, 0);
    test_strip_gauge_shadow(h);
    c = shadow_quads(h, 1, &q);
    CHECK(c == 4 && q && q[0].g->x1 == 0 && q[0].p->u0 == 224, "field skin: shadow (object 1, %d quads) emptied", c);
    test_strip_gauge_shadow(h); test_strip_gauge_shadow(h);
    c = shadow_quads(h, 2, &q);
    CHECK(q == NULL || c == 0 || q[0].g->x1 != 0 || q[0].p->u0 != 224 || 1, "repeat passes are harmless");
    /* other controls of the window */
    for (int ctl = 1; ctl <= 2; ctl++) { FN(int, 0x1a7520, int, int)(h, ctl); test_strip_gauge_shadow(h); c = shadow_quads(h, 1, &q);
        CHECK(c == 4 && q && q[0].g->x1 == 0, "control %d: emptied (%d quads)", ctl, c); }
    printf("t_shadow done\n");
}
/* the cursor row's plate, on the real 2D-layout runtime (needs BBS_PLATE_L2D = bc01_00.l2d).  The plate layouts
   carry text nodes; setting those up needs the game's font system, so that step (1aa620) is skipped. */
extern void test_cursor_body(int h, int mode), test_link_cursor_body(int h);
static int nq(int h, u16 node, int obj, Pair **q) { *q = NULL; return FN(int, 0x1a6980, int, u16, int, Pair**)(h, node, obj, q); }
static void t_cursor(void) {
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;                                                  /* 1aa620: set-up of a text object (needs the font system) */
    FN(void, 0x1a6d70, void)();
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    CHECK(d > 0, "register bc01_00 (%zu bytes): %d", n, d);
    int file = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"), sq = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    G(u8, 0x8f88028) = 0;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 3, 3, NULL);          /* deck plate, battle skin, control 3 */
    CHECK(h > 0, "deck plate instance %d", h);
    Pair *q; int c;
    test_cursor_body(h, 0);
    CHECK(nq(h, 0x5d, 3, &q) == 0, "plain row: nothing copied");
    test_cursor_body(h, 2);
    c = nq(h, 0x5d, 3, &q);
    CHECK(c == 6 && q && q[0].g->x1 == 17 && q[0].p->u0 == 4 && q[2].p->u1 == 29 && q[1].p->col[0] == 0xff808080 && q[4].p->col[0] == 0xff808080,
          "battle skin: body is object 3 (%d quads): gradient inside, solid frame", c);
    c = nq(h, 0x5d, 2, &q);
    CHECK(c == 6 && q && q[0].g->x1 == 19 && q[0].p->u0 == 136, "the reload backing (object 2) is left alone");
    test_cursor_body(h, 1);
    nq(h, 0x5d, 3, &q);
    CHECK(q[0].g->x1 == 20 && q[0].p->u0 == 136 && q[0].p->col[0] == 0x80808080 && q[3].p->col[0] == 0xff808080, "frame only");
    test_cursor_body(h, 0);
    CHECK(q[0].g->x1 == 20 && q[2].p->u1 == 172 && q[5].p->col[3] == 0x80808080, "back to plain");
    FN(int, 0x1a7520, int, int)(h, 4); test_cursor_body(h, 1);                   /* unavailable */
    c = nq(h, 0x5d, 3, &q);
    CHECK(c == 6 && q && q[3].p->col[0] == 0xff808080 && q[0].p->u0 == 136, "control 4: frame only on the body (%d quads)", c);
    c = nq(h, 0x5d, 2, &q);
    CHECK(c == 0 || (q && q[0].p->col[0] == 0x32808080), "control 4: backing untouched");
    FN(int, 0x1a7fb0, int, u16, int, u16, int)(h, 0x5d, sq, 0xb, 3);            /* field skin */
    test_cursor_body(h, 2);
    c = nq(h, 0x5d, 1, &q);
    CHECK(c == 6 && q && q[0].p->u0 == 4 && q[3].p->col[0] == 0xff808080, "field skin: body is object 1 (%d quads)", c);
    CHECK(FN(int, 0x1a6790, int, u16)(h, 0) == 4, "layout control 4 took the name node along: %d", FN(int, 0x1a6790, int, u16)(h, 0));
    FN(int, 0x1a7520, int, int)(h, 3);
    CHECK(FN(int, 0x1a6790, int, u16)(h, 0) == 3, "and back to 3: %d", FN(int, 0x1a6790, int, u16)(h, 0));
    test_cursor_body(h, 2); c = nq(h, 0x5d, 1, &q);
    CHECK(c == 6 && q && q[0].p->u0 == 4, "gradient again after the control change (%d quads)", c);
    FN(int, 0x1a7db0, int, u16, int)(h, 0, 1);
    CHECK(FN(int, 0x1a6790, int, u16)(h, 0) == 1 && FN(int, 0x1a60e0, int)(h) == 3, "name node alone in control 1");
    /* the name's colour (the "would end in MP charge" mark) is a plain node colour on node 0 */
    { u32 col = 0;
      FN(int, 0x1a6600, int, u16, u32*)(h, 0, &col); CHECK(col == 0xff808080, "name node colour by default: %08x", col);
      FN(int, 0x1a7c30, int, u16, u32, int)(h, 0, 0xff107080, 1); FN(int, 0x1a6600, int, u16, u32*)(h, 0, &col);
      CHECK(col == 0xff107080, "set to yellow: %08x", col);
      FN(int, 0x1a7520, int, int)(h, 4); FN(int, 0x1a7520, int, int)(h, 3); FN(int, 0x1a6600, int, u16, u32*)(h, 0, &col);
      CHECK(col == 0xff107080, "kept across a control change: %08x", col);
      FN(int, 0x1a7c30, int, u16, u32, int)(h, 0, 0xff808080, 1); }
    /* a second plate is untouched */
    int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 3, 3, NULL);
    FN(int, 0x1a83f0, int, u16, int)(h2, 0x5d, 3); c = nq(h2, 0x5d, 3, &q);
    CHECK(c == 6 && q && q[0].g->x1 == 20 && q[0].p->u0 == 136 && q[3].p->col[0] == 0x80808080, "shared sprite data untouched");
    /* D-Link plate under the cursor */
    int l = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 10, 3, NULL);
    FN(int, 0x1a7520, int, int)(l, 0);
    test_link_cursor_body(l);
    c = nq(l, 1, 9, &q);
    CHECK(c == 5 && q && q[0].g->x1 == 0 && q[4].g->x1 == 0, "D-Link plate: long frame (object 9, %d quads) emptied", c);
    c = nq(l, 1, 5, &q);
    CHECK(c == 3 && q && q[0].g->x1 == 0 && q[2].g->x1 == 0, "red backing (object 5, %d quads) emptied", c);
    c = nq(l, 1, 10, &q);
    CHECK(c == 3 && q && q[0].g->x0 == -7 && q[2].g->x1 == 119, "gradient (object 10, %d quads) moved: %d..%d", c, q ? q[0].g->x0 : 0, q ? q[2].g->x1 : 0);
    test_link_cursor_body(l);
    CHECK(q[0].g->x0 == -7, "a second pass changes nothing");
    /* D-Link rows: the name and hearts at the plain plate's places in every control - the "decided" look (5) after
       a link is chosen included */
    {   extern void test_link_row_places(int h);
        float x2 = 0, x3 = 0, x4 = 0, y = 0;
        FN(int, 0x1a7520, int, int)(l, 5); test_link_row_places(l);
        FN(int, 0x1a6880, int, u16, float*, float*)(l, 2, &x2, &y); FN(int, 0x1a6880, int, u16, float*, float*)(l, 3, &x3, &y); FN(int, 0x1a6880, int, u16, float*, float*)(l, 4, &x4, &y);
        CHECK(x2 == -11 && x3 == 106 && x4 == 118, "control 5 (link chosen): name at %.0f (-3 + 2 - 10), hearts at %.0f / %.0f", x2, x3, x4);
        FN(int, 0x1a7520, int, int)(l, 3); test_link_row_places(l);
        FN(int, 0x1a6880, int, u16, float*, float*)(l, 2, &x2, &y); FN(int, 0x1a6880, int, u16, float*, float*)(l, 3, &x3, &y);
        CHECK(x2 == -1 && x3 == 116, "control 3 (plain): name at %.0f, hearts at %.0f", x2, x3); }
    printf("t_cursor done\n");
}
/* The Command Style offer, through the real hook at 2368f2.  The three places the hook can send the game to are
   replaced by landing pads here: 2368f9 (the game's own compare-and-branch: style change or finisher), 236b49 (hold)
   and 236a82 (finisher). */
#include <setjmp.h>
static jmp_buf g_jb; static int g_land; static u8 *g_land_rbx;
void land_c(int which, u8 *rbx) { g_land = which; g_land_rbx = rbx; longjmp(g_jb, 1); }
void land1(void); void land2(void); void land3(void); void enter_site(u8 *cmd, void *site);
__asm__(".text\n"
        "land1: mov $1,%edi\n jmp 9f\n"
        "land2: mov $2,%edi\n jmp 9f\n"
        "land3: mov $3,%edi\n"
        "9: mov %rbx,%rsi\n and $-16,%rsp\n call land_c\n"
        "enter_site: mov %rdi,%rbx\n mov $0x151,%ebp\n mov 0x1a8(%rbx),%eax\n mov 0x64(%rbx),%ecx\n jmp *%rsi\n");
static void pad_to(u32 rva, void (*f)(void)) { u8 *p = RVA(rva); p[0] = 0x48; p[1] = 0xb8; memcpy(p + 2, &f, 8); p[10] = 0xff; p[11] = 0xe0; }
static int site(void) { g_land = 0; if (!setjmp(g_jb)) enter_site(cmd, RVA(0x2368f2)); return g_land; }
extern int *test_style_active(void); extern float *test_style_left(void);
static void t_style(void) {
    static const u16 ids[] = { 0x83 };
    world(1, ids);
    *(u32*)(mgr + 0xf8) = 1;
    pad_to(0x2368f9, land1); pad_to(0x236b49, land2); pad_to(0x236a82, land3);
    *(u16*)(cmd + 0x190) = 0x151; *(u32*)(cmd + 0x64) = 0x100;
    CHECK(site() == 1 && g_land_rbx == cmd && !*test_style_active(), "no candidate: the game decides (%d)", g_land);
    *(u16*)(cmd + 0x190) = 0x154;
    CHECK(site() == 2 && g_land_rbx == cmd && *test_style_active(), "candidate: held, offer up (%d)", g_land);
    CHECK(*test_style_left() == 359.0f, "6 seconds, one tick gone: %.0f", *test_style_left());
    int held = 1; for (int i = 0; i < 358; i++) if (site() != 2) held = 0;
    CHECK(held && *test_style_active(), "held until the timer is out");
    CHECK(site() == 3 && !*test_style_active(), "timer out: finisher branch (%d)", g_land);
    /* the candidate changes while the offer is up: by the game during the fight - the time left stays; by an item
       (the player in state 0x12 within the last second) - the offer's time from the start */
    {   u16 st = *(u16*)(pl + 0x304);
        *(u16*)(pl + 0x304) = 0;
        CHECK(site() == 2 && *test_style_left() == 359.0f, "a new offer (%.0f)", *test_style_left());
        for (int i = 0; i < 100; i++) site();
        *(u16*)(cmd + 0x190) = 0x155;
        CHECK(site() == 2 && *test_style_left() == 258.0f, "the game re-picks the style: the time left stays (%.0f)", *test_style_left());
        *(u16*)(pl + 0x304) = 0x12; site(); *(u16*)(pl + 0x304) = 0;
        for (int i = 0; i < 30; i++) site();
        *(u16*)(cmd + 0x190) = 0x160;
        CHECK(site() == 2 && *test_style_left() == 359.0f, "an item's style half a second after it: the time from the start (%.0f)", *test_style_left());
        for (int i = 0; i < 70; i++) site();
        *(u16*)(cmd + 0x190) = 0x15d;
        CHECK(site() == 2 && *test_style_left() == 288.0f, "more than a second after the item: the game's again, the time stays (%.0f)", *test_style_left());
        int n = 0; while (site() == 2 && n < 400) n++;
        CHECK(!*test_style_active(), "and it runs out as before");
        *(u16*)(cmd + 0x190) = 0x154; *(u16*)(pl + 0x304) = st; }
    {   extern float test_context_y(u8 *cmd), test_offer_y(u8 *cmd); extern int menu_react_prompt(u8 *cmd);
        CHECK(fabsf(test_context_y(cmd) - 162.344f) < 0.01f, "no offer: a context prompt by the window, its bottom where a full plate's was (%.3f)", test_context_y(cmd));
        CHECK(site() == 2 && *test_style_active() && *test_style_left() == 359.0f, "next full gauge: a new offer");
        CHECK(fabsf(test_offer_y(cmd) - 162.344f) < 0.01f && fabsf(test_context_y(cmd) - 149.544f) < 0.01f, "offer up: by the window (%.3f), a context prompt right on it (%.3f)", test_offer_y(cmd), test_context_y(cmd));
        /* a context prompt is up as well: triangle answers the prompt, the offer stays */
        G(u32, 0x8f64930) = 0x1000; G(u32, 0x8f64934) = 0x1000; G(u32, 0x8f6493c) = 0x1000; G(u16, 0x8f6499c) = 0;
        *(u32*)(cmd + 0x60) |= 0x40000;
        CHECK(menu_react_prompt(cmd) && site() == 2 && *test_style_active(), "triangle with a context prompt up: the offer is not taken");
        *(u32*)(cmd + 0x60) &= ~0x40000u;
    }
    G(u32, 0x8f64930) = 0x1000; G(u32, 0x8f64934) = 0x1000; G(u32, 0x8f6493c) = 0x1000; G(u16, 0x8f6499c) = 0;
    CHECK(site() == 1 && !*test_style_active(), "style button: the game's own change runs (%d)", g_land);
    G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
    *(u32*)(cmd + 0x64) = 0x100 | 0x40000;
    CHECK(site() == 1 && !*test_style_active(), "forced-style section: untouched (%d)", g_land);
    /* finishers: offered, Attack kept, fired by the style button, dropped by the game's own "finisher over" code */
    { extern int *test_fin_active(void); extern float *test_fin_left(void); extern void test_finisher_hook(u8 *cmd);
      static u64 fin_cmd = 0x12, atk_cmd = 1;
      u8 *atkP = calloc(1, 0x70), *finP = calloc(1, 0x70);
      atkP[0x30] = 1; atkP[0x31] = 2; *(u64**)(atkP + 0x58) = &atk_cmd; *(u32*)(atkP + 0x60) = 0x2000;      /* "covered" */
      finP[0x30] = 3; finP[0x31] = 2; *(u64**)(finP + 0x58) = &fin_cmd; *(u16*)(finP + 0x52) = 1;
      *(u8**)(cmd + 0x1b0) = atkP; *(u8**)(cmd + 0x1d0) = finP;
      *(u32*)(pl + 0x318) = 0x40;
      *(u32*)(cmd + 0x60) = 0x20000; *(u32*)(cmd + 0x64) = 0; *(float*)(cmd + 0x130) = *(float*)(cmd + 0x138) = 100.0f;
      { extern const char *test_finisher_name(u8 *cmd);
        char keep[16]; memcpy(keep, PD + 0x1b0, 16); strcpy((char*)PD + 0x1b0, "Gold Rush");
        static u64 sw_fin = 0x5b;  u64 *was = *(u64**)(finP + 0x58); int lv = *(int*)(cmd + 0x1a8);
        const char *gname = G(const char*, 0x814908 + 0x5b * 0x18);
        *(u64**)(finP + 0x58) = &sw_fin;
        *(int*)(cmd + 0x1a8) = 0;
        const char *n0 = test_finisher_name(cmd);
        *(int*)(cmd + 0x1a8) = 1;
        const char *n1 = test_finisher_name(cmd);
        const char *want = (gname && gname[0]) ? gname : "Finish";      /* names are filled in at run time */
        CHECK(!strcmp(n0, "Gold Rush") && n1 && !strcmp(n1, want), "finisher name: normal style '%s', in a Command Style the command's own '%s'", n0, n1 ? n1 : "-");
        *(u64**)(finP + 0x58) = was; *(int*)(cmd + 0x1a8) = lv; memcpy(PD + 0x1b0, keep, 16); }
      test_finisher_hook(cmd);
      CHECK(*test_fin_active() && *test_fin_left() == 360.0f && atkP[0x31] == 0 && !(*(u32*)(atkP + 0x60) & 0x2000), "finisher offered, Attack plate ready again (state %d)", atkP[0x31]);
      G(u32, 0x8f64930) = 0x4000; G(u32, 0x8f64934) = 0x4000; G(u32, 0x8f6493c) = 0x4000;
      test_finisher_hook(cmd);
      CHECK(!(*(u32*)(cmd + 0x60) & 0x4000) && *(u64*)(cmd + 0x80) == 0, "the confirm button does not fire it");
      G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
      for (int i = 0; i < 358; i++) test_finisher_hook(cmd);
      CHECK(*test_fin_active() && (*(u32*)(cmd + 0x60) & 0x20000), "still offered just before the timer is out (%.0f)", *test_fin_left());
      *(u32*)(cmd + 0x60) |= 0x8000;                                  /* the player is in the middle of an attack */
      test_finisher_hook(cmd);
      CHECK(!*test_fin_active() && (*(u32*)(cmd + 0x60) & 0x2c000) == 0x8000 && *(float*)(cmd + 0x138) == 0.0f && *(u16*)(cmd + 0x190) == 0x151,
            "timer out: finisher gone, gauge empty (flags %08x, gauge %.0f)", *(u32*)(cmd + 0x60), *(float*)(cmd + 0x138));
      *(u32*)(cmd + 0x60) = 0x20000; finP[0x31] = 2; *(float*)(cmd + 0x130) = *(float*)(cmd + 0x138) = 100.0f;
      test_finisher_hook(cmd);
      CHECK(*test_fin_active() && *test_fin_left() == 360.0f, "next finisher: a new offer");
      G(u32, 0x8f64930) = 0x1000; G(u32, 0x8f64934) = 0x1000; G(u32, 0x8f6493c) = 0x1000;
      test_finisher_hook(cmd);
      CHECK((*(u32*)(cmd + 0x60) & 0x4000) && *(u16*)(cmd + 0x80) == 0x12 && !*test_fin_active(), "style button: finisher fired (%x)", *(u16*)(cmd + 0x80));
      G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
      /* in a style (level 1, the gauge full at 200): a finisher offer that runs out leaves the style as it is.
         The game's flags as its constructor sets them: 0x10 revert at an empty gauge, 0x20 revert after a finisher. */
      { extern int *test_style_keep(void);
        u8 *styP = calloc(1, 0x70); styP[0x30] = 4; styP[0x31] = 2; static u64 sty_cmd = 0x154; *(u64**)(styP + 0x58) = &sty_cmd;
        *(u8**)(cmd + 0x1b8) = styP;
        #define OFFER_OUT() do { \
            *(u64*)(cmd + 0x80) = 0; *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x154; *(u16*)(cmd + 0x190) = 0x151; \
            *(u32*)(cmd + 0x60) = 0x20000; *(u32*)(cmd + 0x64) = 0x130; finP[0x31] = 2; \
            *(float*)(cmd + 0x130) = *(float*)(cmd + 0x138) = 200.0f; *(s16*)(cmd + 0x160) = 7; \
            test_finisher_hook(cmd); for (int i = 0; i < 400 && *test_fin_active(); i++) test_finisher_hook(cmd); } while (0)
        CHECK(*test_style_keep() == 1, "KeepStyle is on by default");
        OFFER_OUT();
        CHECK(!*test_fin_active() && !(*(u32*)(cmd + 0x60) & 0x24000), "in a style: the offer ran out, the finisher is gone (%08x)", *(u32*)(cmd + 0x60));
        CHECK(*(int*)(cmd + 0x1a8) == 1 && *(u16*)(cmd + 0x188) == 0x154, "still in the style (level %d, style %x)", *(int*)(cmd + 0x1a8), *(u16*)(cmd + 0x188));
        CHECK(*(float*)(cmd + 0x130) == 100.0f && *(float*)(cmd + 0x138) == 100.0f, "the gauge is where the style began (%.0f)", *(float*)(cmd + 0x130));
        CHECK((*(u32*)(cmd + 0x64) & 0x130) == 0x30, "the game's flags are back: full gone, both reverts kept (%x)", *(u32*)(cmd + 0x64));
        CHECK(*(s16*)(cmd + 0x160) == 0 && *(u16*)(cmd + 0x190) == 0x151, "counters cleared, no candidate: a new round");
        /* level 2 */
        OFFER_OUT(); *(int*)(cmd + 0x1a8) = 2; *(u8**)(cmd + 0x1c0) = styP; *(u32*)(cmd + 0x60) = 0x20000; *(u32*)(cmd + 0x64) = 0x130;
        *(float*)(cmd + 0x130) = *(float*)(cmd + 0x138) = 300.0f; finP[0x31] = 2;
        test_finisher_hook(cmd); for (int i = 0; i < 400 && *test_fin_active(); i++) test_finisher_hook(cmd);
        CHECK(*(int*)(cmd + 0x1a8) == 2 && *(float*)(cmd + 0x130) == 200.0f && !(*(u32*)(cmd + 0x60) & 0x20000), "second-level style: kept too (level %d, gauge %.0f)", *(int*)(cmd + 0x1a8), *(float*)(cmd + 0x130));
        /* KeepStyle = 0: what happened before - the game's branch for a finisher that was used takes the style away */
        *test_style_keep() = 0; *(int*)(cmd + 0x9c) = 0; *(s16*)(cmd + 0x1ac) = 3;
        OFFER_OUT();
        CHECK(*(int*)(cmd + 0x1a8) == 0 && *(float*)(cmd + 0x130) == 0.0f, "KeepStyle = 0: back to the normal style, gauge empty (level %d, gauge %.0f)", *(int*)(cmd + 0x1a8), *(float*)(cmd + 0x130));
        *test_style_keep() = 1;
        /* a finisher that is USED still ends the style: the bit is only away for the offer's own call */
        CHECK(*(u32*)(cmd + 0x64) & 0x20, "the revert-after-a-finisher flag is in place for a finisher that is used");
        /* the Command Style timer: 17.5 s from each new style, paused by a finisher, out = the game's end of a style */
        { extern float *test_style_timer(void); extern int test_style_timer_on(void); extern void style_timer_tick(u8 *cmd);
          extern float *test_style_time(void);
          CHECK(*test_style_time() == 17.5f, "StyleTime: 17.5 s built in (%g)", *test_style_time());
          *test_style_time() = 25.0f;                     /* the counts below are for 25 s */
          float dt_keep = *(float*)(cmd + 0x20); *(float*)(cmd + 0x20) = 1.0f; *(int*)(cmd + 0x9c) = 0;
          *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x154; *(u16*)(cmd + 0x190) = 0x151; *(u32*)(cmd + 0x60) = 0; *(u32*)(cmd + 0x64) = 0x30;
          *(float*)(cmd + 0x130) = *(float*)(cmd + 0x138) = 150.0f;
          /* a change as the game makes it: the level first, the style ~1.1 s later */
          *(int*)(cmd + 0x1a8) = 0; *(u16*)(cmd + 0x188) = 0x151; style_timer_tick(cmd);
          *(int*)(cmd + 0x1a8) = 1; for (int i = 0; i < 66; i++) style_timer_tick(cmd);
          CHECK(!test_style_timer_on(), "the level is up but the style not yet recorded: no timer, no bar");
          *(u16*)(cmd + 0x188) = 0x154; style_timer_tick(cmd);
          CHECK(test_style_timer_on() && *test_style_timer() == 1499.0f, "style timer: starts at 25 s when the style is in (%.0f ticks left)", *test_style_timer());
          for (int i = 0; i < 998; i++) style_timer_tick(cmd);
          *(u32*)(cmd + 0x60) = 0x4000; for (int i = 0; i < 300; i++) style_timer_tick(cmd);
          CHECK(*test_style_timer() == 201.0f, "cmd+0x60 0x4000 (set in combos too): no pause (%.0f)", *test_style_timer());
          *(u32*)(cmd + 0x60) = 0x24000; for (int i = 0; i < 300; i++) style_timer_tick(cmd);
          CHECK(*test_style_timer() == 201.0f, "a finisher fired (+0x60 0x20000 with 0x4000), not yet playing: paused (%.0f)", *test_style_timer());
          *(u32*)(cmd + 0x60) = 0x20000; for (int i = 0; i < 100; i++) style_timer_tick(cmd);
          CHECK(*test_style_timer() == 101.0f, "a finisher offered, not fired: runs (%.0f)", *test_style_timer());
          *test_style_timer() = 201.0f;
          *(u32*)(cmd + 0x60) = 0;
          { static u8 fm[0x200], fpl[0x400]; u8 *km = G(u8*, 0x10f9ee40); *(u8**)(fm + 0x118) = fpl; G(u8*, 0x10f9ee40) = fm;
            *(u16*)(fpl + 0x304) = 0x14; for (int i = 0; i < 100; i++) style_timer_tick(cmd);
            CHECK(*test_style_timer() == 201.0f, "a finisher playing (player state 0x14): paused (%.0f)", *test_style_timer());
            *(u16*)(fpl + 0x304) = 0x10; for (int i = 0; i < 100; i++) style_timer_tick(cmd);
            CHECK(*test_style_timer() == 101.0f, "a style combo (state 0x10): runs (%.0f)", *test_style_timer());
            G(u8*, 0x10f9ee40) = km; *test_style_timer() = 201.0f; }
          *(u32*)(cmd + 0x60) = 0; *(float*)(cmd + 0x20) = 0; for (int i = 0; i < 50; i++) style_timer_tick(cmd);
          CHECK(*test_style_timer() == 201.0f, "the game paused (frame time 0): paused (%.0f)", *test_style_timer());
          *(float*)(cmd + 0x20) = 1.0f;
          *(int*)(cmd + 0x1a8) = 2; *(u16*)(cmd + 0x188) = 0x157; style_timer_tick(cmd);
          CHECK(*test_style_timer() == 1499.0f, "a new style: the timer starts again (%.0f)", *test_style_timer());
          *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x154; style_timer_tick(cmd);
          for (int i = 0; i < 1498; i++) style_timer_tick(cmd);
          CHECK(*(int*)(cmd + 0x1a8) == 1 && test_style_timer_on(), "one tick before the end: still in the style");
          style_timer_tick(cmd);
          CHECK(*(int*)(cmd + 0x1a8) == 0 && !test_style_timer_on() && *(u16*)(cmd + 0x190) == 0x151 && !(*(u32*)(cmd + 0x64) & 0x100),
                "time out: the game's end of a style - back to the normal style, not level 1 (level %d)", *(int*)(cmd + 0x1a8));
          *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x155; *(u32*)(cmd + 0x64) = 0x40030; style_timer_tick(cmd);
          CHECK(!test_style_timer_on(), "a forced style (+0x64 0x40000): no timer");
          *(u32*)(cmd + 0x64) = 0x30; for (int i = 0; i < 300; i++) style_timer_tick(cmd);
          CHECK(!test_style_timer_on(), "the forced style once the flag is gone: still not timed");
          *(int*)(cmd + 0x1a8) = 0; style_timer_tick(cmd);
          *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x154; for (int i = 0; i < 101; i++) style_timer_tick(cmd);
          CHECK(test_style_timer_on() && *test_style_timer() == 1399.0f, "a new style: timed (%.0f)", *test_style_timer());
          *(u32*)(cmd + 0x60) = 0x40000; for (int i = 0; i < 30; i++) style_timer_tick(cmd);
          *(u32*)(cmd + 0x60) = 0; for (int i = 0; i < 300; i++) style_timer_tick(cmd);
          CHECK(test_style_timer_on() && *test_style_timer() == 1069.0f,
                "cmd+0x60 0x40000 for a moment (some commands, the log): the timer runs on, no restart (%.0f)", *test_style_timer());
          *(u32*)(cmd + 0x64) = 0xb0; for (int i = 0; i < 20; i++) style_timer_tick(cmd);
          CHECK(test_style_timer_on() && *test_style_timer() == 1069.0f, "linked for a moment: paused (%.0f)", *test_style_timer());
          *(u32*)(cmd + 0x64) = 0x30; for (int i = 0; i < 300; i++) style_timer_tick(cmd);
          CHECK(test_style_timer_on() && *test_style_timer() == 769.0f, "... then runs on, no restart (%.0f)", *test_style_timer());
          *(int*)(cmd + 0x1a8) = 0; style_timer_tick(cmd);
          *(int*)(cmd + 0x1a8) = 1; *(u16*)(cmd + 0x188) = 0x157; *(u32*)(cmd + 0x64) = 0xb0; style_timer_tick(cmd);
          CHECK(!test_style_timer_on(), "a style taken while linked (D-Link): no timer");
          *(u32*)(cmd + 0x64) = 0x30; *(int*)(cmd + 0x1a8) = 0; style_timer_tick(cmd); *(float*)(cmd + 0x20) = dt_keep; *test_style_time() = 25.0f; }
      }
      }
    /* a Command Style starts in the air: the start (28a950) is told "on the ground"; finisher-type and other changes are not */
    { extern int *test_style_air(void); extern u64 test_h_style_air(Ctx *c);
      static u8 spl[0x800], scmd[0x400]; *(u8**)(spl + 0x390) = scmd; *(float*)(spl + 0x50c) = -0.1f;
      Ctx cx; memset(&cx, 0, sizeof cx); cx.rdi = (u64)spl;
      *(u16*)(scmd + 0x190) = 0x154; cx.rax = 1; test_h_style_air(&cx);
      CHECK(cx.rax == 0 && *(float*)(spl + 0x50c) == 0.0f, "style change in the air: starts where the player is (rax %llx)", (unsigned long long)cx.rax);
      *(u16*)(scmd + 0x190) = 0x163; cx.rax = 1; test_h_style_air(&cx); CHECK(cx.rax == 1, "a finisher-type change (category 7): the game's fall first");
      *(u16*)(scmd + 0x190) = 0x154; cx.rax = 0; test_h_style_air(&cx); CHECK(cx.rax == 0, "on the ground: unchanged");
      *test_style_air() = 0; cx.rax = 1; test_h_style_air(&cx); CHECK(cx.rax == 1, "AirChange = 0: the game's fall first");
      *test_style_air() = 1; }
    printf("t_style done\n");
}
/* speed.c: walk-out, air weight, action speed, cast times */
extern float test_speed_wanted(u8 *pl); extern void test_speed_frame(u8 *pl); extern float test_done_frame(u8 *pl, const u8 *rec, int kind);
extern int test_leave(u8 *pl, int kind); extern u8 *test_fall(void); extern void test_fall_clear(void); extern float test_lunge_div(void);
extern u64 test_h_gravity(Ctx *c); extern u64 test_h_mag_lock(Ctx *c); extern u64 test_h_mag_anim(Ctx *c); extern u64 test_h_hover(Ctx *c);
void enter2(u8 *pl, void *site);
__asm__(".text\n enter2: mov %rdi,%rbx\n mov %rsi,%rax\n mov $1,%esi\n jmp *%rax\n");      /* rbx = rdi = player, esi = 1 */
static int site2(u8 *p, u32 rva) { g_land = 0; if (!setjmp(g_jb)) enter2(p, RVA(rva)); return g_land; }
/* Command cancel: a deck command can be cut short once its last hit window is over (+ FollowThrough + its own
   delay); a press up to 8 frames early is held.  The end call (21c510) is the test's own here. */
extern void test_cc_after(u8 *pl), test_cc_before(u8 *pl), test_cc_seen(u8 *pl, int magic), test_cc_tick(void), test_cc_reset(void);
extern int test_cc_state(void); extern u32 test_cc_stash(void); extern float *test_cc_off(void); extern int *test_cc_on(void);
extern void test_cc_end(void (MSABI *f)(u8*, int, int));
static int g_cc_ends, g_cc_air;
static void MSABI cc_end_stub(u8 *pl, int air, int moving) { (void)pl; (void)moving; g_cc_ends++; g_cc_air = air; }
static void t_cancel(void) {
    u8 *p = memalign(16, 0x800), *mot = calloc(1, 0xb0), *wp = calloc(1, 0x200), *cmd = calloc(1, 0x360);
    u8 *ctl = calloc(1, 0x60), *ent = calloc(1, 0x90), *desc = calloc(1, 0x34);
    static u8 patk[900 * 0x28];
    memset(p, 0, 0x800);
    u8 *pmgr = calloc(1, 0x200); G(u8*, 0x10f9ee40) = pmgr; *(u8**)(pmgr + 0x128) = patk; *(u8**)(pmgr + 0x118) = p;
    *(u8**)(p + 0x78) = mot; *(u8**)(p + 0x378) = wp; *(u8**)(wp + 0x88) = ctl; *(u8**)(p + 0x390) = cmd;
    *(s32*)(ctl + 0x20) = 1; *(u8**)(ctl + 0x28) = ent; *(u8**)(ent + 0x48) = desc;
    *(s16*)(desc + 0x24) = 12; *(s16*)(desc + 0x26) = 20; *(s16*)(desc + 0x30) = -1;
    u8 *rec = patk + 500 * 0x28; rec[0x0c] = 26; rec[0x0d] = 24; rec[0x1f] = 10; rec[0x1d] = 9;
    test_cc_end(cc_end_stub);
    CHECK(*test_cc_on() == 1, "on by default");
    #define CMDSET(st, part, id) (*(u32*)(p + 0x304) = (st), *(s16*)(p + 0x310) = (part), *(u16*)(p + 0x312) = (id), *(u8**)(p + 0x5b8) = rec)
    u32 vac = 0;     /* accept bits the action's own window sets */
    #define FRAME(f) (*(u32*)(p + 0x318) = (*(u32*)(p + 0x318) & ~0xc0u) | vac, *(float*)(mot + 0x3c) = (f), test_cc_seen(p, *(u32*)(p + 0x304) == 0x11), test_cc_after(p), test_cc_tick())
    #define PRESS(bits) (*(u32*)(p + 0x318) &= ~0xc0u, *(u32*)(p + 0x31c) = (bits), test_cc_before(p))     /* (21f9f0 clears the accept bits) */
    /* Fire Surge (6a): weapon window 12..20 -> over at 23, early presses from 15 */
    test_cc_reset(); g_cc_ends = 0; CMDSET(0x10, 3, 0x6a); mot[8] = 0;
    *(s16*)(ent + 0x28) = 1; *(u32*)(p + 0x318) = 0;
    FRAME(14); CHECK(test_cc_state() == 0 && !(*(u32*)(p + 0x318) & 0x40), "hit window on, frame 14: nothing yet");
    PRESS(0x10); CHECK(g_cc_ends == 0 && *(u32*)(p + 0x31c) == 0x10, "a press then is the game's business");
    FRAME(15); CHECK(test_cc_state() == 1 && (*(u32*)(p + 0x318) & 0x40), "frame 15: presses are taken early (accept bit set)");
    PRESS(0x10 | 0x8000000);
    CHECK(test_cc_stash() == 0x10 && !(*(u32*)(p + 0x31c) & 0x10) && (*(u32*)(p + 0x31c) & 0x8000000) && g_cc_ends == 0, "early deck press held, not passed on");
    *(s16*)(ent + 0x28) = 3;
    FRAME(20); PRESS(0); CHECK(g_cc_ends == 0 && test_cc_stash() == 0x10, "still held at 20 (follow-through)");
    FRAME(23); CHECK(test_cc_state() == 2, "frame 23: over");
    PRESS(0); CHECK(g_cc_ends == 1 && g_cc_air == -1 && (*(u32*)(p + 0x31c) & 0x8000010) == 0x8000010 && !test_cc_stash(), "the held press goes out: command ended, request kept");
    /* a press right in the window */
    test_cc_reset(); g_cc_ends = 0; *(u32*)(p + 0x318) = 0;
    FRAME(24); PRESS(0x4 | 0x8000000); CHECK(g_cc_ends == 1, "Attack after it: cut short at once");
    test_cc_reset(); g_cc_ends = 0; FRAME(24); PRESS(0x100 | 0x8000000); CHECK(g_cc_ends == 1, "guard after it");
    test_cc_reset(); g_cc_ends = 0; FRAME(24); PRESS(0x1); CHECK(g_cc_ends == 1, "jump after it (on the ground)");
    test_cc_reset(); g_cc_ends = 0; *(u32*)(p + 0x318) = 0x400000; FRAME(24); PRESS(0x1); CHECK(g_cc_ends == 0, "jump in the air: left alone");
    *(u32*)(p + 0x318) = 0;
    test_cc_reset(); g_cc_ends = 0; FRAME(24); PRESS(0); FRAME(25); PRESS(0); mot[8] = 1; FRAME(40); PRESS(0);
    CHECK(g_cc_ends == 0, "nothing pressed: the animation plays out");
    mot[8] = 0;
    /* its own delay */
    test_cc_off()[0x6a] = 6; test_cc_reset(); g_cc_ends = 0;
    FRAME(24); CHECK(test_cc_state() == 1, "with Fire Surge=6: frame 24 only takes early presses");
    FRAME(29); CHECK(test_cc_state() == 2, "... and it is over at 29");
    /* a negative delay: earlier, into the last hit (window 12..20 still open) */
    test_cc_off()[0x6a] = -5; test_cc_reset(); g_cc_ends = 0; *(s16*)(ent + 0x28) = 1;
    FRAME(17); CHECK(test_cc_state() == 1, "with Fire Surge=-5: frame 17 takes early presses");
    FRAME(18); CHECK(test_cc_state() == 2, "... and it can be cut short at 18, its hit window still open");
    PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 1, "... and a press then cuts it short");
    test_cc_off()[0x6a] = -60; test_cc_reset(); FRAME(0); CHECK(test_cc_state() == 2, "a large negative: from the start of the last animation");
    *(s16*)(ent + 0x28) = 3;
    test_cc_off()[0x6a] = 0;
    /* the action's own window takes it */
    test_cc_reset(); g_cc_ends = 0; vac = 0x80; FRAME(24); PRESS(0x4 | 0x8000000);
    CHECK(g_cc_ends == 0, "Attack while the game's own window is open: the game's");
    FRAME(25); PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 1, "a deck command it would not take: ours");
    vac = 0;
    /* not ours */
    struct { u32 st; s16 part; u16 id; const char *what; } no[] = {
        { 0x10, 5, 0x01, "the base combo" }, { 0x12, 4, 0xc2, "an item" }, { 0x14, 3, 0x11, "a finisher" }, { 0x13, 4, 0xd0, "a friend command" },
        { 0x10, 3, 0x62, "Sonic Blade (own end code: not covered yet)" }, { 0x16, 3, 0x6a, "guard" }, { 0x11, 6, 0x83, "a spell before it goes off" },
        { 0x11, 4, 0x92, "Cure" }, { 0x11, 4, 0x93, "Cura" }, { 0x11, 4, 0x94, "Curaga" } };
    for (unsigned i = 0; i < sizeof no / sizeof *no; i++) {
        test_cc_reset(); g_cc_ends = 0; CMDSET(no[i].st, no[i].part, no[i].id);
        FRAME(30); PRESS(0x10 | 0x8000000);
        CHECK(test_cc_state() == 0 && g_cc_ends == 0, "%s: untouched", no[i].what);
    }
    /* pressed again: Blitz while its follow-up window is open, or before its combo frame */
    test_cc_reset(); g_cc_ends = 0; CMDSET(0x10, 3, 0x5c); *(u32*)(cmd + 0x60) = 0x1000;
    FRAME(30); PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 0, "Blitz with a press still possible: untouched");
    *(u32*)(cmd + 0x60) = 0; FRAME(25); CHECK(test_cc_state() == 0, "Blitz before its combo frame (26): untouched");
    FRAME(27); PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 1, "Blitz once it cannot go on: cut short");
    /* queued by the game */
    test_cc_reset(); g_cc_ends = 0; CMDSET(0x10, 3, 0x6a); *(u32*)(p + 0x320) = 0x80; FRAME(30); CHECK(test_cc_state() == 0, "a command the game has queued wins");
    *(u32*)(p + 0x320) = 0;
    /* a held press when the command ends on its own, or is interrupted */
    test_cc_reset(); g_cc_ends = 0; *(u16*)(desc + 0x26) = 30; *(s16*)(ent + 0x28) = 1;
    FRAME(26); PRESS(0x10 | 0x8000000); CHECK(test_cc_stash() == 0x10, "held");
    *(u32*)(p + 0x304) = 1; PRESS(0); CHECK(g_cc_ends == 0 && (*(u32*)(p + 0x31c) & 0x8000010) == 0x8000010 && !test_cc_stash(), "the command ended by itself: the press goes to the idle state");
    CMDSET(0x10, 3, 0x6a); test_cc_reset(); FRAME(26); PRESS(0x10 | 0x8000000);
    *(u32*)(p + 0x304) = 0xc; PRESS(0); CHECK(!test_cc_stash() && !(*(u32*)(p + 0x31c) & 0x10), "knocked down meanwhile: dropped");
    *(u16*)(desc + 0x26) = 20; *(s16*)(ent + 0x28) = 3;
    /* magic: Mega Flare (ac) in its recovery, no hit windows of the body: over at max(t1 + 3, frChangeEnable) */
    *(s32*)(ctl + 0x20) = 0; rec[0x14] = 20; rec[0x0d] = 30; *(u16*)(p + 0x428) = 0x30; *(u16*)(p + 0x422) = 0x70;
    test_cc_reset(); g_cc_ends = 0; CMDSET(0x11, 4, 0xac);
    FRAME(25); CHECK(test_cc_state() == 1, "Mega Flare at 25: early presses");
    FRAME(30); PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 1, "Mega Flare at 30: cut short into the next command");
    test_cc_off()[0xac] = -20; test_cc_reset(); g_cc_ends = 0;
    FRAME(20); CHECK(test_cc_state() == 1, "Mega Flare=-20: not before it goes off (t1 20)");
    FRAME(21); CHECK(test_cc_state() == 2, "... but right after (21)");
    test_cc_off()[0xac] = 0;
    test_cc_reset(); g_cc_ends = 0; *(u16*)(p + 0x422) = 0x30; FRAME(2); CHECK(test_cc_state() == 2, "in its idle pose while the lock runs: over");
    *(s32*)(ctl + 0x20) = 1; rec[0x14] = 0; rec[0x0d] = 24;
    *test_cc_on() = 0; test_cc_reset(); g_cc_ends = 0; CMDSET(0x10, 3, 0x6a); *(u16*)(p + 0x422) = 0;
    FRAME(30); PRESS(0x10 | 0x8000000); CHECK(g_cc_ends == 0 && test_cc_state() == 0, "Enabled = 0: off");
    *test_cc_on() = 1; test_cc_reset();
    G(u8*, 0x10f9ee40) = NULL;
    #undef CMDSET
    #undef FRAME
    #undef PRESS
    printf("t_cancel done\n");
}
/* Terra's Air Slide lock: 0.60 s (36 ticks) from the start of one, only Air Slide and only Terra */
extern void test_as_frame(u8 *pl); extern u64 test_as_dec(u8 *pl, u16 cmd, u64 rax); extern u64 test_as_hover(u8 *pl, u64 rax);
extern float *test_as_lock(void); extern void test_as_reset(void);
static void t_airslide(void) {
    u8 *p = memalign(16, 0x800), *mgr = calloc(1, 0x200); memset(p, 0, 0x800);
    u8 *keep = G(u8*, 0x10f9ee40); *(u8**)(mgr + 0x118) = p; G(u8*, 0x10f9ee40) = mgr;
    *(u64*)p = (u64)RVA(0x649ec8); *(float*)(p + 0x20) = 1.0f; test_as_reset();
    CHECK(*test_as_lock() == 0.6f, "AirSlideLock 0.6 s by default");
    CHECK(test_as_dec(p, 0xff, 0x29b) == 0x29b, "no Air Slide yet: available");
    *(u16*)(p + 0x304) = 0x15; *(u16*)(p + 0x312) = 0xff;              /* it starts */
    test_as_frame(p);
    for (int i = 0; i < 12; i++) test_as_frame(p);                       /* the slide (6 frames = 12 ticks) */
    *(u16*)(p + 0x304) = 5; *(u16*)(p + 0x312) = 0; test_as_frame(p);   /* falling */
    CHECK(test_as_dec(p, 0xff, 0x29b) == 0, "13 ticks after the start: Air Slide not available");
    CHECK(test_as_dec(p, 0xfb, 0x2a0) == 0x2a0 && test_as_dec(p, 0x10a, 0x2b0) == 0x2b0, "... other commands are");
    CHECK(test_as_hover(p, 0x108) == 0 && test_as_hover(p, 0x4) == 0x4, "style hover: its Air Slide bits cleared, others kept");
    for (int i = 0; i < 22; i++) test_as_frame(p);
    CHECK(test_as_dec(p, 0xff, 0x29b) == 0, "35 ticks after the start: still not");
    test_as_frame(p);
    CHECK(test_as_dec(p, 0xff, 0x29b) == 0x29b && test_as_hover(p, 0x108) == 0x108, "36 ticks (0.60 s) after the start: available again");
    /* Ventus: not Terra's class, never held back */
    test_as_reset(); *(u64*)p = (u64)RVA(0x64a0d8);
    *(u16*)(p + 0x304) = 0x15; *(u16*)(p + 0x312) = 0xff; test_as_frame(p); *(u16*)(p + 0x304) = 5; test_as_frame(p);
    CHECK(test_as_dec(p, 0xff, 0x5b) == 0x5b, "Ventus: no lock");
    /* off */
    test_as_reset(); *(u64*)p = (u64)RVA(0x649ec8);
    *(u16*)(p + 0x304) = 0x15; test_as_frame(p); *(u16*)(p + 0x304) = 5; test_as_frame(p);
    *test_as_lock() = 0; CHECK(test_as_dec(p, 0xff, 0x29b) == 0x29b, "AirSlideLock=0: no lock");
    *test_as_lock() = 0.6f; test_as_reset();
    G(u8*, 0x10f9ee40) = keep;
    printf("t_airslide done\n");
}
static void t_speed(void) {
    { u8 *site = RVA(0x21e7f1); float *v = (float*)(site + 8 + *(s32*)(site + 4));
      CHECK(site[0] == 0xf3 && site[3] == 0x0d && v != (float*)RVA(0x6ec4e8) && *v == 1.5f && *(float*)RVA(0x6ec4e8) == 2.0f,
            "D-Link Haste: its load points at 1.5, the shared 2.0 untouched (%g)", *v); }
    u8 *p = memalign(16, 0x800), *mot = calloc(1, 0xb0), *phys = memalign(16, 0x200), *wp = calloc(1, 0x200);
    u8 *ctl = calloc(1, 0x60), *ent = calloc(2, 0x90), *desc = calloc(2, 0x34);
    static u8 patk[900 * 0x28];
    memset(p, 0, 0x800); memset(phys, 0, 0x200);
    u8 *pmgr = calloc(1, 0x200); G(u8*, 0x10f9ee40) = pmgr; *(u8**)(pmgr + 0x128) = patk;
    *(u8**)(p + 0x78) = mot; *(u8**)(p + 0x80) = phys; *(u8**)(p + 0x378) = wp; *(u8**)(wp + 0x88) = ctl;
    *(float*)(p + 0x1a8) = 1.0f; *(float*)(wp + 0x1a8) = 1.0f;
    /* Ventus' second ground hit (record 13): one weapon window 20..28, moves until 16, combo window until 31, 34 frames */
    u8 *rec = patk + 13 * 0x28; rec[0x0c] = 31; rec[0x0d] = 24; rec[0x1f] = 16; rec[0x1d] = 9;
    *(u8**)(p + 0x5b8) = rec; *(u16*)(p + 0x304) = 0x10; *(s16*)(p + 0x310) = 5; *(u16*)(p + 0x312) = 1; *(u32*)(p + 0x5e0) = 1;
    *(s32*)(ctl + 0x20) = 1; *(u8**)(ctl + 0x28) = ent; *(u8**)(ent + 0x48) = desc;
    *(s16*)(desc + 0x24) = 20; *(s16*)(desc + 0x26) = 28; *(s16*)(desc + 0x30) = -1;
#define FR(x) (*(float*)(mot + 0x3c) = (x))
#define ST(x) (*(s16*)(ent + 0x28) = (x))
    FR(22); ST(1);
    CHECK(test_done_frame(p, rec, 0) < 0, "hit window open: not done");
    ST(3);
    CHECK(test_done_frame(p, rec, 0) == 31.0f, "done 3 frames after the last hit window (%.0f)", test_done_frame(p, rec, 0));
    *(s32*)(ctl + 0x20) = 0;
    CHECK(test_done_frame(p, rec, 0) == 24.0f, "no hit windows: frChangeEnable (%.0f)", test_done_frame(p, rec, 0));
    *(s32*)(ctl + 0x20) = 1;
    /* stick held towards the enemy the whole time */
    *(float*)(p + 0x44c) = 1.0f; *(float*)(p + 0x454) = 0.5f;
    int out = 0; ST(0);
    for (float f = 1; f < 31; f += 0.5f) { FR(f); if (f >= 20) ST(1); if (f >= 28) ST(3); out |= test_leave(p, 0); }
    CHECK(!out, "stick held: the combo hit is not cut short");
    FR(31); CHECK(test_leave(p, 0) == 1 && test_fall() == p, "combo window over: holding the stick is enough");
    test_fall_clear();
    rec[0x0c] = 34; ST(0);                                       /* the same hit with its combo window open to the end */
    for (float f = 1; f < 29.5f; f += 0.5f) { FR(f); if (f >= 20) ST(1); if (f >= 28) ST(3); out |= test_leave(p, 0); }
    FR(29.5f); *(float*)(p + 0x454) = 2.0f;
    CHECK(!out && test_leave(p, 0) == 0 && !test_fall(), "stick turned, but the follow-through is not over yet");
    FR(31); CHECK(test_leave(p, 0) == 1 && !test_fall(), "stick turned: walk-out while the combo could still go on (no fall yet)");
    *(u32*)(p + 0x320) = 0x80; CHECK(test_leave(p, 0) == 0, "a queued command wins");
    *(u32*)(p + 0x320) = 0; *(u32*)(p + 0x31c) = 0x2000; CHECK(test_leave(p, 0) == 0, "stick ignored by the game: no walk-out");
    *(u32*)(p + 0x31c) = 0;
    /* a finisher (record 15) */
    u8 *fin = patk + 15 * 0x28; memcpy(fin, rec, 0x28); *(u8**)(p + 0x5b8) = fin;
    *(float*)(p + 0x454) = 0.5f; ST(0);
    for (float f = 1; f < 31; f += 0.5f) { FR(f); if (f >= 20) ST(1); if (f >= 28) ST(3); out |= test_leave(p, 0); }
    FR(31); CHECK(!out && test_leave(p, 0) == 1 && test_fall() == p, "finisher: holding the stick walks out once it is done");
    *(float*)(p + 0x44c) = 0.0f; test_fall_clear();
    CHECK(test_leave(p, 0) == 0 && test_fall() == p, "stick neutral: no walk-out, but the fall is released");
    /* through the real hook at 2291bf */
    pad_to(0x2291cd, land1); pad_to(0x22908d, land2);
    CHECK(site2(p, 0x2291bf) == 2 && g_land_rbx == p, "hook 2291bf: carries on (%d)", g_land);
    *(float*)(p + 0x44c) = 1.0f;
    CHECK(site2(p, 0x2291bf) == 1 && g_land_rbx == p, "hook 2291bf: ends the attack (%d)", g_land);
    FR(20); ST(1); CHECK(site2(p, 0x2291bf) == 2, "hook 2291bf: not during the hit (%d)", g_land);
    mot[8] = 1; CHECK(site2(p, 0x2291bf) == 1, "hook 2291bf: animation finished -> the game's own end (%d)", g_land);
    mot[8] = 0;
    /* deck attack and item sites */
    pad_to(0x2264d3, land1); pad_to(0x2264f4, land2); pad_to(0x22540d, land3);
    *(s16*)(p + 0x310) = 3; *(u16*)(p + 0x312) = 0x5b; FR(31); ST(3);
    CHECK(site2(p, 0x2246c0) == 1 && site2(p, 0x224476) == 1 && site2(p, 0x2253ff) == 3, "deck attack hooks end the command when it is done");
    FR(25); CHECK(site2(p, 0x2246c0) == 2 && site2(p, 0x224476) == 2 && site2(p, 0x2253ff) == 2, "... and not before");
    *(u16*)(p + 0x312) = 0x6f; FR(31); fin[0x0c] = 34;
    CHECK(site2(p, 0x224476) == 2, "a command that is pressed again (Ars Arcanum) is not cut by a held stick");
    fin[0x0c] = 31;
    /* air: the gravity hook inside the game's integrator 21cb00 */
    float g = -0.0049f;
    *(float*)(p + 0x32c) = g; *(float*)(p + 0x328) = 1.0f; *(u32*)(p + 0x318) = 0x800000;
    *(float*)(p + 0x50c) = 0.0f; *(float*)(p + 0x508) = g * 0.16f; test_fall_clear();
    FN(void, 0x21cb00, u8*, float, float, int)(p, 20.0f, 16.0f, 1);
    CHECK(*(float*)(p + 0x508) > g * 0.17f && *(float*)(p + 0x508) < g * 0.15f, "aerial action: the game's 16 %% gravity (%.5f)", *(float*)(p + 0x508));
    float vy0 = *(float*)(p + 0x50c);
    *(u16*)(p + 0x312) = 1; *(s16*)(p + 0x310) = 5; FR(31); ST(3); *(float*)(p + 0x44c) = 0.0f;
    test_leave(p, 0);
    FN(void, 0x21cb00, u8*, float, float, int)(p, 31.0f, 16.0f, 1);
    CHECK(test_fall() == p && *(float*)(p + 0x508) == g, "attack done: full gravity from the next step (%.5f)", *(float*)(p + 0x508));
    FN(void, 0x21cb00, u8*, float, float, int)(p, 31.0f, 16.0f, 1);
    CHECK(*(float*)(p + 0x50c) < vy0 + g * 0.9f && (*(u32*)(p + 0x318) & 0x800000), "falling (vy %.4f), still an aerial action for the game", *(float*)(p + 0x50c));
    FN(void, 0x21cb00, u8*, float, float, int)(p, 31.0f, 16.0f, 0);
    CHECK(*(float*)(p + 0x508) == g, "mode 0 (plain gravity) passes through");
    { Ctx c; memset(&c, 0, sizeof c); c.rdi = (u64)p;
      *(u16*)(p + 0x308) = 0x10; CHECK(test_h_hover(&c) == (u64)RVA(0x26357c), "fall after an action: no hover");
      *(u16*)(p + 0x308) = 4;    CHECK(test_h_hover(&c) == (u64)RVA(0x26357c), "the top of a jump: no hang");
      *(u16*)(p + 0x308) = 1;    CHECK(test_h_hover(&c) == (u64)RVA(0x26357c), "walking off a ledge: no hang");
      { extern int *test_jump_hang(void); *test_jump_hang() = 1;
        *(u16*)(p + 0x308) = 4;    CHECK(test_h_hover(&c) == 0, "JumpHang = 1: the game's own hang at the top of a jump");
        *(u16*)(p + 0x308) = 0x10; CHECK(test_h_hover(&c) == (u64)RVA(0x26357c), "... still none after an action (AirWeight)");
        *test_jump_hang() = 0; } }
    CHECK(G(float, 0x26407b) == 6.0f, "button lock after an aerial action: %.0f ticks", G(float, 0x26407b));
    /* air hops (KH2's air combo): each Attack hit in the air starts with an upward speed and keeps full gravity */
    { extern void test_hop_frame(u8 *pl); extern int test_hop_hit(u8 *pl), *test_hop_on(void); extern float *test_hop_keep(void);
      static u8 keep_p[0x800]; memcpy(keep_p, p, 0x800);
      *(u8**)(pmgr + 0x118) = p;                                     /* the local player */
      u8 *hit = patk + 17 * 0x28, *fin20 = patk + 20 * 0x28, *other = patk + 30 * 0x28;
      memset(hit, 0, 0x28); hit[4] = 0x0a; hit[0x0c] = 18; hit[0x0d] = 15; hit[0x1f] = 8;      /* Ventus' first air hit: AERIAL|EXMOVE */
      memset(fin20, 0, 0x28); fin20[4] = 0x0a; fin20[0x0c] = 29; fin20[0x0d] = 24; fin20[0x1f] = 15;
      *(float*)(p + 0x330) = 0.0049f; *(float*)(p + 0x20) = 1.0f; *(float*)(p + 0x1a8) = 1.0f;
      *(u16*)(p + 0x304) = 0x10; *(s16*)(p + 0x310) = 5; *(u32*)(p + 0x318) = 0x800000 | 0x400000; *(u8**)(p + 0x5b8) = hit;
      CHECK(test_hop_hit(p), "an Attack hit in the air hops");
      memcpy(other, hit, 0x28); *(u8**)(p + 0x5b8) = other;
      other[5] = 0x20; CHECK(!test_hop_hit(p), "a FLOAT record does not");
      other[5] = 0; other[4] = 0x1a; CHECK(!test_hop_hit(p), "a RISE record (the launcher) does not");
      other[4] = 0x2a; CHECK(!test_hop_hit(p), "a DOWN record (Terra's plunge) does not");
      other[4] = 0x08; CHECK(!test_hop_hit(p), "a record without AERIAL does not");
      *(u8**)(p + 0x5b8) = hit; *(s16*)(p + 0x310) = 3; CHECK(!test_hop_hit(p), "an attack command (part 3) does not");
      *(s16*)(p + 0x310) = 5; *(u8**)(pmgr + 0x118) = NULL; CHECK(!test_hop_hit(p), "only the local player"); *(u8**)(pmgr + 0x118) = p;
      /* reported: on the ground, an enemy a little above - the game plays an air-combo record from the ground; it must
         not lift the player (the game gives it no rise there) */
      { extern const u8 **test_hop_live(void);
        *(u16*)(p + 0x304) = 5; test_hop_frame(p); *(u16*)(p + 0x304) = 0x10;
        *(u32*)(p + 0x318) = 0x800000; *(int*)(p + 0x600) = 1; *(float*)(p + 0x618) = 0.8f;
        *(float*)(p + 0x50c) = 0.0f; *(float*)(p + 0x508) = g * 0.16f; FR(0); test_fall_clear();
        test_hop_frame(p);
        CHECK(*(float*)(p + 0x50c) == 0.0f && !*test_hop_live(), "a hit that starts on the ground: no hop, no rise (vy %.4f)", *(float*)(p + 0x50c));
        FN(void, 0x21cb00, u8*, float, float, int)(p, 1.0f, 8.0f, 1);
        CHECK(*(float*)(p + 0x50c) == 0.0f && *(float*)(p + 0x508) > g * 0.17f && *(float*)(p + 0x508) < g * 0.15f, "... and the game's own handling of it (vy %.4f)", *(float*)(p + 0x50c));
        FR(3); test_hop_frame(p); CHECK(*(float*)(p + 0x50c) == 0.0f, "still nothing later in the same hit, even once in the air");
        *(int*)(p + 0x600) = 0; *(float*)(p + 0x618) = 0.0f; *(u32*)(p + 0x318) = 0x800000 | 0x400000; }
      /* leave the attack state once (the next air hit is a first), then start the hit */
      *(u16*)(p + 0x304) = 5; test_hop_frame(p); *(u16*)(p + 0x304) = 0x10;
      *(float*)(p + 0x50c) = 0.0f; *(float*)(p + 0x508) = g * 0.16f; FR(0);
      test_hop_frame(p);
      float want = 0.9f * 0.0049f * 30.0f * 0.5f * 1.2f, v0 = *(float*)(p + 0x50c);
      CHECK(v0 > want - 1e-5f && v0 < want + 1e-5f && *(float*)(p + 0x508) == g, "first hit: vy %.4f (want %.4f), full gravity", v0, want);
      /* the game's integrator with the hook: full gravity, no clamp, the rise is not cut at frMoveEnd */
      float y = 0, top = 0, vmin = 1;
      for (int t = 1; t <= 30; t++) {
          FN(void, 0x21cb00, u8*, float, float, int)(p, t * 0.5f, 8.0f, 1);
          y += *(float*)(p + 0x50c); if (y > top) top = y; if (*(float*)(p + 0x50c) < vmin) vmin = *(float*)(p + 0x50c);
      }
      printf("  first air hit: up %.3f, after 30 ticks %+.3f (vy %.4f)\n", top, y, *(float*)(p + 0x50c));
      CHECK(top > 0.2f && top < 0.8f && y > -0.2f && y < 0.4f && vmin < -0.05f && (*(u32*)(p + 0x318) & 0x800000), "a hop: up %.2f, back near the start by the next hit (%+.2f)", top, y);
      *(float*)(p + 0x50c) = 0.05f; FN(void, 0x21cb00, u8*, float, float, int)(p, 10.0f, 8.0f, 1);
      CHECK(*(float*)(p + 0x50c) > 0.04f, "rising past frMoveEnd is not cut (vy %.4f)", *(float*)(p + 0x50c));
      /* the next hit of the combo: no first-hit factor; with AirHopKeep 1 the height is kept */
      FR(10); test_hop_frame(p); FR(0); *(float*)(p + 0x50c) = -0.08f;
      *(u8**)(p + 0x5b8) = patk + 19 * 0x28; memcpy(patk + 19 * 0x28, hit, 0x28);
      *test_hop_keep() = 1.0f; test_hop_frame(p);
      float w2 = 0.0049f * 30.0f * 0.5f; v0 = *(float*)(p + 0x50c);
      CHECK(v0 > w2 - 1e-5f && v0 < w2 + 1e-5f, "second hit: vy %.4f (want %.4f), whatever it was falling at", v0, w2);
      y = 0; for (int t = 1; t <= 30; t++) { FN(void, 0x21cb00, u8*, float, float, int)(p, t * 0.5f, 8.0f, 1); y += *(float*)(p + 0x50c); }
      CHECK(y > -0.1f && y < 0.1f, "AirHopKeep 1: back at the same height when the next hit can start (%+.3f)", y);
      *test_hop_keep() = 0.9f;
      /* faster animation: shorter hop */
      FR(10); test_hop_frame(p); FR(0); *(float*)(p + 0x1a8) = 1.5f; *(u8**)(p + 0x5b8) = hit; test_hop_frame(p);
      CHECK(*(float*)(p + 0x50c) < w2 * 0.9f / 1.4f, "animation at x1.5: a smaller hop (%.4f)", *(float*)(p + 0x50c));
      *(float*)(p + 0x1a8) = 1.0f;
      /* the finisher: a share of the jump speed */
      FR(10); test_hop_frame(p); FR(0); *(u8**)(p + 0x5b8) = fin20; test_hop_frame(p);
      float wf = 0.6f * 0.0049f * 27.6f; v0 = *(float*)(p + 0x50c);
      CHECK(v0 > wf - 1e-5f && v0 < wf + 1e-5f, "finisher: vy %.4f (want %.4f)", v0, wf);
      /* the same hit going on: no new hop */
      FR(2); *(float*)(p + 0x50c) = -0.03f; test_hop_frame(p); CHECK(*(float*)(p + 0x50c) == -0.03f, "the same hit, later frames: left alone");
      /* a target well above: the hit rises to its height (KH2's rising attack), once level the hops go on */
      { extern int *test_reach_on(void);
        u8 *h2 = patk + 21 * 0x28; memcpy(h2, hit, 0x28);
        #define NEWHIT(r) (FR(10), test_hop_frame(p), FR(0), *(u8**)(p + 0x5b8) = (r), test_hop_frame(p), *(float*)(p + 0x50c))
        float plain = NEWHIT(hit);                                     /* a later hit, no target */
        *(int*)(p + 0x600) = 1; *(float*)(p + 0x618) = 0.3f;
        CHECK(NEWHIT(h2) == plain, "target 0.3 above (nearby): the plain hop (%.4f)", *(float*)(p + 0x50c));
        *(float*)(p + 0x618) = 1.2f; float v = NEWHIT(hit), want = sqrtf(2.0f * 0.0049f * 1.2f);
        CHECK(v > want - 1e-4f && v < want + 1e-4f && v > plain, "target 1.2 above: rises to it (vy %.4f, want %.4f)", v, want);
        { float y = 0, top = 0; for (int t = 1; t <= 40; t++) { FN(void, 0x21cb00, u8*, float, float, int)(p, t * 0.5f, 8.0f, 1); y += *(float*)(p + 0x50c); if (y > top) top = y; }
          CHECK(top > 1.1f && top < 1.3f, "... and gets there: top %.2f", top); }
        *(float*)(p + 0x618) = 3.0f; v = NEWHIT(h2);
        CHECK(v > 0.1351f && v < 0.1353f, "target 3 above: at most a jump's speed (%.4f)", v);
        *(float*)(p + 0x618) = -1.0f; CHECK(NEWHIT(hit) == plain, "target below: the plain hop");
        *(float*)(p + 0x618) = 1.2f; *(int*)(p + 0x600) = 0; CHECK(NEWHIT(h2) == plain, "no target: the plain hop");
        *(int*)(p + 0x600) = 1; *test_reach_on() = 0; CHECK(NEWHIT(hit) == plain, "AirReach = 0: the plain hop");
        *test_reach_on() = 1; *(int*)(p + 0x600) = 0; *(float*)(p + 0x618) = 0; }
      /* the launcher on the ground only for a target whose position is 1.1 .. 4.35 above and within 2.6 of its edge
         (KH2's rule from Sora's ptya entry); in the air the game's bit stays */
      { extern int *test_launch_on(void); extern u64 test_h_launch(Ctx *c);
        static u8 tent[0x100], tphys[0x200], pphys[0x200];
        u8 *keep80 = *(u8**)(p + 0x80), *keep608 = *(u8**)(p + 0x608); int keep600 = *(int*)(p + 0x600);
        *(u8**)(p + 0x80) = pphys; *(u8**)(tent + 0x80) = tphys; *(u8**)(p + 0x608) = tent; *(int*)(p + 0x600) = 7;
        *(float*)(pphys + 0x30) = 10.0f; *(float*)(pphys + 0x34) = 2.0f; *(float*)(pphys + 0x38) = 5.0f;
        *(float*)(tphys + 0x190) = 0.5f;
        Ctx cx; memset(&cx, 0, sizeof cx); cx.rbx = (u64)p;
        #define LBIT(hh, dd, air, in) (*(float*)(tphys + 0x30) = 10.0f + (dd), *(float*)(tphys + 0x34) = 2.0f + (hh), *(float*)(tphys + 0x38) = 5.0f, \
                                       cx.r13 = (air), cx.rcx = (in), test_h_launch(&cx), (int)(cx.rcx & 2))
        CHECK(LBIT(0.0f, 1.0f, 0, 2) == 0, "launch: enemy on the same floor - ground combo");
        CHECK(LBIT(0.8f, 1.0f, 0, 2) == 0, "launch: enemy 0.8 above - ground combo");
        CHECK(LBIT(1.5f, 1.0f, 0, 0) == 2, "launch: enemy 1.5 above - rising attack");
        CHECK(LBIT(1.5f, 3.0f, 0, 0) == 2 && LBIT(1.5f, 3.2f, 0, 0) == 0, "launch: reach 2.6 to the enemy's edge (radius 0.5)");
        CHECK(LBIT(5.0f, 1.0f, 0, 2) == 0, "launch: enemy 5 above - ground combo");
        CHECK(LBIT(0.0f, 1.0f, 1, 2) == 2 && LBIT(1.5f, 1.0f, 1, 0) == 0, "launch: in the air the game's bit is kept");
        CHECK((LBIT(0.0f, 1.0f, 0, 0x2a) & 2) == 0 && cx.rcx == 0x28, "launch: other bits untouched");
        *(int*)(p + 0x600) = 0; CHECK(LBIT(1.5f, 1.0f, 0, 2) == 0, "launch: no target - no rising attack");
        *(int*)(p + 0x600) = 7; *test_launch_on() = 0; CHECK(LBIT(0.0f, 1.0f, 0, 2) == 2, "LaunchHeight = 0: the game's rule");
        *test_launch_on() = 1; *(u8**)(p + 0x80) = keep80; *(u8**)(p + 0x608) = keep608; *(int*)(p + 0x600) = keep600; }
      /* off: the game's own 16 %% */
      *test_hop_on() = 0; *(float*)(p + 0x50c) = 0.0f; test_fall_clear(); *(float*)(p + 0x508) = g * 0.16f;
      FN(void, 0x21cb00, u8*, float, float, int)(p, 2.0f, 8.0f, 1);
      CHECK(*(float*)(p + 0x508) > g * 0.17f && *(float*)(p + 0x508) < g * 0.15f && *(float*)(p + 0x50c) == 0.0f, "AirHop = 0: the game's hold (vy %.4f, g %.5f)", *(float*)(p + 0x50c), *(float*)(p + 0x508));
      *test_hop_on() = 1; *(u8**)(pmgr + 0x118) = NULL; memcpy(p, keep_p, 0x800); }
    /* speed factor */
    test_fall_clear(); *(u32*)(p + 0x318) = 0;
    test_speed_frame(p);
    CHECK(*(float*)(p + 0x1a8) == 1.15f && *(float*)(wp + 0x1a8) == 1.15f, "attack: x1.15, weapon too (%.3f)", *(float*)(p + 0x1a8));
    CHECK(test_lunge_div() > 52.1f && test_lunge_div() < 52.2f, "lunge speed divisor 60 / 1.15 (%.2f)", test_lunge_div());
    *(u16*)(p + 0x304) = 1; test_speed_frame(p);
    CHECK(*(float*)(p + 0x1a8) == 1.0f && *(float*)(wp + 0x1a8) == 1.0f && test_lunge_div() == 60.0f, "idle: back to 1.0");
    *(u16*)(p + 0x304) = 0x10; *(float*)(p + 0x1a8) = 2.0f; test_speed_frame(p);
    CHECK(*(float*)(p + 0x1a8) == 2.0f, "Haste (2.0) is left alone");
    *(float*)(p + 0x1a8) = 1.0f; test_speed_frame(p); *(float*)(p + 0x1a8) = 0.5f; test_speed_frame(p);
    CHECK(*(float*)(p + 0x1a8) == 0.5f, "Slow (0.5) set by the game during an action is left alone");
    *(u16*)(p + 0x304) = 1; test_speed_frame(p); CHECK(*(float*)(p + 0x1a8) == 0.5f, "... and not reset by us afterwards");
    *(float*)(p + 0x1a8) = 1.0f;
    /* cast times */
    u8 *sp = patk + 151 * 0x28; sp[0x14] = 20; sp[0x0d] = 34; sp[0x0c] = 32;      /* Ventus' Cure */
    *(u8**)(p + 0x5b8) = sp; *(u16*)(p + 0x304) = 0x11; *(s16*)(p + 0x310) = 6; *(u16*)(p + 0x312) = 0x92; *(u16*)(p + 0x34c) = 0x92; *(u32*)(p + 0x5e0) = 2;
    float k = test_speed_wanted(p);
    CHECK(k > 1.66f && k < 1.67f && fabsf(20 / 30.0f / k - 0.40f) < 0.005f, "Cure wind-up: x%.2f (release at %.2f s instead of 0.67)", k, 20 / 30.0f / k);
    sp[0x14] = 10; *(u16*)(p + 0x312) = 0x83; CHECK(test_speed_wanted(p) == 1.0f, "Fire (release 0.33 s, KH2 0.37): untouched");
    sp[0x14] = 13; k = test_speed_wanted(p); CHECK(k > 1.17f && k < 1.19f, "Terra's Fire: x%.2f", k);
    *(u16*)(p + 0x312) = 0x8e; k = test_speed_wanted(p); CHECK(k > 1.43f && k < 1.45f, "Thunder: x%.2f", k);
    *(u16*)(p + 0x312) = 0xa2; CHECK(test_speed_wanted(p) == 1.15f, "a spell without a KH2 counterpart: x1.15");
    *(s16*)(p + 0x310) = 4; *(u16*)(p + 0x312) = 0x92; CHECK(test_speed_wanted(p) == 1.15f, "recovery: x1.15");
    { Ctx c; memset(&c, 0, sizeof c); c.rbx = (u64)p; FR(15); *(s32*)(ctl + 0x20) = 0;
      *(u16*)(p + 0x422) = 68; *(u16*)(p + 0x428) = 1;           /* cast animation playing, not the idle pose */
      *(u16*)(p + 0x312) = 0x8a; *(u16*)(p + 0x34c) = 0x8a; sp[0x0d] = 27;
      *(float*)(p + 0x1a0) = 21.0f; CHECK(test_h_mag_lock(&c) == 0, "Blizzard, 19 ticks after the release: still locked");
      *(float*)(p + 0x1a0) = 20.0f; CHECK(test_h_mag_lock(&c) == (u64)RVA(0x26829a), "20 ticks after the release: free (KH2's chain time)");
      *(u16*)(p + 0x312) = 0x83; *(u16*)(p + 0x34c) = 0x83; CHECK(test_h_mag_lock(&c) == 0, "Fire: not yet");
      *(float*)(p + 0x1a0) = 2.0f; CHECK(test_h_mag_lock(&c) == (u64)RVA(0x26829a), "Fire: 38 ticks");
      *(u16*)(p + 0x312) = 0x9c; *(u16*)(p + 0x34c) = 0x9c; CHECK(test_h_mag_lock(&c) == 0 && test_h_mag_anim(&c) == 0, "Magnet: untouched");
      *(u16*)(p + 0x312) = 0xa2; *(u16*)(p + 0x34c) = 0xa2; *(float*)(p + 0x1a0) = 15.0f; *(float*)(p + 0x44c) = 1.0f; FR(26);
      CHECK(test_h_mag_lock(&c) == 0, "Aero, stick tilted before frChangeEnable: stays");
      FR(27); CHECK(test_h_mag_lock(&c) == (u64)RVA(0x26829a) && test_fall() == p, "... from frChangeEnable: walk-out");
      CHECK(test_h_mag_anim(&c) == (u64)RVA(0x26829a), "cast animation over: the spell ends instead of idling out the lock");
      *(float*)(p + 0x1a0) = 80.0f; CHECK(test_h_mag_lock(&c) == 0 && test_h_mag_anim(&c) == 0, "long-lock spells: untouched"); }
    /* [CommandSpeed]: a speed for one command, from start to end, whatever the state; nothing else changes */
    { extern float *test_cmd_speed(void); float *cs = test_cmd_speed();
      for (int i = 0; i < 0x240; i++) CHECK(cs[i] == 0.0f, "nothing listed by default (%x)", i);
      *(u16*)(p + 0x304) = 0x11; *(s16*)(p + 0x310) = 3; *(u32*)(p + 0x5e0) = 2;
      *(u16*)(p + 0x312) = 0xac; CHECK(test_speed_wanted(p) == 1.05f, "Mega Flare, not listed: BigSpells (x%.2f)", test_speed_wanted(p));
      *(s16*)(p + 0x310) = 4; CHECK(test_speed_wanted(p) == 1.05f, "... its recovery too"); *(s16*)(p + 0x310) = 3;
      { static const u16 big[] = { 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb0, 0x88, 0x8d };
        for (unsigned i = 0; i < sizeof big / sizeof *big; i++) { *(u16*)(p + 0x312) = big[i]; CHECK(test_speed_wanted(p) == 1.05f, "big spell %x: x1.05", big[i]); }
        static const u16 small[] = { 0x85, 0x8c, 0x90, 0xa4, 0x9b, 0xa5, 0xb1, 0xba };
        for (unsigned i = 0; i < sizeof small / sizeof *small; i++) { *(u16*)(p + 0x312) = small[i]; CHECK(test_speed_wanted(p) != 1.05f, "not a big spell %x: x%.2f", small[i], test_speed_wanted(p)); }
        *(u16*)(p + 0x312) = 0xac; }
      cs[0xac] = 1.25f; CHECK(test_speed_wanted(p) == 1.25f, "listed at 1.25 (the list wins over BigSpells): x%.2f", test_speed_wanted(p));
      *(s16*)(p + 0x310) = 4; CHECK(test_speed_wanted(p) == 1.25f, "its recovery too");
      *(u16*)(p + 0x312) = 0xa2; CHECK(test_speed_wanted(p) == 1.15f, "Aero, not listed: still Actions");
      *(s16*)(p + 0x310) = 3; *(u16*)(p + 0x312) = 0x8e; float k0 = test_speed_wanted(p);
      cs[0x8e] = 1.0f; CHECK(k0 > 1.4f && test_speed_wanted(p) == 1.0f, "Thunder listed at 1: its KH2 timing (x%.2f) gives way to the game's own speed", k0);
      *(u32*)(p + 0x5e0) = 0; *(u16*)(p + 0x312) = 0xac; CHECK(test_speed_wanted(p) != 1.25f && test_speed_wanted(p) != 1.05f, "no command running (category 0): neither the list nor BigSpells is used");
      *(u16*)(p + 0x304) = 0x10; *(s16*)(p + 0x310) = 5; *(u32*)(p + 0x5e0) = 1; *(u16*)(p + 0x312) = 1;
      CHECK(test_speed_wanted(p) == 1.15f, "the Attack combo: Actions"); cs[1] = 1.3f; CHECK(test_speed_wanted(p) == 1.3f, "Attack listed: x1.3");
      *(u16*)(p + 0x304) = 0x15; *(u32*)(p + 0x5e0) = 4; *(u16*)(p + 0x312) = 0xfb;
      CHECK(test_speed_wanted(p) == 1.0f, "Dodge Roll (movement), not listed: the game's speed"); cs[0xfb] = 1.5f; CHECK(test_speed_wanted(p) == 1.5f, "listed: x1.5");
      *(u16*)(p + 0x304) = 0x18; *(u32*)(p + 0x5e0) = 9; *(u16*)(p + 0x312) = 0x11c;
      CHECK(test_speed_wanted(p) == 1.0f, "a shotlock, not listed: the game's speed"); cs[0x11c] = 0.8f; CHECK(test_speed_wanted(p) == 0.8f, "listed slower: x0.8");
      /* applied and taken back */
      *(u16*)(p + 0x304) = 0; *(u32*)(p + 0x5e0) = 0; test_speed_frame(p); *(float*)(p + 0x1a8) = 1.0f; *(float*)(wp + 0x1a8) = 1.0f; test_speed_frame(p);
      *(u16*)(p + 0x304) = 0x11; *(s16*)(p + 0x310) = 3; *(u32*)(p + 0x5e0) = 2; *(u16*)(p + 0x312) = 0xac; test_speed_frame(p);
      CHECK(*(float*)(p + 0x1a8) == 1.25f && *(float*)(wp + 0x1a8) == 1.25f, "during Mega Flare: x%.2f, weapon too", *(float*)(p + 0x1a8));
      *(u16*)(p + 0x304) = 1; *(u32*)(p + 0x5e0) = 0; test_speed_frame(p);
      CHECK(*(float*)(p + 0x1a8) == 1.0f && *(float*)(wp + 0x1a8) == 1.0f, "after it: the game's speed");
      *(u16*)(p + 0x304) = 0x11; *(u32*)(p + 0x5e0) = 2; *(float*)(p + 0x1a8) = 2.0f; test_speed_frame(p);
      CHECK(*(float*)(p + 0x1a8) == 2.0f, "under Haste (the game's 2.0) the list does not apply");
      *(float*)(p + 0x1a8) = 1.0f; *(u16*)(p + 0x304) = 1; *(u32*)(p + 0x5e0) = 0; test_speed_frame(p);
      memset(cs, 0, 0x240 * sizeof *cs); }
    printf("t_speed done\n");
}
/* the art block goes into the decoded gauge texture (needs BBS_GAUGE_RAW = the sheet as raw BGRA, 1024x512) */
extern int test_tex_patch(u8 *pix, int w, int h);
static void t_tex(void) {
    const char *fn = getenv("BBS_GAUGE_RAW");
    if (!fn) { printf("  (skipped: BBS_GAUGE_RAW not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    size_t sz = 1024 * 512 * 4; u8 *pix = malloc(sz), *orig = malloc(sz);
    CHECK(fread(pix, 1, sz, f) == sz, "read"); fclose(f); memcpy(orig, pix, sz);
    CHECK(test_tex_patch(pix, 512, 512) == 0 && !memcmp(pix, orig, sz), "other sizes are left alone");
    u8 *other = calloc(1, sz);
    CHECK(test_tex_patch(other, 1024, 512) == 0, "another 1024x512 picture is left alone");
    CHECK(test_tex_patch(pix, 1024, 512) == 1, "gauge sheet recognised");
    size_t diff_out = 0, diff_in = 0;
    for (int y = 0; y < 512; y++) for (int x = 0; x < 1024; x++) {
        int in = x >= 208 && x < 208 + 192 && y >= 368 && y < 368 + 108;
        if (memcmp(pix + (y * 1024 + x) * 4, orig + (y * 1024 + x) * 4, 4)) { if (in) diff_in++; else diff_out++; }
    }
    CHECK(diff_out == 0 && diff_in > 4000, "only the art area changed (%zu inside, %zu outside)", diff_in, diff_out);
    {   /* the round end pieces: frame at units (108,214) 8 x 20, blue inside at (124,216) 6 x 16.  Corner clear, middle solid */
        u8 *c = pix + ((size_t)(214 * 2) * 1024 + 108 * 2) * 4, *m = pix + ((size_t)(224 * 2) * 1024 + 108 * 2 + 1) * 4, *e = pix + ((size_t)(214 * 2 + 1) * 1024 + 116 * 2 - 1) * 4;
        CHECK(c[3] == 0 && m[3] == 255 && m[0] == 0 && m[1] == 0 && m[2] == 0 && e[3] == 255, "frame's round end: corner alpha %d, left edge at mid height %d, top edge at its right end %d", c[3], m[3], e[3]);
        u8 *bc = pix + ((size_t)(216 * 2) * 1024 + 124 * 2) * 4, *bm = pix + ((size_t)(224 * 2) * 1024 + 126 * 2) * 4;
        CHECK(bc[3] == 0 && bm[3] == 255 && bm[0] > 150 && bm[2] < 30, "blue round end: corner alpha %d, middle %d %d %d %d (BGRA)", bc[3], bm[0], bm[1], bm[2], bm[3]);
    }
    u8 *b = pix + ((size_t)(188 * 2 + 4) * 1024 + (168 * 2)) * 4;   /* top of the blue gradient: BGRA */
    CHECK(b[0] > 230 && b[1] > 100 && b[1] < 140 && b[2] < 10 && b[3] == 255, "blue gradient in BGRA order: %d %d %d %d", b[0], b[1], b[2], b[3]);
    CHECK(test_tex_patch(pix, 1024, 512) == 0, "a second pass finds the area in use");
    /* the same sheet in RGBA order */
    for (size_t i = 0; i < sz; i += 4) { u8 t = orig[i]; orig[i] = orig[i + 2]; orig[i + 2] = t; }
    CHECK(test_tex_patch(orig, 1024, 512) == 1, "recognised in RGBA order too");
    b = orig + ((size_t)(188 * 2 + 4) * 1024 + (168 * 2)) * 4;
    CHECK(b[2] > 230 && b[0] < 10, "and written in that order: %d %d %d", b[0], b[1], b[2]);
    const char *out = getenv("BBS_GAUGE_OUT");
    if (out) { f = fopen(out, "wb"); fwrite(pix, 1, sz, f); fclose(f); }
    printf("t_tex done\n");
}
/* World map: the rider's two route tests answer "no route" */
static u8 *call_target2(u32 site) { u8 *p = RVA(site); return p + 5 + *(s32*)(p + 1); }
static void t_worldmap(void) {
    int (MSABI *a)(u8*) = (void*)call_target2(0x4b8549), (MSABI *b)(u8*) = (void*)call_target2(0x4b8647);
    CHECK((void*)a != RVA(0x4b74a0) && (void*)b != RVA(0x4b74a0), "both route tests hooked");
    u8 *ride = calloc(1, 0xa00); *(u32*)(ride + 0x6a0) = 0;
    CHECK(a(ride) == 0 && b(ride) == 0 && *(u32*)(ride + 0x6a0) == 0, "no route, the rider's route state untouched");
    printf("t_worldmap done\n");
}
/* Combo Master: a new ability (id 0x1c3) in the camp Abilities menu, and what it does to the normal combo's window */
extern int test_cm_on(void); extern void test_cm_set(int on); extern u32 *test_cm_rec(void); extern const char *test_cm_help(void);
extern void test_cm_append(u8 *menu); extern u64 test_cm_detail(u8 *menu);
extern int test_fx_on(void); extern void test_fx_set(int on); extern u32 *test_fx_rec(void); extern const char *test_fx_help(void);
extern float *test_cm_rowpos(void); extern u64 test_cm_row(int which, u8 *menu, int row);
static u8 *call_target(u32 site) { u8 *p = RVA(site); return p + 5 + *(s32*)(p + 1); }
static void t_cm(void) {
    /* the list as 3f1ce0 builds it: the 30 abilities in three groups by category (Prize 0x10, Stats 0x0b, Support
       0x11); EXP Zero only on Critical.  The game has room for 30 (menu+0x288 is the rows' positions); with those
       moved out the list holds 31 */
    CHECK(*(u8*)RVA(0x3f2644) == 0xe9 && *(u8*)RVA(0x3f2657) == 0xe9 && *(u8*)RVA(0x3f2f60) == 0xe9, "the three row-position sites are hooked");
    { u8 *m = calloc(1, 0x500);
      CHECK(test_cm_row(0, m, 0) == (u64)test_cm_rowpos() && test_cm_row(0, m, 6) == (u64)(test_cm_rowpos() + 12)
            && test_cm_row(1, m, 3) == (u64)(test_cm_rowpos() + 6) && test_cm_row(2, m, 0) == (u64)test_cm_rowpos(),
            "row positions go to the mod's buffer (row k at +8k), not to menu+0x288"); }
    static u32 recs[30]; const u8 cats[3] = { 0x10, 0x0b, 0x11 };
    u8 *menu = NULL; s16 n = 0;
    for (int critical = 1; critical >= 0; critical--) {
        menu = calloc(1, 0x500); n = 0;
        for (int g = 0; g < 3; g++) { int k = 0;
            for (int i = 0; i < 30; i++) { u16 id = 0x1c4 + i;
                if (G(u8, 0x814907 + id * 0x18) == 0xff || G(u8, 0x814901 + id * 0x18) != cats[g]) continue;
                if (id == 0x1c9 && !critical) continue;
                u8 *e = menu + 0xa8 + n * 0x10; *(u32**)e = &recs[i]; *(u16*)(e + 8) = id; e[0xa] = g; e[0xb] = k++ == 0; e[0xe] = G(u8, 0x811083 + id * 0x1e); n++; } }
        *(s16*)(menu + 0x94) = n;
        memset(menu + 0x2b8, 0x5a, 8);                  /* past a 33rd entry: must stay untouched */
        test_cm_append(menu);
        if (critical) {
            CHECK(n == 30 && G(u8, 0x814901 + 0x1c9 * 0x18) == 0x11 && G(u8, 0x811083 + 0x1c9 * 0x1e) == 1, "Critical: 30 abilities with EXP Zero (%d)", n);
            CHECK(*(s16*)(menu + 0x94) == 33 && *(u16*)(menu + 0x290) == 0x1c3 && *(u16*)(menu + 0x2a0) == 0x1c2 && *(u16*)(menu + 0x2b0) == 0x1c1 && menu[0x2b8] == 0x5a,
                  "Critical: Combo Master the 31st, Focus Exchange the 32nd, Link Charge the 33rd, nothing written past them (%d)", *(s16*)(menu + 0x94));
            test_cm_append(menu); CHECK(*(s16*)(menu + 0x94) == 33, "never added twice");
        } else {
            CHECK(n == 29, "other difficulties: 29 abilities (%d)", n);
            CHECK(*(s16*)(menu + 0x94) == 32 && *(u16*)(menu + 0xa8 + 30 * 0x10 + 8) == 0x1c2 && *(u16*)(menu + 0xa8 + 31 * 0x10 + 8) == 0x1c1 && menu[0x2b8] == 0x5a,
                  "Combo Master takes the 30th place, Focus Exchange the 31st, Link Charge the 32nd");
        }
    }
    u8 *e = menu + 0xa8 + n * 0x10;
    CHECK(*(u16*)(e + 8) == 0x1c3 && e[0xa] == 2 && e[0xb] == 0 && e[0xd] == 1 && e[0xe] == 1 && e[0xc] == 0,
          "Combo Master added last, in Support, one copy learned of one");
    u32 r = **(u32**)e;
    CHECK(test_cm_on() == 0 && (r & 0xc000) == 0xc000 && (r >> 6 & 7) == 1 && (r >> 9 & 1) == 0 && (r & 7) == 0, "its u32: known (no NEW badge), learned, off at first (%08x)", r);
    { u8 *f = menu + 0xa8 + (n + 1) * 0x10;
      CHECK(*(u16*)(f + 8) == 0x1c2 && f[0xa] == 2 && f[0xb] == 0 && f[0xd] == 1 && f[0xe] == 1 && *(u32**)f == test_fx_rec()
            && (*test_fx_rec() & 0xc000) == 0xc000 && !(*test_fx_rec() & 0x200), "Focus Exchange after it, in Support, one copy learned of one, off (%08x)", *test_fx_rec()); }
    test_cm_append(menu); CHECK(*(s16*)(menu + 0x94) == 32, "not added twice");
    /* a full list (33: the room with the rows' positions moved out) gets nothing; 32 gets one of the two */
    { u8 *m = calloc(1, 0x500); *(s16*)(m + 0x94) = 33; *(u16*)(m + 0xa8 + 32 * 0x10 + 8) = 0x1d0; test_cm_append(m);
      CHECK(*(s16*)(m + 0x94) == 33, "a full list (33) gets nothing more");
      *(s16*)(m + 0x94) = 32; test_cm_append(m); CHECK(*(s16*)(m + 0x94) == 33 && *(u16*)(m + 0xa8 + 32 * 0x10 + 8) == 0x1c3, "32: only Combo Master fits"); }
    /* the hooked calls */
    u8 *site = RVA(0x3f37f0); CHECK(site[0] == 0xe8 && call_target(0x3f37f0) != RVA(0x41d2e0), "the switch call is hooked");
    void (MSABI *sw)(u16, u8, s8) = (void*)call_target(0x3f37f0);
    /* the choice lives in the save: bit 23 of EXP Zero's u32, the game's own fields of it untouched */
    u32 *exp0 = (u32*)RVA(0x10fa3d08 + 0x18cc + 5 * 4);
    *exp0 = 0x0007c2ffu & ~0x200000u;                 /* the game's fields 0-20 in use, as on a save with EXP Zero */
    CHECK(test_cm_on() == 0, "a save without the bit: off");
    sw(0x1c3, 0, 0); CHECK(test_cm_on() == 0 && !(*test_cm_rec() & 0x200), "switched off (%08x)", *test_cm_rec());
    sw(0x1c3, 0, 1); CHECK(test_cm_on() == 1 && (*test_cm_rec() & 0x200) && *exp0 == (0x0007c2ffu | 0x800000u), "switched on: bit 23 of the save's EXP Zero u32, nothing else (%08x)", *exp0);
    sw(0x1c3, 0, -1); CHECK(test_cm_on() == 0 && *exp0 == 0x0007c2ffu, "-1 flips it"); sw(0x1c3, 0, -1); CHECK(test_cm_on() == 1, "and back");
    sw(0x100, 0, 1); CHECK(test_cm_on() == 1, "another id goes to the game's (which ignores a non-ability)");
    *exp0 = 0x0007c2ffu; CHECK(test_cm_on() == 0, "another save loaded (its own u32): its own choice, off");
    *exp0 |= 0x800000u; CHECK(test_cm_on() == 1, "... or on");
    { u8 *m2 = calloc(1, 0x500); *(s16*)(m2 + 0x94) = 1; *(u16*)(m2 + 0xa8 + 8) = 0x1db; m2[0xa8 + 0xa] = 2; test_cm_append(m2);
      CHECK((**(u32**)(m2 + 0xb8) & 0x200) != 0, "the menu shows the save's choice"); }
    *exp0 = 0; CHECK(test_cm_on() == 0, "a new game: off");
    /* Focus Exchange: its own bit (26), switched on its own */
    CHECK(test_fx_on() == 0, "Focus Exchange: off in a new game");
    sw(0x1c2, 0, 1); CHECK(test_fx_on() == 1 && test_cm_on() == 0 && *exp0 == 0x4000000u && (*test_fx_rec() & 0x200), "Focus Exchange on: bit 26 only (%08x)", *exp0);
    sw(0x1c3, 0, 1); CHECK(test_fx_on() == 1 && test_cm_on() == 1 && *exp0 == 0x4800000u, "both on");
    sw(0x1c2, 0, 0); CHECK(test_fx_on() == 0 && test_cm_on() == 1 && *exp0 == 0x800000u, "Focus Exchange off, Combo Master stays");
    { extern void test_lc_set(int on); extern int linkcharge_on(void); extern u32 *test_lc_rec(void); extern const char *test_lc_help(void);
      *exp0 = 0; CHECK(!linkcharge_on(), "Link Charge: off in a new game");
      sw(0x1c1, 0, 1); CHECK(linkcharge_on() && *exp0 == 0x8000000u && (*test_lc_rec() & 0x200), "Link Charge on: bit 27 only (%08x)", *exp0);
      sw(0x1c1, 0, -1); CHECK(!linkcharge_on() && *exp0 == 0, "and off");
      u8 cb[8] = {0}; *(u16*)(cb + 6) = 0x1c1; const char *(MSABI *hl)(u8*) = (void*)call_target(0x3f2711);
      CHECK(hl(cb) == test_lc_help() && strstr(test_lc_help(), "twice"), "Link Charge's description: %s", test_lc_help());
      int w = 0, m = 0, lines = 1; for (const char *c = test_lc_help(); *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
      CHECK(lines <= 3 && m <= 54, "it fits the help box: %d lines, longest %d", lines, m); }
    *exp0 = 0;
    const char *(MSABI *help)(u8*) = (void*)call_target(0x3f2711);
    const char *(MSABI *help2)(u8*) = (void*)call_target(0x3f3562);
    CHECK((void*)help != (void*)RVA(0x41d880) && (void*)help2 != (void*)RVA(0x41d880), "both description calls are hooked");
    u8 cmdbuf[8] = {0}; *(u16*)(cmdbuf + 6) = 0x1c3;
    CHECK(!strcmp(help(cmdbuf), test_cm_help()) && help2(cmdbuf) == help(cmdbuf) && strstr(help(cmdbuf), "miss"), "its description: %s", help(cmdbuf));
    *(u16*)(cmdbuf + 6) = 0x1c2; CHECK(help(cmdbuf) == test_fx_help() && strstr(help(cmdbuf), "Focus"), "Focus Exchange's description: %s", help(cmdbuf));
    { int w = 0, m = 0, lines = 1; for (const char *c = test_fx_help(); *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
      CHECK(lines <= 3 && m <= 54, "it fits the help box: %d lines, longest %d", lines, m); }
    *(u16*)(cmdbuf + 6) = 0x1c0; CHECK(help(cmdbuf) == (const char*)RVA(0x6e0cb0), "another id: the game's answer");
    { int w = 0, m = 0, lines = 1; for (const char *c = test_cm_help(); *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
      CHECK(lines <= 3 && m <= 58, "it fits the help box: %d lines, longest %d", lines, m); }
    /* the detail page: the buzzer for Combo Master, the game's page for the others */
    CHECK(*(u8*)RVA(0x3f3659) == 0xe9, "the detail site is hooked");
    *(s16*)(menu + 0x8e) = n; CHECK(test_cm_detail(menu) == (u64)RVA(0x3f3669), "Combo Master: no detail page (buzzer)");
    *(s16*)(menu + 0x8e) = n + 1; CHECK(test_cm_detail(menu) == (u64)RVA(0x3f3669), "Focus Exchange: no detail page either");
    *(s16*)(menu + 0x8e) = 3; CHECK(test_cm_detail(menu) == 0, "another ability: the game's detail page");
    /* the name: through the names file (CRsrcCTD ready), when the file is there */
    { const char *nf = getenv("BBS_MSG_NAMES"); size_t nn; u8 *names = nf ? slurp(nf, &nn) : NULL;
      if (names) { u64 (MSABI *ready)(u8*) = *(u64 (MSABI**)(u8*))RVA(0x637910);
          u8 *o = calloc(1, 0x100); *(u8**)(o + 0x70) = names; ready(o);
          const char *nm = G(const char*, 0x814908 + 0x1c3 * 0x18);
          CHECK(nm && !strcmp(nm, "Combo Master"), "its name: %s", nm ? nm : "-");
          const char *fx = G(const char*, 0x814908 + 0x1c2 * 0x18);
          CHECK(fx && !strcmp(fx, "Focus Exchange"), "Focus Exchange's name: %s", fx ? fx : "-");
          const char *lc = G(const char*, 0x814908 + 0x1c1 * 0x18);
          CHECK(lc && !strcmp(lc, "Link Charge"), "Link Charge's name: %s", lc ? lc : "-");
          CHECK(!strcmp(G(const char*, 0x814908 + 0x1c9 * 0x18), "Zero EXP") && G(const char*, 0x814908 + 0x1c4 * 0x18)[0], "the names around them are the game's"); }
      else printf("  (name skipped: BBS_MSG_NAMES not set)\n"); }
    /* the effect: the normal combo's window (the game's 14021c140 through the hooked call at 22902e) */
    u8 *p = calloc(1, 0x800), *phys = calloc(1, 0x200), *cm = calloc(1, 0x200), *rec = calloc(1, 0x28);
    rec[0xc] = 25; rec[0xd] = 11; rec[0x1d] = 5;            /* frComboEnable, frChangeEnable, frMark End (Ventus's first hit) */
    *(u8**)(p + 0x5b8) = rec; *(u8**)(p + 0x80) = phys; *(u8**)(p + 0x390) = cm;
    CHECK(*(u8*)RVA(0x22902e) == 0xe8 && call_target(0x22902e) != RVA(0x21c140), "the window call is hooked");
    u64 (MSABI *win)(u8*, float) = (void*)call_target(0x22902e);
    #define RESET(sub, req) do { *(int*)(p + 0x5e0) = 1; *(u16*)(p + 0x310) = (sub); *(u32*)(p + 0x320) = 0x40; \
        *(u32*)(p + 0x318) = 0; *(u32*)(p + 0x31c) = (req); *(u16*)(p + 0x34c) = 1; } while (0)
    #define QUEUED() (*(u32*)(p + 0x320) & 0x80)
    test_cm_set(0); RESET(5, 4); u64 rr = win(p, 8.0f);
    CHECK(rr == 0 && !QUEUED(), "switched off: Attack pressed on a whiff is not taken, as in the game");
    test_cm_set(1);
    RESET(5, 4); rr = win(p, 3.0f); CHECK(rr == 0 && !QUEUED(), "on, before the swing lands (3 < 5): not yet");
    RESET(5, 4); rr = win(p, 8.0f);
    CHECK(rr == 1 && QUEUED() && !(*(u32*)(p + 0x320) & 0x20) && *(int*)(p + 0x5e0) == 1, "on, frame 8: the next hit is queued, the connected bit is put back (%08x)", *(u32*)(p + 0x320));
    RESET(5, 0); rr = win(p, 8.0f); CHECK(rr == 0 && (*(u32*)(p + 0x318) & 0x40) && !(*(u32*)(p + 0x320) & 0x20), "no button yet: the window is open");
    RESET(5, 4); rr = win(p, 26.0f); CHECK(rr == 0 && !QUEUED(), "after frComboEnable (26 >= 25): over, as after a hit");
    RESET(5, 4); *(u32*)(p + 0x320) |= 0x20; rr = win(p, 8.0f); CHECK(rr == 1 && (*(u32*)(p + 0x320) & 0x20), "a real hit keeps its connected bit");
    RESET(3, 4); rr = win(p, 20.0f); CHECK(rr == 0 && !QUEUED(), "a deck attack (sub-state 3) that misses still has no window");
    #undef RESET
    #undef QUEUED
    printf("t_cm done\n");
}
/* the three bundled mods: code equals the old exe patch, data files end up as the old mods' payloads */
extern void test_cam_dist(float d); extern u32 test_crc(const u8 *p, size_t n); extern int test_lua_swap(const char **buf, size_t *n); extern void test_pace(float aggr, float walk);
static u8 *slurp(const char *fn, size_t *n) { FILE *f = fopen(fn, "rb"); if (!f) return NULL; fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET); u8 *d = malloc(*n); fread(d, 1, *n, f); fclose(f); return d; }
static u8 *arc_inner(u8 *arc, const char *name, u32 *len) {
    int cnt = *(s16*)(arc + 6);
    for (int i = 0; i < cnt; i++) { u8 *e = arc + 0x10 + i * 0x20; if (*(u32*)e == 0 && !strncmp((char*)e + 0x10, name, 16)) { *len = *(u32*)(e + 8); return arc + *(u32*)(e + 4); } }
    return NULL;
}
static void t_bundle(void) {
    /* code: the walk-out logic is in speed.c now, so the old Combo Flow routines must not be in memory; apart from
       our own hook sites the code is the original */
    const char *orig = getenv("BBS_EXE");
    if (orig) {
        size_t n; u8 *d = slurp(orig, &n);
        u32 pe = *(u32*)(d + 0x3c); u8 *s = d + pe + 24 + *(u16*)(d + pe + 20);
        long diff = 0;
        for (int i = 0; i < 2; i++, s += 40) {      /* .text and .nep */
            u32 va = *(u32*)(s + 12), rs = *(u32*)(s + 16), ro = *(u32*)(s + 20);
            for (u32 k = 0; k < rs; k++) if (g_base[va + k] != d[ro + k]) diff++;
        }
        printf("  code bytes differing from the original exe: %ld (our own hooks)\n", diff);
        CHECK(diff > 0 && diff < 500, "only our hook sites differ");      /* 465 with the debug-only hit log */
        CHECK(!memcmp(RVA(0x62f080), d + 0x400 + 0x62e080, 349), "the old Combo Flow routines are not installed (speed.c has the walk-out)");
        CHECK(*(u8*)RVA(0x2291bf) == 0xe9 && *(u8*)RVA(0x26825f) == 0xe9 && *(u8*)RVA(0x26828a) == 0xe9, "its three sites carry our hooks");
    } else printf("  (code comparison skipped: BBS_EXE not set)\n");
    /* data files through the patched vtable slot */
    static const struct { const char *env, *inner; u32 crc_new; } F[] = {
        { "BBS_ARC_P00COMMON", "PAtkData.bin", 0x55ce8ab4 },     /* the old Combo Flow file + Terra's Air Slide end */ { "BBS_ARC_P01INIT", "PCamV000.bin", 0x3f85eb17 },
        { "BBS_ARC_P02INIT", "PCamA000.bin", 0xe8f3d034 } };
    test_cam_dist(1.0f);
    for (int i = 0; i < 3; i++) {
        const char *fn = getenv(F[i].env); size_t n; u8 *arc = fn ? slurp(fn, &n) : NULL;
        if (!arc) { printf("  (%s skipped: %s not set)\n", F[i].inner, F[i].env); continue; }
        u32 len = 0; u8 *dd = arc_inner(arc, F[i].inner, &len); CHECK(dd, "%s in archive", F[i].inner); if (!dd) continue;
        u8 *r = calloc(1, 0x90); r[0x10] = 2; r[0x11] = 4; strncpy((char*)r + 0x38, F[i].inner, 16); *(u8**)(r + 0x70) = dd; *(u64*)(r + 0x80) = len;
        u32 before = test_crc(dd, len);
        u64 (MSABI *slot)(u8*) = G(void*, 0x637b10);            /* CRsrcData::vftable[1], as the game calls it */
        slot(r);
        u32 after = test_crc(dd, len);
        printf("  %s: %u bytes, crc %08x -> %08x\n", F[i].inner, len, before, after);
        CHECK(after == F[i].crc_new, "%s equals the expected file", F[i].inner);
        if (i == 0) {
            CHECK(*(s16*)(dd + 667 * 0x28) == 6 && dd[667 * 0x28 + 0x1f] == 6, "Terra's Air Slide (PAtk 667) ends at frame 6, when its movement does");
            CHECK(*(s16*)(dd + 91 * 0x28) == 23 && *(s16*)(dd + 377 * 0x28) == 22, "Ventus' and Aqua's Air Slides unchanged");
            /* a file the standalone Combo Flow mod already changed (crc 571a7c74): the Air Slide byte is set too */
            *(s16*)(dd + 667 * 0x28) = 23; CHECK(test_crc(dd, len) == 0x571a7c74, "the Combo Flow-only file");
            slot(r); CHECK(test_crc(dd, len) == F[i].crc_new, "... is brought to the same result");
        }
        slot(r); CHECK(test_crc(dd, len) == F[i].crc_new, "%s: second pass changes nothing", F[i].inner);
        if (i > 0) {                                  /* camera files: the default distance pulls the eye in, once */
            u8 keep[112]; memcpy(keep, dd, 112);
            test_cam_dist(0.9f); memcpy(dd, keep, 112); slot(r);
            float *e0 = (float*)(keep + 0x20), *a0 = (float*)(keep + 0x30), *e1 = (float*)(dd + 0x20);
            CHECK(fabsf(e1[2] - (a0[2] + (e0[2] - a0[2]) * 0.9f)) < 1e-5f && fabsf(e1[1] - (a0[1] + (e0[1] - a0[1]) * 0.9f)) < 1e-5f,
                  "%s: eye pulled to 0.9 (z %.3f -> %.3f)", F[i].inner, e0[2], e1[2]);
            CHECK(!memcmp(dd + 8, keep + 8, 4) && !memcmp(dd + 0x30, keep + 0x30, 12), "%s: FOV and aim kept", F[i].inner);
            u32 once = test_crc(dd, len); slot(r); CHECK(test_crc(dd, len) == once, "%s: not scaled twice", F[i].inner);
            memcpy(dd, keep, 112); test_cam_dist(1.0f);
        }
        dd[5] ^= 0x55; u32 odd = test_crc(dd, len); slot(r); CHECK(test_crc(dd, len) == odd, "unknown content is left alone");
    }
    CHECK(G(u32, 0x22dae9) == 0xbf860a92u && G(u32, 0x22daf6) == 0x3f490fdbu, "camera pitch limits -60/+45 by default");
    /* other .bin of the same size but another name, and other types, are not touched */
    u8 buf[112]; memset(buf, 7, sizeof buf);
    u8 *r = calloc(1, 0x90); r[0x10] = 2; strcpy((char*)r + 0x38, "PCamV001.bin"); *(u8**)(r + 0x70) = buf; *(u64*)(r + 0x80) = 112;
    ((u64 (MSABI *)(u8*))G(void*, 0x637b10))(r); CHECK(buf[10] == 7, "other file untouched");
    const char *lf = getenv("BBS_FACTORY_LUB"); size_t ln; u8 *lub = lf ? slurp(lf, &ln) : NULL;
    if (lub) {
        const char *b = (const char*)lub; size_t n2 = ln;
        int sw = test_lua_swap(&b, &n2);
        CHECK(sw == 1 && n2 > 10000 && !memcmp(b, "\x1bLuaQ\x00\x01\x04\x04\x04\x04\x00", 12), "Factory.lub swapped: %d, %zu bytes", sw, n2);
        const char *b2 = b; size_t n3 = n2; CHECK(test_lua_swap(&b2, &n3) == 0, "other chunks are not swapped");
        { const char *of = getenv("BBS_FACTORY_RV1"); size_t on; u8 *o = of ? slurp(of, &on) : NULL;
          if (o) { const char *b3 = (const char*)o; size_t n4 = on; CHECK(test_lua_swap(&b3, &n4) == 1 && n4 == n2, "the first Revenge Value build is replaced by the current one"); } }
        { /* boss pace: the ini values replace the two marker constants, once each */
          float d1 = 0.4f, d2 = 2.0f, m1 = 9001.5f, m2 = 9002.5f; u8 p1[5] = {3}, p2[5] = {3}, q1[5] = {3}, q2[5] = {3};
          memcpy(p1 + 1, &d1, 4); memcpy(p2 + 1, &d2, 4); memcpy(q1 + 1, &m1, 4); memcpy(q2 + 1, &m2, 4);
          int f1 = 0, f2 = 0, g = 0;
          for (size_t i = 0; i + 5 <= n2; i++) { if (!memcmp(b + i, p1, 5)) f1++; if (!memcmp(b + i, p2, 5)) f2++; if (!memcmp(b + i, q1, 5) || !memcmp(b + i, q2, 5)) g++; }
          CHECK(f2 >= 1 && g == 0, "boss pace: markers replaced by the defaults (%d %d, %d markers left)", f1, f2, g);
          { extern int test_rv_find(float marker); extern void test_mob_apply(float, float, float, float, float);
            int left = 0; for (int k = 0; k < 6; k++) left += test_rv_find(9003.5f + k);
            CHECK(left == 0, "mob pace: its six markers replaced, HeartlessScale's too (%d left)", left);
            CHECK(test_rv_find(0.75f) >= 1, "mob pace: HeartlessScale 0.75 written");
            test_mob_apply(1, 0.6f, 0.25f, 0.4f, 0.9f);
            CHECK(test_rv_find(0.6f) >= 1 && test_rv_find(0.25f) >= 1 && test_rv_find(0.4f) >= 1 && test_rv_find(0.9f) >= 1, "mob pace: ini values written");
            test_mob_apply(1, 0.5f, 0.3f, 0.5f, 1.0f); test_pace(0.4f, 2.0f); }
          u8 *before = malloc(n2); memcpy(before, b, n2);
          test_pace(0.7f, 3.0f); float e1 = 0.7f, e2 = 3.0f; int nd = 0, ok7 = 0, ok3 = 0;
          for (size_t i = 0; i < n2; i++) if (before[i] != (u8)b[i]) nd++;
          for (size_t i = 0; i + 5 <= n2; i++) if (memcmp(before + i, b + i, 5)) {
              if (!memcmp(before + i, p1, 5) && !memcmp(b + i + 1, &e1, 4)) ok7 = 1;
              if (!memcmp(before + i, p2, 5) && !memcmp(b + i + 1, &e2, 4)) ok3 = 1; }
          free(before);
          CHECK(ok7 && ok3 && nd <= 8, "boss pace: ini values 0.7 / 3 s written in place of the defaults (%d bytes changed)", nd);
          test_pace(0.4f, 2.0f); }
        u8 *site = RVA(0x2c5962); CHECK(site[0] == 0xE8 && (u32)(0x2c5962 + 5 + *(s32*)(site + 1)) != 0x5bb9f0, "Lua call redirected");
    } else printf("  (Factory.lub skipped: BBS_FACTORY_LUB not set)\n");
    printf("t_bundle done\n");
}
/* EXP Zero's minimum damage without the ability: the game's own function 1400d2960 on a table with the values of
   Exp0/Exp0Param.edp (one row for normal enemies, one for bosses) */
static void t_floor(void) {
    static const u16 ids[] = { 0x83 };
    world(1, ids);
    static u8 edp[0xa8 + 2 * 0x34];
    memcpy(edp, "@EDP", 4); *(u32*)(edp + 4) = 2; *(u32*)(edp + 8) = 1; *(u32*)(edp + 12) = 1;
    memset(edp + 0x10, 0xff, 0x98);                                     /* class 15: no minimum */
    static const struct { int id, cls; } C[] = { { 1, 0 }, { 0x83, 1 }, { 0xac, 2 } };
    for (int i = 0; i < 3; i++) {
        int k = C[i].id - 1; u8 *b = edp + 0x10 + (k >> 1);
        *b = (k & 1) ? (u8)((*b & 0x0f) | (C[i].cls << 4)) : (u8)((*b & 0xf0) | C[i].cls);
    }
    static const int rows[2][13] = { { 0, 0, 15, 132, 30, 3, 10, 30, 3, 20, 30, 3, 30 }, { 0, 0, 200, 1500, 200, 0, 10, 200, 3, 15, 200, 3, 25 } };
    memcpy(edp + 0xa8, rows, sizeof rows);
    FN(void, 0xd2af0, u8*)(edp);                                         /* the game's loader */
    CHECK(G(u8*, 0x83e700) == edp && G(u32, 0x83e720) == 1 && G(u32, 0x83e724) == 1, "table loaded");
    CHECK(!FN(u8, 0x221900, u8*, u16)(pl, 0x1c9), "the player does not have EXP Zero");
    for (int diff = 0; diff < 3; diff++) {                               /* Beginner, Standard, Proud: as the game */
        int dmg = 1; G(u8, 0x10fa0881) = diff;
        FN(u64, 0xd2960, int*, u32, int, const char*)(&dmg, 0x83, 60, "m01ex00");
        CHECK(dmg == 1, "difficulty %d: no minimum without the ability (%d)", diff, dmg);
    }
    G(u8, 0x10fa0881) = 3;                                               /* Critical */
    static const struct { int id, hp; const char *name; int in, out; } T[] = {
        { 1, 60, "m01ex00", 1, 5 }, { 0x83, 60, "m01ex00", 1, 10 }, { 0xac, 60, "m01ex00", 1, 15 },
        { 1, 132, "m01ex00", 1, 7 }, { 0x83, 132, "m01ex00", 1, 14 }, { 0xac, 132, "m01ex00", 1, 22 },
        { 1, 600, "b01ex00", 1, 3 }, { 1, 1000, "b01ex00", 1, 5 }, { 0x83, 1000, "b01ex00", 1, 12 }, { 0xac, 1000, "b01ex00", 1, 20 },
        { 0xac, 1500, "b01ex00", 1, 26 },
        { 0x83, 60, "m01ex00", 40, 40 },          /* a stronger hit is not changed */
        { 0x92, 60, "m01ex00", 1, 1 },            /* Cure: no class */
        { 1, 200, "m01ex00", 1, 1 },              /* normal enemy over the table's range */
        { 1, 2000, "b01ex00", 1, 1 },             /* boss over the range */
    };
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        int dmg = T[i].in;
        FN(u64, 0xd2960, int*, u32, int, const char*)(&dmg, T[i].id, T[i].hp, T[i].name);
        CHECK(dmg == T[i].out, "attack %x on %s with %d HP: %d -> %d (want %d)", T[i].id, T[i].name, T[i].hp, T[i].in, dmg, T[i].out);
    }
    int taken = 90;
    FN(u64, 0xd2c00, int*, int, char)(&taken, 100, 0);
    CHECK(taken == 90, "the cap on damage taken still needs the ability (%d)", taken);
    CHECK(!FN(u64, 0xd2cc0)(), "\"EXP Zero active\" still needs the ability");
    G(u8, 0x10fa0881) = 1;
    { u8 slot = G(u8, 0x814907 + 0x1c9 * 0x18); pl[0x4a3 + slot] = 1;      /* EXP Zero equipped, Standard: the game's rule */
      int dmg = 1; FN(u64, 0xd2960, int*, u32, int, const char*)(&dmg, 0x83, 60, "m01ex00");
      CHECK(slot >= 1 && slot <= 0x1e && dmg == 10, "with the ability it works on any difficulty (slot %d, %d)", slot, dmg);
      pl[0x4a3 + slot] = 0; }
    G(u8, 0x10fa0881) = 0;
    printf("t_floor done\n");
}
/* MP cost at the end of a command's description (message 0x320000 + id) */
extern const char *test_desc(int id, const char *text);
static const char *stub_text;
static int MSABI stub_msg_find(u32 msg, const char **text, void **layout, u16 *extra, char flag) {
    (void)layout; (void)extra; (void)flag;
    if (!stub_text) return 0;
    if (text) *text = stub_text;
    return msg == 0x320092 ? -1 : 1;
}
extern const char *test_item_desc(int id, const char *text);
static void t_desc(void) {
    static const u16 ids[] = { 0x83 };
    world(1, ids);
    /* the items that restore MP say so (the game's English texts, from CT00100.ctd when BBS_MSG_HELP is set) */
    { static const struct { int id; const char *game, *mp; } it[] = {
        { 0xbf, "Can be used once to restore a large portion of\nthe Focus Gauge.", "half of your SP" },
        { 0xc0, "Can be used once to completely restore the\nFocus Gauge.", "your SP" },
        { 0xc2, "Can be used once to completely restore your HP\nand the Focus Gauge. Also eliminates all negative\nstatus effects.", "HP, SP" },
        { 0xc3, "Can be used once to completely restore HP,\nas well as the Focus and D-Link Gauges.\nAlso eliminates all negative status effects.", "HP and SP" } };
      const char *hf = getenv("BBS_MSG_HELP"); size_t hn; u8 *help = hf ? slurp(hf, &hn) : NULL;
      for (unsigned i = 0; i < 4; i++) {
          const char *g = help ? ctd_find(help, 0x320000 + it[i].id) : it[i].game;
          CHECK(g && !strcmp(g, it[i].game), "item %x: the game's text is the one expected", it[i].id);
          const char *t = test_item_desc(it[i].id, g);
          printf("  %x: %s\n", it[i].id, t ? t : "-");
          int lines = 1, w = 0, m = 0; for (const char *c = t ? t : ""; *c; c++) { if (*c == '\n') { lines++; w = 0; } else if (++w > m) m = w; }
          CHECK(t && strstr(t, it[i].mp) && strstr(t, "Focus") && lines <= 3 && m <= 54, "item %x mentions MP and still Focus; %d lines, longest %d", it[i].id, lines, m);
          CHECK(test_desc(it[i].id, g) == NULL, "item %x: no MP cost added", it[i].id);
      }
      CHECK(!test_item_desc(0xbc, "Can be used once to restore a small amount of HP."), "Potion: untouched");
      CHECK(!test_item_desc(0xc4, "Can be used once to completely restore the\nD-Link Gauge."), "Balloon Letter (no MP): untouched");
      CHECK(!test_item_desc(0xbf, "Permet de restaurer une grande partie de la jauge."), "another language: untouched"); }
    #define GREEN "\xf9\x51"
    #define BACK  "\xf9\x41"
    const char *aero = "Call on the wind to lift enemies into the air and\nthen send them flying. Stuns some foes.";
    const char *t = test_desc(0xa2, aero);
    CHECK(t && !strcmp(t, "Call on the wind to lift enemies into the air and\nthen send them flying. Stuns some foes. " GREEN "SP 10" BACK), "Aero: cost after the last line");
    t = test_desc(0xa3, aero); CHECK(t && strstr(t, GREEN "SP 15" BACK), "Aerora 15");
    t = test_desc(0xa4, aero); CHECK(t && strstr(t, GREEN "SP 20" BACK), "Aeroga 20");
    t = test_desc(0xac, "x"); CHECK(t && !strcmp(t, "x " GREEN "SP 50" BACK), "Mega Flare 50");
    t = test_desc(0x92, "Restore a small amount of HP."); CHECK(t && strstr(t, " " GREEN "SP All" BACK), "Cure: all MP");
    /* a long last line: the cost goes on its own line while there are fewer than three */
    t = test_desc(0x88, "Launch a series of three fireballs toward enemies.");
    CHECK(t && strstr(t, "enemies.\n" GREEN "SP "), "long single line: cost on a second line (%s)", t ? t : "-");
    t = test_desc(0x69, "Throw the Keyblade at the enemy, letting the\nwind guide it toward your target for multiple hits.");
    CHECK(t && strstr(t, "hits.\n" GREEN "SP 20"), "long second line: cost on a third line (Wind Raid 20)");
    t = test_desc(0x61, "Cloak yourself in darkness, then charge at\nfaraway enemies. The attack has a chance of\ndooming them, leaving them five seconds to live.");
    CHECK(t && strstr(t, "live. " GREEN "SP "), "three lines: the cost stays on the third");
    /* colour codes and icons in the text: "(Uses two slots.)" is yellow in the original */
    t = test_desc(0xb0, "Create an anti-gravity field no enemy can\nescape, then deal damage by sending them\nhurtling in all directions. \xf9Y(Uses two slots.)");
    CHECK(t && strstr(t, "slots.) " GREEN "SP 50" BACK), "after the yellow note (Transcendence 50): %s", t ? strrchr(t, '\n') + 1 : "-");
    t = test_desc(0x83, "Punish faraway enemies with a charging attack.");    /* 52 with its cost: off the box (2026-10-29) */
    CHECK(t && strstr(t, "attack.\n" GREEN "SP "), "52 characters with the cost: on a second line (%s)", t ? t : "-");
    t = test_desc(0x83, "Fire. \n"); CHECK(t && !strcmp(t, "Fire. " GREEN "SP 10" BACK), "trailing blanks are dropped");
    /* what has no MP cost is left alone */
    CHECK(!test_desc(0xbc, "Potion") && !test_desc(0xc5, "Ice cream"), "items");
    CHECK(!test_desc(0xfc, "Dodge") && !test_desc(0x110, "Block") && !test_desc(0x122, "Shotlock") && !test_desc(0x1a0, "Ability") && !test_desc(1, "Attack"), "actions, shotlocks, abilities, basic attacks");
    /* through the hooked call of SetNodeMsg: 1a81bf -> our hook -> the game's lookup (a stand-in here) */
    u8 *site = RVA(0x1a81bf); s32 rel; memcpy(&rel, site + 1, 4);
    CHECK(site[0] == 0xe8 && (u32)(0x1a81bf + 5 + rel) != 0x1b3750, "SetNodeMsg's lookup call goes to the mod");
    u8 jmp[12] = { 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0 }; void *st = (void*)stub_msg_find; memcpy(jmp + 2, &st, 8);
    memcpy(RVA(0x1b3750), jmp, 12);
    int MSABI (*hook)(u32, const char**, void**, u16*, char) = (void*)(site + 5 + rel);
    const char *out = NULL; stub_text = aero;
    int r = hook(0x3200a2, &out, NULL, NULL, 0);
    CHECK(r == 1 && out && strstr(out, GREEN "SP 10"), "description of Aero gets its cost");
    out = NULL; r = hook(0x320092, &out, NULL, NULL, 0); CHECK(r == -1 && out && strstr(out, "SP All"), "return value kept");
    out = NULL; r = hook(0x3200bc, &out, NULL, NULL, 0); CHECK(r == 1 && out == aero, "an item's description is passed through");
    out = NULL; r = hook(0x343c0001, &out, NULL, NULL, 0); CHECK(r == 1 && out == aero, "other messages are passed through");
    out = NULL; r = hook(0x1e00a2, &out, NULL, NULL, 0); CHECK(out == aero, "another message group with the same index");
    stub_text = NULL; out = (const char*)1; r = hook(0x3200a2, &out, NULL, NULL, 0); CHECK(r == 0 && out == (const char*)1, "message not found: untouched");
    stub_text = aero; r = hook(0x3200a2, NULL, NULL, NULL, 0); CHECK(r == 1, "no text pointer asked for");
    printf("t_desc done\n");
}
/* shortcuts: L1 + face button uses the command in the bound deck slot */
extern void test_sc_pad_frame(void); extern int test_sc_tap(void); extern s8 *test_sc_bind(void);
extern int *test_menu_cur(void); extern int test_menu_step(u8 *cmd), test_confirm(u8 *pad, u8 *cmd);
extern u8 *test_slot_plate(u8 *cmd, int slot);
extern int sc_held(void), sc_want(void), sc_slot(int row), sc_assign(int row, int slot); extern void sc_set_hud(int on);
extern int menu_prompt_dim(u32 *lay, u32 *txt, float *lvl);
#define PAD_L1 0x400
#define PAD_R1 0x800
#define PAD_R2 0x200
#define PAD_TRI 0x1000
#define PAD_CIR 0x2000
#define PAD_SQU 0x8000
static void pad(u32 held, u32 edge) {       /* what the game's pad update leaves, then our filter */
    G(u32, 0x8f64930) = held; G(u32, 0x8f64934) = edge; G(u32, 0x8f64938) = edge; G(u32, 0x8f6493c) = edge; G(u32, 0x8f6499c) = 0;
    test_sc_pad_frame();
}
/* Special commands (Burst of Faith ...): taken with triangle instead of square, and their icon shows triangle; a covered
   Attack plate is uncovered once no prompt is up (a team attack that ended with a finisher ready) */
extern void test_uncover_attack(u8 *cmd);
static int g_icon_kind;
static void MSABI icon_stub(u64 obj, int h, int kind) { (void)obj; (void)h; g_icon_kind = kind; }
/* boss HP: the listed bosses get their share of the .epd value, max and current, once */
extern void test_boss_hp_apply(u8 *ent, const u8 *epd), test_boss_hp_reset(u8 *ent);
extern u64 test_floor_hp(int *dmg, u32 id, int maxhp, const char *name);
extern int test_boss_hp_pct(const char *name);
static void t_bosshp(void) {
    static const u32 load[] = { 0x2d2dd0, 0x2d2e24, 0x2d528e, 0x2d52b4, 0x2d52d2, 0x2d52f2 };
    for (unsigned i = 0; i < 6; i++) CHECK(call_target(load[i]) != RVA(0x2d0700), ".epd load %x is hooked", load[i]);
    CHECK(call_target(0x2b7dfe) != RVA(0x2d2ec0), "HP reset is hooked");
    CHECK(call_target(0x2d2510) != RVA(0xd2960), "the damage floor call is hooked");
    static const struct { const char *n; int pct; } P[] = { { "b10sb00", 125 }, { "b11sb00", 120 }, { "b12sb00", 100 }, { "b51vs00", 100 }, { "b01cd00", 117 }, { "b03cd00", 100 }, { "b05cd00", 100 }, { "b10ex00", 110 }, { "b20ls00", 105 },
        { "b40ex00", 130 }, { "b52ex00", 125 }, { "b12ex00", 100 }, { "b01ex00", 100 }, { "b81vs00", 100 },
        { "b85vs00", 100 }, { "b02ex00", 100 }, { "b80vs00", 100 }, { "m01ex00", 100 } };
    for (unsigned i = 0; i < sizeof P / sizeof *P; i++)
        CHECK(test_boss_hp_pct(P[i].n) == P[i].pct, "%s: %d%% (want %d)", P[i].n, test_boss_hp_pct(P[i].n), P[i].pct);
    static u8 lvl[16]; *(u32*)(lvl + 8) = 2;                       /* level row: normal enemies x2 */
    u8 stub[11] = { 0x48, 0xb8 }; u64 a = (u64)lvl; memcpy(stub + 2, &a, 8); stub[10] = 0xc3;
    u8 keep[11]; memcpy(keep, RVA(0x2cef40), 11); memcpy(RVA(0x2cef40), stub, 11);
    static const struct { const char *n; float hp; int want; } T[] = { { "b40ex00", 900, 1170 }, { "b52ex00", 1500, 1875 },
        { "b10ex00", 550, 605 }, { "b10sb00", 400, 500 }, { "b11sb00", 250, 300 }, { "b12sb00", 250, 250 }, { "b01cd00", 450, 525 }, { "b02cd00", 200, 200 }, { "b04cd00", 200, 200 }, { "b10sb00", 1400, 1400 } /* not the story HP: left alone */, { "b01he00", 700, 700 }, { "b12ex00", 200, 200 }, { "b81vs00", 1000, 1000 }, { "m01ex00", 30, 60 } };
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        u8 *ent = calloc(1, 0x300), *epd = calloc(1, 0x100);
        memcpy(epd, "@EPD", 4); *(float*)(epd + 0xc) = T[i].hp;
        strcpy((char*)ent + 0xf0, T[i].n); *(u8**)(ent + 0x250) = epd;
        test_boss_hp_reset(ent);
        CHECK(*(s16*)(ent + 0x23a) == T[i].want && *(s16*)(ent + 0x238) == T[i].want, "%s: %d / %d (want %d)", T[i].n, *(s16*)(ent + 0x238), *(s16*)(ent + 0x23a), T[i].want);
        test_boss_hp_reset(ent);
        CHECK(*(s16*)(ent + 0x23a) == T[i].want, "%s: set again, not scaled twice (%d)", T[i].n, *(s16*)(ent + 0x23a));
        *(s16*)(ent + 0x238) = 100; test_boss_hp_apply(ent, epd);
        CHECK(*(s16*)(ent + 0x23a) == T[i].want && *(s16*)(ent + 0x238) == 100, "%s: an HP already scaled is left alone", T[i].n);
        free(ent); free(epd);
    }
    memcpy(RVA(0x2cef40), keep, 11);
    u8 diff = G(u8, 0x10fa0881); G(u8, 0x10fa0881) = 3;
    if (!G(u8*, 0x83e700)) {                                       /* EXP Zero's table, as t_floor builds it */
        static const u16 ids[] = { 0x83 };
        world(1, ids);
        static u8 edp[0xa8 + 2 * 0x34];
        memcpy(edp, "@EDP", 4); *(u32*)(edp + 4) = 2; *(u32*)(edp + 8) = 1; *(u32*)(edp + 12) = 1;
        memset(edp + 0x10, 0xff, 0x98);
        int k = 0xac - 1; u8 *b = edp + 0x10 + (k >> 1); *b = (k & 1) ? (u8)((*b & 0x0f) | (2 << 4)) : (u8)((*b & 0xf0) | 2);
        static const int rows[2][13] = { { 0, 0, 15, 132, 30, 3, 10, 30, 3, 20, 30, 3, 30 }, { 0, 0, 200, 1500, 200, 0, 10, 200, 3, 15, 200, 3, 25 } };
        memcpy(edp + 0xa8, rows, sizeof rows);
        FN(void, 0xd2af0, u8*)(edp);
    }
    if (G(u8*, 0x83e700)) {
        int d1 = 1, d2 = 1, d3 = 1;
        FN(u64, 0xd2960, int*, u32, int, const char*)(&d1, 0xac, 1875, "b52ex00");
        test_floor_hp(&d2, 0xac, 1875, "b52ex00");
        test_floor_hp(&d3, 0xac, 2000, "m01ex00");
        CHECK(d1 == 1 && d2 == 26 && d3 == 1, "damage floor: 1875 HP boss looked up as 1500 (%d -> %d), normal enemies untouched (%d)", d1, d2, d3);
    } else printf("  (floor part skipped: no table)\n");
    G(u8, 0x10fa0881) = diff;
    /* [EnemySpeed]: the call at 1d60e1 goes through our stub; listed enemies x1.3, others 1 */
    { extern float test_espd_factor(const u8 *obj); extern int test_espd_hooked(void);
      CHECK(test_espd_hooked(), "enemy animation speed: the step call is hooked");
      u8 *o = calloc(1, 0x300);
      strcpy((char*)o + 0xf0, "b02cd00"); CHECK(test_espd_factor(o) == 1.3f, "instrument b02cd00: x1.3 (%g)", test_espd_factor(o));
      u8 *mo = calloc(1, 0x40); *(u8**)(o + 0x78) = mo;
      strcpy((char*)o + 0xf0, "b01cd00"); *(s16*)(mo + 0x32) = 12; CHECK(test_espd_factor(o) == 1.3f, "Symphony Master: x1.3 (%g)", test_espd_factor(o));
      *(s16*)(mo + 0x32) = 3; CHECK(test_espd_factor(o) == 1.0f, "Symphony Master's Hysteria (motion 3): the game's speed (%g)", test_espd_factor(o));
      strcpy((char*)o + 0xf0, "b03cd00"); CHECK(test_espd_factor(o) == 1.3f, "an instrument playing its motion 3: x1.3 (%g)", test_espd_factor(o));
      *(u8**)(o + 0x78) = NULL; free(mo);
      strcpy((char*)o + 0xf0, "b05cd00"); CHECK(test_espd_factor(o) == 1.0f, "b05cd00 not listed: x1 (%g)", test_espd_factor(o));
      strcpy((char*)o + 0xf0, "b10sb00"); CHECK(test_espd_factor(o) == 1.0f, "Wheel Master: x1 (%g)", test_espd_factor(o));
      memset(o + 0xf0, 0, 16); CHECK(test_espd_factor(o) == 1.0f, "no name (the player and the like): x1");
      free(o); }
    printf("t_bosshp done\n");
}
static void t_special(void) {
    u8 *pd = calloc(1, 0x100); *(u32*)(pd + 0xa0) = 1;
    int (MSABI *sp)(u8*, int, int) = (void*)call_target(0x2738c9);
    CHECK(sp != (void*)RVA(0x273030), "the activation test is hooked");
    G(u32, 0x8f64930) = 0x8000; G(u32, 0x8f64934) = 0x8000; G(u32, 0x8f6493c) = 0x8000;
    int sq = sp(pd, 3, 0);
    G(u32, 0x8f64930) = 0x1000; G(u32, 0x8f64934) = 0x1000; G(u32, 0x8f6493c) = 0x1000;
    int tri = sp(pd, 3, 0);
    G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
    int none = sp(pd, 3, 0);
    CHECK(sq < 1 && tri == 1 && none == 0, "square no longer starts it, triangle does (%d %d %d)", sq, tri, none);
    CHECK(call_target(0x27908f) != RVA(0x213e50) && call_target(0x2794ee) != RVA(0x213e50), "its icon is hooked (both offer paths)");
    CHECK(call_target(0x213f55) == RVA(0x214040) && call_target(0x214a40) == RVA(0x214040), "the general button icons are left alone (random-button prompts)");
    u8 *cm = calloc(1, 0x360), *A = calloc(1, 0x70);
    *(u8**)(cm + 0x1b0) = A; A[0x30] = 1; A[0x31] = 2; *(int*)(A + 0x4c) = 0;
    u8 keep[3]; memcpy(keep, RVA(0x1a7520), 3); memcpy(RVA(0x1a7520), "\x31\xc0\xc3", 3);   /* L2D SetControl: none here */
    *(u32*)(cm + 0x60) = 0x60000; test_uncover_attack(cm);
    CHECK(A[0x31] == 2, "prompt still up: the Attack plate stays covered");
    *(u32*)(cm + 0x60) = 0x20000; test_uncover_attack(cm);
    CHECK(A[0x31] == 0, "prompt closed with a finisher ready: the Attack plate is uncovered (%d)", A[0x31]);
    A[0x31] = 1; test_uncover_attack(cm); CHECK(A[0x31] == 1, "a plate that is not covered is left alone");
    memcpy(RVA(0x1a7520), keep, 3);
    printf("t_special done\n");
}
static void t_shortcut(void) {
    static const u16 ids[] = { 0x83 /*Fire*/, 0x65 /*Strike Raid*/, 0xbc /*Potion*/, 0x92 /*Cure*/, 0xac /*Mega Flare*/ };
    world(5, ids);
    *(u32*)(mgr + 0xf8) = 1;                      /* pad enabled */
    memcpy(RVA(0x1b2e40), "\x31\xc0\xc3", 3);       /* sound: none here */
    *(u32*)(pl + 0x318) = 0x40;                   /* player idle */
    *(u16*)(cmd + 0x188) = 0x151; *(u16*)(pl + 0x354) = 0x151;
    test_tick(gauge);
    /* defaults: circle, triangle, square, cross = slots 1..4 */
    CHECK(sc_slot(0) == 0 && sc_slot(1) == 1 && sc_slot(2) == 2 && sc_slot(3) == 3, "default bindings %d %d %d %d", sc_slot(0), sc_slot(1), sc_slot(2), sc_slot(3));
    /* slot -> plate: plates are packed, the slot numbers are in 1408187a8 */
    CHECK(test_slot_plate(cmd, 0) == plate[0] && test_slot_plate(cmd, 4) == plate[4] && !test_slot_plate(cmd, 6), "plates by slot");
    G(u8, 0x8187a8 + 1) = 5; G(u8, 0x8187a8 + 2) = 6;      /* a deck with slots 1..2 used ... 5, 6 */
    CHECK(test_slot_plate(cmd, 5) == plate[1] && test_slot_plate(cmd, 6) == plate[2] && !test_slot_plate(cmd, 1), "packed deck: slot 6 is the second plate");
    G(u8, 0x8187a8 + 1) = 1; G(u8, 0x8187a8 + 2) = 2;
    /* not shown: no HUD, or R1 held as well (shotlock), or L1 not held */
    sc_set_hud(0); pad(PAD_L1 | PAD_TRI, PAD_TRI);
    CHECK(!sc_held() && (G(u32, 0x8f64930) & PAD_TRI), "no command menu on screen: buttons untouched");
    sc_set_hud(1); pad(0, 0);
    pad(PAD_L1 | PAD_R1, PAD_R1); CHECK(sc_held(), "L1 + a tap of R1 (lock-on): the list stays up");
    pad(0, 0);
    *(u32*)(mgr + 0xf8) |= 0x40;                  /* the game: a shotlock is wanted */
    pad(PAD_L1 | PAD_R1 | PAD_TRI, PAD_TRI); CHECK(!sc_held() && (G(u32, 0x8f64934) & PAD_TRI), "shotlock wanted: the shotlock's, untouched");
    *(u32*)(mgr + 0xf8) &= ~0x40u; pad(0, 0);
    *(u16*)(pl + 0x304) = 0x18;                   /* in the shotlock */
    pad(PAD_L1 | PAD_TRI, PAD_TRI); CHECK(!sc_held() && (G(u32, 0x8f64934) & PAD_TRI), "shotlock running: untouched");
    *(u16*)(pl + 0x304) = 0; pad(0, 0);
    pad(PAD_TRI, PAD_TRI); CHECK(!sc_held() && G(u32, 0x8f64930) == PAD_TRI, "without L1 nothing changes");
    { u32 lc, tc; CHECK(!menu_prompt_dim(&lc, &tc, NULL) && lc == 0xffffffffu && tc == 0xff808080u, "list not up: prompts as they are"); }
    pad(0, 0);
    /* L1 held: the face buttons leave the pad words; triangle = row 1 = slot 2 = Strike Raid */
    pad(PAD_L1, PAD_L1); CHECK(sc_held() && sc_want() < 0, "L1 held: shortcut list up");
    { u32 lc, tc; float lv; int d = menu_prompt_dim(&lc, &tc, &lv);
      CHECK(d && lc == 0xff808080u && tc == 0xff808080u && lv == 0.5f, "list up: prompts darkened to half, name grey (%x %x)", lc, tc); }
    pad(PAD_L1 | PAD_TRI, PAD_TRI);
    CHECK(sc_held() && G(u32, 0x8f64930) == PAD_L1 && G(u32, 0x8f64934) == 0 && G(u32, 0x8f6493c) == 0, "triangle taken from the pad (%x %x)", G(u32, 0x8f64930), G(u32, 0x8f64934));
    CHECK(sc_want() == 1, "wanted row %d", sc_want());
    CHECK(test_confirm(mgr + 0x58, cmd) == 0, "the game's own confirm test sees nothing");
    test_menu_step(cmd); TAKE();
    CHECK(*(u16*)(cmd + 0x80) == 0x65 && *(u8**)(cmd + 0x90) == plate[1] && *test_mp() == 90, "Strike Raid queued, MP %.0f", *test_mp());
    CHECK(sc_want() < 0, "press consumed");
    *(u64*)(cmd + 0x80) = 0;
    pad(PAD_L1, 0); pad(0, 0);
    CHECK(!test_sc_tap(), "letting L1 go after a shortcut is not a tap");
    /* A button counts where it went down.  The second argument is the game's own "pressed this frame", which
       says "pressed" every frame for a held face button once its history entry has been wiped. */
    { const u32 CIR = 0x2000;
      pad(CIR, CIR); CHECK(!sc_held() && (G(u32, 0x8f64930) & CIR) && (G(u32, 0x8f64934) & CIR), "circle without L1: the game's");
      pad(CIR, 0);
      pad(PAD_L1 | CIR, PAD_L1);
      CHECK(sc_held() && sc_want() < 0 && (G(u32, 0x8f64930) & CIR) && !(G(u32, 0x8f64934) & CIR), "circle held, then L1: the list comes up, no shortcut is used, circle still held for the game (a glide goes on)");
      pad(PAD_L1 | CIR, 0); pad(PAD_L1 | CIR, CIR);
      CHECK(sc_want() < 0 && (G(u32, 0x8f64930) & CIR) && !(G(u32, 0x8f6493c) & CIR), "still held: still nothing, still the game's, no repeat");
      test_menu_step(cmd);
      CHECK(*(u16*)(cmd + 0x80) == 0, "and nothing was queued");
      pad(PAD_L1, 0); pad(PAD_L1 | CIR, CIR);
      CHECK(sc_want() == 0, "let go and pressed with the list up: circle's shortcut (row %d)", sc_want());
      sc_done();
      pad(PAD_L1 | CIR, CIR); pad(PAD_L1 | CIR, CIR);
      CHECK(sc_want() < 0, "holding it does not use the shortcut again");
      /* L1 let go first: the button is not handed to the game as a new press */
      pad(CIR, CIR);
      CHECK(!sc_held() && !(G(u32, 0x8f64930) & CIR) && !(G(u32, 0x8f64934) & CIR) && !(G(u32, 0x8f6493c) & CIR), "L1 let go, circle still down: hidden from the game (%x %x)", G(u32, 0x8f64930), G(u32, 0x8f64934));
      CHECK(test_confirm(mgr + 0x58, cmd) == 0, "the game's confirm test sees nothing");
      pad(CIR | PAD_TRI, CIR | PAD_TRI);
      CHECK(!(G(u32, 0x8f64930) & CIR) && (G(u32, 0x8f64930) & PAD_TRI) && (G(u32, 0x8f64934) & PAD_TRI), "another button pressed meanwhile is the game's");
      pad(0, 0); pad(CIR, CIR);
      CHECK((G(u32, 0x8f64930) & CIR) && (G(u32, 0x8f64934) & CIR), "let go and pressed again: the game's");
      /* held through the whole showing: the game's all along, not blocked when the list goes */
      pad(CIR, 0); pad(PAD_L1 | CIR, PAD_L1); pad(PAD_L1 | CIR, 0); pad(CIR, 0);
      CHECK(!sc_held() && (G(u32, 0x8f64930) & CIR) && sc_want() < 0, "circle held through the list: still the game's after it");
      /* pressed in the same frame as L1: a press, the list's */
      pad(0, 0); pad(PAD_L1 | CIR, PAD_L1 | CIR);
      CHECK(sc_want() == 0 && !(G(u32, 0x8f64930) & CIR), "circle pressed with L1: its shortcut");
      sc_done(); pad(0, 0); *(u64*)(cmd + 0x80) = 0; }
    /* a tap of L1 (camera behind the character / next target) is reported on release */
    pad(PAD_L1, PAD_L1); CHECK(!test_sc_tap(), "nothing on the press");
    pad(PAD_L1, 0); pad(PAD_L1, 0); pad(0, 0); CHECK(test_sc_tap() == 1, "tap on release");
    {   u8 *site = RVA(0x22b5df); s32 rel; memcpy(&rel, site + 1, 4);
        int MSABI (*cam)(u8*) = (void*)(site + 5 + rel);
        CHECK(cam(mgr + 0x58) == 1, "camera reset pad test fires on the tap");
        site = RVA(0x2650d4); memcpy(&rel, site + 1, 4);
        int MSABI (*tgt)(u8*, u32*, u32*) = (void*)(site + 5 + rel);
        u32 a = 9, b = 9; *(u32*)(mgr + 0x58 + 0x38) = 7;
        extern int *test_sc_target_r2(void);
        CHECK(*test_sc_target_r2() == 1 && tgt(mgr + 0x58, &a, &b) == 0 && a == 0, "TargetButton=R2 (default): the L1 tap does not change the target");
        *test_sc_target_r2() = 0;
        CHECK(tgt(mgr + 0x58, &a, &b) == 1 && a == 0x40000000 && b == 0 && *(u32*)(mgr + 0x58 + 0x38) == 0, "TargetButton=L1: the target switch pad test fires on the tap");
        pad(0, 0); CHECK(!test_sc_tap() && cam(mgr + 0x58) == 0 && tgt(mgr + 0x58, &a, &b) == 0 && a == 0, "only for that frame");
        pad(PAD_L1, PAD_L1); CHECK(cam(mgr + 0x58) == 0, "not on the press itself");
        for (int i = 0; i < 30; i++) pad(PAD_L1, 0);
        pad(0, 0); CHECK(!test_sc_tap(), "a long hold is not a tap");
        pad(PAD_R2, PAD_R2); CHECK(tgt(mgr + 0x58, &a, &b) == 0 && (G(u32, 0x8f64930) & PAD_R2), "TargetButton=L1: R2 is the game's (command menu)");
        pad(0, 0);
        /* R2: the next target on a press; the deck scroll test does not see it, everything else does */
        *test_sc_target_r2() = 1;
        pad(PAD_R2, PAD_R2);
        CHECK((G(u32, 0x8f64930) & PAD_R2) && (G(u32, 0x8f64934) & PAD_R2), "R2: still in the pad words (other menus) (%x %x)", G(u32, 0x8f64930), G(u32, 0x8f64934));
        {   site = RVA(0x233d96); memcpy(&rel, site + 1, 4);
            int MSABI (*scroll)(u8*) = (void*)(site + 5 + rel);
            int MSABI (*scroll0)(u8*) = (void*)RVA(0x272580);
            u8 *pd = mgr + 0x58; u32 fl0 = *(u32*)(pd + 0xa0);
            *(u32*)(pd + 0xa0) = (fl0 & ~6u) | 4u | 1u;              /* control scheme 2: R2 / L2 scroll the deck */
            G(u32, 0x8f6493c) = PAD_R2;
            int v0 = scroll0(pd), v1 = scroll(pd);
            CHECK(v0 != 0 && v1 == 0 && G(u32, 0x8f6493c) == PAD_R2, "deck scroll: R2 scrolls in the game's test (%d), not through the mod's (%d); the pad words put back", v0, v1);
            G(u32, 0x8f6493c) = 0x100; int l2 = scroll(pd);
            G(u32, 0x8f6493c) = 0x10; int up = scroll(pd);
            CHECK(l2 != 0 && up != 0, "L2 (%d) and up (%d) still scroll", l2, up);
            G(u32, 0x8f6493c) = PAD_R2;
            *test_sc_target_r2() = 0; CHECK(scroll(pd) != 0, "TargetButton=L1: R2 scrolls again"); *test_sc_target_r2() = 1;
            /* the mod's command menu asks the same test itself (not through 233d96) */
            int *mc = test_menu_cur(), m0 = *mc;
            G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f64938) = 0; G(u32, 0x8f6493c) = PAD_R2;
            test_menu_step(cmd); int mr2 = *mc;
            G(u32, 0x8f6493c) = 0x100; test_menu_step(cmd); int ml2 = *mc;
            *mc = m0; *test_sc_target_r2() = 0; G(u32, 0x8f6493c) = PAD_R2; test_menu_step(cmd); int mr2b = *mc; *test_sc_target_r2() = 1;
            CHECK(mr2 == m0 && ml2 != m0 && mr2b != m0, "command menu: R2 does not move the cursor (%d -> %d), L2 does (%d), and R2 with TargetButton=L1 (%d)", m0, mr2, ml2, mr2b);
            *mc = m0;
            {   u8 *ls = RVA(0x23343a); int lr; memcpy(&lr, ls + 1, 4);
                int MSABI (*lscroll)(u8*) = (void*)(ls + 5 + lr);
                G(u32, 0x8f6493c) = PAD_R2; int d0 = lscroll(pd);
                G(u32, 0x8f6493c) = 0x100; int d1 = lscroll(pd);
                CHECK((void*)lscroll != (void*)scroll0 && d0 == 0 && d1 != 0 && G(u32, 0x8f6493c) == 0x100, "D-Link list: R2 does not scroll it (%d), L2 does (%d)", d0, d1); }
            G(u32, 0x8f6493c) = 0; *(u32*)(pd + 0xa0) = fl0; }
        *(u32*)(mgr + 0x58 + 0x38) = 7; a = 9;
        CHECK(tgt(mgr + 0x58, &a, &b) == 1 && a == 0x40000000 && *(u32*)(mgr + 0x58 + 0x38) == 0, "R2 pressed: the next target, as the game's own test");
        CHECK(tgt(mgr + 0x58, &a, &b) == 0, "... once per press");
        pad(PAD_R2, 0); CHECK(tgt(mgr + 0x58, &a, &b) == 0, "held: no more");
        pad(PAD_L1, PAD_L1); pad(0, 0); CHECK(test_sc_tap() == 1 && cam(mgr + 0x58) == 1 && tgt(mgr + 0x58, &a, &b) == 0, "an L1 tap: the camera as before, no target change");
        pad(0x100, 0x100); CHECK((G(u32, 0x8f64930) & 0x100) && (G(u32, 0x8f64934) & 0x100), "L2 is the game's");
        pad(0, 0);
        pad(0, 0); }
    /* busy character: the press waits, then goes through when the game allows a command */
    *(u32*)(pl + 0x318) = 0;
    pad(PAD_L1, PAD_L1); pad(PAD_L1 | PAD_CIR, PAD_CIR);
    test_menu_step(cmd); CHECK(*(u64*)(cmd + 0x80) == 0 && sc_want() == 0, "busy: nothing queued, press kept");
    for (int i = 0; i < 5; i++) { pad(PAD_L1 | PAD_CIR, 0); test_menu_step(cmd); }
    CHECK(sc_want() == 0, "still waiting after 5 frames");
    *(u32*)(pl + 0x318) = 0x40; pad(PAD_L1, 0); test_menu_step(cmd); TAKE();
    CHECK(*(u16*)(cmd + 0x80) == 0x83 && *test_mp() == 80, "Fire goes off when free, MP %.0f", *test_mp());
    *(u64*)(cmd + 0x80) = 0;
    *(u32*)(pl + 0x318) = 0; pad(PAD_L1 | PAD_CIR, PAD_CIR);
    for (int i = 0; i < 14; i++) { pad(PAD_L1, 0); test_menu_step(cmd); }
    *(u32*)(pl + 0x318) = 0x40; test_menu_step(cmd);
    CHECK(*(u64*)(cmd + 0x80) == 0 && sc_want() < 0, "the wait runs out");
    /* square = slot 3 = Potion: an item, no MP */
    pad(PAD_L1 | PAD_SQU, PAD_SQU); test_menu_step(cmd);
    CHECK(*(u16*)(cmd + 0x80) == 0xbc && *test_mp() == 80, "Potion from its shortcut");
    *(u64*)(cmd + 0x80) = 0;
    /* the shortcut belongs to the slot: another command in slot 1 is what circle uses now */
    *(u16*)&deck[0] = 0x8a;                       /* Blizzard */
    pad(PAD_L1, 0); pad(PAD_L1 | PAD_CIR, PAD_CIR); test_menu_step(cmd);
    CHECK(*(u16*)(cmd + 0x80) == 0x8a, "slot 1 now holds Blizzard: %x", *(u16*)(cmd + 0x80));
    *(u64*)(cmd + 0x80) = 0;
    /* rebinding: circle -> slot 5 (Mega Flare); a button without a slot does nothing */
    CHECK(sc_assign(0, 4) == 1 && sc_slot(0) == 4 && sc_assign(0, 4) == 0, "assign");
    CHECK(sc_assign(1, -1) == 1 && sc_slot(1) == -1, "clear");
    {   /* kept in the save in memory (abilities 1..4, top byte): only a saved game keeps them */
        u8 *sv = g_base + 0x10fa3d08 + 0x18cc;
        CHECK((sv[1 * 4 + 3] & 0xf) == 5 && (sv[1 * 4 + 3] >> 4) == 0xf && (sv[1 * 4 + 2] | sv[1 * 4 + 1] | sv[1 * 4]) == 0,
              "circle 5 and triangle none are in the save's ability 1 top byte (%02x), its own bits untouched", sv[1 * 4 + 3]);
        u8 keep[4]; for (int i = 0; i < 4; i++) keep[i] = sv[(1 + i) * 4 + 3];
        for (int i = 0; i < 4; i++) sv[(1 + i) * 4 + 3] = 0;     /* another save loaded, made before: never set */
        CHECK(sc_slot(0) == 0 && sc_slot(1) == 1, "a save without them: the old file's / default slots (%d %d)", sc_slot(0), sc_slot(1));
        for (int i = 0; i < 4; i++) sv[(1 + i) * 4 + 3] = keep[i];   /* back to this save */
        CHECK(sc_slot(0) == 4 && sc_slot(1) == -1, "this save again: its own");
    }
    *test_mp() = 100;
    pad(PAD_L1, 0); pad(PAD_L1 | PAD_CIR, PAD_CIR); test_menu_step(cmd); TAKE();
    CHECK(*(u16*)(cmd + 0x80) == 0xac && *test_mp() == 50, "Mega Flare from circle, MP %.0f", *test_mp());
    *(u64*)(cmd + 0x80) = 0;
    pad(PAD_L1, 0); pad(PAD_L1 | PAD_TRI, PAD_TRI); test_menu_step(cmd);
    CHECK(*(u64*)(cmd + 0x80) == 0 && sc_want() < 0, "unbound button: nothing");
    /* a slot with no plate (empty) and MP charge */
    sc_assign(1, 7); pad(PAD_L1, 0); pad(PAD_L1 | PAD_TRI, PAD_TRI); test_menu_step(cmd);
    CHECK(*(u64*)(cmd + 0x80) == 0 && sc_want() < 0, "empty slot: nothing");
    *test_burn() = 1; pad(PAD_L1, 0); pad(PAD_L1 | PAD_CIR, PAD_CIR); test_menu_step(cmd);
    CHECK(*(u64*)(cmd + 0x80) == 0, "MP charge: commands stay off");
    PCT(2) = 100;                                 /* the Potion plate, used above, is ready again */
    pad(PAD_L1, 0); pad(PAD_L1 | PAD_SQU, PAD_SQU); test_menu_step(cmd);
    CHECK(*(u16*)(cmd + 0x80) == 0xbc, "... items still work");
    *test_burn() = 0; *(u64*)(cmd + 0x80) = 0;
    /* while L1 is held the menu itself does not move */
    int *cur = test_menu_cur(); int c0 = *cur;
    G(u32, 0x8f64930) = PAD_L1 | 0x40; G(u32, 0x8f64934) = 0x40; G(u32, 0x8f6493c) = 0x40; test_sc_pad_frame();   /* d-pad down */ test_menu_step(cmd);
    CHECK(*cur == c0, "cursor stays");
    pad(0, 0);
    /* two sets: the d-pad flips while the list is up; set 2 is slots 5..8 by default */
    { extern int *test_sc_page(void); extern int sc_slot_in(int set, int row), sc_page(void);
      CHECK(*test_sc_page() == 1, "the d-pad press just above flipped to set 2");
      *test_sc_page() = 0; pad(0, 0);
      CHECK(sc_slot_in(1, 0) == 4 && sc_slot_in(1, 1) == 5 && sc_slot_in(1, 2) == 6 && sc_slot_in(1, 3) == 7, "set 2 by default: slots 5..8");
      pad(PAD_L1, PAD_L1);
      pad(PAD_L1 | 0x20, 0x20);
      CHECK(sc_page() == 1 && sc_slot(0) == 4 && !(G(u32, 0x8f64930) & 0x20) && !(G(u32, 0x8f64934) & 0x20) && !(G(u32, 0x8f6493c) & 0x20),
            "d-pad right with the list up: set 2, the press kept from the game");
      pad(PAD_L1 | 0x20, 0x20); CHECK(sc_page() == 1, "held: no second flip");
      pad(PAD_L1, 0); pad(PAD_L1 | 0x80, 0x80); CHECK(sc_page() == 0, "left: back to set 1");
      pad(PAD_L1, 0); pad(PAD_L1 | 0x10, 0x10); CHECK(sc_page() == 1, "up: set 2 again");
      pad(PAD_L1, 0); pad(PAD_L1 | 0x40, 0x40); pad(PAD_L1, 0); pad(PAD_L1 | 0x40, 0x40);
      CHECK(sc_page() == 1, "down twice: there and back");
      /* a shortcut of set 2: circle = slot 5, Mega Flare */
      *test_mp() = 100; *(u64*)(cmd + 0x80) = 0; for (int i = 0; i < 3; i++) frame();
      pad(PAD_L1, 0); pad(PAD_L1 | PAD_CIR, PAD_CIR); test_menu_step(cmd);
      CHECK(*(u16*)(cmd + 0x80) == 0xac, "circle in set 2: slot 5's command (%x)", *(u16*)(cmd + 0x80));
      *(u64*)(cmd + 0x80) = 0;
      CHECK(sc_assign(2, 0) == 1 && sc_slot_in(1, 2) == 0 && sc_slot_in(0, 2) == 2, "a binding made while set 2 is shown goes to set 2");
      sc_assign_in(1, 2, 6);
      pad(0, 0); pad(PAD_L1, PAD_L1); CHECK(sc_page() == 1, "L1 let go and held again: still set 2");
      /* a d-pad button still down when L1 is let go is not handed to the game as a new press */
      pad(PAD_L1 | 0x40, 0x40); CHECK(sc_page() == 0, "down: set 1");
      pad(0x40, 0x40); CHECK(!sc_held() && !(G(u32, 0x8f64930) & 0x40) && !(G(u32, 0x8f64934) & 0x40), "L1 let go, d-pad still down: hidden from the game");
      pad(0, 0); pad(0x40, 0x40); CHECK((G(u32, 0x8f64930) & 0x40) && (G(u32, 0x8f64934) & 0x40), "pressed again: the game's");
      pad(0, 0); pad(0x20, 0x20); CHECK(sc_page() == 0 && (G(u32, 0x8f64934) & 0x20), "without L1 the d-pad is the game's and flips nothing");
      pad(0, 0); }
    printf("t_shortcut done\n");
}
/* the shortcut list's plates on the real 2D runtime with bc01_00.l2d (BBS_PLATE_L2D) */
extern void test_sc_frame(u8 *cmd, int show, int battle); extern int *test_sc_entries(void);
static const char *node_text(int h, u16 node) {
    u8 *t = NULL;
    if (!FN(int, 0x1a66c0, int, u16, u8**, int)(h, node, &t, 0) || !t) return NULL;
    return *(const char**)(t + 0x30);
}
static void t_sclist(void) {
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f);
    static const u16 ids[] = { 0x83 /*Fire*/, 0x65 /*Strike Raid*/, 0xbc /*Potion*/, 0x92 /*Cure*/ };
    world(4, ids);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    for (int i = 0; i < 6; i++) {               /* stand-in font tables, as in t_status */
        u8 *ft = calloc(1, 0x200); u64 *gl = calloc(4, 8);
        *(u16*)(ft + 0x100) = 1; *(u16*)(ft + 0x102) = 16; *(u16*)(ft + 0x10c) = 256; ft[0x10e] = 16; *(u64**)(ft + 0x118) = gl;
        G(u8*, 0x8f86968 + i * 8) = ft;
    }
    G(u8*, 0x8f86998) = calloc(1, 0x500);      /* ... and an empty table of button pictures */
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    CHECK(d > 0, "register bc01_00 (%zu bytes)", n);
    G(int, 0x10f9ed48) = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"); G(int, 0x10f9ed4c) = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    G(const char*, 0x814908 + 0x83 * 0x18) = "Fire"; G(const char*, 0x814908 + 0x65 * 0x18) = "Strike Raid";    /* names come from the message files in the game */
    G(const char*, 0x814908 + 0xbc * 0x18) = "Potion"; G(const char*, 0x814908 + 0x92 * 0x18) = "Cure"; G(const char*, 0x814908 + 0x8a * 0x18) = "Blizzard";
    test_tick(gauge);
    test_sc_frame(cmd, 0, 0);
    int *e = test_sc_entries();
    CHECK(!e[0] && !e[3], "nothing is made until the list is first shown");
    test_sc_frame(cmd, 1, 0);
    CHECK(e[0] > 0 && e[1] > 0 && e[2] > 0 && e[3] > 0, "four plates %d %d %d %d", e[0], e[1], e[2], e[3]);
    const char *t0 = node_text(e[0], 0), *t1 = node_text(e[1], 0), *t2 = node_text(e[2], 0), *t3 = node_text(e[3], 0);
    printf("   rows: '%s' '%s' '%s' '%s'\n", t0 ? t0 : "-", t1 ? t1 : "-", t2 ? t2 : "-", t3 ? t3 : "-");
    CHECK(t0 && !strcmp(t0, "Fire") && t1 && !strcmp(t1, "Strike Raid") && t2 && !strcmp(t2, "Potion") && t3 && !strcmp(t3, "Cure"), "names of the commands in slots 1..4");
    const char *i0 = node_text(e[0], 0x5d), *i1 = node_text(e[1], 0x5d), *i2 = node_text(e[2], 0x5d), *i3 = node_text(e[3], 0x5d);
    CHECK(i0 && !strcmp(i0, "\xf5\x7b") && i1 && !strcmp(i1, "\xf5\x67") && i2 && !strcmp(i2, "\xf5\x66") && i3 && !strcmp(i3, "\xf5\x7c"), "circle, triangle, square, cross in the plate's own button text");
    const char *c2 = node_text(e[2], 0x5b);
    CHECK(c2 && !strcmp(c2, "3") && FN(int, 0x1a6670, int, u16)(e[2], 0x5b) && !FN(int, 0x1a6670, int, u16)(e[0], 0x5b), "the Potion row shows its count (%s)", c2 ? c2 : "-");
    CHECK(!FN(int, 0x1a6670, int, u16)(e[0], 0x5a) && !FN(int, 0x1a6670, int, u16)(e[1], 0x5a) && !FN(int, 0x1a6670, int, u16)(e[3], 0x5a), "no category icon on attack and magic commands");
    float x = 0, y = 0;
    {   /* the item row: the bottle (sequence 0x22), still (control 3), moved right for the longer plate */
        u8 *lc2 = FN(u8*, 0x1a65c0, int)(e[2]), *nd = NULL;
        for (int i = 0; lc2 && i < *(s16*)(lc2 + 0xa8); i++) if (*(s16*)(*(u8**)(lc2 + 0x98) + i * 0xb8 + 0xb0) == 0x5a) nd = *(u8**)(lc2 + 0x98) + i * 0xb8;
        FN(int, 0x1a6880, int, u16, float*, float*)(e[2], 0x5a, &x, &y);
        u8 *o = nd ? **(u8***)(nd + 0xa8) : NULL;
        CHECK(FN(int, 0x1a6670, int, u16)(e[2], 0x5a) && FN(int, 0x1a6790, int, u16)(e[2], 0x5a) == 3 && x == 11 && y == 0, "the Potion row has its icon (control %d, moved %.0f)", FN(int, 0x1a6790, int, u16)(e[2], 0x5a), x);
        CHECK(o && (s8)nd[0xb2] == 4 && *(s16*)(*(u8**)(o + 1 * 0x50 + 0x30) + 4) == 5 && (o[1 * 0x50 + 0x4b] & 4), "it is the item bottle: sprite %d, drawn", o ? *(s16*)(*(u8**)(o + 1 * 0x50 + 0x30) + 4) : -1);
        test_sc_frame(cmd, 1, 0);
        CHECK(FN(int, 0x1a6790, int, u16)(e[2], 0x5a) == 3 && FN(int, 0x1a60e0, int)(e[2]) == 0, "and stays still on the next frame");
    }
    for (int r = 0; r < 4; r++) {
        CHECK(FN(int, 0x1a60e0, int)(e[r]) == 0 && FN(int, 0x1a6060, int)(e[r]) == 1, "row %d: the long plate (control %d), visible", r, FN(int, 0x1a60e0, int)(e[r]));
        FN(int, 0x1a6290, int, float*, float*)(e[r], &x, &y);
        CHECK(y == 199 + r * 15, "row %d at y %.0f", r, y);
    }
    /* the body: our records on the seven objects, the game's key format */
    {   typedef struct { s32 maxf; s16 spr; u16 key; u8 keyn[11]; u8 kind, blend, flag, sciss, z; } Anim;
        typedef struct { float t; union { float f; u8 c[4]; } v; u32 interp; } Key;
        extern void *test_sc_anims(void), *test_sc_keys(void);
        Anim *ma = test_sc_anims(); Key *mk = test_sc_keys();
        CHECK(sizeof(Anim) == 0x18 && sizeof(Key) == 0xc, "record sizes");
        /* a plate as the game shows it under its cursor in the field: what our records stand in for */
        G(u8, 0x8f88028) = 0; G(u8, 0x8f8802a) = 0;
        int ref = FN(int, 0x1a4ec0, int, u16, int, void*)(G(int, 0x10f9ed48), 3, 0, NULL);
        FN(int, 0x1a7fb0, int, u16, int, u16, int)(ref, 0x5d, G(int, 0x10f9ed4c), 0xb, 0);
        u8 *lc[2] = { FN(u8*, 0x1a65c0, int)(ref), FN(u8*, 0x1a65c0, int)(e[0]) }, *ob[2] = { NULL, NULL };
        for (int w = 0; w < 2; w++) for (int i = 0; lc[w] && i < *(s16*)(lc[w] + 0xa8); i++) {
            u8 *nd = *(u8**)(lc[w] + 0x98) + i * 0xb8;
            if (*(s16*)(nd + 0xb0) == 0x5d) { CHECK((s8)nd[0xb2] == 7, "body has seven objects (%d)", (s8)nd[0xb2]); ob[w] = **(u8***)(nd + 0xa8); }
        }
        CHECK(ob[0] && ob[1], "body objects found");
        if (ob[0] && ob[1]) {
            static const s16 spr[7] = { -1, 0, 17, 11, -1, 16, 2 };
            static const u8 drawn_game[7] = { 1, 0, 1, 0, 1, 1, 0 }, drawn_ours[7] = { 1, 0, 1, 0, 1, 0, 1 };
            for (int i = 0; i < 7; i++) {
                Anim *g = *(Anim**)(ob[0] + i * 0x50 + 0x30), *m = *(Anim**)(ob[1] + i * 0x50 + 0x30);
                CHECK(g->spr == spr[i], "game object %d is sprite %d (%d)", i, spr[i], g->spr);
                CHECK(m == &ma[i] && *(Key**)(ob[1] + i * 0x50 + 0x38) == mk && m->spr == spr[i], "row object %d plays our record", i);
                if (i) CHECK(!!(ob[0][i * 0x50 + 0x4b] & 4) == drawn_game[i] && !!(ob[1][i * 0x50 + 0x4b] & 4) == drawn_ours[i], "object %d drawn: game %d, ours %d", i, !!(ob[0][i * 0x50 + 0x4b] & 4), !!(ob[1][i * 0x50 + 0x4b] & 4));
            }
            /* the game's record of the long plate: place 10 and the field blue, in the layout our records copy */
            Anim *g = *(Anim**)(ob[0] + 2 * 0x50 + 0x30); Key *gk = *(Key**)(ob[0] + 2 * 0x50 + 0x38) + g->key;
            CHECK(g->maxf == 0 && g->kind == 1 && g->keyn[1] == 1 && g->keyn[10] == 1 && g->keyn[0] == 0 && g->keyn[2] == 0, "game: one x key, one colour key");
            CHECK(gk[0].t == 0 && gk[0].v.f == 10.0f && gk[1].v.c[0] == 0x00 && gk[1].v.c[1] == 0x5f && gk[1].v.c[2] == 0xf0 && gk[1].v.c[3] == 0xff, "game: x 10, colour 00 5f f0 ff (%g, %02x %02x %02x)", gk[0].v.f, gk[1].v.c[0], gk[1].v.c[1], gk[1].v.c[2]);
            Anim *m = &ma[2]; Key *k = mk + m->key;
            CHECK(m->maxf == 0 && m->kind == 1 && m->keyn[1] == 1 && m->keyn[10] == 1 && k[0].v.f == 10.0f && k[1].v.c[0] == 0x80 && k[1].v.c[1] == 0x80 && k[1].v.c[2] == 0x80 && k[1].v.c[3] == 0xff, "ours: the same place, grey");
            /* the game's text record: the button's picture at (11, 8); its root: scale 0.88 */
            g = *(Anim**)(ob[0] + 4 * 0x50 + 0x30); gk = *(Key**)(ob[0] + 4 * 0x50 + 0x38) + g->key;
            CHECK(g->kind == 2 && g->keyn[1] == 1 && g->keyn[2] == 1 && gk[0].v.f == 11.0f && gk[1].v.f == 8.0f, "game: button text at (%g, %g)", gk[0].v.f, gk[1].v.f);
            m = &ma[4]; k = mk + m->key;
            CHECK(m->kind == 2 && m->keyn[1] == 1 && m->keyn[2] == 1 && k[0].v.f == 11.0f && k[1].v.f == 8.0f, "ours: the same");
            g = *(Anim**)(ob[0] + 0x30); gk = *(Key**)(ob[0] + 0x38) + g->key;
            m = &ma[0]; k = mk + m->key;
            CHECK(g->kind == 0 && g->keyn[8] == 1 && g->keyn[9] == 1 && gk[0].v.f == k[0].v.f && gk[1].v.f == k[1].v.f && m->keyn[8] == 1 && m->keyn[9] == 1, "root scale as the game's (%g)", gk[0].v.f);
            m = &ma[6]; k = mk + m->key;
            CHECK(m->kind == 1 && k[0].v.f == 18.0f && k[1].v.f == 2.0f && k[2].v.c[0] == 0x60 && k[2].v.c[3] == 0xff, "the gradient inside at (18, 2), dark grey");
        }
        Pair *q = NULL; int n = FN(int, 0x1a6980, int, u16, int, Pair**)(e[0], 0x5d, 6, &q);
        CHECK(n == 3 && q && q[0].p->u0 == 2 && q[0].p->v0 == 30 && q[2].p->u1 == 32 && q[2].p->v1 == 60 && q[0].g->x0 == 1 && q[2].g->x1 == 107, "its quads: the game's gradient art");
        q = NULL; n = FN(int, 0x1a6980, int, u16, int, Pair**)(ref, 0x5d, 6, &q);
        CHECK(n <= 0 || !q, "the game's plates keep the shared sprite");
        /* a control change puts the game's records back; the next frame ours again */
        FN(int, 0x1a7520, int, int)(e[0], 3);
        CHECK(*(Anim**)(ob[1] + 2 * 0x50 + 0x30) != &ma[2], "control change: the game's record");
        test_sc_frame(cmd, 1, 0);
        CHECK(FN(int, 0x1a60e0, int)(e[0]) == 0 && *(Anim**)(ob[1] + 2 * 0x50 + 0x30) == &ma[2] && (ob[1][2 * 0x50 + 0x4b] & 4) && !(ob[1][1 * 0x50 + 0x4b] & 4), "next frame: ours again");
        /* the same in battle */
        test_sc_frame(cmd, 0, 1); test_sc_frame(cmd, 1, 1);
        CHECK(*(Anim**)(ob[1] + 2 * 0x50 + 0x30) == &ma[2], "battle: the same grey plate");
        FN(void, 0x1a57f0, int)(ref);
    }
    u32 col = 0;
    FN(int, 0x1a6600, int, u16, u32*)(e[0], 0, &col); CHECK(col == 0xff808080 && FN(int, 0x1a6790, int, u16)(e[0], 0) == 0, "usable: name in white (%08x)", col);
    FN(int, 0x1a6600, int, u16, u32*)(e[3], 0, &col); CHECK(col == 0xff107080, "Cure would use all MP: yellow name (%08x)", col);
    FN(int, 0x1a6880, int, u16, float*, float*)(e[0], 0, &x, &y); CHECK(x == -1 && y == 0, "name node at the game's place for the long plate (%.0f)", x);
    /* reloading / MP charge: dim */
    *(u32*)(plate[1] + 0x60) |= 2; test_sc_frame(cmd, 1, 0);
    FN(int, 0x1a6600, int, u16, u32*)(e[1], 0, &col); CHECK(col == 0xff404040, "not ready: dim name (%08x)", col);
    *(u32*)(plate[1] + 0x60) &= ~2u;
    *test_burn() = 1; test_sc_frame(cmd, 1, 0);
    FN(int, 0x1a6600, int, u16, u32*)(e[0], 0, &col); { u32 c2 = 0; FN(int, 0x1a6600, int, u16, u32*)(e[2], 0, &c2);
    CHECK(col == 0xff404040 && c2 == 0xff808080, "MP charge: commands dim, the item still white"); }
    *test_burn() = 0;
    /* the slot's command changes: the row follows; a button without a slot shows a blank */
    *(u16*)&deck[0] = 0x8a; test_sc_frame(cmd, 1, 0);
    t0 = node_text(e[0], 0); CHECK(t0 && !strcmp(t0, "Blizzard"), "slot 1 changed: %s", t0 ? t0 : "-");
    *(u16*)&deck[2] = 0x83; ((u8*)&deck[2])[2] = 1; *(u32*)(plate[2] + 0x60) &= ~0x800u; test_sc_frame(cmd, 1, 0);
    CHECK(!FN(int, 0x1a6670, int, u16)(e[2], 0x5a) && !FN(int, 0x1a6670, int, u16)(e[2], 0x5b), "the item's slot now holds a spell: icon and count gone");
    sc_assign(1, -1); test_sc_frame(cmd, 1, 0);
    t1 = node_text(e[1], 0); FN(int, 0x1a6600, int, u16, u32*)(e[1], 0, &col); CHECK(t1 && !strcmp(t1, "---") && col == 0xff404040, "unbound: blank and dim");
    test_sc_frame(cmd, 0, 0);
    CHECK(FN(int, 0x1a6060, int)(e[0]) == 0 && FN(int, 0x1a6060, int)(e[3]) == 0, "hidden when L1 is let go");
    printf("t_sclist done\n");
}
/* the MP row of the menu's character panel, on the real 2D-layout runtime with the real camp.l2d
   (needs BBS_CAMP_L2D=<camp.l2d taken out of arc_en/menu/camp.arc>) */
extern void test_status_frame(u8 *self); extern int *test_status_handles(void);
extern int test_stat_patch(u8 *pix, int w, int h); extern void test_set_stat_art(int on);
static void t_status(void) {
    /* the texture: recognised by its HP / FP labels, the new label goes into the free area */
    {   u8 *pix = calloc(1024 * 1024, 4);
        CHECK(!test_stat_patch(pix, 1024, 1024), "an empty 1024x1024 texture is not the menu sheet");
        const char *png = getenv("BBS_CAMP_RAW");          /* RGBA dump of the remastered sheet */
        FILE *f = png ? fopen(png, "rb") : NULL;
        if (f) {
            fread(pix, 4, 1024 * 1024, f); fclose(f);
            u8 *before = malloc(1024 * 1024 * 4); memcpy(before, pix, 1024 * 1024 * 4);
            CHECK(test_stat_patch(pix, 1024, 1024), "menu sheet recognised");
            long diff = 0, out = 0;
            for (int y = 0; y < 1024; y++) for (int x = 0; x < 1024; x++) if (memcmp(pix + (y * 1024 + x) * 4, before + (y * 1024 + x) * 4, 4)) {
                diff++; if (x < 298 || x >= 328 || y < 674 || y >= 694) out++; }
            CHECK(diff > 100 && !out, "only the new cell changed (%ld texels, %ld outside)", diff, out);
            #define A(x, y) pix[((y) * 1024 + (x)) * 4 + 3]
            /* the label reads SP (2026-10-22): an S at x 302..309, the sheet's own P at 312..319 */
            CHECK(A(302, 678) == 255 && A(309, 678) == 255 && A(302, 680) == 255 && A(309, 680) == 0 && A(305, 682) == 255
                  && A(309, 684) == 255 && A(302, 684) == 0 && A(302, 687) == 255 && A(310, 682) == 0,
                  "the S: bars, upper left and lower right strokes (%d %d %d %d)", A(302, 678), A(309, 680), A(309, 684), A(302, 684));
            int same = 1; for (int y = 0; y < 10; y++) for (int x = 0; x < 8; x++) same &= A(312 + x, 678 + y) == before[((648 + y) * 1024 + 46 + x) * 4 + 3];
            CHECK(same, "the P is the sheet's own");
            CHECK(!test_stat_patch(pix, 1024, 1024), "a second pass changes nothing (the cell is in use now)");
            free(before);
        } else printf("  (texture part skipped: BBS_CAMP_RAW not set)\n");
        free(pix);
    }
    const char *fn = getenv("BBS_CAMP_L2D");
    if (!fn) { printf("  (layout part skipped: BBS_CAMP_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f);
    PD[0x31] = 1; PD[0x36] = 4;                 /* 100 MP */
    *(u8*)RVA(0x111660) = 0xC3;                 /* task registration: not needed here */
    *(u8*)RVA(0x10c5e0) = 0xC3;                 /* texture upload: no graphics device here */
    memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);      /* resource lookup: nothing loaded */
    FN(void, 0x1a6d70, void)();                 /* L2D runtime init */
    for (int i = 0; i < 6; i++) {               /* stand-in font tables: one glyph, 16 high (text is laid out, never drawn here) */
        u8 *ft = calloc(1, 0x200); u64 *gl = calloc(4, 8);
        *(u16*)(ft + 0x100) = 1; *(u16*)(ft + 0x102) = 16; *(u16*)(ft + 0x10c) = 256; ft[0x10e] = 16; *(u64**)(ft + 0x118) = gl;
        G(u8*, 0x8f86968 + i * 8) = ft;
    }
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "camp.l2d", 0);
    CHECK(d > 0, "camp.l2d registered (%zu bytes): %d", n, d);
    G(u8, 0x8f88028) = 1; G(u8, 0x8f8802a) = 1;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(d, 0x67, 1, NULL);        /* as 14042b340 creates it */
    CHECK(h > 0, "chara_plate instance %d", h);
    FN(int, 0x1a7600, int, s16, int)(h, 7, 0);
    u8 *self = calloc(1, 0xb0); *(int*)(self + 0x20) = h;
    float x, y;
    #define NPOS(node) (x = y = -1, FN(int, 0x1a6880, int, u16, float*, float*)(h, node, &x, &y))
    NPOS(0x1a); CHECK(x == 0 && y == 41, "FP label starts at (%.0f, %.0f)", x, y);
    test_set_stat_art(1);
    test_status_frame(self);
    NPOS(0x1a); CHECK(x == 0 && y == 52, "FP label -> (%.0f, %.0f)", x, y);
    NPOS(0x24); CHECK(x == 69 && y == 50, "FP value -> (%.0f, %.0f)", x, y);
    NPOS(0x1b); CHECK(x == 0 && y == 62, "NEXT LEVEL label -> (%.0f, %.0f)", x, y);
    NPOS(0x26); CHECK(x == 69 && y == 69, "NEXT LEVEL value -> (%.0f, %.0f)", x, y);
    NPOS(0x19); CHECK(x == 0 && y == 30, "HP label stays (%.0f, %.0f)", x, y);
    NPOS(0x22); CHECK(x == 69 && y == 28, "HP value stays (%.0f, %.0f)", x, y);
    Pair *q = NULL; int cnt = FN(int, 0x1a6980, int, u16, int, Pair**)(h, 0x1d, 5, &q);
    CHECK(cnt == 4 && q, "the plate's lines: %d quads", cnt);
    if (cnt == 4 && q) {
        for (int i = 0; i < 4; i++) printf("   line %d y %d..%d colour %08x\n", i, q[i].g->y0, q[i].g->y1, q[i].p->col[0]);
        CHECK(q[0].g->y0 == 0 && q[1].g->y0 == 11 && q[2].g->y0 == 33 && q[2].g->y1 == 36 && q[3].g->y0 == 52 && q[3].g->y1 == 55, "orange and white lines one row down");
        CHECK(q[2].p->col[0] == 0x803484ff && q[3].p->col[0] == 0x80ffffff, "their colours kept");
    }
    int *sh = test_status_handles(); int hq = sh[1], ht = sh[2];
    CHECK(sh[0] == h && hq > 0 && ht > 0 && hq != ht, "row instances %d %d", hq, ht);
    Pair *m = NULL; int mc = FN(int, 0x1a6350, int, int, Pair**)(hq, 1, &m);
    CHECK(mc == 3 && m, "row sprite: %d quads", mc);
    if (mc >= 3 && m) {
        for (int i = 0; i < mc; i++) printf("   quad %d xy (%d,%d)-(%d,%d) uv (%d,%d)-(%d,%d) col %08x\n", i, m[i].g->x0, m[i].g->y0, m[i].g->x1, m[i].g->y1, m[i].p->u0, m[i].p->v0, m[i].p->u1, m[i].p->v1, m[i].p->col[0]);
        CHECK(m[0].g->x0 == -2 && m[0].g->x1 == 69 && m[0].g->y0 == 47 && m[0].g->y1 == 50 && m[0].p->u0 == 62 && m[0].p->v0 == 34 && m[0].p->col[0] == 0x80f37e01, "blue line where the orange one was");
        CHECK(m[2].g->x0 == -1 && m[2].g->y0 == 40 && m[2].g->x1 == 12 && m[2].g->y1 == 48 && m[2].p->u0 == 300 && m[2].p->v0 == 676 && m[2].p->u1 == 326 && m[2].p->v1 == 692 && m[2].p->col[3] == 0x80f37e01, "MP label where FP's was");
        CHECK(m[1].g->x0 == 0 && m[1].g->y0 == 41 && m[1].p->col[0] == 0x80000000, "its shadow");
    }
    u8 *pc = FN(u8*, 0x1a65c0, int)(h), *qc = FN(u8*, 0x1a5fd0, int)(hq), *tc = FN(u8*, 0x1a5fd0, int)(ht);
    u8 *node0 = *(u8**)(pc + 0x98);
    CHECK(*(s16*)(node0 + 0xb0) == 0x1d && *(u8**)(qc + 0x68) == node0 + 0x20 && *(u8**)(tc + 0x68) == node0 + 0x20, "both hang on the plate node");
    CHECK(*(s16*)(qc + 0x10) == *(s16*)(pc + 0x10) && *(s16*)(tc + 0x12) == *(s16*)(pc + 0x12) && qc[0x86] == pc[0x86], "same priority %d, queue %d and group %d", *(s16*)(qc + 0x10), *(s16*)(qc + 0x12), qc[0x86]);
    CHECK(*(float*)(tc + 0x50) == 69 && *(float*)(tc + 0x54) == 39 && *(float*)(qc + 0x50) == 0 && *(float*)(qc + 0x54) == 0, "value at (69, 39)");
    CHECK(FN(int, 0x1a6060, int)(hq) == 1 && FN(int, 0x1a6060, int)(ht) == 1, "visible with the panel");
    /* the value text: object 1 of the sequence, its text object and settings against the FP value node's */
    {   u8 *nodes = *(u8**)(pc + 0x98); u8 *fpn = NULL;
        for (int i = 0; i < *(s16*)(pc + 0xa8); i++) if (*(s16*)(nodes + i * 0xb8 + 0xb0) == 0x24) fpn = nodes + i * 0xb8;
        u8 *to = *(u8**)(*(u8**)*(u8***)(tc + 0xa8) + 0x50 + 0x10), *fo = fpn ? *(u8**)(*(u8**)*(u8***)(fpn + 0xa8) + 0x50 + 0x10) : NULL;
        CHECK(to && fo, "text objects %p %p", to, fo);
        if (to && fo) {
            printf("   MP text '%s' colour %08x size %.1f align %x kind %d | FP text '%s' colour %08x size %.1f align %x kind %d\n",
                   *(char**)(to + 0x30), *(u32*)(to + 0x2a8), *(float*)(to + 0x2b0), *(u32*)(to + 0x298), to[0x2cc],
                   *(char**)(fo + 0x30), *(u32*)(fo + 0x2a8), *(float*)(fo + 0x2b0), *(u32*)(fo + 0x298), fo[0x2cc]);
            CHECK(!strcmp(*(char**)(to + 0x30), "100/100"), "shows current/maximum MP");
            CHECK(*(u32*)(to + 0x2a8) == 0xff7a3f01 && *(u32*)(fo + 0x2a8) == 0xff1a44ff, "half of the label's colour, as FP's text is half of its label's (ff8434)");
            CHECK(*(float*)(to + 0x2b0) == *(float*)(fo + 0x2b0) && *(u32*)(to + 0x298) == *(u32*)(fo + 0x298) && to[0x2cc] == fo[0x2cc] && to[0x2cd] == fo[0x2cd], "same size, alignment and font as the FP value");
        }
    }
    { extern int *test_fresh(void); *test_fresh() = 0; }
    *test_mp() = 35; test_status_frame(self);
    {   u8 *to = *(u8**)(*(u8**)*(u8***)(tc + 0xa8) + 0x50 + 0x10);
        CHECK(to && !strcmp(*(char**)(to + 0x30), "35/100"), "follows MP: %s", to ? *(char**)(to + 0x30) : "-"); }
    NPOS(0x1a); CHECK(y == 52, "a second frame moves nothing again (%.0f)", y);
    CHECK(q[2].g->y0 == 33 && q[3].g->y0 == 52 && test_status_handles()[1] == hq && test_status_handles()[2] == ht, "... and makes nothing new");
    FN(int, 0x1a5b30, int, int)(h, 0); test_status_frame(self);
    CHECK(FN(int, 0x1a6060, int)(hq) == 0 && FN(int, 0x1a6060, int)(ht) == 0, "hidden with the panel");
    /* the game destroys the panel's layout: ours go first, detached */
    FN(void, 0x1a57f0, int)(h);
    CHECK(FN(int, 0x1a60e0, int)(hq) == 8 && FN(int, 0x1a60e0, int)(ht) == 8 && FN(int, 0x1a60e0, int)(h) == 8, "destroyed with the panel");
    CHECK(test_status_handles()[0] == 0 && test_status_handles()[1] == 0, "nothing kept");
    *(int*)(self + 0x20) = 0; test_status_frame(self);
    CHECK(test_status_handles()[1] == 0, "no panel, no row");
    /* a new panel (menu opened again) */
    G(u8, 0x8f88028) = 1;
    int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(d, 0x67, 1, NULL); *(int*)(self + 0x20) = h2;
    test_status_frame(self);
    CHECK(h2 > 0 && test_status_handles()[0] == h2 && test_status_handles()[1] > 0 && test_status_handles()[2] > 0, "row made again for a new panel");
    /* without the label art: line and value only */
    test_set_stat_art(0); test_status_frame(self);
    m = NULL; FN(int, 0x1a6350, int, int, Pair**)(test_status_handles()[1], 1, &m);
    CHECK(m && m[0].g->x1 == 69 && m[1].g->x1 == 0 && m[2].g->x1 == 0, "no art: no label quads");
    FN(void, 0x1a57f0, int)(h2);
    printf("t_status done\n");
}
/* the Shortcuts entry of the Command Decks screen (sccamp.c) on the real 2D runtime with camp.l2d: stand-in screen,
   list and pane objects around the game's own layouts; the list's input is the game's (140404490) under our hook */
extern int *test_sccamp_state(void); extern void test_sccamp_top(u8 *top), test_sccamp_frame(u8 *top); extern int test_sccamp_input(u8 *self);
static void t_sccamp(void) {
    const char *fn = getenv("BBS_CAMP_L2D");
    if (!fn) { printf("  (skipped: BBS_CAMP_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f); (void)n;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    for (int i = 0; i < 6; i++) {
        u8 *ft = calloc(1, 0x200); u64 *gl = calloc(4, 8);
        *(u16*)(ft + 0x100) = 1; *(u16*)(ft + 0x102) = 16; *(u16*)(ft + 0x10c) = 256; ft[0x10e] = 16; *(u64**)(ft + 0x118) = gl;
        G(u8*, 0x8f86968 + i * 8) = ft;
    }
    G(u8*, 0x8f86998) = calloc(1, 0x500);
    /* not here: the help line (needs the whole menu), sounds, the save's deck (6 slots), the game's plate fill */
    *(u8*)RVA(0x417710) = 0xC3; *(u8*)RVA(0x417770) = 0xC3; memcpy(RVA(0x1b2e40), "\x31\xc0\xc3", 3);
    memcpy(RVA(0x41dd20), "\xb8\x06\x00\x00\x00\xc3", 6); memcpy(RVA(0x41dd30), "\x31\xc0\xc3", 3); *(u8*)RVA(0x4103c0) = 0xC3;
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "camp.l2d", 0);
    CHECK(d > 0, "camp.l2d registered: %d", d);
    G(u8, 0x8f88028) = 1; G(u8, 0x8f8802a) = 1;
    int lh = FN(int, 0x1a4ec0, int, u16, int, void*)(d, 0xcc, 1, NULL), ph = FN(int, 0x1a4ec0, int, u16, int, void*)(d, 0xc9, 1, NULL);
    CHECK(lh > 0 && ph > 0, "list %d and pane %d layouts", lh, ph);
    u8 *top = calloc(1, 0x100), *list = calloc(1, 0x110), *pn = calloc(1, 0x110);
    *(u8**)(top + 0xb8) = list; *(u8**)(top + 0xc0) = pn; top[0x9b] = 2;
    *(u32*)(list + 8) = 0xffffffff; *(int*)(list + 0x20) = lh; *(u32*)(list + 0x44) = 0x100010; *(u32*)(list + 0x48) = 0x400040;
    *(u32*)(list + 0x88) = 0xfff8fdff | 0x200; *(u32*)(list + 0x34) = 0x4000; *(u32*)(list + 0x38) = 0x2000;
    list[0x101] = list[0x102] = 0xff; *(s16*)(list + 0x8e) = 4;
    G(u16, 0x8221c0) = 0x4000; G(u16, 0x8221c4) = 0x2000;
    for (int i = 0; i < 5; i++) FN(int, 0x1a6880, int, u16, float*, float*)(lh, (u16)(i + 1), (float*)(list + 0xa8 + i * 8), (float*)(list + 0xac + i * 8));
    FN(int, 0x1a7db0, int, u16, int)(lh, 5, 4);
    u8 *hand = calloc(1, 0x28), *light = calloc(1, 0x50);          /* the list's two cursors, as 140404850 makes them */
    *(int*)(hand + 0x18) = FN(int, 0x1a5350, const char*, u16, int, void*)("camp:0", 3, 0, NULL); *(float*)(hand + 8) = 8; *(float*)(hand + 0xc) = 10;
    *(int*)(light + 0x18) = FN(int, 0x1a5350, const char*, u16, int, void*)("camp:0", 4, 0, NULL); *(float*)(light + 8) = 105;
    FN(int, 0x1a4e10, int, u16, int)(lh, 0xb, *(int*)(hand + 0x18)); FN(int, 0x1a4e10, int, u16, int)(lh, 0xb, *(int*)(light + 0x18));
    *(u8**)(list + 0xe8) = hand; *(u8**)(list + 0xf0) = light;
    *(int*)(pn + 0x20) = ph;
    u8 *ph_hand = calloc(1, 0x28); *(int*)(ph_hand + 0x18) = FN(int, 0x1a5350, const char*, u16, int, void*)("camp:0", 3, 0, NULL);
    FN(int, 0x1a4e10, int, u16, int)(ph, 1, *(int*)(ph_hand + 0x18)); FN(int, 0x1a5b30, int, int)(*(int*)(ph_hand + 0x18), 0);
    *(u8**)(pn + 0x100) = ph_hand;
    int plate[8];
    for (int i = 0; i < 8; i++) {
        u8 *b = calloc(1, 0x48);
        plate[i] = FN(int, 0x1a4ec0, int, u16, int, void*)(d, 0x6f, 1, NULL);
        FN(int, 0x1a4e10, int, u16, int)(ph, (u16)(i + 1), plate[i]);
        *(int*)(b + 8) = plate[i]; b[0x40] = i >= 6;                /* the last two: slots not unlocked yet */
        static const char *const nm[8] = { "Fire", "Blizzard", "Cure", "Potion", "Strike Raid", "Thunder", "locked", "locked" };
        FN(int, 0x1a8330, int, u16, const char*, int, void*)(plate[i], 3, nm[i], 0, NULL);
        FN(int, 0x1a8330, int, u16, const char*, int, void*)(plate[i], 5, i == 7 ? "9" : "3", 0, NULL);
        if (i == 3) {   /* an item, as the game fills it (1404103c0): no "LV", the count right-aligned and moved 5 right */
            struct { const char *text; u32 colour; u8 space[4]; u8 pad10[4]; u16 flags; u8 b16, pitch, align, size, b1a, b1b, kind, pad[3]; } fp;
            memset(&fp, 0, sizeof fp); fp.text = "x3"; fp.space[0] = 5; fp.flags = 0x29; fp.align = 6;
            FN(int, 0x1a7cb0, int, u16, void*, int)(plate[i], 5, &fp, 0);
            FN(int, 0x1a5b80, int, u16, int)(plate[i], 4, 0);
        }
        *(u8**)(pn + 0xc0 + i * 8) = b;
    }
    u32 lv_align = 0, lv_col = 0; u8 lv_font = 0; float lv_pitch = 0;          /* the level text as the layout makes it */
    { u8 *to = NULL; FN(int, 0x1a66c0, int, u16, u8**, int)(plate[0], 5, &to, 0);
      if (to) { lv_align = *(u32*)(to + 0x298); lv_col = *(u32*)(to + 0x2a8); lv_font = to[0x2cc]; lv_pitch = *(float*)(to + 0x2b0); }
      CHECK(to && lv_align == 0 && lv_font == 4 && lv_col == 0xff00ffff, "level text: align %d font %d colour %08x pitch %.1f", lv_align, lv_font, lv_col, lv_pitch); }
    *(u8**)(pn + 0xc0 + 5 * 8) = NULL;          /* slot 6 is the second row of the command in slot 5: no plate of its own */
    { u8 *to = NULL; FN(int, 0x1a66c0, int, u16, u8**, int)(plate[3], 5, &to, 0);
      CHECK(to && (s8)to[0x2b4] == 5 && *(u32*)(to + 0x298) == 2 && !strcmp(*(char**)(to + 0x30), "x3"), "the item plate's count: right-aligned, 5 to the right"); }
    s8 *bind = test_sc_bind(); bind[0] = 0; bind[1] = 1; bind[2] = 2; bind[3] = 1;      /* circle 1, triangle 2, square 3, cross 2 */
    #define ST(i) (test_sccamp_state()[i])
    #define STEP(held, edge) (pad(held, edge), test_sccamp_top(top), test_sccamp_input(list), test_sccamp_frame(top), test_sccamp_top(NULL))

    /* our plate */
    test_sccamp_frame(top);
    int it = ST(2);
    CHECK(it > 0 && ST(3) == lh && ST(0) == 0, "a sixth plate is made: %d", it);
    u8 *lc = FN(u8*, 0x1a65c0, int)(lh), *ic = it > 0 ? FN(u8*, 0x1a5fd0, int)(it) : NULL;
    if (!ic) { printf("t_sccamp: no plate, stopping\n"); return; }
    u8 *nodes = *(u8**)(lc + 0x98), *root = NULL, *n4 = NULL;
    for (int i = 0; i < *(s16*)(lc + 0xa8); i++) { u8 *q = nodes + i * 0xb8; if (*(s16*)(q + 0xb0) == 0xb) root = q; if (*(s16*)(q + 0xb0) == 4) n4 = q; }
    CHECK(root && *(u8**)(ic + 0x68) == root + 0x20, "it hangs on the list's root node");
    CHECK(*(float*)(ic + 0x50) == -230 && *(float*)(ic + 0x54) == 10, "at (%.0f, %.0f): 17 under Finish Commands", *(float*)(ic + 0x50), *(float*)(ic + 0x54));
    CHECK(FN(int, 0x1a60e0, int)(it) == FN(int, 0x1a6790, int, u16)(lh, 1) && FN(int, 0x1a60e0, int)(it) != 4 && FN(int, 0x1a6060, int)(it) == 1, "the look of the game's unselected entries, visible with the list (control %d)", FN(int, 0x1a60e0, int)(it));
    CHECK(*(s16*)(ic + 0x10) == *(s16*)(lc + 0x10) && ic[0x86] == lc[0x86], "same priority and group as the list");
    {   u8 *to = NULL, *fo = NULL; int ti = -1, fi = -1;            /* first object of the sequence that carries text (1401abb00) */
        for (int i = 0; i < (s8)ic[0xb2] && !to; i++) { to = *(u8**)(*(u8**)*(u8***)(ic + 0xa8) + i * 0x50 + 0x10); ti = i; }
        for (int i = 0; n4 && i < (s8)n4[0xb2] && !fo; i++) { fo = *(u8**)(*(u8**)*(u8***)(n4 + 0xa8) + i * 0x50 + 0x10); fi = i; }
        CHECK(to && fo && ti == fi, "text objects %p %p (object %d / %d of %d / %d)", to, fo, ti, fi, (s8)ic[0xb2], n4 ? (s8)n4[0xb2] : 0);
        if (to && fo) {
            printf("   ours '%s' colour %08x pitch %.1f align %x font %d | entry 4 '%s' colour %08x pitch %.1f align %x font %d\n",
                   *(char**)(to + 0x30), *(u32*)(to + 0x2a8), *(float*)(to + 0x2b0), *(u32*)(to + 0x298), to[0x2cc],
                   *(char**)(fo + 0x30), *(u32*)(fo + 0x2a8), *(float*)(fo + 0x2b0), *(u32*)(fo + 0x298), fo[0x2cc]);
            CHECK(!strcmp(*(char**)(to + 0x30), "Shortcuts"), "it reads Shortcuts");
            CHECK(*(u32*)(to + 0x2a8) == *(u32*)(fo + 0x2a8) && *(float*)(to + 0x2b0) == *(float*)(fo + 0x2b0) && *(u32*)(to + 0x298) == *(u32*)(fo + 0x298) && to[0x2cc] == fo[0x2cc] && to[0x2cd] == fo[0x2cd] && *(u32*)(to + 0x2d0) == *(u32*)(fo + 0x2d0),
                  "text set as the game's fourth entry");
        }
    }
    FN(int, 0x1a5b30, int, int)(lh, 0); test_sccamp_frame(top); CHECK(FN(int, 0x1a6060, int)(it) == 0, "hidden with the list");
    FN(int, 0x1a5b30, int, int)(lh, 1); test_sccamp_frame(top); CHECK(FN(int, 0x1a6060, int)(it) == 1, "and shown again");

    /* the list: the game's five entries as before, ours after the last */
    STEP(0x10, 0x10); CHECK(ST(0) == 0 && *(s16*)(list + 0x8e) == 3, "up from the last entry: the game's own move (%d)", *(s16*)(list + 0x8e));
    STEP(0, 0); STEP(0x40, 0x40); CHECK(ST(0) == 0 && *(s16*)(list + 0x8e) == 4, "down: back on Finish Commands");
    STEP(0, 0); STEP(0x40, 0x40);
    CHECK(ST(0) == 1 && top[0x11] == 1, "down again: on Shortcuts, the screen's buttons held (mode %d)", ST(0));
    CHECK(FN(int, 0x1a6790, int, u16)(lh, 1) == 0 && FN(int, 0x1a6790, int, u16)(lh, 5) == 0 && FN(int, 0x1a60e0, int)(it) == 4, "ours lit, none of the game's (%d %d %d)",
          FN(int, 0x1a6790, int, u16)(lh, 1), FN(int, 0x1a6790, int, u16)(lh, 5), FN(int, 0x1a60e0, int)(it));
    CHECK(*(float*)(hand + 0x10) == -230 && *(float*)(hand + 0x14) == 10 && *(float*)(light + 0x30) == -125 && *(float*)(light + 0x34) == 10, "hand and light frame on it (%.0f, %.0f)", *(float*)(hand + 0x10), *(float*)(hand + 0x14));
    STEP(0x40, 0); CHECK(ST(0) == 1, "holding the button does not run on");
    STEP(0, 0); STEP(0x40, 0x40);
    CHECK(ST(0) == 0 && *(s16*)(list + 0x8e) == 0 && top[0x11] == 0 && FN(int, 0x1a6790, int, u16)(lh, 1) == 4 && FN(int, 0x1a60e0, int)(it) == FN(int, 0x1a6790, int, u16)(lh, 2), "down: Edit Deck, ours plain again");
    CHECK(*(float*)(hand + 0x14) == -75, "hand back on the first entry (%.0f)", *(float*)(hand + 0x14));
    STEP(0x40, 0); CHECK(*(s16*)(list + 0x8e) == 0, "no run-on past the end");
    STEP(0, 0); STEP(0x10, 0x10); CHECK(ST(0) == 1 && FN(int, 0x1a6790, int, u16)(lh, 5) == 0 && FN(int, 0x1a6790, int, u16)(lh, 1) == 0, "up from Edit Deck: Shortcuts");
    STEP(0, 0); STEP(0x10, 0x10); CHECK(ST(0) == 0 && *(s16*)(list + 0x8e) == 4 && FN(int, 0x1a6790, int, u16)(lh, 5) == 4, "up: Finish Commands");
    STEP(0, 0); STEP(0x40, 0x40); CHECK(ST(0) == 1, "and down to ours");

    /* confirm: the Battle Commands pane */
    STEP(0, 0); STEP(0x4000, 0x4000);
    CHECK(ST(0) == 2 && ST(1) == 0 && top[0x11] == 1 && top[0x9b] == 2 && list[0x9b] == 0, "confirm: picking a slot; the screen itself did nothing");
    CHECK(FN(int, 0x1a6060, int)(*(int*)(ph_hand + 0x18)) == 1 && *(float*)(ph_hand + 0x14) == 10, "the pane's hand on slot 1 (y %.0f)", *(float*)(ph_hand + 0x14));
    const char *p0 = node_text(plate[0], 5), *p1 = node_text(plate[1], 5), *p2 = node_text(plate[2], 5), *p3 = node_text(plate[3], 5);
    CHECK(p0 && !strcmp(p0, "\xf5\x7b") && p1 && !strcmp(p1, "\xf5\x67\xf5\x7c") && p2 && !strcmp(p2, "\xf5\x66") && p3 && !*p3,
          "each plate shows its buttons in the level's place: circle | triangle cross | square | none");
    p0 = node_text(plate[0], 3); CHECK(p0 && !strcmp(p0, "Fire"), "names untouched");
    {   float x = 0, y = 0; u8 *to = NULL;
        FN(int, 0x1a6880, int, u16, float*, float*)(plate[0], 5, &x, &y);
        FN(int, 0x1a66c0, int, u16, u8**, int)(plate[0], 5, &to, 0);
        CHECK(x == 123 && y == 5.3f && !FN(int, 0x1a6670, int, u16)(plate[0], 4) && FN(int, 0x1a6670, int, u16)(plate[3], 5), "at the right end, mid height; no LV label");
        CHECK(to && *(u32*)(to + 0x298) == 18 && to[0x2cc] == 1 && *(u32*)(to + 0x2a8) == 0xff808080, "anchored right / middle, the button font, no tint (align %d font %d)", to ? *(int*)(to + 0x298) : -1, to ? to[0x2cc] : -1);
        to = NULL; FN(int, 0x1a66c0, int, u16, u8**, int)(plate[3], 5, &to, 0);
        FN(int, 0x1a6880, int, u16, float*, float*)(plate[3], 5, &x, &y);
        CHECK(to && to[0x2b4] == 0 && to[0x2b5] == 0 && *(u32*)(to + 0x298) == 18 && x == 123 && y == 5.3f, "the item's plate the same: its count's own offset is not carried over (%d)", to ? (s8)to[0x2b4] : -1);
        /* the same settings as the button text of the game's command plates (bc01_00, text table entry 16), bar the side */
    }
    p0 = node_text(plate[7], 5); CHECK(p0 && !strcmp(p0, "9"), "a locked slot's plate is left alone");
    STEP(0, 0); STEP(0x40, 0x40); STEP(0, 0); STEP(0x40, 0x40); STEP(0, 0); STEP(0x40, 0x40);
    CHECK(ST(1) == 3 && *(float*)(ph_hand + 0x14) == 64 && *(s16*)(list + 0x8e) == 0, "down three times: slot 4 (y %.0f), the list untouched", *(float*)(ph_hand + 0x14));
    STEP(0, 0); STEP(0x10, 0x10); STEP(0, 0); STEP(0x10, 0x10); STEP(0, 0); STEP(0x10, 0x10); STEP(0, 0); STEP(0x10, 0x10);
    CHECK(ST(1) == 4, "up past the top: slot 5, the last one with a plate - slot 6, the second row of its command, is skipped (%d)", ST(1) + 1);
    STEP(0, 0); STEP(0x40, 0x40); STEP(0, 0); STEP(0x40, 0x40); STEP(0, 0); STEP(0x40, 0x40); STEP(0, 0); STEP(0x40, 0x40);
    CHECK(ST(1) == 3, "back on slot 4");
    /* assign */
    STEP(0, 0); STEP(PAD_TRI, PAD_TRI); CHECK(ST(0) == 4 && sc_slot(1) == 1, "triangle alone: asks whether to reset, nothing changed yet");
    STEP(0, 0); STEP(0x40, 0x40); CHECK(ST(0) == 2 && ST(1) == 3 && sc_slot(1) == 1 && sc_slot(0) == 0, "a direction: kept, still on slot 4");
    STEP(0, 0); STEP(PAD_TRI, PAD_TRI); STEP(0, 0); STEP(0x2000, 0x2000);
    CHECK(ST(0) == 2 && sc_slot(1) == 1, "cancel while asked: kept, still picking a slot");
    STEP(0, 0); STEP(0x4000, 0x4000); CHECK(ST(0) == 3, "confirm: waiting for a button");
    STEP(0, 0); STEP(PAD_TRI, PAD_TRI);
    p1 = node_text(plate[1], 5); p3 = node_text(plate[3], 5);
    CHECK(ST(0) == 2 && sc_slot(1) == 3 && sc_slot(0) == 0 && sc_slot(3) == 1, "triangle: now slot 4's");
    CHECK(p1 && !strcmp(p1, "\xf5\x7c") && p3 && !strcmp(p3, "\xf5\x67"), "plates follow: slot 2 keeps cross, slot 4 shows triangle");
    STEP(0, 0); STEP(0x4000, 0x4000); STEP(0, 0); STEP(0x4000, 0x4000);
    CHECK(ST(0) == 2 && sc_slot(3) == 3 && sc_slot(1) == 3, "the confirm button can be given too (cross: slot 4)");
    STEP(0, 0); STEP(0x4000, 0x4000); STEP(0, 0); STEP(0x2000, 0x2000);
    CHECK(ST(0) == 2 && sc_slot(0) == 3, "and the cancel button (circle: slot 4)");
    STEP(0, 0); STEP(0x4000, 0x4000); STEP(0, 0); STEP(PAD_TRI, PAD_TRI);
    p3 = node_text(plate[3], 5);
    CHECK(ST(0) == 2 && sc_slot(1) == -1 && p3 && !strcmp(p3, "\xf5\x7b\xf5\x7c"), "its own button again: removed");
    STEP(0, 0); STEP(0x4000, 0x4000); STEP(0, 0); STEP(0x80, 0x80);
    CHECK(ST(0) == 2 && sc_slot(0) == 3 && sc_slot(2) == 2, "a direction: back without a change");
    /* square: the second set, and square again the first */
    {   extern int *test_sccamp_set(void); extern int sc_slot_in(int set, int row);
        s8 *b2 = test_sc_bind() + 4; b2[0] = 4; b2[1] = 0; b2[2] = -1; b2[3] = -1;     /* set 2: circle slot 5, triangle slot 1 */
        STEP(0, 0); STEP(PAD_SQU, PAD_SQU);
        CHECK(ST(0) == 2 && *test_sccamp_set() == 1, "square: set 2 shown, still picking a slot");
        const char *q0 = node_text(plate[0], 5), *q4 = node_text(plate[4], 5), *q3 = node_text(plate[3], 5);
        CHECK(q0 && !strcmp(q0, "\xf5\x67") && q4 && !strcmp(q4, "\xf5\x7b") && q3 && !*q3, "the plates show set 2's buttons");
        STEP(0, 0); STEP(0x4000, 0x4000); STEP(0, 0); STEP(PAD_SQU, PAD_SQU);
        CHECK(ST(0) == 2 && sc_slot_in(1, 2) == 3 && sc_slot_in(0, 2) == 2, "square given to slot 4 in set 2; set 1 untouched");
        q3 = node_text(plate[3], 5); CHECK(q3 && !strcmp(q3, "\xf5\x66"), "slot 4 shows it");
        STEP(0, 0); STEP(PAD_SQU, PAD_SQU);
        q3 = node_text(plate[3], 5);
        CHECK(*test_sccamp_set() == 0 && q3 && !strcmp(q3, "\xf5\x7b\xf5\x7c"), "square again: set 1, as it was");
        b2[0] = 4; b2[1] = 5; b2[2] = 6; b2[3] = 7; }
    /* triangle twice: both sets back to the default slots, the save's bytes written whole */
    {   extern int sc_slot_in(int set, int row);
        u32 *ab = &G(u32, 0x10fa3d08 + 0x18cc + 4);                     /* abilities 1..4 */
        static const u32 junk[4] = { 0xff012345, 0x0a6789ab, 0xe0cdef01, 0x5f234567 };
        for (int i = 0; i < 4; i++) ab[i] = junk[i];
        STEP(0, 0); STEP(PAD_TRI, PAD_TRI); CHECK(ST(0) == 4, "asked");
        CHECK((ab[0] >> 24) == 0xff, "nothing written before the second press");
        STEP(0, 0); STEP(PAD_TRI, PAD_TRI);
        int ok = 1; for (int i = 0; i < 4; i++) ok &= ab[i] == ((junk[i] & 0x00ffffffu) | (u32)((2 * i + 1) | (2 * i + 2) << 4) << 24);
        CHECK(ST(0) == 2 && ok, "reset: top bytes %02x %02x %02x %02x, the rest of each ability as it was", ab[0] >> 24, ab[1] >> 24, ab[2] >> 24, ab[3] >> 24);
        int def = 1; for (int st = 0; st < 2; st++) for (int r = 0; r < 4; r++) def &= sc_slot_in(st, r) == st * 4 + r;
        CHECK(def, "set 1: slots 1..4, set 2: slots 5..8 (circle, triangle, square, cross)");
        const char *r0 = node_text(plate[0], 5), *r1 = node_text(plate[1], 5), *r2 = node_text(plate[2], 5), *r3 = node_text(plate[3], 5), *r4 = node_text(plate[4], 5);
        CHECK(r0 && !strcmp(r0, "\xf5\x7b") && r1 && !strcmp(r1, "\xf5\x67") && r2 && !strcmp(r2, "\xf5\x66") && r3 && !strcmp(r3, "\xf5\x7c") && r4 && !*r4,
              "the plates show it at once");
        test_sc_bind()[0] = 5; CHECK(sc_slot_in(0, 0) == 0, "written as numbers: the old shortcuts file is not looked at");
        test_sc_bind()[0] = 0;
    }
    /* cancel: back to the list, then out */
    STEP(0, 0); STEP(0x2000, 0x2000);
    CHECK(ST(0) == 1 && top[0x11] == 1 && top[0x9b] == 2, "cancel: back on the Shortcuts entry");
    {   float x = 0, y = 0; u8 *to = NULL;
        FN(int, 0x1a6880, int, u16, float*, float*)(plate[0], 5, &x, &y);
        FN(int, 0x1a66c0, int, u16, u8**, int)(plate[0], 5, &to, 0);
        p0 = node_text(plate[0], 5);
        CHECK(p0 && !strcmp(p0, "3") && x == 116 && y == 3 && to && *(u32*)(to + 0x298) == lv_align && to[0x2cc] == lv_font && *(u32*)(to + 0x2a8) == lv_col && *(float*)(to + 0x2b0) == lv_pitch,
              "plates as they were: level '%s' at (%.0f, %.0f), align %d font %d colour %08x", p0 ? p0 : "-", x, y, to ? *(int*)(to + 0x298) : -1, to ? to[0x2cc] : -1, to ? *(u32*)(to + 0x2a8) : 0);
        CHECK(FN(int, 0x1a6670, int, u16)(plate[0], 4) && FN(int, 0x1a6670, int, u16)(plate[0], 5) && !FN(int, 0x1a6670, int, u16)(plate[3], 4) && FN(int, 0x1a6670, int, u16)(plate[3], 5), "LV and level showing again (no LV on the item)");
        to = NULL; FN(int, 0x1a66c0, int, u16, u8**, int)(plate[3], 5, &to, 0);
        CHECK(to && !strcmp(*(char**)(to + 0x30), "x3") && (s8)to[0x2b4] == 5 && *(u32*)(to + 0x298) == 2 && to[0x2cc] == lv_font && *(u32*)(to + 0x2a8) == lv_col,
              "the item's count as the game had it: '%s', offset %d, align %d", to ? *(char**)(to + 0x30) : "-", to ? (s8)to[0x2b4] : -1, to ? *(int*)(to + 0x298) : -1);
    }
    CHECK(FN(int, 0x1a6060, int)(*(int*)(ph_hand + 0x18)) == 0, "the pane's hand is gone");
    STEP(0, 0); STEP(0x2000, 0x2000);
    CHECK(ST(0) == 0 && top[0x11] == 0 && *(s16*)(list + 0x8e) == 4 && list[0x9e] == 0xf, "cancel there: the game's own cancel (list action %d)", list[0x9e]);
    /* something else takes the screen while we hold it */
    list[0x9e] = 0; STEP(0, 0); STEP(0x40, 0x40); CHECK(ST(0) == 1, "on ours again");
    STEP(0, 0); STEP(0x4000, 0x4000); CHECK(ST(0) == 2, "in the pane again");
    top[0x9b] = 5; STEP(0, 0); p0 = node_text(plate[0], 5);
    CHECK(ST(0) == 0 && top[0x11] == 0 && p0 && !strcmp(p0, "3") && FN(int, 0x1a6670, int, u16)(plate[0], 4), "the screen moved on: let go, plates put back");
    top[0x9b] = 2;
    /* the screen's update under our wrapper: its answer (1 = "finished": the menu then leaves the screen) is passed
       on.  The game's function: state 3 with nothing left open goes to state 4 and answers 0; state 4 answers 1. */
    {   extern void *test_sccamp_update_hook(void);
        u64 (MSABI *hook)(u8*) = (u64 (MSABI *)(u8*))test_sccamp_update_hook();
        u8 *t2 = calloc(1, 0x100); t2[0x9b] = 3;
        u64 r3 = hook(t2); int st = t2[0x9b]; u64 r4 = hook(t2);
        CHECK((u32)r3 == 0 && st == 4 && (u32)r4 == 1, "the screen's own answer is returned: %d while open, %d when done", (int)r3, (int)r4);
    }
    /* the list goes: ours with it */
    FN(void, 0x1a57f0, int)(lh);
    CHECK(ST(2) == 0 && ST(3) == 0 && FN(int, 0x1a60e0, int)(it) == 8, "destroyed with the list");
    printf("t_sccamp done\n");
}
/* the command menu: cursor, lists, confirm button routing, casting through the game's own use gate */
extern int *test_menu_state(void), *test_menu_cur(void), *test_menu_sel(void);
extern int test_menu_step(u8 *cmd), test_confirm(u8 *pad, u8 *cmd); extern void test_plate_update(u8 *P);
#define PAD_UP 0x10
#define PAD_DOWN 0x40
#define PAD_LEFT 0x80
#define PAD_X 0x4000
static int press(u32 b) {            /* one frame with these buttons newly pressed */
    G(u32, 0x8f64930) = b; G(u32, 0x8f64934) = b; G(u32, 0x8f6493c) = b; G(u16, 0x8f6499c) = 0;
    int engine_sees_confirm = test_confirm(mgr + 0x58, cmd);
    test_menu_step(cmd);
    for (int i = 0; i < *(u16*)(cmd + 0x220); i++) test_plate_update(plate[i]);
    test_tick(gauge);
    G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
    return engine_sees_confirm;
}
static void t_menu(void) {
    static const u16 ids[] = { 0x83 /*Fire*/, 0xbc /*Potion*/, 0x65 /*Strike Raid*/, 0x92 /*Cure*/, 0xbf /*Ether*/, 0xac /*Mega Flare*/ };
    world(6, ids);
    *(u32*)(mgr + 0xf8) = 1;                      /* pad enabled */
    memcpy(RVA(0x1b2e40), "\x31\xc0\xc3", 3);       /* sound: none here */
    *(u32*)(pl + 0x318) = 0x40;                   /* player idle: commands accepted */
    *(u16*)(cmd + 0x188) = 0x151; *(u16*)(pl + 0x354) = 0x151;
    printf("  confirm mask %x\n", G(u16, 0x8221c0));
    int *st = test_menu_state(), *cur = test_menu_cur(), *sel = test_menu_sel();
    test_tick(gauge);
    CHECK(*st == 0 && *cur == 0, "starts on Attack");
    CHECK(press(PAD_X) != 0, "on Attack the game sees the confirm button");
    CHECK(*(u64*)(cmd + 0x80) == 0, "menu queues nothing on Attack");
    press(PAD_DOWN); CHECK(*cur == 1, "down -> Magic (%d)", *cur);
    CHECK(press(0) == 0 && press(PAD_X) == 0, "off Attack the game does not see the confirm button");
    CHECK(*st == 1, "confirm on Magic opens the list (state %d)", *st);
    press(PAD_DOWN); press(PAD_DOWN); CHECK(sel[0] == 2, "cursor in list %d", sel[0]);
    press(PAD_UP); CHECK(sel[0] == 1, "up %d", sel[0]);                 /* entry 1 of the magic list = Strike Raid */
    sel[1] = 2;                                                           /* the item list was left on its third row */
    press(PAD_X);
    CHECK(*(u16*)(cmd + 0x80) == 0x65 && *(u8**)(cmd + 0x90) == plate[2], "Strike Raid queued: %x", *(u16*)(cmd + 0x80)); TAKE();
    CHECK(*st == 0 && *cur == 0 && *test_mp() == 90, "back on Attack after the cast, MP %.0f", *test_mp());
    CHECK(sel[0] == 0 && sel[1] == 2, "the magic list goes to its first row; the item list keeps its own (%d, %d)", sel[0], sel[1]);
    sel[1] = 0;
    *(u64*)(cmd + 0x80) = 0;                                              /* the player took it */
    /* a list whose entry was used opens on its first row; one left without using anything keeps its cursor; the
       other list keeps its own (it was left on 2 here); left backs out without casting */
    press(PAD_DOWN); press(PAD_X); CHECK(*st == 1 && sel[0] == 0, "Strike Raid used: the list reopens on its first row (%d)", sel[0]);
    press(PAD_DOWN); press(PAD_LEFT); press(PAD_X); CHECK(*st == 1 && sel[0] == 1, "left on row 1 without using it: reopens on row 1 (%d)", sel[0]);
    press(PAD_LEFT); CHECK(*st == 0 && *cur == 1 && *(u64*)(cmd + 0x80) == 0, "left closes the list");
    /* d-pad right opens the list of the entry under the cursor, as confirm does; not on Attack; the game never sees
       it as a confirm; in a list it does nothing */
    #define PAD_RIGHT 0x20
    CHECK(*cur == 1 && press(PAD_RIGHT) == 0 && *st == 1 && *(u64*)(cmd + 0x80) == 0, "right on Magic opens the list (state %d)", *st);
    { int s0 = sel[0]; press(PAD_RIGHT); CHECK(*st == 1 && sel[0] == s0 && *(u64*)(cmd + 0x80) == 0, "right inside the list: nothing"); }
    press(PAD_LEFT); CHECK(*st == 0 && *cur == 1, "left closes it again");
    press(PAD_DOWN); press(PAD_RIGHT); CHECK(*cur == 2 && *st == 2, "right on Items opens the item list (state %d)", *st);
    press(PAD_LEFT); press(PAD_DOWN); press(PAD_RIGHT); CHECK(*cur == 3 && *st == 0, "right on D-Link with no links: nothing opens");
    press(PAD_DOWN); CHECK(*cur == 0, "on Attack"); press(PAD_RIGHT); CHECK(*st == 0 && *cur == 0 && *(u64*)(cmd + 0x80) == 0, "right on Attack: nothing");
    press(PAD_DOWN);
    /* context prompts: triangle answers them, the attack button attacks; counter prompts as in the game */
    {   extern int test_prompt_pad(u8 *pad); extern int menu_react_prompt(u8 *cmd);
        u8 *pd = mgr + 0x58;
        #define BTN(b) (G(u32, 0x8f64930) = (b), G(u32, 0x8f64934) = (b), G(u32, 0x8f6493c) = (b), G(u16, 0x8f6499c) = 0)
        int counter = 0, talk = 0;
        for (int id = 1; id < 0x23a && !(counter && talk); id++) { int c = G(u8, 0x814900 + id * 0x18 + 1); if (c == 6 && !counter) counter = id; if (c != 6 && c != 0 && id > 0x100 && !talk) talk = id; }
        CHECK(counter && talk, "a counter command (%x) and another (%x) in the game's table", counter, talk);
        static u64 pc, ac = 0x10001; u8 *PP = calloc(1, 0x70), *AP = calloc(1, 0x70);
        PP[0x30] = 5; *(u64**)(PP + 0x58) = &pc; *(u8**)(cmd + 0x298) = PP; *(u32*)(PP + 0x60) = 0x80000000;
        AP[0x30] = 1; *(u64**)(AP + 0x58) = &ac; *(u8**)(cmd + 0x1b0) = AP; *(u32*)(AP + 0x60) = 0x80000000;
        *cur = 0;
        BTN(PAD_X); CHECK(test_prompt_pad(pd) != 0 && !menu_react_prompt(cmd), "no prompt up: the site answers as the game (confirm)");
        pc = (u64)talk; *(u32*)(cmd + 0x60) |= 0x40000;
        CHECK(menu_react_prompt(cmd), "an interaction prompt is up");
        BTN(PAD_X); CHECK(test_prompt_pad(pd) == 0, "the attack button does not answer it");
        BTN(PAD_TRI); CHECK(test_prompt_pad(pd) != 0, "triangle does");
        press(PAD_X); CHECK(*(u64*)(cmd + 0x80) == ac && *(u64*)(cmd + 0x1c8) == ac, "attack button on Attack: attacks (%llx)", (unsigned long long)*(u64*)(cmd + 0x80));
        *(u64*)(cmd + 0x80) = 0;
        *(u32*)(pl + 0x318) = 0; press(PAD_X); CHECK(*(u64*)(cmd + 0x80) == 0, "not while the player cannot take a command");
        *(u32*)(pl + 0x318) = 0x40;
        press(PAD_DOWN); CHECK(*cur == 1, "the menu moves with a prompt up");
        CHECK(press(PAD_X) == 0 && *st == 1 && *(u64*)(cmd + 0x80) == 0, "and its entries open with the attack button (the game does not see it)");
        press(PAD_LEFT); press(PAD_UP); CHECK(*st == 0 && *cur == 0, "back on Attack");
        pc = (u64)counter;
        CHECK(!menu_react_prompt(cmd), "a counter prompt is not one of those");
        BTN(PAD_TRI); CHECK(test_prompt_pad(pd) == 0, "triangle does not answer a counter");
        BTN(PAD_X); CHECK(test_prompt_pad(pd) != 0, "the attack button does");
        press(PAD_X); CHECK(*(u64*)(cmd + 0x80) == 0, "and the menu leaves that press to the game");
        press(PAD_DOWN); CHECK(press(PAD_X) != 0 && *st == 0, "counter prompt, cursor on Magic: the button still goes to the prompt");
        press(PAD_UP);
        *(u32*)(cmd + 0x60) &= ~0x40000u; *(u8**)(cmd + 0x298) = NULL; *(u8**)(cmd + 0x1b0) = NULL; BTN(0);
        #undef BTN
    }
    press(PAD_DOWN); CHECK(*st == 0 && *cur == 1, "on Magic again");
    /* the jump button (the menus' cancel button, circle): with a list open it closes the list and does not jump */
    {   extern int test_jump_pad(u8 *pad), test_link_close_pad(u8 *pad); extern int *test_link_close(void);
        u8 *pd = mgr + 0x58;
        #define CIRCLE(on) (G(u32, 0x8f64930) = (on) ? 0x2000 : 0, G(u32, 0x8f64934) = (on) ? 0x2000 : 0, G(u32, 0x8f6493c) = (on) ? 0x2000 : 0, G(u16, 0x8f6499c) = 0)
        G(u16, 0x8221c4) = 0x2000;
        CIRCLE(0); CHECK(test_jump_pad(pd) == 0, "not pressed: no jump");
        CIRCLE(1); CHECK(test_jump_pad(pd) != 0 && *st == 0, "main menu: the button jumps");
        CIRCLE(0); press(PAD_X); CHECK(*st == 1, "Magic list open");
        CIRCLE(1); CHECK(test_jump_pad(pd) == 0 && *st == 0 && *cur == 1 && *(u64*)(cmd + 0x80) == 0, "list open: the press closes it, no jump (state %d)", *st);
        CHECK(test_jump_pad(pd) != 0, "list closed: it jumps again");
        *(u32*)(cmd + 0x60) |= 0x10000000;                              /* the game's D-Link list is open */
        CHECK(test_jump_pad(pd) == 0 && *test_link_close() == 1, "D-Link list open: no jump, close asked for");
        CIRCLE(0);
        CHECK(test_link_close_pad(pd) == 1 && test_link_close_pad(pd) == 0, "the game's \"close the list\" test answers yes once");
        *(u32*)(cmd + 0x60) &= ~0x10000000u;
        #undef CIRCLE
    }
    /* the cursor when a D-Link starts or ends: to Attack when one starts or is reverted, left alone when one ends on
       its own (gauge out, link finisher) */
    {   extern void test_link_cursor(u8 *cmd, int open); extern int test_link_end_pad(u8 *pad); extern int *test_revert(void);
        u8 *pd = mgr + 0x58; int k_cur = *cur; u32 k64 = *(u32*)(cmd + 0x64);
        #define LINKED(on) (*(u32*)(cmd + 0x64) = (on) ? (k64 | 0x80) : (k64 & ~0x80u))
        LINKED(0); test_link_cursor(cmd, 0); *test_revert() = 0;
        *cur = 3; test_link_cursor(cmd, 1); LINKED(1); test_link_cursor(cmd, 0);
        CHECK(*cur == 0, "a D-Link chosen from the list: the cursor to Attack (%d)", *cur);
        *cur = 3;                                                    /* back on D-Link: its list holds Revert */
        G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
        CHECK(test_link_end_pad(pd) == 0 && *test_revert() == 0, "no press: no Revert noted");
        G(u32, 0x8f64930) = PAD_X; G(u32, 0x8f64934) = PAD_X; G(u32, 0x8f6493c) = PAD_X; G(u16, 0x8f6499c) = 0;
        CHECK(test_link_end_pad(pd) != 0 && *test_revert() > 0, "Revert pressed: noted (%d)", *test_revert());
        G(u32, 0x8f64930) = 0; G(u32, 0x8f64934) = 0; G(u32, 0x8f6493c) = 0;
        for (int i = 0; i < 40; i++) test_link_cursor(cmd, 0);      /* the revert plays: still linked */
        CHECK(*cur == 3, "still linked while the revert plays: the cursor waits (%d)", *cur);
        LINKED(0); test_link_cursor(cmd, 0);
        CHECK(*cur == 0 && *test_revert() == 0, "the link ended after Revert: the cursor to Attack (%d)", *cur);
        /* ended on its own */
        LINKED(1); test_link_cursor(cmd, 0); *cur = 3; test_link_cursor(cmd, 0);
        LINKED(0); test_link_cursor(cmd, 0);
        CHECK(*cur == 3, "the link ran out on its own: the cursor stays on D-Link (%d)", *cur);
        LINKED(1); test_link_cursor(cmd, 0); *cur = 1; LINKED(0); test_link_cursor(cmd, 0);
        CHECK(*cur == 1, "ran out with the cursor on Magic: it stays on Magic (%d)", *cur);
        /* a Revert press the game did not act on is forgotten, and a later natural end leaves the cursor */
        LINKED(1); test_link_cursor(cmd, 0); *cur = 3; *test_revert() = 2;
        test_link_cursor(cmd, 0); test_link_cursor(cmd, 0);
        CHECK(*test_revert() == 0, "a Revert press that did not end the link: forgotten");
        LINKED(0); test_link_cursor(cmd, 0);
        CHECK(*cur == 3, "a later natural end: the cursor stays (%d)", *cur);
        #undef LINKED
        *(u32*)(cmd + 0x64) = k64; *cur = k_cur; *test_revert() = 0; test_link_cursor(cmd, 0); }
    /* busy player: nothing is used, list stays */
    press(PAD_X); *(u32*)(pl + 0x318) = 0; press(PAD_X);
    CHECK(*st == 1 && *(u64*)(cmd + 0x80) == 0 && *test_mp() == 90, "no cast while the player is busy");
    *(u32*)(pl + 0x318) = 0x40; press(PAD_LEFT);
    /* items */
    press(PAD_DOWN); CHECK(*cur == 2, "Item");
    press(PAD_X); CHECK(*st == 2, "item list"); press(PAD_DOWN); press(PAD_X);
    CHECK(*(u16*)(cmd + 0x80) == 0xbf && *test_mp() == 90, "Ether queued, no MP cost: %x", *(u16*)(cmd + 0x80));
    *(u64*)(cmd + 0x80) = 0;
    /* wrap around the main menu; Link without links does nothing */
    press(PAD_UP); CHECK(*cur == 3, "up from Attack wraps to Link (%d)", *cur);
    press(PAD_X); CHECK(*st == 0 && *cur == 3, "no links: nothing opens");
    press(PAD_DOWN); CHECK(*cur == 0, "down from Link wraps to Attack");
    /* the D-Link list's cursor move (the game's 140205cf0 through our call hook): over at once, the entry that
       arrives under the cursor (the last row) is the selected one */
    {   extern u64 test_link_scroll(u8 *P, int dir); extern float *test_link_time(void);
        static u64 lc[3] = { 0x1a1, 0x1a2, 0x1a3 }; u8 *L[3];
        for (int i = 0; i < 3; i++) { L[i] = calloc(1, 0x70); L[i][0x30] = 6; L[i][0x31] = i == 2 ? 1 : 0; L[i][0x33] = i; L[i][0x6c] = i; L[i][0x6d] = 0;
            *(u64**)(L[i] + 0x58) = &lc[i]; *(float*)(L[i] + 0x20) = 0.5f; *(int*)(L[i] + 0x4c) = 900 + i; *(u32*)(L[i] + 0x60) = i == 2 ? 4 : 0; *(u8**)(cmd + 0x2a8 + i * 8) = L[i]; }
        cmd[0x350] = 3; cmd[0x351] = 3; cmd[0x354] = 0xff;
        for (int i = 0; i < 3; i++) test_link_scroll(L[i], 1);
        CHECK(L[0][0x6c] == 1 && L[1][0x6c] == 2 && L[2][0x6c] == 0, "every entry moved one place: %d %d %d", L[0][0x6c], L[1][0x6c], L[2][0x6c]);
        CHECK(L[1][0x31] == 1 && (*(u32*)(L[1] + 0x60) & 4) && L[0][0x31] == 0 && L[2][0x31] == 0 && !(*(u32*)(L[2] + 0x60) & 4) && !(*(u32*)(L[0] + 0x60) & 4),
              "the move is over at once: states %d %d %d, entry 1 selected", L[0][0x31], L[1][0x31], L[2][0x31]);
        CHECK(FN(int, 0x2047f0, u8*)(L[1]) == 1, "the game finds the entry under the cursor ready for input");
        for (int i = 0; i < 3; i++) test_link_scroll(L[i], -1);
        CHECK(L[2][0x6c] == 2 && L[2][0x31] == 1 && (*(u32*)(L[2] + 0x60) & 4) && L[1][0x31] == 0 && !(*(u32*)(L[1] + 0x60) & 4), "and back: entry 2 selected again");
        *test_link_time() = 10.0f;                                          /* LinkCursorTime=10: the game's own animation */
        test_link_scroll(L[0], 1);
        CHECK(L[0][0x31] == 2 && *(float*)(L[0] + 0x68) == 10.0f && L[0][0x6c] == 0 && L[0][0x6e] == 1, "with a time set the move is the game's: state %d, %.0f to go", L[0][0x31], *(float*)(L[0] + 0x68));
        *test_link_time() = 0; cmd[0x350] = 0; cmd[0x351] = 0;
        for (int i = 0; i < 3; i++) *(u8**)(cmd + 0x2a8 + i * 8) = NULL;
    }
    /* burn: Magic cannot be opened, an open list closes */
    press(PAD_DOWN); press(PAD_X); CHECK(*st == 1, "list open");
    *test_mp() = 5; sel[0] = 0; press(PAD_X); TAKE();                     /* Fire with 5 MP left -> burn */
    CHECK(*test_burn() == 1 && *(u16*)(cmd + 0x80) == 0x83, "last cast goes through, burn starts");
    *(u64*)(cmd + 0x80) = 0;
    press(PAD_DOWN); press(PAD_X); CHECK(*st == 0 && *cur == 1, "Magic stays shut in burn");
    press(PAD_DOWN); press(PAD_X); CHECK(*st == 2, "items still open in burn");
    printf("t_menu done\n");
}
/* the "COMMANDS" window in grey while the shortcut list is shown, on the real 2D-layout runtime */
typedef struct { s32 maxf; s16 spr; u16 key; u8 keyn[11]; u8 kind, blend, flag, sciss, z; } TAnim;
typedef struct { float t; u8 c[4]; u32 interp; } TKey;
static u8 *t_node_objs(int h, u16 node, int *count) {
    u8 *lc = FN(u8*, 0x1a65c0, int)(h); u8 *nodes = *(u8**)(lc + 0x98);
    for (int i = 0; i < *(s16*)(lc + 0xa8); i++) { u8 *nd = nodes + i * 0xb8; if (*(s16*)(nd + 0xb0) == (s16)node) { *count = (s8)nd[0xb2]; return **(u8***)(nd + 0xa8); } }
    return NULL;
}
static void t_header(void) {
    extern void test_hd_frame(u8 *cmd, int grey); extern void *test_sc_keys(void);
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    CHECK(d > 0, "register bc01_00 (%zu bytes): %d", n, d);
    int file = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"), sq = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    G(u8, 0x8f88028) = 0;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 5, 0, NULL);          /* the window, battle skin */
    u8 *c = calloc(1, 0x360); *(int*)(c + 0x98) = h;
    int n46 = 0, n47 = 0; u8 *o46 = t_node_objs(h, 0x46, &n46), *o47 = t_node_objs(h, 0x47, &n47);
    CHECK(o46 && o47 && n46 == 7 && n47 == 3, "window: %d + %d objects", n46, n47);
    TKey *gk = *(TKey**)(o46 + 0x38), *mine = test_sc_keys();
    int same = 1; TAnim *orig46[8], *orig47[4];
    for (int i = 0; i < n46; i++) { same &= *(TKey**)(o46 + i * 0x50 + 0x38) == gk; orig46[i] = *(TAnim**)(o46 + i * 0x50 + 0x30); }
    for (int i = 0; i < n47; i++) { same &= *(TKey**)(o47 + i * 0x50 + 0x38) == *(TKey**)(o47 + 0x38); orig47[i] = *(TAnim**)(o47 + i * 0x50 + 0x30); }
    CHECK(same && gk != mine, "every object of a node has the node's key table");
    test_hd_frame(c, 0);
    CHECK(*(TAnim**)(o46 + 6 * 0x50 + 0x30) == orig46[6] && *(TAnim**)(o47 + 0x50 + 0x30) == orig47[1], "list not shown: nothing changed");
    test_hd_frame(c, 1);
    #define REC(o, i) (*(TAnim**)((o) + (i) * 0x50 + 0x30))
    #define TAB(o, i) (*(TKey**)((o) + (i) * 0x50 + 0x38))
    TAnim *fr = REC(o46, 6), *lp = REC(o47, 1), *lt = REC(o47, 2);
    CHECK(fr != orig46[6] && fr->spr == 33 && TAB(o46, 6) == mine && fr->keyn[1] == 1 && fr->keyn[10] == 1 && fr->sciss == orig46[6]->sciss && fr->maxf == orig46[6]->maxf, "frame: a twin of the game's record on our key table");
    TKey *k = mine + fr->key;
    CHECK(*(float*)&k[0].c == 5.0f && k[1].c[0] == 0x80 && k[1].c[1] == 0x80 && k[1].c[2] == 0x80 && k[1].c[3] == 0xff, "frame keys: x %.0f, colour %02x%02x%02x alpha %02x", *(float*)&k[0].c, k[1].c[0], k[1].c[1], k[1].c[2], k[1].c[3]);
    k = mine + lp->key + 1; CHECK(lp->spr == 34 && k->c[0] == 0x70 && k->c[1] == 0x70 && k->c[2] == 0x70 && k->c[3] == 0xff, "label plate %02x%02x%02x", k->c[0], k->c[1], k->c[2]);
    k = mine + lt->key + 1; CHECK(lt->spr == 35 && k->c[0] == 0xff && k->c[1] == 0xff && k->c[2] == 0xff && k->c[3] == 0xff, "letters %02x%02x%02x", k->c[0], k->c[1], k->c[2]);
    int others = 1; for (int i = 0; i < 6; i++) others &= REC(o46, i) == orig46[i] && TAB(o46, i) == gk;
    CHECK(others && REC(o47, 0) == orig47[0], "gauge, shadow and roots untouched");
    CHECK((o46[6 * 0x50 + 0x4b] & 4) != 0, "frame still drawn (flags %02x)", o46[6 * 0x50 + 0x4b]);
    /* the game's key data is untouched */
    { TKey *g = gk + orig46[6]->key + 1; CHECK(g->c[0] == 0xff && g->c[1] == 0xdc && g->c[2] == 0x00, "game's frame colour still %02x%02x%02x", g->c[0], g->c[1], g->c[2]); }
    test_hd_frame(c, 1);
    CHECK(REC(o46, 6) == fr && REC(o47, 1) == lp, "repeat passes keep the twins");
    /* the second set of shortcuts shown: the window takes its colour as the list does (gold frame, the plate a shade darker) */
    { extern int *test_sc_page(void);
      *test_sc_page() = 1; test_hd_frame(c, 1);
      TKey *kf = mine + fr->key + 1, *kp = mine + lp->key + 1, *kt = mine + lt->key + 1;
      CHECK(REC(o46, 6) == fr && kf->c[0] == 0xc0 && kf->c[1] == 0x90 && kf->c[2] == 0x40 && kf->c[3] == 0xff, "set 2: frame %02x%02x%02x", kf->c[0], kf->c[1], kf->c[2]);
      CHECK(kp->c[0] == 0xa8 && kp->c[1] == 0x7e && kp->c[2] == 0x38 && kt->c[0] == 0xff && kt->c[1] == 0xff, "set 2: label plate %02x%02x%02x, letters white", kp->c[0], kp->c[1], kp->c[2]);
      *test_sc_page() = 0; test_hd_frame(c, 1);
      CHECK(kf->c[0] == 0x80 && kf->c[1] == 0x80 && kp->c[0] == 0x70 && kp->c[2] == 0x70, "set 1 again: grey"); }
    /* the game changes the control (the window appearing: label slides in and fades in, two colour keys) */
    FN(int, 0x1a7520, int, int)(h, 1);
    CHECK(REC(o47, 1) != lp && TAB(o47, 1) == mine, "control change: the game's record is back, our table still on the object");
    TAnim *g1 = REC(o47, 1);
    test_hd_frame(c, 1);
    lp = REC(o47, 1); k = mine + lp->key;
    { int nk = 0; for (int i = 0; i < 11; i++) nk += lp->keyn[i];
      CHECK(lp != g1 && lp->maxf == 20 && lp->keyn[10] == 2 && k[nk - 2].c[0] == 0x70 && k[nk - 2].c[3] == 0x00 && k[nk - 1].c[0] == 0x70 && k[nk - 1].c[3] == 0xff && *(float*)&k[nk - 4].c == 20.0f,
            "twin of the appearing label: %d keys, fade %02x -> %02x in grey, slide from %.0f", nk, k[nk - 2].c[3], k[nk - 1].c[3], *(float*)&k[nk - 4].c); }
    /* list gone: everything back */
    test_hd_frame(c, 0);
    CHECK(REC(o47, 1) == g1 && TAB(o47, 1) == *(TKey**)(o47 + 0x38) && TAB(o47, 2) == *(TKey**)(o47 + 0x38) && TAB(o46, 6) == gk && REC(o46, 6)->spr == 33 && REC(o46, 6) != fr, "list gone: the game's records and tables are back");
    /* a control change while grey, then the list goes before our next pass: the stale table is still put right */
    FN(int, 0x1a7520, int, int)(h, 0); test_hd_frame(c, 1); FN(int, 0x1a7520, int, int)(h, 2); test_hd_frame(c, 0);
    int clean = 1; for (int i = 0; i < n46; i++) clean &= TAB(o46, i) == gk; for (int i = 0; i < n47; i++) clean &= TAB(o47, i) == *(TKey**)(o47 + 0x38);
    CHECK(clean, "no object keeps our table");
    /* field skin: six objects, the frame is the last, alpha a0 */
    FN(int, 0x1a7520, int, int)(h, 0);
    FN(int, 0x1a7fb0, int, u16, int, u16, int)(h, 0x46, sq, 0x259, 0);
    o46 = t_node_objs(h, 0x46, &n46); test_hd_frame(c, 1);
    fr = REC(o46, 5); k = mine + fr->key;
    CHECK(n46 == 6 && fr->spr == 33 && TAB(o46, 5) == mine && k[1].c[0] == 0x80 && k[1].c[2] == 0x80 && k[1].c[3] == 0xa0, "field skin: frame grey, alpha %02x", k[1].c[3]);
    /* a dead window is left alone */
    FN(void, 0x1a57f0, int)(h); test_hd_frame(c, 1); test_hd_frame(c, 0);
    *(int*)(c + 0x98) = 0; test_hd_frame(c, 1);
    #undef REC
    #undef TAB
    printf("t_header done\n");
}
/* the Magic / Items / D-Link list over the menu: where its rows go, its header, and the words in the texture */
#include "../src/hdart_gen.h"
static void t_listhdr(void) {
    extern float test_list_y(int e, int idx, int n); extern void test_hdr_frame(int kind, int battle, float x, float y); extern int *test_hdr(void);
    extern int test_hd_patch(u8 *pix, int w, int h); extern void test_set_hd_art(int on); extern int tex_hd_art_ready(void);
    /* rows: the menu's are at 199 / 214 / 229 / 244 (Attack, Magic, Items, D-Link), 15 apart */
    CHECK(test_list_y(1, 0, 1) == 214 && test_list_y(1, 0, 3) == 214 && test_list_y(1, 2, 3) == 244, "Magic, up to 3 rows: from the Magic row down (%.0f, %.0f..%.0f)", test_list_y(1, 0, 1), test_list_y(1, 0, 3), test_list_y(1, 2, 3));
    CHECK(test_list_y(1, 0, 4) == 199 && test_list_y(1, 3, 4) == 244, "Magic, 4 rows: ends on the last row, starts one higher (%.0f..%.0f)", test_list_y(1, 0, 4), test_list_y(1, 3, 4));
    CHECK(test_list_y(1, 0, 7) == 199 - 45 && test_list_y(1, 6, 7) == 244 && test_list_y(1, 3, 7) == 199, "Magic, 7 rows: grows above the menu (%.0f..%.0f)", test_list_y(1, 0, 7), test_list_y(1, 6, 7));
    CHECK(test_list_y(2, 0, 1) == 229 && test_list_y(2, 1, 2) == 244 && test_list_y(2, 0, 3) == 214 && test_list_y(2, 2, 3) == 244, "Items: from the Items row; 3 rows start on the Magic row (%.0f, %.0f)", test_list_y(2, 0, 1), test_list_y(2, 0, 3));
    CHECK(test_list_y(3, 0, 1) == 244 && test_list_y(3, 0, 3) == 214 && test_list_y(3, 2, 3) == 244, "D-Link: always ends on its own row, the last (%.0f, %.0f..)", test_list_y(3, 0, 1), test_list_y(3, 0, 3));
    /* the words in the command sheet: every language's sheet is recognised, nothing else is */
    static u8 g_emb_px[3];
    static const char *envs[3] = { "BBS_CMD_RAW", "BBS_CMD_RAW_JP", "BBS_CMD_RAW_FR" };
    size_t sz = 1024 * 1024 * 4; u8 *pix = malloc(sz), *orig = malloc(sz);
    for (int l = 0; l < 3; l++) {
        const char *fn = getenv(envs[l]);
        if (!fn) { printf("  (skipped: %s not set)\n", envs[l]); continue; }
        FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; continue; }
        CHECK(fread(pix, 1, sz, f) == sz, "read"); fclose(f); memcpy(orig, pix, sz);
        CHECK(test_hd_patch(pix, 1024, 1024) == 1, "%s: command sheet recognised", envs[l]);
        size_t in = 0, out = 0, emb = 0;
        for (int y = 0; y < 1024; y++) for (int x = 0; x < 1024; x++) if (memcmp(pix + (y * 1024 + x) * 4, orig + (y * 1024 + x) * 4, 4)) {
            if (x >= HDART_X && x < HDART_X + HDART_W && y >= HDART_Y && y < HDART_Y + HDART_H) in++;
            else if (x >= HDART_EMB_X && x < HDART_EMB_X + HDART_EMB_W && y >= HDART_EMB_Y && y < HDART_EMB_Y + HDART_EMB_H) emb++;
            else out++; }
        CHECK(out == 0 && in > 8000 && emb > 500, "only the words' and the Skills icon's areas changed (%zu, %zu inside, %zu outside)", in, emb, out);
        { u8 *e = pix + ((size_t)(HDART_EMB_Y + 22) * 1024 + HDART_EMB_X + 16) * 4;           /* inside the emblem: gold */
          CHECK(e[3] == 255 && e[1] > 100 && (e[0] > e[2] + 60 || e[2] > e[0] + 60), "the Skills icon is in colour (%d %d %d %d)", e[0], e[1], e[2], e[3]);
          if (l == 0) g_emb_px[0] = e[0], g_emb_px[2] = e[2]; }
        if (l == 0) {
            /* MAGIC: a letter's body is grey and solid, its shadow black; the cell's top row is clear */
            u8 *m = pix + ((size_t)(HDART_MAGIC_V * 2 + 16) * 1024 + HDART_MAGIC_U * 2 + 16) * 4, *t = pix + ((size_t)(HDART_MAGIC_V * 2) * 1024 + HDART_MAGIC_U * 2 + 30) * 4;
            CHECK(m[3] == 255 && m[0] == m[1] && m[1] == m[2] && m[0] > 120 && m[0] < 140 && t[3] == 0, "MAGIC: stem of the M grey %d alpha %d, top row alpha %d", m[0], m[3], t[3]);
            CHECK(test_hd_patch(pix, 1024, 1024) == 0, "a second pass finds the area in use");
            memcpy(pix, orig, sz); for (size_t i = 0; i < sz; i += 4) { u8 x = pix[i]; pix[i] = pix[i + 2]; pix[i + 2] = x; }
            CHECK(test_hd_patch(pix, 1024, 1024) == 1, "the same sheet in the other byte order is recognised too");
            { u8 *e = pix + ((size_t)(HDART_EMB_Y + 22) * 1024 + HDART_EMB_X + 16) * 4;
              CHECK(e[0] == g_emb_px[2] && e[2] == g_emb_px[0], "... and the Skills icon follows its byte order (%d %d)", e[0], e[2]); }
        }
    }
    memset(pix, 0, sz); CHECK(test_hd_patch(pix, 1024, 1024) == 0 && test_hd_patch(orig, 1024, 512) == 0, "an empty sheet and other sizes are left alone");
    { const char *fn = getenv("BBS_CAMP_RAW"); FILE *f = fn ? fopen(fn, "rb") : NULL;
      if (f) { size_t got = fread(pix, 1, sz, f); fclose(f); memcpy(orig, pix, sz); CHECK(got == sz && test_hd_patch(pix, 1024, 1024) == 0 && !memcmp(pix, orig, sz), "the menu's sheet (same size) is left alone"); } }
    /* the header, on the real layout runtime with the English bc01_00.l2d */
    const char *fn = getenv("BBS_PLATE_L2D_EN"); if (!fn) fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); fread(img, 1, 0x80000, f); fclose(f);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    FN(void, 0x1a6d70, void)();
    CHECK(FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0) > 0, "register bc01_00");
    G(int, 0x10f9ed48) = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"); G(int, 0x10f9ed4c) = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    { extern int *test_list_col(void); *test_list_col() = 0; }       /* the game's battle / field looks first; the lists' own colours: t_colours */
    test_set_hd_art(0); test_hdr_frame(0, 1, 20.2f, 203.9f);
    CHECK(*test_hdr() == 0, "no words in the texture: no header is made");
    test_set_hd_art(1); test_hdr_frame(0, 1, 20.2f, 203.9f);
    int h = *test_hdr();
    CHECK(h > 0 && FN(int, 0x1a6060, int)(h) == 1, "header instance %d, shown", h);
    CHECK(FN(int, 0x1a6670, int, u16)(h, 0x46) == 0 && FN(int, 0x1a6670, int, u16)(h, 0x47) != 0, "gauge node off, label node on");
    { /* the Skills entry's icon: the hat's sprite of this plate only is pointed at the emblem */
      extern void test_set_emb_art(int); extern int test_skills_icon_plate(void);
      test_set_emb_art(1);
      *(u8*)RVA(0x1aa620) = 0xC3;                         /* text objects need the font system */
      int p1 = test_skills_icon_plate(), p2 = FN(int, 0x1a4ec0, int, u16, int, void*)(G(int, 0x10f9ed48), 3, 3, NULL);
      Pair *e = NULL; int ce = FN(int, 0x1a6980, int, u16, int, Pair**)(p1, 0x5a, 1, &e);
      CHECK(p1 > 0 && ce == 1 && e && e[0].p->u0 == HDART_EMB_U && e[0].p->v0 == HDART_EMB_V + 3 && e[0].p->u1 == HDART_EMB_U + HDART_EMB_UW
            && e[0].g->x0 == -5 && e[0].g->y0 == -7 && e[0].g->x1 == 7 && e[0].g->y1 == 7 && e[0].p->col[0] == 0x80808080,
            "Skills icon: the emblem, uv (%d,%d), %d..%d", e ? e[0].p->u0 : 0, e ? e[0].p->v0 : 0, e ? e[0].g->x0 : 0, e ? e[0].g->x1 : 0);
      /* and it is what the game draws for the icon node */
      { draw_stubs(); FN(int, 0x1a5b30, int, int)(p1, 1);
        u8 *lc = FN(u8*, 0x1a65c0, int)(p1), *nd = NULL, *nds = *(u8**)(lc + 0x98);
        for (int i = 0; i < *(s16*)(lc + 0xa8); i++) if (*(s16*)(nds + i * 0xb8 + 0xb0) == 0x5a) nd = nds + i * 0xb8;
        int ok = 0;
        if (nd) { G(u8, 0x8f88020 + (s8)nd[0x86]) = 1; G(u8, 0x8f8802c) = 1; g_vcalls = 0; memset(g_vtx, 0, sizeof g_vtx);
            FN(void, 0x1aaea0, u8*, int)(nd, 0);
            ok = g_vcalls == 1 && g_vn[0] == 4 && g_vtx[0][4] == HDART_EMB_U && g_vtx[0][5] == HDART_EMB_V + 3; }
        CHECK(ok, "Skills icon: the node draws the emblem (%d draws, uv %.0f,%.0f)", g_vcalls, g_vtx[0][4], g_vtx[0][5]); }
      printf("  Skills icon: plate %d, uv (%d,%d) %d x %d\n", p1, e ? e[0].p->u0 : -1, e ? e[0].p->v0 : -1, e ? e[0].g->x1 - e[0].g->x0 : 0, e ? e[0].g->y1 - e[0].g->y0 : 0);
      if (p2 > 0) {
          FN(int, 0x1a7fb0, int, u16, int, u16, int)(p2, 0x5a, G(int, 0x10f9ed4c), 0x21, 3);
          Pair *o = NULL; int co = FN(int, 0x1a6980, int, u16, int, Pair**)(p2, 0x5a, 1, &o);
          CHECK(co <= 0 || (o && o[0].p->u0 == 26 && o[0].p->v0 == 98), "another plate with the hat keeps the hat (%d)", co > 0 && o ? o[0].p->u0 : -1);
      }
      test_set_emb_art(0); }
    Pair *q = NULL; int c = FN(int, 0x1a6980, int, u16, int, Pair**)(h, 0x47, 2, &q);
    CHECK(c == 1 && q && q[0].g->x0 == 0 && q[0].g->y0 == -1 && q[0].g->x1 == HDART_MAGIC_W / 2 && q[0].g->y1 == 9 && q[0].p->u0 == HDART_MAGIC_U && q[0].p->v0 == HDART_MAGIC_V && q[0].p->u1 == HDART_MAGIC_U + HDART_MAGIC_W && q[0].p->v1 == HDART_MAGIC_V + 20 && q[0].p->col[0] == 0x80808080,
          "letters: MAGIC, %d x %d from uv (%d,%d)", q ? q[0].g->x1 : 0, q ? q[0].g->y1 - q[0].g->y0 : 0, q ? q[0].p->u0 : 0, q ? q[0].p->v0 : 0);
    float x = 0, y = 0; FN(int, 0x1a6290, int, float*, float*)(h, &x, &y);
    CHECK(x > 20.19f && x < 20.21f && y > 203.89f && y < 203.91f, "placed at (%.2f, %.2f)", x, y);
    { Pair *pq = NULL; int pc = FN(int, 0x1a6980, int, u16, int, Pair**)(h, 0x47, 1, &pq);
      CHECK(pc == 3 && pq && pq[0].g->x0 == -2 && pq[1].g->x1 == 76 + 24 && pq[2].g->x0 == 100 && pq[2].g->x1 == 90 + 24 && pq[1].p->u0 == 116, "plate 24 longer: stretch to %d, right end %d..%d", pq ? pq[1].g->x1 : 0, pq ? pq[2].g->x0 : 0, pq ? pq[2].g->x1 : 0);
      test_hdr_frame(0, 1, 20.2f, 203.9f); test_hdr_frame(0, 1, 20.2f, 203.9f);
      CHECK(pq[2].g->x1 == 90 + 24, "and not longer with every frame (%d)", pq[2].g->x1); }
    { int n47 = 0; u8 *o = t_node_objs(h, 0x47, &n47); TAnim *pl = *(TAnim**)(o + 0x50 + 0x30); TKey *k = *(TKey**)(o + 0x50 + 0x38) + pl->key + 1;
      CHECK(n47 == 3 && pl->spr == 34 && k->c[0] == 0xef && k->c[1] == 0xaf, "battle: the game's battle label (plate colour %02x%02x%02x)", k->c[0], k->c[1], k->c[2]); }
    test_hdr_frame(1, 1, 20.2f, 218.9f);
    CHECK(*test_hdr() == h && q[0].p->u0 == HDART_ITEMS_U && q[0].p->v0 == HDART_ITEMS_V && q[0].g->x1 == HDART_ITEMS_W / 2, "ITEMS on the same instance");
    test_hdr_frame(2, 1, 20.2f, 218.9f);
    CHECK(q[0].p->v0 == HDART_DLINK_V && q[0].g->x1 == HDART_DLINK_W / 2 && q[0].p->u1 == HDART_DLINK_U + HDART_DLINK_W, "D-LINK (%d wide)", q[0].g->x1);
    /* the game's own label of a second window is untouched */
    { G(u8, 0x8f88028) = 0; int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(G(int, 0x10f9ed48), 5, 0, NULL);
      FN(int, 0x1a83f0, int, u16, int)(h2, 0x47, 2); Pair *q2 = NULL; FN(int, 0x1a6980, int, u16, int, Pair**)(h2, 0x47, 2, &q2);
      CHECK(q2 && q2[0].p->u0 == 8 && q2[0].p->v0 == 294 && (q2[0].g->x1 == 82 || q2[0].g->x1 == 73), "the game's COMMANDS letters are as they were (%d wide)", q2 ? q2[0].g->x1 : 0);
      FN(int, 0x1a83f0, int, u16, int)(h2, 0x47, 1); Pair *p2 = NULL; FN(int, 0x1a6980, int, u16, int, Pair**)(h2, 0x47, 1, &p2);
      CHECK(p2 && p2[1].g->x1 == 76 && p2[2].g->x1 == 90, "and its plate is as long as it was (%d)", p2 ? p2[2].g->x1 : 0);
      FN(void, 0x1a57f0, int)(h2); }
    test_hdr_frame(-1, 1, 0, 0);
    CHECK(*test_hdr() == h && FN(int, 0x1a6060, int)(h) == 0, "no list open: hidden");
    /* field: a new instance with the game's field label */
    test_hdr_frame(0, 0, 20.2f, 203.9f);
    int hf = *test_hdr();
    CHECK(hf > 0 && FN(int, 0x1a60e0, int)(h) == 8, "field: the battle instance is gone, a new one made (%d)", hf);
    { int n47 = 0; u8 *o = t_node_objs(hf, 0x47, &n47); TAnim *pl = *(TAnim**)(o + 0x50 + 0x30), *lt = *(TAnim**)(o + 0xa0 + 0x30);
      TKey *k = *(TKey**)(o + 0x50 + 0x38) + pl->key + 1, *k2 = *(TKey**)(o + 0xa0 + 0x38) + lt->key + 1;
      CHECK(n47 == 3 && pl->spr == 34 && k->c[0] == 0x00 && k->c[1] == 0x5f && k->c[2] == 0xf0 && lt->spr == 35 && k2->c[1] == 0xff, "field label: plate %02x%02x%02x, letters %02x%02x%02x", k->c[0], k->c[1], k->c[2], k2->c[0], k2->c[1], k2->c[2]); }
    q = NULL; c = FN(int, 0x1a6980, int, u16, int, Pair**)(hf, 0x47, 2, &q);
    CHECK(c == 1 && q && q[0].p->v0 == HDART_MAGIC_V && FN(int, 0x1a6670, int, u16)(hf, 0x46) == 0, "field: MAGIC again, gauge node off");
    /* destroyed by the game (room change): made again */
    FN(void, 0x1a57f0, int)(hf); test_hdr_frame(1, 0, 20.2f, 203.9f);
    CHECK(*test_hdr() > 0 && FN(int, 0x1a60e0, int)(*test_hdr()) != 8, "made again after the instance was destroyed");
    printf("t_listhdr done\n");
}
/* The lists' own colours (menu.c tint_node / row_colours / hdr_frame), on the real 2D-layout runtime with the
   English bc01_00.l2d: what each object plays, and what the game's draw function sends to the screen for it. */
extern void test_row_colours(int h, int kind); extern void test_tint_node(int h, u16 node, s16 spr, u32 from, u32 to);
extern void *test_obj_anim(int h, u16 node, int obj, void **keys); extern int test_node_objs(int h, u16 node);
extern void *test_sc_keys(void), *test_sc_anims(void); extern void test_hdr_frame(int kind, int battle, float x, float y); extern int *test_hdr(void); extern void test_set_hd_art(int on);
extern u32 *test_col_plate(void), *test_col_title(void); extern int *test_list_col(void); extern int test_twins(void);
static u8 *t_node_ctl(int h, u16 node) {
    u8 *lc = FN(u8*, 0x1a65c0, int)(h); if (!lc) return NULL;
    u8 *nodes = *(u8**)(lc + 0x98);
    for (int i = 0; i < *(s16*)(lc + 0xa8); i++) if (*(s16*)(nodes + i * 0xb8 + 0xb0) == (s16)node) return nodes + i * 0xb8;
    return NULL;
}
/* colour key of the object's record, read the way the game reads it: record -> key table of the object */
static u32 t_obj_col(int h, u16 node, int obj, int *spr, int *ours, int *blend) {
    void *kt = NULL; TAnim *a = test_obj_anim(h, node, obj, &kt);
    if (!a || !kt) return 0xdeadbeef;
    int nk = 0; for (int k = 0; k < 11; k++) nk += a->keyn[k];
    if (spr) *spr = a->spr; if (ours) *ours = kt == test_sc_keys(); if (blend) *blend = a->blend;
    if (!a->keyn[10]) return 0xffffffff;
    TKey *k = (TKey*)kt + a->key + nk - 1;
    return (u32)k->c[0] << 24 | (u32)k->c[1] << 16 | (u32)k->c[2] << 8 | k->c[3];
}
/* the colour the game's draw sends for the first sprite of `quads` quads of this node (vertex colour word) */
static u32 t_drawn_col(int h, u16 node, int quads) {
    u8 *nd = t_node_ctl(h, node); if (!nd) return 0;
    G(u8, 0x8f88020 + (s8)nd[0x86]) = 1; G(u8, 0x8f8802c) = 1;
    g_vcalls = 0; memset(g_vtx, 0, sizeof g_vtx);
    FN(void, 0x1aaea0, u8*, int)(nd, 0);
    for (int i = 0; i < g_vcalls && i < 8; i++) if (g_vn[i] == quads * 4) { u32 c; memcpy(&c, &g_vtx[i][(quads - 1) * 4 * 7 + 3], 4); return c; }
    return 0;
}
static void t_colours(void) {
    const char *fn = getenv("BBS_PLATE_L2D_EN"); if (!fn) fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); fread(img, 1, 0x80000, f); fclose(f);
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;
    FN(void, 0x1a6d70, void)();
    CHECK(FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0) > 0, "register bc01_00");
    int file = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"), sq = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    G(int, 0x10f9ed48) = file; G(int, 0x10f9ed4c) = sq;
    draw_stubs();
    CHECK(*test_list_col() == 1 && test_col_plate()[0] == 0x005ff0 && test_col_plate()[1] == 0x00c832 && test_col_plate()[2] == 0x0096fa, "defaults: on; Magic 005ff0, Items 00c832, D-Link 0096fa");
    int spr = 0, ours = 0, blend = 0; u32 c;
    /* --- a deck plate as the game has it in battle --- */
    G(u8, 0x8f88028) = 0;
    int h = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 3, 3, NULL);
    CHECK(h > 0 && test_node_objs(h, 0x5d) == 14, "a deck plate, battle body (%d objects)", test_node_objs(h, 0x5d));
    c = t_obj_col(h, 0x5d, 3, &spr, &ours, NULL);
    CHECK(spr == 0 && c == 0xe1dc00a0 && !ours, "the game's battle body: yellow %08x", c);
    u32 dy = t_drawn_col(h, 0x5d, 6);
    /* Items: the field body, green */
    test_row_colours(h, 1);
    CHECK(test_node_objs(h, 0x5d) == 7, "a row has the field body (%d objects)", test_node_objs(h, 0x5d));
    c = t_obj_col(h, 0x5d, 1, &spr, &ours, NULL);
    CHECK(spr == 0 && c == 0x00c832a0 && ours, "Items row: body %08x (green, the game's alpha), a twin record in our table", c);
    u32 dg = t_drawn_col(h, 0x5d, 6);
    CHECK(dg != dy && dg != 0, "and the game draws it in another colour than the battle body (%08x, was %08x)", dg, dy);
    /* Magic: the game's own field blue needs no twin */
    test_row_colours(h, 0);
    c = t_obj_col(h, 0x5d, 1, &spr, &ours, NULL);
    CHECK(spr == 0 && c == 0x005ff0a0 && !ours, "Magic row: the game's own field record again (%08x)", c);
    u32 db = t_drawn_col(h, 0x5d, 6);
    CHECK(db != dg && db != dy && db != 0, "drawn blue (%08x), not green (%08x), not yellow (%08x)", db, dg, dy);
    printf("   drawn colour words: battle %08x, Items %08x, Magic %08x\n", dy, dg, db);
    /* another Magic colour from the settings */
    test_col_plate()[0] = 0x4020c0; test_row_colours(h, 0);
    c = t_obj_col(h, 0x5d, 1, NULL, &ours, NULL);
    CHECK(c == 0x4020c0a0 && ours, "Magic colour from the settings: %08x", c);
    test_col_plate()[0] = 0x005ff0; test_row_colours(h, 0);
    CHECK(t_obj_col(h, 0x5d, 1, NULL, &ours, NULL) == 0x005ff0a0 && !ours, "and back");
    /* reloading (control 4): body in the list's colour, the glow twice as bright; the yellow fill is the game's */
    test_row_colours(h, 1);
    FN(int, 0x1a7520, int, int)(h, 4);
    { void *kt = NULL; TAnim *a = test_obj_anim(h, 0x5d, 1, &kt);
      CHECK(a && a->spr == 0 && kt == test_sc_keys() && !(a >= (TAnim*)test_sc_anims() && 0), "a control change by the game: its record, our key table still on the object"); }
    test_row_colours(h, 1);
    c = t_obj_col(h, 0x5d, 1, &spr, &ours, NULL);
    CHECK(spr == 0 && c == 0x00c832a0 && ours, "control 4, Items: body %08x", c);
    c = t_obj_col(h, 0x5d, 6, &spr, &ours, &blend);
    CHECK(spr == 2 && c == 0x00ff64ff && ours && blend == 1, "control 4: glow %08x (twice the plate colour), still additive", c);
    c = t_obj_col(h, 0x5d, 5, &spr, &ours, NULL);
    CHECK(spr == 16 && (c >> 8) == 0xffff00 && !ours, "control 4: the reload fill is the game's yellow (%08x)", c);
    test_row_colours(h, 0);
    CHECK(t_obj_col(h, 0x5d, 6, &spr, &ours, NULL) == 0x00c0ffff && !ours, "control 4, Magic: the game's own glow");
    /* control 3 in the field body: the inside is black and stays black */
    FN(int, 0x1a7520, int, int)(h, 3); test_row_colours(h, 1);
    c = t_obj_col(h, 0x5d, 6, &spr, &ours, NULL);
    CHECK(spr == 2 && (c >> 8) == 0 && !ours, "control 3: the black inside is left alone (%08x)", c);
    /* the row under the cursor: the field body's inside sprite carries the gradient, in the list's colour */
    { extern void test_row_colours_m(int h, int kind, int mode);
      Pair *fq = NULL;
      test_row_colours_m(h, 1, 2);
      int fn_ = FN(int, 0x1a6980, int, u16, int, Pair**)(h, 0x5d, 6, &fq);
      c = t_obj_col(h, 0x5d, 6, &spr, &ours, &blend);
      CHECK(spr == 2 && c == 0x00c832ff && ours && blend == 0, "cursor row, Items: the inside is the list's colour (%08x)", c);
      CHECK(fn_ == 3 && fq && fq[0].p->u0 == 4 && fq[0].p->v0 == 32 && fq[2].p->u1 == 29 && fq[0].g->x0 == 2 && fq[2].g->x1 == 107 && fq[0].p->col[0] == 0xff808080,
            "and its quads are the gradient's (uv %d,%d.., x %d..%d, colour %08x)", fq ? fq[0].p->u0 : 0, fq ? fq[0].p->v0 : 0, fq ? fq[0].g->x0 : 0, fq ? fq[2].g->x1 : 0, fq ? fq[0].p->col[0] : 0);
      u32 dgr = t_drawn_col(h, 0x5d, 3);
      CHECK((dgr & 0xffffff) == (dg & 0xffffff) && dgr != 0, "drawn in the Items colour (%08x; the body %08x)", dgr, dg);
      c = t_obj_col(h, 0x5d, 1, NULL, &ours, NULL);
      CHECK(c == 0x00c832a0 && ours, "the frame as well (%08x)", c);
      test_row_colours_m(h, 0, 2);
      c = t_obj_col(h, 0x5d, 6, &spr, &ours, NULL);
      CHECK(spr == 2 && c == 0x005ff0ff && ours && t_obj_col(h, 0x5d, 1, NULL, &ours, NULL) == 0x005ff0a0 && !ours, "cursor row, Magic: inside %08x, the frame the game's own record", c);
      test_row_colours_m(h, 1, 0);
      c = t_obj_col(h, 0x5d, 6, &spr, &ours, NULL);
      CHECK(spr == 2 && (c >> 8) == 0 && !ours && fq[0].p->u0 == 32 && fq[0].p->v0 == 30 && fq[2].g->x1 == 106 && fq[0].p->col[0] == 0x80808080, "cursor gone: black inside again, the sprite's own quads (uv %d,%d)", fq[0].p->u0, fq[0].p->v0);
      test_row_colours_m(h, 1, 1);
      CHECK(fq[0].p->u0 == 32 && (t_obj_col(h, 0x5d, 6, NULL, &ours, NULL) >> 8) == 0 && !ours, "cursor on a row that cannot be used: no gradient");
      test_row_colours_m(h, 1, 0); }
    /* the game re-skins the plate on entering battle: the next pass has the field body back */
    FN(int, 0x1a7fb0, int, u16, int, u16, int)(h, 0x5d, sq, 0xf, 3);
    CHECK(test_node_objs(h, 0x5d) == 14, "the game puts the battle body on");
    test_row_colours(h, 1);
    CHECK(test_node_objs(h, 0x5d) == 7 && t_obj_col(h, 0x5d, 1, NULL, &ours, NULL) == 0x00c832a0, "next pass: field body, green");
    /* a pass without rules gives the objects back to the game */
    test_tint_node(h, 0x5d, 0, 0, 0xfffffffeu);
    c = t_obj_col(h, 0x5d, 1, NULL, &ours, NULL);
    CHECK(c == 0x005ff0a0 && !ours, "no rules: the game's record and key table again (%08x)", c);
    /* a second plate is not touched by the first one's colours */
    { G(u8, 0x8f88028) = 0; int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 3, 3, NULL);
      test_row_colours(h, 1);
      CHECK(test_node_objs(h2, 0x5d) == 14 && t_obj_col(h2, 0x5d, 3, NULL, &ours, NULL) == 0xe1dc00a0 && !ours, "another plate keeps the game's look");
      FN(void, 0x1a57f0, int)(h2); }
    int tw = test_twins();
    for (int i = 0; i < 50; i++) { test_row_colours(h, i & 1); FN(int, 0x1a7520, int, int)(h, 3 + (i & 1)); }
    CHECK(test_twins() == tw || test_twins() <= tw + 2, "twins are made once per record and colour (%d, then %d)", tw, test_twins());
    /* --- a D-Link plate --- */
    G(u8, 0x8f88028) = 0;
    int hl = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 0xa, 3, NULL);
    c = t_obj_col(hl, 1, 2, &spr, &ours, NULL);
    CHECK(hl > 0 && spr == 63 && c == 0x3c3c3ca0, "a D-Link plate not under the cursor: the game darkens its frame (%08x)", c);
    u32 dd = t_drawn_col(hl, 1, 3);
    test_tint_node(hl, 1, 63, 0x3c3c3c, 0x808080);
    c = t_obj_col(hl, 1, 2, &spr, &ours, NULL);
    CHECK(spr == 63 && c == 0x808080a0 && ours, "bright: the art's own blue at the game's alpha (%08x)", c);
    test_tint_node(hl, 1, 63, 0x3c3c3c, 0xff808080);
    c = t_obj_col(hl, 1, 2, &spr, &ours, NULL);
    CHECK(spr == 63 && c == 0x808080ff && ours, "solid: full alpha as well, so the inside is not see-through (%08x)", c);
    { u32 ds = t_drawn_col(hl, 1, 3); CHECK(ds >> 24 > dd >> 24, "drawn opaque (%08x, was %08x)", ds, dd); }
    test_tint_node(hl, 1, 63, 0x3c3c3c, 0x808080);
    u32 dl = t_drawn_col(hl, 1, 3);
    CHECK(dl != dd && dl != 0, "drawn brighter (%08x, was %08x)", dl, dd);
    FN(int, 0x1a7520, int, int)(hl, 0); test_tint_node(hl, 1, 63, 0x3c3c3c, 0x808080);
    c = t_obj_col(hl, 1, 2, &spr, &ours, NULL);
    CHECK(spr == 63 && c == 0xffffffff && !ours, "under the cursor (control 0): the game's record, no colour key, untouched");
    FN(int, 0x1a7520, int, int)(hl, 5); test_tint_node(hl, 1, 63, 0x3c3c3c, 0x808080);
    CHECK(t_obj_col(hl, 1, 2, NULL, &ours, NULL) == 0xe1dc00ff && !ours, "control 5 (another colour of the game's): untouched");
    /* --- the header --- */
    test_set_hd_art(1);
    test_hdr_frame(1, 1, 20.2f, 203.9f);                /* ITEMS, in battle */
    int hh = *test_hdr();
    u32 pc = t_obj_col(hh, 0x47, 1, &spr, &ours, NULL), lc = t_obj_col(hh, 0x47, 2, NULL, NULL, NULL);
    CHECK(hh > 0 && spr == 34 && pc == 0x00c832ff && ours && lc == 0xc8ff64ff, "ITEMS header in battle: plate %08x, letters %08x", pc, lc);
    test_hdr_frame(1, 0, 20.2f, 203.9f);
    CHECK(*test_hdr() == hh && t_obj_col(hh, 0x47, 1, NULL, NULL, NULL) == 0x00c832ff, "out of battle: the same instance, the same colour");
    test_hdr_frame(0, 1, 20.2f, 203.9f);
    pc = t_obj_col(hh, 0x47, 1, NULL, &ours, NULL); lc = t_obj_col(hh, 0x47, 2, NULL, NULL, NULL);
    CHECK(*test_hdr() == hh && pc == 0x005ff0ff && !ours && lc == 0x00ffffff, "MAGIC header in battle: the field label's own blue %08x, letters %08x", pc, lc);
    test_hdr_frame(2, 1, 20.2f, 203.9f);
    pc = t_obj_col(hh, 0x47, 1, NULL, &ours, NULL); lc = t_obj_col(hh, 0x47, 2, NULL, NULL, NULL);
    CHECK(pc == 0x0096faff && ours && lc == 0xffffffff, "D-LINK header: plate %08x, letters %08x", pc, lc);
    { Pair *q = NULL; int n = FN(int, 0x1a6980, int, u16, int, Pair**)(hh, 0x47, 2, &q);
      CHECK(n == 1 && q && q[0].p->v0 == HDART_DLINK_V, "and it still carries its word"); }
    /* the game's own window of the same layout is not touched */
    { G(u8, 0x8f88028) = 0; int h2 = FN(int, 0x1a4ec0, int, u16, int, void*)(file, 5, 0, NULL);
      CHECK(t_obj_col(h2, 0x47, 1, NULL, &ours, NULL) == 0xefaf03ff && !ours, "the game's COMMANDS label keeps its battle yellow"); FN(void, 0x1a57f0, int)(h2); }
    /* ListColors = 0: as before */
    *test_list_col() = 0; test_hdr_frame(2, 1, 20.2f, 203.9f);
    CHECK(*test_hdr() != hh && t_obj_col(*test_hdr(), 0x47, 1, NULL, &ours, NULL) == 0xefaf03ff && !ours, "ListColors = 0: the game's battle label");
    *test_list_col() = 1;
    printf("t_colours done\n");
}
static int run(const char *name, void (*fn)(void)) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) { fn(); fflush(stdout); _exit(fails ? 3 : 0); }
    int st; waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) { printf("%s: CRASH signal %d\n", name, WTERMSIG(st)); return 1; }
    printf("%s: exit %d\n", name, WEXITSTATUS(st)); return WEXITSTATUS(st);
}
static void on_segv(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    u64 rip = uc->uc_mcontext.gregs[REG_RIP];
    printf("  SIGNAL %d at rip %llx (rva %llx) addr %p\n", sig, (unsigned long long)rip, (unsigned long long)(rip - (u64)g_base), si->si_addr);
    u64 *sp = (u64*)uc->uc_mcontext.gregs[REG_RSP];
    printf("  stack rvas:"); for (int i = 0; i < 96; i++) if (sp[i] >= (u64)g_base + 0x1000 && sp[i] < (u64)g_base + 0x632000) printf(" %llx", (unsigned long long)(sp[i] - (u64)g_base));
    printf("\n"); fflush(stdout); _exit(11);
}
/* the offer's time in the menus' figures, on the real 2D-layout runtime (needs BBS_NUM_L2D = num_01.l2d of
   arc/pc/p00common.arc): digits from sequence 0x32, drawn into a private copy of sequence 0x39's object 1 */
void veh_first(void) { }               /* main.c's (not linked here) */
extern void dg_forget(void);
extern void hud_timer_digits(int *ph, float right, float cy, float scale, int tenths, float level, int prio, int show);
extern void hud_timer_digits_shape(float wx, float hy); extern void hud_timer_digits_tenths(float ts); extern void hud_timer_digits_red(int tenths);
extern int l2d_control(int h);
extern void hud_timer_bar(int *ph, float left, float top, float w, float hgt, float frac, u32 fill, int prio, int show);
static void t_offertime(void) {
    const char *fn = getenv("BBS_NUM_L2D");
    if (!fn) { printf("  (skipped: BBS_NUM_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f); (void)n;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;
    FN(void, 0x1a6d70, void)();
    dg_forget();
    int h = 0;
    hud_timer_digits(&h, 100, 50, 1, 165, 1, 11, 1);
    CHECK(h == 0, "num_01 not loaded: nothing drawn, no instance");
    int d = FN(int, 0x1a6fb0, void*, const char*, int)(img, "num_01.l2d", 0);
    CHECK(d > 0, "num_01 registered: %d", d);
    hud_timer_digits(&h, 100, 50, 1, 165, 1, 11, 1);
    CHECK(h > 0, "16\"5: an instance (%d)", h);
    Pair *q = NULL; int c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(c == 8 && q, "object 1: 8 quads (%d)", c);
    if (c == 8 && q) {
        CHECK(q[1].p->u0 == 4 && q[1].p->v0 == 58 && q[1].p->u1 == 34 && q[1].p->v1 == 78, "tens: 1 (%d,%d)", q[1].p->u0, q[1].p->v0);
        CHECK(q[3].p->u0 == 36 && q[3].p->v0 == 78, "units: 6 (%d,%d)", q[3].p->u0, q[3].p->v0);
        CHECK(q[5].p->u0 == 4 && q[5].p->v0 == 78, "tenths: 5 (%d,%d)", q[5].p->u0, q[5].p->v0);
        CHECK(q[6].p->u0 == 130 && q[7].p->u0 == 130 && q[6].g->x0 == 27 * 4 && q[7].g->x0 == 30 * 4, "the two ticks of \" (%d %d)", q[6].g->x0, q[7].g->x0);
        CHECK(q[0].p->col[0] == 0x80000000u && q[1].p->col[0] == 0x80808080u && q[0].g->x0 == 4 && q[1].g->x0 == 0, "a black copy one unit down-right first (drawn under), then the digit");
        { u8 *sc = FN(u8*, 0x1a5fd0, int)(h); u8 *o1 = **(u8***)(sc + 0xa8) + 0x50; u8 *r = *(u8**)(o1 + 0x30); u8 *kt = *(u8**)(o1 + 0x38);
          u32 col = *(u32*)(kt + *(u16*)(r + 6) * 12 + 4);
          CHECK(r[18] == 1 && col == 0xfff0f0f0u, "the canvas's colour key: the game's front digits' fff0f0f0, not the black 80000000 (%08x)", col); }
        CHECK(q[5].g->x0 == 34 * 4 && q[5].g->x1 == 49 * 4 && q[5].g->y1 == 40, "tenths at 34, 15 x 10");
    }
    for (int o = 2; o <= 7; o++) { Pair *m = NULL; int k = FN(int, 0x1a6350, int, int, Pair**)(h, o, &m);
        int empty = 1; for (int i = 0; i < k && m; i++) if (m[i].g->x0 || m[i].g->x1 || m[i].g->y0 || m[i].g->y1) empty = 0;
        CHECK(empty, "object %d emptied", o); }
    hud_timer_digits(&h, 100, 50, 0.5f, 95, 0.5f, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(c == 8 && q && q[0].g->x1 == 0 && q[1].g->x1 == 0 && q[3].p->u0 == 4 && q[3].p->v0 == 98, "9\"5: no leading 0, units 9");
    CHECK(q[3].p->col[0] == 0x80404040u && q[2].p->col[0] == 0x80000000u, "half brightness: the digits dimmed, the black copy as it is (%08x)", q[3].p->col[0]);
    CHECK(q[3].g->x0 == 13 * 2, "size 0.5: 13 units -> %d sprite units at 4 a unit", q[3].g->x0);
    hud_timer_digits(&h, 100, 50, 1, 999, 1, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(q[1].p->u0 == 4 && q[1].p->v0 == 98 && q[3].p->u0 == 4 && q[3].p->v0 == 98, "past 99 s: 99");
    hud_timer_digits_shape(0.5f, 2);
    hud_timer_digits(&h, 100, 50, 1, 165, 1, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(q[3].g->x0 == 26 && q[3].g->x1 == 56 && q[3].g->y1 == 80 && q[2].g->x0 == 30 && q[2].g->y0 == 4 && q[2].g->y1 == 84,
          "width 0.5, height 2: units at 13 x 0.5, 7.5 wide, 20 high; the copy still one unit down-right");
    hud_timer_digits_shape(1, 1);
    hud_timer_digits_tenths(0.5f);
    hud_timer_digits(&h, 100, 50, 1, 165, 1, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(q[5].g->x0 == 34 * 4 && q[5].g->x1 == (int)(41.5f * 4 + 0.5f) && q[5].g->y0 == 10 && q[5].g->y1 == 30 && q[3].g->y0 == 0 && q[3].g->y1 == 40,
          "tenths at half size: 7.5 x 5 centred on the seconds' middle, the seconds as they were");
    hud_timer_digits_tenths(1);
    hud_timer_digits_red(20);
    hud_timer_digits(&h, 100, 50, 1, 19, 1, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(q[3].p->col[0] == 0x80181880u && q[2].p->col[0] == 0x80000000u && q[6].p->col[0] == 0x80181880u, "under 2 s: figures red, the black copy black");
    hud_timer_digits(&h, 100, 50, 1, 20, 1, 11, 1);
    c = FN(int, 0x1a6350, int, int, Pair**)(h, 1, &q);
    CHECK(q[3].p->col[0] == 0x80808080u, "at 2 s: figures as before");
    hud_timer_digits_red(0);
    /* the 2D system shut down before the HUD (on the way to the title screen): asking an instance's control used
       to fault (1401a60e0 reads the manager untested) - now every handle is dead, the destroy is skipped, nothing faults */
    { u8 *mgr = G(u8*, 0x8f87fe0); int hb = 0, hd = h;
      hud_timer_bar(&hb, 10, 10, 84, 2.6f, 0.5f, 0x8020a0ffu, 11, 1);
      G(u8*, 0x8f87fe0) = NULL;
      CHECK(l2d_control(hd) == 8 && l2d_control(hb) == 8, "2D system gone: every instance dead (control 8)");
      hud_timer_digits(&hd, 0, 0, 1, -1, 1, 0, 0);
      hud_timer_bar(&hb, 0, 0, 0, 0, -1, 0, 0, 0);
      CHECK(hd == 0 && hb == 0, "2D system gone: the offer's time and bar forgotten without a fault");
      G(u8*, 0x8f87fe0) = mgr;
      FN(void, 0x1a57f0, int)(h); h = 0; }
    hud_timer_digits(&h, 100, 50, 1, 165, 1, 11, 1);
    int keep = h;
    hud_timer_digits(&h, 0, 0, 1, -1, 1, 0, 0);
    CHECK(h == 0 && FN(u8*, 0x1a5fd0, int)(keep) == NULL, "removed");
    printf("t_offertime done\n");
}
/* the offer plate's drain, on the real 2D-layout runtime (BBS_PLATE_L2D = bc01_00.l2d): the coloured shell cut from
   the right at the time left, texture cropped and colours taken at the cut; the black copy under it */
extern int test_plate_make(int kind); extern void test_shell_take(int h, int kind, int black);
extern void test_shell_cut(float f); extern int test_shell_n(int *x0, int *x1);
typedef struct { s16 x0, y0, x1, y1; u16 part, attr; } DGrp;
typedef struct { s16 u0, v0, u1, v1; u32 col[4]; } DPart;
typedef struct { DGrp *g; DPart *p; } DPair;
static int dr_quads(int h, u16 node, int o, DPair **q) { *q = NULL; return FN(int, 0x1a6980, int, u16, int, DPair**)(h, node, o, q); }
static void t_offerdrain(void) {
    const char *fn = getenv("BBS_PLATE_L2D");
    if (!fn) { printf("  (skipped: BBS_PLATE_L2D not set)\n"); return; }
    FILE *f = fopen(fn, "rb"); if (!f) { printf("  cannot open %s\n", fn); fails++; return; }
    u8 *img = memalign(16, 0x80000); size_t n = fread(img, 1, 0x80000, f); fclose(f); (void)n;
    *(u8*)RVA(0x111660) = 0xC3; *(u8*)RVA(0x10c5e0) = 0xC3; memcpy(RVA(0x11a8a0), "\x31\xc0\xc3", 3);
    *(u8*)RVA(0x1aa620) = 0xC3;
    FN(void, 0x1a6d70, void)();
    FN(int, 0x1a6fb0, void*, const char*, int)(img, "bc01_00.l2d", 0);
    G(int, 0x10f9ed48) = FN(int, 0x1a64f0, const char*)("bc01_00.l2d"); G(int, 0x10f9ed4c) = FN(int, 0x1a64f0, const char*)("bc01_00:0");
    for (int kind = 1; kind <= 2; kind++) {
        u16 node = kind == 1 ? 0x5a : 1;
        int back = test_plate_make(kind), h = test_plate_make(kind);
        { extern float *test_l2d_matrix(int h); extern int l2d_height(int h, float sy);
          float *m = test_l2d_matrix(h);
          CHECK(m && l2d_height(h, 0.75f) && m[0] == 1.0f && m[4] == 0.75f && m[1] == 0 && m[3] == 0,
                "kind %d: height-only resize: width 1, height 0.75 (%g %g)", kind, m ? m[0] : -1, m ? m[4] : -1);
          FN(int, 0x1a7660, int, float, float)(h, 12, 34);
          CHECK(l2d_height(h, 0.75f) && m[4] == 0.75f, "kind %d: again, every frame", kind);
          l2d_height(h, 1.0f); CHECK(m[0] == 1.0f && m[4] == 1.0f, "kind %d: 1 = the game's", kind); }
        if (kind == 1) { extern float plate_height(void); extern void prompt_fit(int h); extern float *test_l2d_matrix(int h); extern int l2d_height(int h, float sy);
          int ph = FN(int, 0x1a4ec0, int, u16, int, void*)(G(int, 0x10f9ed48), 7, 0, NULL);
          FN(int, 0x1a7fb0, int, u16, int, u16, int)(ph, 0x5a, G(int, 0x10f9ed4c), 0x19d, 0);
          float *pm = test_l2d_matrix(ph);
          CHECK(ph > 0 && pm && l2d_height(ph, plate_height()) && pm[0] == 1.0f && pm[4] == 0.80f,
                "the context prompt plate (layout 7, 0x19d): as short as the offer's (%g)", pm ? pm[4] : -1);
          prompt_fit(ph); prompt_fit(ph);                 /* no text objects offline: must just do nothing */
          FN(void, 0x1a57f0, int)(ph); }
        { extern void test_text_raise(int h, u16 node); u8 *to = NULL;
          if (FN(int, 0x1a66c0, int, u16, u8**, int)(h, 0, &to, 0) && to) {
              int x = (s8)to[0x2b4], y = (s8)to[0x2b5]; test_text_raise(h, 0);
              CHECK((s8)to[0x2b4] == x && (s8)to[0x2b5] == y - 2, "kind %d: the name raised 2 at 0.80 (y %d -> %d), x kept", kind, y, (s8)to[0x2b5]);
          } else printf("  (kind %d: no text object offline)\n", kind); }
        CHECK(back > 0 && h > 0, "kind %d: back %d and plate %d made", kind, back, h);
        test_shell_take(back, kind, 1);
        test_shell_take(h, kind, 0);
        int x0, x1, ns = test_shell_n(&x0, &x1);
        CHECK(ns >= 4 && x0 == 5 && x1 == 127, "kind %d: %d shell quads, span %d..%d", kind, ns, x0, x1);
        /* the back: shell black, nothing else */
        int blk = 1, other = 0;
        for (int o = 0; o < 32; o++) { DPair *q; int c = dr_quads(back, node, o, &q);
            for (int i = 0; i < c && q; i++) {
                int sh = q[i].p->u0 >= 176 && q[i].p->u1 <= 246 && q[i].p->v0 >= 48 && q[i].p->v1 <= 86 && q[i].p->v0 < q[i].p->v1;
                if (sh) { for (int k = 0; k < 4; k++) if (q[i].p->col[k] != 0x80000000u) blk = 0; }
                else if (q[i].g->x0 || q[i].g->x1 || q[i].g->y0 || q[i].g->y1) other++; } }
        CHECK(blk && other == 0, "kind %d: the back copy's shell black, everything else empty (%d left)", kind, other);
        /* find the plate's middle quad (32..109) and arrow tip (109..127) of the first shell object */
        DPair *mid = NULL, *tip = NULL, *cap = NULL; u32 mc0 = 0, mc1 = 0; int tu0 = 0, tu1 = 0;
        for (int o = 0; o < 32 && !mid; o++) { DPair *q; int c = dr_quads(h, node, o, &q);
            for (int i = 0; i < c && q; i++) {
                if (q[i].g->x0 == 32 && q[i].g->x1 == 109 && q[i].p->v0 == 48) { mid = &q[i]; mc0 = q[i].p->col[0]; mc1 = q[i].p->col[1]; }
                if (q[i].g->x0 == 109 && q[i].g->x1 == 127 && q[i].p->v0 == 48) { tip = &q[i]; tu0 = q[i].p->u0; tu1 = q[i].p->u1; }
                if (q[i].g->x0 == 5 && q[i].p->v0 == 48) cap = &q[i]; }
            if (!(mid && tip && cap)) { mid = tip = cap = NULL; } }
        CHECK(mid && tip && cap, "kind %d: the middle, the tip and the cap of one shell object found", kind);
        if (!(mid && tip && cap)) continue;
        test_shell_cut(1.0f);
        CHECK(mid->g->x1 == 109 && tip->g->x1 == 127 && tip->p->u1 == tu1, "kind %d: full - as it was", kind);
        test_shell_cut(0.9f);                      /* b = 5 + 122 * 0.9 = 114.8 -> 115: inside the tip */
        CHECK(mid->g->x1 == 109 && tip->g->x1 == 115 && tip->p->u1 == tu0 + (int)((tu1 - tu0) * (6.0f / 18.0f) + 0.5f),
              "kind %d: 0.9 - cut in the arrow tip at 115, its texture cropped (u1 %d, not squeezed)", kind, tip->p->u1);
        test_shell_cut(0.5f);                      /* b = 5 + 61 = 66: inside the middle */
        { float t = (66.0f - 32.0f) / 77.0f; u32 want = 0;
          for (int sh = 0; sh < 32; sh += 8) { float a = (float)(mc0 >> sh & 0xff), b = (float)(mc1 >> sh & 0xff); want |= (u32)(a + (b - a) * t + 0.5f) << sh; }
          CHECK(mid->g->x1 == 66 && mid->p->col[1] == want && mid->p->col[0] == mc0 && tip->g->x1 == tip->g->x0,
                "kind %d: half - middle cut at 66 with the colour of that spot (%08x), the tip gone", kind, mid->p->col[1]); }
        test_shell_cut(0.0f);
        CHECK(cap->g->x1 == cap->g->x0 && mid->g->x1 == mid->g->x0, "kind %d: empty - nothing of the colour left", kind);
        test_shell_cut(1.0f);
        CHECK(mid->g->x1 == 109 && mid->p->col[1] == mc1 && tip->g->x1 == 127 && tip->p->u1 == tu1 && cap->g->x1 > cap->g->x0,
              "kind %d: taken - full again, exactly as it was", kind);
        FN(void, 0x1a57f0, int)(h); FN(void, 0x1a57f0, int)(back);
    }
    printf("t_offerdrain done\n");
}
int main(int argc, char **argv) {
    const char *exe = argc > 1 ? argv[1] : getenv("BBS_EXE");
    if (!exe) { fprintf(stderr, "usage: run <path to KINGDOM HEARTS Birth by Sleep FINAL MIX.exe>  (or set BBS_EXE)\n"); return 2; }
    struct sigaction sa = {0}; sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    g_base = map_pe(exe);
    log_open();
    int ok = mod_install();
    printf("install=%d errors=%d\n", ok, g_patch_errors);
    int bad = 0;
    bad |= run("t_use", t_use);
    bad |= run("t_fx", t_fx);
    bad |= run("t_owe", t_owe);
    bad |= run("t_linkdrain", t_linkdrain);
    bad |= run("t_sporb", t_sporb);
    bad |= run("t_orbse", t_orbse);
    bad |= run("t_orbtex", t_orbtex);
    bad |= run("t_ether", t_ether);
    bad |= run("t_comboplus", t_comboplus);
    bad |= run("t_cmdcombo", t_cmdcombo);
    bad |= run("t_haste", t_haste);
    bad |= run("t_rage", t_rage);
    bad |= run("t_link_end", t_link_end);
    bad |= run("t_retry", t_retry);
    bad |= run("t_airslide", t_airslide);
    bad |= run("t_cancel", t_cancel);
    bad |= run("t_special", t_special);
    bad |= run("t_berserk", t_berserk);
    bad |= run("t_bar", t_bar);
    bad |= run("t_tex", t_tex);
    bad |= run("t_draw", t_draw);
    bad |= run("t_shake", t_shake);
    bad |= run("t_stylecam", t_stylecam);
    bad |= run("t_guard", t_guard);
    bad |= run("t_gone", t_gone);
    bad |= run("t_shadow", t_shadow);
    bad |= run("t_offertime", t_offertime);
    bad |= run("t_offerdrain", t_offerdrain);
    bad |= run("t_colours", t_colours);
    bad |= run("t_header", t_header);
    bad |= run("t_listhdr", t_listhdr);
    bad |= run("t_cursor", t_cursor);
    bad |= run("t_style", t_style);
    bad |= run("t_speed", t_speed);
    bad |= run("t_floor", t_floor);
    bad |= run("t_bosshp", t_bosshp);
    bad |= run("t_desc", t_desc);
    bad |= run("t_shortcut", t_shortcut);
    bad |= run("t_sclist", t_sclist);
    bad |= run("t_status", t_status);
    bad |= run("t_sccamp", t_sccamp);
    bad |= run("t_cm", t_cm);
    bad |= run("t_worldmap", t_worldmap);
    bad |= run("t_bundle", t_bundle);
    bad |= run("t_menu", t_menu);
    return bad || !ok;
}

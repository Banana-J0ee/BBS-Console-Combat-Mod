/* Command Styles as an offer instead of an automatic change.

   The game (cmd update 2363d0, style logic) decides at a full command gauge:
       2368e9  cmp eax,2 / jge 236a82            level 2 already: finisher
       2368f2  cmp word [rbx+0x190],bp(0x151)    next-style candidate
       2368f9  je 236a82                         none: finisher becomes available
       2368ff  ...                               else the style change starts at once
   rbx = cmd, eax = style level, ecx = cmd+0x64.  The hook sits on the compare at 2368f2.  With a candidate it holds
   the game at this point - jump to 236b49, the end of the style logic, with the "gauge full" flag (+0x64 bit 0x100)
   left set, which also stops the gauge from decaying - and shows a prompt with a timer:
     - the style button (the game's old deck-command button, pad test 272c20) -> fall through: the game's own change
     - timer out -> 236a82: the finisher becomes available, exactly as when there is no candidate
   Sections where the game forces a style (+0x64 bit 0x40000) are left as they are.

   Finishers get the same treatment.  When the game makes the finisher available (cmd+0x60 bit 0x20000; plate +0x1d0)
   it turns the Attack row into the finisher: 233f70 fires it on the confirm button [234115], and the Attack section
   of the update is skipped [236d91 test / 236d98 jne].  Here:
     - 236d98 is removed and the Attack plates are taken out of their "covered" state, so Attack keeps working
     - the confirm test at 234115 becomes the style button's test, so that button fires the finisher
     - the call to 233f70 at 236d67 runs a timer first; when it is out the finisher is dropped by letting the game's
       own "the finisher is over" branch of 233f70 run (flag 0x4000 set, 0x8000 clear).  That branch has two ends:
       with cmd+0x64 bit 0x20 ("revert after a finisher", set for good in the constructor) and no D-Link it goes
       back to the normal style and an empty gauge [2371d0(cmd, 0), 237f20(cmd, 4)]; without the bit it keeps the
       style level and puts the gauge at the bottom of that level [2371d0(cmd, level)], which is what the game
       does for a D-Link's finisher.  A finisher that was only offered and not taken must not cost the style the
       player is in, so in a style (level 1 or 2) the bit is taken away for that one call: the style stays, the
       gauge is where it was when the style began.  In the normal style nothing changes: the gauge empties.

   The prompt is an instance of the plate layout (bc01_00 layout 7) with the style plate's look (seq 0x197 on node
   0x5a: control 0 steady, 4 the "used" flash), the style's name (node 0) and the style button's icon (the text of
   node 0x5a: character code f5 'g'); under it a small bar that runs down.  A finisher offer uses the finisher plate's
   layout instead (layout 9, main node 1, steady in control 0). */
#include "core.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "steals_gen.h"
#include "mod.h"

extern char g_ini[MAX_PATH + 32];
extern int g_debug;

#define L2D_CreateLayout(file, id, ctl)   FN(int, 0x1a4ec0, int, u16, int, void*)(file, id, ctl, NULL)
#define L2D_Destroy(h)                    FN(void, 0x1a57f0, int)(h)
#define L2D_Show(h, on)                   FN(int, 0x1a5b30, int, int)(h, on)
#define L2D_GetControl(h)                 l2d_control(h)                     /* 8 = dead handle (guard.c: safe with the 2D system gone) */
#define L2D_SetControl(h, c)              FN(int, 0x1a7520, int, int)(h, c)
#define L2D_SetPos(h, x, y)               FN(int, 0x1a7660, int, float, float)(h, x, y)
#define L2D_SetPriority(h, p)             FN(int, 0x1a7600, int, s16, int)(h, p, 0)
#define L2D_SetNodeText(h, n, s)          FN(int, 0x1a8330, int, u16, const char*, int, void*)(h, n, s, 0, NULL)
#define L2D_ReplaceNodeSeq(h, n, sq, id, c) FN(int, 0x1a7fb0, int, u16, int, u16, int)(h, n, sq, id, c)
#define L2D_SetColor(h, c)                FN(int, 0x1a73f0, int, u32, int)(h, c, 0)
#define L2D_SetNodeColor(h, n, c)         FN(int, 0x1a7c30, int, u16, u32, int)(h, n, c, 1)
#define L2D_ShowNode(h, n, on)            FN(int, 0x1a5b80, int, u16, int)(h, n, on)

/* draw priority of the offer and its timer bar: under the Magic / Items / D-Link lists and their headers (12, the row
   under the cursor 13), which can grow tall enough to reach it, and over the command menu (5 / 7) */
#define OFFER_PRIO 11
static int   c_on = 1;
static float c_seconds = 6.0f;          /* how long the offer stands */
static int   c_keep = 1;                /* an offer that runs out leaves the player in the style he is in */
static int   c_air_change = 1;          /* a Command Style starts in the air too, instead of after falling to the ground */
static float c_plate_h = 0.80f;         /* the offer plate's height (1 = the game's), width kept: l2d_height */
static float c_name_x = 1;              /* units the name (not the button picture) moves right */
static float c_text_y = -1;             /* units more (or less) the plate's texts are raised beyond the height's own */
static int   c_time = 1;                /* the time left in the menus' figures (16"0) at the plate's right end */
static float c_time_w = 0.684f, c_time_h = 1.55f, c_time_t = 0.665f, c_time_red = 2;   /* c_time_red: seconds left when the figures turn red */   /* c_time_t: the tenths smaller */  /* ... narrower and taller than the menus' shape */
static float c_time_x = 107, c_time_y = 8.5f, c_time_scale = 0.6f;   /* ... its right end and middle, from the plate's
                                                                        place; its size (1 = the menus') */

/* The Command Style timer (2026-12-16): a style lasts StyleTime seconds, restarted by every new style (cmd+0x188 the
   style, +0x1a8 its level), paused while a finisher plays (player state 0x14) and in the game's pause (its frame time
   cmd+0x20 is 0 there); forced styles (cmd+0x60 0x40000) and D-Links (+0x64 0x80) left alone.  Out: the game's own
   end of a style, 140232c10 (what the update runs when the gauge empties in a style, 2367ef): an available finisher
   dropped (206400), level 0 (2371d0), no candidate (1ce5b0 0x151), back to the normal style (237f20(cmd, 4)), the
   counters and the "full" flag cleared - from the command update (menu.c cmd_update_hook, before the game's update),
   where the game runs it.  Our offers go with it.  The bar: hud_timer_bar (the old offer bar) in the gap between the
   gauge window and the Attack row. */
static float c_style_time = 17.5f;        /* seconds; 0 = no timer */
static float c_sbar_x = 17.0f, c_sbar_y = 196.75f, c_sbar_w = 84, c_sbar_h = 2.6f;   /* the bar: left, top, size */
static u32   c_sbar_col = 0x8020a0ff;   /* its fill (the old offer bar's orange) */
static int   g_st_on;                   /* a style is being timed */
static u16   g_st_id;                   /* ... the style it times (cmd+0x188 as last taken) */
static int   g_st_lv;                   /* ... and its level */
static float g_st_wait;                 /* ticks a level change has waited for its style to be recorded */
static float g_st_left;                 /* ticks left */
static int   g_sbar;                    /* the bar's instance */
static int   g_active;                  /* an offer is up */
static u8   *g_cmd;                     /* ... on this command object */
static float g_left, g_total;           /* ticks (60 per second) */
static int   g_cand;                    /* the style offered (command id) */
static float g_item_age = 1e6f;         /* ticks since the player was last in the item state (0x12) */
#define ITEM_WINDOW 60.0f               /* ... a style change within this is the item's */
static float g_flash;                   /* ticks left of the "accepted" flash */
static int   g_plate, g_plate_cand, g_plate_kind, g_back;   /* g_back: the black copy under the plate */
static int   g_plate_dim;               /* the plate that was darkened last frame (put back once when that ends) */
static int   g_time;                    /* the figures (mp.c hud_timer_digits) */
static int   g_fin;                     /* a finisher offer is up */
static u8   *g_fin_cmd;
static float g_fin_left, g_fin_total;

static float ini_f(const char *key, float def) {
    char b[64], d[64]; snprintf(d, sizeof d, "%g", def);
    GetPrivateProfileStringA("Style", key, d, b, sizeof b, g_ini);
    return (float)atof(b);
}

int style_prompt_active(void) { return g_active || g_fin; }

/* the command update, before the game's: count the style down, end it when out */
void style_timer_tick(u8 *cmd) {
    if (!c_on || c_style_time <= 0 || !cmd) { g_st_on = 0; return; }
    int lv = *(int*)(cmd + 0x1a8);
    u32 f60 = *(u32*)(cmd + 0x60), f64 = *(u32*)(cmd + 0x64);
    u16 id = *(u16*)(cmd + 0x188);
    float dt = *(float*)(cmd + 0x20);
    if (!(dt >= 0) || dt > 6) dt = 1;
    if (lv <= 0) { g_st_on = 0; g_st_id = id; g_st_lv = 0; g_st_wait = 0; return; }          /* no style */
    /* Forced styles (+0x64 0x40000, as in style_decide) and linked D-Links (+0x64 0x80) are not timed.  (+0x60
       0x40000 is no use: the log has it for a moment during some commands in a normal style, ids 101 and 10a.)
       A style that comes in while one is set is recorded, so it is never timed; one set for a moment during a timed
       style pauses it - the style and its level stay recorded, so nothing restarts afterwards. */
    int skip = (f64 & 0x40000) || (f64 & 0x80);
    (void)f60;
    /* A change takes two steps (seen in the log): the level goes up when the style is accepted, the new style
       (+0x188) is recorded ~1.1 s later, when the change has played.  The timer starts at the second: the style
       is in.  A level change whose style stays the same 3 s (none seen) starts it anyway. */
    if (id != g_st_id || (lv != g_st_lv && (g_st_wait += dt) > 180)) {
        g_st_id = id; g_st_lv = lv; g_st_wait = 0;
        if (skip) { g_st_on = 0; if (g_debug) LOG("style: style %x level %d is forced or linked - not timed", id, lv); return; }
        g_st_on = 1; g_st_left = c_style_time * 60.0f;
        if (g_debug) LOG("style: timer starts, style %x level %d, %.0f s", id, lv, c_style_time);
    } else if (lv != g_st_lv) { g_st_on = 0; return; }           /* the change is playing: no timer, no bar */
    else g_st_wait = 0;
    if (!g_st_on || skip) return;
    /* A finisher plays out: paused while the player is in state 0x14 (the log: only the finisher, from "fired" to its
       end, both parts; style attacks are 0x10, items 0x12).  cmd+0x60 0xc000 is no use: set in combos too. */
    { u8 *m = G(u8*, 0x10f9ee40), *pl = m ? *(u8**)(m + 0x118) : NULL;
      if (pl && *(u16*)(pl + 0x304) == 0x14) return; }
    /* ... and from the moment it is fired (+0x60 0x20000 available with 0x4000 fired, as finisher_hook reads them):
       the player only goes into state 0x14 a frame or two later.  Ended in between (reported on 1.13: a finisher
       mashed as the timer ran out), 232c10 cleared "available" and the game's end of the finisher (233f70, which
       starts by testing it) never ran: "fired" stayed set, and attacks, the command menu and Slide were dead until
       the room changed (reproduced 2026-12-24 by ending the style the frame the finisher was fired).  The finisher
       ends the style itself, as in the game. */
    if ((f60 & 0x24000) == 0x24000) return;
    g_st_left -= dt;
    if (g_st_left > 0) return;
    LOG("style: time out, style %x level %d ends", id, lv);
    g_active = 0; g_fin = 0;                                    /* our offers go with it */
    FN(void, 0x232c10, u8*)(cmd);
    g_st_on = 0;
}
float *test_style_timer(void) { return &g_st_left; }
float *test_style_time(void) { return &c_style_time; }
int test_style_timer_on(void) { return g_st_on; }
int style_prompt_shown(void) { return c_on && (g_active || g_fin || g_flash > 0); }     /* the offer's plate is on screen */

static u64 MSABI style_decide(Ctx *c) {
    u8 *cmd = (u8*)c->rbx;
    if (!c_on || !cmd) return 0;
    int cand = *(u16*)(cmd + 0x190);
    if (cand == 0x151) return 0;                                /* no candidate: the game's finisher branch */
    if (*(u32*)(cmd + 0x64) & 0x40000) return 0;                /* forced-style section */
    float dt = *(float*)(cmd + 0x20);
    if (!(dt >= 0) || dt > 6) dt = 1;
    /* an item (player state 0x12) seen within the last second: a style that comes in then is the item's (the ice
       creams give theirs outright) - a new offer, its timer from the start.  Any other change of the candidate while
       the offer is up is the game re-picking it during the fight: the time left stays (or it would never run out). */
    { u8 *m = G(u8*, 0x10f9ee40), *pl = m ? *(u8**)(m + 0x118) : NULL;
      if (pl && *(u16*)(pl + 0x304) == 0x12) g_item_age = 0; else if (g_item_age < 1e6f) g_item_age += dt; }
    if (!g_active || g_cmd != cmd) {
        g_active = 1; g_cmd = cmd; g_total = g_left = c_seconds * 60.0f; g_flash = 0;
        if (g_debug) LOG("style: %x offered", cand);
    } else if (cand != g_cand && g_item_age <= ITEM_WINDOW) {
        g_left = g_total;
        if (g_debug) LOG("style: %x from an item (%.0f ticks after it) - the offer's time from the start", cand, g_item_age);
    }
    g_cand = cand;                                              /* the candidate can still change while the offer is up */
    u8 *mgr = *(u8**)(cmd + 0x68);
    /* accepted - unless a context prompt is up: triangle answers that one first (menu.c) */
    if (mgr && !menu_react_prompt(cmd) && FN(int, 0x272c20, u8*)(mgr + 0x58)) {
        g_active = 0; g_flash = 30.0f;
        if (g_debug) LOG("style: %x accepted", cand);
        return 0;
    }
    g_left -= dt;
    if (g_left <= 0) {                                          /* declined */
        g_active = 0;
        if (g_debug) LOG("style: %x not taken", cand);
        return (u64)(g_base + 0x236a82);
    }
    return (u64)(g_base + 0x236b49);
}

/* 234115: the button that fires an available finisher */
static int MSABI finisher_pad(u8 *pad) { return FN(int, 0x272c20, u8*)(pad); }

/* 236d67: the call to 233f70 (finisher button and finisher end) in the input part of the cmd update */
static void MSABI finisher_hook(u8 *cmd) {
    u32 f60 = *(u32*)(cmd + 0x60);
    if ((f60 & 0x24000) == 0x20000 && *(u8**)(cmd + 0x1d0)) {       /* available, not fired */
        if (!g_fin || g_fin_cmd != cmd) {
            g_fin = 1; g_fin_cmd = cmd; g_fin_total = g_fin_left = c_seconds * 60.0f;
            /* the game "covered" the Attack plates for the finisher (2058c0 / 205a10): back to their ready state,
               as it does itself when a prompt closes (205890 at level 0, 205910 above) */
            int lv = *(int*)(cmd + 0x1a8);
            u8 *P = (lv >= 0 && lv <= 2) ? *(u8**)(cmd + 0x1b0 + lv * 8) : NULL;
            if (P && !(*(u32*)(P + 0x60) & 0x80000000u)) FN(void, lv == 0 ? 0x205890 : 0x205910, u8*)(P);
            if (g_debug) LOG("finisher: %x offered", *(u16*)*(u8**)(*(u8**)(cmd + 0x1d0) + 0x58));
        } else {
            float dt = *(float*)(cmd + 0x20);
            if (!(dt >= 0) || dt > 6) dt = 1;
            g_fin_left -= dt;
            if (g_fin_left <= 0 && *(s16*)(cmd + 0x80) == 0) {      /* not taken: the game's "finisher is over" branch */
                u32 keep = f60 & 0x8000;
                u32 f64 = *(u32*)(cmd + 0x64);
                int stay = c_keep && *(int*)(cmd + 0x1a8) > 0 && (f64 & 0x20);     /* in a style: it is not lost */
                if (stay) *(u32*)(cmd + 0x64) = f64 & ~0x20u;
                *(u32*)(cmd + 0x60) = (f60 | 0x4000) & ~0x8000u;
                FN(void, 0x233f70, u8*)(cmd);
                *(u32*)(cmd + 0x60) |= keep;
                if (stay) *(u32*)(cmd + 0x64) |= 0x20;
                g_fin = 0;
                if (g_debug) LOG("finisher: not taken%s", stay ? ", style kept" : "");
                return;
            }
        }
    } else if (g_fin && g_fin_cmd == cmd) {
        g_fin = 0;
    }
    FN(void, 0x233f70, u8*)(cmd);
    if (g_fin && (*(u32*)(cmd + 0x60) & 0x4000)) { g_fin = 0; if (g_debug) LOG("finisher: fired"); }
}

/* what the game writes on its finisher plate [206400]: the player's own name for the finisher (PlayerData+0x1b0) if
   there is one and the command is not 0x11, else the command's name.  That stored name is the normal finisher's: in a
   Command Style (style level cmd+0x1a8 > 0) the finisher is the style's own, so it gets the command's name (reported:
   Spellweaver's finisher showed "Gold Rush"). */
static const char *finisher_name(u8 *cmd) {
    u8 *P = *(u8**)(cmd + 0x1d0);
    u16 *k = P ? *(u16**)(P + 0x58) : NULL;
    int id = k ? k[0] : 0;
    const char *own = (const char*)(g_base + 0x10f9eeb0 + 0x1b0);
    int in_style = *(int*)(cmd + 0x1a8) > 0;
    if (own[0] && id != 0x11 && !in_style && !(P && (*(u32*)(P + 0x60) & 0x400))) return own;
    const char *g = (id > 0 && id < 0x23a) ? G(const char*, 0x814908 + (u32)id * 0x18) : NULL;
    return (g && g[0]) ? g : "Finish";
}

/* the game's name for the style if it has one, else the English one */
static const char *style_name(int id) {
    static const char *en[15] = { "Critical Impact", "Spellweaver", "Fever Pitch", "Firestorm", "Diamond Dust", "Thunderbolt", "Cyclone",
        "Bladecharge", "Sky Climber", "Rockbreaker", "Ghost Drive", "Rhythm Mixer", "Dark Impulse", "Wingblade", "Frozen Fortune" };
    const char *g = (id > 0 && id < 0x23a) ? G(const char*, 0x814908 + (u32)id * 0x18) : NULL;
    if (g && g[0]) return g;
    return (id >= 0x152 && id <= 0x160) ? en[id - 0x152] : "Style";
}
static void time_destroy(void) { hud_timer_digits(&g_time, 0, 0, 1, -1, 1, 0, 0); }
/* ---- the drain: the plate's coloured shell is cut from the right as the offer's time runs out; a black copy of the
   plate underneath shows the emptied part ----
   The plates (bc01_00 layout 7 + seq 0x197 on node 0x5a for a style, layout 9 node 1 for a finisher) draw their shell
   from one area of the sheet: u 176..246, v 48..86 (5 quads 5..127 x 0..19: cap, two joins, one stretched texel
   column, the arrow tip; a variant without the cap from 15), coloured by vertex colours (TL TR BL BR: style orange
   800064ff -> red 800000ff, finisher yellow 80ffff00 -> red 80ff0000).  The name (node 0) and the button icon (the
   plate node's text) are text, not sprites: the cut leaves them alone.  Which of the sequence's objects carry the
   shell at control 0 is not known offline, so every quad from that area is taken, of every object of the node. */
typedef struct { s16 x0, y0, x1, y1; u16 part, attr; } SGrp;
typedef struct { s16 u0, v0, u1, v1; u32 col[4]; } SPart;
typedef struct { SGrp *g; SPart *p; } SPair;
typedef struct { SGrp *g; SPart *p; SGrp og; SPart op; } Shell;
#define SH_MAX 96
static Shell g_sh[SH_MAX];
static int   g_sh_n, g_sh_x0, g_sh_x1, g_sh_b = -1;     /* quads kept, the shell's span, the cut applied last */
static int is_shell(const SPart *p) { return p->u0 >= 176 && p->u1 <= 246 && p->u0 <= p->u1 && p->v0 >= 48 && p->v1 <= 86 && p->v0 < p->v1; }
static int plate_node(int kind) { return kind == 1 ? 0x5a : 1; }
/* every object of the plate node gets a private copy of its sprite; black = the back copy: its shell quads black, every
   other quad (outlines, sparkles, the old circle) empty; else the shell quads are noted (originals) for the cut */
static void shell_take(int h, int kind, int black) {
    if (!black) { g_sh_n = 0; g_sh_x0 = 0x7fff; g_sh_x1 = -0x7fff; g_sh_b = -1; }
    u16 node = (u16)plate_node(kind);
    for (int o = 0; o < 32; o++) {
        FN(int, 0x1a83f0, int, u16, int)(h, node, o);
        SPair *q = NULL;
        int n = FN(int, 0x1a6980, int, u16, int, SPair**)(h, node, o, &q);
        for (int i = 0; i < n && q; i++) {
            if (!is_shell(q[i].p)) {
                if (black) { q[i].g->x0 = q[i].g->x1 = 0; q[i].g->y0 = q[i].g->y1 = 0; }
                continue;
            }
            if (black) { for (int c = 0; c < 4; c++) q[i].p->col[c] = 0x80000000u; continue; }
            if (g_sh_n >= SH_MAX) continue;
            Shell *e = &g_sh[g_sh_n++];
            e->g = q[i].g; e->p = q[i].p; e->og = *q[i].g; e->op = *q[i].p;
            if (e->og.x0 < g_sh_x0) g_sh_x0 = e->og.x0;
            if (e->og.x1 > g_sh_x1) g_sh_x1 = e->og.x1;
        }
    }
    if (!black && g_debug) LOG("style: drain - %d shell quads, %d..%d (kind %d)", g_sh_n, g_sh_x0, g_sh_x1, kind);
}
static u32 col_lerp(u32 a, u32 b, float t) {
    u32 r = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        float x = (float)(a >> sh & 0xff), y = (float)(b >> sh & 0xff);
        r |= (u32)(x + (y - x) * t + 0.5f) << sh;
    }
    return r;
}
/* f = the part left (1 full, 0 empty): every shell quad from its original - left of the cut as it is, right of it
   empty, across it cut there with its texture cropped (not squeezed) and its right-hand colours those at the cut
   (the gradient stays where it was).  A hard edge. */
static void shell_cut(float f) {
    if (g_sh_n <= 0) return;
    if (f > 1) f = 1; if (f < 0) f = 0;
    int b = g_sh_x0 + (int)((float)(g_sh_x1 - g_sh_x0) * f + 0.5f);
    if (b == g_sh_b) return;
    g_sh_b = b;
    for (int i = 0; i < g_sh_n; i++) {
        Shell *e = &g_sh[i];
        *e->g = e->og; *e->p = e->op;
        if (e->og.x1 <= b) continue;
        if (e->og.x0 >= b) { e->g->x1 = e->g->x0; continue; }
        float t = (float)(b - e->og.x0) / (float)(e->og.x1 - e->og.x0);
        e->g->x1 = (s16)b;
        e->p->u1 = (s16)(e->op.u0 + (int)((float)(e->op.u1 - e->op.u0) * t + 0.5f));
        e->p->col[1] = col_lerp(e->op.col[0], e->op.col[1], t);
        e->p->col[3] = col_lerp(e->op.col[2], e->op.col[3], t);
    }
}
static int back_alive(void) { l2d_live(&g_back); return g_back > 0 && L2D_GetControl(g_back) != 8; }
static void back_destroy(void) { if (g_back > 0 && back_alive()) L2D_Destroy(g_back); g_back = 0; }
/* the black copy: the same plate, made before the front one (same priority: the later-made one is drawn over) */
/* Text does not follow the plate's height (l2d_height): the plate shrinks towards its top, its texts stay.  Raised
   by half the height taken off (body 19 units at the node's 0.88) through the text's own y offset (+0x2b5, signed,
   140125200 sets +0x2b4 / +0x2b5 and marks it changed; the text object of a node by 1401a66c0) - x kept. */
static void text_raise(int h, u16 node, int dx) {
    float r = (1.0f - c_plate_h) * 19 * 0.88f / 2 + c_text_y;
    int dy = (int)(r >= 0 ? r + 0.5f : r - 0.5f);
    u8 *to = NULL;
    if ((!dy && !dx) || !FN(int, 0x1a66c0, int, u16, u8**, int)(h, node, &to, 0) || !to) return;
    int y = (s8)to[0x2b5] - dy, x = (s8)to[0x2b4] + dx;
    if (y < -128) y = -128; if (y > 127) y = 127;
    if (x < -128) x = -128; if (x > 127) x = 127;
    FN(void, 0x125200, u8*, int, int)(to, (u8)(s8)x, (u8)(s8)y);
    static int logged;
    if (g_debug && logged < 4) { logged++; LOG("style: plate text node %x raised %d (y offset %d -> %d)", node, dy, y + dy, (s8)to[0x2b5]); }
}
/* The game's context prompt plate (layout 7, node 0x5a on sequence 0x19d) to match the offer's: the same height and
   the same text places.  The game makes a new plate for each prompt and may reuse handles, so the texts are put at
   an absolute place: the layout's own offsets (taken the first time, before any change) + the offer's raise (not
   its OfferNameX), written only when they differ (menu.c, every frame). */
float plate_height(void) { return c_plate_h; }
static int shift_dy(void) { float r = (1.0f - c_plate_h) * 19 * 0.88f / 2 + c_text_y; return (int)(r >= 0 ? r + 0.5f : r - 0.5f); }
void prompt_fit(int h) {
    static int have[2]; static s8 ox[2], oy[2];
    static const u16 nodes[2] = { 0, 0x5a };
    for (int i = 0; i < 2; i++) {
        u8 *to = NULL;
        if (!FN(int, 0x1a66c0, int, u16, u8**, int)(h, nodes[i], &to, 0) || !to) continue;
        if (!have[i]) { ox[i] = (s8)to[0x2b4]; oy[i] = (s8)to[0x2b5]; have[i] = 1; }
        int x = ox[i], y = oy[i] - shift_dy();                  /* raised only: OfferNameX is the offer's alone */
        if (x < -128) x = -128; if (x > 127) x = 127; if (y < -128) y = -128; if (y > 127) y = 127;
        if ((s8)to[0x2b4] != x || (s8)to[0x2b5] != y) FN(void, 0x125200, u8*, int, int)(to, (u8)(s8)x, (u8)(s8)y);
    }
}
static int plate_make(int kind) {
    int file = G(int, 0x10f9ed48), sq = G(int, 0x10f9ed4c);         /* bc01_00.l2d and its sprite block */
    G(u8, 0x8f88028) = 0; G(u8, 0x8f8802a) = 0;                     /* created hidden, HUD group */
    int h = L2D_CreateLayout(file, kind == 1 ? 7 : 9, 0);
    if (h <= 0) return 0;
    if (kind == 1) L2D_ReplaceNodeSeq(h, 0x5a, sq, 0x197, 0);
    L2D_SetPriority(h, OFFER_PRIO);
    return h;
}
static void plate_destroy(void) { if (g_plate > 0) L2D_Destroy(g_plate); g_plate = 0; g_plate_cand = 0; g_sh_n = 0; back_destroy(); time_destroy(); }
static int plate_alive(void) { l2d_live(&g_plate); return g_plate > 0 && L2D_GetControl(g_plate) != 8; }
/* the offer plate and its timer go whatever the settings (the HUD is being torn down) */
/* the offer's state, for the log (the HUD torn down, a crash) */
void style_report(const char *when) {
    LOG("%s style offer: %s%s%s flash %.0f, cand %x, cmd %p fin cmd %p, left %.0f / %.0f ticks, plate %d (kind %d) back %d time %d",
        when, g_active ? "style offered" : "no style", g_fin ? ", finisher offered" : "", c_on ? "" : " (off)", g_flash, g_cand,
        (void*)g_cmd, (void*)g_fin_cmd, g_active ? g_left : g_fin_left, g_active ? g_total : g_fin_total, g_plate, g_plate_kind, g_back, g_time);
}
void style_shutdown(void) {
    int any = g_active || g_fin || g_flash > 0 || g_plate > 0 || g_back > 0 || g_time > 0;
    if (any) style_report("HUD torn down with");
    /* debug: each step noted before and after (the title-screen crash happens in here) */
    #define STEP(name, h, call) do { if (g_debug && any) l2d_note("destroying " name, h); call; if (g_debug && any) LOG("   " name " done"); } while (0)
    STEP("plate", g_plate, { if (g_plate > 0) L2D_Destroy(g_plate); g_plate = 0; g_plate_cand = 0; g_sh_n = 0; });
    STEP("time", g_time, time_destroy());
    STEP("back", g_back, back_destroy());
    STEP("style bar", g_sbar, hud_timer_bar(&g_sbar, 0, 0, 0, 0, -1, 0, 0, 0));
    #undef STEP
    g_active = 0; g_fin = 0; g_flash = 0; g_st_on = 0;
    g_cmd = NULL; g_fin_cmd = NULL;
    if (g_debug) LOG("style: offer state cleared (plate %d back %d time %d)", g_plate, g_back, g_time);
}

/* once per frame; (x, y) = where a prompt plate goes */
void style_frame(u8 *cmd, int hud, float x, float y) {
    if (!c_on) return;
    u32 f60 = cmd ? *(u32*)(cmd + 0x60) : 0, f64 = cmd ? *(u32*)(cmd + 0x64) : 0;
    /* the style timer's bar: only while a style is timed */
    if (g_st_on && cmd && *(int*)(cmd + 0x1a8) > 0)
        hud_timer_bar(&g_sbar, c_sbar_x, c_sbar_y, c_sbar_w, c_sbar_h, g_st_left / (c_style_time * 60.0f), c_sbar_col, 8, hud);
    else if (g_sbar) hud_timer_bar(&g_sbar, 0, 0, 0, 0, -1, 0, 0, 0);
    /* an offer ends without its hook when the situation it was made in is gone (new room, D-Link, deck loss ...) */
    if (g_active && (!cmd || cmd != g_cmd || !(f64 & 0x100) || (f64 & 0x82) || (f60 & 0x20000) ||
                     *(int*)(cmd + 0x1a8) >= 2 || *(u16*)(cmd + 0x190) == 0x151)) g_active = 0;
    if (g_fin && (!cmd || cmd != g_fin_cmd || (f60 & 0x24000) != 0x20000 || !*(u8**)(cmd + 0x1d0))) g_fin = 0;
    if (g_flash > 0) {
        float dt = cmd ? *(float*)(cmd + 0x20) : 1;
        if (!(dt >= 0) || dt > 6) dt = 1;
        g_flash -= dt;
    }
    int kind = g_active ? 1 : g_fin ? 2 : g_flash > 0 ? 1 : 0;         /* 1 style, 2 finisher */
    if (!kind || !cmd) { plate_destroy(); return; }
    if (plate_alive() && g_plate_kind != kind) plate_destroy();
    int running = g_active || g_fin;                                   /* not in the "taken" flash */
    if (!plate_alive()) {
        back_destroy(); time_destroy();
        if (running) {                                                  /* first: drawn under the plate */
            g_back = plate_make(kind);
            if (g_back > 0) {
                shell_take(g_back, kind, 1);
                L2D_SetNodeText(g_back, 0, "");                         /* no name / button of its own: the layout's */
                L2D_SetNodeText(g_back, plate_node(kind), "");          /* placeholder text showed under the name */
            }
        }
        g_plate = plate_make(kind); g_plate_cand = 0; g_plate_kind = kind;
        if (g_plate <= 0) { g_plate = 0; back_destroy(); return; }
        L2D_SetNodeText(g_plate, plate_node(kind), "\xf5g");          /* the style button's icon */
        shell_take(g_plate, kind, 0);
        text_raise(g_plate, 0, (int)(c_name_x + (c_name_x >= 0 ? 0.5f : -0.5f))); text_raise(g_plate, plate_node(kind), 0);  /* the name and the button picture */
    }
    if (!running) back_destroy();                                       /* taken: the black copy goes */
    else if (g_back > 0 && !back_alive()) g_back = 0;
    int h = g_plate;
    if (kind == 1) {
        if (g_plate_cand != g_cand) {
            g_plate_cand = g_cand;
            L2D_SetNodeText(h, 0, style_name(g_cand));
            if (g_debug) LOG("style: prompt shows %x '%s'", g_cand, style_name(g_cand));
        }
        if (!g_active) { if (L2D_GetControl(h) != 4) L2D_SetControl(h, 4); }       /* accepted: flash, then gone */
    } else {
        u16 *k = *(u16**)(*(u8**)(cmd + 0x1d0) + 0x58);
        int id = k ? k[0] : 0;
        if (g_plate_cand != id + 1) {
            g_plate_cand = id + 1;
            L2D_SetNodeText(h, 0, finisher_name(cmd));
            if (g_debug) LOG("finisher: prompt shows %x '%s'", id, finisher_name(cmd));
        }
    }
    l2d_height(h, c_plate_h);                                          /* every frame: the plate, flash and all */
    L2D_SetPos(h, x, y);
    /* the shortcut list up: no face button takes the offer - darkened, its name grey, its bar too (menu.c) */
    u32 lc, tc; float lv;
    int dim = menu_prompt_dim(&lc, &tc, &lv);
    if (dim || g_plate_dim == h) { L2D_SetColor(h, lc); L2D_SetNodeColor(h, 0, tc); g_plate_dim = dim ? h : 0; }
    L2D_Show(h, hud);
    /* the drain: the time left as the part of the plate still coloured; full again once taken (the flash) */
    float frac = g_active ? (g_total > 0 ? g_left / g_total : 0) : g_fin ? (g_fin_total > 0 ? g_fin_left / g_fin_total : 0) : 1;
    shell_cut(running ? frac : 1.0f);
    if (g_back > 0) { l2d_height(g_back, c_plate_h); L2D_SetPos(g_back, x, y); L2D_Show(g_back, hud); }
    /* the time left in figures, seconds and tenths (16"0), in the menus' munny / play-time digits (mp.c); only while
       the offer runs (not in the "taken" flash) */
    float left = g_active ? g_left : g_fin ? g_fin_left : -1;
    if (c_time && left >= 0) {
        int t = (int)(left / 6.0f);                                     /* ticks (60 a second) -> tenths */
        hud_timer_digits_shape(c_time_w, c_time_h); hud_timer_digits_tenths(c_time_t);
        hud_timer_digits_red((int)(c_time_red * 10 + 0.5f));
        hud_timer_digits(&g_time, x + c_time_x, y + c_time_y, c_time_scale, t < 0 ? 0 : t, dim ? lv : 1.0f, OFFER_PRIO, hud);
    } else time_destroy();
}

/* 28ac22 in 28a950, the start of state 0x19 (style change; also finisher-type and D-Link changes): rax = 264a10,
   "in the air", rdi = player.  In the air the game sets pl+0x318 bit 0x80000 and plays the fall loop; the update
   (286380) then falls with gravity until landing and only there plays the change (motion 0x87).  For a Command
   Style (category 6 of the command table) the answer is made "on the ground": the change animation starts at once,
   and as nothing in that state moves the player vertically (1d3b90 right after zeroes the body's velocity) it plays
   where he is.  At its end 21a490(pl, -1) asks 264a10 itself and goes to the fall state. */
static u64 MSABI h_style_air(Ctx *c) {
    if (!c_air_change || !(u32)c->rax) return 0;
    u8 *pl = (u8*)c->rdi, *cmd = *(u8**)(pl + 0x390);
    if (!cmd) return 0;
    u16 id = *(u16*)(cmd + 0x190);
    if (id >= 0x23a || G(u8, 0x814900 + (u32)id * 0x18) != 6) return 0;
    c->rax = 0;
    *(float*)(pl + 0x50c) = 0.0f; *(float*)(pl + 0x510) = 0.0f;
    if (g_debug) LOG("style: change to %x in the air", id);
    return 0;
}
static int call_ok(u32 rva, u32 target) {
    u8 *p = g_base + rva; s32 d; memcpy(&d, p + 1, 4);
    return p[0] == 0xE8 && (u32)(rva + 5 + d) == target;
}
static const u8 jne_attack[6] = { 0x0f, 0x85, 0xf2, 0x00, 0x00, 0x00 };     /* 236d98: jne 236e90 */
int style_check(void) {
    c_on = (int)ini_f("Prompt", (float)c_on);
    c_seconds = ini_f("Seconds", c_seconds);
    c_keep = (int)ini_f("KeepStyle", (float)c_keep);
    c_air_change = (int)ini_f("AirChange", (float)c_air_change);
    c_style_time = ini_f("StyleTime", c_style_time);
    c_sbar_x = ini_f("StyleBarX", c_sbar_x); c_sbar_y = ini_f("StyleBarY", c_sbar_y);
    c_sbar_w = ini_f("StyleBarWidth", c_sbar_w); c_sbar_h = ini_f("StyleBarHeight", c_sbar_h);
    c_plate_h = ini_f("PlateHeight", c_plate_h);
    c_text_y = ini_f("OfferTextY", c_text_y);
    c_name_x = ini_f("OfferNameX", c_name_x);
    if (c_plate_h < 0.3f) c_plate_h = 0.3f; if (c_plate_h > 1.5f) c_plate_h = 1.5f;
    c_time = (int)ini_f("OfferTime", (float)c_time);
    c_time_x = ini_f("OfferTimeX", c_time_x); c_time_y = ini_f("OfferTimeY", c_time_y);
    c_time_scale = ini_f("OfferTimeSize", c_time_scale);
    c_time_w = ini_f("OfferTimeWidth", c_time_w); c_time_h = ini_f("OfferTimeHeight", c_time_h);
    c_time_t = ini_f("OfferTimeTenths", c_time_t);
    c_time_red = ini_f("OfferTimeRed", c_time_red);
    if (c_seconds < 0.5f) c_seconds = 0.5f;
    if (c_air_change && memcmp(g_base + S_style_air.rva, S_style_air.bytes, S_style_air.len) != 0) { LOG("style: site 28ac22 does not match"); c_air_change = 0; }
    if (!c_on) return 1;
    if (memcmp(g_base + S_style_decide.rva, S_style_decide.bytes, S_style_decide.len) != 0) { LOG("style: site 2368f2 does not match"); return 0; }
    if (!call_ok(0x236d67, 0x233f70) || !call_ok(0x234115, 0x272860) || memcmp(g_base + 0x236d98, jne_attack, 6) != 0) {
        LOG("style: finisher sites do not match"); return 0;
    }
    return 1;
}
void style_apply(void) {
    if (c_air_change) hook_ctx(&S_style_air, h_style_air, "style change in the air");
    if (!c_on) { LOG("style prompt: off"); return; }
    static const u8 nops[6] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
    hook_ctx(&S_style_decide, style_decide, "style_decide");
    hook_call(0x236d67, 0x233f70, finisher_hook, "finisher");
    hook_call(0x234115, 0x272860, finisher_pad, "finisher pad");
    patch_bytes(0x236d98, jne_attack, nops, 6, "attack with a finisher available");
}

void style_own(char *out, int n) { own_add(out, n, "offer", g_plate); own_add(out, n, "offerback", g_back); own_add(out, n, "offertime", g_time); }
#ifndef _WIN32      /* offline test access */
u64 test_style_decide(Ctx *c) { return style_decide(c); }
int *test_style_active(void) { return &g_active; }
float *test_style_left(void) { return &g_left; }
int *test_fin_active(void) { return &g_fin; }
float *test_fin_left(void) { return &g_fin_left; }
void test_finisher_hook(u8 *cmd) { finisher_hook(cmd); }
const char *test_finisher_name(u8 *cmd) { return finisher_name(cmd); }
int *test_style_keep(void) { return &c_keep; }
int *test_style_air(void) { return &c_air_change; }
u64 test_h_style_air(Ctx *c) { return h_style_air(c); }
int test_plate_make(int kind) { return plate_make(kind); }
void test_text_raise(int h, u16 node) { text_raise(h, node, 0); }
void test_shell_take(int h, int kind, int black) { shell_take(h, kind, black); }
void test_shell_cut(float f) { shell_cut(f); }
int test_shell_n(int *x0, int *x1) { *x0 = g_sh_x0; *x1 = g_sh_x1; return g_sh_n; }
#endif

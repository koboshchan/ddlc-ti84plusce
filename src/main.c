/**
 * @file main.c
 * @brief Entry point: wires the VM to graphx rendering and keypad input,
 * plus the title screen, pause menu, and save/load flow around it.
 */

#include "assets.h"
#include "cgpack.h"
#include "persist.h"
#include "chars.h"
#include "name.h"
#include "poem.h"
#include "credits.h"
#include "render.h"
#include "noise.h"
#include "noise_window.h"
#include "save.h"
#include "text.h"
#include "vn.h"
#include "fast_ops.h"

#include <fileioc.h>
#include <graphx.h>
#include <keypadc.h>
#include <sys/timers.h>
#include "perf_overlay.h"
#include <ti/getcsc.h>
#include <ti/screen.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include "perf_memory.h"

/* Characters revealed per frame by the typewriter. */
#define TYPE_SPEED 4

/* Typewriter rate per cps_step unit, in characters per second. The default
 * TYPE_SPEED of 4 gives 148 chars/s. The old frame-driven reveal ran anywhere
 * from ~105 chars/s (long lines, ~38 ms frames) to ~155 chars/s (short lines,
 * ~26 ms frames), because its speed was whatever the redraw cost happened to
 * be; this is a fixed rate near the fast end, so no line reveals slower than
 * before. */
#define TYPE_CPS_PER_STEP 37UL

/* Not static: src/poem.c's own input loop (a self-contained screen, like the
 * ones in this file, but living separately given how much word-bank state it
 * owns) sets this directly on Clear, the same way every screen here does, so
 * a quit mid-minigame still unwinds the whole app instead of just the
 * minigame -- vn_step()'s host->quit() check picks it up on the next step. */
bool quit_requested;

/* Set by the pause menu's "Title Screen" choice, alongside quit_requested,
 * to unwind out of vn_run() the same way a real quit does (see
 * run_pause_menu) -- main()'s outer loop checks this afterward to tell the
 * two apart and loop back to the title screen instead of exiting. */
static bool returning_to_title;

/* Defined down with the VM host callbacks, where the player-name state it
 * reads lives; declared here because the pause menu and the idle wait, both
 * above it, draw a dialogue box too. */
static const char *speaker_display_name(const vn_vm_t *vm, uint8_t speaker);
static void run_help_screen(void);

/* ---------------------------------------------------------------------------
 * Input
 *
 * kb_Scan latches the keypad, so every read in a frame sees the same state.
 * These helpers report edges rather than levels: a held key must be released
 * before it registers again, which is what a VN's click-to-advance needs.
 * ------------------------------------------------------------------------ */

typedef struct {
    bool advance;   /* 2nd / enter */
    bool up;
    bool down;
    bool left;
    bool right;
    bool pause;     /* mode -- opens the pause menu, or cancels a submenu */
    bool quit;      /* clear       */
} input_t;

static __attribute__((noinline)) unsigned main_ticks_to_ms(clock_t ticks)
{
    uint32_t dt = (uint32_t)ticks;
#ifdef __TICE__
    _Static_assert(CLOCKS_PER_SEC == 32768, "32-bit shift requires 32768Hz clock");
    return (unsigned)(((dt >> 15) * 1000UL) + (((dt & 0x7FFFUL) * 125UL) >> 12));
#else
    return (unsigned)(((uint64_t)dt * 1000ULL) / CLOCKS_PER_SEC);
#endif
}

#ifdef DDLC_DEBUG_MENU
/* Set once the Konami code below has been entered; consumed (and cleared)
 * by whichever screen notices it next -- see run_debug_menu(). Global like
 * quit_requested because the same sequence has to be recognized from both
 * the title screen and mid-story play, which poll input from different
 * functions entirely. */
bool debug_menu_requested;

/* up up down down left left right right -- a short D-pad-only code (no
 * confirm-key presses needed), simpler to enter than the classic Konami
 * code this used to be. A rolling match against a fixed sequence,
 * restarting from scratch on any wrong key -- except a wrong key that
 * happens to be a valid *first* key restarts the match at position 1
 * instead of 0, so mashing Up before starting doesn't eat a real attempt. */
static void konami_check(const input_t *in)
{
    enum { K_UP, K_DOWN, K_LEFT, K_RIGHT, K_COUNT };
    static const uint8_t sequence[] = {
        K_UP, K_UP, K_DOWN, K_DOWN, K_LEFT, K_LEFT, K_RIGHT, K_RIGHT,
    };
    static uint8_t match = 0;

    uint8_t pressed = K_COUNT;
    if (in->up)         pressed = K_UP;
    else if (in->down)  pressed = K_DOWN;
    else if (in->left)  pressed = K_LEFT;
    else if (in->right) pressed = K_RIGHT;

    if (pressed == K_COUNT) {
        return;
    }

    if (pressed == sequence[match]) {
        match++;
        if (match == sizeof(sequence)) {
            debug_menu_requested = true;
            match = 0;
        }
    } else {
        match = (pressed == sequence[0]) ? 1 : 0;
    }
}
#endif

static void input_poll(input_t *in)
{
    static bool held_advance, held_up, held_down, held_left, held_right, held_pause;

    cgpack_poll();
    kb_Scan();

    bool advance = kb_IsDown(kb_Key2nd) || kb_IsDown(kb_KeyEnter);
    bool up      = kb_IsDown(kb_KeyUp);
    bool down    = kb_IsDown(kb_KeyDown);
    bool left    = kb_IsDown(kb_KeyLeft);
    bool right   = kb_IsDown(kb_KeyRight);
    bool pause   = kb_IsDown(kb_KeyMode);

    in->advance = advance && !held_advance;
    in->up      = up      && !held_up;
    in->down    = down    && !held_down;
    in->left    = left    && !held_left;
    in->right   = right   && !held_right;
    in->pause   = pause   && !held_pause;
    in->quit    = kb_IsDown(kb_KeyClear);

    held_advance = advance;
    held_up      = up;
    held_down    = down;
    held_left    = left;
    held_right   = right;
    held_pause   = pause;

    if (in->quit) {
        quit_requested = true;
    }

#ifdef DDLC_PERF_OVERLAY
    static bool held_graph;
    bool graph = kb_IsDown(kb_KeyGraph);
    if (graph && !held_graph && perf_overlay_enabled()) {
        perf_overlay_toggle_page();
    }
    held_graph = graph;
#endif
#ifdef DDLC_DEBUG_MENU
    konami_check(in);
#endif
}

/* ---------------------------------------------------------------------------
 * Pause menu, save/load slots, title screen, help
 * ------------------------------------------------------------------------ */

/**
 * Runs the authentic DDLC Game Menu / Save & Load selector (Images 3 & 4).
 *
 * @param vm Current VM state (non-NULL when in-game, NULL on title screen)
 * @param initial_mode GAME_MENU_SAVE or GAME_MENU_LOAD or GAME_MENU_PAUSE
 * @param is_in_game True if paused during story, false from title screen
 * @return Chosen slot (1..SAVE_SLOTS) if loaded from title screen,
 *         or 0 if resumed / cancelled / handled internally.
 */
static uint8_t run_game_menu(vn_vm_t *vm, uint8_t initial_mode, bool is_in_game)
{
    uint8_t mode = initial_mode;
    uint8_t focused_pane = PANE_GRID;
    uint8_t sidebar_selected = (mode == GAME_MENU_SAVE) ? 0 : 1;
    uint8_t slot_selected = 0;
    clock_t start = clock();

    const uint8_t item_count = is_in_game ? 6 : 5;

    /* Act 2 Easter Egg: 1/50 (2%) chance to flash menu_bg_m for a split second */
    if (is_in_game && (rand() % 50) == 0) {
        if (assets_scene(SPLASH_MENU_M_SCENE, (uint8_t *)gfx_vbuffer)) {
            render_present(TRANS_CUT);
            msleep(150);
        }
    }

    assets_use_title_palette(true);

    for (;;) {
        unsigned elapsed = main_ticks_to_ms(clock() - start);
        render_game_menu(mode, focused_pane, sidebar_selected, slot_selected, is_in_game, elapsed);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_t in;
        input_poll(&in);

        if (quit_requested) {
            assets_use_title_palette(false);
            return 0;
        }

        /* Mode / Cancel returns to previous screen or resumes */
        if (in.pause) {
            assets_use_title_palette(false);
            return 0;
        }

        /* Dual-pane D-pad Navigation */
        if (focused_pane == PANE_SIDEBAR) {
            if (in.up) {
                sidebar_selected = (sidebar_selected == 0) ? (uint8_t)(item_count - 1) : (uint8_t)(sidebar_selected - 1);
            }
            if (in.down) {
                sidebar_selected = (uint8_t)((sidebar_selected + 1) % item_count);
            }
            if (in.right) {
                focused_pane = PANE_GRID;
                slot_selected = (sidebar_selected < 3) ? 0 : 3;
            }
        } else { /* PANE_GRID */
            uint8_t col = slot_selected % 3;
            uint8_t row = slot_selected / 3;

            if (in.left) {
                if (col == 0) {
                    focused_pane = PANE_SIDEBAR;
                    sidebar_selected = (row == 0) ? (mode == GAME_MENU_SAVE ? 0 : 1) : 2;
                } else {
                    slot_selected--;
                }
            }
            if (in.right) {
                if (col < 2) {
                    slot_selected++;
                }
            }
            if (in.up) {
                if (row > 0) {
                    slot_selected -= 3;
                }
            }
            if (in.down) {
                if (row == 0) {
                    slot_selected += 3;
                }
            }
        }

        if (!in.advance) {
            continue;
        }

        /* 2nd / Enter confirmed */
        if (focused_pane == PANE_SIDEBAR) {
            if (is_in_game) {
                switch (sidebar_selected) {
                    case 0: /* Save Game */
                        mode = GAME_MENU_SAVE;
                        focused_pane = PANE_GRID;
                        break;
                    case 1: /* Load Game */
                        mode = GAME_MENU_LOAD;
                        focused_pane = PANE_GRID;
                        break;
                    case 2: /* Main Menu */
                        assets_use_title_palette(false);
                        returning_to_title = true;
                        quit_requested = true;
                        return 0;
                    case 3: /* Help */
                        run_help_screen();
                        assets_use_title_palette(true);
                        break;
                    case 4: /* Quit */
                        assets_use_title_palette(false);
                        quit_requested = true;
                        return 0;
                    case 5: /* Return */
                        assets_use_title_palette(false);
                        return 0; /* Resumes game */
                }
            } else { /* Title screen mode */
                switch (sidebar_selected) {
                    case 0: /* New Game */
                    case 4: /* Return */
                        assets_use_title_palette(false);
                        return 0;
                    case 1: /* Load Game */
                        mode = GAME_MENU_LOAD;
                        focused_pane = PANE_GRID;
                        break;
                    case 2: /* Help */
                        run_help_screen();
                        assets_use_title_palette(true);
                        break;
                    case 3: /* Quit */
                        assets_use_title_palette(false);
                        quit_requested = true;
                        return 0;
                }
            }
        } else { /* PANE_GRID */
            uint8_t slot = slot_selected + 1;
            if (mode == GAME_MENU_SAVE && is_in_game && vm) {
                save_write(slot, vm);
            } else if (mode == GAME_MENU_LOAD) {
                if (save_exists(slot)) {
                    if (is_in_game && vm) {
                        if (!save_load(slot, vm)) {
                            returning_to_title = true;
                            quit_requested = true;
                            vm->status = VN_QUIT;
                            return 0; /* Chunk backing may have been replaced. */
                        }
                        assets_use_title_palette(false);
                        return 0; /* Resumes game at loaded position */
                    } else {
                        assets_use_title_palette(false);
                        return slot; /* Return slot to caller to load */
                    }
                }
            }
        }
    }
}

static uint8_t run_slot_picker(const char *title, bool require_existing)
{
    (void)title;
    return run_game_menu(NULL, require_existing ? GAME_MENU_LOAD : GAME_MENU_SAVE, false);
}

static void apply_scene_palette(const vn_scene_t *scene)
{
    const uint16_t *base = assets_scene_palette(scene ? scene->background : VN_NO_SPRITE);
    render_apply_palette(render_filter_palette(scene, base));
}

static bool run_pause_menu(vn_vm_t *vm)
{
    run_game_menu(vm, GAME_MENU_SAVE, true);
    if (!returning_to_title && vm) {
        apply_scene_palette(&vm->scene);
    }
    return returning_to_title;
}


/* ---------------------------------------------------------------------------
 * Debug menu -- opened by the Konami code (see konami_check() above), lets a
 * tester reach engine features directly instead of playing through the
 * story to trigger them.
 * ------------------------------------------------------------------------ */

static char player_name[NAME_MAX_LEN + 1] = "you";
static const char *speaker_display_name(const vn_vm_t *vm, uint8_t speaker);
static const char *substitute_dialogue_tags(const vn_vm_t *vm, const char *s);

#ifdef DDLC_DEBUG_MENU
static __attribute__((noinline)) void dbg_printf(int x, int y, uint8_t color,
                                                 const char *fmt, ...)
{
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    mini_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    render_text(buf, x, y, color);
}

/** Runs the real poem minigame screen (the same src/poem.c code a `call
 * poem` site drives) and shows its result -- winner plus every character's
 * cumulative appeal total, the same values a chapter-indexed `call poem`
 * site now scores into poemwinner[N]/s_poemappeal[N]/etc (see #46). Doesn't
 * touch any story variable itself; this is a standalone test, not a stand-in
 * for a real call site. */
static __attribute__((noinline)) void run_debug_poem_test(void)
{
    static const char *const names[3] = { "Sayori", "Natsuki", "Yuri" };
    int sel = 0;
    input_t in;

    for (;;) {
        render_backdrop(COL_BOX_FILL);
        render_text("Poem minigame test", 14, 12, COL_NAME);
        render_text(sel == 0 ? "> 1. Act 1 (Sayori, Natsuki, Yuri)" : "  1. Act 1 (Sayori, Natsuki, Yuri)", 14, 45, sel == 0 ? COL_HIGHLIGHT : COL_WHITE);
        render_text(sel == 1 ? "> 2. Act 2 (Natsuki, Yuri, Easter eggs)" : "  2. Act 2 (Natsuki, Yuri, Easter eggs)", 14, 65, sel == 1 ? COL_HIGHLIGHT : COL_WHITE);
        render_text("2nd/Enter: run   Clear: back", 14, SCREEN_H - 20, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (in.quit || quit_requested) {
            return;
        }
        if (in.up || in.down) {
            sel ^= 1;
        }
        if (in.advance) {
            break;
        }
    }

    int16_t playthrough = (sel == 1) ? 2 : 0;
    int16_t chapter = (sel == 1) ? 2 : 0;

    int16_t s = 0, n = 0, y = 0;
    assets_sprite_cache_clear();
    uint8_t winner = poem_run(&s, &n, &y, playthrough, chapter, -1);

    render_backdrop(COL_BOX_FILL);
    render_text("Poem minigame result", 14, 12, COL_NAME);
    dbg_printf(14, 40, COL_WHITE, "Winner: %s", winner < 3 ? names[winner] : "?");
    dbg_printf(14, 56, COL_WHITE, "Sayori appeal:  %d", s);
    dbg_printf(14, 70, COL_WHITE, "Natsuki appeal: %d", n);
    dbg_printf(14, 84, COL_WHITE, "Yuri appeal:    %d", y);
    render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
    render_present(TRANS_CUT);
    gfx_Wait();

    do {
        input_poll(&in);
    } while (!in.advance && !quit_requested);
}

/* Debug menu's dialogue text-render test -- see render_debug_text_test()'s
 * own doc comment in render.c for what it actually checks. */
static __attribute__((noinline)) void run_debug_text_test(void)
{
    input_t in;

    render_debug_text_test();
    render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
    render_present(TRANS_CUT);
    gfx_Wait();

    do {
        input_poll(&in);
    } while (!in.advance && !quit_requested);
}

/**
 * Debug menu: verifies dynamic dialogue tag substitution ([player], [currentuser],
 * [basedir], [ch2_winner], [ch4_name], [currentname], [unfairto], [gtext], etc.)
 * both via automated self-test assertions and an interactive live dialogue box viewer
 * with speaker plates and wrapped text.
 */
static __attribute__((noinline)) void run_debug_tags_test(vn_vm_t *vm)
{
    typedef struct {
        const char *speaker_name;
        uint8_t     speaker_id;
        const char *raw_text;
        const char *tag_label;
    } tag_test_t;

    static const tag_test_t test_cases[] = {
        { "Sayori", 0, "Hi [player]! Glad you made it to the club!", "[player]" },
        { "Monika", 3, "I know you are listening, [currentuser]...", "[currentuser]" },
        { "Monika", 3, "Wait, what happened? [gtext] -- is that [s_name]?", "[gtext]+[s_name]" },
        { "Yuri",   2, "Welcome [player]! [unknown_tag] is kept intact.", "Preserve [unknown_tag]" }
    };
    const uint8_t num_cases = (uint8_t)(sizeof(test_cases) / sizeof(test_cases[0]));

    /* If vm is NULL (e.g. debug menu accessed from title screen before game start),
     * allocate a temporary fallback VM so tag evaluation and glitch buffer are valid. */
    vn_vm_t *fallback_vm = NULL;
    vn_vm_t *active_vm = vm;
    extern uint8_t render_row_scratch[SCREEN_W];
    char *saved_glitch = (char *)render_row_scratch;
    saved_glitch[0] = '\0';

    if (!active_vm) {
        fallback_vm = calloc(1, sizeof(*fallback_vm));
        if (!fallback_vm) return;
        strcpy(fallback_vm->glitch_buf, "bbbbbb");
        active_vm = fallback_vm;
    } else {
        strncpy(saved_glitch, active_vm->glitch_buf, VN_GLITCH_MAX);
        saved_glitch[VN_GLITCH_MAX] = '\0';
        if (active_vm->glitch_buf[0] == '\0') {
            strcpy(active_vm->glitch_buf, "bbbbbb");
        }
    }

    /* Automated self-test pass */
    uint8_t self_test_passed = 0;
    for (uint8_t i = 0; i < num_cases; i++) {
        const char *sub = substitute_dialogue_tags(active_vm, test_cases[i].raw_text);
        bool ok = (i == 3) ? (strstr(sub, "[unknown_tag]") != NULL)
                           : (strstr(sub, test_cases[i].tag_label) == NULL);
        if (ok) self_test_passed++;
    }

    uint8_t cur = 0;
    input_t in;

    vn_scene_t *scene_p = calloc(1, sizeof(*scene_p));
    if (!scene_p) {
        free(fallback_vm);
        return;
    }
    scene_p->background = VN_NO_SPRITE;
    scene_p->window_hidden = false;
#define scene (*scene_p)

    for (;;) {
        const tag_test_t *tc = &test_cases[cur];
        const char *substituted = substitute_dialogue_tags(active_vm, tc->raw_text);
        const char *speaker = speaker_display_name(active_vm, tc->speaker_id);

        render_backdrop(COL_BOX_FILL);

        /* Diagnostic / test harness header */
        render_text("Dialogue Tag Substitution Test", 10, 8, COL_NAME);
        dbg_printf(10, 24, (self_test_passed == num_cases) ? COL_HIGHLIGHT : COL_WHITE,
                   "Self-Test: %u/%u PASSED", self_test_passed, num_cases);
        dbg_printf(10, 42, COL_WHITE, "Case [%u/%u]: %s",
                   cur + 1, num_cases, tc->tag_label);

        render_text("Raw template:", 10, 60, COL_BOX_EDGE);
        render_text(tc->raw_text, 10, 74, COL_BOX_EDGE);

        render_text("Substituted output:", 10, 96, COL_WHITE);
        render_text(substituted, 10, 110, COL_HIGHLIGHT);

        render_text("Left/Right: case  2nd: next  Mode: back", 10, 150, COL_BOX_EDGE);

        /* Live rendered dialogue box with nameplate and wrapped text */
        render_box(&scene, speaker, substituted, SIZE_MAX);

        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            break;
        }
        if (in.left) {
            cur = (cur == 0) ? (uint8_t)(num_cases - 1) : (uint8_t)(cur - 1);
        }
        if (in.right || in.advance) {
            cur = (uint8_t)((cur + 1) % num_cases);
        }
    }

    free(fallback_vm);
    free(scene_p);
#undef scene
    if (vm && saved_glitch[0]) {
        strncpy(vm->glitch_buf, saved_glitch, sizeof(vm->glitch_buf));
    }
    render_invalidate_scene();
}

/* Debug menu's text-font test -- see render_debug_font_test()'s own doc
 * comment in render.c for what it actually checks. */
static __attribute__((noinline)) void run_debug_font_test(void)
{
    input_t in;

    render_debug_font_test();
    render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
    render_present(TRANS_CUT);
    gfx_Wait();

    do {
        input_poll(&in);
    } while (!in.advance && !quit_requested);
}

/** Debug menu's animation test: cycles a chosen sprite id through
 * VN_FLAG_ZOOM/HOP/SINK via the real render_scene() pipeline (draw_actor()'s
 * own animation math), so a regression there shows up here directly rather
 * than needing a specific story beat reached mid-game. Doesn't touch the
 * real story vm at all -- a throwaway local vn_scene_t is enough, so this is
 * reachable even from the title screen (see run_debug_menu()'s own comment
 * on why some items need a live vm and some don't).
 *
 * show_seq only bumps on an actual selection change (or a manual 2nd
 * retrigger), not every frame -- see vn_actor_t's own comment on why: HOP is
 * one-shot, and bumping it every redraw would restart the bounce every
 * frame instead of letting it play out. */
static __attribute__((noinline)) void run_debug_anim_test(void)
{
    static const char *const anim_names[3] = {
        "ZOOM (speaking pop)", "HOP (one-shot bounce)", "SINK (drift + hold)",
    };
    vn_scene_t *scene_p = calloc(1, sizeof(*scene_p));
    if (!scene_p) {
        return;
    }
#define scene (*scene_p)
    uint16_t   sprite     = 0;
    uint8_t    anim       = 0;
    bool       is_active  = false;
    uint8_t    zoom_mode  = 0; /* 0: REST, 1: ZOOMED, 2: AUTO-PULSE */
    clock_t    last_pulse = 0;
    input_t in;

    for (int i = 0; i < VN_MAX_CHARS; i++) {
        scene.actors[i].character = VN_NO_SPRITE;
    }
    scene.background        = VN_NO_SPRITE;
    scene.actors[0].overlay = VN_NO_OVERLAY;
    scene.actors[0].pos     = 80; /* center_x = pos*2 = 160, screen center */

    render_backdrop(COL_BOX_FILL);
    render_invalidate_scene();

    for (;;) {
        scene.actors[0].character = 0;
        scene.actors[0].sprite    = sprite;
        if (anim == 0) {
            if (zoom_mode == 2) {
                clock_t now = clock();
                if (now - last_pulse > (CLOCKS_PER_SEC / 2)) {
                    is_active = !is_active;
                    last_pulse = now;
                }
            }
            scene.actors[0].flags = is_active ? VN_FLAG_ZOOM : 0;
        } else if (anim == 1) {
            scene.actors[0].flags = is_active ? VN_FLAG_HOP : 0;
        } else {
            scene.actors[0].flags = is_active ? VN_FLAG_SINK : 0;
        }

        render_backdrop(COL_BOX_FILL);
        render_scene_lazy(&scene);

        dbg_printf(8, 4, COL_WHITE, "Sprite id: %u | %s", sprite, anim_names[anim]);

        if (anim == 0) {
            static const char *const z_labels[3] = {
                "1.00x REST", "1.05x ZOOMED", "AUTO-PULSE (60 FPS)"
            };
            dbg_printf(8, 20, zoom_mode > 0 ? COL_HIGHLIGHT : COL_NAME,
                       "State: %s (press 2nd to cycle)", z_labels[zoom_mode]);
            render_text("eZ80 fast_scale_row_trans + dirty rect", 8, 34, COL_BOX_EDGE);
        } else if (anim == 1) {
            render_text("Press 2nd to trigger HOP bounce", 8, 20, COL_HIGHLIGHT);
        } else {
            dbg_printf(8, 20, is_active ? COL_HIGHLIGHT : COL_NAME,
                       "State: %s (press 2nd to toggle)",
                       is_active ? "SUNK (1.06)" : "NORMAL");
        }

        render_text("Up/Dn: anim  L/R: sprite  2nd: trigger  Mode: back",
                    8, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            break;
        }
        if (in.up || in.down) {
            anim = (uint8_t)((anim + (in.up ? 1u : 2u)) % 3u);
            is_active = false;
            zoom_mode = 0;
            render_invalidate_scene();
        }
        if ((in.left && sprite > 0) || in.right) {
            sprite = in.left ? (uint16_t)(sprite - 1u) : (uint16_t)(sprite + 1u);
            render_invalidate_scene();
        }
        if (in.advance) {
            if (anim == 0) {
                zoom_mode = (uint8_t)((zoom_mode + 1) % 3);
                is_active = (zoom_mode != 0);
                last_pulse = clock();
            } else if (anim == 1) {
                scene.actors[0].show_seq++;
                is_active = true;
            } else {
                is_active = !is_active;
            }
        }
    }

    /* This scene's actor/plate state is entirely local to this screen --
     * force the next real render_scene_lazy() (the story's own idle/
     * typewriter loop) to do a genuine full redraw instead of trusting
     * whatever this left the draw buffer holding. */
    free(scene_p);
#undef scene
    render_invalidate_scene();
}

/** Debug menu's external-CG test: points the real draw_background() path
 * (which already transparently upgrades to a full-res cgpack read when one's
 * available -- see assets_scene()/cgpack_read_pixels()) at a caller-picked
 * scene id, and shows the live USB/pack status alongside it. No separate
 * "try loading the pack" step of its own -- that's the whole point, this
 * exercises the exact path a real CG scene draw already goes through. */
static __attribute__((noinline)) void run_debug_cg_test(void)
{
    static const char *const status_names[4] = {
        "no USB", "no drive", "wrong pack (BUILD.ID mismatch)", "READY (full-res)",
    };
    uint8_t bg = 0;
    input_t in;

    for (;;) {
        cgpack_poll(); /* pick up a drive plugged/unplugged mid-test */

        render_apply_palette(assets_scene_palette(bg));
        render_debug_bg_preview(bg);
        dbg_printf(8, 4, COL_WHITE, "bg id: %u   is_cg: %s", bg,
                   assets_debug_is_cg(bg) ? "yes" : "no");
        dbg_printf(8, 18, COL_WHITE, "cgpack: %s", status_names[cgpack_status()]);
        render_text("Left/Right: bg id   Mode: back", 8, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            render_apply_palette(assets_scene_palette(VN_NO_SPRITE));
            render_invalidate_scene();
            return;
        }
        if (in.left) {
            bg--;
        }
        if (in.right) {
            bg++;
        }
    }
}

/** Debug menu: interactive browser for composite CG scenes with facial expression
 * overlays, alternate base poses, and additive detail layers across all character
 * families (s_cg2, n_cg3, n_cg2, n_cg1, y_cg1, y_cg2, y_cg3). Verifies private
 * DCGPAL palettes, seamless composition, and absence of black box backgrounds. */
static __attribute__((noinline)) void run_debug_layered_cg_test(void)
{
    typedef struct {
        uint8_t     id;
        const char *family;
        const char *desc;
        const char *layers;
    } layered_cg_t;

    static const layered_cg_t cgs[] = {
        { 70,  "Sayori CG2", "base1 + exp2 (blushing)", "s_cg2_base1 + exp2" },
        { 11,  "Natsuki CG3", "base reading on floor", "n_cg3_base" },
        { 83,  "Natsuki CG2", "bg + base closet manga", "n_cg2_bg + base" },
        { 78,  "Natsuki CG1", "bg + base manga wall", "n_cg1_bg + base" },
        { 86,  "Yuri CG1",   "base reading on floor", "y_cg1_base" },
        { 90,  "Yuri CG2",   "bg + base closet tea", "y_cg2_bg + base" },
        { 17,  "Yuri CG3",   "base + exp1 chocolates", "y_cg3_base + exp1" },
    };
    const uint8_t count = (uint8_t)(sizeof(cgs) / sizeof(cgs[0]));
    uint8_t cur = 0;
    input_t in;

    for (;;) {
        const layered_cg_t *entry = &cgs[cur];
        uint8_t id = entry->id;

        render_apply_palette(assets_scene_palette(id));
        render_debug_bg_preview(id);

        /* CG info drawn in the lower letterbox area */
        dbg_printf(8, SCENE_H + 4, COL_NAME, "Layered CG [%u/%u] (ID %u)", cur + 1, count, id);
        dbg_printf(8, SCENE_H + 18, COL_WHITE, "%s: %s", entry->family, entry->desc);
        dbg_printf(8, SCENE_H + 32, COL_HIGHLIGHT, "Layers: %s", entry->layers);

        render_text("Left/Right: browse  Mode: back", 8, SCREEN_H - 12, COL_BOX_EDGE);

        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            render_apply_palette(assets_scene_palette(VN_NO_SPRITE));
            render_invalidate_scene();
            return;
        }
        if (in.left) {
            cur = (cur == 0) ? (uint8_t)(count - 1) : (uint8_t)(cur - 1);
        }
        if (in.right || in.advance) {
            cur = (uint8_t)((cur + 1) % count);
        }
    }
}

/** Debug menu's glitch-text render test: runs the real vn_debug_glitchtext()
 * (same charset, same PRNG draw OP_GLITCHTEXT itself uses) against a
 * throwaway local vm rather than the real story one -- glitch_buf and
 * rng_state are the only fields it touches, so a disposable vn_vm_t seeded
 * off clock() is enough, and unlike the animation test above there's no
 * scene state to invalidate afterward since nothing here ever calls
 * render_scene(). */
static __attribute__((noinline)) void run_debug_glitch_test(void)
{
    vn_vm_t *glitch_vm = calloc(1, sizeof(*glitch_vm));
    if (!glitch_vm) {
        return;
    }
    uint8_t hi = 20;
    input_t in;

    glitch_vm->rng_state = (uint32_t)clock() | 1;

    for (;;) {
        vn_debug_glitchtext(glitch_vm, hi, hi);

        render_backdrop(COL_BOX_FILL);
        render_text("Glitch text render test", 14, 8, COL_NAME);
        dbg_printf(14, 26, COL_WHITE, "length: %u", hi);
        /* Not wrapped -- a length past what one line holds just runs off
         * the right edge, which is fine for a debug tool checking the
         * character set/PRNG, not layout. */
        render_text(glitch_vm->glitch_buf, 14, 44, COL_WHITE);
        render_text("Left/Right: length   2nd: reroll   Mode: back",
                    14, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            free(glitch_vm);
            return;
        }
        if (in.left && hi > 0) {
            hi--;
        }
        if (in.right && hi < VN_GLITCH_MAX) {
            hi++;
        }
    }
}

/** Debug menu's "trigger chance events" screen: lists DDLC's random
 * `renpy.random.randint(0, N) == 0`-gated cosmetic events (ghost menu,
 * disclaimer-text swap, Monika's-eyes glitch, poem events, glitchtext, tear)
 * along with their real odds and implementation status. Real story state
 * (persistent.playthrough via VN_PLAYTHROUGH_VAR) is now persisted across
 * acts, so all listed events are genuinely reachable in-game. */
static __attribute__((noinline)) void run_debug_events_test(void)
{
    static const char *const lines[] = {
        "Ghost menu (1/64 per boot):",
        "  implemented -- Act 2 splash check",
        "Disclaimer text swap (1/4):",
        "  implemented -- Act 2 splash warning",
        "Monika's-eyes glitch:",
        "  real, gated on real story state",
        "Poem sticker/jumpscare events:",
        "  implemented -- see poem minigame",
        "Glitch text (glitchtext()):",
        "  implemented -- see the test above",
        "Tear glitch:",
        "  implemented -- see its own toggle",
    };
    input_t in;
    int y = 10;

    render_backdrop(COL_BOX_FILL);
    render_text("Trigger chance events", 14, y, COL_NAME);
    y += 18;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        render_text(lines[i], 14, y, COL_WHITE);
        y += 15;
    }
    render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
    render_present(TRANS_CUT);
    gfx_Wait();

    do {
        input_poll(&in);
    } while (!in.advance && !quit_requested);
}

/** Debug menu: tests and benchmarks the core active eZ80 assembly routines. */
static __attribute__((noinline)) void run_debug_asm_test(void)
{
    static const char *const names[3] = {
        "1. CG 2x Upscale",
        "2. 2D Rect Blit ",
        "3. Glitch Shift ",
    };
    input_t in;
    unsigned times[3];
    bool pass[3];

    for (;;) {
        uint8_t *fb = (uint8_t *)gfx_vbuffer;
        uint8_t *src = fb + 320u * 180u;
        clock_t start;

        for (uint8_t i = 0; i < 3; i++) pass[i] = true;

        /* 1. fast_cg_upscale_2x */
        for (uint16_t i = 0; i < 160u * 60u; i++) src[i] = (uint8_t)(i + 1u);
        start = clock();
        for (uint8_t it = 0; it < 5; it++) fast_cg_upscale_2x(fb, src);
        times[0] = main_ticks_to_ms(clock() - start) / 5u;
        if (fb[0] != 1u || fb[321] != 1u) pass[0] = false;

        /* 2. fast_rect_blit */
        for (uint16_t i = 0; i < 32u * 32u; i++) src[i] = (uint8_t)(i + 7u);
        start = clock();
        for (uint8_t it = 0; it < 50; it++) fast_rect_blit(fb, 320, src, 32, 32, 32);
        times[1] = main_ticks_to_ms(clock() - start) / 50u;
        if (memcmp(fb, src, 32) != 0) pass[1] = false;

        /* 3. fast_row_shift */
        {
            uint8_t *shift_row = fb;
            uint8_t *scratch = src;
            for (uint16_t i = 0; i < 320; i++) {
                shift_row[i] = (uint8_t)i;
            }
            start = clock();
            for (uint16_t it = 0; it < 320; it++) {
                fast_row_shift(shift_row, scratch, 1);
            }
            times[2] = main_ticks_to_ms(clock() - start);
            if (shift_row[0] != 0u || shift_row[319] != 63u) {
                pass[2] = false;
            }
        }

        for (;;) {
            render_backdrop(COL_BOX_FILL);
            render_text("eZ80 ASM Optimization Tests", 14, 8, COL_NAME);
            for (uint8_t i = 0; i < 3; i++) {
                dbg_printf(14, (uint16_t)(30u + i * 20u),
                           pass[i] ? COL_WHITE : COL_HIGHLIGHT,
                           "%s: %s (%u ms)", names[i],
                           pass[i] ? "PASS" : "FAIL", times[i]);
            }
            render_text("[2nd] Re-run   Mode/Clear: back", 14, SCREEN_H - 18, COL_BOX_EDGE);
            render_present(TRANS_CUT);
            gfx_Wait();

            input_poll(&in);
            if (quit_requested || in.pause) return;
            if (in.advance) break;
        }
    }
}

/** Debug menu diagnostic: dumps the current scene's background id, whether
 * assets_debug_is_cg() thinks it's a CG (baked with its own private
 * palette, per DCGIDX), and the first few RGB565 entries of whatever
 * palette assets_scene_palette() actually hands back for it -- lets a
 * wrong-colors report be triaged on the spot (mislabeled CG id vs. a bad
 * bake vs. something else) instead of guessing from a screenshot alone. */
static __attribute__((noinline)) void run_debug_scene_info(vn_vm_t *vm)
{
    input_t in;

    render_backdrop(COL_BOX_FILL);
    render_text("Scene diagnostic", 14, 8, COL_NAME);

    uint8_t bg = vm->scene.background;
    dbg_printf(14, 24, COL_WHITE, "background id = %u", bg);
    dbg_printf(14, 38, COL_WHITE, "is_cg = %s", assets_debug_is_cg(bg) ? "TRUE" : "false");

    const uint16_t *pal = assets_scene_palette(bg);
    int y = 52;
    for (int i = 0; i < 8; i++) {
        dbg_printf(14, y, COL_WHITE, "pal[%d] = 0x%04X", i, pal[i]);
        y += 10;
    }

    render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
    render_present(TRANS_CUT);
    gfx_Wait();

    do {
        input_poll(&in);
    } while (!in.advance && !quit_requested);
}

/** Confirms before calling save_delete_all() -- real, permanent save erasure
 * (see save.h), not a toy. Defaults the cursor to "No" so accidentally
 * confirming past this screen can't happen with a single stray press. */
static __attribute__((noinline)) void run_debug_erase_confirm(void)
{
    static const char *const items[] = { "No", "Yes, erase everything" };
    uint8_t selected = 0;
    input_t in;

    for (;;) {
        render_backdrop(COL_BOX_FILL);
        render_text("Erase ALL saves?", 14, 12, COL_NAME);
        render_text("This cannot be undone.", 14, 30, COL_WHITE);
        render_list_menu(items, 2, selected, 20, 60, COL_WHITE, COL_HIGHLIGHT);
        render_text("2nd: choose   Mode: cancel", 14, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            return;
        }
        if (in.up || in.down) {
            selected = selected == 0 ? 1 : 0;
        }
        if (in.advance) {
            if (selected == 1) {
                save_delete_all();
            }
            return;
        }
    }
}

#define CHAPTER_MENU_ROWS 10

/** Debug menu's "Jump to chapter" submenu (src/assets.h's
 * assets_debug_chapter_*) -- scrolls a window of CHAPTER_MENU_ROWS over
 * however many DCHJMP shipped. 2nd/Enter warps @p vm straight to the picked
 * chapter's first line and returns true, so run_debug_menu() knows to close
 * out entirely rather than redisplay itself; Mode/Clear backs out with no
 * effect and returns false.
 *
 * The jump itself is a raw `vm->pc` assignment, no different from the
 * story's own OP_JUMP (see vn.c) -- it does not reset scene/actor state or
 * any variable, so whatever was on screen stays there until the target
 * chapter's own first Scene/Show statement corrects it, and any variable
 * (persistent.*, deleted-character flags, poem winner, ...) this chapter
 * would normally rely on keeps whatever value it already had. Resetting the
 * call stack (vm->sp = 0) is the one piece of cleanup this does do: without
 * it, a later OP_RETURN inside the target chapter could pop back to
 * whatever unrelated call site was on the stack before the jump. */
static __attribute__((noinline)) bool run_debug_chapter_menu(vn_vm_t *vm)
{
    uint8_t count = assets_debug_chapter_count();
    if (count == 0) {
        return false;
    }

    extern uint8_t render_row_scratch[SCREEN_W];
    char (*names)[24] = (char (*)[24])render_row_scratch;
    const char *items[CHAPTER_MENU_ROWS];
    uint8_t selected = 0, top = 0;
    input_t in;

    for (;;) {
        if (selected < top) {
            top = selected;
        } else if (selected >= (uint8_t)(top + CHAPTER_MENU_ROWS)) {
            top = (uint8_t)(selected - CHAPTER_MENU_ROWS + 1);
        }
        uint8_t visible = (uint8_t)(count - top);
        if (visible > CHAPTER_MENU_ROWS) {
            visible = CHAPTER_MENU_ROWS;
        }
        for (uint8_t i = 0; i < visible; i++) {
            assets_debug_chapter_name((uint8_t)(top + i), names[i], sizeof(names[i]));
            items[i] = names[i];
        }

        render_backdrop(COL_BOX_FILL);
        render_text("Jump to chapter", 14, 12, COL_NAME);
        render_list_menu(items, visible, (uint8_t)(selected - top), 14, 30, COL_WHITE, COL_HIGHLIGHT);
        render_text("2nd: jump   Mode: cancel", 14, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            return false;
        }
        if (in.up) {
            selected = selected == 0 ? (uint8_t)(count - 1) : (uint8_t)(selected - 1);
        }
        if (in.down) {
            selected = (uint8_t)((selected + 1) % count);
        }
        if (in.advance) {
            vm->pc = assets_debug_chapter_pc(selected);
            vm->sp = 0;
            vm->scene.speaker = VN_SPEAKER_NONE;
            vm->scene.text    = "";
            vm->scene.background = VN_NO_SPRITE;
            vm->scene.pal_fx = VN_FX_NONE;
            vm->scene.box_style = 0;
            vm->scene.overlay_fx_mask = 0;
            vm->scene.layer_fx = VN_LAYER_NONE;
            vm->scene.layer_fx_param = 0;
            vm->scene.tear_on = false;
            vm->scene.window_hidden = false;
            vm->noise_enabled = false;
            for (int i = 0; i < VN_MAX_CHARS; i++) {
                vm->scene.actors[i].character = VN_NO_SPRITE;
            }
            noise_release();
            render_console_hide();
            render_console_clear();
            render_invalidate_scene();
            apply_scene_palette(&vm->scene);
            return true;
        }
    }
}

/** @p vm may be NULL: the Konami code is recognized from the title screen
 * too (see konami_check()), before vn_init() has run for this session, so
 * there's no live scene/vars[] yet to toggle. Items that need one (the tear/
 * window/deleted-character toggles, and the chapter jump below) are simply
 * omitted from the list in that case rather than touching uninitialized
 * state; everything else (the poem test, save erasure) works either way. */
static __attribute__((noinline)) const char *dbg_on_off(bool on)
{
    return on ? "ON" : "OFF";
}

static __attribute__((noinline)) void run_debug_menu(vn_vm_t *vm)
{
    enum {
        DBG_POEM, DBG_TEXT, DBG_TAGS, DBG_FONT, DBG_ANIM, DBG_CG, DBG_LAYERED_CG,
        DBG_GLITCH, DBG_EVENTS, DBG_ASM,
        DBG_SCENEINFO, DBG_TEAR, DBG_WINDOW, DBG_CHAPTERS, DBG_PERF,
        DBG_DEL_SAYORI, DBG_DEL_NATSUKI, DBG_DEL_YURI, DBG_DEL_MONIKA,
        DBG_ERASE, DBG_CLOSE, DBG_ACTION_MAX,
    };
    static const char *const cnames[4] = { "Sayori", "Natsuki", "Yuri", "Monika" };
    static uint8_t actions[DBG_ACTION_MAX];
    static const char *labels[DBG_ACTION_MAX];
    extern uint8_t render_row_scratch[SCREEN_W];
    char (*dyn)[28] = (char (*)[28])render_row_scratch;
    uint8_t count, selected = 0, top = 0;
    input_t in;

    for (;;) {
        uint8_t d = 0;
        count = 0;

        static const struct { uint8_t action; const char *label; } static_items[] = {
            { DBG_POEM, "Poem minigame (test)" },
            { DBG_TEXT, "Dialogue text render test" },
            { DBG_TAGS, "Dialogue [x] tags test" },
            { DBG_FONT, "Text font test" },
            { DBG_ANIM, "Animation & zoom test" },
            { DBG_CG, "External CG test" },
            { DBG_LAYERED_CG, "Layered CGs with overlays" },
            { DBG_GLITCH, "Glitch text render test" },
            { DBG_EVENTS, "Trigger chance events" },
            { DBG_ASM, "eZ80 ASM tests & demo" },
        };
        for (uint8_t i = 0; i < sizeof(static_items)/sizeof(static_items[0]); i++) {
            actions[count] = static_items[i].action;
            labels[count] = static_items[i].label;
            count++;
        }

#ifdef DDLC_PERF_OVERLAY
        actions[count] = DBG_PERF;
        sprintf(dyn[d], "Performance overlay: %s", dbg_on_off(perf_overlay_enabled()));
        labels[count++] = dyn[d++];
#endif
        if (vm) {
            actions[count] = DBG_SCENEINFO;
            labels[count++] = "Scene diagnostic";

            actions[count] = DBG_TEAR;
            sprintf(dyn[d], "Tear glitch: %s", dbg_on_off(vm->scene.tear_on));
            labels[count++] = dyn[d++];

            actions[count] = DBG_WINDOW;
            sprintf(dyn[d], "Window hidden: %s", dbg_on_off(vm->scene.window_hidden));
            labels[count++] = dyn[d++];

            if (assets_debug_chapter_count() > 0) {
                actions[count] = DBG_CHAPTERS;
                labels[count++] = "Jump to chapter...";
            }

            for (uint8_t ch = 0; ch < 4; ch++) {
                actions[count] = (uint8_t)(DBG_DEL_SAYORI + ch);
                sprintf(dyn[d], "Deleted %s: %s", cnames[ch],
                        dbg_on_off(vm->vars[VN_DELETED_VAR(ch)] != 0));
                labels[count++] = dyn[d++];
            }
        }

        actions[count] = DBG_ERASE;
        labels[count++] = "Erase all saves...";

        actions[count] = DBG_CLOSE;
        labels[count++] = "Close";

        if (selected >= count) {
            selected = (uint8_t)(count - 1);
        }

#define DBG_MENU_ROWS 10
        if (selected < top) {
            top = selected;
        } else if (selected >= top + DBG_MENU_ROWS) {
            top = (uint8_t)(selected - DBG_MENU_ROWS + 1);
        }
        uint8_t visible = (uint8_t)(count - top);
        if (visible > DBG_MENU_ROWS) {
            visible = DBG_MENU_ROWS;
        }
        render_backdrop(COL_BOX_FILL);
        render_text("Debug Menu", 14, 10, COL_NAME);
        render_list_menu(labels + top, visible, (uint8_t)(selected - top), 14, 30, COL_WHITE, COL_HIGHLIGHT);
        render_text("2nd: choose   Mode: close", 14, SCREEN_H - 18, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_poll(&in);
        if (quit_requested || in.pause) {
            if (vm) {
                apply_scene_palette(&vm->scene);
            } else {
                assets_use_title_palette(true);
            }
            return;
        }
        if (in.up) {
            selected = selected == 0 ? (uint8_t)(count - 1) : (uint8_t)(selected - 1);
        }
        if (in.down) {
            selected = (uint8_t)((selected + 1) % count);
        }
        if (!in.advance) {
            continue;
        }

        switch (actions[selected]) {
            case DBG_POEM:
                run_debug_poem_test();
                break;

            case DBG_TEXT:
                run_debug_text_test();
                break;

            case DBG_TAGS:
                run_debug_tags_test(vm);
                break;

            case DBG_FONT:
                run_debug_font_test();
                break;

            case DBG_ANIM:
                run_debug_anim_test();
                break;

            case DBG_CG:
                run_debug_cg_test();
                break;

            case DBG_LAYERED_CG:
                run_debug_layered_cg_test();
                break;

            case DBG_GLITCH:
                run_debug_glitch_test();
                break;

            case DBG_EVENTS:
                run_debug_events_test();
                break;

            case DBG_ASM:
                run_debug_asm_test();
                break;

#ifdef DDLC_PERF_OVERLAY
            case DBG_PERF:
                perf_overlay_toggle();
                break;
#endif
            case DBG_SCENEINFO:
                run_debug_scene_info(vm);
                break;

            case DBG_TEAR:
                if (vm->scene.tear_on) {
                    vm->scene.tear_on = false;
                } else {
                    /* Same defaults a bare `show screen tear()` compiles to
                     * -- see tools/compile_script.py's _TEAR_DEFAULTS. */
                    vm->scene.tear_on = true;
                    vm->scene.tear_chunks = 10;
                    vm->scene.tear_offset_min = 0;
                    vm->scene.tear_offset_max = 50;
                    vm->scene.tear_period_ms = 50;
                }
                break;

            case DBG_WINDOW:
                vm->scene.window_hidden = !vm->scene.window_hidden;
                break;

            case DBG_CHAPTERS:
                if (run_debug_chapter_menu(vm)) {
                    return;   /* jumped -- close the whole debug menu, not just this submenu */
                }
                break;

            case DBG_DEL_SAYORI:
            case DBG_DEL_NATSUKI:
            case DBG_DEL_YURI:
            case DBG_DEL_MONIKA: {
                uint8_t ch = (uint8_t)(actions[selected] - DBG_DEL_SAYORI);
                vm->vars[VN_DELETED_VAR(ch)] = !vm->vars[VN_DELETED_VAR(ch)];
                persist_save(vm); /* sticks past this session, like the real thing */
                break;
            }

            case DBG_ERASE:
                run_debug_erase_confirm();
                break;

            case DBG_CLOSE:
                if (vm) {
                    apply_scene_palette(&vm->scene);
                } else {
                    assets_use_title_palette(true);
                }
                return;
        }
    }
}
#endif

/** Block until any of the tracked keys goes down, or a quit is requested.
 * Keeps redrawing @p vm's scene each frame (render_scene_lazy(), so this
 * costs nothing once any zoom/hop/sink transition has settled) so a
 * still-animating Show finishes playing out even if the player is just
 * looking at an already fully-revealed line, not only during the
 * typewriter reveal.
 *
 * @p allow_pause gates Mode opening the pause menu here -- only true while
 * vn_run() is actually driving @p vm. The other caller (main()'s final
 * "hold the last frame" after vn_run() has already returned, story
 * finished or errored) must not offer it: a Load from the pause menu only
 * works by mutating @p vm and letting vn_step() pick the new pc back up on
 * its next call, and there is no next call once vn_run() has exited -- the
 * loaded scene would flash on screen and then just be discarded.
 */
static clock_t noise_started;
static bool noise_was_enabled;
static clock_t noise_next_frame;
/* Shared dialogue-box drawing keeps all host paths consistent. */
static void draw_dialogue_box(vn_vm_t *vm, const vn_scene_t *scene, size_t visible) {
    render_box(scene, speaker_display_name(vm, scene->speaker), scene->text, visible);
    /* Source Text displayables are persistent scene overlays, not dialogue.
     * No typewriter and no input wait; each slot survives until its Hide. */
    for (uint8_t slot = 0; slot < 2; ++slot) {
        if (!(scene->overlay_mask & (1u << slot))) continue;
        const char *text = vm->host->string(vm->host->ctx, scene->overlay_text[slot]);
        char line[48]; unsigned n = 0;
        int x = scene->overlay_x[slot], y = scene->overlay_y[slot];
        gfx_SetTextFGColor(COL_BLACK); gfx_SetTextBGColor(COL_TRANSPARENT); gfx_SetTextTransparentColor(COL_TRANSPARENT);
        while (*text && y < 232) {
            char c = *text++;
            if (c != '\n') line[n++] = c;
            if (c == '\n' || n == 44 || !*text) {
                line[n] = 0; gfx_PrintStringXY(line, x, y); y += 8; n = 0;
            }
        }
    }
    render_console_draw_step(NULL, 0);
}
static void noise_tick(vn_vm_t *vm, const vn_scene_t *scene, size_t visible) {
    if (!vm->noise_enabled) { noise_release(); noise_was_enabled=false; return; }
    if (!noise_was_enabled) { noise_started=clock(); noise_next_frame=noise_started; noise_was_enabled=true; }
    clock_t now=clock();
    if (now < noise_next_frame) return;
#ifdef __TICE__
    perf_overlay_set_vm(vm->chunk_id, (uint16_t)(vm->pc & 0xFFFFu), scene->background);
#endif
    perf_overlay_begin();
#ifdef __TICE__
    render_defer_palette(true);
#endif
    /* Only restore if render_timed_scene / render_scene actually redraws; when
     * the scene is settled or between motion ticks, noise_frame_* amortizes
     * 1/5 of the screen cells per frame into the off-screen back buffer. */
    if (!render_timed_scene(scene)) render_scene_lazy(scene);
    assets_sprite_cache_clear();
    if (noise_begin(scene->background)) {
        uint32_t ndt = (uint32_t)(now - noise_started);
#ifdef __TICE__
        unsigned nms = (unsigned)(((ndt >> 15) * 1000UL) + (((ndt & 0x7FFFUL) * 125UL) >> 12));
#else
        unsigned nms = (unsigned)(((uint64_t)ndt * 1000ULL) / CLOCKS_PER_SEC);
#endif
        if (scene->window_hidden || scene->text == NULL || scene->text[0] == '\0') {
            noise_frame(nms);
        } else {
            noise_frame_scene(nms);
        }
        perf_overlay_mark_rendered();
    }
    noise_end();
#ifdef __TICE__
    if (noise_frame_ready()) {
        draw_dialogue_box(vm, scene, visible);
        perf_overlay_end();
        perf_overlay_present_begin();
        gfx_SwapDraw();
        render_commit_palette();
        gfx_BlitScreen();
        perf_overlay_present_end();
    } else {
        /* Frames 1..4 accumulate 1/5 of static off-screen; never present partial work. */
        perf_overlay_end();
    }
    noise_next_frame += CLOCKS_PER_SEC/50;
    if (noise_next_frame <= clock()) noise_next_frame=clock()+CLOCKS_PER_SEC/50;
#else
    draw_dialogue_box(vm, scene, visible);
    perf_overlay_end();
    perf_overlay_present_begin();
    gfx_BlitBuffer();
    perf_overlay_present_end();
    noise_next_frame += CLOCKS_PER_SEC/20;
    if (noise_next_frame <= clock()) noise_next_frame=clock()+CLOCKS_PER_SEC/20;
#endif
}

static void wait_for_advance(vn_vm_t *vm, bool allow_pause)
{
    const vn_scene_t *scene = &vm->scene;
    input_t in;
    bool idle_drawn = false;

    do {
        input_poll(&in);
#ifdef DDLC_DEBUG_MENU
        if (debug_menu_requested) {
            debug_menu_requested = false;
            run_debug_menu(vm);
            idle_drawn = false;
            continue;
        }
#endif
        if (allow_pause && in.pause) {
            if (run_pause_menu(vm)) {
                returning_to_title = true;
                quit_requested = true;
                return;
            }
            idle_drawn = false;
            continue; /* resumed (or just loaded) -- redraw fresh next loop */
        }
        if (!quit_requested) {
            if (perf_overlay_page_dirty()) {
                render_invalidate_scene();
                idle_drawn = false;
            }
            if (vm->noise_enabled) {
                /* Effect tick owns scene, textbox and presentation. When its
                 * deadline has not arrived, keep the visible frame untouched. */
                noise_tick(vm, scene, SIZE_MAX);
                idle_drawn = false;
            } else {
                noise_tick(vm, scene, SIZE_MAX); /* release previous effect */
                if (!idle_drawn || !render_scene_is_settled(scene->background)) {
                    perf_overlay_set_vm(vm->chunk_id, (uint16_t)(vm->pc & 0xFFFFu), scene->background);
                    render_scene_lazy(scene);
                    draw_dialogue_box(vm, scene, SIZE_MAX);
                    render_present_box(scene);
                    idle_drawn = true;
                }
            }
            render_timed_fx_tick(scene);
            gfx_Wait();
        }
    } while (!in.advance && !quit_requested);
}

/* Must match the item order render_title_screen() draws (render.c). */
#define TITLE_NEW   0
#define TITLE_LOAD  1
#define TITLE_HELP  2
#define TITLE_QUIT  3
#define TITLE_COUNT 4

/** @p play_intro replays DDLC's entrance animation. Callers pass false when
 * coming back from a submenu (help, a cancelled load) -- sitting through the
 * intro every time you back out of a menu gets old fast. */
static uint8_t run_title_screen(bool play_intro, int16_t playthrough)
{
    uint8_t selected = 0;
    clock_t start = clock();

    /* When skipped (or on this replay's own skip keypress below), @p t jumps
     * straight past TITLE_INTRO_MS -- see render.h: it's real elapsed time,
     * not a frame count, so "already done" has to be a value, not a flag. The
     * offset keeps growing with clock() afterward, which is what keeps the
     * background scroll animating once the one-shot entrance is finished. */
    bool skipped = !play_intro;

    assets_use_title_palette(true);

    for (;;) {
        unsigned elapsed = main_ticks_to_ms(clock() - start);
        unsigned t = skipped ? TITLE_INTRO_MS + elapsed : elapsed;

        render_title_screen(selected, t, playthrough);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_t in;
        input_poll(&in);
        if (quit_requested) {
            assets_use_title_palette(false);
            return TITLE_QUIT;
        }
#ifdef DDLC_DEBUG_MENU
        if (debug_menu_requested) {
            debug_menu_requested = false;
            run_debug_menu(NULL);
            continue;
        }
#endif

        /* During the intro any key skips to the resting layout and is
         * swallowed, so the same press doesn't also pick a menu item. */
        if (!skipped && t < TITLE_INTRO_MS) {
            if (in.advance || in.up || in.down || in.pause) {
                skipped = true;
            }
            continue;
        }

        if (in.up) {
            selected = selected == 0 ? TITLE_COUNT - 1 : (uint8_t)(selected - 1);
        }
        if (in.down) {
            selected = (uint8_t)((selected + 1) % TITLE_COUNT);
        }
        if (in.advance) {
            assets_use_title_palette(false);
            return selected;
        }
    }
}

static void run_help_screen(void)
{
    static const char *const lines[] = {
        "2nd / Enter - advance, confirm",
        "Up / Down   - move selection",
        "Mode        - pause menu, cancel",
        "Clear       - quit",
    };

    for (;;) {
        render_backdrop(COL_BOX_FILL);
        render_text("Keybinds", 14, 12, COL_NAME);
        for (uint8_t i = 0; i < 4; i++) {
            render_text(lines[i], 14, 40 + i * 14, COL_WHITE);
        }
        render_text("2nd / Enter to return", 14, SCREEN_H - 20, COL_BOX_EDGE);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_t in;
        input_poll(&in);
        if (quit_requested || in.advance) {
            return;
        }
    }
}

/* ---------------------------------------------------------------------------
 * VM host callbacks
 * ------------------------------------------------------------------------ */

/* The name to show on the dialogue box's plate for @p speaker, or NULL for
 * narration.
 *
 * Read out of the story variables rather than a fixed table, because DDLC
 * treats a character's displayed name as plot state: script.rpyc opens with
 * s_name = "???" and y/n/m_name = "Girl 1"/"Girl 2"/"Girl 3", ch0 assigns
 * each real name at the moment she introduces herself, and Act 2 puts Monika
 * back to "???". Rendering a fixed table is why every character used to be
 * named from her very first line.
 *
 * Slot and character id are the same number by construction -- see
 * VN_NAME_VAR and compile_script.py's Compiler.NAME_VARS. The literal table
 * is the fallback for a bundle whose script never assigned a name (the
 * variable still holds a number, so assets_var_string() declines it), not
 * the normal path. */
static const char *speaker_display_name(const vn_vm_t *vm, uint8_t speaker)
{
    static const char *const fallback[] = { "Sayori", "Natsuki", "Yuri", "Monika" };

    if (speaker == VN_SPEAKER_NONE) {
        return NULL;              /* narration -- no plate at all */
    }
    if (speaker == VN_SPEAKER_PLAYER) {
        return player_name[0] != '\0' ? player_name : "MC";
    }
    if (speaker >= VN_MAX_CHARS) {
        return NULL;
    }

    const char *name = vm ? assets_var_string(vm->vars[VN_NAME_VAR(speaker)]) : NULL;
    if (name != NULL) {
        const char *p = name;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '\0') {
            return name;
        }
    }
    return fallback[speaker];
}

/* Dynamic tag substitution in dialogue text. Replaces Ren'Py runtime bracket
 * variables with their actual values:
 * - "[player]" / "[currentuser]" -> player_name
 * - "[basedir]"                 -> "DDLC"
 * - "[ch2_winner]"              -> interned string from VN_CH2_WINNER_VAR (default "Yuri")
 * - "[ch4_name]"                -> interned string from VN_CH4_NAME_VAR (default "Natsuki")
 * - "[currentname]"             -> interned string from VN_CURRENTNAME_VAR (default "Yuri")
 * - "[unfairto]"                -> interned string from VN_UNFAIRTO_VAR (default "Sayori")
 * - "[gtext]" / "[s_name]" / "[m_name]" / "[ntext]" -> vm->glitch_buf
 * Any unrecognized tag "[...]" is preserved verbatim.
 */
static const char *substitute_dialogue_tags(const vn_vm_t *vm, const char *s)
{
    static char buf[256];

    if (!s || !strchr(s, '[')) {
        return s; /* common case: zero-copy fast path */
    }

    size_t out_len = 0;
    const char *p = s;

    while (*p && out_len < sizeof(buf) - 1) {
        const char *open_bracket = strchr(p, '[');
        if (!open_bracket) {
            size_t rem = strlen(p);
            if (out_len + rem >= sizeof(buf)) {
                rem = sizeof(buf) - 1 - out_len;
            }
            memcpy(buf + out_len, p, rem);
            out_len += rem;
            break;
        }

        /* Copy literal text up to '[' */
        size_t prefix_len = (size_t)(open_bracket - p);
        if (out_len + prefix_len >= sizeof(buf)) {
            prefix_len = sizeof(buf) - 1 - out_len;
        }
        memcpy(buf + out_len, p, prefix_len);
        out_len += prefix_len;
        if (out_len >= sizeof(buf) - 1) {
            break;
        }

        const char *close_bracket = strchr(open_bracket + 1, ']');
        if (!close_bracket) {
            /* No closing bracket; copy remaining string and finish */
            size_t rem = strlen(open_bracket);
            if (out_len + rem >= sizeof(buf)) {
                rem = sizeof(buf) - 1 - out_len;
            }
            memcpy(buf + out_len, open_bracket, rem);
            out_len += rem;
            break;
        }

        size_t tag_len = (size_t)(close_bracket - (open_bracket + 1));
        const char *replacement = NULL;

        if (tag_len == 6 && strncmp(open_bracket + 1, "player", 6) == 0) {
            replacement = player_name;
        } else if (tag_len == 11 && strncmp(open_bracket + 1, "currentuser", 11) == 0) {
            replacement = player_name;
        } else if (tag_len == 7 && strncmp(open_bracket + 1, "basedir", 7) == 0) {
            replacement = "DDLC";
        } else if (tag_len == 10 && strncmp(open_bracket + 1, "ch2_winner", 10) == 0) {
            if (vm) {
                replacement = assets_var_string(vm->vars[VN_CH2_WINNER_VAR]);
            }
            if (!replacement || replacement[0] == '\0') {
                replacement = "Yuri";
            }
        } else if (tag_len == 8 && strncmp(open_bracket + 1, "ch4_name", 8) == 0) {
            if (vm) {
                replacement = assets_var_string(vm->vars[VN_CH4_NAME_VAR]);
            }
            if (!replacement || replacement[0] == '\0') {
                replacement = "Natsuki";
            }
        } else if (tag_len == 11 && strncmp(open_bracket + 1, "currentname", 11) == 0) {
            if (vm) {
                replacement = assets_var_string(vm->vars[VN_CURRENTNAME_VAR]);
            }
            if (!replacement || replacement[0] == '\0') {
                replacement = "Yuri";
            }
        } else if (tag_len == 8 && strncmp(open_bracket + 1, "unfairto", 8) == 0) {
            if (vm) {
                replacement = assets_var_string(vm->vars[VN_UNFAIRTO_VAR]);
            }
            if (!replacement || replacement[0] == '\0') {
                replacement = "Sayori";
            }
        } else if (tag_len == 6 && strncmp(open_bracket + 1, "s_name", 6) == 0) {
            replacement = (vm && vm->glitch_buf[0]) ? vm->glitch_buf : speaker_display_name(vm, 0);
        } else if (tag_len == 6 && strncmp(open_bracket + 1, "m_name", 6) == 0) {
            replacement = (vm && vm->glitch_buf[0]) ? vm->glitch_buf : speaker_display_name(vm, 3);
        } else if ((tag_len == 5 && strncmp(open_bracket + 1, "gtext", 5) == 0) ||
                   (tag_len == 5 && strncmp(open_bracket + 1, "ntext", 5) == 0)) {
            replacement = (vm && vm->glitch_buf[0]) ? vm->glitch_buf : "";
        }

        if (replacement) {
            size_t repl_len = strlen(replacement);
            if (out_len + repl_len >= sizeof(buf)) {
                repl_len = sizeof(buf) - 1 - out_len;
            }
            memcpy(buf + out_len, replacement, repl_len);
            out_len += repl_len;
        } else {
            /* Unrecognized tag: preserve "[tag]" verbatim */
            size_t full_tag_len = (size_t)(close_bracket + 1 - open_bracket);
            if (out_len + full_tag_len >= sizeof(buf)) {
                full_tag_len = sizeof(buf) - 1 - out_len;
            }
            memcpy(buf + out_len, open_bracket, full_tag_len);
            out_len += full_tag_len;
        }

        p = close_bracket + 1;
    }

    buf[out_len] = '\0';
    return buf;
}

static const char *host_string(void *ctx, uint16_t index)
{
    const vn_vm_t *vm = ctx;
    return substitute_dialogue_tags(vm, assets_string(index));
}

static void host_update(void *ctx, const vn_scene_t *scene, uint8_t trans)
{
    const vn_vm_t *vm = (const vn_vm_t *)ctx;
    if (vm) {
        perf_overlay_set_vm(vm->chunk_id, (uint16_t)(vm->pc & 0xFFFFu), scene->background);
    }
    const uint16_t *palette = render_filter_palette(
        scene, assets_scene_palette(scene->background));
    bool same_pal = render_palette_matches(palette);
    bool defer_pal = false;

    if (trans == TRANS_FADE) {
        render_fade_out();
        render_fade_retarget(palette);
    } else if (trans == TRANS_DISSOLVE && !same_pal) {
        render_dissolve_out();
        render_fade_retarget(palette);
    } else if (trans == TRANS_WIPE_LEFT && !same_pal) {
        render_wipe_curtain_out();
        render_apply_palette(palette);
    } else if (trans == TRANS_EYES_CLOSE) {
        render_eyes_close_anim();
        render_apply_palette(palette);
    } else {
        defer_pal = true;
    }

    if (defer_pal) {
        render_defer_palette(true);
    }
    render_scene(scene);
    if (defer_pal && !render_scene_used_motion()) {
        render_apply_palette(palette);
    }
    draw_dialogue_box(ctx, scene, SIZE_MAX);

    if (trans == TRANS_DISSOLVE && same_pal) {
        render_dissolve_bayer();
    } else if (trans == TRANS_WIPE_LEFT) {
        render_wipe_left_reveal();
    } else if (trans == TRANS_EYES_OPEN) {
        render_eyes_open_reveal();
    }

    render_present(trans);

    if (trans == TRANS_FADE) {
        render_fade_in();
    } else if (trans == TRANS_DISSOLVE && !same_pal) {
        render_dissolve_in();
    }
}

static size_t parse_dialogue_pacing(const char *src, char *dst, size_t dst_cap,
                                    bool *no_wait, uint16_t *wait_ms,
                                    size_t *fast_len, uint8_t *cps_step)
{
    size_t out = 0;
    *no_wait = false;
    *wait_ms = 0;
    *fast_len = 0;
    *cps_step = TYPE_SPEED;

    if (!src || dst_cap == 0) {
        if (dst_cap > 0) dst[0] = '\0';
        return 0;
    }

    for (const char *p = src; *p != '\0'; ++p) {
        uint8_t ch = (uint8_t)*p;
        if (ch == 0x01) {
            *no_wait = true;
        } else if (ch == 0x02 && p[1] != '\0') {
            uint8_t ds = (uint8_t)p[1];
            *wait_ms = (uint16_t)((ds > 0x20 ? ds - 0x20 : 1) * 100U);
            ++p;
        } else if (ch == 0x03) {
            *fast_len = out;
        } else if (ch == 0x04 && p[1] != '\0') {
            uint8_t st = (uint8_t)p[1];
            if (st > 0x20) *cps_step = st - 0x20;
            ++p;
        } else if (out + 1 < dst_cap) {
            dst[out++] = (char)ch;
        }
    }
    dst[out] = '\0';
    return out;
}

static void host_pause(void *ctx, uint32_t ms);

static void present_say_frame(vn_vm_t *vm, const vn_scene_t *scene, size_t visible)
{
    perf_overlay_set_vm(vm->chunk_id, (uint16_t)(vm->pc & 0xFFFFu), scene->background);
    if (vm->noise_enabled) {
        /* A new visible prefix must appear even before the idle deadline.
         * Still compose/present only once, never a clean frame then noise. */
        noise_next_frame = 0;
        noise_tick(vm, scene, visible);
    } else {
        noise_tick(vm, scene, visible);
        perf_overlay_frame_start();
        render_scene_lazy(scene);
        /* Nothing but render_box() touches the box rows on this path, so a
         * growing prefix can be appended rather than repainted. Not granted on
         * the noise path above, where the effect owns the whole frame. */
        render_box_allow_incremental(true);
        draw_dialogue_box(vm, scene, visible);
        render_present_box(scene);
    }
    render_timed_fx_tick(scene);
}

static void host_say(void *ctx, const vn_scene_t *scene)
{
    static char clean_text[256];
    vn_vm_t *vm = ctx;
    bool no_wait;
    uint16_t wait_ms;
    size_t fast_len;
    uint8_t cps_step;

    const size_t len = parse_dialogue_pacing(scene->text, clean_text,
                                             sizeof(clean_text), &no_wait,
                                             &wait_ms, &fast_len, &cps_step);
    vm->scene.text = clean_text;
    const bool lock_reveal = no_wait || vm->skip_locked;

    /* Typewriter reveal: interruptible on normal lines, but locked on {nw}
     * beats and whenever config.allow_skipping / config.skipping is False. */
    size_t visible = fast_len <= len ? fast_len : len;
    const size_t reveal_base = visible;
    const clock_t reveal_t0 = clock();
    (void)reveal_base;
    (void)reveal_t0;
    if (visible > 0 && visible == len && !quit_requested) {
        present_say_frame(vm, scene, SIZE_MAX);
        gfx_Wait();
    }

    while (visible < len && !quit_requested) {
        input_t in;
        input_poll(&in);
        if (!lock_reveal && in.advance) {
            break;
        }

#ifdef DDLC_TYPE_FRAME_STEP
        /* Legacy pacing (cps_step characters per presented frame); kept so a
         * build can be compared frame-for-frame against older ones. */
        visible += cps_step;
        if (visible > len) {
            visible = len;
        }
#else
        /* Reveal by elapsed time, not by frame count, so the speed no longer
         * depends on how long a frame takes to draw. TYPE_CPS_PER_STEP chars/s
         * per cps_step unit (default 4 -> 120 chars/s, the old average).
         * chars = ticks * rate / CLOCKS_PER_SEC as a shift: no divide. The tick
         * count is capped so the 32-bit product cannot wrap. */
        uint32_t ticks = (uint32_t)(clock() - reveal_t0);
        size_t target;
        if (ticks >= (1UL << 20)) {
            target = len;
        } else {
            uint32_t rate = (uint32_t)cps_step * TYPE_CPS_PER_STEP;
            if (rate > 4095UL) {
                rate = 4095UL;
            }
            target = reveal_base + (size_t)((ticks * rate) >> 15);
            if (target > len) {
                target = len;
            }
        }
        if (target <= visible) {
            continue; /* nothing new to show yet: skip the redraw entirely */
        }
        visible = target;
#endif

        present_say_frame(vm, scene, visible);
        gfx_Wait();
#ifdef DDLC_TYPE_FRAME_STEP
        /* Verification builds only: with the cheap incremental redraw a frame
         * no longer takes long enough to pace this legacy per-frame reveal, so
         * give every presented frame a guaranteed on-screen time. That keeps
         * frame-by-frame comparisons against older builds deterministic. */
        msleep(24);
#endif
    }

    if (wait_ms > 0 && !quit_requested) {
        present_say_frame(vm, scene, SIZE_MAX);
        bool prev_hard = vm->pause_hard;
        if (lock_reveal) {
            vm->pause_hard = true;
        }
        host_pause(vm, wait_ms);
        vm->pause_hard = prev_hard;
    }

    if (no_wait) {
        return;
    }

    wait_for_advance(vm, true);
}

static uint8_t host_menu(void *ctx, const vn_scene_t *scene,
                         const char *const *choices, uint8_t count)
{
    uint8_t selected = 0;

    if (scene->menu_mode == VN_MENU_FLASH) {
        render_scene(scene);
        render_menu(choices, count, 0);
        draw_dialogue_box(ctx, scene, SIZE_MAX);
        render_present(TRANS_CUT);
        host_pause(ctx, 220);
        return 0;
    }

    if (scene->menu_mode == VN_MENU_CONFIRM_OK) {
        for (;;) {
            render_scene(scene);
            draw_dialogue_box(ctx, scene, SIZE_MAX);
            if (count >= 2) {
                render_dialog_ok(choices[0], choices[1]);
            } else {
                render_pause_box(90, 68, 140, 46, COL_BOX_FILL, COL_BOX_EDGE);
                render_menu(choices, count, 0);
            }
            render_present(TRANS_CUT);
            gfx_Wait();

            input_t in;
            input_poll(&in);
            if (quit_requested || in.advance) {
                return 0;
            }
        }
    }

    clock_t pull_started = clock();
    for (;;) {
        render_scene(scene);
        render_menu(choices, count, selected);
        /* Whatever was last narrated/said stays up behind the menu, same as
         * host_update()'s own render_box() call -- matches real Ren'Py,
         * where a Menu's preceding Say line (or, for a menu with its own
         * caption text, that caption -- see compile_script.py's
         * _emit_Menu()) keeps showing while the choice is offered, rather
         * than the box going blank. Hardcoding an empty string here used to
         * lose that context for every menu in the game, not just ones with
         * an explicit caption. */
        draw_dialogue_box(ctx, scene, SIZE_MAX);
        render_present(TRANS_CUT);
        gfx_Wait();

        input_t in;
        input_poll(&in);

        if (quit_requested) {
            return 0;
        }
        if (in.up) {
            selected = selected == 0 ? (uint8_t)(count - 1) : (uint8_t)(selected - 1);
            pull_started = clock();
        }
        if (in.down) {
            selected = (uint8_t)((selected + 1) % count);
            pull_started = clock();
        }
        if (in.advance) {
            return selected;
        }
        if (scene->menu_mode == VN_MENU_RIGGED && selected + 1 < count &&
            main_ticks_to_ms(clock() - pull_started) >= 280) {
            selected++;
            pull_started = clock();
        }
    }
}

/* Compiles DDLC's own `pause(seconds)` helper (tools/compile_script.py's
 * pause() handling) -- a real dramatic beat in Acts 2/3, not a fixed frame
 * count: waits up to @p ms milliseconds, or until the player advances,
 * whichever comes first. @p ms == 0 means no timeout at all -- DDLC's bare
 * `pause()`, "wait for a click" -- matching splash_wait()'s ms==0 behavior
 * below (clock() - start is always < 0, so only the advance/quit checks can
 * end the loop).
 *
 * Only `advance` breaks it early, not up/down/pause -- those are menu-
 * navigation and pause-menu-open keys with no meaning mid-beat, and
 * reaching the pause menu from here isn't possible anyway (this callback
 * has no vm to hand it). */
static void host_pause(void *ctx, uint32_t ms)
{
    vn_vm_t *vm=ctx;
    clock_t start=clock();
    input_t in;
    bool unskippable = (ms > 0) &&
                       (vm->pause_hard || vm->skip_locked || vm->dismiss_pause_locked);
    for (;;) {
        input_poll(&in);
        if (quit_requested) break;
        if (!unskippable && in.advance) break;
        if (ms && main_ticks_to_ms(clock() - start) >= ms) break;
        if (vm->noise_enabled) {
            noise_tick(vm, &vm->scene, SIZE_MAX);
        } else if (!render_scene_is_settled(vm->scene.background)) {
            render_scene_lazy(&vm->scene);
            draw_dialogue_box(vm, &vm->scene, SIZE_MAX);
            render_present(TRANS_CUT);
        } else {
            noise_tick(vm, &vm->scene, SIZE_MAX);
        }
        render_timed_fx_tick(&vm->scene);
        gfx_Wait();
    }
    noise_end();
}

static bool host_quit(void *ctx)
{
    (void)ctx;
    return quit_requested;
}

/* Compiles DDLC's own `delete_all_saves()` call -- erases every save slot
 * for real, no undo. See vn.h's OP_DELETE_SAVES for why this exists at all
 * rather than being skipped like everything else this session left
 * unsupported. */
static void host_delete_saves(void *ctx)
{
    (void)ctx;
    save_delete_all();
}

/* Called by vn_step() whenever a Jump/Call/Return/Menu-pick target's chunk
 * differs from the one currently resident -- see vn.h's "Chunk-packed
 * addresses" and docs/FORMAT.md's "Chunking". */
static bool host_load_chunk(void *ctx, uint8_t chunk_id,
                            const uint8_t **code_out, size_t *code_size_out)
{
    (void)ctx;
    if (!assets_load_chunk(chunk_id)) {
        return false;
    }
    *code_out = assets_script(code_size_out);
    return true;
}

static uint8_t host_minigame(void *ctx, int16_t *s, int16_t *n, int16_t *y)
{
    const vn_vm_t *vm = (const vn_vm_t *)ctx;
    int16_t playthrough = vm ? vm->vars[VN_PLAYTHROUGH_VAR] : 0;
    int16_t chapter = vm ? vm->vars[VN_CHAPTER_VAR] : 0;
    int8_t ch1_choice_char = -1;
    if (vm && vm->vars[VN_CH1_CHOICE_VAR] >= VN_STR_BASE) {
        const char *choice = assets_var_string((uint16_t)vm->vars[VN_CH1_CHOICE_VAR]);
        if (choice) {
            if (strcmp(choice, "sayori") == 0) ch1_choice_char = 0;
            else if (strcmp(choice, "natsuki") == 0) ch1_choice_char = 1;
            else if (strcmp(choice, "yuri") == 0) ch1_choice_char = 2;
        }
    }
    assets_sprite_cache_clear();
    return poem_run(s, n, y, playthrough, chapter, ch1_choice_char);
}

/* Compiles DDLC's own `try: renpy.file("../characters/X.chr")
 * except: renpy.jump(...)` idiom -- see vn.h's OP_CHAR_CHECK. */
static bool host_char_present(void *ctx, uint8_t character)
{
    (void)ctx;
    return chars_present(character);
}

/* Compiles DDLC's own `delete_character(name)` helper for real -- see
 * vn.h's OP_CHAR_DELETE. */
static void host_char_delete(void *ctx, uint8_t character)
{
    (void)ctx;
    chars_delete(character);
}

/* A real `renpy.quit()` -- see vn.h's OP_QUIT. quit_requested is the same
 * "unwind everything and exit" flag every other quit path already sets
 * (see its own top-of-file comment); vn_run() itself still just returns
 * VN_FINISHED either way, so every caller has to check this afterward,
 * same as they already do for every other quit source. */
static void host_request_quit(void *ctx)
{
    (void)ctx;
    quit_requested = true;
}

static void host_show_poem(void *ctx, uint8_t poem_id)
{
    const vn_vm_t *vm = (const vn_vm_t *)ctx;
    assets_sprite_cache_clear();
    poem_view(poem_id);
    render_invalidate_scene();
    if (vm) {
        apply_scene_palette(&vm->scene);
    }
}

static void host_credits(void *ctx, uint8_t stage, bool clearall,
                         uint16_t clear_mask, const uint8_t *scenes)
{
    (void)ctx;
    assets_sprite_cache_clear();
    credits_run(stage, clearall, clear_mask, scenes, player_name);
}

static void host_console(void *ctx, uint8_t op, const char *cmd, const char *out)
{
    vn_vm_t *vm = ctx;
    if (op == VN_CONSOLE_HIDE) {
        render_console_hide();
        return;
    }
    if (op == VN_CONSOLE_CLEAR) {
        render_console_clear();
        return;
    }

    bool clr = (op == VN_CONSOLE_SHOW_CLR);
    render_console_set(cmd, NULL, clr);
    if (!vm || quit_requested) {
        render_console_set(cmd, out, false);
        return;
    }

    size_t len = cmd ? strlen(cmd) : 0;
    for (size_t vis = 1; vis <= len && !quit_requested; vis += 2) {
        input_t in;
        input_poll(&in);
        if (in.advance) {
            break;
        }
        render_scene(&vm->scene);
        draw_dialogue_box(vm, &vm->scene, SIZE_MAX);
        render_console_draw_step(cmd, vis);
        render_present(TRANS_CUT);
        gfx_Wait();
        msleep(20);
    }

    render_console_set(NULL, out, false);
    if (!quit_requested) {
        render_scene(&vm->scene);
        draw_dialogue_box(vm, &vm->scene, SIZE_MAX);
        render_present(TRANS_CUT);
        host_pause(vm, 250);
    }
}

/* .ctx is set to &vm once, in main(), after vm exists -- host_say needs it
 * to reach the pause menu (see wait_for_advance). */
static vn_host_t host = {
    .string     = host_string,
    .say        = host_say,
    .menu       = host_menu,
    .update     = host_update,
    .pause      = host_pause,
    .quit       = host_quit,
    .load_chunk = host_load_chunk,
    .minigame   = host_minigame,
    .resolve_label = assets_resolve_label,
    .delete_saves  = host_delete_saves,
    .char_present  = host_char_present,
    .char_delete   = host_char_delete,
    .request_quit  = host_request_quit,
    .show_poem     = host_show_poem,
    .credits       = host_credits,
    .console       = host_console,
    .ctx        = NULL,
};

/* ---------------------------------------------------------------------------
 * Startup splash: Team Salvato's logo. Plays once before the title screen
 * ever shows. Any key skips ahead; Clear quits like everywhere else.
 *
 * DDLC's own content-warning/age-consent screens (the real "tos"/"tos2" art,
 * with the real narrated warning text and the real "I agree." Menu) are NOT
 * hand-built here -- they're real script.rpyc/splash.rpyc content, compiled
 * and run normally via run_splashscreen_check()'s label splashscreen, right
 * after this. A hand-built approximation of them used to live here too
 * (plain white backgrounds with hand-typed text) from before that content
 * compiled correctly; removed once it did, since showing both back to back
 * meant every warning appeared twice. See tools/compile_script.py's
 * _emit_Label "splashscreen" case for what that label does and doesn't
 * compile (it stops before the part that would *also* duplicate the title
 * screen).
 * ------------------------------------------------------------------------ */

/* tools/import_game.py's do_compile() bakes this scene first and
 * unconditionally, specifically so its id is always 0 regardless of which
 * chapters get compiled -- see resolver.explicit_bg_scene(). (The poem
 * minigame's notebook background is baked separately, outside this scene id
 * space entirely -- see src/poem.c's assets_poem_bg().) */
#define SPLASH_LOGO_SCENE 0
#define SPLASH_HOLD_MS 1600

static bool splash_wait(unsigned ms)
{
    clock_t start = clock();
    uint32_t target_ticks = ((uint32_t)ms * (uint32_t)CLOCKS_PER_SEC) / 1000UL;

    for (;;) {
        input_t in;
        input_poll(&in);
        if (quit_requested) {
            return false;
        }
        if (in.advance || in.up || in.down || in.pause) {
            return true;
        }
        if (clock() - start >= target_ticks) {
            return true;
        }
        msleep(10);
    }
}

/** Fades in @p draw's result, holds (or waits for a skip), fades out.
 * Returns false on quit, in which case the caller should stop immediately
 * rather than proceeding to whatever screen would come next. */
static bool splash_screen(void (*draw)(void))
{
    render_fade_out();
    draw();
    render_present(TRANS_CUT);
    render_fade_in();

    return splash_wait(SPLASH_HOLD_MS);
}

static void draw_splash_logo(void)
{
    if (!assets_scene(SPLASH_LOGO_SCENE, (uint8_t *)gfx_vbuffer)) {
        render_backdrop(COL_WHITE);
    } else {
        gfx_SetColor(COL_WHITE);
        gfx_FillRectangle_NoClip(0, SCENE_H, SCREEN_W, SCREEN_H - SCENE_H);
    }
}


static const char *const act2_splash_messages[] = {
    "You are my sunshine,\nMy only sunshine",
    "I missed you.",
    "Play with me",
    "It's just a game, mostly.",
    "This game is not suitable for children\nor those who are easily disturbed?",
    "sdfasdklfgsdfgsgoinrfoenlvbd",
    "null",
    "I have granted kids to hell",
    "PM died for this.",
    "It was only partially your fault.",
    "This game is not suitable for children\nor those who are easily dismembered.",
    "Don't forget to backup Monika's character file."
};

static bool run_splash_warning(int16_t playthrough)
{
    const char *msg = NULL;
    /* 1 in 4 (25%) chance of eerie random splash disclaimer during Act 2 (playthrough == 2) */
    if (playthrough == 2 && (rand() % 4) == 0) {
        size_t idx = (size_t)(rand() % (sizeof(act2_splash_messages) / sizeof(act2_splash_messages[0])));
        msg = act2_splash_messages[idx];
    }

    render_fade_out();
    render_splash_warning(msg);
    render_present(TRANS_CUT);
    render_fade_in();

    return splash_wait(SPLASH_HOLD_MS);
}

static void run_splash_screens(void)
{
    splash_screen(draw_splash_logo);
}

/* ---------------------------------------------------------------------------
 * Player name entry
 *
 * DDLC asks for this once, right at the start of Act 1 (`renpy.input()`),
 * and every later "[player]" in dialogue substitutes it in. Typed directly
 * on the keypad rather than picked from a list: os_GetCSC() (ti/getcsc.h)
 * returns the OS's own keypad scancode, and its doc comment gives the exact
 * scancode -> letter table the OS uses for its own text-entry routines --
 * that's also the mapping printed above each key in ALPHA mode (MATH=A,
 * APPS=B, PRGM=C, ...), so typing a name here works the same way it would in
 * the TI-OS itself. Deliberately not mixed with input_poll()'s kb_Scan()
 * layer in the same loop -- both read the same hardware, but through
 * different APIs, and os_GetCSC() already reports Clear/Enter/Del as plain
 * scancodes, so there's nothing input_poll() would add here.
 * ------------------------------------------------------------------------ */

/* Verbatim from ti/getcsc.h's os_GetCSC() doc comment: index by scancode to
 * get the letter printed on that key in ALPHA mode, or NUL if it has none. */
static const char name_entry_keymap[] =
    "\0\0\0\0\0\0\0\0\0\0\"WRMH\0\0?[VQLG\0\0:ZUPKFC\0 YTOJEB\0\0XSNIDA\0\0\0\0\0\0\0\0";

static void run_name_entry(void)
{
    char name[NAME_MAX_LEN + 1];
    size_t len = 0;

    for (;;) {
        render_backdrop(COL_WHITE);
        render_text_centered("What is your name?", 60, COL_BLACK);

        char shown[NAME_MAX_LEN + 2];
        memcpy(shown, name, len);
        shown[len] = '_';
        shown[len + 1] = '\0';
        render_text_centered(shown, 100, COL_BLACK);

        render_text_centered("Type your name on the keypad", 140, COL_BOX_FILL);
        render_text_centered("Del erases, Enter confirms", 154, COL_BOX_FILL);
        render_present(TRANS_CUT);
        gfx_Wait();

        uint8_t key = os_GetCSC();
        if (!key) {
            continue;
        }
        if (key == sk_Clear) {
            quit_requested = true;
            return;
        }
        if (key == sk_Enter || key == sk_2nd) {
            if (len == 0) {
                continue; /* need at least one character */
            }
            name[len] = '\0';
            name_save(name);
            return;
        }
        if (key == sk_Del) {
            if (len > 0) {
                len--;
            }
            continue;
        }
        if (key < sizeof(name_entry_keymap)) {
            char c = name_entry_keymap[key];
            if (c >= 'A' && c <= 'Z' && len < NAME_MAX_LEN) {
                name[len++] = c;
            }
        }
    }
}

/* ------------------------------------------------------------------------ */

/** Plain OS-text screen so a missing/broken asset bundle is legible. Shows
 * *which* AppVar/step failed and, if the AppVar this failed on can still be
 * opened at all, its size on-calc -- the difference between "not found" and
 * "found but N bytes, not what was expected" points at two very different
 * bugs (a missing send vs a corrupt/truncated one, or a real loader bug).
 *
 * Called after render_init() has already put the LCD in 8bpp graphx mode
 * (see main()'s ordering comment), so this backs out of that first --
 * os_ClrHome()/os_PutStrFull() are text-mode OS routines. */
static void show_assets_error_screen(assets_status_t status)
{
    char line[32];
    uint8_t handle;

    render_end();
    os_ClrHome();
    os_PutStrFull("DDLC-CE: asset load failed.");
    os_NewLine();
    os_NewLine();
    os_PutStrFull(assets_status_str(status));
    os_NewLine();

    handle = ti_Open("DSCRIPT", "r");
    if (handle) {
        sprintf(line, "DSCRIPT size: %u", ti_GetSize(handle));
        ti_Close(handle);
    } else {
        sprintf(line, "DSCRIPT: not openable");
    }
    os_PutStrFull(line);
    os_NewLine();
    os_NewLine();

    os_PutStrFull("Send the AppVars from:");
    os_NewLine();
    os_PutStrFull("make bundle GAME_DIR=...");
    os_NewLine();
    os_NewLine();
    os_PutStrFull("(see docs/FORMAT.md)");
    while (!os_GetCSC()) {
        /* wait for a keypress */
    }
}

/** Runs `label splashscreen` once at launch -- today, just the ghost-menu
 * trigger check tools/compile_script.py curates out of DDLC's real
 * splash.rpyc (see its _emit_Label special case and docs/FORMAT.md's
 * "Debug menu"... "Character presence AppVars" neighbors for the fuller
 * picture). A one-shot mini vn_run() using @p vm -- main() hasn't vn_init'd
 * it for real play yet at the point this is called, so there's no story
 * position to disturb; the title loop below vn_init()s it fresh regardless
 * of whatever this leaves behind. Reuses the same global `host` so
 * OP_SCENE/pause/etc render exactly like any other moment in the story.
 *
 * A no-op if DSPLASH isn't present (splash.rpyc wasn't in this build's
 * --files selection, or this is an older build) -- see assets_splash_pc(). */
static void run_splashscreen_check(vn_vm_t *vm)
{
    uint32_t splash_pc;
    const uint8_t *code;
    size_t code_size;

    if (!assets_splash_pc(&splash_pc)) {
        return;
    }
    if (!assets_load_chunk(VN_CHUNK_ID(splash_pc))) {
        return;
    }
    code = assets_script(&code_size);
    vn_init(vm, code, code_size, &host, (uint32_t)clock());
    vm->pc       = splash_pc;
    vm->chunk_id = VN_CHUNK_ID(splash_pc);
    assets_apply_var_defaults(vm);
    persist_load(vm);
    vn_run(vm);
    persist_save(vm);
}

int main(void)
{
    vn_vm_t vm;
    const uint8_t *code;
    size_t code_size;
    assets_status_t status;
    uint32_t entry_pc;

    if (!chars_init()) {
        return 1; /* Leave the reset marker absent so the next launch retries. */
    }

    /* render_init() (gfx_Begin() + gfx_SetDrawBuffer()) must run before
     * assets_init() writes gfx_palette: gfx_Begin()'s docs say it should
     * run before any other graphx routine, and in practice a palette
     * write before it doesn't reliably stick -- observed on real
     * hardware/CEmu as a correctly-decompressed background (verified
     * against the reference ZX0 decompressor) rendering with wildly wrong
     * colors. */
    render_init();

    status = assets_init();
    if (status != ASSETS_OK) {
        show_assets_error_screen(status);
        return 1;
    }

    /* Never blocks, and failure here (no USB hardware/driver trouble) just
     * means the optional full-res CG pack stays unavailable for the whole
     * run -- same as a bundle shipping no CGs at all, see cgpack.h. */
    cgpack_init();

    entry_pc = assets_entry_pc();
    host.ctx = &vm;

    /* Initialize vm with variable defaults and persistent state early so
     * splashscreen checks (tos/s_kill_early/ghost_menu) and disclaimer have
     * persistent.playthrough before any splash graphics run. */
    memset(vm.vars, 0, sizeof(vm.vars));
    assets_apply_var_defaults(&vm);
    persist_load(&vm);

    /* 1. splash.rpyc boot checks: first-run TOS/consent, s_kill_early (sayori.chr
     * deleted -> early end & quit), and 1-in-64 Act 2 ghost menu roll. */
    run_splashscreen_check(&vm);
    if (quit_requested) {
        cgpack_end();
        render_end();
        return 0;
    }

    int16_t playthrough = vm.vars[VN_PLAYTHROUGH_VAR];

    /* 2. Team Salvato Logo Splash */
    run_splash_screens();
    if (quit_requested) {
        cgpack_end();
        render_end();
        return 0;
    }

    /* 3. Splash Warning: "This game is not suitable for children or those who are easily disturbed."
     * In Act 2 (playthrough == 2), there is a 1 in 4 chance of a corrupted variant. */
    run_splash_warning(playthrough);
    if (quit_requested) {
        cgpack_end();
        render_end();
        return 0;
    }

    /* The intro plays on the first visit and whenever the player comes back
     * out of the story, but not when they merely back out of a submenu. */
    bool play_intro = true;

    while (!quit_requested) {
        uint8_t choice = run_title_screen(play_intro, vm.vars[VN_PLAYTHROUGH_VAR]);
        play_intro = false;

        if (choice == TITLE_HELP) {
            run_help_screen();
            continue;
        }
        if (choice == TITLE_QUIT || quit_requested) {
            break;
        }

        if (choice == TITLE_NEW) {
            if (!name_exists()) {
                run_name_entry();
                if (quit_requested) {
                    break;
                }
            }
            name_load(player_name, sizeof(player_name));
        }

        /* Every "New Game"/"Continue" needs the entry chunk fresh and
         * resident: a previous session may have crossed into a different
         * chunk, and assets_load_chunk() frees the old buffer on every
         * swap, so code/code_size from before this loop (or from a prior
         * iteration) would be a stale, already-freed pointer by now -- see
         * docs/FORMAT.md's "Chunking". Unchecked: a chunk swap failing here
         * degrades the same way any other one does (vn_step()'s own bounds
         * check turns it into VN_ERR_BOUNDS on the first step), which is
         * the existing, accepted failure mode for every other
         * host_load_chunk() call site too -- see the Makefile's
         * BSSHEAP_HIGH and tools/compile_script.py's CHUNK_SIZE_BUDGET for
         * why this doesn't actually happen: together they keep every
         * compiled chunk's malloc() comfortably under the real heap
         * ceiling, entry chunk included. */
        assets_load_chunk(VN_CHUNK_ID(entry_pc));
        code = assets_script(&code_size);
        /* clock() varies with how long the player spent on the title screen
         * (or any prior screen this session), which is the only entropy
         * this platform readily offers -- see vn.h's vn_init() doc comment.
         * Not meant to be unpredictable against someone probing for it,
         * only different from one playthrough to the next. */
        vn_init(&vm, code, code_size, &host, (uint32_t)clock());
        vm.pc       = entry_pc;
        vm.chunk_id = VN_CHUNK_ID(entry_pc);
        /* Ren'Py's own `default` values (s_name = "Sayori", playthrough = 0,
         * ...) -- unconditionally, before checking TITLE_LOAD below: a
         * loaded save's save_load() call overwrites vars[] wholesale right
         * after this if it runs, so applying defaults first for every path
         * costs nothing on Load and is exactly right for New Game/Continue. */
        assets_apply_var_defaults(&vm);
        /* Persistent progress belongs to the installation. save_load()
         * reapplies it after restoring a snapshot's ordinary variables. */
        persist_load(&vm);

        if (choice == TITLE_LOAD) {
            uint8_t slot = run_slot_picker("Load Game", true);
            if (slot == 0) {
                continue; /* cancelled -- back to the title screen */
            }
            name_load(player_name, sizeof(player_name));
            if (!save_load(slot, &vm)) {
                continue; /* Never resume dangling code or dialogue after failure. */
            }
        }

        apply_scene_palette(&vm.scene);
        returning_to_title = false;
        vn_run(&vm);

        /* Flushes whatever changed this session (a route newly cleared, an
         * easter egg newly seen) back out -- right after vn_run() rather
         * than at the very end of main(), so it covers every way this can
         * end: the story finishing normally, the player quitting mid-story,
         * or returning to the title screen from the pause menu. vm is only
         * ever reached here once vn_init() has actually run for it, so
         * there's no uninitialized-vars[] risk from a player who quits
         * straight off the title screen without starting anything -- that
         * path never reaches this line, and correctly has nothing new to
         * persist anyway. */
        persist_save(&vm);

        if (returning_to_title) {
            quit_requested = false;
            returning_to_title = false;
            play_intro = true;
            continue;
        }
        if (quit_requested) {
            break;
        }

        /* Story finished or hit an error: hold the last frame so it stays
         * readable, then loop back to the title screen. */
        wait_for_advance(&vm, false);
        if (quit_requested) {
            break;
        }
    }

    cgpack_end();
    render_end();
    return 0;
}

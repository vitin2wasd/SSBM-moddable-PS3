// The PS3 menu: the pad thread runs it, the GP thread draws its picture with HSD's debug font when it changed,
// and the presents show that picture over the game (gx_rsx_set_screen).
#include "menu.h"

#include <stdio.h>
#include <string.h>

#include <dolphin/os.h>
#include <melee/gm/gm_1601.h>
#include <melee/gm/gm_16F1.h>
#include <melee/gm/gmmain_lib.h>
#include <melee/ty/toy.h>
#include <ps3_netplay.h>
#include <ps3_options.h>
#include <sysdolphin/baselib/hsd_3915.h>

#include "../dvd/dvd.h"
#include "../gx/backend.h"
#include "../os/sys.h"

#ifndef PS3_OPTIONS_PATH
#define PS3_OPTIONS_PATH "/dev_hdd0/game/MACE00001/USRDIR/options.txt"
#endif

// The rows are a multiple of 16 pixels (64 bytes), as the RSX's linear textures want.
#define IMG_W 400
#define IMG_H 272
#define CELL_W 10
#define LINE_H 18
#define MARGIN 12
#define LABEL_W 130
#define COL_W 60
#define STICK_DIR 48

#define COLOR_BORDER 0xFF6878A0u
#define COLOR_PANEL 0xD0101828u
#define COLOR_TITLE 0xFFFFD040u
#define COLOR_TEXT 0xFFFFFFFFu
#define COLOR_DIM 0xFFA0A8B8u
#define COLOR_CURSOR 0xFF3050A0u

enum { ROW_WIDESCREEN, ROW_UNLOCK, ROW_TAP_JUMP, ROW_CSTICK, ROW_CSTICK_1P, ROW_DPAD, ROW_DELAY, ROW_NETPLAY, ROWS };
enum { DIR_UP = 1, DIR_DOWN = 2, DIR_LEFT = 4, DIR_RIGHT = 8 };

Ps3Options ps3_options = {
    false, { true, true, true, true }, { false, false, false, false }, false, { false, false, false, false }, 2
};

static volatile bool open, in_match;
// UNLOCK ALL asked on the pad thread; the game thread runs it (ps3_menu_frame).
static volatile bool unlock_pending;
static volatile int row, col;
// The first content line shown when the list is longer than the menu.
static int scroll;
static const int row_lines[ROWS] = { 2, 3, 5, 6, 7, 8, 10, 11 };
#define VIEW_TOP_LINE 2
#define VIEW_BOTTOM_LINE 12
#define MODS_LINE 12
// NETPLAY: hosting or joining chosen with left and right; the host code being entered, and its digit under the cursor.
static volatile bool join_chosen, entering;
static volatile int digit;
static char digits[8] = { '0', '0', '0', '0', '0', '0', '0', '0' };
// Changes with the picture; the GP thread draws it again when it differs from drawn.
static volatile u32 serial = 1;
static u32 drawn;
static u32 image[IMG_W * IMG_H] __attribute__((aligned(128)));
static u16 held;
static u8 dirs;
static bool swallow, changed;

static void load_flags(bool* v, const char* s)
{
    int i;

    for (i = 0; i < 4 && (s[i] == '0' || s[i] == '1'); i++) {
        v[i] = s[i] == '1';
    }
}

static void load(void)
{
    FILE* f = fopen(PS3_OPTIONS_PATH, "r");
    char line[128], v[8];

    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        if (sscanf(line, "widescreen=%1s", v) == 1) {
            ps3_options.widescreen = v[0] == '1';
        } else if (sscanf(line, "tap_jump=%4s", v) == 1) {
            load_flags(ps3_options.tap_jump, v);
        } else if (sscanf(line, "cstick_tilts=%4s", v) == 1) {
            load_flags(ps3_options.cstick_tilts, v);
        } else if (sscanf(line, "cstick_1p=%1s", v) == 1) {
            ps3_options.cstick_1p = v[0] == '1';
        } else if (sscanf(line, "dpad_swap=%4s", v) == 1) {
            load_flags(ps3_options.dpad_swap, v);
        } else if (sscanf(line, "netplay_delay=%1s", v) == 1 && v[0] >= '0' && v[0] <= '7') {
            ps3_options.netplay_delay = v[0] - '0';
        }
    }
    fclose(f);
}

static void save_flags(FILE* f, const char* name, const bool* v)
{
    fprintf(f, "%s=%c%c%c%c\n", name, v[0] ? '1' : '0', v[1] ? '1' : '0', v[2] ? '1' : '0', v[3] ? '1' : '0');
}

static void save(void)
{
    FILE* f = fopen(PS3_OPTIONS_PATH, "w");

    if (f == NULL) {
        OSReport("menu: cannot write %s\n", PS3_OPTIONS_PATH);
        return;
    }
    fprintf(f, "widescreen=%c\n", ps3_options.widescreen ? '1' : '0');
    save_flags(f, "tap_jump", ps3_options.tap_jump);
    save_flags(f, "cstick_tilts", ps3_options.cstick_tilts);
    fprintf(f, "cstick_1p=%c\n", ps3_options.cstick_1p ? '1' : '0');
    save_flags(f, "dpad_swap", ps3_options.dpad_swap);
    fprintf(f, "netplay_delay=%d\n", ps3_options.netplay_delay);
    fclose(f);
}

static int total_rows(void)
{
    return ROWS + (int) ps3_dvd_mods_count() + (int) ps3_dvd_xdelta_count();
}

static int xdelta_head_line(int mods_n)
{
    return MODS_LINE + 1 + (mods_n > 0 ? mods_n : 1);
}

static int row_line(int r)
{
    int mods_n;

    if (r < ROWS) {
        return row_lines[r];
    }
    mods_n = (int) ps3_dvd_mods_count();
    if (r < ROWS + mods_n) {
        return MODS_LINE + 1 + (r - ROWS);
    }
    return xdelta_head_line(mods_n) + 1 + (r - ROWS - mods_n);
}

static int line_y(int line)
{
    return MARGIN + (line - scroll) * LINE_H;
}

static bool line_visible(int line)
{
    int y = line_y(line);

    return y >= MARGIN + VIEW_TOP_LINE * LINE_H && y + 14 <= MARGIN + 13 * LINE_H;
}

// Keeps the selected line inside the view and moves the view as needed.
static void keep_visible(int line)
{
    if (line < VIEW_TOP_LINE + scroll) {
        scroll = line - VIEW_TOP_LINE;
    } else if (line > VIEW_BOTTOM_LINE + scroll) {
        scroll = line - VIEW_BOTTOM_LINE;
    }
    if (scroll < 0) {
        scroll = 0;
    }
}

static void fill(int x, int y, int w, int h, u32 argb)
{
    int i, j;

    for (j = y; j < y + h; j++) {
        for (i = x; i < x + w; i++) {
            image[j * IMG_W + i] = argb;
        }
    }
}

// A glyph is 14 big-endian words of 16 2-bit pixels: 1 the outline, 2 a shade, 3 the colour.
static void text(int x, int y, const char* s, u32 argb)
{
    u32 shade = 0xFF000000u | ((argb >> 1) & 0x7F7F7Fu);

    for (; *s != '\0'; s++, x += CELL_W) {
        const u8* g = HSD_DebugFontAtlas[(u8) *s & 0x7F].data;
        int r, i;

        for (r = 0; r < 14; r++) {
            u32 w = (u32) g[r * 4] << 24 | (u32) g[r * 4 + 1] << 16 | (u32) g[r * 4 + 2] << 8 | g[r * 4 + 3];

            for (i = 0; i < 12 && x + i < IMG_W; i++) {
                u32 v = (w >> ((15 - i) * 2)) & 3;

                if (v != 0) {
                    image[(y + r) * IMG_W + x + i] = v == 1 ? 0xFF000000u : v == 2 ? shade : argb;
                }
            }
        }
    }
}

// The netplay row: the host code being entered, hosting or joining to choose, or the pairing's state.
static void draw_netplay(int x, int y)
{
    char v[24];
    int player, i;
    const char* why;
    const char* code = ps3_net_code();
    int state = ps3_net_state(&player, &why);

    if (entering) {
        for (i = 0; i < 8; i++) {
            char d[2] = { digits[i], '\0' };

            if (i == digit) {
                fill(x + 2 + i * CELL_W, y - 2, CELL_W + 2, LINE_H, COLOR_CURSOR);
            }
            text(x + 4 + i * CELL_W, y, d, COLOR_TEXT);
        }
    } else {
        if (row == ROW_NETPLAY) {
            fill(x, y - 2, 4 * COL_W - 4, LINE_H, COLOR_CURSOR);
        }
        if (state == PS3_NET_HOST) {
            // In two groups of four, easier to read out.
            snprintf(v, sizeof(v), code[0] != '\0' ? "CODE %.4s %.4s" : "HOSTING", code, code + 4);
        } else if (state == PS3_NET_PAIRED) {
            snprintf(v, sizeof(v), "PLAYER %d", player);
        } else if (state == PS3_NET_CONNECT) {
            snprintf(v, sizeof(v), "CONNECTING");
        } else {
            snprintf(v, sizeof(v), join_chosen ? "< JOIN >" : "< HOST >");
        }
        text(x + 4, y, v, COLOR_TEXT);
    }
    text(MARGIN, y + LINE_H, why, COLOR_DIM);
}

#define UNLOCK_ENTRIES 0x42
#define UNLOCK_EVENTS 50

// Trophies are left out: their region list is in TyDatai, loaded only on the game thread.
static bool all_unlocked(void)
{
    int i;

    if (!gm_80164ABC() || !gm_80164600()) {
        return false;
    }
    for (i = 0; i < UNLOCK_ENTRIES; i++) {
        if (!gmMainLib_8015D94C(i)) {
            return false;
        }
    }
    for (i = 0; i < UNLOCK_EVENTS; i++) {
        if (!gmMainLib_8015CEFC(i)) {
            return false;
        }
    }
    return true;
}

// gmMainLib_8015FA34's debug unlock without the notices, events 1-50 as cleared (the event list opens by clears),
// and this region's trophies as the game gives them. The card keeps it all at the game's next save.
static void unlock_all(void)
{
    int i;

    gm_80164F18();
    gm_8016468C();
    gm_8017297C();
    fn_8017280C();
    for (i = 0; i < UNLOCK_EVENTS; i++) {
        gmMainLib_8015CEB4(i);
    }
    Toy_803124BC();
    for (i = 0; i < TY_TROPHY_COUNT; i++) {
        if (Toy_80304CC8(i) && Toy_803048C0(i) == 0) {
            Toy_SetUnlockState(i, true);
        }
    }
    gm_801741FC();
}

static void fit_label(char* out, size_t size, const char* s)
{
    size_t max = LABEL_W / CELL_W;
    size_t len = strlen(s);

    if (max > size - 1) {
        max = size - 1;
    }
    if (len <= max) {
        memcpy(out, s, len + 1);
        return;
    }
    if (max > 2) {
        memcpy(out, s, max - 2);
        memcpy(out + max - 2, "..", 3);
    } else {
        memcpy(out, s, max);
        out[max] = '\0';
    }
}

static void draw(void)
{
    static const char* const labels[ROWS] = { "WIDESCREEN", "UNLOCK ALL", "TAP JUMP", "C-STICK", "C-STICK 1P",
                                              "D-PAD SWAP", "INPUT DELAY", "NETPLAY" };
    char port[3] = "P1", v[12];
    int r, c, y, mods_n = (int) ps3_dvd_mods_count();
    int xdelta_n = (int) ps3_dvd_xdelta_count();
    int xhead = xdelta_head_line(mods_n);

    fill(0, 0, IMG_W, IMG_H, COLOR_BORDER);
    fill(2, 2, IMG_W - 4, IMG_H - 4, COLOR_PANEL);
    text((IMG_W - 11 * CELL_W) / 2, MARGIN, "CONFIG MENU", COLOR_TITLE);
    if (line_visible(4)) {
        for (c = 0; c < 4; c++) {
            port[1] = (char) ('1' + c);
            text(MARGIN + LABEL_W + c * COL_W + 4, line_y(4), port, COLOR_DIM);
        }
    }
    for (r = 0; r < ROWS; r++) {
        y = line_y(row_lines[r]);
        if (!line_visible(row_lines[r])) {
            continue;
        }
        text(MARGIN, y, labels[r], COLOR_TEXT);
        if (r == ROW_NETPLAY) {
            draw_netplay(MARGIN + LABEL_W, y);
            continue;
        }
        if (r == ROW_DELAY || r == ROW_UNLOCK || r == ROW_CSTICK_1P) {
            if (r == ROW_UNLOCK) {
                snprintf(v, sizeof(v), unlock_pending ? "WAIT" : all_unlocked() ? "DONE" : "PRESS A");
            } else if (r == ROW_CSTICK_1P) {
                snprintf(v, sizeof(v), ps3_options.cstick_1p ? "ATTACK" : "CAMERA");
            } else {
                snprintf(v, sizeof(v), ps3_options.netplay_delay == 1 ? "1 FRAME" : "%d FRAMES",
                         ps3_options.netplay_delay);
            }
            if (r == row) {
                fill(MARGIN + LABEL_W, y - 2, 2 * COL_W - 4, LINE_H, COLOR_CURSOR);
            }
            text(MARGIN + LABEL_W + 4, y, v, COLOR_TEXT);
            continue;
        }
        for (c = 0; c < (r == ROW_WIDESCREEN ? 1 : 4); c++) {
            int x = MARGIN + LABEL_W + c * COL_W;
            const char* s = r == ROW_WIDESCREEN ? (ps3_options.widescreen ? "ON" : "OFF")
                            : r == ROW_TAP_JUMP ? (ps3_options.tap_jump[c] ? "ON" : "OFF")
                            : r == ROW_DPAD     ? (ps3_options.dpad_swap[c] ? "ON" : "OFF")
                                                : (ps3_options.cstick_tilts[c] ? "TILT" : "SMASH");

            if (r == row && (r == ROW_WIDESCREEN || c == col)) {
                fill(x, y - 2, COL_W - 4, LINE_H, COLOR_CURSOR);
            }
            text(x + 4, y, s, COLOR_TEXT);
        }
    }
    if (line_visible(MODS_LINE)) {
        text(MARGIN, line_y(MODS_LINE), "MODS", COLOR_TITLE);
    }
    if (mods_n == 0) {
        if (line_visible(MODS_LINE + 1)) {
            text(MARGIN, line_y(MODS_LINE + 1), "(NONE)", COLOR_DIM);
        }
    } else {
        for (r = 0; r < mods_n; r++) {
            int line = MODS_LINE + 1 + r;
            char name[256], label[20];
            bool on = false;
            int x;

            if (line > VIEW_BOTTOM_LINE + scroll) {
                break;
            }
            if (!line_visible(line) || !ps3_dvd_mods_get((u32) r, name, sizeof(name), &on)) {
                continue;
            }
            y = line_y(line);
            fit_label(label, sizeof(label), name);
            text(MARGIN, y, label, COLOR_TEXT);
            x = MARGIN + LABEL_W;
            if (ROWS + r == row) {
                fill(x, y - 2, COL_W - 4, LINE_H, COLOR_CURSOR);
            }
            text(x + 4, y, on ? "ON" : "OFF", COLOR_TEXT);
        }
    }
    if (line_visible(xhead)) {
        text(MARGIN, line_y(xhead), "XDELTA PATCHES", COLOR_TITLE);
    }
    if (xdelta_n == 0) {
        if (line_visible(xhead + 1)) {
            text(MARGIN, line_y(xhead + 1), "(NONE)", COLOR_DIM);
        }
    } else {
        for (r = 0; r < xdelta_n; r++) {
            int line = xhead + 1 + r;
            char name[256], label[20];
            bool on = false;
            int x;

            if (line > VIEW_BOTTOM_LINE + scroll) {
                break;
            }
            if (!line_visible(line) || !ps3_dvd_xdelta_get((u32) r, name, sizeof(name), &on)) {
                continue;
            }
            y = line_y(line);
            fit_label(label, sizeof(label), name);
            text(MARGIN, y, label, COLOR_TEXT);
            x = MARGIN + LABEL_W;
            if (ROWS + mods_n + r == row) {
                fill(x, y - 2, COL_W - 4, LINE_H, COLOR_CURSOR);
            }
            text(x + 4, y, on ? "ON" : "OFF", COLOR_TEXT);
        }
    }
    text(MARGIN, MARGIN + 13 * LINE_H,
         entering ? "UP/DOWN DIGIT   A JOIN   B BACK"
                  : row >= ROWS + mods_n ? "XDELTA: CHANGE CLOSES GAME"
                                         : "A CHANGE  B CLOSE  TRIANGLE REFRESH",
         COLOR_DIM);
}

// The GP thread, at each present. A change during the draw leaves serial ahead of drawn: the next one draws again.
// The netplay's own count changes as the pairing goes on.
static void screen(GxRsxScreen* out)
{
    u32 s = serial + ps3_net_serial();

    out->wide = ps3_options.widescreen;
    out->overlay.pixels = NULL;
    if (!open || in_match) {
        return;
    }
    if (s != drawn) {
        draw();
        drawn = s;
    }
    out->overlay.pixels = image;
    out->overlay.w = IMG_W;
    out->overlay.h = IMG_H;
    out->overlay.serial = drawn;
}

void ps3_menu_init(void)
{
    load();
    gx_rsx_set_screen(screen);
}

void ps3_menu_match(bool on)
{
    in_match = on;
}

void ps3_menu_frame(void)
{
    ps3_dvd_xdelta_boot_confirm();
    if (unlock_pending && !in_match) {
        unlock_all();
        unlock_pending = false;
        serial++;
    }
}

static void close_menu(void)
{
    open = false;
    entering = false;
    swallow = true;
    if (changed) {
        changed = false;
        save();
    }
}

static void toggle(int step)
{
    if (row == ROW_DELAY) {
        ps3_options.netplay_delay = (ps3_options.netplay_delay + step + 8) % 8;
    } else {
        bool* v = row == ROW_WIDESCREEN  ? &ps3_options.widescreen
                  : row == ROW_CSTICK_1P ? &ps3_options.cstick_1p
                  : row == ROW_TAP_JUMP  ? &ps3_options.tap_jump[col]
                  : row == ROW_DPAD      ? &ps3_options.dpad_swap[col]
                                         : &ps3_options.cstick_tilts[col];

        *v = !*v;
    }
    changed = true;
}

// Up and down change the hexadecimal digit under the cursor; A joins the host with that code.
static void enter_code(u16 down, u8 dir)
{
    static const char hex[] = "0123456789ABCDEF";

    if (dir & (DIR_UP | DIR_DOWN)) {
        int v = (int) (strchr(hex, digits[digit]) - hex);

        digits[digit] = hex[(v + ((dir & DIR_UP) ? 1 : 15)) % 16];
    } else if (dir & (DIR_LEFT | DIR_RIGHT)) {
        digit = (digit + ((dir & DIR_LEFT) ? 7 : 1)) % 8;
    } else if (down & PAD_BUTTON_A) {
        entering = false;
        ps3_net_join(digits);
    } else if (down & PAD_BUTTON_B) {
        entering = false;
    }
}

// NETPLAY with A: host or join as chosen; while hosting, joining or paired, it stops.
static void netplay(void)
{
    int player;
    const char* why;

    if (ps3_net_state(&player, &why) != PS3_NET_OFF) {
        ps3_net_cancel();
    } else if (join_chosen) {
        entering = true;
        digit = 0;
    } else {
        ps3_net_host();
    }
}

static void toggle_mod_row(int index)
{
    char name[256];
    bool on;

    if (ps3_dvd_mods_get((u32) index, name, sizeof(name), &on)) {
        ps3_dvd_mods_set((u32) index, !on);
    }
}

static void toggle_xdelta_row(int index)
{
    char name[256];
    bool on;

    if (ps3_dvd_xdelta_get((u32) index, name, sizeof(name), &on)) {
        ps3_dvd_xdelta_set((u32) index, !on);
        // The patch applies only at game start. Close the game so the player opens it again.
        close_menu();
        gp_stop();
        ps3_sys_exit();
    }
}

static void toggle_selected_row(void)
{
    int mods_n = (int) ps3_dvd_mods_count();
    int index = row - ROWS;

    if (index < mods_n) {
        toggle_mod_row(index);
    } else {
        toggle_xdelta_row(index - mods_n);
    }
}

static void refresh_mods(void)
{
    int total;

    ps3_dvd_mods_refresh();
    total = total_rows();
    if (row >= total) {
        row = total - 1;
    }
    if (row < 0) {
        row = 0;
    }
    keep_visible(row_line(row));
}

static void navigate(u16 down, u8 dir)
{
    int total = total_rows();

    if (entering) {
        enter_code(down, dir);
    } else if (down & PAD_BUTTON_Y) {
        refresh_mods();
    } else if (dir & DIR_UP) {
        row = (row + total - 1) % total;
        keep_visible(row_line(row));
    } else if (dir & DIR_DOWN) {
        row = (row + 1) % total;
        keep_visible(row_line(row));
    } else if (dir & (DIR_LEFT | DIR_RIGHT)) {
        if (row >= ROWS) {
            toggle_selected_row();
        } else if (row == ROW_WIDESCREEN || row == ROW_CSTICK_1P || row == ROW_DELAY) {
            toggle((dir & DIR_LEFT) ? -1 : 1);
        } else if (row == ROW_NETPLAY) {
            join_chosen = !join_chosen;
        } else if (row != ROW_UNLOCK) {
            col = (col + ((dir & DIR_LEFT) ? 3 : 1)) % 4;
        }
    } else if (down & PAD_BUTTON_A) {
        if (row >= ROWS) {
            toggle_selected_row();
        } else if (row == ROW_NETPLAY) {
            netplay();
        } else if (row == ROW_UNLOCK) {
            unlock_pending = true;
        } else {
            toggle(1);
        }
    } else {
        return;
    }
    serial++;
}

static u8 stick_dirs(const PADStatus* s)
{
    u8 d = 0;

    d |= ((s->button & PAD_BUTTON_UP) || s->stickY > STICK_DIR) ? DIR_UP : 0;
    d |= ((s->button & PAD_BUTTON_DOWN) || s->stickY < -STICK_DIR) ? DIR_DOWN : 0;
    d |= ((s->button & PAD_BUTTON_LEFT) || s->stickX < -STICK_DIR) ? DIR_LEFT : 0;
    d |= ((s->button & PAD_BUTTON_RIGHT) || s->stickX > STICK_DIR) ? DIR_RIGHT : 0;
    return d;
}

static void rest(PADStatus status[PAD_MAX_CONTROLLERS])
{
    int c;

    for (c = 0; c < PAD_MAX_CONTROLLERS; c++) {
        s8 err = status[c].err;

        memset(&status[c], 0, sizeof(status[c]));
        status[c].err = err;
    }
}

void ps3_menu_pad(PADStatus status[PAD_MAX_CONTROLLERS], bool select)
{
    u16 now = 0, down;
    u8 dir = 0, dir_down;
    int c;

    for (c = 0; c < PAD_MAX_CONTROLLERS; c++) {
        if (status[c].err == PAD_ERR_NONE) {
            now |= status[c].button;
            dir |= stick_dirs(&status[c]);
        }
    }
    down = now & ~held;
    dir_down = dir & ~dirs;
    held = now;
    dirs = dir;
    // GameCube pads have no Select.
    if ((now & PAD_TRIGGER_Z) && (down & PAD_BUTTON_UP)) {
        select = true;
    }
    // A demo match can start under the open menu.
    if (open && in_match) {
        close_menu();
    }
    if (!open) {
        if (!select || in_match) {
            // The buttons that closed the menu reach the game only after they are up.
            if (swallow && now != 0) {
                for (c = 0; c < PAD_MAX_CONTROLLERS; c++) {
                    status[c].button = 0;
                }
            } else {
                swallow = false;
            }
            return;
        }
        open = true;
        row = col = 0;
        scroll = 0;
        serial++;
    } else if (select || (down & PAD_BUTTON_START) || ((down & PAD_BUTTON_B) && !entering)) {
        close_menu();
    } else {
        navigate(down, dir_down);
    }
    rest(status);
}

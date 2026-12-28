/*
 * vicectl.c - vicectl: a unix-socket control channel for headless VICE.
 *
 * Written by
 *  Kernel Hive lab
 *
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

/*
    vicectl/1 - a SOCK_STREAM control channel on VICE_CTL_SOCK, so a host-side
    daemon can drive a HEADLESS VICE (no X server, no XTEST, no SDL) the way
    the Kernel Hive MAME stations are driven by the ctlsock OSD module.

    Shape deliberately copied from that module (protocol section below), so the
    daemon side is the same state machine:

        request   "<seq> VERB args\n"
        reply     "<seq> OK [detail]\n" | "<seq> ERR <code> <text>\n"
                  "<seq> DATA <text>\n" (zero or more, before the OK)
        banner    "vicectl/1 machine=... geometry=WxH keymap=<n> keys=<n>\n"

    THE ONE RULE (inherited): the socket thread parses lines and enqueues; the
    EMULATION thread applies. The socket thread never touches emulator state.
    The emulation-thread drain is vicectl_frame(), called once per emulated
    frame from vsync_do_vsync(). Frame pace is not a compromise here the way it
    was for MAME: every CBM machine scans its keyboard matrix from a raster IRQ,
    so an edge that lands inside a frame is indistinguishable from one that
    lands at its start, and a sub-frame timer would buy nothing.

    KEYS. Two verbs, two levels:

      KEY <0|1> <keysym> [mod]   host-key level. Feeds VICE's own
                                 keyboard_key_pressed()/_released() with an X11
                                 keysym, so the machine's loaded keymap (.vkm)
                                 resolves row/column, virtual shift, deshift,
                                 shift-lock and the C128 alternative set exactly
                                 as it does for a windowed VICE. This is the
                                 verb that makes a de-bridged station behave
                                 like the kiosk it replaces, because it reuses
                                 the very same keymap file.

      MKEY <0|1> <row> <col>     matrix level. keyboard_set_keyarr_any(), i.e.
                                 one bit of the emulated matrix, no keymap
                                 involved. Escape hatch for keys no keymap
                                 names (RESTORE, 40/80, joyport keypad) and for
                                 machines run without a keymap at all.

    Both ride ONE paced queue, because both end in the same matrix.

    PACING (the 2026-08-12 lesson, ported). A browser delivers a typed line as
    ONE burst; the guest scans its own matrix. So:
      - a field's RELEASE waits VICE_CTL_KEY_HOLD ms after its own press (a
        press+release inside one scan is invisible to the KERNAL);
      - a field's RE-PRESS waits VICE_CTL_KEY_GAP ms after its own release (two
        presses would otherwise merge into one);
      - VICE_CTL_KEY_EXCL=1 additionally serializes non-modifier presses: a
        press waits until no other non-modifier key is down. Modifiers are
        exempt by matrix position (key_is_modifier()), because a held shift is a
        level, not a keystroke. So is RESTORE: under the gate its press waited
        for RUN/STOP to come up, and RUN/STOP + RESTORE did nothing.
    Pacing is PER KEY, not global: a global slot is the ~6 keys/second ceiling
    that the MAME campaign had to remove.

    ORDER IS NOT ARRIVAL ORDER, AND IT IS NOT FREE-FOR-ALL EITHER. Two live
    defects came out of getting this wrong in each direction:

      - Strict arrival order DEADLOCKS. Real typing overlaps: the browser sends
        `A down, B down, A up, B up`, so under EXCL the deferred B-press waits
        on the A-release that sits BEHIND it in the same queue. Draining in
        strict order wedged the whole keyboard after ONE key.
      - Letting everything float MISPLACES THE SHIFT LEVEL. A browser sends a
        character's press and release milliseconds apart, so the release is
        almost always still inside its own HOLD dwell when the NEXT character's
        modifier press arrives. `2 down, 2 up, Shift down, + down` typed
        `1"+34` for `12+34`: Shift, exempt from the EXCL gate because a held
        shift is a level and not a keystroke, sailed past the deferred `2` UP
        and shifted a key that was still down.

    So a modifier edge is a BARRIER IN BOTH DIRECTIONS, and key_drain() gets its
    ordering from three barriers rather than from the queue order. See there.

    THE SHIFT LEVEL IS STAGED, NOT LATCHED WITH THE KEY (VICE_CTL_KEY_MOD_LEAD).
    VICE applies every host key event at its own random point 1-2 frames later,
    and a key whose keymap entry changes the emulated SHIFT (DESHIFT: `:` `*`
    `+` `@` are Shift+key on a US keyboard but unshifted on a VIC-20; VIRTUAL
    SHIFT: `'` `[` `]` the other way round) flips SHIFT and sets the key in ONE
    atomic copy of the matrix. The KERNAL reads the matrix column by column
    over ~1,000 cycles of its jiffy IRQ, so when that copy lands inside a scan
    the guest reads SHIFT from before it and the key from after it: `:` became
    `[` on the VIC-20 and C128 and `*` on the 8032, about once in 50. A real
    typist cannot produce that, because their Shift goes down tens of ms
    before the key. With a lead set, the module therefore keeps the host Shift
    level it PRESENTS to VICE apart from the visitor's: before a key press it
    presents the level that key needs (none for a deshift key, Shift for a
    virtual-shift key, the visitor's own otherwise) and holds the press until
    that level has been visible for the lead; after the keys are up it hands
    the visitor's level back. See shift_need() and key_drain().

    Redundant edges COALESCE against the queued state, not the applied one:
    browser auto-repeat resends keydown with no keyup and the CBM KERNAL does
    its own repeat from the held matrix bit.

    SAVEST/LOADST are ACKED WHEN THE SNAPSHOT HAPPENED, not when the line was
    parsed: they run from a CPU trap, because a snapshot taken from the frame
    callback saves stale CPU registers (see ctl_snapshot_trap below).

    LAMPS subscribes its connection to the activity lamps of the disk drives.
    After the OK comes one line per lamp, and one more on every change:
    "EV LAMP <fd0|fd1> <0|1>", with no sequence number. fd0 and fd1 are the two
    mechanisms of unit 8, or units 8 and 9. A 1541 dims its lamp by switching it
    fast; the line goes out when the lamp passes LAMP_LIT, not on every shade.
    It is told of the motions of the drives as well, for the sound of them:
    "EV DRIVE <ms> <fd0|fd1> motor <0|1> 0" and "EV DRIVE <ms> <fd0|fd1> step
    <half track it leaves> <-1|1>", <ms> being the machine's own time. A drive
    of the IEEE bus says "seek <track> <track>" instead, from and to.

    POINTER (VICE_CTL_PTR=geos, a C64 station that runs GEOS).

      PTR <x> <y> <w> <h> <buttons>   the visitor's pointer at x,y of a picture
                                      w by h, bit 0 of buttons the left button

    GEOS keeps its pointer's place in two variables, mouseXPos and mouseYPos,
    which its input driver moves by what the mouse on the control port did. PTR
    puts the place there, between two frames, as the driver would: the arrow is
    where the visitor points, with no counting of steps to go wrong. The button
    is the emulated mouse's own (-mouse -controlport1device 3), on the control
    port, and GEOS's driver reads it there. Nothing is written unless GEOS is in
    the machine AND the KERNAL ROM is out of the way (bit 1 of the 6510's port),
    which is how GEOS runs and BASIC never does: the same two addresses are
    BASIC's current line number.
    A button edge stays for VICE_CTL_PTR_HOLD frames, so a quick click is seen;
    moves between two edges coalesce to the last one.

    A mouse only ever says how far it went, and GEOS relies on that in two
    places where a visitor's absolute pointer needs help:

    - Opening a menu, GEOS puts its pointer on the first item, and shuts the menu
      as soon as the pointer is outside. The visitor's is still on the word that
      was clicked, so it is held back until it comes into the menu or goes
      somewhere else. A menu also takes the button held down all the way, as the
      Macintosh's do: let go on an item, that is a click there.
    - On an icon that is selected already, the deskTop takes the first press of a
      double click as picking the icon up and the second as laying it down. Such
      a pair gets the two clicks after it that open the icon.

    ENV (all optional; the gate is the only one that must be set):
      VICE_CTL_SOCK       listener path; unset/empty => this file does nothing
                          at all and the binary behaves exactly like upstream
      VICE_CTL_KEY_HOLD   press->release dwell, ms                       [60]
      VICE_CTL_KEY_GAP    release->re-press dwell, ms                    [60]
      VICE_CTL_KEY_EXCL   1 => serialize non-modifier presses             [0]
      VICE_CTL_KEY_MOD_LEAD  ms a key press waits after the shift level it
                          needs (or any other modifier edge) reached the
                          machine; enables shift staging. 0 = the pre-lead
                          engine, byte for byte                          [0]
      VICE_CTL_PTR        "geos" => the PTR verb works; the banner says so
      VICE_CTL_PTR_HOLD   frames a button edge stays                      [2]
      VICE_CTL_TRACE      1 => one line per applied edge on stderr        [0]
*/

#include "vice.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "interrupt.h"
#include "kbd.h"
#include "keyboard.h"
#include "keymap.h"
#include "lib.h"
#include "archdep.h"
#include "log.h"
#include "machine.h"
#include "machine-video.h"
#include "maincpu.h"
#include "mem.h"
#include "mousedrv.h"
#include "screenshot.h"
#include "sound.h"
#include "vsync.h"
#include "vicectl.h"

#define VICECTL_PROTO       "vicectl/1"
#define VICECTL_MAX_CONN    4
#define VICECTL_MAX_LINE    8192
#define VICECTL_MAX_OUT     (1 << 20)

/* X11 keysyms of the host modifiers we must track, so that a keymap entry
   flagged MAP_MOD_SHIFT / MAP_MOD_CTRL / MAP_MOD_RIGHT_ALT resolves the way it
   does under a real X keyboard. Numeric, not #included: this file must build
   with no X11 headers present. */
#define XKS_SHIFT_L     0xffe1
#define XKS_SHIFT_R     0xffe2
#define XKS_CONTROL_L   0xffe3
#define XKS_CONTROL_R   0xffe4
#define XKS_ALT_L       0xffe9
#define XKS_ALT_R       0xffea
#define XKS_ISO_LEVEL3  0xfe03

/* ------------------------------------------------------------------ state */

typedef struct ctl_cmd_s {
    struct ctl_cmd_s *next;
    int conn;               /* connection generation-checked index */
    unsigned int gen;
    char *seq;
    char *line;             /* verb + args */
} ctl_cmd_t;

typedef struct ctl_reply_s {
    struct ctl_reply_s *next;
    int conn;
    unsigned int gen;
    char *text;
} ctl_reply_t;

typedef enum { KEY_KIND_SYM = 0, KEY_KIND_MATRIX } key_kind_t;

typedef struct key_ent_s {
    struct key_ent_s *next;
    key_kind_t kind;
    long sym;               /* KEY_KIND_SYM */
    int row, col;           /* KEY_KIND_MATRIX */
    int val;
    int id;                 /* pacing identity */
    int conn;
    unsigned int gen;
    char *seq;
} key_ent_t;

typedef struct {
    int id;
    int in_use;
    int want;               /* last queued value */
    long down_frame;
    long up_frame;
    int down;               /* last applied value */
} key_state_t;

#define KEY_STATE_MAX 512

typedef struct {
    int fd;
    unsigned int gen;
    char in[VICECTL_MAX_LINE];
    size_t in_len;
    char *out;
    size_t out_len, out_cap;
} ctl_conn_t;

static int ctl_checked = 0;
static int ctl_on = 0;
static const char *ctl_path = NULL;

static int ctl_listen_fd = -1;
static pthread_t ctl_thread;
static int ctl_thread_running = 0;
static volatile int ctl_stop = 0;

static pthread_mutex_t ctl_lock = PTHREAD_MUTEX_INITIALIZER;
static ctl_cmd_t *ctl_cmd_head = NULL, *ctl_cmd_tail = NULL;
static ctl_reply_t *ctl_reply_head = NULL, *ctl_reply_tail = NULL;

static ctl_conn_t ctl_conns[VICECTL_MAX_CONN];

/* emulation-thread only below this line */
static long ctl_frame = 0;
static key_ent_t *ctl_key_head = NULL, *ctl_key_tail = NULL;
static key_state_t ctl_key_state[KEY_STATE_MAX];
static int ctl_mod = 0;                 /* KBD_MOD_* accumulated host modifiers */
static int ctl_excl_down = 0;           /* non-modifier keys currently down */
static long ctl_excl_up_frame = -100000;
static long ctl_hold_frames = 0, ctl_gap_frames = 0;
static long ctl_lead_frames = 0;        /* VICE_CTL_KEY_MOD_LEAD; 0 = no staging */
static int ctl_pres_shift = 0;          /* host Shift bits PRESENTED to VICE (staging) */
static long ctl_mod_edge_frame = -100000;   /* last modifier level the machine was given */
static long ctl_key_edge_frame = -100000;   /* last non-modifier edge applied */
static unsigned long ctl_c_staged = 0;
static int ctl_excl = 0;
static int ctl_trace = 0;
static unsigned long ctl_c_key = 0, ctl_c_coalesced = 0, ctl_c_err = 0;

#define LAMP_LIT 300                    /* of the 1000 that is full light */
#define LAMP_NUM 2
static int ctl_lamp[LAMP_NUM];
static struct { int on; unsigned int gen; } ctl_lamp_sub[VICECTL_MAX_CONN];

static log_t ctl_log = LOG_DEFAULT;

/* --------------------------------------------------------------- helpers */

static long env_long(const char *name, long dflt)
{
    const char *v = getenv(name);
    char *end = NULL;
    long r;

    if (v == NULL || *v == '\0') {
        return dflt;
    }
    r = strtol(v, &end, 10);
    if (end == NULL || *end != '\0') {
        return dflt;
    }
    return r;
}

int vicectl_enabled(void)
{
    if (!ctl_checked) {
        const char *p = getenv("VICE_CTL_SOCK");
        ctl_checked = 1;
        if (p != NULL && *p != '\0') {
            ctl_path = p;
            ctl_on = 1;
        }
    }
    return ctl_on;
}

/* ------------------------------------------------------- reply plumbing */

static void reply_push(int conn, unsigned int gen, const char *text)
{
    ctl_reply_t *r = lib_malloc(sizeof(ctl_reply_t));

    r->next = NULL;
    r->conn = conn;
    r->gen = gen;
    r->text = lib_strdup(text);

    pthread_mutex_lock(&ctl_lock);
    if (ctl_reply_tail != NULL) {
        ctl_reply_tail->next = r;
    } else {
        ctl_reply_head = r;
    }
    ctl_reply_tail = r;
    pthread_mutex_unlock(&ctl_lock);
}

static void reply_ok(int conn, unsigned int gen, const char *seq, const char *detail)
{
    char buf[512];

    /* Bound both fields explicitly. gcc cannot see that a caller's `detail`
       is short, so an unbounded %s here is a -Wformat-truncation warning on
       every build; the kernel-hive builder asserts a clean build, and a
       warning nobody can fix is a warning everybody learns to ignore. The
       clamps are far above any reply this module actually sends (the long
       payloads go through reply_data(), not here). */
    snprintf(buf, sizeof(buf), "%.64s OK%s%.400s\n", seq,
             (detail != NULL && *detail != '\0') ? " " : "",
             (detail != NULL) ? detail : "");
    reply_push(conn, gen, buf);
}

static void reply_err(int conn, unsigned int gen, const char *seq,
                      const char *code, const char *text)
{
    char buf[512];

    ctl_c_err++;
    snprintf(buf, sizeof(buf), "%s ERR %s %s\n", seq, code, text != NULL ? text : "");
    reply_push(conn, gen, buf);
}

static void reply_data(int conn, unsigned int gen, const char *seq, const char *text)
{
    char buf[1024];

    snprintf(buf, sizeof(buf), "%s DATA %s\n", seq, text);
    reply_push(conn, gen, buf);
}

/* --------------------------------------------------------------- lamps */

void vicectl_drive_led(unsigned int unit, unsigned int drive, unsigned int pwm)
{
    unsigned int n = unit + drive;
    int lit = pwm >= LAMP_LIT;
    char buf[32];
    int i;

    if (!vicectl_enabled() || n >= LAMP_NUM || ctl_lamp[n] == lit) {
        return;
    }
    ctl_lamp[n] = lit;
    snprintf(buf, sizeof(buf), "EV LAMP fd%u %d\n", n, lit);
    /* A connection that has gone keeps its row until its place is taken; its
       generation no longer matches, and the line is dropped. */
    for (i = 0; i < VICECTL_MAX_CONN; i++) {
        if (ctl_lamp_sub[i].on) {
            reply_push(i, ctl_lamp_sub[i].gen, buf);
        }
    }
}

void vicectl_drive_motion(unsigned long ms, unsigned int unit, const char *what, int a, int b)
{
    char buf[80];
    int i;

    if (!vicectl_enabled() || unit >= LAMP_NUM) {
        return;
    }
    snprintf(buf, sizeof(buf), "EV DRIVE %lu fd%u %s %d %d\n", ms, unit, what, a, b);
    for (i = 0; i < VICECTL_MAX_CONN; i++) {
        if (ctl_lamp_sub[i].on) {
            reply_push(i, ctl_lamp_sub[i].gen, buf);
        }
    }
}

static void do_lamps(int conn, unsigned int gen, const char *seq)
{
    char buf[32];
    int i;

    ctl_lamp_sub[conn].on = 1;
    ctl_lamp_sub[conn].gen = gen;
    reply_ok(conn, gen, seq, NULL);
    for (i = 0; i < LAMP_NUM; i++) {
        snprintf(buf, sizeof(buf), "EV LAMP fd%d %d\n", i, ctl_lamp[i]);
        reply_push(conn, gen, buf);
    }
}

/* --------------------------------------------------------- pacing state */

static key_state_t *key_state(int id)
{
    int i, free_slot = -1;

    for (i = 0; i < KEY_STATE_MAX; i++) {
        if (ctl_key_state[i].in_use && ctl_key_state[i].id == id) {
            return &ctl_key_state[i];
        }
        if (!ctl_key_state[i].in_use && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        return NULL;
    }
    memset(&ctl_key_state[free_slot], 0, sizeof(key_state_t));
    ctl_key_state[free_slot].in_use = 1;
    ctl_key_state[free_slot].id = id;
    ctl_key_state[free_slot].down_frame = -100000;
    ctl_key_state[free_slot].up_frame = -100000;
    return &ctl_key_state[free_slot];
}

/* Resolve a keysym to its matrix position through the machine's OWN keymap.
   Returns 1 and fills row/col when the keymap names it. Deliberately not
   keyboard_find_mapped_row_col(): that helper indexes keyconvmap[-1] when the
   symbol is unmapped. */
static int sym_to_rowcol(long sym, int *row, int *col)
{
    int i;

    if (keyconvmap == NULL) {
        return 0;
    }
    for (i = 0; i < keyconvmap_num_keys; i++) {
        if (keyconvmap[i].sym == sym) {
            *row = keyconvmap[i].row;
            *col = keyconvmap[i].column;
            return 1;
        }
    }
    return 0;
}

/* RESTORE is not in the matrix at all: it is a line to the NMI input, on rows
   the keymap marks as negative (and such a line never enters keyconvmap). The
   KERNAL never scans it, so it cannot merge with another key, and it only does
   its job while RUN/STOP is DOWN: the pacing treats it as a level. */
static int ent_is_restore(const key_ent_t *e)
{
    if (e->kind == KEY_KIND_SYM) {
        return e->sym == key_ctrl_restore1 || e->sym == key_ctrl_restore2;
    }
    return e->row == KBD_ROW_RESTORE_1 || e->row == KBD_ROW_RESTORE_2;
}

static int ent_is_modifier(const key_ent_t *e)
{
    int row, col;

    if (ent_is_restore(e)) {
        return 1;
    }
    if (e->kind == KEY_KIND_SYM) {
        switch (e->sym) {
            case XKS_SHIFT_L: case XKS_SHIFT_R:
            case XKS_CONTROL_L: case XKS_CONTROL_R:
            case XKS_ALT_L: case XKS_ALT_R: case XKS_ISO_LEVEL3:
                return 1;
            default:
                break;
        }
        if (sym_to_rowcol(e->sym, &row, &col)) {
            return key_is_modifier(row, col);
        }
        return 0;
    }
    return key_is_modifier(e->row, e->col);
}

static void track_host_mod(long sym, int pressed)
{
    int bit = 0;

    switch (sym) {
        case XKS_SHIFT_L:   bit = KBD_MOD_LSHIFT; break;
        case XKS_SHIFT_R:   bit = KBD_MOD_RSHIFT; break;
        case XKS_CONTROL_L: bit = KBD_MOD_LCTRL; break;
        case XKS_CONTROL_R: bit = KBD_MOD_RCTRL; break;
        case XKS_ALT_L:     bit = KBD_MOD_LALT; break;
        case XKS_ALT_R:
        case XKS_ISO_LEVEL3: bit = KBD_MOD_RALT; break;
        default: return;
    }
    if (pressed) {
        ctl_mod |= bit;
    } else {
        ctl_mod &= ~bit;
    }
}

/* --------------------------------------------------------- shift staging */

#define CTL_SHIFT_BITS (KBD_MOD_LSHIFT | KBD_MOD_RSHIFT)

static int sym_is_host_shift(long sym)
{
    return sym == XKS_SHIFT_L || sym == XKS_SHIFT_R;
}

/* Present `want` (KBD_MOD_LSHIFT/RSHIFT bits) as the host Shift state VICE
   sees. Only ever called between key presses, never in the frame of one. */
static void shift_present(int want, long why_sym)
{
    int diff = want ^ ctl_pres_shift;

    if (diff & KBD_MOD_LSHIFT) {
        if (want & KBD_MOD_LSHIFT) {
            keyboard_key_pressed(XKS_SHIFT_L, ctl_mod);
        } else {
            keyboard_key_released(XKS_SHIFT_L, ctl_mod);
        }
    }
    if (diff & KBD_MOD_RSHIFT) {
        if (want & KBD_MOD_RSHIFT) {
            keyboard_key_pressed(XKS_SHIFT_R, ctl_mod);
        } else {
            keyboard_key_released(XKS_SHIFT_R, ctl_mod);
        }
    }
    if (ctl_trace) {
        fprintf(stderr, "VICECTL frame=%ld stage shift 0x%x -> 0x%x for %ld\n",
                ctl_frame, (unsigned)ctl_pres_shift, (unsigned)want, why_sym);
    }
    ctl_pres_shift = want;
    ctl_mod_edge_frame = ctl_frame;
    ctl_c_staged++;
}

/* The host Shift level the machine must see while this key is down: the
   keymap entry VICE will pick (same lookup, same host modifiers) decides.
   A DESHIFT key wants none, a VIRTUAL_SHIFT key wants one (the visitor's if
   they hold one, Shift_L otherwise), anything else wants the visitor's own.
   VICE then finds the level already in place when the key lands, so its own
   virtual-shift/deshift logic changes nothing in the key's latch. */
static int shift_need(const key_ent_t *e)
{
    int vis = ctl_mod & CTL_SHIFT_BITS;
    int flags;

    if (e->kind != KEY_KIND_SYM) {
        return ctl_pres_shift;  /* MKEY names a matrix cell, not a level */
    }
    flags = keyboard_keysym_shift_flags(e->sym, ctl_mod);
    if (flags < 0) {
        return vis;
    }
    if (flags & DESHIFT_SHIFT) {
        return 0;
    }
    if (flags & VIRTUAL_SHIFT) {
        return vis ? vis : KBD_MOD_LSHIFT;
    }
    return vis;
}

/* ------------------------------------------------------------ key queue */

static void key_enqueue(key_ent_t *e)
{
    key_state_t *st = key_state(e->id);

    if (st != NULL && st->want == e->val) {
        ctl_c_coalesced++;
        reply_ok(e->conn, e->gen, e->seq, "coalesced");
        lib_free(e->seq);
        lib_free(e);
        return;
    }
    if (st != NULL) {
        st->want = e->val;
    }
    e->next = NULL;
    if (ctl_key_tail != NULL) {
        ctl_key_tail->next = e;
    } else {
        ctl_key_head = e;
    }
    ctl_key_tail = e;
}

static void key_queue_flush(void)
{
    key_ent_t *e = ctl_key_head, *next;

    while (e != NULL) {
        next = e->next;
        lib_free(e->seq);
        lib_free(e);
        e = next;
    }
    ctl_key_head = ctl_key_tail = NULL;
}

static void key_apply(key_ent_t *e)
{
    if (e->kind == KEY_KIND_SYM && ctl_lead_frames > 0 && sym_is_host_shift(e->sym)) {
        /* staging: the visitor's Shift is a LEVEL the next press asks for
           (shift_need), handed to VICE by shift_present(), never directly */
        track_host_mod(e->sym, e->val);
        if (ctl_trace) {
            fprintf(stderr, "VICECTL frame=%ld visitor shift %ld val=%d mod=0x%x\n",
                    ctl_frame, e->sym, e->val, (unsigned)ctl_mod);
        }
        return;
    }
    if (e->kind == KEY_KIND_SYM) {
        track_host_mod(e->sym, e->val);
        if (e->val) {
            keyboard_key_pressed(e->sym, ctl_mod);
        } else {
            keyboard_key_released(e->sym, ctl_mod);
        }
    } else {
        keyboard_set_keyarr_any(e->row, e->col, e->val);
    }
    if (ctl_trace) {
        fprintf(stderr, "VICECTL frame=%ld apply %s %ld/%d,%d val=%d mod=0x%x\n",
                ctl_frame, e->kind == KEY_KIND_SYM ? "KEY" : "MKEY",
                e->sym, e->row, e->col, e->val, (unsigned)ctl_mod);
    }
}

/* Drain the paced queue. Runs on the emulation thread, once per frame.

   An edge that cannot be applied this frame raises a BARRIER, and what a later
   edge is allowed to slip past depends on which barriers are standing:

     bar_press    a PRESS is waiting          -> blocks presses, blocks modifiers
     bar_mod      a MODIFIER edge is waiting  -> blocks EVERYTHING
     bar_release  a NON-mod RELEASE waiting   -> blocks modifiers only

   Read as three sentences:

     1. A modifier edge never moves relative to anything. It carries a LEVEL,
        and a level that slides one edge in either direction lands on the wrong
        character. Both live defects below were a modifier that moved.
     2. A press never overtakes a press (that reorders the typed characters) and
        never overtakes a waiting modifier (that types it at the wrong level).
     3. A NON-modifier release may overtake a waiting press. This is the one
        reordering the design NEEDS, because nothing else can ever unblock that
        press -- and it is safe, because a release carries no level and the key
        it ends is already down.

   Barriers are raised ONLY by an edge held back by its own dwell gate, by the
   modifier lead or by the EXCL gate, NEVER by an edge held back by a barrier.
   That is what makes the relation acyclic: every barrier is cleared by the
   passage of time (a dwell or the lead elapsing) or by a release that rule 3
   always lets through, so no set of barriers can wait on itself.

   THE TWO DEFECTS THIS SHAPE EXISTS FOR, both found on the live vic20 station:

     Rule 3 missing => DEADLOCK. Draining in strict arrival order (`break` on
     every blocking condition) meant the deferred B-press stayed at the head of
     the queue forever while A's release, the only thing that could clear the
     EXCL gate, sat behind it. Measured: a 52-edge rollover burst applied
     exactly ONE edge, `queued=1` forever, frames still ticking. The daemon saw
     its acks stop, timed out, reconnected, KEYCLEARed, and the line was gone.
     Typing SLOWLY worked, because slow typing does not overlap.

     Rule 1 missing => THE SHIFT LANDS ON THE PREVIOUS CHARACTER. Fixing the
     deadlock by letting edges float freely let a modifier PRESS overtake a
     RELEASE still inside its HOLD dwell -- and a browser sends press and
     release milliseconds apart, so that dwell is nearly always still running
     when the next character's Shift arrives. `print 12+34` rendered
     `PRINT 1"+34`: Shift+Equal's shift landed while `2` was still down, and
     `"` IS Shift+2. Digits-only lines were perfect and letters were clean,
     which is the signature of a MISTIMED modifier rather than a stuck one.

   Both were found only by bursts that reproduce real browser timing: OVERLAP
   (next key down before the previous is up) for the first, and a press/release
   pair milliseconds apart for the second. A clean, slow, one-key-at-a-time
   test shows neither. */
static void key_drain(void)
{
    key_ent_t *e, *prev = NULL, *next;
    int blocked[KEY_STATE_MAX];
    int n_blocked = 0, i, is_blocked;
    /* BARRIERS. Set ONLY when an edge is held back by its own dwell gate, the
       modifier lead or the EXCL gate -- never when it is held back by one of
       these barriers, which is what keeps them acyclic and the drain
       deadlock-free. */
    int bar_press = 0;      /* a PRESS is waiting */
    int bar_mod = 0;        /* a MODIFIER edge is waiting */
    int bar_release = 0;    /* a NON-modifier RELEASE is waiting */

    for (e = ctl_key_head; e != NULL; e = next) {
        key_state_t *st;
        long gate;
        int mod_key;

        next = e->next;

        is_blocked = 0;
        for (i = 0; i < n_blocked; i++) {
            if (blocked[i] == e->id) {
                is_blocked = 1;
                break;
            }
        }
        if (is_blocked) {
            /* rule 1: this key already has an unapplied edge in front */
            prev = e;
            continue;
        }

        st = key_state(e->id);
        if (st == NULL) {
            reply_err(e->conn, e->gen, e->seq, "nostate", "pacing table full");
            goto drop;
        }

        mod_key = ent_is_modifier(e);

        /* rules 2, 3 and 4 */
        if (ctl_excl
            && (mod_key ? (bar_press || bar_mod || bar_release)
                        : (e->val == 1 ? (bar_press || bar_mod) : bar_mod))) {
            if (n_blocked < KEY_STATE_MAX) {
                blocked[n_blocked++] = e->id;
            }
            prev = e;
            continue;
        }

        gate = (e->val == 1) ? (st->up_frame + ctl_gap_frames)
                             : (st->down_frame + ctl_hold_frames);
        /* The NMI handler does not read the matrix, it reads the STOP flag the
           jiffy interrupt left behind. RUN/STOP and RESTORE in one frame (an
           on-screen key sends both at once) would find the flag still clear. */
        if (e->val == 1 && ent_is_restore(e)
            && gate < ctl_key_edge_frame + ctl_hold_frames) {
            gate = ctl_key_edge_frame + ctl_hold_frames;
        }
        if (ctl_frame < gate) {
            if (mod_key) {
                bar_mod = 1;
            } else if (e->val == 1) {
                bar_press = 1;
            } else {
                bar_release = 1;
            }
            if (n_blocked < KEY_STATE_MAX) {
                blocked[n_blocked++] = e->id;
            }
            prev = e;
            continue;
        }

        if (ctl_excl && e->val == 1 && !mod_key
            && (ctl_excl_down > 0 || ctl_frame < ctl_excl_up_frame + ctl_gap_frames)) {
            bar_press = 1;      /* non-modifier press, by the branch above */
            if (n_blocked < KEY_STATE_MAX) {
                blocked[n_blocked++] = e->id;
            }
            prev = e;
            continue;
        }

        /* THE MODIFIER LEAD (VICE_CTL_KEY_MOD_LEAD; header: "THE SHIFT LEVEL
           IS STAGED"). A press that is otherwise free to go first puts the
           Shift level it needs in front of itself -- once the previous key's
           edge has had a lead of its own, so a level never changes in the
           latch of a key either -- and then waits until that level, or any
           other modifier edge, has been visible for the lead. Both waits
           clear by the passage of frames alone, so this is a dwell gate like
           the per-key one above: it may raise a barrier without making the
           relation cyclic. */
        if (ctl_lead_frames > 0 && e->val == 1 && !mod_key) {
            int need = shift_need(e);

            if (need != ctl_pres_shift
                && ctl_frame >= ctl_key_edge_frame + ctl_lead_frames) {
                shift_present(need, e->sym);
            }
            if (need != ctl_pres_shift
                || ctl_frame < ctl_mod_edge_frame + ctl_lead_frames) {
                bar_press = 1;
                if (n_blocked < KEY_STATE_MAX) {
                    blocked[n_blocked++] = e->id;
                }
                prev = e;
                continue;
            }
        }

        key_apply(e);
        ctl_c_key++;
        if (!mod_key) {
            ctl_key_edge_frame = ctl_frame;
        } else if (!(ctl_lead_frames > 0 && e->kind == KEY_KIND_SYM
                     && sym_is_host_shift(e->sym))) {
            ctl_mod_edge_frame = ctl_frame;     /* a level the machine saw */
        }
        if (e->val == 1) {
            st->down_frame = ctl_frame;
            st->down = 1;
            if (!mod_key) {
                ctl_excl_down++;
            }
        } else {
            st->up_frame = ctl_frame;
            if (st->down && !mod_key) {
                ctl_excl_down--;
                ctl_excl_up_frame = ctl_frame;
            }
            st->down = 0;
        }
        reply_ok(e->conn, e->gen, e->seq, NULL);

drop:
        if (prev != NULL) {
            prev->next = next;
        } else {
            ctl_key_head = next;
        }
        if (ctl_key_tail == e) {
            ctl_key_tail = prev;
        }
        lib_free(e->seq);
        lib_free(e);
    }

    /* Hand the visitor's own Shift level back once nothing is down, nothing is
       queued and the last key edge has had its lead. Never while a press is
       queued: that press stages the level it needs itself, and a flip here
       first would only cost it a second lead. */
    if (ctl_lead_frames > 0 && ctl_key_head == NULL && ctl_excl_down == 0
        && ctl_pres_shift != (ctl_mod & CTL_SHIFT_BITS)
        && ctl_frame >= ctl_key_edge_frame + ctl_lead_frames) {
        shift_present(ctl_mod & CTL_SHIFT_BITS, 0);
    }
}

/* ------------------------------------------------------------- KEYDUMP */

/* The KEYDUMP analogue of the MAME module: the map is read OUT of the running
   machine (its parsed .vkm, the anchors it resolved, its matrix geometry), so
   the host-side keymap is GENERATED, never authored. */
static void do_keydump(int conn, unsigned int gen, const char *seq)
{
    char buf[512];
    int i, n = 0;

    snprintf(buf, sizeof(buf), "MACHINE %s rows=%d cols=%d keys=%d",
             machine_get_name(), KBD_ROWS, KBD_COLS,
             keyconvmap != NULL ? keyconvmap_num_keys : 0);
    reply_data(conn, gen, seq, buf);

    snprintf(buf, sizeof(buf),
             "ANCHOR lshift=%d,%d rshift=%d,%d lcbm=%d,%d lctrl=%d,%d "
             "vshift=%d vcbm=%d vctrl=%d shiftl=%d",
             kbd_lshiftrow, kbd_lshiftcol, kbd_rshiftrow, kbd_rshiftcol,
             kbd_lcbmrow, kbd_lcbmcol, kbd_lctrlrow, kbd_lctrlcol,
             key_ctrl_vshift, key_ctrl_vcbm, key_ctrl_vctrl, key_ctrl_shiftl);
    reply_data(conn, gen, seq, buf);

    snprintf(buf, sizeof(buf), "CUSTOM restore1=%d restore2=%d column4080=%d caps=%d",
             key_ctrl_restore1, key_ctrl_restore2,
             key_ctrl_column4080, key_ctrl_caps);
    reply_data(conn, gen, seq, buf);

    if (keyconvmap == NULL) {
        reply_err(conn, gen, seq, "nokeymap",
                  "no keymap loaded (headless without VICE_CTL_SOCK at init?)");
        return;
    }
    for (i = 0; i < keyconvmap_num_keys; i++) {
        snprintf(buf, sizeof(buf), "KEY %ld %s %d %d 0x%04x",
                 keyconvmap[i].sym,
                 kbd_arch_keynum_to_keyname(keyconvmap[i].sym),
                 keyconvmap[i].row, keyconvmap[i].column,
                 (unsigned)keyconvmap[i].shift);
        reply_data(conn, gen, seq, buf);
        n++;
    }
    snprintf(buf, sizeof(buf), "%d", n);
    reply_ok(conn, gen, seq, buf);
}

/* ------------------------------------------------------ snapshot traps */

/* SAVEST and LOADST MUST run from a CPU trap, not from dispatch().
 *
 * dispatch() runs from vicectl_frame(), i.e. from vsync, i.e. from inside the
 * raster alarm while maincpu_mainloop() is between instructions but has NOT
 * exported its registers: the 6502 registers live in locals in 6510core.c and
 * reach the global maincpu_regs only inside an EXPORT_REGISTERS() bracket,
 * which the core opens for traps, DMA and the monitor and for nothing else.
 * machine_write_snapshot() called straight from dispatch() therefore wrote a
 * machine whose CPU registers were STALE, and restoring it dropped the CPU at
 * a dead PC: a PLUS/4 golden baked this way came back and fell into TEDMON
 * ("BREAK, PC=$0005") seconds later, and a PET 8032 golden printed
 * "?illegal quantity error in  0" into a live BASIC.  The same snapshot taken
 * through the monitor's own `dump`, which runs inside monitor_startup() and so
 * inside EXPORT_REGISTERS(), restores perfectly.
 *
 * Every legitimate in-tree caller does it this way -- see
 * arch/gtk3/uisnapshot.c, which triggers a trap for all four of its
 * save/load/quicksave/quickload paths.  The ack moves with the work: the
 * client's OK/ERR is sent from the trap, when the snapshot has actually
 * happened, so an acked SAVEST still means "the file is on disk".
 */

typedef struct ctl_snap_s {
    int conn;
    unsigned int gen;
    char *seq;
    char *path;
    int load;                   /* 0 = SAVEST, 1 = LOADST */
} ctl_snap_t;

static void ctl_snapshot_trap(uint16_t addr, void *data)
{
    ctl_snap_t *s = (ctl_snap_t *)data;
    int rc;

    vsync_suspend_speed_eval();
    sound_suspend();

    rc = s->load ? machine_read_snapshot(s->path, 0)
                 : machine_write_snapshot(s->path, 0, 0, 0);
    if (rc < 0) {
        reply_err(s->conn, s->gen, s->seq,
                  s->load ? "loadfail" : "savefail", s->path);
    } else {
        reply_ok(s->conn, s->gen, s->seq, s->path);
    }

    lib_free(s->seq);
    lib_free(s->path);
    lib_free(s);
}

static void ctl_snapshot_request(ctl_cmd_t *c, const char *path, int load)
{
    ctl_snap_t *s;

    if (path[0] == '\0') {
        reply_err(c->conn, c->gen, c->seq, "badarg",
                  load ? "LOADST <path>" : "SAVEST <path>");
        return;
    }

    /* dispatch() frees c->seq as soon as we return; the trap outlives it. */
    s = lib_malloc(sizeof(ctl_snap_t));
    s->conn = c->conn;
    s->gen = c->gen;
    s->seq = lib_strdup(c->seq);
    s->path = lib_strdup(path);
    s->load = load;

    interrupt_maincpu_trigger_trap(ctl_snapshot_trap, (void *)s);
}

/* -------------------------------------------------------------- pointer */

/* GEOS 2.0's variables and the text it leaves for whoever wants to start it
   again ("The Official GEOS Programmer's Reference Guide", appendix; the menu's
   own ones are the kernel's, seen in a snapshot with a menu open) */
#define GEOS_MOUSE_ON   0x0030  /* bit 7: there is a pointer */
#define GEOS_MOUSE_X    0x003a  /* two bytes */
#define GEOS_MOUSE_Y    0x003c
#define GEOS_MENU_LEVEL 0x84b7  /* 0: only the bar, or none */
#define GEOS_MOUSE_TOP  0x84b8  /* the pointer goes no higher */
#define GEOS_MENU_RECT  0x86c1  /* top, bottom, left (two bytes), right (two) */
#define GEOS_BOOT_NAME  0xc006
/* where the VIC-II's 320x200 dots lie in VICE's 384x272 picture (PAL) */
#define PTR_WIDE        384
#define PTR_HIGH        272
#define PTR_LEFT        32
#define PTR_TOP         35
#define PTR_QUEUE       64
#define PTR_LEVELS      4
#define PTR_DOUBLE      30      /* frames: GEOS's own CLICK_COUNT */
#define PTR_NEAR        4       /* dots */
#define PTR_PATIENCE    100     /* frames to wait for GEOS to get on */

typedef struct {
    int x, y, down;
    int edge;       /* the button changes here */
    int settled;    /* wait until a carried icon is laid down */
} ptr_ent_t;

typedef struct {
    int top, bottom, left, right;
} ptr_rect_t;

static int ctl_ptr = 0;                     /* VICE_CTL_PTR */
static long ctl_ptr_hold = 2;
static ptr_ent_t ctl_ptr_queue[PTR_QUEUE];  /* emulation thread only */
static int ctl_ptr_len = 0;
static int ctl_ptr_down = 0;                /* the button the machine has */
static long ctl_ptr_edge_frame = -100000;
static long ctl_ptr_wait_frame = -1;        /* since when the queue waits for GEOS */

/* the menus that are open, the bar first, and whether the visitor has been in
   the last one */
static ptr_rect_t ptr_menu[PTR_LEVELS];
static int ptr_level = 0;
static int ptr_entered = 1;

/* the last press: its place and frame, the level of the menus and the pointer's
   highest place before it */
static ptr_ent_t ptr_press = { -100, -100, 0, 0, 0 };
static long ptr_press_frame = -100000;
static int ptr_press_level = 0;
static int ptr_press_top = 0;
static int ptr_lays_down = 0;               /* this press lays an icon down again */

static int geos_peek(int addr)
{
    return mem_bank_peek(mem_bank_from_name("ram"), (uint16_t)addr, NULL);
}

static int geos_peek2(int addr)
{
    return geos_peek(addr) | (geos_peek(addr + 1) << 8);
}

static int geos_is_there(void)
{
    static const char name[] = "GEOS BOOT";
    int cpu = mem_bank_from_name("cpu");
    int ram = mem_bank_from_name("ram");
    unsigned int i;

    if (cpu < 0 || ram < 0 || (mem_bank_peek(cpu, 1, NULL) & 2) != 0) {
        return 0;
    }
    for (i = 0; i < sizeof(name) - 1; i++) {
        if (mem_bank_peek(ram, (uint16_t)(GEOS_BOOT_NAME + i), NULL) != (uint8_t)name[i]) {
            return 0;
        }
    }
    return 1;
}

static int ptr_within(int v, int most)
{
    return v < 0 ? 0 : v > most ? most : v;
}

static void ptr_enqueue(const ptr_ent_t *e)
{
    if (ctl_ptr_len > 0) {
        ptr_ent_t *last = &ctl_ptr_queue[ctl_ptr_len - 1];

        /* of two moves only the later matters; a press keeps the place it was
           made at. A full queue keeps its newest entry right, so the button
           cannot stay down for good. */
        if ((!last->edge && !e->edge) || ctl_ptr_len == PTR_QUEUE) {
            *last = *e;
            return;
        }
    }
    ctl_ptr_queue[ctl_ptr_len++] = *e;
}

/* puts entries before everything that waits */
static void ptr_insert(const ptr_ent_t *e, int n)
{
    if (ctl_ptr_len + n > PTR_QUEUE) {
        return;
    }
    memmove(&ctl_ptr_queue[n], &ctl_ptr_queue[0], (size_t)ctl_ptr_len * sizeof(ptr_ent_t));
    memcpy(&ctl_ptr_queue[0], e, (size_t)n * sizeof(ptr_ent_t));
    ctl_ptr_len += n;
}

static void ptr_click_after(const ptr_ent_t *at, int clicks, int settled)
{
    ptr_ent_t e[4];
    int i;

    for (i = 0; i < clicks * 2; i++) {
        e[i] = *at;
        e[i].down = !(i & 1);
        e[i].edge = 1;
        e[i].settled = settled && i == 0;
    }
    ptr_insert(e, clicks * 2);
}

/* once a frame while GEOS has a pointer: which menus are open */
static void ptr_look_at_menus(void)
{
    int level = geos_peek(GEOS_MENU_LEVEL);

    if (level >= PTR_LEVELS) {
        level = PTR_LEVELS - 1;
    }
    if (level > ptr_level) {
        ptr_entered = 0;
    } else if (level < ptr_level) {
        ptr_entered = 1;
    }
    ptr_level = level;
    ptr_menu[level].top = geos_peek(GEOS_MENU_RECT);
    ptr_menu[level].bottom = geos_peek(GEOS_MENU_RECT + 1);
    ptr_menu[level].left = geos_peek2(GEOS_MENU_RECT + 2);
    ptr_menu[level].right = geos_peek2(GEOS_MENU_RECT + 4);
}

static int ptr_in_menu(int level, const ptr_ent_t *e)
{
    const ptr_rect_t *r = &ptr_menu[level];

    return e->x >= r->left && e->x <= r->right && e->y >= r->top && e->y <= r->bottom;
}

/* the visitor is still where the open menu was asked for */
static int ptr_held_back(const ptr_ent_t *e)
{
    int level;

    if (ptr_level == 0 || ptr_entered) {
        return 0;
    }
    if (ptr_in_menu(ptr_level, e)) {
        ptr_entered = 1;
        return 0;
    }
    for (level = 0; level < ptr_level; level++) {
        if (ptr_in_menu(level, e)) {
            return 1;
        }
    }
    return 0;
}

static void ptr_put(const ptr_ent_t *e)
{
    int ram = mem_bank_from_name("ram");

    mem_bank_write(ram, GEOS_MOUSE_X, (uint8_t)(e->x & 0xff), NULL);
    mem_bank_write(ram, GEOS_MOUSE_X + 1, (uint8_t)(e->x >> 8), NULL);
    mem_bank_write(ram, GEOS_MOUSE_Y, (uint8_t)e->y, NULL);
}

/* nonzero while GEOS has something to finish before it can take this entry */
static int ptr_must_wait(const ptr_ent_t *e)
{
    int wait;

    if (!(geos_peek(GEOS_MOUSE_ON) & 0x80)) {
        /* it draws a menu, and then puts its pointer there; or it draws
           something else, and would never hear of a press meanwhile */
        wait = geos_peek(GEOS_MENU_LEVEL) != 0 || ptr_level != 0
               || (e->down && !ctl_ptr_down);
    } else {
        ptr_look_at_menus();
        wait = e->settled && geos_peek(GEOS_MOUSE_TOP) != 0;
        if (e->down && !ctl_ptr_down && ptr_held_back(e)) {
            /* a press on another word of the bar: first the open menu goes */
            ptr_put(e);
            wait = 1;
        }
    }
    if (!wait) {
        ctl_ptr_wait_frame = -1;
        return 0;
    }
    if (ctl_ptr_wait_frame < 0) {
        ctl_ptr_wait_frame = ctl_frame;
    }
    return ctl_frame - ctl_ptr_wait_frame < PTR_PATIENCE;
}

static void ptr_pressed(const ptr_ent_t *e)
{
    int top = geos_peek(GEOS_MOUSE_TOP);

    ptr_lays_down = ctl_frame - ptr_press_frame < PTR_DOUBLE
                    && abs(e->x - ptr_press.x) <= PTR_NEAR
                    && abs(e->y - ptr_press.y) <= PTR_NEAR
                    && ptr_press_top == 0 && top != 0 && ptr_level == 0;
    ptr_press = *e;
    ptr_press_frame = ctl_frame;
    ptr_press_level = ptr_level;
    ptr_press_top = top;
}

static void ptr_released(const ptr_ent_t *e)
{
    if (ptr_lays_down) {
        ptr_lays_down = 0;
        ptr_click_after(&ptr_press, 2, 1);
    } else if (ptr_level > ptr_press_level && ptr_entered && ptr_in_menu(ptr_level, e)) {
        ptr_click_after(e, 1, 0);
    }
}

/* once a frame: at most one place and one button edge reach the machine */
static void ptr_drain(void)
{
    ptr_ent_t e;
    int geos;

    if (ctl_ptr_len == 0) {
        return;
    }
    e = ctl_ptr_queue[0];
    if (e.down != ctl_ptr_down && ctl_frame - ctl_ptr_edge_frame < ctl_ptr_hold) {
        return;
    }
    geos = geos_is_there();
    if (!geos && (e.down || !ctl_ptr_down)) {
        return;     /* it waits until GEOS can see it; only a release does not */
    }
    if (geos && ptr_must_wait(&e)) {
        return;
    }
    if (geos && !ptr_held_back(&e)) {
        ptr_put(&e);
    }
    ctl_ptr_len--;
    memmove(&ctl_ptr_queue[0], &ctl_ptr_queue[1], (size_t)ctl_ptr_len * sizeof(ptr_ent_t));
    if (e.down != ctl_ptr_down) {
        if (geos && e.down) {
            ptr_pressed(&e);
        }
        mouse_button(0, e.down);
        ctl_ptr_down = e.down;
        ctl_ptr_edge_frame = ctl_frame;
        if (ctl_trace) {
            fprintf(stderr, "vicectl: ptr frame=%ld %d,%d down=%d menu=%d top=%d again=%d\n",
                    ctl_frame, e.x, e.y, e.down, ptr_level,
                    geos ? geos_peek(GEOS_MOUSE_TOP) : -1, ptr_lays_down);
        }
        if (!e.down) {
            ptr_released(&e);   /* also while GEOS is busy with the disk */
        }
    }
}

static void ptr_command(ctl_cmd_t *c, const char *args)
{
    int x, y, w, h, buttons;
    ptr_ent_t e;

    if (sscanf(args, "%d %d %d %d %d", &x, &y, &w, &h, &buttons) != 5
        || w < 1 || h < 1 || w > 16384 || h > 16384) {
        reply_err(c->conn, c->gen, c->seq, "badarg", "PTR <x> <y> <w> <h> <buttons>");
        return;
    }
    x = ptr_within(x, w - 1);
    y = ptr_within(y, h - 1);
    e.x = ptr_within(x * PTR_WIDE / w - PTR_LEFT, 319);
    e.y = ptr_within(y * PTR_HIGH / h - PTR_TOP, 199);
    e.down = buttons & 1;
    e.edge = e.down != (ctl_ptr_len > 0 ? ctl_ptr_queue[ctl_ptr_len - 1].down : ctl_ptr_down);
    e.settled = 0;
    ptr_enqueue(&e);
    reply_ok(c->conn, c->gen, c->seq, NULL);
}

/* ------------------------------------------------------------- dispatch */

static void dispatch(ctl_cmd_t *c)
{
    char *line = c->line;
    char *sp = strchr(line, ' ');
    const char *rest = "";
    char verb[32];
    size_t vlen;

    vlen = (sp != NULL) ? (size_t)(sp - line) : strlen(line);
    if (vlen >= sizeof(verb)) {
        vlen = sizeof(verb) - 1;
    }
    memcpy(verb, line, vlen);
    verb[vlen] = '\0';
    if (sp != NULL) {
        rest = sp + 1;
    }

    if (strcmp(verb, "PING") == 0) {
        reply_ok(c->conn, c->gen, c->seq, NULL);
    } else if (strcmp(verb, "KEY") == 0) {
        int val;
        long sym;
        char *end = NULL;
        key_ent_t *e;

        if (rest[0] != '0' && rest[0] != '1') {
            reply_err(c->conn, c->gen, c->seq, "badarg", "KEY <0|1> <keysym> [mod]");
            return;
        }
        val = rest[0] - '0';
        sym = strtol(rest + 1, &end, 0);
        if (end == rest + 1) {
            reply_err(c->conn, c->gen, c->seq, "badarg", "KEY <0|1> <keysym> [mod]");
            return;
        }
        e = lib_calloc(1, sizeof(key_ent_t));
        e->kind = KEY_KIND_SYM;
        e->sym = sym;
        e->row = e->col = -1;
        e->val = val;
        e->id = (int)(sym & 0x7fffff);
        e->conn = c->conn;
        e->gen = c->gen;
        e->seq = lib_strdup(c->seq);
        key_enqueue(e);
    } else if (strcmp(verb, "MKEY") == 0) {
        int val, row, col;
        key_ent_t *e;

        if (sscanf(rest, "%d %d %d", &val, &row, &col) != 3
            || (val != 0 && val != 1)) {
            reply_err(c->conn, c->gen, c->seq, "badarg", "MKEY <0|1> <row> <col>");
            return;
        }
        e = lib_calloc(1, sizeof(key_ent_t));
        e->kind = KEY_KIND_MATRIX;
        e->sym = -1;
        e->row = row;
        e->col = col;
        e->val = val;
        e->id = 0x800000 | ((row & 0xff) << 8) | (col & 0xff);
        e->conn = c->conn;
        e->gen = c->gen;
        e->seq = lib_strdup(c->seq);
        key_enqueue(e);
    } else if (strcmp(verb, "KEYCLEAR") == 0) {
        /* The daemon sends this as its reconnect preamble and FORGETS every
           edge it had outstanding. The module must forget them too: a queue
           left standing here is replayed into a machine whose owner no longer
           tracks it, so a press whose release was dropped with the old
           connection stays down and the guest auto-repeats it forever. */
        key_queue_flush();
        keyboard_key_clear();
        ctl_mod = 0;
        ctl_excl_down = 0;
        ctl_pres_shift = 0;
        ctl_mod_edge_frame = ctl_key_edge_frame = -100000;
        memset(ctl_key_state, 0, sizeof(ctl_key_state));
        if (ctl_ptr_down) {
            mouse_button(0, 0);
        }
        ctl_ptr_down = 0;
        ctl_ptr_len = 0;
        ctl_ptr_wait_frame = -1;
        ptr_level = 0;
        ptr_entered = 1;
        ptr_lays_down = 0;
        reply_ok(c->conn, c->gen, c->seq, NULL);
    } else if (ctl_ptr && strcmp(verb, "PTR") == 0) {
        ptr_command(c, rest);
    } else if (strcmp(verb, "KEYDUMP") == 0) {
        do_keydump(c->conn, c->gen, c->seq);
    } else if (strcmp(verb, "LAMPS") == 0) {
        do_lamps(c->conn, c->gen, c->seq);
    } else if (strcmp(verb, "SHOT") == 0) {
        struct video_canvas_s *canvas = machine_video_canvas_get(0);

        if (rest[0] == '\0') {
            reply_err(c->conn, c->gen, c->seq, "badarg", "SHOT <path>");
        } else if (canvas == NULL) {
            reply_err(c->conn, c->gen, c->seq, "nocanvas", "no video canvas");
        } else if (screenshot_save("PNG", rest, canvas) < 0) {
            reply_err(c->conn, c->gen, c->seq, "shotfail", rest);
        } else {
            reply_ok(c->conn, c->gen, c->seq, rest);
        }
    } else if (strcmp(verb, "RESET") == 0) {
        machine_trigger_reset(rest[0] == '1' ? MACHINE_RESET_MODE_POWER_CYCLE
                                             : MACHINE_RESET_MODE_RESET_CPU);
        reply_ok(c->conn, c->gen, c->seq, NULL);
    } else if (strcmp(verb, "SAVEST") == 0) {
        ctl_snapshot_request(c, rest, 0);
    } else if (strcmp(verb, "LOADST") == 0) {
        ctl_snapshot_request(c, rest, 1);
    } else if (strcmp(verb, "STAT") == 0) {
        char buf[256];

        snprintf(buf, sizeof(buf),
                 "frame=%ld keys=%lu coalesced=%lu err=%lu queued=%d mod=0x%x "
                 "hold=%ld gap=%ld excl=%d lead=%ld staged=%lu pres=0x%x clk=%lu",
                 ctl_frame, ctl_c_key, ctl_c_coalesced, ctl_c_err,
                 ctl_key_head != NULL, (unsigned)ctl_mod,
                 ctl_hold_frames, ctl_gap_frames, ctl_excl,
                 ctl_lead_frames, ctl_c_staged, (unsigned)ctl_pres_shift,
                 (unsigned long)maincpu_clk);
        reply_ok(c->conn, c->gen, c->seq, buf);
    } else if (strcmp(verb, "EXIT") == 0) {
        reply_ok(c->conn, c->gen, c->seq, NULL);
        ctl_stop = 1;
        archdep_vice_exit(0);
    } else if (verb[0] == '\0') {
        reply_err(c->conn, c->gen, c->seq, "badline", "empty verb");
    } else {
        reply_err(c->conn, c->gen, c->seq, "badverb", verb);
    }
}

/* ------------------------------------------------------- emulation side */

void vicectl_frame(void)
{
    ctl_cmd_t *list, *c, *next;

    if (!vicectl_enabled() || !ctl_thread_running) {
        return;
    }

    ctl_frame++;

    pthread_mutex_lock(&ctl_lock);
    list = ctl_cmd_head;
    ctl_cmd_head = ctl_cmd_tail = NULL;
    pthread_mutex_unlock(&ctl_lock);

    for (c = list; c != NULL; c = next) {
        next = c->next;
        dispatch(c);
        lib_free(c->seq);
        lib_free(c->line);
        lib_free(c);
    }

    key_drain();
    ptr_drain();
}

/* ---------------------------------------------------------- socket side */

static void conn_out(ctl_conn_t *cn, const char *text)
{
    size_t len = strlen(text);

    if (cn->out_len + len > VICECTL_MAX_OUT) {
        /* stalled reader: drop the connection rather than grow forever */
        close(cn->fd);
        cn->fd = -1;
        return;
    }
    if (cn->out_len + len + 1 > cn->out_cap) {
        cn->out_cap = (cn->out_len + len + 1) * 2;
        cn->out = lib_realloc(cn->out, cn->out_cap);
    }
    memcpy(cn->out + cn->out_len, text, len);
    cn->out_len += len;
}

static void cmd_push(int conn, unsigned int gen, const char *line)
{
    ctl_cmd_t *c;
    const char *sp = strchr(line, ' ');
    char seq[64];
    size_t slen;

    slen = (sp != NULL) ? (size_t)(sp - line) : strlen(line);
    if (slen >= sizeof(seq)) {
        slen = sizeof(seq) - 1;
    }
    memcpy(seq, line, slen);
    seq[slen] = '\0';

    c = lib_malloc(sizeof(ctl_cmd_t));
    c->next = NULL;
    c->conn = conn;
    c->gen = gen;
    c->seq = lib_strdup(seq);
    c->line = lib_strdup(sp != NULL ? sp + 1 : "");

    pthread_mutex_lock(&ctl_lock);
    if (ctl_cmd_tail != NULL) {
        ctl_cmd_tail->next = c;
    } else {
        ctl_cmd_head = c;
    }
    ctl_cmd_tail = c;
    pthread_mutex_unlock(&ctl_lock);
}

static void conn_feed(int idx)
{
    ctl_conn_t *cn = &ctl_conns[idx];
    char buf[4096];
    ssize_t n;
    size_t i;

    n = read(cn->fd, buf, sizeof(buf));
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            return;
        }
        close(cn->fd);
        cn->fd = -1;
        return;
    }
    for (i = 0; i < (size_t)n; i++) {
        if (buf[i] == '\n') {
            cn->in[cn->in_len] = '\0';
            if (cn->in_len > 0) {
                cmd_push(idx, cn->gen, cn->in);
            }
            cn->in_len = 0;
        } else if (cn->in_len < VICECTL_MAX_LINE - 1) {
            cn->in[cn->in_len++] = buf[i];
        }
    }
}

static void *ctl_thread_main(void *arg)
{
    struct pollfd pfd[VICECTL_MAX_CONN + 1];
    int i;

    (void)arg;

    while (!ctl_stop) {
        int nfd = 0;
        int listen_idx;
        ctl_reply_t *rlist, *r, *rnext;

        pfd[nfd].fd = ctl_listen_fd;
        pfd[nfd].events = POLLIN;
        listen_idx = nfd;
        nfd++;

        for (i = 0; i < VICECTL_MAX_CONN; i++) {
            if (ctl_conns[i].fd >= 0) {
                pfd[nfd].fd = ctl_conns[i].fd;
                pfd[nfd].events = POLLIN | (ctl_conns[i].out_len > 0 ? POLLOUT : 0);
                pfd[nfd].revents = 0;
                nfd++;
            }
        }

        if (poll(pfd, nfd, 10) < 0 && errno != EINTR) {
            break;
        }

        if (pfd[listen_idx].revents & POLLIN) {
            int fd = accept(ctl_listen_fd, NULL, NULL);

            if (fd >= 0) {
                int slot = -1;

                for (i = 0; i < VICECTL_MAX_CONN; i++) {
                    if (ctl_conns[i].fd < 0) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    close(fd);
                } else {
                    char banner[256];

                    fcntl(fd, F_SETFL, O_NONBLOCK);
                    ctl_conns[slot].fd = fd;
                    ctl_conns[slot].gen++;
                    ctl_conns[slot].in_len = 0;
                    ctl_conns[slot].out_len = 0;
                    snprintf(banner, sizeof(banner),
                             VICECTL_PROTO " machine=%s rows=%d cols=%d keys=%d%s\n",
                             machine_get_name(), KBD_ROWS, KBD_COLS,
                             keyconvmap != NULL ? keyconvmap_num_keys : 0,
                             ctl_ptr ? " ptr=geos" : "");
                    conn_out(&ctl_conns[slot], banner);
                }
            }
        }

        /* the pollfd order matches the live-connection order built above */
        {
            int p = 1;

            for (i = 0; i < VICECTL_MAX_CONN; i++) {
                if (ctl_conns[i].fd < 0) {
                    continue;
                }
                if (p < nfd) {
                    if (pfd[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                        conn_feed(i);
                    }
                    p++;
                }
            }
        }

        pthread_mutex_lock(&ctl_lock);
        rlist = ctl_reply_head;
        ctl_reply_head = ctl_reply_tail = NULL;
        pthread_mutex_unlock(&ctl_lock);

        for (r = rlist; r != NULL; r = rnext) {
            rnext = r->next;
            if (r->conn >= 0 && r->conn < VICECTL_MAX_CONN
                && ctl_conns[r->conn].fd >= 0
                && ctl_conns[r->conn].gen == r->gen) {
                conn_out(&ctl_conns[r->conn], r->text);
            }
            lib_free(r->text);
            lib_free(r);
        }

        for (i = 0; i < VICECTL_MAX_CONN; i++) {
            ctl_conn_t *cn = &ctl_conns[i];
            ssize_t w;

            if (cn->fd < 0 || cn->out_len == 0) {
                continue;
            }
            w = write(cn->fd, cn->out, cn->out_len);
            if (w > 0) {
                memmove(cn->out, cn->out + w, cn->out_len - w);
                cn->out_len -= w;
            } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                close(cn->fd);
                cn->fd = -1;
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------- lifecycle */

void vicectl_init(void)
{
    struct sockaddr_un sa;
    long fps;
    long hold_ms, gap_ms, lead_ms;
    int i;

    if (!vicectl_enabled()) {
        return;
    }

    ctl_log = log_open("VICEctl");

    for (i = 0; i < VICECTL_MAX_CONN; i++) {
        ctl_conns[i].fd = -1;
    }

    /* pacing is expressed in ms but enforced in FRAMES, because the guest
       scans its matrix once per frame and a finer gate would be a lie */
    hold_ms = env_long("VICE_CTL_KEY_HOLD", 60);
    gap_ms = env_long("VICE_CTL_KEY_GAP", 60);
    fps = machine_get_cycles_per_frame() > 0
        ? (machine_get_cycles_per_second() / machine_get_cycles_per_frame()) : 50;
    if (fps <= 0) {
        fps = 50;
    }
    ctl_hold_frames = (hold_ms * fps + 999) / 1000;
    ctl_gap_frames = (gap_ms * fps + 999) / 1000;
    if (ctl_hold_frames < 1) {
        ctl_hold_frames = 1;
    }
    if (ctl_gap_frames < 1) {
        ctl_gap_frames = 1;
    }
    ctl_excl = env_long("VICE_CTL_KEY_EXCL", 0) != 0;
    /* the lead rounds UP like hold/gap, but 0 stays 0: off means off */
    lead_ms = env_long("VICE_CTL_KEY_MOD_LEAD", 0);
    if (lead_ms < 0) {
        lead_ms = 0;
    }
    if (lead_ms > 1000) {
        lead_ms = 1000;
    }
    ctl_lead_frames = (lead_ms * fps + 999) / 1000;
    ctl_trace = env_long("VICE_CTL_TRACE", 0) != 0;
    ctl_ptr = getenv("VICE_CTL_PTR") != NULL && strcmp(getenv("VICE_CTL_PTR"), "geos") == 0;
    ctl_ptr_hold = env_long("VICE_CTL_PTR_HOLD", 2);

    if (strlen(ctl_path) >= sizeof(sa.sun_path)) {
        log_error(ctl_log, "VICE_CTL_SOCK path too long: %s", ctl_path);
        return;
    }

    unlink(ctl_path);
    ctl_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ctl_listen_fd < 0) {
        log_error(ctl_log, "socket(): %s", strerror(errno));
        return;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, ctl_path, sizeof(sa.sun_path) - 1);
    if (bind(ctl_listen_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0
        || listen(ctl_listen_fd, 4) < 0) {
        log_error(ctl_log, "bind/listen %s: %s", ctl_path, strerror(errno));
        close(ctl_listen_fd);
        ctl_listen_fd = -1;
        return;
    }
    fcntl(ctl_listen_fd, F_SETFL, O_NONBLOCK);

    if (pthread_create(&ctl_thread, NULL, ctl_thread_main, NULL) != 0) {
        log_error(ctl_log, "cannot start control thread");
        close(ctl_listen_fd);
        ctl_listen_fd = -1;
        return;
    }
    ctl_thread_running = 1;
    log_message(ctl_log,
                VICECTL_PROTO " listening on %s (hold=%ld gap=%ld lead=%ld frames, excl=%d, keys=%d)",
                ctl_path, ctl_hold_frames, ctl_gap_frames, ctl_lead_frames, ctl_excl,
                keyconvmap != NULL ? keyconvmap_num_keys : 0);
}

void vicectl_shutdown(void)
{
    int i;

    if (!ctl_thread_running) {
        return;
    }
    ctl_stop = 1;
    pthread_join(ctl_thread, NULL);
    ctl_thread_running = 0;
    for (i = 0; i < VICECTL_MAX_CONN; i++) {
        if (ctl_conns[i].fd >= 0) {
            close(ctl_conns[i].fd);
            ctl_conns[i].fd = -1;
        }
        lib_free(ctl_conns[i].out);
        ctl_conns[i].out = NULL;
    }
    if (ctl_listen_fd >= 0) {
        close(ctl_listen_fd);
        ctl_listen_fd = -1;
    }
    if (ctl_path != NULL) {
        unlink(ctl_path);
    }
}

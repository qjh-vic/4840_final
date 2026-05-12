/*
 * game_app.c - Maze Chase Game HPS application.
 *
 * Modelled after lab3/lab3-sw/hello.c but much bigger.  Drives the
 * Maze Chase Game peripheral through the /dev/game ioctls defined in
 * game.h.  Implements the full game loop:
 *
 *   * 60 Hz frame loop synced to FPGA VSYNC
 *   * USB keyboard input via libusb (HID interface, lab2-style),
 *     read on a dedicated pthread
 *   * 5 Hz movement tick (every 12 frames)
 *   * BFS shortest-path AI for both ghosts
 *   * Win/loss / reset state machine
 *
 * Build with `make` in this directory (see Makefile).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "game.h"
#include "maze_data.h"
#include "usbkeyboard.h"

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */
#define DEV_GAME       "/dev/game"
#define FRAMES_PER_TICK 12   /* 60 Hz / 12 = 5 Hz evader movement       */
#define GHOST_TICKS_PER_MOVE 2 /* ghosts move every Nth evader tick      */

/* USB HID Usage IDs (Keyboard page 0x07) - identical to lab2 mapping. */
#define HID_KEY_ENTER  0x28
#define HID_KEY_ESC    0x29
#define HID_KEY_RIGHT  0x4F
#define HID_KEY_LEFT   0x50
#define HID_KEY_DOWN   0x51
#define HID_KEY_UP     0x52

enum { DIR_NONE = 0, DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT };

static const game_pos_t INITIAL_EVADER = { .col = 15, .row = 10 };
static const game_pos_t INITIAL_GHOST0 = { .col = 1,  .row = 2  };
static const game_pos_t INITIAL_GHOST1 = { .col = 28, .row = 2  };
static const game_pos_t GATE_POS       = { .col = 15, .row = 1  };

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */
static int g_game_fd  = -1;

/* USB keyboard handle + endpoint, plus background reader thread. */
static struct libusb_device_handle *g_keyboard = NULL;
static uint8_t                      g_kbd_endpoint;
static pthread_t                    g_kbd_thread;
static volatile int                 g_kbd_stop = 0;
static volatile int                 g_kbd_thread_running = 0;

/* These are touched by the keyboard thread AND the main loop, so
 * protect them with a mutex.                                          */
static pthread_mutex_t g_input_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_held_dir = DIR_NONE;       /* shared - latest arrow held */
static int g_enter_pressed = 0;         /* shared - sticky until consumed */
static int g_esc_pressed = 0;           /* shared - sticky until consumed */

static game_pos_t g_evader, g_ghost0, g_ghost1;
static int        g_gate_open = 0;
static int        g_game_over = 0;
static int        g_game_won  = 0;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static int maze_passable(int col, int row)
{
    if (col < 0 || col >= GAME_MAZE_COLS) return 0;
    if (row < 0 || row >= GAME_MAZE_ROWS) return 0;
    unsigned char c = maze_data[row][col];
    return c != GAME_CELL_WALL;
}

/* The ghost should not be allowed to use the gate as a shortcut. */
static int maze_passable_ghost(int col, int row)
{
    if (!maze_passable(col, row)) return 0;
    if (col == GATE_POS.col && row == GATE_POS.row) return 0;
    return 1;
}

static int pos_eq(game_pos_t a, game_pos_t b)
{
    return a.col == b.col && a.row == b.row;
}

static int popcount6(uint32_t v)
{
    int n = 0;
    for (int i = 0; i < 6; i++) if (v & (1u << i)) n++;
    return n;
}

/* ------------------------------------------------------------------ */
/* Driver wrappers                                                      */
/* ------------------------------------------------------------------ */
static void send_state(uint32_t status, int write_status)
{
    game_write_t w = {
        .evader        = g_evader,
        .ghost0        = g_ghost0,
        .ghost1        = g_ghost1,
        .game_status   = status,
        .write_status  = write_status,
    };
    if (ioctl(g_game_fd, GAME_WRITE_STATE, &w) < 0)
        perror("ioctl(GAME_WRITE_STATE)");
}

static void read_state(game_read_t *r)
{
    if (ioctl(g_game_fd, GAME_READ_STATE, r) < 0)
        perror("ioctl(GAME_READ_STATE)");
}

static void wait_vsync(void)
{
    uint32_t frame;
    if (ioctl(g_game_fd, GAME_WAIT_VSYNC, &frame) < 0)
        perror("ioctl(GAME_WAIT_VSYNC)");
}

static void reset_game_hw(void)
{
    if (ioctl(g_game_fd, GAME_RESET_GAME) < 0)
        perror("ioctl(GAME_RESET_GAME)");
}

/* ------------------------------------------------------------------ */
/* USB keyboard input via libusb (lab2-style direct HID).
 *
 * The Linux input/evdev path proved unreliable on the DE1-SoC because
 * the kernel HID driver doesn't always bind cleanly.  Instead we claim
 * the HID interface ourselves with libusb and read raw 8-byte HID
 * reports.  Each report contains the modifier byte and up to 6 keycodes
 * that are CURRENTLY held; we translate the first arrow we see into
 * g_held_dir and watch for ENTER / ESC edges.
 *
 * The interrupt transfer is blocking, so it runs in its own pthread.
 * ------------------------------------------------------------------ */
static int kbd_packet_has(const struct usb_keyboard_packet *p, uint8_t code)
{
    int i;
    for (i = 0; i < 6; i++)
        if (p->keycode[i] == code) return 1;
    return 0;
}

static void *keyboard_thread_fn(void *arg)
{
    struct usb_keyboard_packet packet;
    struct usb_keyboard_packet prev = {0};
    int transferred;

    (void)arg;

    while (!g_kbd_stop) {
        /* 200 ms timeout so we can periodically check g_kbd_stop and
         * exit cleanly without relying on pthread_cancel.            */
        int r = libusb_interrupt_transfer(g_keyboard, g_kbd_endpoint,
                                          (unsigned char *)&packet,
                                          sizeof(packet),
                                          &transferred, 200);
        if (r == LIBUSB_ERROR_TIMEOUT) continue;
        if (r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_INTERRUPTED)
            break;
        if (r != 0) {
            fprintf(stderr, "libusb_interrupt_transfer: %s\n",
                    libusb_error_name(r));
            continue;
        }
        if (transferred != sizeof(packet)) continue;

        /* Determine the latest held arrow direction.  If the user holds
         * multiple arrows the priority is up>down>left>right.         */
        int dir = DIR_NONE;
        if      (kbd_packet_has(&packet, HID_KEY_UP   )) dir = DIR_UP;
        else if (kbd_packet_has(&packet, HID_KEY_DOWN )) dir = DIR_DOWN;
        else if (kbd_packet_has(&packet, HID_KEY_LEFT )) dir = DIR_LEFT;
        else if (kbd_packet_has(&packet, HID_KEY_RIGHT)) dir = DIR_RIGHT;

        /* ENTER / ESC are edge-triggered: only on a fresh press. */
        int enter_edge =  kbd_packet_has(&packet, HID_KEY_ENTER) &&
                         !kbd_packet_has(&prev,   HID_KEY_ENTER);
        int esc_edge   =  kbd_packet_has(&packet, HID_KEY_ESC  ) &&
                         !kbd_packet_has(&prev,   HID_KEY_ESC  );

        pthread_mutex_lock(&g_input_mutex);
        g_held_dir = dir;
        if (enter_edge) g_enter_pressed = 1;
        if (esc_edge)   g_esc_pressed   = 1;
        pthread_mutex_unlock(&g_input_mutex);

        prev = packet;
    }
    g_kbd_thread_running = 0;
    return NULL;
}

/* Snapshot the keyboard state into local variables under the mutex so
 * the rest of the main loop can use the existing g_held_dir-style
 * variables without locking.  Also clears the sticky ENTER flag.     */
static void poll_input(void)
{
    pthread_mutex_lock(&g_input_mutex);
    /* g_held_dir is already up to date in shared memory; nothing to
     * copy out.  We only need to *consume* the ENTER edge here so the
     * caller sees a single-frame pulse.                              */
    pthread_mutex_unlock(&g_input_mutex);
}

/* ------------------------------------------------------------------ */
/* Movement and AI                                                      */
/* ------------------------------------------------------------------ */
static void move_evader(void)
{
    int dc = 0, dr = 0;
    int dir;

    pthread_mutex_lock(&g_input_mutex);
    dir = g_held_dir;
    pthread_mutex_unlock(&g_input_mutex);

    switch (dir) {
    case DIR_UP:    dr = -1; break;
    case DIR_DOWN:  dr =  1; break;
    case DIR_LEFT:  dc = -1; break;
    case DIR_RIGHT: dc =  1; break;
    default: return;
    }
    int nc = g_evader.col + dc;
    int nr = g_evader.row + dr;
    if (!maze_passable(nc, nr)) return;
    /* The gate cell is only passable for the Evader after the gate is
     * unlocked (cell type GATE).                                       */
    if (nr == GATE_POS.row && nc == GATE_POS.col && !g_gate_open) return;

    g_evader.col = (uint8_t)nc;
    g_evader.row = (uint8_t)nr;
}

/* ------------- BFS over the 30x20 grid ----------------------------- */
/* We re-use a single static workspace to avoid heap pressure.          */
#define BFS_N (GAME_MAZE_ROWS * GAME_MAZE_COLS)

static uint8_t  bfs_visited[BFS_N];
static int16_t  bfs_parent [BFS_N];
static uint16_t bfs_queue  [BFS_N];

static inline int tile_idx(int col, int row)
{
    return row * GAME_MAZE_COLS + col;
}

/* Compute the next tile a ghost should move into to chase the Evader.
 * Returns the source tile (no movement) if no path exists.             */
static game_pos_t bfs_next_step(game_pos_t from, game_pos_t to)
{
    int src = tile_idx(from.col, from.row);
    int dst = tile_idx(to.col,   to.row  );

    memset(bfs_visited, 0, sizeof(bfs_visited));
    for (int i = 0; i < BFS_N; i++) bfs_parent[i] = -1;

    int qh = 0, qt = 0;
    bfs_queue[qt++] = (uint16_t)src;
    bfs_visited[src] = 1;

    static const int dC[4] = {  0,  0, -1,  1 };
    static const int dR[4] = { -1,  1,  0,  0 };

    int found = 0;
    while (qh < qt && !found) {
        int cur = bfs_queue[qh++];
        int cc = cur % GAME_MAZE_COLS;
        int cr = cur / GAME_MAZE_COLS;
        for (int k = 0; k < 4; k++) {
            int nc = cc + dC[k];
            int nr = cr + dR[k];
            if (!maze_passable_ghost(nc, nr)) continue;
            int nidx = tile_idx(nc, nr);
            if (bfs_visited[nidx]) continue;
            bfs_visited[nidx] = 1;
            bfs_parent [nidx] = (int16_t)cur;
            if (nidx == dst) { found = 1; break; }
            bfs_queue[qt++] = (uint16_t)nidx;
        }
    }

    if (!found || bfs_parent[dst] < 0) {
        return from;  /* No path - hold position */
    }

    /* Walk back from dst until we find the tile whose parent is src.   */
    int cur = dst;
    while (bfs_parent[cur] != src && bfs_parent[cur] >= 0)
        cur = bfs_parent[cur];

    game_pos_t out;
    out.col = (uint8_t)(cur % GAME_MAZE_COLS);
    out.row = (uint8_t)(cur / GAME_MAZE_COLS);
    return out;
}

static void move_ghosts(void)
{
    g_ghost0 = bfs_next_step(g_ghost0, g_evader);
    g_ghost1 = bfs_next_step(g_ghost1, g_evader);
}

/* ------------------------------------------------------------------ */
/* Game-state housekeeping                                              */
/* ------------------------------------------------------------------ */
static void reset_logical_state(void)
{
    g_evader = INITIAL_EVADER;
    g_ghost0 = INITIAL_GHOST0;
    g_ghost1 = INITIAL_GHOST1;
    g_gate_open = 0;
    g_game_over = 0;
    g_game_won  = 0;
}

static void check_gate_unlock(uint32_t tile_status)
{
    if (!g_gate_open && popcount6(tile_status) >= 3) {
        g_gate_open = 1;
        send_state(GAME_BIT_GATE_OPEN, 1);
        printf("Gate unlocked!\n");
    }
}

static void check_win_loss(void)
{
    if (g_game_over) return;
    if (pos_eq(g_evader, g_ghost0) || pos_eq(g_evader, g_ghost1)) {
        g_game_over = 1;
        g_game_won  = 0;
        send_state(GAME_BIT_GHOST_WIN | (g_gate_open ? GAME_BIT_GATE_OPEN : 0), 1);
        printf("Ghost catches Evader - you lose.  Press ENTER to restart.\n");
        return;
    }
    if (g_gate_open && pos_eq(g_evader, GATE_POS)) {
        g_game_over = 1;
        g_game_won  = 1;
        send_state(GAME_BIT_EVADER_WIN | GAME_BIT_GATE_OPEN, 1);
        printf("Evader reaches gate - you win!  Press ENTER to restart.\n");
    }
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */
/* Atomically read-and-clear the ENTER edge flag. */
static int consume_enter(void)
{
    int v;
    pthread_mutex_lock(&g_input_mutex);
    v = g_enter_pressed;
    g_enter_pressed = 0;
    pthread_mutex_unlock(&g_input_mutex);
    return v;
}

/* Read the ESC edge flag (latched - never cleared, used for graceful exit). */
static int peek_esc(void)
{
    int v;
    pthread_mutex_lock(&g_input_mutex);
    v = g_esc_pressed;
    pthread_mutex_unlock(&g_input_mutex);
    return v;
}

int main(void)
{
    printf("Maze Chase Game starting...\n");

    g_game_fd = open(DEV_GAME, O_RDWR);
    if (g_game_fd < 0) {
        fprintf(stderr, "could not open %s: %s\n", DEV_GAME, strerror(errno));
        return 1;
    }

    /* Open the USB keyboard via libusb (claims the HID interface). */
    g_keyboard = openkeyboard(&g_kbd_endpoint);
    if (g_keyboard == NULL) {
        fprintf(stderr, "warning: no USB keyboard found - controls disabled\n");
    } else {
        printf("USB keyboard claimed (endpoint 0x%02x)\n", g_kbd_endpoint);
        g_kbd_thread_running = 1;
        if (pthread_create(&g_kbd_thread, NULL, keyboard_thread_fn, NULL) != 0) {
            perror("pthread_create(keyboard)");
            g_kbd_thread_running = 0;
        }
    }

    reset_game_hw();
    reset_logical_state();
    send_state(0, 1);   /* clear all status bits */

    int move_tick = 0;
    int ghost_tick = 0;

    while (!peek_esc()) {
        wait_vsync();
        poll_input();

        if (g_game_over) {
            if (consume_enter()) {
                printf("Restarting...\n");
                reset_game_hw();
                reset_logical_state();
                send_state(0, 1);
                move_tick = 0;
                ghost_tick = 0;
            }
            continue;
        }
        (void)consume_enter();   /* discard ENTER during play */

        /* Read tile_status every frame for gate-unlock check */
        game_read_t st;
        read_state(&st);
        check_gate_unlock(st.tile_status);

        if (++move_tick >= FRAMES_PER_TICK) {
            move_tick = 0;
            move_evader();
            /* Ghosts step on only every GHOST_TICKS_PER_MOVE-th evader
             * tick so they move slower than the player.                */
            if (++ghost_tick >= GHOST_TICKS_PER_MOVE) {
                ghost_tick = 0;
                move_ghosts();
            }
            send_state(0, 0);   /* push new positions, leave status */
            check_win_loss();
        }
    }

    printf("Shutting down...\n");
    if (g_keyboard) {
        g_kbd_stop = 1;
        if (g_kbd_thread_running) pthread_join(g_kbd_thread, NULL);
        libusb_close(g_keyboard);
        libusb_exit(NULL);
    }
    close(g_game_fd);
    return 0;
}

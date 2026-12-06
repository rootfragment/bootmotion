/*
 * player.c - plays a .bsp animation once on the Linux framebuffer, then holds the last frame.
 *
 *   sudo ./player [--hold SECONDS|forever] [--timeout SECONDS] [--fb DEVICE] boot.bsp
 *
 * Run it from a text console (Ctrl+Alt+F3). It stops at the first of: the animation and hold
 * time finishing, Ctrl+C / SIGTERM / SIGHUP, or the timeout (a failsafe, so the screen can
 * never be left hanging).
 *
 * How the program flows (see main() at the bottom):
 *
 *   1. load_pack()      open the .bsp file and read its header
 *   2. open_screen_quietly()  open /dev/fb0 so we can write pixels straight to the screen
 *   3. for each frame:  decode_frame()  ->  follow_screen()  ->  draw_frame()  ->  sleep_until()
 *      follow_screen() checks that /dev/fb0 is still the same framebuffer. During boot the
 *      kernel swaps the early firmware framebuffer for the real graphics driver's; when that
 *      happens we switch to the new one and redraw.
 *   4. hold the last frame (for --hold seconds, or until told to quit), then exit
 *
 * The file format is described in docs/FORMAT.md.
 */

#include <errno.h>        /* errno */
#include <fcntl.h>        /* open */
#include <getopt.h>       /* getopt_long: command-line options */
#include <linux/fb.h>     /* framebuffer structs and ioctl numbers */
#include <linux/kd.h>     /* KDGETMODE: is a console in text mode? */
#include <signal.h>       /* sigaction: catching Ctrl+C */
#include <stdint.h>       /* uint8_t, uint32_t, ... fixed-size integers */
#include <stdio.h>        /* fprintf, perror */
#include <stdlib.h>       /* exit, malloc */
#include <string.h>       /* memcpy, memset, memcmp */
#include <sys/ioctl.h>    /* ioctl: asking a device driver for information */
#include <sys/mman.h>     /* mmap: treat a file or device as plain memory */
#include <sys/stat.h>     /* fstat: file size */
#include <time.h>         /* clock_gettime, clock_nanosleep */
#include <unistd.h>       /* close, sleep */
#include <zlib.h>         /* uncompress */

#define DEFAULT_HOLD_SECONDS     3    /* how long the last frame stays after the animation */
#define DEFAULT_TIMEOUT_SECONDS  30   /* hard limit on total run time (0 = no limit) */

#ifndef CONSOLE_DEVICE
#define CONSOLE_DEVICE "/dev/tty0"   /* tty0 = the virtual console currently on screen */
#endif

#define HEADER_SIZE       64
#define INDEX_ENTRY_SIZE  16

/* Values of the "compression" field in the pack header. */
#define COMP_RAW    0     /* frames stored as plain pixels */
#define COMP_ZLIB   1     /* each frame compressed with zlib */
#define COMP_DELTA  2     /* each frame = (frame XOR previous frame), then zlib */


/* ---------- data we keep about the pack and the screen ---------- */

typedef struct {
    const uint8_t *data;        /* the whole .bsp file, mapped into memory */
    size_t         size;        /* file size in bytes */
    uint32_t       width;       /* frame size in pixels */
    uint32_t       height;
    uint32_t       frame_count;
    uint32_t       fps_num;     /* frames per second = fps_num / fps_den */
    uint32_t       fps_den;
    int            compression; /* COMP_RAW, COMP_ZLIB or COMP_DELTA */
    uint64_t       index_offset;/* where the table of frame positions starts */
    size_t         frame_bytes; /* bytes in one decoded frame: width * height * 4 */
} Pack;

typedef struct {
    int      valid;             /* 1 = mapped to a framebuffer we can draw on, 0 = none right now */
    uint8_t *pixels;            /* memory of the top-left visible pixel */
    uint32_t width;             /* screen size in pixels */
    uint32_t height;
    uint32_t bytes_per_row;     /* may be larger than width * 4 */

    /* Kept so we can unmap it later and notice when the framebuffer has been replaced. */
    uint8_t      *memory;       /* start of the whole mapping */
    size_t        memory_length;
    char          id[16];       /* the driver's name for it, e.g. "simpledrmdrmfb" */
    unsigned long physical_address;
} Screen;

/* What the driver tells us about a framebuffer. */
typedef struct {
    struct fb_var_screeninfo var;   /* resolution, bits per pixel, scroll position */
    struct fb_fix_screeninfo fix;   /* name, bytes per row, memory address and size */
} ScreenInfo;


/* ---------- small helpers ---------- */

static volatile sig_atomic_t quit_requested;   /* set to 1 when Ctrl+C is pressed */

static void on_signal(int signal_number)
{
    (void)signal_number;
    quit_requested = 1;
}

/* Print an error and stop the program. */
static void die(const char *message)
{
    fprintf(stderr, "player: %s\n", message);
    exit(1);
}

/* Same, but also prints the system's reason (e.g. "Permission denied"). */
static void die_errno(const char *what)
{
    perror(what);
    exit(1);
}

/* The .bsp file stores numbers little-endian (lowest byte first).
 * These turn 2, 4 or 8 bytes in the file into one number. */
static uint16_t read_u16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static uint32_t read_u32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64(const uint8_t *p)
{
    uint64_t low  = read_u32(p);
    uint64_t high = read_u32(p + 4);
    return low | (high << 32);
}


/* ---------- 1. the pack file ---------- */

/* Open the .bsp file and fill in the Pack struct from its 64-byte header.
 *
 * Header layout (byte offset: field):
 *    0 magic "BSPK"     8 width        16 fps_num   20 frame_count   28 compression
 *                      12 height       18 fps_den   36 index_offset (8 bytes)
 */
static void load_pack(Pack *pack, const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        die_errno(path);

    struct stat info;
    if (fstat(fd, &info) < 0)
        die_errno("fstat");
    pack->size = info.st_size;
    if (pack->size < HEADER_SIZE)
        die("not a .bsp file (too small)");

    /* mmap makes the file appear as ordinary memory. Nothing is copied; the kernel loads
     * the parts we touch when we touch them. Once mapped we no longer need the file handle. */
    void *mapped = mmap(NULL, pack->size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED)
        die_errno("mmap pack");
    close(fd);
    pack->data = mapped;

    const uint8_t *header = pack->data;
    if (memcmp(header, "BSPK", 4) != 0)
        die("not a .bsp file (bad magic bytes)");

    pack->width        = read_u32(header + 8);
    pack->height       = read_u32(header + 12);
    pack->fps_num      = read_u16(header + 16);
    pack->fps_den      = read_u16(header + 18);
    pack->frame_count  = read_u32(header + 20);
    pack->compression  = header[28];
    pack->index_offset = read_u64(header + 36);
    pack->frame_bytes  = (size_t)pack->width * pack->height * 4;

    if (pack->width == 0 || pack->height == 0 || pack->width > 16384 || pack->height > 16384)
        die("bad frame size in header");
    if (pack->frame_count == 0 || pack->fps_num == 0 || pack->fps_den == 0)
        die("bad frame count or fps in header");
    if (pack->index_offset + (uint64_t)pack->frame_count * INDEX_ENTRY_SIZE > pack->size)
        die("pack is truncated");
}

/* Decode frame number `frame` into `out` (pack->frame_bytes long).
 * `previous` must be the already-decoded frame before this one (NULL for frame 0);
 * it is only used for delta-compressed packs.
 *
 * Each frame has a 16-byte entry in the index table:
 *    0: where its data starts in the file (8 bytes)   8: data length (4)   12: flags (4)
 * Flag bit 0 means "keyframe": a frame that does not depend on the previous one. */
static void decode_frame(const Pack *pack, uint32_t frame, const uint8_t *previous, uint8_t *out)
{
    const uint8_t *entry = pack->data + pack->index_offset + (uint64_t)frame * INDEX_ENTRY_SIZE;
    uint64_t offset      = read_u64(entry);
    uint32_t size        = read_u32(entry + 8);
    int      is_keyframe = read_u32(entry + 12) & 1;

    if (offset + size > pack->size)
        die("frame data is outside the file");
    const uint8_t *stored = pack->data + offset;

    if (pack->compression == COMP_RAW) {
        if (size < pack->frame_bytes)
            die("raw frame is too short");
        memcpy(out, stored, pack->frame_bytes);
        return;
    }

    /* zlib and delta packs: decompress first. */
    uLongf decoded_size = pack->frame_bytes;
    if (uncompress(out, &decoded_size, stored, size) != Z_OK || decoded_size != pack->frame_bytes)
        die("cannot decompress a frame");

    /* Delta packs: what we just decompressed is only the difference from the previous frame.
     * XOR it with the previous frame to get the real pixels. Keyframes are already complete. */
    if (pack->compression == COMP_DELTA && !is_keyframe) {
        if (previous == NULL)
            die("delta frame has no previous frame to build on");
        for (size_t i = 0; i < pack->frame_bytes; i++)
            out[i] ^= previous[i];
    }
}

/* How many nanoseconds after the start the given frame should appear. */
static uint64_t frame_start_time_ns(const Pack *pack, uint32_t frame)
{
    return (uint64_t)frame * pack->fps_den * 1000000000ULL / pack->fps_num;
}


/* ---------- 2. the screen ---------- */

/* Ask the driver about the framebuffer at `path`. On success returns NULL and leaves the device
 * open in *fd. On failure returns a message and leaves nothing open. */
static const char *query_screen(const char *path, int *fd, ScreenInfo *info)
{
    *fd = open(path, O_RDWR);
    if (*fd < 0)
        return strerror(errno);

    /* ioctl asks the display driver questions. */
    if (ioctl(*fd, FBIOGET_VSCREENINFO, &info->var) < 0 || ioctl(*fd, FBIOGET_FSCREENINFO, &info->fix) < 0) {
        const char *why = strerror(errno);
        close(*fd);
        return why;
    }
    return NULL;
}

/* Is the framebuffer described by `info` the one we are already drawing on?
 * The name, memory address and size together tell two framebuffers apart. */
static int same_screen(const Screen *screen, const ScreenInfo *info)
{
    char id[16];
    memcpy(id, info->fix.id, sizeof id);
    id[sizeof id - 1] = '\0';
    return strcmp(id, screen->id) == 0
        && info->fix.smem_start == screen->physical_address
        && info->var.xres == screen->width
        && info->var.yres == screen->height
        && info->fix.line_length == screen->bytes_per_row;
}

/* Open the framebuffer and map its pixel memory so we can write to it directly.
 * Returns NULL on success, or a message saying what went wrong. */
static const char *open_screen_quietly(Screen *screen, const char *path)
{
    int fd;
    ScreenInfo info;
    const char *problem = query_screen(path, &fd, &info);
    if (problem)
        return problem;

    /* The pack stores 4 bytes per pixel (blue, green, red, unused), so the screen must too. */
    if (info.var.bits_per_pixel != 32) {
        close(fd);
        return "screen is not 32 bits per pixel";
    }

    /* The visible area (starting at the scroll position) must lie inside the memory. */
    uint64_t first_byte = (uint64_t)info.var.yoffset * info.fix.line_length + (uint64_t)info.var.xoffset * 4;
    uint64_t last_byte  = first_byte + (uint64_t)(info.var.yres - 1) * info.fix.line_length
                          + (uint64_t)info.var.xres * 4;
    if (info.var.xres == 0 || info.var.yres == 0 || last_byte > info.fix.smem_len) {
        close(fd);
        return "framebuffer size does not fit its memory";
    }

    uint8_t *memory = mmap(NULL, info.fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED) {
        problem = strerror(errno);
        close(fd);
        return problem;
    }
    close(fd);

    memset(screen, 0, sizeof *screen);
    screen->valid         = 1;
    screen->memory        = memory;
    screen->memory_length = info.fix.smem_len;
    screen->pixels        = memory + first_byte;
    screen->width         = info.var.xres;
    screen->height        = info.var.yres;
    screen->bytes_per_row = info.fix.line_length;
    screen->physical_address = info.fix.smem_start;
    memcpy(screen->id, info.fix.id, sizeof info.fix.id);
    screen->id[sizeof screen->id - 1] = '\0';
    return NULL;
}

/* Stop using the current framebuffer. */
static void close_screen(Screen *screen)
{
    if (screen->memory)
        munmap(screen->memory, screen->memory_length);
    memset(screen, 0, sizeof *screen);
}

static void clear_screen(Screen *screen)
{
    if (!screen->valid)
        return;
    for (uint32_t y = 0; y < screen->height; y++)
        memset(screen->pixels + (size_t)y * screen->bytes_per_row, 0, (size_t)screen->width * 4);
}

/* During boot the kernel replaces the early firmware framebuffer with the real graphics driver's.
 * Memory we mapped from the old one stops reaching the display, so we must notice and move.
 * Call this before drawing. If the framebuffer was replaced, or had gone away and is back, this
 * switches to the new one, paints it black and returns 1: the caller must then draw the current
 * frame again. If nothing changed, or there is no screen right now, it returns 0. */
static int follow_screen(Screen *screen, const char *path)
{
    if (screen->valid) {
        int fd;
        ScreenInfo info;
        if (query_screen(path, &fd, &info) == NULL) {
            close(fd);
            if (same_screen(screen, &info))
                return 0;                       /* still the same one */
        }
        fprintf(stderr, "player: framebuffer %s was replaced or is gone\n", screen->id);   /* LOG */
        close_screen(screen);                   /* replaced, or gone */
    }
    if (open_screen_quietly(screen, path) != NULL)
        return 0;                               /* nothing to draw on yet; try again next time */
    fprintf(stderr, "player: now drawing on %s %ux%u\n", screen->id, screen->width, screen->height);   /* LOG */
    clear_screen(screen);
    return 1;
}

/* The text console draws a blinking cursor onto the same screen memory we draw to.
 * The escape sequence "ESC [ ? 25 l" tells it to hide the cursor and "ESC [ ? 25 h" shows it
 * again. We only do this on a console that is in text mode, so a desktop session's console is
 * never touched. If the player is killed before it can show the cursor again, type `reset`. */
static int console_fd = -1;      /* open console, only set if we hid its cursor */

static void show_cursor(void)
{
    if (console_fd >= 0) {
        ssize_t written = write(console_fd, "\033[?25h", 6);
        (void)written;
        close(console_fd);
        console_fd = -1;
    }
}

static void hide_cursor(void)
{
    int fd = open(CONSOLE_DEVICE, O_WRONLY);
    if (fd < 0)
        return;                                  /* not fatal: the cursor may just blink */

    int mode = -1;
    if (ioctl(fd, KDGETMODE, &mode) < 0 || mode != KD_TEXT || write(fd, "\033[?25l", 6) != 6) {
        close(fd);
        return;
    }
    console_fd = fd;
    atexit(show_cursor);                         /* runs on normal exit and on die() */
}

/* Copy one decoded frame to the middle of the screen.
 * If the frame is bigger than the screen, the edges are cut off.
 * If it is smaller, the border stays black (clear_screen painted it). */
static void draw_frame(Screen *screen, const Pack *pack, const uint8_t *frame)
{
    if (!screen->valid)
        return;

    uint32_t copy_width  = pack->width  < screen->width  ? pack->width  : screen->width;
    uint32_t copy_height = pack->height < screen->height ? pack->height : screen->height;

    uint32_t source_x = (pack->width  - copy_width)  / 2;     /* where to start reading the frame */
    uint32_t source_y = (pack->height - copy_height) / 2;
    uint32_t screen_x = (screen->width  - copy_width)  / 2;   /* where to start writing on screen */
    uint32_t screen_y = (screen->height - copy_height) / 2;

    for (uint32_t row = 0; row < copy_height; row++) {
        const uint8_t *from = frame + ((size_t)(source_y + row) * pack->width + source_x) * 4;
        uint8_t       *to   = screen->pixels + (size_t)(screen_y + row) * screen->bytes_per_row
                              + (size_t)screen_x * 4;
        memcpy(to, from, (size_t)copy_width * 4);
    }
}


/* ---------- 3. timing ---------- */

/* Sleep until `offset_ns` nanoseconds after `start`. Using a fixed point in time (not "sleep
 * 41 ms") means that if one frame is late, the next one waits less and playback catches up. */
static void sleep_until(struct timespec start, uint64_t offset_ns)
{
    struct timespec wake_time = start;
    wake_time.tv_sec  += offset_ns / 1000000000ULL;
    wake_time.tv_nsec += offset_ns % 1000000000ULL;
    if (wake_time.tv_nsec >= 1000000000L) {       /* nanoseconds overflowed into a second */
        wake_time.tv_sec  += 1;
        wake_time.tv_nsec -= 1000000000L;
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake_time, NULL);
}


/* Nanoseconds since `start`. */
static uint64_t elapsed_ns(struct timespec start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t seconds = (int64_t)now.tv_sec - (int64_t)start.tv_sec;
    int64_t nanos   = (int64_t)now.tv_nsec - (int64_t)start.tv_nsec;
    return (uint64_t)(seconds * 1000000000LL + nanos);
}

static uint64_t min_u64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}


/* ---------- command line ---------- */

static void usage(const char *program)
{
    fprintf(stderr,
            "usage: %s [options] file.bsp\n"
            "  --hold SECONDS|forever   keep the last frame this long after the animation (default %d)\n"
            "  --timeout SECONDS        always exit after this many seconds in total; 0 = no limit (default %d)\n"
            "  --fb DEVICE              framebuffer device (default /dev/fb0)\n"
            "Ctrl+C, SIGTERM and SIGHUP stop the player at any time.\n",
            program, DEFAULT_HOLD_SECONDS, DEFAULT_TIMEOUT_SECONDS);
}

/* Read a whole number of seconds from the command line, or stop with an error. */
static long parse_seconds(const char *text, const char *option)
{
    char *end;
    long value = strtol(text, &end, 10);
    if (*text == '\0' || *end != '\0' || value < 0 || value > 86400) {
        fprintf(stderr, "player: bad value '%s' for %s\n", text, option);
        exit(1);
    }
    return value;
}


/* ---------- main ---------- */

int main(int argc, char **argv)
{
    long        hold_seconds    = DEFAULT_HOLD_SECONDS;     /* -1 means "until told to quit" */
    long        timeout_seconds = DEFAULT_TIMEOUT_SECONDS;
    const char *screen_path     = "/dev/fb0";

    static const struct option options[] = {
        { "hold",    required_argument, NULL, 'h' },
        { "timeout", required_argument, NULL, 't' },
        { "fb",      required_argument, NULL, 'f' },
        { NULL, 0, NULL, 0 }
    };
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case 'h':
            hold_seconds = (strcmp(optarg, "forever") == 0) ? -1 : parse_seconds(optarg, "--hold");
            break;
        case 't':
            timeout_seconds = parse_seconds(optarg, "--timeout");
            break;
        case 'f':
            screen_path = optarg;
            break;
        default:
            usage(argv[0]);
            return 1;
        }
    }
    if (optind != argc - 1) {              /* exactly one file name must be left */
        usage(argv[0]);
        return 1;
    }
    const char *pack_path = argv[optind];

    Pack   pack;
    Screen screen;
    load_pack(&pack, pack_path);
    const char *problem = open_screen_quietly(&screen, screen_path);
    if (problem) {
        fprintf(stderr, "player: %s: %s\n", screen_path, problem);
        return 1;
    }
    fprintf(stderr, "player: drawing on %s %ux%u\n", screen.id, screen.width, screen.height);   /* LOG */
    clear_screen(&screen);
    hide_cursor();

    /* Ctrl+C, `kill` (SIGTERM) or a closed terminal (SIGHUP) set quit_requested instead of
     * killing the program mid-frame, so the cursor is always restored on the way out.
     * SA_RESTART is not set, so a sleeping program wakes up right away. */
    struct sigaction action = { .sa_handler = on_signal };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);

    /* All times below are "nanoseconds after the start of playback". */
    uint64_t timeout_ns = timeout_seconds ? (uint64_t)timeout_seconds * 1000000000ULL : UINT64_MAX;

    /* Two frame buffers: the frame being built, and the one before it (needed for delta).
     * Even frames use buffers[0], odd frames use buffers[1], so they swap every frame. */
    uint8_t *buffers[2] = { malloc(pack.frame_bytes), malloc(pack.frame_bytes) };
    if (buffers[0] == NULL || buffers[1] == NULL)
        die("out of memory");

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    const uint8_t *shown = NULL;     /* the last frame we drew, to redraw after a screen change */

    for (uint32_t frame = 0; frame < pack.frame_count && !quit_requested; frame++) {
        if (elapsed_ns(start) >= timeout_ns)
            break;

        uint8_t *current  = buffers[frame % 2];
        uint8_t *previous = (frame == 0) ? NULL : buffers[(frame + 1) % 2];

        decode_frame(&pack, frame, previous, current);
        follow_screen(&screen, screen_path);   /* switch if the framebuffer was replaced */
        draw_frame(&screen, &pack, current);
        shown = current;

        /* Wait for the next frame, but never past the timeout. */
        sleep_until(start, min_u64(frame_start_time_ns(&pack, frame + 1), timeout_ns));
    }

    /* Hold the last frame. This ends at the first of: a signal, the hold time, or the timeout. */
    uint64_t animation_end_ns = frame_start_time_ns(&pack, pack.frame_count);
    uint64_t hold_end_ns = (hold_seconds < 0) ? UINT64_MAX
                                              : animation_end_ns + (uint64_t)hold_seconds * 1000000000ULL;
    uint64_t stop_ns = min_u64(hold_end_ns, timeout_ns);

    /* Sleep in slices of 0.1 s, so a signal or the deadline is noticed promptly. Each slice also
     * checks the framebuffer: the swap to the real graphics driver can happen while we hold. */
    while (!quit_requested && elapsed_ns(start) < stop_ns) {
        if (follow_screen(&screen, screen_path) && shown != NULL)
            draw_frame(&screen, &pack, shown);
        sleep_until(start, min_u64(elapsed_ns(start) + 100000000ULL, stop_ns));
    }

    if (!quit_requested && timeout_ns < hold_end_ns && elapsed_ns(start) >= timeout_ns)
        fprintf(stderr, "player: timeout of %ld s reached, exiting\n", timeout_seconds);

    return 0;
}

/* Camera-layer alpha control for units whose device tree shows the tcc803x display layout.
 * Boot-started by NEMESIS for CAP_SYS_RAWIO. Only uid 1000 can request a camera
 * lease. During a lease it checks every millisecond that the camera layer is still see-through
 * (guard_camera) and the UI layer (guard_ui), and now and then that no other layer shows camera
 * memory (guard_layers); no framebuffer copies, overlay routing or mixer priority changes.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <unistd.h>

#define ENDPOINT "dev.skramer.dashcam.overlay"
#define AEN (1u << 11)
#define ASEL (1u << 24)
#define UPDATE (1u << 16)
#define ENABLE (1u << 28)
#define ALPHA_MASK 0x00ff00ffu
static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }
static volatile uint32_t *regs;
static uint32_t saved_bits, saved_alpha, saved_size;
static int hidden;
static uint32_t camera_base, camera_end;
#define REG(o) regs[(o) / 4]
/* The main screen's layers: RDMA n (0 UI, 1 camera, 2 and 3 video) and its mixer, WMIX0. */
#define CTRL(n) REG(0x400 + 0x100 * (n))
#define SIZE(n) REG(0x408 + 0x100 * (n))
#define BASE(n) REG(0x40c + 0x100 * (n))
#define ALPHA(n) REG(0x424 + 0x100 * (n))
#define WMIX0 0x1800
#define in_camera(a) ((a) >= camera_base && (a) < camera_end)

/* What a lease may log: snapshots of every layer and the mixer, so a camera that shows anyway can
 * be told apart (its alpha reset, a second layer showing camera memory, the mixer blending
 * differently). Bounded per lease; what's left out is counted. */
#define NOTES_PER_LEASE 12
#define LAYERS_EVERY_MS 50
static int notes, notes_skipped, rehides;
static uint32_t last_layers[4 * 4 + 8];

static void snapshot(const char *why) {
    char line[1024];
    int n = snprintf(line, sizeof line, "overlay: %s: ovp %u", why, REG(WMIX0) & 31);
    static const char *const names[] = {"ui", "camera", "video2", "video3"};
    for (int i = 0; i < 4 && n < (int)sizeof line; i++)
        n += snprintf(line + n, sizeof line - n, "; %s %08x size %08x base %08x%s alpha %08x", names[i],
                      CTRL(i), SIZE(i), BASE(i), in_camera(BASE(i)) ? " (camera ram)" : "", ALPHA(i));
    fprintf(stderr, "%s\n", line);
    n = snprintf(line, sizeof line, "overlay:   wmix0");
    for (unsigned o = 0; o < 0x100 && n < (int)sizeof line; o += 4)
        n += snprintf(line + n, sizeof line - n, "%s%08x", o % 32 ? " " : " | ", REG(WMIX0 + o));
    fprintf(stderr, "%s\n", line);
}

/* A snapshot, unless this lease has had its share. */
static void note(const char *why) {
    if (notes++ < NOTES_PER_LEASE) snapshot(why);
    else notes_skipped++;
}

/* Clears a layer's constant alpha and selects it, as hide() does for the camera. */
static void see_through(int n) {
    ALPHA(n) &= ~ALPHA_MASK;
    __sync_synchronize();
    CTRL(n) = (CTRL(n) & ~ASEL) | AEN | UPDATE;
    __sync_synchronize();
}

/* Switching screens, the hardware composer hides the UI layer (RDMA0) for a few frames
 * (tc_hide_fbTarget: framebuffer ioctl 0x91 sets its constant alpha to 0) so video layers under
 * it show. Where nothing is under the UI, the mixer shows UI pixels unblended (WMIX color control,
 * Telechips' default 0x20c44cc4: alpha only counts where both layers have pixels), so on a stock
 * unit the last frame simply stays up. The camera layer is under the UI, so there the camera
 * showed instead; the camera's own alpha doesn't count either, with nothing under it. While the
 * camera is hidden the helper checks every GUARD_MS and, finding the UI hidden that way with no
 * video layer on (RDMA2 and RDMA3 off), makes the UI's constant alpha opaque so its last frame
 * shows, as on a stock unit. A screen refresh can still come between the composer's hide and the
 * check, so now and then one frame of camera shows. With a video layer on, the UI is left
 * see-through for it, and the camera's alpha works there. (Changing the camera layer's color
 * control instead makes it black there with no delay, but black is what then shows.) */
#define UI_OPAQUE 0x00ff00ffu
#define GUARD_MS 1

/* Puts back the UI's constant alpha of 0 if it's our opaque one, for the next frame. */
static void ui_alpha_back(void) {
    if ((REG(0x424) & ALPHA_MASK) != UI_OPAQUE) return;
    REG(0x424) &= ~ALPHA_MASK;
    __sync_synchronize();
    REG(0x400) |= UPDATE;
    __sync_synchronize();
}

/* One check of the UI layer; see above. */
static void guard_ui(void) {
    uint32_t ui = REG(0x400), alpha = REG(0x424) & ALPHA_MASK;
    int hidden_ui = (ui & ENABLE) && (ui & AEN) && !(ui & ASEL);
    /* A layer showing camera memory is more camera, not video (see guard_layers). */
    int video = ((CTRL(2) & ENABLE) && !in_camera(BASE(2))) || ((CTRL(3) & ENABLE) && !in_camera(BASE(3)));
    if (hidden_ui && !video && alpha == 0) {
        REG(0x424) |= UI_OPAQUE;
        __sync_synchronize();
        REG(0x400) |= UPDATE;
        __sync_synchronize();
        fprintf(stderr, "overlay: UI hidden with nothing under the camera; holding its last frame\n");
    } else if (alpha == UI_OPAQUE && hidden_ui && video) {
        ui_alpha_back();
        fprintf(stderr, "overlay: a video layer came on; UI see-through again\n");
    }
}

/* The camera layer of the session hide() accepted is still up: same size, format and memory. A
 * camera restart in between (the kernel's recovery, or reset_vioc_path) gives the same answer, and
 * clears our alpha bits; that's what this is for. */
static int camera_session(void) {
    uint32_t ctrl = CTRL(1);
    return (ctrl & ENABLE) && (ctrl & 31) == 12 && SIZE(1) == saved_size && in_camera(BASE(1));
}

static int is_see_through(int n) {
    return (CTRL(n) & (AEN | ASEL)) == AEN && !(ALPHA(n) & ALPHA_MASK);
}

/* Every guard tick of a lease: if anything made the camera layer opaque again, undo that. Once,
 * after a head-unit restart, the camera stayed over Android Auto for the whole boot, with every
 * hide acknowledged; this is the cheap half of the fix, guard_layers the other. */
static void guard_camera(void) {
    if (!camera_session() || is_see_through(1)) return;
    rehides++;
    note("camera layer opaque again; making it see-through again");
    see_through(1);
}

/* RDMA2/3 showing camera memory: a second camera picture, which the camera layer's alpha can't
 * hide. Never seen on a working unit (the video layers read 0x89xxxxxx, the UI 0x88xxxxxx), but
 * it would explain a camera that stays up however often RDMA1 is made see-through. While the lease
 * lasts such a layer is made see-through too, and put back as soon as it shows something else. */
static uint32_t extra_bits[4], extra_alpha[4];
static int extra[4];

static void put_back(int n) {
    if (is_see_through(n)) {
        ALPHA(n) = (ALPHA(n) & ~ALPHA_MASK) | extra_alpha[n];
        __sync_synchronize();
        CTRL(n) = (CTRL(n) & ~(AEN | ASEL)) | extra_bits[n] | UPDATE;
        __sync_synchronize();
    }
    extra[n] = 0;
}

/* What the layers show and how the mixer stacks them, minus what changes every frame (buffer
 * addresses: only whether one is camera memory counts) or with every screen switch (the UI's
 * alpha, which the composer and guard_ui flip). */
static void layer_state(uint32_t *w) {
    int k = 0;
    for (int n = 0; n < 4; n++) {
        w[k++] = CTRL(n) & (n ? ENABLE | AEN | ASEL | 31 : ENABLE | 31);
        w[k++] = SIZE(n);
        w[k++] = in_camera(BASE(n));
        w[k++] = n ? ALPHA(n) & ALPHA_MASK : 0;
    }
    for (int i = 0; i < 8; i++) w[k++] = REG(WMIX0 + 4 * i) & ~(i ? 0 : UPDATE);
}

/* Every LAYERS_EVERY_MS of a lease. */
static void guard_layers(void) {
    int noted = notes;
    for (int n = 2; n < 4; n++) {
        int camera = (CTRL(n) & ENABLE) && in_camera(BASE(n));
        if (camera && !extra[n]) {
            extra_bits[n] = CTRL(n) & (AEN | ASEL);
            extra_alpha[n] = ALPHA(n) & ALPHA_MASK;
            extra[n] = 1;
            note(n == 2 ? "video2 shows camera memory; making it see-through"
                        : "video3 shows camera memory; making it see-through");
            see_through(n);
        } else if (camera && !is_see_through(n)) {
            rehides++;
            see_through(n);
        } else if (!camera && extra[n]) {
            put_back(n);
            fprintf(stderr, "overlay: video%d shows something else now; its alpha is back\n", n);
        }
    }
    uint32_t now[sizeof last_layers / sizeof *last_layers];
    layer_state(now);
    if (memcmp(now, last_layers, sizeof now)) {
        memcpy(last_layers, now, sizeof now);
        if (notes == noted) note("layers changed");  /* else just logged, before our own change */
    }
}

static void restore(void) {
    if (!hidden) return;
    for (int n = 2; n < 4; n++) if (extra[n]) put_back(n);
    ui_alpha_back();
    uint32_t ctrl = REG(0x500);
    /* A camera restart resets AEN. Do not restore saved values into a new
     * session after the driver has already restored its own settings. */
    if ((ctrl & (AEN | ASEL)) == AEN && REG(0x508) == saved_size) {
        REG(0x524) = (REG(0x524) & ~ALPHA_MASK) | saved_alpha;
        __sync_synchronize();
        REG(0x500) = (REG(0x500) & ~(AEN | ASEL)) | saved_bits | UPDATE;
        __sync_synchronize();
    }
    hidden = 0;
    if (rehides || notes_skipped)
        fprintf(stderr, "overlay: this lease made a layer see-through again %d times; %d snapshots left out\n",
                rehides, notes_skipped);
    fprintf(stderr, "overlay: restored camera alpha\n");
}

static int hide(unsigned w, unsigned h) {
    uint32_t ctrl = REG(0x500), base = REG(0x50c);
    uint64_t ring = (uint64_t)w * h * 16;
    if (hidden || w < 64 || h < 64 || w > 1920 || h > 1080 || (w | h) & 1 ||
        !(ctrl & ENABLE) || (ctrl & 31) != 12 ||
        REG(0x508) != ((h << 16) | w) || base < camera_base ||
        (uint64_t)base + (uint64_t)w * h * 4 > camera_end ||
        ring > camera_end - camera_base || REG(0x1808) != 0x02d00780) {
        fprintf(stderr, "overlay: refused %ux%u: rdma1 ctrl %08x size %08x base %08x, camera ram %08x-%08x, "
                "wmix0 size %08x%s\n", w, h, ctrl, REG(0x508), base, camera_base, camera_end, REG(0x1808),
                hidden ? ", already transparent" : "");
        return 0;
    }
    saved_bits = ctrl & (AEN | ASEL);
    saved_alpha = REG(0x524) & ALPHA_MASK;
    saved_size = REG(0x508);
    hidden = 1;
    notes = notes_skipped = rehides = 0;
    see_through(1);
    fprintf(stderr, "overlay: camera transparent (%ux%u)\n", w, h);
    layer_state(last_layers);
    note("layers");
    return 1;
}

static int read_request(int fd, unsigned char *buf, size_t size);

/* Waits for the client's release byte (or its end), guarding the UI layer meanwhile. */
static void await_release(int client) {
    unsigned char release;
    struct pollfd p = {client, POLLIN, 0};
    unsigned ticks = 0;
    while (!stopping) {
        int r = poll(&p, 1, GUARD_MS);
        if (r > 0 || (r < 0 && errno != EINTR)) break;
        if (r) continue;
        guard_camera();
        guard_ui();
        if (++ticks % (LAYERS_EVERY_MS / GUARD_MS) == 0) guard_layers();
    }
    if (!stopping && (p.revents & POLLIN)) recv(client, &release, 1, MSG_DONTWAIT);
}

static int read_request(int fd, unsigned char *buf, size_t size) {
    while (size && !stopping) {
        ssize_t n = recv(fd, buf, size, 0);
        if (n <= 0) return 0;
        buf += n; size -= (size_t)n;
    }
    return !stopping;
}

/* Big-endian 32-bit cells of a device-tree property; how many were read. */
static int dt_cells(const char *path, uint32_t *cells, int max) {
    unsigned char raw[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC), n = 0;
    if (fd < 0) return 0;
    ssize_t len = read(fd, raw, sizeof raw);
    close(fd);
    for (; len >= 4 * (n + 1) && n < max; n++)
        cells[n] = (uint32_t)raw[4 * n] << 24 | (uint32_t)raw[4 * n + 1] << 16 | (uint32_t)raw[4 * n + 2] << 8 | raw[4 * n + 3];
    return n;
}

/* The display block at 0x12000000, and the main display's layers RDMA 0-3 (the camera's RDMA1):
 * the layout every register access here assumes. */
static int vioc_layout(void) {
    uint32_t reg[2], rdma[5];
    if (dt_cells("/proc/device-tree/fbdisplay@12000000/reg", reg, 2) != 2 ||
        reg[0] != 0x12000000 || reg[1] < 0x2000) return 0;
    return dt_cells("/proc/device-tree/fbdisplay@12000000/fbdisplay0@12000000/telechips,rdma", rdma, 5) == 5 &&
        rdma[1] == 0 && rdma[2] == 1 && rdma[3] == 2 && rdma[4] == 3;
}

/* Nothing to do on this unit: stay up so NEMESIS doesn't restart (and log) it every 10 s. */
static int idle(const char *why, const char *device) {
    fprintf(stderr, "overlay: %s on %s; no register access\n", why, device);
    for (;;) pause();
}

int main(void) {
    char device[PROP_VALUE_MAX] = "";
    __system_property_get("ro.product.device", device);
    if (!vioc_layout()) return idle("different display layout", device);
    FILE *pmap = fopen("/proc/pmap", "r");
    char line[256], name[128]; unsigned base, size;
    while (pmap && fgets(line, sizeof line, pmap)) {
        if (sscanf(line, "%x %x %127s", &base, &size, name) == 3 && !strcmp(name, "rearcamera")) {
            if (size <= UINT32_MAX - base) { camera_base = base; camera_end = base + size; }
            break;
        }
    }
    if (pmap) fclose(pmap);
    if (!camera_base || camera_end <= camera_base) return idle("no rearcamera region in /proc/pmap", device);
    fprintf(stderr, "overlay: %s, camera ram %08x-%08x\n", device, camera_base, camera_end);
    int mem = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (mem < 0) { perror("overlay: /dev/mem (reboot after install/update)"); return 1; }
    regs = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0x12000000);
    close(mem);
    if (regs == MAP_FAILED) { perror("overlay: mmap"); return 1; }
    /* The UI guard has to see the composer's hide before the next screen refresh, with the
     * recorder keeping the CPUs busy: lowest real-time priority. It sleeps between checks. */
    struct sched_param rt = {1};
    if (sched_setscheduler(0, SCHED_FIFO, &rt)) perror("overlay: real-time priority");
    /* Keep the mapping; give up root and all capabilities before listening. */
    if (setgid(1000) || setuid(1000)) { perror("overlay: drop root"); return 1; }
    struct sigaction action; memset(&action, 0, sizeof action);
    action.sa_handler = stop;
    sigaction(SIGTERM, &action, NULL); sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL); signal(SIGPIPE, SIG_IGN);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un address; memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path + 1, ENDPOINT, sizeof ENDPOINT - 1);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address,
            offsetof(struct sockaddr_un, sun_path) + sizeof ENDPOINT) || listen(listener, 2)) {
        perror("overlay: socket"); return 1;
    }
    snapshot("at start");
    fprintf(stderr, "overlay: ready\n");
    while (!stopping) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) { if (errno == EINTR) continue; break; }
        struct ucred peer; socklen_t length = sizeof peer;
        if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &length) || peer.uid != 1000) {
            close(client); continue;
        }
        /* Bound partial commands, then sleep indefinitely for release/death. */
        struct timeval timeout = {0, 500000};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        unsigned char request[5];
        int ok = read_request(client, request, sizeof request) && request[0] == 'H' &&
            hide(((unsigned)request[1] << 8) | request[2], ((unsigned)request[3] << 8) | request[4]);
        if (ok) {
            timeout.tv_usec = 0;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
            if (send(client, "H", 1, MSG_NOSIGNAL) == 1) await_release(client);
            restore();
            send(client, "S", 1, MSG_NOSIGNAL);
        } else send(client, "N", 1, MSG_NOSIGNAL);
        close(client);
    }
    restore(); close(listener); munmap((void *)regs, 0x2000);
    return 0;
}

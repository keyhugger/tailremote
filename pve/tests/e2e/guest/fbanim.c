/*
 * Test-guest helper: animate at a fixed rate through raw DRM (dumb buffer + DIRTYFB), the way
 * a compositor presents frames, so the end-to-end test measures the display transport rather
 * than the kernel console's lazy flushing.
 *
 *   fbanim <seconds> [fps]     (prints "fbanim: N frames in S s" when done)
 *
 * Built statically on the host (gcc -static) and placed in the test initramfs.
 */
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void fill(uint32_t *px, uint32_t pitch_px, int x0, int y0, int w, int h, uint32_t c, int fw, int fh) {
    for (int y = y0 < 0 ? 0 : y0; y < y0 + h && y < fh; ++y)
        for (int x = x0 < 0 ? 0 : x0; x < x0 + w && x < fw; ++x) px[(size_t)y * pitch_px + (size_t)x] = c;
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5.0;
    int fps = argc > 2 ? atoi(argv[2]) : 60;
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open card0"); return 1; }

    struct drm_mode_card_res res = {0};
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { perror("getresources"); return 1; }
    uint32_t conns[8] = {0}, crtcs[8] = {0};
    res.connector_id_ptr = (uintptr_t)conns;
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.count_connectors = res.count_connectors > 8 ? 8 : res.count_connectors;
    res.count_crtcs = res.count_crtcs > 8 ? 8 : res.count_crtcs;
    res.count_fbs = res.count_encoders = 0;
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res)) { perror("getresources2"); return 1; }

    struct drm_mode_modeinfo modes[32];
    struct drm_mode_get_connector conn = {0};
    uint32_t conn_id = 0;
    for (uint32_t i = 0; i < res.count_connectors && !conn_id; ++i) {
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn)) continue;
        if (conn.connection != 1 || conn.count_modes == 0) continue;
        uint32_t n = conn.count_modes > 32 ? 32 : conn.count_modes;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        conn.count_modes = n;
        conn.modes_ptr = (uintptr_t)modes;
        if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) == 0) conn_id = conns[i];
    }
    if (!conn_id) { fprintf(stderr, "no connected output\n"); return 1; }
    struct drm_mode_modeinfo mode = modes[0];
    int W = mode.hdisplay, H = mode.vdisplay;

    struct drm_mode_create_dumb cd = { .width = (uint32_t)W, .height = (uint32_t)H, .bpp = 32 };
    if (xioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("create_dumb"); return 1; }
    struct drm_mode_fb_cmd fbc = { .width = (uint32_t)W, .height = (uint32_t)H, .pitch = cd.pitch, .bpp = 32,
                                   .depth = 24, .handle = cd.handle };
    if (xioctl(fd, DRM_IOCTL_MODE_ADDFB, &fbc)) { perror("addfb"); return 1; }
    struct drm_mode_map_dumb md = { .handle = cd.handle };
    if (xioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("map_dumb"); return 1; }
    uint32_t *px = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.offset);
    if (px == MAP_FAILED) { perror("mmap"); return 1; }
    uint32_t pitch_px = cd.pitch / 4;
    fill(px, pitch_px, 0, 0, W, H, 0x00203040, W, H);

    struct drm_mode_crtc crtc = { .crtc_id = crtcs[0], .fb_id = fbc.fb_id, .set_connectors_ptr = (uintptr_t)&conn_id,
                                  .count_connectors = 1, .mode = mode, .mode_valid = 1 };
    if (xioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc)) { perror("setcrtc"); return 1; }

    const int BW = 160, BH = 120;
    int x = 0, y = 0, dx = 9, dy = 5, frames = 0;
    double t0 = now_s(), next = t0;
    while (now_s() - t0 < secs) {
        int ox = x, oy = y;
        fill(px, pitch_px, x, y, BW, BH, 0x00203040, W, H);
        x += dx; y += dy;
        if (x < 0 || x + BW > W) { dx = -dx; x += 2 * dx; }
        if (y < 0 || y + BH > H) { dy = -dy; y += 2 * dy; }
        fill(px, pitch_px, x, y, BW, BH, 0x00f0c020 ^ (uint32_t)(frames * 0x010203), W, H);
        /* Damage = old box + new box, like a window moving under a compositor. */
        int x1 = ox < x ? ox : x, y1 = oy < y ? oy : y;
        int x2 = (ox > x ? ox : x) + BW, y2 = (oy > y ? oy : y) + BH;
        struct drm_clip_rect clip = { (unsigned short)x1, (unsigned short)y1,
                                      (unsigned short)(x2 > W ? W : x2), (unsigned short)(y2 > H ? H : y2) };
        struct drm_mode_fb_dirty_cmd dirty = { .fb_id = fbc.fb_id, .num_clips = 1, .clips_ptr = (uintptr_t)&clip };
        xioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
        frames++;
        next += 1.0 / fps;
        double wait = next - now_s();
        if (wait > 0) usleep((useconds_t)(wait * 1e6));
    }
    printf("fbanim: %d frames in %.2f s (%.1f fps) at %dx%d\n", frames, now_s() - t0, frames / (now_s() - t0), W, H);
    return 0;
}

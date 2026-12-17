/*
 * Test-guest helper: play a sine tone through the first ALSA playback device using raw PCM
 * ioctls (no alsa-lib in the test guest).
 *
 *   tone <seconds> [hz]     prints "tone: played N frames" when done
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sound/asound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define RATE 48000
#define PERIOD 1024
#define PERIODS 4

static void param_set_mask(struct snd_pcm_hw_params *p, int n, unsigned v) {
    struct snd_mask *m = &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];
    memset(m, 0, sizeof(*m));
    m->bits[v >> 5] |= 1u << (v & 31);
}

static void param_set_int(struct snd_pcm_hw_params *p, int n, unsigned v) {
    struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    i->min = i->max = v;
    i->integer = 1;
}

static void param_init(struct snd_pcm_hw_params *p) {
    memset(p, 0, sizeof(*p));
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++)
        memset(&p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0xff, sizeof(struct snd_mask));
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++) {
        struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
        i->min = 0;
        i->max = ~0u;
    }
    p->rmask = ~0u;
    p->info = ~0u;
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 3.0;
    double hz = argc > 2 ? atof(argv[2]) : 440.0;
    int fd = open("/dev/snd/pcmC0D0p", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open pcmC0D0p");
        return 1;
    }
    struct snd_pcm_hw_params hw;
    param_init(&hw);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    param_set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_RATE, RATE);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
    param_set_int(&hw, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
        perror("HW_PARAMS");
        return 1;
    }
    struct snd_pcm_sw_params sw;
    memset(&sw, 0, sizeof(sw));
    sw.period_step = 1;
    sw.avail_min = PERIOD;
    sw.start_threshold = PERIOD;
    sw.stop_threshold = PERIOD * PERIODS;
    sw.boundary = PERIOD * PERIODS;
    while (sw.boundary * 2 <= (unsigned long)(~0ul >> 2)) sw.boundary *= 2;
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) perror("SW_PARAMS (continuing)");
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
        perror("PREPARE");
        return 1;
    }
    int16_t buf[PERIOD * 2];
    long total = (long)(secs * RATE), played = 0;
    double phase = 0.0, step = 2.0 * M_PI * hz / RATE;
    while (played < total) {
        for (int i = 0; i < PERIOD; i++) {
            int16_t s = (int16_t)(sin(phase) * 12000.0);
            buf[i * 2] = buf[i * 2 + 1] = s;
            phase += step;
        }
        struct snd_xferi x = { .buf = buf, .frames = PERIOD };
        if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
            if (errno == EPIPE) {
                ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
                continue;
            }
            perror("WRITEI");
            return 1;
        }
        played += (long)x.result;
    }
    ioctl(fd, SNDRV_PCM_IOCTL_DRAIN);
    printf("tone: played %ld frames\n", played);
    return 0;
}

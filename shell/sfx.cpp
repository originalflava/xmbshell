/* PS3 XMB sound effects (WAVs in ur0:data/psp2xmb/sounds/, shipped in the
 * release from shell/sounds/).
 *
 * Never blocks a frame: sfx_play() only stores a request and signals a
 * semaphore. One audio thread (started after "theme done", rule 6) owns all
 * file I/O and sceAudioOut. Short sounds (<= 16 KB PCM) are loaded once into
 * the paf heap (~30 KB, nothing in the surface pool); longer ones stream from
 * the file one 256-frame grain at a time (1 KB buffer). The audio port is
 * opened per sound and released when it ends, so SceShell / apps keep every
 * port while the XMB is quiet. Up to 2 sounds mix (sfx_thread), none cuts
 * another off. Format: 48 kHz 16-bit PCM, mono
 * or stereo. */
#include <psp2/audioout.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <stdint.h>
#include <stddef.h>

extern "C" void xs_log(const char *fmt, ...);
extern "C" void *sce_paf_malloc(size_t size);

#define SFX_DIR "ur0:data/psp2xmb/sounds/"
#define GRAIN 256
#define RESIDENT_MAX (16 * 1024)

enum { SFX_CURSOR, SFX_DECIDE, SFX_CANCEL, SFX_OPTION, SFX_CATEGORY, SFX_OK, SFX_NG, SFX_N };
/* cursor, option and category are the PS3's decide sound (user: same file):
 * loaded once, aliased. No error sound (user removed it). */
static const char *const k_file[SFX_N] = {NULL, "snd_decide.wav", "snd_cancel.wav", NULL, NULL, "snd_system_ok.wav", NULL};
static int alias(int id) { return id == SFX_CURSOR || id == SFX_OPTION || id == SFX_CATEGORY ? SFX_DECIDE : id; }

struct Snd {
    int16_t *pcm; /* resident PCM, or NULL: stream from the file */
    uint32_t bytes, data_off;
    uint8_t ch, ok;
};
static Snd s_snd[SFX_N];
static volatile int s_req = -1, s_on = 1;
static SceUID s_sema = -1;

extern "C" void sfx_enable(int on) { s_on = on; }
static volatile int s_vol = SCE_AUDIO_VOLUME_0DB; /* XMB Settings "Sound volume" */
extern "C" void sfx_volume(int level) { /* 0 low, 1 mid, 2 high */
    static const int k[3] = {SCE_AUDIO_VOLUME_0DB * 30 / 100, SCE_AUDIO_VOLUME_0DB * 60 / 100, SCE_AUDIO_VOLUME_0DB};
    s_vol = k[level < 0 || level > 2 ? 2 : level];
}

extern "C" void sfx_play(int id) {
    if (id < 0 || id >= SFX_N) return;
    if (id == SFX_CURSOR) { /* fast scrolling: one click per 35 ms at most, under the 50 ms
                              * fastest key repeat, so every step clicks (60 ms dropped every other: uneven, user) */
        static SceUInt64 last;
        SceUInt64 t = sceKernelGetProcessTimeWide();
        if (t - last < 35000) return;
        last = t;
    }
    id = alias(id);
    if (!s_on || s_sema < 0 || !s_snd[id].ok) return;
    s_req = id;
    sceKernelSignalSema(s_sema, 1);
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* reads the header, keeps short sounds; 1 = playable */
static int snd_load(int id) {
    if (!k_file[id]) return 0;
    char path[64];
    sceClibSnprintf(path, sizeof path, SFX_DIR "%s", k_file[id]);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    uint8_t h[128];
    int n = sceIoRead(fd, h, sizeof h), ok = 0;
    Snd &s = s_snd[id];
    if (n >= 44 && !sceClibMemcmp(h, "RIFF", 4) && !sceClibMemcmp(h + 8, "WAVE", 4)) {
        int fmt_ok = 0;
        for (int i = 12; i + 8 <= n;) {
            uint32_t sz = le32(h + i + 4);
            if (!sceClibMemcmp(h + i, "fmt ", 4) && i + 24 <= n) {
                int tag = h[i + 8] | h[i + 9] << 8, ch = h[i + 10], bits = h[i + 22];
                fmt_ok = tag == 1 && (ch == 1 || ch == 2) && bits == 16 && le32(h + i + 12) == 48000;
                s.ch = (uint8_t)ch;
            } else if (!sceClibMemcmp(h + i, "data", 4)) {
                s.data_off = i + 8, s.bytes = sz;
                ok = fmt_ok && sz > 0;
                break;
            }
            i += 8 + sz + (sz & 1);
        }
    }
    if (ok && s.bytes <= RESIDENT_MAX && (s.pcm = (int16_t *)sce_paf_malloc(s.bytes))) {
        sceIoLseek(fd, s.data_off, SCE_SEEK_SET);
        if (sceIoRead(fd, s.pcm, s.bytes) != (int)s.bytes) ok = 0; /* (a short file: nothing played) */
    }
    sceIoClose(fd);
    s.ok = (uint8_t)ok;
    return ok;
}

/* user (p43: "the click starts fading out after many scrolls"): sounds no
 * longer cut each other (each cut faded the last click out); up to 2 play at
 * once, mixed, as the PS3's overlapping cursor clicks. A third replaces the
 * one nearest its end. */
#define VOICES 2
struct Voice {
    int id;
    uint32_t pos, frames;
    SceUID fd; /* streamed sounds only */
};
static void voice_end(Voice &v) {
    if (v.fd >= 0) sceIoClose(v.fd);
    v.id = -1, v.fd = -1;
}
static void voice_start(Voice *v, int id) {
    Voice *w = &v[0];
    for (int i = 0; i < VOICES; i++) {
        if (v[i].id < 0) {
            w = &v[i];
            break;
        }
        if (v[i].frames - v[i].pos < w->frames - w->pos) w = &v[i];
    }
    voice_end(*w);
    Snd &s = s_snd[id];
    if (!s.pcm) {
        char path[64];
        sceClibSnprintf(path, sizeof path, SFX_DIR "%s", k_file[id]);
        w->fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (w->fd < 0) return;
        sceIoLseek(w->fd, s.data_off, SCE_SEEK_SET);
    }
    w->id = id, w->pos = 0, w->frames = s.bytes / (s.ch * 2u);
}

static int sfx_thread(SceSize, void *) {
    int16_t *buf = (int16_t *)sce_paf_malloc(GRAIN * 4); /* one stereo grain */
    int found = 0, files = 0, resident = 0;
    for (int i = 0; i < SFX_N; i++)
        files += k_file[i] != NULL, found += snd_load(i), resident += s_snd[i].pcm ? (int)s_snd[i].bytes : 0;
    xs_log("sfx: %d/%d sounds (%d KB resident), %s", found, files, resident / 1024, buf ? "ready" : "no buffer");
    if (!buf) return 0;
    Voice v[VOICES];
    for (int i = 0; i < VOICES; i++) v[i].id = -1, v[i].fd = -1;
    for (;;) {
        sceKernelWaitSema(s_sema, 1, NULL);
        int id = s_req;
        s_req = -1;
        if (id < 0) continue;
        int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, 48000, SCE_AUDIO_OUT_MODE_STEREO);
        int main_err = port;
        if (port < 0) /* SceShell may hold the main port: a voice port mixes the same */
            port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_VOICE, GRAIN, 48000, SCE_AUDIO_OUT_MODE_STEREO);
        static int plays;
        if (plays++ < 4) xs_log("sfx: play %s, main port 0x%08X, port 0x%08X, vol %d", k_file[id], main_err, port, s_vol);
        if (port < 0) {
            static int warned;
            if (!warned++) xs_log("sfx: no audio port 0x%08X", port);
            continue;
        }
        static int logged;
        if (!logged++) xs_log("sfx: %d sounds mixed at once (no cut-offs), port kept 300 ms between sounds", VOICES);
        int vol_set = -1;
        voice_start(v, id);
        /* the port stays open while sounds follow each other (300 ms after the last) */
        for (;;) {
            int r = s_req;
            if (r >= 0) s_req = -1, voice_start(v, r);
            int active = 0;
            for (int i = 0; i < VOICES; i++) active |= v[i].id >= 0;
            if (!active) {
                sceAudioOutOutput(port, NULL); /* wait for the last grain */
                SceUInt wait_us = 300000;
                if (sceKernelWaitSema(s_sema, 1, &wait_us) < 0) break; /* quiet 300 ms: give the port back */
                continue;
            }
            if (vol_set != s_vol) {
                int vol[2] = {s_vol, s_vol};
                sceAudioOutSetVolume(port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);
                vol_set = s_vol;
            }
            int32_t mix[GRAIN * 2];
            sceClibMemset(mix, 0, sizeof mix);
            for (int i = 0; i < VOICES; i++) {
                Voice &w = v[i];
                if (w.id < 0) continue;
                Snd &s = s_snd[w.id];
                uint32_t frame_bytes = s.ch * 2u, k = w.frames - w.pos < GRAIN ? w.frames - w.pos : GRAIN;
                int16_t tmp[GRAIN * 2]; /* one streamed grain */
                const int16_t *src = s.pcm ? s.pcm + w.pos * s.ch : tmp;
                if (!s.pcm && (w.fd < 0 || sceIoRead(w.fd, tmp, k * frame_bytes) != (int)(k * frame_bytes))) {
                    voice_end(w);
                    continue;
                }
                for (uint32_t f = 0; f < k; f++) mix[f * 2] += src[f * s.ch], mix[f * 2 + 1] += src[f * s.ch + (s.ch - 1)];
                w.pos += k;
                if (w.pos >= w.frames) voice_end(w);
            }
            for (int f = 0; f < GRAIN * 2; f++) buf[f] = (int16_t)(mix[f] > 32767 ? 32767 : mix[f] < -32768 ? -32768 : mix[f]);
            int out = sceAudioOutOutput(port, buf); /* blocks this thread only */
            if (out < 0 && plays <= 4) xs_log("sfx: output 0x%08X", out);
        }
        for (int i = 0; i < VOICES; i++) voice_end(v[i]);
        sceAudioOutReleasePort(port);
    }
    return 0;
}

static SceUID s_sfx_tid = -1;
extern "C" void sfx_start(void) {
    if (s_sema >= 0) return;
    s_sema = sceKernelCreateSema("psp2xmb_sfx", 0, 0, 1, NULL);
    SceUID t = s_sema >= 0 ? sceKernelCreateThread("psp2xmb_sfx", sfx_thread, 0x40, 0x3000, 0, 0, NULL) /* 12 KB: the mixer keeps 3 KB of grains on the stack */ : -1;
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) xs_log("sfx: thread failed 0x%08X", t);
    else s_sfx_tid = t;
}
extern "C" int sfx_thread_id(void) { return s_sfx_tid; } /* main.cpp: stack use line */

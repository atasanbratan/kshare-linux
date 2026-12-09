// kshare — Linux sender for the Horion HG-2S wireless presentation dongle
// (USB 022b:3001). Protocol reverse-engineered from the macOS KShare.app
// shipped on the dongle.
//
// Wire format: HID report id 8, 4096-byte reports on the vendor interface
// (usage page 0xff00). Each logical message is split into chunks:
//   [0]    report id (8)
//   [1]    message type
//   [2..7] "HENGAI"
//   [8..9] u16 sequence (per message)
//   [10..11] u16 chunk count
//   [12..13] u16 chunk index
//   [14..15] u16 chunk payload length (<= 4064)
//   [16..31] zero
//   [32..]   payload
// Types sent: 0x00 hello, 0x03 start/stop video, 0x04 exit, 0x0b H.264 NAL
// (Annex-B, 4-byte start code), 0x0c AAC ADTS frame, 0x66 heartbeat,
// 0xc9 TV data (0x200c = audio format). Types received: 0x65 status,
// 0x66 heartbeat, 0x67 event, 0x6b quality request, 0xca/0xcb update info.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REPORT_ID 8
#define REPORT_SIZE 4096
#define HDR 32
#define CHUNK (REPORT_SIZE - HDR) /* 4064 */

static int hid_fd = -1;
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t seq;
static volatile int running = 1;
static volatile int restart_pipeline;
static volatile long long last_send_ms;
static int verbose, fixed_fps;
static int want_w = 1920, want_h = 1080, want_fps = 15;
static pid_t pipe_pid;

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "kshare: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---------- device discovery ---------- */

static int find_hidraw(char *out, size_t n) {
    DIR *d = opendir("/sys/class/hidraw");
    if (!d) return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char p[512], buf[4096];
        snprintf(p, sizeof p, "/sys/class/hidraw/%s/device/uevent", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        size_t r = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[r] = 0;
        if (!strstr(buf, "HID_ID=0003:0000022B:00003001")) continue;
        snprintf(p, sizeof p, "/sys/class/hidraw/%s/device/report_descriptor", e->d_name);
        f = fopen(p, "rb");
        if (!f) continue;
        uint8_t rd[8];
        r = fread(rd, 1, sizeof rd, f);
        fclose(f);
        /* vendor interface: Usage Page 0xff00, Usage 1 */
        if (r >= 5 && rd[0] == 0x06 && rd[1] == 0x00 && rd[2] == 0xff) {
            snprintf(out, n, "/dev/%s", e->d_name);
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

/* ---------- message send ---------- */

static int send_msg(uint8_t type, const void *data, int len) {
    static uint8_t pkt[REPORT_SIZE];
    const uint8_t *src = data;
    int chunks = len > 0 ? (len + CHUNK - 1) / CHUNK : 0; /* matches KShare: 0 for empty */
    pthread_mutex_lock(&wlock);
    if (hid_fd < 0) { pthread_mutex_unlock(&wlock); return -1; }
    uint16_t s = seq++;
    int idx = 0, ret = 0;
    do {
        int n = len > CHUNK ? CHUNK : (len > 0 ? len : 0);
        memset(pkt, 0, HDR);
        pkt[0] = REPORT_ID;
        pkt[1] = type;
        memcpy(pkt + 2, "HENGAI", 6);
        put16(pkt + 8, s);
        put16(pkt + 10, chunks);
        put16(pkt + 12, idx);
        put16(pkt + 14, n);
        if (n) memcpy(pkt + HDR, src, n);
        if (n < CHUNK) memset(pkt + HDR + n, 0, CHUNK - n);
        ssize_t w = write(hid_fd, pkt, REPORT_SIZE);
        if (w < 0) { logf_("hid write failed: %s", strerror(errno)); ret = -1; break; }
        src += n; len -= n; idx++;
    } while (len > 0);
    last_send_ms = now_ms();
    pthread_mutex_unlock(&wlock);
    return ret;
}

static void send_hello(void) {
    uint8_t b[0xb0] = {0};
    put32(b + 0, 0xb0);
    put32(b + 4, 2);
    memcpy(b + 8, "11", 2);
    memcpy(b + 0x28, "macOS", 5); /* receiver knows macOS/Windows clients */
    put32(b + 0x68, 2);
    const char *u = getenv("USER");
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_name) u = pw->pw_name;
    if (u) strncpy((char *)b + 0x6c, u, 0x3f);
    put16(b + 0xac, want_w);
    put16(b + 0xae, want_h);
    send_msg(0x00, b, sizeof b);
}

static void send_start(int w, int h) {
    uint8_t b[0x1c] = {0};
    put32(b + 0, 0x1c);
    put32(b + 4, w ? 1 : 0);
    put32(b + 8, w);
    put32(b + 12, h);
    put32(b + 20, 1);
    send_msg(0x03, b, sizeof b);
}

static void send_audio_format(void) {
    /* writeTVData(0x200c, {0x14, 2ch, 44100, 2, ASC 0x12 0x10}) via type 0xc9 */
    uint8_t b[8 + 0x14] = {0};
    put32(b + 0, 0x200c);
    put32(b + 4, 0x14);
    uint8_t *p = b + 8;
    put32(p + 0, 0x14);
    put32(p + 4, 2);
    put32(p + 8, 44100);
    put32(p + 12, 2);
    p[16] = 0x12; p[17] = 0x10; /* AudioSpecificConfig: AAC-LC 44.1k stereo */
    send_msg(0xc9, b, sizeof b);
}

/* ---------- receive ---------- */

static void hexdump(const char *tag, const uint8_t *d, int n) {
    fprintf(stderr, "kshare: %s (%d bytes):", tag, n);
    for (int i = 0; i < n && i < 192; i++) fprintf(stderr, "%s%02x", i % 32 ? " " : "\n  ", d[i]);
    fputc('\n', stderr);
}

static int connected = -1;

static void handle_msg(int type, const uint8_t *d, int n) {
    if (verbose || (type != 0x66)) {
        char t[32];
        snprintf(t, sizeof t, "rx type 0x%02x", type);
        if (verbose) hexdump(t, d, n);
    }
    switch (type) {
    case 0x65: { /* connection status, 0xb8 bytes */
        uint8_t s[0xb8] = {0};
        memcpy(s, d, n < (int)sizeof s ? n : (int)sizeof s);
        int link = get32(s + 4) && get32(s + 0x8c);
        static int showing = -1;
        int on = get32(s + 0x90) == 1;
        if (link != connected) {
            if (link) logf_("receiver %.24s connected (%.16s)", (char *)s + 8, (char *)s + 0x48);
            else logf_("receiver not connected (waiting for receiver / pairing)");
            if (link && connected == 0) restart_pipeline = 1; /* force fresh keyframe */
            connected = link;
        }
        if (link && on != showing) {
            if (on) logf_("receiver is showing your screen");
            else if (showing == 1) logf_("receiver stopped showing");
            showing = on;
        }
        break;
    }
    case 0x6b: { /* receiver asks for a quality level */
        /* {u32 size, u32 display w, u32 display h, u32 quality} */
        int q = n >= 16 ? (int)get32(d + 12) : 0;
        int w = 1920, h = 1080, fps = 15;
        if (q >= 2 && q <= 4) { static const int f[] = {10, 10, 15}; w = 1600; h = 900; fps = f[q - 2]; }
        if (verbose) logf_("receiver display %ux%u, quality %d -> %dx%d@%d", get32(d + 4), get32(d + 8), q, w, h, fps);
        if (w != want_w || h != want_h || (!fixed_fps && fps != want_fps)) {
            want_w = w; want_h = h; if (!fixed_fps) want_fps = fps;
            restart_pipeline = 1;
        }
        break;
    }
    case 0x67: {
        uint32_t ev = n >= 8 ? get32(d + 4) : 0;
        logf_("event 0x%x", ev);
        break;
    }
    default:
        break;
    }
}

static void *reader(void *arg) {
    (void)arg;
    static uint8_t pkt[REPORT_SIZE];
    static uint8_t msg[0x180000];
    int mlen = 0, mtype = -1, mtotal = 0, midx = 0, mseq = -1;
    while (running) {
        struct pollfd p = {hid_fd, POLLIN, 0};
        int r = poll(&p, 1, 500);
        if (r <= 0) continue;
        if (p.revents & (POLLERR | POLLHUP)) { logf_("dongle removed"); running = 0; break; }
        ssize_t n = read(hid_fd, pkt, sizeof pkt);
        if (n < HDR) { if (n < 0 && errno != EAGAIN) { logf_("hid read: %s", strerror(errno)); running = 0; } continue; }
        if (memcmp(pkt + 2, "HENGAI", 6)) continue;
        int type = pkt[1], s = pkt[8] | pkt[9] << 8, total = pkt[10] | pkt[11] << 8;
        int idx = pkt[12] | pkt[13] << 8, len = pkt[14] | pkt[15] << 8;
        if (len > n - HDR) len = n - HDR;
        if (idx == 0) { mlen = 0; mtype = type; mtotal = total; mseq = s; midx = 0; }
        else if (s != mseq || idx != midx + 1) { mtype = -1; continue; }
        else midx = idx;
        if (mtype < 0 || mlen + len > (int)sizeof msg) continue;
        memcpy(msg + mlen, pkt + HDR, len);
        mlen += len;
        if (midx + 1 >= mtotal) { handle_msg(mtype, msg, mlen); mtype = -1; }
    }
    return NULL;
}

static void *heartbeat(void *arg) {
    (void)arg;
    uint32_t cnt = 1;
    while (running) {
        sleep(1);
        if (now_ms() - last_send_ms > 1000) {
            uint8_t b[0xa0] = {0};
            put32(b, 0xa0);
            put32(b + 4, ++cnt);
            send_msg(0x66, b, sizeof b);
        }
    }
    return NULL;
}

/* ---------- capture pipeline ---------- */

static char monitor[64] = "";
static int with_audio = 1, bitrate_k = 0, gpu_enc = 1;

static int vid_fd = -1, aud_fd = -1;

static void stop_pipeline(void) {
    if (pipe_pid > 0) {
        kill(-pipe_pid, SIGTERM);
        for (int i = 0; i < 20 && waitpid(pipe_pid, NULL, WNOHANG) == 0; i++) usleep(100000);
        kill(-pipe_pid, SIGKILL);
        waitpid(pipe_pid, NULL, 0);
        pipe_pid = 0;
    }
    if (vid_fd >= 0) close(vid_fd), vid_fd = -1;
    if (aud_fd >= 0) close(aud_fd), aud_fd = -1;
}

static int start_pipeline(void) {
    int vp[2], ap[2];
    if (pipe(vp) || pipe(ap)) return -1;
    int br = bitrate_k ? bitrate_k : (want_w >= 1920 ? 4000 : 3000);
    char cmd[2048];
    if (gpu_enc) {
        /* single hardware encode: gsr writes raw Annex-B H.264 straight to us */
        snprintf(cmd, sizeof cmd,
            "gpu-screen-recorder -w %s -c h264 -k h264 -s %dx%d -f %d -fm cfr -bm cbr -q %d -keyint 1 "
            "-tune performance -cursor yes -o /dev/stdout 2>/dev/null & "
            "%s wait",
            monitor, want_w, want_h, want_fps, br,
            with_audio ? "ffmpeg -hide_banner -loglevel error -fflags nobuffer -f pulse -fragment_size 4096 "
                         "-i \"$(pactl get-default-sink).monitor\" -c:a aac -ar 44100 -ac 2 -b:a 128k "
                         "-flush_packets 1 -f adts pipe:3 </dev/null & " : "");
    } else
    snprintf(cmd, sizeof cmd,
        "exec gpu-screen-recorder -w %s -c mpegts -k h264 -f %d -fm cfr -cursor yes %s -o /dev/stdout 2>/dev/null | "
        "exec ffmpeg -hide_banner -loglevel error -probesize 64k -analyzeduration 500k -fflags nobuffer -flags low_delay "
        "-i pipe:0 -map 0:v:0 -vf scale=%d:%d:flags=bilinear,format=yuv420p -r %d "
        "-c:v libx264 -preset ultrafast -tune zerolatency -profile:v baseline -coder 0 -bf 0 "
        "-g %d -b:v %dk -maxrate %dk -bufsize %dk -x264-params repeat-headers=1:aud=0:sliced-threads=0:slices=1 "
        "-flush_packets 1 -f h264 pipe:1 %s",
        monitor, want_fps, with_audio ? "-a default_output -ac aac" : "",
        want_w, want_h, want_fps, want_fps * 2, br, br, br / 2,
        with_audio ? "-map 0:a:0 -c:a aac -ar 44100 -ac 2 -b:a 128k -flush_packets 1 -f adts pipe:3" : "");
    if (verbose) logf_("pipeline: %s", cmd);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setpgid(0, 0);
        dup2(vp[1], 1);
        dup2(ap[1], 3);
        close(vp[0]); close(ap[0]);
        if (vp[1] != 1 && vp[1] != 3) close(vp[1]);
        if (ap[1] != 3 && ap[1] != 1) close(ap[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    pipe_pid = pid;
    close(vp[1]); close(ap[1]);
    vid_fd = vp[0];
    aud_fd = ap[0];
    return 0;
}

/* Annex-B parser: emits each NAL with a 4-byte start code. */
static uint8_t vbuf[4 << 20];
static int vlen;

static void emit_nal(const uint8_t *nal, int n) {
    static uint8_t out[4 << 20];
    if (n <= 0) return;
    int t = nal[0] & 0x1f;
    if (t == 6 || t == 9 || t == 12) return; /* drop SEI / AUD / filler */
    if (n + 4 > (int)sizeof out) return;
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    memcpy(out + 4, nal, n);
    send_msg(0x0b, out, n + 4);
}

static int find_sc(const uint8_t *b, int from, int len, int *sclen) {
    for (int i = from; i + 3 <= len; i++) {
        if (b[i] == 0 && b[i + 1] == 0) {
            if (b[i + 2] == 1) { *sclen = 3; return i; }
            if (i + 4 <= len && b[i + 2] == 0 && b[i + 3] == 1) { *sclen = 4; return i; }
        }
    }
    return -1;
}

static void video_data(void) {
    int sl, start = find_sc(vbuf, 0, vlen, &sl);
    if (start < 0) { if (vlen > 4) { memmove(vbuf, vbuf + vlen - 3, 3); vlen = 3; } return; }
    int consumed = start;
    for (;;) {
        int body = start + sl, sl2;
        int next = find_sc(vbuf, body, vlen, &sl2);
        if (next < 0) break;
        int end = next;
        while (end > body && vbuf[end - 1] == 0) end--; /* trailing zero bytes */
        emit_nal(vbuf + body, end - body);
        start = next; sl = sl2; consumed = next;
    }
    memmove(vbuf, vbuf + consumed, vlen - consumed);
    vlen -= consumed;
}

static uint8_t abuf[1 << 16];
static int alen;

static void audio_data(void) {
    int off = 0;
    while (alen - off >= 7) {
        uint8_t *h = abuf + off;
        if (h[0] != 0xff || (h[1] & 0xf0) != 0xf0) { off++; continue; }
        int fl = ((h[3] & 3) << 11) | (h[4] << 3) | (h[5] >> 5);
        if (fl < 7) { off++; continue; }
        if (alen - off < fl) break;
        if (connected != 0) send_msg(0x0c, h, fl);
        off += fl;
    }
    memmove(abuf, abuf + off, alen - off);
    alen -= off;
}

static void on_signal(int s) { (void)s; running = 0; }

static void detect_monitor(void) {
    if (monitor[0]) return;
    FILE *f = popen("hyprctl monitors -j 2>/dev/null | grep -m1 '\"name\"' | cut -d'\"' -f4", "r");
    if (f) {
        if (fgets(monitor, sizeof monitor, f)) monitor[strcspn(monitor, "\n")] = 0;
        pclose(f);
    }
    if (!monitor[0]) strcpy(monitor, "portal");
}

static void usage(void) {
    fprintf(stderr,
        "usage: kshare [-m MONITOR|portal] [-n] [-b KBPS] [-f FPS] [-x] [-v]\n"
        "  -m  monitor to share (default: first Hyprland monitor; 'portal' asks)\n"
        "  -n  no audio\n"
        "  -b  video bitrate in kbit/s (default 4000 @1080p)\n"
        "  -f  frames per second (default 15, like the original app)\n"
        "  -x  software x264 encoding (slower; use if the picture is broken)\n"
        "  -v  verbose: dump every message from the dongle\n"
        "Ctrl-C stops sharing.\n");
}

int main(int argc, char **argv) {
    int o;
    while ((o = getopt(argc, argv, "m:nb:vhxf:")) != -1) {
        switch (o) {
        case 'm': snprintf(monitor, sizeof monitor, "%s", optarg); break;
        case 'n': with_audio = 0; break;
        case 'b': bitrate_k = atoi(optarg); break;
        case 'v': verbose = 1; break;
        case 'x': gpu_enc = 0; break;
        case 'f': want_fps = atoi(optarg); if (want_fps < 5 || want_fps > 60) want_fps = 15; fixed_fps = 1; break;
        default: usage(); return o == 'h' ? 0 : 2;
        }
    }
    char path[300];
    if (find_hidraw(path, sizeof path)) { logf_("HG-2S dongle (022b:3001) not found — plug it in"); return 1; }
    hid_fd = open(path, O_RDWR);
    if (hid_fd < 0) {
        logf_("cannot open %s: %s", path, strerror(errno));
        if (errno == EACCES) logf_("install the udev rule: sudo cp 70-kshare.rules /etc/udev/rules.d/ && replug the dongle");
        return 1;
    }
    logf_("dongle on %s", path);
    detect_monitor();
    logf_("sharing monitor: %s", monitor);

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pthread_t rt, ht;
    pthread_create(&rt, NULL, reader, NULL);
    send_hello();
    pthread_create(&ht, NULL, heartbeat, NULL);
    usleep(300000);

    while (running) {
        restart_pipeline = 0;
        int w = want_w, h = want_h;
        send_start(w, h);
        if (with_audio) send_audio_format();
        if (start_pipeline()) { logf_("failed to start capture pipeline"); break; }
        logf_("sharing %dx%d@%d%s", w, h, want_fps, with_audio ? " with audio" : "");
        vlen = alen = 0;
        while (running && !restart_pipeline) {
            struct pollfd p[2] = {{vid_fd, POLLIN, 0}, {aud_fd, POLLIN, 0}};
            int r = poll(p, aud_fd >= 0 ? 2 : 1, 500);
            if (r < 0) { if (errno == EINTR) continue; break; }
            if (p[0].revents & POLLIN) {
                ssize_t n = read(vid_fd, vbuf + vlen, sizeof vbuf - vlen);
                if (n > 0) { vlen += n; video_data(); }
                else if (n == 0) { logf_("capture pipeline ended; restarting"); restart_pipeline = 1; }
                if (vlen >= (int)sizeof vbuf) vlen = 0;
            } else if (p[0].revents & (POLLHUP | POLLERR)) { logf_("capture pipeline ended; restarting"); restart_pipeline = 1; }
            if (aud_fd >= 0 && (p[1].revents & POLLIN)) {
                ssize_t n = read(aud_fd, abuf + alen, sizeof abuf - alen);
                if (n > 0) { alen += n; audio_data(); }
                if (alen >= (int)sizeof abuf) alen = 0;
            } else if (aud_fd >= 0 && (p[1].revents & (POLLHUP | POLLERR))) { close(aud_fd); aud_fd = -1; }
        }
        stop_pipeline();
        if (running) { send_start(0, 0); usleep(500000); }
    }
    logf_("stopping");
    stop_pipeline();
    send_start(0, 0);
    send_msg(0x04, NULL, 0);
    running = 0;
    pthread_join(ht, NULL);
    pthread_join(rt, NULL);
    pthread_mutex_lock(&wlock);
    close(hid_fd);
    hid_fd = -1;
    pthread_mutex_unlock(&wlock);
    return 0;
}

/*
 * npbridge.so - add-on for the BY960H (V851SE, sdDongle/libSdCarplay) Type 111 shim.
 *
 * Loaded AFTER native111.so:  LD_PRELOAD="native111.so npbridge.so"
 * native111.so resolves iAP2LinkRunLoopCreate / iAP2LinkQueueSendData with
 * dlsym(RTLD_NEXT), so its calls land here and ours go on to libiAP2Link.
 * native111.so is not modified.
 *
 * 1. Battery bridge (port of mib2q-carplay dongle/hw301 v1180 "Battery bridge"):
 *    - the phone Identify that native111 already patched for route guidance
 *      (it carries the 0x1E component) also gets StartPowerUpdates 0xAE00 /
 *      StopPowerUpdates 0xAE02 (list 6) and PowerUpdate 0xAE01 (list 7);
 *    - the car's StartPowerUpdates/StopPowerUpdates are remembered per car
 *      session; once the phone has accepted that Identify it gets a request of
 *      our own for BatteryChargingState (5) and BatteryChargeLevel (6) only;
 *    - the phone's PowerUpdate goes to the car (iap2_send_message_to_proxy_usb,
 *      the same call native111 uses for route guidance) with params 5 and 6 only;
 *    - a phone rejection (0x1d03) of an Identify we patched turns the battery
 *      off until the next restart.
 *
 * 2. Cover-art diagnostics (passive, logging only, sends nothing):
 *    on HW301 the stock CPAAProxyEx relays the iAP2 File Transfer session
 *    byte-for-byte between phone and car, and the head unit's cover-art hook
 *    reads it off the car link. This logs each leg of that path on the BY960H:
 *    the car's StartNowPlayingUpdates (is attribute 26 requested?), what the
 *    dongle forwards to the phone, the phone's NowPlayingUpdate (artwork id?),
 *    File Transfer datagrams from the phone, and whether any reach the car.
 *
 * BY960H (libSdCarplay, "reverseLink") differences, from its disassembly:
 *  - there is no iap2_send_message_to_proxy_usb / gOverCarplayLink; with
 *    IAP_PASS_THROUGH on, stock forwards every phone message it does not
 *    handle itself (0x1d00-06, 0xaa00-06, 0x5702) to the car verbatim, so the
 *    phone's PowerUpdate reaches the car without help;
 *  - stock answers the car's StartPowerUpdates itself (parse_start_power_update)
 *    with a made-up PowerUpdate (charging, 98 %) and never asks the phone. Once
 *    the battery bridge is live, battery values in PowerUpdates that did not
 *    come from the phone are removed on their way to the car;
 *  - stock relays the File Transfer session both ways (phone link callback
 *    0x20b14 <-> car link callback 0x2bf7c), but the phone (wifi) link is
 *    created once by iap2_wifi_init at boot (~5 s, before the car link at
 *    ~15 s) with a control-only session list, and iap2_wifi_start - which
 *    would rebuild it with the car's sessions - is never called. iOS therefore
 *    never sends artwork. "artfix" adds the car's File Transfer session to that
 *    control-only phone link SYN: the one saved from the car link
 *    (car_sessions.bin), else the one the car offered in the owner's logs
 *    (id 2, version 1).
 *
 * Switches (directory /mnt/UDISK/hook):
 *    npbridge.off  -> not loaded at all (native_start.sh)
 *    battery.off   -> no battery bridge
 *    artdiag.off   -> no cover-art logging
 *    artfix.off    -> phone link SYN left as stock built it
 * Log: /mnt/UDISK/hook/npbridge.log (rotated to .1 at 512 KiB)
 *
 * No libc headers on purpose: built with clang + lld for armv7 musl hard-float
 * without a sysroot, and the same file builds on the host for the tests.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define NPB_VERSION "npbridge 1.2 (BY960H)"

/* ---- libc / libdl (old-ABI names only: no time64 symbols) ---- */
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
int vsnprintf(char *, size_t, const char *, va_list);
int snprintf(char *, size_t, const char *, ...);
int open(const char *, int, ...);
long write(int, const void *, size_t);
long read(int, void *, size_t);
int close(int);
long lseek(int, long, int);
int rename(const char *, const char *);
int access(const char *, int);
int pipe(int[2]);
int getpid(void);
void *dlsym(void *, const char *);
int pthread_mutex_lock(void *);
int pthread_mutex_unlock(void *);

#define NPB_O_WRONLY 01
#define NPB_O_CREAT 0100
#define NPB_O_APPEND 02000
#define NPB_O_CLOEXEC 02000000
#define NPB_RTLD_NEXT ((void *)-1l)
#define NPB_RTLD_DEFAULT ((void *)0)

#define EXPORT __attribute__((visibility("default")))

#ifndef NPB_DIR
#define NPB_DIR "/mnt/UDISK/hook"
#endif
#define LOG_PATH NPB_DIR "/npbridge.log"
#define LOG_OLD NPB_DIR "/npbridge.log.1"
#define LOG_CAP (512L * 1024)

/* ---- iAP2 ---- */
#define IAP_ID_START 0x1d00
#define IAP_ID_INFO 0x1d01
#define IAP_ID_ACCEPTED 0x1d02
#define IAP_ID_REJECTED 0x1d03
#define NP_START 0x5000
#define NP_UPDATE 0x5001
#define NP_STOP 0x5002
#define PWR_START 0xae00
#define PWR_UPDATE 0xae01
#define PWR_STOP 0xae02
#define PWR_CHARGING_STATE 5
#define PWR_CHARGE_LEVEL 6
#define ID_SENT_BY_ACC 6
#define ID_RECV_BY_ACC 7
#define ID_RGD_COMPONENT 0x1e
#define NP_ART_ATTR 26          /* MediaItemArtworkFileTransferIdentifier (u8) */
#define ID_OUT_CAP 8192
#define PWR_MSG_CAP 64
#define PWR_RX_CAP 512
#define SYN_CAP 44              /* iAP2PacketSYNData_t up to 10 sessions */
#define SYN_NUM 10              /* numSessionInfo */
#define SYN_SESS 14             /* sessionInfo[] (3 bytes each) */
#define LINK_PARAM_OFF 188      /* iAP2Link_t -> negotiated SYN (get_iap2_sim_pack_para) */
#define CAR_SYN_FILE NPB_DIR "/car_sessions.bin"

typedef int (*ready_fn)(void *link, uint8_t *data, uint32_t len, uint8_t session);
typedef int (*send_fn)(void *link, const uint8_t *data, uint32_t len, uint8_t session,
                       void *ctx, void *done);
typedef void *(*create_fn)(int type, void *ctx, void *syn, void *send, void *send2,
                           ready_fn ready, void *connected, void *detect,
                           int validate, int max_packets, void *buf);
typedef void (*to_car_fn)(const uint8_t *, uint32_t, int);

/* Bound once; the tests set them directly. */
static create_fn r_create;
static send_fn r_send;
static to_car_fn r_to_car;
static void *const *r_cp_link;   /* gOverCarplayLink (optional fast path) */

/* BY960H libSdCarplay.so (md5 2609f4ca...): exported getter for the phone
 * (wifi) run loop, and the car (sim) context it reads in
 * get_iap2_sim_pack_para. Used only if three exported symbols sit exactly at
 * these offsets, i.e. this very build. */
#define SD_WIFI_GET_RL 0x21494   /* iap2_wifi_get_LinkRunLoop */
#define SD_SIM_PARA 0x2d808      /* get_iap2_sim_pack_para */
#define SD_SIM_READY 0x2d7f4     /* iap2_sim_is_ready */
#define SD_SIM_CTX 0x716a4       /* +0x18: car run loop */
#define RL_LINK 0xc              /* run loop -> iAP2Link_t */
static void *(*r_wifi_rl)(void);
static const uint8_t *sd_base;

static long long g_lock[8];      /* pthread_mutex_t, zero = default initializer */
static long long g_log_lock[8];
static volatile int g_bound;

static struct {
    int off;                     /* everything */
    int pwr_off;                 /* battery.off, missing symbol, or a phone rejection */
    int art_on;
    /* car (USB link, the dongle is the device) */
    void *car_link;
    uint8_t car_ctrl;
    int car_ctrl_known;
    int car_wants;               /* car sent StartPowerUpdates in its current session */
    /* phone (the link native111 sent the route-guidance Identify on) */
    void *ph_link;
    uint8_t ph_ctrl;
    int ph_patched;              /* that Identify carries our power messages */
    int ph_accepted;             /* ... and the phone accepted it */
    int pending;                 /* 1 start, 2 stop: to send from the phone's own callback */
    int level, state;
    unsigned to_car, dropped, sent_req;
    /* PowerUpdate split over link packets (phone callback thread only) */
    uint8_t rx[PWR_RX_CAP];
    uint32_t rx_have, rx_want;
    uint8_t rx_session;
    void *rx_link;
    /* phone PowerUpdates (as received, or as we sent them) for matching what
     * goes to the car: anything else carrying battery values is stock's own */
    uint8_t pu[4][PWR_MSG_CAP];
    uint32_t pu_len[4];
    unsigned pu_i, relayed, stripped;
    /* car link session list (negotiated SYN, link+188 in libSdCarplay) */
    void *syn_link;
    int car_syn_ok, artfix_off;
    uint8_t car_syn[SYN_CAP];
} g = { .level = -1, .state = -1 };

static struct {
    unsigned car_np_start, fwd_np_start, ph_np_update, ph_np_art, car_np_update, car_np_art;
    int last_art;                /* last artwork id the phone announced, -1 none */
    unsigned ph_ft, ph_ft_setup, ph_ft_first, ph_ft_last, ph_ft_ctl;
    unsigned long ph_ft_bytes;
    unsigned car_ft_in, car_ft_out, ph_ft_out, car_other_out;
    unsigned logs;
} a = { .last_art = -1 };

/* ---------------------------------------------------------------- log */
static void dlog(const char *fmt, ...) {
    char buf[512];
    int n, fd;
    long sz;
    va_list ap;
    va_start(ap, fmt);
    n = snprintf(buf, sizeof buf, "[%d] ", getpid());
    if (n < 0) n = 0;
    n += vsnprintf(buf + n, sizeof buf - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    pthread_mutex_lock(g_log_lock);
    fd = open(LOG_PATH, NPB_O_WRONLY | NPB_O_CREAT | NPB_O_APPEND | NPB_O_CLOEXEC, 0644);
    if (fd >= 0) {
        sz = lseek(fd, 0, 2);
        if (sz > LOG_CAP) {
            close(fd);
            rename(LOG_PATH, LOG_OLD);
            fd = open(LOG_PATH, NPB_O_WRONLY | NPB_O_CREAT | NPB_O_APPEND | NPB_O_CLOEXEC, 0644);
        }
        if (fd >= 0) { write(fd, buf, (size_t)n); close(fd); }
    }
    pthread_mutex_unlock(g_log_lock);
}

static int flag(const char *name) {
    char p[96];
    snprintf(p, sizeof p, "%s/%s", NPB_DIR, name);
    return access(p, 0) == 0;
}

static void hex(char *out, size_t cap, const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    size_t i, o = 0;
    for (i = 0; i < n && o + 3 < cap; ++i) {
        out[o++] = d[p[i] >> 4]; out[o++] = d[p[i] & 15];
        if (i + 1 < n) out[o++] = ' ';
    }
    out[o] = 0;
}

/* Copy n bytes from p only if the whole range is readable (a pipe write
 * returns EFAULT instead of faulting). */
static int safe_copy(void *dst, const void *p, size_t n) {
    int fd[2], ok = 0;
    if (!p || (uintptr_t)p < 0x10000 || pipe(fd) != 0) return 0;
    if (write(fd[1], p, n) == (long)n && read(fd[0], dst, n) == (long)n) ok = 1;
    close(fd[0]); close(fd[1]);
    return ok;
}

static void *rl_link(void *rl) {
    void *l = NULL;
    if (rl && safe_copy(&l, (const uint8_t *)rl + RL_LINK, sizeof l)) return l;
    return NULL;
}

static void *phone_wifi_link(void) { return sd_base && r_wifi_rl ? rl_link(r_wifi_rl()) : NULL; }

static void *car_sim_link(void) {
    void *rl = NULL;
    if (!sd_base || !safe_copy(&rl, sd_base + SD_SIM_CTX + 0x18, sizeof rl)) return NULL;
    return rl_link(rl);
}

/* -------------------------------------------------------------- iAP2 helpers */
static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static void put_be16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static unsigned iap_msg_id(const uint8_t *m, uint32_t n) {
    if (!m || n < 6 || m[0] != 0x40 || m[1] != 0x40 || be16(m + 2) != n) return 0;
    return be16(m + 4);
}

/* Parameter `id` in [off, n), header included; NULL if absent or malformed. */
static const uint8_t *param_in(const uint8_t *m, size_t off, size_t n, unsigned id, size_t *len) {
    while (off + 4 <= n) {
        size_t pl = be16(m + off);
        if (pl < 4 || off + pl > n) return NULL;
        if (be16(m + off + 2) == id) { *len = pl; return m + off; }
        off += pl;
    }
    return NULL;
}

static int list_has(const uint8_t *p, size_t pl, unsigned id) {
    size_t i;
    for (i = 4; i + 2 <= pl; i += 2) if (be16(p + i) == id) return 1;
    return 0;
}

/* Phone Identify `m` with the power message IDs added to lists 6 and 7
 * (the caller decides which Identify is the CarPlay one). 0 = unchanged. */
static size_t patch_identify(const uint8_t *m, size_t n, uint8_t *out, size_t cap) {
    static const uint16_t sent[] = { PWR_START, PWR_STOP }, recv[] = { PWR_UPDATE };
    size_t off = 6, o = 6, i;
    int lists = 0;
    if (iap_msg_id(m, (uint32_t)n) != IAP_ID_INFO || n + 6 > cap || n + 6 > 65535) return 0;
    memcpy(out, m, 6);
    while (off < n) {
        const uint16_t *add = NULL;
        size_t nadd = 0, pl, grown;
        unsigned id;
        if (off + 4 > n) return 0;
        pl = be16(m + off);
        id = be16(m + off + 2);
        if (pl < 4 || off + pl > n) return 0;
        if (id == ID_SENT_BY_ACC) { add = sent; nadd = 2; lists |= 1; }
        if (id == ID_RECV_BY_ACC) { add = recv; nadd = 1; lists |= 2; }
        memcpy(out + o, m + off, pl);
        for (grown = pl, i = 0; i < nadd; ++i)
            if (!list_has(m + off, pl, add[i])) { put_be16(out + o + grown, add[i]); grown += 2; }
        put_be16(out + o, (unsigned)grown);
        o += grown;
        off += pl;
    }
    if (lists != 3 || o == n) return 0;
    put_be16(out + 2, (unsigned)o);
    return o;
}

static size_t pwr_request(int start, uint8_t *m) {
    size_t n = 6;
    m[0] = m[1] = 0x40;
    put_be16(m + 4, start ? PWR_START : PWR_STOP);
    if (start) {
        put_be16(m + n, 4); put_be16(m + n + 2, PWR_CHARGING_STATE); n += 4;
        put_be16(m + n, 4); put_be16(m + n + 2, PWR_CHARGE_LEVEL); n += 4;
    }
    put_be16(m + 2, (unsigned)n);
    return n;
}

/* PowerUpdate cut to params 5 and 6; 0 if it carries neither or is malformed. */
static size_t pwr_battery_only(const uint8_t *m, size_t n, uint8_t *out, size_t cap,
                               int *state, int *level) {
    size_t off = 6, o = 6;
    *state = *level = -1;
    if (iap_msg_id(m, (uint32_t)n) != PWR_UPDATE || cap < 6) return 0;
    while (off + 4 <= n) {
        size_t pl = be16(m + off);
        unsigned id = be16(m + off + 2);
        if (pl < 4 || off + pl > n) return 0;
        if ((id == PWR_CHARGING_STATE && pl == 5) || (id == PWR_CHARGE_LEVEL && pl == 6)) {
            if (o + pl > cap) return 0;
            memcpy(out + o, m + off, pl);
            o += pl;
            if (id == PWR_CHARGING_STATE) *state = m[off + 4];
            else *level = (int)be16(m + off + 4);
        }
        off += pl;
    }
    if (off != n || o == 6) return 0;
    out[0] = out[1] = 0x40;
    put_be16(out + 2, (unsigned)o);
    put_be16(out + 4, PWR_UPDATE);
    return o;
}

/* ------------------------------------------------------------ SYN sessions */
/* libSdCarplay's own control-only SYN for the phone (wifi) link, 0x20e34. */
static const uint8_t PH_DEFAULT_SYN[17] = { 1, 1, 0x10, 1, 0xff, 0xff, 0x0b, 0x14, 0x17, 0x10,
                                            1, 0, 0, 0, 1, 0, 2 };

static int syn_valid(const uint8_t *s) {
    int n = s[SYN_NUM], i, j, ctl = 0;
    if (s[0] != 1 || n < 1 || n > 10) return 0;
    for (i = 0; i < n; ++i) {
        const uint8_t *e = s + SYN_SESS + 3 * i;
        if (!e[0] || e[1] > 2 || !e[2] || e[2] > 4) return 0;
        if (e[1] == 0) ctl = 1;
        for (j = 0; j < i; ++j) if (s[SYN_SESS + 3 * j] == e[0]) return 0;
    }
    return ctl;
}

static void syn_str(const uint8_t *s, char *out, size_t cap) {
    static const char *t[] = { "ctl", "ft", "ea" };
    size_t o = 0;
    int i, n = s[SYN_NUM] > 10 ? 10 : s[SYN_NUM], w;
    w = snprintf(out, cap, "%d session(s):", n);
    if (w > 0) o = (size_t)w;
    for (i = 0; i < n && o + 16 < cap; ++i) {
        const uint8_t *e = s + SYN_SESS + 3 * i;
        w = snprintf(out + o, cap - o, " id%u/%s/v%u", e[0], e[1] <= 2 ? t[e[1]] : "?", e[2]);
        if (w > 0) o += (size_t)w;
    }
}

static void car_syn_load(void) {
    uint8_t s[SYN_CAP];
    char d[160];
    int fd = open(CAR_SYN_FILE, 0);
    if (fd < 0) return;
    if (read(fd, s, sizeof s) == (long)sizeof s && syn_valid(s)) {
        memcpy(g.car_syn, s, sizeof s);
        g.car_syn_ok = 1;
        syn_str(s, d, sizeof d);
        dlog("car sessions remembered from an earlier drive: %s", d);
    }
    close(fd);
}

/* Car link callback thread: the link is alive and connected. */
static void car_syn_capture(void *link) {
    uint8_t s[SYN_CAP];
    char d[160];
    int fd, same;
    if (!safe_copy(s, (const uint8_t *)link + LINK_PARAM_OFF, sizeof s) || !syn_valid(s)) {
        hex(d, sizeof d, s, 24);
        dlog("car link params not recognised at +%d: %s", LINK_PARAM_OFF, d);
        return;
    }
    syn_str(s, d, sizeof d);
    pthread_mutex_lock(g_lock);
    same = g.car_syn_ok && !memcmp(g.car_syn, s, sizeof s);
    memcpy(g.car_syn, s, sizeof s);
    g.car_syn_ok = 1;
    pthread_mutex_unlock(g_lock);
    dlog("car link %s%s", d, same ? "" : " (saved)");
    if (same) return;
    fd = open(CAR_SYN_FILE, NPB_O_WRONLY | NPB_O_CREAT | 01000 /* O_TRUNC */ | NPB_O_CLOEXEC, 0644);
    if (fd >= 0) { write(fd, s, sizeof s); close(fd); }
}

/* Phone link about to be created with stock's control-only SYN: add a File
 * Transfer session (the car's), which stock's relay then uses for artwork. */
static void phone_syn_fix(void *syn) {
    static const uint8_t builtin_ft[3] = { 2, 1, 1 };   /* car's FT session in the owner's logs */
    uint8_t s[SYN_CAP], ft[3];
    const char *src = "built in";
    char d[160];
    int i;
    if (!safe_copy(s, syn, sizeof s)) return;
    syn_str(s, d, sizeof d);
    if (memcmp(s, PH_DEFAULT_SYN, sizeof PH_DEFAULT_SYN)) {
        dlog("phone link SYN %s (not stock's control-only default: left alone)", d);
        return;
    }
    if (g.artfix_off) {
        dlog("phone link SYN %s: no File Transfer session, so no cover art (artfix.off)", d);
        return;
    }
    memcpy(ft, builtin_ft, 3);
    pthread_mutex_lock(g_lock);
    if (g.car_syn_ok)
        for (i = 0; i < g.car_syn[SYN_NUM] && i < 10; ++i)
            if (g.car_syn[SYN_SESS + 3 * i + 1] == 1) { memcpy(ft, g.car_syn + SYN_SESS + 3 * i, 3); src = "the car's"; break; }
    pthread_mutex_unlock(g_lock);
    if (ft[0] == s[SYN_SESS]) ft[0] = (uint8_t)(s[SYN_SESS] + 1);   /* id must differ from control */
    memcpy(s + SYN_SESS + 3, ft, 3);
    s[SYN_NUM] = 2;
    memcpy((uint8_t *)syn + SYN_SESS + 3, ft, 3);
    ((uint8_t *)syn)[SYN_NUM] = 2;
    syn_str(s, d, sizeof d);
    dlog("artfix: phone link SYN was control-only; now %s (File Transfer session: %s)", d, src);
}

/* ------------------------------------------------------------ PowerUpdate matching */
static void pu_remember(const uint8_t *m, uint32_t n) {
    if (n > PWR_MSG_CAP) return;
    pthread_mutex_lock(g_lock);
    memcpy(g.pu[g.pu_i & 3], m, n);
    g.pu_len[g.pu_i & 3] = n;
    ++g.pu_i;
    pthread_mutex_unlock(g_lock);
}

/* called with g_lock held */
static int pu_known(const uint8_t *m, uint32_t n) {
    int i;
    for (i = 0; i < 4; ++i)
        if (g.pu_len[i] == n && !memcmp(g.pu[i], m, n)) return 1;
    return 0;
}

/* PowerUpdate without params 5 and 6; returns its length (6 = nothing left). */
static size_t pwr_strip_battery(const uint8_t *m, size_t n, uint8_t *out, size_t cap) {
    size_t off = 6, o = 6;
    if (n > cap) return 0;
    memcpy(out, m, 6);
    while (off + 4 <= n) {
        size_t pl = be16(m + off);
        unsigned id = be16(m + off + 2);
        if (pl < 4 || off + pl > n) return 0;
        if (id != PWR_CHARGING_STATE && id != PWR_CHARGE_LEVEL) { memcpy(out + o, m + off, pl); o += pl; }
        off += pl;
    }
    put_be16(out + 2, (unsigned)o);
    return o;
}

/* ------------------------------------------------------------ battery */
static int live_phone_link(void *link) {
    /* The link is certainly alive inside its own callback; outside it only if
     * stock still holds it as its CarPlay link. */
    return link && r_cp_link && *r_cp_link == link;
}

/* Called with g_lock held; returns what to send (0 none, 1 start, 2 stop). */
static int pwr_take_pending(void *link, int in_cb) {
    int p = g.pending;
    if (!p || g.pwr_off || !g.ph_accepted || link != g.ph_link) return 0;
    if (!in_cb && !live_phone_link(link)) return 0;
    g.pending = 0;
    return p;
}

static void pwr_send(void *link, uint8_t session, int what, const char *why) {
    uint8_t m[PWR_MSG_CAP];
    size_t n;
    if (!what || !r_send) return;
    n = pwr_request(what == 1, m);
    r_send(link, m, (uint32_t)n, session, NULL, NULL);
    ++g.sent_req;
    dlog("pwr %s sent to the phone (%s)", what == 1 ? "StartPowerUpdates (battery only)" :
         "StopPowerUpdates", why);
}

static void pwr_to_car(const uint8_t *m, uint32_t n) {
    uint8_t out[PWR_MSG_CAP];
    int state, level, want, changed;
    size_t o;
    pthread_mutex_lock(g_lock);
    want = g.car_wants && !g.pwr_off;
    pthread_mutex_unlock(g_lock);
    o = want ? pwr_battery_only(m, n, out, sizeof out, &state, &level) : 0;
    if (!o || !r_to_car) {
        if (g.dropped++ < 3)
            dlog("pwr phone PowerUpdate len=%u dropped (%s)", (unsigned)n,
                 !want ? "the car has not asked" : !o ? "no battery parameters" : "no to-car function");
        return;
    }
    pu_remember(out, (uint32_t)o);
    r_to_car(out, (uint32_t)o, 0);
    ++g.to_car;
    changed = (state >= 0 && state != g.state) || (level >= 0 && level != g.level);
    if (state >= 0) g.state = state;
    if (level >= 0) g.level = level;
    if (changed || g.to_car == 1)
        dlog("pwr phone PowerUpdate level=%d state=%d len=%u -> %u to car (total %u)",
             g.level, g.state, (unsigned)n, (unsigned)o, g.to_car);
}

/* A complete PowerUpdate from the phone. */
static void pwr_from_phone(const uint8_t *m, uint32_t n) {
    uint8_t tmp[PWR_MSG_CAP];
    int state, level, changed;
    if (r_to_car) { pwr_to_car(m, n); return; }
    /* BY960H: stock forwards it to the car itself (pass-through) */
    pu_remember(m, n);
    if (!pwr_battery_only(m, n, tmp, sizeof tmp, &state, &level)) {
        if (g.dropped++ < 3) dlog("pwr phone PowerUpdate len=%u without battery parameters", (unsigned)n);
        return;
    }
    ++g.to_car;
    changed = (state >= 0 && state != g.state) || (level >= 0 && level != g.level);
    if (state >= 0) g.state = state;
    if (level >= 0) g.level = level;
    if (changed || g.to_car == 1)
        dlog("pwr phone PowerUpdate level=%d state=%d len=%u (stock forwards it; #%u)", g.level,
             g.state, (unsigned)n, g.to_car);
}

/* PowerUpdate from the phone link, possibly split across link packets. */
static void pwr_phone_data(void *link, const uint8_t *d, uint32_t n, uint8_t session) {
    uint32_t take;
    if (n >= 6 && d[0] == 0x40 && d[1] == 0x40) {
        unsigned want = be16(d + 2), id = be16(d + 4);
        g.rx_want = 0;
        if (id != PWR_UPDATE || want < 6) return;
        if (n >= want) { pwr_from_phone(d, want); return; }
        if (want > PWR_RX_CAP) return;
        memcpy(g.rx, d, n);
        g.rx_have = n; g.rx_want = want; g.rx_session = session; g.rx_link = link;
        return;
    }
    if (!g.rx_want || session != g.rx_session || link != g.rx_link) return;
    take = g.rx_want - g.rx_have;
    if (take > n) take = n;
    memcpy(g.rx + g.rx_have, d, take);
    g.rx_have += take;
    if (g.rx_have == g.rx_want) { g.rx_want = 0; pwr_from_phone(g.rx, g.rx_have); }
}

/* ------------------------------------------------------------ art diagnostics */
#define ALOG(...) do { if (a.logs < 400) { ++a.logs; dlog(__VA_ARGS__); } } while (0)

static const char *ft_op(uint8_t op) {
    switch (op) {
    case 0x04: return "setup";
    case 0x01: return "start";
    case 0x02: return "cancel";
    case 0x03: return "pause";
    case 0x05: return "success";
    case 0x06: return "failure";
    case 0x80: return "data-first";
    case 0x00: return "data";
    case 0x40: return "data-last";
    case 0xc0: return "data-only";
    default: return "?";
    }
}

/* Attributes requested in group 0 (media item) of a StartNowPlayingUpdates. */
static void np_start_attrs(const uint8_t *m, size_t n, char *out, size_t cap, int *art) {
    size_t gl = 0, off, o = 0;
    const uint8_t *g0 = param_in(m, 6, n, 0, &gl);
    *art = 0; out[0] = 0;
    if (!g0) { snprintf(out, cap, "no media-item group"); return; }
    for (off = 4; off + 4 <= gl; ) {
        size_t pl = be16(g0 + off);
        unsigned id = be16(g0 + off + 2);
        if (pl < 4 || off + pl > gl) break;
        if (id == NP_ART_ATTR) *art = 1;
        if (o + 6 < cap) { int w = snprintf(out + o, cap - o, "%u,", id); if (w > 0) o += (size_t)w; }
        off += pl;
    }
}

/* Artwork id in a NowPlayingUpdate, -1 if absent, -2 if no media-item group. */
static int np_update_art(const uint8_t *m, size_t n) {
    size_t gl = 0, al = 0;
    const uint8_t *g0 = param_in(m, 6, n, 0, &gl), *ap;
    if (!g0) return -2;
    ap = param_in(g0, 4, gl, NP_ART_ATTR, &al);
    if (!ap) return -1;
    return al >= 5 ? ap[4] : -1;
}

static void art_ft(const char *dir, const uint8_t *d, uint32_t n, uint8_t session, unsigned count) {
    char h[64];
    if (n < 2) return;
    if (d[1] == 0x04 && n >= 10) {
        unsigned long long sz = 0; int i;
        for (i = 0; i < 8; ++i) sz = sz << 8 | d[2 + i];
        ALOG("art %s FT session=%u id=0x%02x setup size=%llu%s", dir, session, d[0], sz,
             n >= 12 ? " (typed)" : "");
        return;
    }
    if (d[1] == 0x00 && count > 3) return;   /* continuation chunks: counted, not logged */
    hex(h, sizeof h, d, n < 12 ? n : 12);
    ALOG("art %s FT session=%u id=0x%02x %s len=%u [%s] (#%u)", dir, session, d[0], ft_op(d[1]),
         (unsigned)n, h, count);
}

static void art_car_in(const uint8_t *d, uint32_t n, uint8_t session, unsigned id) {
    if (id == NP_START) {
        char s[160]; int art;
        np_start_attrs(d, n, s, sizeof s, &art);
        ++a.car_np_start;
        ALOG("art car StartNowPlayingUpdates #%u: artwork(26) %s; media attrs [%s]", a.car_np_start,
             art ? "REQUESTED" : "not requested", s);
    } else if (id == NP_STOP) {
        ALOG("art car StopNowPlayingUpdates");
    } else if (!id && g.car_ctrl_known && session != g.car_ctrl) {
        ++a.car_ft_in;
        art_ft("car->dongle", d, n, session, a.car_ft_in);
    }
}

static void art_phone_in(const uint8_t *d, uint32_t n, uint8_t session, unsigned id) {
    if (id == NP_UPDATE) {
        int art = np_update_art(d, n);
        ++a.ph_np_update;
        if (art >= 0) ++a.ph_np_art;
        if (art != a.last_art || a.ph_np_update == 1) {
            ALOG("art phone NowPlayingUpdate #%u: artwork id %s%d (updates with artwork %u)",
                 a.ph_np_update, art >= 0 ? "" : "none ", art, a.ph_np_art);
            a.last_art = art;
        }
    } else if (!id && session != g.ph_ctrl) {
        ++a.ph_ft;
        if (n >= 2) {
            uint8_t op = d[1];
            if (op == 0x04) ++a.ph_ft_setup;
            else if (op == 0x80 || op == 0xc0) ++a.ph_ft_first;
            else if (op == 0x40) ++a.ph_ft_last;
            else if (op != 0x00) ++a.ph_ft_ctl;
            if (op & 0x80 || op == 0x00 || op == 0x40) a.ph_ft_bytes += n - 2;
            art_ft("phone->dongle", d, n, session, a.ph_ft);
            if (op == 0x40 || op == 0xc0)
                ALOG("art phone file done: setups=%u firsts=%u lasts=%u bytes=%lu; to car so far=%u",
                     a.ph_ft_setup, a.ph_ft_first, a.ph_ft_last, a.ph_ft_bytes, a.car_ft_out);
        }
    }
}

static void art_out(void *link, const uint8_t *d, uint32_t n, uint8_t session, unsigned id) {
    if (link && link == g.car_link) {
        if (id == NP_UPDATE) {
            int art = np_update_art(d, n);
            ++a.car_np_update;
            if (art >= 0) ++a.car_np_art;
            if (a.car_np_update <= 3 || (art >= 0 && a.car_np_art <= 3))
                ALOG("art dongle->car NowPlayingUpdate #%u: artwork id %s%d", a.car_np_update,
                     art >= 0 ? "" : "none ", art);
        } else if (!id && g.car_ctrl_known && session != g.car_ctrl) {
            ++a.car_ft_out;
            art_ft("dongle->car", d, n, session, a.car_ft_out);
        } else if (!id) {
            ++a.car_other_out;
        }
    } else if (link && link == g.ph_link) {
        if (id == NP_START) {
            char s[160]; int art;
            np_start_attrs(d, n, s, sizeof s, &art);
            ++a.fwd_np_start;
            ALOG("art dongle->phone StartNowPlayingUpdates #%u: artwork(26) %s; media attrs [%s]",
                 a.fwd_np_start, art ? "REQUESTED" : "NOT requested", s);
        } else if (!id && session != g.ph_ctrl) {
            ++a.ph_ft_out;
            art_ft("dongle->phone", d, n, session, a.ph_ft_out);
        }
    }
}

/* ------------------------------------------------------------ callbacks */
static void car_rx(void *link, uint8_t *d, uint32_t n, uint8_t session) {
    unsigned id = iap_msg_id(d, n);
    int what = 0;
    void *pl = NULL;
    uint8_t ps = 0;
    if (link != g.syn_link) { g.syn_link = link; car_syn_capture(link); }
    if (id) {
        pthread_mutex_lock(g_lock);
        if (g.car_link != link || !g.car_ctrl_known || g.car_ctrl != session) {
            g.car_link = link; g.car_ctrl = session; g.car_ctrl_known = 1;
            pthread_mutex_unlock(g_lock);
            dlog("car control link %p session=%u", link, session);
            pthread_mutex_lock(g_lock);
        }
        if (id == IAP_ID_INFO) {
            g.car_wants = 0; g.pending = 0;
        } else if (id == PWR_START || id == PWR_STOP) {
            g.car_wants = id == PWR_START;
            if (!g.pwr_off) g.pending = g.car_wants ? 1 : 2;
            what = pwr_take_pending(g.ph_link, 0);
            pl = g.ph_link; ps = g.ph_ctrl;
        }
        pthread_mutex_unlock(g_lock);
        if (id == IAP_ID_INFO) {
            dlog("car Identify (new car session): power updates reset");
            a.car_np_start = a.car_np_update = a.car_np_art = a.car_ft_in = a.car_ft_out = 0;
        } else if (id == PWR_START || id == PWR_STOP) {
            dlog("pwr car %s%s", id == PWR_START ? "StartPowerUpdates" : "StopPowerUpdates",
                 g.pwr_off ? " (battery off)" : what ? "" : " (kept for the phone)");
            pwr_send(pl, ps, what, "car asked");
        }
    }
    if (g.art_on) art_car_in(d, n, session, id);
}

static void phone_rx_pre(void *link, uint8_t *d, uint32_t n, uint8_t session) {
    unsigned id;
    if (link != g.ph_link) return;
    id = iap_msg_id(d, n);
    if (id == IAP_ID_REJECTED) {
        int was;
        pthread_mutex_lock(g_lock);
        was = g.ph_patched;
        if (was) g.pwr_off = 1;
        g.ph_patched = g.ph_accepted = 0;
        pthread_mutex_unlock(g_lock);
        dlog("phone rejected the Identify%s", was ? "; battery off until restart" : "");
    }
    if (!g.pwr_off && g.ph_accepted && session == g.ph_ctrl) pwr_phone_data(link, d, n, session);
    if (g.art_on) art_phone_in(d, n, session, id);
}

static void phone_rx_post(void *link, uint8_t *d, uint32_t n, uint8_t session) {
    unsigned id;
    int what = 0;
    uint8_t ps;
    if (link != g.ph_link) return;
    id = iap_msg_id(d, n);
    pthread_mutex_lock(g_lock);
    if (id == IAP_ID_ACCEPTED && g.ph_patched && !g.ph_accepted) {
        g.ph_accepted = 1;
        if (g.car_wants && !g.pwr_off) g.pending = 1;
        pthread_mutex_unlock(g_lock);
        dlog("phone accepted the Identify with the power messages%s",
             g.car_wants ? "" : " (car has not asked yet)");
        pthread_mutex_lock(g_lock);
    }
    what = pwr_take_pending(link, 1);
    ps = g.ph_ctrl;
    pthread_mutex_unlock(g_lock);
    (void)session;
    pwr_send(link, ps, what, id == IAP_ID_ACCEPTED ? "phone identified" : "deferred");
}

/* ---- per-link trampolines (the ready callback has no user pointer) ---- */
#define NSLOTS 16
enum { ROLE_OTHER, ROLE_CAR, ROLE_PHONE };
static struct { int used, type, role; void *last; ready_fn next; } slots[NSLOTS];

/* BY960H: by link identity. Other builds: type 1 = car, type 0 = phone
 * candidate (the Identify decides which). */
static int classify(int type, void *link) {
    int role;
    if (!sd_base) return type == 1 ? ROLE_CAR : ROLE_PHONE;
    if (type == 1) role = link == car_sim_link() ? ROLE_CAR : ROLE_OTHER;
    else role = link == phone_wifi_link() ? ROLE_PHONE : ROLE_OTHER;
    dlog("type-%d link %p is %s", type, link, role == ROLE_CAR ? "the car (CarPlay USB) link" :
         role == ROLE_PHONE ? "the iPhone (wireless CarPlay) link" : "another link (ignored)");
    return role;
}

static int on_ready(int s, void *link, uint8_t *d, uint32_t n, uint8_t session) {
    ready_fn next = slots[s].next;
    int rc;
    if (g.off) return next(link, d, n, session);
    if (slots[s].last != link) { slots[s].last = link; slots[s].role = classify(slots[s].type, link); }
    if (slots[s].role == ROLE_OTHER) return next(link, d, n, session);
    if (slots[s].type == 1) {
        car_rx(link, d, n, session);
        return next(link, d, n, session);
    }
    phone_rx_pre(link, d, n, session);
    rc = next(link, d, n, session);
    phone_rx_post(link, d, n, session);
    return rc;
}
#define TR(i) static int tr_##i(void *l, uint8_t *d, uint32_t n, uint8_t s) { return on_ready(i, l, d, n, s); }
TR(0) TR(1) TR(2) TR(3) TR(4) TR(5) TR(6) TR(7) TR(8) TR(9) TR(10) TR(11) TR(12) TR(13) TR(14) TR(15)
static const ready_fn trs[NSLOTS] = { tr_0, tr_1, tr_2, tr_3, tr_4, tr_5, tr_6, tr_7,
                                      tr_8, tr_9, tr_10, tr_11, tr_12, tr_13, tr_14, tr_15 };

static ready_fn wrap(int type, ready_fn next) {
    int i, free_slot = -1;
    if (!next || (type != 0 && type != 1)) return next;
    pthread_mutex_lock(g_lock);
    for (i = 0; i < NSLOTS; ++i) {
        if (slots[i].used && slots[i].type == type && slots[i].next == next) break;
        if (!slots[i].used && free_slot < 0) free_slot = i;
    }
    if (i == NSLOTS && free_slot >= 0) {
        i = free_slot;
        slots[i].used = 1; slots[i].type = type; slots[i].next = next; slots[i].last = NULL;
    }
    pthread_mutex_unlock(g_lock);
    if (i == NSLOTS) { dlog("no free slot for a type-%d link; left unwrapped", type); return next; }
    return trs[i];
}

static void bind_once(void) {
    if (__atomic_exchange_n(&g_bound, 1, __ATOMIC_ACQ_REL)) return;
#ifndef NPB_TEST
    *(void **)&r_create = dlsym(NPB_RTLD_NEXT, "iAP2LinkRunLoopCreate");
    *(void **)&r_send = dlsym(NPB_RTLD_NEXT, "iAP2LinkQueueSendData");
    *(void **)&r_to_car = dlsym(NPB_RTLD_DEFAULT, "iap2_send_message_to_proxy_usb");
    r_cp_link = dlsym(NPB_RTLD_DEFAULT, "gOverCarplayLink");
    {
        const uint8_t *w = dlsym(NPB_RTLD_DEFAULT, "iap2_wifi_get_LinkRunLoop");
        const uint8_t *p = dlsym(NPB_RTLD_DEFAULT, "get_iap2_sim_pack_para");
        const uint8_t *r = dlsym(NPB_RTLD_DEFAULT, "iap2_sim_is_ready");
        if (w && p && r && p - w == SD_SIM_PARA - SD_WIFI_GET_RL && r - w == SD_SIM_READY - SD_WIFI_GET_RL) {
            sd_base = w - SD_WIFI_GET_RL;
            *(const void **)&r_wifi_rl = w;
        }
    }
#endif
    g.off = !r_create || !r_send;
    g.pwr_off = g.off || flag("battery.off");
    g.art_on = !g.off && !flag("artdiag.off");
    g.artfix_off = flag("artfix.off");
    if (!g.off) car_syn_load();
    dlog("%s loaded: create=%d send=%d to_car=%d cplink=%d by960h=%d -> battery %s (%s), art diag %s, artfix %s",
         NPB_VERSION, r_create != 0, r_send != 0, r_to_car != 0, r_cp_link != 0, sd_base != 0,
         g.pwr_off ? "off" : "on", r_to_car ? "HW301 relay" : "stock relay", g.art_on ? "on" : "off",
         g.artfix_off ? "off" : "on");
}

/* ------------------------------------------------------------ exports */
EXPORT void *iAP2LinkRunLoopCreate(int type, void *ctx, void *syn, void *send, void *send2,
                                   ready_fn ready, void *connected, void *detect,
                                   int validate, int max_packets, void *buf) {
    ready_fn w;
    bind_once();
    if (!r_create) return NULL;
    w = g.off ? ready : wrap(type, ready);
    if (!g.off && type == 0 && syn) phone_syn_fix(syn);
    if (!g.off) {
        uint8_t s[SYN_CAP];
        char h[140], d[160];
        d[0] = 0;
        if (safe_copy(s, syn, sizeof s)) { hex(h, sizeof h, s, 20); syn_str(s, d, sizeof d); }
        else snprintf(h, sizeof h, "unreadable %p", syn);
        dlog("link create type=%d ready=%p%s syn: %s | %s", type, (void *)ready,
             w != ready ? " (wrapped)" : "", h, d);
    }
    return r_create(type, ctx, syn, send, send2, w, connected, detect, validate, max_packets, buf);
}

EXPORT int iAP2LinkQueueSendData(void *link, const uint8_t *data, uint32_t len, uint8_t session,
                                 void *ctx, void *done) {
    unsigned id;
    bind_once();
    if (!r_send) return 0;
    if (g.off) return r_send(link, data, len, session, ctx, done);
    id = iap_msg_id(data, len);
    if (id == IAP_ID_INFO) {
        size_t cl;
        if (sd_base ? link == phone_wifi_link() : param_in(data, 6, len, ID_RGD_COMPONENT, &cl) != NULL) {
            uint8_t out[ID_OUT_CAP];
            size_t n = 0;
            int off;
            pthread_mutex_lock(g_lock);
            off = g.pwr_off;
            if (!off) n = patch_identify(data, len, out, sizeof out);
            g.ph_link = link; g.ph_ctrl = session;
            g.ph_patched = n != 0; g.ph_accepted = 0; g.pending = 0;
            g.rx_want = 0; g.level = g.state = -1; g.to_car = g.dropped = 0;
            pthread_mutex_unlock(g_lock);
            a.ph_np_update = a.ph_np_art = a.fwd_np_start = 0; a.last_art = -1;
            a.ph_ft = a.ph_ft_setup = a.ph_ft_first = a.ph_ft_last = a.ph_ft_ctl = a.ph_ft_out = 0;
            a.ph_ft_bytes = 0;
            if (n) {
                dlog("phone Identify +battery %u -> %u bytes (link %p session=%u)", (unsigned)len,
                     (unsigned)n, link, session);
                return r_send(link, out, (uint32_t)n, session, ctx, done);
            }
            dlog("phone Identify unchanged (%s) link %p session=%u", off ? "battery off" :
                 "unexpected layout", link, session);
        } else {
            dlog("Identify on link %p left alone (%s)", link,
                 sd_base ? "not the wireless CarPlay link" : "no route-guidance component");
        }
    }
    if (id == PWR_UPDATE && link && link == g.car_link) {
        int active, known;
        pthread_mutex_lock(g_lock);
        active = !g.pwr_off && g.ph_accepted;
        known = pu_known(data, len);
        pthread_mutex_unlock(g_lock);
        if (active && known) {
            if (g.relayed++ < 2) dlog("pwr phone PowerUpdate len=%u went to the car", (unsigned)len);
        } else if (active) {
            uint8_t out[PWR_MSG_CAP * 4];
            size_t n = pwr_strip_battery(data, len, out, sizeof out);
            if (n && n != len) {
                if (g.stripped++ < 5)
                    dlog("pwr stock's own PowerUpdate to the car: battery values removed (%u -> %u bytes%s)",
                         (unsigned)len, (unsigned)n, n == 6 ? ", nothing left: not sent" : "");
                if (n == 6) return 1;
                return r_send(link, out, (uint32_t)n, session, ctx, done);
            }
        }
    }
    if (g.art_on) art_out(link, data, len, session, id);
    return r_send(link, data, len, session, ctx, done);
}

#ifdef NPB_TEST
/* test hooks */
void npb_test_bind(create_fn c, send_fn s, to_car_fn t, void *const *cp) {
    r_create = c; r_send = s; r_to_car = t; r_cp_link = cp;
}
void npb_test_by960(const uint8_t *base, void *(*wifi_rl)(void)) { sd_base = base; r_wifi_rl = wifi_rl; }
#endif

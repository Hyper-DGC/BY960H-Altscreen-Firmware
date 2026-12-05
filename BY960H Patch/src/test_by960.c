/* Host test, BY960H mode: cc -DNPB_TEST -DNPB_DIR=... npbridge.c test_by960.c */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int (*ready_fn)(void *, uint8_t *, uint32_t, uint8_t);
typedef int (*send_fn)(void *, const uint8_t *, uint32_t, uint8_t, void *, void *);
typedef void *(*create_fn)(int, void *, void *, void *, void *, ready_fn, void *, void *, int, int, void *);
typedef void (*to_car_fn)(const uint8_t *, uint32_t, int);
void npb_test_bind(create_fn, send_fn, to_car_fn, void *const *);
void npb_test_by960(const uint8_t *, void *(*)(void));
void *iAP2LinkRunLoopCreate(int, void *, void *, void *, void *, ready_fn, void *, void *, int, int, void *);
int iAP2LinkQueueSendData(void *, const uint8_t *, uint32_t, uint8_t, void *, void *);

static ready_fn created[8]; static int ncreated; static uint8_t created_syn[8][44];
static void *fake_create(int t, void *c, void *s, void *a, void *b, ready_fn r, void *x, void *y, int v, int m, void *u) {
    if (s) memcpy(created_syn[ncreated], s, 44);
    created[ncreated++] = r; return (void *)1;
}
struct sent { void *link; uint8_t data[512]; uint32_t len; uint8_t session; };
static struct sent sends[64]; static int nsends;
static int fake_send(void *l, const uint8_t *d, uint32_t n, uint8_t s, void *c, void *x) {
    sends[nsends].link = l; memcpy(sends[nsends].data, d, n < 512 ? n : 512); sends[nsends].len = n; sends[nsends].session = s; nsends++;
    return 1;
}
static int stock_ready(void *l, uint8_t *d, uint32_t n, uint8_t s) { return 7; }
static int stock_ready2(void *l, uint8_t *d, uint32_t n, uint8_t s) { return 8; }
static int other_ready(void *l, uint8_t *d, uint32_t n, uint8_t s) { return 9; }

static uint8_t *base;                       /* fake libSdCarplay image */
static uint8_t carlink[512], phlink[256], otherlink[256];
static uint8_t car_rl[64], ph_rl[64];
static void *wifi_rl(void) { return ph_rl; }

static size_t msg(uint8_t *m, unsigned id, const uint8_t *p, size_t pn) {
    m[0] = m[1] = 0x40; m[2] = (uint8_t)((6 + pn) >> 8); m[3] = (uint8_t)(6 + pn); m[4] = (uint8_t)(id >> 8); m[5] = (uint8_t)id;
    if (pn) memcpy(m + 6, p, pn);
    return 6 + pn;
}

int main(void) {
    uint8_t m[1024]; size_t n; ready_fn car, ph, other;
    base = calloc(1, 0x72000);
    void *p;
    p = car_rl; memcpy(base + 0x716a4 + 0x18, &p, sizeof p);
    p = carlink; memcpy(car_rl + 0xc, &p, sizeof p);
    p = phlink; memcpy(ph_rl + 0xc, &p, sizeof p);
    /* car negotiated SYN at link+188: ctl id1 v2, ft id4 v2 (differs from built-in, to see it used), ea id3 v1 */
    { uint8_t s[44] = { 1, 7, 0, 4, 0xe8, 3, 0x40, 0x1f, 0x1e, 3, 3, 0, 0, 0, 1,0,2, 4,1,2, 3,2,1 }; memcpy(carlink + 188, s, 44); }
    npb_test_bind(fake_create, fake_send, NULL, NULL);
    npb_test_by960(base, wifi_rl);

    /* first boot: no car sessions known; phone link created with stock's control-only SYN */
    uint8_t phsyn[44] = { 1, 1, 0x10, 1, 0xff, 0xff, 0x0b, 0x14, 0x17, 0x10, 1, 0, 0, 0, 1, 0, 2 };
    iAP2LinkRunLoopCreate(1, 0, 0, 0, 0, stock_ready, 0, 0, 0, 0, 0);
    iAP2LinkRunLoopCreate(1, 0, 0, 0, 0, other_ready, 0, 0, 0, 0, 0);
    iAP2LinkRunLoopCreate(0, 0, phsyn, 0, 0, stock_ready2, 0, 0, 0, 0, 0);
    /* boot, nothing saved yet: built-in File Transfer session added */
    assert(created_syn[2][10] == 2);
    { uint8_t want[] = { 1,0,2, 2,1,1 }; assert(!memcmp(created_syn[2] + 14, want, 6)); }
    assert(!memcmp(created_syn[2], phsyn, 10));
    car = created[0]; other = created[1]; ph = created[2];

    /* another type-1 link is ignored entirely */
    { uint8_t pp[] = { 0,4,0,5 }; n = msg(m, 0xae00, pp, sizeof pp); }
    assert(other(otherlink, m, n, 1) == 9);
    /* car link: params captured (saved), StartPowerUpdates kept */
    assert(car(carlink, m, n, 1) == 7);

    /* the Identify sent on the wireless link is patched even without the 0x1E component */
    { uint8_t pp[] = { 0,6,0,6, 0x52,0x00, 0,6,0,7, 0x52,0x01 }; n = msg(m, 0x1d01, pp, sizeof pp); }
    iAP2LinkQueueSendData(phlink, m, (uint32_t)n, 1, 0, 0);
    assert(nsends == 1 && sends[0].len == n + 6);
    /* ... but not on any other link */
    iAP2LinkQueueSendData(otherlink, m, (uint32_t)n, 1, 0, 0);
    assert(nsends == 2 && sends[1].len == n);

    /* phone accepts -> battery-only request */
    n = msg(m, 0x1d02, NULL, 0);
    assert(ph(phlink, m, n, 1) == 8);
    assert(nsends == 3 && sends[2].link == phlink && sends[2].data[5] == 0x00 && sends[2].len == 14);

    /* stock's own PowerUpdate to the car (98 %, charging + current): battery params removed */
    { uint8_t pp[] = { 0,6,0,0,0,0, 0,5,0,5,1, 0,6,0,6,0,98 }; n = msg(m, 0xae01, pp, sizeof pp); }
    iAP2LinkQueueSendData(carlink, m, (uint32_t)n, 1, 0, 0);
    assert(nsends == 4 && sends[3].link == carlink && sends[3].len == 12);
    /* stock's PowerUpdate with only battery params: dropped */
    { uint8_t pp[] = { 0,5,0,5,1, 0,6,0,6,0,98 }; n = msg(m, 0xae01, pp, sizeof pp); }
    assert(iAP2LinkQueueSendData(carlink, m, (uint32_t)n, 1, 0, 0) == 1);
    assert(nsends == 4);
    /* the phone's real PowerUpdate passes through the phone callback, then stock forwards it untouched */
    { uint8_t pp[] = { 0,5,0,5,0, 0,6,0,6,0,47 }; n = msg(m, 0xae01, pp, sizeof pp); }
    ph(phlink, m, n, 1);
    iAP2LinkQueueSendData(carlink, m, (uint32_t)n, 1, 0, 0);
    assert(nsends == 5 && sends[4].len == n && sends[4].data[n - 1] == 47);

    /* next boot: the car's saved File Transfer session is used */
    uint8_t phsyn2[44] = { 1, 1, 0x10, 1, 0xff, 0xff, 0x0b, 0x14, 0x17, 0x10, 1, 0, 0, 0, 1, 0, 2 };
    iAP2LinkRunLoopCreate(0, 0, phsyn2, 0, 0, stock_ready2, 0, 0, 0, 0, 0);
    assert(created_syn[3][10] == 2);
    { uint8_t want[] = { 1,0,2, 4,1,2, 0,0,0 }; assert(!memcmp(created_syn[3] + 14, want, 9)); }
    assert(!memcmp(created_syn[3], phsyn, 10));      /* header untouched */
    /* a SYN that is not stock's control-only default is left alone */
    uint8_t mirrored[44] = { 1, 7, 0, 4, 0xe8, 3, 0x0b, 0x14, 0x17, 0x10, 2, 0, 0, 0, 1,0,2, 2,1,1 };
    iAP2LinkRunLoopCreate(0, 0, mirrored, 0, 0, stock_ready2, 0, 0, 0, 0, 0);
    assert(created_syn[4][10] == 2);
    puts("npbridge BY960H test: OK");
    return 0;
}

/* Host test: cc -DNPB_TEST -DNPB_DIR=... npbridge.c test_npbridge.c */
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
void *iAP2LinkRunLoopCreate(int, void *, void *, void *, void *, ready_fn, void *, void *, int, int, void *);
int iAP2LinkQueueSendData(void *, const uint8_t *, uint32_t, uint8_t, void *, void *);

static ready_fn created[4];
static int ncreated;
static void *fake_create(int t, void *c, void *s, void *a, void *b, ready_fn r, void *x, void *y, int v, int m, void *u) {
    (void)t; (void)c; (void)s; (void)a; (void)b; (void)x; (void)y; (void)v; (void)m; (void)u;
    created[ncreated++] = r;
    return (void *)0x1234;
}
struct sent { void *link; uint8_t data[8192]; uint32_t len; uint8_t session; };
static struct sent sends[64]; static int nsends;
static int fake_send(void *l, const uint8_t *d, uint32_t n, uint8_t s, void *c, void *x) {
    (void)c; (void)x;
    sends[nsends].link = l; memcpy(sends[nsends].data, d, n); sends[nsends].len = n; sends[nsends].session = s;
    nsends++;
    return 1;
}
static uint8_t car_out[16][256]; static uint32_t car_len[16]; static int ncar;
static void fake_to_car(const uint8_t *d, uint32_t n, int k) { assert(k == 0); memcpy(car_out[ncar], d, n); car_len[ncar++] = n; }
static int stock_calls;
static int stock_ready(void *l, uint8_t *d, uint32_t n, uint8_t s) { (void)l; (void)d; (void)n; (void)s; stock_calls++; return 7; }
static int stock_ready2(void *l, uint8_t *d, uint32_t n, uint8_t s) { (void)l; (void)d; (void)n; (void)s; stock_calls++; return 8; }

static void *cplink;  /* gOverCarplayLink */
#define CAR ((void *)0xC0)
#define PH ((void *)0xF0)

static size_t msg(uint8_t *m, unsigned id, const uint8_t *params, size_t pn) {
    m[0] = m[1] = 0x40; m[2] = (uint8_t)((6 + pn) >> 8); m[3] = (uint8_t)(6 + pn);
    m[4] = (uint8_t)(id >> 8); m[5] = (uint8_t)id;
    if (pn) memcpy(m + 6, params, pn);
    return 6 + pn;
}
static int has_id(const uint8_t *m, size_t n, unsigned list, unsigned id) {
    size_t off = 6;
    while (off + 4 <= n) {
        size_t pl = (size_t)m[off] << 8 | m[off + 1];
        unsigned pid = (unsigned)m[off + 2] << 8 | m[off + 3];
        if (pid == list) {
            size_t i;
            for (i = 4; i + 2 <= pl; i += 2) if (((unsigned)m[off + i] << 8 | m[off + i + 1]) == id) return 1;
        }
        off += pl;
    }
    return 0;
}

int main(void) {
    uint8_t m[8192]; size_t n;
    ready_fn car, ph;
    npb_test_bind(fake_create, fake_send, fake_to_car, (void *const *)&cplink);

    /* links: car (1) and phone (0), as native111 would pass them on */
    iAP2LinkRunLoopCreate(1, 0, 0, 0, 0, stock_ready, 0, 0, 0, 0, 0);
    iAP2LinkRunLoopCreate(0, 0, 0, 0, 0, stock_ready2, 0, 0, 0, 0, 0);
    assert(ncreated == 2 && created[0] != stock_ready && created[1] != stock_ready2);
    car = created[0]; ph = created[1];
    /* a re-created link with the same callback reuses its slot */
    iAP2LinkRunLoopCreate(1, 0, 0, 0, 0, stock_ready, 0, 0, 0, 0, 0);
    assert(created[2] == car);

    /* car Identify, then StartPowerUpdates 0,1,5,6 before any phone */
    { uint8_t p[] = { 0, 8, 0, 0, 'c', 'a', 'r', 0 }; n = msg(m, 0x1d01, p, sizeof p); }
    assert(car(CAR, m, n, 1) == 7);
    { uint8_t p[] = { 0,4,0,0, 0,4,0,1, 0,4,0,5, 0,4,0,6 }; n = msg(m, 0xae00, p, sizeof p); }
    car(CAR, m, n, 1);
    assert(nsends == 0);

    /* stock/native111 sends the phone Identify with the route guidance component */
    {
        uint8_t p[] = { 0,6,0,0,'X',0,            /* name */
                        0,8,0,6, 0x52,0x00, 0x52,0x03,          /* list 6 */
                        0,8,0,7, 0x52,0x01, 0x52,0x02,          /* list 7 */
                        0,10,0,0x1e, 0,6,0,0,0,0x10 };          /* 0x1E component */
        n = msg(m, 0x1d01, p, sizeof p);
    }
    iAP2LinkQueueSendData(PH, m, (uint32_t)n, 5, 0, 0);
    assert(nsends == 1 && sends[0].link == PH && sends[0].session == 5);
    assert(sends[0].len == n + 6);
    assert(((unsigned)sends[0].data[2] << 8 | sends[0].data[3]) == sends[0].len);
    assert(has_id(sends[0].data, sends[0].len, 6, 0xae00) && has_id(sends[0].data, sends[0].len, 6, 0xae02));
    assert(has_id(sends[0].data, sends[0].len, 7, 0xae01) && has_id(sends[0].data, sends[0].len, 6, 0x5200));
    assert(!has_id(sends[0].data, sends[0].len, 7, 0xae00));

    /* an Identify without the component (e.g. Bluetooth) is left alone */
    { uint8_t p[] = { 0,8,0,6, 0x10,0x00, 0,6,0,7, 0x10,0x01 }; n = msg(m, 0x1d01, p, sizeof p); }
    iAP2LinkQueueSendData((void *)0xB7, m, (uint32_t)n, 1, 0, 0);
    assert(nsends == 2 && sends[1].len == n);

    /* phone accepts -> our battery-only StartPowerUpdates on its control session */
    n = msg(m, 0x1d02, NULL, 0);
    assert(ph(PH, m, n, 5) == 8);
    assert(nsends == 3 && sends[2].link == PH && sends[2].session == 5);
    {
        uint8_t want[] = { 0x40,0x40,0,14,0xae,0x00, 0,4,0,5, 0,4,0,6 };
        assert(sends[2].len == sizeof want && !memcmp(sends[2].data, want, sizeof want));
    }

    /* PowerUpdate with current-draw params -> only 5 and 6 reach the car */
    { uint8_t p[] = { 0,6,0,0,0x03,0xe8, 0,5,0,1,1, 0,5,0,5,1, 0,6,0,6,0,59 }; n = msg(m, 0xae01, p, sizeof p); }
    ph(PH, m, n, 5);
    assert(ncar == 1);
    { uint8_t want[] = { 0x40,0x40,0,17,0xae,0x01, 0,5,0,5,1, 0,6,0,6,0,59 };
      assert(car_len[0] == sizeof want && !memcmp(car_out[0], want, sizeof want)); }
    /* split over two packets */
    { uint8_t p[] = { 0,6,0,6,0,60 }; n = msg(m, 0xae01, p, sizeof p); }
    ph(PH, m, 7, 5); ph(PH, m + 7, (uint32_t)n - 7, 5);
    assert(ncar == 2 && car_len[1] == 12 && car_out[1][11] == 60);
    /* PowerUpdate on another session or link is ignored */
    ph(PH, m, (uint32_t)n, 9); ph((void *)0xAA, m, (uint32_t)n, 5);
    assert(ncar == 2);
    /* one with no battery params is dropped */
    { uint8_t p[] = { 0,5,0,1,1 }; n = msg(m, 0xae01, p, sizeof p); }
    ph(PH, m, n, 5);
    assert(ncar == 2);

    /* car stops while stock no longer holds the phone link: deferred to the phone thread */
    cplink = NULL;
    n = msg(m, 0xae02, NULL, 0);
    car(CAR, m, n, 1);
    assert(nsends == 3);
    { uint8_t p[] = { 0,5,0,0,1 }; n = msg(m, 0x4171, p, sizeof p); }
    ph(PH, m, n, 5);
    assert(nsends == 4 && sends[3].len == 6 && sends[3].data[4] == 0xae && sends[3].data[5] == 0x02);
    /* with the link held by stock the car's start goes straight out */
    cplink = PH;
    { uint8_t p[] = { 0,4,0,5 }; n = msg(m, 0xae00, p, sizeof p); }
    car(CAR, m, n, 1);
    assert(nsends == 5 && sends[4].data[5] == 0x00 && sends[4].len == 14);
    /* a PowerUpdate after the car stopped is not relayed */
    { uint8_t p[] = { 0,6,0,6,0,61 }; n = msg(m, 0xae01, p, sizeof p); }
    ph(PH, m, n, 5);
    assert(ncar == 3);
    n = msg(m, 0xae02, NULL, 0); car(CAR, m, n, 1);   /* stop -> sent (live) */
    assert(nsends == 6);
    { uint8_t p[] = { 0,6,0,6,0,62 }; n = msg(m, 0xae01, p, sizeof p); }
    ph(PH, m, n, 5);
    assert(ncar == 3);

    /* cover-art diagnostics only log */
    {
        uint8_t p[] = { 0,16,0,0, 0,4,0,1, 0,4,0,6, 0,4,0,26, 0,8,0,1, 0,4,0,0 };
        n = msg(m, 0x5000, p, sizeof p); car(CAR, m, n, 1);
        iAP2LinkQueueSendData(PH, m, (uint32_t)n, 5, 0, 0);
    }
    { uint8_t p[] = { 0,14,0,0, 0,5,0,1,'A', 0,5,0,26,0x81 }; n = msg(m, 0x5001, p, sizeof p); ph(PH, m, n, 5); }
    { uint8_t d[] = { 0x81, 0x04, 0,0,0,0,0,0,0x30,0x39 }; ph(PH, d, sizeof d, 2); }
    { uint8_t d[] = { 0x81, 0x80, 0xff, 0xd8, 0xff, 0xe0 }; ph(PH, d, sizeof d, 2); }
    { uint8_t d[] = { 0x81, 0x40, 0xff, 0xd9 }; ph(PH, d, sizeof d, 2); }
    { uint8_t d[] = { 0x81, 0x01 }; car(CAR, d, sizeof d, 2); }

    /* rejection of an Identify we patched: battery off until restart */
    {
        uint8_t p[] = { 0,6,0,6,0x52,0x00, 0,6,0,7,0x52,0x01, 0,10,0,0x1e,0,6,0,0,0,0x10 };
        n = msg(m, 0x1d01, p, sizeof p);
        iAP2LinkQueueSendData(PH, m, (uint32_t)n, 5, 0, 0);
        assert(sends[nsends - 1].len == n + 6);
        n = msg(m, 0x1d03, NULL, 0); ph(PH, m, n, 5);
        n = msg(m, 0x1d01, p, sizeof p);
        iAP2LinkQueueSendData(PH, m, (uint32_t)n, 5, 0, 0);
        assert(sends[nsends - 1].len == n);
        n = msg(m, 0x1d02, NULL, 0); ph(PH, m, n, 5);
        assert(sends[nsends - 1].len == sizeof p + 6);   /* no StartPowerUpdates after it */
    }
    assert(stock_calls > 10);
    puts("npbridge host test: OK");
    return 0;
}

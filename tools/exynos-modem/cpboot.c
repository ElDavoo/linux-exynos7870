// SPDX-License-Identifier: GPL-2.0-only
/*
 * Starts the modem of the Samsung Exynos 7870 (SS315AP) and keeps serving it
 *
 * usage: cpboot [-r] RADIO NV_COPY
 *
 * RADIO is the partition with the firmware, only read. NV_COPY is a copy of
 * nv_data.bin from the EFS partition.
 *
 * With -r a radio interface layer serves the modem, and this only waits for it
 * to stop. Without, it answers the modem itself: what the modem writes to its
 * settings is kept in memory, never stored, and its messages are only printed.
 * That is enough for the GNSS core.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CP_SIZE 0x07800000u
#define IPC_OFF 0x07400000u
#define IPC_SIZE 0x00400000u
struct cp_smc {
	uint32_t id, a1, a2, a3;
	int32_t ret;
};
struct cp_mbox {
	uint32_t reg, val;
};
#define CP_IOC_SMC _IOWR('P', 1, struct cp_smc)
#define CP_IOC_MBOX_GET _IOWR('P', 2, struct cp_mbox)
#define CP_IOC_MBOX_SET _IOW('P', 3, struct cp_mbox)
#define CP_IOC_RING _IOW('P', 4, uint32_t)
#define CP_IOC_SERVE _IO('P', 5)

enum {
	AP2CP_MSG = 0,
	CP2AP_MSG = 1,
	AP2CP_WAKEUP = 2,
	AP2CP_STATUS = 4,
	CP2AP_STATUS = 5,
	AP2CP_ACTIVE = 6,
	CP2AP_ACTIVE = 9,
	INFO = 33
};
enum { CTRL_S = 0, CTRL_NS = 1 };
#define PWRON 2u
#define START 8u
#define EV_ONLINE (1u << 28)
#define EV_CRASH (1u << 29)
#define EV_ACTIVE (1u << 30)
#define EV_WDT (1u << 31)
#define INT_VALID 0x80
#define CMD_VALID 0x40
#define SEND_FMT 2
#define SEND_RAW 1

struct map {
	volatile uint32_t magic, access, ftx_h, ftx_t, frx_h, frx_t, rtx_h,
		rtx_t, rrx_h, rrx_t;
};
struct ring {
	volatile uint32_t *head, *tail;
	volatile uint8_t *buf;
	uint32_t size;
	const char *name;
};
static int fd;
static volatile uint8_t *cp;
static struct map *m;
static struct ring ftx, frx, rtx, rrx;
static uint8_t *nv;
static int online;

static void say(const char *f, ...)
{
	struct timespec t;
	clock_gettime(CLOCK_BOOTTIME, &t);
	printf("[%5ld.%03ld] ", t.tv_sec, t.tv_nsec / 1000000);
	va_list a;
	va_start(a, f);
	vprintf(f, a);
	va_end(a);
	putchar('\n');
	fflush(stdout);
}

static uint32_t mget(uint32_t r)
{
	struct cp_mbox b = { r, 0 };
	if (ioctl(fd, CP_IOC_MBOX_GET, &b))
		say("mbox get: %s", strerror(errno));
	return b.val;
}

static void mset(uint32_t r, uint32_t v)
{
	struct cp_mbox b = { r, v };
	ioctl(fd, CP_IOC_MBOX_SET, &b);
}

static int32_t smc(uint32_t id, uint32_t a, uint32_t b, uint32_t c)
{
	struct cp_smc s = { id, a, b, c, -1 };
	if (ioctl(fd, CP_IOC_SMC, &s))
		say("smc: %s", strerror(errno));
	return s.ret;
}

static void ipc_irq(uint32_t v)
{
	uint32_t z = 0;
	__sync_synchronize();
	mset(AP2CP_MSG, v);
	ioctl(fd, CP_IOC_RING, &z);
}

static int32_t ctrl_rd(int r)
{
	int32_t v = smc(0x82000700, 3, 0, r);
	if (v & 0xffff) {
		say("CP_CTRL read %d failed: %#x", r, v);
		return -1;
	}
	return (uint32_t)v >> 16;
}

static int ctrl_set(int r, uint32_t bits)
{
	int32_t v = ctrl_rd(r);
	if (v < 0)
		return -1;
	int32_t e = smc(0x82000700, 4, v | bits, r);
	say("CP_CTRL_%s %#x -> %#x (%d), reads %#x", r ? "NS" : "S", v,
	    v | bits, e, ctrl_rd(r));
	return e;
}

static void cpy_to(uint32_t off, const uint8_t *s, uint32_t n)
{
	volatile uint32_t *d = (volatile uint32_t *)(cp + off);
	uint32_t w;
	for (uint32_t i = 0; i < n; i += 4) {
		w = 0;
		memcpy(&w, s + i, n - i < 4 ? n - i : 4);
		d[i / 4] = w;
	}
}

/* SIPC5 frame: 0xf8 | flags, channel, length with the header, padded to 8 bytes */
static int put(struct ring *r, uint8_t ch, const void *d, uint32_t n)
{
	uint8_t f[4 + n + 7];
	uint32_t len = 4 + n, tot = (len + 7) & ~7u, h = *r->head, t = *r->tail;
	memset(f, 0, tot);
	f[0] = 0xf8 | 4;
	f[1] = ch;
	f[2] = len;
	f[3] = len >> 8;
	memcpy(f + 4, d, n);
	if (((t - h - 1 + r->size) % r->size) < tot) {
		say("%s full", r->name);
		return -1;
	}
	for (uint32_t i = 0; i < tot; i++)
		r->buf[(h + i) % r->size] = f[i];
	__sync_synchronize();
	*r->head = (h + tot) % r->size;
	ipc_irq(INT_VALID | (r == &ftx ? SEND_FMT : SEND_RAW));
	return 0;
}

static void hex(const char *p, uint8_t ch, const uint8_t *d, uint32_t n)
{
	char s[3 * 48 + 1] = "";
	for (uint32_t i = 0; i < n && i < 48; i++)
		sprintf(s + 3 * i, "%02x ", d[i]);
	say("%s ch %u len %u: %s", p, ch, n, s);
}

static uint32_t boot_word;
static int got_boot;
/* Remote file system: the modem reads and writes its settings through the AP */
static void rfs_answer(int rfs_fd, const uint8_t *d, uint32_t n)
{
	uint32_t off = 0, cnt = 0;

	if (n < 6) {
		hex("RFS bad", 245, d, n);
		return;
	}
	if (n >= 14) {
		memcpy(&off, d + 6, 4);
		memcpy(&cnt, d + 10, 4);
	}
	if ((d[4] == 1 || d[4] == 2) && off <= 0x100000 &&
	    cnt <= 0x100000 - off) {
		uint32_t extra = d[4] == 1 ? cnt : 0, len = 15 + extra;
		uint8_t *r = malloc(len);

		say("NV %s %#x+%#x",
		    d[4] == 1 ? "read" : "write (kept in memory only)", off,
		    cnt);
		if (d[4] == 2 && n >= 14 + cnt)
			memcpy(nv + off, d + 14, cnt);
		memcpy(r, &len, 4);
		r[4] = d[4];
		r[5] = d[5];
		r[6] = 1;
		memcpy(r + 7, &off, 4);
		memcpy(r + 11, &cnt, 4);
		memcpy(r + 15, nv + off, extra);
		for (uint32_t i = 0; i < len; i += 2000)
			if (write(rfs_fd, r + i,
				  len - i < 2000 ? len - i : 2000) < 0)
				say("RFS: %s", strerror(errno));
		free(r);
	} else {
		/* files, of which there are none */
		uint8_t r[14] = { 14,	0,    0,    0,	  d[4],	 d[5],
				  0xff, 0xff, 0xff, 0xff, ENOENT };

		hex("RFS request", 245, d, n);
		if (write(rfs_fd, r, sizeof(r)) < 0)
			say("RFS: %s", strerror(errno));
	}
}

/* Requests come in pieces, with the total length first */
static void rfs_in(int rfs_fd)
{
	static uint8_t buf[1 << 21];
	static uint32_t have;
	ssize_t n = read(rfs_fd, buf + have, sizeof(buf) - have);
	uint32_t len;

	if (n <= 0)
		return;
	have += n;
	while (have >= 4) {
		memcpy(&len, buf, 4);
		if (len < 6 || len > sizeof(buf)) {
			hex("RFS bad", 245, buf, have);
			have = 0;
			return;
		}
		if (have < len)
			return;
		rfs_answer(rfs_fd, buf, len);
		memmove(buf, buf + len, have - len);
		have -= len;
	}
}

/* Take all the frames out of a receive ring */
static void drain(struct ring *r)
{
	uint32_t h = *r->head, t = *r->tail;
	if (h >= r->size || t >= r->size) {
		say("%s bad pointers %#x %#x", r->name, h, t);
		return;
	}
	__sync_synchronize();
	while (h != t) {
		uint8_t hd[6];
		uint32_t av = (h - t + r->size) % r->size, len, hl = 4;
		for (int i = 0; i < 6; i++)
			hd[i] = r->buf[(t + i) % r->size];
		if ((hd[0] & 0xf8) != 0xf8) {
			say("%s: bad frame %02x at %#x", r->name, hd[0], t);
			t = h;
			break;
		}
		len = hd[2] | hd[3] << 8;
		if (hd[0] & 2) {
			hl = (hd[0] & 1) ? 5 : 6;
			if (hl == 6)
				len |= (hd[4] | hd[5] << 8) << 16;
		}
		uint32_t tot = (hd[0] & 4) ? (len + 7) & ~7u : len;
		if (len < hl || tot > av) {
			say("%s: length %u of %u", r->name, len, av);
			t = h;
			break;
		}
		uint8_t *d = malloc(len);
		for (uint32_t i = 0; i < len; i++)
			d[i] = r->buf[(t + i) % r->size];
		if (hd[1] == 215 && len - hl >= 4) {
			memcpy(&boot_word, d + hl, 4);
			got_boot = 1;
		}
		hex(r->name, hd[1], d + hl, len - hl);
		free(d);
		t = (t + tot) % r->size;
	}
	*r->tail = t;
}

static void reset_map(void)
{
	m->ftx_h = m->ftx_t = m->frx_h = m->frx_t = m->rtx_h = m->rtx_t =
		m->rrx_h = m->rrx_t = 0;
}

/* Wait for the modem; negative once it is dead */
static int events(int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	uint32_t e;

	if (poll(&p, 1, ms) <= 0 || read(fd, &e, 4) != 4)
		return 0;
	if (e & EV_ONLINE) {
		say("PHONE_START: modem is up");
		online = 1;
	}
	if (e & (EV_CRASH | EV_ACTIVE | EV_WDT)) {
		say("!! modem %s: %.120s",
		    e & EV_CRASH ? "crashed" :
		    e & EV_WDT	 ? "watchdog" :
				   "stopped",
		    (const char *)(cp + IPC_OFF + 4096));
		return -1;
	}
	return 1;
}

/* One step of the handshake with the boot code */
static int hand(uint32_t w, uint32_t want)
{
	got_boot = 0;
	say("boot: send %#x", w);
	put(&rtx, 215, &w, 4);
	for (int i = 0; i < 100 && !got_boot; i++) {
		if (events(50) < 0)
			return -1;
		drain(&rrx);
	}
	say("boot: got %#x, expected %#x", got_boot ? boot_word : 0, want);
	return got_boot && boot_word == want ? 0 : -1;
}

int main(int c, char **v)
{
	int ril = c > 1 && !strcmp(v[1], "-r");

	if (c - ril != 3) {
		fprintf(stderr, "usage: cpboot [-r] RADIO NV_COPY\n");
		return 2;
	}
	int rf = open(v[1 + ril], O_RDONLY), nf = open(v[2 + ril], O_RDONLY);
	if (rf < 0 || nf < 0) {
		perror("open");
		return 1;
	}
	nv = malloc(0x100000);
	if (read(nf, nv, 0x100000) != 0x100000) {
		say("NV copy is not 1 MiB");
		return 1;
	}
	uint8_t toc[512];
	if (pread(rf, toc, 512, 0) != 512 || memcmp(toc, "TOC", 4)) {
		say("no TOC in RADIO");
		return 1;
	}
	struct {
		char n[12];
		uint32_t off, load, size, crc, id;
	} *t = (void *)toc, *b = 0, *mn = 0;
	for (int i = 0; i < 16; i++) {
		if (!strcmp(t[i].n, "BOOT"))
			b = &t[i];
		if (!strcmp(t[i].n, "MAIN"))
			mn = &t[i];
	}
	if (!b || !mn || mn->size > IPC_OFF - 0x10000) {
		say("unexpected TOC");
		return 1;
	}
	fd = open("/dev/exynos-modem", O_RDWR);
	if (fd < 0) {
		perror("/dev/exynos-modem");
		return 1;
	}
	cp = mmap(0, CP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	volatile uint8_t *sr =
		mmap(0, 4096, PROT_READ, MAP_SHARED, fd, CP_SIZE);
	if (cp == MAP_FAILED || sr == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	m = (struct map *)(cp + IPC_OFF);
	uint32_t mg = m->magic;
	int up = mg == 0xaa &&
		 mget(CP2AP_ACTIVE); /* status is 0 while it sleeps */
	say("magic %#x status %#x active %#x", mg, mget(CP2AP_STATUS),
	    mget(CP2AP_ACTIVE));
	if (!up && mget(CP2AP_STATUS)) {
		say("the modem was started before and is not in a usable state: restart the tablet");
		return 1;
	}
	volatile uint8_t *ib = cp + IPC_OFF + 4096;
	ftx = (struct ring){ &m->ftx_h, &m->ftx_t, ib, 4096, "FMT tx" };
	frx = (struct ring){ &m->frx_h, &m->frx_t, ib + 4096, 4096, "FMT rx" };
	rtx = (struct ring){ &m->rtx_h, &m->rtx_t, ib + 8192, 2084864,
			     "RAW tx" };
	rrx = (struct ring){ &m->rrx_h, &m->rrx_t, ib + 8192 + 2084864, 2097152,
			     "RAW rx" };
	if (up) {
		say("the modem is already running");
		online = 1;
		goto run;
	}
	say("CP_CTRL_S %#x NS %#x", ctrl_rd(CTRL_S), ctrl_rd(CTRL_NS));
	say("release the modem's memory: %d", smc(0x82000700, 2, 0, 0));
	uint8_t *im = malloc(mn->size + 4);
	if (pread(rf, im, b->size, b->off) != b->size)
		return 1;
	cpy_to(0, im, b->size);
	for (uint32_t o = 0; o < mn->size;) {
		ssize_t n = pread(rf, im + o, mn->size - o, mn->off + o);
		if (n <= 0) {
			perror("read");
			return 1;
		}
		o += n;
	}
	cpy_to(mn->load - b->load, im, mn->size);
	cpy_to(0x4900000, nv, 0x100000);
	free(im);
	__sync_synchronize();
	say("images loaded: BOOT %#x MAIN %#x bytes", b->size, mn->size);
	smc(0x82001011, 0, 0, 0);
	int r = smc(0x82000700, 0, b->size, mn->size);
	smc(0x82001011, 1, 0, 0);
	say("signature check: %d (%#x)", r, r);
	if (r)
		return 1;
	for (int i = 0; i < 64; i++)
		mset(i, 0);
	mset(INFO, 6);
	for (int i = 0; i < 0x800; i += 4)
		*(volatile uint32_t *)(cp + IPC_OFF + 0x1000 + i) =
			*(volatile uint32_t *)(sr + i);
	say("DRAM data %08x %08x", *(volatile uint32_t *)sr,
	    *(volatile uint32_t *)(sr + 4));
	mset(AP2CP_ACTIVE, 1);
	m->magic = 0;
	m->access = 0;
	if (!(ctrl_rd(CTRL_NS) & PWRON))
		ctrl_set(CTRL_NS, PWRON);
	ctrl_set(CTRL_S, START);
	usleep(300000);
	int i;
	for (i = 0; i < 200 && !mget(CP2AP_STATUS); i++)
		if (events(10) < 0)
			return 1;
	say("modem status %#x after %d polls", mget(CP2AP_STATUS), i);
	if (!mget(CP2AP_STATUS))
		return 1;
	reset_map();
	m->magic = 0x424f4f54;
	__sync_synchronize();
	mset(AP2CP_STATUS,
	     1); /* the boot code waits for this before it reads the magic */
	if (hand(0x900d, 0xa00d))
		return 1;
	if (hand(0x9f00, 0xaf00))
		return 1;
	/* from here on the driver exchanges the messages */
	if (ioctl(fd, CP_IOC_SERVE)) {
		perror("serve");
		return 1;
	}
run:;
	mset(AP2CP_WAKEUP, 1);
	if (ril) {
		free(nv);
		while (events(-1) >= 0)
			;
		return 1;
	}

	struct pollfd p[3] = {
		{ .fd = fd, .events = POLLIN },
		{ .fd = open("/dev/umts_ipc0", O_RDWR), .events = POLLIN },
		{ .fd = open("/dev/umts_rfs0", O_RDWR), .events = POLLIN }
	};
	uint8_t msg[4096];

	if (p[1].fd < 0 || p[2].fd < 0) {
		perror("umts_ipc0, umts_rfs0");
		return 1;
	}
	for (;;) {
		if (poll(p, 3, -1) < 0)
			continue;
		if (p[0].revents && events(0) < 0)
			return 1;
		if (p[1].revents & POLLIN) {
			ssize_t n = read(p[1].fd, msg, sizeof(msg));

			if (n > 0)
				hex("IPC", 235, msg, n);
		}
		if (p[2].revents & POLLIN)
			rfs_in(p[2].fd);
	}
}

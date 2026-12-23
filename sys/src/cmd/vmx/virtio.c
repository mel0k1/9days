#include <u.h>
#include <libc.h>
#include <thread.h>
#include "dat.h"
#include "fns.h"

#include <ip.h>		/* parseether() */
#include <libsec.h>	/* genrandom() */

typedef struct VIODev VIODev;
typedef struct VIOQueue VIOQueue;
typedef struct VIOBuf VIOBuf;
typedef struct VIONetDev VIONetDev;
typedef struct VIOBlkDev VIOBlkDev;
typedef struct VIO9pDev VIO9pDev;
typedef struct V9pfid V9pfid;

enum {
	BUFCHAIN = 1,
	BUFWR = 2,
	
	USEDNOIRQ = 1,
	
	DRIVEROK = 4, /* devstat */
};

struct VIOBuf {
	u32int flags;
	VIOQueue *qu;
	void *p;
	u64int addr;
	u32int len;
	u32int idx;
	VIOBuf *next, *head;
	u32int rptr, wptr;
};

struct VIOQueue {
	QLock;
	Rendez;
	VIODev *d;
	u8int (*desc)[16], *avail, *used;
	u16int size;
	u32int addr;
	u16int availidx, usedidx;
	void (*notify)(VIOQueue*);
	int livebuf;
	Rendez livebufrend;
};

struct VIONetDev {
	int readfd, writefd;
	u8int mac[6];
	enum {
		VNETPROMISC = 1,
		VNETALLMULTI = 2,
		VNETALLUNI = 4,
		VNETNOMULTI = 8,
		VNETNOUNI = 16,
		VNETNOBCAST = 32,
		
		VNETHEADER = 1<<31,
	} flags;
	u64int macbloom, multibloom;
};

struct VIOBlkDev {
	int fd;
	uvlong size;
};

struct V9pfid {
	int fid;
	char *path;
	int fd;
	uvlong doff;
	Dir *pend;
	int npend, ipend;
	V9pfid *next;
};

struct VIO9pDev {
	char *root;
	uchar cfg[66];
	int cfglen;
	int msize;
	V9pfid *fid;
};

struct VIODev {
	PCIDev *pci;
	u32int devfeat, guestfeat;
	u16int qsel;
	u8int devstat, isrstat;
	VIOQueue *qu;
	int nqu, allocqu;
	u32int (*io)(int, u16int, u32int, int, VIODev *);
	void (*reset)(VIODev *);
	union {
		VIONetDev net;
		VIOBlkDev blk;
		VIO9pDev p9;
	};
};

static void
vioirq_(void *arg)
{
	VIODev *d;
	int val;
	
	d = ((void**)arg)[0];
	val = (uintptr)((void**)arg)[1];
	if(val != 0)
		d->isrstat |= val;
	else
		d->isrstat = 0;
	pciirq(d->pci, d->isrstat);
	free(arg);
}

static void
vioirq(VIODev *d, int val)
{
	void **v;
	
	assert(d != nil);
	v = emalloc(sizeof(void*)*2);
	v[0] = d;
	v[1] = (void *) val;
	sendnotif(vioirq_, v);
}

static void *
checkdesc(VIOQueue *q, int i)
{
	if(i >= q->size){
		vmerror("virtio device %#x: invalid next pointer %d in queue (size %d), ignoring descriptor", q->d->pci->bdf, i, q->size);
		return nil;
	}
	return q->desc[i];
}

VIOBuf *
viogetbuf(VIOQueue *q, int wait)
{
	u16int gidx;
	VIOBuf *b, *rb, **bp;
	void *dp;
	
	qlock(q);
waitloop:
	while((q->d->devstat & DRIVEROK) == 0 || q->desc == nil || (gidx = GET16(q->avail, 2), gidx == q->availidx)){
		if(!wait){
			qunlock(q);
			return nil;
		}
		rsleep(q);
	}
	dp = checkdesc(q, GET16(q->avail, 4 + 2 * (q->availidx % q->size)));
	rb = nil;
	bp = &rb;
	for(;;){
		b = emalloc(sizeof(VIOBuf));
		b->qu = q;
		b->idx = (u8int(*)[16])dp - q->desc;
		b->addr = GET64(dp, 0);
		b->len = GET32(dp, 8);
		b->flags = GET16(dp, 12);
		b->p = gptr(b->addr, b->len);
		if(b->p == nil){
			vmerror("virtio device %#x: invalid buffer pointer %#p in queue, ignoring descriptor", q->d->pci->bdf, (void*)b->addr);
			free(b);
			break;
		}
		*bp = b;
		b->head = rb;
		bp = &b->next;
		if((b->flags & BUFCHAIN) == 0) break;
		dp = checkdesc(q, GET16(dp, 14));
		if(dp == nil) break;
	}
	q->availidx++;
	if(rb == nil) goto waitloop;
	q->livebuf++;
	qunlock(q);
	return rb;
}

void
vioputbuf(VIOBuf *b)
{
	VIOBuf *bn;
	VIOQueue *q;
	u8int *p;
	
	if(b == nil) return;
	q = b->qu;
	qlock(q);
	if((q->d->devstat & DRIVEROK) == 0){
		qunlock(q);
		goto end;
	}
	if(q->used == nil)
		vmerror("virtio device %#x: address was set to an invalid value while holding buffer", q->d->pci->bdf);
	else{
		p = q->used + 4 + 8 * (q->usedidx % q->size);
		PUT32(p, 4, b->wptr);
		PUT32(p, 0, b->idx);
		PUT16(q->used, 2, ++q->usedidx);
	}
	if(--q->livebuf <= 0)
		rwakeup(&q->livebufrend);
	qunlock(q);
	if(q->avail != nil && (GET16(q->avail, 0) & USEDNOIRQ) == 0)
		vioirq(q->d, 1);
end:
	while(b != nil){
		bn = b->next;
		free(b);
		b = bn;
	}
}

ulong
vioqread(VIOBuf *b, void *v, ulong n)
{
	VIOBuf *c;
	u32int p;
	int rc;
	ulong m;
	
	p = b->rptr;
	c = b;
	rc = 0;
	for(;;){
		if(rc >= n) return rc;
		for(;;){
			if(c == nil) return rc;
			if((c->flags & BUFWR) == 0){
				if(p < c->len) break;
				p -= c->len;
			}
			c = c->next;
		}
		m = c->len - p;
		if(m > n - rc) m = n - rc;
		memmove(v, (u8int*)c->p + p, m);
		p += m, rc += m;
		v = (u8int*)v + m;
		b->rptr += m;
	}
}

ulong
vioqwrite(VIOBuf *b, void *v, ulong n)
{
	VIOBuf *c;
	u32int p;
	int rc;
	ulong m;
	
	p = b->wptr;
	c = b;
	rc = 0;
	for(;;){
		if(rc >= n) return rc;
		for(;;){
			if(c == nil) return rc;
			if((c->flags & BUFWR) != 0){
				if(p < c->len) break;
				p -= c->len;
			}
			c = c->next;
		}
		m = c->len - p;
		if(m > n - rc) m = n - rc;
		memmove((u8int*)c->p + p, v, m);
		p += m, rc += m;
		v = (u8int*)v + m;
		b->wptr += m;
	}
}

ulong
vioqrem(VIOBuf *b, int wr)
{
	VIOBuf *c;
	u32int p;
	ulong rc;
	
	p = wr ? b->wptr : b->rptr;
	for(c = b;; c = c->next){
		if(c == nil) return 0;
		if(((c->flags & BUFWR) != 0) == wr){
			if(p < c->len) break;
			p -= c->len;
		}
	}
	rc = c->len - p;
	for(c = c->next; c != nil; c = c->next)
		if(((c->flags & BUFWR) != 0) == wr)
			rc += c->len;
	return rc;
}

static void
vioqaddrset(VIOQueue *q, u64int addr)
{
	void *p;
	int sz1, sz;

	addr <<= 12;
	sz1 = -(-(18 * q->size + 4) & -4096);
	sz = sz1 + (-(-(8 * q->size + 6) & -4096));
	p = gptr(addr, sz);
	if(p == nil)
		vmerror("virtio device %#x: attempt to set queue to invalid address %#p", q->d->pci->bdf, (void *) addr);
	qlock(q);
	q->addr = addr;
	if(p == nil){
		q->desc = nil;
		q->avail = nil;
		q->used = nil;
	}else{
		q->desc = p;
		q->avail = (u8int*)p + 16 * q->size;
		q->used = (u8int*)p + sz1;
		rwakeupall(q);
	}
	qunlock(q);
}

static void
vioqreset(VIOQueue *q)
{
	q->desc = nil;
	q->avail = nil;
	q->used = nil;
	q->addr = 0;
	q->availidx = 0;
	q->usedidx = 0;
}

static void
viodevstatset(VIODev *v, u32int val)
{
	int i;

	v->devstat = val;
	if(val == 0){
		if(v->reset != nil)
			v->reset(v);
		v->guestfeat = 0;
		vioirq(v, 0);
		for(i = 0; i < v->nqu; i++){
			qlock(&v->qu[i]);
			while(v->qu[i].livebuf > 0)
				rsleep(&v->qu[i].livebufrend);
			vioqreset(&v->qu[i]);
			qunlock(&v->qu[i]);
		}
	}else{
		for(i = 0; i < v->nqu; i++)
			v->qu[i].notify(&v->qu[i]);
	}
}

u32int
vioio(int isin, u16int port, u32int val, int sz, void *vp)
{
	VIODev *v;
	int rc;
	static char whinebuf[32];
	
	v = vp;
	switch(isin << 16 | port){
	case 0x4: v->guestfeat = val; return 0;
	case 0x8: if(v->qsel < v->nqu) vioqaddrset(&v->qu[v->qsel], val); return 0;
	case 0xe: v->qsel = val; return 0;
	case 0x10: if(val < v->nqu) v->qu[val].notify(&v->qu[val]); return 0;
	case 0x12: viodevstatset(v, val); return 0;
	case 0x10000: return v->devfeat;
	case 0x10004: return v->guestfeat;
	case 0x10008: return v->qsel >= v->nqu ? 0 : v->qu[v->qsel].addr;
	case 0x1000c: return v->qsel >= v->nqu ? 0 : v->qu[v->qsel].size;
	case 0x1000e: return v->qsel;
	case 0x10010: return 0;
	case 0x10012: return v->devstat;
	case 0x10013: rc = v->isrstat; vioirq(v, 0); return rc;
	}
	if(port >= 20 && v->io != nil)
		return v->io(isin, port - 20, val, sz, v);
	snprint(whinebuf, sizeof(whinebuf), "virtio device %6x", v->pci->bdf);
	return iowhine(isin, port, val, sz, whinebuf);
}

VIODev *
mkviodev(u16int devid, u32int pciclass, u32int subid, int queues)
{
	VIODev *d;
	
	d = emalloc(sizeof(VIODev));
	d->pci = mkpcidev(allocbdf(), devid << 16 | 0x1AF4, pciclass << 8, 1);
	d->pci->subid = subid << 16;
	mkpcibar(d->pci, BARIO, 0, 256, vioio, d);
	d->qu = emalloc(queues * sizeof(VIOQueue));
	d->allocqu = queues;
	return d;
}

static void
viowakeup(VIOQueue *q)
{
	qlock(q);
	rwakeupall(q);
	qunlock(q);
}

VIOQueue *
mkvioqueue(VIODev *d, int sz, void (*fn)(VIOQueue*))
{
	VIOQueue *q;

	assert(sz > 0 && sz <= 32768 && (sz & sz - 1) == 0 && fn != nil && d->nqu < d->allocqu);
	q = d->qu + d->nqu++;
	q->Rendez.l = q;
	q->livebufrend.l = q;
	q->size = sz;
	q->d = d;
	q->notify = fn;
	vioqreset(q);
	return q;
}

int
bloomhash(u8int *mac)
{
	int x;

	x = mac[0];
	x ^= mac[0] >> 6 ^ mac[1] << 2;
	x ^= mac[1] >> 4 ^ mac[2] << 4;
	x ^= mac[2] >> 2;
	x ^= mac[3];
	x ^= mac[3] >> 6 ^ mac[4] << 2;
	x ^= mac[4] >> 4 ^ mac[5] << 4;
	x ^= mac[5] >> 2;
	return x & 63;
}

int
viomacok(VIODev *d, u8int *mac)
{
	static u8int bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

	if((d->net.flags & VNETPROMISC) != 0) return 1;
	if((mac[0] & 1) == 0){
		if((d->net.flags & (VNETNOUNI|VNETALLUNI)) != 0)
			return (d->net.flags & VNETNOUNI) == 0;
		if(memcmp(mac, d->net.mac, 6) == 0) return 1;
		if(d->net.macbloom == 0) return 0;
		return d->net.macbloom >> bloomhash(mac) & 1;
	}else if(memcmp(mac, bcast, 6) == 0)
		return (d->net.flags & VNETNOBCAST) == 0;
	else{
		if((d->net.flags & (VNETNOMULTI|VNETALLMULTI)) != 0)
			return (d->net.flags & VNETNOMULTI) == 0;
		if(d->net.multibloom == 0) return 0;
		return d->net.multibloom >> bloomhash(mac) & 1;
	}
}

void
vionetrproc(void *vp)
{
	VIODev *v;
	VIOQueue *q;
	VIOBuf *vb;
	uchar rxhead[10];
	uchar rxbuf[1600];
	int rc;
	
	threadsetname("vionetrproc");
	v = vp;
	q = &v->qu[0];
	memset(rxhead, 0, sizeof(rxhead));
	for(;;){
		rc = read(v->net.readfd, rxbuf, sizeof(rxbuf));
		if(rc == 0){
			vmerror("read(vionetrproc): eof");
			threadexits("read: eof");
		}
		if(rc < 0){
			vmerror("read(vionetrproc): %r");
			threadexits("read: %r");
		}
		if(rc < 14){
			vmerror("vionetrproc: short packet received (len=%d)", rc);
			continue;
		}
		if(!viomacok(v, rxbuf))
			continue;
		vb = viogetbuf(q, 1);
		if(vb == nil){
			vmerror("viogetbuf: %r");
			continue;
		}
		vioqwrite(vb, rxhead, sizeof(rxhead));
		vioqwrite(vb, rxbuf, rc);
		vioputbuf(vb);
	}
}

void
vionetwproc(void *vp)
{
	VIODev *v;
	VIOQueue *q;
	VIOBuf *vb;
	uchar txhead[10];
	uchar txbuf[1610];
	int rc, len;
	uvlong ns;
	
	threadsetname("vionetwproc");
	v = vp;
	q = &v->qu[1];
	for(;;){
		vb = viogetbuf(q, 1);
		if(vb == nil){
			vmerror("viogetbuf: %r");
			threadexits("viogetbuf: %r");
		}
		vioqread(vb, txhead, sizeof(txhead));
		len = vioqread(vb, txbuf+10, sizeof(txbuf)-10);
		if(len == sizeof(txbuf)-10){
			vmerror("virtio net: ignoring excessively long packet");
			vioputbuf(vb);
			continue;
		}
		if(len < 14){
			/* openbsd ends up sending lots of zero length packets sometimes */
			if(len != 0)
				vmerror("virtio net: ignoring short packet (length=%d)", len);
			vioputbuf(vb);
			continue;
		}else if(len < 60){ /* openbsd doesn't seem to know about ethernet minimum packet lengths either */
			memset(txbuf + 10 + len, 0, 60 - len);
			len = 60;
		}
		if((v->net.flags & VNETHEADER) != 0){
			txbuf[0] = len  >> 8;
			txbuf[1] = len;
			ns = nanosec();
			txbuf[2] = ns >> 56;
			txbuf[3] = ns >> 48;
			txbuf[4] = ns >> 40;
			txbuf[5] = ns >> 32;
			txbuf[6] = ns >> 24;
			txbuf[7] = ns >> 16;
			txbuf[8] = ns >> 8;
			txbuf[9] = ns;
			rc = write(v->net.writefd, txbuf, len + 10);
		}else
			rc = write(v->net.writefd, txbuf + 10, len);
		vioputbuf(vb);
		if(rc < 0){
			vmerror("write(vionetwproc): %r");
			continue;
		}
		if(rc < len){
			vmerror("write(vionetwproc): incomplete write (%d < %d)", rc, len);
			continue;
		}
	}
}

u32int
vionetio(int isin, u16int port, u32int val, int sz, VIODev *v)
{
	switch(isin << 16 | port){
	case 0x10000: case 0x10001: case 0x10002: case 0x10003:
		return GET32(v->net.mac, 0) >> (port & 3) * 8;
	case 0x10004: case 0x10005: case 0x10006: case 0x10007:
		return (GET16(v->net.mac, 4) | 1 << 16) >> (port & 3) * 8;
	}
	return iowhine(isin, port, val, sz, "virtio net");
}

int
vionettables(VIODev *d, VIOBuf *b)
{
	u8int buf[4];
	u8int mac[6];
	u64int bloom[2];
	int i, l;
	
	bloom[0] = 0;
	bloom[1] = 0;
	for(i = 0; i < 2; i++){
		if(vioqread(b, buf, 4) < 4)
			return 1;
		l = GET32(buf, 0);
		while(l--){
			if(vioqread(b, mac, 6) < 6)
				return 1;
			bloom[i] |= 1ULL<<bloomhash(mac);
		}
	}
	d->net.macbloom = bloom[0];
	d->net.multibloom = bloom[1];
	return 0;
}

void
vionetcmd(VIOQueue *q)
{
	VIODev *d;
	VIOBuf *b;
	u8int cmd[2], buf[6];
	u8int ack;
	int fl;

	d = q->d;
	for(; b = viogetbuf(q, 0), b != nil; vioputbuf(b)){
		if(vioqread(b, cmd, 2) < 2){
			ack = 1;
			vioqwrite(b, &ack, 1);
			continue;
		}
		ack = 0;
		switch(cmd[0] << 8 | cmd[1]){
		case 0x0000: fl = VNETPROMISC; goto flag;
		case 0x0001: fl = VNETALLMULTI; goto flag;
		case 0x0002: fl = VNETALLUNI; goto flag;
		case 0x0003: fl = VNETNOMULTI; goto flag;
		case 0x0004: fl = VNETNOUNI; goto flag;
		case 0x0005: fl = VNETNOBCAST; goto flag;
		flag:
			if(vioqread(b, buf, 1) < 1) ack = 1;
			else if(buf[0] == 1) d->net.flags |= fl;
			else if(buf[0] == 0) d->net.flags &= ~fl;
			else ack = 1;
			break;
		case 0x0100: /* MAC_TABLE_SET */
			ack = vionettables(d, b);
			break;
		case 0x0101: /* MAC_ADDR_SET */
			if(vioqread(b, buf, 6) < 6) ack = 1;
			else memmove(d->net.mac, buf, 6);
			break;
		default:
			ack = 1;
		}
		vioqwrite(b, &ack, 1);
	}
}

void
vionetreset(VIODev *d)
{
	d->net.flags &= VNETHEADER;
	d->net.macbloom = 0;
	d->net.multibloom = 0;
}

int
mkvionet(char *net)
{
	int fd, cfd;
	VIODev *d;
	char *ea;
	int flags;
	enum { VNETFILE = 1 };

	ea = nil;
	flags = 0;
	for(;;){
		if(strncmp(net, "hdr!", 4) == 0){
			net += 4;
			flags |= VNETHEADER;
		}else if(strncmp(net, "file!", 5) == 0){
			net += 5;
			flags |= VNETFILE;
		}else if(strncmp(net, "ea:", 3) == 0){
			net = strchr(ea = net+3, '!');
			if(net++ == nil){
				werrstr("missing: !");
				return -1;
			}
		}else
			break;
	}
	if((flags & VNETFILE) != 0){
		flags &= ~VNETFILE;
		fd = open(net, ORDWR);
		if(fd < 0) return -1;
	}else{
		fd = dial(netmkaddr("-1", net, nil), nil, nil, &cfd);
		if(fd < 0) return -1;
		if(cfd >= 0) {
			write(cfd, "promiscuous", 11);
			write(cfd, "bridge", 6);
		}
	}
	
	d = mkviodev(0x1000, 0x020000, 1, 3);
	mkvioqueue(d, 1024, viowakeup);
	mkvioqueue(d, 1024, viowakeup);
	mkvioqueue(d, 32, vionetcmd);
	if(ea == nil){
		genrandom(d->net.mac, 6);
		d->net.mac[0] = d->net.mac[0] & ~1 | 2;
	}else{
		if(parseether(d->net.mac, ea) != 0){
			fprint(2, "unparsable mac addr: %s\n", ea);
			return -1;
		}
		if((d->net.mac[0] & 1) != 0){
			werrstr("invalid mac addr %s: must be unicast", ea);
			return -1;
		}
		if((d->net.mac[0] & 2) == 0){
			fprint(2, "invalid mac addr %s: must not be local", ea);
			return -1;
		}
	}
	d->net.flags = flags;
	d->devfeat = 1<<5|1<<16|1<<17|1<<18|1<<20;
	d->io = vionetio;
	d->reset = vionetreset;
	d->net.readfd = d->net.writefd = fd;
	proccreate(vionetrproc, d, 8192);
	proccreate(vionetwproc, d, 8192);
	return 0;
}

u32int
vioblkio(int isin, u16int port, u32int val, int sz, VIODev *v)
{
	switch(isin << 16 | port){
	case 0x10000: case 0x10001: case 0x10002: case 0x10003:
		return (u32int)v->blk.size >> (port & 3) * 8;
	case 0x10004: case 0x10005: case 0x10006: case 0x10007:
		return (u32int)(v->blk.size >> 32) >> (port & 3) * 8;
	}
	return iowhine(isin, port, val, sz, "virtio blk");
}

void
vioblkproc(void *vp)
{
	VIODev *v;
	VIOQueue *q;
	VIOBuf *b;
	u8int cmd[16];
	u8int ack;
	char buf[8192];
	uvlong addr;
	int rc, n, m;
	
	threadsetname("vioblkproc");
	v = vp;
	q = &v->qu[0];
	for(;;){
		b = viogetbuf(q, 1);
		if(b == nil){
			vmerror("vioblkproc: viogetbuf: %r");
			threadexits("vioblkproc: viogetbuf: %r");
		}
		ack = 0;
		if(vioqread(b, cmd, sizeof(cmd)) < sizeof(cmd)) goto nope;
		addr = GET64(cmd, 8);
		switch(GET32(cmd, 0)){
		case 0:
			n = vioqrem(b, 1) - 1;
			if(n < 0 || addr * 512 + n > v->blk.size * 512){
				ack = 1;
				break;
			}
			seek(v->blk.fd, addr << 9, 0);
			for(; n > 0; n -= rc){
				rc = sizeof(buf);
				if(n < rc) rc = n;
				rc = read(v->blk.fd, buf, rc);
				if(rc < 0) vmerror("read(vioblkproc): %r");
				if(rc <= 0){
					ack = 1;
					break;
				}
				vioqwrite(b, buf, rc);
			}
			break;
		case 1:
			n = vioqrem(b, 0);
			if(addr * 512 + n > v->blk.size * 512){
				ack = 1;
				break;
			}
			seek(v->blk.fd, addr << 9, 0);
			for(; n > 0; n -= rc){
				m = vioqread(b, buf, sizeof(buf));
				rc = write(v->blk.fd, buf, m);
				if(rc < 0) vmerror("write(vioblkproc): %r");
				if(rc < m){
					ack = 1;
					break;
				}
			}
			break;
		default:
		nope:
			ack = 2;
		}
		vioqwrite(b, &ack, 1);
		vioputbuf(b);
	}
}

int
mkvioblk(char *fn)
{
	int fd;
	VIODev *d;
	
	fd = open(fn, ORDWR);
	if(fd < 0) return -1;
	d = mkviodev(0x1001, 0x018000, 2, 1);
	mkvioqueue(d, 32, viowakeup);
	d->io = vioblkio;
	d->blk.fd = fd;
	d->blk.size = seek(fd, 0, 2) >> 9;
	proccreate(vioblkproc, d, 16384);
	return 0;
}

enum {
	V9QTDIR = 0x80,
	V9DTDIR = 4,
	V9DTREG = 8,

	V9TSTATFS = 8,
	V9RSTATFS = 9,
	V9TLOPEN = 12,
	V9RLOPEN = 13,
	V9TLCREATE = 14,
	V9RLCREATE = 15,
	V9TGETATTR = 24,
	V9RGETATTR = 25,
	V9TSETATTR = 26,
	V9RSETATTR = 27,
	V9TREADDIR = 40,
	V9RREADDIR = 41,
	V9TFSYNC = 50,
	V9RFSYNC = 51,
	V9TMKDIR = 72,
	V9RMKDIR = 73,
	V9TRENAMEAT = 74,
	V9RRENAMEAT = 75,
	V9TUNLINKAT = 76,
	V9RUNLINKAT = 77,
	V9TVERSION = 100,
	V9RVERSION = 101,
	V9TATTACH = 104,
	V9RATTACH = 105,
	V9RERROR = 107,
	V9TFLUSH = 108,
	V9RFLUSH = 109,
	V9TWALK = 110,
	V9RWALK = 111,
	V9TREAD = 116,
	V9RREAD = 117,
	V9TWRITE = 118,
	V9RWRITE = 119,
	V9TCLUNK = 120,
	V9RCLUNK = 121,

	V9GMODE = 1<<0,
	V9GUID = 1<<1,
	V9GGID = 1<<2,
	V9GNLINK = 1<<3,
	V9GRDEV = 1<<4,
	V9GSIZE = 1<<5,
	V9GATIME = 1<<6,
	V9GMTIME = 1<<7,
	V9GCTIME = 1<<8,

	V9SMODE = 1<<0,
	V9SUID = 1<<1,
	V9SGID = 1<<2,
	V9SSIZE = 1<<3,
	V9SATIME = 1<<4,
	V9SMTIME = 1<<5,
	V9SATIMESET = 1<<7,
	V9SMTIMESET = 1<<8,

	V9PTRUNC = 1<<9,
	V9PRMDDIR = 1<<9,

	V9MAXWELEM = 16,
	V9PMSIZE = 512000,
};

static char v9ptag[] = "9days";

static char *
v9psdup(char *s)
{
	char *p;

	p = emalloc(strlen(s) + 1);
	strcpy(p, s);
	return p;
}

static char *
v9pjoin(char *a, char *b)
{
	char *p;

	if(a[strlen(a) - 1] == '/')
		p = smprint("%s%s", a, b);
	else
		p = smprint("%s/%s", a, b);
	if(p == nil)
		sysfatal("virtio 9p: out of memory");
	return p;
}

static int
v9pnameok(char *s)
{
	if(s[0] == 0) return 0;
	if(strlen(s) > 255) return 0;
	if(strchr(s, '/') != nil) return 0;
	if(strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return 0;
	return 1;
}

static void
v9rhdr(uchar *p, int sz, int ty, u16int tag)
{
	PUT32(p, 0, sz);
	PUT8(p, 4, ty);
	PUT16(p, 6, tag);
}

static int
v9pqid(uchar *p, Qid *q)
{
	PUT8(p, 0, q->type);
	PUT32(p, 1, q->vers);
	PUT64(p, 5, q->path);
	return 13;
}

static int
v9rstr(VIOBuf *b, char *dst, int dstsz)
{
	u16int l;

	if(vioqread(b, &l, 2) < 2)
		return -1;
	if(l >= dstsz)
		return -1;
	if(vioqread(b, dst, l) < l)
		return -1;
	dst[l] = 0;
	return l;
}

static void
v9rerr(VIOBuf *b, u16int tag, char *e, int ec)
{
	uchar buf[256];
	int n, l;

	l = strlen(e);
	n = 17 + l;
	v9rhdr(buf, n, V9RERROR, tag);
	PUT16(buf, 11, l);
	memmove(buf + 13, e, l);
	PUT32(buf, 13 + l, ec);
	vioqwrite(b, buf, n);
}

static void
v9pfail(VIOBuf *b, u16int tag)
{
	static char buf[128];
	char *e;
	int ec;

	rerrstr(buf, sizeof(buf));
	e = "EIO";
	ec = 5;
	if(strstr(buf, "does not exist") != nil){
		e = "ENOENT";
		ec = 2;
	}else if(strstr(buf, "permission denied") != nil){
		e = "EACCES";
		ec = 13;
	}else if(strstr(buf, "directory not empty") != nil){
		e = "ENOTEMPTY";
		ec = 39;
	}else if(strstr(buf, "file already exists") != nil){
		e = "EEXIST";
		ec = 17;
	}else if(strstr(buf, "not a directory") != nil){
		e = "ENOTDIR";
		ec = 20;
	}else if(strstr(buf, "name too long") != nil){
		e = "ENAMETOOLONG";
		ec = 36;
	}
	v9rerr(b, tag, e, ec);
}

static int
v9piounit(VIODev *v)
{
	int n;

	n = v->p9.msize - 24;
	if(n < 0)
		n = 0;
	return n;
}

static V9pfid *
v9pfidget(VIODev *v, u32int fid)
{
	V9pfid *f;

	for(f = v->p9.fid; f != nil; f = f->next)
		if(f->fid == fid)
			return f;
	return nil;
}

static void
v9pfiddel(VIODev *v, u32int fid)
{
	V9pfid **fp, *f;

	for(fp = &v->p9.fid; f = *fp, f != nil; fp = &f->next){
		if(f->fid != fid)
			continue;
		*fp = f->next;
		if(f->fd >= 0)
			close(f->fd);
		if(f->pend != nil)
			free(f->pend);
		free(f->path);
		free(f);
		return;
	}
}

static V9pfid *
v9pfidnew(VIODev *v, u32int fid, char *path)
{
	V9pfid *f;

	f = emalloc(sizeof(V9pfid));
	f->fid = fid;
	f->path = path;
	f->fd = -1;
	f->next = v->p9.fid;
	v->p9.fid = f;
	return f;
}

static void
v9pwfree(char **comp, int k)
{
	int i;

	for(i = 0; i < k; i++)
		free(comp[i]);
}

static int
v9pstep(char *cur, char *nm, char **np, Qid *q)
{
	Dir *d;

	*np = nil;
	if(strcmp(nm, ".") == 0){
		if(dirstat(cur, &d) < 0)
			return -1;
		*q = d->qid;
		free(d);
		return 0;
	}
	if(v9pnameok(nm) == 0)
		return -2;
	*np = v9pjoin(cur, nm);
	if(dirstat(*np, &d) < 0){
		free(*np);
		*np = nil;
		return -1;
	}
	*q = d->qid;
	free(d);
	return 0;
}

static void
v9pversion(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[64];
	u32int ms;
	char ver[16];
	int n;

	if(vioqread(b, &ms, 4) < 4 || v9rstr(b, ver, sizeof(ver)) < 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	if(ms > V9PMSIZE)
		ms = V9PMSIZE;
	v->p9.msize = ms;
	if(strcmp(ver, "9P2000.L") != 0){
		n = 24;
		v9rhdr(rbuf, n, V9RVERSION, tag);
		PUT32(rbuf, 11, ms);
		PUT16(rbuf, 15, 7);
		memmove(rbuf + 17, "unknown", 7);
		vioqwrite(b, rbuf, n);
		return;
	}
	n = 25;
	v9rhdr(rbuf, n, V9RVERSION, tag);
	PUT32(rbuf, 11, ms);
	PUT16(rbuf, 15, 8);
	memmove(rbuf + 17, "9P2000.L", 8);
	vioqwrite(b, rbuf, n);
}

static void
v9pattach(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[64];
	u32int fid, afid;
	Qid q;
	Dir *d;
	int n;

	vioqread(b, &fid, 4);
	vioqread(b, &afid, 4);
	if(dirstat(v->p9.root, &d) < 0){
		v9pfail(b, tag);
		return;
	}
	q = d->qid;
	free(d);
	v9pfiddel(v, fid);
	v9pfidnew(v, fid, v9psdup(v->p9.root));
	n = 24;
	v9rhdr(rbuf, n, V9RATTACH, tag);
	v9pqid(rbuf + 11, &q);
	vioqwrite(b, rbuf, n);
}

static void
v9pclunk(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	u32int fid;

	vioqread(b, &fid, 4);
	v9pfiddel(v, fid);
	v9rhdr(rbuf, 11, V9RCLUNK, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9pflush(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	u16int oldtag;

	vioqread(b, &oldtag, 2);
	v9rhdr(rbuf, 11, V9RFLUSH, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9pwalk(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[288];
	char nm[256], *comp[16], *np;
	Qid q[16];
	V9pfid *f;
	u32int fidno, nfidno;
	u16int nw, i;
	int qc, compc, rc, n, off;

	vioqread(b, &fidno, 4);
	vioqread(b, &nfidno, 4);
	vioqread(b, &nw, 2);
	f = v9pfidget(v, fidno);
	if(f == nil || nw > V9MAXWELEM){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	qc = 0;
	compc = 0;
	rc = 0;
	for(i = 0; i < nw; i++){
		if(v9rstr(b, nm, sizeof(nm)) < 0){
			rc = -2;
			break;
		}
		rc = v9pstep(compc > 0 ? comp[compc-1] : f->path, nm, &np, &q[qc]);
		if(rc != 0)
			break;
		if(np != nil)
			comp[compc++] = np;
		qc++;
	}
	if(i < nw){
		v9pwfree(comp, compc);
		if(rc == -2)
			v9rerr(b, tag, "EINVAL", 22);
		else
			v9pfail(b, tag);
		return;
	}
	n = 13 + 13 * qc;
	v9rhdr(rbuf, n, V9RWALK, tag);
	PUT16(rbuf, 11, qc);
	off = 13;
	for(i = 0; i < qc; i++)
		off += v9pqid(rbuf + off, &q[i]);
	vioqwrite(b, rbuf, n);
	if(fidno == nfidno){
		if(f->fd >= 0){
			close(f->fd);
			f->fd = -1;
		}
		if(f->pend != nil){
			free(f->pend);
			f->pend = nil;
		}
		f->doff = 0;
		if(compc > 0)
			np = comp[compc-1];
		else
			np = v9psdup(f->path);
		for(i = 0; i < compc - 1; i++)
			free(comp[i]);
		free(f->path);
		f->path = np;
	}else{
		v9pfiddel(v, nfidno);
		if(compc > 0)
			np = comp[compc-1];
		else
			np = v9psdup(f->path);
		for(i = 0; i < compc - 1; i++)
			free(comp[i]);
		v9pfidnew(v, nfidno, np);
	}
}

static void
v9plopen(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[64];
	u32int fid, flags;
	V9pfid *f;
	Qid q;
	Dir *d;
	int mo, fd, n;

	vioqread(b, &fid, 4);
	vioqread(b, &flags, 4);
	f = v9pfidget(v, fid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	mo = flags & 3;
	if(mo == 3){
		if(dirstat(f->path, &d) < 0){
			v9pfail(b, tag);
			return;
		}
		q = d->qid;
		free(d);
	}else{
		if((flags & V9PTRUNC) != 0){
			if(mo == OREAD)
				mo = ORDWR;
			mo |= OTRUNC;
		}
		fd = open(f->path, mo);
		if(fd < 0){
			v9pfail(b, tag);
			return;
		}
		if(dirfstat(fd, &d) < 0){
			close(fd);
			v9pfail(b, tag);
			return;
		}
		q = d->qid;
		free(d);
		if(f->fd >= 0)
			close(f->fd);
		f->fd = fd;
		if(f->pend != nil){
			free(f->pend);
			f->pend = nil;
		}
		f->doff = 0;
	}
	n = 28;
	v9rhdr(rbuf, n, V9RLOPEN, tag);
	v9pqid(rbuf + 11, &q);
	PUT32(rbuf, 24, v9piounit(v));
	vioqwrite(b, rbuf, n);
}

static void
v9pread(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rh[11];
	uchar *buf;
	u32int fid, cnt;
	uvlong off;
	V9pfid *f;
	long n;

	vioqread(b, &fid, 4);
	vioqread(b, &off, 8);
	vioqread(b, &cnt, 4);
	f = v9pfidget(v, fid);
	if(f == nil || f->fd < 0){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(v->p9.msize > 11 && cnt > v->p9.msize - 11)
		cnt = v->p9.msize - 11;
	buf = emalloc(cnt + 1);
	n = pread(f->fd, buf, cnt, off);
	if(n < 0){
		free(buf);
		v9pfail(b, tag);
		return;
	}
	v9rhdr(rh, 11 + n, V9RREAD, tag);
	PUT32(rh, 11, n);
	vioqwrite(b, rh, 11);
	vioqwrite(b, buf, n);
	free(buf);
}

static void
v9pwrite(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rh[15], buf[8192];
	u32int fid, cnt;
	uvlong off;
	V9pfid *f;
	long n, m;
	int total, rc;

	vioqread(b, &fid, 4);
	vioqread(b, &off, 8);
	vioqread(b, &cnt, 4);
	f = v9pfidget(v, fid);
	if(f == nil || f->fd < 0){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	total = 0;
	while(total < cnt){
		m = cnt - total;
		if(m > sizeof(buf))
			m = sizeof(buf);
		n = vioqread(b, buf, m);
		if(n <= 0)
			break;
		rc = pwrite(f->fd, buf, n, off + total);
		if(rc < 0){
			if(total == 0){
				v9pfail(b, tag);
				return;
			}
			break;
		}
		total += rc;
		if(rc < n)
			break;
	}
	v9rhdr(rh, 15, V9RWRITE, tag);
	PUT32(rh, 11, total);
	vioqwrite(b, rh, 15);
}

static void
v9preaddir(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rh[11];
	uchar *buf;
	u32int fid, cnt;
	uvlong off;
	V9pfid *f;
	Dir *d;
	int n, m, used, esz;

	vioqread(b, &fid, 4);
	vioqread(b, &off, 8);
	vioqread(b, &cnt, 4);
	f = v9pfidget(v, fid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(f->fd < 0){
		f->fd = open(f->path, OREAD);
		if(f->fd < 0){
			v9pfail(b, tag);
			return;
		}
		f->doff = 0;
	}
	if(off < f->doff){
		if(f->pend != nil){
			free(f->pend);
			f->pend = nil;
		}
		close(f->fd);
		f->fd = open(f->path, OREAD);
		if(f->fd < 0){
			v9pfail(b, tag);
			return;
		}
		f->doff = 0;
	}
	while(f->doff < off){
		if(f->pend == nil){
			n = dirread(f->fd, &f->pend);
			if(n <= 0)
				break;
			f->npend = n;
			f->ipend = 0;
		}
		f->doff++;
		if(++f->ipend >= f->npend){
			free(f->pend);
			f->pend = nil;
		}
	}
	if(v->p9.msize > 11 && cnt > v->p9.msize - 11)
		cnt = v->p9.msize - 11;
	buf = emalloc(cnt + 1);
	used = 0;
	for(;;){
		if(f->pend == nil){
			n = dirread(f->fd, &f->pend);
			if(n < 0){
				free(buf);
				if(used == 0){
					v9pfail(b, tag);
					return;
				}
				break;
			}
			if(n == 0)
				break;
			f->npend = n;
			f->ipend = 0;
		}
		d = &f->pend[f->ipend];
		m = strlen(d->name);
		esz = 24 + m;
		if(used + esz > cnt)
			break;
		v9pqid(buf + used, &d->qid);
		PUT64(buf, used + 13, f->doff + 1);
		buf[used + 21] = (d->qid.type & V9QTDIR) != 0 ? V9DTDIR : V9DTREG;
		PUT16(buf, used + 22, m);
		memmove(buf + used + 24, d->name, m);
		used += esz;
		f->doff++;
		if(++f->ipend >= f->npend){
			free(f->pend);
			f->pend = nil;
		}
	}
	v9rhdr(rh, 11 + used, V9RREADDIR, tag);
	PUT32(rh, 11, used);
	vioqwrite(b, rh, 11);
	vioqwrite(b, buf, used);
	free(buf);
}

static void
v9pgetattr(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[200];
	u32int fid, mo;
	u64int mask, valid;
	V9pfid *f;
	Dir *d;
	int n;

	vioqread(b, &fid, 4);
	vioqread(b, &mask, 8);
	f = v9pfidget(v, fid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(dirstat(f->path, &d) < 0){
		v9pfail(b, tag);
		return;
	}
	valid = mask & (V9GMODE|V9GUID|V9GGID|V9GNLINK|V9GRDEV|V9GSIZE|V9GATIME|V9GMTIME|V9GCTIME);
	if((d->qid.type & V9QTDIR) != 0)
		mo = 0x4000 | (d->mode & 0777);
	else
		mo = 0x8000 | (d->mode & 0777);
	n = 164;
	v9rhdr(rbuf, n, V9RGETATTR, tag);
	PUT64(rbuf, 11, valid);
	v9pqid(rbuf + 19, &d->qid);
	PUT32(rbuf, 32, mo);
	PUT32(rbuf, 36, 0);
	PUT32(rbuf, 40, 0);
	PUT64(rbuf, 44, (d->qid.type & V9QTDIR) != 0 ? 2 : 1);
	PUT64(rbuf, 52, 0);
	PUT64(rbuf, 60, d->length);
	PUT64(rbuf, 68, 4096);
	PUT64(rbuf, 76, (d->length + 511) / 512);
	PUT64(rbuf, 84, d->atime);
	PUT64(rbuf, 92, 0);
	PUT64(rbuf, 100, d->mtime);
	PUT64(rbuf, 108, 0);
	PUT64(rbuf, 116, d->mtime);
	PUT64(rbuf, 124, 0);
	PUT64(rbuf, 132, 0);
	PUT64(rbuf, 140, 0);
	PUT64(rbuf, 148, 0);
	PUT64(rbuf, 156, 0);
	free(d);
	vioqwrite(b, rbuf, n);
}

static void
v9psetattr(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	Dir w, *d;
	u32int fid, valid, mode, uid, gid;
	u64int size, atime, ansec, mtime, mnsec;
	V9pfid *f;

	vioqread(b, &fid, 4);
	vioqread(b, &valid, 4);
	vioqread(b, &mode, 4);
	vioqread(b, &uid, 4);
	vioqread(b, &gid, 4);
	vioqread(b, &size, 8);
	vioqread(b, &atime, 8);
	vioqread(b, &ansec, 8);
	vioqread(b, &mtime, 8);
	vioqread(b, &mnsec, 8);
	f = v9pfidget(v, fid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if((valid & (V9SUID|V9SGID)) != 0){
		v9rerr(b, tag, "EPERM", 1);
		return;
	}
	if(dirstat(f->path, &d) < 0){
		v9pfail(b, tag);
		return;
	}
	w = *d;
	if((valid & V9SMODE) != 0)
		w.mode = (d->mode & ~0777) | (mode & 0777);
	else
		w.mode = ~0UL;
	if((valid & V9SSIZE) != 0)
		w.length = size;
	else
		w.length = ~(uvlong)0;
	if((valid & V9SATIMESET) != 0)
		w.atime = atime;
	else if((valid & V9SATIME) != 0)
		w.atime = time(nil);
	else
		w.atime = ~0UL;
	if((valid & V9SMTIMESET) != 0)
		w.mtime = mtime;
	else if((valid & V9SMTIME) != 0)
		w.mtime = time(nil);
	else
		w.mtime = ~0UL;
	if(dirwstat(f->path, &w) < 0){
		free(d);
		v9pfail(b, tag);
		return;
	}
	free(d);
	v9rhdr(rbuf, 11, V9RSETATTR, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9pstatfs(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[80];
	int n;

	n = 71;
	v9rhdr(rbuf, n, V9RSTATFS, tag);
	PUT32(rbuf, 11, 0x01021997);
	PUT32(rbuf, 15, 4096);
	PUT64(rbuf, 19, 1<<22);
	PUT64(rbuf, 27, 1<<21);
	PUT64(rbuf, 35, 1<<21);
	PUT64(rbuf, 43, 1<<18);
	PUT64(rbuf, 51, 1<<17);
	PUT64(rbuf, 59, 0);
	PUT32(rbuf, 67, 255);
	vioqwrite(b, rbuf, n);
}

static void
v9pfsync(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	u32int fid;

	vioqread(b, &fid, 4);
	v9rhdr(rbuf, 11, V9RFSYNC, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9pmkdir(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[64];
	u32int dfid, mode, gid;
	char nm[256], *p;
	V9pfid *f;
	Qid q;
	Dir *d;
	int fd, n;

	vioqread(b, &dfid, 4);
	if(v9rstr(b, nm, sizeof(nm)) < 0 || vioqread(b, &mode, 4) < 4 || vioqread(b, &gid, 4) < 4){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	f = v9pfidget(v, dfid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(v9pnameok(nm) == 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	p = v9pjoin(f->path, nm);
	if(dirstat(p, &d) >= 0){
		free(d);
		free(p);
		v9rerr(b, tag, "EEXIST", 17);
		return;
	}
	fd = create(p, OREAD, DMDIR | (mode & 0777));
	if(fd < 0){
		free(p);
		v9pfail(b, tag);
		return;
	}
	if(dirfstat(fd, &d) < 0){
		close(fd);
		free(p);
		v9pfail(b, tag);
		return;
	}
	q = d->qid;
	free(d);
	close(fd);
	free(p);
	n = 24;
	v9rhdr(rbuf, n, V9RMKDIR, tag);
	v9pqid(rbuf + 11, &q);
	vioqwrite(b, rbuf, n);
}

static void
v9plcreate(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[64];
	u32int dfid, flags, mode, gid;
	char nm[256], *p;
	V9pfid *f;
	Qid q;
	Dir *d;
	int mo, fd, n;

	vioqread(b, &dfid, 4);
	if(v9rstr(b, nm, sizeof(nm)) < 0 || vioqread(b, &flags, 4) < 4 || vioqread(b, &mode, 4) < 4 || vioqread(b, &gid, 4) < 4){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	f = v9pfidget(v, dfid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(v9pnameok(nm) == 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	p = v9pjoin(f->path, nm);
	if(dirstat(p, &d) >= 0){
		free(d);
		free(p);
		v9rerr(b, tag, "EEXIST", 17);
		return;
	}
	mo = flags & 3;
	if(mo == 3)
		mo = ORDWR;
	if((flags & V9PTRUNC) != 0)
		mo |= OTRUNC;
	fd = create(p, mo, mode & 0777);
	if(fd < 0){
		free(p);
		v9pfail(b, tag);
		return;
	}
	if(dirfstat(fd, &d) < 0){
		close(fd);
		free(p);
		v9pfail(b, tag);
		return;
	}
	q = d->qid;
	free(d);
	v9pfiddel(v, dfid);
	f = v9pfidnew(v, dfid, p);
	f->fd = fd;
	n = 28;
	v9rhdr(rbuf, n, V9RLCREATE, tag);
	v9pqid(rbuf + 11, &q);
	PUT32(rbuf, 24, v9piounit(v));
	vioqwrite(b, rbuf, n);
}

static void
v9punlinkat(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	u32int dirfid, flags;
	char nm[256], *p;
	V9pfid *f;
	Dir *d;

	vioqread(b, &dirfid, 4);
	if(v9rstr(b, nm, sizeof(nm)) < 0 || vioqread(b, &flags, 4) < 4){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	f = v9pfidget(v, dirfid);
	if(f == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(v9pnameok(nm) == 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	p = v9pjoin(f->path, nm);
	if((flags & V9PRMDDIR) == 0){
		if(dirstat(p, &d) >= 0){
			if((d->qid.type & V9QTDIR) != 0){
				free(d);
				free(p);
				v9rerr(b, tag, "EISDIR", 21);
				return;
			}
			free(d);
		}
	}
	if(remove(p) < 0){
		free(p);
		v9pfail(b, tag);
		return;
	}
	free(p);
	v9rhdr(rbuf, 11, V9RUNLINKAT, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9prenameat(VIODev *v, VIOBuf *b, u16int tag)
{
	uchar rbuf[16];
	u32int odf, ndf;
	char on[256], nn[256], *p;
	V9pfid *of, *nf;
	Dir w;

	vioqread(b, &odf, 4);
	if(v9rstr(b, on, sizeof(on)) < 0 || vioqread(b, &ndf, 4) < 4 || v9rstr(b, nn, sizeof(nn)) < 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	of = v9pfidget(v, odf);
	nf = v9pfidget(v, ndf);
	if(of == nil || nf == nil){
		v9rerr(b, tag, "EBADF", 9);
		return;
	}
	if(v9pnameok(on) == 0 || v9pnameok(nn) == 0){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	if(strcmp(of->path, nf->path) != 0){
		v9rerr(b, tag, "EOPNOTSUPP", 95);
		return;
	}
	p = v9pjoin(of->path, on);
	nulldir(&w);
	w.name = nn;
	w.mode = ~0UL;
	w.atime = ~0UL;
	w.mtime = ~0UL;
	w.length = ~(uvlong)0;
	if(dirwstat(p, &w) < 0){
		free(p);
		v9pfail(b, tag);
		return;
	}
	free(p);
	v9rhdr(rbuf, 11, V9RRENAMEAT, tag);
	vioqwrite(b, rbuf, 11);
}

static void
v9pserv(VIODev *v, VIOBuf *b)
{
	uchar h[7];
	u32int sz;
	u8int ty;
	u16int tag;

	if(vioqread(b, h, sizeof(h)) < sizeof(h)){
		v9rerr(b, 0, "EINVAL", 22);
		return;
	}
	sz = GET32(h, 0);
	ty = GET8(h, 4);
	tag = GET16(h, 6);
	if(sz < 7){
		v9rerr(b, tag, "EINVAL", 22);
		return;
	}
	switch(ty){
	case V9TVERSION: v9pversion(v, b, tag); break;
	case V9TATTACH: v9pattach(v, b, tag); break;
	case V9TWALK: v9pwalk(v, b, tag); break;
	case V9TLOPEN: v9plopen(v, b, tag); break;
	case V9TLCREATE: v9plcreate(v, b, tag); break;
	case V9TMKDIR: v9pmkdir(v, b, tag); break;
	case V9TREAD: v9pread(v, b, tag); break;
	case V9TWRITE: v9pwrite(v, b, tag); break;
	case V9TREADDIR: v9preaddir(v, b, tag); break;
	case V9TGETATTR: v9pgetattr(v, b, tag); break;
	case V9TSETATTR: v9psetattr(v, b, tag); break;
	case V9TSTATFS: v9pstatfs(v, b, tag); break;
	case V9TFSYNC: v9pfsync(v, b, tag); break;
	case V9TUNLINKAT: v9punlinkat(v, b, tag); break;
	case V9TRENAMEAT: v9prenameat(v, b, tag); break;
	case V9TCLUNK: v9pclunk(v, b, tag); break;
	case V9TFLUSH: v9pflush(v, b, tag); break;
	default:
		v9rerr(b, tag, "ENOSYS", 38);
	}
}

u32int
v9pio(int isin, u16int port, u32int val, int sz, VIODev *v)
{
	u32int rc;
	int i;

	if(isin != 0)
		return iowhine(isin, port, val, sz, "virtio 9p");
	rc = 0;
	for(i = 0; i < sz; i++)
		if(port + i < v->p9.cfglen)
			rc |= v->p9.cfg[port + i] << 8 * i;
	return rc;
}

void
v9pproc(void *vp)
{
	VIODev *v;
	VIOQueue *q;
	VIOBuf *b;

	threadsetname("vio9pproc");
	v = vp;
	q = &v->qu[0];
	for(;;){
		b = viogetbuf(q, 1);
		if(b == nil){
			vmerror("vio9pproc: viogetbuf: %r");
			threadexits("vio9pproc: viogetbuf: %r");
		}
		v9pserv(v, b);
		vioputbuf(b);
	}
}

int
mkvio9p(char *root)
{
	static VIODev *inst;
	VIODev *d;
	Dir *dd;
	int n;

	if(inst != nil){
		werrstr("virtio 9p device already exists");
		return -1;
	}
	if(dirstat(root, &dd) < 0)
		return -1;
	free(dd);
	while((n = strlen(root)) > 1 && root[n-1] == '/')
		root[n-1] = 0;
	d = mkviodev(0x1009, 0x018000, 9, 1);
	mkvioqueue(d, 256, viowakeup);
	d->io = v9pio;
	d->devfeat = 1;
	d->p9.root = v9psdup(root);
	d->p9.msize = 8192;
	n = strlen(v9ptag);
	d->p9.cfglen = 2 + n;
	d->p9.cfg[0] = n;
	d->p9.cfg[1] = 0;
	memmove(d->p9.cfg + 2, v9ptag, n);
	inst = d;
	proccreate(v9pproc, d, 16384);
	return 0;
}

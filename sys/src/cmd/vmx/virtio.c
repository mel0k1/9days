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
typedef struct VIOSndDev VIOSndDev;
typedef struct V9pfid V9pfid;

enum {
	BUFCHAIN = 1,
	BUFWR = 2,
	BUFDIR = 4,	/* indirect: buffer is a descriptor table */

	USEDNOIRQ = 1,

	DRIVEROK = 4, /* devstat */
	VIOFEVENTIDX = 1<<22,
	VIOFINDIRECT = 1<<23,
	VIOFVERSION1 = 1ULL<<32,
};

struct VIOBuf {
	u32int flags;
	VIOQueue *qu;
	void *p;
	u64int addr;
	u32int len;
	u32int idx;
	VIOBuf *next, *head, *plink;
	u32int rptr, wptr;
};

struct VIOQueue {
	QLock;
	Rendez;
	VIODev *d;
	u8int (*desc)[16], *avail, *used;
	u16int size;
	u64int daddr, aaddr, uaddr;
	u8int enable;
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

struct VIOSndDev {
	uchar cfg[16];
	QLock lock;
	int audiofd;
	int state;
	VIOBuf *pend, **pendt;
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
	u64int devfeat, guestfeat;
	u32int dfsel, gfsel;
	uchar cc[64];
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
		VIOSndDev snd;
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
	u16int gidx, head;
	VIOBuf *b, *rb, **bp;
	void *dp, *tab;
	u32int tn, tl;

	qlock(q);
waitloop:
	while((q->d->devstat & DRIVEROK) == 0 || q->desc == nil || (gidx = GET16(q->avail, 2), gidx == q->availidx)){
		if(!wait){
			qunlock(q);
			return nil;
		}
		rsleep(q);
	}
	head = GET16(q->avail, 4 + 2 * (q->availidx % q->size));
	dp = checkdesc(q, head);
	tab = nil;
	tl = 0;
	tn = 0;
	rb = nil;
	bp = &rb;
	for(;;){
		b = emalloc(sizeof(VIOBuf));
		b->qu = q;
		b->idx = head;
		b->addr = GET64(dp, 0);
		b->len = GET32(dp, 8);
		b->flags = GET16(dp, 12);
		b->p = gptr(b->addr, b->len);
		if(b->p == nil){
			vmerror("virtio device %#x: invalid buffer pointer %#p in queue, ignoring descriptor", q->d->pci->bdf, (void*)b->addr);
			free(b);
			break;
		}
		if((b->flags & BUFDIR) != 0){
			/* indirect descriptor: the buffer is a table of
			 * descriptors chained until one without NEXT; the
			 * link descriptor itself carries no data */
			if(tab != nil){
				vmerror("virtio device %#x: nested indirect descriptor, ignoring buffer", q->d->pci->bdf);
				free(b);
				break;
			}
			tab = b->p;
			tl = b->len >> 4;
			free(b);
			if(tl == 0){
				vmerror("virtio device %#x: empty indirect descriptor table", q->d->pci->bdf);
				break;
			}
			dp = tab;
			tn = 0;
			continue;
		}
		*bp = b;
		b->head = rb;
		bp = &b->next;
		if((b->flags & BUFCHAIN) == 0) break;
		if(tab != nil){
			if(++tn >= tl){
				vmerror("virtio device %#x: indirect table without final descriptor, truncating buffer", q->d->pci->bdf);
				break;
			}
			dp = (u8int*)tab + 16 * tn;
		}else{
			dp = checkdesc(q, GET16(dp, 14));
			if(dp == nil) break;
		}
	}
	q->availidx++;
	if((q->d->guestfeat & VIOFEVENTIDX) != 0 && q->used != nil)
		PUT16(q->used, 4 + 8 * (u64int)q->size, q->availidx);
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
	int needirq;

	needirq = 0;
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
		if(q->avail != nil){
			if((q->d->guestfeat & VIOFEVENTIDX) != 0)
				/* driver asked for a kick when used.idx reaches
				 * used_event + 1 (avail ring tail field) */
				needirq = (u16int)q->usedidx == (u16int)(GET16(q->avail, 4 + 2 * (u64int)q->size) + 1);
			else
				needirq = (GET16(q->avail, 0) & USEDNOIRQ) == 0;
		}
	}
	if(--q->livebuf <= 0)
		rwakeup(&q->livebufrend);
	qunlock(q);
	if(needirq)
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
vioqmap(VIOQueue *q)
{
	uchar *d, *a, *u;

	d = gptr(q->daddr, 16 * (u64int)q->size);
	a = gptr(q->aaddr, 2 * (u64int)q->size + 6);
	u = gptr(q->uaddr, 8 * (u64int)q->size + 6);
	if(d == nil || a == nil || u == nil){
		vmerror("virtio device %#x: attempt to set queue to invalid address %#p", q->d->pci->bdf, (void *) q->daddr);
		q->desc = nil;
		q->avail = nil;
		q->used = nil;
	}else{
		q->desc = (u8int(*)[16]) d;
		q->avail = a;
		q->used = u;
	}
	rwakeupall(q);
}

static void
vioqaddrset(VIOQueue *q, u32int pfn)
{
	qlock(q);
	q->daddr = (u64int)pfn << 12;
	q->aaddr = q->daddr + 16 * (u64int)q->size;
	q->uaddr = q->daddr + (-(-(18 * (u64int)q->size + 4) & -4096));
	vioqmap(q);
	qunlock(q);
}

static void
vioqreset(VIOQueue *q)
{
	q->desc = nil;
	q->avail = nil;
	q->used = nil;
	q->daddr = 0;
	q->aaddr = 0;
	q->uaddr = 0;
	q->enable = 0;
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
		v->dfsel = 0;
		v->gfsel = 0;
		memset(v->cc, 0, sizeof(v->cc));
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
	case 0x10008: return v->qsel >= v->nqu ? 0 : (u32int)v->qu[v->qsel].daddr;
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

enum {
	VCOMMON = 0,
	VISR = 0x1000,
	VDEVCFG = 0x2000,
	VNOTIFY = 0x3000,
	VBARSZ = 0x4000,
};

static u8int
vicfgr(VIODev *v, u16int o)
{
	VIOQueue *q;

	q = v->qsel < v->nqu ? &v->qu[v->qsel] : nil;
	switch(o){
	case 0x04: case 0x05: case 0x06: case 0x07:
		return v->devfeat >> 32 * (v->dfsel & 1) + 8 * (o - 0x04);
	case 0x0c: case 0x0d: case 0x0e: case 0x0f:
		return v->guestfeat >> 32 * (v->gfsel & 1) + 8 * (o - 0x0c);
	case 0x12: return v->nqu;
	case 0x13: return v->nqu >> 8;
	case 0x14: return v->devstat;
	case 0x15: return 0;
	case 0x18: return q != nil ? q->size : 0;
	case 0x19: return 0;
	case 0x1c: return q != nil ? q->enable : 0;
	case 0x1d: return 0;
	case 0x1e: return q != nil ? q - v->qu : 0;
	case 0x1f: return 0;
	}
	return o < sizeof(v->cc) ? v->cc[o] : 0;
}

static void
vicfgw(VIODev *v, u16int o, u8int b)
{
	VIOQueue *q;

	if(o >= sizeof(v->cc))
		return;
	v->cc[o] = b;
	q = v->qsel < v->nqu ? &v->qu[v->qsel] : nil;
	if(o >= 0x20 && o < 0x38 && q != nil){
		/* modern queue setup: desc/avail/used are separate 64-bit
		 * guest addresses written through the common config */
		q->daddr = GET64(v->cc, 0x20);
		q->aaddr = GET64(v->cc, 0x28);
		q->uaddr = GET64(v->cc, 0x30);
	}
	switch(o){
	case 0x03:
		v->dfsel = GET32(v->cc, 0);
		break;
	case 0x0b:
		v->gfsel = GET32(v->cc, 0x08);
		break;
	case 0x0f:
		v->guestfeat = v->guestfeat & ~(0xffffffffULL << 32 * (v->gfsel & 1)) | (u64int)GET32(v->cc, 0x0c) << 32 * (v->gfsel & 1);
		break;
	case 0x14:
		viodevstatset(v, v->cc[0x14]);
		break;
	case 0x17:
		v->qsel = GET16(v->cc, 0x16);
		break;
	case 0x1d:
		if(q == nil) break;
		qlock(q);
		if(GET16(v->cc, 0x1c) == 1){
			if(!q->enable){
				q->enable = 1;
				vioqmap(q);
			}
		}else
			q->enable = 0;
		qunlock(q);
		break;
	case 0x37:
		if(q != nil && q->enable){
			qlock(q);
			vioqmap(q);
			qunlock(q);
		}
		break;
	case 0x3b:
		if(q != nil && (GET16(v->cc, 0x3a) & 1) != 0){
			q->enable = 0;
			qlock(q);
			vioqreset(q);
			qunlock(q);
			PUT16(v->cc, 0x3a, 0);
		}
		break;
	}
}

u32int
viomodio(int isin, u16int port, u32int val, int sz, void *vp)
{
	VIODev *v;
	u32int rc;
	int i;

	v = vp;
	if(port >= VDEVCFG){
		if(port < VNOTIFY){
			if(isin)
				return v->io == nil ? 0 : v->io(1, port - VDEVCFG, 0, sz, v);
			if(v->io != nil)
				v->io(0, port - VDEVCFG, val, sz, v);
			return 0;
		}
		if(isin || sz != 2)
			return 0;
		i = (port - VNOTIFY) >> 2;
		if(i < v->nqu)
			v->qu[i].notify(&v->qu[i]);
		return 0;
	}
	if(port >= VISR){
		if(!isin)
			return 0;
		rc = v->isrstat;
		vioirq(v, 0);
		return rc;
	}
	if(port >= sizeof(v->cc))
		return 0;
	if(isin){
		rc = 0;
		for(i = 0; i < sz; i++)
			rc |= vicfgr(v, port + i) << 8 * i;
		return rc;
	}
	for(i = 0; i < sz; i++)
		vicfgw(v, port + i, val >> 8 * i);
	return 0;
}

static u32int
viocapcom(PCICap *c, u8int o)
{
	switch(o){
	case 0: return 0x09 | 16<<16 | 1<<24;
	case 8: return VCOMMON;
	case 12: return 64;
	}
	return 0;
}

static u32int
viocapisr(PCICap *c, u8int o)
{
	switch(o){
	case 0: return 0x09 | 16<<16 | 3<<24;
	case 8: return VISR;
	case 12: return 2;
	}
	return 0;
}

static u32int
viocapnot(PCICap *c, u8int o)
{
	switch(o){
	case 0: return 0x09 | 20<<16 | 2<<24;
	case 8: return VNOTIFY;
	case 12: return 16;
	case 16: return 4;
	}
	return 0;
}

static u32int
viocapdev(PCICap *c, u8int o)
{
	switch(o){
	case 0: return 0x09 | 16<<16 | 4<<24;
	case 8: return VDEVCFG;
	case 12: return 16;
	}
	return 0;
}

static VIODev *
mkviodevmem(u16int devid, u32int pciclass, u32int subid, int queues)
{
	VIODev *d;

	d = emalloc(sizeof(VIODev));
	d->pci = mkpcidev(allocbdf(), devid << 16 | 0x1AF4, pciclass << 8, 1);
	d->pci->subid = subid << 16;
	mkpcibar(d->pci, BARMEM32, 0, VBARSZ, viomodio, d);
	d->qu = emalloc(queues * sizeof(VIOQueue));
	d->allocqu = queues;
	return d;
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
	d->devfeat = 1<<5|1<<16|1<<17|1<<18|1<<20|VIOFEVENTIDX|VIOFINDIRECT|VIOFVERSION1;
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
	d->devfeat = VIOFEVENTIDX|VIOFINDIRECT|VIOFVERSION1;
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
		if((d = dirstat(cur)) == nil)
			return -1;
		*q = d->qid;
		free(d);
		return 0;
	}
	if(v9pnameok(nm) == 0)
		return -2;
	*np = v9pjoin(cur, nm);
	if((d = dirstat(*np)) == nil){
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
	if((d = dirstat(v->p9.root)) == nil){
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
		if((d = dirstat(f->path)) == nil){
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
		if((d = dirfstat(fd)) == nil){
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
	if((d = dirstat(f->path)) == nil){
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
	if((d = dirstat(f->path)) == nil){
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
	if((d = dirstat(p)) != nil){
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
	if((d = dirfstat(fd)) == nil){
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
	if((d = dirstat(p)) != nil){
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
	if((d = dirfstat(fd)) == nil){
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
		if((d = dirstat(p)) != nil){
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
	if((dd = dirstat(root)) == nil)
		return -1;
	free(dd);
	while((n = strlen(root)) > 1 && root[n-1] == '/')
		root[n-1] = 0;
	d = mkviodev(0x1009, 0x018000, 9, 1);
	mkvioqueue(d, 256, viowakeup);
	d->io = v9pio;
	d->devfeat = 1|VIOFEVENTIDX|VIOFINDIRECT|VIOFVERSION1;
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

enum {
	VSNDS_OK = 0x8000,
	VSNDS_BAD,
	VSNDS_NOTSUPP,
	VSNDS_IOERR,

	VSNDJACKS = 0,
	VSNDSTREAMS = 1,
	VSNDCHMAPS = 0,

	VSNDPCM_INFO = 0x0100,
	VSNDPCM_SETPARAMS,
	VSNDPCM_PREPARE,
	VSNDPCM_RELEASE,
	VSNDPCM_START,
	VSNDPCM_STOP,

	VSNDFMT_S16 = 5,
	VSNDRATE_44100 = 6,

	VSNDIDLE = 0,
	VSNDREADY = 1,
	VSNDRUNNING = 2,
};

static u32int
vsndio(int isin, u16int port, u32int val, int sz, VIODev *v)
{
	u32int rc;
	int i;

	if(!isin)
		return iowhine(isin, port, val, sz, "virtio sound");
	rc = 0;
	for(i = 0; i < sz; i++)
		if(port + i < sizeof(v->snd.cfg))
			rc |= v->snd.cfg[port + i] << 8 * i;
	return rc;
}

static void
vsndplay(VIOSndDev *s, VIOBuf *b)
{
	u32int sid;
	uchar st[8];
	ulong n, w, rc;
	void *p;

	vioqread(b, &sid, 4);
	n = vioqrem(b, 0);
	if(sid != 0 || n == 0){
		PUT32(st, 0, VSNDS_BAD);
		PUT32(st, 4, 0);
		vioqwrite(b, st, 8);
		vioputbuf(b);
		return;
	}
	p = emalloc(n);
	n = vioqread(b, p, n);
	if(s->audiofd >= 0){
		w = 0;
		while(w < n){
			rc = write(s->audiofd, (u8int*)p + w, n - w);
			if(rc <= 0)
				break;
			w += rc;
		}
	}
	free(p);
	PUT32(st, 0, VSNDS_OK);
	PUT32(st, 4, 0);
	vioqwrite(b, st, 8);
	vioputbuf(b);
}

static void
vsnddrain(VIOSndDev *s)
{
	VIOBuf *b;

	while((b = s->pend) != nil){
		s->pend = b->plink;
		if(s->pend == nil)
			s->pendt = &s->pend;
		vsndplay(s, b);
	}
}

static void
vsndctl(VIODev *v, VIOBuf *b)
{
	VIOSndDev *s;
	uchar rbuf[40];
	u32int code, st, sid, bid, cnt, isz, bsz, pby, feat;

	s = &v->snd;
	vioqread(b, &code, 4);
	st = VSNDS_OK;
	switch(code){
	case VSNDPCM_INFO:
		vioqread(b, &bid, 4);
		vioqread(b, &cnt, 4);
		vioqread(b, &isz, 4);
		if(cnt > VSNDSTREAMS || bid > VSNDSTREAMS || bid + cnt > VSNDSTREAMS || isz < 32 || isz > sizeof(rbuf)){
			st = VSNDS_BAD;
			break;
		}
		PUT32(rbuf, 0, VSNDS_OK);
		vioqwrite(b, rbuf, 4);
		while(cnt-- > 0){
			memset(rbuf, 0, sizeof(rbuf));
			PUT64(rbuf, 8, 1ULL << VSNDFMT_S16);
			PUT64(rbuf, 16, 1ULL << VSNDRATE_44100);
			PUT8(rbuf, 24, 0);
			PUT8(rbuf, 25, 2);
			PUT8(rbuf, 26, 2);
			vioqwrite(b, rbuf, isz);
		}
		return;
	case VSNDPCM_SETPARAMS:
		vioqread(b, &sid, 4);
		vioqread(b, &bsz, 4);
		vioqread(b, &pby, 4);
		vioqread(b, &feat, 4);
		vioqread(b, rbuf, 4);
		qlock(&s->lock);
		if(sid != 0 || bsz == 0 || pby == 0 || pby > bsz || rbuf[0] != 2 || rbuf[1] != VSNDFMT_S16 || rbuf[2] != VSNDRATE_44100)
			st = VSNDS_NOTSUPP;
		else
			s->state = VSNDREADY;
		qunlock(&s->lock);
		break;
	case VSNDPCM_PREPARE:
		vioqread(b, &sid, 4);
		qlock(&s->lock);
		if(sid != 0 || s->state == VSNDIDLE)
			st = VSNDS_BAD;
		else
			s->state = VSNDREADY;
		qunlock(&s->lock);
		break;
	case VSNDPCM_START:
		vioqread(b, &sid, 4);
		qlock(&s->lock);
		if(sid != 0 || s->state != VSNDREADY){
			st = VSNDS_BAD;
			qunlock(&s->lock);
			break;
		}
		if(s->audiofd < 0){
			s->audiofd = open("/dev/audio", OWRITE);
			if(s->audiofd < 0){
				qunlock(&s->lock);
				st = VSNDS_IOERR;
				break;
			}
		}
		s->state = VSNDRUNNING;
		vsnddrain(s);
		qunlock(&s->lock);
		break;
	case VSNDPCM_STOP:
		vioqread(b, &sid, 4);
		qlock(&s->lock);
		if(sid != 0 || s->state != VSNDRUNNING)
			st = VSNDS_BAD;
		else{
			s->state = VSNDREADY;
			vsnddrain(s);
		}
		qunlock(&s->lock);
		break;
	case VSNDPCM_RELEASE:
		vioqread(b, &sid, 4);
		qlock(&s->lock);
		if(sid != 0){
			st = VSNDS_BAD;
			qunlock(&s->lock);
			break;
		}
		s->state = VSNDIDLE;
		vsnddrain(s);
		qunlock(&s->lock);
		if(s->audiofd >= 0){
			close(s->audiofd);
			s->audiofd = -1;
		}
		break;
	default:
		st = VSNDS_NOTSUPP;
	}
	PUT32(rbuf, 0, st);
	vioqwrite(b, rbuf, 4);
}

static void
vsndreset(VIODev *v)
{
	VIOSndDev *s;

	s = &v->snd;
	qlock(&s->lock);
	s->state = VSNDIDLE;
	vsnddrain(s);
	qunlock(&s->lock);
	if(s->audiofd >= 0){
		close(s->audiofd);
		s->audiofd = -1;
	}
}

static void
vsndctlproc(void *vp)
{
	VIODev *v;
	VIOQueue *q;
	VIOBuf *b;

	threadsetname("viosndctl");
	v = vp;
	q = &v->qu[0];
	for(;;){
		b = viogetbuf(q, 1);
		if(b == nil){
			vmerror("viosndctl: viogetbuf: %r");
			threadexits("viosndctl: viogetbuf: %r");
		}
		vsndctl(v, b);
		vioputbuf(b);
	}
}

static void
vsndtxproc(void *vp)
{
	VIODev *v;
	VIOSndDev *s;
	VIOQueue *q;
	VIOBuf *b;

	threadsetname("viosndtx");
	v = vp;
	s = &v->snd;
	q = &v->qu[2];
	for(;;){
		b = viogetbuf(q, 1);
		if(b == nil){
			vmerror("viosndtx: viogetbuf: %r");
			threadexits("viosndtx: viogetbuf: %r");
		}
		qlock(&s->lock);
		if(s->state == VSNDRUNNING)
			vsndplay(s, b);
		else{
			b->plink = nil;
			*s->pendt = b;
			s->pendt = &b->plink;
		}
		qunlock(&s->lock);
	}
}

int
mkviosnd(char *unused)
{
	static VIODev *inst;
	VIODev *d;

	USED(unused);
	if(inst != nil){
		werrstr("virtio sound device already exists");
		return -1;
	}
	d = mkviodevmem(0x1059, 0x040100, 25, 4);
	d->devfeat = 1ULL<<32|VIOFEVENTIDX|VIOFINDIRECT;
	d->io = vsndio;
	d->reset = vsndreset;
	PUT32(d->snd.cfg, 0, VSNDJACKS);
	PUT32(d->snd.cfg, 4, VSNDSTREAMS);
	PUT32(d->snd.cfg, 8, VSNDCHMAPS);
	PUT32(d->snd.cfg, 12, 0);
	d->snd.audiofd = -1;
	d->snd.state = VSNDIDLE;
	d->snd.pend = nil;
	d->snd.pendt = &d->snd.pend;
	mkvioqueue(d, 32, viowakeup);
	mkvioqueue(d, 32, viowakeup);
	mkvioqueue(d, 256, viowakeup);
	mkvioqueue(d, 32, viowakeup);
	mkpcicap(d->pci, 16, viocapcom, nil);
	mkpcicap(d->pci, 16, viocapisr, nil);
	mkpcicap(d->pci, 20, viocapnot, nil);
	mkpcicap(d->pci, 16, viocapdev, nil);
	inst = d;
	proccreate(vsndctlproc, d, 16384);
	proccreate(vsndtxproc, d, 16384);
	return 0;
}

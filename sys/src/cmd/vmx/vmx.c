#include <u.h>
#include <libc.h>
#include <thread.h>
#include <draw.h>
#include "dat.h"
#include "fns.h"

char *segname;
int segrclose;
Region *mmap;
Channel *sleepch, *notifch;
enum { MSEC = 1000*1000, MinSleep = MSEC, SleeperPoll = 2000*MSEC } ;
int debug;
Vcpu *vcpu[MAXVCPU];
int nvcpu;
Vcpu *vcur;
QLock devl;
typedef struct VmxNotif VmxNotif;
struct VmxNotif {
	void (*f)(void *);
	void *arg;
};

int mainstacksize = 65536;

void *
emalloc(ulong sz)
{
	void *v;
	
	v = malloc(sz);
	if(v == nil)
		sysfatal("malloc: %r");
	memset(v, 0, sz);
	setmalloctag(v, getcallerpc(&sz));
	return v;
}

void
vmerror(char *fmt, ...)
{
	Fmt f;
	char buf[256];
	va_list arg;
	
	fmtfdinit(&f, 2, buf, sizeof buf);
	va_start(arg, fmt);
	fmtvprint(&f, fmt, arg);
	va_end(arg);
	fmtprint(&f, "\n");
	fmtfdflush(&f);
}

int
ctl(char *fmt, ...)
{
	va_list va;
	int rc;

	va_start(va, fmt);
	rc = vfprint(vcur->ctlfd, fmt, va);
	va_end(va);
	return rc;
}

void
modregion(Region *r)
{
	if(r->segname == nil){
		if(fprint(vcpu[0]->mapfd, "--- wb %#ullx %#ullx\n", (uvlong)r->start, (uvlong)r->end) < 0)
			vmerror("updating memory map: %r");
	}else
		if(fprint(vcpu[0]->mapfd, "%c%c%c wb %#ullx %#ullx %s %#ullx\n",
			(r->type & REGR) != 0 ? 'r' : '-',
			(r->type & REGW) != 0 ? 'w' : '-',
			(r->type & REGX) != 0 ? 'x' : '-',
			(uvlong)r->start, (uvlong)r->end, r->segname, (uvlong)r->segoff) < 0)
			vmerror("updating memory map: %r");
}

static Vcpu *
openvcpu(char *name, int isclone)
{
	static char buf[128];
	Vcpu *v;
	int i, rc;

	for(i = 0; i < MAXVCPU; i++)
		if(vcpu[i] == nil)
			break;
	if(i == MAXVCPU)
		sysfatal("too many vcpus");
	v = emalloc(sizeof(Vcpu));
	v->no = i;
	v->state = VMRUNNING;
	if(isclone){
		v->ctlfd = open("#X/clone", ORDWR|ORCLOSE);
		if(v->ctlfd < 0) sysfatal("open: %r");
		rc = read(v->ctlfd, name, 127);
		if(rc < 0) sysfatal("read: %r");
		name[rc] = 0;
	}
	snprint(v->name, sizeof(v->name), "%s", name);
	if(!isclone){
		snprint(buf, sizeof(buf), "#X/%s/ctl", name);
		v->ctlfd = open(buf, ORDWR|ORCLOSE);
		if(v->ctlfd < 0) sysfatal("open: %r");
	}
	snprint(buf, sizeof(buf), "#X/%s/regs", name);
	v->regsfd = open(buf, ORDWR);
	if(v->regsfd < 0) sysfatal("open: %r");
	snprint(buf, sizeof(buf), "#X/%s/wait", name);
	v->waitfd = open(buf, OREAD);
	if(v->waitfd < 0) sysfatal("open: %r");
	if(i == 0){
		snprint(buf, sizeof(buf), "#X/%s/map", name);
		v->mapfd = open(buf, OWRITE|OTRUNC);
		if(v->mapfd < 0) sysfatal("open: %r");
	}
	vcpu[i] = v;
	if(i >= nvcpu)
		nvcpu = i + 1;
	return v;
}

static void
vmxsetup(void)
{
	static char name[128];

	openvcpu(name, 1);
	if(segname == nil){
		segname = smprint("vm.%s", name);
		segrclose = ORCLOSE;
	}
}

static void
spawnvcpus(int n)
{
	Dir *d;
	char buf[64];
	int dfd, nd, i, j, k, got, have[MAXVCPU];

	for(k = 1; k < n; k++){
		vcur = vcpu[0];
		if(ctl("spawn") < 0)
			sysfatal("spawn: %r");
		dfd = open("#X", OREAD);
		if(dfd < 0) sysfatal("open #X: %r");
		d = nil;
		nd = dirreadall(dfd, &d);
		close(dfd);
		if(nd < 0) sysfatal("dirreadall: %r");
		memset(have, 0, sizeof(have));
		for(i = 0; i < nd; i++)
			if(strcmp(d[i].name, "clone") != 0){
				j = atoi(d[i].name);
				if(j >= 0 && j < MAXVCPU)
					have[j] = 1;
			}
		free(d);
		got = -1;
		for(j = 0; j < MAXVCPU; j++)
			if(have[j] && vcpu[j] == nil){
				got = j;
				break;
			}
		if(got < 0)
			sysfatal("spawn: no new vcpu slot");
		snprint(buf, sizeof(buf), "%d", got);
		openvcpu(buf, 0);
	}
}

static int
rclookup(char *n)
{
	int i;

	for(i = 0; i < RCENT; i++)
		if(vcur->rcname[i] != nil && strcmp(n, vcur->rcname[i]) == 0)
			return i;
	return -1;
}

static void
rcload(void)
{
	char *p, *q, *f[2];
	int nf;
	int i, rc;

	rcflush(0);
	rc = pread(vcur->regsfd, vcur->rcbuf, sizeof(vcur->rcbuf) - 1, 0);
	if(rc < 0) sysfatal("rcload: pread: %r");
	vcur->rcbuf[rc] = 0;
	p = vcur->rcbuf;
	for(i = 0; i < RCENT; i++){
		q = strchr(p, '\n');
		if(q == nil) break;
		*q = 0;
		nf = tokenize(p, f, nelem(f));
		p = q + 1;
		if(nf < 2) break;
		vcur->rcname[i] = f[0];
		vcur->rcval[i] = strtoull(f[1], nil, 0);
		vcur->rcvalid[i>>6] |= 1ULL<<(i&63);
	}
	for(; i < RCENT; i++){
		vcur->rcname[i] = nil;
		vcur->rcvalid[i>>6] &= ~(1ULL<<(i&63));
	}
}

uvlong
rget(char *reg)
{
	int i;

	i = rclookup(reg);
	if(i < 0 || (vcur->rcvalid[i>>6]>>i&1) == 0){
		rcload();
		i = rclookup(reg);
		if(i < 0) sysfatal("unknown register %s", reg);
	}
	return vcur->rcval[i];
}

char *
rcflush(int togo)
{
	int i, j;
	static char buf[4096];
	char *p, *e;
	uvlong v;

	p = buf;
	e = buf + sizeof(buf);
	*p = 0;
	for(i = 0; i < (RCENT+63)/64; i++){
		if(v = vcur->rcdirty[i], v != 0){
			for(j = 0; j < 64; j++)
				if((v>>j & 1) != 0)
					p = seprint(p, e, "%s%c%#ullx%c", vcur->rcname[i*64+j], togo?'=':' ', vcur->rcval[i*64+j], togo?';':'\n');
			vcur->rcdirty[i] = 0;
		}
		vcur->rcvalid[i] = 0;
	}
	if(!togo && p != buf && write(vcur->regsfd, buf, p - buf) < p - buf)
		sysfatal("rcflush: write: %r");
	return p != buf ? buf : nil;
}

void
rpoke(char *reg, uvlong val, int clean)
{
	int i;

	i = rclookup(reg);
	if(i >= 0){
		if((vcur->rcvalid[i>>6]>>(i&63)&1) != 0 && vcur->rcval[i] == val) return;
		goto goti;
	}
	for(i = 0; i < RCENT; i++)
		if(vcur->rcname[i] == nil){
			vcur->rcname[i] = reg;
			break;
		}
	assert(i < RCENT);
goti:
	vcur->rcval[i] = val;
	vcur->rcvalid[i>>6] |= 1ULL<<(i&63);
	if(!clean)
		vcur->rcdirty[i>>6] |= 1ULL<<(i&63);
}

uvlong
rgetsz(char *reg, int sz)
{
	switch(sz){
	case 1: return (u8int)rget(reg);
	case 2: return (u16int)rget(reg);
	case 4: return (u32int)rget(reg);
	case 8: return rget(reg);
	default:
		vmerror("invalid size operand for rgetsz");
		assert(0);
		return 0;
	}
}

void
rsetsz(char *reg, uvlong val, int sz)
{
	switch(sz){
	case 1: rset(reg, (u8int)val | rget(reg) & ~0xffULL); break;
	case 2: rset(reg, (u16int)val | rget(reg) & ~0xffffULL); break;
	case 4: rset(reg, (u32int)val); break;
	case 8: rset(reg, val); break;
	default:
		vmerror("invalid size operand for rsetsz");
		assert(0);
	}
}

Region *
mkregion(u64int pa, u64int end, int type)
{
	Region *r, *s, **rp;

	r = emalloc(sizeof(Region));
	if(end < pa) sysfatal("end of region %p before start of region %#p", (void*)end, (void*)pa);
	if((pa & BY2PG-1) != 0 || (end & BY2PG-1) != 0) sysfatal("address %#p not page aligned", (void*)pa);
	r->start = pa;
	r->end = end;
	r->type = type;
	for(s = mmap; s != nil; s = s->next)
		if(!(pa < s->start && end < s->end || pa >= s->start && pa >= s->end))
			sysfatal("region %#p-%#p overlaps region %#p-%#p", (void*)pa, (void*)end, (void*)s->start, (void*)s->end);
	for(rp = &mmap; (*rp) != nil && (*rp)->start < end; rp = &(*rp)->next)
		;
	r->next = *rp;
	*rp = r;
	return r;
}

Region *
regptr(u64int addr)
{
	Region *r;

	for(r = mmap; r != nil; r = r->next)
		if(addr >= r->start && addr < r->end)
			return r;
	return nil;
}

void *
gptr(u64int addr, u64int len)
{
	Region *r;

	if(addr + len < addr)
		return nil;
	for(r = mmap; r != nil; r = r->next)
		if(addr >= r->start && addr < r->end){
			if(addr + len > r->end)
				return nil;
			return (uchar *) r->v + (addr - r->start);
		}
	return nil;
}

uintptr
gpa(void *v)
{
	Region *r;

	for(r = mmap; r != nil; r = r->next)
		if(v >= r->v && v < r->ve)
			return (uchar *) v - (uchar *) r->v + r->start;
	return -1;
}

uintptr
gavail(void *v)
{
	Region *r;
	
	for(r = mmap; r != nil; r = r->next)
		if(v >= r->v && v < r->ve)
			return (uchar *) r->ve - (uchar *) v;
	return 0;
}

void *
gend(void *v)
{
	return (u8int *) v + gavail(v);
}

static void
mksegment(char *sn)
{
	uintptr sz;
	int fd;
	Region *r;
	char buf[256];
	u8int *gmem, *p;

	sz = BY2PG; /* temporary page */
	sz += 256*1024; /* vga */
	for(r = mmap; r != nil; r = r->next){
		if((r->type & REGALLOC) == 0)
			continue;
		r->segname = sn;
		if(sz + (r->end - r->start) < sz)
			sysfatal("out of address space");
		sz += r->end - r->start;
	}
	gmem = segattach(0, sn, nil, sz);
	if(gmem == (void*)-1){
		snprint(buf, sizeof(buf), "#g/%s", sn);
		fd = create(buf, OREAD|segrclose, DMDIR | 0777);
		if(fd < 0) sysfatal("create: %r");
		snprint(buf, sizeof(buf), "#g/%s/ctl", sn);
		fd = open(buf, OWRITE|OTRUNC);
		if(fd < 0) sysfatal("open: %r");
		snprint(buf, sizeof(buf), "va %#ullx %#ullx sticky", 0x10000000ULL, (uvlong)sz);
		if(write(fd, buf, strlen(buf)) < 0) sysfatal("write: %r");
		close(fd);
		gmem = segattach(0, sn, nil, sz);
		if(gmem == (void*)-1) sysfatal("segattach: %r");
	}else{
		memset(gmem, 0, sz > 1<<24 ? 1<<24 : sz);
	}
	p = gmem;
	for(r = mmap; r != nil; r = r->next){
		if(r->segname == nil) continue;
		r->segoff = p - gmem;
		r->v = p;
		p += r->end - r->start;
		r->ve = p;
	}
	/* vga */
	r = regptr(0xa0000);
	r->segoff = p - gmem;
	r->v = p;
	p += 256*1024;
	r->ve = p;

	for(r = mmap; r != nil; r = r->next)
		modregion(r);

}

void
postexc(char *name, vlong code)
{
	if(code >= 0){
		if(ctl("exc %s,%#ux", name, (u32int)code) < 0)
			sysfatal("ctl(postexc): %r");
	}else
		if(ctl("exc %s", name) < 0)
			sysfatal("ctl(postexc): %r");
}

void
launch(Vcpu *v)
{
	char *s;

	vcur = v;
	s = rcflush(1);
	if(ctl("go %s", s == nil ? "" : s) < 0)
		sysfatal("go %s: %r", s == nil ? "" : s);
	v->getexit++;
}

static void
vcpuloop(void *vp)
{
	Vcpu *v = vp;
	char buf[512];
	char *p;
	int rc;

	threadsetname("vcpu%d", v->no);
	if(v->no == 0){
		qlock(&devl);
		launch(v);
		qunlock(&devl);
	}
	for(;;){
		rc = read(v->waitfd, buf, sizeof(buf) - 1);
		if(rc < 0)
			sysfatal("vcpu%d: read wait: %r", v->no);
		buf[rc] = 0;
		p = strchr(buf, '\n');
		if(p != nil) *p = 0;
		qlock(&devl);
		vcur = v;
		v->getexit--;
		processexit(buf);
		rcflush(0);
		if(v->getexit == 0 && v->state == VMRUNNING)
			launch(v);
		qunlock(&devl);
	}
}

vlong timerevent = -1;
Lock timerlock;
int timerid;

static void
sleeperproc(void *)
{
	vlong then, now, dt, adj;

	timerid = threadid();
	timerevent = nanosec() + SleeperPoll;
	unlock(&timerlock);
	threadsetname("sleeper");
	adj = 0;
	for(;;){
		lock(&timerlock);
		then = timerevent;
		now = nanosec();
		if(then <= now) timerevent = now + SleeperPoll;
		unlock(&timerlock);
		if(then > now){
			dt = then - now;
			if(dt+adj >= MinSleep){
				sleep((dt + adj) / MSEC);
				continue;
			}
			adj = dt;
		}

		sendul(sleepch, 0);
	}
}

static void
runloop(void)
{
	ulong ul;
	VmxNotif notif;

	lock(&timerlock);
	proccreate(sleeperproc, nil, 4096);
	for(;;){
		enum {
			SLEEP,
			NOTIF,
		};
		Alt a[] = {
			[SLEEP] {sleepch, &ul, CHANRCV},
			[NOTIF] {notifch, &notif, CHANRCV},
			{nil, nil, CHANEND}
		};
		switch(alt(a)){
		case SLEEP:
			qlock(&devl);
			vcur = vcpu[0];
			pitadvance();
			rtcadvance();
			qunlock(&devl);
			break;
		case NOTIF:
			qlock(&devl);
			vcur = vcpu[0];
			notif.f(notif.arg);
			qunlock(&devl);
			break;
		}
	}
}

void
sendnotif(void (*f)(void *), void *arg)
{
	VmxNotif notif = {f, arg};

	send(notifch, &notif);
}

extern void vgainit(int);
extern void pciinit(void);
extern void pcibusmap(void);
extern void cpuidinit(void);
extern void vgafbparse(char *);
extern void init9p(char *);
extern int mkviosnd(char *);

int cmdlinen;
char **cmdlinev;
int bootmodn;
char **bootmod;

static uvlong
siparse(char *s)
{
	uvlong l;
	char *p;
	
	l = strtoull(s, &p, 0);
	switch(*p){
	case 'k': case 'K': p++; l *= 1<<10; break;
	case 'm': case 'M': p++; l *= 1<<20; break;
	case 'g': case 'G': p++; l *= 1<<30; break;
	}
	if(*p != 0) sysfatal("invalid argument: %s", s);
	return l;
}

static void
setiodebug(char *s)
{
	char *p;
	int n, m, neg;
	extern u32int iodebug[32];
	
	do{
		if(neg = *s == '!')
			s++;
		n = strtoul(s, &p, 0);
		if(s == p)
no:			sysfatal("invalid iodebug argument (error at %#q)", s);
		if(n >= sizeof(iodebug)*8)
range:			sysfatal("out of iodebug range (0-%#ux)", sizeof(iodebug)*8-1);
		s = p + 1;
		if(*p == '-'){
			m = strtoul(s, &p, 0);
			if(m >= sizeof(iodebug)*8)
				goto range;
			if(s == p || m < n) goto no;
			s = p + 1;
		}else
			m = n;
		for(; n <= m; n++)
			if(neg)
				iodebug[n>>5] &= ~(1<<(n&31));
			else
				iodebug[n>>5] |= 1<<(n&31);
	}while(*p == ',');
	if(*p != 0) goto no;
}

static void
usage(void)
{
	char *blanks, *p;
	
	blanks = strdup(argv0);
	for(p = blanks; *p != 0; p++)
		*p = ' ';
	fprint(2, "usage: %s [ -M mem ] [ -N vcpus ] [ -c com1rd[,com1wr] ] [ -C com2rd[,com2r] ] [ -n nic ]\n", argv0);
	fprint(2, "       %s [ -d blockfile ] [ -r rootdir ] [ -a ] [ -m module ] [ -v|-w vga ] [ -9 srv ] kernel [ args ... ]\n", blanks);
	threadexitsall("usage");
}

void (*kconfig)(void);

void
threadmain(int argc, char **argv)
{
	static int (*edev[16])(char *);
	static char *edevt[nelem(edev)];
	static char *edevaux[nelem(edev)];
	static int edevn;
	static uvlong gmemsz = 64*1024*1024;
	static char *srvname;
	static int ncpu = 1;
	extern uintptr fbsz, fbaddr;
	int newwin = 0;
	int i;

	quotefmtinstall();
	cpuidinit();
	sleepch = chancreate(sizeof(ulong), 32);
	notifch = chancreate(sizeof(VmxNotif), 64);

	ARGBEGIN {
	case 'm':
		bootmod = realloc(bootmod, (bootmodn + 1) * sizeof(char *));
		bootmod[bootmodn++] = strdup(EARGF(usage()));
		break;
	case 's':
		segname = strdup(EARGF(usage()));
		segrclose = 0;
		break;
	case 'c':
		uartinit(0, EARGF(usage()));
		break;
	case 'C':
		uartinit(1, EARGF(usage()));
		break;
	case 'n':
		assert(edevn < nelem(edev));
		edev[edevn] = mkvionet;
		edevt[edevn] = "virtio network";
		edevaux[edevn++] = strdup(EARGF(usage()));
		break;
	case 'd':
		assert(edevn < nelem(edev));
		edevaux[edevn] = strdup(EARGF(usage()));
		if(strncmp(edevaux[edevn], "ide:", 4) == 0){
			edevaux[edevn] += 4;
			edev[edevn] = mkideblk;
			edevt[edevn] = "ide block";
		}else{
			edev[edevn] = mkvioblk;
			edevt[edevn] = "virtio block";
		}
		edevn++;
		break;
	case 'r':
		assert(edevn < nelem(edev));
		edev[edevn] = mkvio9p;
		edevt[edevn] = "virtio 9p";
		edevaux[edevn++] = strdup(EARGF(usage()));
		break;
	case 'a':
		assert(edevn < nelem(edev));
		edev[edevn] = mkviosnd;
		edevt[edevn] = "virtio sound";
		edevaux[edevn++] = nil;
		break;
	case 'D':
		debug++;
		break;
	case 'M':
		gmemsz = siparse(EARGF(usage()));
		if(gmemsz != (uintptr) gmemsz) sysfatal("too much memory for address space");
		break;
	case 'N':
		ncpu = atoi(EARGF(usage()));
		if(ncpu < 1 || ncpu > MAXVCPU) usage();
		break;
	case 'w':
		newwin = 1;
	case 'v':
		vgafbparse(EARGF(usage()));
		break;
	case '9':
		if(srvname != nil) usage();
		srvname = EARGF(usage());
		break;
	case L'ι':
		setiodebug(EARGF(usage()));
		break;
	default:
		usage();
	} ARGEND;
	if(argc < 1) usage();
	cmdlinen = argc - 1;
	cmdlinev = argv + 1;
	
	if(gmemsz < 1<<20) sysfatal("640 KB of RAM is not enough for everyone");
	mkregion(0, 0xa0000, REGALLOC|REGFREE|REGRWX);
	mkregion(0xa0000, 0xc0000, REGALLOC|REGRWX);
	mkregion(0xc0000, 0x100000, REGALLOC|REGRES|REGRWX);
	if(fbsz != 0 && fbaddr < gmemsz){
		mkregion(0x100000, fbaddr, REGALLOC|REGFREE|REGRWX);
		mkregion(fbaddr + fbsz, gmemsz, REGALLOC|REGFREE|REGRWX);
	}else
		mkregion(0x100000, gmemsz, REGALLOC|REGFREE|REGRWX);
	if(fbsz != 0){
		if(fbaddr < 1<<20) sysfatal("framebuffer must not be within first 1 MB");
		if(fbaddr != (u32int) fbaddr || (u32int)(fbaddr+fbsz) < fbaddr) sysfatal("framebuffer must be within first 4 GB");
		mkregion(fbaddr, fbaddr+fbsz, REGALLOC|REGRWX);
	}
	vmxsetup();
	mksegment(segname);
	reapicinit();
	ioapicinit();
	loadkernel(argv[0]);
	pciinit();

	vgainit(newwin);
	for(i = 0; i < edevn; i++)
		if(edev[i](edevaux[i]) < 0)
			sysfatal("%s: %r", edevt[i]);

	pcibusmap();
	
	if(srvname != nil) init9p(srvname);
	if(kconfig != nil) kconfig();
	if(ncpu > 1)
		spawnvcpus(ncpu);
	for(i = 0; i < nvcpu; i++)
		proccreate(vcpuloop, vcpu[i], 16384);
	vcur = vcpu[0];
	runloop();
	exits(nil);
}

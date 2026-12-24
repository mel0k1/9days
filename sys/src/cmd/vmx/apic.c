#include <u.h>
#include <libc.h>
#include <thread.h>
#include "dat.h"
#include "fns.h"

enum {
	NAPIC = 8,
	APICBASE = 0xfee00000,

	LVTMASK = 1<<16,
	LVTPERIODIC = 1<<17,
	LVTVEC = 0xff,

	RID = 0x020, RVER = 0x030, RTPR = 0x080, REOI = 0x0b0, RLDR = 0x0d0,
	RDFR = 0x0e0, RSPIV = 0x0f0, RISR = 0x100, RTMR = 0x180, RIRR = 0x200,
	RESE = 0x280, RCMCI = 0x2f0, RICRLO = 0x300, RICRHI = 0x310, RTIMERLVT = 0x320,
	RTHERMLVT = 0x330, RPERFLVT = 0x340, RLINT0 = 0x350, RLINT1 = 0x360,
	RERROR = 0x370, RICRT = 0x380, RCCR = 0x390, RDIV = 0x3e0,
};

typedef struct ReApic ReApic;

struct ReApic {
	QLock;
	u32int id, tpr, ldr, dfr, spiv, esr;
	u32int isr[8], tmr[8], irr[8];
	u32int lvt[7];
	u32int icrhi, dcr, icrt, tick;
	u64int base;
	u8int x2;
	int serv;
	Region *r;
};

static ReApic apic[NAPIC];

static int
apiclvtidx(u32int o)
{
	switch(o){
	case RCMCI: return 0;
	case RTIMERLVT: return 1;
	case RTHERMLVT: return 2;
	case RPERFLVT: return 3;
	case RLINT0: return 4;
	case RLINT1: return 5;
	case RERROR: return 6;
	}
	return -1;
}

static void
apicack(ReApic *a, int vec)
{
	int i, m;

	if(vec < 0 || vec > 255)
		return;
	qlock(a);
	if(a->serv == vec)
		a->serv = -1;
	a->isr[vec >> 5] &= ~(1 << (vec & 31));
	i = (vec >> 5) - 2;
	m = 1 << (vec & 31);
	if(vec >= 16 && vec < 256 && i >= 0 && i < 8)
		a->irr[i] &= ~m;
	qunlock(a);
}

void
reapicirqack(int vec)
{
	apicack(&apic[vcur->no], vec);
}

static u32int
apicr(ReApic *a, u32int o)
{
	int i;

	switch(o){
	case RID: return a->id << 24;
	case RVER: return 0x00150014;
	case RTPR: return a->tpr;
	case RLDR: return a->ldr;
	case RDFR: return a->dfr;
	case RSPIV: return a->spiv;
	case RESE: return a->esr;
	case RICRLO: return a->serv >= 0 ? 1<<12 : 0;
	case RICRHI: return a->icrhi;
	case RICRT: return a->icrt;
	case RCCR: return a->tick;
	case RDIV: return a->dcr;
	}
	if(o >= RISR && o < RISR + 8*16) return a->isr[(o - RISR) >> 4];
	if(o >= RTMR && o < RTMR + 8*16) return a->tmr[(o - RTMR) >> 4];
	if(o >= RIRR && o < RIRR + 8*16) return a->irr[(o - RIRR) >> 4];
	i = apiclvtidx(o);
	if(i >= 0) return a->lvt[i];
	return 0;
}

static void
apicw(ReApic *a, u32int o, u32int v)
{
	int i;

	switch(o){
	case RID: a->id = v >> 24; break;
	case RTPR: a->tpr = v & 0xff; break;
		case REOI: apicack(a, a->serv); break;
	case RLDR: a->ldr = v; break;
	case RDFR: a->dfr = v; break;
	case RSPIV: a->spiv = v & 0x1ff; break;
	case RICRLO: break;
	case RICRHI: a->icrhi = v; break;
	case RICRT: a->icrt = v; a->tick = v; break;
	case RDIV: a->dcr = v & 0xb; break;
	default:
		i = apiclvtidx(o);
		if(i >= 0)
			a->lvt[i] = v & 0x1ffff;
		break;
	}
}

static int
apicmmio(uintptr pa, void *val, int sz, int iswrite)
{
	ReApic *a;
	u32int o, v;

	a = &apic[vcur->no];
	if(a->x2)
		return 0;
	o = pa - a->base & ~3;
	if(iswrite){
		switch(sz){
		case 4:
			apicw(a, o, GET32(val, 0));
			if(o == RICRLO)
				apicicrw(GET32(val, 0), a->icrhi);
			break;
		case 8:
			apicw(a, o, GET32(val, 0));
			apicw(a, o + 16, GET32(val, 4));
			break;
		}
		return 0;
	}
	v = apicr(a, o);
	switch(sz){
	case 1: PUT8(val, 0, v); break;
	case 2: PUT16(val, 0, v); break;
	case 4: PUT32(val, 0, v); break;
	case 8:
		PUT32(val, 0, v);
		PUT32(val, 4, apicr(a, o + 16));
		break;
	}
	return 0;
}

uvlong
reapicmsr(int rd, u32int cx, uvlong val)
{
	ReApic *a;
	u32int o;
	u64int base;

	a = &apic[vcur->no];
	if(cx == 0x1b){
		if(rd)
			return a->base | (a->x2 ? 1<<10 : 0) | 1<<11;
		base = val & ~0xfffull;
		a->x2 = (val >> 10 & 1) != 0;
		if(a->x2)
			a->base = 0;
		else if(a == apic && base != 0 && base != a->base && a->r != nil){
			a->base = base;
			a->r->start = base;
			a->r->end = base + 0x1000;
		}
		return 0;
	}
	if(cx < 0x800 || cx > 0x8ff)
		return 0;
	o = (cx - 0x800) << 4;
	if(rd)
		return apicr(a, o);
	apicw(a, o, (u32int)val);
	if(cx == 0x830)
		apicicrw((u32int)val, val >> 32);
	return 0;
}

void
apicicrw(u32int lo, u32int hi)
{
	if(ctl("ipi %#ux %#ux", lo, hi) < 0)
		vmerror("ipi ctl write: %r");
}

void
reapicinit(void)
{
	ReApic *a;
	int i;

	for(i = 0, a = apic; a < apic + NAPIC; a++, i++){
		a->id = i;
		a->serv = -1;
		a->base = APICBASE;
	}
	apic[0].r = mkregion(APICBASE, APICBASE + 0x1000, REGRES|REGRWX);
	apic[0].r->mmio = apicmmio;
}

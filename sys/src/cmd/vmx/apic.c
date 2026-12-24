/* local APIC emulation: the MMIO page (default 0xfee00000, relocatable via
 * MSR 0x1b) plus the x2APIC MSR range 0x800-0x8ff.  One APIC per vcpu; only
 * vcpu 0 exists until the multi-vcpu run-loop lands, but the IPI router
 * already addresses APICs by id.  Interrupts inject through the same kernel
 * ctl("irq") path as the i8259, with the vector coming back on "*ack" for
 * the EOI. */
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
	u32int lvt[7];	/* cmci, timer, thermal, perf, lint0, lint1, error */
	u32int icrhi, dcr, icrt, tick;
	u64int base;
	u8int x2;
	int serv;	/* vector injected into the vcpu, -1 = none */
	Region *r;
};

static ReApic apic[NAPIC];
static u32int divtab[] = {2, 4, 8, 16, 32, 64, 128, 1};

/* move the highest-priority deliverable IRR vector into ISR and inject it */
static void
apickick(ReApic *a)
{
	int v, i, m;

	if(a->serv >= 0 || (a->spiv & 1<<8) == 0)
		return;
	for(v = 255; v >= 16; v--){
		i = v >> 5;
		m = 1 << (v & 31);
		if((a->irr[i] & m) == 0 || (a->isr[i] & m) != 0)
			continue;
		if(v <= (a->tpr & 0xff))
			break;	/* masked by task priority */
		a->irr[i] &= ~m;
		a->isr[i] |= m;
		a->serv = v;
		ctl("irq %d", v);
		return;
	}
}

void
reapicirqack(int vec)
{
	ReApic *a;

	a = &apic[0];
	qlock(a);
	if(vec < 0 || vec > 255 || a->serv != vec){
		qunlock(a);
		return;
	}
	a->isr[vec >> 5] &= ~(1 << (vec & 31));
	a->serv = -1;
	apickick(a);
	qunlock(a);
}

static void
apicdeliver(ReApic *a, int vec)
{
	if(vec < 16)
		return;
	qlock(a);
	a->irr[vec >> 5] |= 1 << (vec & 31);
	apickick(a);
	qunlock(a);
}

static void
apicicrw(ReApic *a, u32int lo, u32int hi)
{
	ReApic *t;
	int dt, sh;

	dt = lo >> 8 & 7;
	sh = lo >> 18 & 3;
	switch(dt){
	case 0: /* fixed */
	case 1: /* lowest priority */
		break;
	default:
		/* SMI/NMI/INIT/startup/extINT: startup is needed for the
		 * multi-vcpu bringup; route it once vcpus exist */
		vmerror("apic: IPI delivery mode %d ignored", dt);
		return;
	}
	switch(sh){
	case 2: /* self */
		apicdeliver(a, lo & 0xff);
		return;
	case 3: /* all incl. self */
		for(t = apic; t < apic + NAPIC; t++)
			if((t->spiv & 1<<8) != 0)
				apicdeliver(t, lo & 0xff);
		return;
	case 1: /* all excl. self */
		for(t = apic; t < apic + NAPIC; t++)
			if(t != a && (t->spiv & 1<<8) != 0)
				apicdeliver(t, lo & 0xff);
		return;
	}
	/* physical destination */
	for(t = apic; t < apic + NAPIC; t++)
		if((t->spiv & 1<<8) != 0 && t->id == hi >> 24)
			apicdeliver(t, lo & 0xff);
}

static u32int
apiclvtidx(u32int o)
{
	if(o == RCMCI) return 0;
	if(o >= RTIMERLVT && o <= RERROR)
		return 1 + ((o - RTIMERLVT) >> 4);
	return -1;
}

static u32int
apicr(ReApic *a, u32int o)
{
	int i;

	switch(o){
	case RID: return a->id << 24;
	case RVER: return 0x00150014;	/* version 0x14, max LVT index 5 */
	case RTPR: return a->tpr;
	case RLDR: return a->ldr;
	case RDFR: return a->dfr;
	case RSPIV: return a->spiv;
	case RESE: return a->esr;
	case RICRLO: return a->serv >= 0 ? 1<<12 : 0;	/* delivery status */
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
	case REOI: reapicirqack(a->serv); break;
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

	a = &apic[0];
	if(a->x2)
		return 0;	/* MMIO page inaccessible in x2APIC mode */
	o = pa - a->base & ~3;
	if(iswrite){
		switch(sz){
		case 4:
			apicw(a, o, GET32(val, 0));
			if(o == RICRLO)
				apicicrw(a, GET32(val, 0), a->icrhi);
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

	a = &apic[0];
	if(cx == 0x1b){ /* IA32_APIC_BASE */
		if(rd)
			return a->base | (a->x2 ? 1<<10 : 0) | 1<<11;
		base = val & ~0xfffull;
		a->x2 = (val >> 10 & 1) != 0;
		if(a->x2)
			a->base = 0;	/* MMIO page goes inaccessible */
		else if(base != 0 && base != a->base && a->r != nil){
			/* relocating the page: adjust the region in place */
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
	if(cx == 0x830) /* x2APIC ICR is one 64-bit register */
		apicicrw(a, (u32int)val, val >> 32);
	return 0;
}

static void
apictimer(void *)
{
	ReApic *a;
	int d;

	for(;;){
		sleep(1);
		for(a = apic; a < apic + NAPIC; a++){
			if((a->spiv & 1<<8) == 0 || (a->lvt[1] & LVTMASK) != 0 || a->icrt == 0)
				continue;
			d = divtab[a->dcr >= 8 ? a->dcr - 4 : a->dcr];
			a->tick -= d;	/* 1 tick per ms at divide granularity */
			if(a->tick <= 0){
				apicdeliver(a, a->lvt[1] & LVTVEC);
				if((a->lvt[1] & LVTPERIODIC) != 0)
					a->tick = a->icrt;
				else
					a->tick = 0;
			}
		}
	}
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
	proccreate(apictimer, nil, 16384);
}

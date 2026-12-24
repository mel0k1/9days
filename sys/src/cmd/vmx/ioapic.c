#include <u.h>
#include <libc.h>
#include "dat.h"
#include "fns.h"

enum {
	IOAPICBASE = 0xfec00000,
	NRTE = 24,
};

typedef struct Uioapic Uioapic;
struct Uioapic {
	u32int id, sel;
	u64int rte[NRTE];
};

static Uioapic uio;

static int
rtedeliverable(u64int rte)
{
	if((rte >> 16 & 1) != 0)
		return 0;
	if((rte >> 8 & 7) > 1)
		return 0;
	if((rte & 0xff) == 0)
		return 0;
	return 1;
}

int
ioapicowns(int pin)
{
	if(pin < 0 || pin >= NRTE)
		return 0;
	return rtedeliverable(uio.rte[pin]);
}

static void
ioapicw(int reg, u32int v)
{
	int j;

	switch(reg){
	case 0:
		uio.sel = v & 0xff;
		break;
	case 1:
		uio.id = v >> 24;
		break;
	case 0x10:
		j = (uio.sel - 0x10) >> 1;
		if(j >= 0 && j < NRTE){
			if((uio.sel & 1) == 0)
				uio.rte[j] = uio.rte[j] & 0xffffffff00000000ULL | v;
			else
				uio.rte[j] = uio.rte[j] & 0xffffffffULL | (u64int)v << 32;
		}
		break;
	}
	if(ctl("ioapic w %#ux %#ux", reg, v) < 0)
		vmerror("ioapic ctl write: %r");
}

static u32int
ioapicrd(int reg)
{
	int j;

	switch(reg){
	case 0: return uio.sel;
	case 1: return uio.id << 24;
	case 2: return 0x00170011;
	case 3: return uio.id << 24;
	case 0x10:
		j = (uio.sel - 0x10) >> 1;
		if(j < 0 || j >= NRTE)
			return 0;
		return (uio.sel & 1) != 0 ? uio.rte[j] >> 32 : uio.rte[j];
	}
	return 0;
}

static int
ioapicmmio(uintptr pa, void *val, int sz, int iswrite)
{
	u32int o, v;

	o = pa - IOAPICBASE;
	if(sz != 4 || (o & 3) != 0)
		return 0;
	if(iswrite){
		v = GET32(val, 0);
		switch(o){
		case 0x00:
			ioapicw(0, v);
			break;
		case 0x10:
			ioapicw(0x10, v);
			break;
		}
		return 0;
	}
	v = ioapicrd(o == 0x00 ? 0 : 0x10);
	PUT32(val, 0, v);
	return 0;
}

void
ioapicline(int n, int s)
{
	if(n < 0 || n >= NRTE)
		return;
	ctl("ioapic pin %d %d", n, s != 0);
}

void
ioapicinit(void)
{
	Region *r;

	r = mkregion(IOAPICBASE, IOAPICBASE + 0x1000, REGRES|REGRWX);
	r->mmio = ioapicmmio;
}

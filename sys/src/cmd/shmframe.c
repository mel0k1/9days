#include <u.h>
#include <libc.h>

typedef struct FBHdr FBHdr;
struct FBHdr {
	u32int magic;
	u32int version;
	u32int flags;
	u32int format;
	u32int w;
	u32int h;
	u32int stride;
	u32int fboff;
	u32int seq;
	u32int ack;
	u32int rsv[6];
};

enum {
	FBMAGIC = 0x46534439,
	FBVERSION = 1,
	FBACTIVE = 1,
	FBFMTXRGB32 = 0,
	FBHDRSZ = 64,
	FBOFF = 4096,
};

static u32int pal[8] = {
	0x00fcfcfc, 0x00fc5454, 0x0054fc54, 0x005454fc,
	0x00fcfc54, 0x00fc54fc, 0x0054fcfc, 0x00545454,
};

static void
usage(void)
{
	fprint(2, "usage: shmframe [-w w] [-h h] segname offset\n");
	exits("usage");
}

static uvlong
segsize(char *seg)
{
	char buf[128], *f[4];
	int fd, n;

	snprint(buf, sizeof(buf), "#g/%s/ctl", seg);
	fd = open(buf, OREAD);
	if(fd < 0)
		sysfatal("open %s: %r", buf);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if(n <= 0)
		sysfatal("read ctl: %r");
	buf[n] = 0;
	if(tokenize(buf, f, nelem(f)) < 3)
		sysfatal("bad ctl message");
	return strtoull(f[2], nil, 0);
}

static void
frame(u32int *p, u32int w, u32int h, u32int t)
{
	u32int x, y, v, bx, by;

	bx = t*4 % (w-64);
	by = t*2 % (h-64);
	for(y = 0; y < h; y++)
		for(x = 0; x < w; x++){
			v = pal[(x/64 ^ y/64 ^ t) & 7];
			if(x >= bx && x < bx+64 && y >= by && y < by+64)
				v = 0;
			p[y*w + x] = v;
		}
}

void
main(int argc, char **argv)
{
	uchar *p;
	FBHdr *hp;
	uvlong off, segsz;
	u32int seq, t;
	int w, h;

	w = 800;
	h = 480;
	ARGBEGIN{
	case 'w':
		w = atoi(EARGF(usage()));
		break;
	case 'h':
		h = atoi(EARGF(usage()));
		break;
	default:
		usage();
	}ARGEND

	if(argc != 2 || w < 64 || w > 16384 || h < 64 || h > 16384)
		usage();
	off = strtoull(argv[1], nil, 0);
	segsz = segsize(argv[0]);
	if(off + FBOFF + (uvlong) w*4*h > segsz)
		sysfatal("frame does not fit segment");

	p = segattach(0, argv[0], nil, 0);
	if(p == (void *) -1)
		sysfatal("segattach: %r");

	hp = (FBHdr *) (p + off);
	memset(hp, 0, FBHDRSZ);
	hp->magic = FBMAGIC;
	hp->version = FBVERSION;
	hp->flags = FBACTIVE;
	hp->format = FBFMTXRGB32;
	hp->w = w;
	hp->h = h;
	hp->stride = w*4;
	hp->fboff = FBOFF;

	seq = 0;
	t = 0;
	for(;;){
		frame((u32int *) (p + off + FBOFF), w, h, t++);
		hp->seq = ++seq;
		sleep(33);
	}
}

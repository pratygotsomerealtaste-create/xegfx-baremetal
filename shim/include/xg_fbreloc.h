/*
 * xg_fbreloc.h -- move the firmware's boot framebuffer out of i915's GuC area in the GGTT.
 *
 * ThinkBook 14+ 155H (8086:7D55): the GOP scans out 3072x1920 (22.5 MiB) at GGTT 0xFE800000, which crosses
 * GUC_GGTT_TOP 0xFEE00000. i915 reserves [0xFEE00000, 4 GiB) for the uC images and maps the GuC binary at its start,
 * and pins rings just below it, so those panel rows show GPU data (WTLIntelGfx issue #13, XeGfx stage 4 -28).
 *
 * The fix here: copy the framebuffer's GGTT entries to a free range far from both ends (the same physical pages, so
 * the CPU side and macOS see no change) and point PLANE_SURF_1_A at it. The write latches at the next vblank; if the
 * live surface does not follow within a few frames, the old surface is put back.
 *
 * Used by XeGfx stage 4 (xg_kext.cpp, before i915 starts); register offsets as in i915 (display 14) and XeGfx's
 * stage 2 probe.
 */
#ifndef XG_FBRELOC_H
#define XG_FBRELOC_H

typedef unsigned long long u64;
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;

#define REG_TRANSCONF_A		0x70008u
#define REG_FRMCOUNT_A		0x70040u
#define REG_PLANE_CTL_1A	0x70180u
#define REG_PLANE_STRIDE_1A	0x70188u
#define REG_PLANE_SIZE_1A	0x70190u
#define REG_PLANE_SURF_1A	0x7019cu
#define REG_PLANE_SURFLIVE_1A	0x701acu
#define REG_CUR_CTL_A		0x70080u
#define REG_CUR_BASE_A		0x70084u
#define PLANE_STRIDE_STEP	0x100u		/* plane n+1's registers sit 0x100 above plane n's (i915 _PLANE(), display 14) */
#define FBR_NPLANES		5		/* universal planes per pipe on display 13 and 14; display 12 has seven */
#define FBR_CUR_PAGES		64		/* a 256x256 ARGB cursor, the largest */
#define REG_GFX_FLSH_CNTL	0x101008u	/* GFX_FLSH_CNTL_GEN6: GGTT TLB flush */
#define GSM_OFFSET		0x800000u	/* GGTT entries live at BAR0 + 8 MiB, 8 bytes each */
#define GUC_GGTT_TOP		0xfee00000u
#define GGTT_SIZE		0x100000000ull
#define FB_MAX_SIZE		0x4000000ull	/* 64 MiB: anything larger is a misread */

/* far from i915's low allocations and from its PIN_HIGH rings just below GUC_GGTT_TOP */
static const u32 fbr_targets[] = { 0x80000000u, 0x40000000u, 0xc0000000u };
#define FBR_NTARGETS	(sizeof(fbr_targets) / sizeof(fbr_targets[0]))


/* fbr_run's mode bits; 0/1 keep their old meaning (dry run / move) */
#define FBR_APPLY	1
/*
 * Take the first target even when none is free. Only for a caller that runs before any GPU driver in this boot
 * (XeGfx stage 4, before i915 starts): then every GGTT entry outside the framebuffer is a leftover of an earlier boot
 * or OS (the GGTT lives in DRAM and survives a warm restart), and the display engine reads nothing but the enabled
 * planes' surfaces, which a reclaimed target never overlaps. 2026-11-02 15:09: after a panic restart all three targets
 * held foreign entries, the move refused (-5) and stage 4 drew the GuC image as a band.
 */
#define FBR_RECLAIM	2

enum {
	FBR_MOVED = 1,
	FBR_NOT_NEEDED = 0,		/* the surface does not cross GUC_GGTT_TOP: it ends below it or starts at or above it */
	FBR_PIPE_OFF = -1,
	FBR_PLANE_OFF = -2,
	FBR_PTE_INVALID = -3,
	FBR_BAD_SIZE = -4,
	FBR_NO_TARGET = -5,
	FBR_NO_LATCH = -6,		/* the panel did not take the new surface; the old one was restored */
	FBR_TILED = -7,			/* PLANE_CTL tiling is not linear: stride*64 is not a byte pitch */
};

struct fbr_result {
	int status;
	u32 old_surf, new_surf, pages;
	u64 size;
	u32 reclaimed;			/* 1: the target was not free and FBR_RECLAIM took it */
	u32 tvalid[FBR_NTARGETS];	/* per target before the move: valid entries */
	u32 tsame[FBR_NTARGETS];	/* ...and entries equal to the framebuffer's at the same offset */
};

/* test builds advance the fake hardware from here; NULL in the driver */
static void (*fbr_poll_hook)(volatile u8 *bar);

static inline u32 fbr_rd(volatile u8 *bar, u32 off) { return *(volatile u32 *)(bar + off); }
static inline void fbr_wr(volatile u8 *bar, u32 off, u32 v) { *(volatile u32 *)(bar + off) = v; }
static inline volatile u64 *fbr_gtt(volatile u8 *bar) { return (volatile u64 *)(bar + GSM_OFFSET); }

/*
 * a target is free when none of its entries is valid, or all of them hold the same (scratch) entry, or it already
 * holds exactly this framebuffer's entries: the copy made in an earlier boot, since the GGTT survives a warm restart
 * (2026-11-02: the second boot found 0x80000000 taken by its own copy and used 0x40000000)
 */
static int fbr_overlaps(u32 a, u32 an, u32 b, u32 bn) { return a < b + bn && b < a + an; }

/* PLANE_CTL_1_A tiling, bits 12:10 (i915 PLANE_CTL_TILED): 0 linear, 1 Tile-X, 4 Gen12 Tile-Y.
   2,3,5,6,7 have no known stride unit and are refused rather than guessed at. */
static inline u32 fbr_tile_of_ctl(u32 ctl) { return (ctl >> 10) & 7u; }
static inline u32 fbr_tile_stride_unit(u32 tile)
{
	switch (tile) {
	case 1: return 512u;	/* Tile-X: 512 bytes per row, 8 rows per tile */
	case 4: return 128u;	/* Gen12 Tile-Y: 128 bytes per row, 32 rows per tile */
	case 0: return 64u;	/* linear: PLANE_STRIDE is in 64-byte units */
	default: return 0u;	/* unknown */
	}
}
static inline u32 fbr_tile_row_align(u32 tile) { return tile == 1 ? 8u : tile == 4 ? 32u : tile == 0 ? 1u : 0u; }
/* The surface's byte size: stride units times the unit, times the height rounded up to whole tiles. */
static inline u64 fbr_surface_size(u32 tile, u32 stride_units, u32 height)
{
	u32 unit = fbr_tile_stride_unit(tile), rows = fbr_tile_row_align(tile);

	if (!unit || !stride_units || !height)
		return 0;
	return (u64)stride_units * unit * (((u64)height + rows - 1u) & ~(u64)(rows - 1u));
}

static int fbr_target_free(volatile u64 *g, u32 t, u32 pages, u32 src)
{
	u64 first = g[t];
	u32 i;

	if (t + pages > (u32)(GGTT_SIZE >> 12) || fbr_overlaps(t, pages, src, pages))
		return 0;
	for (i = 0; i < pages && g[t + i] == g[src + i]; i++)
		;
	if (i == pages)
		return 1;
	for (i = 0; i < pages; i++) {
		u64 e = g[t + i];
		if ((e & 1) && e != first)
			return 0;
	}
	/* a shared valid entry must not be one of the framebuffer's own pages */
	if (first & 1)
		for (i = 0; i < pages; i++)
			if (g[src + i] == first)
				return 0;
	return 1;
}

/* a reclaimed target must stay clear of every surface the display engine reads: each enabled universal plane and the
   cursor of each enabled pipe A-D (pipe stride 0x1000, plane stride 0x100, as i915's _PIPE() and _PLANE() for display
   14). Pipe A's own surface is the source and is checked too. Each plane's byte size comes from its own tiling (see
   fbr_surface_size); an unknown tiling field is treated as occupying the target. The cursor is taken at its largest
   size. */
static int fbr_target_scanned(volatile u8 *bar, u32 t, u32 pages)
{
	u32 p, n, s, stride, h;

	for (p = 0; p < 4; p++) {
		if (!(fbr_rd(bar, REG_TRANSCONF_A + p * 0x1000u) & 0x80000000u))
			continue;
		for (n = 0; n < FBR_NPLANES; n++) {
			u32 o = p * 0x1000u + n * PLANE_STRIDE_STEP;

			if (!(fbr_rd(bar, REG_PLANE_CTL_1A + o) & 0x80000000u))
				continue;
			/* STRIDE unit comes from the tiling field: 64 bytes linear, 512 for Tile-X,
			   128 for Gen12 Tile-Y (fbr_tile_stride_unit); an unknown field is treated as
			   occupying the target rather than shrinking the range by the wrong unit. */
			{
				u32 ctl = fbr_rd(bar, REG_PLANE_CTL_1A + o), tile = fbr_tile_of_ctl(ctl);

				if (!fbr_tile_stride_unit(tile))
					return 1;
				s = fbr_rd(bar, REG_PLANE_SURF_1A + o) >> 12;
				stride = fbr_rd(bar, REG_PLANE_STRIDE_1A + o) & 0x7ffu;
				h = ((fbr_rd(bar, REG_PLANE_SIZE_1A + o) >> 16) & 0xffffu) + 1;
				if (fbr_overlaps(t, pages, s, (u32)((fbr_surface_size(tile, stride, h) + 0xfff) >> 12)))
					return 1;
			}
		}
		if ((fbr_rd(bar, REG_CUR_CTL_A + p * 0x1000u) & 0x3fu) &&
		    fbr_overlaps(t, pages, fbr_rd(bar, REG_CUR_BASE_A + p * 0x1000u) >> 12, FBR_CUR_PAGES))
			return 1;
	}
	return 0;
}

static int fbr_wait_live(volatile u8 *bar, u32 want)
{
	u32 f0 = fbr_rd(bar, REG_FRMCOUNT_A), n;

	for (n = 0; n < 1000000u; n++) {
		if (fbr_poll_hook)
			fbr_poll_hook(bar);
		if ((fbr_rd(bar, REG_PLANE_SURFLIVE_1A) & ~0xfffu) == want)
			return 1;
		if (fbr_rd(bar, REG_FRMCOUNT_A) - f0 > 4)
			return (fbr_rd(bar, REG_PLANE_SURFLIVE_1A) & ~0xfffu) == want;
	}
	return 0;
}

/* checks everything; moves only with FBR_APPLY in 'mode'. Returns r->status. */
static int fbr_run(volatile u8 *bar, int mode, struct fbr_result *r)
{
	volatile u64 *g = fbr_gtt(bar);
	u32 surfreg, surf, stride, h, src, t = 0, i, k, tile;
	u64 size;

	r->status = 0; r->old_surf = 0; r->new_surf = 0; r->pages = 0; r->size = 0; r->reclaimed = 0;
	for (k = 0; k < FBR_NTARGETS; k++)
		r->tvalid[k] = r->tsame[k] = 0;
	if (!(fbr_rd(bar, REG_TRANSCONF_A) & 0x80000000u))
		return r->status = FBR_PIPE_OFF;
	if (!(fbr_rd(bar, REG_PLANE_CTL_1A) & 0x80000000u))
		return r->status = FBR_PLANE_OFF;
	tile = fbr_tile_of_ctl(fbr_rd(bar, REG_PLANE_CTL_1A));
	surfreg = fbr_rd(bar, REG_PLANE_SURF_1A);
	surf = surfreg & ~0xfffu;
	stride = fbr_rd(bar, REG_PLANE_STRIDE_1A) & 0x7ffu;	/* 64-byte units linear, 512/128 for X/Y-tile */
	h = ((fbr_rd(bar, REG_PLANE_SIZE_1A) >> 16) & 0xffffu) + 1;
	size = fbr_surface_size(tile, stride, h);
	r->old_surf = surf;
	r->size = size;
	if (!size || size > FB_MAX_SIZE || (u64)surf + size > GGTT_SIZE)
		return r->status = FBR_BAD_SIZE;
	r->pages = (u32)((size + 0xfff) >> 12);
	/* only a surface that crosses GUC_GGTT_TOP is moved: one that ends below it is left to reserve_bootfb, and one
	   that starts at or above it is i915's own GuC-top reservation */
	if (surf >= GUC_GGTT_TOP || (u64)surf + size <= GUC_GGTT_TOP)
		return r->status = FBR_NOT_NEEDED;
	/* A tiled surface that does cross the GuC top cannot be relocated: its byte pitch is
	   STRIDE in tile units, so the copies below would carry the wrong number of entries. */
	if (tile)
		return r->status = FBR_TILED;
	src = surf >> 12;
	for (i = 0; i < r->pages; i++)
		if (!(g[src + i] & 1))
			return r->status = FBR_PTE_INVALID;
	for (k = 0; k < FBR_NTARGETS; k++) {	/* what each target holds, for the report */
		t = fbr_targets[k] >> 12;
		for (i = 0; i < r->pages && t + i < (u32)(GGTT_SIZE >> 12); i++) {
			r->tvalid[k] += (u32)(g[t + i] & 1);
			r->tsame[k] += g[t + i] == g[src + i];
		}
	}
	for (k = 0; k < FBR_NTARGETS; k++) {
		t = fbr_targets[k] >> 12;
		if (fbr_target_free(g, t, r->pages, src))
			break;
	}
	if (k == FBR_NTARGETS && (mode & FBR_RECLAIM))
		for (k = 0; k < FBR_NTARGETS; k++) {
			t = fbr_targets[k] >> 12;
			if (t + r->pages <= (u32)(GGTT_SIZE >> 12) && !fbr_target_scanned(bar, t, r->pages)) {
				r->reclaimed = 1;
				break;
			}
		}
	if (k == FBR_NTARGETS)
		return r->status = FBR_NO_TARGET;
	r->new_surf = t << 12;
	if (!(mode & FBR_APPLY))
		return r->status = FBR_MOVED;	/* would move */
	for (i = 0; i < r->pages; i++)
		g[t + i] = g[src + i];
	(void)g[t + r->pages - 1];		/* posting read */
	fbr_wr(bar, REG_GFX_FLSH_CNTL, 1);
	(void)fbr_rd(bar, REG_GFX_FLSH_CNTL);
	fbr_wr(bar, REG_PLANE_SURF_1A, r->new_surf | (surfreg & 0xfffu));
	if (!fbr_wait_live(bar, r->new_surf)) {
		fbr_wr(bar, REG_PLANE_SURF_1A, surfreg);
		(void)fbr_wait_live(bar, surf);
		r->new_surf = 0;
		return r->status = FBR_NO_LATCH;
	}
	return r->status = FBR_MOVED;
}

#endif

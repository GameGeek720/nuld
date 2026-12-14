/*
  ra.c - RetroAchievements telemetry for the ORBIT fork of Neutrino (with RAN2 pointer chains).
*/

#include <kernel.h>
#include <sifdma.h>
#include "eecore_config.h"
#include "ee_asm.h"
#include "igr.h"
#include "ra_snap.h"

extern int isceSifSetDma(SifDmaTransfer_t *dmat, int count);
extern int isceSifDmaStat(int trid);

#define RA_START_DELAY 600
#define RA_RAM_LOW  0x00080000
#define RA_RAM_HIGH 0x02000000

static u32 frames, seq, skip, fail, last_ticks, note_seen;
u32 ra_note_id, ra_note_points;
static int dma_id;
static u32 node_val[RA_NODE_MAX];

size_t strlcpy(char *dst, const char *src, size_t size)
{
    size_t len = 0;
    while (src[len])
        len++;
    if (size > 0) {
        size_t copy = len >= size ? size - 1 : len;
        for (size_t i = 0; i < copy; i++)
            dst[i] = src[i];
        dst[copy] = '\0';
    }
    return len;
}

static inline u32 ticks(void) { u32 t; asm volatile("mfc0 %0, $9" : "=r"(t)); return t; }

static inline u32 read_ee_val(u32 a, u32 z)
{
    if (z == 4 && !(a & 3))
        return *(volatile u32 *)UNCACHED_SEG(a);
    if (z == 2 && !(a & 1))
        return *(volatile u16 *)UNCACHED_SEG(a);
    u32 x = 0, j;
    for (j = 0; j < z; j++)
        x |= (u32)(*(volatile u8 *)UNCACHED_SEG(a + j)) << (8 * j);
    return x;
}

static inline void put_u32(u8 *v, u32 *off, u32 x)
{
    u32 o = *off;
    v[o]     = x;
    v[o + 1] = x >> 8;
    v[o + 2] = x >> 16;
    v[o + 3] = x >> 24;
    *off = o + 4;
}

static u32 get_direct_val(const u8 *v, u32 parent)
{
    u32 o = 0, k;
    for (k = 0; k < parent; k++)
        o += RA_WATCH_SIZE(eec.RaWatch[k]);
    u32 z = RA_WATCH_SIZE(eec.RaWatch[parent]), val = 0;
    for (k = 0; k < z; k++)
        val |= (u32)v[o + k] << (8 * k);
    return val;
}

int RA_OnVblank(void)
{
    u32 now = ticks(), frame_ticks = now - last_ticks, iop;
    last_ticks = now;
    if (eec.RaMbox == NULL || ++frames <= RA_START_DELAY)
        return 0;
    volatile u32 *mb = (volatile u32 *)UNCACHED_SEG(eec.RaMbox);
    iop = mb[0];
    if (iop == 0)
        return 0;
    if (mb[1] != note_seen) {
        note_seen = mb[1], ra_note_id = mb[2], ra_note_points = mb[3];
        return 1;
    }
    if ((dma_id != 0 && isceSifDmaStat(dma_id) >= 0) || (*(volatile u32 *)0x1000C400 & 0x100)) {
        skip++;
        return 0;
    }
    u8 *buf = eec.RaMbox + 64;
    struct ra_snap *s = (struct ra_snap *)UNCACHED_SEG(buf);
    u8 *v = (u8 *)UNCACHED_SEG(buf + RA_SNAP_HDR);
    u32 n = eec.RaCount, nc = eec.RaNodeCount;
    u32 direct_bytes = eec.RaBytes;
    u32 total_bytes = direct_bytes + nc * RA_NODE_PAIR_BYTES;
    u32 off = 0, i, j;

    s->magic = RA_SNAP_MAGIC;
    s->seq = ++seq;
    s->frames = frames;
    s->dma_skip = skip;
    s->dma_fail = fail;
    s->count = n;
    s->bytes = total_bytes;
    for (i = 0; i < sizeof(s->game_id); i++)
        s->game_id[i] = i < sizeof(eec.GameID) ? eec.GameID[i] : 0;

    for (i = 0; i < n; i++) {
        u32 e = eec.RaWatch[i], a = RA_WATCH_ADDR(e), z = RA_WATCH_SIZE(e), val = 0;
        if (off + z > direct_bytes)
            break;
        if (a >= RA_RAM_LOW && a + z <= RA_RAM_HIGH)
            val = read_ee_val(a, z);
        for (j = 0; j < z; j++)
            v[off++] = (u8)(val >> (8 * j));
    }

    for (i = 0; i < nc; i++) {
        struct ra_node nd = eec.RaNodes[i];
        u32 w = nd.w;
        u32 parent = RA_NODE_PARENT(w);
        u32 from_node = RA_NODE_FROM_NODE(w);
        u32 z = RA_NODE_SIZE(w);
        u32 base = 0, addr, val = 0;
        int ok = 0;

        if (from_node) {
            if (parent < i) {
                const u8 *pair = &v[direct_bytes + parent * RA_NODE_PAIR_BYTES];
                if ((pair[0] | pair[1] | pair[2] | pair[3]) != 0) {
                    base = node_val[parent];
                    ok = 1;
                }
            }
        } else if (parent < n) {
            u32 pa = RA_WATCH_ADDR(eec.RaWatch[parent]), pz = RA_WATCH_SIZE(eec.RaWatch[parent]);
            if (pa >= RA_RAM_LOW && pa + pz <= RA_RAM_HIGH) {
                base = get_direct_val(v, parent);
                ok = 1;
            }
        }

        if (!ok || ((w & RA_NODE_LEGACY) && base == 0)) {
            addr = 0;
        } else {
            base >>= RA_NODE_SHIFT(w);
            if (RA_NODE_WIDTH(w) != 0 && RA_NODE_WIDTH(w) < 32)
                base &= (1u << RA_NODE_WIDTH(w)) - 1;
            addr = (base * nd.scale + nd.offset) & 0x1FFFFFFF;
            if (addr >= RA_RAM_LOW && addr + z <= RA_RAM_HIGH)
                val = read_ee_val(addr, z);
            else
                addr = 0;
        }
        node_val[i] = val;
        put_u32(v, &off, addr);
        put_u32(v, &off, val);
    }

    s->read_cycles = ticks() - now;
    s->frame_cycles = frame_ticks;
    s->seq_end = seq;
    *(volatile u32 *)UNCACHED_SEG(buf + RA_SNAP_TRAILER_OFF(total_bytes)) = seq;
    SifDmaTransfer_t t = {buf, (void *)iop, RA_SNAP_DMA_SIZE(total_bytes), 0};
    if ((dma_id = isceSifSetDma(&t, 1)) == 0)
        fail++;
    return 0;
}

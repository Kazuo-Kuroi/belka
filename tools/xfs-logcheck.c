/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-03
 * SPDX-License-Identifier: MIT
 */

/* Inspect offline stock V4 journals and Belka native images. */
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64

#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fs/xfs/xfs_format.h"
#include "xfs-log-replay.h"

#define INTENT_BUCKETS  128

/* Journal position in basic blocks, counted through the cycle boundary. */
struct journal {
        const unsigned char *log, *uuid;
        uint32_t blocks;
        unsigned alignment;
        int native;
        unsigned char headers[XFS_LOG_MAXHDR], data[XFS_LOG_MAXDATA];
};

struct transaction {
        struct transaction *next;
        uint32_t tid, promised, regions, regions_left;
        uint32_t buffers, inodes;
        int header, split;
        size_t region_length;
        unsigned char prefix[16];
        unsigned char *region_data;
        size_t region_capacity;
        struct xfs_log_region *first, **last;
};

struct extent_intent {
        struct extent_intent *next;
        struct extent_intent *earlier, *later;
        uint64_t id;
        uint32_t count;
        struct {
                uint64_t fsb;
                uint32_t blocks;
        } extents[];
};

struct extent_intents {
        struct extent_intent *buckets[INTENT_BUCKETS];
        struct extent_intent *first, *last;
        uint64_t pending, matched, unmatched;
};

struct scan {
        struct transaction *active;
        struct xfs_replay *replay;
        const struct xfs_replay *geometry;
        struct extent_intents *intents;
        uint64_t committed, buffers, inodes;
};

static uint64_t
position(const struct journal *j, uint64_t lsn)
{
        return (lsn >> 32) * j->blocks + (uint32_t)lsn;
}

static const unsigned char *
sector(const struct journal *j, uint64_t at)
{
        return j->log + (at % j->blocks) * XFS_LOG_BASIC;
}

static void
read_geometry(struct journal *j, struct xfs_replay *replay,
    const unsigned char *sb, uint64_t size)
{
        uint16_t version = xfs_be16(sb + 100);
        unsigned shift = sb[124], alignment = xfs_be16(sb + 102);
        uint32_t agblocks = xfs_be32(sb + 84), agcount = xfs_be32(sb + 88);
        uint64_t blocks = xfs_be64(sb + 8), start = xfs_be64(sb + 48);
        uint64_t logblocks = xfs_be32(sb + 96);
        uint64_t ag, agb, disk;

        if (xfs_be32(sb) != (j->native ? XFS_SB_BELKA : XFS_SB_MAGIC) ||
            (version & 15) != 4 || !(version & XFS_V4_LOGV2) || sb[126] != 0)
                errx(1, "expected %s with a V2 journal",
                    j->native ? "a Belka native image" : "a stock XFS V4 image");
        if (xfs_be32(sb + 4) != XFS_BLOCK_SIZE ||
            (alignment != 512 && alignment != 4096) ||
            (xfs_be32(sb + 196) > 1 && xfs_be32(sb + 196) != alignment) ||
            (xfs_be16(sb + 194) != 0 && xfs_be16(sb + 194) != alignment))
                errx(1, "unsupported block or log sector geometry");
        if (shift == 0 || shift > 31 || agblocks == 0 || agcount == 0 ||
            agblocks > (UINT64_C(1) << shift) || blocks == 0 ||
            blocks > size / XFS_BLOCK_SIZE ||
            (blocks - 1) / agblocks + 1 != agcount)
                errx(1, "invalid allocation group geometry");
        ag = start >> shift;
        agb = start & ((UINT64_C(1) << shift) - 1);
        if (ag >= agcount || agb == 0 || agb >= agblocks ||
            logblocks == 0 || logblocks > agblocks - agb ||
            logblocks > UINT32_MAX / (XFS_BLOCK_SIZE / XFS_LOG_BASIC))
                errx(1, "invalid internal log extent");
        disk = ag * agblocks + agb;
        if (disk >= blocks || logblocks > blocks - disk)
                errx(1, "internal log extends beyond the image");
        if (j->native) {
                unsigned required = XFS_V4_ALIGN | XFS_V4_NLINK | XFS_V4_DIRV2;
                uint32_t features = xfs_be32(sb + 200) | xfs_be32(sb + 204);

                if ((version & required) != required || (version & ~(XFS_V4_MASK | 15)) ||
                    (features & ~XFS_V4_F2_MASK) ||
                    (features && !(version & XFS_V4_MOREBITS)) ||
                    xfs_be64(sb + 16) != 0 || xfs_be16(sb + 176) != 0 ||
                    sb[120] != 12 || sb[121] != (alignment == 512 ? 9 : 12) ||
                    sb[122] != 8 || sb[123] != 4 || sb[192] != 0 ||
                    xfs_be16(sb + 104) != 256 || xfs_be16(sb + 106) != 16 ||
                    agblocks <= (UINT64_C(1) << (shift - 1)) ||
                    shift > 28 || (uint64_t)agcount > (UINT64_C(1) << (32 - shift - 4)))
                        errx(1, "unsupported Belka native metadata geometry");
                for (uint32_t i = 1; i < agcount; i++) {
                        const unsigned char *p = sb + (uint64_t)i * agblocks * XFS_BLOCK_SIZE;

                        if (xfs_be32(p) != XFS_SB_BELKA || memcmp(p + 4, sb + 4, 12) != 0 ||
                            memcmp(p + 32, sb + 32, 24) != 0 ||
                            memcmp(p + 84, sb + 84, 24) != 0 ||
                            memcmp(p + 120, sb + 120, 5) != 0 || p[192] != sb[192] ||
                            memcmp(p + 194, sb + 194, 14) != 0)
                                errx(1, "inconsistent native superblock in AG %u", i);
                }
        }
        j->log = sb + disk * XFS_BLOCK_SIZE;
        j->uuid = sb + 32;
        j->blocks = (uint32_t)(logblocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC));
        j->alignment = alignment;
        if (replay != NULL) {
                replay->fs_sectors = blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                replay->log_sector = disk * (XFS_BLOCK_SIZE / XFS_LOG_BASIC);
                replay->log_sectors = j->blocks;
                replay->sector_step = alignment / XFS_LOG_BASIC;
                replay->ag_blocks = agblocks;
                replay->ag_count = agcount;
                replay->ag_shift = shift;
                replay->inop_shift = sb[123];
                replay->inode_size = xfs_be16(sb + 104);
        }
}

/* Require a contiguous current cycle and a complete final record. */
static uint64_t
log_head(const struct journal *j, struct xfs_log_record *last)
{
        uint64_t latest = 0, frontier = 0;
        uint32_t cycle = xfs_log_stamp(j->log);
        const unsigned char *header = NULL;

        if (cycle == 0 || cycle >= XFS_LOG_MAGIC)
                errx(1, "invalid journal cycle at block zero");
        for (uint32_t i = 0; i < j->blocks; i++) {
                const unsigned char *p = sector(j, i);
                uint32_t stamp = xfs_log_stamp(p);
                uint64_t pos = (uint64_t)stamp * j->blocks + i;

                if (stamp > cycle || (cycle > 1 && stamp < cycle - 1))
                        errx(1, "inconsistent journal cycle at block %u", i);
                if (stamp == cycle) {
                        if (i != 0 && pos != frontier)
                                errx(1, "gap in the current journal cycle");
                        frontier = pos + 1;
                }
                if (stamp != 0 && xfs_be32(p) == XFS_LOG_MAGIC &&
                    pos >= latest) {
                        latest = pos;
                        header = p;
                }
        }
        if (header == NULL || xfs_log_decode(header, j->uuid, j->alignment,
            j->blocks, (uint32_t)(latest % j->blocks), last) != 0 ||
            latest + last->disk_blocks != frontier)
                errx(1, "cannot identify a complete final journal record");
        if (!j->native && last->format == XFS_LOG_BELKA_LE)
                errx(1, "Belka native journal tag on a stock V4 volume");
        if (j->native && last->format != XFS_LOG_BELKA_LE)
                errx(1, "stock journal tag on a Belka native volume");
        return frontier;
}

static void
unpack(struct journal *j, uint64_t at, const struct xfs_log_record *rec)
{
        unsigned nheaders = rec->header_bytes / XFS_LOG_BASIC;

        for (unsigned i = 0; i < nheaders; i++)
                memcpy(j->headers + i * XFS_LOG_BASIC, sector(j, at + i),
                    XFS_LOG_BASIC);
        for (unsigned i = 0; i * XFS_LOG_BASIC < rec->data_bytes; i++) {
                size_t n = rec->data_bytes - i * XFS_LOG_BASIC;
                if (n > XFS_LOG_BASIC)
                        n = XFS_LOG_BASIC;
                memcpy(j->data + i * XFS_LOG_BASIC, sector(j, at + nheaders + i), n);
        }
        if (xfs_log_unpack(rec, j->headers, j->data, j->blocks) != 0)
                errx(1, "invalid cycle stamp or checksum at log block %u",
                    (uint32_t)rec->lsn);
}

static void
append_region(struct transaction *tx, const struct xfs_log_op *op, int save)
{
        size_t copied = tx->region_length;

        if (op->length == 0 || op->length > SIZE_MAX - copied)
                errx(1, "invalid region length for transaction %" PRIx32, tx->tid);
        if (copied < sizeof(tx->prefix)) {
                size_t n = sizeof(tx->prefix) - copied;
                if (n > op->length)
                        n = op->length;
                memcpy(tx->prefix + copied, op->data, n);
        }
        tx->region_length += op->length;
        if (save) {
                if (tx->region_length > tx->region_capacity) {
                        size_t cap = tx->region_length;
                        unsigned char *data;

                        if (tx->region_capacity <= SIZE_MAX / 2 &&
                            tx->region_capacity * 2 > cap)
                                cap = tx->region_capacity * 2;
                        data = realloc(tx->region_data, cap);
                        if (data == NULL)
                                err(1, "allocate log region");
                        tx->region_data = data;
                        tx->region_capacity = cap;
                }
                memcpy(tx->region_data + copied, op->data, op->length);
        }
}

static void
finish_region(struct transaction *tx, int save)
{
        const unsigned char *p = tx->prefix;

        if (!tx->header) {
                if (tx->region_length != 16 || xfs_le32(p) != XFS_TRANS_MAGIC ||
                    xfs_le32(p + 4) != XFS_CHECKPOINT)
                        errx(1, "unsupported transaction header for %" PRIx32,
                            tx->tid);
                /* A Linux checkpoint stores the number of log vectors. */
                tx->promised = xfs_le32(p + 12);
                tx->header = 1;
        } else {
                if (tx->regions == tx->promised)
                        errx(1, "too many regions for transaction %" PRIx32,
                            tx->tid);
                tx->regions++;
                if (tx->regions_left != 0) {
                        tx->regions_left--;
                } else {
                        unsigned type = xfs_le16(p);
                        unsigned count = xfs_le16(p + 2);

                        if (tx->region_length < 4 || count == 0 ||
                            count - 1 > tx->promised - tx->regions)
                                errx(1, "bad item header for transaction %" PRIx32,
                                    tx->tid);
                        tx->regions_left = count - 1;
                        tx->buffers += type == XFS_LI_BUF;
                        tx->inodes += type == XFS_LI_INODE;
                }
        }
        if (save) {
                struct xfs_log_region *region = malloc(sizeof(*region));

                if (region == NULL)
                        err(1, "allocate region descriptor");
                region->next = NULL;
                region->bytes = tx->region_data;
                region->length = tx->region_length;
                *tx->last = region;
                tx->last = &region->next;
                tx->region_data = NULL;
                tx->region_capacity = 0;
        }
        tx->region_length = 0;
}

static void
free_transaction(struct transaction *tx)
{
        while (tx->first != NULL) {
                struct xfs_log_region *region = tx->first;

                tx->first = region->next;
                free(region->bytes);
                free(region);
        }
        free(tx->region_data);
        free(tx);
}

static void
extent_intent_item(const struct scan *scan, uint32_t tid,
    const struct xfs_log_region *r, unsigned type)
{
        struct extent_intents *table = scan->intents;
        const unsigned char *p = r->bytes;
        struct extent_intent **link, *item;
        uint64_t id;
        uint32_t count;
        struct xfs_log_extent_item decoded;

        if (r->length < 16 || xfs_le16(p + 2) != 1)
                errx(1, "invalid extent-free item header in checkpoint %" PRIx32, tid);
        if (xfs_log_extent_decode(p, r->length, &decoded) != 0)
                errx(1, "invalid extent-free item length in checkpoint %" PRIx32, tid);
        count = decoded.count;
        id = decoded.id;
        link = &table->buckets[(id ^ (id >> 7) ^ (id >> 32)) % INTENT_BUCKETS];
        while (*link != NULL && (*link)->id != id)
                link = &(*link)->next;

        if (type == XFS_LI_EFD) {
                /* The corresponding intent may precede the active log tail. */
                if (*link == NULL) {
                        table->unmatched++;
                        return;
                }
                item = *link;
                *link = item->next;
                if (item->earlier != NULL)
                        item->earlier->later = item->later;
                else
                        table->first = item->later;
                if (item->later != NULL)
                        item->later->earlier = item->earlier;
                else
                        table->last = item->earlier;
                free(item);
                table->matched++;
                table->pending--;
                return;
        }
        if (*link != NULL)
                errx(1, "duplicate active extent-free intent %#" PRIx64, id);
        if ((uint64_t)count * sizeof(item->extents[0]) > SIZE_MAX - sizeof(*item))
                errx(1, "extent-free intent too large");
        item = malloc(sizeof(*item) + count * sizeof(item->extents[0]));
        if (item == NULL)
                err(1, "allocate extent-free intent");
        item->next = NULL;
        item->earlier = table->last;
        item->later = NULL;
        item->id = id;
        item->count = count;
        p = decoded.extents;
        for (uint32_t i = 0; i < count; i++, p += decoded.stride) {
                uint64_t fsb = xfs_le64(p);
                uint32_t blocks = xfs_le32(p + 8);

                if (!xfs_valid_extent(scan->geometry, fsb, blocks))
                        errx(1, "invalid extent in EFI %#" PRIx64 " in checkpoint %"
                            PRIx32, id, tid);
                item->extents[i].fsb = fsb;
                item->extents[i].blocks = blocks;
        }
        *link = item;
        if (table->last != NULL)
                table->last->later = item;
        else
                table->first = item;
        table->last = item;
        table->pending++;
}

static void
extent_intent_commit(const struct scan *scan, const struct transaction *tx)
{
        const struct xfs_log_region *region = tx->first;

        while (region != NULL) {
                unsigned type = xfs_le16(region->bytes);
                unsigned vectors = xfs_le16(region->bytes + 2);

                if (type == XFS_LI_EFI || type == XFS_LI_EFD)
                        extent_intent_item(scan, tx->tid, region, type);
                while (vectors-- != 0)
                        region = region->next;
        }
}

static void
report_intents(const struct extent_intents *table)
{
        printf("extent-free: matched=%" PRIu64 " unmatched-completions=%"
            PRIu64 " pending=%" PRIu64 "\n", table->matched, table->unmatched,
            table->pending);
        for (const struct extent_intent *item = table->first; item != NULL;
            item = item->later) {
                for (uint32_t j = 0; j < item->count; j++)
                        printf("pending EFI %#" PRIx64 " fsb=%" PRIu64 " blocks=%u\n",
                            item->id, item->extents[j].fsb, item->extents[j].blocks);
        }
}

static void
finish_intents(struct extent_intents *table, const struct xfs_replay *rp,
    unsigned char *image)
{
        uint64_t extents = 0, blocks = 0;

        while (table->first != NULL) {
                struct extent_intent *item = table->first;

                if (image != NULL) {
                        for (uint32_t j = 0; j < item->count; j++) {
                                xfs_replay_free_extent(rp, image, item->extents[j].fsb,
                                    item->extents[j].blocks);
                                extents++;
                                blocks += item->extents[j].blocks;
                        }
                }
                table->first = item->later;
                free(item);
        }
        if (image != NULL)
                printf("extent-free replay: intents=%" PRIu64 " extents=%" PRIu64
                    " blocks=%" PRIu64 "\n", table->pending, extents, blocks);
}

static void
transaction_op(struct scan *scan, const struct xfs_log_op *op)
{
        struct transaction **link = &scan->active, *tx;
        int save;

        if (op->client != XFS_LOG_TRANS)
                errx(1, "unexpected log client %#x", op->client);
        while (*link != NULL && (*link)->tid != op->tid)
                link = &(*link)->next;
        tx = *link;

        if (op->flags == XFS_LOG_START) {
                if (tx != NULL || op->length != 0)
                        errx(1, "invalid start for transaction %" PRIx32, op->tid);
                tx = calloc(1, sizeof(*tx));
                if (tx == NULL)
                        err(1, "calloc");
                tx->tid = op->tid;
                tx->last = &tx->first;
                *link = tx;
                return;
        }
        if (tx == NULL)
                errx(1, "log operation without a start for %" PRIx32, op->tid);
        if (op->flags == XFS_LOG_COMMIT) {
                if (!tx->header || tx->regions != tx->promised ||
                    tx->regions_left != 0 || tx->split || op->length != 0)
                        errx(1, "incomplete committed transaction %" PRIx32, tx->tid);
                if (scan->intents != NULL)
                        extent_intent_commit(scan, tx);
                if (scan->replay != NULL)
                        xfs_replay_commit(scan->replay, tx->tid, tx->first);
                scan->committed++;
                scan->buffers += tx->buffers;
                scan->inodes += tx->inodes;
                *link = tx->next;
                free_transaction(tx);
                return;
        }
        switch (op->flags) {
        case 0:
        case XFS_LOG_CONTINUE:
                if (tx->split)
                        errx(1, "missing continuation for %" PRIx32, tx->tid);
                break;
        case XFS_LOG_RESUME | XFS_LOG_CONTINUE:
        case XFS_LOG_RESUME | XFS_LOG_END:
                if (!tx->split)
                        errx(1, "unexpected continuation for %" PRIx32, tx->tid);
                break;
        default:
                errx(1, "unexpected operation flags %#x", op->flags);
        }
        save = (scan->replay != NULL || scan->intents != NULL) && tx->header;
        append_region(tx, op, save);
        tx->split = (op->flags & XFS_LOG_CONTINUE) != 0;
        if (!tx->split)
                finish_region(tx, save);
}

static int
inspect(struct journal *j, struct xfs_replay *replay,
    const struct xfs_replay *geometry, struct extent_intents *intents)
{
        struct xfs_log_record last;
        uint64_t head = log_head(j, &last);
        uint64_t at = position(j, last.tail);
        unsigned incomplete = 0;
        uint32_t previous = UINT32_MAX;
        struct scan scan = { .replay = replay, .geometry = geometry, .intents = intents };

        unpack(j, position(j, last.lsn), &last);
        if (last.operations == 1 &&
            xfs_log_unmount(j->data, last.data_bytes, last.format)) {
                printf("clean: head=%" PRIu64 ":%" PRIu64 "\n",
                    head / j->blocks, head % j->blocks);
                return 0;
        }
        if (at > position(j, last.lsn) || head - at > j->blocks)
                errx(1, "invalid active journal window");
        printf("dirty: tail=%" PRIu64 ":%" PRIu64 " head=%" PRIu64 ":%" PRIu64 "\n",
            at / j->blocks, at % j->blocks, head / j->blocks, head % j->blocks);

        for (; at < head;) {
                uint32_t block = (uint32_t)(at % j->blocks);
                struct xfs_log_record rec;
                size_t cursor = 0;

                if (xfs_log_decode(sector(j, at), j->uuid, j->alignment,
                    j->blocks, block, &rec) != 0 || position(j, rec.lsn) != at ||
                    rec.disk_blocks > head - at ||
                    (previous != UINT32_MAX && rec.previous != previous))
                        errx(1, "invalid record in active journal at block %u", block);
                if (rec.format != (j->native ? XFS_LOG_BELKA_LE : XFS_LOG_LINUX_LE))
                        errx(1, "dirty log ABI %u is unsupported", rec.format);
                unpack(j, at, &rec);
                for (uint32_t i = 0; i < rec.operations; i++) {
                        struct xfs_log_op op;

                        if (xfs_log_next(j->data, rec.data_bytes, &cursor, &op) != 0)
                                errx(1, "invalid operation %u at log block %u", i, block);
                        transaction_op(&scan, &op);
                }
                previous = block;
                at += rec.disk_blocks;
        }
        while (scan.active != NULL) {
                struct transaction *next = scan.active->next;

                free_transaction(scan.active);
                scan.active = next;
                incomplete++;
        }
        printf("committed=%" PRIu64 " incomplete=%u buffers=%" PRIu64
            " inodes=%" PRIu64 "\n", scan.committed, incomplete,
            scan.buffers, scan.inodes);
        return 1;
}

static void
finalize_image(struct journal *j, const struct xfs_replay *rp,
    unsigned char *image)
{
        struct xfs_log_record last, clean;
        uint64_t head = log_head(j, &last);
        uint64_t cycle = head / j->blocks;
        uint32_t block = (uint32_t)(head % j->blocks);

        xfs_replay_final_counts(rp, image);
        unpack(j, position(j, last.lsn), &last);
        if (last.operations == 1 &&
            xfs_log_unmount(j->data, last.data_bytes, last.format))
                return;
        unsigned char *out = image + rp->log_sector * XFS_LOG_BASIC;
        uint32_t size = xfs_be32(j->headers + 320);
        unsigned char record[XFS_LOG_MAXHDR + 4096];
        int sectors = xfs_log_encode_clean(record, sizeof(record),
            j->uuid, j->alignment, j->blocks, size, cycle << 32 | block, last.lsn);

        if (sectors < 0)
                errx(1, "cannot append clean V2 journal record");
        for (int i = 0; i < sectors; i++)
                memcpy(out + ((head + i) % j->blocks) * XFS_LOG_BASIC,
                    record + i * XFS_LOG_BASIC, XFS_LOG_BASIC);
        head = log_head(j, &clean);
        unpack(j, position(j, clean.lsn), &clean);
        if (clean.lsn != (cycle << 32 | block) || clean.operations != 1 ||
            !xfs_log_unmount(j->data, clean.data_bytes, clean.format))
                errx(1, "final clean record failed journal validation");
        printf("finalized: head=%" PRIu64 ":%" PRIu64 "\n",
            head / j->blocks, head % j->blocks);
}

/*
 * Turn a clean image into a crash fixture, in place: append one checkpoint
 * that puts an inode on its AGI unlinked list and leaves an extent-free
 * intent pending, as a crash after an unlink and a truncate commit and
 * before their completions would. The pointer goes only into the journal,
 * so replay alone delivers it. The caller has already detached the inode
 * from its directory with no links, and the extent from its file.
 */
static void
inject_crash(struct journal *j, const struct xfs_replay *g, unsigned char *image,
    uint64_t ino, uint64_t fsb, uint32_t blocks)
{
        static unsigned char record[XFS_LOG_MAXHDR + XFS_LOG_MAXDATA];
        unsigned char format[64], agi[4096], efi[32];
        const unsigned bits = g->ag_shift + g->inop_shift;
        const uint64_t agno = ino >> bits;
        const uint32_t agino = (uint32_t)(ino & ((UINT64_C(1) << bits) - 1));
        const unsigned bytes = g->sector_step * XFS_LOG_BASIC;
        const uint64_t daddr = agno * g->ag_blocks * (XFS_BLOCK_SIZE / XFS_LOG_BASIC) +
            2 * g->sector_step;
        const struct xfs_log_free_extent extent = { fsb, blocks };
        struct xfs_log_record last;
        uint64_t head = log_head(j, &last);
        unsigned char *bucket;

        unpack(j, position(j, last.lsn), &last);
        if (last.operations != 1 || !xfs_log_unmount(j->data, last.data_bytes, last.format))
                errx(1, "the journal is not clean");
        if (agno >= g->ag_count || agino == 0 || bytes > sizeof(agi) || blocks == 0 ||
            !xfs_valid_extent(g, fsb, blocks))
                errx(1, "invalid inode or extent");
        memcpy(agi, image + daddr * XFS_LOG_BASIC, bytes);
        bucket = agi + XFS_AGI_UNLINK + (agino % 64) * 4;
        if (xfs_be32(agi) != 0x58414749u || xfs_be32(bucket) != UINT32_MAX)
                errx(1, "expected an AGI with an empty unlinked bucket");
        bucket[0] = (unsigned char)(agino >> 24);
        bucket[1] = (unsigned char)(agino >> 16);
        bucket[2] = (unsigned char)(agino >> 8);
        bucket[3] = (unsigned char)agino;

        int fb = xfs_log_encode_full_buffer(format, sizeof(format), daddr,
            g->sector_step, XFS_BLFT_AGI);
        int eb = xfs_log_encode_efi(efi, sizeof(efi), UINT64_C(0x42454c4b00000001), &extent, 1);
        if (fb < 0 || eb < 0)
                errx(1, "cannot encode the crash items");
        const struct xfs_log_vector vectors[] = {
                { format, (size_t)fb }, { agi, bytes }, { efi, (size_t)eb }
        };
        const uint64_t lsn = (head / j->blocks) << 32 | (head % j->blocks);
        const struct xfs_log_emit emit = {
                .uuid = j->uuid, .lsn = lsn, .tail = lsn, .previous = last.lsn,
                .ring_blocks = j->blocks, .size = xfs_be32(j->headers + 320),
                .alignment = j->alignment
        };
        int sectors = xfs_log_encode_checkpoint(record, sizeof(record), &emit,
            0x42454c4bu, vectors, 3);
        unsigned char *out = image + g->log_sector * XFS_LOG_BASIC;

        if (sectors < 0)
                errx(1, "cannot encode the crash checkpoint");
        for (int i = 0; i < sectors; i++)
                memcpy(out + ((head + i) % j->blocks) * XFS_LOG_BASIC,
                    record + i * XFS_LOG_BASIC, XFS_LOG_BASIC);
        if (log_head(j, &last) != head + (uint64_t)sectors || last.lsn != lsn)
                errx(1, "the crash checkpoint failed journal validation");
        printf("crash: lsn=%" PRIu64 ":%" PRIu64 " agi=%" PRIu64 " agino=%" PRIu32
            " efi=%" PRIu64 "+%" PRIu32 "\n", head / j->blocks, head % j->blocks,
            agno, agino, fsb, blocks);
}

int
main(int argc, char **argv)
{
        static struct journal j;
        struct stat st;
        struct xfs_replay replay = { 0 };
        struct xfs_replay *rp = NULL;
        struct extent_intents intents = { 0 };
        unsigned char *image;
        const char *path, *output = NULL;
        int fd, prot = PROT_READ;
        unsigned char uuid[16];
        int finalize = 0, reclaim = 0, check_unlinked = 0, check_intents = 0, apply_intents = 0;

        if (argc == 3 && strcmp(argv[1], "--native") == 0) {
                j.native = 1;
                argc--;
                argv++;
        }
        if (argc == 6 && strcmp(argv[1], "--inject-crash") == 0) {
                char *end;
                uint64_t ino = strtoull(argv[2], &end, 0);
                uint64_t fsb = *end == '\0' ? strtoull(argv[3], &end, 0) : 0;
                unsigned long blocks = *end == '\0' ? strtoul(argv[4], &end, 0) : 0;

                if (*end != '\0' || blocks > UINT32_MAX)
                        errx(1, "usage: xfs-logcheck --inject-crash inode fsb blocks image");
                fd = open(argv[5], O_RDWR);
                if (fd < 0 || fstat(fd, &st) != 0)
                        err(1, "%s", argv[5]);
                if (!S_ISREG(st.st_mode) || st.st_size < XFS_BLOCK_SIZE ||
                    (uint64_t)st.st_size > SIZE_MAX)
                        errx(1, "%s: expected an offline filesystem image", argv[5]);
                image = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED, fd, 0);
                if (image == MAP_FAILED)
                        err(1, "%s", argv[5]);
                read_geometry(&j, &replay, image, (uint64_t)st.st_size);
                inject_crash(&j, &replay, image, ino, fsb, (uint32_t)blocks);
                if (msync(image, (size_t)st.st_size, MS_SYNC) != 0)
                        err(1, "%s", argv[5]);
                close(fd);
                return 0;
        }
        while (argc > 1) {
                if (strcmp(argv[1], "--finalize") == 0) {
                        finalize = reclaim = apply_intents = 1;
                } else if (strcmp(argv[1], "--check-unlinked") == 0)
                        check_unlinked = 1;
                else if (strcmp(argv[1], "--reclaim-unlinked") == 0)
                        reclaim = 1;
                else if (strcmp(argv[1], "--check-intents") == 0)
                        check_intents = 1;
                else if (strcmp(argv[1], "--apply-intents") == 0)
                        apply_intents = 1;
                else
                        break;
                argc--;
                argv++;
        }
        if (argc == 4 && strcmp(argv[1], "--replay") == 0) {
                output = argv[2];
                path = argv[3];
                rp = &replay;
                prot |= PROT_WRITE;
        } else if (argc == 2 && !apply_intents && !reclaim) {
                path = argv[1];
        } else {
                errx(1, "usage: xfs-logcheck --inject-crash inode fsb blocks image\n"
                    "       xfs-logcheck --native image\n"
                    "       xfs-logcheck [--check-unlinked] [--check-intents] "
                    "[[--apply-intents] [--reclaim-unlinked] [--finalize] --replay output-image] image");
        }
        fd = open(path, O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0)
                err(1, "%s", path);
        if (!S_ISREG(st.st_mode) || st.st_size < XFS_BLOCK_SIZE ||
            (uint64_t)st.st_size > SIZE_MAX)
                errx(1, "%s: expected an offline filesystem image", path);
        image = mmap(NULL, (size_t)st.st_size, prot, MAP_PRIVATE, fd, 0);
        if (image == MAP_FAILED)
                err(1, "%s", path);
        close(fd);
        read_geometry(&j, (j.native || check_unlinked || check_intents) ? &replay : rp, image,
            (uint64_t)st.st_size);
        memcpy(uuid, image + 32, sizeof(uuid));
        int dirty = inspect(&j, rp, &replay, (rp != NULL || check_intents) ? &intents : NULL);

        if (j.native) {
                if (dirty)
                        errx(2, "native journal requires recovery before checking allocation");
                xfs_check_native(&replay, image);
                return 0;
        }
        if (check_intents)
                report_intents(&intents);
        if (rp != NULL && !apply_intents && intents.pending != 0)
                errx(1, "%" PRIu64 " pending extent-free intent(s) require recovery",
                    intents.pending);
        if (rp != NULL)
                xfs_replay_apply(rp, image);
        if (finalize) {
                struct xfs_replay geometry = { 0 };
                unsigned version = xfs_be16(image + 100);
                uint32_t features = xfs_be32(image + 200) | xfs_be32(image + 204);

                read_geometry(&j, &geometry, image, (uint64_t)st.st_size);
                if (geometry.fs_sectors != replay.fs_sectors ||
                    geometry.log_sector != replay.log_sector ||
                    geometry.log_sectors != replay.log_sectors ||
                    geometry.sector_step != replay.sector_step ||
                    geometry.ag_blocks != replay.ag_blocks ||
                    geometry.ag_count != replay.ag_count ||
                    geometry.ag_shift != replay.ag_shift ||
                    geometry.inode_size != replay.inode_size ||
                    geometry.inop_shift != replay.inop_shift ||
                    memcmp(uuid, j.uuid, sizeof(uuid)) != 0 ||
                    xfs_be64(image + 16) != 0 || xfs_be16(image + 176) != 0 ||
                    (version & ~(XFS_V4_MASK | 15)) != 0 ||
                    (features & ~XFS_V4_F2_MASK) != 0 ||
                    (features != 0 && !(version & XFS_V4_MOREBITS)))
                        errx(1, "unsupported geometry or feature change during finalization");
        }
        finish_intents(&intents, &replay, apply_intents ? image : NULL);
        if (reclaim)
                xfs_replay_unlinked(&replay, image, 1);
        if (check_unlinked)
                xfs_replay_unlinked(&replay, image, 0);
        if (finalize)
                finalize_image(&j, &replay, image);
        if (rp != NULL)
                xfs_replay_save(output, image, (size_t)st.st_size);
        return 0;
}

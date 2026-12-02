/*
 * Copyright (c) 2016, Citrix Systems, Inc.
 *
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 
 *  1. Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *  2. Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *  3. Neither the name of the copyright holder nor the names of its 
 *     contributors may be used to endorse or promote products derived from 
 *     this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
 * OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <limits.h>
#include <string.h>
#include <pthread.h>

#include "libvhd.h"
#include "canonpath.h"

/*
 * A new parent block holding up to this many extents of the child (see
 * COALESCE_MERGE_GAP) is zeroed with vhd_zero_range() before writing the
 * extents; above, writing the whole
 * block with its holes zeroed in a single write is cheaper. So it is when
 * zeroing a range means writing zeros: a file system without
 * FALLOC_FL_ZERO_RANGE, or a block device without write zeroes, for which
 * the kernel writes zero pages.
 */
#define COALESCE_ZERO_MAX_RUNS 16

/*
 * Runs of a child block separated by at most this many clear sectors are
 * written to the parent as a single extent, the sectors in between being
 * filled with the parent data they hold (read in a single I/O) or with
 * zeros where the parent has none. The guest usually writes 4 KiB at a
 * time, which leaves the child blocks fragmented in many short runs:
 * writing them one by one, each as a synchronous direct I/O, is bound by
 * the IOPS of the storage. Writing a few more sectors costs far less than
 * another I/O, on a hard drive (a seek) as on a SAN (a round trip).
 */
#define COALESCE_MERGE_GAP 256

/* Parent writers, each with one block in flight */
#define COALESCE_WRITERS 4

/* Child blocks being written, or read ahead while the parent is written */
#define COALESCE_SLOTS (2 * COALESCE_WRITERS)

/* New parent blocks whose BAT entries are written together */
#define COALESCE_BAT_BATCH 64

/* A child block, as read by the reader thread */
struct coalesce_slot {
	uint64_t       block;
	int64_t        count;       /* sectors set, or negative errno */
	uint32_t       last;        /* end of the last run */
	uint32_t       nextents;    /* extents written, see COALESCE_MERGE_GAP */

	char          *map;         /* child bitmap */
	char          *parent_map;  /* parent bitmap, to merge into */
	/* [pad][bitmap][data][footer], written as one on allocation */
	char          *buf;
	char          *bitmap;
	char          *data;
	char          *pdata;       /* parent data kept in the extent gaps */
};

/*
 * Coalescing state, set up once and reused for every block.
 *
 * Writing to a dynamic parent through vhd_io_write() costs, for every
 * contiguous run of sectors, a parent bitmap read and write, a full BAT
 * scan to find the end of data and a footer rewrite, plus a full BAT
 * (and batmap) rewrite whenever a block gets allocated or filled.
 * Instead, a dynamic parent with the same block size as the child is
 * updated here one block at a time: the end of data is cached, the
 * BAT entries of new blocks are written in batches and the batmap is
 * flushed once at the end. A crash midway leaves the parent consistent:
 * data and bitmaps are synced to the disk before the BAT entries
 * pointing to them, and a batmap bit left unset only costs a bitmap
 * lookup. New blocks whose BAT entries did not make it are lost space
 * past the end of data, reused by the next allocation.
 *
 * Writing a BAT sector right after each new block sends the disk head
 * back to the start of the parent for a sub-page write, about as costly
 * as the 2 MiB block itself on a hard drive: the modified BAT sectors
 * are written instead every COALESCE_BAT_BATCH new blocks, as a single
 * span after a single fdatasync().
 *
 * A reader thread reads the child blocks ahead into a ring of slots,
 * so that reading the child and writing the parent overlap. It only
 * uses the child, the writer threads only the parent.
 *
 * The writers take the slots in order and merge them into the parent
 * concurrently, each with its own synchronous I/Os in flight, so that
 * the small bitmap reads and writes and the partial block runs of one
 * block overlap with the large writes of the others. Each parent block
 * is written by a single writer; the shared state (end of data, BAT
 * entries waiting to be written, batmap) is updated under the lock.
 * Only raw, fixed and block device parents get several writers: with a
 * file, the footer written after each new block may land over the
 * beginning of the next one, and the generic path through vhd_io_write()
 * is not thread-safe.
 */
struct coalesce_ctx {
	vhd_context_t *child;
	vhd_context_t *parent;      /* parent->file is NULL if raw */
	int            parent_fd;   /* raw parent */
	int            sparse;
	int            fast;        /* per-block merge into dynamic parent */
	int            zero_range;  /* zeroing a range does not write it */

	off64_t        child_end;   /* child footer offset */
	off64_t        parent_eod;  /* parent end of data, cached */
	uint32_t       pad_secs;    /* room for the alignment gap */
	uint32_t       bm_bytes;

	/* allocated child blocks, by offset in the child file */
	uint32_t      *blocks;
	uint32_t       nblocks;

	struct coalesce_slot slots[COALESCE_SLOTS];
	int            busy[COALESCE_SLOTS]; /* filled, not merged yet */
	pthread_t      reader;
	pthread_t      writers[COALESCE_WRITERS];
	int            nwriters;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	uint32_t       produced;    /* slots filled by the reader */
	uint32_t       next;        /* next slot to take by a writer */
	uint32_t       merged;      /* slots merged by the writers */
	int64_t        coalesced;   /* sectors merged */
	int            err;         /* first error of a writer */
	int            stop;        /* a writer gave up */

	int            allocated;
	int            batmap_dirty;

	/*
	 * New parent blocks whose BAT entries are not written yet. The
	 * in-memory BAT is only updated when writing them out, under
	 * flush_lock, so that it never holds an entry whose data was not
	 * synced yet when being written.
	 */
	pthread_mutex_t flush_lock;
	struct coalesce_bat_entry {
		uint32_t block;
		uint32_t blk;
		int      full;
	} bat_pending[COALESCE_BAT_BATCH + COALESCE_WRITERS],
	  bat_flushing[COALESCE_BAT_BATCH + COALESCE_WRITERS];
	uint32_t       nbat_pending;
};

static int
__raw_io_write(int fd, char* buf, uint64_t sec, uint32_t secs)
{
	ssize_t ret;

	errno = 0;
	ret = pwrite(fd, buf, vhd_sectors_to_bytes(secs),
		     (off64_t)vhd_sectors_to_bytes(sec));
	if (ret == vhd_sectors_to_bytes(secs))
		return 0;

	printf("raw parent: write of 0x%"PRIx64" at 0x%08"PRIx64" returned %zd, "
	       "errno: %d\n", vhd_sectors_to_bytes(secs),
	       vhd_sectors_to_bytes(sec), ret, -errno);
	return (errno ? -errno : -EIO);
}

/**
 * Find the next run of set bits in a block bitmap
 *
 * @param[in] map the bitmap
 * @param[in] spb the number of sectors per block
 * @param[in] i the sector to start searching from
 * @param[out] len the length of the run found
 * @return the first sector of the run, or spb if there is none
 */
static uint32_t
bitmap_next_run(const char *map, uint32_t spb, uint32_t i, uint32_t *len)
{
	const unsigned char *m = (const unsigned char *)map;
	uint32_t end;

	while (i < spb) {
		if (!(i & 7) && i + 8 <= spb && !m[i >> 3])
			i += 8;
		else if (test_bit(map, i))
			break;
		else
			i++;
	}

	for (end = i; end < spb; ) {
		if (!(end & 7) && end + 8 <= spb && m[end >> 3] == 0xff)
			end += 8;
		else if (test_bit(map, end))
			end++;
		else
			break;
	}

	*len = end - i;
	return i;
}

/**
 * Find the next extent of a block bitmap: runs of set bits separated by
 * at most COALESCE_MERGE_GAP clear bits
 *
 * @param[in] map the bitmap
 * @param[in] spb the number of sectors per block
 * @param[in] i the sector to start searching from
 * @param[out] len the length of the extent found
 * @return the first sector of the extent, or spb if there is none
 */
static uint32_t
bitmap_next_extent(const char *map, uint32_t spb, uint32_t i, uint32_t *len)
{
	uint32_t start, end, next, rlen;

	start = bitmap_next_run(map, spb, i, &rlen);
	end   = start + rlen;

	while (end < spb) {
		next = bitmap_next_run(map, spb, end, &rlen);
		if (next == spb || next - end > COALESCE_MERGE_GAP)
			break;
		end = next + rlen;
	}

	*len = end - start;
	return start;
}

static int
bitmap_full(const char *map, uint32_t spb)
{
	uint32_t len;

	return bitmap_next_run(map, spb, 0, &len) == 0 && len == spb;
}

static void
coalesce_ctx_free(struct coalesce_ctx *c)
{
	int i;

	for (i = 0; i < COALESCE_SLOTS; i++) {
		free(c->slots[i].map);
		free(c->slots[i].parent_map);
		free(c->slots[i].buf);
		free(c->slots[i].pdata);
		c->slots[i].map = c->slots[i].parent_map = c->slots[i].buf = NULL;
		c->slots[i].pdata = NULL;
	}
	free(c->blocks);
	c->blocks = NULL;
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/*
 * List the allocated child blocks in the order of their offset in the
 * child file, so that the reader goes through it sequentially. New
 * parent blocks get allocated in that order too.
 */
static int
coalesce_order_blocks(struct coalesce_ctx *c)
{
	uint32_t i, n;
	uint64_t *keys;
	vhd_context_t *child = c->child;

	keys = malloc(child->bat.entries * sizeof(*keys));
	if (!keys)
		return ENOMEM;

	for (i = 0, n = 0; i < child->bat.entries; i++)
		if (child->bat.bat[i] != DD_BLK_UNUSED)
			keys[n++] = ((uint64_t)child->bat.bat[i] << 32) | i;

	qsort(keys, n, sizeof(*keys), cmp_u64);

	for (i = 0; i < n; i++)
		c->blocks[i] = (uint32_t)keys[i];
	c->nblocks = n;

	free(keys);
	return 0;
}

static int
coalesce_ctx_init(struct coalesce_ctx *c, vhd_context_t *child,
		  vhd_context_t *parent, int parent_fd, int sparse)
{
	int i, err;
	size_t size;
	uint32_t bm_secs, spp;
	vhd_footer_t *footer;
	struct coalesce_slot *s;

	memset(c, 0, sizeof(*c));
	c->child     = child;
	c->parent    = parent;
	c->parent_fd = parent_fd;
	c->sparse    = sparse;
	c->zero_range = 1;

	err = vhd_footer_offset_at_eof(child, &c->child_end);
	if (err)
		return err;

	if (parent->file && vhd_type_dynamic(parent)) {
		err = vhd_get_bat(parent);
		if (err)
			return err;

		if (vhd_has_batmap(parent)) {
			err = vhd_get_batmap(parent);
			if (err)
				return err;
		}

		c->fast = (parent->spb == child->spb &&
			   parent->bm_secs == child->bm_secs);
		if (c->fast) {
			err = vhd_end_of_data(parent, &c->parent_eod);
			if (err)
				return err;
		}
	}

	/* see struct coalesce_ctx */
	c->nwriters = 1;
	if (!parent->file || !vhd_type_dynamic(parent) ||
	    (c->fast && parent->is_block))
		c->nwriters = COALESCE_WRITERS;

	spp        = getpagesize() >> VHD_SECTOR_SHIFT;
	bm_secs    = child->bm_secs;
	c->bm_bytes   = vhd_sectors_to_bytes(bm_secs);
	c->pad_secs   = spp;

	c->blocks = malloc(child->bat.entries * sizeof(*c->blocks));
	if (!c->blocks) {
		err = ENOMEM;
		goto fail;
	}

	err = coalesce_order_blocks(c);
	if (err)
		goto fail;

	size = vhd_sectors_to_bytes(c->pad_secs + bm_secs + child->spb + 1);
	for (i = 0; i < COALESCE_SLOTS; i++) {
		s = &c->slots[i];

		err = posix_memalign((void **)&s->map, 4096, c->bm_bytes);
		if (err)
			goto fail;

		err = posix_memalign((void **)&s->parent_map, 4096, c->bm_bytes);
		if (err)
			goto fail;

		err = posix_memalign((void **)&s->buf, 4096, size);
		if (err)
			goto fail;

		err = posix_memalign((void **)&s->pdata, 4096,
				     vhd_sectors_to_bytes(child->spb));
		if (err)
			goto fail;

		s->bitmap = s->buf + vhd_sectors_to_bytes(c->pad_secs);
		s->data   = s->bitmap + c->bm_bytes;

		if (c->fast) {
			/* trailing footer written along with each allocated block */
			footer = (vhd_footer_t *)(s->data +
						  vhd_sectors_to_bytes(child->spb));
			memcpy(footer, &parent->footer, sizeof(*footer));
			footer->checksum = vhd_checksum_footer(footer);
			vhd_footer_out(footer);
		}
	}

	return 0;

fail:
	coalesce_ctx_free(c);
	return -err;
}

/*
 * Write back the parent metadata left pending by the per-block merge.
 */
/*
 * Write the BAT entries of the new parent blocks merged so far, after
 * syncing their data and bitmaps. Flushes are serialized, so that the
 * BAT sectors reach the disk in the order of their contents.
 */
static int
coalesce_flush_bat(struct coalesce_ctx *c)
{
	int err;
	uint32_t i, n, first, last;
	struct coalesce_bat_entry *e;
	vhd_context_t *parent = c->parent;

	pthread_mutex_lock(&c->flush_lock);

	pthread_mutex_lock(&c->lock);
	n = c->nbat_pending;
	memcpy(c->bat_flushing, c->bat_pending, n * sizeof(*c->bat_pending));
	c->nbat_pending = 0;
	pthread_mutex_unlock(&c->lock);

	err = 0;
	if (!n)
		goto out;

	/* data and bitmaps first */
	if (fdatasync(parent->fd)) {
		err = -errno;
		goto out;
	}

	first = last = c->bat_flushing[0].block;

	pthread_mutex_lock(&c->lock);
	for (i = 0; i < n; i++) {
		e = &c->bat_flushing[i];
		parent->bat.bat[e->block] = e->blk;
		if (e->full) {
			vhd_batmap_set(parent, &parent->batmap, e->block);
			c->batmap_dirty = 1;
		}
		if (e->block < first)
			first = e->block;
		if (e->block > last)
			last = e->block;
	}
	pthread_mutex_unlock(&c->lock);

	err = vhd_write_bat_range(parent, first, last);

out:
	pthread_mutex_unlock(&c->flush_lock);
	return err;
}

static int
coalesce_ctx_flush(struct coalesce_ctx *c)
{
	int err;

	err = coalesce_flush_bat(c);
	if (err)
		return err;

	if (c->batmap_dirty) {
		err = vhd_write_batmap(c->parent, &c->parent->batmap);
		if (err)
			return err;
		c->batmap_dirty = 0;
	}

	if (c->allocated) {
		/* also truncates the file and updates the backup footer */
		err = vhd_write_footer(c->parent, &c->parent->footer);
		if (err)
			return err;
		c->allocated = 0;
	}

	return 0;
}

/*
 * Read the child bitmap and the span of data covering all its set
 * sectors, in at most two I/Os. Returns the number of sectors set.
 */
static int64_t
coalesce_read_child(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	int err;
	off64_t off;
	size_t size, avail;
	uint32_t i, len, start, end, count;
	vhd_context_t *vhd = c->child;
	uint64_t blk = vhd->bat.bat[s->block];

	if (vhd_has_batmap(vhd) && vhd_batmap_test(vhd, &vhd->batmap, s->block)) {
		memset(s->map, 0, c->bm_bytes);
		memset(s->map, 0xff, vhd->spb >> 3);
	} else {
		err = vhd_pread(vhd, s->map, c->bm_bytes,
				vhd_sectors_to_bytes(blk));
		if (err)
			return err;
		/* ignore any garbage in the padding of the bitmap */
		memset(s->map + (vhd->spb >> 3), 0,
		       c->bm_bytes - (vhd->spb >> 3));
	}

	count       = 0;
	s->nextents = 0;
	start = bitmap_next_run(s->map, vhd->spb, 0, &len);
	if (start == vhd->spb)
		return 0;

	for (i = start, end = start; i < vhd->spb; i += len) {
		i = bitmap_next_run(s->map, vhd->spb, i, &len);
		if (i == vhd->spb)
			break;
		count += len;
		end    = i + len;
	}

	for (i = start; i < vhd->spb; i += len) {
		i = bitmap_next_extent(s->map, vhd->spb, i, &len);
		if (i == vhd->spb)
			break;
		s->nextents++;
	}

	off   = vhd_sectors_to_bytes(blk + vhd->bm_secs + start);
	size  = vhd_sectors_to_bytes(end - start);
	avail = size;
	if (off + (off64_t)size > c->child_end)
		avail = (c->child_end > off ? c->child_end - off : 0);

	if (avail) {
		err = vhd_pread(vhd, s->data + vhd_sectors_to_bytes(start),
				avail, off);
		if (err)
			return err;
	}
	memset(s->data + vhd_sectors_to_bytes(start) + avail, 0, size - avail);

	s->last = end;
	return count;
}

/* Zero the data buffer outside of the sectors set in the child bitmap */
static void
coalesce_zero_holes(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	uint32_t i, len, prev, spb = c->child->spb;

	for (i = 0, prev = 0; i < spb; i += len) {
		i = bitmap_next_run(s->map, spb, i, &len);
		memset(s->data + vhd_sectors_to_bytes(prev), 0,
		       vhd_sectors_to_bytes(i - prev));
		prev = i + len;
	}
}

/* Write each run of the child block at the given parent sector */
static int
coalesce_write_runs(struct coalesce_ctx *c, struct coalesce_slot *s,
		    int (*write_run)(struct coalesce_ctx *, char *,
				     uint64_t, uint32_t),
		    uint64_t base)
{
	int err;
	uint32_t i, len, spb = c->child->spb;

	for (i = 0; i < spb; i += len) {
		i = bitmap_next_run(s->map, spb, i, &len);
		if (i == spb)
			break;

		err = write_run(c, s->data + vhd_sectors_to_bytes(i),
				base + i, len);
		if (err)
			return err;
	}

	return 0;
}

/* What a merged extent keeps of the parent in the gaps between runs */
enum coalesce_keep {
	COALESCE_KEEP_NONE,     /* new parent block: zeros */
	COALESCE_KEEP_MAP,      /* the sectors set in the parent bitmap */
	COALESCE_KEEP_ALL,      /* every sector: raw, fixed or full parent */
};

typedef int (*coalesce_io_fn)(struct coalesce_ctx *, char *,
			      uint64_t, uint32_t);

static inline int
coalesce_keep_sector(int keep, const char *pmap, uint32_t i)
{
	return keep == COALESCE_KEEP_ALL ||
		(keep == COALESCE_KEEP_MAP && test_bit(pmap, i));
}

/*
 * Write the child block at the given parent sector as extents (see
 * COALESCE_MERGE_GAP). The sectors of the gaps that the parent must keep
 * are read from it first, in one I/O per extent, the others are zeroed.
 * Rewriting them with their own contents leaves the parent consistent
 * whenever the write gets interrupted, and the zeroed ones stay clear in
 * the parent bitmap.
 */
static int
coalesce_write_extents(struct coalesce_ctx *c, struct coalesce_slot *s,
		       int keep, const char *pmap,
		       coalesce_io_fn read_run, coalesce_io_fn write_run,
		       uint64_t base)
{
	int err;
	char *data;
	uint32_t i, j, len, end, first, last, spb = c->child->spb;

	for (i = 0; i < spb; i += len) {
		i = bitmap_next_extent(s->map, spb, i, &len);
		if (i == spb)
			break;
		end = i + len;

		/* the span of the parent sectors to keep in the gaps */
		first = end;
		last  = i;
		for (j = i; j < end; j++) {
			if (test_bit(s->map, j) ||
			    !coalesce_keep_sector(keep, pmap, j))
				continue;
			if (first == end)
				first = j;
			last = j + 1;
		}

		if (first < last) {
			err = read_run(c, s->pdata + vhd_sectors_to_bytes(first),
				       base + first, last - first);
			if (err)
				return err;
		}

		for (j = i; j < end; j++) {
			if (test_bit(s->map, j))
				continue;
			data = s->data + vhd_sectors_to_bytes(j);
			if (coalesce_keep_sector(keep, pmap, j))
				memcpy(data, s->pdata + vhd_sectors_to_bytes(j),
				       VHD_SECTOR_SIZE);
			else
				memset(data, 0, VHD_SECTOR_SIZE);
		}

		err = write_run(c, s->data + vhd_sectors_to_bytes(i),
				base + i, len);
		if (err)
			return err;
	}

	return 0;
}

static int
__raw_io_read(int fd, char *buf, uint64_t sec, uint32_t secs)
{
	ssize_t ret;

	errno = 0;
	ret = pread(fd, buf, vhd_sectors_to_bytes(secs),
		    (off64_t)vhd_sectors_to_bytes(sec));
	if (ret == vhd_sectors_to_bytes(secs))
		return 0;

	printf("raw parent: read of 0x%"PRIx64" at 0x%08"PRIx64" returned %zd, "
	       "errno: %d\n", vhd_sectors_to_bytes(secs),
	       vhd_sectors_to_bytes(sec), ret, -errno);
	return (errno ? -errno : -EIO);
}

/* Raw or fixed parent: sec is the virtual sector */
static int
coalesce_read_run_linear(struct coalesce_ctx *c, char *buf,
			 uint64_t sec, uint32_t secs)
{
	if (!c->parent->file)
		return __raw_io_read(c->parent_fd, buf, sec, secs);

	return vhd_pread(c->parent, buf, vhd_sectors_to_bytes(secs),
			 vhd_sectors_to_bytes(sec));
}

/* Raw or fixed parent: sec is the virtual sector */
static int
coalesce_write_run_linear(struct coalesce_ctx *c, char *buf,
			  uint64_t sec, uint32_t secs)
{
	if (!c->parent->file)
		return __raw_io_write(c->parent_fd, buf, sec, secs);

	return vhd_pwrite(c->parent, buf, vhd_sectors_to_bytes(secs),
			  vhd_sectors_to_bytes(sec));
}

/* Dynamic parent with a different block size: generic slow path */
static int
coalesce_write_run_io(struct coalesce_ctx *c, char *buf,
		      uint64_t sec, uint32_t secs)
{
	return vhd_io_write(c->parent, buf, sec, secs);
}

/* Dynamic parent: sec is the sector in the parent file */
static int
coalesce_read_run_block(struct coalesce_ctx *c, char *buf,
			uint64_t sec, uint32_t secs)
{
	return vhd_pread(c->parent, buf, vhd_sectors_to_bytes(secs),
			 vhd_sectors_to_bytes(sec));
}

/* Dynamic parent: sec is the sector in the parent file */
static int
coalesce_write_run_block(struct coalesce_ctx *c, char *buf,
			 uint64_t sec, uint32_t secs)
{
	return vhd_pwrite(c->parent, buf, vhd_sectors_to_bytes(secs),
			  vhd_sectors_to_bytes(sec));
}

/*
 * Allocate a parent block at the cached end of data and write its
 * bitmap and data, along with the trailing footer for a file, before
 * pointing the BAT to it.
 */
static int
coalesce_alloc_parent_block(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	int err, runs, flush, zero_range;
	off64_t off;
	char *start;
	size_t size;
	uint64_t max;
	uint32_t gap, spp, secs;
	struct coalesce_bat_entry *e;
	vhd_context_t *parent = c->parent;

	spp = getpagesize() >> VHD_SECTOR_SHIFT;

	/* reserve the block at the end of data */
	pthread_mutex_lock(&c->lock);
	off = c->parent_eod;
	max = off >> VHD_SECTOR_SHIFT;

	/* data region of segment should begin on page boundary */
	gap = 0;
	if ((max + parent->bm_secs) % spp) {
		gap  = spp - ((max + parent->bm_secs) % spp);
		max += gap;
	}

	if (max <= UINT32_MAX)
		c->parent_eod = vhd_sectors_to_bytes(max + parent->bm_secs +
						     parent->spb);
	zero_range = c->zero_range;
	pthread_mutex_unlock(&c->lock);

	if (max > UINT32_MAX)
		return -EIO;

	memset(s->bitmap - vhd_sectors_to_bytes(gap), 0,
	       vhd_sectors_to_bytes(gap));
	memcpy(s->bitmap, s->map, c->bm_bytes);
	start = s->bitmap - vhd_sectors_to_bytes(gap);

	/*
	 * With sparse writes, leave the unwritten sectors unallocated in
	 * the file, otherwise zero them without writing them if possible.
	 */
	runs = (!bitmap_full(s->map, parent->spb) &&
		(c->sparse ||
		 (zero_range && s->nextents <= COALESCE_ZERO_MAX_RUNS)));

	if (runs && !c->sparse) {
		err = vhd_zero_range(parent, off,
				     vhd_sectors_to_bytes(gap + parent->bm_secs +
							  parent->spb),
				     false);
		if (err == -EOPNOTSUPP) {
			/* the zeros would be written: write them with the data */
			pthread_mutex_lock(&c->lock);
			c->zero_range = 0;
			pthread_mutex_unlock(&c->lock);
			runs = 0;
		} else if (err)
			return err;
	}

	if (runs) {
		err = vhd_pwrite(parent, start,
				 vhd_sectors_to_bytes(gap + parent->bm_secs), off);
		if (err)
			return err;

		/* sparse: leave the gaps unallocated, otherwise zeroed */
		if (c->sparse)
			err = coalesce_write_runs(c, s, coalesce_write_run_block,
						  max + parent->bm_secs);
		else
			err = coalesce_write_extents(c, s, COALESCE_KEEP_NONE,
						     NULL, NULL,
						     coalesce_write_run_block,
						     max + parent->bm_secs);
		if (err)
			return err;

		if (!parent->is_block) {
			err = vhd_pwrite(parent,
					 s->data + vhd_sectors_to_bytes(parent->spb),
					 sizeof(vhd_footer_t),
					 vhd_sectors_to_bytes(max + parent->bm_secs +
							      parent->spb));
			if (err)
				return err;
		}
	} else {
		coalesce_zero_holes(c, s);

		secs = gap + parent->bm_secs + parent->spb;
		size = vhd_sectors_to_bytes(secs);
		if (!parent->is_block)
			size += sizeof(vhd_footer_t);

		err = vhd_pwrite(parent, start, size, off);
		if (err)
			return err;
	}

	pthread_mutex_lock(&c->lock);
	e        = &c->bat_pending[c->nbat_pending++];
	e->block = s->block;
	e->blk   = max;
	e->full  = (vhd_has_batmap(parent) &&
		    bitmap_full(s->bitmap, parent->spb));
	flush    = (c->nbat_pending >= COALESCE_BAT_BATCH);
	c->allocated = 1;
	pthread_mutex_unlock(&c->lock);

	return flush ? coalesce_flush_bat(c) : 0;
}

/* Merge the child block into an allocated parent block */
static int
coalesce_merge_parent_block(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	int err;
	uint32_t i;
	int changed, full;
	vhd_context_t *parent = c->parent;
	uint64_t blk = parent->bat.bat[s->block];

	/* other writers set bits of the same batmap bytes */
	pthread_mutex_lock(&c->lock);
	full = (vhd_has_batmap(parent) &&
		vhd_batmap_test(parent, &parent->batmap, s->block));
	pthread_mutex_unlock(&c->lock);

	/* the parent bitmap tells which gap sectors to keep */
	if (!full) {
		err = vhd_pread(parent, s->parent_map, c->bm_bytes,
				vhd_sectors_to_bytes(blk));
		if (err)
			return err;
	}

	err = coalesce_write_extents(c, s,
				     full ? COALESCE_KEEP_ALL : COALESCE_KEEP_MAP,
				     s->parent_map, coalesce_read_run_block,
				     coalesce_write_run_block,
				     blk + parent->bm_secs);
	if (err || full)
		return err;

	changed = 0;
	for (i = 0; i < (parent->spb >> 3); i++) {
		char merged = s->parent_map[i] | s->map[i];

		if (merged != s->parent_map[i]) {
			s->parent_map[i] = merged;
			changed = 1;
		}
	}

	if (!changed)
		return 0;

	err = vhd_pwrite(parent, s->parent_map, c->bm_bytes,
			 vhd_sectors_to_bytes(blk));
	if (err)
		return err;

	if (vhd_has_batmap(parent) && bitmap_full(s->parent_map, parent->spb)) {
		pthread_mutex_lock(&c->lock);
		vhd_batmap_set(parent, &parent->batmap, s->block);
		c->batmap_dirty = 1;
		pthread_mutex_unlock(&c->lock);
	}

	return 0;
}

/*
 * Reader thread: read the child blocks into the ring of slots, ahead of
 * the writers. Stops after a read error, which a writer gets in the
 * failed slot, or when a writer gives up.
 */
static void *
coalesce_reader(void *arg)
{
	int stop;
	uint32_t n;
	struct coalesce_slot *s;
	struct coalesce_ctx *c = arg;

	for (n = 0; n < c->nblocks; n++) {
		pthread_mutex_lock(&c->lock);
		while (c->busy[n % COALESCE_SLOTS] && !c->stop)
			pthread_cond_wait(&c->cond, &c->lock);
		stop = c->stop;
		pthread_mutex_unlock(&c->lock);
		if (stop)
			break;

		s        = &c->slots[n % COALESCE_SLOTS];
		s->block = c->blocks[n];
		s->count = coalesce_read_child(c, s);

		pthread_mutex_lock(&c->lock);
		c->busy[n % COALESCE_SLOTS] = 1;
		c->produced = n + 1;
		pthread_cond_broadcast(&c->cond);
		pthread_mutex_unlock(&c->lock);

		if (s->count < 0)
			break;
	}

	return NULL;
}

/* Make the reader stop, and wait for it */
static void
coalesce_stop_reader(struct coalesce_ctx *c)
{
	pthread_mutex_lock(&c->lock);
	c->stop = 1;
	pthread_cond_broadcast(&c->cond);
	pthread_mutex_unlock(&c->lock);

	pthread_join(c->reader, NULL);
}

/**
 * Coalesce a child block, read in its slot, into the parent
 *
 * @param[in] c the coalescing state
 * @param[in] s the slot holding the child block
 * @return the number of sectors coalesced or negative errno on failure
 */
static int64_t
vhd_util_coalesce_block(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	int err;
	vhd_context_t *parent = c->parent;
	uint64_t sec = s->block * c->child->spb;

	if (s->count <= 0)
		return s->count;

	if (parent->file &&
	    vhd_sectors_to_bytes(sec + s->last) > parent->footer.curr_size)
		return -ERANGE;

	if (!parent->file || !vhd_type_dynamic(parent))
		err = coalesce_write_extents(c, s, COALESCE_KEEP_ALL, NULL,
					     coalesce_read_run_linear,
					     coalesce_write_run_linear, sec);
	else if (!c->fast)
		err = coalesce_write_runs(c, s, coalesce_write_run_io, sec);
	else if (s->block >= parent->bat.entries)
		err = -ERANGE;
	else if (parent->bat.bat[s->block] == DD_BLK_UNUSED)
		err = coalesce_alloc_parent_block(c, s);
	else
		err = coalesce_merge_parent_block(c, s);

	return err ? err : s->count;
}

/*
 * Writer thread: take the next child block, wait for the reader to fill
 * its slot, merge it into the parent and give the slot back. Stops after
 * the last block, or when any writer fails.
 */
static void *
coalesce_writer(void *arg)
{
	uint32_t n;
	int64_t ret;
	struct coalesce_ctx *c = arg;

	pthread_mutex_lock(&c->lock);
	for (;;) {
		n = c->next;
		if (n >= c->nblocks || c->stop)
			break;
		c->next++;

		while (c->produced <= n && !c->stop)
			pthread_cond_wait(&c->cond, &c->lock);
		if (c->produced <= n)
			break;
		pthread_mutex_unlock(&c->lock);

		ret = vhd_util_coalesce_block(c, &c->slots[n % COALESCE_SLOTS]);

		pthread_mutex_lock(&c->lock);
		if (ret < 0) {
			if (!c->err)
				c->err = ret;
			c->stop = 1;
		} else
			c->coalesced += ret;
		c->busy[n % COALESCE_SLOTS] = 0;
		c->merged++;
		pthread_cond_broadcast(&c->cond);
	}
	pthread_mutex_unlock(&c->lock);

	return NULL;
}

/**
 * Coalesce VHD to its immediate parent
 *
 * @param[in] from the VHD to coalesce
 * @param[in] to the VHD to coalesce to or NULL if raw
 * @param[in] to_fd the raws file to coalesce to or NULL if to is to be used
 * @param[in] sparse whether the parent VHD should be written sparsely
 * @param[in] progess whether to report progress as the operation is being performed
 * @return positive number of sectors coalesced or negative errno in the case of failure
 */
static int64_t
vhd_util_coalesce_onto(vhd_context_t *from,
		       vhd_context_t *to, int to_fd, int sparse, int progress)
{
	int i, pct, last_pct;
	int64_t err;
	int64_t coalesced_size = 0;
	struct coalesce_ctx c;

	err = vhd_get_bat(from);
	if (err)
		return err;

	if (vhd_has_batmap(from)) {
		err = vhd_get_batmap(from);
		if (err)
			return err;
	}

	err = coalesce_ctx_init(&c, from, to, to_fd, sparse);
	if (err)
		return err;

	pthread_mutex_init(&c.lock, NULL);
	pthread_mutex_init(&c.flush_lock, NULL);
	pthread_cond_init(&c.cond, NULL);

	err = -pthread_create(&c.reader, NULL, coalesce_reader, &c);
	if (err)
		goto out_free;

	for (i = 0; i < c.nwriters; i++) {
		err = -pthread_create(&c.writers[i], NULL, coalesce_writer, &c);
		if (err) {
			pthread_mutex_lock(&c.lock);
			c.err  = err;
			c.stop = 1;
			pthread_cond_broadcast(&c.cond);
			pthread_mutex_unlock(&c.lock);
			c.nwriters = i;
			break;
		}
	}

	if (progress) {
		last_pct = -1;
		pthread_mutex_lock(&c.lock);
		while (c.merged < c.nblocks && !c.stop) {
			pct = (int)((int64_t)c.merged * 10000 / c.nblocks);
			if (pct != last_pct) {
				printf("\r%6.2f%%", pct / 100.0);
				fflush(stdout);
				last_pct = pct;
			}
			pthread_cond_wait(&c.cond, &c.lock);
		}
		pthread_mutex_unlock(&c.lock);
	}

	for (i = 0; i < c.nwriters; i++)
		pthread_join(c.writers[i], NULL);

	err            = c.err;
	coalesced_size = c.coalesced;

	if (!err && progress)
		printf("\r100.00%%\n");

	coalesce_stop_reader(&c);
	if (c.fast) {
		int64_t ret = coalesce_ctx_flush(&c);
		if (!err)
			err = ret;
	}
out_free:
	pthread_cond_destroy(&c.cond);
	pthread_mutex_destroy(&c.flush_lock);
	pthread_mutex_destroy(&c.lock);
	coalesce_ctx_free(&c);

	if (err < 0)
		return err;

	return coalesced_size;
}

/**
 * Coalesce the VHD to its immediate parent
 *
 * @param[in] name the name (path) of the VHD to coalesce
 * @param[in] sparse whether the parent VHD should be written sparsely
 * @param[in] progess whether to report progress as the operation is being performed
 * @return positive number of sectors coalesced or negative errno in the case of failure
 */
static int64_t
vhd_util_coalesce_parent(const char *name, int sparse, int progress)
{
	char *pname;
	int64_t err;
	int parent_fd;
	vhd_context_t vhd, parent;

	parent_fd   = -1;
	parent.file = NULL;

	err = vhd_open(&vhd, name, VHD_OPEN_RDONLY);
	if (err) {
		printf("error opening %s: %" PRId64 "\n", name, err);
		return err;
	}

	if (vhd.footer.type != HD_TYPE_DIFF) {
		printf("coalescing of non-differencing disks is not supported\n");
		vhd_close(&vhd);
		return -EINVAL;
	}

	err = vhd_parent_locator_get(&vhd, &pname);
	if (err) {
		printf("error finding %s parent: %" PRId64 "\n", name, err);
		vhd_close(&vhd);
		return err;
	}

	if (vhd_parent_raw(&vhd)) {
		parent_fd = open_optional_odirect(pname, O_RDWR | O_DIRECT | O_LARGEFILE, 0644);
		if (parent_fd == -1) {
			err = -errno;
			printf("failed to open parent %s: %" PRId64 "\n", pname, err);
			free(pname);
			vhd_close(&vhd);
			return err;
		}
	} else {
		int flags = (sparse ? VHD_OPEN_IO_WRITE_SPARSE : 0);
		if (sparse) printf("opening for sparse writes\n");
		err = vhd_open(&parent, pname, VHD_OPEN_RDWR | flags);
		if (err) {
			printf("error opening %s: %" PRId64 "\n", pname, err);
			free(pname);
			vhd_close(&vhd);
			return err;
		}
	}

	err = vhd_util_coalesce_onto(&vhd, &parent, parent_fd, sparse, progress);

	free(pname);
	vhd_close(&vhd);
	if (parent.file)
		vhd_close(&parent);
	else
		close(parent_fd);
	return err;
}

int
vhd_util_coalesce(int argc, char **argv)
{
	char *name;
	int c, progress, sparse;
	int64_t result;

	name        = NULL;
	sparse      = 0;
	progress    = 0;

	if (!argc || !argv)
		goto usage;

	optind = 0;
	while ((c = getopt(argc, argv, "n:o:a:x:sph")) != -1) {
		switch (c) {
		case 'n':
			name = optarg;
			break;
		case 's':
			sparse = 1;
			break;
		case 'p':
			progress = 1;
			break;
		case 'h':
		default:
			goto usage;
		}
	}

	if (!name || optind != argc)
		goto usage;

	result = vhd_util_coalesce_parent(name, sparse, progress);

	if (result < 0) {
		/* -ve errors will be in range for int */
		printf("error coalescing: %d\n", (int)result);
		return result;
	}

	printf("Coalesced %" PRId64 " sectors", result);
	return 0;

usage:
	printf("options: <-n name> "
	       "[-s sparse] [-p progress] "
	       "[-h help]\n");
	return -EINVAL;
}

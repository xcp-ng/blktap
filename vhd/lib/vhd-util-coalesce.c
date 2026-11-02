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
 * A new parent block holding up to this many runs of the child is zeroed
 * with vhd_zero_range() before writing the runs; above, writing the whole
 * block with its holes zeroed in a single write is cheaper. So it is when
 * zeroing a range means writing zeros: a file system without
 * FALLOC_FL_ZERO_RANGE, or a block device without write zeroes, for which
 * the kernel writes zero pages.
 */
#define COALESCE_ZERO_MAX_RUNS 16

/* Child blocks read ahead while the parent is being written */
#define COALESCE_SLOTS 4

/* New parent blocks whose BAT entries are written together */
#define COALESCE_BAT_BATCH 64

/* A child block, as read by the reader thread */
struct coalesce_slot {
	uint64_t       block;
	int64_t        count;       /* sectors set, or negative errno */
	uint32_t       last;        /* end of the last run */
	uint32_t       nruns;       /* runs of set sectors */

	char          *map;         /* child bitmap */
	/* [pad][bitmap][data][footer], written as one on allocation */
	char          *buf;
	char          *bitmap;
	char          *data;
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
 * uses the child, the main thread only the parent.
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

	char          *parent_map;

	/* allocated child blocks, by offset in the child file */
	uint32_t      *blocks;
	uint32_t       nblocks;

	struct coalesce_slot slots[COALESCE_SLOTS];
	pthread_t      reader;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	uint32_t       produced;    /* slots filled by the reader */
	uint32_t       consumed;    /* slots released by the writer */
	int            stop;        /* the writer gave up */

	int            allocated;
	int            batmap_dirty;

	/* new parent blocks whose BAT entries are not written yet */
	uint32_t       bat_pending;
	uint32_t       bat_first;
	uint32_t       bat_last;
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
		free(c->slots[i].buf);
		c->slots[i].map = c->slots[i].buf = NULL;
	}
	free(c->parent_map);
	free(c->blocks);
	c->parent_map = NULL;
	c->blocks     = NULL;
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

	err = posix_memalign((void **)&c->parent_map, 4096, c->bm_bytes);
	if (err)
		goto fail;

	size = vhd_sectors_to_bytes(c->pad_secs + bm_secs + child->spb + 1);
	for (i = 0; i < COALESCE_SLOTS; i++) {
		s = &c->slots[i];

		err = posix_memalign((void **)&s->map, 4096, c->bm_bytes);
		if (err)
			goto fail;

		err = posix_memalign((void **)&s->buf, 4096, size);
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
static int
coalesce_flush_bat(struct coalesce_ctx *c)
{
	int err;

	if (!c->bat_pending)
		return 0;

	/* data and bitmaps first */
	if (fdatasync(c->parent->fd))
		return -errno;

	err = vhd_write_bat_range(c->parent, c->bat_first, c->bat_last);
	if (err)
		return err;

	c->bat_pending = 0;
	return 0;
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

	count    = 0;
	s->nruns = 0;
	start = bitmap_next_run(s->map, vhd->spb, 0, &len);
	if (start == vhd->spb)
		return 0;

	for (i = start, end = start; i < vhd->spb; i += len) {
		i = bitmap_next_run(s->map, vhd->spb, i, &len);
		if (i == vhd->spb)
			break;
		count += len;
		s->nruns++;
		end    = i + len;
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
	int err, runs;
	off64_t off;
	char *start;
	size_t size;
	uint64_t max;
	uint32_t gap, spp, secs;
	vhd_context_t *parent = c->parent;

	spp = getpagesize() >> VHD_SECTOR_SHIFT;
	off = c->parent_eod;
	max = off >> VHD_SECTOR_SHIFT;

	/* data region of segment should begin on page boundary */
	gap = 0;
	if ((max + parent->bm_secs) % spp) {
		gap  = spp - ((max + parent->bm_secs) % spp);
		max += gap;
	}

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
		 (c->zero_range && s->nruns <= COALESCE_ZERO_MAX_RUNS)));

	if (runs && !c->sparse) {
		err = vhd_zero_range(parent, off,
				     vhd_sectors_to_bytes(gap + parent->bm_secs +
							  parent->spb),
				     false);
		if (err == -EOPNOTSUPP) {
			/* the zeros would be written: write them with the data */
			c->zero_range = 0;
			runs = 0;
		} else if (err)
			return err;
	}

	if (runs) {
		err = vhd_pwrite(parent, start,
				 vhd_sectors_to_bytes(gap + parent->bm_secs), off);
		if (err)
			return err;

		err = coalesce_write_runs(c, s, coalesce_write_run_block,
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

	c->allocated   = 1;
	c->parent_eod  = vhd_sectors_to_bytes(max + parent->bm_secs + parent->spb);

	parent->bat.bat[s->block] = max;
	if (!c->bat_pending || s->block < c->bat_first)
		c->bat_first = s->block;
	if (!c->bat_pending || s->block > c->bat_last)
		c->bat_last = s->block;
	if (++c->bat_pending >= COALESCE_BAT_BATCH) {
		err = coalesce_flush_bat(c);
		if (err)
			return err;
	}

	if (vhd_has_batmap(parent) && bitmap_full(s->bitmap, parent->spb)) {
		vhd_batmap_set(parent, &parent->batmap, s->block);
		c->batmap_dirty = 1;
	}

	return 0;
}

/* Merge the child block into an allocated parent block */
static int
coalesce_merge_parent_block(struct coalesce_ctx *c, struct coalesce_slot *s)
{
	int err;
	uint32_t i;
	int changed;
	vhd_context_t *parent = c->parent;
	uint64_t blk = parent->bat.bat[s->block];
	int full = (vhd_has_batmap(parent) &&
		    vhd_batmap_test(parent, &parent->batmap, s->block));

	err = coalesce_write_runs(c, s, coalesce_write_run_block,
				  blk + parent->bm_secs);
	if (err || full)
		return err;

	err = vhd_pread(parent, c->parent_map, c->bm_bytes,
			vhd_sectors_to_bytes(blk));
	if (err)
		return err;

	changed = 0;
	for (i = 0; i < (parent->spb >> 3); i++) {
		char merged = c->parent_map[i] | s->map[i];

		if (merged != c->parent_map[i]) {
			c->parent_map[i] = merged;
			changed = 1;
		}
	}

	if (!changed)
		return 0;

	err = vhd_pwrite(parent, c->parent_map, c->bm_bytes,
			 vhd_sectors_to_bytes(blk));
	if (err)
		return err;

	if (vhd_has_batmap(parent) && bitmap_full(c->parent_map, parent->spb)) {
		vhd_batmap_set(parent, &parent->batmap, s->block);
		c->batmap_dirty = 1;
	}

	return 0;
}

/*
 * Reader thread: read the child blocks into the ring of slots, ahead of
 * the writer. Stops after a read error, which the writer gets in the
 * failed slot, or when the writer gives up.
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
		while (n - c->consumed >= COALESCE_SLOTS && !c->stop)
			pthread_cond_wait(&c->cond, &c->lock);
		stop = c->stop;
		pthread_mutex_unlock(&c->lock);
		if (stop)
			break;

		s        = &c->slots[n % COALESCE_SLOTS];
		s->block = c->blocks[n];
		s->count = coalesce_read_child(c, s);

		pthread_mutex_lock(&c->lock);
		c->produced = n + 1;
		pthread_cond_broadcast(&c->cond);
		pthread_mutex_unlock(&c->lock);

		if (s->count < 0)
			break;
	}

	return NULL;
}

/* Wait for the reader to fill the slot of the n-th child block */
static struct coalesce_slot *
coalesce_get_slot(struct coalesce_ctx *c, uint32_t n)
{
	pthread_mutex_lock(&c->lock);
	while (c->produced <= n)
		pthread_cond_wait(&c->cond, &c->lock);
	pthread_mutex_unlock(&c->lock);

	return &c->slots[n % COALESCE_SLOTS];
}

/* Give the slot of the n-th child block back to the reader */
static void
coalesce_put_slot(struct coalesce_ctx *c, uint32_t n)
{
	pthread_mutex_lock(&c->lock);
	c->consumed = n + 1;
	pthread_cond_broadcast(&c->cond);
	pthread_mutex_unlock(&c->lock);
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
		err = coalesce_write_runs(c, s, coalesce_write_run_linear, sec);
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
	uint32_t n;
	int pct, last_pct;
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
	pthread_cond_init(&c.cond, NULL);

	err = -pthread_create(&c.reader, NULL, coalesce_reader, &c);
	if (err)
		goto out_free;

	last_pct = -1;
	for (n = 0; n < c.nblocks; n++) {
		if (progress) {
			pct = (int)((int64_t)n * 10000 / c.nblocks);
			if (pct != last_pct) {
				printf("\r%6.2f%%", pct / 100.0);
				fflush(stdout);
				last_pct = pct;
			}
		}
		err = vhd_util_coalesce_block(&c, coalesce_get_slot(&c, n));
		if (err < 0)
			goto out;

		coalesce_put_slot(&c, n);
		coalesced_size += err;
	}

	err = 0;

	if (progress)
		printf("\r100.00%%\n");

out:
	coalesce_stop_reader(&c);
	if (c.fast) {
		int64_t ret = coalesce_ctx_flush(&c);
		if (!err)
			err = ret;
	}
out_free:
	pthread_cond_destroy(&c.cond);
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

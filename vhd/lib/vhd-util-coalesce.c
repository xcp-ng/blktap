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

#include "libvhd.h"
#include "canonpath.h"

/*
 * A new parent block holding up to this many runs of the child is zeroed
 * with vhd_zero_range() before writing the runs; above, writing the whole
 * block with its holes zeroed in a single write is cheaper.
 */
#define COALESCE_ZERO_MAX_RUNS 16

/*
 * Coalescing state, set up once and reused for every block.
 *
 * Writing to a dynamic parent through vhd_io_write() costs, for every
 * contiguous run of sectors, a parent bitmap read and write, a full BAT
 * scan to find the end of data and a footer rewrite, plus a full BAT
 * (and batmap) rewrite whenever a block gets allocated or filled.
 * Instead, a dynamic parent with the same block size as the child is
 * updated here one block at a time: the end of data is cached, only
 * the modified BAT sector is written and the batmap is flushed once at
 * the end. A crash midway leaves the parent consistent: data and
 * bitmaps reach the disk before the BAT entry pointing to them, and a
 * batmap bit left unset only costs a bitmap lookup.
 */
struct coalesce_ctx {
	vhd_context_t *child;
	vhd_context_t *parent;      /* parent->file is NULL if raw */
	int            parent_fd;   /* raw parent */
	int            sparse;
	int            fast;        /* per-block merge into dynamic parent */

	off64_t        child_end;   /* child footer offset */
	off64_t        parent_eod;  /* parent end of data, cached */
	uint32_t       pad_secs;    /* room for the alignment gap */
	uint32_t       bm_bytes;

	char          *child_map;
	char          *parent_map;
	/* [pad][bitmap][data][footer], written as one on allocation */
	char          *buf;
	char          *bitmap;
	char          *data;

	uint32_t       nruns;       /* runs of set sectors in the child block */

	int            allocated;
	int            batmap_dirty;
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

static int
coalesce_ctx_init(struct coalesce_ctx *c, vhd_context_t *child,
		  vhd_context_t *parent, int parent_fd, int sparse)
{
	int err;
	size_t size;
	uint32_t bm_secs, spp;
	vhd_footer_t *footer;

	memset(c, 0, sizeof(*c));
	c->child     = child;
	c->parent    = parent;
	c->parent_fd = parent_fd;
	c->sparse    = sparse;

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

	err = posix_memalign((void **)&c->child_map, 4096, c->bm_bytes);
	if (err)
		goto fail;

	err = posix_memalign((void **)&c->parent_map, 4096, c->bm_bytes);
	if (err)
		goto fail;

	size = vhd_sectors_to_bytes(c->pad_secs + bm_secs + child->spb + 1);
	err  = posix_memalign((void **)&c->buf, 4096, size);
	if (err)
		goto fail;

	c->bitmap = c->buf + vhd_sectors_to_bytes(c->pad_secs);
	c->data   = c->bitmap + c->bm_bytes;

	if (c->fast) {
		/* trailing footer written along with each allocated block */
		footer = (vhd_footer_t *)(c->data +
					  vhd_sectors_to_bytes(child->spb));
		memcpy(footer, &parent->footer, sizeof(*footer));
		footer->checksum = vhd_checksum_footer(footer);
		vhd_footer_out(footer);
	}

	return 0;

fail:
	free(c->child_map);
	free(c->parent_map);
	c->child_map = c->parent_map = NULL;
	return -err;
}

static void
coalesce_ctx_free(struct coalesce_ctx *c)
{
	free(c->child_map);
	free(c->parent_map);
	free(c->buf);
}

/*
 * Write back the parent metadata left pending by the per-block merge.
 */
static int
coalesce_ctx_flush(struct coalesce_ctx *c)
{
	int err;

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
coalesce_read_child(struct coalesce_ctx *c, uint64_t block,
		    uint32_t *first, uint32_t *last)
{
	int err;
	off64_t off;
	size_t size, avail;
	uint32_t i, len, start, end, count;
	vhd_context_t *vhd = c->child;
	uint64_t blk = vhd->bat.bat[block];

	if (vhd_has_batmap(vhd) && vhd_batmap_test(vhd, &vhd->batmap, block)) {
		memset(c->child_map, 0, c->bm_bytes);
		memset(c->child_map, 0xff, vhd->spb >> 3);
	} else {
		err = vhd_pread(vhd, c->child_map, c->bm_bytes,
				vhd_sectors_to_bytes(blk));
		if (err)
			return err;
		/* ignore any garbage in the padding of the bitmap */
		memset(c->child_map + (vhd->spb >> 3), 0,
		       c->bm_bytes - (vhd->spb >> 3));
	}

	count    = 0;
	c->nruns = 0;
	start = bitmap_next_run(c->child_map, vhd->spb, 0, &len);
	if (start == vhd->spb)
		return 0;

	for (i = start, end = start; i < vhd->spb; i += len) {
		i = bitmap_next_run(c->child_map, vhd->spb, i, &len);
		if (i == vhd->spb)
			break;
		count += len;
		c->nruns++;
		end    = i + len;
	}

	off   = vhd_sectors_to_bytes(blk + vhd->bm_secs + start);
	size  = vhd_sectors_to_bytes(end - start);
	avail = size;
	if (off + (off64_t)size > c->child_end)
		avail = (c->child_end > off ? c->child_end - off : 0);

	if (avail) {
		err = vhd_pread(vhd, c->data + vhd_sectors_to_bytes(start),
				avail, off);
		if (err)
			return err;
	}
	memset(c->data + vhd_sectors_to_bytes(start) + avail, 0, size - avail);

	*first = start;
	*last  = end;
	return count;
}

/* Zero the data buffer outside of the sectors set in the child bitmap */
static void
coalesce_zero_holes(struct coalesce_ctx *c)
{
	uint32_t i, len, prev, spb = c->child->spb;

	for (i = 0, prev = 0; i < spb; i += len) {
		i = bitmap_next_run(c->child_map, spb, i, &len);
		memset(c->data + vhd_sectors_to_bytes(prev), 0,
		       vhd_sectors_to_bytes(i - prev));
		prev = i + len;
	}
}

/* Write each run of the child block at the given parent sector */
static int
coalesce_write_runs(struct coalesce_ctx *c, int (*write_run)
		    (struct coalesce_ctx *, uint64_t, uint32_t, uint32_t),
		    uint64_t base)
{
	int err;
	uint32_t i, len, spb = c->child->spb;

	for (i = 0; i < spb; i += len) {
		i = bitmap_next_run(c->child_map, spb, i, &len);
		if (i == spb)
			break;

		err = write_run(c, base, i, len);
		if (err)
			return err;
	}

	return 0;
}

/* Raw or fixed parent: base is the first sector of the block */
static int
coalesce_write_run_linear(struct coalesce_ctx *c, uint64_t base,
			  uint32_t i, uint32_t secs)
{
	char *buf = c->data + vhd_sectors_to_bytes(i);

	if (!c->parent->file)
		return __raw_io_write(c->parent_fd, buf, base + i, secs);

	return vhd_pwrite(c->parent, buf, vhd_sectors_to_bytes(secs),
			  vhd_sectors_to_bytes(base + i));
}

/* Dynamic parent with a different block size: generic slow path */
static int
coalesce_write_run_io(struct coalesce_ctx *c, uint64_t base,
		      uint32_t i, uint32_t secs)
{
	return vhd_io_write(c->parent, c->data + vhd_sectors_to_bytes(i),
			    base + i, secs);
}

/* Dynamic parent: base is the parent block data offset in sectors */
static int
coalesce_write_run_block(struct coalesce_ctx *c, uint64_t base,
			 uint32_t i, uint32_t secs)
{
	return vhd_pwrite(c->parent, c->data + vhd_sectors_to_bytes(i),
			  vhd_sectors_to_bytes(secs),
			  vhd_sectors_to_bytes(base + i));
}

/*
 * Allocate a parent block at the cached end of data and write its
 * bitmap and data, along with the trailing footer for a file, before
 * pointing the BAT to it.
 */
static int
coalesce_alloc_parent_block(struct coalesce_ctx *c, uint64_t block)
{
	int err;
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

	memset(c->bitmap - vhd_sectors_to_bytes(gap), 0,
	       vhd_sectors_to_bytes(gap));
	memcpy(c->bitmap, c->child_map, c->bm_bytes);
	start = c->bitmap - vhd_sectors_to_bytes(gap);

	if (!bitmap_full(c->child_map, parent->spb) &&
	    (c->sparse || c->nruns <= COALESCE_ZERO_MAX_RUNS)) {
		/*
		 * With sparse writes, leave the unwritten sectors unallocated
		 * in the file, otherwise zero them without writing them.
		 */
		if (!c->sparse) {
			err = vhd_zero_range(parent, off,
					     vhd_sectors_to_bytes(gap + parent->bm_secs +
								  parent->spb));
			if (err)
				return err;
		}

		err = vhd_pwrite(parent, start,
				 vhd_sectors_to_bytes(gap + parent->bm_secs), off);
		if (err)
			return err;

		err = coalesce_write_runs(c, coalesce_write_run_block,
					  max + parent->bm_secs);
		if (err)
			return err;

		if (!parent->is_block) {
			err = vhd_pwrite(parent,
					 c->data + vhd_sectors_to_bytes(parent->spb),
					 sizeof(vhd_footer_t),
					 vhd_sectors_to_bytes(max + parent->bm_secs +
							      parent->spb));
			if (err)
				return err;
		}
	} else {
		coalesce_zero_holes(c);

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

	parent->bat.bat[block] = max;
	err = vhd_write_bat_entry(parent, block);
	if (err)
		return err;

	if (vhd_has_batmap(parent) && bitmap_full(c->bitmap, parent->spb)) {
		vhd_batmap_set(parent, &parent->batmap, block);
		c->batmap_dirty = 1;
	}

	return 0;
}

/* Merge the child block into an allocated parent block */
static int
coalesce_merge_parent_block(struct coalesce_ctx *c, uint64_t block)
{
	int err;
	uint32_t i;
	int changed;
	vhd_context_t *parent = c->parent;
	uint64_t blk = parent->bat.bat[block];
	int full = (vhd_has_batmap(parent) &&
		    vhd_batmap_test(parent, &parent->batmap, block));

	err = coalesce_write_runs(c, coalesce_write_run_block,
				  blk + parent->bm_secs);
	if (err || full)
		return err;

	err = vhd_pread(parent, c->parent_map, c->bm_bytes,
			vhd_sectors_to_bytes(blk));
	if (err)
		return err;

	changed = 0;
	for (i = 0; i < (parent->spb >> 3); i++) {
		char merged = c->parent_map[i] | c->child_map[i];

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
		vhd_batmap_set(parent, &parent->batmap, block);
		c->batmap_dirty = 1;
	}

	return 0;
}

/**
 * Coalesce a VHD allocation block
 *
 * @param[in] c the coalescing state
 * @param[in] block the allocation block number to coalesce
 * @return the number of sectors coalesced or negative errno on failure
 */
static int64_t
vhd_util_coalesce_block(struct coalesce_ctx *c, uint64_t block)
{
	int err;
	int64_t count;
	uint32_t first, last;
	vhd_context_t *vhd = c->child;
	vhd_context_t *parent = c->parent;
	uint64_t sec = block * vhd->spb;

	if (vhd->bat.bat[block] == DD_BLK_UNUSED)
		return 0;

	count = coalesce_read_child(c, block, &first, &last);
	if (count <= 0)
		return count;

	if (parent->file &&
	    vhd_sectors_to_bytes(sec + last) > parent->footer.curr_size)
		return -ERANGE;

	if (!parent->file || !vhd_type_dynamic(parent))
		err = coalesce_write_runs(c, coalesce_write_run_linear, sec);
	else if (!c->fast)
		err = coalesce_write_runs(c, coalesce_write_run_io, sec);
	else if (block >= parent->bat.entries)
		err = -ERANGE;
	else if (parent->bat.bat[block] == DD_BLK_UNUSED)
		err = coalesce_alloc_parent_block(c, block);
	else
		err = coalesce_merge_parent_block(c, block);

	return err ? err : count;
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

	last_pct = -1;
	for (i = 0; i < from->bat.entries; i++) {
		if (progress) {
			pct = (int)((int64_t)i * 10000 / from->bat.entries);
			if (pct != last_pct) {
				printf("\r%6.2f%%", pct / 100.0);
				fflush(stdout);
				last_pct = pct;
			}
		}
		err = vhd_util_coalesce_block(&c, (uint64_t)i);
		if (err < 0)
			goto out;

		coalesced_size += err;
	}

	err = 0;

	if (progress)
		printf("\r100.00%%\n");

out:
	if (c.fast) {
		int64_t ret = coalesce_ctx_flush(&c);
		if (!err)
			err = ret;
	}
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

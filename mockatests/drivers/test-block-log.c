/*
 * Copyright (c) 2026, Vates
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

/*
 * CBT log driver: the open must fail if the log is too small for the disk
 * (mapping past its end would SIGBUS), and succeed once the log is grown.
 */

#include <stddef.h>
#include <stdarg.h>
#include <setjmp.h>
#include <cmocka.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "test-suites.h"
#include "tapdisk.h"
#include "tapdisk-driver.h"
#include "block-log.h"

extern struct tap_disk tapdisk_log;

#define SECS_1G        ((td_sector_t)(1ULL << 21))  /* 1 GiB in 512B sectors */
#define SECS_2G        ((td_sector_t)(1ULL << 22))

struct log_fixture {
	char               path[64];
	struct tdlog_data  data;
	td_driver_t        driver;
};

static uint64_t
log_file_size(td_sector_t disk_secs)
{
	return bitmap_size(disk_secs * SECTOR_SIZE) +
		sizeof(struct cbt_log_metadata);
}

static void
resize_log_file(const char *path, off_t size)
{
	int fd = open(path, O_RDWR);

	assert_true(fd >= 0);
	assert_int_equal(ftruncate(fd, size), 0);
	close(fd);
}

static int
log_open(struct log_fixture *f, td_sector_t disk_secs)
{
	f->driver.info.size = disk_secs;
	return tapdisk_log.td_open(&f->driver, f->path, NULL, 0);
}

static void
log_close(struct log_fixture *f)
{
	tapdisk_log.td_close(&f->driver);
}

int
block_log_setup(void **state)
{
	struct log_fixture *f = calloc(1, sizeof(*f));
	int fd;

	if (!f)
		return -1;

	strcpy(f->path, "/tmp/test-block-log-XXXXXX");
	fd = mkstemp(f->path);
	if (fd < 0) {
		free(f);
		return -1;
	}
	close(fd);

	f->driver.name = f->path;
	f->driver.data = &f->data;

	*state = f;
	return 0;
}

int
block_log_teardown(void **state)
{
	struct log_fixture *f = *state;

	unlink(f->path);
	free(f);
	return 0;
}

/* Live resize: the disk is grown, then the log */
void
test_block_log_live_resize(void **state)
{
	struct log_fixture *f = *state;

	resize_log_file(f->path, log_file_size(SECS_1G));

	assert_int_equal(log_open(f, SECS_2G), -EINVAL);
	assert_null(f->data.bitmap);

	resize_log_file(f->path, log_file_size(SECS_2G));
	assert_int_equal(log_open(f, SECS_2G), 0);
	assert_non_null(f->data.bitmap);
	log_close(f);
}

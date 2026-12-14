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

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <sys/un.h>
#include "tapdisk-protocol-new.h"
#include <byteswap.h>

#include "debug.h"
#include "tapdisk.h"
#include "tapdisk-log.h"
#include "tapdisk-server.h"
#include "tapdisk-driver.h"
#include "tapdisk-interface.h"
#include "tapdisk-utils.h"
#include "tapdisk-nbdserver.h"
#include "tapdisk-fdreceiver.h"

#include "timeout-math.h"
#include "util.h"

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#define MAX_OPTIONS 32

/* payload of an option: the strings of the protocol are 4096 bytes at most */
#define MAX_OPTION_LEN (64 * 1024)

#define MAX_NBD_EXPORT_NAME_LEN 256

#define MEGABYTES 1024 * 1024

#define MAX_LISTEN_BACKLOG 10

#define NBD_SERVER_NUM_REQS 8

/*
 * Clients of a VBD, its NBD servers together: with NBD_SERVER_CLIENT_MAX_BYTES
 * in flight each, 4 * 32 MiB = 128 MiB, plus the buffers kept between two
 * requests (see NBD_SERVER_KEPT_BUFFER_MAX)
 */
#define NBD_SERVER_MAX_CLIENTS 4

/*
 * The requests must be sector-aligned: see tapdisk_nbdserver_clientcb().
 *
 * The max announced is the size of a VHD block, what a client negotiating
 * the block sizes keeps 8 of in flight. The requests up to 32 MiB are
 * accepted anyway: a client that doesn't negotiate them, like those handed
 * over by xapi-nbd, may assume this default of the protocol.
 */
#define NBD_INFO_BLOCK_SIZE_MIN   512
#define NBD_INFO_BLOCK_SIZE_PREF  4096
#define NBD_INFO_BLOCK_SIZE_MAX   (2 * MEGABYTES)
#define NBD_SERVER_MAX_REQUEST    (32 * MEGABYTES)

/*
 * Bytes of the requests in flight of a client: a request that doesn't fit waits
 * for the others to complete, its header received, the client no longer read.
 * A request with none in flight always fits: one of NBD_SERVER_MAX_REQUEST is
 * alone in flight.
 */
#define NBD_SERVER_CLIENT_MAX_BYTES (32 * MEGABYTES)

/*
 * The reads and writes are queued in parts of 256 KiB, each one a request of the
 * VBD retried on its own. With every other sector allocated, the VHD driver
 * needs one sub-request per KiB: 2048 for 2 MiB, more than its pool of 352, so
 * a request of 2 MiB would be retried whole until it times out. A part needs
 * 256 at most, and the parts in flight complete while the others wait.
 */
#define NBD_SERVER_PART_SIZE      (256 * 1024)
#define NBD_SERVER_MAX_PARTS      (NBD_SERVER_MAX_REQUEST / NBD_SERVER_PART_SIZE)

/* buffers up to this size are kept: NBD_SERVER_NUM_REQS (8) per client => 32 MiB at most */
#define NBD_SERVER_KEPT_BUFFER_MAX (4 * MEGABYTES)

/* FIXME: add a matrix of authorized transitions ? */
#define NBD_CONN_STATE_CONNECTED              (1 << 0)
#define NBD_CONN_STATE_DISCONNECTED           (1 << 1)
#define NBD_CONN_STATE_BLOCK_REQ_RECV         (1 << 2)
#define NBD_CONN_STATE_BLOCK_CMD_STATUS       (1 << 3)
#define NBD_CONN_STATE_BLOCK_CMD_READ         (1 << 4)
#define NBD_CONN_STATE_BLOCK_CMD_WRITE        (1 << 5)
#define NBD_CONN_STATE_BLOCK_CMD_WRITE_DATA   (1 << 6)
#define NBD_CONN_STATE_CLI_RUNNING	()
#define NBD_CONN_STATE_HANDSHAKE              (1 << 7)
#define NBD_CONN_STATE_HSHK_OPT_RECV          (1 << 8)
#define NBD_CONN_STATE_HSHK_OPT_DATA          (1 << 9)

static const uint16_t default_nbd_flags = (NBD_FLAG_FIXED_NEWSTYLE | NBD_FLAG_NO_ZEROES);

/*
 * Server
 */

#define INFO(_f, _a...)            tlog_syslog(TLOG_INFO, "nbd: " _f, ##_a)
#define ERR(_f, _a...)             tlog_syslog(TLOG_WARN, "nbd: " _f, ##_a)
#define BUG() do {						\
		ERR("Aborting");				\
		abort();					\
	} while (0)
#define BUG_ON(_cond)						\
	if (unlikely(_cond)) {					\
		ERR("(%s) = %d", #_cond, _cond);		\
		BUG();						\
	}

struct td_nbdserver_req {
	td_vbd_request_t        vreq;
	char                    id[16];
	uint16_t                flags;
	struct td_iovec         iov;

	/* a read or write larger than a part: see tapdisk_nbdserver_queue_request() */
	td_vbd_request_t        parts[NBD_SERVER_MAX_PARTS];
	struct td_iovec         parts_iov[NBD_SERVER_MAX_PARTS];
	int                     parts_pending;
	int                     parts_error;

	/* data buffer kept between two uses of this request */
	void                   *buf;
	size_t                  buf_size;

	/*
	 * Reply, in the tx_queue of the client until fully sent: tx_hdr_len bytes
	 * of tx_hdr, then tx_len bytes of tx_data. tx_buf is freed with the request.
	 */
	struct list_head        tx_next;
	char                    tx_hdr[sizeof(struct nbd_structured_reply) + sizeof(uint64_t)];
	size_t                  tx_hdr_len;
	void                   *tx_data;
	size_t                  tx_len;
	size_t                  tx_sent;
	void                   *tx_buf;
};

/*
 * Reuses the buffer of the request instead of allocating and freeing one forevery
 * request: it made glibc grow and trim its heap (brk), each time a hypercall in a
 * PV dom0, and halved the throughput.
 */
static void *
nbdreq_buffer_get(td_nbdserver_req_t *req, size_t len)
{
	if (req->buf && req->buf_size >= len)
		return req->buf;
	free(req->buf);
	req->buf = NULL;
	req->buf_size = 0;
	/* posix_memalign returns an error number, not -1 */
	if (posix_memalign(&req->buf, 512, len) != 0) {
		req->buf = NULL;
		return NULL;
	}
	req->buf_size = len;
	return req->buf;
}

/* When the request completes: only the oversized buffers are given back */
static void
nbdreq_buffer_put(td_nbdserver_req_t *req)
{
	if (req->buf_size > NBD_SERVER_KEPT_BUFFER_MAX) {
		free(req->buf);
		req->buf = NULL;
		req->buf_size = 0;
	}
}

/* Whether a request of len bytes fits in NBD_SERVER_CLIENT_MAX_BYTES */
static bool
nbdreq_fits(td_nbdserver_client_t *client, size_t len)
{
	return client->inflight_bytes == 0 ||
	       client->inflight_bytes + len <= NBD_SERVER_CLIENT_MAX_BYTES;
}

static void
nbdreq_init(td_nbdserver_req_t *req)
{
	/* the buffer of the previous use of this request is kept */
	void *buf = req->buf;
	size_t buf_size = req->buf_size;

	memset(req, 0, sizeof(td_nbdserver_req_t));
	req->buf = buf;
	req->buf_size = buf_size;
}

static void tapdisk_nbdserver_tx_drop(td_nbdserver_client_t *client);

int recv_fully_or_fail(int f, void *buf, size_t len) {
	ssize_t res;
	int err = 0;
	while (len > 0) {
		res = recv(f, buf, len, 0);
		if (res > 0) {
			len -= res;
			buf += res;
		} else if (res == 0) {
			/* EOF */
			INFO("Zero return from recv");
			return -1;
		} else {
			err = errno;
			if(err != EAGAIN && err != EINTR) {
				ERR("Read failed: %s", strerror(err));
				break;
			}
			err = 0;
		}
	}

	return -err;
}

int send_fully_or_fail(int f, const void *buf, size_t len) {
	ssize_t res;
	int err = 0;

	while (len > 0) {
		res = send(f, buf, len, 0);
		if (res > 0) {
			len -= res;
			buf += res;
		} else if (res == 0) {
			/* EOF */
			INFO("Zero return from send");
			return -1;
		} else {
			err = errno;
			if(err != EAGAIN && err != EINTR) {
				ERR("Send failed: %s", strerror(err));
				break;
			}
			err = 0;
		}
	}

	return -err;
}

/*
 * Queues len bytes of a handshake reply: they are sent without blocking by
 * tapdisk_nbdserver_tx_flush(), before any transmission reply.
 */
static int
hs_send(td_nbdserver_client_t *client, const void *buf, size_t len)
{
	char *p = realloc(client->hs_out, client->hs_out_len + len);

	if (!p) {
		ERR("Could not allocate a handshake reply");
		return -1;
	}
	memcpy(p + client->hs_out_len, buf, len);
	client->hs_out = p;
	client->hs_out_len += len;
	return 0;
}

/*
 * Receive what is available, without blocking, into buf at offset *got, up to
 * len bytes in total: a request or its payload can arrive in several pieces.
 *
 * Returns 1 when the len bytes are there, 0 to wait for more, -ECONNRESET when
 * the peer closed the connection, or another negative errno.
 */
static int
recv_some(int fd, void *buf, size_t len, size_t *got)
{
	ssize_t rc;

	if (*got == len)
		return 1;

	rc = recv(fd, (char *)buf + *got, len - *got, MSG_DONTWAIT);
	if (rc > 0) {
		*got += rc;
		return *got == len;
	}
	if (rc == 0)
		return -ECONNRESET;
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return 0;
	return -errno;
}

void
free_extents(struct tapdisk_extents *extents)
{
	tapdisk_extent_t *next, *curr_extent = extents->head;
	while (curr_extent) {
		next = curr_extent->next;
		free(curr_extent);
		curr_extent = next;
	}

	free(extents);
}

struct nbd_block_descriptor *
convert_extents_to_block_descriptors (struct tapdisk_extents *extents)
{
    size_t i, nr_extents = extents->count;
    struct nbd_block_descriptor *blocks;
    tapdisk_extent_t *curr_extent = extents->head;

    blocks = calloc (nr_extents, sizeof (struct nbd_block_descriptor));
    if(blocks == NULL) {
	    return NULL;
    }

    for (i = 0; i < nr_extents; ++i) {
      blocks[i].length = htobe32 ((curr_extent->length << SECTOR_SHIFT));
      blocks[i].status_flags = htobe32(curr_extent->flag);
      curr_extent = curr_extent->next;
    }
    return blocks;
}

/*
 * Map a tapdisk error (negative errno) to one of the error values the
 * NBD protocol allows in a reply. They match the Linux errno values.
 */
static uint32_t
tapdisk_nbdserver_errno(int error)
{
	switch (-error) {
	case 0:
	case EPERM:
	case EIO:
	case ENOMEM:
	case EINVAL:
	case ENOSPC:
	case EOVERFLOW:
	case ENOTSUP:
	case ESHUTDOWN:
		return -error;
	default:
		return EIO;
	}
}

/* The header of the final chunk of a structured reply */
static void
nbd_structured_reply_hdr(struct nbd_structured_reply *reply, const char *id,
			 uint16_t type, uint32_t length)
{
	reply->magic = htobe32(NBD_STRUCTURED_REPLY_MAGIC);
	reply->flags = htobe16(NBD_REPLY_FLAG_DONE);
	reply->type = htobe16(type);
	memcpy(&reply->handle, id, sizeof(reply->handle));
	reply->length = htobe32(length);
}

/* A final NBD_REPLY_TYPE_ERROR chunk, without a message, in req->tx_hdr: returns its length */
static size_t
build_structured_reply_error(td_nbdserver_req_t *req, int error)
{
	struct {
		struct nbd_structured_reply reply;
		uint32_t error;
		uint16_t msg_len;
	} __attribute__((__packed__)) chunk;

	_Static_assert(sizeof(chunk) <= sizeof(req->tx_hdr), "tx_hdr too small for an error chunk");

	nbd_structured_reply_hdr(&chunk.reply, req->id, NBD_REPLY_TYPE_ERROR,
				 sizeof(chunk.error) + sizeof(chunk.msg_len));
	chunk.error = htobe32(tapdisk_nbdserver_errno(error));
	chunk.msg_len = 0;
	memcpy(req->tx_hdr, &chunk, sizeof(chunk));
	return sizeof(chunk);
}

/*
 * The structured reply of a block status request, in a buffer allocated in *buf:
 * the header, the context ID and the block descriptors. Returns its length, or -1.
 */
static ssize_t
build_structured_reply_block_status(const char *id, struct tapdisk_extents *extents, void **buf)
{
	struct nbd_structured_reply reply;
	struct nbd_block_descriptor *blocks;
	size_t blocks_len = extents->count * sizeof(struct nbd_block_descriptor);
	uint32_t context_id = htobe32(base_allocation_id);
	size_t len = sizeof(reply) + sizeof(context_id) + blocks_len;
	char *p;

	blocks = convert_extents_to_block_descriptors(extents);
	if (!blocks) {
		ERR("Could not allocate blocks for extents");
		return -1;
	}

	p = malloc(len);
	if (!p) {
		ERR("Could not allocate the block status reply");
		free(blocks);
		return -1;
	}

	nbd_structured_reply_hdr(&reply, id, NBD_REPLY_TYPE_BLOCK_STATUS,
				 sizeof(context_id) + blocks_len);
	memcpy(p, &reply, sizeof(reply));
	memcpy(p + sizeof(reply), &context_id, sizeof(context_id));
	memcpy(p + sizeof(reply) + sizeof(context_id), blocks, blocks_len);
	free(blocks);

	*buf = p;
	return len;
}

td_nbdserver_req_t *
tapdisk_nbdserver_alloc_request(td_nbdserver_client_t *client)
{
	td_nbdserver_req_t *req = NULL;
	int pending;

	ASSERT(client);

	pthread_mutex_lock(&client->mutex);
	if (likely(client->n_reqs_free))
		req = client->reqs_free[--client->n_reqs_free];
	pthread_mutex_unlock(&client->mutex);

	pending = tapdisk_nbdserver_reqs_pending(client);
	pthread_mutex_lock(&client->mutex);
	if (pending > client->max_used_reqs)
		client->max_used_reqs = pending;

	if (unlikely(client->n_reqs_free == 0)) {
		/* last free request, mask the events */
		tapdisk_server_mask_event(client->client_event_id, 1);
	}
	pthread_mutex_unlock(&client->mutex);

	return req;
}

static int
send_fixed_option_reply(td_nbdserver_client_t *client, uint32_t option, uint32_t reply)
{
	struct nbd_fixed_new_option_reply fixed_new_option_reply;

	fixed_new_option_reply.magic = htobe64(NBD_REP_MAGIC);
	fixed_new_option_reply.option = htobe32(option);
	fixed_new_option_reply.reply = htobe32(reply);
	fixed_new_option_reply.replylen = htobe32(0);

	int rc = hs_send(client, &fixed_new_option_reply, sizeof(fixed_new_option_reply));
	if(rc < 0) {
		ERR("Failed to send new_option_reply");
		return -1;
	}
	return 0;
}

static int
send_nbd_rep_server(td_nbdserver_client_t *client, const char *name, int namelen)
{
	struct nbd_fixed_new_option_reply *reply;
	struct nbd_fixed_new_option_rep_server *rep;
	int 	rc;
	size_t 	size =
		sizeof(struct nbd_fixed_new_option_reply) +
		sizeof(struct nbd_fixed_new_option_rep_server) +
		namelen;

	reply = malloc(size);
	if (!reply) {
		ERR("Failed to allocate memory for NBD_REP_SERVER");
		goto fail;
	}
	reply->magic = htobe64(NBD_REP_MAGIC);
	reply->option = htobe32(NBD_OPT_LIST);
	reply->reply = htobe32(NBD_REP_SERVER);
	reply->replylen = htobe32(sizeof(struct nbd_fixed_new_option_rep_server) + namelen);
	rep = (struct nbd_fixed_new_option_rep_server *)reply->data;
	rep->namelen = htobe32(namelen);
	memcpy(rep->name, name, namelen);
	rc = hs_send(client, reply, size);
	if(rc < 0) {
		ERR("Failed to send NBD_REP_SERVER");
		goto fail2;
	}
	free(reply);
	return 0;

fail2:
	free(reply);
fail:
	return -1;
}

static void
tapdisk_nbdserver_set_free_request(td_nbdserver_client_t *client,
		td_nbdserver_req_t *req)
{
	ASSERT(client);
	ASSERT(req);
	BUG_ON(client->n_reqs_free >= client->n_reqs);

	client->reqs_free[client->n_reqs_free++] = req;
}

static void
tapdisk_nbdserver_resume_cb(event_id_t id, char mode, void *data)
{
	td_nbdserver_client_t *client = data;

	tapdisk_server_unregister_event(client->resume_event_id);
	client->resume_event_id = -1;

	/* unpause resumes it */
	if (client->hdr_held && !client->paused && client->client_event_id >= 0)
		tapdisk_nbdserver_clientcb(client->client_event_id,
					   SCHEDULER_POLL_READ_FD, client);
}

/*
 * Processes the held request header at the next round of the scheduler: the
 * client event can't, the socket may have nothing more to read.
 */
static void
tapdisk_nbdserver_resume(td_nbdserver_client_t *client)
{
	if (client->resume_event_id >= 0 || client->paused ||
	    client->client_event_id < 0)
		return;

	client->resume_event_id = tapdisk_server_register_event(
			SCHEDULER_POLL_TIMEOUT, -1, TV_ZERO,
			tapdisk_nbdserver_resume_cb, client);
	if (client->resume_event_id < 0) {
		ERR("Error registering the resume event of a client: %d",
		    client->resume_event_id);
		client->resume_event_id = -1;
	}
}

void
tapdisk_nbdserver_free_request(td_nbdserver_client_t *client,
			       td_nbdserver_req_t *req, bool free_client_if_dead)
{
	pthread_mutex_lock(&client->mutex);
	tapdisk_nbdserver_set_free_request(client, req);
	client->inflight_bytes -= (size_t)req->iov.secs << SECTOR_SHIFT;

	/* the held request may fit now: see nbdreq_fits() */
	if (unlikely(client->hdr_held))
		tapdisk_nbdserver_resume(client);
	/* after NBD_CMD_DISC, nothing more is read: the client stays masked */
	else if (unlikely(client->n_reqs_free == (client->n_reqs / 4)) && !client->paused &&
	    client->conn_state != NBD_CONN_STATE_DISCONNECTED) {
		/* free requests, unmask the events */
		tapdisk_server_mask_event(client->client_event_id, 0);
	}
	pthread_mutex_unlock(&client->mutex);

	if (unlikely(free_client_if_dead &&
		     client->dead &&
		     !tapdisk_nbdserver_reqs_pending(client))) {
		td_nbdserver_t *server = client->server;
		pthread_mutex_lock(&server->mutex);
		tapdisk_nbdserver_free_client(client);
		pthread_mutex_unlock(&server->mutex);
	}
}

static void
tapdisk_nbdserver_reqs_free(td_nbdserver_client_t *client)
{
	if (client->reqs) {
		int i;

		for (i = 0; i < client->n_reqs; i++)
			free(client->reqs[i].buf);
		free(client->reqs);
		client->reqs = NULL;
	}

	if (client->iovecs) {
		free(client->iovecs);
		client->iovecs = NULL;
	}

	if (client->reqs_free) {
		free(client->reqs_free);
		client->reqs_free = NULL;
	}
}

static int
send_info_export(td_nbdserver_client_t *client, uint32_t option, uint32_t reply, uint16_t info, uint64_t exportsize,
		  uint16_t flags)
{
	struct nbd_fixed_new_option_reply fixed_new_option_reply;
	struct nbd_fixed_new_option_reply_info_export export;

	fixed_new_option_reply.magic = htobe64 (NBD_REP_MAGIC);
	fixed_new_option_reply.option = htobe32 (option);
	fixed_new_option_reply.reply = htobe32 (reply);
	fixed_new_option_reply.replylen = htobe32 (sizeof(export));

	export.info = htobe16 (info);
	export.exportsize = htobe64 (exportsize);
	export.eflags = htobe16 (flags);

	int rc = hs_send(client, &fixed_new_option_reply, sizeof(fixed_new_option_reply));
	if(rc < 0) {
		ERR("Failed to send new_option_reply");
		return -1;
	}

	rc = hs_send(client, &export, sizeof(export));
	if(rc < 0) {
		ERR("Failed to send info export");
		return -1;
	}

	return 0;
}

int
send_info_block_size (td_nbdserver_client_t *client, uint32_t option, uint32_t reply, uint16_t info,
		      uint32_t min_block_size, uint32_t preferred_block_size,
		      uint32_t max_block_size)
{
	struct nbd_fixed_new_option_reply fixed_new_option_reply;
	struct nbd_fixed_new_option_reply_info_block_size block_info;

	fixed_new_option_reply.magic    = htobe64 (NBD_REP_MAGIC);
	fixed_new_option_reply.option   = htobe32 (option);
	fixed_new_option_reply.reply    = htobe32 (reply);
	fixed_new_option_reply.replylen = htobe32 (sizeof (block_info));

	block_info.info                 = htobe16 (info);
	block_info.min_block_size       = htobe32(min_block_size);
	block_info.preferred_block_size = htobe32(preferred_block_size);
	block_info.max_block_size       = htobe32(max_block_size);

	int rc = hs_send(client, &fixed_new_option_reply, sizeof(fixed_new_option_reply));
	if (rc < 0) {
		ERR("Failed to send new_option_reply");
		return -1;
	}

	rc = hs_send(client, &block_info, sizeof(block_info));
	if (rc < 0) {
		ERR("Failed to send info block size");
		return -1;
	}

	return 0;
}

int
send_meta_context (td_nbdserver_client_t *client, uint32_t reply, uint32_t context_id, const char *name)
{
	struct nbd_fixed_new_option_reply fixed_new_option_reply;
	struct nbd_fixed_new_option_reply_meta_context context;
	const size_t namelen = strlen (name);

	fixed_new_option_reply.magic    = htobe64 (NBD_REP_MAGIC);
	fixed_new_option_reply.option   = htobe32 (NBD_OPT_SET_META_CONTEXT);
	fixed_new_option_reply.reply    = htobe32 (reply);
	fixed_new_option_reply.replylen = htobe32 (sizeof context + namelen);

	context.context_id = htobe32 (context_id);

	if (hs_send(client, &fixed_new_option_reply, sizeof(fixed_new_option_reply)) < 0) {
		ERR("Failed to send new_option_reply");
		return -1;
	}
	if (hs_send(client, &context, sizeof(context)) < 0) {
		ERR("Failed to send context");
		return -1;
	}
	if (hs_send(client, name, namelen) < 0) {
		ERR("Failed to send name");
		return -1;
	}

	return 0;
}

#define NBD_EXPORTSIZE(X) (uint64_t)((X)->info.size * (X)->info.sector_size)
#define NBD_FLAGS (uint16_t)(NBD_FLAG_HAS_FLAGS)

/**
 * Sends an NBD_OPT_INFO or an NBD_OPT_GO response. These are identical; the only difference is that
 * NBD_OPT_GO moves to the transmission phase immediately, while NPD_OPT_INFO does not.
 *
 * We cheat outrageously here, by accepting whatever exportname the client provides as meaning they
 * want our single fixed export (because it's all we have).
 *
 * The payload, already received, is the export name length, the export name,
 * the number of info requests and the requests: these lengths come from the
 * client and are checked against the option length. Returns -1 on failure, -2
 * if the payload is malformed.
 */
int
send_nbd_opt_infogo(td_nbdserver_client_t *client, int option, const char *buf, uint32_t len)
{
	td_nbdserver_t *server = client->server;
	uint32_t pos = 0, exportnamelen;
	uint16_t nrInfoReq;

	if (len - pos < sizeof(exportnamelen))
		return -2;
	memcpy(&exportnamelen, &buf[pos], sizeof(exportnamelen));
	exportnamelen = be32toh(exportnamelen);
	pos += sizeof(exportnamelen);

	if (exportnamelen > MAX_NBD_EXPORT_NAME_LEN) {
		ERR("Received %u as export name length which exceeds the maximum of %u",
			exportnamelen, MAX_NBD_EXPORT_NAME_LEN);
		return -1;
	}
	if (exportnamelen > len - pos)
		return -2;
	INFO("Exportname %.*s", (int)exportnamelen, &buf[pos]);
	pos += exportnamelen;

	if (len - pos < sizeof(nrInfoReq))
		return -2;
	memcpy(&nrInfoReq, &buf[pos], sizeof(nrInfoReq));
	nrInfoReq = be16toh(nrInfoReq);
	pos += sizeof(nrInfoReq);
	INFO("nrInfoReq is %d", nrInfoReq);

	if (len - pos != nrInfoReq * sizeof(uint16_t))
		return -2;
	while(nrInfoReq--) {
		uint16_t request;

		memcpy(&request, &buf[pos], sizeof(request));
		pos += sizeof(request);
		request = be16toh(request);
		INFO("Client requested NBD_INFO %u", request);
	}

	/* Always send NBD_INFO_EXPORT*/
	if (send_info_export(client, option, NBD_REP_INFO, NBD_INFO_EXPORT, NBD_EXPORTSIZE(server), NBD_FLAGS)){
		ERR("Could not send reply info export");
		return -1;
	}

	if (send_info_block_size(client, option, NBD_REP_INFO, NBD_INFO_BLOCK_SIZE,
				 NBD_INFO_BLOCK_SIZE_MIN,
				 NBD_INFO_BLOCK_SIZE_PREF,
				 NBD_INFO_BLOCK_SIZE_MAX)) {
		ERR("Could not send reply info block size");
		return -1;
	}

	if (send_fixed_option_reply(client, option, NBD_REP_ACK)) {
		ERR("Could not send new style option reply");
		return -1;
	}
	return 0;
}

/*
 * Parse the payload of an NBD_OPT_SET_META_CONTEXT option: export name length,
 * export name, number of queries, then each query as a length and a string.
 * All these lengths come from the client: each one is checked against the
 * option length before it is used.
 *
 * Sets *base_allocation if "base:allocation" is queried.
 * Returns -1 if the payload is malformed.
 */
static int
parse_meta_context_option(const char *buf, uint32_t len, bool *base_allocation)
{
	uint32_t pos = 0, exportnamelen, nr_queries, querylen;

	*base_allocation = false;

	if (len - pos < sizeof(exportnamelen))
		return -1;
	memcpy(&exportnamelen, &buf[pos], sizeof(exportnamelen));
	exportnamelen = be32toh(exportnamelen);
	pos += sizeof(exportnamelen);
	if (exportnamelen > len - pos)
		return -1;
	pos += exportnamelen;

	if (len - pos < sizeof(nr_queries))
		return -1;
	memcpy(&nr_queries, &buf[pos], sizeof(nr_queries));
	nr_queries = be32toh(nr_queries);
	pos += sizeof(nr_queries);

	/* each query takes at least 4 bytes: the loop is bounded by len */
	while (nr_queries--) {
		if (len - pos < sizeof(querylen))
			return -1;
		memcpy(&querylen, &buf[pos], sizeof(querylen));
		querylen = be32toh(querylen);
		pos += sizeof(querylen);
		if (querylen > len - pos)
			return -1;

		INFO("Meta context query '%.*s'", (int)(querylen > 64 ? 64 : querylen), &buf[pos]);
		if (querylen == 15 && strncmp(&buf[pos], "base:allocation", 15) == 0)
			*base_allocation = true;
		pos += querylen;
	}

	return 0;
}

/* what to do after an option of the handshake */
#define NBD_HSHK_NEXT_OPTION    0
#define NBD_HSHK_TRANSMISSION   1
#define NBD_HSHK_CLOSE          2

/*
 * Processes an option of the handshake, already received with its payload of
 * opt_len bytes in buf: queues its replies. Returns NBD_HSHK_NEXT_OPTION,
 * NBD_HSHK_TRANSMISSION, NBD_HSHK_CLOSE once its replies are sent, or -1 to close
 * the connection at once.
 */
static int
process_newstyle_option(td_nbdserver_client_t *client, uint32_t opt_code,
			const char *buf, uint32_t opt_len)
{
	struct nbd_export_name_option_reply handshake_finish;
	td_nbdserver_t *server = client->server;
	int rc;

	switch (opt_code) {
		case NBD_OPT_EXPORT_NAME:
		{
			INFO("Processing NBD_OPT_EXPORT_NAME");
			INFO("Exportname %.*s", (int)opt_len, buf);

			bzero(&handshake_finish, sizeof handshake_finish);
			handshake_finish.exportsize = htobe64(NBD_EXPORTSIZE(server));
			handshake_finish.eflags = htobe16(NBD_FLAGS);

			size_t len = client->no_zeroes ? 10 : sizeof(handshake_finish);
			if (hs_send(client, &handshake_finish, len) < 0) {
				ERR ("Failed to send handshake finish");
				return -1;
			}
			/* Immediately enter data transfer */
			return NBD_HSHK_TRANSMISSION;
		}
		case NBD_OPT_ABORT:
			INFO("Processing NBD_OPT_ABORT");
			/* Failure of this is irrelevant */
			send_fixed_option_reply(client, opt_code, NBD_REP_ACK);
			/* There will be nothing after this: close the connection */
			return NBD_HSHK_CLOSE;
		case NBD_OPT_LIST:
			INFO("Processing NBD_OPT_LIST('%s')",NBD_FIXED_SINGLE_EXPORT);
			if (send_nbd_rep_server(client, NBD_FIXED_SINGLE_EXPORT, strlen(NBD_FIXED_SINGLE_EXPORT)))
				return -1;
			if (send_fixed_option_reply(client, opt_code, NBD_REP_ACK))
				return -1;
			break;
		case NBD_OPT_STARTTLS:
			ERR("NBD_OPT_STARTTLS: not implemented");
			if (send_fixed_option_reply(client, opt_code, NBD_REP_ERR_UNSUP))
				return -1;
			break;
		case NBD_OPT_INFO:
		case NBD_OPT_GO:
			INFO("Processing %s", opt_code == NBD_OPT_GO ? "NBD_OPT_GO" : "NBD_OPT_INFO");
			rc = send_nbd_opt_infogo(client, opt_code, buf, opt_len);
			if (rc == -2) {
				ERR("Invalid %s payload", opt_code == NBD_OPT_GO ? "NBD_OPT_GO" : "NBD_OPT_INFO");
				if (send_fixed_option_reply(client, opt_code, NBD_REP_ERR_INVALID))
					return -1;
				break;
			}
			if (rc < 0)
				return -1;
			/* Immediately enter data transfer */
			if (opt_code == NBD_OPT_GO)
				return NBD_HSHK_TRANSMISSION;
			break;
		case NBD_OPT_STRUCTURED_REPLY:
			INFO("Processing NBD_OPT_STRUCTURED_REPLY");
			if (opt_len != 0) {
				send_fixed_option_reply(client, opt_code, NBD_REP_ERR_INVALID);
				return NBD_HSHK_CLOSE;
			}

			if (send_fixed_option_reply(client, opt_code, NBD_REP_ACK) == -1)
				return -1;

			client->structured_reply = true;
			break;
		case NBD_OPT_LIST_META_CONTEXT:
			INFO("NBD_OPT_LIST_META_CONTEXT: not implemented");
			/* We may not support the option, but its payload is already discarded */
			if (send_fixed_option_reply(client, opt_code, NBD_REP_ERR_UNSUP))
				return -1;
			break;
		case NBD_OPT_SET_META_CONTEXT:
		{
			bool base_allocation;

			INFO("Processing NBD_OPT_SET_META_CONTEXT");
			if (parse_meta_context_option(buf, opt_len, &base_allocation) < 0) {
				ERR("Invalid NBD_OPT_SET_META_CONTEXT payload");
				if (send_fixed_option_reply(client, opt_code, NBD_REP_ERR_INVALID))
					return -1;
				break;
			}

			if (base_allocation &&
			    send_meta_context (client, NBD_REP_META_CONTEXT, 1, "base:allocation") != 0)
				return -1;
			if (send_fixed_option_reply(client, opt_code, NBD_REP_ACK) == -1)
				return -1;
		}
		break;
		default:
			ERR("Unsupported NBD option %" PRIu32, opt_code);
			return -1;
	}

	return NBD_HSHK_NEXT_OPTION;
}

int
tapdisk_nbdserver_reqs_init(td_nbdserver_client_t *client, int n_reqs)
{
	int i, err;

	ASSERT(client);
	ASSERT(n_reqs > 0);

	INFO("Reqs init");

	/* zeroed: the requests own their data buffer (buf), NULL until first used */
	client->reqs = calloc(n_reqs, sizeof(td_nbdserver_req_t));
	if (!client->reqs) {
		err = -errno;
		goto fail;
	}

	client->iovecs = malloc(n_reqs * sizeof(struct td_iovec));
	if (!client->iovecs) {
		err = - errno;
		goto fail;
	}

	client->reqs_free = malloc(n_reqs * sizeof(td_nbdserver_req_t*));
	if (!client->reqs_free) {
		err = -errno;
		goto fail;
	}

	client->n_reqs      = n_reqs;
	client->n_reqs_free = 0;
	client->max_used_reqs = 0;

	for (i = 0; i < n_reqs; i++) {
		client->reqs[i].vreq.iov = &client->iovecs[i];
		tapdisk_nbdserver_set_free_request(client, &client->reqs[i]);
	}

	return 0;

fail:
	tapdisk_nbdserver_reqs_free(client);
	return err;
}

static int
tapdisk_nbdserver_enable_client(td_nbdserver_client_t *client)
{
	ASSERT(client);
	ASSERT(client->client_event_id == -1);
	ASSERT(client->client_fd >= 0);

	INFO("Enable client");

	client->client_event_id = tapdisk_server_register_event(
			SCHEDULER_POLL_READ_FD,
			client->client_fd, TV_ZERO,
			tapdisk_nbdserver_clientcb,
			client);

	if (client->client_event_id < 0) {
		ERR("Error registering events on client: %d",
				client->client_event_id);
		return client->client_event_id;
	}

	return client->client_event_id;
}

static void
tapdisk_nbdserver_disable_client(td_nbdserver_client_t *client)
{
	ASSERT(client);
	ASSERT(client->client_event_id >= 0);

	INFO("Disable client");

	tapdisk_server_unregister_event(client->client_event_id);
	client->client_event_id = -1;
}

td_nbdserver_client_t *
tapdisk_nbdserver_alloc_client(td_nbdserver_t *server)
{
	td_nbdserver_client_t *client = NULL;
	int err;

	ASSERT(server);

	INFO("Alloc client");

	client = calloc(1, sizeof(td_nbdserver_client_t));
	if (!client) {
		ERR("Couldn't allocate client structure: %s",
				strerror(errno));
		goto fail;
	}
	pthread_mutex_init(&client->mutex, NULL);

	err = tapdisk_nbdserver_reqs_init(client, NBD_SERVER_NUM_REQS);
	if (err < 0) {
		ERR("Couldn't allocate client reqs: %d", err);
		goto fail;
	}

	client->client_fd = -1;
	client->client_event_id = -1;
	client->resume_event_id = -1;
	client->tx_event_id = -1;
	INIT_LIST_HEAD(&client->tx_queue);
	client->server = server;
	pthread_mutex_lock(&server->mutex);
	INIT_LIST_HEAD(&client->clientlist);
	list_add(&client->clientlist, &server->clients);
	pthread_mutex_unlock(&server->mutex);

	client->paused = 0;
	client->dead = false;
	client->structured_reply = false;
	client->handoff_fd = -1;

	/* the negotiation of its style sets its first state */
	client->conn_state = NBD_CONN_STATE_CONNECTED;
	client->conn_state_vreq = NULL;
	client->req_hdr_got = 0;
	client->write_got = 0;

	return client;

fail:
	if (client) {
		pthread_mutex_destroy(&client->mutex);
		free(client);
	}

	return NULL;
}

void
tapdisk_nbdserver_free_client(td_nbdserver_client_t *client)
{
	INFO("Free client");

	ASSERT(client);

	if (client->client_event_id >= 0)
		tapdisk_nbdserver_disable_client(client);

	client->hdr_held = false;
	if (client->resume_event_id >= 0) {
		tapdisk_server_unregister_event(client->resume_event_id);
		client->resume_event_id = -1;
	}

	/* the replies not sent yet are dropped, their requests released */
	tapdisk_nbdserver_tx_drop(client);

	INFO("Freeing client, max used requests %d", client->max_used_reqs);

	if (likely(!tapdisk_nbdserver_reqs_pending(client))) {
		list_del(&client->clientlist);
		tapdisk_nbdserver_reqs_free(client);
		if (client->handoff_fd >= 0)
			close(client->handoff_fd);
		pthread_mutex_destroy(&client->mutex);
		free(client);
	} else
		client->dead = true;
}

static void tapdisk_nbd_server_free_vreq(
	td_nbdserver_client_t *client, td_vbd_request_t *vreq, bool free_client_if_dead)
{
	td_nbdserver_req_t *req = container_of(vreq, td_nbdserver_req_t, vreq);
	nbdreq_buffer_put(req);
	free(req->tx_buf);
	req->tx_buf = NULL;
	tapdisk_nbdserver_free_request(client, req, free_client_if_dead);
}

/*
 * Drops the replies not sent yet and releases their requests.
 */
static void
tapdisk_nbdserver_tx_drop(td_nbdserver_client_t *client)
{
	td_nbdserver_req_t *req, *next;

	if (client->tx_event_id >= 0) {
		tapdisk_server_unregister_event(client->tx_event_id);
		client->tx_event_id = -1;
	}

	list_for_each_entry_safe(req, next, &client->tx_queue, tx_next) {
		list_del(&req->tx_next);
		tapdisk_nbd_server_free_vreq(client, &req->vreq, false);
	}

	free(client->hs_out);
	client->hs_out = NULL;
	client->hs_out_len = client->hs_out_sent = 0;
	free(client->hs_payload);
	client->hs_payload = NULL;
}

static void tapdisk_nbdserver_tx_cb(event_id_t id, char mode, void *data);

/*
 * Closes the connection of a client and frees it, or marks it dead until its
 * requests in flight complete.
 */
static void
tapdisk_nbdserver_close_client(td_nbdserver_client_t *client)
{
	td_nbdserver_t *server = client->server;

	if (client->client_fd >= 0) {
		close(client->client_fd);
		/* the replies of the requests still in flight must not go to a reused fd */
		client->client_fd = -1;
	}
	pthread_mutex_lock(&server->mutex);
	tapdisk_nbdserver_free_client(client);
	pthread_mutex_unlock(&server->mutex);
}

static void tapdisk_nbdserver_newclient_fd(td_nbdserver_t *server, int new_fd, int conn_fd,
					   nbd_protocol_style_t style);

/*
 * Ends the session of a client after NBD_CMD_DISC, once its replies are sent.
 *
 * Only the connections without handshake are closed: their client, xapi-nbd for
 * the backups, waits for it. The other clients start a new session on the same
 * connection, with the same protocol. It is often a stunnel connection passed
 * by xapi, which we don't want to end: a tapdisk mirroring a VBD sends
 * NBD_CMD_DISC when the VBD is paused, then negotiates again on the same
 * connection at the unpause. Old tapdisks do this too, and they are the sources
 * of the migrations of a rolling pool upgrade.
 */
static void
tapdisk_nbdserver_end_session(td_nbdserver_client_t *client)
{
	td_nbdserver_t *server = client->server;
	nbd_protocol_style_t style = client->style;
	int fd = client->client_fd;

	if (style == TAPDISK_NBD_PROTOCOL_NEW_NOHK) {
		INFO("Replies sent after NBD_CMD_DISC, closing connection");
		tapdisk_nbdserver_close_client(client);
		return;
	}

	/* free the client but keep its connection for the new session */
	INFO("Replies sent after NBD_CMD_DISC, starting a new session");
	client->client_fd = -1;
	pthread_mutex_lock(&server->mutex);
	tapdisk_nbdserver_free_client(client);
	pthread_mutex_unlock(&server->mutex);

	tapdisk_nbdserver_newclient_fd(server, fd, -1, style);
}

/*
 * Sends the queued replies without blocking: a client not reading its replies
 * must not block tapdisk. What can't be sent now is sent when the socket becomes
 * writable. A request is released once its reply is sent: a client not reading
 * runs out of requests, and its socket is no longer read until it reads again.
 */
static bool
tapdisk_nbdserver_tx_pending(td_nbdserver_client_t *client)
{
	return client->hs_out_sent < client->hs_out_len || !list_empty(&client->tx_queue);
}

/*
 * Returns -1 if the connection was closed: the client may be freed.
 */
static int
tapdisk_nbdserver_tx_flush(td_nbdserver_client_t *client)
{
	/* the handshake replies go first: the transmission replies may follow them */
	while (client->hs_out_sent < client->hs_out_len) {
		ssize_t rc = send(client->client_fd, client->hs_out + client->hs_out_sent,
				  client->hs_out_len - client->hs_out_sent,
				  MSG_DONTWAIT | MSG_NOSIGNAL);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				goto wait;
			ERR("Failed to send a handshake reply: %s. Closing connection",
			    strerror(errno));
			tapdisk_nbdserver_close_client(client);
			return -1;
		}
		client->hs_out_sent += rc;
	}
	if (client->hs_out) {
		free(client->hs_out);
		client->hs_out = NULL;
		client->hs_out_len = client->hs_out_sent = 0;
	}

	while (!list_empty(&client->tx_queue)) {
		td_nbdserver_req_t *req =
			list_first_entry(&client->tx_queue, td_nbdserver_req_t, tx_next);
		struct iovec iov[2];
		struct msghdr msg = { .msg_iov = iov, .msg_iovlen = 0 };
		ssize_t rc;

		if (req->tx_sent < req->tx_hdr_len) {
			iov[msg.msg_iovlen].iov_base = req->tx_hdr + req->tx_sent;
			iov[msg.msg_iovlen].iov_len = req->tx_hdr_len - req->tx_sent;
			msg.msg_iovlen++;
		}
		if (req->tx_len) {
			size_t done = req->tx_sent > req->tx_hdr_len ?
				req->tx_sent - req->tx_hdr_len : 0;
			iov[msg.msg_iovlen].iov_base = (char *)req->tx_data + done;
			iov[msg.msg_iovlen].iov_len = req->tx_len - done;
			msg.msg_iovlen++;
		}

		rc = sendmsg(client->client_fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			/*
			 * The client is gone: close now rather than serve the requests
			 * still in its socket. The client may be freed: return.
			 */
			ERR("Failed to send a reply: %s. Closing connection", strerror(errno));
			tapdisk_nbdserver_close_client(client);
			return -1;
		}

		req->tx_sent += rc;
		if (req->tx_sent < req->tx_hdr_len + req->tx_len)
			continue;

		list_del(&req->tx_next);
		tapdisk_nbd_server_free_vreq(client, &req->vreq, false);
	}

wait:
	if (client->conn_state == NBD_CONN_STATE_DISCONNECTED &&
	    !tapdisk_nbdserver_tx_pending(client) &&
	    !tapdisk_nbdserver_reqs_pending(client)) {
		tapdisk_nbdserver_end_session(client);
		return -1;
	}

	/*
	 * The write event is registered at the first reply that can't be sent,
	 * then kept until the client is freed: masked while there is nothing to
	 * send, as the socket is almost always writable and select() is
	 * level-triggered.
	 */
	if (!tapdisk_nbdserver_tx_pending(client)) {
		if (client->tx_event_id >= 0)
			tapdisk_server_mask_event(client->tx_event_id, 1);
	} else if (client->tx_event_id >= 0) {
		tapdisk_server_mask_event(client->tx_event_id, 0);
	} else {
		client->tx_event_id = tapdisk_server_register_event(SCHEDULER_POLL_WRITE_FD,
								    client->client_fd, TV_ZERO,
								    tapdisk_nbdserver_tx_cb,
								    client);
		if (client->tx_event_id < 0) {
			ERR("Error registering the send event on client: %d. Closing connection",
					client->tx_event_id);
			tapdisk_nbdserver_close_client(client);
			return -1;
		}
	}

	return 0;
}

static void
tapdisk_nbdserver_tx_cb(event_id_t id, char mode, void *data)
{
	tapdisk_nbdserver_tx_flush(data);
}

/*
 * Queues the reply of a completed request: hdr_len bytes of req->tx_hdr, then
 * len bytes of data.
 */
static void
tapdisk_nbdserver_tx_reply(td_nbdserver_client_t *client, td_nbdserver_req_t *req,
			   size_t hdr_len, void *data, size_t len)
{
	if (client->dead || client->client_fd < 0) {
		ERR("Finishing request for client that has disappeared");
		tapdisk_nbd_server_free_vreq(client, &req->vreq, true);
		return;
	}

	bool idle = !tapdisk_nbdserver_tx_pending(client);

	req->tx_hdr_len = hdr_len;
	req->tx_data = data;
	req->tx_len = len;
	req->tx_sent = 0;
	list_add_tail(&req->tx_next, &client->tx_queue);

	/* otherwise the previous replies wait for the socket to be writable */
	if (idle)
		tapdisk_nbdserver_tx_flush(client);
}


static void
__tapdisk_nbdserver_block_status_cb(td_vbd_request_t *vreq, int err,
		void *token, int final)
{
	td_nbdserver_client_t *client = token;
	td_nbdserver_req_t *req = container_of(vreq, td_nbdserver_req_t, vreq);
	tapdisk_extents_t *extents = (tapdisk_extents_t *)(vreq->data);
	ssize_t len = 0;

	if (!err) {
		/* With REQ_ONE, the reply must not hold more than one extent */
		if ((req->flags & NBD_CMD_FLAG_REQ_ONE) && extents->count > 1)
			extents->count = 1;

		len = build_structured_reply_block_status(req->id, extents, &req->tx_buf);
		if (len < 0)
			err = -ENOMEM;
	}
	free_extents(extents);

	if (err)
		tapdisk_nbdserver_tx_reply(client, req, build_structured_reply_error(req, err),
					   NULL, 0);
	else
		tapdisk_nbdserver_tx_reply(client, req, 0, req->tx_buf, len);
}

static void
__tapdisk_nbdserver_structured_read_cb(
	td_vbd_request_t *vreq, int error, void *token, int final)
{
	td_nbdserver_client_t *client = token;
	td_nbdserver_t *server = client->server;
	td_nbdserver_req_t *req = container_of(vreq, td_nbdserver_req_t, vreq);
	struct nbd_structured_reply reply;
	unsigned long long interval;
	struct timeval now;
	uint64_t offset;
	size_t len;

	gettimeofday(&now, NULL);
	interval = timeval_to_us(&now) - timeval_to_us(&vreq->ts);

	if (interval > 20 * 1000 * 1000) {
		INFO("Structured read took %llu microseconds to complete", interval);
	}

	if (error) {
		server->nbd_stats.stats->io_errors++;
		tapdisk_nbdserver_tx_reply(client, req, build_structured_reply_error(req, error),
					   NULL, 0);
		return;
	}

	len = vreq->iov->secs << SECTOR_SHIFT;

	/* For now, say we're done, if we have to support multiple chunks it will be harder */
	nbd_structured_reply_hdr(&reply, req->id, NBD_REPLY_TYPE_OFFSET_DATA,
				 len + sizeof(offset));
	offset = htobe64(vreq->sec << SECTOR_SHIFT);
	memcpy(req->tx_hdr, &reply, sizeof(reply));
	memcpy(req->tx_hdr + sizeof(reply), &offset, sizeof(offset));

	server->nbd_stats.stats->read_reqs_completed++;
	server->nbd_stats.stats->read_sectors += vreq->iov->secs;
	server->nbd_stats.stats->read_total_ticks += interval;

	tapdisk_nbdserver_tx_reply(client, req, sizeof(reply) + sizeof(offset),
				   vreq->iov->base, len);
}

static void
__tapdisk_nbdserver_request_cb(td_vbd_request_t *vreq, int error,
		void *token, int final)
{
	td_nbdserver_client_t *client = token;
	td_nbdserver_t *server = client->server;
	td_nbdserver_req_t *req = container_of(vreq, td_nbdserver_req_t, vreq);
	unsigned long long interval;
	struct timeval now;
	struct nbd_reply reply;
	void *data = NULL;
	size_t len = 0;

	_Static_assert(sizeof(reply) <= sizeof(req->tx_hdr), "tx_hdr too small for a simple reply");

	reply.magic = htonl(NBD_REPLY_MAGIC);
	reply.error = htonl(tapdisk_nbdserver_errno(error));
	memcpy(reply.handle, req->id, sizeof(reply.handle));
	memcpy(req->tx_hdr, &reply, sizeof(reply));

	gettimeofday(&now, NULL);
	interval = timeval_to_us(&now) - timeval_to_us(&vreq->ts);

	if (interval > 20 * 1000 * 1000) {
		INFO("Op %d request took %llu microseconds to complete", vreq->op, interval);
	}

	switch(vreq->op) {
	case TD_OP_READ:
		server->nbd_stats.stats->read_reqs_completed++;
		server->nbd_stats.stats->read_sectors += vreq->iov->secs;
		server->nbd_stats.stats->read_total_ticks += interval;
		/* a simple reply carries the data only if the read succeeded */
		if (!error) {
			data = vreq->iov->base;
			len = vreq->iov->secs << SECTOR_SHIFT;
		}
		break;
	case TD_OP_WRITE:
		server->nbd_stats.stats->write_reqs_completed++;
		server->nbd_stats.stats->write_sectors += vreq->iov->secs;
		server->nbd_stats.stats->write_total_ticks += interval;
	default:
		break;
	}

	if (error)
		server->nbd_stats.stats->io_errors++;

	tapdisk_nbdserver_tx_reply(client, req, sizeof(reply), data, len);
}

/*
 * Receives the handshake without blocking, like the requests: the client
 * flags (HANDSHAKE), then the options, each one a header (HSHK_OPT_RECV) and a
 * payload (HSHK_OPT_DATA), kept in the client between two calls of
 * tapdisk_nbdserver_clientcb(). The replies are queued and sent without
 * blocking by tapdisk_nbdserver_tx_flush(): a client stuck in the handshake
 * doesn't block tapdisk.
 */
static void
tapdisk_nbdserver_handshake(td_nbdserver_client_t *client)
{
	int fd = client->client_fd;
	uint32_t opt_code, opt_len;
	int rc;

	for (;;) {
		switch (client->conn_state) {
		case NBD_CONN_STATE_HANDSHAKE:
			rc = recv_some(fd, &client->hs_hdr.cflags, sizeof(client->hs_hdr.cflags),
				       &client->hs_got);
			if (rc <= 0)
				goto recv_done;
			client->hs_got = 0;
			client->no_zeroes =
				(be32toh(client->hs_hdr.cflags) & NBD_FLAG_NO_ZEROES) != 0;
			client->conn_state = NBD_CONN_STATE_HSHK_OPT_RECV;
			break;
		case NBD_CONN_STATE_HSHK_OPT_RECV:
			rc = recv_some(fd, &client->hs_hdr.opt, sizeof(client->hs_hdr.opt),
				       &client->hs_got);
			if (rc <= 0)
				goto recv_done;
			client->hs_got = 0;

			if (++client->hs_n_options > MAX_OPTIONS) {
				ERR("Max number of nbd options exceeded (%d)", MAX_OPTIONS);
				goto fail;
			}
			if (NBD_OPT_MAGIC != be64toh(client->hs_hdr.opt.version)) {
				ERR("Bad NBD option version %" PRIx64 ", expected %" PRIx64,
					be64toh(client->hs_hdr.opt.version), NBD_OPT_MAGIC);
				goto fail;
			}
			opt_len = be32toh(client->hs_hdr.opt.optlen);
			if (opt_len > MAX_OPTION_LEN) {
				ERR("NBD option length too big (%" PRIu32 ")", opt_len);
				goto fail;
			}
			if (opt_len && !(client->hs_payload = malloc(opt_len))) {
				ERR("malloc fail");
				goto fail;
			}
			client->conn_state = NBD_CONN_STATE_HSHK_OPT_DATA;
			break;
		case NBD_CONN_STATE_HSHK_OPT_DATA:
			opt_code = be32toh(client->hs_hdr.opt.option);
			opt_len = be32toh(client->hs_hdr.opt.optlen);
			rc = recv_some(fd, client->hs_payload, opt_len, &client->hs_got);
			if (rc <= 0)
				goto recv_done;
			client->hs_got = 0;

			rc = process_newstyle_option(client, opt_code, client->hs_payload, opt_len);
			free(client->hs_payload);
			client->hs_payload = NULL;
			if (rc < 0) {
				INFO("Option negotiation terminated");
				goto fail;
			}

			if (rc == NBD_HSHK_CLOSE) {
				/* best effort: the last reply goes if the socket takes it now */
				if (tapdisk_nbdserver_tx_flush(client) == 0)
					tapdisk_nbdserver_close_client(client);
				return;
			}

			client->conn_state = rc == NBD_HSHK_TRANSMISSION ?
				NBD_CONN_STATE_BLOCK_REQ_RECV : NBD_CONN_STATE_HSHK_OPT_RECV;
			if (tapdisk_nbdserver_tx_flush(client) < 0)
				return;
			if (rc == NBD_HSHK_TRANSMISSION) {
				INFO("Handshake done on fd %d", fd);
				return;
			}
			break;
		default:
			return;
		}
	}

recv_done:
	if (rc == 0)
		return;
	if (rc == -ECONNRESET && client->conn_state == NBD_CONN_STATE_HSHK_OPT_RECV &&
	    client->hs_got == 0)
		INFO("Client closed the connection during the handshake");
	else
		ERR("failed to receive the handshake (state 0x%x, %zu bytes): %s. Closing connection",
		    client->conn_state, client->hs_got, strerror(-rc));
fail:
	tapdisk_nbdserver_close_client(client);
}

/*
 * Queues the newstyle greeting: the handshake goes on in
 * tapdisk_nbdserver_clientcb(), in the HANDSHAKE state.
 */
int
tapdisk_nbdserver_new_protocol_handshake(td_nbdserver_client_t *client, int new_fd)
{
	struct nbd_new_handshake handshake = {
		.nbdmagic = htobe64(NBD_MAGIC),
		.version = htobe64(NBD_OPT_MAGIC),
		.gflags = htobe16(default_nbd_flags)
	};

	int rc = hs_send(client, &handshake, sizeof(handshake));
	if (rc < 0) {
		ERR("Sending newstyle handshake");
		return -1;
	}
	client->conn_state = NBD_CONN_STATE_HANDSHAKE;
	return 0;
}

/*
 * Queues the oldstyle negotiation: the magic, the export size and the flags.
 * There is nothing to receive: the client goes straight to the transmission.
 */
static int
tapdisk_nbdserver_old_protocol_handshake(td_nbdserver_client_t *client)
{
	td_nbdserver_t *server = client->server;
	char buffer[256];
	uint64_t tmp64;
	uint32_t tmp32;

	memcpy(buffer, "NBDMAGIC", 8);
	tmp64 = htonll(NBD_NEGOTIATION_MAGIC);
	memcpy(buffer + 8, &tmp64, sizeof(tmp64));
	tmp64 = htonll(server->info.size * server->info.sector_size);
	INFO("Sending size %"PRIu64"", ntohll(tmp64));
	memcpy(buffer + 16, &tmp64, sizeof(tmp64));
	tmp32 = htonl(0);
	memcpy(buffer + 24, &tmp32, sizeof(tmp32));
	bzero(buffer + 28, 124);

	if (hs_send(client, buffer, 152) < 0) {
		INFO("Write failed in negotiation");
		return -1;
	}
	client->conn_state = NBD_CONN_STATE_BLOCK_REQ_RECV;
	return 0;
}

static unsigned int
tapdisk_nbdserver_count_clients(td_nbdserver_t *server)
{
	td_nbdserver_client_t *client;
	unsigned int n = 0;

	if (!server)
		return 0;

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry(client, &server->clients, clientlist)
		n++;
	pthread_mutex_unlock(&server->mutex);

	return n;
}

/*
 * The clients of all the NBD servers of the VBD, including the dead ones
 * whose requests are still in flight: they hold their buffers.
 */
static unsigned int
tapdisk_nbdserver_vbd_clients(td_vbd_t *vbd)
{
	return tapdisk_nbdserver_count_clients(vbd->nbdserver) +
	       tapdisk_nbdserver_count_clients(vbd->nbdserver_new) +
	       tapdisk_nbdserver_count_clients(vbd->nbdserver_new_nohk);
}

/*
 * A new connection: allocates the client, sends the negotiation of the style,
 * then waits for the client with its event.
 */
static void
tapdisk_nbdserver_newclient_fd(td_nbdserver_t *server, int new_fd, int conn_fd,
			       nbd_protocol_style_t style)
{
	td_nbdserver_client_t *client;
	unsigned int n_clients;
	int rc = -1;

	ASSERT(server);
	ASSERT(new_fd >= 0);

	INFO("Got a new client!");

	n_clients = tapdisk_nbdserver_vbd_clients(server->vbd);
	if (n_clients >= NBD_SERVER_MAX_CLIENTS) {
		ERR("Refusing the new client: %u clients already, %u at most",
		    n_clients, NBD_SERVER_MAX_CLIENTS);
		if (conn_fd >= 0)
			close(conn_fd);
		close(new_fd);
		return;
	}

	INFO("About to alloc client");
	client = tapdisk_nbdserver_alloc_client(server);
	if (client == NULL) {
		ERR("Error allocating client");
		if (conn_fd >= 0)
			close(conn_fd);
		close(new_fd);
		return;
	}
	INFO("Got an allocated client at %p", client);
	client->client_fd = new_fd;
	client->handoff_fd = conn_fd;
	client->style = style;

	switch (style) {
	case TAPDISK_NBD_PROTOCOL_OLD:
		rc = tapdisk_nbdserver_old_protocol_handshake(client);
		break;
	case TAPDISK_NBD_PROTOCOL_NEW:
		rc = tapdisk_nbdserver_new_protocol_handshake(client, new_fd);
		break;
	case TAPDISK_NBD_PROTOCOL_NEW_NOHK:
	{
		struct nbd_export_name_option_reply reply;

		bzero(&reply, sizeof(reply));
		reply.exportsize = htobe64(NBD_EXPORTSIZE(server));
		reply.eflags = htobe16(NBD_FLAGS);

		rc = hs_send(client, &reply, sizeof(reply));
		if (rc == 0)
			client->conn_state = NBD_CONN_STATE_BLOCK_REQ_RECV;
		break;
	}
	}
	if (rc < 0) {
		ERR("Error handshaking new client connection");
		goto fail;
	}

	/* We may need to wait upto 40 seconds for a reply especially during
	 * SXM contexts, so wait for it with the client event, and return so
	 * that tapdisk is reponsive during the interim */
	INFO("About to enable client on fd %d", new_fd);
	if (tapdisk_nbdserver_enable_client(client) < 0) {
		ERR("Error enabling client");
		goto fail;
	}
	tapdisk_nbdserver_tx_flush(client);
	return;

fail:
	tapdisk_nbdserver_close_client(client);
}

static td_vbd_request_t *create_request_vreq(
	td_nbdserver_client_t *client, struct nbd_request request, uint32_t len)
{
	td_nbdserver_t *server = client->server;
	td_vbd_request_t *vreq;
	td_nbdserver_req_t *req;

	req = tapdisk_nbdserver_alloc_request(client);
	if (!req) {
		ERR("Couldn't allocate request in clientcb - killing client");
		goto failreq;
	}

	vreq = &req->vreq;

	nbdreq_init(req);
	memcpy(req->id, request.handle, sizeof(request.handle));
	req->flags = request.flags;

	req->iov.base = nbdreq_buffer_get(req, len);
	if (!req->iov.base) {
		ERR("can't allocate a %zu bytes buffer", (size_t)len);
		goto fail;
	}

	vreq->sec = request.from >> SECTOR_SHIFT;
	vreq->iovcnt = 1;
	vreq->iov = &req->iov;
	vreq->iov->secs = len >> SECTOR_SHIFT;
	vreq->token = client;
	vreq->name = req->id;
	vreq->vbd = server->vbd;

	/* until tapdisk_nbdserver_free_request() */
	pthread_mutex_lock(&client->mutex);
	client->inflight_bytes += len;
	pthread_mutex_unlock(&client->mutex);

	return vreq;

fail:
	tapdisk_nbdserver_set_free_request(client, req);
failreq:
	return NULL;
}


/*
 * A request must respect the limits of the server: its offset and length
 * aligned on the min block size, its length not above NBD_SERVER_MAX_REQUEST,
 * and no command flag but REQ_ONE on a block status.
 */
static int
tapdisk_nbdserver_check_request(td_nbdserver_client_t *client,
				const struct nbd_request *request, uint32_t len)
{
	uint16_t flags = request->type == TAPDISK_NBD_CMD_BLOCK_STATUS ?
		NBD_CMD_FLAG_REQ_ONE : 0;

	if ((len | request->from) & (NBD_INFO_BLOCK_SIZE_MIN - 1)) {
		ERR("Request not aligned on %d bytes (%"PRIu64", %"PRIu32")",
		    NBD_INFO_BLOCK_SIZE_MIN, request->from, len);
		return -EINVAL;
	}

	/*
	 * Up to the default max of the protocol, above the one announced: see
	 * NBD_SERVER_MAX_REQUEST. The length of a block status is a hint: it is
	 * shortened.
	 */
	if (request->type != TAPDISK_NBD_CMD_BLOCK_STATUS && len > NBD_SERVER_MAX_REQUEST)
		return -EINVAL;

	if (request->flags & ~flags) {
		ERR("Unsupported flags 0x%x for command %u", request->flags, request->type);
		return -EINVAL;
	}

	return 0;
}

/*
 * A part of a request completed: the request completes with its last part,
 * with the error of the first part that failed.
 */
static void
tapdisk_nbdserver_part_cb(td_vbd_request_t *part, int error, void *token, int final)
{
	td_nbdserver_req_t *req = part->data;

	if (error && !req->parts_error)
		req->parts_error = error;

	if (--req->parts_pending == 0)
		req->vreq.cb(&req->vreq, req->parts_error, token, final);
}

/*
 * Queues a request to the VBD, a read or write larger than a part in parts of
 * NBD_SERVER_PART_SIZE: see NBD_SERVER_PART_SIZE.
 */
static void
tapdisk_nbdserver_queue_request(td_nbdserver_t *server, td_nbdserver_req_t *req)
{
	td_vbd_request_t *vreq = &req->vreq;
	const int part_secs = NBD_SERVER_PART_SIZE >> SECTOR_SHIFT;
	int secs = vreq->iov->secs;
	int i, n;

	_Static_assert(NBD_SERVER_MAX_REQUEST % NBD_SERVER_PART_SIZE == 0,
		       "the max request size must be a multiple of the part size");

	if ((vreq->op != TD_OP_READ && vreq->op != TD_OP_WRITE) || secs <= part_secs) {
		tapdisk_vbd_queue_request(server->vbd, vreq);
		return;
	}

	n = (secs + part_secs - 1) / part_secs;
	ASSERT(n <= NBD_SERVER_MAX_PARTS);

	/* the callback of the request measures its time from now */
	gettimeofday(&vreq->ts, NULL);
	req->parts_pending = n;
	req->parts_error = 0;

	for (i = 0; i < n; i++) {
		td_vbd_request_t *part = &req->parts[i];
		struct td_iovec *iov = &req->parts_iov[i];
		int done = i * part_secs;

		iov->base = (char *)vreq->iov->base + ((size_t)done << SECTOR_SHIFT);
		iov->secs = secs - done < part_secs ? secs - done : part_secs;

		memset(part, 0, sizeof(*part));
		part->op = vreq->op;
		part->sec = vreq->sec + done;
		part->iov = iov;
		part->iovcnt = 1;
		part->cb = tapdisk_nbdserver_part_cb;
		part->token = vreq->token;
		part->data = req;
		part->name = vreq->name;

		/* it only adds the request to a list of the VBD: it can't fail */
		tapdisk_vbd_queue_request(server->vbd, part);
	}
}

void
tapdisk_nbdserver_clientcb(event_id_t id, char mode, void *data)
{
	td_nbdserver_client_t *client = data;
	td_nbdserver_t *server = client->server;
	int rc;
	uint32_t len;
	int fd = client->client_fd;
	td_vbd_request_t *vreq = NULL;
	struct nbd_request request;
	tapdisk_extents_t *extents;

	/*
	 * The client socket is read without blocking: a request header or a
	 * write payload may come in several pieces, kept in the client between
	 * two calls. Only two states: waiting for a request header, or for the
	 * payload of a write. The requests in flight do not change the state, so
	 * the client can send the next request before the previous reply.
	 */
	switch (client->conn_state) {
	case NBD_CONN_STATE_HANDSHAKE:
	case NBD_CONN_STATE_HSHK_OPT_RECV:
	case NBD_CONN_STATE_HSHK_OPT_DATA:
		tapdisk_nbdserver_handshake(client);
		return;
	case NBD_CONN_STATE_BLOCK_REQ_RECV:
		break;
	case NBD_CONN_STATE_BLOCK_CMD_WRITE_DATA:
		ASSERT(client->conn_state_vreq);
		vreq = client->conn_state_vreq;
		goto write_data;
	default:
		ERR("unexpected connection state %d", client->conn_state);
		goto fail;
	}

	/* a header held is already received: see nbdreq_fits() */
	if (!client->hdr_held) {
		rc = recv_some(fd, &client->req_hdr, sizeof(client->req_hdr),
			       &client->req_hdr_got);
		if (rc < 0) {
			if (rc == -ECONNRESET && client->req_hdr_got == 0)
				INFO("Client closed the connection");
			else
				ERR("failed to receive a request (%zu/%zu bytes): %s. Closing connection",
				    client->req_hdr_got, sizeof(client->req_hdr), strerror(-rc));
			goto fail;
		}
		if (rc == 0)
			return;
		client->req_hdr_got = 0;
	}

	request = client->req_hdr;

	if (request.magic != htonl(NBD_REQUEST_MAGIC)) {
		ERR("Not enough magic, %X", request.magic);
		goto fail;
	}

	request.from  = ntohll(request.from);
	request.flags = ntohs(request.flags);
	request.type  = ntohs(request.type);
	len = ntohl(request.len);
	if (tapdisk_nbdserver_check_request(client, &request, len) < 0)
		goto fail;

	/* the buffer of a block status is limited to 2 MiB */
	if (request.type == TAPDISK_NBD_CMD_BLOCK_STATUS && len > 2 * MEGABYTES)
		len = 2 * MEGABYTES;

	if (request.type == TAPDISK_NBD_CMD_READ ||
	    request.type == TAPDISK_NBD_CMD_WRITE ||
	    request.type == TAPDISK_NBD_CMD_BLOCK_STATUS) {
		pthread_mutex_lock(&client->mutex);
		if (!nbdreq_fits(client, len)) {
			/* nothing more read until a request in flight completes */
			client->hdr_held = true;
			tapdisk_server_mask_event(client->client_event_id, 1);
			pthread_mutex_unlock(&client->mutex);
			return;
		}
		if (client->hdr_held) {
			/* masked again by alloc_request if it was the last free request */
			client->hdr_held = false;
			tapdisk_server_mask_event(client->client_event_id, 0);
		}
		pthread_mutex_unlock(&client->mutex);
	}

	switch(request.type) {
	case TAPDISK_NBD_CMD_READ:
		vreq = create_request_vreq(client, request, len);
		if (!vreq) {
			ERR("Failed to create vreq");
			goto fail;
		}
		vreq->cb = client->structured_reply ?
			__tapdisk_nbdserver_structured_read_cb :
		        __tapdisk_nbdserver_request_cb;
		vreq->op = TD_OP_READ;
                server->nbd_stats.stats->read_reqs_submitted++;
		goto queue;
	case TAPDISK_NBD_CMD_WRITE:
		vreq = create_request_vreq(client, request, len);
		if (!vreq) {
			ERR("Failed to create vreq");
			goto fail;
		}
		vreq->cb = __tapdisk_nbdserver_request_cb;
		vreq->op = TD_OP_WRITE;
		server->nbd_stats.stats->write_reqs_submitted++;

		client->conn_state = NBD_CONN_STATE_BLOCK_CMD_WRITE_DATA;
		client->conn_state_vreq = vreq;
		client->write_got = 0;
		/* the payload often comes with the header: try to read it now */
		goto write_data;
	case TAPDISK_NBD_CMD_DISC:
		/* postpone the end of the session after the flush of the pending replies */
		INFO("NBD_CMD_DISC: ending the session once the replies are sent");
		client->conn_state = NBD_CONN_STATE_DISCONNECTED;
		tapdisk_server_mask_event(client->client_event_id, 1);
		tapdisk_nbdserver_tx_flush(client);
		return;
	case TAPDISK_NBD_CMD_BLOCK_STATUS:
		if (!client->structured_reply)
			ERR("NBD_CMD_BLOCK_STATUS: when not in structured reply");

		vreq = create_request_vreq(client, request, len);
		if (!vreq) {
			ERR("Failed to create vreq");
			goto fail;
		}
		extents = (tapdisk_extents_t*)malloc(sizeof(tapdisk_extents_t));
		if(extents == NULL) {
			ERR("Could not allocate memory for tapdisk_extents_t");
			goto fail;
		}
		bzero(extents, sizeof(tapdisk_extents_t));
		vreq->data = extents;
		vreq->cb = __tapdisk_nbdserver_block_status_cb;
		vreq->op = TD_OP_BLOCK_STATUS;
		goto queue;
	default:
		ERR("Unsupported operation: 0x%x", request.type);
		goto fail;
	}

	/* every case above leaves with goto or return: never fall into write_data */
	abort();

write_data:
	len = vreq->iov->secs << SECTOR_SHIFT;
	rc = recv_some(fd, vreq->iov->base, len, &client->write_got);
	if (rc < 0) {
		ERR("failed to receive a write payload (%zu/%u bytes): %s. Closing connection",
		    client->write_got, len, strerror(-rc));
		goto fail;
	}
	if (rc == 0)
		return;

	client->conn_state = NBD_CONN_STATE_BLOCK_REQ_RECV;
	client->conn_state_vreq = NULL;
	client->write_got = 0;

queue:
	tapdisk_nbdserver_queue_request(server, container_of(vreq, td_nbdserver_req_t, vreq));
	return;

fail:
	if (vreq)
		tapdisk_nbd_server_free_vreq(client, vreq, false);
	tapdisk_nbdserver_close_client(client);
	return;
}

static void
tapdisk_nbdserver_fdreceiver_cb(int fd, int conn_fd, char *msg, void *data)
{
	td_nbdserver_t *server = data;

	ASSERT(server);
	ASSERT(msg);
	ASSERT(fd >= 0);

	INFO("Received fd %d with msg: %s", fd, msg);

	/*
	 * Only the sender of a client of the server without handshake (xapi-nbd) waits for
	 * the connection it passed the fd on to be closed, at the end of the session
	 */
	if (server->style != TAPDISK_NBD_PROTOCOL_NEW_NOHK) {
		close(conn_fd);
		conn_fd = -1;
	}

	tapdisk_nbdserver_newclient_fd(server, fd, conn_fd, server->style);
}

#ifdef NBDSERVER_INET_SUPPORT

static void
*get_in_addr(struct sockaddr_storage *ss)
{
	if (ss->ss_family == AF_INET)
		return &(((struct sockaddr_in*)ss)->sin_addr);

	return &(((struct sockaddr_in6*)ss)->sin6_addr);
}

static void
tapdisk_nbdserver_newclient(event_id_t id, char mode, void *data)
{
	struct sockaddr_storage their_addr;
	socklen_t sin_size = sizeof(their_addr);
	char s[INET6_ADDRSTRLEN+1];
	int new_fd;
	td_nbdserver_t *server = data;

	ASSERT(server);

	INFO("About to accept (server->fdrecv_listening_fd = %d)",
			server->fdrecv_listening_fd);

	new_fd = accept(server->fdrecv_listening_fd,
			(struct sockaddr *)&their_addr, &sin_size);

	if (new_fd == -1) {
		ERR("failed to accept connection on the fd receiver socket: %s",
				strerror(errno));
		return;
	}

	memset(s, 0, sizeof(s));
	inet_ntop(their_addr.ss_family, get_in_addr(&their_addr), s, sizeof(s)-1);

	INFO("server: got connection from %s\n", s);

	tapdisk_nbdserver_newclient_fd(server, new_fd, -1, server->style);
}

#endif // NBDSERVER_INET_SUPPORT

static void
tapdisk_nbdserver_newclient_unix(event_id_t id, char mode, void *data)
{
	int new_fd = 0;
	struct sockaddr_un remote;
	socklen_t t = sizeof(remote);
	td_nbdserver_t *server = data;

	ASSERT(server);

	INFO("About to accept (server->unix_listening_fd = %d)",
			server->unix_listening_fd);

	new_fd = accept(server->unix_listening_fd, (struct sockaddr *)&remote, &t);
	if (new_fd == -1) {
		ERR("failed to accept connection: %s\n", strerror(errno));
		return;
	}

	INFO("server: got connection fd = %d\n", new_fd);

	/* the unix socket speaks newstyle, whatever the style of the server */
	tapdisk_nbdserver_newclient_fd(server, new_fd, -1, TAPDISK_NBD_PROTOCOL_NEW);
}

td_nbdserver_t *
tapdisk_nbdserver_alloc(td_vbd_t *vbd, td_disk_info_t info, nbd_protocol_style_t style)
{
	td_nbdserver_t *server;
	char fdreceiver_path[TAPDISK_NBDSERVER_MAX_PATH_LEN];
	const char* path;

	server = calloc(1, sizeof(*server));
	if (!server) {
		ERR("Failed to allocate memory for nbdserver: %s",
				strerror(errno));
		goto fail;
	}

	server->vbd = vbd;
	server->info = info;
	server->fdrecv_listening_fd = -1;
	server->fdrecv_listening_event_id = -1;
	server->unix_listening_fd = -1;
	server->unix_listening_event_id = -1;
	server->style = style;
	pthread_mutex_init(&server->mutex, NULL);
	pthread_mutex_lock(&server->mutex);
	INIT_LIST_HEAD(&server->clients);
	pthread_mutex_unlock(&server->mutex);

	switch (style) {
		case TAPDISK_NBD_PROTOCOL_OLD:
			if (td_metrics_nbd_start_old(&server->nbd_stats, server->vbd->tap->minor)) {
				ERR("failed to create metrics file for nbdserver");
				goto fail;
			}
			break;
		case TAPDISK_NBD_PROTOCOL_NEW:
			if (td_metrics_nbd_start_new(&server->nbd_stats, server->vbd->tap->minor)) {
				ERR("failed to create metrics file for nbdserver");
				goto fail;
			}
			break;
		case TAPDISK_NBD_PROTOCOL_NEW_NOHK:
			/* the stats of the newstyle server: see tapdisk_vbd_start_nbdservers() */
			break;
		default:
			BUG();
			break;
	}

	const char* sock_listen_paths[] = {
		[TAPDISK_NBD_PROTOCOL_OLD]      = TAPDISK_NBDSERVER_OLD_LISTEN_SOCK_PATH,
		[TAPDISK_NBD_PROTOCOL_NEW]      = TAPDISK_NBDSERVER_NEW_LISTEN_SOCK_PATH,
		[TAPDISK_NBD_PROTOCOL_NEW_NOHK] = TAPDISK_NBDSERVER_NEW_NOHK_LISTEN_SOCK_PATH
	};
	path = sock_listen_paths[style];
	if (snprintf(fdreceiver_path, TAPDISK_NBDSERVER_MAX_PATH_LEN,
			"%s%d.%d",
			sock_listen_paths[style],
			getpid(),
			vbd->uuid) < 0) {
		ERR("Failed to snprintf fdreceiver_path");
		goto fail;
	}

	server->fdreceiver = td_fdreceiver_start(fdreceiver_path, tapdisk_nbdserver_fdreceiver_cb, server);
	if (!server->fdreceiver) {
		ERR("Error setting up fd receiver");
		goto fail;
	}

	const char* sock_paths[] = {
		[TAPDISK_NBD_PROTOCOL_OLD]      = TAPDISK_NBDSERVER_OLD_SOCK_PATH,
		[TAPDISK_NBD_PROTOCOL_NEW]      = TAPDISK_NBDSERVER_NEW_SOCK_PATH,
		[TAPDISK_NBD_PROTOCOL_NEW_NOHK] = NULL /* no NBD socket: a client connecting
		                                          directly can't have negotiated */
	};
	path = sock_paths[style];
	if (!path)
		return server;
	if (snprintf(server->sockpath, TAPDISK_NBDSERVER_MAX_PATH_LEN,
			"%s%d.%d",
			path,
			getpid(),
			vbd->uuid) < 0) {
		ERR("Failed to snprintf sockpath");
		goto fail;
	}

	return server;

fail:
	if (server) {
		if (server->fdreceiver)
			td_fdreceiver_stop(server->fdreceiver);
		pthread_mutex_destroy(&server->mutex);
		free(server);
	}

	return NULL;
}

void
tapdisk_nbdserver_pause(td_nbdserver_t *server, bool log)
{
	struct td_nbdserver_client *pos, *q;

	if (log) {
		INFO("NBD server pause(%p)", server);
	}

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry_safe(pos, q, &server->clients, clientlist){
		if (pos->paused != 1 && pos->client_event_id >= 0) {
			pthread_mutex_lock(&pos->mutex);
			tapdisk_server_mask_event(pos->client_event_id, 1);
			pos->paused = 1;
			pthread_mutex_unlock(&pos->mutex);
		}
	}
	pthread_mutex_unlock(&server->mutex);

	if (server->fdrecv_listening_event_id >= 0)
		tapdisk_server_mask_event(server->fdrecv_listening_event_id, 1);

	if (server->unix_listening_event_id >= 0)
		tapdisk_server_mask_event(server->unix_listening_event_id, 1);
}

#ifdef NBDSERVER_INET_SUPPORT

static int
tapdisk_nbdserver_unpause_fdrecv(td_nbdserver_t *server)
{
	int err = 0;

	ASSERT(server);

	if (server->fdrecv_listening_event_id >= 0)
		tapdisk_server_mask_event(server->fdrecv_listening_event_id, 0);
	else if (server->fdrecv_listening_fd >= 0) {
		INFO("registering for fdrecv_listening_fd");
		server->fdrecv_listening_event_id =
			tapdisk_server_register_event(SCHEDULER_POLL_READ_FD,
					server->fdrecv_listening_fd, TV_ZERO,
					tapdisk_nbdserver_newclient,
					server);
		if (server->fdrecv_listening_event_id < 0) {
			err = server->fdrecv_listening_event_id;
			server->fdrecv_listening_event_id = -1;
		}
	}

	return err;
}

#endif // NBDSERVER_INET_SUPPORT

static int
tapdisk_nbdserver_unpause_unix(td_nbdserver_t *server)
{
	int err = 0;

	ASSERT(server);

	if (server->unix_listening_event_id >= 0)
		tapdisk_server_mask_event(server->unix_listening_event_id, 0);
	else if (server->unix_listening_fd >= 0) {
		INFO("registering for unix_listening_fd");
		server->unix_listening_event_id =
			tapdisk_server_register_event(SCHEDULER_POLL_READ_FD,
					server->unix_listening_fd, TV_ZERO,
					tapdisk_nbdserver_newclient_unix,
					server);
		if (server->unix_listening_event_id < 0) {
			err = server->unix_listening_event_id;
			server->unix_listening_event_id = -1;
		}

		/* Note: any failures after this point need to unregister the event */
	}

	return err;
}

#ifdef NBDSERVER_INET_SUPPORT

int
tapdisk_nbdserver_listen_inet(td_nbdserver_t *server, const int port)
{
	struct addrinfo hints, *servinfo, *p;
	char portstr[10];
	int err;
	int yes = 1;

	ASSERT(server);
	ASSERT(server->fdrecv_listening_fd == -1);

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;

	snprintf(portstr, 10, "%d", port);

	err = getaddrinfo(NULL, portstr, &hints, &servinfo);
	if (err) {
		if (err == EAI_SYSTEM) {
			ERR("Failed to getaddrinfo: %s", strerror(errno));
			return -errno;
		} else {
			ERR("Failed to getaddrinfo: %s", gai_strerror(err));
			return -1;
		}
	}

	for (p = servinfo; p != NULL; p = p->ai_next) {
		if ((server->fdrecv_listening_fd = socket(AF_INET, SOCK_STREAM|SOCK_NONBLOCK, 0)) ==
				-1) {
			ERR("Failed to create socket");
			continue;
		}

		if (setsockopt(server->fdrecv_listening_fd, SOL_SOCKET, SO_REUSEADDR,
					&yes, sizeof(int)) == -1) {
			ERR("Failed to setsockopt");
			close(server->fdrecv_listening_fd);
			server->fdrecv_listening_fd = -1;
			continue;
		}

		if (bind(server->fdrecv_listening_fd, p->ai_addr, p->ai_addrlen) ==
				-1) {
			ERR("Failed to bind");
			close(server->fdrecv_listening_fd);
			server->fdrecv_listening_fd = -1;
			continue;
		}

		break;
	}

	freeaddrinfo(servinfo);

	if (p == NULL) {
		ERR("Failed to bind");
		err = -1;
		goto out;
	}

	err = listen(server->fdrecv_listening_fd, MAX_LISTEN_BACKLOG);
	if (err) {
		err = -errno;
		ERR("listen: %s", strerror(-err));
		goto out;
	}

	err = tapdisk_nbdserver_unpause_fdrecv(server);
	if (err) {
		ERR("failed to unpause the NBD server (fdrecv): %s\n",
				strerror(-err));
		goto out;
	}

	INFO("Successfully started NBD server (fdrecv)");

out:
	if (err && (server->fdrecv_listening_fd != -1)) {
		close(server->fdrecv_listening_fd);
		server->fdrecv_listening_fd = -1;
	}
	return err;
}

#endif // NBDSERVER_INET_SUPPORT

int
tapdisk_nbdserver_listen_unix(td_nbdserver_t *server)
{
	size_t len = 0;
	int err = 0;
	int new_fd;
	ASSERT(server);
	ASSERT(server->unix_listening_fd == -1);

	new_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (new_fd == -1) {
		err = -errno;
		ERR("failed to create UNIX domain socket: %s\n", strerror(-err));
		goto fail;
	}

	server->local.sun_family = AF_UNIX;

	if (unlikely(strlen(server->sockpath) >
		     (sizeof(server->local.sun_path) - 1))) {
		err = -ENAMETOOLONG;
		ERR("socket name too long: %s\n", server->sockpath);
		goto fail;
	}

	safe_strncpy(server->local.sun_path, server->sockpath, sizeof(server->local.sun_path));
	err = unlink(server->local.sun_path);
	if (err == -1 && errno != ENOENT) {
		err = -errno;
		ERR("failed to remove %s: %s\n", server->local.sun_path,
				strerror(-err));
		goto fail;
	}
	len = strlen(server->local.sun_path) + sizeof(server->local.sun_family);
	err = bind(new_fd, (struct sockaddr *)&server->local,
			len);
	if (err == -1) {
		err = -errno;
		ERR("failed to bind: %s\n", strerror(-err));
		goto fail;
	}

	err = listen(new_fd, 10);
	if (err == -1) {
		err = -errno;
		ERR("failed to listen: %s\n", strerror(-err));
		goto fail;
	}

	server->unix_listening_fd = new_fd;

	err = tapdisk_nbdserver_unpause_unix(server);
	if (err) {
		ERR("failed to unpause the NBD server (unix): %s\n",
				strerror(-err));
		goto fail;
	}

	INFO("Successfully started NBD server on %s\n", server->sockpath);

	return 0;

fail:
	if (new_fd > -1) {
		close(new_fd);
	}
	server->unix_listening_fd = -1;

	return err;
}

int
tapdisk_nbdserver_unpause(td_nbdserver_t *server)
{
	struct td_nbdserver_client *pos, *q;
	int err;

	ASSERT(server);

	INFO("NBD server unpause(%p) - fdrecv_listening_fd %d, "
			"unix_listening_fd=%d", server,	server->fdrecv_listening_fd,
			server->unix_listening_fd);

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry_safe(pos, q, &server->clients, clientlist){
		if (pos->paused == 1) {
			pthread_mutex_lock(&pos->mutex);
			pos->paused = 0;
			/*
			 * still masked if it has no free request (see free_request),
			 * after NBD_CMD_DISC, or with a request header held
			 */
			if (pos->hdr_held)
				tapdisk_nbdserver_resume(pos);
			else if (pos->n_reqs_free > 0 &&
			    pos->conn_state != NBD_CONN_STATE_DISCONNECTED)
				tapdisk_server_mask_event(pos->client_event_id, 0);
			pthread_mutex_unlock(&pos->mutex);
		}
	}
	pthread_mutex_unlock(&server->mutex);
#ifdef NBDSERVER_INET_SUPPORT
	err = tapdisk_nbdserver_unpause_fdrecv(server);
	if (err)
		return err;
#endif
	err = tapdisk_nbdserver_unpause_unix(server);
	if (err)
		return err;

	return 0;
}

void
tapdisk_nbdserver_free(td_nbdserver_t *server)
{
	struct td_nbdserver_client *pos, *q;
	int err;

	INFO("NBD server free(%p)", server);

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry_safe(pos, q, &server->clients, clientlist)
		tapdisk_nbdserver_free_client(pos);
	pthread_mutex_unlock(&server->mutex);

	if (server->fdrecv_listening_event_id >= 0) {
		tapdisk_server_unregister_event(server->fdrecv_listening_event_id);
		server->fdrecv_listening_event_id = -1;
	}

	if (server->fdrecv_listening_fd >= 0) {
		close(server->fdrecv_listening_fd);
		server->fdrecv_listening_fd = -1;
	}

	if (server->fdreceiver)
		td_fdreceiver_stop(server->fdreceiver);

	if (server->unix_listening_event_id >= 0) {
		tapdisk_server_unregister_event(server->unix_listening_event_id);
		server->unix_listening_event_id = -1;
	}

	if (server->unix_listening_fd >= 0) {
		close(server->unix_listening_fd);
		server->unix_listening_fd = -1;
	}

	if (server->sockpath[0] && unlink(server->sockpath))
		ERR("failed to remove UNIX domain socket %s: %s\n", server->sockpath,
				strerror(errno));
	err = td_metrics_nbd_stop(&server->nbd_stats);

	if (err)
		ERR("failed to delete NBD metrics: %s\n", strerror(errno));

	pthread_mutex_destroy(&server->mutex);
	free(server);
}

/*
 * Requests of all the clients of the server not completed yet, including those
 * of the clients freed while they had some (marked dead).
 */
int
tapdisk_nbdserver_server_reqs_pending(td_nbdserver_t *server)
{
	struct td_nbdserver_client *pos;
	int pending = 0;

	ASSERT(server);

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry(pos, &server->clients, clientlist)
		pending += tapdisk_nbdserver_reqs_pending(pos);
	pthread_mutex_unlock(&server->mutex);
	return pending;
}

int
tapdisk_nbdserver_reqs_pending(td_nbdserver_client_t *client)
{
	int pending;
	ASSERT(client);

	pthread_mutex_lock(&client->mutex);
	pending = client->n_reqs - client->n_reqs_free;
	pthread_mutex_unlock(&client->mutex);
	return pending;
}

bool
tapdisk_nbdserver_contains_client(td_nbdserver_t *server,
		td_nbdserver_client_t *client)
{
	td_nbdserver_client_t *_client;

	ASSERT(server);

	pthread_mutex_lock(&server->mutex);
	list_for_each_entry(_client, &server->clients, clientlist)
		if (client == _client) {
			pthread_mutex_unlock(&server->mutex);
			return true;
		}
	pthread_mutex_unlock(&server->mutex);
	return false;
}

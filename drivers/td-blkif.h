/*
 * Copyright (c) 2016, Citrix Systems, Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301,
 * USA.
 */

#ifndef __TD_BLKIF_H__
#define __TD_BLKIF_H__

#include "blktap-xenif.h"

#include <inttypes.h> /* required by xen/event_channel.h */

#include <xen/xen.h>
#include <xen/io/xenbus.h>
#include <xen/event_channel.h>
#include <xen/grant_table.h>
#include <stdbool.h>

#include "xen_blkif.h"
#include "td-req.h"
#include "td-stats.h"
#include "tapdisk-vbd.h"
#include "tapdisk-utils.h"
#include "tapdisk-metrics.h"

struct td_xenio_ctx;
struct td_vbd_handle;
struct td_xenblkif_stats;
struct td_blkif_queue;

struct td_xenblkif {

    /**
     * The domain ID where the front-end is running.
     */
    int domid;

    /**
     * The device ID of the VBD.
     */
    int devid;

    /**
     * allows struct td_blkif's to be linked into lists, for whomever needs to
     * maintain multiple struct td_blkif's
     */
    struct list_head entry_ctx;

    struct list_head entry;

    /**
     * protocol (native, x86, or x64)
     * Need to keep around? Replace with function pointer?
     */
    int proto;

    /**
     * Number of instanciated queues
     */
    int nr_queues;

    struct td_blkif_queue {
        blkif_back_rings_t rings;

        /**
         * Pointer to the context this block interface belongs to.
         */
        struct td_xenio_ctx *ctx;

        /**
         * Grant references of the ring that holds the request descriptors.
         * See ring_n_pages below to know the number of used refs in this array.
         */
        grant_ref_t ring_ref[MAX_RING_PAGES];

        /*
         * Size of the each rings, expressed in number of requests.
         * Common to each queues.
         * TODO Do we really need to keep this around?
         */
        int ring_size;

        /**
         * Intermediate requests. The array is managed as a stack, with n_reqs_free
         * pointing to the top of the stack, at the next available intermediate
         * request.
         */
        struct td_xenblkif_req *reqs;

        /**
         * Protect requests list
         */
        pthread_mutex_t mutex;

        int complete_depth;

        /**
         * Stack pointer to the aforementioned stack.
         */
        int n_reqs_free;

        blkif_request_t **reqs_free;

        /**
         * Request buffer cache.
         */
        void **reqs_bufcache;
        unsigned n_reqs_bufcache_free;
        event_id_t reqs_bufcache_evtid;

        struct {
            /**
             * Pointer to he pending barrier request.
             */
            blkif_request_t *msg;

            /**
             * Tells whether the write I/O part of a barrier request (if any) has
             * completed.
             */
            bool io_done;

            /**
             * I/O error code for the write I/O part of a barrier request (if any).
             */
            int io_err;
        } barrier;

	/**
	 * Tells whether a ring check has been requested but not performed yet.
	 *
	 * When we give up on the ring with requests still in it (we stopped at a
	 * barrier request, or we ran out of free request slots) we do not re-arm
	 * the ring for front-end notifications, so the guest goes silent. The ring
	 * check requested at that point is then the only thing that will bring us
	 * back to the ring, and losing it stalls the ring for good.
	 *
	 * Completions may run in a driver thread (see TD_DRIVER_THREADED, e.g.
	 * qcow2) and request a ring check while the main thread is unscheduling
	 * one, so this flag records the request and keeps the unschedule from
	 * cancelling a request it has not honoured.
	 *
	 * Accessed with __atomic_* (SEQ_CST), not under @mutex: what makes the
	 * request safe is its ordering against the arming of the event, and
	 * sched/unsched are called both with and without @mutex held.
	 */
	bool chkrng_pending;
	pthread_mutex_t mutex_chkrng;

	event_id_t chkrng_event;
        event_id_t stoppolling_event;

        bool in_polling;

        event_id_t kick_defer_event;
        bool kick_defer_armed;

        /**
         * NOTE: reuse an already defined struct but not every fields are used.
         */
        struct td_xenblkif_stats stats;

        /**
         * Back pointer to the block interface owning the queue
         */
        struct td_xenblkif* blkif;

    } queues[BLKIF_MAX_QUEUES];

    /**
     * Number of pages in each rings that holds the request descriptors.
     * Common to each queues.
     */
    unsigned int ring_n_pages;

    /**
     * Pointer to the actual VBD.
     */
    struct td_vbd_handle *vbd;

    /**
     * stats
     */
    struct td_xenblkif_stats stats;

    stats_t vbd_stats;

    struct {
        /**
         * Root directory of the stats.
         */
        char *root;

        /**
         * Xenbus ring
         */
        struct shm io_ring;

        /**
         * blkback-style stats. We keep all seven of them in a single file
         * because keeping each one in a separate file requires an entire
         * page because of mmap(2). The order is: ds_req, f_req, oo_req,
         * rd_req, rd_sect, wr_req, and wr_sect.
         */
        struct shm stats;

        time_t last;
    } xenvbd_stats;

	_Atomic bool dead;

	int poll_duration; /* microseconds; 0 means no polling. */
	int poll_idle_threshold;

	/*
	 * Maximum number of segments of an indirect request, as announced to
	 * the front-end in feature-max-indirect-segments. 0 = no indirect
	 * requests.
	 */
	unsigned int indirect_max_segments;

	/*
	 * Deferred kick: hold the response push while at least
	 * kick_defer_max_held requests are in flight, until that many responses
	 * are ready or kick_defer_max_usecs elapsed since the first held one.
	 * 0 for either = off.
	 * Given by tapback (XenStore keys kick-defer-duration and
	 * kick-defer-count) at connect.
	 */
	unsigned int kick_defer_max_usecs;
	unsigned int kick_defer_max_held;
};

#define RING_DEBUG(blkif, fmt, args...)                                     \
    DPRINTF("%d/%d, ring=%p: "fmt, (blkif)->domid, (blkif)->devid, (blkif), \
        ##args);

#define RING_ERR(blkif, fmt, args...)                                       \
    EPRINTF("%d/%d, ring=%p: "fmt, (blkif)->domid, (blkif)->devid, (blkif), \
        ##args);

/**
 * Connects the tapdisk to the shared ring.
 *
 * @param domid the ID of the guest domain
 * @param devid the device ID
 * @param grefs the grant references
 * @param order number of grant references
 * @param port event channel port of the guest domain to use for ring
 * notifications
 * @param proto protocol (native, x86, or x64)
 * @param poll_duration polling duration (microseconds; 0 means no polling)
 * @param poll_idle_threshold CPU threshold above which we permit polling
 * @param kick_defer_duration maximum time in microseconds a response is held
 * (0 means no deferral)
 * @param kick_defer_count number of held responses that ends the deferral
 * (0 means no deferral)
 * @param pool name of the context
 * @param vbd the VBD
 * @returns 0 on success
 */
int
tapdisk_xenblkif_connect(domid_t domid, int devid, const grant_ref_t grefs[][MAX_RING_PAGES],
                         int order, int nr_queues, evtchn_port_t* ports, bool persistent_grant,
                         unsigned int indirect_max_segments,
                         int proto, int poll_duration, int poll_idle_threshold,
                         unsigned int kick_defer_duration,
                         unsigned int kick_defer_count,
                         const char *pool, td_vbd_t * vbd);

/**
 * Disconnects the tapdisk from the shared ring.
 *
 * @param domid the domain ID of the guest domain
 * @param devid the device ID of the VBD
 *
 * @returns 0 on success, or one of the following error codes:
 * -ENODEV: no such domain and/or device
 * -EBUSY: there are pending requests in the ring
 * -ESHUTDOWN: there are pending requests and the VBD is paused
 */
int
tapdisk_xenblkif_disconnect(const domid_t domid, const int devid);

/**
 * Destroys a XEN block interface.
 *
 * @param blkif the block interface to destroy
 */
int
tapdisk_xenblkif_destroy(struct td_xenblkif * blkif);

/**
 * Destroys a dead block interface if all its queues are drained.
 * Main thread only.
 *
 * @param blkif a dead block interface
 * @returns true if the block interface was destroyed
 */
bool
tapdisk_xenblkif_reap(struct td_xenblkif *blkif);

/**
 * Searches all block interfaces in all contexts for a block interface
 * having the specified domain and device ID. Dead block interfaces are
 * ignored.
 *
 * @param domid the domain ID
 * @param devid the device ID
 * @returns a pointer to the block interface if found, else NULL
 */
struct td_xenblkif *
tapdisk_xenblkif_find(const domid_t domid, const int devid);

/**
 * Returns the event ID associated with the event channel. Since the event
 * channel can be shared by multiple block interfaces, the event ID will be
 * shared as well.
 */
extern event_id_t
tapdisk_xenblkif_evtchn_event_id(const struct td_blkif_queue *queue);

/**
 * Returns the event ID associated wit checking the ring. This is a private
 * event.
 */
extern event_id_t
tapdisk_xenblkif_chkrng_event_id(const struct td_blkif_queue * const queue);

/**
 * Returns the event ID associated with stopping polling. This is a private
 * event.
 */
extern event_id_t
tapdisk_xenblkif_stoppolling_event_id(const struct td_blkif_queue * const queue);

/**
 * Deferred kick deadline callback; registered in td-blkif.c.
 */
void
tapdisk_xenblkif_cb_kick_deadline(event_id_t id, char mode, void *private);

/**
 * Updates ring stats.
 */
int
tapdisk_xenblkif_ring_stats_update(struct td_xenblkif *blkif);

/**
 * Suspends the operation of the ring. NB the operation of the ring might
 * have been already suspended.
 */
void
tapdisk_xenblkif_suspend(struct td_xenblkif * const blkif);

/**
 * Resumes the operation of the ring.
 */
void
tapdisk_xenblkif_resume(struct td_xenblkif * const blkif);

/**
 * Tells how many requests are pending.
 */
int
tapdisk_xenblkif_reqs_pending(const struct td_blkif_queue * const queue);

/**
 * Schedules the cessation of polling.
 */
void
tapdisk_xenblkif_sched_stoppolling(const struct td_blkif_queue *queue);

/**
 * Unschedules the cessation of polling.
 */
void
tapdisk_xenblkif_unsched_stoppolling(const struct td_blkif_queue *queue);

/**
 * Start polling the queue now.
 */
void
tapdisk_start_polling(struct td_blkif_queue *queue);

/**
 * Start polling all queues now.
 */
void
tapdisk_start_polling_all_queues(struct td_xenblkif *blkif);

/**
 * Schedules a ring check. Safe to call from any thread: the request is recorded
 * in @blkif->chkrng_pending so that a concurrent
 * tapdisk_xenblkif_unsched_chkrng() cannot cancel it.
 */
void
tapdisk_xenblkif_sched_chkrng(struct td_blkif_queue *queue);

/**
 * Unschedules the ring check, unless a ring check has been requested and not
 * honoured yet, in which case the event is left armed.
 */
void
tapdisk_xenblkif_unsched_chkrng(struct td_blkif_queue *queue);

/**
 * Tells whether a barrier request can be completed.
 */
bool
tapdisk_xenblkif_barrier_should_complete(
		const struct td_blkif_queue * const queue);

/*
 * Return index of the queue
 */
static inline td_queue_id_t
tapdisk_xenblkif_queue_id(const struct td_blkif_queue* queue) {
    return queue - queue->blkif->queues;
}

#endif /* __TD_BLKIF_H__ */

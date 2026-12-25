#include "ui_internal.h"

#ifdef UI_DEBUG_FOREIGN_DRAIN
int ui_debug_foreign_drain;
#endif
#ifdef UI_DEBUG_RECVBATCH
int ui_debug_batch_live;
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <poll.h>
#include <linux/io_uring.h>

#ifndef IORING_FEAT_NO_SQARRAY
#define IORING_FEAT_NO_SQARRAY (1U << 10)
#endif
#ifndef IORING_SETUP_NO_SQARRAY
#define IORING_SETUP_NO_SQARRAY (1U << 16)
#endif

#define UI_URING_ENTRIES 1024
#define UI_IO_TIMEOUT_MS 5000

/* ENOMEM from io_uring_setup is a machine-wide RLIMIT_MEMLOCK quota
 * that clears within milliseconds under load, so a short bounded retry
 * with backoff is worth more than giving up on the ring entirely --
 * every I/O op on that vCPU degrades to a blocking syscall without it. */
#define UI_RING_SETUP_RETRIES    3
#define UI_RING_SETUP_BACKOFF_MS 1

/* Buffer ring defaults */
#define UI_BUF_RING_COUNT    256
#define UI_BUF_RING_BUF_SIZE 2048

/* Extract fields from io_uring_recvmsg_out stored in buffer ring.
 * The kernel reserves msg_namelen bytes for the source address after the
 * header, regardless of the actual namelen written to recvmsg_out. */
static inline struct io_uring_recvmsg_out *
ui_recvmsg_out(void *buf)
{
    return (struct io_uring_recvmsg_out *)buf;
}
static inline struct sockaddr *
ui_recvmsg_name(struct io_uring_recvmsg_out *o, uint32_t reserved_namelen)
{
    (void)reserved_namelen;
    return (struct sockaddr *)((unsigned char *)o + sizeof(*o));
}
static inline void *
ui_recvmsg_payload(struct io_uring_recvmsg_out *o, uint32_t reserved_namelen,
                   uint32_t reserved_controllen)
{
    return (unsigned char *)o + sizeof(*o) + reserved_namelen + reserved_controllen;
}
static inline socklen_t
ui_recvmsg_namelen(struct io_uring_recvmsg_out *o)
{
    return o->namelen;
}
static inline size_t
ui_recvmsg_payloadlen(struct io_uring_recvmsg_out *o)
{
    return o->payloadlen;
}

static int
ui_uring_setup(unsigned entries, struct io_uring_params *p)
{
    return (int)syscall(__NR_io_uring_setup, entries, p);
}

int
ui_uring_enter(int ring_fd, unsigned to_submit, unsigned min_complete,
               unsigned flags)
{
    return (int)syscall(__NR_io_uring_enter, ring_fd, to_submit,
                        min_complete, flags, NULL, 0);
}

/* Back off between io_uring_setup retries. Must not touch the scheduler
 * (a plain blocking sleep here is fine: this runs before the vCPU has
 * any goro of its own, during ring creation). */
static void
ui_ring_backoff(void)
{
    struct timespec ts = {
        .tv_sec  = 0,
        .tv_nsec = (long)UI_RING_SETUP_BACKOFF_MS * 1000000L,
    };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
}

/* Test hook: force io_uring_setup to fail, so tests can exercise the
 * degraded-path fallbacks without needing to exhaust RLIMIT_MEMLOCK.
 * Only consulted in ui_vcpu_ensure_ring; unset (the normal case) costs
 * one getenv per ring creation, which happens once per vCPU. */
static int
ui_ring_setup_disabled(void)
{
    static int cached = -1;
    if (cached < 0)
    {
        const char *e = getenv("UI_TEST_NO_RING");
        cached = (e && *e && atoi(e) != 0) ? 1 : 0;
    }
    return cached;
}

int
ui_vcpu_ensure_ring(ui_vCPU *v)
{
    if (v->ring_fd >= 0)
        return 0;
    if (ui_ring_setup_disabled())
        return -1;

    struct io_uring_params p;
    int last_errno = 0;

    for (int attempt = 0; attempt <= UI_RING_SETUP_RETRIES; attempt++)
    {
        if (attempt > 0)
            ui_ring_backoff();

        memset(&p, 0, sizeof(p));
        /* Each vCPU is the sole issuer of its ring. DEFER_TASKRUN defers
         * completion processing to explicit io_uring_enter(GETEVENTS) calls,
         * eliminating kernel IPIs and improving cache locality.
         *
         * TASKRUN_FLAG (Linux 5.19+) additionally tells us *when* the
         * kernel has deferred task work to run: it raises IORING_SQ_TASKRUN
         * in the SQ ring flags.  Without it every scheduler pass has to
         * issue an io_uring_enter(GETEVENTS) just to find out that there
         * is nothing to reap. */
        p.flags = IORING_SETUP_SINGLE_ISSUER |
                  IORING_SETUP_DEFER_TASKRUN |
                  IORING_SETUP_COOP_TASKRUN |
                  IORING_SETUP_NO_SQARRAY |
                  IORING_SETUP_TASKRUN_FLAG;

        v->ring_fd = ui_uring_setup(UI_URING_ENTRIES, &p);
        if (v->ring_fd >= 0)
        {
            v->taskrun_flag = 1;
        }
        else
        {
            /* Kernel without TASKRUN_FLAG (or without the other flags):
             * retry without it before giving up on the rest. */
            memset(&p, 0, sizeof(p));
            p.flags = IORING_SETUP_SINGLE_ISSUER |
                      IORING_SETUP_DEFER_TASKRUN |
                      IORING_SETUP_COOP_TASKRUN |
                      IORING_SETUP_NO_SQARRAY;
            v->ring_fd = ui_uring_setup(UI_URING_ENTRIES, &p);
            if (v->ring_fd >= 0)
                v->taskrun_flag = 0;
        }
        if (v->ring_fd < 0)
        {
            /* Fallback: kernel too old for the flags above */
            memset(&p, 0, sizeof(p));
            p.flags = 0;
            v->ring_fd = ui_uring_setup(UI_URING_ENTRIES, &p);
        }
        if (v->ring_fd >= 0)
            break;

        last_errno = errno;

        /* Retry only quota-transient failures. io_uring_setup charges the
         * ring against RLIMIT_MEMLOCK (accounting in __io_account_mem), and
         * that quota is per-uid across the whole machine with delayed
         * release, so ENOMEM/ENOSPC routinely clear within milliseconds
         * under load. EINVAL/EPERM are deterministic (unsupported kernel,
         * seccomp) -- retrying those just burns wall-clock at startup. */
        if (last_errno != ENOMEM && last_errno != ENOSPC)
            return -1;
    }
    if (v->ring_fd < 0)
    {
        errno = last_errno;
        return -1;
    }

    v->no_sq_array = (p.flags & IORING_SETUP_NO_SQARRAY) != 0;

    size_t sq_size = p.sq_off.array + p.sq_entries * sizeof(unsigned);
    size_t cq_size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    size_t sqes_size = p.sq_entries * sizeof(struct io_uring_sqe);

    void *sq_ptr = MAP_FAILED;
    void *cq_ptr = MAP_FAILED;

    sq_ptr = mmap(0, sq_size, PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_POPULATE, v->ring_fd,
                  IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) goto err;

    cq_ptr = mmap(0, cq_size, PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_POPULATE, v->ring_fd,
                  IORING_OFF_CQ_RING);
    if (cq_ptr == MAP_FAILED) goto err;

    v->sq_sqes = mmap(0, sqes_size,
                      PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_POPULATE, v->ring_fd,
                      IORING_OFF_SQES);
    if (v->sq_sqes == MAP_FAILED) goto err;

    v->sq_ring_ptr = sq_ptr;
    v->cq_ring_ptr = cq_ptr;
    v->sq_ring_size = sq_size;
    v->cq_ring_size = cq_size;
    v->sqes_size = sqes_size;

    v->sq_head = (unsigned *)(sq_ptr + p.sq_off.head);
    v->sq_tail = (unsigned *)(sq_ptr + p.sq_off.tail);
    v->sq_ring_mask = (unsigned *)(sq_ptr + p.sq_off.ring_mask);
    v->sq_ring_entries = (unsigned *)(sq_ptr + p.sq_off.ring_entries);
    v->sq_flags = (unsigned *)(sq_ptr + p.sq_off.flags);
    v->sq_array = (unsigned *)(sq_ptr + p.sq_off.array);

    v->cq_head = (unsigned *)(cq_ptr + p.cq_off.head);
    v->cq_tail = (unsigned *)(cq_ptr + p.cq_off.tail);
    v->cq_ring_mask = (unsigned *)(cq_ptr + p.cq_off.ring_mask);
    v->cq_ring_entries = (unsigned *)(cq_ptr + p.cq_off.ring_entries);
    v->cq_cqes = (struct io_uring_cqe *)(cq_ptr + p.cq_off.cqes);

    /* Hand the ring our own event_fd so the kernel posts to it on every
     * completion.  This is what makes a single ppoll(event_fd) a complete
     * wake channel: without it a parked vCPU cannot observe an I/O
     * completion at all and only a poll timeout will reveal one.
     *
     * DEFER_TASKRUN does not defeat this — the completion's task_work
     * runs on the vCPU thread and signals the eventfd from there.
     * Verified to fire for socket completions under SINGLE_ISSUER +
     * DEFER_TASKRUN + COOP_TASKRUN.
     *
     * Failure is not fatal: ui_vcpu_idle() falls back to a short block
     * timeout, which is slower to wake but still correct. */
    v->cq_eventfd = 0;
    if (v->event_fd >= 0 &&
        syscall(__NR_io_uring_register, v->ring_fd,
                IORING_REGISTER_EVENTFD, &v->event_fd, 1) == 0)
        v->cq_eventfd = 1;

    return 0;

err:
    if (v->sq_sqes && v->sq_sqes != MAP_FAILED)
        munmap(v->sq_sqes, sqes_size);
    if (cq_ptr && cq_ptr != MAP_FAILED)
        munmap(cq_ptr, cq_size);
    if (sq_ptr && sq_ptr != MAP_FAILED)
        munmap(sq_ptr, sq_size);
    if (v->ring_fd >= 0) close(v->ring_fd);
    v->ring_fd = -1;
    return -1;
}

/* ── Provided buffer ring for multishot recvmsg ── */

int
ui_vcpu_ensure_buf_ring(ui_vCPU *v)
{
    if (v->bgid >= 0)
        return 0;
    if (v->ring_fd < 0)
        return -1;

    v->bgid = v->id;
    v->buf_ring_count = UI_BUF_RING_COUNT;
    v->buf_ring_buf_size = UI_BUF_RING_BUF_SIZE;

    struct io_uring_buf_reg reg;
    memset(&reg, 0, sizeof(reg));
    reg.ring_addr    = 0;
    reg.ring_entries = (uint32_t)v->buf_ring_count;
    reg.bgid         = (uint16_t)v->bgid;
    reg.flags        = IOU_PBUF_RING_MMAP;

    int ret = (int)syscall(__NR_io_uring_register, v->ring_fd,
                           IORING_REGISTER_PBUF_RING, &reg, 1);
    if (ret < 0)
    {
        v->bgid = -1;
        return -1;
    }

    off_t mmap_offset = IORING_OFF_PBUF_RING |
                        ((uint64_t)(uint32_t)v->bgid << IORING_OFF_PBUF_SHIFT);
    v->buf_ring_mmap_sz = sizeof(struct io_uring_buf_ring) +
                          (size_t)v->buf_ring_count * sizeof(struct io_uring_buf);
    v->buf_ring = mmap(0, v->buf_ring_mmap_sz,
                       PROT_READ | PROT_WRITE, MAP_SHARED,
                       v->ring_fd, mmap_offset);
    if (v->buf_ring == MAP_FAILED)
        goto err_unreg;

    size_t data_size = (size_t)v->buf_ring_count * (size_t)v->buf_ring_buf_size;
    v->buf_ring_bufs = mmap(0, data_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (v->buf_ring_bufs == MAP_FAILED)
        goto err_munmap;

    for (int i = 0; i < v->buf_ring_count; i++)
    {
        v->buf_ring->bufs[i].addr =
            (uint64_t)(uintptr_t)((unsigned char *)v->buf_ring_bufs +
                                  (size_t)i * (size_t)v->buf_ring_buf_size);
        v->buf_ring->bufs[i].len = (uint32_t)v->buf_ring_buf_size;
        v->buf_ring->bufs[i].bid = (uint16_t)i;
        v->buf_ring->bufs[i].resv = 0;
    }
    __sync_synchronize();
    v->buf_ring->tail = (uint16_t)v->buf_ring_count;
    return 0;

err_munmap:
    munmap(v->buf_ring, v->buf_ring_mmap_sz);
    v->buf_ring = NULL;
err_unreg:
    syscall(__NR_io_uring_register, v->ring_fd,
            IORING_UNREGISTER_PBUF_RING, &reg, 1);
    v->bgid = -1;
    return -1;
}

void
ui_vcpu_destroy_buf_ring(ui_vCPU *v)
{
    if (v->bgid < 0)
        return;

    struct io_uring_buf_reg reg;
    memset(&reg, 0, sizeof(reg));
    reg.ring_entries = (uint32_t)v->buf_ring_count;
    reg.bgid         = (uint16_t)v->bgid;
    syscall(__NR_io_uring_register, v->ring_fd,
            IORING_UNREGISTER_PBUF_RING, &reg, 1);

    if (v->buf_ring && v->buf_ring != MAP_FAILED)
        munmap(v->buf_ring, v->buf_ring_mmap_sz);
    if (v->buf_ring_bufs && v->buf_ring_bufs != MAP_FAILED)
        munmap(v->buf_ring_bufs,
               (size_t)v->buf_ring_count * (size_t)v->buf_ring_buf_size);
    v->buf_ring = NULL;
    v->buf_ring_bufs = NULL;
    v->bgid = -1;
    v->buf_ring_count = 0;
    v->buf_ring_buf_size = 0;
}

static struct io_uring_sqe *
ui_uring_get_sqe(ui_vCPU *v)
{
    unsigned head = *v->sq_head;
    unsigned next_tail = *v->sq_tail + 1;
    if (next_tail - head > *v->sq_ring_entries)
        return NULL;
    struct io_uring_sqe *sqe = &v->sq_sqes[*v->sq_tail & *v->sq_ring_mask];
    memset(sqe, 0, sizeof(*sqe));
    return sqe;
}

/* Submit a single SQE to the kernel */
static void
ui_uring_submit(ui_vCPU *v)
{
    unsigned tail = *v->sq_tail;
    unsigned mask = *v->sq_ring_mask;

    /* NO_SQARRAY: kernel reads SQEs directly from sq_sqes array */
    if (!v->no_sq_array)
        v->sq_array[tail & mask] = tail & mask;

    /* Publish the new tail with a release store: the SQE (and sq_array)
     * writes above must be visible to the kernel before it can see the
     * tail.  A release store is what the ordering needs - a full fence
     * (mfence) would also order unrelated loads and stores. */
    __atomic_store_n(v->sq_tail, tail + 1, __ATOMIC_RELEASE);

    /* Track pending requests */
    v->uring_pending++;

    /* Submit via single syscall, flush pending completions */
    ui_uring_enter(v->ring_fd, 1, 0, IORING_ENTER_GETEVENTS);
}

/* ── Idle wait: block until any wake source signals ── */

/* One ppoll(event_fd) covers every wake source:
 *   - cross-vCPU wakeup: the waker writes event_fd (ui_wake_vcpu)
 *   - I/O completion:    the ring posts to event_fd (IORING_REGISTER_EVENTFD)
 *   - sleepq deadline:   the caller's timeout
 * so a parked vCPU costs one syscall per wake instead of a fixed-rate
 * timer poll.  The timeout is a lost-wakeup watchdog, not a poll interval.
 */
void
ui_uring_idle_wait(ui_vCPU *v, uint64_t wait_us)
{
    /* Flush deferred completions via GETEVENTS (required by DEFER_TASKRUN).
     * This must happen BEFORE blocking on eventfd so that I/O completions
     * that arrived during ui_schedule() are reaped.
     *
     * With TASKRUN_FLAG the kernel tells us whether it has deferred task
     * work at all; when it has none, the enter would be a syscall with
     * nothing to do, and a parked vCPU pays it on every wake. */
    if (v->ring_fd >= 0)
    {
        if (ui_uring_taskrun_pending(v))
            ui_uring_enter(v->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
        ui_uring_drain(v);
    }

    /* The drain above may have queued runq work (same-vCPU CQE wakeups
     * bypass eventfd entirely).  Never block with runnable goroutines:
     * return and let the schedule loop run them. */
    if (!ui_runq_empty(v))
        return;

    struct timespec ts = {
        .tv_sec = (time_t)(wait_us / 1000000),
        .tv_nsec = (long)(wait_us % 1000000) * 1000,
    };
    struct pollfd pfd = { .fd = v->event_fd, .events = POLLIN };

    int ret = ppoll(&pfd, 1, &ts, NULL);
    if (ret > 0)
    {
        /* Drain the whole counter: it accumulates one increment per CQE
         * as well as per cross-vCPU wakeup, so leaving a stale count
         * behind would make the next block return spuriously. */
        uint64_t val;
        while (read(v->event_fd, &val, sizeof(val)) == sizeof(val))
            ;
    }

    /* On wakeup, re-flush completions (I/O may have completed while
     * we were blocked; the CQE itself only appears after GETEVENTS
     * under DEFER_TASKRUN). */
    if (v->ring_fd >= 0)
    {
        ui_uring_enter(v->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
        ui_uring_drain(v);
    }
}

static void
ui_recvmulti_retire_free(ui_vCPU *v, struct ui_RecvMulti *rm);

/* Drain all available CQEs, waking goroutines */
void
ui_uring_drain(ui_vCPU *v)
{
#ifdef UI_DEBUG_FOREIGN_DRAIN
    if (v && ui_this_vcpu && v != ui_this_vcpu)
        __atomic_fetch_add(&ui_debug_foreign_drain, 1, __ATOMIC_RELAXED);
#endif
    if (!v || v->ring_fd < 0)
        return;

    unsigned head = *v->cq_head;
    unsigned tail = *v->cq_tail;
    unsigned mask = *v->cq_ring_mask;

    while (head != tail)
    {
        struct io_uring_cqe *cqe = &v->cq_cqes[head & mask];

        if (cqe->user_data & 1)
        {
            /* ── Multishot recvmsg completion ──
             * user_data encoding: bit0 = multishot op, bit2 = the
             * ASYNC_CANCEL we submitted from ui_RecvMultiClose. */
            struct ui_RecvMulti *rm = (struct ui_RecvMulti *)(uintptr_t)(cqe->user_data & ~1ULL);

            if (cqe->user_data & 4)
            {
                /* Cancel completion — the kernel guarantees no further
                 * CQEs for this rm after the multishot terminal + cancel
                 * completion have both been reaped, so free here. */
                rm->cancel_seen = 1;
                if (rm->retired && rm->terminal_seen)
                    ui_recvmulti_retire_free(v, rm);
                goto skip;
            }

            if (cqe->res < 0 || !(cqe->flags & IORING_CQE_F_MORE))
                rm->terminal_seen = 1;

            if (!__atomic_load_n(&rm->active, __ATOMIC_ACQUIRE))
            {
                if (__atomic_load_n(&rm->retired, __ATOMIC_ACQUIRE) &&
                    rm->terminal_seen && rm->cancel_seen)
                    ui_recvmulti_retire_free(v, rm);
                goto skip;
            }

            if (cqe->flags & IORING_CQE_F_BUFFER && cqe->res > 0)
            {
                int bid = (int)((cqe->flags >> IORING_CQE_BUFFER_SHIFT) &
                                (unsigned)(v->buf_ring_count - 1));
                void *buf = (unsigned char *)v->buf_ring_bufs +
                            (size_t)bid * (size_t)v->buf_ring_buf_size;
                struct io_uring_recvmsg_out *o = ui_recvmsg_out(buf);

                rm->cb(rm->ctx,
                       ui_recvmsg_name(o, rm->msg_namelen),
                       ui_recvmsg_namelen(o),
                       ui_recvmsg_payload(o, rm->msg_namelen,
                                           rm->msg_controllen),
                       ui_recvmsg_payloadlen(o));

                /* Non-INC buffer rings consume the buffer; return it so a
                 * long-lived multishot does not die after 256 datagrams. */
                if (v->buf_ring)
                {
                    uint16_t tail = v->buf_ring->tail;
                    struct io_uring_buf *rb =
                        &v->buf_ring->bufs[tail &
                            (uint16_t)(v->buf_ring_count - 1)];
                    rb->addr = (uint64_t)(uintptr_t)buf;
                    rb->len = (uint32_t)v->buf_ring_buf_size;
                    rb->bid = (uint16_t)bid;
                    rb->resv = 0;
                    __sync_synchronize();
                    v->buf_ring->tail = tail + 1;
                }
            }

            if (cqe->res < 0 || !(cqe->flags & IORING_CQE_F_MORE))
            {
                /* Error, cancellation, or normal multishot termination. */
                __atomic_store_n(&rm->terminal_seen, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&rm->active, 0, __ATOMIC_RELEASE);
                if (v->uring_pending > 0)
                    v->uring_pending--;
            }
        }
        else if (cqe->user_data & 2)
        {
            /* ── Batch send/recv completion ──
             * user_data = &batch->ops[i] | 2; the slot maps the CQE back
             * to its msgvec index so msg_len is filled in per message. */
            struct ui_BatchOp *op =
                (struct ui_BatchOp *)(uintptr_t)(cqe->user_data & ~3ULL);
            struct ui_Batch *b = op->batch;
            int res = cqe->res;

            pthread_spin_lock(&b->lock);
            b->msgvec[op->index].msg_len = res > 0 ? (unsigned)res : 0;
            if (res >= 0)
                b->ok++;
            else if (b->first_err == 0)
                b->first_err = res;
            b->count++;

            int ready = b->want_all ? (b->count == (int)b->total)
                                    : (b->count >= 1);
            if (b->active && ready && b->goro != v->current)
                ui_wakeup(b->goro);
            int done = b->count == (int)b->total;
            pthread_spin_unlock(&b->lock);

            if (v->uring_pending > 0)
                v->uring_pending--;

            /* The ring's reference is dropped once every submitted op has
             * produced a CQE (data or ECANCELED).  The caller drops its
             * own reference after it finishes reading the results. */
            if (done && __atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) == 0)
            {
                pthread_spin_destroy(&b->lock);
#ifdef UI_DEBUG_RECVBATCH
                __atomic_fetch_sub(&ui_debug_batch_live, 1, __ATOMIC_RELAXED);
#endif
                free(b);
            }
        }
        else if (cqe->user_data != 0)
        {
            /* ── Regular goro I/O completion ──
             * CAS on io_pending (1→0) ensures we only act if the goro is still
             * actually waiting for this I/O.  If the goro was already recycled
             * or reallocated, io_pending will be 0 and the CAS fails,
             * preventing stale CQEs from corrupting reused goro memory.
             *
             * If g == v->current, the goro called ui_uring_drain from within
             * ui_io_submit_and_wait's own completion check loop — it will see
             * io_pending==0 and return on its own.  Do NOT ui_wakeup the
             * current goroutine (that would double-schedule it). */
            ui_Goro *g = (ui_Goro *)(uintptr_t)cqe->user_data;
            if (__sync_bool_compare_and_swap(&g->io_pending, 1, 0)) {
                g->io_result = cqe->res;
                if (g != v->current) {
                    /* CQE arrived on v's ring → the goro submitted on v and
                     * parked on v (a parked goro is not in any runq, so it
                     * cannot be stolen and its home_vcpu cannot change).
                     * Enqueue directly on THIS vCPU's runq and verify it
                     * actually landed — a silent insert failure would leave
                     * the goro parked forever with io_pending==0.  (The
                     * generic ui_wakeup() path remains for the rare
                     * home-mismatch case.) */
                    if (g->home_vcpu == v->id)
                    {
                        g->state = UI_READY;
                        pthread_spin_lock(&v->runq_lock);
                        ui_runq_insert_locked(v, g);
                        if (g->prev == NULL)
                        {
                            fprintf(stderr,
                                    "\nFATAL: CQE wakeup failed to enqueue "
                                    "goro %p on v%d (state=%d)\n",
                                    (void *)g, v->id, g->state);
                            _exit(1);
                        }
                        pthread_spin_unlock(&v->runq_lock);
                    }
                    else
                    {
                        ui_wakeup(g);
                    }
                } else {
                    g->state = UI_READY;
                }
            }
            if (v->uring_pending > 0)
                v->uring_pending--;
        }
        else
        {
            /* Batch intermediate / user_data == 0 completions */
            if (v->uring_pending > 0)
                v->uring_pending--;
        }
skip:
        head++;
    }
    /* Release store: the CQEs we consumed must not be recycled by the
     * kernel before we are done with them. */
    __atomic_store_n(v->cq_head, head, __ATOMIC_RELEASE);
}

/* Does the kernel have deferred task work for this ring?
 *
 * With IORING_SETUP_TASKRUN_FLAG the kernel raises IORING_SQ_TASKRUN in
 * the SQ ring flags whenever it has deferred task work to run (the
 * completion accounting that DEFER_TASKRUN postpones).  When the flag
 * is clear there is nothing to run and the io_uring_enter(GETEVENTS)
 * that would run it is a syscall with no work to do - the scheduler
 * would otherwise pay ~1us on every pass while an I/O is outstanding.
 *
 * Rings set up without TASKRUN_FLAG (old kernel) always report "work
 * pending", which keeps the previous behaviour. */
int
ui_uring_taskrun_pending(ui_vCPU *v)
{
    if (!v || !v->taskrun_flag || !v->sq_flags)
        return 1;
    return (*v->sq_flags & IORING_SQ_TASKRUN) != 0;
}

/* Helper: submit I/O op, yield, wait for completion */
static ssize_t
ui_io_submit_and_wait(ui_vCPU *v, struct io_uring_sqe *sqe)
{
    ui_Goro *cur = v->current;
    sqe->user_data = (uint64_t)(uintptr_t)cur;
    cur->io_pending = 1;
    ui_uring_submit(v);

    cur->io_token++;  /* 接线代际令牌：新 I/O 世代（原为自指指针，从未被读取） */

    /* Drain any immediate completion BEFORE setting state to WAITING.
     * If the I/O completed instantly (within the io_uring_enter syscall),
     * ui_uring_drain will CAS io_pending 1→0 and set io_result.
     * Return immediately — no state change needed, the goro is still running. */
    ui_uring_drain(v);

    /* Optimistic spin: I/O that completes microseconds after the inline
     * drain would otherwise pay a full switch-out/switch-in round trip.
     * Spin briefly while the vCPU has nothing else to run and catch the
     * completion here.  With DEFER_TASKRUN the CQE only becomes visible
     * once an io_uring_enter(GETEVENTS) runs the deferred task work, so
     * the loop re-checks TASKRUN each iteration and only enters the
     * kernel when there is deferred work; otherwise it just pauses.
     *
     * Two guards bound the spin so it can never hurt other goroutines:
     *   - the drain inside the loop can ready OTHER goros (same-vCPU
     *     CQE wakeups insert into this runq; cross-vCPU wakers push the
     *     standbyq), so re-check both after every drain/pause and yield
     *     immediately instead of holding the vCPU hostage;
     *   - with TASKRUN persistently raised (a CQE flood from other I/O
     *     on this ring) each iteration would otherwise pay a syscall,
     *     so cap the enter(GETEVENTS) count: past the cap the remaining
     *     deferred work is left for the scheduler's next pass, which
     *     re-enters on TASKRUN anyway. */
    if (cur->io_pending && ui_io_spin_iters &&
        ui_runq_empty(v) && !v->standbyq_head)
    {
        uint32_t enters = 0;
        for (uint32_t i = 0; i < ui_io_spin_iters; i++)
        {
            if (!cur->io_pending)
                break;
            if (ui_uring_taskrun_pending(v))
            {
                if (++enters > UI_IO_SPIN_MAX_ENTERS)
                    break;
                ui_uring_enter(v->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
                ui_uring_drain(v);
                if (!cur->io_pending || !ui_runq_empty(v))
                    break;
                continue;
            }
            if (v->standbyq_head)
                break;
            __builtin_ia32_pause();
        }
    }

    if (!cur->io_pending) {
        /* Fast path: I/O completed inline or during the optimistic spin,
         * no yield.
         * Yield every N completions for fairness (prevent I/O busy-loop from
         * starving other goros in cooperative scheduling). */
        if (ui_yield_io_mask && (++v->io_count & ui_yield_io_mask) == 0)
            ui_Yield();
        return cur->io_result;
    }

    cur->state = UI_WAITING;

    while (cur->io_pending)
    {
        cur->state = UI_WAITING;
        /* Yield and wait for completion */
        ui_switch(&cur->rsp, v->sched_rsp);
        v = ui_this_vcpu;
        if (v) ui_uring_drain(v);
    }

    return cur->io_result;
}

/* ── I/O operations — io_uring path with POSIX fallback ── */

ssize_t
ui_Read(int64_t fd, void *buf, size_t count) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return read(fd, buf, count);
    if (ui_vcpu_ensure_ring(v) < 0) return read(fd, buf, count);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return read(fd, buf, count);

    sqe->opcode = IORING_OP_READ;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)buf;
    sqe->len = count;
    sqe->off = -1;
    return ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_Write(int64_t fd, const void *buf, size_t count) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return write(fd, buf, count);
    if (ui_vcpu_ensure_ring(v) < 0) return write(fd, buf, count);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return write(fd, buf, count);

    sqe->opcode = IORING_OP_WRITE;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)buf;
    sqe->len = count;
    sqe->off = -1;
    return ui_io_submit_and_wait(v, sqe);
}

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif

ssize_t
ui_Writev(int64_t fd, const struct iovec *iov, int iovcnt) {
    if (iovcnt < 0 || iovcnt > IOV_MAX) return -EINVAL;
    if (iovcnt == 0) return 0;

    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return writev(fd, iov, iovcnt);
    if (ui_vcpu_ensure_ring(v) < 0) return writev(fd, iov, iovcnt);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return writev(fd, iov, iovcnt);

    sqe->opcode = IORING_OP_WRITEV;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)iov;
    sqe->len = (unsigned)iovcnt;
    sqe->off = -1;
    return ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_SpliceTo(int64_t dst_fd, int64_t src_fd, size_t len, unsigned int flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return splice(src_fd, NULL, dst_fd, NULL, len, flags);
    if (ui_vcpu_ensure_ring(v) < 0) return splice(src_fd, NULL, dst_fd, NULL, len, flags);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return splice(src_fd, NULL, dst_fd, NULL, len, flags);

    /* IORING_OP_SPLICE 槽位：fd=dst、off=off_out、splice_off_in=off_in、
     * rw_flags=flags、splice_fd_in=src（内核 6.x 布局，均已验证）。 */
    sqe->opcode = IORING_OP_SPLICE;
    sqe->fd = dst_fd;
    sqe->off = -1;                        /* off_out：当前位置 */
    sqe->splice_off_in = -1;              /* off_in：当前位置 */
    sqe->len = len;
    sqe->rw_flags = flags;
    sqe->splice_fd_in = src_fd;
    return ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_TryRead(int64_t fd, void *buf, size_t count) {
    ssize_t n = read(fd, buf, count);
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
        return ui_Read(fd, buf, count);
    return -1;
}

ssize_t
ui_TryWrite(int64_t fd, const void *buf, size_t count) {
    ssize_t n = write(fd, buf, count);
    if (n >= 0) return n;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
        return ui_Write(fd, buf, count);
    return -1;
}

int64_t
ui_Open(const char *pathname, int64_t flags, ...)
{
    va_list ap;
    mode_t mode = 0;
    if (flags & O_CREAT) { va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }
    return open(pathname, flags, mode);
}

ssize_t
ui_Recv(int64_t fd, void *buf, size_t count, int64_t flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return recv(fd, buf, count, flags);
    if (ui_vcpu_ensure_ring(v) < 0) return recv(fd, buf, count, flags);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return recv(fd, buf, count, flags);

    sqe->opcode = IORING_OP_RECV;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)buf;
    sqe->len = count;
    sqe->rw_flags = flags;
    return ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_Send(int64_t fd, const void *buf, size_t count, int64_t flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return send(fd, buf, count, flags);
    if (ui_vcpu_ensure_ring(v) < 0) return send(fd, buf, count, flags);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return send(fd, buf, count, flags);

    sqe->opcode = IORING_OP_SEND;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)buf;
    sqe->len = count;
    sqe->rw_flags = flags;
    return ui_io_submit_and_wait(v, sqe);
}

int64_t
ui_Connect(int64_t fd, const struct sockaddr *addr, socklen_t addrlen) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return connect(fd, addr, addrlen);
    if (ui_vcpu_ensure_ring(v) < 0) return connect(fd, addr, addrlen);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return connect(fd, addr, addrlen);

    sqe->opcode = IORING_OP_CONNECT;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)addr;
    sqe->off = addrlen;
    return (int)ui_io_submit_and_wait(v, sqe);
}

int64_t
ui_Accept(int64_t fd, struct sockaddr *addr, socklen_t *addrlen) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return accept(fd, addr, addrlen);
    if (ui_vcpu_ensure_ring(v) < 0) return accept(fd, addr, addrlen);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return accept(fd, addr, addrlen);

    sqe->opcode = IORING_OP_ACCEPT;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)addr;
    sqe->off = (unsigned long)(uintptr_t)addrlen;
    return (int)ui_io_submit_and_wait(v, sqe);
}

int64_t
ui_Close(int64_t fd) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return close(fd);
    if (ui_vcpu_ensure_ring(v) < 0) return close(fd);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return close(fd);

    sqe->opcode = IORING_OP_CLOSE;
    sqe->fd = fd;
    ssize_t ret = ui_io_submit_and_wait(v, sqe);
    return (ret < 0) ? (int)ret : 0;
}

int64_t
ui_Shutdown(int64_t fd, int64_t how) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return shutdown(fd, how);
    if (ui_vcpu_ensure_ring(v) < 0) return shutdown(fd, how);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return shutdown(fd, how);

    sqe->opcode = IORING_OP_SHUTDOWN;
    sqe->fd = fd;
    sqe->rw_flags = (unsigned)how;
    return (int)ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_SendMsg(int64_t fd, const struct msghdr *msg, int64_t flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return sendmsg(fd, msg, flags);
    if (ui_vcpu_ensure_ring(v) < 0) return sendmsg(fd, msg, flags);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return sendmsg(fd, msg, flags);

    sqe->opcode = IORING_OP_SENDMSG;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)msg;
    sqe->len = 1;
    sqe->msg_flags = (unsigned)flags;
    return ui_io_submit_and_wait(v, sqe);
}

ssize_t
ui_RecvMsg(int64_t fd, struct msghdr *msg, int64_t flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return recvmsg(fd, msg, flags);
    if (ui_vcpu_ensure_ring(v) < 0) return recvmsg(fd, msg, flags);

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe) return recvmsg(fd, msg, flags);

    sqe->opcode = IORING_OP_RECVMSG;
    sqe->fd = fd;
    sqe->addr = (unsigned long)(uintptr_t)msg;
    sqe->len = 1;
    sqe->msg_flags = (unsigned)flags;
    return ui_io_submit_and_wait(v, sqe);
}

/* Probe readiness on `fd` without the io_uring ring.
 *
 * MUST NOT block. This is the only POSIX fallback in this file that
 * used to wait forever (poll(..., -1)), which wedged the whole vCPU
 * thread inside poll() with no way for the scheduler to preempt it:
 * ui_Run's pthread_join never returned. The caller's O_NONBLOCK does
 * not help -- poll()'s blocking is governed by its own timeout
 * argument, not the fd's flags.
 *
 * Report readiness and let the caller park through the scheduler
 * instead, which is what ui_Read/ui_Write already do when the ring is
 * missing (they return EAGAIN from a plain read()). Callers treat a
 * negative return as "give up" -- sana/src/net/conn.c does
 * `if (ui_PollAdd(fd, POLLIN) < 0) return -1;` -- so -1 is already a
 * handled outcome everywhere this is called. */
static int
ui_PollAdd_fallback(int fd, unsigned events)
{
    struct pollfd pfd = { .fd = fd, .events = (short)events };
    int r = poll(&pfd, 1, 0);
    if (r < 0) return -1;
    if (r == 0) { errno = EAGAIN; return -1; }
    return 0;
}

int64_t
ui_PollAdd(int64_t fd, unsigned events) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return ui_PollAdd_fallback(fd, events);
    if (ui_vcpu_ensure_ring(v) < 0) return ui_PollAdd_fallback(fd, events);

    /* A full SQ is not a failure condition: per io_uring_get_sqe(3),
     * "the SQ ring is currently full and entries must be submitted for
     * processing before new ones can get allocated". Push the pending
     * batch and retry before concluding anything. */
    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe)
    {
        ui_uring_submit(v);
        sqe = ui_uring_get_sqe(v);
    }
    if (!sqe) return ui_PollAdd_fallback(fd, events);

    sqe->opcode = IORING_OP_POLL_ADD;
    sqe->fd = fd;
    sqe->poll_events = events;
    return (int)ui_io_submit_and_wait(v, sqe);
}

/* ── Multishot recvmsg + provided buffer ring ── */

struct ui_RecvMulti *
ui_RecvMulti(int64_t fd, ui_RecvMultiCb cb, void *ctx) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return NULL;
    if (ui_vcpu_ensure_ring(v) < 0) return NULL;
    if (ui_vcpu_ensure_buf_ring(v) < 0) return NULL;

    struct ui_RecvMulti *rm = (struct ui_RecvMulti *)calloc(1, sizeof(*rm));
    if (!rm) return NULL;

    rm->fd = fd;
    rm->vcpu = v->id;
    rm->active = 1;
    rm->cb = cb;
    rm->ctx = ctx;

    /* msghdr: kernel reads it during io_uring_enter, copies internally,
     * and never touches the original again for this multishot recv.
     * Source address is stored in the buffer ring via io_uring_recvmsg_out. */
    rm->msg.msg_name    = &rm->addr;
    rm->msg.msg_namelen = sizeof(rm->addr);
    rm->msg.msg_iov     = &rm->iov;
    rm->msg.msg_iovlen  = 1;
    rm->msg.msg_control = NULL;
    rm->msg.msg_controllen = 0;
    rm->msg_namelen    = sizeof(rm->addr);
    rm->msg_controllen = 0;

    struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
    if (!sqe)
    {
        free(rm);
        return NULL;
    }

    sqe->opcode    = IORING_OP_RECVMSG;
    sqe->fd        = fd;
    sqe->addr      = (uint64_t)(uintptr_t)&rm->msg;
    sqe->len       = 1;
    sqe->msg_flags = 0;
    sqe->flags    |= IOSQE_BUFFER_SELECT;
    sqe->buf_index = (uint16_t)v->bgid;
    sqe->ioprio   |= IORING_RECV_MULTISHOT;
    sqe->user_data = (uint64_t)(uintptr_t)rm | 1;

    rm->next = v->active_multishot;
    v->active_multishot = rm;
    v->has_multishot = 1;

    ui_uring_submit(v);
    return rm;
}

/* Free a retired multishot once both its terminal and cancel CQEs are in.
 * Unlinks from the retired list (may be absent if the CQEs arrived before
 * the close submitted the cancel — the free is still safe). */
static void
ui_recvmulti_retire_free(ui_vCPU *v, struct ui_RecvMulti *rm)
{
    for (struct ui_RecvMulti **p = &v->retired_multishot; *p; p = &(*p)->next)
    {
        if (*p == rm)
        {
            *p = rm->next;
            break;
        }
    }
    free(rm);
}

static void
ui_recvmulti_enqueue_close(ui_vCPU *v, struct ui_RecvMulti *rm)
{
    rm->close_next = NULL;
    pthread_spin_lock(&v->rm_closeq_lock);
    if (v->rm_closeq_tail)
        v->rm_closeq_tail->close_next = rm;
    else
        v->rm_closeq_head = rm;
    v->rm_closeq_tail = rm;
    atomic_fetch_add_explicit(&v->rm_closeq_len, 1, memory_order_relaxed);
    pthread_spin_unlock(&v->rm_closeq_lock);
}

void
ui_recvmulti_process_closeq(ui_vCPU *v)
{
    pthread_spin_lock(&v->rm_closeq_lock);
    struct ui_RecvMulti *head = v->rm_closeq_head;
    v->rm_closeq_head = NULL;
    v->rm_closeq_tail = NULL;
    atomic_store_explicit(&v->rm_closeq_len, 0, memory_order_relaxed);
    pthread_spin_unlock(&v->rm_closeq_lock);

    if (!head)
        return;

    int submitted = 0;
    while (head)
    {
        struct ui_RecvMulti *next = head->close_next;
        head->close_next = NULL;

        for (struct ui_RecvMulti **p = &v->active_multishot; *p;
             p = &(*p)->next)
        {
            if (*p == head)
            {
                *p = head->next;
                break;
            }
        }
        if (!v->active_multishot)
            v->has_multishot = 0;

        head->next = v->retired_multishot;
        v->retired_multishot = head;

        if (v->ring_fd >= 0)
        {
            struct io_uring_sqe *sqe = ui_uring_get_sqe(v);
            if (sqe)
            {
                memset(sqe, 0, sizeof(*sqe));
                sqe->opcode = IORING_OP_ASYNC_CANCEL;
                sqe->addr = (uint64_t)(uintptr_t)head | 1;
                sqe->cancel_flags = IORING_ASYNC_CANCEL_USERDATA;
                sqe->fd = -1;
                sqe->user_data = (uint64_t)(uintptr_t)head | 5;
                ui_uring_submit(v);
                submitted = 1;
            }
        }
        head = next;
    }

    if (submitted)
        ui_uring_drain(v);
}

void
ui_RecvMultiClose(struct ui_RecvMulti *rm)
{
    if (!rm)
        return;
    /* Only the first close wins.  A cross-vCPU caller must not touch the
     * owner's lists or ring: defer to the owner, which is the only thread
     * allowed to submit on that ring (SINGLE_ISSUER). */
    if (__atomic_exchange_n(&rm->active, 0, __ATOMIC_ACQ_REL) == 0)
        return;
    __atomic_store_n(&rm->retired, 1, __ATOMIC_RELEASE);

    int id = rm->vcpu;
    if (id < 0 || id >= g_ui_sched.nvcpus)
    {
        free(rm);
        return;
    }

    ui_vCPU *owner = &g_ui_sched.vcpus[id];
    ui_recvmulti_enqueue_close(owner, rm);
    if (ui_this_vcpu == owner)
        ui_recvmulti_process_closeq(owner);
    else
        ui_wake_vcpu(owner);
}

/* ── Batch submission ── */
static void
ui_uring_submit_batch(ui_vCPU *v, unsigned count)
{
    unsigned tail = *v->sq_tail;
    unsigned mask = *v->sq_ring_mask;

    if (!v->no_sq_array) {
        for (unsigned i = 0; i < count; i++)
            v->sq_array[(tail + i) & mask] = (tail + i) & mask;
    }

    __sync_synchronize();

    *v->sq_tail = tail + count;
    v->uring_pending += count;

    ui_uring_enter(v->ring_fd, count, 0, IORING_ENTER_GETEVENTS);
}

/* ── Batch send/recv ──
 * 一条消息一个 SQE，并行提交（不用 IOSQE_IO_LINK 串行化）。每个 CQE
 * 的 user_data 指向自己的 op 槽（|2），drain 据此回填 msgvec[i].msg_len，
 * 并区分每条消息的成功/失败。 */

static int ui_mmsg_fallback(int64_t fd, struct mmsghdr *msgvec, unsigned vlen,
                            int64_t flags, int is_send);
static void ui_batch_put(struct ui_Batch *b);

static struct ui_Batch *
ui_batch_submit(ui_vCPU *v, int64_t fd, struct mmsghdr *msgvec,
                unsigned vlen, int64_t flags, int is_send)
{
    if (vlen == 0)
        return NULL;

    {
        unsigned head = *v->sq_head;
        unsigned used = *v->sq_tail - head;
        if (used + vlen > *v->sq_ring_entries)
        {
            ui_uring_enter(v->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
            ui_uring_drain(v);
        }
        head = *v->sq_head;
        if (*v->sq_tail - head + vlen > *v->sq_ring_entries)
            return NULL;
    }

    struct ui_Batch *b =
        calloc(1, sizeof(*b) + (size_t)vlen * sizeof(b->ops[0]));
    if (!b)
        return NULL;

    b->goro = v->current;
    b->msgvec = msgvec;
    b->total = vlen;
    b->active = 1;
    b->refs = 2;   /* caller + ring */
    pthread_spin_init(&b->lock, PTHREAD_PROCESS_PRIVATE);
#ifdef UI_DEBUG_RECVBATCH
    __atomic_fetch_add(&ui_debug_batch_live, 1, __ATOMIC_RELAXED);
#endif

    unsigned tail = *v->sq_tail;
    unsigned mask = *v->sq_ring_mask;
    for (unsigned i = 0; i < vlen; i++)
    {
        b->ops[i].batch = b;
        b->ops[i].index = i;

        struct io_uring_sqe *sqe = &v->sq_sqes[(tail + i) & mask];
        memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = is_send ? IORING_OP_SENDMSG : IORING_OP_RECVMSG;
        sqe->fd = (int)fd;
        sqe->addr = (unsigned long)(uintptr_t)&msgvec[i].msg_hdr;
        sqe->len = 1;
        sqe->msg_flags = (unsigned)flags;
        sqe->user_data = (uint64_t)(uintptr_t)&b->ops[i] | 2;
    }
    ui_uring_submit_batch(v, vlen);
    return b;
}

/* 挂起直到批量条件满足。want_all 把唤醒条件从“首个 CQE”切到“全部 CQE
 * 收割完”。state 的写入在 b->lock 内，完成路径也在锁内做 CAS，故无丢唤醒。 */
static int
ui_batch_wait(ui_vCPU *v, struct ui_Batch *b, int want_all)
{
    ui_Goro *cur = v->current;

    for (;;)
    {
        pthread_spin_lock(&b->lock);
        if (want_all)
            b->want_all = 1;
        int ready = want_all ? (b->count == (int)b->total) : (b->count >= 1);
        int result = b->ok > 0 ? b->ok : b->first_err;
        if (!ready)
            cur->state = UI_WAITING;
        pthread_spin_unlock(&b->lock);

        if (ready)
            return result;

        ui_switch(&cur->rsp, v->sched_rsp);
        v = ui_this_vcpu;
        if (v)
            ui_uring_drain(v);
    }
}

/* 收到第一条后，把队列里已经就绪的报文一并收干。
 * 用两段提交代替“提交 N 条再取消剩余”：取消是异步的，残留 CQE 可能在
 * 调用方复用 msgvec 之后才落地；第二段带 MSG_DONTWAIT，全部立即完成，
 * 返回时内核不会再碰这些缓冲。 */
static int64_t
ui_batch_recv_drain(ui_vCPU *v, int64_t fd, struct mmsghdr *msgvec,
                    unsigned vlen, int64_t flags)
{
    if (vlen == 0)
        return 0;

    struct ui_Batch *b = ui_batch_submit(v, fd, msgvec, 1, flags, 0);
    if (!b)
        return ui_mmsg_fallback(fd, msgvec, 1, flags, 0);

    int64_t n = ui_batch_wait(v, b, 1);
    pthread_spin_lock(&b->lock);
    b->active = 0;
    pthread_spin_unlock(&b->lock);
    ui_batch_put(b);

    if (n <= 0 || vlen == 1)
        return n;

    /* 等待期间可能被 work stealing 迁走：后续提交用当前 vCPU 的环。 */
    v = ui_this_vcpu;
    if (!v || !v->current)
        return n;

    struct ui_Batch *b2 = ui_batch_submit(v, fd, msgvec + 1, vlen - 1,
                                          flags | MSG_DONTWAIT, 0);
    if (!b2)
        return n;

    int64_t n2 = ui_batch_wait(v, b2, 1);
    pthread_spin_lock(&b2->lock);
    b2->active = 0;
    pthread_spin_unlock(&b2->lock);
    ui_batch_put(b2);

    /* 全部 EAGAIN 不是错误：就说明队列已空。 */
    return n + (n2 > 0 ? n2 : 0);
}

/* 调用方引用用完后归还；最后一个引用（环或调用方）负责释放。 */
static void
ui_batch_put(struct ui_Batch *b)
{
    if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) == 0)
    {
        pthread_spin_destroy(&b->lock);
#ifdef UI_DEBUG_RECVBATCH
        __atomic_fetch_sub(&ui_debug_batch_live, 1, __ATOMIC_RELAXED);
#endif
        free(b);
    }
}

int64_t
ui_SendMMsg(int64_t fd, struct mmsghdr *msgvec, unsigned vlen, int64_t flags)
{
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) {
        int r = sendmmsg(fd, msgvec, vlen, (int)flags);
        return r < 0 ? -errno : r;
    }
    if (ui_vcpu_ensure_ring(v) < 0) {
        int r = sendmmsg(fd, msgvec, vlen, (int)flags);
        return r < 0 ? -errno : r;
    }
    if (vlen == 0) return 0;

    struct ui_Batch *b = ui_batch_submit(v, fd, msgvec, vlen, flags, 1);
    if (!b) {
        int r = sendmmsg(fd, msgvec, vlen, (int)flags);
        return r < 0 ? -errno : r;
    }

    /* 发送没有“先返回”的意义：等全部 CQE，调用方的 msgvec 才可复用。 */
    int result = ui_batch_wait(v, b, 1);

    pthread_spin_lock(&b->lock);
    b->active = 0;
    pthread_spin_unlock(&b->lock);
    ui_batch_put(b);
    return result;
}

static int
ui_mmsg_fallback(int64_t fd, struct mmsghdr *msgvec, unsigned vlen,
                 int64_t flags, int is_send)
{
    int r = is_send ? sendmmsg(fd, msgvec, vlen, (int)flags)
                    : recvmmsg(fd, msgvec, vlen, (int)flags, NULL);
    return r < 0 ? -errno : r;
}

int64_t
ui_RecvMMsg(int64_t fd, struct mmsghdr *msgvec, unsigned vlen, int64_t flags)
{
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return ui_mmsg_fallback(fd, msgvec, vlen, flags, 0);
    if (ui_vcpu_ensure_ring(v) < 0)
        return ui_mmsg_fallback(fd, msgvec, vlen, flags, 0);
    if (vlen == 0) return 0;

    /* MSG_PEEK：并行 op 会重复窥视同一报文；交给内核顺序处理。 */
    if (flags & MSG_PEEK)
        return ui_mmsg_fallback(fd, msgvec, vlen, flags, 0);

    /* MSG_WAITFORONE：等第一条，随后非阻塞收干。 */
    if (flags & MSG_WAITFORONE)
        return ui_batch_recv_drain(v, fd, msgvec, vlen, flags);

    struct ui_Batch *b = ui_batch_submit(v, fd, msgvec, vlen, flags, 0);
    if (!b)
        return ui_mmsg_fallback(fd, msgvec, vlen, flags, 0);

    int result = ui_batch_wait(v, b, 1);

    pthread_spin_lock(&b->lock);
    b->active = 0;
    pthread_spin_unlock(&b->lock);
    ui_batch_put(b);
    return result;
}

int64_t
ui_RecvBatch(int64_t fd, struct mmsghdr *msgvec, unsigned vlen, int64_t flags) {
    ui_vCPU *v = ui_this_vcpu;
    if (!v || !v->current) return -1;
    if (ui_vcpu_ensure_ring(v) < 0) return -1;
    if (vlen == 0) return 0;
    if (flags & MSG_PEEK) return -1;
    return ui_batch_recv_drain(v, fd, msgvec, vlen, flags);
}

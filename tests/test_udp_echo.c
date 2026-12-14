#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ui.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/syscall.h>
#include <linux/io_uring.h>

static int test_passed = 0, test_failed = 0;

#define TEST(n) do { printf("  TEST: %s ... ", n); fflush(stdout); } while (0)
#define PASS() do { printf("PASS\n"); test_passed++; } while (0)
#define FAIL(m) do { printf("FAIL: %s\n", m); test_failed++; } while (0)
#define ASSERT(c, m) do { if (!(c)) { FAIL(m); return; } } while (0)

/* Producer-consumer via UDP: server echoes, client sends+validates.
 * Both use ui_RecvMsg/ui_SendMsg on io_uring — this tests the async
 * I/O path across goros on different vCPUs.
 * No explicit shutdown needed: server exits after echoing N msgs,
 * client exits after receiving N echoes, ui_Run returns. */

#define NMSGS 200
#define NWORKERS 8
static atomic_int echo_count;
static atomic_int running;
static uint64_t ch_port;

static void worker(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[1500];
    struct sockaddr_storage peer;
    struct iovec iov;
    struct msghdr msg;

    while (atomic_load(&running)) {
        memset(&msg, 0, sizeof(msg));
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_name = &peer;
        msg.msg_namelen = sizeof(peer);
        msg.msg_flags = 0;

        /* Non-blocking recv: if no data, yield and retry */
        ssize_t n = ui_RecvMsg(fd, &msg, MSG_DONTWAIT);
        if (n == -EAGAIN) { ui_Yield(); continue; }
        if (n <= 0) break;

        /* Echo back (blocking — send always completes quickly
         * on a local socket) */
        iov.iov_base = buf;
        iov.iov_len = (size_t)n;
        msg.msg_name = &peer;
        msg.msg_namelen = sizeof(peer);
        ui_SendMsg(fd, &msg, 0);

        atomic_fetch_add(&echo_count, 1);
    }
}

static void server(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT(fd >= 0, "server socket");

    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    ASSERT(bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0, "bind");

    socklen_t sl = sizeof(addr);
    getsockname(fd, (struct sockaddr*)&addr, &sl);
    int port = ntohs(addr.sin_port);

    atomic_store(&running, 1);
    ui_ChanSend(ch_port, &port);

    for (int i = 0; i < NWORKERS; i++)
        ui_Go1(worker, (uintptr_t)(intptr_t)fd);

    /* Poll until enough echoes received, then shutdown */
    while (atomic_load(&echo_count) < NMSGS)
        ui_Yield();

    atomic_store(&running, 0);
    close(fd);
}

static void client(void) {
    int port;
    ui_ChanRecv(ch_port, &port);
    ASSERT(port > 0, "got port");

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT(fd >= 0, "client socket");

    struct sockaddr_in srv = { .sin_family = AF_INET,
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                               .sin_port = htons((uint16_t)port) };
    ASSERT(connect(fd, (struct sockaddr*)&srv, sizeof(srv)) == 0, "connect");

    char buf[1500];
    struct iovec iov;
    struct msghdr msg;

    for (int seq = 0; seq < NMSGS; seq++) {
        int *h = (int *)buf;
        h[0] = seq;
        h[1] = 0xCAFEBABE;
        size_t dlen = 64;

        memset(&msg, 0, sizeof(msg));
        iov.iov_base = buf;
        iov.iov_len = dlen;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        ssize_t ns = ui_SendMsg(fd, &msg, 0);
        if (ns != (ssize_t)dlen) break;

        memset(&msg, 0, sizeof(msg));
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        ssize_t nr = ui_RecvMsg(fd, &msg, 0);
        if (nr != (ssize_t)dlen) break;
        int *rh = (int *)buf;
        if (rh[0] != seq || rh[1] != (int)0xCAFEBABE) break;
    }
    close(fd);
}

static void test_udp_pingpong(void) {
    TEST("UDP ping-pong (200 msgs, io_uring, 4 vCPUs)");
    struct io_uring_params p = {0};
    int rfd = syscall(__NR_io_uring_setup, 2, &p);
    if (rfd < 0) { FAIL("io_uring N/A"); return; }
    close(rfd);

    setenv("UI_NVCPUS", "4", 1);
    ASSERT(ui_Init() == 0, "ui_Init");
    ch_port = ui_NewChan(sizeof(int), 1);
    ASSERT(ch_port, "chan");

    atomic_store(&echo_count, 0);
    atomic_store(&running, 0);
    ui_Go(server);
    ui_Go(client);
    ui_Run();
    ASSERT(atomic_load(&echo_count) >= NMSGS, "echo count");

    ui_ChanFree(ch_port);
    ui_Fini();
    unsetenv("UI_NVCPUS");
    PASS();
}

static void test_udp_workers(void) {
    TEST("UDP multi-worker (8 workers, 200 msgs, io_uring, 4 vCPUs)");
    struct io_uring_params p = {0};
    int rfd = syscall(__NR_io_uring_setup, 2, &p);
    if (rfd < 0) { FAIL("io_uring N/A"); return; }
    close(rfd);

    setenv("UI_NVCPUS", "4", 1);
    ASSERT(ui_Init() == 0, "ui_Init");
    ch_port = ui_NewChan(sizeof(int), 1);
    ASSERT(ch_port, "chan");

    atomic_store(&echo_count, 0);
    atomic_store(&running, 0);
    ui_Go(server);
    ui_Go(client);
    ui_Run();
    ASSERT(atomic_load(&echo_count) >= NMSGS, "echo count");

    ui_ChanFree(ch_port);
    ui_Fini();
    unsetenv("UI_NVCPUS");
    PASS();
}

/* ── mmsg 批量收发：条数/每条 msg_len/取消后 socket 仍可用 ── */

#define CHECK(c, m) do { if (!(c)) FAIL(m); } while (0)

static void udp_connected_pair(int *srv, int *cli) {
    *srv = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(*srv, (struct sockaddr *)&a, sizeof(a));
    socklen_t sl = sizeof(a);
    getsockname(*srv, (struct sockaddr *)&a, &sl);
    *cli = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    connect(*cli, (struct sockaddr *)&a, sizeof(a));
}

static void batch_msg_init(struct mmsghdr *m, struct iovec *iov,
                           void *buf, size_t len) {
    iov->iov_base = buf;
    iov->iov_len = len;
    memset(m, 0, sizeof(*m));
    m->msg_hdr.msg_iov = iov;
    m->msg_hdr.msg_iovlen = 1;
}

static void batch_worker(void) {
    enum { N = 8 };
    int srv, cli;
    udp_connected_pair(&srv, &cli);

    struct mmsghdr sv[N], rv[N];
    struct iovec si[N], ri[N];
    struct sockaddr_storage peer[N];
    char sb[N][32], rb[N][32];
    int sent_total = 0;

    for (int i = 0; i < N; i++) {
        int len = snprintf(sb[i], sizeof(sb[i]), "batch-%d-payload", i);
        batch_msg_init(&sv[i], &si[i], sb[i], (size_t)len);
        batch_msg_init(&rv[i], &ri[i], rb[i], sizeof(rb[i]));
        memset(&peer[i], 0, sizeof(peer[i]));
        rv[i].msg_hdr.msg_name = &peer[i];
        rv[i].msg_hdr.msg_namelen = sizeof(peer[i]);
        sent_total += len;
    }

    /* sendmmsg：返回消息条数，逐条回填 msg_len */
    int ns = (int)ui_SendMMsg(cli, sv, N, 0);
    CHECK(ns == N, "sendmmsg returns N");
    for (int i = 0; i < N; i++)
        CHECK(sv[i].msg_len == si[i].iov_len, "sendmmsg msg_len");

    /* recvmmsg：默认等满 vlen，逐条回填 msg_len */
    int nr = (int)ui_RecvMMsg(srv, rv, N, 0);
    CHECK(nr == N, "recvmmsg returns N");
    int recv_total = 0;
    for (int i = 0; i < N; i++) {
        recv_total += (int)rv[i].msg_len;
        if (rv[i].msg_len > 0) {
            CHECK(peer[i].ss_family == AF_INET, "recvmsg source family");
            CHECK(rv[i].msg_hdr.msg_namelen == sizeof(struct sockaddr_in),
                  "recvmsg writes back msg_namelen");
        }
    }
    CHECK(recv_total == sent_total, "recvmmsg total bytes");

    /* RecvBatch：队列里只有 3 个报文，剩下的 op 必须被精确取消，
     * 且返回的 3 条长度正确。 */
    char three[3][16] = {"aaa", "bb", "c"};
    int three_total = 0;
    for (int i = 0; i < 3; i++) {
        ssize_t w = send(cli, three[i], strlen(three[i]), 0);
        CHECK(w == (ssize_t)strlen(three[i]), "send 3");
        three_total += (int)strlen(three[i]);
    }

    for (int i = 0; i < N; i++)
        batch_msg_init(&rv[i], &ri[i], rb[i], sizeof(rb[i]));
    int nb = (int)ui_RecvBatch(srv, rv, N, 0);
    CHECK(nb == 3, "RecvBatch returns queued 3");
    int btotal = 0;
    for (int i = 0; i < N; i++)
        btotal += (int)rv[i].msg_len;
    CHECK(btotal == three_total, "RecvBatch total bytes");

    /* 取消不能把 socket 弄坏：再来一个报文仍可收到。 */
    send(cli, "z", 1, 0);
    for (int i = 0; i < 2; i++)
        batch_msg_init(&rv[i], &ri[i], rb[i], sizeof(rb[i]));
    int nz = (int)ui_RecvBatch(srv, rv, 2, 0);
    CHECK(nz == 1 && rv[0].msg_len + rv[1].msg_len == 1, "socket alive after cancel");

    close(cli);
    close(srv);
}

static void test_udp_batch(void) {
    TEST("UDP mmsg batch (SendMMsg/RecvMMsg/RecvBatch)");
    int before = test_failed;
    setenv("UI_NVCPUS", "4", 1);
    ASSERT(ui_Init() == 0, "ui_Init");
    ui_Go(batch_worker);
    ui_Run();
    ui_Fini();
    unsetenv("UI_NVCPUS");
    if (test_failed == before) PASS();
}

int main(void) {
    printf("=== UDP concurrent echo ===\n\n");
    test_udp_pingpong();
    test_udp_workers();
    test_udp_batch();
    printf("\n=== %d passed, %d failed ===\n", test_passed, test_failed);
    return test_failed > 0 ? 1 : 0;
}

#include "host.h"
#include "lmux.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

/* Exercise the exact production snapshot builder, including its private
 * capacity guard; no alternate scheduler or test hook in the daemon. */
#include "../../src/runtime/lmux2_runtime.c"

static void poll_capacity_test(void)
{
    struct pollfd pfds[V2_POLL_CAP];
    int kind[V2_POLL_CAP], svc[V2_POLL_CAP], bind[V2_POLL_CAP];
    int pipes[V2_POLL_CAP][2];
    nfds_t n = 0;
    for (unsigned i = 0; i < V2_POLL_CAP; i++) {
        assert(pipe(pipes[i]) == 0);
        assert(add_poll(pfds, kind, svc, bind, &n, pipes[i][0], POLLIN,
                        i < V2_POLL_CAP - V2_HOST_HC2_CLIENTS ? 4 : 12,
                        (int)i, -1) == 0);
        assert(write(pipes[i][1], ".", 1) == 1);
    }
    assert(n == V2_POLL_CAP && poll(pfds, n, 1000) == V2_POLL_CAP);
    for (unsigned i = 0; i < V2_POLL_CAP; i++)
        assert((pfds[i].revents & POLLIN) && pfds[i].fd == pipes[i][0] &&
               svc[i] == (int)i && bind[i] == -1);
    int err[2], status;
    assert(pipe(err) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        struct rlimit no_core = {0, 0};
        (void)setrlimit(RLIMIT_CORE, &no_core);
        close(err[0]);
        assert(dup2(err[1], STDERR_FILENO) >= 0);
        (void)add_poll(pfds, kind, svc, bind, &n, pipes[0][0], POLLIN, 12, 0, -1);
        _exit(99);
    }
    close(err[1]);
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    char msg[256] = {0};
    assert(read(err[0], msg, sizeof(msg) - 1) > 0 &&
           strstr(msg, "fatal: poll capacity exhausted"));
    close(err[0]);
    for (unsigned i = 0; i < V2_POLL_CAP; i++) {
        close(pipes[i][0]); close(pipes[i][1]);
    }
}

static void recovery_retirement_test(void)
{
    struct v2_app *a = calloc(1, sizeof(*a));
    assert(a);
    struct v2_host *h = &a->host;
    h->hc2_epoch = 71;
    const char *why;
    struct v2_host_structured_exec *e = &h->structured_execs[0];
    *e = (struct v2_host_structured_exec){
        .used = 1, .ref = 9, .owner_session = 3, .authority = {3, 5},
        .exec_class = LMUX_HC2_EXEC_DEBUG, .recovery_required = 1,
        .control_ambiguous = 1, .start_dispatched = 1, .incarnation = 100
    };
    h->operator.owner = 3; h->operator.generation = 5;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    assert(h->operator.owner == 3 && e->used);
    h->operator.owner = 0; h->operator.generation = 6;
    h->exec_active = 1;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    h->exec_active = 0; h->exec_retiring_control_stream = 1;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    h->exec_retiring_control_stream = 0;
    e->stdin_len = 1;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    e->stdin_len = 0;
    e->stdout_stream = 21;
    a->conn.streams[0].id = 21;
    a->conn.streams[0].state = LMUX2_STREAM_OPEN;
    a->conn.outq_len = LMUX2_OUTQ_CAP;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    assert(!h->recovery_records[0].ref && e->used);
    a->conn.outq_len = 0;
    h->operator.pins[0] = (struct v2_hc2_operator_pin){3, 9, 5, 1, 9};
    h->operator.pins[1] = (struct v2_hc2_operator_pin){4, 10, 5, 1, 10};
    h->operator.uncertain = e->authority;
    h->operator.uncertain_ref = 10;
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_BUSY);
    h->operator.uncertain_ref = 9;
    assert(v2_host_recovery_retire(a, h, 9, &why) == 0);
    assert(!e->used && !h->operator.pins[0].session &&
           h->operator.pins[1].critical_ref == 10 && v2_host_operator_recovery(h));
    assert(h->recovery_records[0].ref == 9 &&
           h->recovery_records[0].exec_id == 0 &&
           h->recovery_records[0].start_dispatched == 1 &&
           h->recovery_records[0].control_ambiguous &&
           !h->recovery_records[0].process_terminal);
    assert(!h->operator.uncertain.session && h->operator.generation == 6);
    assert(v2_host_recovery_retire(a, h, 9, &why) == LMUX_HC2_E_NOT_FOUND);
    *e = (struct v2_host_structured_exec){.used = 1, .ref = 100, .exec_id = 200};
    h->exec_structured = 1;
    h->structured_control_op.ref = 9; /* delayed original callback, same slot */
    h->exec_id = 99; h->exec_done_seen = 1;
    v2_host_structured_on_exec_clear(h);
    assert(e->ref == 100 && e->exec_id == 200 && !e->done);
    h->exec_id = h->exec_done_seen = 0;
    /* Reuse the active slot, never the ref. Fill every immutable ledger slot. */
    for (unsigned i = 1; i < V2_HOST_RECOVERY_RECORDS; i++) {
        *e = (struct v2_host_structured_exec){
            .used = 1, .ref = 100 + i, .recovery_required = 1
        };
        assert(v2_host_recovery_retire(a, h, e->ref, &why) == 0);
    }
    *e = (struct v2_host_structured_exec){.used = 1, .ref = 999, .recovery_required = 1};
    assert(v2_host_recovery_retire(a, h, 999, &why) == LMUX_HC2_E_RESOURCE_LIMIT);
    assert(e->used && e->ref == 999 && h->recovery_records[0].ref == 9);
    free(a);
    puts("recovery retirement barrier/capacity/identity selftest ok");
}

static void operator_test(void)
{
    struct v2_host *h = calloc(1, sizeof(*h));
    assert(h);
    h->hc2_epoch = 1;
    for (unsigned i = 0; i < V2_HOST_HC2_CLIENTS; i++) h->hc2_clients[i].fd = -1;
    /* Sixteen identities, eight attached connections; detached credentials
     * alone are not operator admission. */
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        h->hc2_sessions[i].generation = i + 1;
        if (i < V2_HOST_HC2_CLIENTS) {
            h->hc2_sessions[i].attachment = (struct v2_hc2_key){1, i + 1, i};
            h->hc2_clients[i].fd = 42 + (int)i;
            h->hc2_clients[i].key = h->hc2_sessions[i].attachment;
            h->hc2_clients[i].ready = 1;
            h->hc2_clients[i].session = i + 1;
        }
    }
    h->hc2_clients[0].fd = 42; /* metadata only; no I/O in core arbiter */
    h->hc2_clients[0].key = (struct v2_hc2_key){1, 1, 0};
    h->hc2_clients[0].ready = 1;
    h->hc2_clients[0].session = 1;
    assert(v2_host_operator_acquire(h, 1) == 0 && h->operator.owner == 1);
    struct v2_hc2_authority old = {1, h->operator.generation};
    for (unsigned id = 2; id <= 8; id++)
        assert(v2_host_operator_acquire(h, id) == 0);
    assert(h->operator.wait_len == 7);
    assert(v2_host_operator_acquire(h, 2) == 0 && h->operator.wait_len == 7);
    assert(v2_host_operator_acquire(h, 9) == LMUX_HC2_E_UNAUTHORIZED);
    h->operator.guards = 1;
    assert(v2_host_operator_release(h, old) == LMUX_HC2_E_BUSY);
    assert(v2_host_operator_force(h) < 0 && v2_host_operator_valid(h, old));
    h->operator.guards = 0;
    v2_host_operator_step(h);
    assert(h->operator.owner == 2 && !v2_host_operator_valid(h, old));
    v2_host_operator_step(h);
    assert(h->operator.owner == 2 && h->operator.grant_pending);
    for (unsigned id = 2; id <= 8; id++) {
        assert(h->operator.owner == id);
        struct v2_hc2_authority current = {id, h->operator.generation};
        assert(v2_host_operator_release(h, current) == 0);
    }
    assert(h->operator.owner == 0 && h->operator.wait_len == 0);
    assert(v2_host_operator_acquire(h, 1) == 0);
    for (unsigned t = 1; t <= 16; t++) assert(v2_host_operator_pin(h, 1, t, 1) == 0);
    assert(v2_host_operator_pin(h, 1, 17, 1) < 0);
    old = (struct v2_hc2_authority){1, h->operator.generation};
    assert(v2_host_operator_release(h, old) == LMUX_HC2_E_BUSY);
    assert(v2_host_operator_force(h) == 0 && !v2_host_operator_valid(h, old));
    assert(h->hc2_sessions[0].operator_state == LMUX_HC2_OPERATOR_FENCED);
    assert(v2_host_operator_recovery(h) & LMUX_HC2_BLOCK_PIN);
    assert(v2_host_operator_acquire(h, 1) == 0);
    assert(v2_host_operator_recovery(h) & LMUX_HC2_BLOCK_PIN); /* reacquire is not recovery */
    for (unsigned t = 1; t <= 16; t++) assert(v2_host_operator_pin(h, 1, t, 0) == 0);
    assert(v2_host_operator_acquire(h, 1) == 0);
    old = (struct v2_hc2_authority){1, h->operator.generation};
    struct v2_host_structured_exec *e = &h->structured_execs[0];
    e->used = e->active = 1;
    e->ref = 1; e->exec_id = 9; e->owner_session = 1;
    e->authority = e->stdin_authority = old;
    assert(v2_host_operator_blockers(h, 1) & LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC);
    assert(v2_host_operator_classify_exec(h, 1, 1) == 0);
    assert(!(v2_host_operator_blockers(h, 1) & LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC));
    e->noncritical = 0; e->process_terminal = 1;
    assert(!(v2_host_operator_blockers(h, 1) & LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC));
    e->process_terminal = 0;
    e->stdin_len = 3; memcpy(e->stdin_buf, "abc", 3);
    e->stdin_close_requested = 1;
    struct v2_hc2_client *c = &h->hc2_clients[0];
    for (unsigned i = 0; i < 2; i++) {
        h->structured_control_queue[i].origin = c->key;
        h->structured_control_queue[i].request_id = 10 + i;
        h->structured_control_queue[i].authority = old;
        c->replies[i] = 10 + i;
        c->reply_bytes[i] = LMUX_HC2_RX_CAP;
        c->reserved += LMUX_HC2_RX_CAP;
    }
    h->structured_control_queue_len = 2;
    h->exec_active = h->exec_structured = 1;
    h->structured_control_op.authority = old;
    h->structured_control_op.dispatched = 1;
    assert(v2_host_operator_force(h) == 0);
    assert(!h->structured_control_queue_len && !c->reserved);
    assert(h->structured_control_op.ambiguous && v2_host_structured_control_allowed(h));
    h->structured_control_op.dispatched = 0;
    assert(!v2_host_structured_control_allowed(h));
    assert(e->active && e->exec_id == 9 && e->stdin_len == 0 &&
           e->stdin_fenced && !e->stdin_close_requested && !e->stdin_close_committed);
    e->lost = 1; e->active = 0;
    assert(v2_host_operator_recovery(h) & LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC);
    assert(v2_host_operator_classify_exec(h, e->ref, 1) == 0);
    assert(!(v2_host_operator_recovery(h) & LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC));
    h->exec_active = 0;
    h->operator.generation = UINT64_MAX;
    h->operator.owner = 0;
    assert(v2_host_operator_acquire(h, 2) == LMUX_HC2_E_RESOURCE_LIMIT);
    assert(h->operator.exhausted && h->operator.generation == UINT64_MAX);
    assert(v2_host_operator_force(h) < 0 && h->operator.generation == UINT64_MAX);
    free(h);
    puts("operator FIFO/fencing/bounds selftest ok");
}

static void frame(int fd, uint16_t type, uint64_t id)
{
    uint8_t b[32] = {0};
    lmux_put_le32(b, LMUX_HC2_MAGIC);
    lmux_put_le16(b + 4, LMUX_HC2_VERSION);
    lmux_put_le16(b + 6, type);
    lmux_put_le64(b + 12, id);
    lmux_put_le32(b + 20, 8);
    lmux_put_le64(b + 24, 1);
    assert(write(fd, b, sizeof(b)) == sizeof(b));
}

static void debug_resource_test(void)
{
    struct v2_host *h = calloc(1, sizeof(*h));
    assert(h);
    for (unsigned i = 0; i < V2_HOST_HC2_CLIENTS; i++) h->hc2_clients[i].fd = -1;
    h->hc2_clients[0].fd = 42;
    h->hc2_clients[0].key = (struct v2_hc2_key){1,1,0};
    h->hc2_clients[0].session = 1;
    h->hc2_sessions[0].generation = 1;
    h->hc2_sessions[0].attachment = h->hc2_clients[0].key;
    assert(v2_host_operator_acquire(h,1) == 0);
    struct v2_host_structured_exec *e = &h->structured_execs[0];
    e->used = e->active = 1; e->ref = 9; e->owner_session = 1;
    e->authority = (struct v2_hc2_authority){1,h->operator.generation};
    e->exec_class = LMUX_HC2_EXEC_DEBUG;
    e->debug_state = LMUX_HC2_DEBUG_STARTING;
    h->operator.pins[0] = (struct v2_hc2_operator_pin){1,9,h->operator.generation,0,9};
    assert(v2_host_operator_classify_exec(h,9,1) < 0);
    assert(v2_host_operator_pin(h,1,9,0) < 0);
    assert(v2_host_operator_release(h,e->authority) == LMUX_HC2_E_BUSY);
    assert(v2_host_operator_force(h) == 0);
    assert(e->debug_state == LMUX_HC2_DEBUG_QUARANTINED);
    e->lost = 1; e->active = 0;
    v2_host_operator_step(h);
    assert(h->operator.pins[0].critical_ref == 9);
    assert(v2_host_operator_recovery(h) & LMUX_HC2_BLOCK_PIN);
    e->process_terminal = 1; e->control_ambiguous = 1;
    v2_host_operator_step(h);
    assert(e->debug_state == LMUX_HC2_DEBUG_QUARANTINED);
    e->control_ambiguous = 0;
    h->exec_active = 1; h->structured_control_op.ref = 9;
    v2_host_operator_step(h);
    assert(h->operator.pins[0].critical_ref == 9);
    h->exec_active = 0;
    v2_host_operator_step(h);
    assert(e->debug_state == LMUX_HC2_DEBUG_RESOLVED && !h->operator.pins[0].session);
    v2_host_operator_step(h); /* idempotent terminal reconciliation */
    assert(!h->operator.pins[0].session);
    free(h);
    puts("debug critical lifecycle/quarantine selftest ok");
}

static void pty_pre_slave_eio_test(void)
{
    struct v2_service s = {0};
    struct lmux2_conn conn = {0};
    int gate[2], started[2], status;
    char ch;
    const char output[] = "STARTUP_READY\r\n";

    s.pty_master_fd = -1;
    assert(v2_pty_create_master(&s) == 0 && pipe(gate) == 0 &&
           pipe(started) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(gate[1]);
        close(started[0]);
        close(s.pty_master_fd);
        /* No slave descriptor exists until the parent releases this barrier. */
        if (read(gate[0], &ch, 1) != 1)
            _exit(1);
        int slave = open(s.pty_slave_path, O_RDWR | O_NOCTTY);
        if (slave < 0 ||
            write(slave, "STARTUP_READY\n", 14) != 14 ||
            write(started[1], ".", 1) != 1 ||
            read(gate[0], &ch, 1) != 1)
            _exit(2);
        close(slave);
        _exit(0);
    }
    close(gate[0]);
    close(started[1]);
    s.child_pid = child;
    s.active_stream_id = 1;
    conn.streams[0].id = 1;
    conn.streams[0].state = LMUX2_STREAM_OPEN;
    assert(read(s.pty_master_fd, &ch, 1) == -1 && errno == EIO);
    v2_pty_collect_tx(&conn, &s);
    assert(s.active_stream_id == 1 &&
           conn.streams[0].state == LMUX2_STREAM_OPEN);
    assert(write(gate[1], ".", 1) == 1);
    struct pollfd opened = {started[0], POLLIN, 0};
    assert(poll(&opened, 1, 1000) == 1 &&
           read(started[0], &ch, 1) == 1);
    close(started[0]);
    struct pollfd ready = {s.pty_master_fd, POLLIN, 0};
    assert(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
    v2_pty_collect_tx(&conn, &s);
    assert(s.active_stream_id == 1 &&
           conn.streams[0].tx.len == sizeof(output) - 1 &&
           !memcmp(conn.streams[0].tx.buf, output, sizeof(output) - 1));
    assert(write(gate[1], ".", 1) == 1);
    close(gate[1]);
    assert(waitpid(child, &status, 0) == child &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(s.pty_master_fd);
    puts("PTY pre-slave EIO process barrier selftest ok");
}

int main(void)
{
    pty_pre_slave_eio_test();
    poll_capacity_test();
    operator_test();
    recovery_retirement_test();
    debug_resource_test();
    struct v2_host *h = calloc(1, sizeof(*h));
    int pair[2];
    assert(h && socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) == 0);
    for (unsigned i = 0; i < V2_HOST_HC2_CLIENTS; i++)
        h->hc2_clients[i].fd = -1;
    struct v2_hc2_client *c = &h->hc2_clients[0];
    h->hc2_epoch = 1;
    c->key = (struct v2_hc2_key){1, 1, 0};
    h->hc2_controller = c->key;
    c->fd = pair[0];
    c->ready = 1;

    /* A single read can contain many frames. Buffered frames must continue
     * with no further fd readiness, four frames per service call. */
    for (unsigned i = 0; i < 12; i++)
        frame(pair[1], 0xffff, i + 1);
    for (unsigned round = 0; round < 3; round++) {
        size_t before = c->tx_len;
        v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key,
                                   round ? 0 : POLLIN);
        size_t off = before;
        for (unsigned i = 0; i < V2_HOST_HC2_RX_FRAMES; i++) {
            assert(off + LMUX_HC2_HEADER_LEN <= c->tx_len);
            assert(lmux_get_le64(c->tx + off + 12) == round * 4 + i + 1);
            off += LMUX_HC2_HEADER_LEN + lmux_get_le32(c->tx + off + 20);
        }
        assert(off == c->tx_len && !c->failed);
        assert(v2_host_structured_pending(c) == (round < 2));
    }

    /* Seven-byte writes cross headers and payloads. Counters survive repeated
     * flush entry points in a round; the wire is still exact and ordered. */
    uint8_t expected[LMUX_HC2_TX_CAP], received[LMUX_HC2_TX_CAP];
    size_t total = c->tx_len, got = 0;
    memcpy(expected, c->tx, total);
    while (c->tx_len) {
        size_t before = c->tx_pos;
        c->tx_budget = 7;
        c->tx_frames = 1;
        v2_host_structured_flush_tx(NULL, h);
        size_t after = c->tx_len ? c->tx_pos : total;
        assert(after - before <= 7);
        size_t left = c->tx_budget;
        v2_host_structured_flush_tx(NULL, h);
        assert(c->tx_budget == left);
        ssize_t n = read(pair[1], received + got, sizeof(received) - got);
        assert(n > 0);
        got += (size_t)n;
    }
    assert(got == total && memcmp(expected, received, total) == 0);

    /* A partial header is not runnable until more bytes arrive. */
    uint8_t large[LMUX_HC2_RX_CAP] = {0};
    lmux_put_le32(large, LMUX_HC2_MAGIC);
    lmux_put_le16(large + 4, LMUX_HC2_VERSION);
    lmux_put_le16(large + 6, 0xffff);
    lmux_put_le64(large + 12, 90);
    assert(write(pair[1], large, 13) == 13);
    v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key, POLLIN);
    assert(c->rx_len == 13 && !v2_host_structured_pending(c) && !c->failed);
    assert(write(pair[1], large + 13, LMUX_HC2_HEADER_LEN - 13) ==
           LMUX_HC2_HEADER_LEN - 13);
    v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key, POLLIN);
    assert(c->rx_len == 0 && !c->failed);

    /* Four maximum-sized frames exceed the byte budget by 96 bytes.
     * The last partial frame survives and completes on the next round. */
    lmux_put_le32(large + 20, LMUX_HC2_MAX_PAYLOAD);
    for (unsigned i = 0; i < 4; i++) {
        lmux_put_le64(large + 12, 200 + i);
        assert(write(pair[1], large, sizeof(large)) == sizeof(large));
    }
    v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key, POLLIN);
    assert(c->rx_len == V2_HOST_HC2_RX_BYTES - 3 * sizeof(large));
    assert(!v2_host_structured_pending(c) && !c->failed);
    v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key, POLLIN);
    assert(c->rx_len == 0 && !c->failed);

    struct v2_host_structured_exec e = {0};
    assert(!v2_host_structured_exec_outputs_drained(NULL, &e));
    e.stdout_stream_complete = e.stderr_stream_complete = 1;
    assert(v2_host_structured_exec_outputs_drained(NULL, &e));

    /* Eight queued replies retain full-frame reservations. Async events,
     * including legacy events with a reused numeric id, cannot spend them. */
    h->exec_active = 1;
    for (unsigned i = 0; i < 9; i++)
        frame(pair[1], LMUX_HC2_EXEC_STATUS, 100 + i);
    for (unsigned i = 0; i < 3; i++)
        v2_host_structured_service(NULL, h, NULL, 0, c->fd, c->key, POLLIN);
    assert(h->structured_control_queue_len == V2_HOST_STRUCTURED_CTL_QUEUE_MAX);
    assert(c->reserved == 8 * LMUX_HC2_RX_CAP);
    assert(!c->failed);
    h->structured_control_op.origin = c->key;
    h->structured_control_op.internal = 1;
    uint8_t payload[LMUX_HC2_MAX_PAYLOAD] = {0};
    while (v2_host_structured_can_queue(h, sizeof(payload)))
        assert(v2_host_structured_queue_exec_frame(h, LMUX_HC2_EXEC_STATE,
                                                   100, payload, sizeof(payload)) == 0);
    assert(c->reserved == 8 * LMUX_HC2_RX_CAP && !c->failed);
    h->structured_control_op.internal = 0;
    assert(v2_host_structured_queue_exec_frame(h, LMUX_HC2_EXEC_STATE,
                                               100, payload, sizeof(payload)) == 0);
    assert(c->reserved == 7 * LMUX_HC2_RX_CAP && !c->failed);
    c->reply_more[1] = 1; /* admitted SIGNAL's immediate ACK + target result */
    assert(v2_host_structured_queue_exec_frame(h, LMUX_HC2_ERROR,
                                               101, payload, 8) == 0);
    assert(c->replies[1] == 101 &&
           c->reserved == 7 * LMUX_HC2_RX_CAP - (LMUX_HC2_HEADER_LEN + 8));
    assert(v2_host_structured_queue_exec_frame(h, LMUX_HC2_EXEC_STATE,
                                               101, payload, 80) == 0);
    assert(!c->replies[1] && c->reserved == 6 * LMUX_HC2_RX_CAP);
    assert(c->tx_len + c->reserved <= sizeof(c->tx));
    assert(h->hc2_clients[1].tx_len == 0 && h->hc2_clients[1].reserved == 0);
    struct lmux2_conn conn = {0};
    struct v2_host_service *s = &h->services[0];
    s->used = 1;
    s->id = 1;
    s->type = V2_SERVICE_PTY;
    for (unsigned i = 0; i < V2_MAX_BINDINGS; i++) s->bindings[i].fd = -1;
    conn.streams[0].id = 1;
    conn.streams[0].service_id = 1;
    conn.streams[0].state = LMUX2_STREAM_LOCAL_CLOSED;
    conn.streams[0].rx.len = 17;
    s->bindings[0].fd = pair[0];
    s->bindings[0].stream_id = 1;
    v2_host_cleanup_terminal_bindings(NULL, h, &conn);
    assert(conn.streams[0].rx.len == 17); /* a real consumer keeps its bytes */
    s->bindings[0].fd = -1;
    v2_host_cleanup_terminal_bindings(NULL, h, &conn);
    assert(conn.streams[0].rx.len == 0 && conn.conn_rx_consumed == 17);
    s->type = V2_SERVICE_EXEC;
    conn.streams[0].rx.len = 17;
    v2_host_cleanup_terminal_bindings(NULL, h, &conn);
    assert(conn.streams[0].rx.len == 17); /* never discard HC2 EXEC output */
    s->type = V2_SERVICE_FILE;
    v2_host_cleanup_terminal_bindings(NULL, h, &conn);
    assert(conn.streams[0].rx.len == 17); /* nor daemon-owned FILE records */
    close(pair[0]); close(pair[1]); free(h);
    puts("host scheduler budgets/reservations selftest ok");
    return 0;
}

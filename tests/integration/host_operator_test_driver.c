/* Test-only host executable. No force command, inherited fd hook, or write
 * barrier is compiled into production lmuxd. The private socketpair belongs
 * exclusively to the process harness, never to the world-writable HC2 socket. */
#include "host.h"

static void operator_test_tick(struct v2_app *, struct v2_host *,
                               const struct v2_host_status *);
#define v2_host_structured_tick operator_test_tick
#include "../../src/runtime/lmux2_runtime.c"
#undef v2_host_structured_tick

static int command_fd = -1;
static int control_gate, partial_sent, stdin_gate, reply_gate;
static int stdin_partial_sent;
static uint64_t stdin_dispatched;
static uint64_t partial_boundary_before;
static int settle_pending, pause_status;
static int expire_pending;
static int freeze_reply;
static uint64_t saved_control_stream;
static uint8_t saved_reply[512];
static size_t saved_reply_len;
static struct v2_host *host;
static int file_read_gate, fail_chown, corrupt_file_sha;
static int retirement_gate;
static void note(char c);

int __real_v2_runtime_stream_state(struct v2_app *, uint64_t);
int __wrap_v2_runtime_stream_state(struct v2_app *a, uint64_t id)
{
    /* Hold only the host's retirement observation. Real control replies and
     * target RELEASE still run normally; no terminal evidence is fabricated. */
    if (retirement_gate && host && id && id == host->exec_retiring_control_stream)
        return LMUX2_STREAM_OPEN;
    return __real_v2_runtime_stream_state(a, id);
}

int __real_fchown(int, uid_t, gid_t);
int __wrap_fchown(int fd, uid_t uid, gid_t gid)
{
    if (fail_chown) {
        fail_chown = 0;
        note('w'); /* Prove the injected ownership syscall failure was hit. */
        errno = EPERM;
        return -1;
    }
    return __real_fchown(fd, uid, gid);
}

static void note(char c)
{
    if (send(command_fd, &c, 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1)
        _exit(90);
}

size_t __real_v2_runtime_stream_write(struct v2_app *, uint64_t, const uint8_t *, size_t);
size_t __real_v2_runtime_stream_read(struct v2_app *, uint64_t, uint8_t *, size_t);
size_t __wrap_v2_runtime_stream_read(struct v2_app *a, uint64_t id, uint8_t *p, size_t n)
{
    if (host && id == host->structured_file_stream) {
        if (file_read_gate)
            return 0;
        if (corrupt_file_sha) {
            host->structured_file_sha.h[0] ^= 1;
            corrupt_file_sha = 0;
        }
    }
    if (host && reply_gate && id == host->exec_control_stream &&
        host->exec_structured && host->structured_control_op.kind == V2_HC2_CTL_START)
        return 0;
    size_t r = __real_v2_runtime_stream_read(a, id, p, n);
    if (host && !freeze_reply && r && id == saved_control_stream &&
        saved_reply_len + r <= sizeof(saved_reply)) {
        memcpy(saved_reply + saved_reply_len, p, r);
        saved_reply_len += r;
    }
    return r;
}
size_t __wrap_v2_runtime_stream_write(struct v2_app *a, uint64_t id,
                                      const uint8_t *p, size_t n)
{
    if (host && !freeze_reply && host->exec_structured &&
        host->structured_control_op.kind == V2_HC2_CTL_START &&
        !host->structured_control_op.dispatched && id == host->exec_control_stream) {
        saved_control_stream = id;
        saved_reply_len = 0;
    }
    if (host && stdin_gate)
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
            if (host->structured_execs[i].stdin_stream == id) {
                if (stdin_gate == 2 && !stdin_partial_sent && n) {
                    size_t prefix = 0;
                    while (prefix < n && p[prefix] != '$') prefix++;
                    if (prefix) {
                        size_t w = __real_v2_runtime_stream_write(a, id, p, prefix);
                        stdin_dispatched += w;
                        return w;
                    }
                    partial_boundary_before = stdin_dispatched;
                    size_t w = __real_v2_runtime_stream_write(a, id, p, 1);
                    if (w) {
                        stdin_partial_sent = 1;
                        stdin_dispatched += w;
                        note('s');
                    }
                    return w;
                }
                return 0;
            }
    if (host && host->exec_structured &&
        host->structured_control_op.authority.session && id == host->exec_control_stream) {
        if (control_gate == 1 || (control_gate == 2 && partial_sent))
            return 0;
        if (control_gate == 2 && n) {
            size_t w = __real_v2_runtime_stream_write(a, id, p, 1);
            if (w) {
                partial_sent = 1;
                note('p');
            }
            return w;
        }
    }
    size_t w = __real_v2_runtime_stream_write(a, id, p, n);
    if (host)
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
            if (host->structured_execs[i].stdin_stream == id)
                stdin_dispatched += w;
    return w;
}

static void operator_test_tick(struct v2_app *a, struct v2_host *h,
                               const struct v2_host_status *st)
{
    host = h;
    for (unsigned budget = 0; budget < 8; budget++) {
        char c;
        if (recv(command_fd, &c, 1, MSG_DONTWAIT) != 1)
            break;
        switch (c) {
        case 'Y': retirement_gate = 1; note('y'); break;
        case 'Z': retirement_gate = 0; note('z'); break;
        case 'D': {
            uint8_t p[1 + V2_HOST_STRUCTURED_MAX_EXECS * 64] = {'d'};
            for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
                const struct v2_host_structured_exec *e = &h->structured_execs[i];
                uint8_t *q = p + 1 + i * 64;
                lmux_put_le64(q, e->used ? e->ref : 0);
                lmux_put_le64(q + 8, e->owner_session);
                lmux_put_le64(q + 16, e->exec_id);
                lmux_put_le64(q + 24, e->active);
                lmux_put_le64(q + 32, e->done);
                lmux_put_le64(q + 40, e->process_terminal);
                lmux_put_le64(q + 48, e->recovery_required);
                lmux_put_le64(q + 56, e->debug_state);
            }
            if (send(command_fd, p, sizeof(p), MSG_NOSIGNAL) != sizeof(p)) _exit(96);
            break;
        }
        case 'G': control_gate = 1; note('g'); break;
        case 'P': control_gate = 2; partial_sent = 0; note('a'); break;
        case 'I': stdin_gate = 1; note('i'); break;
        case 'S': stdin_gate = 2; stdin_partial_sent = 0; note('a'); break;
        case 'Q': {
            uint8_t p[33] = {'q'};
            unsigned pins = 0, quarantined = 0;
            for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) pins += !!h->operator.pins[i].session;
            for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
                quarantined += h->structured_execs[i].debug_state == LMUX_HC2_DEBUG_QUARANTINED;
            lmux_put_le64(p + 1, stdin_dispatched);
            lmux_put_le64(p + 9, pins);
            lmux_put_le64(p + 17, quarantined);
            lmux_put_le64(p + 25, partial_boundary_before);
            if (send(command_fd, p, sizeof(p), MSG_NOSIGNAL) != sizeof(p)) _exit(93);
            break;
        }
        case 'E':
            for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
                (void)v2_host_operator_pin(h, h->operator.owner, UINT64_MAX-i, 1);
            note('e');
            break;
        case 'X':
            for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
                if (!h->operator.pins[i].critical_ref)
                    memset(&h->operator.pins[i], 0, sizeof(h->operator.pins[i]));
            note('x');
            break;
        case 'U': control_gate = stdin_gate = reply_gate = file_read_gate = 0; note('u'); break;
        case 'H': file_read_gate = 1; note('h'); break;
        case 'O': fail_chown = 1; note('o'); break;
        case 'B': corrupt_file_sha = 1; note('b'); break;
        case 'R': reply_gate = 1; note('r'); break;
        case 'T': pause_status = settle_pending = 1; break;
        case 'V': pause_status = 0; note('v'); break;
        case 'J': expire_pending = 1; break;
        case 'K': freeze_reply = 1; note('k'); break;
        case 'L': {
            if (!freeze_reply || !saved_control_stream || !saved_reply_len) _exit(94);
            struct lmux2_frame late = {0};
            late.type = LMUX2_T_DATA;
            late.stream_id = saved_control_stream;
            late.payload_len = (uint16_t)saved_reply_len;
            memcpy(late.payload, saved_reply, saved_reply_len);
            if (lmux2_handle_frame(&a->conn, &late) < 0) _exit(95);
            note('l');
            break;
        }
        case 'C':
            for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
                if (h->structured_execs[i].used &&
                    h->structured_execs[i].authority.session == h->operator.owner)
                    (void)v2_host_operator_classify_exec(h, h->structured_execs[i].ref, 1);
            note('c');
            break;
        case 'N':
            /* The fixture explicitly proves these are plain cat commands.
             * This is trusted generic classification, not automatic recovery
             * of an arbitrary unknown/debug resource on worker replacement. */
            for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
                if (h->structured_execs[i].used)
                    (void)v2_host_operator_classify_exec(h, h->structured_execs[i].ref, 1);
            note('n');
            break;
        case 'F':
            (void)v2_host_operator_force(h);
            control_gate = 0;
            note('f');
            break;
        default: _exit(91);
        }
    }
    if (pause_status)
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
            if (h->structured_execs[i].debug_state == LMUX_HC2_DEBUG_QUARANTINED)
                h->structured_execs[i].next_status_ms = INT64_MAX;
    int expire = expire_pending;
    for (unsigned i = 0; i < V2_HOST_HC2_CLIENTS; i++)
        if (h->hc2_clients[i].fd >= 0) expire = 0;
    if (expire)
        for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
            h->hc2_sessions[i].detached_ms = v2_now_ms() - V2_HOST_HC2_SESSION_IDLE_MS - 1;
    v2_host_structured_tick(a, h, st);
    if (expire) {
        expire_pending = 0;
        note('j');
    }
    if (settle_pending && !h->exec_active && !h->exec_retiring_control_stream &&
        !h->structured_control_queue_len) {
        settle_pending = 0;
        note('t');
    }
}

int main(int argc, char **argv)
{
    const char *fd = getenv("LMUX_TEST_OPERATOR_FD");
    if (!fd || (command_fd = atoi(fd)) < 3)
        return 92;
    return lmux2_runtime_main(argc, argv);
}

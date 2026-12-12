#include "host.h"
#include "services.h"
#include "version.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

struct hc2_frame {
    uint16_t type;
    uint16_t flags;
    uint64_t request_id;
    const uint8_t *payload;
    uint32_t payload_len;
    struct v2_hc2_authority authority;
};

void lmux_hc2_put_u64(uint8_t *p, uint64_t v)
{
    lmux_put_le32(p, (uint32_t)v);
    lmux_put_le32(p + 4, (uint32_t)(v >> 32));
}

uint64_t lmux_hc2_get_u64(const uint8_t *p)
{
    return (uint64_t)lmux_get_le32(p) |
        ((uint64_t)lmux_get_le32(p + 4) << 32);
}

static const char *hc2_service_type_name(enum v2_service_type t)
{
    return v2_service_type_name(t);
}

#define HC2_FILE_NONE 0
#define HC2_FILE_PUT_WAIT_OK 1
#define HC2_FILE_PUT_SEND 2
#define HC2_FILE_PUT_WAIT_DONE 3
#define HC2_FILE_GET_WAIT_OK 4
#define HC2_FILE_GET_RECV 5
#define HC2_FILE_DONE_NOTIFY 6
#define HC2_FILE_ERROR_NOTIFY 7

#define HC2_FILE_KIND_PUT 1
#define HC2_FILE_KIND_GET 2
#define HC2_FILE_PROGRESS_STEP 65536u
#define HC2_EXEC_MODE_INFO_ONCE 9

static int hc2_queue_frame(struct v2_host *h, uint16_t type, uint16_t flags,
                           uint64_t request_id, const uint8_t *payload,
                           uint32_t payload_len);
static int hc2_queue_to(struct v2_host *h, struct v2_hc2_key key,
                         uint16_t type, uint16_t flags, uint64_t request_id,
                         const uint8_t *payload, uint32_t payload_len);
static int hc2_emit_to(struct v2_host *h, struct v2_hc2_key key,
                       uint16_t type, uint16_t flags, uint64_t request_id,
                       const uint8_t *payload, uint32_t payload_len, int reply);

static int hc2_key_equal(struct v2_hc2_key a, struct v2_hc2_key b)
{
    return a.epoch && a.serial && a.epoch == b.epoch &&
        a.serial == b.serial && a.slot == b.slot;
}

static struct v2_hc2_client *hc2_client(struct v2_host *h,
                                       struct v2_hc2_key key)
{
    struct v2_hc2_client *c;
    if (key.slot >= V2_HOST_HC2_CLIENTS || key.epoch != h->hc2_epoch)
        return NULL;
    c = &h->hc2_clients[key.slot];
    return c->fd >= 0 && !c->failed && hc2_key_equal(c->key, key) ? c : NULL;
}

static struct v2_hc2_key hc2_reply_key(struct v2_host *h)
{
    return h->hc2_dispatch.serial ? h->hc2_dispatch :
        h->structured_control_op.origin;
}

static int hc2_ready(struct v2_host *h, struct v2_hc2_key key)
{
    struct v2_hc2_client *c = hc2_client(h, key);
    return c && c->ready;
}

static struct v2_hc2_session *hc2_session(struct v2_host *h, uint64_t generation)
{
    for (unsigned i = 0; generation && i < V2_HOST_HC2_SESSIONS; i++)
        if (h->hc2_sessions[i].generation == generation)
            return &h->hc2_sessions[i];
    return NULL;
}

static struct v2_hc2_key hc2_destination(struct v2_host *h, uint64_t owner,
                                         struct v2_hc2_key legacy)
{
    struct v2_hc2_session *s = hc2_session(h, owner);
    struct v2_hc2_key none = {0};
    return owner ? (s ? s->attachment : none) : legacy;
}

static uint64_t hc2_request_session(struct v2_host *h)
{
    struct v2_hc2_client *c = hc2_client(h, h->hc2_dispatch);
    return c ? c->session : 0;
}

static int hc2_owned(struct v2_host *h, uint64_t owner,
                      struct v2_hc2_key legacy)
{
    struct v2_hc2_client *c = hc2_client(h, h->hc2_dispatch);
    struct v2_hc2_session *s = c ? hc2_session(h, c->session) : NULL;
    if (owner)
        return s && s->generation == owner &&
            hc2_key_equal(s->attachment, c->key);
    return c && !c->session && hc2_key_equal(legacy, c->key);
}

static int hc2_random(uint8_t *p, size_t n)
{
    unsigned budget = 8;
    while (n && budget--) {
        ssize_t r = getrandom(p, n, GRND_NONBLOCK);
        if (r > 0) {
            p += r;
            n -= (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return n ? -1 : 0;
}

static int hc2_secret_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    volatile unsigned diff = 0;
    for (size_t i = 0; i < n; i++)
        diff |= a[i] ^ b[i];
    return diff == 0;
}

static void hc2_fail_transport(struct v2_hc2_client *c, const char *reason)
{
    if (!c->failed)
        fprintf(stderr, "HC2 slot=%u serial=%llu failed closed: %s\n",
                c->key.slot, (unsigned long long)c->key.serial, reason);
    c->failed = 1;
}

static struct v2_host_structured_exec *hc2_exec_by_ref(struct v2_host *h,
                                                       uint64_t ref)
{
    int i;
    if (!ref)
        return NULL;
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used &&
            h->structured_execs[i].ref == ref)
            return &h->structured_execs[i];
    return NULL;
}

static int hc2_exec_live_count(struct v2_host *h)
{
    int i, n = 0;
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used &&
            h->structured_execs[i].active &&
            !h->structured_execs[i].process_terminal &&
            !h->structured_execs[i].done &&
            !h->structured_execs[i].lost)
            n++;
    return n;
}

static void hc2_exec_close_streams(struct v2_app *a,
                                   struct v2_host_structured_exec *e);

static struct v2_host_structured_exec *hc2_exec_alloc(struct v2_app *a,
                                                       struct v2_host *h)
{
    int i;
    if (!h->structured_next_ref) return NULL;
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && (e->recovery_required ||
            (e->exec_class == LMUX_HC2_EXEC_DEBUG &&
             e->debug_state != LMUX_HC2_DEBUG_RESOLVED)))
            continue;
        if (!e->used || e->done || e->lost || !e->active ||
            (e->process_terminal && !e->owner_session && !hc2_ready(h, e->origin))) {
            if (e->used)
                hc2_exec_close_streams(a, e);
            memset(e, 0, sizeof(*e));
            e->used = 1;
            e->ref = h->structured_next_ref++;
            return e;
        }
    }
    return NULL;
}

static void hc2_exec_close_streams(struct v2_app *a,
                                   struct v2_host_structured_exec *e)
{
    if (e->stdin_stream)
        (void)v2_runtime_close_stream(a, e->stdin_stream);
    if (e->stdout_stream)
        (void)v2_runtime_close_stream(a, e->stdout_stream);
    if (e->stderr_stream)
        (void)v2_runtime_close_stream(a, e->stderr_stream);
    e->stdin_stream = e->stdout_stream = e->stderr_stream = 0;
    e->stdin_close_pending = 0;
}

static void hc2_exec_free(struct v2_app *a, struct v2_host_structured_exec *e)
{
    if (!e || !e->used)
        return;
    if (a)
        hc2_exec_close_streams(a, e);
    memset(e, 0, sizeof(*e));
}

int v2_host_recovery_retire(struct v2_app *a, struct v2_host *h, uint64_t ref,
                            const char **blocker)
{
    struct v2_host_structured_exec *e = hc2_exec_by_ref(h, ref);
    *blocker = "unknown-resource";
    if (!e) return LMUX_HC2_E_NOT_FOUND;
    *blocker = "authority-still-valid-revoke-separately";
    if (v2_host_operator_valid(h, e->authority)) return LMUX_HC2_E_BUSY;
    *blocker = "not-an-unresolved-recovery-resource";
    if (!e->recovery_required && !e->control_ambiguous)
        return LMUX_HC2_E_INVALID_ARGUMENT;
    /* Global lane barrier is deliberately conservative. In particular no
     * partial record, retiring control or queued ref may outlive this entry. */
    *blocker = "active-or-queued-or-retiring-control";
    if (h->operator.guards || h->exec_active || h->exec_retiring_control_stream ||
        h->structured_control_queue_len || h->structured_control_op.ref ||
        h->exec_ctl_out_len != h->exec_ctl_out_pos)
        return LMUX_HC2_E_BUSY;
    *blocker = "accepted-stdin-or-eof";
    if (e->stdin_len > e->stdin_pos ||
        (e->stdin_close_requested && !e->stdin_close_committed))
        return LMUX_HC2_E_BUSY;
    *blocker = "transport-stdin-not-drained";
    if (e->stdin_stream && v2_runtime_stream_tx_len(a, e->stdin_stream))
        return LMUX_HC2_E_BUSY;
    /* An uncertain START is correlated by ref, not by owner: never clear a
     * different uncertainty from the same logical owner. */
    *blocker = "unrelated-control-uncertainty";
    if (h->operator.uncertain.session &&
        (h->operator.uncertain.session != e->authority.session ||
         h->operator.uncertain.generation != e->authority.generation ||
         h->operator.uncertain_ref != e->ref))
        return LMUX_HC2_E_BUSY;
    unsigned slot;
    for (slot = 0; slot < V2_HOST_RECOVERY_RECORDS; slot++)
        if (!h->recovery_records[slot].ref) break;
    *blocker = "retired-ledger-full";
    if (slot == V2_HOST_RECOVERY_RECORDS) return LMUX_HC2_E_RESOURCE_LIMIT;
    struct v2_host_recovery_record r = {
        .epoch = h->hc2_epoch, .ref = e->ref, .owner = e->owner_session,
        .generation = e->authority.generation, .incarnation = e->incarnation,
        .exec_id = e->exec_id, .origin = e->origin, .exec_class = e->exec_class,
        .debug_state = e->debug_state, .debug_reason = e->debug_reason,
        .start_dispatched = e->start_dispatched,
        .control_ambiguous = e->control_ambiguous,
        .process_terminal = e->process_terminal, .lost = e->lost,
        .terminal_state = e->final_state, .exit_code = e->final_exit_code,
        .term_signal = e->final_term_signal
    };
    memcpy(r.debug_token, e->debug_token, sizeof(r.debug_token));
    /* Local attachment abandonment uses RESET, never synthetic stdin EOF,
     * target RELEASE, signal or debugger detach. RESET can affect the peer;
     * that is not evidence of remote termination. No callback owns an entry
     * pointer: subsequent target/control lookups use the non-reused ref. */
    uint64_t streams[] = {e->stdin_stream, e->stdout_stream, e->stderr_stream};
    *blocker = "attachment-reset-queue-capacity";
    if (v2_runtime_abandon_exec_streams(a, streams) < 0) return LMUX_HC2_E_BUSY;
    h->recovery_records[slot] = r;
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        struct v2_hc2_operator_pin *p = &h->operator.pins[i];
        if (p->critical_ref == e->ref && p->session == e->owner_session &&
            p->generation == e->authority.generation)
            memset(p, 0, sizeof(*p));
    }
    if (h->operator.uncertain_ref == e->ref) {
        memset(&h->operator.uncertain, 0, sizeof(h->operator.uncertain));
        h->operator.uncertain_incarnation = h->operator.uncertain_ref = 0;
    }
    memset(e, 0, sizeof(*e));
    v2_host_operator_step(h);
    *blocker = "none";
    return LMUX_HC2_OK;
}

static void hc2_mark_entry_lost(struct v2_host *h,
                                struct v2_host_structured_exec *e,
                                uint32_t reason)
{
    uint8_t p[12];
    if (!e || !e->used || e->done)
        return;
    e->lost = 1;
    e->active = 0;
    e->auto_reattach = 0;
    struct v2_hc2_key dst = hc2_destination(h, e->owner_session, e->origin);
    if (!hc2_ready(h, dst) || e->lost_emitted)
        return;
    lmux_hc2_put_u64(p, e->ref);
    lmux_put_le32(p + 8, reason);
    if (hc2_queue_to(h, dst, LMUX_HC2_EXEC_LOST, 0, 0, p, sizeof(p)) == 0)
        e->lost_emitted = 1;
}

static int hc2_queue_exec_state_for_ref(struct v2_host *h, uint16_t frame_type,
                                        uint64_t request_id, uint64_t ref,
                                        uint64_t exec_id, uint8_t state,
                                        uint8_t fail, uint16_t errnum,
                                        uint32_t exit_code,
                                        uint32_t term_signal,
                                        const uint8_t *payload,
                                        uint16_t payload_len)
{
    uint8_t p[80];
    uint32_t flags = 0;
    struct v2_host_structured_exec *e = hc2_exec_by_ref(h, ref);
    if (!e)
        return -1;
    struct v2_hc2_key dst = h->hc2_dispatch.serial ? h->hc2_dispatch :
        hc2_destination(h, e->owner_session, e->origin);
    if (payload_len >= 16) {
        if (payload[12])
            flags |= 1u;
        if (payload[13])
            flags |= 2u;
        if (payload[14])
            flags |= 4u;
        if (payload[15])
            flags |= 8u;
    }
    lmux_hc2_put_u64(p, ref);
    lmux_hc2_put_u64(p + 8, exec_id);
    p[16] = state;
    p[17] = fail;
    lmux_put_le16(p + 18, errnum);
    lmux_put_le32(p + 20, exit_code);
    lmux_put_le32(p + 24, term_signal);
    if (e->stdin_fenced) flags |= 16u;
    if (e->stdin_error) flags |= 32u;
    if (e->control_ambiguous) flags |= 64u;
    if (e->recovery_required) flags |= 128u;
    if (e->exec_class == LMUX_HC2_EXEC_DEBUG) flags |= 256u;
    if (e->debug_state == LMUX_HC2_DEBUG_QUARANTINED) flags |= 512u;
    if (e->debug_state == LMUX_HC2_DEBUG_RESOLVED) flags |= 1024u;
    lmux_put_le32(p + 28, flags);
    if (payload_len >= 64) {
        memcpy(p + 32, payload + 16, 48);
        return hc2_emit_to(h, dst, frame_type, 0, request_id,
                            p, sizeof(p), h->hc2_dispatch.serial != 0);
    }
    return hc2_emit_to(h, dst, frame_type, 0, request_id, p, 32,
                        h->hc2_dispatch.serial != 0);
}

static int hc2_queue_exec_stdin_ready(struct v2_host *h,
                                      struct v2_host_structured_exec *e)
{
    uint8_t p[8];
    lmux_hc2_put_u64(p, e->ref);
    return hc2_queue_to(h, hc2_destination(h, e->owner_session, e->origin),
                         LMUX_HC2_EXEC_STDIN_READY,
                         0, 0, p, sizeof(p));
}

static int hc2_stream_drained(struct v2_app *a, uint64_t stream_id)
{
    int st;
    if (!stream_id)
        return 1;
    st = v2_runtime_stream_state(a, stream_id);
    if (st == LMUX2_STREAM_UNUSED)
        return 1;
    if (st == LMUX2_STREAM_RESET)
        return v2_runtime_stream_rx_len(a, stream_id) == 0;
    if (st == LMUX2_STREAM_REMOTE_CLOSED || st == LMUX2_STREAM_TERMINAL)
        return v2_runtime_stream_rx_len(a, stream_id) == 0;
    return 0;
}

static int hc2_abs_path_ok(const char *p)
{
    return p && p[0] == '/' && strlen(p) < LXF_PATH_MAX;
}

static int hc2_make_tmp_for_final(const char *final, char *tmp, size_t cap)
{
    const char *slash = strrchr(final, '/');
    const char *base;
    size_t dir_len;
    if (!slash || final[0] != '/')
        return -1;
    base = slash + 1;
    if (!*base)
        return -1;
    dir_len = (size_t)(slash - final);
    if (dir_len == 0)
        dir_len = 1;
    if (snprintf(tmp, cap, "%.*s/.%s.lmux-structured-%ld",
                 (int)dir_len, final, base, (long)getpid()) >= (int)cap)
        return -1;
    return 0;
}

static struct v2_host_structured_file_operation *
hc2_file_operation_find(struct v2_host *h, uint64_t op_id)
{
    int i;
    if (!op_id)
        return NULL;
    for (i = 0; i < V2_HOST_STRUCTURED_FILE_HISTORY; i++)
        if (h->structured_file_operations[i].used &&
            h->structured_file_operations[i].op_id == op_id)
            return &h->structured_file_operations[i];
    return NULL;
}

static struct v2_host_structured_file_operation *
hc2_file_operation_find_token(struct v2_host *h, const char *request_namespace,
                              const char *request_token)
{
    int i;
    if (!request_namespace || !*request_namespace ||
        !request_token || !*request_token)
        return NULL;
    for (i = 0; i < V2_HOST_STRUCTURED_FILE_HISTORY; i++) {
        struct v2_host_structured_file_operation *op =
            &h->structured_file_operations[i];
        if (op->used &&
            hc2_owned(h, op->owner_session, op->origin) &&
            strcmp(op->request_namespace, request_namespace) == 0 &&
            strcmp(op->request_token, request_token) == 0)
            return op;
    }
    return NULL;
}

static struct v2_host_structured_file_operation *
hc2_file_operation_alloc(struct v2_host *h)
{
    struct v2_host_structured_file_operation *oldest = NULL;
    int i;
    for (i = 0; i < V2_HOST_STRUCTURED_FILE_HISTORY; i++) {
        struct v2_host_structured_file_operation *op =
            &h->structured_file_operations[i];
        if (!op->used) {
            memset(op, 0, sizeof(*op));
            op->used = 1;
            return op;
        }
        if (op->state != LMUX_HC2_FILE_RUNNING &&
            (!oldest || op->op_id < oldest->op_id))
            oldest = op;
    }
    if (!oldest)
        return NULL;
    memset(oldest, 0, sizeof(*oldest));
    oldest->used = 1;
    return oldest;
}

static struct v2_host_structured_file_operation *
hc2_file_active_operation(struct v2_host *h)
{
    return hc2_file_operation_find(h, h->structured_file_op_id);
}

static void hc2_file_sync_operation(struct v2_host *h)
{
    struct v2_host_structured_file_operation *op =
        hc2_file_active_operation(h);
    if (!op)
        return;
    op->bytes = h->structured_file_count;
    op->total = h->structured_file_expected;
    if (h->structured_file_kind == HC2_FILE_KIND_PUT ||
        h->structured_file_phase == HC2_FILE_GET_RECV)
        op->total_known = 1;
}

static void hc2_file_terminal(struct v2_host *h, uint8_t state,
                              uint32_t code, const char *msg)
{
    struct v2_host_structured_file_operation *op =
        hc2_file_active_operation(h);
    if (!op)
        return;
    hc2_file_sync_operation(h);
    op->state = state;
    op->error_code = code;
    if (msg) {
        strncpy(op->error, msg, sizeof(op->error) - 1);
        op->error[sizeof(op->error) - 1] = 0;
    }
    if (state == LMUX_HC2_FILE_DONE_STATE)
        memcpy(op->digest, h->structured_file_digest, sizeof(op->digest));
}

static void hc2_file_clear(struct v2_app *a, struct v2_host *h, int close_stream)
{
    int i;
    uint64_t stream = h->structured_file_stream;
    if (h->structured_file_fd >= 0)
        v2_host_close_fd(&h->structured_file_fd);
    if (h->structured_file_tmp_created && h->structured_file_tmp_path[0])
        unlink(h->structured_file_tmp_path);
    h->structured_file_tmp_created = 0;
    if (close_stream && stream)
        (void)v2_runtime_close_stream(a, stream);
    for (i = 0; i < V2_MAX_SERVICES; i++) {
        struct v2_host_service *s = &h->services[i];
        if (s->used && s->type == V2_SERVICE_FILE &&
            s->active_stream_id == stream)
            s->active_stream_id = 0;
    }
    h->structured_file_active = 0;
    h->structured_file_kind = 0;
    h->structured_file_phase = HC2_FILE_NONE;
    h->structured_file_stream = 0;
    h->structured_file_op_id = 0;
    h->structured_file_req_id = 0;
    h->structured_file_expected = 0;
    h->structured_file_count = 0;
    h->structured_file_last_progress = 0;
    h->structured_file_mode = 0;
    h->structured_file_local_path[0] = 0;
    h->structured_file_target_path[0] = 0;
    h->structured_file_tmp_path[0] = 0;
    h->structured_file_in_len = 0;
    h->structured_file_need_len = 0;
    h->structured_file_out_len = h->structured_file_out_pos = 0;
}

static void hc2_close_client(struct v2_host *h, struct v2_hc2_client *c)
{
    uint64_t operator_session = c->session ? c->session : c->compatibility_session;
    struct v2_hc2_session *s = hc2_session(h, operator_session);
    if (s && hc2_key_equal(s->attachment, c->key)) {
        memset(&s->attachment, 0, sizeof(s->attachment));
        s->detached_ms = v2_now_ms();
    }
    v2_host_operator_disconnect(h, operator_session);
    if (hc2_key_equal(c->key, h->hc2_controller))
        memset(&h->hc2_controller, 0, sizeof(h->hc2_controller));
    v2_host_close_fd(&c->fd);
    c->ready = 0;
    c->session = 0;
    c->compatibility_session = 0;
    c->failed = 0;
    c->rx_len = 0;
    c->tx_len = c->tx_pos = 0;
}

static void hc2_close_client_runtime(struct v2_app *a, struct v2_host *h,
                                      struct v2_hc2_client *c)
{
    int i;
    /* FILE operations are daemon-owned and deliberately outlive HC2 clients. */
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && !e->owner_session && hc2_key_equal(e->origin, c->key)) {
            hc2_exec_close_streams(a, e);
            e->auto_reattach = 0;
            /* Keep STATUS tracking: disconnect is not proof that an
             * unclassified remote process is safe. Never RELEASE here. */
        }
    }
    /* Keep an in-flight control transaction until its reply/remote-down.
     * Its immutable origin will fail lookup, never alias a new connection.
     * Queued (not yet started) requests are discarded by origin at dequeue.
     * In particular, never send EXEC_RELEASE here. */
    hc2_close_client(h, c);
}

void v2_host_structured_drop(struct v2_app *a, struct v2_host *h, unsigned slot)
{
    if (slot < V2_HOST_HC2_CLIENTS && h->hc2_clients[slot].fd >= 0)
        hc2_close_client_runtime(a, h, &h->hc2_clients[slot]);
}

static int hc2_emit_to(struct v2_host *h, struct v2_hc2_key key,
                         uint16_t type, uint16_t flags, uint64_t request_id,
                         const uint8_t *payload, uint32_t payload_len, int reply)
{
    struct v2_hc2_client *c = hc2_client(h, key);
    uint8_t *p;
    size_t need = LMUX_HC2_HEADER_LEN + payload_len;
    int reservation = -1;
    if (!c)
        return -1;
    for (unsigned i = 0; reply && request_id && i < V2_HOST_HC2_REPLY_SLOTS; i++)
        if (c->replies[i] == request_id) {
            reservation = (int)i;
            break;
        }
    if (payload_len > LMUX_HC2_MAX_PAYLOAD || need > sizeof(c->tx)) {
        hc2_fail_transport(c, "reply exceeds framing bound");
        return -1;
    }
    if (c->tx_pos) {
        if (c->tx_pos < c->tx_len)
            memmove(c->tx, c->tx + c->tx_pos, c->tx_len - c->tx_pos);
        c->tx_len -= c->tx_pos;
        c->tx_pos = 0;
    }
    size_t held = c->reserved;
    if (reservation >= 0) {
        if (need > c->reply_bytes[reservation]) {
            hc2_fail_transport(c, "reply exceeds reservation");
            return -1;
        }
        held -= c->reply_more[reservation] ? need : c->reply_bytes[reservation];
    }
    if (sizeof(c->tx) - c->tx_len < need + held) {
        /* Fail the transport explicitly rather than silently lose a reply.
         * Cleanup is deferred: callers may still be updating operation state. */
        hc2_fail_transport(c, "mandatory reply exceeds TX capacity");
        return -1;
    }
    p = c->tx + c->tx_len;
    lmux_put_le32(p, LMUX_HC2_MAGIC);
    lmux_put_le16(p + 4, LMUX_HC2_VERSION);
    lmux_put_le16(p + 6, type);
    lmux_put_le16(p + 8, flags);
    lmux_put_le16(p + 10, 0);
    lmux_hc2_put_u64(p + 12, request_id);
    lmux_put_le32(p + 20, payload_len);
    if (payload_len)
        memcpy(p + LMUX_HC2_HEADER_LEN, payload, payload_len);
    c->tx_len += need;
    if (reservation >= 0) {
        if (c->reply_more[reservation]) {
            c->reply_bytes[reservation] -= need;
            c->reply_more[reservation] = 0;
        } else {
            c->replies[reservation] = 0;
            c->reply_bytes[reservation] = 0;
        }
        c->reserved = held;
    }
    return 0;
}

static int hc2_queue_to(struct v2_host *h, struct v2_hc2_key key,
                         uint16_t type, uint16_t flags, uint64_t request_id,
                         const uint8_t *payload, uint32_t payload_len)
{
    return hc2_emit_to(h, key, type, flags, request_id, payload, payload_len, 0);
}

static int hc2_queue_frame(struct v2_host *h, uint16_t type, uint16_t flags,
                            uint64_t request_id, const uint8_t *payload,
                            uint32_t payload_len)
{
    return hc2_emit_to(h, hc2_reply_key(h), type, flags, request_id,
                        payload, payload_len, 1);
}

static int hc2_can_queue_to(struct v2_host *h, struct v2_hc2_key key,
                            uint32_t payload_len)
{
    struct v2_hc2_client *c = hc2_client(h, key);
    size_t need = LMUX_HC2_HEADER_LEN + payload_len;
    return c && payload_len <= LMUX_HC2_MAX_PAYLOAD &&
        sizeof(c->tx) - (c->tx_len - c->tx_pos) >= need + c->reserved;
}

int v2_host_structured_can_queue(struct v2_host *h, uint32_t payload_len)
{
    return hc2_can_queue_to(h, h->structured_control_op.origin, payload_len);
}

int v2_host_structured_queue_exec_frame(struct v2_host *h, uint16_t type,
                                        uint64_t request_id,
                                        const uint8_t *payload,
                                        uint32_t payload_len)
{
    struct v2_host_structured_exec *e =
        hc2_exec_by_ref(h, h->structured_control_op.ref);
    struct v2_hc2_key dst = h->structured_control_op.origin;
    if (!request_id && e && e->owner_session)
        dst = hc2_destination(h, e->owner_session, e->origin);
    if (h->structured_control_op.internal &&
        !hc2_can_queue_to(h, dst, payload_len))
        return -1;
    /* Target replies in host_control.c belong to the in-flight transaction,
     * never to the most recently dispatched HC2 frame. */
    return hc2_emit_to(h, dst, type, 0,
                        request_id, payload, payload_len,
                        !h->structured_control_op.internal);
}

static void hc2_queue_error(struct v2_host *h, uint64_t request_id,
                            uint32_t code, const char *msg)
{
    uint8_t p[260];
    size_t n = msg ? strlen(msg) : 0;
    if (n > sizeof(p) - 9)
        n = sizeof(p) - 9;
    lmux_put_le32(p, code);
    lmux_put_le32(p + 4, (uint32_t)n);
    if (n)
        memcpy(p + 8, msg, n);
    (void)hc2_queue_frame(h, LMUX_HC2_ERROR, 0, request_id, p, (uint32_t)(8 + n));
}

static int hc2_mutation(uint16_t type)
{
    switch (type) {
    case LMUX_HC2_EXEC_START:
    case LMUX_HC2_FOREGROUND_START:
    case LMUX_HC2_EXEC_START_CLASSIFIED:
    case LMUX_HC2_DEBUG_CLEANUP:
    case LMUX_HC2_EXEC_STDIN_DATA:
    case LMUX_HC2_EXEC_STDIN_CLOSE:
    case LMUX_HC2_EXEC_SIGNAL:
    case LMUX_HC2_EXEC_RELEASE:
    case LMUX_HC2_FILE_PUT_START:
    case LMUX_HC2_FILE_GET_START:
    case LMUX_HC2_FILE_PUT_START_IDEMPOTENT:
    case LMUX_HC2_FILE_GET_START_IDEMPOTENT:
    case LMUX_HC2_FILE_CANCEL:
        return 1;
    default:
        return 0;
    }
}

static int hc2_cleanup(uint16_t type)
{
    return type == LMUX_HC2_EXEC_STDIN_DATA || type == LMUX_HC2_EXEC_STDIN_CLOSE ||
        type == LMUX_HC2_EXEC_SIGNAL || type == LMUX_HC2_EXEC_RELEASE ||
        type == LMUX_HC2_FILE_CANCEL || type == LMUX_HC2_DEBUG_CLEANUP;
}

static struct v2_hc2_session *hc2_compatibility_session(struct v2_host *h,
                                                       struct v2_hc2_client *c)
{
    if (c->session)
        return hc2_session(h, c->session);
    if (c->compatibility_session)
        return hc2_session(h, c->compatibility_session);
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS && h->hc2_session_next; i++) {
        struct v2_hc2_session *s = &h->hc2_sessions[i];
        if (s->generation)
            continue;
        memset(s, 0, sizeof(*s));
        s->generation = h->hc2_session_next++;
        s->compatibility = 1; /* internal identity, never resumable */
        s->uid = c->peer_uid;
        s->gid = c->peer_gid;
        s->attachment = c->key;
        c->compatibility_session = s->generation;
        return s;
    }
    return NULL;
}

static int hc2_authorize(struct v2_host *h, struct v2_hc2_client *c,
                          struct hc2_frame *fr, int initial)
{
    if (fr->type == LMUX_HC2_FOREGROUND_START) {
        if (c->session || c->compatibility_session || (initial && c->operations_started))
            return LMUX_HC2_E_UNAUTHORIZED;
        if (v2_host_operator_recovery(h))
            return LMUX_HC2_E_BUSY;
        for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
            if (h->operator.pins[i].session) return LMUX_HC2_E_BUSY;
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
            const struct v2_host_structured_exec *e = &h->structured_execs[i];
            if (e->used && !e->noncritical && !e->process_terminal && !e->done &&
                (!e->lost || e->recovery_required))
                return LMUX_HC2_E_BUSY;
        }
        /* No separate foreground wait queue. The existing bounded control
         * queue handles INFO/transaction settlement. Recheck gates at dequeue.
         * Yield START priority to MCP FIFO opportunities; data never joins it. */
        if (h->operator.wait_len || h->operator.grant_pending)
            return LMUX_HC2_E_BUSY;
        c->foreground = 1;
        return LMUX_HC2_OK;
    }
    if (c->foreground) {
        if (fr->type != LMUX_HC2_EXEC_STDIN_DATA &&
            fr->type != LMUX_HC2_EXEC_STDIN_CLOSE &&
            fr->type != LMUX_HC2_EXEC_SIGNAL &&
            fr->type != LMUX_HC2_EXEC_RELEASE &&
            fr->type != LMUX_HC2_EXEC_STATUS &&
            fr->type != LMUX_HC2_EXEC_ATTACH)
            return LMUX_HC2_E_UNAUTHORIZED;
        struct v2_host_structured_exec *e = fr->payload_len >= 8 ?
            hc2_exec_by_ref(h, lmux_get_le64(fr->payload)) : NULL;
        return e && e->foreground && hc2_key_equal(e->origin, c->key) ?
            LMUX_HC2_OK : LMUX_HC2_E_NOT_FOUND;
    }
    if (!hc2_mutation(fr->type))
        return LMUX_HC2_OK;
    struct v2_hc2_session *s = hc2_session(h, c->session ? c->session :
                                            c->compatibility_session);
    if ((fr->type == LMUX_HC2_EXEC_START_CLASSIFIED ||
         fr->type == LMUX_HC2_DEBUG_CLEANUP) &&
        (!c->session || !s || !s->operator_aware || !fr->authority.generation))
        return LMUX_HC2_E_UNAUTHORIZED;
    if (initial && !fr->authority.generation) {
        if (s && (s->operator_aware || s->operator_released))
            return LMUX_HC2_E_FENCED;
        if (!s || h->operator.owner != s->generation) {
            if (!hc2_client(h, h->hc2_controller))
                h->hc2_controller = c->key;
            if (!hc2_key_equal(h->hc2_controller, c->key))
                return LMUX_HC2_E_BUSY;
            s = hc2_compatibility_session(h, c);
            if (!s)
                return LMUX_HC2_E_RESOURCE_LIMIT;
            if (h->operator.owner || h->operator.wait_len ||
                v2_host_operator_recovery(h))
                return LMUX_HC2_E_BUSY;
            int rc = v2_host_operator_acquire(h, s->generation);
            if (rc) return rc;
        }
        fr->authority = (struct v2_hc2_authority){s->generation, h->operator.generation};
    }
    if (!s || fr->authority.session != s->generation ||
        !v2_host_operator_valid(h, fr->authority))
        return LMUX_HC2_E_FENCED;
    if (((h->operator.wait_len && !h->operator.grant_pending) || h->operator.yield ||
         v2_host_operator_recovery(h)) && !hc2_cleanup(fr->type) && initial)
        return LMUX_HC2_E_BUSY;
    return LMUX_HC2_OK;
}

static void hc2_operator_reply(struct v2_host *h, struct v2_hc2_client *c, uint64_t req)
{
    uint8_t p[LMUX_HC2_OPERATOR_STATE_LEN] = {0};
    uint64_t id = c->session ? c->session : c->compatibility_session;
    struct v2_hc2_session *s = hc2_session(h, id);
    lmux_put_le16(p, 1);
    p[2] = h->operator.state;
    p[3] = s ? s->operator_state : LMUX_HC2_OPERATOR_STANDBY;
    lmux_put_le32(p + 4, v2_host_operator_blockers(h, h->operator.owner) |
                          v2_host_operator_recovery(h));
    lmux_put_le64(p + 8, h->operator.generation);
    lmux_put_le64(p + 16, id && h->operator.owner == id ? h->operator.generation : 0);
    lmux_put_le64(p + 24, h->operator.owner);
    for (unsigned i = 0; i < h->operator.wait_len; i++)
        if (h->operator.waiters[i] == id) lmux_put_le32(p + 32, i + 1);
    lmux_put_le32(p + 36, h->operator.wait_len);
    lmux_put_le32(p + 40, h->operator.guards + !!h->operator.grant_pending);
    lmux_put_le32(p + 44, h->operator.exhausted ? 1 : 0);
    (void)hc2_queue_frame(h, LMUX_HC2_OPERATOR_STATE, 0, req, p, sizeof(p));
}

static void hc2_operator_request(struct v2_host *h, struct v2_hc2_client *c,
                                  const struct hc2_frame *fr)
{
    int rc = LMUX_HC2_OK;
    if (!hc2_can_queue_to(h, c->key, LMUX_HC2_MAX_PAYLOAD)) {
        hc2_fail_transport(c, "operator reply capacity");
        return;
    }
    if (fr->type == LMUX_HC2_OPERATOR_STATUS && !fr->payload_len) {
        hc2_operator_reply(h, c, fr->request_id);
        return;
    }
    struct v2_hc2_session *s = hc2_session(h, c->session);
    if (!s) rc = LMUX_HC2_E_UNAUTHORIZED;
    else if (fr->type == LMUX_HC2_OPERATOR_ACQUIRE && !fr->payload_len) {
        s->operator_aware = 1; /* explicit opt-in persists across RESUME */
        rc = v2_host_operator_acquire(h, s->generation);
    } else if (fr->type == LMUX_HC2_OPERATOR_RELEASE && fr->payload_len == 8) {
        struct v2_hc2_authority auth = {s->generation, lmux_get_le64(fr->payload)};
        rc = v2_host_operator_release(h, auth);
    } else rc = LMUX_HC2_E_INVALID_ARGUMENT;
    if (rc) {
        char reason[96];
        snprintf(reason, sizeof(reason), "operator denied code=%d blockers=0x%x",
                 rc, v2_host_operator_blockers(h, h->operator.owner) |
                     v2_host_operator_recovery(h));
        hc2_queue_error(h, fr->request_id, (uint32_t)rc, reason);
    } else hc2_operator_reply(h, c, fr->request_id);
}

static void hc2_fail_stdin(struct v2_host *h, struct v2_host_structured_exec *e,
                           uint32_t code, const char *reason)
{
    if (e->stdin_len == e->stdin_pos &&
        (!e->stdin_close_requested || e->stdin_close_committed))
        return;
    e->stdin_pos = e->stdin_len = 0;
    if (!e->stdin_close_committed) e->stdin_close_requested = 0;
    e->stdin_fenced = code == LMUX_HC2_E_FENCED;
    e->stdin_error = code;
    v2_host_debug_quarantine(e, LMUX_HC2_DEBUG_AMBIGUOUS);
    struct v2_hc2_key saved = h->hc2_dispatch;
    h->hc2_dispatch = hc2_destination(h, e->owner_session, e->origin);
    hc2_queue_error(h, 0, code, reason);
    h->hc2_dispatch = saved;
}

static void hc2_debug_abort(struct v2_host *h, struct v2_host_structured_exec *e)
{
    /* Only callers proving no START transport dispatch may roll back a pin. */
    if (!e || e->exec_class != LMUX_HC2_EXEC_DEBUG) return;
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        struct v2_hc2_operator_pin *p = &h->operator.pins[i];
        if (p->session == e->owner_session && p->critical_ref == e->ref &&
            p->generation == e->authority.generation)
            memset(p, 0, sizeof(*p));
    }
    e->debug_state = LMUX_HC2_DEBUG_RESOLVED;
    e->recovery_required = 0;
}

void v2_host_structured_fence(struct v2_host *h, struct v2_hc2_authority old)
{
    if (!old.session) return;
    int count = h->structured_control_queue_len;
    for (int n = 0; n < count; n++) {
        struct v2_host_structured_pending_frame q =
            h->structured_control_queue[h->structured_control_queue_head];
        h->structured_control_queue_head =
            (h->structured_control_queue_head + 1) % V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        h->structured_control_queue_len--;
        if (q.authority.session == old.session && q.authority.generation == old.generation) {
            struct v2_hc2_key saved = h->hc2_dispatch;
            h->hc2_dispatch = q.origin;
            hc2_queue_error(h, q.request_id, LMUX_HC2_E_FENCED, "queued mutation fenced, not dispatched");
            h->hc2_dispatch = saved;
        } else {
            int tail = (h->structured_control_queue_head + h->structured_control_queue_len) %
                V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
            h->structured_control_queue[tail] = q;
            h->structured_control_queue_len++;
        }
    }
    struct v2_host_structured_control_op *op = &h->structured_control_op;
    if (op->authority.session == old.session && op->authority.generation == old.generation &&
        op->dispatched)
        op->ambiguous = 1; /* no rollback; finish this one immutable record */
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && e->authority.session == old.session &&
            !e->noncritical && !e->process_terminal && !e->done &&
            !(op->kind == V2_HC2_CTL_START && op->ref == e->ref &&
              !op->dispatched && !e->exec_id))
            e->recovery_required = 1;
        if (e->used && e->stdin_authority.session == old.session &&
            e->stdin_authority.generation == old.generation)
            hc2_fail_stdin(h, e, LMUX_HC2_E_FENCED,
                           "host-buffered stdin fenced; transport bytes may already be delivered");
    }
}

int v2_host_structured_control_allowed(struct v2_host *h)
{
    struct v2_host_structured_control_op *op = &h->structured_control_op;
    return !h->exec_structured || !op->authority.session ||
        v2_host_operator_valid(h, op->authority) || op->dispatched;
}

void v2_host_structured_control_fenced(struct v2_host *h)
{
    hc2_queue_error(h, h->structured_control_op.request_id, LMUX_HC2_E_FENCED,
                     "control mutation fenced before transport dispatch");
    if (h->structured_control_op.kind == V2_HC2_CTL_START) {
        struct v2_host_structured_exec *e = hc2_exec_by_ref(h, h->structured_control_op.ref);
        if (e && !e->exec_id) {
            hc2_debug_abort(h, e);
            hc2_exec_free(NULL, e);
        }
    }
}

static int hc2_session_live(struct v2_host *h, uint64_t owner)
{
    if (h->operator.uncertain.session == owner)
        return 1;
    if (v2_host_operator_blockers(h, owner) & LMUX_HC2_BLOCK_PIN)
        return 1;
    for (int n = 0; n < h->structured_control_queue_len; n++) {
        int idx = (h->structured_control_queue_head + n) %
            V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        struct v2_hc2_client *c = hc2_client(h, h->structured_control_queue[idx].origin);
        if ((c && c->session == owner) ||
            h->structured_control_queue[idx].authority.session == owner)
            return 1;
    }
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && (e->owner_session == owner || e->authority.session == owner) &&
             ((e->recovery_required && !e->process_terminal && !e->noncritical && !e->done) ||
              (e->active && !e->done && !e->lost &&
               !(e->process_terminal && !e->owner_session && !hc2_ready(h, e->origin))) ||
             (h->exec_active && h->structured_control_op.ref == e->ref)))
            return 1;
    }
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_FILE_HISTORY; i++) {
        struct v2_host_structured_file_operation *op = &h->structured_file_operations[i];
        if (op->used && op->owner_session == owner &&
            op->state == LMUX_HC2_FILE_RUNNING)
            return 1;
    }
    return 0;
}

static void hc2_session_collect(struct v2_app *a, struct v2_host *h,
                                 struct v2_hc2_session *s)
{
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used &&
            h->structured_execs[i].owner_session == s->generation)
            hc2_exec_free(a, &h->structured_execs[i]);
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_FILE_HISTORY; i++)
        if (h->structured_file_operations[i].used &&
            h->structured_file_operations[i].owner_session == s->generation)
            memset(&h->structured_file_operations[i], 0,
                   sizeof(h->structured_file_operations[i]));
    v2_host_operator_forget(h, s->generation);
    memset(s, 0, sizeof(*s));
}

static void hc2_session_gc(struct v2_app *a, struct v2_host *h)
{
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        struct v2_hc2_session *s = &h->hc2_sessions[i];
        if (!s->generation || s->attachment.serial)
            continue;
        if (hc2_session_live(h, s->generation)) {
            /* Retain a full idle grace interval after live work ends, even
             * when the operation outlives the original detach deadline. */
            s->detached_ms = v2_now_ms();
            continue;
        }
        if (s->compatibility && !v2_host_operator_blockers(h, s->generation)) {
            hc2_session_collect(a, h, s);
            continue;
        }
        if (v2_now_ms() - s->detached_ms >= V2_HOST_HC2_SESSION_IDLE_MS)
            hc2_session_collect(a, h, s);
    }
}

static void hc2_handle_session(struct v2_app *a, struct v2_host *h,
                                 struct v2_hc2_client *c, const struct hc2_frame *fr)
{
    struct v2_hc2_session *s = NULL;
    uint8_t p[LMUX_HC2_SESSION_WIRE_LEN];
    if (fr->type == LMUX_HC2_SESSION_CLOSE) {
        s = hc2_session(h, c->session);
        if (fr->payload_len || !s) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_PROTOCOL, "no session");
        } else if (hc2_session_live(h, s->generation)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "session owns live operations");
        } else {
            hc2_session_collect(a, h, s);
            c->session = 0;
            c->operations_started = 0;
            (void)hc2_queue_frame(h, LMUX_HC2_SESSION_CLOSED, 0, fr->request_id, NULL, 0);
        }
        return;
    }
    if (c->session || c->operations_started) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "connection already bound");
        return;
    }
    hc2_session_gc(a, h);
    if (fr->type == LMUX_HC2_SESSION_OPEN) {
        if (fr->payload_len) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad session open");
            return;
        }
        for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
            if (!h->hc2_sessions[i].generation) {
                s = &h->hc2_sessions[i];
                break;
            }
        if (!s || !h->hc2_session_next) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "session capacity");
            return;
        }
        if (hc2_random(p, sizeof(p)) < 0 ||
            (!h->hc2_session_epoch && !lmux_hc2_get_u64(p))) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INTERNAL, "session entropy unavailable");
            return;
        }
        if (!h->hc2_session_epoch)
            h->hc2_session_epoch = lmux_hc2_get_u64(p);
        memset(s, 0, sizeof(*s));
        s->generation = h->hc2_session_next++;
        memcpy(s->id, p + 8, sizeof(s->id));
        memcpy(s->secret, p + 24, sizeof(s->secret));
        s->uid = c->peer_uid;
        s->gid = c->peer_gid;
    } else {
        if (fr->payload_len != sizeof(p)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad session resume");
            return;
        }
        if (lmux_hc2_get_u64(fr->payload) != h->hc2_session_epoch) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_SESSION_LOST, "daemon session lost; outcomes ambiguous");
            return;
        }
        for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
            if (h->hc2_sessions[i].generation && !h->hc2_sessions[i].compatibility &&
                memcmp(h->hc2_sessions[i].id, fr->payload + 8, 16) == 0) {
                s = &h->hc2_sessions[i];
                break;
            }
        if (!s) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_SESSION_LOST, "session expired; outcomes ambiguous");
            return;
        }
        if (!hc2_secret_equal(s->secret, fr->payload + 24, 32) ||
            s->uid != c->peer_uid || s->gid != c->peer_gid) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_UNAUTHORIZED, "session resume denied");
            return;
        }
        if (hc2_client(h, s->attachment)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "session still attached");
            return;
        }
    }
    s->attachment = c->key;
    s->detached_ms = 0;
    c->session = s->generation;
    if (h->operator.owner == s->generation && !h->operator.wait_len)
        h->operator.yield = 0; /* same lease, not recovery of a transferred generation */
    lmux_hc2_put_u64(p, h->hc2_session_epoch);
    memcpy(p + 8, s->id, 16);
    memcpy(p + 24, s->secret, 32);
    (void)hc2_queue_frame(h, LMUX_HC2_SESSION_READY, 0, fr->request_id, p, sizeof(p));
    /* Terminal observation is recoverable; no old request ids are replayed. */
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && e->owner_session == s->generation && e->lost) {
            e->lost_emitted = 0;
            hc2_mark_entry_lost(h, e, LMUX_HC2_E_STALE_TARGET);
        }
    }
}

static int hc2_control_frame_schedulable(uint16_t type)
{
    return type == LMUX_HC2_EXEC_START || type == LMUX_HC2_FOREGROUND_START ||
        type == LMUX_HC2_EXEC_START_CLASSIFIED ||
        type == LMUX_HC2_EXEC_ATTACH ||
        type == LMUX_HC2_EXEC_STATUS ||
        type == LMUX_HC2_EXEC_SIGNAL ||
        type == LMUX_HC2_EXEC_RELEASE;
}

static int hc2_enqueue_control_frame(struct v2_host *h,
                                     const struct hc2_frame *fr)
{
    struct v2_host_structured_pending_frame *q;
    int idx;
    if (h->structured_control_queue_len >= V2_HOST_STRUCTURED_CTL_QUEUE_MAX ||
        fr->payload_len > LMUX_HC2_MAX_PAYLOAD)
        return -1;
    idx = (h->structured_control_queue_head +
           h->structured_control_queue_len) %
        V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
    q = &h->structured_control_queue[idx];
    q->origin = h->hc2_dispatch;
    q->type = fr->type;
    q->flags = fr->flags;
    q->request_id = fr->request_id;
    q->payload_len = fr->payload_len;
    q->authority = h->hc2_admission;
    if (fr->payload_len)
        memcpy(q->payload, fr->payload, fr->payload_len);
    h->structured_control_queue_len++;
    return 0;
}

static int hc2_parse_frame(const struct v2_hc2_client *c, struct hc2_frame *fr)
{
    const uint8_t *p = c->rx;
    uint32_t len;
    if (c->rx_len < LMUX_HC2_HEADER_LEN)
        return 0;
    if (lmux_get_le32(p) != LMUX_HC2_MAGIC ||
        lmux_get_le16(p + 4) != LMUX_HC2_VERSION)
        return -1;
    len = lmux_get_le32(p + 20);
    if (len > LMUX_HC2_MAX_PAYLOAD)
        return -1;
    if (c->rx_len < LMUX_HC2_HEADER_LEN + len)
        return 0;
    fr->type = lmux_get_le16(p + 6);
    fr->flags = lmux_get_le16(p + 8);
    fr->request_id = lmux_hc2_get_u64(p + 12);
    fr->payload_len = len;
    fr->payload = p + LMUX_HC2_HEADER_LEN;
    memset(&fr->authority, 0, sizeof(fr->authority));
    return 1;
}

static void hc2_consume_frame(struct v2_hc2_client *c, const struct hc2_frame *fr)
{
    size_t n = LMUX_HC2_HEADER_LEN + fr->payload_len;
    if (n < c->rx_len)
        memmove(c->rx, c->rx + n, c->rx_len - n);
    c->rx_len -= n;
}

static int hc2_get_string(const uint8_t *p, size_t len, size_t *off,
                          const uint8_t **out, uint16_t *out_len)
{
    uint16_t n;
    if (*off + 2 > len)
        return -1;
    n = lmux_get_le16(p + *off);
    *off += 2;
    if (*off + n > len)
        return -1;
    *out = p + *off;
    *out_len = n;
    *off += n;
    return 0;
}

static int hc2_queue_server_hello(struct v2_host *h, uint64_t request_id)
{
    uint8_t p[64];
    const char *ver = LMUX_BUILD_VERSION;
    size_t n = strlen(ver);
    if (n > 40)
        n = 40;
    lmux_put_le32(p, LMUX_HC2_CAP_STATUS | LMUX_HC2_CAP_EXEC |
                  LMUX_HC2_CAP_FILE | LMUX_HC2_CAP_FILE_LIFECYCLE |
                  LMUX_HC2_CAP_STATUS_DETAIL | LMUX_HC2_CAP_SESSIONS |
                      LMUX_HC2_CAP_OPERATOR | LMUX_HC2_CAP_CLASSIFIED_EXEC |
                      LMUX_HC2_CAP_FOREGROUND);
    lmux_put_le32(p + 4, LMUX_HC2_MAX_PAYLOAD);
    lmux_put_le32(p + 8, LMUX_HC2_TX_CAP);
    lmux_put_le16(p + 12, (uint16_t)n);
    memcpy(p + 14, ver, n);
    return hc2_queue_frame(h, LMUX_HC2_SERVER_HELLO, 0, request_id,
                           p, (uint32_t)(14 + n));
}

static int hc2_append_u8(uint8_t *p, size_t cap, size_t *off, uint8_t v)
{
    if (*off + 1 > cap)
        return -1;
    p[(*off)++] = v;
    return 0;
}

static int hc2_append_u16(uint8_t *p, size_t cap, size_t *off, uint16_t v)
{
    if (*off + 2 > cap)
        return -1;
    lmux_put_le16(p + *off, v);
    *off += 2;
    return 0;
}

static int hc2_append_u32(uint8_t *p, size_t cap, size_t *off, uint32_t v)
{
    if (*off + 4 > cap)
        return -1;
    lmux_put_le32(p + *off, v);
    *off += 4;
    return 0;
}

static int hc2_append_u64(uint8_t *p, size_t cap, size_t *off, uint64_t v)
{
    if (*off + 8 > cap)
        return -1;
    lmux_hc2_put_u64(p + *off, v);
    *off += 8;
    return 0;
}

static int hc2_append_string(uint8_t *p, size_t cap, size_t *off, const char *s)
{
    size_t n = strlen(s);
    if (n > UINT16_MAX || *off + 2 + n > cap)
        return -1;
    lmux_put_le16(p + *off, (uint16_t)n);
    *off += 2;
    memcpy(p + *off, s, n);
    *off += n;
    return 0;
}

static int hc2_queue_file_state(struct v2_host *h, uint64_t request_id,
                                const struct v2_host_structured_file_operation *op)
{
    uint8_t p[LMUX_HC2_MAX_PAYLOAD];
    size_t off = 96, error_len, local_len, target_len;
    if (!op)
        return -1;
    error_len = strlen(op->error);
    local_len = strlen(op->local_path);
    target_len = strlen(op->target_path);
    if (off + error_len + local_len + target_len > sizeof(p) ||
        error_len > UINT16_MAX || local_len > UINT16_MAX ||
        target_len > UINT16_MAX)
        return -1;
    memset(p, 0, 96);
    lmux_hc2_put_u64(p, op->op_id);
    lmux_hc2_put_u64(p + 8, op->local_conn);
    lmux_hc2_put_u64(p + 16, op->peer_conn);
    lmux_hc2_put_u64(p + 24, op->incarnation);
    lmux_hc2_put_u64(p + 32, op->bytes);
    lmux_hc2_put_u64(p + 40, op->total);
    lmux_put_le32(p + 48, op->error_code);
    p[52] = op->kind;
    p[53] = op->state;
    p[54] = op->total_known;
    lmux_put_le16(p + 56, (uint16_t)error_len);
    lmux_put_le16(p + 58, (uint16_t)local_len);
    lmux_put_le16(p + 60, (uint16_t)target_len);
    memcpy(p + 64, op->digest, sizeof(op->digest));
    memcpy(p + off, op->error, error_len); off += error_len;
    memcpy(p + off, op->local_path, local_len); off += local_len;
    memcpy(p + off, op->target_path, target_len); off += target_len;
    return hc2_queue_frame(h, LMUX_HC2_FILE_STATE, 0, request_id,
                           p, (uint32_t)off);
}

static int hc2_queue_file_started(struct v2_host *h)
{
    uint8_t p[32];
    struct v2_host_structured_file_operation *op =
        hc2_file_active_operation(h);
    lmux_hc2_put_u64(p, h->structured_file_op_id);
    p[8] = (uint8_t)h->structured_file_kind;
    memset(p + 9, 0, 7);
    lmux_put_le64(p + 16, h->structured_file_expected);
    lmux_put_le64(p + 24, op ? op->incarnation : 0);
    return op ? hc2_queue_to(h, op->origin, LMUX_HC2_FILE_STARTED, 0,
                             h->structured_file_req_id, p, 32) : -1;
}

static int hc2_queue_file_progress(struct v2_host *h)
{
    uint8_t p[16];
    struct v2_host_structured_file_operation *op = hc2_file_active_operation(h);
    lmux_hc2_put_u64(p, h->structured_file_op_id);
    lmux_put_le64(p + 8, h->structured_file_count);
    /* Progress is coalesced under backpressure; terminal replies are not. */
    struct v2_hc2_key dst = op ?
        hc2_destination(h, op->owner_session, op->origin) : (struct v2_hc2_key){0};
    if (!op || !hc2_can_queue_to(h, dst, sizeof(p)))
        return -1;
    return hc2_queue_to(h, dst, LMUX_HC2_FILE_PROGRESS, 0, 0, p, sizeof(p));
}

static int hc2_queue_file_done(struct v2_host *h)
{
    uint8_t p[48];
    struct v2_host_structured_file_operation *op = hc2_file_active_operation(h);
    lmux_hc2_put_u64(p, h->structured_file_op_id);
    lmux_put_le64(p + 8, h->structured_file_count);
    memcpy(p + 16, h->structured_file_digest, 32);
    return op ? hc2_queue_to(h, hc2_destination(h, op->owner_session, op->origin),
                             LMUX_HC2_FILE_DONE, 0, 0,
                             p, sizeof(p)) : -1;
}

static int hc2_queue_file_error_frame(struct v2_host *h, uint32_t code,
                                      const char *msg)
{
    uint8_t p[280];
    struct v2_host_structured_file_operation *op = hc2_file_active_operation(h);
    size_t n = msg ? strlen(msg) : 0;
    if (n > sizeof(p) - 14)
        n = sizeof(p) - 14;
    lmux_hc2_put_u64(p, h->structured_file_op_id);
    lmux_put_le32(p + 8, code);
    lmux_put_le16(p + 12, (uint16_t)n);
    if (n)
        memcpy(p + 14, msg, n);
    return op ? hc2_queue_to(h, hc2_destination(h, op->owner_session, op->origin),
                             LMUX_HC2_FILE_ERROR, 0, 0,
                             p, (uint32_t)(14 + n)) : -1;
}

static int hc2_file_queue_lxf(struct v2_host *h, uint8_t type,
                              const uint8_t *payload, uint32_t len)
{
    if (h->structured_file_out_len != h->structured_file_out_pos)
        return -1;
    h->structured_file_out_len = h->structured_file_out_pos = 0;
    return lxf_encode_record(type, 0, payload, len, h->structured_file_out,
                             sizeof(h->structured_file_out),
                             &h->structured_file_out_len);
}

static int hc2_file_flush_lxf(struct v2_app *a, struct v2_host *h)
{
    while (h->structured_file_out_pos < h->structured_file_out_len &&
           v2_runtime_stream_is_open(a, h->structured_file_stream) &&
           v2_runtime_stream_tx_len(a, h->structured_file_stream) < LMUX2_STREAM_TX_CAP) {
        size_t n = h->structured_file_out_len - h->structured_file_out_pos;
        size_t space = LMUX2_STREAM_TX_CAP -
            v2_runtime_stream_tx_len(a, h->structured_file_stream);
        size_t w;
        if (n > space)
            n = space;
        w = v2_runtime_stream_write(a, h->structured_file_stream,
                                    h->structured_file_out +
                                    h->structured_file_out_pos, n);
        if (w == 0)
            break;
        h->structured_file_out_pos += w;
    }
    if (h->structured_file_out_pos == h->structured_file_out_len) {
        h->structured_file_out_pos = h->structured_file_out_len = 0;
        return 1;
    }
    return 0;
}

static int hc2_file_read_lxf(struct v2_app *a, struct v2_host *h,
                             uint8_t *type, const uint8_t **payload,
                             uint32_t *len)
{
    for (;;) {
        size_t want, n;
        if (h->structured_file_need_len == 0 &&
            h->structured_file_in_len >= LXF_HEADER_LEN) {
            uint8_t flags;
            if (lxf_decode_header(h->structured_file_in, h->structured_file_in_len,
                                  type, &flags, len) < 0) {
                (void)flags;
                return -1;
            }
            h->structured_file_need_len = LXF_HEADER_LEN + *len;
        }
        if (h->structured_file_need_len &&
            h->structured_file_in_len >= h->structured_file_need_len) {
            uint8_t flags;
            if (lxf_decode_header(h->structured_file_in, h->structured_file_in_len,
                                  type, &flags, len) < 0) {
                (void)flags;
                return -1;
            }
            *payload = h->structured_file_in + LXF_HEADER_LEN;
            return 1;
        }
        want = h->structured_file_need_len ? h->structured_file_need_len : LXF_HEADER_LEN;
        if (h->structured_file_in_len >= want)
            return 0;
        if (v2_runtime_stream_state(a, h->structured_file_stream) == LMUX2_STREAM_TERMINAL ||
            v2_runtime_stream_state(a, h->structured_file_stream) == LMUX2_STREAM_RESET)
            return -1;
        n = v2_runtime_stream_read(a, h->structured_file_stream,
                                   h->structured_file_in + h->structured_file_in_len,
                                   want - h->structured_file_in_len);
        if (n == 0)
            return 0;
        h->structured_file_in_len += n;
    }
}

static void hc2_file_consume_lxf(struct v2_host *h)
{
    h->structured_file_in_len = 0;
    h->structured_file_need_len = 0;
}

static int hc2_full_write_fd(int fd, const uint8_t *p, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        return -1;
    }
    return 0;
}

static int hc2_queue_status(struct v2_host *h, const struct v2_host_status *st,
                            uint64_t request_id)
{
    uint8_t p[LMUX_HC2_MAX_PAYLOAD];
    size_t off = 0;
    int i, service_count = 0;

    if (hc2_append_string(p, sizeof(p), &off, LMUX_BUILD_VERSION) < 0 ||
        hc2_append_u8(p, sizeof(p), &off,
                      lmux_carrier_fd(st->carrier) >= 0 ? 1 : 0) < 0 ||
        hc2_append_u64(p, sizeof(p), &off, st->carrier->rx_bytes) < 0 ||
        hc2_append_u64(p, sizeof(p), &off, st->carrier->tx_bytes) < 0)
        return -1;
    if (st->outer) {
        if (hc2_append_u8(p, sizeof(p), &off, (uint8_t)st->outer->state) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, st->outer->local_conn_id) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, st->outer->peer_conn_id) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, st->outer->crc_errors) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, st->outer->seq_errors) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, st->outer->resync_drops) < 0)
            return -1;
    } else if (hc2_append_u8(p, sizeof(p), &off, 0) < 0 ||
               hc2_append_u64(p, sizeof(p), &off, 0) < 0 ||
               hc2_append_u64(p, sizeof(p), &off, 0) < 0 ||
               hc2_append_u64(p, sizeof(p), &off, 0) < 0 ||
               hc2_append_u64(p, sizeof(p), &off, 0) < 0 ||
               hc2_append_u64(p, sizeof(p), &off, 0) < 0) {
        return -1;
    }
    if (hc2_append_u8(p, sizeof(p), &off, (uint8_t)st->conn->state) < 0 ||
        hc2_append_u64(p, sizeof(p), &off, st->conn->local_conn_id) < 0 ||
        hc2_append_u64(p, sizeof(p), &off, st->conn->peer_conn_id) < 0 ||
        hc2_append_u64(p, sizeof(p), &off, st->connection_established_count) < 0 ||
        hc2_append_u8(p, sizeof(p), &off, h->factory_pty) < 0 ||
        hc2_append_u8(p, sizeof(p), &off, h->factory_unix) < 0 ||
        hc2_append_u8(p, sizeof(p), &off, h->factory_file) < 0 ||
        hc2_append_u8(p, sizeof(p), &off, h->factory_exec) < 0)
        return -1;
    for (i = 0; i < V2_MAX_DESIRED; i++)
        if (h->desired[i].used)
            service_count++;
    if (hc2_append_u32(p, sizeof(p), &off, (uint32_t)service_count) < 0)
        return -1;
    for (i = 0; i < V2_MAX_DESIRED; i++) {
        const struct v2_desired *d = &h->desired[i];
        if (!d->used)
            continue;
        if (hc2_append_string(p, sizeof(p), &off, d->name) < 0 ||
            hc2_append_string(p, sizeof(p), &off, hc2_service_type_name(d->type)) < 0 ||
            hc2_append_u8(p, sizeof(p), &off, d->service_id != 0) < 0 ||
            hc2_append_u64(p, sizeof(p), &off, d->service_id) < 0 ||
            hc2_append_u8(p, sizeof(p), &off, d->internal != 0) < 0)
            return -1;
    }
    return hc2_queue_frame(h, LMUX_HC2_STATUS_REPLY, 0, request_id,
                           p, (uint32_t)off);
}

static const char *hc2_lmux_state_name(enum lmux2_conn_state state)
{
    switch (state) {
    case LMUX2_CONN_WAIT_HELLO: return "WAIT_HELLO";
    case LMUX2_CONN_ESTABLISHED: return "ESTABLISHED";
    case LMUX2_CONN_ERROR: return "ERROR";
    }
    return "UNKNOWN";
}

static const char *hc2_connection_state(const struct v2_host_status *st)
{
    if (st->outer && st->outer->state == LMUX_LINK_ESTABLISHED &&
        st->conn->state == LMUX2_CONN_ESTABLISHED)
        return "ONLINE";
    if ((st->outer && st->outer->state != LMUX_LINK_DOWN) ||
        (st->carrier && lmux_carrier_fd(st->carrier) >= 0))
        return "CONNECTING";
    return "OFFLINE";
}

static const char *hc2_optional_status_value(const char *value)
{
    return value && strcmp(value, "-") != 0 ? value : "";
}

static const char *hc2_fd_ownership(const struct lmux_carrier *carrier)
{
    if (!carrier)
        return "closed";
    if (lmux_carrier_fd(carrier) >= 0)
        return carrier->owns_fd ? "owned" : "borrowed";
    if (lmux_carrier_listen_fd(carrier) >= 0)
        return "listener-owned";
    return "closed";
}

static const char *hc2_target_confirmation(const struct v2_host_status *st,
                                           unsigned id)
{
    if (!(st->carrier_admin_target_known_mask & (1u << id)))
        return "unknown";
    return (st->carrier_admin_target_released_mask & (1u << id)) ?
        "released" : "unreleased";
}

static const char *hc2_endpoint_effective_state(
    const struct v2_host_status *st, const struct lmux_carrier_endpoint *ep,
    unsigned id)
{
    enum lmux_carrier_endpoint_state state = lmux_carrier_endpoint_state(ep);
    if (ep->administratively_released)
        return "released";
    if (lmux_carrier_manager_is_active(st->carriers, ep) &&
        st->carrier_committed_but_down)
        return "committed-but-down";
    if (st->carrier_failure_hold_mask & (1u << id))
        return "protocol-failed";
    if (st->carrier_console_hold_mask & (1u << id))
        return "console-released";
    if (lmux_carrier_manager_is_active(st->carriers, ep) &&
        (state == LMUX_CARRIER_ENDPOINT_OPEN ||
         state == LMUX_CARRIER_ENDPOINT_LISTENING))
        return "active";
    if (state == LMUX_CARRIER_ENDPOINT_OPEN ||
        state == LMUX_CARRIER_ENDPOINT_LISTENING)
        return "standby";
    return lmux_carrier_endpoint_state_name(state);
}

static const char *hc2_control_op_name(enum v2_host_structured_control_kind kind)
{
    switch (kind) {
    case V2_HC2_CTL_NONE: return "idle";
    case V2_HC2_CTL_INFO: return "info";
    case V2_HC2_CTL_START: return "start";
    case V2_HC2_CTL_ATTACH: return "attach";
    case V2_HC2_CTL_STATUS: return "status";
    case V2_HC2_CTL_SIGNAL: return "signal";
    case V2_HC2_CTL_RELEASE: return "release";
    }
    return "unknown";
}

static const char *hc2_current_failure(const struct v2_host_status *st,
                                       int active_id)
{
    if (st->carrier_committed_but_down)
        return "carrier committed but down";
    if (active_id >= 0 &&
        (st->carrier_failure_hold_mask & (1u << (unsigned)active_id)))
        return "carrier protocol failed";
    if (!st->outer)
        return "OUTER disabled";
    if (st->outer->state != LMUX_LINK_ESTABLISHED)
        return "OUTER not established";
    if (st->conn->state != LMUX2_CONN_ESTABLISHED)
        return "LMUX not established";
    return "";
}

static int hc2_queue_status_detail(struct v2_host *h,
                                   const struct v2_host_status *st,
                                   uint64_t request_id)
{
    uint8_t p[LMUX_HC2_MAX_PAYLOAD];
    const struct lmux_carrier_endpoint *active = st->carriers ?
        lmux_carrier_manager_active_endpoint_const(st->carriers) : NULL;
    int active_id = st->carriers ? st->carriers->active_index : -1;
    size_t off = 0;
    unsigned i;
    uint8_t endpoint_count = 0;
    uint32_t services_ready = 0, services_desired = 0;

#define APPEND(x) do { if ((x) < 0) return -1; } while (0)
    APPEND(hc2_append_u16(p, sizeof(p), &off, 1));
    APPEND(hc2_append_string(p, sizeof(p), &off, active ? active->name : ""));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             active ? lmux_carrier_type_name(active) : "none"));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             active ? lmux_carrier_mode_name(active->mode) : "unknown"));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             active && active->carrier.path ? active->carrier.path : ""));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             active ? lmux_carrier_endpoint_state_name(
                                 lmux_carrier_endpoint_state(active)) : "down"));
    APPEND(hc2_append_u8(p, sizeof(p), &off,
                         active && lmux_carrier_fd(&active->carrier) >= 0));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_fd_ownership(active ? &active->carrier : NULL)));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          st->carriers ? st->carriers->generation : 0));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             st->carrier_switch_phase ? st->carrier_switch_phase : "idle"));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_optional_status_value(st->carrier_switch_name)));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             st->carrier_admin_phase ? st->carrier_admin_phase : "idle"));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_optional_status_value(st->carrier_admin_name)));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_optional_status_value(st->carrier_admin_action)));
    APPEND(hc2_append_u8(p, sizeof(p), &off, st->carrier_committed_but_down));
    APPEND(hc2_append_u8(p, sizeof(p), &off,
                         active_id >= 0 &&
                         (st->carrier_failure_hold_mask & (1u << (unsigned)active_id))));
    APPEND(hc2_append_u8(p, sizeof(p), &off,
                         active_id >= 0 &&
                         (st->carrier_console_hold_mask & (1u << (unsigned)active_id))));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_current_failure(st, active_id)));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_optional_status_value(st->carrier_last_error)));

    if (st->carriers)
        for (i = 0; i < LMUX_CARRIER_MAX_ENDPOINTS; i++)
            if (lmux_carrier_manager_at_const(st->carriers, i))
                endpoint_count++;
    APPEND(hc2_append_u8(p, sizeof(p), &off, endpoint_count));
    if (st->carriers) {
        for (i = 0; i < LMUX_CARRIER_MAX_ENDPOINTS; i++) {
            const struct lmux_carrier_endpoint *ep =
                lmux_carrier_manager_at_const(st->carriers, i);
            int is_active, committed, protocol_failed, console_released;
            if (!ep)
                continue;
            is_active = lmux_carrier_manager_is_active(st->carriers, ep);
            committed = is_active && st->carrier_committed_but_down;
            protocol_failed = (st->carrier_failure_hold_mask & (1u << i)) != 0;
            console_released = (st->carrier_console_hold_mask & (1u << i)) != 0;
            APPEND(hc2_append_string(p, sizeof(p), &off, ep->name));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     lmux_carrier_type_name(ep)));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     lmux_carrier_mode_name(ep->mode)));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     lmux_carrier_mode_name(ep->mode)));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     is_active ? "active" : "standby"));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     lmux_carrier_endpoint_state_name(
                                         lmux_carrier_endpoint_state(ep))));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     hc2_endpoint_effective_state(st, ep, i)));
            APPEND(hc2_append_u8(p, sizeof(p), &off,
                                 ep->administratively_released));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     hc2_target_confirmation(st, i)));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     ep->carrier.path ? ep->carrier.path : ""));
            APPEND(hc2_append_u8(p, sizeof(p), &off,
                                 lmux_carrier_fd(&ep->carrier) >= 0));
            APPEND(hc2_append_string(p, sizeof(p), &off,
                                     hc2_fd_ownership(&ep->carrier)));
            APPEND(hc2_append_u8(p, sizeof(p), &off, committed));
            APPEND(hc2_append_u8(p, sizeof(p), &off, protocol_failed));
            APPEND(hc2_append_u8(p, sizeof(p), &off, console_released));
            APPEND(hc2_append_u32(p, sizeof(p), &off,
                                  (uint32_t)ep->carrier.last_errno));
        }
    }

    for (i = 0; i < V2_MAX_DESIRED; i++) {
        if (!h->desired[i].used)
            continue;
        services_desired++;
        if (h->desired[i].service_id)
            services_ready++;
    }
    APPEND(hc2_append_string(p, sizeof(p), &off, hc2_connection_state(st)));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             st->outer ? lmux_link_state_name(st->outer->state) : "DISABLED"));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_lmux_state_name(st->conn->state)));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          st->outer ? st->outer->local_conn_id : 0));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          st->outer ? st->outer->peer_conn_id : 0));
    APPEND(hc2_append_u64(p, sizeof(p), &off, st->conn->local_conn_id));
    APPEND(hc2_append_u64(p, sizeof(p), &off, st->conn->peer_conn_id));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             hc2_current_failure(st, active_id)));
    APPEND(hc2_append_u32(p, sizeof(p), &off, services_ready));
    APPEND(hc2_append_u32(p, sizeof(p), &off, services_desired));

    APPEND(hc2_append_string(p, sizeof(p), &off,
                             h->exec_active ?
                             hc2_control_op_name(h->structured_control_op.kind) : "idle"));
    APPEND(hc2_append_u32(p, sizeof(p), &off,
                          (uint32_t)h->structured_control_queue_len));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          h->exec_retiring_control_stream));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          h->structured_control_completions));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          h->structured_control_transactions));
    APPEND(hc2_append_u64(p, sizeof(p), &off,
                          h->structured_control_autopolls));
    APPEND(hc2_append_string(p, sizeof(p), &off,
                             h->structured_control_queue_len >=
                             V2_HOST_STRUCTURED_CTL_QUEUE_MAX ?
                             "control queue full" : ""));

    APPEND(hc2_append_u8(p, sizeof(p), &off, st->dirty != NULL));
    if (st->dirty) {
        APPEND(hc2_append_u8(p, sizeof(p), &off,
                             lmux_dirty_failed(st->dirty)));
        APPEND(hc2_append_string(p, sizeof(p), &off,
                                 lmux_dirty_fail_reason_name(st->dirty->fail_reason)));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.invalid_records));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.foreign_bytes));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.packet_crc_failures));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.retransmitted_fragments));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.retry_failures));
        APPEND(hc2_append_u64(p, sizeof(p), &off,
                              st->dirty->stats.deadline_failures));
    }
#undef APPEND
    return hc2_queue_frame(h, LMUX_HC2_STATUS_DETAIL_REPLY, 0, request_id,
                           p, (uint32_t)off);
}

static int hc2_queue_exec_record(struct v2_host *h, uint8_t type, uint8_t status,
                                 uint64_t exec_id, const uint8_t *payload,
                                 uint16_t len)
{
    if (12u + len > sizeof(h->exec_ctl_out) ||
        h->exec_ctl_out_len != h->exec_ctl_out_pos)
        return -1;
    h->exec_ctl_out[0] = type;
    h->exec_ctl_out[1] = status;
    lmux_put_le16(h->exec_ctl_out + 2, len);
    lmux_hc2_put_u64(h->exec_ctl_out + 4, exec_id);
    if (len)
        memcpy(h->exec_ctl_out + 12, payload, len);
    h->exec_ctl_out_len = 12u + len;
    h->exec_ctl_out_pos = 0;
    return 0;
}

static struct v2_host_service *hc2_exec_service(struct v2_host *h)
{
    struct v2_host_service *s = v2_host_service_find_name(h->services, "__exec");
    if (!s)
        s = v2_host_service_find_name(h->services, "exec");
    if (!s || s->type != V2_SERVICE_EXEC || !s->id)
        return NULL;
    return s;
}

static void hc2_begin_control_op(struct v2_host *h,
                                 enum v2_host_structured_control_kind kind,
                                 uint64_t request_id,
                                 struct v2_host_structured_exec *e,
                                 int phase)
{
    h->structured_control_transactions++;
    h->exec_active = 1;
    h->exec_structured = 1;
    h->exec_phase = phase;
    h->exec_close_stdin_after_drain = 0;
    h->exec_next_status_ms = 0;
    h->structured_control_op.kind = kind;
    h->structured_control_op.internal = 0;
    h->structured_control_op.origin = h->hc2_dispatch.serial ?
        h->hc2_dispatch : (e ? hc2_destination(h, e->owner_session, e->origin) :
                               h->hc2_controller);
    h->structured_control_op.request_id = request_id;
    h->structured_control_op.ref = e ? e->ref : 0;
    h->structured_control_op.authority =
        h->hc2_dispatch.serial && (kind == V2_HC2_CTL_START ||
        kind == V2_HC2_CTL_SIGNAL || kind == V2_HC2_CTL_RELEASE) ?
        h->hc2_admission : (struct v2_hc2_authority){0};
    h->structured_control_op.dispatched = 0;
    h->structured_control_op.ambiguous = 0;
}

static int hc2_request_exec_info(struct v2_app *a, struct v2_host *h)
{
    if (h->structured_exec_info_pending || h->exec_active ||
        h->exec_retiring_control_stream ||
        !v2_runtime_lmux_established(a) || !hc2_exec_service(h))
        return 0;
    h->exec_active = 1;
    h->exec_structured = 1;
    h->exec_phase = HC2_EXEC_MODE_INFO_ONCE;
    h->exec_next_status_ms = 0;
    h->structured_control_op.kind = V2_HC2_CTL_INFO;
    h->structured_control_op.origin = h->hc2_controller;
    h->structured_control_op.request_id = 0;
    h->structured_control_op.ref = 0;
    h->structured_exec_info_pending = 1;
    h->structured_control_transactions++;
    if (hc2_queue_exec_record(h, V2_EXEC_REC_INFO, 0, 0, NULL, 0) < 0) {
        h->exec_active = 0;
        h->exec_structured = 0;
        h->exec_phase = 0;
        memset(&h->structured_control_op, 0, sizeof(h->structured_control_op));
        h->structured_exec_info_pending = 0;
        return -1;
    }
    return 0;
}

static void hc2_handle_exec_start(struct v2_app *a, struct v2_host *h,
                                  const struct hc2_frame *input)
{
    struct hc2_frame decoded = *input;
    const struct hc2_frame *fr = &decoded;
    uint8_t exec_class = input->type == LMUX_HC2_FOREGROUND_START ?
        LMUX_HC2_EXEC_ORDINARY : LMUX_HC2_EXEC_UNCLASSIFIED;
    uint8_t token[16] = {0};
    if (fr->type == LMUX_HC2_EXEC_START_CLASSIFIED) {
        if (fr->payload_len < 24 || lmux_get_le16(fr->payload) != 1 ||
            (fr->payload[2] != LMUX_HC2_EXEC_ORDINARY &&
             fr->payload[2] != LMUX_HC2_EXEC_DEBUG) ||
            fr->payload[3] || lmux_get_le32(fr->payload + 4)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad classified start");
            return;
        }
        exec_class = fr->payload[2];
        memcpy(token, fr->payload + 8, 16);
        int nonzero = 0;
        for (unsigned n = 0; n < 16; n++) nonzero |= token[n];
        if ((exec_class == LMUX_HC2_EXEC_DEBUG) != !!nonzero) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad debug token");
            return;
        }
        if (exec_class == LMUX_HC2_EXEC_DEBUG)
            for (unsigned n = 0; n < V2_HOST_RECOVERY_RECORDS; n++) {
                const struct v2_host_recovery_record *r = &h->recovery_records[n];
                if (r->ref && r->owner == hc2_request_session(h) &&
                    r->exec_class == LMUX_HC2_EXEC_DEBUG &&
                    !memcmp(r->debug_token, token, 16)) {
                    hc2_queue_error(h, fr->request_id, LMUX_HC2_E_FENCED,
                                    "debug START token permanently retired");
                    return;
                }
            }
        if (exec_class == LMUX_HC2_EXEC_DEBUG)
            for (unsigned n = 0; n < V2_HOST_STRUCTURED_MAX_EXECS; n++) {
                struct v2_host_structured_exec *old = &h->structured_execs[n];
                if (old->used && old->owner_session == hc2_request_session(h) &&
                    old->exec_class == LMUX_HC2_EXEC_DEBUG &&
                    !memcmp(old->debug_token, token, 16)) {
                    hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT,
                                    "debug START token already admitted; query status, never replay START");
                    return;
                }
            }
        decoded.payload += 24;
        decoded.payload_len -= 24;
    }
    struct v2_host_structured_exec *e;
    uint8_t payload[V2_EXEC_CTL_BUF_MAX - 12];
    const uint8_t *cwd, *arg;
    uint16_t cwd_len, arg_len, argc, i;
    size_t off = 0, out = 0, argc_pos;
    if (h->exec_active || h->boot_pending || h->boot_upload_active || h->deploy_active) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "busy");
        return;
    }
    if (hc2_exec_live_count(h) >= V2_HOST_STRUCTURED_MAX_EXECS) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "exec capacity");
        return;
    }
    if (hc2_get_string(fr->payload, fr->payload_len, &off, &cwd, &cwd_len) < 0 ||
        off + 2 > fr->payload_len) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad start");
        return;
    }
    argc = lmux_get_le16(fr->payload + off);
    off += 2;
    if (!argc || argc > LMUX_HC2_MAX_ARGC) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad argv");
        return;
    }
    lmux_put_le16(payload + out, cwd_len);
    out += 2;
    if (out + 2 + argc * 2 > sizeof(payload)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "too large");
        return;
    }
    payload[out++] = (uint8_t)argc;
    payload[out++] = 0;
    argc_pos = out;
    out += argc * 2;
    if (out + cwd_len > sizeof(payload)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "too large");
        return;
    }
    if (cwd_len) {
        memcpy(payload + out, cwd, cwd_len);
        out += cwd_len;
    }
    for (i = 0; i < argc; i++) {
        if (hc2_get_string(fr->payload, fr->payload_len, &off, &arg, &arg_len) < 0 ||
            arg_len == 0 || out + arg_len > sizeof(payload)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad argv");
            return;
        }
        lmux_put_le16(payload + argc_pos + i * 2, arg_len);
        memcpy(payload + out, arg, arg_len);
        out += arg_len;
    }
    if (off != fr->payload_len) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "trailing bytes");
        return;
    }
    if (!v2_runtime_lmux_established(a) || !hc2_exec_service(h) ||
        !h->structured_known_exec_incarnation) {
        if (!h->structured_known_exec_incarnation)
            (void)hc2_request_exec_info(a, h);
        if (v2_host_ensure_private_exec(a, h) < 0)
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_SERVICE_UNAVAILABLE, "exec unavailable");
        else
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_CONNECTED, "not connected");
        return;
    }
    e = hc2_exec_alloc(a, h);
    if (!e) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "exec refs");
        return;
    }
    e->active = 1;
    e->origin = h->hc2_dispatch;
    e->owner_session = hc2_request_session(h);
    e->authority = h->hc2_admission;
    e->foreground = input->type == LMUX_HC2_FOREGROUND_START;
    e->exec_class = exec_class;
    e->noncritical = exec_class == LMUX_HC2_EXEC_ORDINARY;
    if (exec_class == LMUX_HC2_EXEC_DEBUG) {
        unsigned slot;
        for (slot = 0; slot < V2_HOST_HC2_SESSIONS; slot++)
            if (!h->operator.pins[slot].session) break;
        if (slot == V2_HOST_HC2_SESSIONS) {
            hc2_exec_free(NULL, e);
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "debug pin capacity");
            return;
        }
        memcpy(e->debug_token, token, 16);
        e->debug_state = LMUX_HC2_DEBUG_STARTING;
        h->operator.pins[slot] = (struct v2_hc2_operator_pin){
            e->owner_session, e->ref, e->authority.generation, 0, e->ref
        };
    }
    e->incarnation = h->structured_known_exec_incarnation;
    e->req_id = fr->request_id;
    e->next_status_ms = v2_now_ms() + V2_HOST_STRUCTURED_EXEC_POLL_MS;
    hc2_begin_control_op(h, V2_HC2_CTL_START, fr->request_id, e, 1);
    if (hc2_queue_exec_record(h, V2_EXEC_REC_START, 0, 0,
                              payload, (uint16_t)out) < 0) {
        h->exec_active = h->exec_structured = 0;
        memset(&h->structured_control_op, 0, sizeof(h->structured_control_op));
        hc2_debug_abort(h, e);
        hc2_exec_free(NULL, e);
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "exec queue");
    }
}

static void hc2_debug_request(struct v2_host *h, const struct hc2_frame *fr)
{
    uint32_t expected = fr->type == LMUX_HC2_DEBUG_QUARANTINE ? 28 : 16;
    if (!hc2_request_session(h) || fr->payload_len != expected) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad debug request");
        return;
    }
    struct v2_host_structured_exec *e = NULL;
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used &&
            h->structured_execs[i].exec_class == LMUX_HC2_EXEC_DEBUG &&
            h->structured_execs[i].owner_session == hc2_request_session(h) &&
            !memcmp(h->structured_execs[i].debug_token, fr->payload, 16)) {
            e = &h->structured_execs[i];
            break;
        }
    if (!e) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "debug resource not found");
        return;
    }
    if (fr->type == LMUX_HC2_DEBUG_QUARANTINE) {
        uint32_t reason = lmux_get_le32(fr->payload + 24);
        if (lmux_get_le64(fr->payload + 16) != e->authority.generation ||
            !reason || (reason & ~31u)) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_FENCED, "debug resource generation/reason");
            return;
        }
        v2_host_debug_quarantine(e, reason);
    }
    if (fr->type == LMUX_HC2_DEBUG_CLEANUP) {
        if (fr->authority.generation != e->authority.generation ||
            e->debug_state == LMUX_HC2_DEBUG_QUARANTINED) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_FENCED, "debug quarantined; recovery required");
            return;
        }
        if (e->debug_state != LMUX_HC2_DEBUG_RESOLVED)
            e->debug_state = LMUX_HC2_DEBUG_CLEANUP_PENDING;
    }
    v2_host_debug_step(h);
    uint8_t p[64] = {0};
    lmux_put_le16(p, 1);
    p[2] = e->debug_state;
    p[3] = e->exec_class;
    lmux_put_le32(p + 4, e->debug_reason);
    lmux_put_le64(p + 8, e->authority.generation);
    lmux_put_le64(p + 16, e->ref);
    lmux_put_le64(p + 24, e->exec_id);
    lmux_put_le64(p + 32, e->incarnation);
    memcpy(p + 40, e->debug_token, 16);
    lmux_put_le32(p + 56, e->process_terminal ? 1u : 0u);
    lmux_put_le32(p + 60, v2_host_operator_valid(h, e->authority) ? 1u : 0u);
    (void)hc2_queue_frame(h, LMUX_HC2_DEBUG_STATE, 0, fr->request_id, p, sizeof(p));
}

static void hc2_handle_exec_attach(struct v2_app *a, struct v2_host *h,
                                   const struct hc2_frame *fr)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    if (fr->payload_len < 8) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad attach");
        return;
    }
    ref = lmux_hc2_get_u64(fr->payload);
    e = hc2_exec_by_ref(h, ref);
    if (!e || !hc2_owned(h, e->owner_session, e->origin) ||
        !e->active || e->lost || !e->exec_id ||
        !h->structured_known_exec_incarnation ||
        e->incarnation != h->structured_known_exec_incarnation) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    if (h->exec_active) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "attachment busy");
        return;
    }
    if (!v2_runtime_lmux_established(a) || !hc2_exec_service(h) ||
        !h->structured_known_exec_incarnation) {
        if (!h->structured_known_exec_incarnation)
            (void)hc2_request_exec_info(a, h);
        if (v2_host_ensure_private_exec(a, h) < 0)
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_SERVICE_UNAVAILABLE, "exec unavailable");
        else
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_CONNECTED, "not connected");
        return;
    }
    if (h->exec_ctl_out_len != h->exec_ctl_out_pos ||
        hc2_queue_exec_record(h, V2_EXEC_REC_STATUS, 0, e->exec_id,
                              NULL, 0) < 0) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "exec control queue");
        return;
    }
    hc2_begin_control_op(h, V2_HC2_CTL_ATTACH, fr->request_id, e, 4);
    h->exec_id = e->exec_id;
    h->exec_status_pending = 1;
}

static int hc2_ref_ok(struct v2_host *h, const struct hc2_frame *fr,
                      uint64_t *ref_out)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    if (fr->payload_len < 8)
        return 0;
    ref = lmux_hc2_get_u64(fr->payload);
    e = hc2_exec_by_ref(h, ref);
    if (e && e->exec_class == LMUX_HC2_EXEC_DEBUG && hc2_mutation(fr->type) &&
        (e->debug_state == LMUX_HC2_DEBUG_QUARANTINED ||
         e->authority.generation != fr->authority.generation))
        return 0;
    if (!e || !hc2_owned(h, e->owner_session, e->origin) ||
        !e->active || e->lost || !h->structured_known_exec_incarnation ||
        e->incarnation != h->structured_known_exec_incarnation)
        return 0;
    *ref_out = ref;
    return 1;
}

static void hc2_handle_exec_signal(struct v2_host *h, const struct hc2_frame *fr)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    uint8_t sig, remote_sig;
    if (!hc2_ref_ok(h, fr, &ref) || fr->payload_len < 9) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    (void)ref;
    e = hc2_exec_by_ref(h, ref);
    sig = fr->payload[8];
    switch (sig) {
    case LMUX_HC2_SIG_INT: remote_sig = V2_EXEC_SIG_INT; break;
    case LMUX_HC2_SIG_TERM: remote_sig = V2_EXEC_SIG_TERM; break;
    case LMUX_HC2_SIG_KILL: remote_sig = V2_EXEC_SIG_KILL; break;
    case LMUX_HC2_SIG_HUP: remote_sig = V2_EXEC_SIG_HUP; break;
    default:
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad signal");
        return;
    }
    if (!e || !e->exec_id || h->exec_active) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "exec control busy");
        return;
    }
    if (h->exec_ctl_out_len != h->exec_ctl_out_pos ||
        hc2_queue_exec_record(h, V2_EXEC_REC_SIGNAL, 0,
                              e->exec_id, &remote_sig, 1) < 0) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "exec control queue");
        return;
    }
    hc2_begin_control_op(h, V2_HC2_CTL_SIGNAL, fr->request_id, e, 5);
    /* SIGNAL acknowledges admission immediately, then has a correlated target
     * result. Keep the remaining reservation and ID through both replies.
     * Both bounded response shapes together are much smaller than one 4120-
     * byte reservation; validation errors above still consume just one reply. */
    struct v2_hc2_client *c = hc2_client(h, h->hc2_dispatch);
    for (unsigned i = 0; c && i < V2_HOST_HC2_REPLY_SLOTS; i++)
        if (c->replies[i] == fr->request_id)
            c->reply_more[i] = 1;
    h->exec_id = e->exec_id;
    h->exec_status_pending = 1;
    hc2_queue_error(h, fr->request_id, LMUX_HC2_OK, "ok");
}

static void hc2_handle_exec_stdin(struct v2_host *h, const struct hc2_frame *fr)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    size_t data_len;
    if (!hc2_ref_ok(h, fr, &ref) || fr->payload_len < 8) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    e = hc2_exec_by_ref(h, ref);
    if (!e || !e->exec_id) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    data_len = fr->payload_len - 8;
    if (e->process_terminal) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_IO, "stdin process terminated");
        return;
    }
    if (data_len > sizeof(e->stdin_buf) - e->stdin_len) {
        e->stdin_backpressure = 1;
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "stdin backpressure");
        return;
    }
    if (e->stdin_close_requested) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_IO, "stdin closed");
        return;
    }
    memcpy(e->stdin_buf + e->stdin_len, fr->payload + 8, data_len);
    e->stdin_len += data_len;
    e->stdin_authority = h->hc2_admission;
    e->stdin_fenced = 0;
    e->stdin_error = 0;
    hc2_queue_error(h, fr->request_id, LMUX_HC2_OK, "ok");
}

static void hc2_handle_exec_close_stdin(struct v2_host *h, const struct hc2_frame *fr)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    if (!hc2_ref_ok(h, fr, &ref)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    e = hc2_exec_by_ref(h, ref);
    if (!e || !e->exec_id) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    if (e->process_terminal) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_OK, "stdin already terminal");
        return;
    }
    e->stdin_close_requested = 1;
    e->stdin_authority = h->hc2_admission;
    hc2_queue_error(h, fr->request_id, LMUX_HC2_OK, "ok");
}

static void hc2_handle_exec_status_or_release(struct v2_host *h,
                                              const struct hc2_frame *fr,
                                              int release)
{
    struct v2_host_structured_exec *e;
    uint64_t ref;
    if (!hc2_ref_ok(h, fr, &ref)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    e = hc2_exec_by_ref(h, ref);
    if (release && e && e->exec_class == LMUX_HC2_EXEC_DEBUG &&
        e->debug_state != LMUX_HC2_DEBUG_RESOLVED) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "debug EXEC unresolved; RELEASE is not terminal evidence");
        return;
    }
    if (!e || !e->exec_id) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND, "bad exec ref");
        return;
    }
    if (!release && e->done && (e->final_queued || e->owner_session)) {
        if (!e->final_queued) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY,
                            "terminal output drain pending");
            return;
        }
        (void)hc2_queue_exec_state_for_ref(h, LMUX_HC2_EXEC_STATE,
                                           fr->request_id, e->ref,
                                           e->exec_id, e->final_state,
                                           e->final_fail, e->final_errno,
                                           e->final_exit_code,
                                           e->final_term_signal,
                                           e->final_payload,
                                           e->final_payload_len);
        return;
    }
    if (h->exec_active) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, "exec control busy");
        return;
    }
    if (h->exec_ctl_out_len != h->exec_ctl_out_pos ||
        hc2_queue_exec_record(h, release ? V2_EXEC_REC_RELEASE : V2_EXEC_REC_STATUS,
                              0, e->exec_id, NULL, 0) < 0) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "exec control queue");
        return;
    }
    hc2_begin_control_op(h, release ? V2_HC2_CTL_RELEASE : V2_HC2_CTL_STATUS,
                         fr->request_id, e, release ? 6 : 4);
    h->exec_id = e->exec_id;
    h->exec_status_pending = 1;
}

static struct v2_host_service *hc2_file_service(struct v2_host *h)
{
    int i;
    struct v2_host_service *s = v2_host_service_find_name(h->services, "files");
    if (s && s->type == V2_SERVICE_FILE && s->id)
        return s;
    for (i = 0; i < V2_MAX_SERVICES; i++)
        if (h->services[i].used && h->services[i].type == V2_SERVICE_FILE &&
            h->services[i].id)
            return &h->services[i];
    return NULL;
}

static int hc2_file_open_stream(struct v2_app *a, struct v2_host *h,
                                struct v2_host_service *s)
{
    uint64_t stream_id = 0;
    if (s->active_stream_id || v2_host_service_has_active_binding(s) ||
        s->pending_fd >= 0)
        return -1;
    if (v2_runtime_open_stream_token(a, s->id, 0, &stream_id) < 0)
        return -1;
    s->active_stream_id = stream_id;
    s->last_stream_id = stream_id;
    h->structured_file_stream = stream_id;
    v2_runtime_count_stream_open(a);
    return 0;
}

static int hc2_file_begin_operation(struct v2_app *a, struct v2_host *h,
                                    const char *request_namespace,
                                    const char *request_token)
{
    struct v2_host_structured_file_operation *op =
        hc2_file_operation_alloc(h);
    if (!op) {
        errno = ENOSPC;
        return -1;
    }
    h->structured_file_op_id = h->structured_next_file_op_id++;
    if (!h->structured_next_file_op_id)
        h->structured_next_file_op_id = 1;
    op->op_id = h->structured_file_op_id;
    op->origin = h->hc2_dispatch;
    op->owner_session = hc2_request_session(h);
    op->authority = h->hc2_admission;
    op->kind = (uint8_t)h->structured_file_kind;
    op->state = LMUX_HC2_FILE_RUNNING;
    op->bytes = h->structured_file_count;
    op->total = h->structured_file_expected;
    op->total_known = h->structured_file_kind == HC2_FILE_KIND_PUT;
    strcpy(op->local_path, h->structured_file_local_path);
    strcpy(op->target_path, h->structured_file_target_path);
    if (request_namespace)
        strcpy(op->request_namespace, request_namespace);
    if (request_token)
        strcpy(op->request_token, request_token);
    v2_runtime_lmux_marker(a, &op->local_conn, &op->peer_conn,
                           &op->incarnation);
    return 0;
}

static int hc2_file_prepare_put(struct v2_app *a, struct v2_host *h,
                                const char *local, const char *target,
                                uint64_t req_id,
                                const char *request_namespace,
                                const char *request_token)
{
    struct v2_host_service *s;
    struct stat st;
    uint8_t p[16 + LXF_PATH_MAX];
    size_t path_len;
    int fd;
    if (!hc2_abs_path_ok(local) || !hc2_abs_path_ok(target)) {
        errno = EINVAL;
        return -1;
    }
    /* Reject non-regular sources without first blocking on FIFO open.
     * O_NONBLOCK has no effect on regular-file data I/O. */
    fd = open(local, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    s = hc2_file_service(h);
    if (!v2_runtime_lmux_established(a) || !s) {
        close(fd);
        errno = ENOTCONN;
        return -1;
    }
    if (hc2_file_open_stream(a, h, s) < 0) {
        close(fd);
        errno = EBUSY;
        return -1;
    }
    path_len = strlen(target) + 1;
    lmux_put_le32(p, (uint32_t)(st.st_mode & 0777));
    lmux_put_le64(p + 4, (uint64_t)st.st_size);
    lmux_put_le32(p + 12, LXF_F_SIZE_KNOWN);
    memcpy(p + 16, target, path_len);
    if (hc2_file_queue_lxf(h, LXF_T_PUT_REQUEST, p, (uint32_t)(16 + path_len)) < 0) {
        close(fd);
        return -1;
    }
    h->structured_file_fd = fd;
    h->structured_file_active = 1;
    h->structured_file_kind = HC2_FILE_KIND_PUT;
    h->structured_file_phase = HC2_FILE_PUT_WAIT_OK;
    h->structured_file_req_id = req_id;
    h->structured_file_expected = (uint64_t)st.st_size;
    h->structured_file_count = 0;
    h->structured_file_last_progress = 0;
    h->structured_file_mode = (uint32_t)(st.st_mode & 0777);
    strcpy(h->structured_file_local_path, local);
    strcpy(h->structured_file_target_path, target);
    sha256_init(&h->structured_file_sha);
    if (hc2_file_begin_operation(a, h, request_namespace, request_token) < 0)
        return -1;
    return 0;
}

static int hc2_file_prepare_get(struct v2_app *a, struct v2_host *h,
                                const char *target, const char *local,
                                uint64_t req_id,
                                const char *request_namespace,
                                const char *request_token)
{
    struct v2_host_service *s;
    struct v2_hc2_client *c = hc2_client(h, h->hc2_dispatch);
    struct v2_host_structured_file_operation *op;
    struct stat st;
    int destination_exists;
    size_t path_len;
    if (!c) {
        errno = EACCES;
        return -1;
    }
    if (!hc2_abs_path_ok(target) || !hc2_abs_path_ok(local)) {
        errno = EINVAL;
        return -1;
    }
    destination_exists = lstat(local, &st) == 0;
    if (!destination_exists && errno != ENOENT)
        return -1;
    if (destination_exists && !S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (hc2_make_tmp_for_final(local, h->structured_file_tmp_path,
                               sizeof(h->structured_file_tmp_path)) < 0) {
        errno = EINVAL;
        return -1;
    }
    s = hc2_file_service(h);
    if (!v2_runtime_lmux_established(a) || !s) {
        errno = ENOTCONN;
        return -1;
    }
    if (hc2_file_open_stream(a, h, s) < 0) {
        errno = EBUSY;
        return -1;
    }
    path_len = strlen(target) + 1;
    if (hc2_file_queue_lxf(h, LXF_T_GET_REQUEST, (const uint8_t *)target,
                           (uint32_t)path_len) < 0)
        return -1;
    h->structured_file_active = 1;
    h->structured_file_kind = HC2_FILE_KIND_GET;
    h->structured_file_phase = HC2_FILE_GET_WAIT_OK;
    h->structured_file_req_id = req_id;
    h->structured_file_expected = 0;
    h->structured_file_count = 0;
    h->structured_file_last_progress = 0;
    strcpy(h->structured_file_local_path, local);
    strcpy(h->structured_file_target_path, target);
    sha256_init(&h->structured_file_sha);
    if (hc2_file_begin_operation(a, h, request_namespace, request_token) < 0)
        return -1;
    op = hc2_file_active_operation(h);
    op->initiating_uid = (uid_t)c->peer_uid;
    op->initiating_gid = (gid_t)c->peer_gid;
    op->destination_exists = destination_exists;
    if (destination_exists)
        op->destination_stat = st;
    /* Replacement preserves the old destination's ownership, not the
     * daemon's or a different caller's. New files belong to the initiator. */
    op->result_uid = destination_exists ? st.st_uid : op->initiating_uid;
    op->result_gid = destination_exists ? st.st_gid : op->initiating_gid;
    return 0;
}

static void hc2_handle_file_start(struct v2_app *a, struct v2_host *h,
                                  const struct hc2_frame *fr, int is_put,
                                  int idempotent)
{
    const uint8_t *a0, *a1, *ns = NULL, *token = NULL;
    uint16_t a0_len, a1_len, ns_len = 0, token_len = 0;
    char p0[LXF_PATH_MAX], p1[LXF_PATH_MAX];
    char request_namespace[V2_HOST_STRUCTURED_FILE_NAMESPACE_MAX] = {0};
    char request_token[V2_HOST_STRUCTURED_FILE_TOKEN_MAX] = {0};
    struct v2_host_structured_file_operation *existing = NULL;
    const char *local_path, *target_path;
    size_t off = 0;
    int rc;
    if ((idempotent &&
         (hc2_get_string(fr->payload, fr->payload_len, &off, &ns, &ns_len) < 0 ||
          hc2_get_string(fr->payload, fr->payload_len, &off, &token,
                         &token_len) < 0)) ||
        hc2_get_string(fr->payload, fr->payload_len, &off, &a0, &a0_len) < 0 ||
        hc2_get_string(fr->payload, fr->payload_len, &off, &a1, &a1_len) < 0 ||
        off != fr->payload_len || a0_len == 0 || a1_len == 0 ||
        a0_len >= sizeof(p0) || a1_len >= sizeof(p1) ||
        (idempotent &&
         (ns_len == 0 || token_len == 0 ||
          ns_len >= sizeof(request_namespace) ||
          token_len >= sizeof(request_token)))) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad file request");
        return;
    }
    memcpy(p0, a0, a0_len); p0[a0_len] = 0;
    memcpy(p1, a1, a1_len); p1[a1_len] = 0;
    local_path = is_put ? p0 : p1;
    target_path = is_put ? p1 : p0;
    if (idempotent) {
        memcpy(request_namespace, ns, ns_len);
        memcpy(request_token, token, token_len);
        existing = hc2_file_operation_find_token(h, request_namespace,
                                                 request_token);
        if (existing) {
            if (!hc2_owned(h, existing->owner_session, existing->origin)) {
                hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY,
                                "FILE belongs to another connection; recovery unsupported");
                return;
            }
            if (existing->kind != (is_put ? HC2_FILE_KIND_PUT : HC2_FILE_KIND_GET) ||
                strcmp(existing->local_path, local_path) != 0 ||
                strcmp(existing->target_path, target_path) != 0) {
                hc2_queue_error(h, fr->request_id,
                                LMUX_HC2_E_INVALID_ARGUMENT,
                                "FILE request token conflicts with different parameters");
                return;
            }
            if (existing->state == LMUX_HC2_FILE_RUNNING)
                hc2_file_sync_operation(h);
            if (hc2_queue_file_state(h, fr->request_id, existing) < 0)
                hc2_queue_error(h, fr->request_id,
                                LMUX_HC2_E_RESOURCE_LIMIT,
                                "FILE state too large");
            return;
        }
    }
    if (h->structured_file_active) {
        char msg[96];
        snprintf(msg, sizeof(msg), "file busy: operation_id=%llu",
                 (unsigned long long)h->structured_file_op_id);
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_BUSY, msg);
        return;
    }
    rc = is_put ? hc2_file_prepare_put(a, h, p0, p1, fr->request_id,
                                        idempotent ? request_namespace : NULL,
                                        idempotent ? request_token : NULL) :
        hc2_file_prepare_get(a, h, p0, p1, fr->request_id,
                             idempotent ? request_namespace : NULL,
                             idempotent ? request_token : NULL);
    if (rc < 0) {
        int saved_errno = errno;
        uint32_t code = saved_errno == ENOTCONN ? LMUX_HC2_E_NOT_CONNECTED :
            (saved_errno == EBUSY ? LMUX_HC2_E_BUSY :
             (saved_errno == ENOENT ? LMUX_HC2_E_NOT_FOUND :
              (saved_errno == EACCES ? LMUX_HC2_E_IO :
               (saved_errno == ENOSPC ? LMUX_HC2_E_RESOURCE_LIMIT :
                LMUX_HC2_E_INVALID_ARGUMENT))));
        hc2_file_clear(a, h, 1);
        hc2_queue_error(h, fr->request_id, code, strerror(saved_errno));
        return;
    }
    existing = hc2_file_active_operation(h);
    rc = idempotent ? hc2_queue_file_state(h, fr->request_id, existing) :
        hc2_queue_file_started(h);
    if (rc < 0) {
        hc2_file_terminal(h, LMUX_HC2_FILE_FAILED,
                          LMUX_HC2_E_RESOURCE_LIMIT,
                          "file started queue");
        hc2_file_clear(a, h, 1);
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "file started queue");
    }
}

static void hc2_handle_file_status(struct v2_host *h,
                                   const struct hc2_frame *fr)
{
    struct v2_host_structured_file_operation *op;
    uint64_t op_id;
    if (fr->payload_len != 8) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT,
                        "FILE status requires operation_id");
        return;
    }
    op_id = lmux_hc2_get_u64(fr->payload);
    if (!op_id && h->structured_file_active)
        op_id = h->structured_file_op_id;
    op = hc2_file_operation_find(h, op_id);
    if (!op || !hc2_owned(h, op->owner_session, op->origin)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND,
                        "FILE operation not found or expired");
        return;
    }
    if (op->state == LMUX_HC2_FILE_RUNNING)
        hc2_file_sync_operation(h);
    if (hc2_queue_file_state(h, fr->request_id, op) < 0)
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "FILE state too large");
}

static void hc2_handle_file_status_token(struct v2_host *h,
                                         const struct hc2_frame *fr)
{
    const uint8_t *ns, *token;
    uint16_t ns_len, token_len;
    char request_namespace[V2_HOST_STRUCTURED_FILE_NAMESPACE_MAX];
    char request_token[V2_HOST_STRUCTURED_FILE_TOKEN_MAX];
    struct v2_host_structured_file_operation *op;
    size_t off = 0;
    if (hc2_get_string(fr->payload, fr->payload_len, &off, &ns, &ns_len) < 0 ||
        hc2_get_string(fr->payload, fr->payload_len, &off, &token,
                       &token_len) < 0 ||
        off != fr->payload_len || ns_len == 0 || token_len == 0 ||
        ns_len >= sizeof(request_namespace) ||
        token_len >= sizeof(request_token)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT,
                        "FILE token status requires namespace and token");
        return;
    }
    memcpy(request_namespace, ns, ns_len);
    request_namespace[ns_len] = 0;
    memcpy(request_token, token, token_len);
    request_token[token_len] = 0;
    op = hc2_file_operation_find_token(h, request_namespace, request_token);
    if (!op || !hc2_owned(h, op->owner_session, op->origin)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND,
                        "FILE request token unknown or expired; outcome ambiguous");
        return;
    }
    if (op->state == LMUX_HC2_FILE_RUNNING)
        hc2_file_sync_operation(h);
    if (hc2_queue_file_state(h, fr->request_id, op) < 0)
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "FILE state too large");
}

static void hc2_handle_file_cancel(struct v2_app *a, struct v2_host *h,
                                   const struct hc2_frame *fr)
{
    struct v2_host_structured_file_operation *op;
    uint64_t op_id;
    if (fr->payload_len != 8) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT,
                        "FILE cancel requires operation_id");
        return;
    }
    op_id = lmux_hc2_get_u64(fr->payload);
    op = hc2_file_operation_find(h, op_id);
    if (!op || !hc2_owned(h, op->owner_session, op->origin)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_NOT_FOUND,
                        "FILE operation not found or expired");
        return;
    }
    if (op->state == LMUX_HC2_FILE_RUNNING) {
        if (!h->structured_file_active ||
            h->structured_file_op_id != op_id) {
            op->state = LMUX_HC2_FILE_LOST;
            op->error_code = LMUX_HC2_E_INTERNAL;
            strcpy(op->error, "FILE engine state lost");
        } else {
            hc2_file_terminal(h, LMUX_HC2_FILE_CANCELLED, LMUX_HC2_OK,
                              "cancelled by client");
            hc2_file_clear(a, h, 1);
        }
    }
    if (hc2_queue_file_state(h, fr->request_id, op) < 0)
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                        "FILE state too large");
}

static void hc2_file_maybe_progress(struct v2_host *h)
{
    hc2_file_sync_operation(h);
    if (h->structured_file_count - h->structured_file_last_progress <
        HC2_FILE_PROGRESS_STEP &&
        h->structured_file_count != h->structured_file_expected)
        return;
    if (hc2_queue_file_progress(h) == 0)
        h->structured_file_last_progress = h->structured_file_count;
}

static void hc2_file_remote_error(struct v2_app *a, struct v2_host *h,
                                  const uint8_t *p, uint32_t len)
{
    uint32_t code = LMUX_HC2_E_IO;
    const char *msg = "remote file error";
    if (len >= 5) {
        uint32_t lxf_code = lmux_get_le32(p);
        msg = (const char *)p + 4;
        if (memchr(msg, 0, len - 4) == NULL)
            msg = lxf_strerror_code(lxf_code);
        switch (lxf_code) {
        case LXF_E_NOTFOUND:
            code = LMUX_HC2_E_NOT_FOUND;
            break;
        case LXF_E_BADPATH:
        case LXF_E_NOTREG:
        case LXF_E_PROTOCOL:
            code = LMUX_HC2_E_INVALID_ARGUMENT;
            break;
        case LXF_E_NOSPACE:
            code = LMUX_HC2_E_RESOURCE_LIMIT;
            break;
        default:
            code = LMUX_HC2_E_IO;
            break;
        }
    }
    hc2_file_terminal(h, LMUX_HC2_FILE_FAILED, code, msg);
    (void)hc2_queue_file_error_frame(h, code, msg);
    hc2_file_clear(a, h, 1);
}

static void hc2_file_fail(struct v2_app *a, struct v2_host *h,
                          uint32_t code, const char *msg)
{
    hc2_file_terminal(h, LMUX_HC2_FILE_FAILED, code, msg);
    (void)hc2_queue_file_error_frame(h, code, msg);
    hc2_file_clear(a, h, 1);
}

static void hc2_file_complete(struct v2_app *a, struct v2_host *h)
{
    hc2_file_terminal(h, LMUX_HC2_FILE_DONE_STATE, LMUX_HC2_OK, NULL);
    (void)hc2_queue_file_done(h);
    hc2_file_clear(a, h, 1);
}

static void hc2_file_step_put(struct v2_app *a, struct v2_host *h)
{
    uint8_t type;
    const uint8_t *payload;
    uint32_t len;
    int budget = 4;
    if (!hc2_file_flush_lxf(a, h))
        return;
    if (h->structured_file_phase == HC2_FILE_PUT_WAIT_OK ||
        h->structured_file_phase == HC2_FILE_PUT_WAIT_DONE) {
        int rr = hc2_file_read_lxf(a, h, &type, &payload, &len);
        if (rr < 0) {
            hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "bad file response");
            return;
        }
        if (rr == 0)
            return;
        if (type == LXF_T_ERROR) {
            hc2_file_remote_error(a, h, payload, len);
            return;
        }
        if (h->structured_file_phase == HC2_FILE_PUT_WAIT_OK) {
            if (type != LXF_T_OK) {
                hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "bad PUT start response");
                return;
            }
            hc2_file_consume_lxf(h);
            h->structured_file_phase = HC2_FILE_PUT_SEND;
        } else {
            if (type != LXF_T_OK || len < 40 ||
                lmux_get_le64(payload) != h->structured_file_count ||
                memcmp(payload + 8, h->structured_file_digest, 32) != 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "PUT verification mismatch");
                return;
            }
            hc2_file_complete(a, h);
            return;
        }
    }
    while (h->structured_file_phase == HC2_FILE_PUT_SEND && budget-- > 0) {
        uint8_t data[LXF_MAX_PAYLOAD], done[40];
        ssize_t r;
        if (h->structured_file_out_len != h->structured_file_out_pos)
            return;
        r = read(h->structured_file_fd, data, sizeof(data));
        if (r > 0) {
            sha256_update(&h->structured_file_sha, data, (size_t)r);
            h->structured_file_count += (uint64_t)r;
            if (hc2_file_queue_lxf(h, LXF_T_DATA, data, (uint32_t)r) < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_INTERNAL, "PUT queue failed");
                return;
            }
            hc2_file_maybe_progress(h);
            if (!hc2_file_flush_lxf(a, h))
                return;
        } else if (r == 0) {
            sha256_final(&h->structured_file_sha, h->structured_file_digest);
            lmux_put_le64(done, h->structured_file_count);
            memcpy(done + 8, h->structured_file_digest, 32);
            if (hc2_file_queue_lxf(h, LXF_T_DONE, done, sizeof(done)) < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_INTERNAL, "PUT done queue failed");
                return;
            }
            v2_host_close_fd(&h->structured_file_fd);
            h->structured_file_phase = HC2_FILE_PUT_WAIT_DONE;
            (void)hc2_file_flush_lxf(a, h);
            return;
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            hc2_file_fail(a, h, LMUX_HC2_E_IO, strerror(errno));
            return;
        } else {
            return;
        }
    }
}

static void hc2_file_step_get(struct v2_app *a, struct v2_host *h)
{
    uint8_t type;
    const uint8_t *payload;
    uint32_t len;
    int budget = 8;
    if (!hc2_file_flush_lxf(a, h))
        return;
    while (budget-- > 0) {
        int rr = hc2_file_read_lxf(a, h, &type, &payload, &len);
        if (rr < 0) {
            hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "bad file response");
            return;
        }
        if (rr == 0)
            return;
        if (type == LXF_T_ERROR) {
            hc2_file_remote_error(a, h, payload, len);
            return;
        }
        if (h->structured_file_phase == HC2_FILE_GET_WAIT_OK) {
            if (type != LXF_T_OK || len < 16) {
                hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "bad GET metadata");
                return;
            }
            h->structured_file_mode = lmux_get_le32(payload) & 0777;
            h->structured_file_expected = lmux_get_le64(payload + 4);
            hc2_file_sync_operation(h);
            h->structured_file_fd = open(h->structured_file_tmp_path,
                                         O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (h->structured_file_fd < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, strerror(errno));
                return;
            }
            h->structured_file_tmp_created = 1;
            h->structured_file_phase = HC2_FILE_GET_RECV;
            hc2_file_consume_lxf(h);
            continue;
        }
        if (type == LXF_T_DATA) {
            if (hc2_full_write_fd(h->structured_file_fd, payload, len) < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, strerror(errno));
                return;
            }
            sha256_update(&h->structured_file_sha, payload, len);
            h->structured_file_count += len;
            hc2_file_maybe_progress(h);
            hc2_file_consume_lxf(h);
            continue;
        }
        if (type == LXF_T_DONE) {
            uint8_t digest[32];
            struct stat st;
            struct v2_host_structured_file_operation *op =
                hc2_file_active_operation(h);
            if (len < 40) {
                hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "short GET done");
                return;
            }
            sha256_final(&h->structured_file_sha, digest);
            if (lmux_get_le64(payload) != h->structured_file_count ||
                h->structured_file_count != h->structured_file_expected ||
                memcmp(payload + 8, digest, 32) != 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "GET verification mismatch");
                return;
            }
            memcpy(h->structured_file_digest, digest, 32);
            /* chown can clear mode bits: verify first, then ownership, mode,
             * inode fsync, and only then publish. */
            if (!op) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, "GET ownership state unavailable");
                return;
            }
            if (fchown(h->structured_file_fd, op->result_uid, op->result_gid) < 0 ||
                fchmod(h->structured_file_fd, h->structured_file_mode) < 0 ||
                fsync(h->structured_file_fd) < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, strerror(errno));
                return;
            }
            /* Do not silently adopt a destination created/replaced/chowned
             * during the transfer. Like the existing path-based API, this
             * assumes trusted directory writers (not a filesystem sandbox). */
            if (lstat(h->structured_file_local_path, &st) == 0) {
                if (!op->destination_exists || !S_ISREG(st.st_mode) ||
                    st.st_dev != op->destination_stat.st_dev ||
                    st.st_ino != op->destination_stat.st_ino ||
                    st.st_uid != op->result_uid || st.st_gid != op->result_gid) {
                    hc2_file_fail(a, h, LMUX_HC2_E_IO, "GET destination changed");
                    return;
                }
            } else if (errno != ENOENT || op->destination_exists) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, "GET destination changed");
                return;
            }
            v2_host_close_fd(&h->structured_file_fd);
            if (rename(h->structured_file_tmp_path, h->structured_file_local_path) < 0) {
                hc2_file_fail(a, h, LMUX_HC2_E_IO, strerror(errno));
                return;
            }
            h->structured_file_tmp_path[0] = 0;
            hc2_file_complete(a, h);
            return;
        }
        hc2_file_fail(a, h, LMUX_HC2_E_PROTOCOL, "unexpected GET record");
        return;
    }
}

static void hc2_file_step(struct v2_app *a, struct v2_host *h)
{
    int state;
    if (!h->structured_file_active)
        return;
    state = v2_runtime_stream_state(a, h->structured_file_stream);
    if (state == LMUX2_STREAM_TERMINAL || state == LMUX2_STREAM_RESET ||
        state == LMUX2_STREAM_UNUSED) {
        hc2_file_fail(a, h, LMUX_HC2_E_TARGET_LOST, "file stream lost");
        return;
    }
    if (h->structured_file_kind == HC2_FILE_KIND_PUT)
        hc2_file_step_put(a, h);
    else if (h->structured_file_kind == HC2_FILE_KIND_GET)
        hc2_file_step_get(a, h);
}

static void hc2_exec_read_stream(struct v2_app *a, struct v2_host *h,
                                 struct v2_host_structured_exec *e,
                                 uint64_t stream_id, uint16_t frame_type)
{
    uint8_t buf[520];
    size_t n;
    struct v2_hc2_key dst = hc2_destination(h, e->owner_session, e->origin);
    unsigned chunks = 4;
    while (chunks-- && stream_id &&
           hc2_can_queue_to(h, dst, (uint32_t)(8 + 512))) {
        n = v2_runtime_stream_read(a, stream_id, buf + 8, 512);
        if (!n)
            break;
        lmux_hc2_put_u64(buf, e->ref);
        if (hc2_queue_to(h, dst, frame_type, 0, 0, buf,
                          (uint32_t)(8 + n)) < 0)
            break;
    }
}

static void hc2_exec_pump_stdin_entry(struct v2_app *a, struct v2_host *h,
                                      struct v2_host_structured_exec *e)
{
    if (e->debug_state == LMUX_HC2_DEBUG_QUARANTINED) {
        hc2_fail_stdin(h, e, LMUX_HC2_E_FENCED, "debug quarantined; no replay/EOF");
        return;
    }
    if (e->process_terminal) {
        hc2_fail_stdin(h, e, LMUX_HC2_E_IO,
                       "process terminated before host-buffered stdin drained; delivery may be partial");
        return;
    }
    if (e->stdin_authority.session &&
        !v2_host_operator_valid(h, e->stdin_authority)) {
        hc2_fail_stdin(h, e, LMUX_HC2_E_FENCED,
                       "host-buffered stdin fenced; transport bytes may already be delivered");
        return;
    }
    if (!e->stdin_stream ||
        !v2_runtime_stream_is_open(a, e->stdin_stream))
        return;
    if (e->stdin_pos < e->stdin_len &&
           v2_runtime_stream_tx_len(a, e->stdin_stream) < LMUX2_STREAM_TX_CAP) {
        size_t n = e->stdin_len - e->stdin_pos;
        size_t w = v2_runtime_stream_write(a, e->stdin_stream,
                                           e->stdin_buf + e->stdin_pos, n);
        e->stdin_pos += w;
    }
    if (e->stdin_pos > 0) {
        if (e->stdin_pos < e->stdin_len)
            memmove(e->stdin_buf, e->stdin_buf + e->stdin_pos,
                    e->stdin_len - e->stdin_pos);
        e->stdin_len -= e->stdin_pos;
        e->stdin_pos = 0;
        if (e->stdin_backpressure &&
            e->stdin_len < sizeof(e->stdin_buf))
            e->stdin_ready_pending = 1;
    }
    if (e->stdin_ready_pending &&
        hc2_can_queue_to(h, hc2_destination(h, e->owner_session, e->origin), 8) &&
        hc2_queue_exec_stdin_ready(h, e) == 0) {
        e->stdin_ready_pending = 0;
        e->stdin_backpressure = 0;
    }
    if (e->stdin_close_requested && e->stdin_pos == e->stdin_len &&
        v2_runtime_stream_tx_len(a, e->stdin_stream) == 0 &&
        !e->stdin_close_pending) {
        (void)v2_runtime_close_stream(a, e->stdin_stream);
        e->stdin_close_pending = 1;
        e->stdin_close_committed = 1;
    }
}

int v2_host_structured_exec_outputs_drained(struct v2_app *a,
                                    struct v2_host_structured_exec *e)
{
    /* A stream which could not yet be opened is not an authoritative EOF.
     * In particular, stream-table backpressure must not turn into early DONE. */
    return (e->stdout_stream_complete ||
            (e->stdout_stream && hc2_stream_drained(a, e->stdout_stream))) &&
        (e->stderr_stream_complete ||
         (e->stderr_stream && hc2_stream_drained(a, e->stderr_stream)));
}

static void hc2_exec_forget_dead_attachments(struct v2_app *a,
                                             struct v2_host_structured_exec *e)
{
    int st;
    if (e->stdin_stream) {
        st = v2_runtime_stream_state(a, e->stdin_stream);
        if (st == LMUX2_STREAM_RESET || st == LMUX2_STREAM_UNUSED) {
            e->stdin_stream = 0;
            if (!e->stdin_close_committed) {
                e->stdin_close_pending = 0;
                e->stdin_stream_opened = 0;
            }
        } else if (st == LMUX2_STREAM_TERMINAL) {
            e->stdin_stream = 0;
            if (e->stdin_pos < e->stdin_len) {
                e->stdin_close_pending = 0;
                e->stdin_stream_opened = 0;
            } else if (e->stdin_close_requested && !e->stdin_close_committed) {
                e->stdin_close_pending = 0;
                e->stdin_stream_opened = 0;
            } else if (e->stdin_close_requested) {
                e->stdin_close_pending = 1;
            } else {
                e->stdin_close_pending = 0;
            }
        }
    }
    if (e->stdout_stream) {
        st = v2_runtime_stream_state(a, e->stdout_stream);
        if (st == LMUX2_STREAM_RESET) {
            e->stdout_stream = 0;
            e->stdout_stream_complete = 0;
        } else if (st == LMUX2_STREAM_UNUSED ||
                   (st == LMUX2_STREAM_TERMINAL &&
                    v2_runtime_stream_rx_len(a, e->stdout_stream) == 0)) {
            e->stdout_stream = 0;
            e->stdout_stream_complete = 1;
        }
    }
    if (e->stderr_stream) {
        st = v2_runtime_stream_state(a, e->stderr_stream);
        if (st == LMUX2_STREAM_RESET) {
            e->stderr_stream = 0;
            e->stderr_stream_complete = 0;
        } else if (st == LMUX2_STREAM_UNUSED ||
                   (st == LMUX2_STREAM_TERMINAL &&
                    v2_runtime_stream_rx_len(a, e->stderr_stream) == 0)) {
            e->stderr_stream = 0;
            e->stderr_stream_complete = 1;
        }
    }
}

static void hc2_exec_queue_final_if_ready(struct v2_app *a, struct v2_host *h,
                                          struct v2_host_structured_exec *e)
{
    if (!e->final_pending || e->final_queued ||
        !v2_host_structured_exec_outputs_drained(a, e) ||
        !hc2_can_queue_to(h, hc2_destination(h, e->owner_session, e->origin), 80))
        return;
    if (hc2_queue_exec_state_for_ref(h, LMUX_HC2_EXEC_STATE,
                                     e->owner_session ? 0 : e->req_id,
                                     e->ref, e->exec_id, e->final_state,
                                     e->final_fail, e->final_errno,
                                     e->final_exit_code, e->final_term_signal,
                                     e->final_payload,
                                     e->final_payload_len) == 0) {
        e->final_queued = 1;
        e->done = 1;
        hc2_exec_close_streams(a, e);
    }
}

static void hc2_exec_start_status_tx(struct v2_host *h,
                                     struct v2_host_structured_exec *e)
{
    hc2_begin_control_op(h, V2_HC2_CTL_STATUS,
                         e->owner_session ? 0 : e->req_id, e, 4);
    h->structured_control_op.internal = 1;
    h->exec_id = e->exec_id;
    if (hc2_queue_exec_record(h, V2_EXEC_REC_STATUS, 0, e->exec_id,
                              NULL, 0) < 0) {
        h->exec_active = 0;
        h->exec_structured = 0;
        h->exec_phase = 0;
        h->exec_id = 0;
        memset(&h->structured_control_op, 0, sizeof(h->structured_control_op));
        return;
    }
    h->exec_status_pending = 1;
    e->status_pending = 1;
    h->structured_control_autopolls++;
    e->next_status_ms = v2_now_ms() + V2_HOST_STRUCTURED_EXEC_POLL_MS;
}

static void hc2_exec_table_step(struct v2_app *a, struct v2_host *h)
{
    struct v2_host_service *s = hc2_exec_service(h);
    int i, n;
    if (!v2_runtime_lmux_established(a) || !s)
        return;
    if (!h->structured_known_exec_incarnation) {
        for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
            if (h->structured_execs[i].used && h->structured_execs[i].active) {
                (void)hc2_request_exec_info(a, h);
                break;
            }
        return;
    }
    for (n = 0; n < V2_HOST_STRUCTURED_MAX_EXECS; n++) {
        i = (h->structured_exec_data_next + n) %
            V2_HOST_STRUCTURED_MAX_EXECS;
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (!e->used || !e->active || e->lost || !e->exec_id ||
            (!e->owner_session && !hc2_ready(h, e->origin)))
            continue;
        if (e->incarnation != h->structured_known_exec_incarnation) {
            hc2_mark_entry_lost(h, e, LMUX_HC2_E_STALE_TARGET);
            continue;
        }
        hc2_exec_forget_dead_attachments(a, e);
        if (e->auto_reattach &&
            hc2_ready(h, hc2_destination(h, e->owner_session, e->origin))) {
            if (hc2_queue_exec_state_for_ref(h, LMUX_HC2_EXEC_STATE, 0,
                                             e->ref, e->exec_id,
                                             V2_EXEC_STATUS_RUNNING, 0, 0,
                                             0, 0, NULL, 0) < 0)
                continue;
            e->auto_reattach = 0;
        }
        if (!e->stdout_stream && !e->stdout_stream_complete)
            (void)v2_runtime_open_stream_token(a, s->id,
                v2_exec_stream_token(e->exec_id, V2_EXEC_ROLE_STDOUT),
                &e->stdout_stream);
        if (!e->stderr_stream && !e->stderr_stream_complete)
            (void)v2_runtime_open_stream_token(a, s->id,
                v2_exec_stream_token(e->exec_id, V2_EXEC_ROLE_STDERR),
                &e->stderr_stream);
        if ((e->stdin_pos < e->stdin_len ||
             (e->stdin_close_requested && !e->stdin_close_committed &&
              !e->stdin_stream_opened)) &&
            !e->stdin_stream && !e->stdin_close_pending &&
            !e->stdin_stream_opened) {
            if (v2_runtime_open_stream_token(a, s->id,
                    v2_exec_stream_token(e->exec_id, V2_EXEC_ROLE_STDIN),
                    &e->stdin_stream) == 0)
                e->stdin_stream_opened = 1;
        }
        hc2_exec_read_stream(a, h, e, e->stdout_stream, LMUX_HC2_EXEC_STDOUT);
        hc2_exec_read_stream(a, h, e, e->stderr_stream, LMUX_HC2_EXEC_STDERR);
        hc2_exec_pump_stdin_entry(a, h, e);
        hc2_exec_queue_final_if_ready(a, h, e);
    }
    h->structured_exec_data_next = (h->structured_exec_data_next + 1) %
        V2_HOST_STRUCTURED_MAX_EXECS;
    if (h->exec_active || h->exec_retiring_control_stream ||
        (!h->structured_internal_turn && h->structured_control_queue_len))
        return;
    /* Status arbitration must not depend on data/notification capacity. */
    for (n = 0; n < V2_HOST_STRUCTURED_MAX_EXECS; n++) {
        i = (h->structured_exec_poll_next + n) %
            V2_HOST_STRUCTURED_MAX_EXECS;
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && e->active && !e->lost && e->exec_id &&
            (e->owner_session || e->authority.session || e->foreground || hc2_ready(h, e->origin)) &&
            (!e->process_terminal || e->owner_session || hc2_ready(h, e->origin)) &&
            !e->done && !e->final_pending && !e->status_pending &&
            v2_now_ms() >= e->next_status_ms) {
            hc2_exec_start_status_tx(h, e);
            h->structured_internal_turn = 0;
            h->structured_exec_poll_next =
                (i + 1) % V2_HOST_STRUCTURED_MAX_EXECS;
            break;
        }
    }
}

static void hc2_handle_frame(struct v2_app *a, struct v2_host *h,
                             const struct v2_host_status *st,
                             const struct hc2_frame *input, int allow_queue)
{
    struct hc2_frame decoded = *input;
    struct hc2_frame *fr = &decoded;
    struct v2_hc2_client *c = hc2_client(h, h->hc2_dispatch);
    if (!c)
        return;
    if (c->foreground && (fr->type == LMUX_HC2_OPERATOR_MUTATION ||
        fr->type == LMUX_HC2_OPERATOR_ACQUIRE || fr->type == LMUX_HC2_OPERATOR_RELEASE ||
        fr->type == LMUX_HC2_SESSION_OPEN || fr->type == LMUX_HC2_SESSION_RESUME ||
        fr->type == LMUX_HC2_SESSION_CLOSE)) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_UNAUTHORIZED,
                        "foreground connection has no MCP authority");
        return;
    }
    if (fr->type != LMUX_HC2_CLIENT_HELLO && !c->ready) {
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_PROTOCOL, "hello required");
        return;
    }
    if (fr->type != LMUX_HC2_CLIENT_HELLO && fr->request_id == 0) {
        hc2_queue_error(h, 0, LMUX_HC2_E_PROTOCOL, "request id required");
        return;
    }
    if (allow_queue)
        for (unsigned i = 0; i < V2_HOST_HC2_REPLY_SLOTS; i++)
            if (fr->request_id && c->replies[i] == fr->request_id) {
                hc2_fail_transport(c, "duplicate pending request id");
                return;
            }
    if (fr->type == LMUX_HC2_OPERATOR_STATUS || fr->type == LMUX_HC2_OPERATOR_ACQUIRE ||
        fr->type == LMUX_HC2_OPERATOR_RELEASE) {
        hc2_operator_request(h, c, fr);
        return;
    }
    if (fr->type == LMUX_HC2_OPERATOR_MUTATION) {
        struct v2_hc2_session *s = hc2_session(h, c->session);
        if (!s || !s->operator_aware) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_UNAUTHORIZED, "operator negotiation required");
            return;
        }
        if (fr->payload_len < LMUX_HC2_OPERATOR_ENVELOPE_LEN ||
            lmux_get_le16(fr->payload + 10) || lmux_get_le32(fr->payload + 12) ||
            !hc2_mutation(lmux_get_le16(fr->payload + 8))) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_INVALID_ARGUMENT, "bad operator envelope");
            return;
        }
        fr->type = lmux_get_le16(fr->payload + 8);
        fr->authority = (struct v2_hc2_authority){s->generation, lmux_get_le64(fr->payload)};
        fr->payload += LMUX_HC2_OPERATOR_ENVELOPE_LEN;
        fr->payload_len -= LMUX_HC2_OPERATOR_ENVELOPE_LEN;
    }
    if (fr->type == LMUX_HC2_DEBUG_STATUS || fr->type == LMUX_HC2_DEBUG_QUARANTINE) {
        if (!hc2_can_queue_to(h,c->key,LMUX_HC2_MAX_PAYLOAD)) {
            hc2_fail_transport(c,"debug reply capacity");
            return;
        }
        hc2_debug_request(h, fr);
        return;
    }
    if (fr->type == LMUX_HC2_SESSION_OPEN ||
        fr->type == LMUX_HC2_SESSION_RESUME ||
        fr->type == LMUX_HC2_SESSION_CLOSE) {
        if (!hc2_can_queue_to(h, c->key, LMUX_HC2_MAX_PAYLOAD)) {
            hc2_fail_transport(c, "session reply capacity");
            return;
        }
        hc2_handle_session(a, h, c, fr);
        return;
    }
    int authority_rc = hc2_authorize(h, c, fr, allow_queue);
    if (authority_rc) {
        hc2_queue_error(h, fr->request_id, (uint32_t)authority_rc,
                        fr->type == LMUX_HC2_FOREGROUND_START ?
                        (v2_host_operator_recovery(h) ?
                         "foreground START denied: RECOVERY_REQUIRED" :
                         "foreground START denied: critical-resource/FIFO/owner gate") :
                        "operator authority absent, yielded or fenced");
        return;
    }
    h->hc2_admission = fr->authority;
    if (fr->type != LMUX_HC2_CLIENT_HELLO &&
        fr->type != LMUX_HC2_STATUS_REQUEST &&
        fr->type != LMUX_HC2_STATUS_DETAIL_REQUEST)
        c->operations_started = 1;
    /* Check immediate reply capacity before side effects. External EXEC
     * control additionally holds a full-frame reservation until its reply. */
    if (allow_queue && !hc2_can_queue_to(h, c->key, LMUX_HC2_MAX_PAYLOAD)) {
        hc2_fail_transport(c, "request admission exceeds reply capacity");
        return;
    }
    if (allow_queue && hc2_control_frame_schedulable(fr->type)) {
        unsigned i;
        for (i = 0; i < V2_HOST_HC2_REPLY_SLOTS; i++)
            if (!c->replies[i])
                break;
        if (i == V2_HOST_HC2_REPLY_SLOTS) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                            "reply reservation capacity");
            return;
        }
        c->replies[i] = fr->request_id;
        c->reply_bytes[i] = LMUX_HC2_RX_CAP;
        c->reserved += LMUX_HC2_RX_CAP;
    }
    if (allow_queue && (h->exec_active || h->structured_control_queue_len) &&
        hc2_control_frame_schedulable(fr->type)) {
        if (hc2_enqueue_control_frame(h, fr) < 0)
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                            "exec control queue full");
        if (hc2_mutation(fr->type)) h->operator.grant_pending = 0;
        return;
    }
    if (hc2_control_frame_schedulable(fr->type))
        h->structured_internal_turn = 1;
    if (hc2_mutation(fr->type))
        h->operator.guards++;
    switch (fr->type) {
    case LMUX_HC2_CLIENT_HELLO:
        if (c->ready) {
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_PROTOCOL,
                            "duplicate hello");
            break;
        }
        c->ready = 1;
        if (!hc2_client(h, h->hc2_controller))
            h->hc2_controller = c->key;
        if (hc2_queue_server_hello(h, fr->request_id) < 0)
            hc2_fail_transport(c, "SERVER_HELLO enqueue failed");
        else if (hc2_key_equal(c->key, h->hc2_controller) &&
                 v2_runtime_lmux_established(a) && hc2_exec_service(h) &&
                 !h->structured_known_exec_incarnation && !h->exec_active &&
                 !h->exec_retiring_control_stream)
            (void)hc2_request_exec_info(a, h);
        break;
    case LMUX_HC2_STATUS_REQUEST:
        if (hc2_queue_status(h, st, fr->request_id) < 0)
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT, "status too large");
        break;
    case LMUX_HC2_STATUS_DETAIL_REQUEST:
        if (hc2_queue_status_detail(h, st, fr->request_id) < 0)
            hc2_queue_error(h, fr->request_id, LMUX_HC2_E_RESOURCE_LIMIT,
                            "status detail too large");
        break;
    case LMUX_HC2_EXEC_START:
    case LMUX_HC2_FOREGROUND_START:
    case LMUX_HC2_EXEC_START_CLASSIFIED:
        hc2_handle_exec_start(a, h, fr);
        break;
    case LMUX_HC2_DEBUG_CLEANUP:
        hc2_debug_request(h, fr);
        break;
    case LMUX_HC2_EXEC_ATTACH:
        hc2_handle_exec_attach(a, h, fr);
        break;
    case LMUX_HC2_EXEC_STDIN_DATA:
        hc2_handle_exec_stdin(h, fr);
        break;
    case LMUX_HC2_EXEC_STDIN_CLOSE:
        hc2_handle_exec_close_stdin(h, fr);
        break;
    case LMUX_HC2_EXEC_SIGNAL:
        hc2_handle_exec_signal(h, fr);
        break;
    case LMUX_HC2_EXEC_STATUS:
        hc2_handle_exec_status_or_release(h, fr, 0);
        break;
    case LMUX_HC2_EXEC_RELEASE:
        hc2_handle_exec_status_or_release(h, fr, 1);
        break;
    case LMUX_HC2_FILE_PUT_START:
        hc2_handle_file_start(a, h, fr, 1, 0);
        break;
    case LMUX_HC2_FILE_GET_START:
        hc2_handle_file_start(a, h, fr, 0, 0);
        break;
    case LMUX_HC2_FILE_PUT_START_IDEMPOTENT:
        hc2_handle_file_start(a, h, fr, 1, 1);
        break;
    case LMUX_HC2_FILE_GET_START_IDEMPOTENT:
        hc2_handle_file_start(a, h, fr, 0, 1);
        break;
    case LMUX_HC2_FILE_STATUS:
        hc2_handle_file_status(h, fr);
        break;
    case LMUX_HC2_FILE_CANCEL:
        hc2_handle_file_cancel(a, h, fr);
        break;
    case LMUX_HC2_FILE_STATUS_TOKEN:
        hc2_handle_file_status_token(h, fr);
        break;
    default:
        hc2_queue_error(h, fr->request_id, LMUX_HC2_E_PROTOCOL, "unknown frame");
        break;
    }
    if (hc2_mutation(fr->type))
        h->operator.guards--;
    if (hc2_mutation(fr->type) && !c->foreground) h->operator.grant_pending = 0;
}

static void hc2_drain_control_queue(struct v2_app *a, struct v2_host *h,
                                    const struct v2_host_status *st)
{
    if (h->structured_control_queue_len > 0 && !h->exec_active &&
           !h->exec_retiring_control_stream) {
        struct v2_host_structured_pending_frame *q =
            &h->structured_control_queue[h->structured_control_queue_head];
        struct hc2_frame fr;
        fr.type = q->type;
        fr.flags = q->flags;
        fr.request_id = q->request_id;
        fr.payload = q->payload;
        fr.payload_len = q->payload_len;
        fr.authority = q->authority;
        h->structured_control_queue_head =
            (h->structured_control_queue_head + 1) %
            V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        h->structured_control_queue_len--;
        h->hc2_dispatch = q->origin;
        if (hc2_ready(h, q->origin))
            hc2_handle_frame(a, h, st, &fr, 0);
        memset(&h->hc2_dispatch, 0, sizeof(h->hc2_dispatch));
        memset(&h->hc2_admission, 0, sizeof(h->hc2_admission));
        h->structured_internal_turn = 1;
    }
}

int v2_host_structured_start(struct v2_host *h)
{
    if (!h->structured_path)
        return 0;
    h->structured_listen_fd =
        v2_host_create_listener(h->structured_path, &h->structured_created_path);
    if (h->structured_listen_fd < 0)
        return -1;
    if (chmod(h->structured_path, 0777) < 0) {
        close(h->structured_listen_fd);
        h->structured_listen_fd = -1;
        if (h->structured_created_path) {
            unlink(h->structured_path);
            h->structured_created_path = 0;
        }
        return -1;
    }
    return 0;
}

void v2_host_structured_accept(struct v2_host *h)
{
    struct v2_hc2_client *c = NULL;
    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    unsigned slot;
    int fd = accept(h->structured_listen_fd, NULL, NULL);
    if (fd < 0)
        return;
    for (slot = 0; slot < V2_HOST_HC2_CLIENTS; slot++)
        if (h->hc2_clients[slot].fd < 0) {
            c = &h->hc2_clients[slot];
            break;
        }
    if (!c || !h->hc2_next_serial) {
        fprintf(stderr, "HC2 admission rejected: connection capacity/serial exhausted\n");
        close(fd);
        return;
    }
    if (v2_host_set_nonblock(fd) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) < 0 ||
        cred_len != sizeof(cred)) {
        close(fd);
        return;
    }
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->key.epoch = h->hc2_epoch;
    c->key.slot = slot;
    c->key.serial = h->hc2_next_serial++;
    c->peer_pid = cred.pid;
    c->peer_uid = cred.uid;
    c->peer_gid = cred.gid;
    /* Credentials are recorded, not authorization inferred from HELLO role.
     * The existing local socket trust model and mode 0777 are unchanged. */
}

short v2_host_structured_poll_events(const struct v2_hc2_client *c)
{
    short ev = 0;
    if (c->fd < 0 || c->failed)
        return 0;
    if (c->rx_len < sizeof(c->rx))
        ev |= POLLIN;
    if (c->tx_pos < c->tx_len)
        ev |= POLLOUT;
    return ev;
}

int v2_host_structured_pending(const struct v2_hc2_client *c)
{
    struct hc2_frame fr;
    return c->fd >= 0 && hc2_parse_frame(c, &fr) != 0;
}

static void hc2_flush_client(struct v2_app *a, struct v2_host *h,
                              struct v2_hc2_client *c)
{
    unsigned calls = 16;
    if (c->fd < 0)
        return;
    if (c->failed) {
        hc2_close_client_runtime(a, h, c);
        return;
    }
    while (c->tx_pos < c->tx_len && c->tx_budget && calls--) {
        if (!c->tx_frame_left) {
            if (!c->tx_frames)
                break;
            c->tx_frames--;
            c->tx_frame_left = LMUX_HC2_HEADER_LEN +
                lmux_get_le32(c->tx + c->tx_pos + 20);
        }
        size_t n = c->tx_frame_left;
        if (n > c->tx_budget)
            n = c->tx_budget;
        ssize_t w = send(c->fd, c->tx + c->tx_pos,
                         n, MSG_NOSIGNAL);
        if (w > 0) {
            c->tx_pos += (size_t)w;
            c->tx_frame_left -= (size_t)w;
            c->tx_budget -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        hc2_close_client_runtime(a, h, c);
        return;
    }
    if (c->tx_pos == c->tx_len)
        c->tx_pos = c->tx_len = 0;
}

void v2_host_structured_flush_tx(struct v2_app *a, struct v2_host *h)
{
    unsigned slot;
    for (slot = 0; slot < V2_HOST_HC2_CLIENTS; slot++)
        hc2_flush_client(a, h,
            &h->hc2_clients[(h->hc2_round + slot) % V2_HOST_HC2_CLIENTS]);
}

void v2_host_structured_service(struct v2_app *a, struct v2_host *h,
                                const struct v2_host_status *st, unsigned slot,
                                int fd, struct v2_hc2_key key, short revents)
{
    struct v2_hc2_client *c = hc2_client(h, key);
    unsigned frames = V2_HOST_HC2_RX_FRAMES, calls = 8;
    size_t bytes = V2_HOST_HC2_RX_BYTES;
    if (!c || slot != key.slot || c->fd != fd)
        return;
    {
        while (frames && calls && bytes) {
            ssize_t r;
            struct hc2_frame fr;
            int parsed = hc2_parse_frame(c, &fr);
            if (parsed < 0) {
                hc2_close_client_runtime(a, h, c);
                return;
            }
            if (parsed > 0) {
                h->hc2_dispatch = c->key;
                hc2_handle_frame(a, h, st, &fr, 1);
                memset(&h->hc2_dispatch, 0, sizeof(h->hc2_dispatch));
                memset(&h->hc2_admission, 0, sizeof(h->hc2_admission));
                if (c->failed) {
                    hc2_close_client_runtime(a, h, c);
                    return;
                }
                hc2_consume_frame(c, &fr);
                frames--;
                continue;
            }
            if (!(revents & (POLLIN | POLLHUP)))
                break;
            if (c->rx_len == sizeof(c->rx)) {
                hc2_close_client_runtime(a, h, c);
                return;
            }
            size_t n = sizeof(c->rx) - c->rx_len;
            if (n > bytes)
                n = bytes;
            calls--;
            r = read(c->fd, c->rx + c->rx_len, n);
            if (r > 0) {
                c->rx_len += (size_t)r;
                bytes -= (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR)
                continue;
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            if (r == 0 || (revents & POLLIN)) {
                hc2_close_client_runtime(a, h, c);
                return;
            }
            break;
        }
    }
    if (c->fd >= 0 && (revents & POLLOUT))
        hc2_flush_client(a, h, c);
    if (c->fd >= 0 && (revents & (POLLERR | POLLNVAL)))
        hc2_close_client_runtime(a, h, c);
}

static void hc2_fail_inflight_on_remote_down(struct v2_host *h)
{
    struct v2_host_structured_exec *e;
    uint64_t req = h->structured_control_op.request_id;
    const char *reason = h->structured_control_op.dispatched ?
        "remote reset after transport dispatch; outcome ambiguous" : "remote reset before dispatch";
    e = hc2_exec_by_ref(h, h->structured_control_op.ref);
    if (e && h->structured_control_op.authority.session &&
        h->structured_control_op.dispatched) {
        e->control_ambiguous = 1;
        if (!e->noncritical && !e->process_terminal) e->recovery_required = 1;
    }
    switch (h->structured_control_op.kind) {
    case V2_HC2_CTL_START:
        e = hc2_exec_by_ref(h, h->structured_control_op.ref);
        if (!e || e->exec_id)
            break;
        if (h->structured_control_op.dispatched) {
            h->operator.uncertain = h->structured_control_op.authority;
            h->operator.uncertain_ref = e->ref;
            h->operator.uncertain_incarnation = h->structured_known_exec_incarnation;
        }
        if (e->recovery_required) {
            e->lost = 1;
            e->active = 0;
        } else hc2_exec_free(NULL, e);
        if (hc2_ready(h, h->structured_control_op.origin) && req)
            hc2_queue_error(h, req, LMUX_HC2_E_TARGET_LOST, reason);
        break;
    case V2_HC2_CTL_STATUS:
        e = hc2_exec_by_ref(h, h->structured_control_op.ref);
        if (e && h->structured_control_op.internal) {
            e->status_pending = 0;
            break;
        }
        if (hc2_ready(h, h->structured_control_op.origin) && req)
            hc2_queue_error(h, req, LMUX_HC2_E_TARGET_LOST, reason);
        break;
    case V2_HC2_CTL_ATTACH:
    case V2_HC2_CTL_RELEASE:
    case V2_HC2_CTL_SIGNAL:
        if (hc2_ready(h, h->structured_control_op.origin) && req)
            hc2_queue_error(h, req, LMUX_HC2_E_TARGET_LOST, reason);
        break;
    case V2_HC2_CTL_INFO:
    case V2_HC2_CTL_NONE:
    default:
        break;
    }
}

void v2_host_structured_tick(struct v2_app *a, struct v2_host *h,
                             const struct v2_host_status *st)
{
    (void)st;
    v2_host_operator_step(h);
    hc2_session_gc(a, h);
    for (unsigned slot = 0; slot < V2_HOST_HC2_CLIENTS; slot++) {
        h->hc2_clients[slot].tx_budget = V2_HOST_HC2_TX_BYTES;
        h->hc2_clients[slot].tx_frames = V2_HOST_HC2_TX_FRAMES;
    }
    for (unsigned slot = 0; slot < V2_HOST_HC2_CLIENTS; slot++)
        if (h->hc2_clients[slot].failed)
            v2_host_structured_drop(a, h, slot);
    if (hc2_ready(h, h->hc2_controller) &&
        v2_runtime_lmux_established(a) && hc2_exec_service(h) &&
        !h->structured_known_exec_incarnation && !h->exec_active &&
        !h->exec_retiring_control_stream)
        (void)hc2_request_exec_info(a, h);
    if (h->structured_known_exec_incarnation)
        v2_host_structured_check_exec_incarnation(h);
    hc2_exec_table_step(a, h);
    hc2_drain_control_queue(a, h, st);
    hc2_file_step(a, h);
}

void v2_host_structured_on_exec_info(struct v2_host *h,
                                     uint64_t exec_incarnation)
{
    h->structured_known_exec_incarnation = exec_incarnation;
    h->structured_exec_info_pending = 0;
}

void v2_host_structured_check_exec_incarnation(struct v2_host *h)
{
    int i;
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && e->active && !e->done && !e->lost &&
            e->incarnation &&
            e->incarnation != h->structured_known_exec_incarnation)
            hc2_mark_entry_lost(h, e, LMUX_HC2_E_STALE_TARGET);
    }
}

short v2_host_structured_file_poll_events(const struct v2_host *h)
{
    (void)h;
    return 0;
}

void v2_host_structured_file_event(struct v2_app *a, struct v2_host *h,
                                   short revents)
{
    (void)revents;
    hc2_file_step(a, h);
}

void v2_host_structured_on_exec_clear(struct v2_host *h)
{
    struct v2_host_structured_exec *e = hc2_exec_by_ref(h, h->structured_control_op.ref);
    if (!h->exec_structured)
        return;
    h->structured_control_completions++;
    if (h->structured_control_op.authority.session && h->exec_retiring_control_stream)
        h->operator.retiring = h->structured_control_op.authority;
    if (h->exec_phase == HC2_EXEC_MODE_INFO_ONCE)
        h->structured_exec_info_pending = 0;
    h->exec_structured = 0;
    if (e && h->exec_id)
        e->exec_id = h->exec_id;
    if (e && h->exec_done_seen)
        e->done = 1;
    memset(&h->structured_control_op, 0, sizeof(h->structured_control_op));
}

static void hc2_retire_exec_lmux_attachment(struct v2_host *h)
{
    if (!h->exec_structured)
        return;
    hc2_fail_inflight_on_remote_down(h);
    h->exec_active = 0;
    h->exec_phase = 0;
    h->exec_status_pending = 0;
    h->exec_close_pending = 0;
    h->exec_close_stdin_after_drain = 0;
    h->exec_done_seen = 0;
    h->exec_structured = 0;
    h->exec_service_id = 0;
    h->exec_id = 0;
    h->exec_control_stream = 0;
    h->exec_stdin_stream = 0;
    h->exec_stdout_stream = 0;
    h->exec_stderr_stream = 0;
    h->exec_conflict_stream = 0;
    h->exec_ctl_in_len = 0;
    h->exec_ctl_out_len = h->exec_ctl_out_pos = 0;
    h->exec_next_status_ms = 0;
    h->exec_stdin_len = h->exec_stdin_pos = 0;
    memset(&h->structured_control_op, 0, sizeof(h->structured_control_op));
}

void v2_host_structured_on_outer_down(struct v2_host *h)
{
    int i;
    /* Requests admitted before a remote reset must not mutate a replacement
     * worker later. Report failure to each still-live immutable origin. */
    while (h->structured_control_queue_len) {
        struct v2_host_structured_pending_frame *q =
            &h->structured_control_queue[h->structured_control_queue_head];
        h->hc2_dispatch = q->origin;
        hc2_queue_error(h, q->request_id, LMUX_HC2_E_TARGET_LOST, "remote reset");
        memset(&h->hc2_dispatch, 0, sizeof(h->hc2_dispatch));
        h->structured_control_queue_head =
            (h->structured_control_queue_head + 1) % V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        h->structured_control_queue_len--;
    }
    if (h->structured_file_active) {
        hc2_file_terminal(h, LMUX_HC2_FILE_LOST,
                          LMUX_HC2_E_TARGET_LOST, "file transfer lost");
        (void)hc2_queue_file_error_frame(h, LMUX_HC2_E_TARGET_LOST,
                                         "file transfer lost");
        hc2_file_clear(NULL, h, 0);
    }
    for (i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (!e->used || !e->active || e->done || e->lost)
            continue;
        v2_host_debug_quarantine(e, LMUX_HC2_DEBUG_REMOTE_LOST);
        if (e->owner_session || hc2_ready(h, e->origin))
            e->auto_reattach = 1;
        e->stdin_stream = 0;
        e->stdout_stream = 0;
        e->stderr_stream = 0;
        e->stdout_stream_complete = 0;
        e->stderr_stream_complete = 0;
        e->stdin_stream_opened = 0;
        e->stdin_close_committed = 0;
        e->stdin_close_pending = 0;
        e->status_pending = 0;
    }
    hc2_retire_exec_lmux_attachment(h);
    h->exec_retiring_control_stream = 0;
    h->structured_known_exec_incarnation = 0;
    h->structured_exec_info_pending = 0;
}

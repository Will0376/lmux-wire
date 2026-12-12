/* Local management extension. No HC2 credentials or target mutations here.
 * All snapshots and revocations execute synchronously in the host poll loop.
 * Socket accessibility is NOT administrative authorization. */
#include "host.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void emit(struct v2_host_admin_client *c, const char *fmt, ...)
{
    if (c->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(c->out + c->out_len, sizeof(c->out) - c->out_len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(c->out) - c->out_len) {
        /* Fail closed rather than silently hide a critical resource. */
        strcpy(c->out, "ERR RESOURCE_LIMIT snapshot-capacity truncated=yes\n");
        c->out_len = strlen(c->out);
        c->overflow = 1;
        return;
    }
    c->out_len += (size_t)n;
}

static int authorized(int fd)
{
#ifdef SO_PEERCRED
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 &&
        len == sizeof(peer) && (peer.uid == 0 || peer.uid == geteuid());
#else
    (void)fd;
    return 0;
#endif
}

static const char *state(const struct v2_host *h)
{
    if (v2_host_operator_recovery(h)) return "RECOVERY_REQUIRED";
    if (!h->operator.owner) return "FREE";
    return h->operator.yield || h->operator.wait_len ? "YIELD_PENDING" : "OWNED";
}

static int attached(const struct v2_host *h, uint64_t id)
{
    for (unsigned i = 0; id && i < V2_HOST_HC2_CLIENTS; i++) {
        const struct v2_hc2_client *c = &h->hc2_clients[i];
        if (c->fd >= 0 && !c->failed &&
            (c->session == id || c->compatibility_session == id))
            return 1;
    }
    return 0;
}

static void blockers(struct v2_host_admin_client *c, uint32_t mask)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        {LMUX_HC2_BLOCK_GUARD, "admission_guard"},
        {LMUX_HC2_BLOCK_CONTROL, "control_ambiguity_or_active"},
        {LMUX_HC2_BLOCK_RETIRING, "retiring_stream"},
        {LMUX_HC2_BLOCK_QUEUED, "queued_control"},
        {LMUX_HC2_BLOCK_STDIN, "accepted_stdin_or_eof"},
        {LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC, "unclassified_exec"},
        {LMUX_HC2_BLOCK_PIN, "critical_pin"},
        {LMUX_HC2_BLOCK_EXHAUSTED, "generation_exhausted"}
    };
    emit(c, "blockers: mask=%" PRIu32, mask);
    for (unsigned i = 0; i < sizeof(names)/sizeof(names[0]); i++)
        if (mask & names[i].bit) emit(c, " %s", names[i].name);
    emit(c, "\n");
}

static void resource(struct v2_host_admin_client *c, const struct v2_host *h,
                     const struct v2_host_structured_exec *e)
{
    const char *debug = "NOT_DEBUG";
    if (e->exec_class == LMUX_HC2_EXEC_DEBUG) {
        switch (e->debug_state) {
        case LMUX_HC2_DEBUG_STARTING: debug = "STARTING"; break;
        case LMUX_HC2_DEBUG_ACTIVE: debug = "ACTIVE"; break;
        case LMUX_HC2_DEBUG_CLEANUP_PENDING: debug = "CLEANUP_PENDING"; break;
        case LMUX_HC2_DEBUG_QUARANTINED: debug = "QUARANTINED"; break;
        case LMUX_HC2_DEBUG_RESOLVED: debug = "RESOLVED"; break;
        default: debug = "UNKNOWN"; break;
        }
    }
    emit(c, "resource=%" PRIu64 ":%" PRIu64 " owner=%" PRIu64
         " generation=%" PRIu64 " incarnation=%" PRIu64 " exec_id=%" PRIu64
         " class=%u state=%s reason_mask=%" PRIu32
         " recovery=%d terminal_evidence=%d control_ambiguous=%d lost=%d"
         " remote_outcome=%s terminal_state=%u exit_code=%" PRIu32
         " term_signal=%" PRIu32 "\n",
         h->hc2_epoch, e->ref, e->owner_session, e->authority.generation,
         e->incarnation, e->exec_id, e->exec_class, debug, e->debug_reason,
         e->recovery_required, e->process_terminal, e->control_ambiguous, e->lost,
         e->process_terminal ? "TERMINAL" : "UNRESOLVED",
         e->final_state, e->final_exit_code, e->final_term_signal);
    if (e->exec_class == LMUX_HC2_EXEC_DEBUG)
        emit(c, "recovery_reason ref=%" PRIu64 ":%s%s%s%s%s\n", e->ref,
             e->debug_reason & LMUX_HC2_DEBUG_FENCED ? " FENCED" : "",
             e->debug_reason & LMUX_HC2_DEBUG_AMBIGUOUS ? " AMBIGUOUS" : "",
             e->debug_reason & LMUX_HC2_DEBUG_BRIDGE ? " BRIDGE_FAILURE" : "",
             e->debug_reason & LMUX_HC2_DEBUG_REMOTE_LOST ? " REMOTE_LOST" : "",
              e->debug_reason & LMUX_HC2_DEBUG_OWNER_GONE ? " OWNER_GONE" : "");
    emit(c, "active_ref=%" PRIu64 " start_dispatched_bytes=%zu admission_effect=%s foreground=%d\n",
         e->ref, e->start_dispatched,
         e->recovery_required || e->control_ambiguous ? "blocks" :
         e->exec_class == LMUX_HC2_EXEC_DEBUG && !e->process_terminal ? "critical-pin" : "ordinary",
         e->foreground);
}

static void retired(struct v2_host_admin_client *c,
                    const struct v2_host_recovery_record *r)
{
    emit(c, "resource=%" PRIu64 ":%" PRIu64
         " state=ADMIN_OVERRIDE_UNRESOLVED retained=retired acknowledged=yes"
         " owner=%" PRIu64 " generation=%" PRIu64 " incarnation=%" PRIu64
         " exec_id=%" PRIu64 " class=%u reason_mask=%" PRIu32
         " start_dispatched_bytes=%zu control_ambiguous=%d terminal_evidence=%d"
         " terminal_state=%u exit_code=%" PRIu32 " term_signal=%" PRIu32
         " remote_outcome=%s retirement_reason=administrative-risk-acceptance"
         " admission_effect=none authority=permanently-fenced target_cleanup=none\n",
         r->epoch, r->ref, r->owner, r->generation, r->incarnation,
         r->exec_id, r->exec_class, r->debug_reason, r->start_dispatched,
         r->control_ambiguous, r->process_terminal, r->terminal_state,
         r->exit_code, r->term_signal, r->process_terminal ? "TERMINAL" : "UNKNOWN");
}

static void snapshot(struct v2_host_admin_client *c, const struct v2_host *h,
                     int recovery_only)
{
    unsigned ordinary = 0, unknown = 0, pins = 0, quarantine = 0;
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        const struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (!e->used) continue;
        ordinary += e->exec_class == LMUX_HC2_EXEC_ORDINARY;
        unknown += !e->noncritical && e->exec_class != LMUX_HC2_EXEC_DEBUG &&
            !e->process_terminal && !e->done && (!e->lost || e->recovery_required);
        quarantine += e->debug_state == LMUX_HC2_DEBUG_QUARANTINED;
    }
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) pins += !!h->operator.pins[i].session;
    emit(c, "state=%s epoch=%" PRIu64 " generation=%" PRIu64
         " operator=%" PRIu64 " owner=%s waiters=%u guards=%u"
         " admission_pending=%d exhausted=%d worker_incarnation=%" PRIu64 "\n",
         state(h), h->hc2_epoch, h->operator.generation, h->operator.owner,
         !h->operator.owner ? "none" : attached(h, h->operator.owner) ? "attached" : "detached",
         h->operator.wait_len, h->operator.guards, h->operator.grant_pending,
         h->operator.exhausted, h->structured_known_exec_incarnation);
    blockers(c, v2_host_operator_blockers(h, h->operator.owner) | v2_host_operator_recovery(h));
    emit(c, "ordinary_exec=%u unclassified_exec=%u critical_pins=%u quarantined=%u"
         " queued_control=%d active_control=%d retiring_stream=%" PRIu64
         " uncertain_owner=%" PRIu64 " uncertain_incarnation=%" PRIu64 "\n",
         ordinary, unknown, pins, quarantine, h->structured_control_queue_len,
         h->exec_active, h->exec_retiring_control_stream,
         h->operator.uncertain.session, h->operator.uncertain_incarnation);
    emit(c, "control_ref=%" PRIu64 " control_owner=%" PRIu64
         " control_generation=%" PRIu64 " dispatched_bytes=%zu ambiguous=%d\n",
         h->structured_control_op.ref, h->structured_control_op.authority.session,
         h->structured_control_op.authority.generation,
         h->structured_control_op.dispatched, h->structured_control_op.ambiguous);
    emit(c, "retiring_owner=%" PRIu64 " retiring_generation=%" PRIu64 "\n",
         h->operator.retiring.session, h->operator.retiring.generation);
    for (int n = 0; n < h->structured_control_queue_len; n++) {
        int i = (h->structured_control_queue_head + n) % V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        const struct v2_host_structured_pending_frame *q = &h->structured_control_queue[i];
        emit(c, "queued_control position=%d owner=%" PRIu64 " generation=%" PRIu64
             " type=%u request_id=%" PRIu64 "\n", n+1, q->authority.session,
             q->authority.generation, q->type, q->request_id);
    }
    for (unsigned i = 0; i < h->operator.wait_len; i++)
        emit(c, "waiter position=%u session=%" PRIu64 "\n", i+1, h->operator.waiters[i]);
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        const struct v2_hc2_operator_pin *p = &h->operator.pins[i];
        if (p->session)
            emit(c, "pin owner=%" PRIu64 " generation=%" PRIu64
                 " critical_ref=%" PRIu64 " recovery=%d\n",
                 p->session, p->generation, p->critical_ref, p->recovery);
    }
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        const struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && (!recovery_only || e->exec_class == LMUX_HC2_EXEC_DEBUG ||
                        e->recovery_required || e->control_ambiguous))
            resource(c, h, e);
    }
    unsigned retained = 0;
    for (unsigned i = 0; i < V2_HOST_RECOVERY_RECORDS; i++)
        if (h->recovery_records[i].ref) {
            retained++;
            retired(c, &h->recovery_records[i]);
        }
    emit(c, "retired_records=%u retired_capacity=%u\n", retained, V2_HOST_RECOVERY_RECORDS);
    emit(c, "capacity exec=%u pins=%u waiters=%u reply=%u truncated=no\n",
         V2_HOST_STRUCTURED_MAX_EXECS, V2_HOST_HC2_SESSIONS,
         V2_HOST_HC2_SESSIONS, V2_HOST_ADMIN_REPLY);
}

static void request(struct v2_app *a, struct v2_host *h, struct v2_host_admin_client *c)
{
    if (!strcmp(c->in, "STATUS") || !strcmp(c->in, "RECOVERY LIST")) {
        emit(c, "OK MCP snapshot\n");
        snapshot(c, h, c->in[0] == 'R');
        return;
    }
    if (!strncmp(c->in, "RECOVERY SHOW ", 14)) {
        char identity[64];
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
            const struct v2_host_structured_exec *e = &h->structured_execs[i];
            snprintf(identity, sizeof(identity), "%" PRIu64 ":%" PRIu64, h->hc2_epoch, e->ref);
            if (e->used && !strcmp(c->in + 14, identity)) {
                emit(c, "OK MCP resource\n");
                resource(c, h, e);
                emit(c, "manual_override=requires-revoked-authority-and-local-settlement\n");
                return;
            }
        }
        for (unsigned i = 0; i < V2_HOST_RECOVERY_RECORDS; i++) {
            const struct v2_host_recovery_record *r = &h->recovery_records[i];
            snprintf(identity, sizeof(identity), "%" PRIu64 ":%" PRIu64, r->epoch, r->ref);
            if (r->ref && !strcmp(c->in + 14, identity)) {
                emit(c, "OK MCP retired-resource\n");
                retired(c, r);
                return;
            }
        }
        emit(c, "ERR NOT_FOUND stale-or-unknown-resource\n");
        return;
    }
    /* Check kernel credentials before ANY mutation, including unsupported
     * acknowledgement attempts. Never trust UID/GID/role supplied in text. */
    if (!authorized(c->fd)) {
        emit(c, "ERR UNAUTHORIZED administrative operator control requires root or daemon owner UID\n");
        return;
    }
    if (!strcmp(c->in, "UNLOCK") || !strcmp(c->in, "UNLOCK FORCE")) {
        uint64_t before = h->operator.generation;
        int force = !strcmp(c->in, "UNLOCK FORCE");
        int guarded = h->operator.guards != 0;
        /* Idempotency belongs to this administrative API, not a change to
         * the existing internal exhaustion/fault-injection primitive. */
        int rc = force ? (guarded || h->operator.owner ? v2_host_operator_force(h) : 0) :
            v2_host_operator_admin_release(h);
        if (force && rc && !guarded) {
            emit(c, "ERR RESOURCE_LIMIT generation-exhausted authority-revoked target_cleanup=none\n");
        } else if (rc) {
            emit(c, "ERR BUSY authority-unchanged\n");
        } else {
            emit(c, "OK MCP %s previous_generation=%" PRIu64
                 " changed=%s target_cleanup=none recovery_complete=%s\n",
                 force ? "authority-revoked" : "safe-unlock", before,
                 before != h->operator.generation ? "yes" : "no",
                 v2_host_operator_recovery(h) ? "no" : "yes");
            emit(c, "new_independent_admissions=%s\n",
                 v2_host_operator_recovery(h) ? "blocked(RECOVERY_REQUIRED)" : "subject-to-FIFO");
        }
        snapshot(c, h, 0);
    } else if (!strncmp(c->in, "RECOVERY ACKNOWLEDGE ", 21)) {
        char identity[64];
        for (unsigned i = 0; i < V2_HOST_RECOVERY_RECORDS; i++) {
            const struct v2_host_recovery_record *r = &h->recovery_records[i];
            snprintf(identity, sizeof(identity), "%" PRIu64 ":%" PRIu64, r->epoch, r->ref);
            if (r->ref && !strcmp(c->in + 21, identity)) {
                emit(c, "OK MCP already-acknowledged changed=no\n");
                retired(c, r);
                return;
            }
        }
        for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
            struct v2_host_structured_exec *e = &h->structured_execs[i];
            snprintf(identity, sizeof(identity), "%" PRIu64 ":%" PRIu64, h->hc2_epoch, e->ref);
            if (!e->used || strcmp(c->in + 21, identity)) continue;
            const char *why;
            int rc = v2_host_recovery_retire(a, h, e->ref, &why);
            if (rc) {
                emit(c, "ERR %s local-retirement-blocker=%s changed=no\n",
                     rc == LMUX_HC2_E_RESOURCE_LIMIT ? "RESOURCE_LIMIT" :
                     rc == LMUX_HC2_E_BUSY ? "BUSY" : "RECOVERY_REQUIRED", why);
            } else {
                emit(c, "OK MCP acknowledged state=ADMIN_OVERRIDE_UNRESOLVED"
                     " target_cleanup=none new_independent_admissions=%s\n",
                     v2_host_operator_recovery(h) ? "blocked(RECOVERY_REQUIRED)" : "subject-to-gates");
                for (unsigned n = 0; n < V2_HOST_RECOVERY_RECORDS; n++) {
                    const struct v2_host_recovery_record *r = &h->recovery_records[n];
                    snprintf(identity, sizeof(identity), "%" PRIu64 ":%" PRIu64, r->epoch, r->ref);
                    if (r->ref && !strcmp(c->in + 21, identity)) {
                        retired(c, r);
                        break;
                    }
                }
            }
            return;
        }
        emit(c, "ERR NOT_FOUND stale-or-unknown-resource\n");
    } else {
        emit(c, "ERR BAD_REQUEST unsupported-management-command\n");
    }
}

int v2_host_admin_start(struct v2_host *h)
{
    char path[sizeof(h->admin_path)];
    int created = 0;
    int n = snprintf(path, sizeof(path), "%s.mcp", h->control_path);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    h->admin_listen_fd = v2_host_create_listener(path, &created);
    if (created) strcpy(h->admin_path, path);
    if (h->admin_listen_fd < 0) return -1;
    /* Public diagnostic access; all destructive paths require SO_PEERCRED.
     * No existing production socket permissions are changed. */
    if (chmod(path, 0666) < 0) return -1;
    return 0;
}

void v2_host_admin_accept(struct v2_host *h)
{
    int fd = accept4(h->admin_listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    for (unsigned i = 0; i < V2_HOST_ADMIN_CLIENTS; i++) {
        struct v2_host_admin_client *c = &h->admin_clients[i];
        if (c->fd >= 0) continue;
        memset(c, 0, sizeof(*c));
        c->fd = fd;
        c->deadline = v2_now_ms() + 5000;
        return;
    }
    static const char full[] = "ERR RESOURCE_LIMIT admin-connections\n";
    (void)send(fd, full, sizeof(full)-1, MSG_DONTWAIT | MSG_NOSIGNAL);
    close(fd);
}

void v2_host_admin_expire(struct v2_host *h)
{
    for (unsigned i = 0; i < V2_HOST_ADMIN_CLIENTS; i++) {
        struct v2_host_admin_client *c = &h->admin_clients[i];
        if (c->fd >= 0 && v2_now_ms() >= c->deadline) v2_host_close_fd(&c->fd);
    }
}

void v2_host_admin_service(struct v2_app *a, struct v2_host *h, unsigned slot, short revents)
{
    struct v2_host_admin_client *c = &h->admin_clients[slot];
    if (c->fd < 0) return;
    if (!c->out_len && (revents & (POLLIN | POLLHUP))) {
        ssize_t n = recv(c->fd, c->in + c->in_len, sizeof(c->in)-1-c->in_len, 0);
        if (n > 0) {
            c->in_len += (size_t)n;
            c->in[c->in_len] = 0;
            char *end = memchr(c->in, '\n', c->in_len);
            if (end) {
                /* One exact ASCII line; no NUL/trailing commands. */
                if (end != c->in + c->in_len-1 || memchr(c->in, 0, c->in_len))
                    emit(c, "ERR BAD_REQUEST framing\n");
                else {
                    *end = 0;
                    request(a, h, c);
                }
            } else if (c->in_len == sizeof(c->in)-1) emit(c, "ERR BAD_REQUEST too-long\n");
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            v2_host_close_fd(&c->fd);
            return;
        }
        if (c->out_len)
            emit(c, "END MCP\n");
    }
    if (c->out_len) {
        ssize_t n = send(c->fd, c->out+c->out_pos, c->out_len-c->out_pos, MSG_NOSIGNAL);
        if (n > 0) c->out_pos += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            v2_host_close_fd(&c->fd);
        if (c->out_pos == c->out_len) v2_host_close_fd(&c->fd);
    }
    if (revents & (POLLERR | POLLNVAL)) v2_host_close_fd(&c->fd);
}

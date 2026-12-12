#include "host.h"

#include <limits.h>
#include <string.h>

static struct v2_hc2_session *session(struct v2_host *h, uint64_t id)
{
    for (unsigned i = 0; id && i < V2_HOST_HC2_SESSIONS; i++)
        if (h->hc2_sessions[i].generation == id)
            return &h->hc2_sessions[i];
    return NULL;
}

static int attached(const struct v2_host *h, const struct v2_hc2_session *s)
{
    if (!s || !s->attachment.serial || s->attachment.slot >= V2_HOST_HC2_CLIENTS)
        return 0;
    const struct v2_hc2_client *c = &h->hc2_clients[s->attachment.slot];
    return c->fd >= 0 && !c->failed && c->key.epoch == s->attachment.epoch &&
        c->key.serial == s->attachment.serial &&
        (c->session == s->generation || c->compatibility_session == s->generation);
}

int v2_host_operator_valid(const struct v2_host *h, struct v2_hc2_authority a)
{
    return a.session && a.generation && !h->operator.exhausted &&
        h->operator.owner == a.session && h->operator.generation == a.generation;
}

uint32_t v2_host_operator_blockers(const struct v2_host *h, uint64_t owner)
{
    uint32_t b = 0;
    if (!owner)
        return 0;
    if (h->operator.owner == owner && (h->operator.guards || h->operator.grant_pending))
        b |= LMUX_HC2_BLOCK_GUARD;
    if (h->exec_active && h->structured_control_op.authority.session == owner)
        b |= LMUX_HC2_BLOCK_CONTROL;
    if (h->operator.uncertain.session == owner)
        b |= LMUX_HC2_BLOCK_CONTROL;
    if (h->exec_retiring_control_stream && h->operator.retiring.session == owner)
        b |= LMUX_HC2_BLOCK_RETIRING;
    for (int n = 0; n < h->structured_control_queue_len; n++) {
        int i = (h->structured_control_queue_head + n) % V2_HOST_STRUCTURED_CTL_QUEUE_MAX;
        if (h->structured_control_queue[i].authority.session == owner)
            b |= LMUX_HC2_BLOCK_QUEUED;
    }
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        const struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (!e->used)
            continue;
        if (e->authority.session == owner && !e->noncritical &&
            e->exec_class != LMUX_HC2_EXEC_DEBUG &&
            !e->process_terminal && !e->done && (!e->lost || e->recovery_required))
            b |= LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC;
        if (e->stdin_authority.session == owner &&
            (e->stdin_len > e->stdin_pos ||
             (e->stdin_close_requested && !e->stdin_close_committed)))
            b |= LMUX_HC2_BLOCK_STDIN;
    }
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
        if (h->operator.pins[i].session == owner)
            b |= LMUX_HC2_BLOCK_PIN;
    return b;
}

uint32_t v2_host_operator_recovery(const struct v2_host *h)
{
    uint32_t b = h->operator.exhausted ? LMUX_HC2_BLOCK_EXHAUSTED : 0;
    if (h->exec_active && h->structured_control_op.ambiguous)
        b |= LMUX_HC2_BLOCK_CONTROL;
    if (h->operator.uncertain.session)
        b |= LMUX_HC2_BLOCK_CONTROL;
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        const struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (e->used && e->control_ambiguous && !e->noncritical &&
            e->exec_class != LMUX_HC2_EXEC_DEBUG &&
            !e->process_terminal && !e->lost)
            b |= LMUX_HC2_BLOCK_CONTROL;
        if (e->used && e->recovery_required && !e->noncritical &&
            e->exec_class != LMUX_HC2_EXEC_DEBUG &&
            !e->process_terminal && !e->done)
            b |= LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC;
        if (e->used && e->authority.session && !e->noncritical &&
            e->exec_class != LMUX_HC2_EXEC_DEBUG &&
            !e->process_terminal && !e->done && !e->lost &&
            !v2_host_operator_valid(h, e->authority))
            b |= LMUX_HC2_BLOCK_UNCLASSIFIED_EXEC;
    }
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
        if (h->operator.pins[i].session &&
            (h->operator.pins[i].recovery ||
             h->operator.pins[i].session != h->operator.owner ||
             h->operator.pins[i].generation != h->operator.generation))
            b |= LMUX_HC2_BLOCK_PIN;
    return b;
}

static int advance(struct v2_host *h)
{
    if (h->operator.generation == UINT64_MAX) {
        h->operator.exhausted = 1;
        h->operator.owner = 0;
        return -1;
    }
    h->operator.generation++;
    return 0;
}

static void remove_waiter(struct v2_host *h, unsigned i)
{
    uint64_t id = h->operator.waiters[i];
    struct v2_hc2_session *s = session(h, id);
    if (s && s->operator_state == LMUX_HC2_OPERATOR_WAITING)
        s->operator_state = LMUX_HC2_OPERATOR_STANDBY;
    memmove(h->operator.waiters + i, h->operator.waiters + i + 1,
            (--h->operator.wait_len - i) * sizeof(h->operator.waiters[0]));
}

static void relinquish(struct v2_host *h)
{
    struct v2_hc2_session *s = session(h, h->operator.owner);
    if (s) {
        s->operator_state = LMUX_HC2_OPERATOR_STANDBY;
        s->operator_released = 1; /* compatibility reconnect must not reacquire */
    }
    h->operator.owner = 0;
    h->operator.yield = 0;
    h->operator.grant_pending = 0;
    (void)advance(h);
}

void v2_host_operator_step(struct v2_host *h)
{
    v2_host_debug_step(h);
    if (h->operator.uncertain.session && h->operator.uncertain_incarnation &&
        h->structured_known_exec_incarnation &&
        h->operator.uncertain_incarnation != h->structured_known_exec_incarnation) {
        memset(&h->operator.uncertain, 0, sizeof(h->operator.uncertain));
        h->operator.uncertain_incarnation = 0;
        h->operator.uncertain_ref = 0;
    }
    if (!h->exec_retiring_control_stream)
        memset(&h->operator.retiring, 0, sizeof(h->operator.retiring));
    for (unsigned i = 0; i < h->operator.wait_len;) {
        if (!attached(h, session(h, h->operator.waiters[i])))
            remove_waiter(h, i);
        else
            i++;
    }
    if (h->operator.owner &&
        (h->operator.yield || h->operator.wait_len) &&
        !v2_host_operator_blockers(h, h->operator.owner))
        relinquish(h);
    if (!h->operator.owner && h->operator.wait_len && !h->operator.exhausted) {
        uint64_t id = h->operator.waiters[0];
        remove_waiter(h, 0);
        if (advance(h) == 0) {
            struct v2_hc2_session *s = session(h, id);
            h->operator.owner = id;
            h->operator.yield = 0;
            h->operator.grant_pending = h->operator.wait_len != 0;
            s->operator_state = LMUX_HC2_OPERATOR_OWNER;
            s->operator_released = 0;
        }
    }
    h->operator.state = v2_host_operator_recovery(h) ?
        LMUX_HC2_OPERATOR_RECOVERY_REQUIRED : h->operator.owner ?
        (h->operator.wait_len || h->operator.yield ?
         LMUX_HC2_OPERATOR_YIELD_PENDING : LMUX_HC2_OPERATOR_OWNED) :
        LMUX_HC2_OPERATOR_FREE;
}

int v2_host_operator_acquire(struct v2_host *h, uint64_t id)
{
    struct v2_hc2_session *s = session(h, id);
    if (!attached(h, s))
        return LMUX_HC2_E_UNAUTHORIZED;
    if (h->operator.exhausted)
        return LMUX_HC2_E_RESOURCE_LIMIT;
    if (h->operator.owner == id)
        return LMUX_HC2_OK;
    for (unsigned i = 0; i < h->operator.wait_len; i++)
        if (h->operator.waiters[i] == id)
            return LMUX_HC2_OK;
    if (h->operator.wait_len == V2_HOST_HC2_SESSIONS)
        return LMUX_HC2_E_RESOURCE_LIMIT;
    h->operator.waiters[h->operator.wait_len++] = id;
    s->operator_state = LMUX_HC2_OPERATOR_WAITING;
    /* A free lane grants immediately; an existing owner yields at a later
     * event-loop boundary, never in the middle of admission. */
    if (!h->operator.owner)
        v2_host_operator_step(h);
    else if (!v2_host_operator_recovery(h))
        h->operator.state = LMUX_HC2_OPERATOR_YIELD_PENDING;
    return h->operator.exhausted ? LMUX_HC2_E_RESOURCE_LIMIT : LMUX_HC2_OK;
}

int v2_host_operator_release(struct v2_host *h, struct v2_hc2_authority a)
{
    if (!v2_host_operator_valid(h, a))
        return LMUX_HC2_E_FENCED;
    /* Explicit RELEASE may abandon an unused grant, never an active dispatch. */
    h->operator.grant_pending = 0;
    if (v2_host_operator_blockers(h, a.session))
        return LMUX_HC2_E_BUSY;
    relinquish(h);
    v2_host_operator_step(h);
    return LMUX_HC2_OK;
}

void v2_host_operator_disconnect(struct v2_host *h, uint64_t id)
{
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used && h->structured_execs[i].owner_session == id &&
            h->structured_execs[i].exec_class == LMUX_HC2_EXEC_DEBUG)
            h->structured_execs[i].debug_reason |= LMUX_HC2_DEBUG_OWNER_GONE;
    for (unsigned i = 0; i < h->operator.wait_len;)
        if (h->operator.waiters[i] == id)
            remove_waiter(h, i);
        else i++;
    if (h->operator.owner == id) {
        h->operator.grant_pending = 0;
        h->operator.yield = 1;
    }
    /* Dispatched work, pins and accepted stdin remain authoritative. Queued
     * frames retain immutable connection keys and cannot dispatch after EOF. */
}

void v2_host_operator_forget(struct v2_host *h, uint64_t id)
{
    v2_host_operator_disconnect(h, id);
    if (h->operator.owner == id)
        relinquish(h);
}

int v2_host_operator_force(struct v2_host *h)
{
    /* Event-loop boundary only, not a signal handler or reentrant callback. */
    if (h->operator.guards)
        return -1;
    struct v2_hc2_authority old = {h->operator.owner, h->operator.generation};
    struct v2_hc2_session *s = session(h, old.session);
    if (s) {
        s->operator_state = LMUX_HC2_OPERATOR_FENCED;
        s->operator_released = 1;
    }
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++)
        if (h->operator.pins[i].session == old.session && old.session)
            h->operator.pins[i].recovery = 1;
    h->operator.owner = 0;
    h->operator.yield = 0;
    h->operator.grant_pending = 0;
    int rc = advance(h);
    v2_host_structured_fence(h, old);
    v2_host_operator_step(h);
    return rc;
}

int v2_host_operator_admin_release(struct v2_host *h)
{
    /* Unlike voluntary RELEASE, an administrator cannot abandon another
     * session's one-admission opportunity, or ignore global recovery. */
    if (h->operator.guards || v2_host_operator_recovery(h) ||
        v2_host_operator_blockers(h, h->operator.owner))
        return LMUX_HC2_E_BUSY;
    if (!h->operator.owner)
        return LMUX_HC2_OK;
    relinquish(h);
    v2_host_operator_step(h);
    return LMUX_HC2_OK;
}

int v2_host_operator_pin(struct v2_host *h, uint64_t id, uint64_t token, int active)
{
    int free_slot = -1;
    if (!id || !token || !session(h, id))
        return -1;
    for (unsigned i = 0; i < V2_HOST_HC2_SESSIONS; i++) {
        struct v2_hc2_operator_pin *p = &h->operator.pins[i];
        if (p->session == id && p->token == token) {
            if (p->critical_ref) return -1;
            if (!active) memset(p, 0, sizeof(*p));
            return 0;
        }
        if (!p->session) free_slot = (int)i;
    }
    if (!active) return 0;
    if (free_slot < 0) return -1;
    h->operator.pins[free_slot] = (struct v2_hc2_operator_pin){
        id, token, h->operator.owner == id ? h->operator.generation : 0,
        h->operator.owner != id, 0
    };
    return 0;
}

int v2_host_operator_classify_exec(struct v2_host *h, uint64_t ref, int noncritical)
{
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++)
        if (h->structured_execs[i].used && h->structured_execs[i].ref == ref) {
            if (h->structured_execs[i].exec_class == LMUX_HC2_EXEC_DEBUG)
                return -1;
            h->structured_execs[i].noncritical = !!noncritical;
            if (noncritical) h->structured_execs[i].recovery_required = 0;
            return 0;
        }
    return -1;
}

void v2_host_debug_quarantine(struct v2_host_structured_exec *e, uint32_t reason)
{
    if (e->exec_class != LMUX_HC2_EXEC_DEBUG ||
        e->debug_state == LMUX_HC2_DEBUG_RESOLVED)
        return;
    e->debug_state = LMUX_HC2_DEBUG_QUARANTINED;
    e->debug_reason |= reason;
    e->recovery_required = 1;
}

void v2_host_debug_step(struct v2_host *h)
{
    for (unsigned i = 0; i < V2_HOST_STRUCTURED_MAX_EXECS; i++) {
        struct v2_host_structured_exec *e = &h->structured_execs[i];
        if (!e->used || e->exec_class != LMUX_HC2_EXEC_DEBUG ||
            e->debug_state == LMUX_HC2_DEBUG_RESOLVED)
            continue;
        if (!v2_host_operator_valid(h, e->authority))
            v2_host_debug_quarantine(e, LMUX_HC2_DEBUG_FENCED);
        if (e->control_ambiguous)
            v2_host_debug_quarantine(e, LMUX_HC2_DEBUG_AMBIGUOUS);
        if (e->lost)
            v2_host_debug_quarantine(e, LMUX_HC2_DEBUG_REMOTE_LOST);
        for (unsigned n = 0; n < V2_HOST_HC2_SESSIONS; n++) {
            struct v2_hc2_operator_pin *p = &h->operator.pins[n];
            if (p->critical_ref != e->ref || p->session != e->owner_session) continue;
            if (e->debug_state == LMUX_HC2_DEBUG_QUARANTINED) p->recovery = 1;
            if (!attached(h, session(h, e->owner_session))) {
                e->debug_reason |= LMUX_HC2_DEBUG_OWNER_GONE;
                p->recovery = 1; /* reversible only by authenticated same-lease resume */
            } else if (e->debug_state != LMUX_HC2_DEBUG_QUARANTINED &&
                       v2_host_operator_valid(h, e->authority)) {
                e->debug_reason &= ~LMUX_HC2_DEBUG_OWNER_GONE;
                p->recovery = 0;
            }
        }
        /* Local EOF, LOST and a new incarnation alone prove no remote cleanup.
         * Only a confirmed terminal execution and settled control lane resolve. */
        if (!e->process_terminal || e->control_ambiguous ||
            (h->exec_active && h->structured_control_op.ref == e->ref) ||
            h->operator.uncertain.session == e->owner_session ||
            (h->exec_retiring_control_stream &&
             h->operator.retiring.session == e->owner_session))
            continue;
        for (unsigned n = 0; n < V2_HOST_HC2_SESSIONS; n++) {
            struct v2_hc2_operator_pin *p = &h->operator.pins[n];
            if (p->session == e->owner_session && p->critical_ref == e->ref &&
                p->generation == e->authority.generation)
                memset(p, 0, sizeof(*p));
        }
        e->debug_state = LMUX_HC2_DEBUG_RESOLVED;
        e->recovery_required = 0;
    }
}

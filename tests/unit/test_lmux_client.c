#define LMUX_NO_MAIN
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "lmux.c"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <stdio.h>
#include <sys/wait.h>

static int fail(const char *msg)
{
    fprintf(stderr, "lmux client test failed: %s\n", msg);
    return 1;
}

static int capture_stderr(void (*fn)(const char *), const char *label,
                          const char *want)
{
    int p[2], saved, ok = -1;
    char buf[256];
    ssize_t n;
    if (pipe(p) < 0)
        return -1;
    saved = dup(STDERR_FILENO);
    if (saved < 0) {
        close(p[0]); close(p[1]);
        return -1;
    }
    if (dup2(p[1], STDERR_FILENO) < 0) {
        close(saved); close(p[0]); close(p[1]);
        return -1;
    }
    close(p[1]);
    fn(label);
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0) {
        close(saved); close(p[0]);
        return -1;
    }
    close(saved);
    n = read(p[0], buf, sizeof(buf) - 1);
    close(p[0]);
    if (n >= 0) {
        buf[n] = 0;
        ok = strstr(buf, want) != NULL ? 0 : -1;
    }
    return ok;
}

static int capture_term_filter(const uint8_t *in, size_t in_len,
                               const char *label, const char *want)
{
    int pfd[2], saved, prefix = 0, ok = -1;
    char buf[256];
    struct pipebuf p;
    ssize_t n;
    if (pipe(pfd) < 0)
        return -1;
    saved = dup(STDERR_FILENO);
    if (saved < 0) {
        close(pfd[0]); close(pfd[1]);
        return -1;
    }
    if (dup2(pfd[1], STDERR_FILENO) < 0) {
        close(saved); close(pfd[0]); close(pfd[1]);
        return -1;
    }
    close(pfd[1]);
    memset(&p, 0, sizeof(p));
    term_detach = 0;
    term_modal = 0;
    term_label = label;
    term_filter_input(&p, in, in_len, &prefix);
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0) {
        close(saved); close(pfd[0]);
        return -1;
    }
    close(saved);
    n = read(pfd[0], buf, sizeof(buf) - 1);
    close(pfd[0]);
    if (n >= 0) {
        buf[n] = 0;
        ok = term_detach && p.len == 0 && strstr(buf, want) != NULL ? 0 : -1;
    }
    return ok;
}

static int capture_cmd_connect_failure(const char *path, const char *want)
{
    int p[2], saved, rc, ok = -1;
    char buf[512];
    ssize_t n;
    if (pipe(p) < 0)
        return -1;
    saved = dup(STDERR_FILENO);
    if (saved < 0) {
        close(p[0]); close(p[1]);
        return -1;
    }
    if (dup2(p[1], STDERR_FILENO) < 0) {
        close(saved); close(p[0]); close(p[1]);
        return -1;
    }
    close(p[1]);
    rc = cmd_connect(path, 1, NULL, 1, 0, path,
                     "/tmp/lmux-client-test-no-control.sock");
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0) {
        close(saved); close(p[0]);
        return -1;
    }
    close(saved);
    n = read(p[0], buf, sizeof(buf) - 1);
    close(p[0]);
    if (n >= 0) {
        buf[n] = 0;
        ok = rc == 1 && strstr(buf, want) != NULL &&
             strstr(buf, "[attached:") == NULL ? 0 : -1;
    }
    return ok;
}

static int test_term_disconnected_loop(void)
{
    int sv[2], in[2], out[2], err[2];
    int save_in, save_out, save_err, rc;
    char ebuf[256], obuf[16];
    ssize_t en, on;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 ||
        pipe(in) < 0 || pipe(out) < 0 || pipe(err) < 0)
        return -1;
    save_in = dup(STDIN_FILENO);
    save_out = dup(STDOUT_FILENO);
    save_err = dup(STDERR_FILENO);
    if (save_in < 0 || save_out < 0 || save_err < 0)
        return -1;
    close(in[1]);
    close(sv[1]);
    if (dup2(in[0], STDIN_FILENO) < 0 ||
        dup2(out[1], STDOUT_FILENO) < 0 ||
        dup2(err[1], STDERR_FILENO) < 0)
        return -1;
    close(in[0]);
    close(out[1]);
    close(err[1]);
    rc = term_bridge_loop(sv[0], NULL, 1, 0, "console1",
                          "/tmp/lmux-client-test-no-control.sock");
    fflush(stderr);
    (void)dup2(save_in, STDIN_FILENO);
    (void)dup2(save_out, STDOUT_FILENO);
    (void)dup2(save_err, STDERR_FILENO);
    close(save_in); close(save_out); close(save_err);
    close(sv[0]);
    en = read(err[0], ebuf, sizeof(ebuf) - 1);
    on = read(out[0], obuf, sizeof(obuf));
    close(err[0]); close(out[0]);
    if (en < 0 || on < 0)
        return -1;
    ebuf[en] = 0;
    return rc == 0 && on == 0 &&
        strstr(ebuf, "[waiting: console1]") != NULL &&
        strstr(ebuf, "[attached: console1]") == NULL &&
        strstr(ebuf, "[disconnected: console1]") != NULL ? 0 : -1;
}

static int test_term_attached_after_remote_data(void)
{
    int sv[2], in[2], out[2], err[2];
    int save_in, save_out, save_err, rc;
    char ebuf[256], obuf[16];
    ssize_t en, on;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 ||
        pipe(in) < 0 || pipe(out) < 0 || pipe(err) < 0)
        return -1;
    save_in = dup(STDIN_FILENO);
    save_out = dup(STDOUT_FILENO);
    save_err = dup(STDERR_FILENO);
    if (save_in < 0 || save_out < 0 || save_err < 0)
        return -1;
    if (write(sv[1], "R", 1) != 1)
        return -1;
    close(sv[1]);
    if (dup2(in[0], STDIN_FILENO) < 0 ||
        dup2(out[1], STDOUT_FILENO) < 0 ||
        dup2(err[1], STDERR_FILENO) < 0)
        return -1;
    close(in[0]);
    close(out[1]);
    close(err[1]);
    rc = term_bridge_loop(sv[0], NULL, 1, 0, "console1",
                          "/tmp/lmux-client-test-no-control.sock");
    fflush(stderr);
    (void)dup2(save_in, STDIN_FILENO);
    (void)dup2(save_out, STDOUT_FILENO);
    (void)dup2(save_err, STDERR_FILENO);
    close(save_in); close(save_out); close(save_err);
    close(in[1]); close(sv[0]);
    en = read(err[0], ebuf, sizeof(ebuf) - 1);
    on = read(out[0], obuf, sizeof(obuf));
    close(err[0]); close(out[0]);
    if (en < 0 || on < 0)
        return -1;
    ebuf[en] = 0;
    return rc == 0 && on == 1 && obuf[0] == 'R' &&
        strstr(ebuf, "[waiting: console1]") != NULL &&
        strstr(ebuf, "[attached: console1]") != NULL &&
        strstr(ebuf, " via ") == NULL ? 0 : -1;
}

static int test_term_carrier_snapshot(const char *reply, const char *want)
{
    struct term_carrier_snapshot snapshot;
    char ebuf[256];
    int p[2], saved;
    ssize_t n;
    if (!reply || strlen(reply) >= sizeof(snapshot.reply) || pipe(p) < 0)
        return -1;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.fd = -1;
    strcpy(snapshot.reply, reply);
    snapshot.reply_len = strlen(reply);
    term_snapshot_parse(&snapshot);
    if (snapshot.state != TERM_SNAPSHOT_READY)
        return -1;
    saved = dup(STDERR_FILENO);
    if (saved < 0)
        return -1;
    if (dup2(p[1], STDERR_FILENO) < 0)
        return -1;
    close(p[1]);
    term_print_attached_via("console1", &snapshot);
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0)
        return -1;
    close(saved);
    n = read(p[0], ebuf, sizeof(ebuf) - 1);
    close(p[0]);
    if (n < 0)
        return -1;
    ebuf[n] = 0;
    return strstr(ebuf, want) ? 0 : -1;
}

static int test_term_snapshot_transport(void)
{
    static const char reply[] =
        "OK CARRIER ACTIVE name=rescue mode=dirty\n";
    struct term_carrier_snapshot snapshot;
    int sv[2];
    char request[64];
    ssize_t n;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        return -1;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.fd = sv[0];
    snapshot.state = TERM_SNAPSHOT_WRITING;
    term_snapshot_process(&snapshot, POLLOUT);
    n = read(sv[1], request, sizeof(request) - 1);
    if (n <= 0) {
        close(sv[0]); close(sv[1]);
        return -1;
    }
    request[n] = 0;
    if (strcmp(request, "CARRIER ACTIVE\n") != 0 ||
        write(sv[1], reply, sizeof(reply) - 1) != (ssize_t)sizeof(reply) - 1) {
        close(sv[0]); close(sv[1]);
        return -1;
    }
    term_snapshot_process(&snapshot, POLLIN);
    close(sv[1]);
    return snapshot.state == TERM_SNAPSHOT_READY && snapshot.fd == -1 &&
        strcmp(snapshot.name, "rescue") == 0 &&
        strcmp(snapshot.mode, "dirty") == 0 ? 0 : -1;
}

static int check_filter(const uint8_t *in, size_t in_len, const uint8_t *want, size_t want_len, int want_detach)
{
    struct pipebuf p;
    int prefix = 0;
    memset(&p, 0, sizeof(p));
    term_detach = 0;
    term_label = "console1";
    term_filter_input(&p, in, in_len, &prefix);
    if (term_detach != want_detach)
        return -1;
    if (p.len != want_len || (want_len && memcmp(p.buf + p.off, want, want_len) != 0))
        return -1;
    return 0;
}

static int check_modal(const uint8_t *in, size_t in_len, int want_modal)
{
    struct pipebuf p;
    int prefix = 0;
    memset(&p, 0, sizeof(p));
    term_detach = 0;
    term_modal = 0;
    term_filter_input(&p, in, in_len, &prefix);
    return term_modal == want_modal && p.len == 0 && !term_detach ? 0 : -1;
}

static int test_path_helpers(void)
{
    struct transfer_config cfg;
    char out[LXF_PATH_MAX];

    strcpy(host_cwd, "/mnt/work");
    memset(&cfg, 0, sizeof(cfg));
    cfg.sock_path = LXF_DEFAULT_SOCKET;
    cfg.remote_dir = "/root/gsm";
    cfg.channel = 1;

    if (resolve_host_path("./foo.bin", out, sizeof(out)) < 0 || strcmp(out, "/mnt/work/./foo.bin") != 0)
        return fail("HOST relative source resolution");
    if (resolve_target_path(&cfg, NULL, "foo.bin", out, sizeof(out)) < 0 || strcmp(out, "/root/gsm/foo.bin") != 0)
        return fail("PUT omitted TARGET destination");
    if (resolve_target_path(&cfg, "log.log", NULL, out, sizeof(out)) < 0 || strcmp(out, "/root/gsm/log.log") != 0)
        return fail("GET relative TARGET source");
    if (resolve_target_path(&cfg, "/tmp/core.bin", NULL, out, sizeof(out)) < 0 || strcmp(out, "/tmp/core.bin") != 0)
        return fail("absolute TARGET source unchanged");
    if (join_path(out, sizeof(out), host_cwd, path_basename("/root/log.log")) < 0 ||
        strcmp(out, "/mnt/work/log.log") != 0)
        return fail("HOST destination default");
    if (default_channel_for_console_arg(NULL) != 1 ||
        default_channel_for_console_arg("1") != 1 ||
        default_channel_for_console_arg("2") != 2 ||
        default_channel_for_console_arg("/tmp/custom.sock") != 0)
        return fail("term console context");
    if (strcmp(console_label_for_arg(NULL), "console1") != 0 ||
        strcmp(console_label_for_arg("1"), "console1") != 0 ||
        strcmp(console_label_for_arg("2"), "console2") != 0 ||
        strcmp(console_label_for_arg("/tmp/custom.sock"), "/tmp/custom.sock") != 0)
        return fail("term console labels");
    return 0;
}

static int test_progress_helpers(void)
{
    char out[64], bar[40];
    struct progress_state p;
    double eta;
    int stderr_saved = -1, progress_pipe[2] = {-1, -1};
    int master = -1, slave = -1;
    char *slave_path;
    char captured[64];
    ssize_t captured_len;

    if (progress_percent(0, 100, 1) != 0 ||
        progress_percent(50, 100, 1) != 50 ||
        progress_percent(100, 100, 1) != 100 ||
        progress_percent(0, 0, 1) != 100 ||
        progress_percent(1, 0, 0) != -1)
        return fail("progress percent");
    human_bytes(815, out, sizeof(out), 0);
    if (strcmp(out, "815 B") != 0)
        return fail("human bytes B");
    human_bytes(12700, out, sizeof(out), 0);
    if (strcmp(out, "12.4 KiB") != 0)
        return fail("human bytes KiB");
    human_bytes(3460300, out, sizeof(out), 0);
    if (strstr(out, "MiB") == NULL)
        return fail("human bytes MiB");
    human_bytes(3221225472ULL, out, sizeof(out), 0);
    if (strstr(out, "GiB") == NULL)
        return fail("human bytes GiB");
    human_duration(7, out, sizeof(out));
    if (strcmp(out, "7s") != 0)
        return fail("duration seconds");
    human_duration(128, out, sizeof(out));
    if (strcmp(out, "2m 08s") != 0)
        return fail("duration minutes");
    human_duration(3788, out, sizeof(out));
    if (strcmp(out, "1h 03m 08s") != 0)
        return fail("duration hours");
    make_bar(bar, sizeof(bar), 10, 50, 0);
    if (strcmp(bar, "[#####-----]") != 0)
        return fail("known-size bar");
    make_bar(bar, sizeof(bar), 10, -1, 8192);
    if (strchr(bar, '>') == NULL)
        return fail("unknown-size bar");
    if ((uint64_t)progress_rate(1024, 1.0) != 1024)
        return fail("rate calculation");
    if (progress_rate(1024, 0.0) != 0.0)
        return fail("no divide by zero");
    if (progress_eta_seconds(50, 100, 10.0, &eta) < 0 || (int)eta != 5)
        return fail("known-size ETA");
    if (progress_eta_seconds(50, 100, 0.0, &eta) == 0)
        return fail("unknown ETA unavailable");
    if (pipe(progress_pipe) < 0)
        return fail("non-TTY progress pipe");
    stderr_saved = dup(STDERR_FILENO);
    if (stderr_saved < 0 || dup2(progress_pipe[1], STDERR_FILENO) < 0)
        goto progress_setup_failed;
    close(progress_pipe[1]);
    progress_pipe[1] = -1;
    progress_init(&p, "PUT", 1, 100, 0);
    progress_update(&p, 50, 1);
    fflush(stderr);
    if (dup2(stderr_saved, STDERR_FILENO) < 0)
        goto progress_setup_failed;
    close(stderr_saved);
    stderr_saved = -1;
    captured_len = read(progress_pipe[0], captured, sizeof(captured));
    close(progress_pipe[0]);
    progress_pipe[0] = -1;
    if (p.tty || captured_len != 0)
        return fail("non-TTY progress should not animate");

    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0)
        goto progress_setup_failed;
    slave_path = ptsname(master);
    if (!slave_path)
        goto progress_setup_failed;
    slave = open(slave_path, O_RDWR | O_NOCTTY);
    stderr_saved = dup(STDERR_FILENO);
    if (slave < 0 || stderr_saved < 0 ||
        dup2(slave, STDERR_FILENO) < 0)
        goto progress_setup_failed;
    progress_init(&p, "PUT", 1, 100, 0);
    if (dup2(stderr_saved, STDERR_FILENO) < 0)
        goto progress_setup_failed;
    close(stderr_saved);
    stderr_saved = -1;
    close(slave);
    slave = -1;
    close(master);
    master = -1;
    if (!p.tty)
        return fail("TTY progress output not detected");
    return 0;

progress_setup_failed:
    if (stderr_saved >= 0) {
        (void)dup2(stderr_saved, STDERR_FILENO);
        close(stderr_saved);
    }
    if (progress_pipe[0] >= 0)
        close(progress_pipe[0]);
    if (progress_pipe[1] >= 0)
        close(progress_pipe[1]);
    if (slave >= 0)
        close(slave);
    if (master >= 0)
        close(master);
    return fail("progress fd setup");
}

static int test_stream_batched_output_backpressure(void)
{
    struct stream_client *c = calloc(1, sizeof(*c));
    if (!c) return -1;
    c->ref = 37;
    for (unsigned which = 0; which < 2; which++) {
        struct stream_queue *q = which ? &c->errq : &c->outq;
        uint8_t p[520], done[32] = {0};
        struct stream_frame fr;
        q->pos = 0;
        q->len = sizeof(q->data);
        memset(q->data, 0x55, q->len);
        lmux_put_le64(p, c->ref);
        for (unsigned i = 0; i < 512; i++) p[8 + i] = (uint8_t)i;
        lmux_put_le64(done, c->ref);
        done[16] = V2_EXEC_STATUS_DONE;
        c->rx_len = 0;
        c->done_seen = 0;
        if (stream_append_frame(c->rx, sizeof(c->rx), &c->rx_len,
                                which ? LMUX_HC2_EXEC_STDERR : LMUX_HC2_EXEC_STDOUT,
                                0, p, sizeof(p)) < 0 ||
            stream_append_frame(c->rx, sizeof(c->rx), &c->rx_len,
                                LMUX_HC2_EXEC_STATE, 0, done, sizeof(done)) < 0)
            goto bad;
        size_t before = c->rx_len;
        if (stream_parse_one_frame(c, &fr) != 0 || c->rx_len != before ||
            c->done_seen || q->len != sizeof(q->data))
            goto bad;
        q->pos += 512; /* a real sink write made room; no buffer expansion */
        if (stream_parse_one_frame(c, &fr) != 1 ||
            stream_handle_frame(c, &fr) != 0 ||
            memcmp(q->data + q->len - 512, p + 8, 512) ||
            stream_parse_one_frame(c, &fr) != 1 ||
            stream_handle_frame(c, &fr) != 0 || !c->done_seen || c->rx_len)
            goto bad;
        q->pos = q->len = 0;
    }
    free(c);
    return 0;
bad:
    free(c);
    return -1;
}

int main(void)
{
    const uint8_t normal[] = { 'a', 0x03, 'b' };
    const uint8_t prefix_q[] = { 0x14, 'q' };
    const uint8_t prefix_dot[] = { 0x14, '.' };
    const uint8_t prefix_help[] = { 0x14, '?' };
    const uint8_t prefix_literal[] = { 0x14, 0x14 };
    const uint8_t prefix_unknown[] = { 0x14, 'x' };
    const uint8_t prefix_put[] = { 0x14, 'p' };
    const uint8_t prefix_get[] = { 0x14, 'g' };
    const uint8_t literal_want[] = { 0x14 };
    const uint8_t unknown_want[] = { 0x14, 'x' };

    if (check_filter(normal, sizeof(normal), normal, sizeof(normal), 0) < 0)
        return fail("normal/Ctrl-C forwarding");
    if (check_filter(prefix_q, sizeof(prefix_q), NULL, 0, 1) < 0)
        return fail("Ctrl-T q detach");
    if (check_filter(prefix_dot, sizeof(prefix_dot), NULL, 0, 1) < 0)
        return fail("Ctrl-T . detach");
    if (capture_term_filter(prefix_q, sizeof(prefix_q), "console1", "[detached: console1]") < 0)
        return fail("Ctrl-T q detach label");
    if (capture_term_filter(prefix_dot, sizeof(prefix_dot), "console2", "[detached: console2]") < 0)
        return fail("Ctrl-T . detach label");
    if (check_filter(prefix_help, sizeof(prefix_help), NULL, 0, 0) < 0)
        return fail("Ctrl-T ? help filtering");
    if (check_filter(prefix_literal, sizeof(prefix_literal), literal_want, sizeof(literal_want), 0) < 0)
        return fail("Ctrl-T Ctrl-T literal");
    if (check_filter(prefix_unknown, sizeof(prefix_unknown), unknown_want, sizeof(unknown_want), 0) < 0)
        return fail("unknown prefix preservation");
    if (check_modal(prefix_put, sizeof(prefix_put), 'p') < 0)
        return fail("Ctrl-T p modal");
    if (check_modal(prefix_get, sizeof(prefix_get), 'g') < 0)
        return fail("Ctrl-T g modal");

    if (strcmp(console_socket_for_arg(NULL), "/run/lmux/console1.sock") != 0)
        return fail("term default console1");
    if (strcmp(console_socket_for_arg("1"), "/run/lmux/console1.sock") != 0)
        return fail("term 1 console1");
    if (strcmp(console_socket_for_arg("2"), "/run/lmux/console2.sock") != 0)
        return fail("term 2 console2");
    if (strcmp(console_socket_for_arg("/tmp/x.sock"), "/tmp/x.sock") != 0)
        return fail("term explicit socket");
    if (strcmp(console_label_for_arg(NULL), "console1") != 0 ||
        strcmp(console_label_for_arg("1"), "console1") != 0 ||
        strcmp(console_label_for_arg("2"), "console2") != 0 ||
        strcmp(console_label_for_arg("/tmp/x.sock"), "/tmp/x.sock") != 0)
        return fail("term label mapping");
    if (capture_stderr(term_print_attached, "console1", "[attached: console1]\r\n") < 0)
        return fail("attached console label");
    if (capture_stderr(term_print_attached, "/tmp/x.sock", "[attached: /tmp/x.sock]\r\n") < 0)
        return fail("attached socket label");
    if (capture_stderr(term_print_waiting, "console1", "[waiting: console1]\r\n") < 0)
        return fail("waiting console label");
    if (capture_stderr(term_print_disconnected, "console1", "[disconnected: console1]") < 0)
        return fail("disconnected console label");
    if (test_term_disconnected_loop() < 0)
        return fail("term EOF disconnected label");
    if (test_term_attached_after_remote_data() < 0)
        return fail("term remote attachment evidence");
    if (test_term_carrier_snapshot(
            "OK CARRIER ACTIVE name=primary mode=raw\n",
            "[attached: console1 via primary/raw]") < 0)
        return fail("term primary/raw carrier snapshot");
    if (test_term_carrier_snapshot(
            "OK CARRIER ACTIVE name=rescue mode=dirty\n",
            "[attached: console1 via rescue/dirty]") < 0)
        return fail("term rescue/dirty carrier snapshot");
    if (test_term_snapshot_transport() < 0)
        return fail("term nonblocking carrier snapshot request");
    if (capture_cmd_connect_failure("/tmp/lmux-client-test-no-such.sock",
                                    "lmux term: /tmp/lmux-client-test-no-such.sock: connect:") < 0)
        return fail("term connect failure identity");
    if (!is_pure_numeric("3") || is_pure_numeric("/tmp/3"))
        return fail("numeric term helper");
    if (test_path_helpers())
        return 1;
    if (test_progress_helpers())
        return 1;

    if (test_stream_batched_output_backpressure() < 0)
        return fail("stream batched output must wait without consuming bytes");
    puts("lmux client selftest ok");
    return 0;
}

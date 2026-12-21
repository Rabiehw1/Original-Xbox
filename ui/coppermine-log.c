/*
 * Coppermine log files and session status
 *
 * Copyright (c) 2026 Coppermine contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#endif

#include "coppermine-log.h"
#include "coppermine-settings.h"
#include "coppermine-version.h"

#define FW_STATUS_PREFIX "[fw-status] "

static char *log_dir;
static char *requested_dir;
static char *emu_log_path;
static char *fw_log_path;
static char fw_log_name[64] = "firmware.log";
static char *session_path;
static char started[32];

static int log_fd = -1;     /* coppermine.log, also used by the crash path */
static int echo_fd = -1;    /* the original stderr when output is teed */
static GThread *tee_thread;

/* ---- helpers --------------------------------------------------------------
 * The crash path uses only these and write(): no allocation. */

static void iso_now(char *out, size_t size)
{
    time_t t = time(NULL);
    struct tm *tm = gmtime(&t);
    if (!tm || !strftime(out, size, "%Y-%m-%dT%H:%M:%SZ", tm)) {
        snprintf(out, size, "unknown");
    }
}

static void write_all(int fd, const char *buf, size_t len)
{
    while (fd >= 0 && len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0) {
            return;
        }
        buf += n;
        len -= n;
    }
}

/* Copy src into a JSON string body, replacing anything that would need
 * escaping. Log text is plain ASCII, so nothing useful is lost. */
static void json_safe(char *dst, size_t size, const char *src)
{
    size_t i = 0;
    for (; src && *src && i + 1 < size; src++) {
        unsigned char c = *src;
        dst[i++] = (c < 0x20 || c == '"' || c == '\\' || c >= 0x7F) ? ' ' : c;
    }
    dst[i] = '\0';
}

static void write_session(const char *state, const char *detail,
                          const char *fw_status)
{
    char ended[32] = "";
    char safe_detail[256], safe_fw[256];
    char buf[1536];

    if (!session_path) {
        return;
    }
    if (strcmp(state, "running") != 0) {
        iso_now(ended, sizeof(ended));
    }
    json_safe(safe_detail, sizeof(safe_detail), detail);
    json_safe(safe_fw, sizeof(safe_fw), fw_status);

    int n = snprintf(buf, sizeof(buf),
        "{\n"
        "  \"schema\": 1,\n"
        "  \"version\": \"%s\",\n"
        "  \"commit\": \"%s\",\n"
        "  \"pid\": %d,\n"
        "  \"started\": \"%s\",\n"
        "  \"ended\": \"%s\",\n"
        "  \"state\": \"%s\",\n"
        "  \"detail\": \"%s\",\n"
        "  \"firmware_status\": \"%s\",\n"
        "  \"log\": \"coppermine.log\",\n"
        "  \"firmware_log\": \"%s\",\n"
        "  \"gpu_trace_log\": \"gpu-trace.log\",\n"
        "  \"gpu_trace_earlier_log\": \"gpu-trace-earlier.log\"\n"
        "}\n",
        coppermine_version, coppermine_commit, (int)getpid(), started, ended,
        state, safe_detail, safe_fw, fw_log_name);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return;
    }

    int fd = open(session_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY,
                  0644);
    if (fd >= 0) {
        write_all(fd, buf, n);
        close(fd);
    }
}

/* The last "[fw-status] ..." line in firmware.log, without the prefix. */
static char *last_firmware_status(void)
{
    gchar *contents = NULL;
    gsize len = 0;
    char *result = NULL;

    if (!fw_log_path || !g_file_get_contents(fw_log_path, &contents, &len,
                                             NULL)) {
        return NULL;
    }
    gchar **lines = g_strsplit(contents, "\n", -1);
    for (gchar **l = lines; *l; l++) {
        const char *p = strstr(*l, FW_STATUS_PREFIX);
        if (p) {
            g_free(result);
            result = g_strdup(p + strlen(FW_STATUS_PREFIX));
            g_strchomp(result);
        }
    }
    g_strfreev(lines);
    g_free(contents);
    return result;
}

static void rotate(const char *name, const char *prev_name)
{
    g_autofree char *cur = g_build_filename(log_dir, name, NULL);
    g_autofree char *prev = g_build_filename(log_dir, prev_name, NULL);
    g_remove(prev);
    g_rename(cur, prev);
}

/* ---- crash handling ------------------------------------------------------ */

static void report_crash(const char *what)
{
    char msg[256];
    int n = snprintf(msg, sizeof(msg),
                     "\n*** Coppermine crashed: %s\n"
                     "*** Logs: %s\n", what, log_dir ? log_dir : "?");
    if (n > 0) {
        write_all(log_fd, msg, n);
        write_all(echo_fd, msg, n);
    }
    write_session("crashed", what, NULL);
}

#ifdef _WIN32
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *info)
{
    char what[96];
    snprintf(what, sizeof(what), "exception 0x%08lx at %p",
             (unsigned long)info->ExceptionRecord->ExceptionCode,
             info->ExceptionRecord->ExceptionAddress);
    report_crash(what);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static void crash_signal(int sig)
{
    char what[64];
    const char *name = sig == SIGSEGV ? "segmentation fault" :
                       sig == SIGILL  ? "illegal instruction" :
                       sig == SIGFPE  ? "arithmetic error" :
                       sig == SIGABRT ? "aborted" : "fatal signal";
    snprintf(what, sizeof(what), "%s (signal %d)", name, sig);
    report_crash(what);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_crash_handlers(void)
{
#ifdef _WIN32
    SetUnhandledExceptionFilter(crash_filter);
    signal(SIGABRT, crash_signal);
#else
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = crash_signal;
    sa.sa_flags = SA_RESETHAND;
    for (size_t i = 0; i < ARRAY_SIZE(sigs); i++) {
        sigaction(sigs[i], &sa, NULL);
    }
#endif
}

/* ---- stdout/stderr routing ----------------------------------------------- */

static bool stderr_is_usable(void)
{
#ifdef _WIN32
    return _fileno(stderr) >= 0 && _get_osfhandle(_fileno(stderr)) >= 0;
#else
    return fcntl(STDERR_FILENO, F_GETFD) != -1;
#endif
}

static gpointer tee_main(gpointer arg)
{
    int rfd = GPOINTER_TO_INT(arg);
    char buf[4096];
    for (;;) {
        ssize_t n = read(rfd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        write_all(log_fd, buf, n);
        write_all(echo_fd, buf, n);
    }
    close(rfd);
    return NULL;
}

static void at_exit(void)
{
    fflush(stdout);
    fflush(stderr);

    g_autofree char *fw = last_firmware_status();
    write_session("exited", "", fw);

    if (tee_thread) {
        /* Put the original stderr back on 1 and 2. That closes the pipe's
         * write end, so the tee thread drains what's left and stops. */
        dup2(echo_fd, STDOUT_FILENO);
        dup2(echo_fd, STDERR_FILENO);
        g_thread_join(tee_thread);
        tee_thread = NULL;
    }
}

void coppermine_log_set_dir(const char *path)
{
    g_free(requested_dir);
    requested_dir = (path && *path) ? g_strdup(path) : NULL;
}

void coppermine_log_init(void)
{
    const char *env = g_getenv("COPPERMINE_LOGS");
    const char *source = "default";

    if (requested_dir) {
        log_dir = g_strdup(requested_dir);
        source = "-logs_path";
    } else if (env && *env) {
        log_dir = g_strdup(env);
        source = "COPPERMINE_LOGS";
    }
    if (log_dir && g_mkdir_with_parents(log_dir, 0755) != 0) {
        fprintf(stderr, "coppermine_log: can't create %s (from %s), "
                "using the default folder\n", log_dir, source);
        g_free(log_dir);
        log_dir = NULL;
        source = "default";
    }
    if (!log_dir) {
        log_dir = g_build_filename(coppermine_settings_get_base_path(),
                                   "logs", NULL);
        g_mkdir_with_parents(log_dir, 0755);
    }
    emu_log_path = g_build_filename(log_dir, "coppermine.log", NULL);
    fw_log_path = g_build_filename(log_dir, "firmware.log", NULL);
    session_path = g_build_filename(log_dir, "last-session.json", NULL);

    rotate("coppermine.log", "coppermine.prev.log");
    rotate("firmware.log", "firmware.prev.log");
    rotate("gpu-trace.log", "gpu-trace.prev.log");
    rotate("gpu-trace-earlier.log", "gpu-trace-earlier.prev.log");
    rotate("last-session.json", "last-session.prev.json");

    fflush(stdout);
    fflush(stderr);

    if (stderr_is_usable()) {
        /* A console or a parent's pipe is attached: keep it, and copy
         * everything into the log through a pipe. */
        int fds[2];
        log_fd = open(emu_log_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY,
                      0644);
        echo_fd = dup(STDERR_FILENO);
#ifdef _WIN32
        int ok = _pipe(fds, 65536, _O_BINARY) == 0;
#else
        int ok = pipe(fds) == 0;
#endif
        if (ok && log_fd >= 0 && echo_fd >= 0) {
            dup2(fds[1], STDOUT_FILENO);
            dup2(fds[1], STDERR_FILENO);
            close(fds[1]);
            tee_thread = g_thread_new("coppermine-log", tee_main,
                               GINT_TO_POINTER(fds[0]));
        }
    } else {
        /* No console (a normal Windows launch): write straight to the
         * file, which also keeps every line if the process crashes. */
        FILE *f = fopen(emu_log_path, "w");
        if (f) {
            fclose(f);
        }
        if (!freopen(emu_log_path, "a", stdout) ||
            !freopen(emu_log_path, "a", stderr)) {
            /* Nowhere to log to; carry on without a log. */
        }
        log_fd = open(emu_log_path, O_WRONLY | O_APPEND | O_BINARY);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    iso_now(started, sizeof(started));
    write_session("running", "", NULL);
    install_crash_handlers();
    atexit(at_exit);

    fprintf(stderr, "coppermine_log: logs in %s (%s)\n", log_dir, source);
}

const char *coppermine_log_dir(void)
{
    return log_dir;
}

void coppermine_log_set_firmware_name(const char *name)
{
    g_free(fw_log_path);
    fw_log_path = name ? g_build_filename(log_dir, name, NULL) : NULL;
    g_strlcpy(fw_log_name, name ? name : "", sizeof(fw_log_name));
    write_session("running", "", NULL);
}

const char *coppermine_log_firmware_path(void)
{
    return fw_log_path;
}

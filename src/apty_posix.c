/* apty_posix.c - Linux and macOS: posix_openpt (no libutil), a new session and process group for
 * the program, exec errors reported through an O_CLOEXEC pipe, EIO from the master read as the end
 * of output, and the termios helpers. Links libc only. */
#ifndef _WIN32
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#define _XOPEN_SOURCE 700
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include "apty_internal.h"

extern char **environ;
#if !defined(__APPLE__)
extern int ptsname_r(int fd, char *buf, size_t len); /* glibc and musl declare it only under _GNU_SOURCE */
#endif

void *apty__sys_alloc(size_t n) { return malloc(n); }
void apty__sys_free(void *p) { free(p); }

const char *apty_backend_name(void) { return "posix"; }
int apty_backend_available(void) { return 1; }

struct apty_proc {
    int master;
    pid_t pid;
    int reaped, code, eof, exit_told;
};

/* ------------------------------------------------------------------ environment */

static size_t name_len(const char *e)
{
    size_t i = 0;
    while (e[i] && e[i] != '=') i++;
    return i;
}

static int named(char *const *list, size_t n, const char *e)
{
    size_t i, k = name_len(e), j;
    for (i = 0; i < n; i++) {
        if (name_len(list[i]) != k) continue;
        for (j = 0; j < k && list[i][j] == e[j]; j++) {}
        if (j == k) return 1;
    }
    return 0;
}

static char TERM_DEFAULT[] = "TERM=xterm-256color";
static char COLORTERM_DEFAULT[] = "COLORTERM=truecolor";

/* the program's environment, built before fork (no allocation in the child); entries point into
 * the caller's strings and this process's environment */
static char **env_list(const apty_spawn_opts *o, int *rc)
{
    size_t nuser = 0, nsys = 0, n = 0, i, keep;
    char **all, *defaults[2];
    defaults[0] = TERM_DEFAULT;
    defaults[1] = COLORTERM_DEFAULT;
    if (o->env)
        for (; o->env[nuser]; nuser++)
            if (o->env[nuser][0] == '=' || !o->env[nuser][name_len(o->env[nuser])]) {
                *rc = APTY_ERR_ARG;
                return 0;
            }
    if (o->env_mode == APTY_ENV_MERGE && environ)
        while (environ[nsys]) nsys++;
    all = (char **)apty__alloc((nuser + nsys + 3u) * sizeof *all);
    if (!all) {
        *rc = APTY_ERR_NOMEM;
        return 0;
    }
    for (i = 0; i < nuser; i++) /* the last of one name wins */
        if (!named((char *const *)o->env + i + 1, nuser - i - 1u, o->env[i])) all[n++] = (char *)o->env[i];
    for (i = 0; i < 2; i++)
        if (!named((char *const *)o->env, nuser, defaults[i])) all[n++] = defaults[i];
    keep = n;
    for (i = 0; i < nsys; i++)
        if (!named(all, keep, environ[i])) all[n++] = environ[i];
    all[n] = 0;
    return all;
}

/* ------------------------------------------------------------------ spawn */

static void set_cloexec(int fd) { fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC); }

static void close_from(int lo)
{
    long max = sysconf(_SC_OPEN_MAX);
    int fd;
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned)lo, ~0u, 0u) == 0) return;
#endif
    if (max < 0 || max > 65536) max = 65536;
    for (fd = lo; fd < max; fd++) close(fd);
}

static void report(int fd, int e)
{
    const char *b = (const char *)&e;
    size_t off = 0;
    while (off < sizeof e) {
        ssize_t n = write(fd, b + off, sizeof e - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += (size_t)n;
    }
    _exit(127);
}

/* the child: async-signal-safe calls only up to exec */
static void child(int master, int slave, int err, const char *cwd, char *const *argv, char **envp)
{
    static const int sigs[] = {SIGPIPE, SIGINT, SIGQUIT, SIGTERM, SIGTSTP, SIGCHLD, SIGHUP, SIGTTIN, SIGTTOU, SIGWINCH, SIGALRM,
                               SIGUSR1, SIGUSR2};
    struct sigaction sa;
    sigset_t none;
    unsigned i;
    APTY_MEMSET(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, 0);
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, 0);
    if (setsid() < 0) report(err, errno);
    if (ioctl(slave, TIOCSCTTY, 0) < 0) report(err, errno);
    if (err != 3) { /* the error pipe becomes fd 3, close-on-exec, the rest above 2 is closed */
        if (slave == 3) {
            slave = fcntl(slave, F_DUPFD, 4);
            if (slave < 0) report(err, errno);
        }
        if (master == 3) master = -1;
        if (dup2(err, 3) < 0) report(err, errno);
        err = 3;
        set_cloexec(3);
    }
    if (dup2(slave, 0) < 0 || dup2(slave, 1) < 0 || dup2(slave, 2) < 0) report(err, errno);
    for (i = 0; i < 3; i++) fcntl((int)i, F_SETFD, 0); /* dup2 onto itself keeps O_CLOEXEC */
    (void)master;
    close_from(4);
    if (cwd && chdir(cwd) < 0) report(err, errno);
    environ = envp;
    execvp(argv[0], argv);
    report(err, errno);
}

static int map_errno(int e)
{
    switch (e) {
    case ENOENT: case ENOTDIR: case ENAMETOOLONG: case ELOOP: return APTY_ERR_NOT_FOUND;
    case EACCES: case EPERM: return APTY_ERR_PERM;
    case ENOMEM: return APTY_ERR_NOMEM;
    default: return APTY_ERR_SPAWN;
    }
}

int apty_spawn(const apty_spawn_opts *o, apty_proc **out, int *os_error)
{
    apty_proc *p;
    char **envp, name[128];
    int master = -1, slave = -1, ep[2] = {-1, -1}, rc = APTY_ERR_IO, e = 0, got = 0;
    struct winsize ws;
    sigset_t all, old;
    pid_t pid;
    if (os_error) *os_error = 0;
    if (!out) return APTY_ERR_ARG;
    *out = 0;
    if (!o || !o->argv || !o->argv[0] || !o->argv[0][0] || o->flags ||
        (o->env_mode != APTY_ENV_MERGE && o->env_mode != APTY_ENV_REPLACE) || (!o->cols) != (!o->rows))
        return APTY_ERR_ARG;
    if (o->cols > APTY_MAX_DIM || o->rows > APTY_MAX_DIM) return APTY_ERR_LIMIT;
    p = (apty_proc *)apty__alloc(sizeof *p);
    if (!p) return APTY_ERR_NOMEM;
    APTY_MEMSET(p, 0, sizeof *p);
    envp = env_list(o, &rc);
    if (!envp) {
        apty__free(p);
        return rc;
    }
    rc = APTY_ERR_IO;
    master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) goto fail;
    set_cloexec(master);
    if (fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK) < 0 || grantpt(master) < 0 || unlockpt(master) < 0) goto fail;
#if defined(__APPLE__)
    if (ioctl(master, TIOCPTYGNAME, name) < 0) goto fail;
#else
    if (ptsname_r(master, name, sizeof name) != 0) goto fail;
#endif
    APTY_MEMSET(&ws, 0, sizeof ws);
    ws.ws_col = o->cols ? o->cols : 80;
    ws.ws_row = o->rows ? o->rows : 24;
    if (ioctl(master, TIOCSWINSZ, &ws) < 0) goto fail;
    /* opened here so the master never reads EIO before the child has the slave */
    slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave < 0) goto fail;
    if (pipe(ep) < 0) goto fail;
    set_cloexec(ep[0]);
    set_cloexec(ep[1]);
    sigfillset(&all);
    sigprocmask(SIG_SETMASK, &all, &old);
    pid = fork();
    if (pid == 0) child(master, slave, ep[1], o->cwd, (char *const *)o->argv, envp);
    e = errno;
    sigprocmask(SIG_SETMASK, &old, 0);
    if (pid < 0) {
        errno = e;
        goto fail;
    }
    close(slave);
    slave = -1;
    close(ep[1]);
    ep[1] = -1;
    while (got < (int)sizeof e) {
        ssize_t n = read(ep[0], (char *)&e + got, sizeof e - (size_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (int)n;
    }
    close(ep[0]);
    ep[0] = -1;
    apty__free(envp);
    envp = 0;
    if (got == (int)sizeof e) { /* exec or chdir failed: the child has exited with 127 */
        while (waitpid(pid, 0, 0) < 0 && errno == EINTR) {}
        close(master);
        apty__free(p);
        if (os_error) *os_error = e;
        return map_errno(e);
    }
    p->master = master;
    p->pid = pid;
    *out = p;
    return APTY_OK;
fail:
    e = errno;
    if (os_error) *os_error = e;
    if (master >= 0) close(master);
    if (slave >= 0) close(slave);
    if (ep[0] >= 0) close(ep[0]);
    if (ep[1] >= 0) close(ep[1]);
    apty__free(envp);
    apty__free(p);
    return e == ENOMEM ? APTY_ERR_NOMEM : rc;
}

/* ------------------------------------------------------------------ I/O */

static void reap(apty_proc *p, int block)
{
    int st = 0;
    pid_t r;
    if (p->reaped) return;
    do {
        r = waitpid(p->pid, &st, block ? 0 : WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == p->pid) {
        p->reaped = 1;
        p->code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    } else if (r < 0 && errno == ECHILD) { /* reaped elsewhere (SIGCHLD ignored): the code is lost */
        p->reaped = 1;
        p->code = -1;
    }
}

int apty_read(apty_proc *p, void *buf, size_t cap, size_t *got)
{
    ssize_t n;
    if (got) *got = 0;
    if (!p || !buf || !got || !cap) return APTY_ERR_ARG;
    if (p->eof) return APTY_EOF;
    n = read(p->master, buf, cap);
    if (n > 0) {
        *got = (size_t)n;
        return APTY_OK;
    }
    if (n == 0 || errno == EIO) { /* Linux: EIO once the last slave is closed */
        p->eof = 1;
        return APTY_EOF;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return APTY_WOULDBLOCK;
    return APTY_ERR_IO;
}

int apty_write(apty_proc *p, const void *buf, size_t len, size_t *done)
{
    const char *b = (const char *)buf;
    size_t off = 0;
    if (done) *done = 0;
    if (!p || (!buf && len)) return APTY_ERR_ARG;
    while (off < len) {
        ssize_t n = write(p->master, b + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pf;
            pf.fd = p->master;
            pf.events = POLLOUT;
            pf.revents = 0;
            if (poll(&pf, 1, -1) < 0 && errno != EINTR) break;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (done) *done = off;
        return errno == EIO ? APTY_ERR_STATE : APTY_ERR_IO;
    }
    if (done) *done = off;
    return off == len ? APTY_OK : APTY_ERR_IO;
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int poll_impl(apty_proc *p, int timeout_ms, unsigned *events, int with_in)
{
    struct pollfd pf[2];
    unsigned ev = 0;
    int r;
    if (events) *events = 0;
    if (!p || !events) return APTY_ERR_ARG;
    reap(p, 0);
    if (p->eof || (p->reaped && !p->exit_told)) timeout_ms = 0;
    pf[0].fd = p->master;
    pf[0].events = POLLIN;
    pf[0].revents = 0;
    pf[1].fd = 0;
    pf[1].events = POLLIN;
    pf[1].revents = 0;
    r = poll(pf, with_in ? 2u : 1u, timeout_ms);
    if (r < 0) return errno == EINTR ? APTY_TIMEOUT : APTY_ERR_IO; /* a signal handler ran */
    if (p->eof || (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) ev |= APTY_POLL_READ;
    if (with_in && (pf[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) ev |= APTY_POLL_STDIN;
    reap(p, 0);
    if (p->reaped) {
        ev |= APTY_POLL_EXIT;
        if (!p->exit_told) { /* the exit wakes the caller once */
            p->exit_told = 1;
            *events = ev;
            return APTY_OK;
        }
    }
    *events = ev;
    return ev & (APTY_POLL_READ | APTY_POLL_STDIN) ? APTY_OK : APTY_TIMEOUT;
}

int apty_poll(apty_proc *p, int timeout_ms, unsigned *events) { return poll_impl(p, timeout_ms, events, 0); }
int apty_poll_stdin(apty_proc *p, int timeout_ms, unsigned *events) { return poll_impl(p, timeout_ms, events, 1); }

int apty_resize(apty_proc *p, uint16_t cols, uint16_t rows)
{
    struct winsize ws;
    if (!p || !cols || !rows) return APTY_ERR_ARG;
    if (cols > APTY_MAX_DIM || rows > APTY_MAX_DIM) return APTY_ERR_LIMIT;
    APTY_MEMSET(&ws, 0, sizeof ws);
    ws.ws_col = cols;
    ws.ws_row = rows;
    return ioctl(p->master, TIOCSWINSZ, &ws) < 0 ? APTY_ERR_IO : APTY_OK;
}

static int group_signal(apty_proc *p, int sig)
{
    int a = kill(-p->pid, sig), b = p->reaped ? -1 : kill(p->pid, sig);
    if (a == 0 || b == 0) return APTY_OK;
    return errno == ESRCH ? APTY_ERR_STATE : APTY_ERR_IO;
}

int apty_signal(apty_proc *p, int sig)
{
    if (!p) return APTY_ERR_ARG;
    switch (sig) {
    case APTY_SIG_INT: return group_signal(p, SIGINT);
    case APTY_SIG_EOF: return apty_write(p, "\x04", 1, 0);
    case APTY_SIG_QUIT: return group_signal(p, SIGQUIT);
    case APTY_SIG_TERM: return group_signal(p, SIGTERM);
    case APTY_SIG_KILL: return group_signal(p, SIGKILL);
    case APTY_SIG_HUP: return group_signal(p, SIGHUP);
    case APTY_SIG_TSTP: return group_signal(p, SIGTSTP);
    default: return APTY_ERR_ARG;
    }
}

int apty_kill(apty_proc *p)
{
    int rc;
    if (!p) return APTY_ERR_ARG;
    rc = group_signal(p, SIGKILL);
    return rc == APTY_ERR_STATE ? APTY_OK : rc;
}

int apty_wait(apty_proc *p, int timeout_ms, int *exit_code)
{
    int64_t end;
    long nap = 1;
    if (exit_code) *exit_code = -1;
    if (!p) return APTY_ERR_ARG;
    if (timeout_ms < 0) reap(p, 1);
    end = now_ms() + (timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        reap(p, 0);
        if (p->reaped) break;
        if (now_ms() >= end) return APTY_TIMEOUT;
        {
            struct timespec t;
            t.tv_sec = 0;
            t.tv_nsec = nap * 1000000L;
            nanosleep(&t, 0);
            if (nap < 20) nap *= 2;
        }
    }
    if (exit_code) *exit_code = p->code;
    return APTY_OK;
}

void apty_close(apty_proc *p)
{
    if (!p) return;
    kill(-p->pid, SIGKILL);
    if (!p->reaped) kill(p->pid, SIGKILL);
    if (p->master >= 0) close(p->master);
    reap(p, 1);
    apty__free(p);
}

int64_t apty_pid(const apty_proc *p) { return p ? (int64_t)p->pid : -1; }

/* ------------------------------------------------------------------ this process's terminal */

typedef struct posix_tty {
    struct termios t;
    int valid;
} posix_tty;

typedef char apty__tty_fits[sizeof(posix_tty) <= sizeof(((apty_tty_state *)0)->opaque) ? 1 : -1];

int apty_tty_isatty(int which) { return which >= 0 && which <= 2 && isatty(which) ? 1 : 0; }

int apty_tty_size(uint16_t *cols, uint16_t *rows)
{
    static const int fds[3] = {1, 0, 2};
    struct winsize ws;
    int i;
    if (!cols || !rows) return APTY_ERR_ARG;
    for (i = 0; i < 3; i++) {
        if (ioctl(fds[i], TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
            *cols = ws.ws_col;
            *rows = ws.ws_row;
            return APTY_OK;
        }
    }
    return APTY_ERR_IO;
}

int apty_tty_enter_raw(apty_tty_state *saved)
{
    posix_tty s;
    struct termios r;
    if (!saved) return APTY_ERR_ARG;
    APTY_MEMSET(saved, 0, sizeof *saved);
    APTY_MEMSET(&s, 0, sizeof s);
    if (tcgetattr(0, &s.t) < 0) return APTY_ERR_IO;
    s.valid = 1;
    APTY_MEMCPY(saved->opaque, &s, sizeof s);
    r = s.t; /* what cfmakeraw does, spelled out */
    r.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    r.c_oflag &= ~(tcflag_t)OPOST;
    r.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    r.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    r.c_cflag |= CS8;
    r.c_cc[VMIN] = 1;
    r.c_cc[VTIME] = 0;
    return tcsetattr(0, TCSADRAIN, &r) < 0 ? APTY_ERR_IO : APTY_OK;
}

int apty_tty_restore(const apty_tty_state *saved)
{
    posix_tty s;
    if (!saved) return APTY_ERR_ARG;
    APTY_MEMCPY(&s, saved->opaque, sizeof s);
    if (!s.valid) return APTY_ERR_STATE;
    return tcsetattr(0, TCSADRAIN, &s.t) < 0 ? APTY_ERR_IO : APTY_OK;
}

#else
typedef int apty__posix_unused;
#endif

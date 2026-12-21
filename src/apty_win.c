/* apty_win.c - Windows: ConPTY (resolved from kernel32 at run time), a Job Object that ends the
 * whole tree, an overlapped named pipe read with one event (no thread, no busy loop), and the
 * console helpers. Links KERNEL32 and the C runtime only. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdlib.h>
#include "apty_internal.h"

#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef DISABLE_NEWLINE_AUTO_RETURN
#define DISABLE_NEWLINE_AUTO_RETURN 0x0008
#endif
#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif
#define PTA_PSEUDOCONSOLE ((DWORD_PTR)0x00020016u) /* ProcThreadAttributeValue(22, FALSE, TRUE, FALSE) */
#define PIPE_BUFFER 131072u
#define EXIT_KILLED 137u

typedef void *hpcon;
typedef HRESULT(WINAPI *create_pc_fn)(COORD, HANDLE, HANDLE, DWORD, hpcon *);
typedef HRESULT(WINAPI *resize_pc_fn)(hpcon, COORD);
typedef void(WINAPI *close_pc_fn)(hpcon);

static create_pc_fn p_create;
static resize_pc_fn p_resize;
static close_pc_fn p_close;
static volatile LONG g_loaded, g_seq;

void *apty__sys_alloc(size_t n) { return malloc(n); }
void apty__sys_free(void *p) { free(p); }

static int load_conpty(void)
{
    if (!g_loaded) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        if (k) {
            p_create = (create_pc_fn)(void (*)(void))GetProcAddress(k, "CreatePseudoConsole");
            p_resize = (resize_pc_fn)(void (*)(void))GetProcAddress(k, "ResizePseudoConsole");
            p_close = (close_pc_fn)(void (*)(void))GetProcAddress(k, "ClosePseudoConsole");
        }
        InterlockedExchange(&g_loaded, 1);
    }
    return p_create && p_resize && p_close;
}

const char *apty_backend_name(void) { return "conpty"; }
int apty_backend_available(void) { return load_conpty(); }

struct apty_proc {
    HANDLE process, job, out_read, in_write, read_event;
    hpcon pc;
    DWORD pid;
    OVERLAPPED ov;
    int pending, eof, exited, exit_told, code;
    DWORD rlen, roff;
    unsigned char rbuf[65536];
};

/* ------------------------------------------------------------------ strings */

static wchar_t *widen(const char *s, int *rc)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, 0, 0);
    wchar_t *w;
    if (n <= 0) {
        *rc = APTY_ERR_ARG;
        return 0;
    }
    w = (wchar_t *)apty__alloc((size_t)n * sizeof(wchar_t));
    if (!w) {
        *rc = APTY_ERR_NOMEM;
        return 0;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
    return w;
}

static size_t wlen(const wchar_t *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* the command line by the rules of CommandLineToArgvW: quotes only where needed, backslashes doubled
 * before a quote and at the end of a quoted argument */
static char *command_line(const char *const *argv)
{
    size_t cap = 1, i;
    char *out, *o;
    for (i = 0; argv[i]; i++) cap += 2u * apty__strlen(argv[i]) + 3u;
    out = (char *)apty__alloc(cap);
    if (!out) return 0;
    o = out;
    for (i = 0; argv[i]; i++) {
        const char *a = argv[i];
        int quote = *a == 0;
        size_t j;
        for (j = 0; a[j]; j++)
            if (a[j] == ' ' || a[j] == '\t' || a[j] == '\n' || a[j] == '\v' || a[j] == '"') quote = 1;
        if (i) *o++ = ' ';
        if (i == 0) { /* the program: CreateProcessW looks up paths with backslashes only */
            if (quote) *o++ = '"';
            while (*a) {
                *o++ = *a == '/' ? '\\' : *a;
                a++;
            }
            if (quote) *o++ = '"';
            continue;
        }
        if (!quote) {
            while (*a) *o++ = *a++;
            continue;
        }
        *o++ = '"';
        for (;;) {
            size_t bs = 0;
            while (*a == '\\') {
                a++;
                bs++;
            }
            if (*a == 0) {
                while (bs--) {
                    *o++ = '\\';
                    *o++ = '\\';
                }
                break;
            }
            if (*a == '"') {
                bs = bs * 2u + 1u;
            }
            while (bs--) *o++ = '\\';
            *o++ = *a++;
        }
        *o++ = '"';
    }
    *o = 0;
    return out;
}

/* ------------------------------------------------------------------ environment */

static size_t env_name_len(const wchar_t *e)
{
    size_t i = 1;
    while (e[i] && e[i] != L'=') i++;
    return i;
}

/* names compare as Windows compares them: ordinal, case folded by the system's table (CompareStringOrdinal,
 * KERNEL32), the same for finding the last of one name, the defaults, merging and sorting the block */
static int env_cmp_name(const wchar_t *a, size_t na, const wchar_t *b, size_t nb)
{
    int r = CompareStringOrdinal(a, na > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)na, b, nb > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)nb, TRUE);
    return r - CSTR_EQUAL; /* CSTR_LESS_THAN, CSTR_EQUAL, CSTR_GREATER_THAN: -1, 0, 1 */
}

static int env_sort(const void *a, const void *b)
{
    const wchar_t *x = *(const wchar_t *const *)a, *y = *(const wchar_t *const *)b;
    return env_cmp_name(x, env_name_len(x), y, env_name_len(y));
}

static int env_named(const wchar_t *const *list, size_t n, const wchar_t *e)
{
    size_t i, ne = env_name_len(e);
    for (i = 0; i < n; i++)
        if (env_cmp_name(list[i], env_name_len(list[i]), e, ne) == 0) return 1;
    return 0;
}

static const wchar_t TERM_DEFAULT[] = L"TERM=xterm-256color";
static const wchar_t COLORTERM_DEFAULT[] = L"COLORTERM=truecolor";

/* the CREATE_UNICODE_ENVIRONMENT block, sorted by name without regard to case (Unicode, ordinal) */
static wchar_t *env_block(const apty_spawn_opts *o, int *rc)
{
    wchar_t **user = 0, *sys = 0, *block = 0;
    const wchar_t **all = 0;
    size_t nuser = 0, nsys = 0, nall = 0, i, total = 1;
    const wchar_t *defaults[2];
    defaults[0] = TERM_DEFAULT;
    defaults[1] = COLORTERM_DEFAULT;
    *rc = APTY_ERR_NOMEM;
    if (o->env) {
        while (o->env[nuser]) nuser++;
        user = (wchar_t **)apty__alloc((nuser + 1u) * sizeof *user);
        if (!user) return 0;
        for (i = 0; i < nuser; i++) user[i] = 0;
        for (i = 0; i < nuser; i++) {
            const char *eq = o->env[i];
            if (!*eq) eq = 0;
            else
                for (eq++; *eq && *eq != '='; eq++) {}
            if (!eq || !*eq) {
                *rc = APTY_ERR_ARG;
                goto done;
            }
            user[i] = widen(o->env[i], rc);
            if (!user[i]) goto done;
        }
    }
    if (o->env_mode == APTY_ENV_MERGE) {
        const wchar_t *e;
        sys = GetEnvironmentStringsW();
        if (sys)
            for (e = sys; *e; e += wlen(e) + 1u) nsys++;
    }
    all = (const wchar_t **)apty__alloc((nsys + nuser + 3u) * sizeof *all);
    if (!all) goto done;
    for (i = 0; i < nuser; i++) /* the last of one name wins */
        if (!env_named((const wchar_t *const *)user + i + 1, nuser - i - 1u, user[i])) all[nall++] = user[i];
    for (i = 0; i < 2; i++)
        if (!env_named((const wchar_t *const *)user, nuser, defaults[i])) all[nall++] = defaults[i];
    if (sys) {
        const wchar_t *e;
        size_t keep = nall;
        for (e = sys; *e; e += wlen(e) + 1u)
            if (!env_named(all, keep, e)) all[nall++] = e;
    }
    qsort((void *)all, nall, sizeof *all, env_sort);
    for (i = 0; i < nall; i++) total += wlen(all[i]) + 1u;
    if (nall == 0) total = 2;
    block = (wchar_t *)apty__alloc(total * sizeof(wchar_t));
    if (block) {
        wchar_t *w = block;
        for (i = 0; i < nall; i++) {
            size_t k = wlen(all[i]) + 1u;
            APTY_MEMCPY(w, all[i], k * sizeof(wchar_t));
            w += k;
        }
        if (nall == 0) *w++ = 0;
        *w = 0;
        *rc = APTY_OK;
    }
done:
    if (sys) FreeEnvironmentStringsW(sys);
    apty__free((void *)all);
    if (user)
        for (i = 0; i < nuser; i++) apty__free(user[i]);
    apty__free(user);
    return block;
}

/* ------------------------------------------------------------------ spawn */

static int map_error(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_DIRECTORY: case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME: case ERROR_INVALID_DRIVE:
        return APTY_ERR_NOT_FOUND;
    case ERROR_ACCESS_DENIED: case ERROR_ELEVATION_REQUIRED:
        return APTY_ERR_PERM;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY:
        return APTY_ERR_NOMEM;
    default:
        return APTY_ERR_SPAWN;
    }
}

static wchar_t *put_dec(wchar_t *w, unsigned long v)
{
    wchar_t t[12];
    int n = 0;
    do {
        t[n++] = (wchar_t)(L'0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n) *w++ = t[--n];
    return w;
}

static void close_h(HANDLE *h)
{
    if (*h && *h != INVALID_HANDLE_VALUE) CloseHandle(*h);
    *h = 0;
}

static int start_read(apty_proc *p);

int apty_spawn(const apty_spawn_opts *o, apty_proc **out, int *os_error)
{
    apty_proc *p = 0;
    char *cmd8 = 0;
    wchar_t *cmd = 0, *cwd = 0, *env = 0, name[64], *w;
    HANDLE in_read = 0, out_write = 0;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = 0;
    SIZE_T attr_size = 0;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
    COORD size;
    DWORD err = 0;
    int rc = APTY_ERR_NOMEM, cols, rows;
    if (os_error) *os_error = 0;
    if (!out) return APTY_ERR_ARG;
    *out = 0;
    if (!o || !o->argv || !o->argv[0] || !o->argv[0][0] || o->flags ||
        (o->env_mode != APTY_ENV_MERGE && o->env_mode != APTY_ENV_REPLACE) || (!o->cols) != (!o->rows))
        return APTY_ERR_ARG;
    cols = o->cols ? o->cols : 80;
    rows = o->rows ? o->rows : 24;
    if (cols > (int)APTY_MAX_DIM || rows > (int)APTY_MAX_DIM) return APTY_ERR_LIMIT;
    if (!load_conpty()) return APTY_ERR_UNSUPPORTED;
    p = (apty_proc *)apty__alloc(sizeof *p);
    if (!p) return APTY_ERR_NOMEM;
    APTY_MEMSET(p, 0, sizeof *p);
    cmd8 = command_line(o->argv);
    if (!cmd8) goto fail;
    cmd = widen(cmd8, &rc);
    if (!cmd) goto fail;
    if (wlen(cmd) >= 32767u) {
        rc = APTY_ERR_LIMIT;
        goto fail;
    }
    if (o->cwd && !(cwd = widen(o->cwd, &rc))) goto fail;
    env = env_block(o, &rc);
    if (!env) goto fail;
    if (!InitializeProcThreadAttributeList(0, 1, 0, &attr_size) && GetLastError() != ERROR_INSUFFICIENT_BUFFER) goto io;
    attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)apty__alloc(attr_size);
    rc = APTY_ERR_NOMEM;
    if (!attrs) goto fail;
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size)) {
        apty__free(attrs);
        attrs = 0;
        goto io;
    }
    /* output: \\.\pipe\acuens_pty_out_<pid>_<seq>, read overlapped by us, written by conhost */
    w = name;
    APTY_MEMCPY(w, L"\\\\.\\pipe\\acuens_pty_out_", 24u * sizeof(wchar_t));
    w = put_dec(w + 24, GetCurrentProcessId());
    *w++ = L'_';
    w = put_dec(w, (unsigned long)InterlockedIncrement(&g_seq));
    *w = 0;
    p->out_read = CreateNamedPipeW(name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, PIPE_BUFFER, 0, 0);
    if (p->out_read == INVALID_HANDLE_VALUE) {
        p->out_read = 0;
        goto io;
    }
    out_write = CreateFileW(name, GENERIC_WRITE, 0, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (out_write == INVALID_HANDLE_VALUE) {
        out_write = 0;
        goto io;
    }
    if (!CreatePipe(&in_read, &p->in_write, 0, 0)) goto io;
    p->read_event = CreateEventW(0, TRUE, FALSE, 0);
    if (!p->read_event) goto io;
    size.X = (SHORT)cols;
    size.Y = (SHORT)rows;
    if (FAILED(p_create(size, in_read, out_write, 0, &p->pc))) {
        p->pc = 0;
        goto io;
    }
    /* the Job Object: everything in it dies when it is closed, and nothing may leave it */
    p->job = CreateJobObjectW(0, 0);
    if (!p->job) goto io;
    APTY_MEMSET(&lim, 0, sizeof lim);
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &lim, sizeof lim)) goto io;
    if (!UpdateProcThreadAttribute(attrs, 0, PTA_PSEUDOCONSOLE, p->pc, sizeof p->pc, 0, 0)) goto io;
    APTY_MEMSET(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = attrs;
    /* explicit invalid handles: never this process's redirected stdin / stdout */
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = INVALID_HANDLE_VALUE;
    APTY_MEMSET(&pi, 0, sizeof pi);
    if (!CreateProcessW(0, cmd, 0, 0, FALSE, CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, env, cwd,
                        &si.StartupInfo, &pi)) {
        err = GetLastError();
        rc = map_error(err);
        goto fail;
    }
    /* into the job before its first instruction: no grandchild can be born outside it */
    if (!AssignProcessToJobObject(p->job, pi.hProcess)) {
        err = GetLastError();
        TerminateProcess(pi.hProcess, EXIT_KILLED);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        rc = APTY_ERR_SPAWN;
        goto fail;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->process = pi.hProcess;
    p->pid = pi.dwProcessId;
    close_h(&in_read); /* conhost holds its own: our copies would hide the end of the output */
    close_h(&out_write);
    DeleteProcThreadAttributeList(attrs);
    apty__free(attrs);
    apty__free(env);
    apty__free(cwd);
    apty__free(cmd);
    apty__free(cmd8);
    start_read(p);
    *out = p;
    return APTY_OK;
io:
    err = GetLastError();
    rc = APTY_ERR_IO;
fail:
    if (os_error) *os_error = (int)err;
    close_h(&in_read);
    close_h(&out_write);
    close_h(&p->out_read);
    close_h(&p->in_write);
    if (p->pc) p_close(p->pc);
    close_h(&p->job);
    close_h(&p->read_event);
    if (attrs) {
        DeleteProcThreadAttributeList(attrs);
        apty__free(attrs);
    }
    apty__free(env);
    apty__free(cwd);
    apty__free(cmd);
    apty__free(cmd8);
    apty__free(p);
    return rc;
}

/* ------------------------------------------------------------------ I/O */

static int broken(DWORD e) { return e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA || e == ERROR_OPERATION_ABORTED; }

static int start_read(apty_proc *p)
{
    DWORD n = 0, e;
    if (p->eof || p->pending || !p->out_read) return APTY_OK;
    p->roff = p->rlen = 0;
    APTY_MEMSET(&p->ov, 0, sizeof p->ov);
    p->ov.hEvent = p->read_event;
    if (ReadFile(p->out_read, p->rbuf, (DWORD)sizeof p->rbuf, &n, &p->ov)) {
        p->rlen = n;
        return APTY_OK;
    }
    e = GetLastError();
    if (e == ERROR_IO_PENDING) {
        p->pending = 1;
        return APTY_OK;
    }
    if (broken(e)) {
        p->eof = 1;
        return APTY_OK;
    }
    return APTY_ERR_IO;
}

static int has_exited(apty_proc *p)
{
    if (!p->exited && WaitForSingleObject(p->process, 0) == WAIT_OBJECT_0) {
        DWORD c = 0;
        GetExitCodeProcess(p->process, &c);
        p->code = (int)c;
        p->exited = 1;
    }
    return p->exited;
}

/* ConPTY keeps its output open after the program exits until the pseudo console is closed: with
 * the program gone and our read waiting on an empty pipe, close it; conhost paints its last frame
 * into the pipe and exits, and the read ends. On Windows 10 1809 to Windows 11 23H2
 * ClosePseudoConsole waits for conhost, which needs room for that frame: our pending 64 KiB
 * overlapped read and the pipe's 128 KiB buffer, 192 KiB in all, always more than one frame of the
 * largest screen ConPTY paints here. From Windows 11 24H2 (build 26100) it returns at once. */
static int drain_if_exited(apty_proc *p)
{
    if (p->pc && p->pending && has_exited(p)) {
        p_close(p->pc);
        p->pc = 0;
        return 1;
    }
    return 0;
}

/* completes the read in flight if it is done: 1 data or EOF ready, 0 still waiting, < 0 error */
static int collect(apty_proc *p)
{
    DWORD n = 0, e;
    if (!p->pending) return 1;
    if (GetOverlappedResult(p->out_read, &p->ov, &n, FALSE)) {
        p->pending = 0;
        p->rlen = n;
        p->roff = 0;
        return 1;
    }
    e = GetLastError();
    if (e == ERROR_IO_INCOMPLETE) return 0;
    p->pending = 0;
    if (broken(e)) {
        p->eof = 1;
        return 1;
    }
    return APTY_ERR_IO;
}

int apty_read(apty_proc *p, void *buf, size_t cap, size_t *got)
{
    int i, r;
    if (got) *got = 0;
    if (!p || !buf || !got || !cap) return APTY_ERR_ARG;
    for (i = 0; i < 8; i++) {
        if (p->roff < p->rlen) {
            size_t k = p->rlen - p->roff;
            if (k > cap) k = cap;
            APTY_MEMCPY(buf, p->rbuf + p->roff, k);
            p->roff += (DWORD)k;
            *got = k;
            if (p->roff == p->rlen) start_read(p);
            return APTY_OK;
        }
        if (p->eof) return APTY_EOF;
        if (!p->pending) {
            r = start_read(p);
            if (r) return r;
            continue;
        }
        r = collect(p);
        if (r < 0) return r;
        if (r == 0) {
            if (!drain_if_exited(p)) return APTY_WOULDBLOCK;
            r = collect(p); /* conhost has exited: the read is complete now */
            if (r < 0) return r;
        }
        if (r == 1 && !p->eof && p->rlen == 0) start_read(p);
    }
    return APTY_WOULDBLOCK;
}

int apty_write(apty_proc *p, const void *buf, size_t len, size_t *done)
{
    const unsigned char *b = (const unsigned char *)buf;
    size_t off = 0;
    if (done) *done = 0;
    if (!p || (!buf && len)) return APTY_ERR_ARG;
    if (!p->in_write) return APTY_ERR_STATE;
    while (off < len) {
        DWORD n = 0, want = (DWORD)(len - off > 1048576u ? 1048576u : len - off);
        if (!WriteFile(p->in_write, b + off, want, &n, 0)) {
            if (done) *done = off;
            return broken(GetLastError()) ? APTY_ERR_STATE : APTY_ERR_IO;
        }
        off += n;
    }
    if (done) *done = off;
    return APTY_OK;
}

/* brings the read up to date (completes it, restarts it, drains after the exit): the events now */
static int settle(apty_proc *p, unsigned *ev)
{
    int i, c;
    for (i = 0; i < 4 && p->roff >= p->rlen && !p->eof; i++) {
        if (!p->pending) {
            c = start_read(p);
            if (c) return c;
            continue;
        }
        c = collect(p);
        if (c == 0 && drain_if_exited(p)) c = collect(p);
        if (c < 0) return c;
        if (c == 0) break;
    }
    if (p->roff < p->rlen || p->eof) *ev |= APTY_POLL_READ;
    if (has_exited(p)) *ev |= APTY_POLL_EXIT;
    return APTY_OK;
}

/* this process's stdin: 1 when it has something now; *kind 1 a console to wait on, 2 a pipe to look at */
static int stdin_ready(HANDLE in, int *kind)
{
    DWORD n = 0, m;
    *kind = 0;
    if (!in || in == INVALID_HANDLE_VALUE) return 1;
    if (GetConsoleMode(in, &m)) {
        *kind = 1;
        return GetNumberOfConsoleInputEvents(in, &n) && n > 0;
    }
    if (GetFileType(in) == FILE_TYPE_PIPE) {
        *kind = 2;
        return !PeekNamedPipe(in, 0, 0, 0, &n, 0) || n > 0;
    }
    return 1;
}

static int poll_impl(apty_proc *p, int timeout_ms, unsigned *events, int with_in)
{
    HANDLE h[3], in = with_in ? GetStdHandle(STD_INPUT_HANDLE) : 0;
    DWORD start = GetTickCount(), n, r, wait;
    unsigned ev;
    int kind = 0, rc;
    if (events) *events = 0;
    if (!p || !events) return APTY_ERR_ARG;
    for (;;) {
        int wake;
        ev = 0;
        rc = settle(p, &ev);
        if (rc) return rc;
        if (with_in && stdin_ready(in, &kind)) ev |= APTY_POLL_STDIN;
        wake = (ev & (APTY_POLL_READ | APTY_POLL_STDIN)) != 0;
        if ((ev & APTY_POLL_EXIT) && !p->exit_told) { /* the exit wakes the caller once */
            p->exit_told = 1;
            wake = 1;
        }
        if (wake) {
            *events = ev;
            return APTY_OK;
        }
        wait = INFINITE;
        if (timeout_ms >= 0) {
            DWORD spent = GetTickCount() - start;
            if (spent >= (DWORD)timeout_ms) return APTY_TIMEOUT;
            wait = (DWORD)timeout_ms - spent;
        }
        n = 0;
        if (p->pending) h[n++] = p->read_event;
        if (!p->exited) h[n++] = p->process;
        if (kind == 1) h[n++] = in;
        if (kind == 2 && wait > 10) wait = 10;
        if (n == 0) return APTY_TIMEOUT; /* not reached: settle leaves a read in flight or data */
        r = WaitForMultipleObjects(n, h, FALSE, wait);
        if (r == WAIT_FAILED) return APTY_ERR_IO;
    }
}

int apty_poll(apty_proc *p, int timeout_ms, unsigned *events) { return poll_impl(p, timeout_ms, events, 0); }
int apty_poll_stdin(apty_proc *p, int timeout_ms, unsigned *events) { return poll_impl(p, timeout_ms, events, 1); }

int apty_resize(apty_proc *p, uint16_t cols, uint16_t rows)
{
    COORD size;
    if (!p || !cols || !rows) return APTY_ERR_ARG;
    if (cols > APTY_MAX_DIM || rows > APTY_MAX_DIM) return APTY_ERR_LIMIT;
    if (!p->pc) return APTY_ERR_STATE;
    size.X = (SHORT)cols;
    size.Y = (SHORT)rows;
    return FAILED(p_resize(p->pc, size)) ? APTY_ERR_IO : APTY_OK;
}

int apty_kill(apty_proc *p)
{
    if (!p) return APTY_ERR_ARG;
    if (!TerminateJobObject(p->job, EXIT_KILLED)) return APTY_ERR_IO;
    return APTY_OK;
}

int apty_signal(apty_proc *p, int sig)
{
    if (!p) return APTY_ERR_ARG;
    switch (sig) {
    case APTY_SIG_INT: return apty_write(p, "\x03", 1, 0);
    case APTY_SIG_EOF: return apty_write(p, "\x04", 1, 0);
    case APTY_SIG_TERM: case APTY_SIG_KILL: case APTY_SIG_HUP: return apty_kill(p);
    case APTY_SIG_QUIT: case APTY_SIG_TSTP: return APTY_ERR_UNSUPPORTED;
    default: return APTY_ERR_ARG;
    }
}

int apty_wait(apty_proc *p, int timeout_ms, int *exit_code)
{
    DWORD r;
    if (exit_code) *exit_code = -1;
    if (!p) return APTY_ERR_ARG;
    if (!p->exited) {
        r = WaitForSingleObject(p->process, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        if (r == WAIT_TIMEOUT) return APTY_TIMEOUT;
        if (r != WAIT_OBJECT_0) return APTY_ERR_IO;
        has_exited(p);
    }
    if (exit_code) *exit_code = p->code;
    return APTY_OK;
}

/* the order matters (a full pipe must never hang ClosePseudoConsole): end the tree, cancel our read,
 * close our ends of both pipes so conhost's writes fail at once, then close the pseudo console */
void apty_close(apty_proc *p)
{
    DWORD n;
    if (!p) return;
    if (p->job) TerminateJobObject(p->job, EXIT_KILLED);
    if (p->pending) {
        CancelIoEx(p->out_read, &p->ov);
        GetOverlappedResult(p->out_read, &p->ov, &n, TRUE);
        p->pending = 0;
    }
    close_h(&p->out_read);
    close_h(&p->in_write);
    if (p->pc) p_close(p->pc);
    p->pc = 0;
    close_h(&p->job);
    close_h(&p->process);
    close_h(&p->read_event);
    apty__free(p);
}

int64_t apty_pid(const apty_proc *p) { return p ? (int64_t)p->pid : -1; }

/* ------------------------------------------------------------------ this process's console */

typedef struct win_tty {
    DWORD in_mode, out_mode;
    UINT in_cp, out_cp;
    int have_in, have_out, valid;
} win_tty;

typedef char apty__tty_fits[sizeof(win_tty) <= sizeof(((apty_tty_state *)0)->opaque) ? 1 : -1];

static HANDLE std_handle(int which)
{
    return GetStdHandle(which == 0 ? STD_INPUT_HANDLE : which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
}

int apty_tty_isatty(int which)
{
    HANDLE h;
    DWORD m;
    if (which < 0 || which > 2) return 0;
    h = std_handle(which);
    return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &m) ? 1 : 0;
}

int apty_tty_size(uint16_t *cols, uint16_t *rows)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    int i;
    if (!cols || !rows) return APTY_ERR_ARG;
    for (i = 1; i <= 2; i++) {
        HANDLE h = std_handle(i);
        if (h && h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &info)) {
            *cols = (uint16_t)(info.srWindow.Right - info.srWindow.Left + 1);
            *rows = (uint16_t)(info.srWindow.Bottom - info.srWindow.Top + 1);
            return APTY_OK;
        }
    }
    return APTY_ERR_IO;
}

int apty_tty_enter_raw(apty_tty_state *saved)
{
    win_tty t;
    HANDLE in = std_handle(0), out = std_handle(1);
    if (!saved) return APTY_ERR_ARG;
    APTY_MEMSET(saved, 0, sizeof *saved);
    APTY_MEMSET(&t, 0, sizeof t);
    t.have_in = in && in != INVALID_HANDLE_VALUE && GetConsoleMode(in, &t.in_mode);
    t.have_out = out && out != INVALID_HANDLE_VALUE && GetConsoleMode(out, &t.out_mode);
    if (!t.have_in && !t.have_out) return APTY_ERR_IO;
    t.in_cp = GetConsoleCP();
    t.out_cp = GetConsoleOutputCP();
    t.valid = 1;
    APTY_MEMCPY(saved->opaque, &t, sizeof t);
    if (t.have_in)
        SetConsoleMode(in, (t.in_mode & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) | ENABLE_VIRTUAL_TERMINAL_INPUT);
    if (t.have_out) SetConsoleMode(out, t.out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN);
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
    return APTY_OK;
}

int apty_tty_restore(const apty_tty_state *saved)
{
    win_tty t;
    if (!saved) return APTY_ERR_ARG;
    APTY_MEMCPY(&t, saved->opaque, sizeof t);
    if (!t.valid) return APTY_ERR_STATE;
    if (t.have_in) SetConsoleMode(std_handle(0), t.in_mode);
    if (t.have_out) SetConsoleMode(std_handle(1), t.out_mode);
    if (t.in_cp) SetConsoleCP(t.in_cp);
    if (t.out_cp) SetConsoleOutputCP(t.out_cp);
    return APTY_OK;
}

#else
typedef int apty__win_unused;
#endif

/* embed_test.c - acuens/pty from the outside: include/acuens_pty.h and libacuens_pty.a only. A
 * screen fed by hand, then a real program on a pseudo terminal read back through a screen. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "acuens_pty.h"

static int fails;

static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("embed_test: FAIL %s\n", what);
    }
}

static void reply(void *user, const char *data, size_t len)
{
    apty_proc *p = *(apty_proc **)user;
    if (p) apty_write(p, data, len, 0);
}

int main(void)
{
    apty_screen *s = 0;
    apty_screen_opts so;
    apty_spawn_opts po;
    apty_proc *p = 0;
    apty_cursor c;
    char *text = 0, buf[4096];
    size_t len = 0, got;
    int code = -1, rc, rounds;
    unsigned ev;
#ifdef _WIN32
    const char *argv[] = {"cmd.exe", "/d", "/c", "echo embed-ok", 0};
#else
    const char *argv[] = {"/bin/sh", "-c", "echo embed-ok", 0};
#endif
    memset(&so, 0, sizeof so);
    so.cols = 40;
    so.rows = 6;
    so.reply = reply;
    so.user = &p;
    check(apty_screen_new(&so, &s) == APTY_OK, "apty_screen_new");
    if (!s) return 1;
    {
        static const char in[] = "\x1b[1;32mgreen\x1b[0m \xe4\xb8\xad\r\n";
        apty_screen_feed(s, in, strlen(in));
    }
    apty_screen_cursor(s, &c);
    check(c.x == 0 && c.y == 1 && apty_screen_row(s, 0)[0].fg == APTY_COLOR_INDEX(2) &&
              (apty_screen_row(s, 0)[6].attrs & APTY_ATTR_WIDE_LEAD),
          "colors, a wide character, the cursor");
    apty_screen_feed(s, "\x1b[2J\x1b[H", 7);

    memset(&po, 0, sizeof po);
    po.argv = argv;
    po.cols = 40;
    po.rows = 6;
    rc = apty_spawn(&po, &p, 0);
    check(rc == APTY_OK, apty_strerror(rc));
    if (rc == APTY_OK) {
        for (rounds = 0; rounds < 300; rounds++) {
            rc = apty_poll(p, 100, &ev);
            while ((rc = apty_read(p, buf, sizeof buf, &got)) == APTY_OK) apty_screen_feed(s, buf, got);
            if (rc == APTY_EOF) break;
        }
        check(rc == APTY_EOF, "the output ends");
        check(apty_wait(p, 10000, &code) == APTY_OK && code == 0, "exit code 0");
        check(apty_screen_dump_text(s, 0, &text, &len) == APTY_OK && text && strstr(text, "embed-ok") != 0, "the program's output on the screen");
        apty_free(text);
        apty_close(p);
    }
    apty_screen_free(s);
    if (fails) return 1;
    printf("embed_test: PASS (acuens_pty.h + libacuens_pty.a only: a screen, and %s through %s, %s backend)\n", argv[0], "a pseudo terminal",
           apty_backend_name());
    return 0;
}

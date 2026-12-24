# acuens/pty

纯 C99、零第三方代码的伪终端与进程树管控库，外加 VT100 / xterm 解析器与虚拟屏幕。一个静态库、一个头文件、
一个约 75 KB（macOS 约 100 KB）的命令行程序；解析器与屏幕另编为约 23 KB、零导入的 WebAssembly 模块。

它是 Acuens 终端栈（`pty -> sh -> term`）的最底层，也是 acuens/files、acuens/ssh、acuens/dock、acuens/vm
内嵌终端以及浏览器 Web 终端共用的引擎。

| 层 | 内容 | 位置 |
|---|---|---|
| 0 | 在伪终端上运行程序：Windows ConPTY（运行时动态解析），子进程挂入带 `KILL_ON_JOB_CLOSE` 的 Job Object，重叠 I/O 命名管道加单一事件（零线程、零轮询）；Linux 与 macOS 用 `posix_openpt`（不链接 libutil），新会话与进程组，exec 失败经 `O_CLOEXEC` 管道精确回传，`EIO` 统一视为输出结束 | `src/apty_win.c`、`src/apty_posix.c` |
| 0 | 本进程所在终端：输入输出原始模式（Windows 下 VT 输入输出与 UTF-8 代码页）、终端尺寸 | 同上 |
| 1 | Paul Williams DEC VT500 状态机，严格流式 UTF-8，16 组 CSI 参数（含 `:` 子参数），OSC 4 KiB 上限 | `src/apty_vt.c` |
| 1 | xterm 屏幕：SGR 16 / 256 / 24 位真彩色（`;` 与 `:` 两种语法）、中日韩宽字符与 Emoji 双格、滚动区、备用屏（`?47`、`?1047`、`?1049`）、`?2026` 同步输出、鼠标与括号粘贴模式、OSC 0 / 2 / 7 / 8 / 52、DSR / DA 应答、滚动回溯环、脏行追踪 | `src/apty_screen.c`、`src/apty_wcwidth.c` |

第 1 层不做任何系统调用，喂入字节时零堆分配；同一份源码直接编成 wasm32 模块（`build/acuens-pty-vt.wasm`，0 导入）。

## 构建

```sh
./build.sh              # 构建、WASM、测试、基准、审计
./build.sh build        # build/acuens-pty 与 build/libacuens_pty.a
./build.sh wasm         # build/acuens-pty-vt.wasm（clang --target=wasm32 -nostdlib）
CC=clang ./build.sh     # 用 Clang 再来一遍
```

Windows 需要 MinGW-w64 GCC 或 Clang（MSYS2 或 Git Bash），运行 ConPTY 需 Windows 10 1809 及以上；程序只链接
KERNEL32 与 UCRT。Linux 只依赖 libc.so.6（glibc 2.34），PIE、完整 RELRO、NX。macOS 12 及以上只依赖
libSystem。测试与审计用 Python 3，WASM 测试用 node 或 bun。`build.sh` 不安装任何东西。

## 命令行

```sh
acuens-pty run -- vim notes.txt                       # 直通当前终端（--raw：原始模式）
acuens-pty exec --send 'ls\r' --wait '$ ' --json -- bash   # 无头运行：屏幕以 JSON 输出
acuens-pty exec --timeout-ms 5000 --json -- python3 -i   # 超时后结束整棵进程树
printf '\033[31mred\033[0m' | acuens-pty render --json     # 让字节流经过虚拟屏幕
acuens-pty info --json | acuens-pty --selftest | acuens-pty --bench
```

带 `--json` 时，每个命令都在 stdout 输出恰好一个 JSON 对象（`"schema": "acuens-pty/1"`），stderr 为空，失败时也一样。
退出码：0 完成，1 失败或超时，2 参数错误（不带 `--json` 的 `run` 以被运行程序的退出码退出，`--timeout-ms` 超时为 124）。

## 库

```c
#include "acuens_pty.h"

const char *argv[] = {"bash", "-l", 0};
apty_spawn_opts o = {0};
apty_proc *p;
apty_screen *s;
o.argv = argv;
o.cols = 120;
o.rows = 40;
apty_spawn(&o, &p, 0);
apty_screen_new(0, &s);                     /* 不指定则为 80 x 24 */
for (;;) {
    char buf[4096];
    size_t got;
    unsigned ev;
    int rc;
    apty_poll(p, -1, &ev);
    while ((rc = apty_read(p, buf, sizeof buf, &got)) == APTY_OK) apty_screen_feed(s, buf, got);
    if (rc == APTY_EOF) break;
}
apty_close(p);                              /* 进程树里剩下的一并结束 */
```

每行是 16 字节 `apty_cell`（码点、前景色、背景色、属性、超链接）的数组；`apty_screen_is_dirty` 与
`apty_screen_row_gen` 告诉渲染器哪些行变了；`apty_screen_dump_text` 导出干净的 UTF-8 文本。程序发来的查询
（光标位置、设备属性）的应答经 `reply` 回调交出，用 `apty_write` 写回即可。

## WebAssembly

```js
const { exports: w } = await WebAssembly.instantiate(bytes, {});   // 零导入
const h = w.apty_wasm_screen_new(80, 24, 1000);
// 把字节拷进 w.apty_wasm_alloc(n)，再调用 w.apty_wasm_feed(h, ptr, n)
const row = new Uint32Array(w.memory.buffer, w.apty_wasm_row_ptr(h, 0), 80 * 4);
```

`apty_wasm_take_reply` 取出应当回送给远端程序（SSH 通道、虚拟机）的应答字节。模块最多排队 4,096 字节应答，
且只收整条：放不下的一条整条丢弃、绝不截断，本次 `apty_wasm_feed` 返回 `APTY_ERR_LIMIT`（-9），此前排队的应答与
屏幕状态均保持完好。请在每次喂入后取走应答。

## 保证

- `apty_kill` 或 `apty_close` 结束该程序及其派生的所有进程：Windows 上子进程在执行第一条指令前就已挂入
  Job Object；POSIX 上信号发往整个进程组。Windows 上即便宿主进程自身被强杀，整棵树也随之消亡。
- `apty_close` 永不因管道写满而挂起：Windows 上先结束 Job、取消读取、关闭我方管道端，再调用
  `ClosePseudoConsole`（以 9 MiB 未读输出实测，远低于 1 秒）。
- 程序的最后一帧完整送达，随后是输出结束，再是退出码。Windows 上程序退出后关闭伪控制台时，已挂起 64 KiB 重叠读，
  管道另有 128 KiB 缓冲（共 192 KiB 末帧余量）：Windows 10 1809 至 Windows 11 23H2 的 `ClosePseudoConsole`
  会等待 conhost，依赖这份余量；Windows 11 24H2（Build 26100）起它立即返回。
- 输出可能先于退出状态结束（Linux 先关终端；程序也可能关掉终端继续运行）：`exec` 与 `run` 会等到真实退出码，
  直至各自的超时。
- OSC 8：同时最多 64 个不同 URI（`APTY_SCREEN_LINKS`）。任一单元格、画笔或保存的光标仍在使用的链接编号始终指向
  原 URI；超出容量的新 URI 不挂链接，绝不改动已有链接。
- 解析器与屏幕的一切输入都有上界：畸形 UTF-8、超长 CSI / OSC / DCS、随机控制字节与穿插缩屏下，光标始终在界内、
  宽字符始终完整（每次测试 10,000 个变异输入）。

MIT 许可证。

// wasm_test.mjs - build/acuens-pty-vt.wasm in a real engine (node or bun): no import, then a stream
// with colors, Chinese wide characters, the alternate screen, a title and a cursor position query,
// checked cell by cell, with the answer the module owes the program and the text export.
//
//   node test/wasm_test.mjs build/acuens-pty-vt.wasm
import { readFileSync } from "node:fs";

const path = process.argv[2] || "build/acuens-pty-vt.wasm";
const bytes = readFileSync(path);
const mod = new WebAssembly.Module(bytes);
let fails = 0;
const check = (ok, what) => {
  if (!ok) {
    fails++;
    console.log("wasm_test: FAIL " + what);
  }
};

check(WebAssembly.Module.imports(mod).length === 0, "the module imports nothing");
const { exports: w } = new WebAssembly.Instance(mod, {});
const mem = () => new Uint8Array(w.memory.buffer);
const enc = new TextEncoder();
const dec = new TextDecoder("utf-8", { fatal: true });
const cstr = (ptr) => {
  const m = mem();
  let end = ptr;
  while (m[end]) end++;
  return dec.decode(m.subarray(ptr, end));
};
const feed = (h, s) => {
  const b = typeof s === "string" ? enc.encode(s) : s;
  const p = w.apty_wasm_alloc(b.length);
  mem().set(b, p);
  const rc = w.apty_wasm_feed(h, p, b.length);
  w.apty_wasm_free(p);
  return rc;
};
const cell = (h, row, col) => {
  const p = w.apty_wasm_row_ptr(h, row);
  const u = new Uint32Array(w.memory.buffer, p + col * 16, 4);
  return { cp: u[0], fg: u[1], bg: u[2], attrs: u[3] & 0xffff, link: u[3] >>> 16 };
};
const textOf = (h) => {
  const n = w.apty_wasm_dump_text(h, 0, 0);
  const p = w.apty_wasm_alloc(n + 1);
  w.apty_wasm_dump_text(h, p, n);
  const t = dec.decode(mem().slice(p, p + n));
  w.apty_wasm_free(p);
  return t;
};
const reply = (h) => {
  const n = w.apty_wasm_take_reply(h, 0, 0);
  const p = w.apty_wasm_alloc(n + 1);
  const got = w.apty_wasm_take_reply(h, p, n);
  const s = dec.decode(mem().slice(p, p + got));
  w.apty_wasm_free(p);
  return s;
};

check(cstr(w.apty_wasm_version()) === "1.0.0", "version");
const h = w.apty_wasm_screen_new(20, 5, 100);
check(h !== 0 && w.apty_wasm_cols(h) === 20 && w.apty_wasm_rows(h) === 5, "a 20 x 5 screen");

feed(h, "\x1b]0;\u7ec8\u7aef \u6807\u9898\x07\x1b[1;31mRed\x1b[0m \x1b[38;2;1;2;3m\u4e2d\u6587\x1b[m!\r\n");
const r = cell(h, 0, 0);
check(r.cp === 0x52 && r.fg === 0x02000001 && (r.attrs & 1) === 1, "R: red (index 1), bold");
const z = cell(h, 0, 4), z2 = cell(h, 0, 5);
check(z.cp === 0x4e2d && z.fg === 0x01010203 && (z.attrs & 0x100) && z2.cp === 0 && (z2.attrs & 0x200), "\u4e2d: TrueColor, lead and trail");
check(cell(h, 0, 6).cp === 0x6587 && cell(h, 0, 8).cp === 0x21, "\u6587 then ! after two columns each");
check(cstr(w.apty_wasm_title(h)) === "\u7ec8\u7aef \u6807\u9898", "the title (OSC 0)");
check(w.apty_wasm_cursor_x(h) === 0 && w.apty_wasm_cursor_y(h) === 1, "the cursor after CR LF");

w.apty_wasm_clear_dirty(h);
feed(h, "\x1b[3;5H\x1b[6n\x1b[c");
check(reply(h) === "\x1b[3;5R\x1b[?62;22c" && w.apty_wasm_take_reply(h, 0, 0) === 0, "CPR and DA1 answers, taken once");
check(w.apty_wasm_row_dirty(h, 0) === 0, "no row changed by queries");

feed(h, "\x1b[?1049h\x1b[2;1Halt screen\x1b[?2026h");
check((w.apty_wasm_modes(h) & 0x10) && (w.apty_wasm_modes(h) & 0x1000) && textOf(h) === "\nalt screen\n", "?1049 and ?2026");
check(w.apty_wasm_row_dirty(h, 1) === 1, "the alternate screen's rows are dirty");
feed(h, "\x1b[?2026l\x1b[?1049l");
check(!(w.apty_wasm_modes(h) & 0x10) && textOf(h) === "Red \u4e2d\u6587!\n" && w.apty_wasm_cursor_x(h) === 4 && w.apty_wasm_cursor_y(h) === 2,
  "back on the main screen, the cursor restored");

// any split: the same cells
const whole = w.apty_wasm_screen_new(20, 5, 0), bytewise = w.apty_wasm_screen_new(20, 5, 0);
const stream = enc.encode("\x1b[38:2::9:8:7m\u00e9\u4e2d\x1b[1;4:3mx\x1b]2;t\x1b\\\x1b[2;3H\u{1F600}y\x1b[?1049hq\x1b[?1049l");
feed(whole, stream);
for (const b of stream) feed(bytewise, new Uint8Array([b]));
let same = true;
for (let y = 0; y < 5; y++) for (let x = 0; x < 20; x++) {
  const a = cell(whole, y, x), b = cell(bytewise, y, x);
  if (a.cp !== b.cp || a.fg !== b.fg || a.bg !== b.bg || a.attrs !== b.attrs) same = false;
}
check(same && cstr(w.apty_wasm_title(bytewise)) === "t", "one byte at a time gives the same cells");
check(w.apty_wasm_resize(whole, 8, 2) === 0 && w.apty_wasm_cols(whole) === 8 && w.apty_wasm_resize(whole, 0, 2) !== 0, "resize");
w.apty_wasm_screen_free(whole);
w.apty_wasm_screen_free(bytewise);

// answers stay whole: 100 queries at once (1,100 bytes of answers) as one at a time; 500 (5,500 bytes)
// overflow the 4,096-byte queue: APTY_ERR_LIMIT, only whole answers kept, and the next feed is fine
const APTY_ERR_LIMIT = -9, q = w.apty_wasm_screen_new(20, 5, 0), ask = "\x1b[?2026$p", answer = "\x1b[?2026;2$y";
check(feed(q, ask.repeat(100)) === 0, "100 DECRQM queries in one feed: APTY_OK");
const hundred = reply(q);
let oneByOne = "";
for (let i = 0; i < 100; i++) {
  feed(q, ask);
  oneByOne += reply(q);
}
check(hundred.length === 1100 && hundred === answer.repeat(100) && hundred === oneByOne, "100 answers (1,100 bytes) whole, the same as one at a time");
check(feed(q, ask.repeat(500)) === APTY_ERR_LIMIT, "500 queries (5,500 bytes of answers) in one feed: APTY_ERR_LIMIT (-9)");
const kept = reply(q);
check(kept.length > 0 && kept.length % 11 === 0 && kept === answer.repeat(kept.length / 11) && !kept.endsWith("\x1b") &&
  kept.length + 11 > 4096, `the queue keeps only whole answers (${kept.length} bytes, ${kept.length / 11} answers), no stray ESC`);
check(feed(q, ask) === 0 && reply(q) === answer && w.apty_wasm_take_reply(q, 0, 0) === 0, "after taking the answers the next feed is APTY_OK again");
check(feed(q, "\x1b[2;3Hok") === 0 && textOf(q) === "\n  ok\n", "the screen goes on as before");
w.apty_wasm_screen_free(q);

// memory is given back: a hundred screens later the heap is reused
w.apty_wasm_screen_free(w.apty_wasm_screen_new(80, 24, 1000));
const before = w.memory.buffer.byteLength;
for (let i = 0; i < 100; i++) w.apty_wasm_screen_free(w.apty_wasm_screen_new(80, 24, 1000));
check(w.memory.buffer.byteLength === before, "freed screens are reused (the memory does not grow)");
w.apty_wasm_screen_free(h);

if (fails) process.exit(1);
console.log(`wasm_test: PASS (${bytes.length} bytes, 0 imports, ${WebAssembly.Module.exports(mod).length} exports; colors, wide characters, title, ` +
  `CPR / DA1 answers, whole answers and APTY_ERR_LIMIT past the 4,096-byte queue, ?1049, ?2026, dirty rows, byte-wise feeding, text export, resize, heap reuse in ${typeof Bun !== "undefined" ? "bun" : "node " + process.version})`);

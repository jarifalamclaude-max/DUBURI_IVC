/*
 * nano_test.js - "Connect Nano" in a real Chromium with a pretend Arduino Nano
 * (a fake Web Serial port that speaks the DuburiNano.ino protocol):
 *   1. receiver.html: the fake Nano says hello, streams A0 samples (38.5 kHz,
 *      10 bit, two bytes each) with a clock 0.3 % fast; the page must measure
 *      the real sample rate and decode the message in the stream.
 *   2. sender.html: sending text must produce "P <slot_us> <letters>" commands
 *      whose letters are exactly the packet's tones, then TXDONE.
 *   node pc/test/nano_test.js
 */
"use strict";
const path = require("path");
const { chromium } = require("playwright");
const AM = require("../amcore.js");

let pass = 0, fail = 0;
const check = (c, n, x) => { if (c) { pass++; console.log("PASS " + n); } else { fail++; console.log("FAIL " + n + (x ? "  " + x : "")); } };

const FAKE = (cfg) => {
  const FS_NOM = 38461.5, fsTrue = FS_NOM * cfg.clock;
  const hello = "DUBURI-NANO fw=1 fs=38461.5 baud=1000000 adc=A0 tx=D9 ovr=0\n";
  window.__nano = { cmds: [], baud: 0, fsTrue };
  let seed = 3;
  const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff - 0.5; };
  function buildSignal() {            /* 8 s quiet, then the message, then 3 s quiet (A0 counts) */
    const A = window.AMCore, bytes = Array.from(new TextEncoder().encode(cfg.text)), n = Math.ceil(bytes.length / 2);
    const parts = [new Float32Array(Math.round(8 * fsTrue))];
    for (let i = 0; i < n; i++) {
      parts.push(A.renderPacket(A.txBuild(A.textPacket(bytes, i, 2, 1, 5)), fsTrue, A.MODES.air.slot, 1));
      parts.push(new Float32Array(Math.round(0.4 * fsTrue)));
    }
    parts.push(new Float32Array(Math.round(3 * fsTrue)));
    const len = parts.reduce((a, p) => a + p.length, 0), out = new Uint16Array(len);
    let off = 0;
    for (const p of parts) { for (let i = 0; i < p.length; i++) out[off + i] = Math.max(0, Math.min(1023, Math.round(256 + 90 * p[i] + 6 * rnd()))); off += p.length; }
    return out;
  }
  class FakePort {
    async open(o) {
      window.__nano.baud = o.baudRate;
      const self = this;
      this.readable = new ReadableStream({ start(c) { self.ctrl = c; }, cancel() { self.closed = true; } });
      this.writable = new WritableStream({ write(ch) { self._rx(ch); } });
      this.buf = ""; this.pos = 0;
      setTimeout(() => this._text(hello), 300);
    }
    _out(u8) { if (!this.closed) this.ctrl.enqueue(u8); }
    _text(s) { this._out(new TextEncoder().encode(s)); }
    _rx(ch) {
      this.buf += new TextDecoder().decode(ch);
      let i;
      while ((i = this.buf.indexOf("\n")) >= 0) { const l = this.buf.slice(0, i); this.buf = this.buf.slice(i + 1); this._cmd(l); }
    }
    _cmd(l) {
      window.__nano.cmds.push(l);
      const k = l[0];
      if (k === "R") this._stream(true);
      else if (k === "S") this._stream(false);
      else if (k === "I") this._text(hello);
      else if (k === "P" || k === "T") {
        const was = this.streaming; this._stream(false);
        setTimeout(() => { this._text(k === "P" ? `D ${l.split(" ")[2].length}\n` : "D 1\n"); if (was) this._stream(true); }, 60);
      }
    }
    _stream(on) {
      if (on && !this.timer) {
        if (!this.sig && cfg.text) this.sig = buildSignal();
        this.t0 = performance.now(); this.sent = 0;
        this.timer = setInterval(() => this._push(), 8);
      } else if (!on && this.timer) { clearInterval(this.timer); this.timer = null; }
      this.streaming = on;
    }
    _push() {
      const due = Math.floor((performance.now() - this.t0) / 1000 * fsTrue), n = due - this.sent;
      if (n <= 0) return;
      const out = new Uint8Array(2 * n);
      for (let i = 0; i < n; i++) {
        const v = this.sig && this.pos < this.sig.length ? this.sig[this.pos] : Math.round(256 + 6 * rnd());
        this.pos++;
        out[2 * i] = 0x80 | (v >> 7); out[2 * i + 1] = v & 0x7f;
      }
      this.sent = due;
      this._out(out);
    }
    async setSignals() {}
    async close() { this.closed = true; clearInterval(this.timer); }
    addEventListener() {} removeEventListener() {}
  }
  Object.defineProperty(navigator, "serial", { value: { requestPort: async () => new FakePort() }, configurable: true });
};

(async () => {
  const pc = path.join(__dirname, "..");
  const browser = await chromium.launch();

  /* ---- 1. receiver ---- */
  const text = "Hello Nano ডুবুরি";
  const ctx = await browser.newContext();
  await ctx.addInitScript(FAKE, { clock: 1.003, text });
  const p = await ctx.newPage();
  const errors = [];
  p.on("pageerror", (e) => errors.push(String(e)));
  p.on("console", (m) => { if (m.type() === "error") errors.push(m.text()); });
  await p.goto("file://" + path.join(pc, "receiver.html"));
  check(await p.isVisible("#btnNano"), "receiver: 'Connect Nano' button shown");
  await p.click("#btnNano");
  await p.waitForFunction(() => conn.state === "on" && conn.link && conn.link.isNano, null, { timeout: 10000 }).catch(() => {});
  check(await p.evaluate(() => conn.state === "on" && conn.link.isNano), "receiver: Nano connected after its hello");
  check(await p.evaluate(() => window.__nano.baud === 1000000 && window.__nano.cmds.includes("R")), "receiver: opened at 1,000,000 baud and started streaming (R)");
  check((await p.textContent("#connPill")).includes("Nano"), "receiver: pill says Nano: " + (await p.textContent("#connPill")));
  const secs = 8 + Math.ceil(Buffer.byteLength(text) / 2) * 2.96 + 6;
  await p.waitForFunction((t) => document.body.innerText.includes(t), text, { timeout: secs * 1000 }).catch(() => {});
  check((await p.innerText("body")).includes(text), `receiver: decoded "${text}" from the Nano's samples`);
  const st = await p.evaluate(() => { const b = conn.link.board; return { fs: b.rx.fs, ok: b.rx.stats.packets_ok, crc: b.rx.stats.crc_fail, bad: b.badBytes, ft: window.__nano.fsTrue }; });
  check(Math.abs(st.fs - st.ft) / st.ft < 0.0005, `receiver: measured the Nano's real rate (${st.fs.toFixed(1)} Hz vs true ${st.ft.toFixed(1)}, nominal 38461.5)`);
  check(st.ok === Math.ceil(Buffer.byteLength(text) / 2) && st.crc === 0 && st.bad === 0, `receiver: ${st.ok} packets OK, ${st.crc} damaged, ${st.bad} bad bytes`);
  await p.evaluate(() => conn.send("stats"));
  await p.waitForTimeout(500);
  check(/NANO fs_nominal=38461.5 fs_measured=/.test(await p.textContent("#logBox")), "receiver: stats shows the NANO line");
  await p.click("#btnDisconnect");
  check(await p.evaluate(() => conn.state === "off" && window.__nano.cmds.includes("S")), "receiver: disconnect stops the stream (S)");
  check(errors.length === 0, "receiver: no console errors", errors.join(" | "));
  await ctx.close();

  /* ---- 2. sender ---- */
  const ctx2 = await browser.newContext();
  await ctx2.addInitScript(FAKE, { clock: 1.0, text: "" });
  const s = await ctx2.newPage();
  const errs2 = [];
  s.on("pageerror", (e) => errs2.push(String(e)));
  s.on("console", (m) => { if (m.type() === "error") errs2.push(m.text()); });
  await s.goto("file://" + path.join(pc, "sender.html"));
  await s.click("#btnNano");
  await s.waitForFunction(() => conn.state === "on" && conn.mode === "air", null, { timeout: 10000 }).catch(() => {});
  check(await s.evaluate(() => conn.state === "on" && conn.mode === "air"), "sender: Nano connected, INFO says mode air");
  await s.fill("#msg", "Hey");
  await s.selectOption("#rep", "1");           /* one copy per packet (the page defaults to 2) */
  await s.click("#btnSend");
  await s.waitForFunction(() => /TXDONE/.test(document.getElementById("logBox").textContent), null, { timeout: 20000 }).catch(() => {});
  const cmds = await s.evaluate(() => window.__nano.cmds.filter((c) => c[0] === "P"));
  const decoded = cmds.map((c) => {
    const [, us, letters] = c.split(" ");
    const tones = Array.from(letters, (ch) => ch.charCodeAt(0) - 65);
    const rx = new AM.Rx(48000, "air"), pad = new Float32Array(24000);
    for (const a of [pad, AM.renderPacket(tones, 48000, +us / 1e6, 0.5), pad]) rx.process(Array.from(a, (v) => 2048 + 1500 * v));
    const r = rx.pop();
    return { us: +us, n: letters.length, pkt: r && r.pkt };
  });
  check(cmds.length === 2 && decoded.every((d) => d.us === 40000 && d.n === 64), `sender: 2 × "P 40000 <64 letters>" sent to the Nano`, JSON.stringify(cmds.map((c) => c.slice(0, 20))));
  const got = decoded.flatMap((d) => (d.pkt ? (d.pkt.flags & AM.F_LAST && d.pkt.arg === 0 ? [d.pkt.cmd] : [d.pkt.cmd, d.pkt.arg]) : []));
  check(Buffer.from(got).toString() === "Hey" && decoded.every((d) => d.pkt && d.pkt.dst === 2 && d.pkt.src === 1),
    "sender: the tones the Nano was told to play decode back to \"Hey\" (dst 2, src 1)", Buffer.from(got).toString());
  check(/TXDONE n=2/.test(await s.textContent("#logBox")), "sender: TXDONE after the Nano answered D");
  await s.evaluate(() => conn.send("tone 5000 200"));
  await s.waitForTimeout(400);
  check(await s.evaluate(() => window.__nano.cmds.includes("T 5000 200")), "sender: tone command reaches the Nano as T 5000 200");
  check(errs2.length === 0, "sender: no console errors", errs2.join(" | "));
  await browser.close();
  console.log(`\n${pass} passed, ${fail} failed`);
  process.exit(fail ? 1 : 0);
})().catch((e) => { console.error(e); process.exit(1); });

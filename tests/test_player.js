// Exercise the embedded player and its real worklet without a browser, network,
// or sound device. The fake clock advances only when the test requests it.
const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const html = fs.readFileSync("web/player.html", "utf8");
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const elements = { start: {}, status: {}, stats: {}, auto: {checked: true},
                   buf: {value: "60"}, vol: {value: "80"}, bufval: {}, volval: {} };
let now = 0, socket, ring, pagehide, closed = 0;
const timers = new Map();
function fire(delay) {
  assert.equal(timers.size, 1);
  const [[callback, ms]] = timers;
  assert.equal(ms, delay);
  now += delay;
  timers.delete(callback);
  callback();
}
class AudioContext {
  constructor() {
    this.sampleRate = 48000;
    this.audioWorklet = {addModule() {}};
  }
  resume() {}
  close() { closed++; }
}
class AudioWorkletNode {
  constructor() {
    ring = new Processor();
    this.port = {postMessage: data => ring.port.onmessage({data})};
    ring.port.postMessage = data => this.port.onmessage({data});
  }
  connect() {}
  disconnect() {}
}
class WebSocket {
  constructor(url) {
    assert.equal(url, "wss://loopback/ws");
    socket = this;
  }
  // Simulate a tunnel that never completes the closing handshake.
  close() { this.closed = true; }
}
const window = { AudioContext, addEventListener(event, f) {
  assert.equal(event, "pagehide");
  pagehide = f;
}};
const sandbox = vm.createContext({
  AudioWorkletNode, ArrayBuffer, WebSocket, document: {getElementById: id => elements[id]},
  window, location: {protocol: "https:", host: "loopback"}, performance: {now: () => now},
  Blob: class {}, URL: {createObjectURL() {}, revokeObjectURL() {}},
  setTimeout(f, ms) { timers.set(f, ms); return f; },
  clearTimeout(f) { timers.delete(f); }
});
vm.runInContext(script, sandbox);
let Processor;
vm.runInNewContext(vm.runInContext("WORKLET_SRC", sandbox), {
  sampleRate: 48000,
  AudioWorkletProcessor: class { constructor() { this.port = {}; } },
  registerProcessor(name, impl) { assert.equal(name, "pcm-ring"); Processor = impl; }
});

let seq = 0;
function packets(count, spacing) {
  for (let i = 0; i < count; i++) {
    const data = new ArrayBuffer(8 + 441 * 4);
    new DataView(data).setUint32(0, seq++, true);
    now += spacing;
    socket.onmessage({data});
  }
}
const {start, auto, buf, status, stats} = elements;
async function test() {
  await start.onclick();
  assert.equal(start.textContent, "Stop Audio");
  assert.equal(buf.disabled, true);
  socket.onmessage({data: new ArrayBuffer(8)});
  assert.equal(ring.len, 0);
  packets(3, 20);
  assert.equal(ring.len, ring.targetFrames);
  const silence = [[new Float32Array(128), new Float32Array(128)]];
  ring.process([], silence);
  assert.ok(ring.playing && ring.len < ring.targetFrames);
  packets(48, 90);
  assert.equal(+buf.value, 160);
  assert.match(stats.textContent, /Jitter p95 70.0 ms/);
  packets(200, 20);
  assert.equal(+buf.value, 140);
  auto.checked = false;
  buf.value = "80";
  auto.onchange();
  packets(50, 100);
  assert.equal(buf.disabled, false);
  assert.equal(ring.targetFrames, 1764);
  const old = socket;
  fire(5000);
  assert.ok(old.closed && !old.onmessage);
  assert.equal(ring.len, 0);
  assert.equal(ring.playing, false);
  fire(250);
  assert.notEqual(socket, old);
  packets(1, 20);
  assert.match(status.textContent, /Connected/);
  socket.onclose();
  await start.onclick();
  assert.equal(timers.size, 0);
  assert.equal(closed, 1);
  await start.onclick();
  for (const delay of [250, 500, 1000, 2000, 4000, 4000]) {
    socket.onclose();
    fire(delay);
  }
  socket.onclose();
  assert.equal(start.disabled, false);
  assert.equal(start.textContent, "Start Audio");
  assert.match(status.textContent, /Disconnected/);
  await start.onclick();
  pagehide();
  assert.equal(closed, 3);
  assert.equal(timers.size, 0);
  window.AudioContext = class extends AudioContext {
    constructor() { super(); this.audioWorklet = null; }
  };
  await start.onclick();
  assert.match(status.textContent, /HTTPS/);
  assert.equal(start.disabled, false);
  console.log("Browser player tests passed");
}
test().catch(err => { console.error(err); process.exitCode = 1; });

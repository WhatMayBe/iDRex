// Exercise the embedded player and its real worklet without a browser, network,
// or sound device. The fake clock advances only when the test requests it.
const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const html = fs.readFileSync("web/player.html", "utf8");
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const sampleRate = 48000, quantumMs = 128 * 1000 / sampleRate;
const elements = { start: {}, status: {}, stats: {}, auto: {checked: true},
                   buf: {value: "120"}, vol: {value: "80"}, bufval: {}, volval: {} };
let now = 0, socket, ring, pagehide, closed = 0, configs = 0;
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
    this.sampleRate = sampleRate;
    this.audioWorklet = {addModule() {}};
  }
  resume() {}
  close() { closed++; }
}
class AudioWorkletNode {
  constructor() {
    ring = new Processor();
    this.port = {postMessage(data) {
      if (data.type === "cfg") configs++;
      ring.port.onmessage({data});
    }};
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
  sampleRate,
  get currentFrame() { return Math.round(now * sampleRate / 1000); },
  AudioWorkletProcessor: class { constructor() { this.port = {}; } },
  registerProcessor(name, impl) { assert.equal(name, "pcm-ring"); Processor = impl; }
});

let seq = 0;
function packets(count, spacing) {
  for (let i = 0; i < count; i++) {
    const data = new ArrayBuffer(8 + 441 * 4);
    const header = new DataView(data);
    header.setUint32(4, seq * 20, true);
    header.setUint32(0, seq++, true);
    new Int16Array(data, 8).fill(8192); // Distinguish playback from silence.
    now += spacing;
    socket.onmessage({data});
  }
}
const {start, auto, buf, status, stats} = elements;
const out = [[new Float32Array(128), new Float32Array(128)]];
function render() {
  out[0][0].fill(0);
  assert.equal(ring.process([], out), true);
  return out[0][0][127] > 0;
}

async function replayArrivals() {
  const [header, ...lines] = fs.readFileSync("tests/fixtures/pcm-arrivals.csv", "utf8").trim().split("\n");
  assert.equal(header, "trial_1_ms,trial_2_ms,trial_3_ms,stress_ms,reserve_ms");
  const rows = lines.map(line => line.split(",").map(Number));
  const traces = header.split(",").map((name, i) => ({name, times: rows.map(row => row[i])}));
  traces.push({name: "late start", times: traces[0].times.map(t => Math.max(0, t - 100))});
  // The initial batch can fill the queue up to the 220 ms auto cap.
  for (const batch of [4, 11]) {
    const times = Array.from({length: 1500}, (_, i) => Math.max(0, i + 1 - batch) * 20);
    traces.push({name: batch + " packet burst", times, burst: true});
  }
  auto.checked = true;
  for (const {name, times, burst} of traces) {
    assert.equal(times.length, 1500);
    assert.equal(times[0], 0);
    assert.ok(times.every((t, i) => t <= 31000 && (!i || t >= times[i - 1])), name);
    await start.onclick();
    const origin = now, last = times[times.length - 1];
    let calls = 0, played = 0, peak = 0;
    function deliver(ms) {
      // Render between arrivals, never between packets delivered in one burst.
      while (calls * quantumMs < ms) {
        now = origin + calls * quantumMs;
        if (render()) played++;
        calls++;
      }
      now = origin + ms;
      packets(1, 0);
      assert.ok(ring.len <= 11 * 441, name + " exceeded 220 ms");
      if (burst && ms === 100) assert.ok(played > 0, "Initial burst must start early");
      const target = Number(buf.value);
      assert.ok(target >= 40 && target <= 160);
      assert.equal(ring.targetFrames, Math.round(22050 * target / 1000));
      peak = Math.max(peak, target);
    }
    times.forEach(deliver);
    const {underruns, overruns} = ring;
    const playedMs = played * quantumMs;
    const details = JSON.stringify({name, underruns, overruns, playedMs, peak});
    // The stress capture includes stalls longer than the entire queue.
    const stress = name === "stress_ms";
    assert.ok(underruns <= (stress ? 12 : 0), details);
    assert.ok(overruns / 22050 <= (stress ? 1.1 : 0), details);
    assert.ok(playedMs >= (stress ? 28000 : last - 250), details);
    assert.equal(peak, burst ? 120 : 160, details);
    // A clean link after the captured bursts must eventually shed extra latency.
    for (let i = 1; i <= 2000; i++) deliver(last + i * 20);
    assert.equal(+buf.value, 40, details);
    assert.ok(ring.len <= 4 * 441, "More than 80 ms still queued on a calm link");
    assert.equal(ring.overruns, overruns, "Calm recovery discarded samples");
    assert.equal(ring.underruns, underruns, "Calm recovery interrupted playback");
    packets(1, 0);
    assert.equal(+buf.value, 40, "A catch-up packet must not raise the target");
    await start.onclick();
  }
}

async function test() {
  await start.onclick();
  assert.equal(start.textContent, "Stop Audio");
  assert.equal(buf.disabled, true);
  socket.onmessage({data: new ArrayBuffer(8)});
  assert.equal(ring.len, 0);
  const initialConfigs = configs;
  packets(11, 0);
  assert.equal(+buf.value, 120);
  assert.equal(configs, initialConfigs);
  assert.equal(ring.overruns, 0);
  packets(1, 120); // Only the excess above 220 ms should be discarded.
  assert.equal(+buf.value, 160);
  assert.equal(ring.len, 11 * 441);
  assert.equal(ring.overruns, 441);
  packets(39, 90);
  assert.equal(configs, initialConfigs + 1);
  assert.match(stats.textContent, /Jitter p95 70.0 ms/);
  packets(199, 20);
  assert.equal(+buf.value, 160);
  packets(1, 20);
  assert.equal(+buf.value, 140);
  socket.onclose();
  fire(250);
  assert.equal(+buf.value, 120);
  assert.doesNotMatch(stats.textContent, /Jitter/);
  now += 500; // Connection setup cannot count towards prefill.
  packets(6, 10);
  now += 19;
  assert.ok(!render(), "A new connection must wait again");
  now++;
  assert.ok(render());
  socket.onclose();
  fire(250);
  packets(1, 0);
  now += 120;
  assert.ok(!render(), "Elapsed time alone cannot start playback");
  auto.checked = false;
  buf.value = "80";
  auto.onchange();
  packets(7, 100);
  assert.equal(buf.disabled, false);
  assert.equal(ring.targetFrames, 1764);
  assert.equal(ring.len, 1764, "Manual playback trims at target + 60 ms");
  buf.value = "40";
  buf.oninput();
  const old = socket;
  fire(5000);
  assert.ok(old.closed && !old.onmessage);
  assert.equal(ring.len, 0);
  assert.equal(ring.playing, false);
  fire(250);
  assert.notEqual(socket, old);
  packets(2, 0);
  assert.ok(render(), "Manual mode starts on fill alone");
  assert.equal(ring.targetFrames, 882);
  assert.match(status.textContent, /Connected/);
  // Switch back to auto and drain 40 ms. The short gap alone cannot cause
  // a rise from 120 to 140, so this requires an immediate underrun report.
  auto.checked = true;
  auto.onchange();
  for (let ms = 0; ms < 42; ms += quantumMs) {
    now += quantumMs;
    render();
  }
  assert.equal(ring.underruns, 1);
  packets(7, 0);
  assert.equal(+buf.value, 140);
  assert.ok(render(), "Refills skip the fresh-stream startup wait");
  socket.onclose();
  fire(250);
  packets(2, 20);
  assert.equal(ring.underruns, 1);
  assert.equal(+buf.value, 120, "An old underrun must not raise the new stream's target");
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
  await replayArrivals();
  window.AudioContext = class extends AudioContext {
    constructor() { super(); this.audioWorklet = null; }
  };
  await start.onclick();
  assert.match(status.textContent, /HTTPS/);
  assert.equal(start.disabled, false);
  console.log("Browser player tests passed");
}
test().catch(err => { console.error(err); process.exitCode = 1; });

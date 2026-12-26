// Calls `call.answer.main` from a real Chromium, to check the package against a browser's own
// WebRTC. Start the answering program first, then: node interop/chromium.cjs
// Needs Playwright with Chromium. Exits 1 if the text or the sound does not arrive.
const net = require('node:net');
const { chromium } = require('playwright');

(async () => {
  const browser = await chromium.launch({ args: ['--autoplay-policy=no-user-gesture-required'] });
  const page = await browser.newPage();
  const offer = await page.evaluate(async () => {
    const pc = (window.pc = new RTCPeerConnection());
    window.texts = [];
    const audio = new AudioContext();
    const beep = new OscillatorNode(audio, { frequency: 440 });
    const out = new MediaStreamAudioDestinationNode(audio);
    beep.connect(out);
    beep.start();
    pc.addTrack(out.stream.getAudioTracks()[0], out.stream);
    const dc = pc.createDataChannel('chat');
    dc.onopen = () => dc.send('Hallo aus Chromium');
    dc.onmessage = (m) => window.texts.push(m.data);
    window.ear = new AnalyserNode(audio, { fftSize: 8192 });
    pc.ontrack = (e) => {
      const stream = new MediaStream([e.track]);
      // Chromium feeds a remote track to Web Audio only while an element plays it too.
      window.sink = new Audio();
      sink.srcObject = stream;
      sink.play();
      new MediaStreamAudioSourceNode(audio, { mediaStream: stream }).connect(window.ear);
    };
    await pc.setLocalDescription();
    // One second is plenty: Blood also learns Chromium's address from its first packet.
    await new Promise((r) => setTimeout(r, 1000));
    return pc.localDescription.sdp;
  });

  const wire = net.connect(7788, '127.0.0.1');
  wire.write(JSON.stringify({ description: { kind: 'Offer', sdp: offer }, candidates: [] }) + '\n');
  let line = '';
  for await (const chunk of wire.setEncoding('utf8')) {
    line += chunk;
    if (line.endsWith('\n')) break;
  }
  const { description, candidates } = JSON.parse(line);
  const result = await page.evaluate(async ({ sdp, candidates }) => {
    await pc.setRemoteDescription({ type: 'answer', sdp });
    for (const c of candidates) {
      await pc.addIceCandidate({ candidate: c.candidate, sdpMid: c.mid, sdpMLineIndex: c.mline });
    }
    // Blood's answering program plays 523 to 659 Hz: note the loudest pitch every 100 ms.
    const pitches = [];
    const bins = new Float32Array(ear.frequencyBinCount);
    for (let i = 0; i < 40; i++) {
      await new Promise((r) => setTimeout(r, 100));
      ear.getFloatFrequencyData(bins);
      const top = bins.indexOf(Math.max(...bins));
      if (bins[top] > -60) pitches.push(Math.round((top * ear.context.sampleRate) / ear.fftSize));
    }
    return { state: pc.connectionState, texts: window.texts, pitches };
  }, { sdp: description.sdp, candidates });
  console.log(result);
  await browser.close();
  const ok = result.state === 'connected' && result.texts.length === 1 &&
    result.pitches.length >= 20 &&
    result.pitches.every((hz) => hz > 500 && hz < 680);
  process.exit(ok ? 0 : 1);
})();

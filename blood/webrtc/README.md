# webrtc for Blood

Calls and data channels over WebRTC for [Blood](https://github.com/anomalyco/blood), backed by
Google's libwebrtc through a small C bridge. Early work: audio and data channels run on Linux
x86-64, and nothing here talks to Teams yet.

```sh
apt install clang-20 lld-20 llvm-20 unzip   # Clang 20 or newer
webrtc/native/build.sh                      # downloads a pinned libwebrtc (150 MB) and builds the bridge
blood test
```

Two programs that call each other, each in its own terminal:

```sh
blood run call.answer.main
blood run call.dial.main
```

Each plays a melody, sends a text and writes what it heard to `out/`.

To talk to each other, with microphone and speakers, also between two computers in one network:

```sh
blood run call.answer.main -- --sprechen
blood run call.dial.main -- --sprechen 192.168.1.20   # the address of the other computer
```

While it waits with `--sprechen`, the program takes a call from anyone in the network, and the
exchange that sets up the call is not protected. It is an example, not a telephone.

## Using it

```blood
provide { webrtc.Native } {
    let factory = webrtc.Factory.new(.{})?
    defer factory.close()
    let peer = factory.peer(.{ ice_servers: [webrtc.IceServer { url: "stun:stun.example.org:3478" }] })?
    defer peer.close()

    let mic = peer.add_audio("mic", 48000, 1)?
    let offer = peer.create_offer()?
    peer.set_local(offer)?
    // Send `offer` to the other side, pass its answer to `set_remote`,
    // and exchange the `Event.Candidate`s that `peer.next_event` returns.
}
```

Nothing calls back into Blood. WebRTC works on its own threads, and `next_event` and `read_audio`
hand out what has happened since. `write_audio` queues up to a second and is sent in real time.

For a real conversation, make the factory with `sound: .System` and use `add_microphone` instead
of `add_audio`. Remote tracks then play on the speakers by themselves. Echo cancellation, noise
suppression and gain control are on by default. `devices` and `select_device` choose the
microphone and speakers, during a call too. On Linux this needs PulseAudio or PipeWire's
replacement for it, or ALSA.

## Layout

| Path | What it is |
|---|---|
| `webrtc/` | The package: `peer.blood` (handles), `types.blood` (data), `ffi.blood` (bindings) |
| `webrtc/native/` | The C bridge (`blood_rtc.h`, `blood_rtc.cc`) and its build script |
| `call/` | The two example programs |
| `interop/chromium.cjs` | Calls `call.answer.main` from a real Chromium and checks text and sound both ways |

`native/build.sh` turns libwebrtc and the bridge into one static archive that shows only the
`blood_rtc_*` functions, so its own copies of libc++ and BoringSSL cannot collide with others.
Programs stay a single file (about 8 MB). libwebrtc is the build LiveKit publishes, pinned by
SHA-256, and the same one Rusty Teams uses.

## Not there yet

- A test with real sound hardware: microphone, speakers and echo cancellation were tested with
  PulseAudio's virtual devices.
- Video: a video track is announced as an event, but calls negotiate audio and data only.
- macOS and Windows. Linux arm64 is in the build script but untested.
- `blood pkg add` from Git: the archive is built locally and not part of the repository.

## Trust

`allow_ffi: true` lets native code run with all rights of the program. libwebrtc opens its own
sockets, which Blood's `caps` do not see. Encryption (DTLS and SRTP) is done by libwebrtc's
BoringSSL. libwebrtc is under a BSD license, which the build script copies next to the archive.

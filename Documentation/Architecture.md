# Architecture

## Overview

Oizys has three layers. The transport claims the USB interface and carries sealed frames.
The protocol layer authenticates the dock and sets modes. The scanout layer turns a
captured desktop into colour strips and decides which of them reach the wire.

```text
ScreenCaptureKit  ->  damage ledger  ->  strip encoder  ->  sealed frames  ->  USB
                          |                                      |
                      fingerprint                       control session clocks
```

## Transport

`usb_session.c` claims `IOUSBHostInterface` ff/00/03 exclusively, which is what stops
DisplayLink Manager reclaiming the dock mid-run. A frame goes out as a single bulk
request, including lengths divisible by 1024. Splitting a frame or appending a separate
zero-length request is not supported. The extra request was followed by resets in motion
tests on this dock; removing it passed the subsequent sustained tests.

`log.c` records control exchanges to `logs/run.log`. The log is the only record of what
the dock actually said, and several of this driver's bugs were only visible there.

## Protocol

`crypto.c` implements the HDCP 2.2 primitives: AES-CMAC, AES-CTR, HMAC-SHA-256, the key
derivations, and RSA-OAEP through Security.framework. `dl3.c` builds control frames and
parses the dock's replies, including EDIDs.

Receiver certificates must verify with the published DCP LLC issuer key or match the
explicit SHA-256 pin for the supported local Ridge dock. The dock's certificate collected
on 2026-10-10 did not verify with that issuer, so the owner approved its exact fingerprint
`ecd4974c73487fa953c2c54a42982c1ccc2fb1aab04684ea9b74fc54f60287e8`.
This pin identifies one observed certificate; it does not establish a DCP issuer chain
or apply to every dock with the same USB product ID. Unknown certificates remain blocked.
There is no automatic enrollment. `Tests/Support/ridge_receiver_certificate.hex` contains
that public certificate for regression checks. Session-key proofs remain required.

`driver.c` runs the session: engage, authenticate, fetch EDIDs, set both heads to 1080p60,
then present. It also runs the control clocks, which matter more than they look. The dock
expects a `0x14/0x0c` status poll about every 13 ms and a `0x16/0x75` heartbeat every 3 s,
and drops HDMI within a second without them. These are independent of video: a build that
sent no pixels for eighteen minutes held the link on polls alone, and a build that sent a
correct keyframe and then stopped polling lost it immediately.

## Scanout

A 1920×1080 surface is divided into 64×16 strips, 2040 of them. Each frame:

1. **Fingerprint.** Read the strips covered by the compositor's rectangles and the
   verification sweep. Four independent chains use ARM AES instructions to mix 16 bytes
   at a time. Fold them in order into a 64-bit local fingerprint. It never leaves the
   driver and has no role in dock authentication.
2. **Charge.** A strip whose fingerprint moved charges its whole 4×4 macro tile, because
   the dock rotates its backing store over macro tiles.
3. **Encode.** Reuse cached bodies for unchanged strips. Only the number of strips that
   need encoding determines whether the driver splits the work across cores. A change
   to colour settings invalidates every body for that head.
4. **Present.** Each strip rides three consecutive frames, one per dock buffer plus a frame
   of margin, so every buffer receives it before the debt clears.

`encode.c` holds the ledger, `wht.c` the codec. Each head has its own strip cache.
In the C encoder the two heads share a growable USB buffer because a single queue submits
frames and each write finishes before the next one starts. On the GPU path each head has its own
buffer. Its write is left running while the other head encodes, and is collected before that
head's buffer is touched again.

### On the GPU

The four steps above normally run as Metal compute passes over the captured IOSurface, in
`Sources/OizysPlatform/GpuEncoder.swift`. The CPU marks which strips to look at, submits one
command buffer, and hands the finished records to USB from the same shared memory.

- `encode_block` runs one thread per 8x8 block. It fingerprints the pixels and writes the
  block's entropy-coded bits.
- `encode_strip` runs one thread per strip. It compares the fingerprint and splices the
  blocks into the strip's cached body.
- `plan_row`, `plan_frame`, `frame_row` and `copy_strip` charge macro tiles and lay the
  records out at their final offsets.

The GPU spends most of a paced workload at a low clock, so the shape of these passes matters
more than a flat-out benchmark suggests. An earlier version used one threadgroup per strip
with 7 KB of threadgroup memory. It looked fast in a loop, took about 15 ms a frame live, and
halved the frame rate. Time any change with frames paced as the driver paces them.

`encode.c` and `wht.c` still define the format. They take over when there is no Metal device,
a strip does not fit its slot, or a command buffer misses 250 ms. That limit is well inside
the second of silence after which the dock drops HDMI. The switch lasts for the session and
starts with a full repaint, because the two encoders do not share a cache.
`Tests/test_gpu_encoder.py` compares their output byte for byte.

## Codec

Each 64×16 strip is sixteen 8×8 blocks in three planes. A constant plane only needs its
DC coefficient. For other planes, a three-level integer Haar pyramid feeds a vector
quantiser that reads contiguous coefficients and finds the last significant AC position.
The writer visits those coefficients in wire order and looks up the category prefix,
magnitude bits and sign for each AC symbol.

Two rules in there are easy to get wrong and produce a picture that looks almost right.
The luma plane's codebook stops one category below chroma: at the maximum category the
unary prefix carries no terminating zero, so a luma coefficient coded with chroma's ceiling
emits a bit the dock reads as an offset and the rest of the half-strip decodes off by one.
And a magnitude past the codebook saturates rather than failing, because overflowing puts
`cap + 1` ones on the wire and a decoder that stops counting at `cap` reads the extra one
as data.

`Tests/Support/reference.py` implements all of this a second time and is the executable
statement of the format.

## Display

`VirtualDisplay.swift` wraps `CGVirtualDisplay`. `display.c` seats the virtual heads side by
side above the main display unless the user already arranged them together. Each dock
head needs its own framebuffer. The driver separates a head that became a mirror and
detaches accidental Sidecar or dock copies of that head. A native projector can keep
mirroring a dock desktop. Snapshot recovery skips active native mirror pairs so macOS
can choose a compatible mode for the projector and the Mac.

Every write to the desktop layout goes through one `CGBeginDisplayConfiguration` /
`CGCompleteDisplayConfiguration` pair, because each commit is a mode set: the desk blanks,
every window server client redraws, and the heads renegotiate. `oizys_displays_settle` is
what both the login path and the reconfiguration watcher call, and it stages the snapshot
restore and the head seating into the same transaction. A desk that is already correct
stages nothing and is not blanked at all.

The watcher debounces. A single display arriving raises the reconfiguration callback many
times — a begin and an end phase per display, plus macOS's own intermediate steps — and
booting with the dock attached raised dozens. Each callback used to schedule its own restore
and its own arrange, so the desk was still being reconfigured when the next batch landed:
the flicker was the driver answering itself. Callbacks now re-arm a single deadline, and the
block that runs waits out any deadline that moved while it was waiting, which makes one
topology change cost one blank however many callbacks announced it.

`Capture.swift` binds the ScreenCaptureKit streams and the refresh clock. ScreenCaptureKit
can stop delivering frames on a still desktop, so the clock carries
both the control session's cadence and any transmission debt a strip still owes. It also
carries the repaint: a setting that changes how a frame is encoded rather than what is in it
would otherwise not reach the panel until something moved on it, so the last captured frame
is presented again. Each stream adjusts its own frame interval. Only new pixel content
updates the activity clock after a successful submission. Repeated frames, keepalives
and settings repaints leave it alone. Large motion starts at 15% of strips changing,
ends below 10% or after one second without changes, and uses the sustained rate after
eight seconds. Each stream allows only one configuration update in flight.

Capture ingestion and encoding use separate serial queues. Ingestion retains at most one
pending complete frame per head; a newer frame replaces it while encoding is busy. Idle,
blank and suspended callbacks do not resend a stale surface. Both heads share one encoder
queue because the protocol state is not thread-safe. The refresh timer repays cached strip
debt only after two capture periods without a fresh presentation.

### Dirty rectangles

Each sample buffer carries `SCStreamFrameInfo.dirtyRects`, the compositor's own account of
what moved. Swift copies it into `OizysDirtyRect` values and hands it to C with the frame;
`oizys_damage_mark` marks the strips those rectangles cover, and either encoder then
fingerprints only those and
carries every other strip's previous fingerprint forward unchanged.

Before this, every frame re-read all 8 MB of the surface to find out which 64×16 strips had
changed, whether or not anything had. Two heads at ~57 fps is around 900 MB/s of reads that
mostly confirmed nothing happened, and it is the main reason the driver cost more CPU than
DisplayLink Manager, which gets its damage from the compositor instead of rediscovering it.

Three things keep this from trading correctness for the saving:

- A rectangle outside the surface impeaches the whole list for that frame, which falls back
  to reading everything. Trusting a list that is already wrong about one rectangle is how a
  stale tile gets onto a panel.
- A replaced frame's rectangles are unioned into the frame that replaces it. The dropped
  frame's pixels were never fingerprinted, so forgetting where they changed would strand
  those strips. If the union no longer fits, the frame falls back to a full pass.
- One strip row in `OIZYS_DAMAGE_SWEEP` is re-fingerprinted unconditionally every frame, on
  a rotating phase. The rectangle list is a hint from the compositor, not a contract; a
  rectangle it omits costs at most eight frames of staleness rather than a tile nothing
  ever repairs. The sweep is an eighth of the old cost, and it is the reason the fast path
  is safe to trust at all.

## Recovery

`oizys serve --takeover` keeps a small C supervisor separate from the capture/USB worker.
It restarts Oizys after worker failures, waits while the dock is absent or ambiguous, and
uses a 1–8 second retry backoff. A worker must start within 45 seconds and then report its
health every second; 15 seconds without a report triggers shutdown. Shutdown gets 10
seconds in diagnostic builds and eight seconds in production before terminating an unresponsive worker. No encoding runs in the
supervisor, and no vendor binary is used for recovery.

The supervisor publishes an atomic, per-user `oizys-driver.status` JSON record beside its
lock in the Darwin user temporary directory. Version 1 reports the supervisor PID,
`waiting`, `starting`, `forwarding`, `recovering`, or `stopping`, the worker PID, and a bit
mask for the left and right heads. The first worker heartbeat marks forwarding. Later
heartbeats keep the worker alive; the record is updated on transitions and removed on
normal exit. Readers check the lock's live PID against the record and treat a missing or
invalid record as unknown status. This reports software forwarding, not a confirmed
picture on a physical panel.

A per-user file lock prevents duplicate services. Screen Recording permission and head
selection are checked before takeover. Stopping the service restores DisplayLink only if
it was running beforehand. `run --takeover` remains the single-session diagnostic command
and restores DisplayLink when it ends.

Production runs the supervisor as its own launchd job, `org.oizys.Oizys.driver`, through
`DriverJob.swift`. macOS keeps a Screen Recording item in the menu bar for a capture made by
a process the app started; a driver started by launchd leaves only the purple privacy dot.
The job is loaded when the dock is in use and unloaded when the driver exits, so nothing
restarts it behind the app. The app passes `--owner-pid`, and the supervisor stops when that
process is gone, so a crashed app cannot leave the dock held. If the driver exits within 30
seconds without being asked to, or cannot be loaded, the app runs it as a child until the app
restarts, and the menu-bar item returns. Debug builds always run it as a child.

This first recovery implementation recreates virtual displays when its worker restarts;
applications may move windows during that gap. Preserving virtual-display identity and
window placement across worker replacement remains work for the persistent display host.
The menu-bar user interface and the Apple-framework adapters are Swift; protocol,
encoding, transport and process supervision are C. The Swift layer never touches a pixel on the CPU:
it forwards the sample buffer and the compositor's dirty rectangles into C, and binds the
Metal passes C asks for. The C encoder uses ARM CRC instructions
and NEON intrinsics where measured.


## App and privacy identity

The debug app's `Sources/OizysApp/Main.swift` owns menu-bar controls and starts the bundled
`OizysDriver` supervisor with `Process`. It receives text status, not pixels. Production's
`Production.swift` has no diagnostic UI. It listens for USB attachment/removal and macOS
session/sleep/wake events. Without one supported dock and an awake console session, no
capture or USB worker runs. The event listener remains dormant so reconnects need no launch.

Production is `Oizys.app`; debug is `Oizys-debug <version>.app`. `Tools/install_app.py`
installs production into Applications and registers a per-user Aqua-session LaunchAgent.
The login path never presents a permission dialog. Initial Screen Recording permission is
granted through macOS by opening the app manually; it cannot be granted by the installer.
Worker teardown is asynchronous and bounded to three seconds in production. Wake starts a
fresh session after the old worker exits; USB authentication and display setup still take
time. Oizys neither disables screen locking nor prevents system sleep.

The production Swift executable is named `Oizys`; the helper is `OizysDriver`. They cannot be named
`Oizys` and `oizys`, since those collide on the usual case-insensitive macOS filesystem.
App Stop allows the C supervisor to clean up; Quit waits for that cleanup. The debug app supports `--benchmark`, which starts after permission and stops
the driver automatically 75 seconds after it first becomes ready. Production does not
provide this diagnostic mode.

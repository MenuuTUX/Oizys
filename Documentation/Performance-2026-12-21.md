# GPU encoder, 21 December 2026

## Result

Encoding moved from the CPU to the GPU. CPU is percent of one core, as Activity Monitor shows
it. The old and new drivers ran back to back on the same unlocked desktop, with `MotionBench`
covering both dock heads. Both are diagnostic builds.

| Workload, both heads | Driver | CPU | Driver power | fps per head | Frames replaced in 5 s |
| --- | --- | ---: | ---: | ---: | ---: |
| Dense text, first 8 s | C | 195.7% | 1434 mW | 55 / 56 | 26 |
| | GPU | 10.3% | 12 mW | 58 / 58 | 0 |
| Dense text, sustained | C | 112.2% | 631 mW | 29 / 30 | 0 |
| | GPU | 7.4% | 8 mW | 29 / 29 | 0 |
| Scrolling, first 8 s | C | 96.7% | 359 mW | 55 / 55 | 0 |
| | GPU | 10.3% | 14 mW | 56 / 56 | 0 |
| Scrolling, sustained | C | 59.8% | 154 mW | 29 / 29 | 0 |
| | GPU | 7.4% | 8 mW | 29 / 29 | 0 |

The signed Production app, measured once before installing and once after:

| Workload, both heads | CPU | Driver power |
| --- | ---: | ---: |
| Dense text, first 8 s | 9.2%, 10.5% | 12, 9 mW |
| Dense text, sustained | 6.3%, 7.1% | 6, 4 mW |
| Scrolling window, 30% of each screen | 5.6 to 5.7% | 8 mW |
| Still desktop | 1.6%, 1.8% (was 2.8%) | 1 mW |

**The target was 5% at all times. A still desktop meets it. Continuous motion on both heads
does not.**

Driver power is what macOS attributes to the process and leaves out the GPU. During dense text,
whole-system GPU utilisation rose from 6 to 16% with the C encoder to 36 to 51% with this one.
Utilisation is relative to the current clock, and GPU power was not measured.

## Overlapped writes

The first GPU build that ran live waited for each USB write before encoding the other head. On
dense text it delivered 43 / 52 fps and replaced 98 frames in 5 s, worse than the C encoder.
`oizys_session_bulk_out_begin` now leaves one write per head running while the other head
encodes. It is still one USB request per frame. A failed write is reported by the next frame
or clock tick for that head.

One consequence for the diagnostic log: "processing" and "capture-age-at-USB" now end when the
write is submitted, so they are not comparable with older reports.

## Without capture

A feeder that opens the dock through the driver's own entry points and presents prepared
surfaces, with polling running, isolates encode, control and USB. The C row is the same feeder
with the Metal encoder made to fail on frame 400. Both heads carried on with no failed writes,
which also tested the fallback on hardware.

| Encoder | Rate per head | CPU | Frames delivered, both heads |
| --- | ---: | ---: | ---: |
| C | 60 fps | 156% | 119.9/s |
| GPU | 60 fps | 6.8% | 120.0/s |
| GPU | 30 fps | 4.5% | 59.9/s |
| GPU, full-range noise | 60 fps | 4.3% | 48.8/s |
| Polling only | none | 1.7% | 0 |

Polling costs a fixed 1.6 to 1.8%. The rate was left alone because the dock drops HDMI without
it. Submitting to the GPU and waiting costs about 0.28 ms of CPU per frame, and the USB write
about 0.13 ms. Nearly all of it is kernel time. A Metal residency set made no measurable
difference and was not kept.

## Method and limits

- Mac15,12, M3 MacBook Air, macOS 27.3. Two 1920 x 1080 dock heads. No other external display
  was attached.
- CPU and power come from `proc_pid_rusage` over 5 s windows (8 s for still), one run each.
- `Tests/Support/gpu_test.c` compared 312 frames from both encoders. All were identical.
- The user checked both dock monitors by eye after installation and said they look right.
- Not measured: battery life, long sessions, or a third external display.

# hw-test.yml on tron, timed-dma image, 2026-12-01 (P3b phase exit)

These are three consecutive green runs of `.github/workflows/hw-test.yml` on
`main` at libdatax `59922ea`, each dispatched with `place=tron` and
`image=timed-dma`. The lab runner (`hw-nemo`) booted tron over JTAG once per
run from the boot set pinned in `tests/hardware/images.json` (timed-dma, XSA
`fca16ba7…`). Each run is therefore a separate JESD link bring-up. It ran
`tests/hardware` against that boot. The files here are the runs' uploaded
artifacts, which `scripts/hw/redact.py` redacted on the runner; the board's
`unique_id` in the iio context is redacted here too.

| Run | Files | Result | Loopback offset (10 runs) |
|---|---|---|---|
| [46724171079](https://github.com/tfcollinsinc/libdatax/actions/runs/46724171079) | `*-46724171079.*` | 33 passed | 109 ×10 = 13 + 3·32 |
| [46727307456](https://github.com/tfcollinsinc/libdatax/actions/runs/46727307456) | `*-46727307456.*` | 33 passed | 109 ×10 = 13 + 3·32 |
| [46729631226](https://github.com/tfcollinsinc/libdatax/actions/runs/46729631226) | `*-46729631226.*` | 33 passed | 109 ×10 = 13 + 3·32 |

Every boot passed every P3b test (`test_hw_timed_stream.py`) with the same values:

- **Timed capture (RX_ARM, TIMESTAMPS):** block 0's `timestamp_ticks` is exactly
  T + 5 ticks. That is (1 + 8 stripped frames) at 245.76 MSPS on Tick's 122.88 MHz
  clock, and the time source is `PPS_ALIGNED`. Tick's edge capture equals T.
- **Loopback alignment (TX_ARM, REQ-TEST-023):** TX and RX `start_at` at the
  same T. The first-sample offset is 109 in all 10 runs of each boot.
  - It is fixed per boot but moves by whole JESD multiframes (32 frames)
    between boots. That is the P3b spec's decision 5 as amended for
    datax_sdk_sdr#41, ruling (a).
  - These three boots all landed on n = 3. An earlier pair of boots measured
    109 and 141.
- **Gated burst (STREAM_GATE):** the TX gate closes at T + 20 ms and opens at
  T + 40 ms. In all 3 bursts per boot, both edges land on the pinned
  constant (−7 frames) with a residual spread of 0.
- **Chip B FHM:** timed tunes on chip B, with PLL readback. Enabling FHM does
  not move its LO.

P3a timed control (`test_hw_timed.py`) and the P2 streaming suite, including TX
and the digital loopback on ch0–ch3, pass on the same image as its regression.

The libiio pin is `6534f14215f4738cec224bf50f13f475fe5264a6`. The image
hashes are in each evidence JSON (`image_hashes`).

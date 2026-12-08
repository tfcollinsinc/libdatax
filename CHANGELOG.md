# Changelog

All user-visible changes to libdatax: the C API, the `datax` Python package,
the boards and images it is validated on, and its support manifest
(REQ-DOC-008 in the [SDK requirements](https://tfcollins.github.io/datax_sdk_sdr/requirements-documentation.html)).
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and
versions follow [Semantic Versioning](https://semver.org/) with the 0.x rule:
a minor bump may change the API. `scripts/release/check_version.py` keeps this
file, `CMakeLists.txt`, `include/datax/datax.h` and `pyproject.toml` in step;
[RELEASING.md](RELEASING.md) is the release procedure.

## [Unreleased]

### Added

- A VITA 49.2 RX block source for the ADRV9361-Z7035's timed-streaming path
  (datax_sdk_sdr#13, route (a)): `src/stream_vrt.c` receives the vrt49
  framer's IF Data packets over UDP behind the stream block seam, fills
  blocks in ring order, records each block's first-sample VRT stamp, and
  reports a lost or malformed packet as an overflow. `datax_internal_vrt_*`
  parse a packet and convert a stamp to Tick ticks with the measured beats
  per PPS (hopcap `timebase.vrt_to_tick_ticks`). Internal only: the adrv9361
  image binding and the lablp leg follow. Golden vectors from hopcap's codec
  in `tests/vectors/vrt_packets.json`.
- Release tooling: `scripts/release/check_version.py` (version consistency and
  release notes), `scripts/release/release_pins.py` (per-board release pins
  from `hw-test.yml` outputs), the `release.yml` workflow and `RELEASING.md`.
- AD936x FastLock timed tunes on the ADRV9361-Z7035 (hopcap's adrv9361
  image): `stage_hop_table` stores up to 8 frequencies as FastLock profiles in
  both LOs, and `queue_tune` / a timed `set_frequency` select one through Tick
  GPIO lines 0-2 (CTRL_IN[3:1]). RX and TX hop together; an immediate
  `set_frequency` returns `-EBUSY` while a table is staged.
- Python: `Scheduler.at(t).tune(hz, ch, report=False)`; an AD936x FastLock
  tune reports only when asked.
- Hardware suite: `DATAX_HW_IMAGE=adrv9361` (hopcap's ADRV9361-Z7035 image on
  lablp) and `tests/hardware/test_hw_fastlock.py` (marker `fastlock`).
- Short RX blocks (libdatax#39, the libdatax half of datax_sdk_sdr#39): built
  against a libiio with `iio_block_get_bytes_used()` (tfcollins/libiio#8), an
  RX block the DMA ended early (a gate closed mid-block) reports only the
  frames it holds in `valid_samples`, `recv` stops at its end, and the next
  block reads `discontinuous`. On a timed stream that block carries the next
  opening's capture tag, which is stripped and restarts the timestamps.
  Against an older libiio every block is taken whole, as before. Needs an
  AXIS-source RX DMA in the image to happen on hardware.
- `pins.json`: libiio moves to tfcollins/libiio `5f71e53` (feature/daqiri-udp
  with #8), so CI builds the short-block path and runs `test_stream_rx_short`.
- `hw-test.yml`: a `lablp-adrv9361` leg (`scripts/hw/lablp-run.sh`) that boots
  lablp, loads hopcap's adrv9361 image at runtime (four files pinned in
  `tests/hardware/images.json`) and runs the FastLock suite. `pins.json`:
  hopcap moves to `2aaaef5` for `hopcap.lab.lablp`, and labgrid-plugins to
  #212 (JTAG boot of a Zynq-7000 whose SD card works).
- `support.json`: `fastlock-hop` and `sdk-timed` are validated on the
  ADRV9361-Z7035 by the first green `lablp-adrv9361` leg (run 47901867642,
  `docs/evidence/ci/2026-12-07-lablp-adrv9361/`).

## [0.1.0] - Unreleased

The first release: the SDK core over libiio v1 with immediate streaming on
three boards and timed control and timed streams on the ADRV9009-ZU11EG.
The [support matrix](https://tfcollins.github.io/datax_sdk_sdr/support-matrix.html)
says what is validated where, and `docs/releases/v0.1.0/` holds this
release's pins and completed checklist.

### Added

- **Context and devices (P1).** `datax_context` over a libiio v1 URI with
  device folding (the ADRV9009 pair is one 4R4T device), immediate verbs for
  the AD936x and ADRV9009 families (LO, sample rate, bandwidth, gain), the
  capability table probed from the context, and the library version
  (`datax_context_get_version`).
- **Streaming (P2).** RX and TX stream objects over AXI-DMAC: copying
  `recv`/`send` and zero-copy `get_block`/`put_block` in both directions,
  one-shot and cyclic TX, overflow and underflow detection,
  and the `RxStream`/`TxStream` Python classes with the `numpy` extra.
- **Timed control (P3a).** A scheduler per device over Tick: commit and flush,
  completions and events, timed GPIO, timed tunes through the Talise
  frequency-hopping mode, device time with PPS alignment and an internal-clock
  fallback, and MCS verification.
- **Timed streams (P3b).** RX and TX `start_at` on the Tick DMA gate, mid-stream
  TX gating, capture timestamps on RX blocks, and chip-B timed tunes on the
  ZU11EG `timed-dma` image.
- **Python package `datax`.** ctypes bindings for everything above, plus
  `python -m datax.doctor` and runnable examples in `examples/python/`.
- **Hardware suite.** `tests/hardware` and `hw-test.yml`: the ZU11EG on three
  pinned images (stock, hopcap-sfp, timed-dma), and the ADRV9009/ZC706 and
  ADRV9361-Z7035 on the labgrid catalog's Kuiper image.

### Validated on

| Board | Validated | Evidence |
|---|---|---|
| ADRV9009-ZU11EG | immediate RX/TX, timed GPIO, timed tunes (FHM), SDK timed control, timed capture, timed TX start, stream gate, timestamps | `docs/evidence/ci/2026-11-11-tron`, `docs/evidence/ci/2026-12-01-tron-timed-dma` |
| ADRV9009 / ZC706 | immediate RX/TX | `docs/evidence/ci/2026-11-23-zc706` |
| ADRV9361-Z7035 | immediate RX/TX | `docs/evidence/ci/2026-11-23-lablp` |

### Known limitations

- libdatax timed control has not run on the ZC706 or the Z7035; their timed
  rows are Tick and hopcap results below the SDK
  ([datax_sdk_sdr#11](https://github.com/tfcollins/datax_sdk_sdr/issues/11),
  [platform page](https://tfcollins.github.io/datax_sdk_sdr/platform-adrv9361-z7035.html)).
- RX gating is `start_at` only; mid-stream RX gating is
  [datax_sdk_sdr#39](https://github.com/tfcollins/datax_sdk_sdr/issues/39).
- No RF-measured settle or phase coherence: `PHASE_COHERENT` stays false on
  the ZU11EG images (REQ-TEST-031, REQ-TEST-032).
- Needs the libiio v1 fork pinned in `pins.json`
  (`tfcollins/libiio`, `feature/daqiri-udp`); it talks to the stock v0 `iiod`.

[Unreleased]: https://github.com/tfcollinsinc/libdatax/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/tfcollinsinc/libdatax/releases/tag/v0.1.0

# hw-test.yml on the ADRV9361-Z7035 (lablp), hopcap adrv9361 image, 2026-12-07

This is the first green `lablp-adrv9361` leg of `.github/workflows/hw-test.yml`
on `main`: [run 47901867642](https://github.com/tfcollinsinc/libdatax/actions/runs/47901867642)
(job `lablp-adrv9361`), dispatched with `place=lablp-adrv9361` at libdatax
`1bc5eae` (the merge of #41). The lab runner (`hw-nemo`) ran
`scripts/hw/lablp-run.sh`:

1. It checked the four runtime-load files against `tests/hardware/images.json`
   (`lablp.adrv9361`: hopcap `d724b57`, hopcap CI run 46405892854).
2. labgrid booted lablp (power cycle, JTAG U-Boot bootstrap with
   labgrid-plugins #212, then the SD card's Kuiper 2023_R2_P1).
3. `scripts/hw/lablp_session.py` drove hopcap's `LablpSession` (hopcap
   `2aaaef5`) through its four stages, `connect`, `push`, `load` and `devices`.
   This loaded `system_top.bin` through the FPGA manager and applied
   `hopcap.dtbo` with the Tick and vrt49 modules loaded.
4. It ran the FastLock suite against that image with `DATAX_HW_IMAGE=adrv9361`.

| Test | Result |
|---|---|
| `test_hw_fastlock.py::test_close_restores_driver` | passed |
| `test_hw_fastlock.py::test_capability` | passed |
| `test_hw_fastlock.py::test_stage_sets_pin_select` | passed |
| `test_hw_fastlock.py::test_immediate_set_frequency_busy` | passed |
| `test_hw_fastlock.py::test_reserved_profile_lines` | passed |
| `test_hw_fastlock.py::test_hop_sequence_on_time` | passed |
| `test_hw_fastlock.py::test_spacing_refused` | passed |
| `test_hw_stream_smoke.py::test_caps_row` | passed |

8 passed, 0 failed, 0 skipped; the step ended `lablp-run: adrv9361 exit 0`.

What this covers:

- **FastLock hop (`fastlock-hop`).** The board reports `fastlock_hop` with a
  hop table depth of 8. Staging a table switches both LOs to FastLock pin
  select and parks on profile 0, which the AD9361 Fast Lock Setup registers
  read back. Eight timed tunes, 1 ms apart, visit every profile. The last one
  reports `OK` with `executed_ticks == requested_ticks`. Tick's `late_count`
  does not rise during the hops. Immediate `set_frequency` is refused with
  `-EBUSY` while a table is staged, and tunes closer than the 15 us settle
  are refused with `-EINVAL`. Closing the context restores the driver's own
  pin-control state.
- **SDK timed control (`sdk-timed`).** The same tests run through the C
  library and the Python scheduler: commit, flush, a reported completion with
  its requested and executed ticks, and device time read from Tick.

What this does not cover: RF-measured settle (datax_sdk_sdr#12; hopcap
measured the hop window at 2.2-13.4 us after the Tick timestamp on this
bench), an external PPS on Tick's `pps_in` (datax_sdk_sdr#14; this image uses
its internal 1PPS), and timed streaming on this board, which is the VRT
framer path (datax_sdk_sdr#13).

The run's redacted evidence (`evidence-lablp-adrv9361.json`,
`junit-lablp-adrv9361.xml` and the bring-up log) is the run's
`hw-lablp-adrv9361` artifact, kept until 2027-03-07. It is not copied here
because the artifact store could not be reached from where this page was
written; the test results above come from the job log.

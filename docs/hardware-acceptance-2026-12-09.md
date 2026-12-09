# RSP1 hardware acceptance — 2026-12-09

Hardware-tested source: d35f12ee2516747a601893f195a587ced7135cb0.
Environment: BG5JSU DragonOS guest, VMware xHCI, RSP1 serial 0000000001,
OpenRSP 3.15.2-49, SoapySDR ABI 0.8.

| Test | Result |
|---|---|
| CF32 500k / 1M / 2M / 8M, 20 start/stop cycles each | 80/80 cycles, 80 successful Init and 80 successful Uninit, zero overflow |
| CF32 500 kS/s 1800 s | 899989504 samples, 499989 S/s |
| CF32 2 MS/s 1800 s | 3599908864 samples, 1999930 S/s |
| CF32 8 MS/s 1800 s | 14399913984 samples, 7999890 S/s |
| USBMON | 616 Bulk IN submissions and 616 successful completions in 10 s |
| OpenWebRX+ FT8 | approximately one hour, successful reception/decoding |
| BPM, HFDL, cross-band / sample-rate switching | operator confirmed normal |

Every T3 and T4 run returned one timeout; no T3 timeout-health logs were
reported, consistent with the reset path, not conclusive proof.
No new kernel USB error was reported during T4. Earlier re-enumeration
12:09:06–08 was not independently attributed.
The operator accepted release on these tests. T6 24/72h, spontaneous-stall
recovery, quantitative IQ integrity, and separate T5.5 50-toggle stress
test were not confirmed. Original stall root cause remains open.

The master integration retains the tested single-channel buffer path and
upstream tuner settings/paired channel capability, but the merged binary
has not been run on hardware. Dual-tuner mock tests are not RSPduo hardware
validation. Continue running the tested d35f12e module on OL87 if no new
features are needed.

# SoapySDRPlay3-Fix 0.5.3-bg5jsu.1

First formal fork release. Implements real API stream restart, stable FIFO
ownership, CF32/CS16, runtime USB mode and timeout diagnostics. Preserves
upstream RSPduo paired reception and per-channel tuner settings.

RSP1 hardware-tested baseline: d35f12e — 80 real start/stop cycles, 90 min
independent reception (500 kS/s / 2 / 8 MS/s), USBMON Bulk, FT8, BPM, HFDL,
band and sample-rate changes. No FIFO overflows in T3/T4. See the full
hardware acceptance report in docs.

The integrated release is CI-tested, not independently hardware-tested.
RSPduo hardware testing, 24/72h soak and spontaneous stall recovery remain
unverified. The original USB/IQ stall root cause is not proven.
Linux assets were compiled on Ubuntu 24.04 with Soapy ABI 0.8 and OpenRSP
3.15.2-49 SDK. Build from source on other distributions, including DragonOS.
No OpenRSP service or SDK binary is distributed in these assets.

Set SOAPY_SDRPLAY_USB_MODE=bulk (or usb_transfer_mode setting); CMake option
STREAMING_USB_MODE_BULK selects default mode.

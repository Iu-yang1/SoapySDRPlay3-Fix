# BG5JSU RSP1 recovery experiment

Baseline: 6cc3131 (the deployed module). The RSP1 test baseline is d35f12e. Master integrates the upstream RSPduo
paired channel capability. Hardware acceptance applies to the baseline,
not the integrated binary; see hardware-acceptance-2026-12-09.md. No OpenRSP, kernel, USB controller or OpenWebRX+ changes.

- setup/close own handles; activate/deactivate are idempotent; the last active
  channel performs actual API Uninit. A failed Uninit is logged and retried
  before another Init. StopPending is reported, not spun on indefinitely.
- Callback pointer lifetime is protected; API calls are outside callback locks.
  Direct buffer handles must be returned before close, as required by the
  caller's stream lifetime contract.
- Fixed-slot FIFO separates filling, ready and acquired buffers; unread/held
  buffers cannot be overwritten. CF32 conversion uses memcpy.
- Timeout log includes callback age/count, received/delivered/dropped samples,
  raw sequence discontinuities (not proof of RF sample loss), and ready slots.
- Set SOAPY_SDRPLAY_USB_MODE=bulk or isochronous in the connector's process
  environment; default is selected by the original CMake option.
  The Soapy setting usb_transfer_mode accepts auto/bulk/isochronous and
  overrides the environment at the next full API activation (not mid-stream).
  readSetting("stream_health") returns a live diagnostic snapshot including
  API call counters. The snapshot must be read in the owning process; do not
  open a second SDR client just to query it. read_delivered counts readStream
  copies only, not direct-buffer users; overflow_dropped excludes reset drains.
- tests/stream_health.cpp exercises the production session/health helper with
  simulated Init/Uninit failures and repeated cycles. tests/mock_api_stream.cpp
  runs the actual driver against simulated API entry points and exercises
  CS16/CF32, held buffer overflow, failed Init/Uninit, and restart.
- The old baseline also receives an API lock RAII fix equivalent to upstream
  5cf0fe9. Device removal wakes readers and returns a stream error.

Build on the DragonOS VM using its installed SDK:
```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSTREAMING_USB_MODE_BULK=ON -DRF_GAIN_IN_MENU=ON
cmake --build build -j$(nproc)
```

Run standalone mock test:
```sh
g++ -std=c++11 -Wall -Wextra -Werror -I. tests/stream_health.cpp -o /tmp/stream-health && /tmp/stream-health
```

Stop OpenWebRX+ before replacing the module; back up the working Bulk module
to a new path. Check ldd, start the service, verify logs for BG5JSU API Init OK.
During a stall preserve USBMON and journal evidence before further changes.
Recovery success requires new IQ and actual decoded signals, not just Init OK.
Run a fixed-profile 24 h test and repeated deactivate/activate cycles.
The original cause of the stall remains unproven.

Hardware test (with OpenWebRX stopped):

```sh
g++ -std=c++11 tests/hardware_recovery.cpp -lSoapySDR -o /tmp/hardware-recovery
SOAPY_SDRPLAY_USB_MODE=bulk /tmp/hardware-recovery 14075000 500000 20 5
```
The probe checks actual CF32 sample delivery across repeated activation cycles.

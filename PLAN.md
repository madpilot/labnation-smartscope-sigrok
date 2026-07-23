# Plan: SmartScope sigrok Driver

## Feasibility Assessment

**Verdict: Feasible.** The SmartScope can be supported as a native libsigrok hardware driver.

### Why it works

sigrok's driver model maps cleanly onto the SmartScope's architecture:

| SmartScope requirement | sigrok mechanism |
|------------------------|-----------------|
| USB bulk transfers via libusb | Standard `sr_usb_dev_inst` + `libusb_bulk_transfer` |
| FPGA bitstream upload at connect | `sigrok-firmware` pattern; used by `dreamsourcelab-dslogic`, `saleae-logic16`, `kingst-la2016` |
| 2 interleaved 8-bit analog channels | Identical to `hantek-6xxx` driver (the closest existing template) |
| Per-channel coupling (AC/DC) | `SR_CONF_COUPLING` per channel group |
| Per-channel gain/vertical range | `SR_CONF_VDIV` per channel group |
| Variable sample rate via decimation | `SR_CONF_SAMPLERATE` |
| Trigger (edge, level, channel, pulse width) | `SR_CONF_TRIGGER_SOURCE`, `SR_CONF_TRIGGER_SLOPE`, `SR_CONF_TRIGGER_LEVEL` |
| Logic analyser (8-ch, shares one analog ch) | `SR_CHANNEL_LOGIC` channels, same as `fx2lafw` |
| Per-device calibration in EEPROM | Read at `dev_open`, applied during data conversion |

### Blockers and risks

| Risk | Severity | Mitigation |
|------|----------|-----------|
| FPGA bitstream license | Medium | The `.bin` files ship in the open-source repo (GPLv3). Confirm redistribution is permitted; use `sigrok-util` extraction script as fallback |
| Calibration complexity | Medium | EEPROM read is already documented in the protocol; apply linear `y = a*x + b*offset + c` coefficients |
| ADC timing calibration ramp | Low | Must reproduce the ramp test on init; the algorithm is fully documented in `SmartScope.cs` |
| No AWG support in sigrok output model | Low | Out of scope for v1; implement as a separate `sr_output` module later |
| C reimplementation of C# code | Low | Protocol is clean and well-bounded; `hantek-6xxx` is a near-identical template |

---

## Driver Architecture

The driver lives at `src/hardware/labnation-smartscope/` inside the libsigrok source tree.

```
src/hardware/labnation-smartscope/
  api.c        — sr_dev_driver entry points (scan, open, close, config, acquire)
  protocol.c   — USB command encoding, data acquisition loop, packet parsing
  protocol.h   — Constants, structs, enums (mirrors PROTOCOL.md)
```

The closest reference driver to copy from is **`src/hardware/hantek-6xxx/`** — same 2-channel 8-bit interleaved design, FPGA/FX2 style init, libusb bulk I/O.

---

## Phases

### Phase 1 — Firmware extraction and packaging

**Goal**: have the FPGA bitstream available as a sigrok firmware file.

1. Confirm the license of the `.bin` bitstream files in the SmartScope repo.  
   - They live at `DeviceInterface/blobs/SmartScope_<model>.bin`.  
   - The repo is GPLv3; if the blobs are covered, they can go directly into `sigrok-firmware`.  
   - If not, write a `sigrok-util` extraction script that pulls them from the vendor app archive.

2. Name the firmware file following sigrok convention:
   ```
   labnation-smartscope.bin
   ```
   (One bitstream covers all serial-number variants; the model byte only selects calibration data, not a different bitstream.)

3. Install to `$prefix/share/sigrok-firmware/labnation-smartscope.bin`.

**Deliverable**: firmware file + extraction/packaging script.

---

### Phase 2 — Skeleton driver (device scan and open)

**Goal**: `sigrok-cli --driver labnation-smartscope --scan` detects the device.

1. Create `src/hardware/labnation-smartscope/` with `api.c`, `protocol.c`, `protocol.h`.

2. Implement `scan()`:
   - Walk libusb device list, match VID `0x04D8`, PID `0x0052` or `0xF4B5`.
   - Create `sr_dev_inst` with two analog channel groups (`CH1`, `CH2`) and one 8-channel logic group (`LA`).
   - Declare supported options:
     ```
     SR_CONF_SAMPLERATE
     SR_CONF_LIMIT_SAMPLES
     SR_CONF_VDIV          (per channel group)
     SR_CONF_COUPLING      (per channel group)
     SR_CONF_TRIGGER_SOURCE
     SR_CONF_TRIGGER_SLOPE
     SR_CONF_TRIGGER_LEVEL
     SR_CONF_NUM_LOGIC_CHANNELS
     ```

3. Implement `dev_open()`:
   - Claim USB interface 0.
   - Open EP1 IN (data), EP2 OUT (cmd write), EP3 IN (cmd response).
   - Query PIC firmware version (verify device is alive).
   - Upload FPGA bitstream via `PROGRAM_FPGA_START` / bulk write loop / `PROGRAM_FPGA_END`.
   - Read EEPROM calibration data (gain coefficients for each channel × divider × multiplier combination).
   - Run full FPGA init sequence (see PROTOCOL.md §10, steps 9–10).
   - Run ADC timing calibration (ramp test).

4. Implement `dev_close()`: flush data pipe, release interface, close USB handle.

5. Register driver in `configure.ac` and `Makefile.am`, enable via `--enable-labnation-smartscope`.

**Deliverable**: device appears in `--scan` output; open/close cycle completes without error.

---

### Phase 3 — Configuration (config_get / config_set)

**Goal**: all sigrok configuration parameters map to FPGA registers.

Implement `config_get()` and `config_set()` for:

| sigrok key | FPGA register / strobe | Notes |
|------------|----------------------|-------|
| `SR_CONF_SAMPLERATE` | `REG.INPUT_DECIMATION` | Samplerate = 100e6 / 2^n; expose discrete list |
| `SR_CONF_VDIV` | `REG.DIVIDER_MULTIPLIER` | Per channel; map V/div to div/mul index pair |
| `SR_CONF_COUPLING` | `STR.CHA_DCCOUPLING` / `STR.CHB_DCCOUPLING` | AC=0, DC=1 |
| `SR_CONF_TRIGGER_SOURCE` | `REG.TRIGGER_MODE` bits [3] and [2] | channel A/B or external |
| `SR_CONF_TRIGGER_SLOPE` | `REG.TRIGGER_MODE` bits [5:4] | rising/falling/either |
| `SR_CONF_TRIGGER_LEVEL` | `REG.TRIGGER_LEVEL` | convert V → ADC code via calibration |
| `SR_CONF_NUM_LOGIC_CHANNELS` | `STR.LA_ENABLE`, `STR.LA_CHANNEL` | 0 = disable LA; 8 = enable on ChA or ChB |

After any config change, call `CommitSettings()` equivalent:
- `Commit()` dirty registers to device.
- Assert `STR.SCOPE_UPDATE` and/or `STR.VIEW_UPDATE` as required.

**Deliverable**: `sigrok-cli --driver labnation-smartscope --config samplerate=10000000 ...` works.

---

### Phase 4 — Acquisition loop

**Goal**: live data flows to PulseView / sigrok-cli.

1. In `dev_acquisition_start()`:
   - Send `STR.ACQ_START` strobe.
   - Register a libusb event source with `usb_source_add()`.

2. In the receive callback (polled via GLib event loop):
   - Read 64-byte header from EP1.
   - Validate magic bytes `'L'`, `'N'`.
   - If `TimedOut` flag: skip.
   - If `IsOverview` flag: read 4096 bytes overview, optionally send as overview packet.
   - Otherwise: read `n_bursts × bytes_per_burst` bytes.
   - Deinterleave: odd bytes → ChA, even bytes → ChB.
   - If `STR.LA_ENABLE` set: treat one channel's raw bytes as 8-bit digital bus, split into 8 logic channels using `SR_DF_LOGIC`.
   - Apply calibration (`voltage = byte × coeff[0] + yOffset × coeff[1] + coeff[2]`) to produce float voltage values.
   - Send `SR_DF_ANALOG` packets per channel via `sr_session_send()`.
   - Track `acquisition_id` to detect new acquisitions.

3. In `dev_acquisition_stop()`:
   - Send `STR.ACQ_STOP` strobe.
   - Send `SR_DF_END` packet.

**Deliverable**: `sigrok-cli --driver labnation-smartscope --samples 10000 -O csv` produces correct voltage data.

---

### Phase 5 — Trigger and acquisition modes

**Goal**: hardware trigger works correctly in PulseView.

1. Map `AcquisitionMode` to sigrok capture modes:
   - `Auto` → free-run (always data, `STR.FORCE_TRIGGER` fallback)
   - `Normal` → wait for trigger
   - `Single` → single capture then stop

2. Map trigger edge/level/channel settings to the `REG.TRIGGER_MODE` and `REG.TRIGGER_LEVEL` registers (see PROTOCOL.md §7).

3. Implement `STR.FORCE_TRIGGER` in `dev_acquisition_start()` for Auto mode (to avoid stalling when no trigger occurs).

4. Handle `HeaderFlags.AwaitingTrigger` and `HeaderFlags.Armed` to surface trigger state to PulseView.

**Deliverable**: edge trigger on CH1 works; PulseView shows triggered waveform correctly positioned.

---

### Phase 6 — Logic analyser support

**Goal**: 8 digital channels visible in PulseView when LA mode is enabled.

1. When `SR_CONF_NUM_LOGIC_CHANNELS` is set to 8, enable `STR.LA_ENABLE` and set `STR.LA_CHANNEL` to select which analog channel is sacrificed.

2. In the acquisition loop, when LA is enabled, the raw bytes from the sacrificed channel are an 8-bit parallel bus. Repack into a byte array and send as `SR_DF_LOGIC` with `unitsize=1`.

3. Digital trigger masks (`REG.DIGITAL_TRIGGER_RISING` / `_FALLING` / `_HIGH` / `_LOW`) should be written when digital trigger conditions are set.

**Deliverable**: `sigrok-cli --driver labnation-smartscope --channels D0,D1,D2 --samples 1000` captures logic data.

---

### Phase 7 — Polish and upstream submission

1. Write `README` for the driver (firmware location, usage, known limitations).
2. Add device to sigrok's hardware support wiki page.
3. Write `sigrok-util` extraction script for the FPGA bitstream if redistribution is not clear-cut.
4. Submit patch series to `sigrok-devel` mailing list per the sigrok contribution process.
5. Optional: implement AWG support as a separate output module (`SR_OUTPUT_*`).

---

## File Reference Map (C# → C)

| C# source | C driver file | Key translation |
|-----------|---------------|-----------------|
| `SmartScopeInterfaceUsb.cs` | `protocol.c` | `usb_write_cmd()`, `usb_read_response()`, `usb_command_header_*()` |
| `SmartScopeHardwareLibUsb.cs` | `protocol.c` | `libusb_bulk_transfer()` calls on EP1/EP2/EP3 |
| `ScopeConstants_GEN.cs` | `protocol.h` | `enum reg`, `enum str`, `#define` constants |
| `ISmartScopeHardwareUsb.cs` | `protocol.h` | `struct smartscope_header` (64-byte header) |
| `SmartScope.cs` `InitializeHardware()` | `api.c` `dev_open()` | FPGA flash + init sequence |
| `SmartScope.cs` `GetScopeData()` | `protocol.c` acquisition callback | Header parse + data split |
| `SmartScopeSettings.cs` `SetVerticalRange()` | `api.c` `config_set()` | V/div → divider/multiplier index |
| `SmartScopeSettings.cs` `TriggerValue` setter | `api.c` `config_set()` | Trigger register packing |
| `SmartScopeRom.cs` | `protocol.c` `read_eeprom_calibration()` | Calibration coefficient extraction |

---

## Estimated Effort

| Phase | Effort | Prerequisite |
|-------|--------|--------------|
| 1 — Firmware packaging | 1–2 days | License confirmation |
| 2 — Skeleton driver | 3–5 days | Phase 1 |
| 3 — Configuration | 2–3 days | Phase 2 |
| 4 — Acquisition loop | 3–5 days | Phase 3 |
| 5 — Trigger modes | 2–3 days | Phase 4 |
| 6 — Logic analyser | 1–2 days | Phase 4 |
| 7 — Polish + upstream | 2–3 days | Phases 1–6 |
| **Total** | **~3–4 weeks** | |

The single biggest dependency is the FPGA bitstream license. Everything else is a mechanical (though careful) translation of well-documented C# into C following the `hantek-6xxx` template.

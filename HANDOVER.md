# SmartScope → sigrok Driver: Handover Document

## What this is

A new libsigrok hardware driver for the **LabNation SmartScope** USB oscilloscope/logic analyser.
The SmartScope is a 2-channel, 100 Msps, 8-bit USB oscilloscope with an optional 8-channel logic
analyser and an arbitrary waveform generator (AWG). It is fully open-source (hardware + software,
GPLv3) but has never had a sigrok driver.

This repo contains the research artefacts. The actual libsigrok driver source has not been written
yet — that is the job for the next session.

---

## Repo contents

| File | Description |
|------|-------------|
| `PROTOCOL.md` | Complete reverse-engineered USB protocol (read this first) |
| `PLAN.md` | Phase-by-phase implementation plan with effort estimates |
| `HANDOVER.md` | This file |

---

## Key source repositories

| Repo | What to read |
|------|-------------|
| https://github.com/labnation/DeviceInterface | The reference implementation (C#). All protocol details were taken from here. |
| https://github.com/labnation/SmartScopeApp | The GUI app (C#, uses DeviceInterface as a submodule). Less relevant. |
| https://github.com/sigrokproject/libsigrok | Where the new driver must live (`src/hardware/labnation-smartscope/`). |

The most important files inside DeviceInterface:

```
src/Hardware/SmartScopeInterfaceUsb.cs   ← USB command encoding (primary reference)
src/Hardware/ISmartScopeHardwareUsb.cs   ← Header struct + USB HAL interface
src/Hardware/ScopeConstants_GEN.cs       ← All register/strobe enums + header layout
src/Hardware/SmartScopeHardwareLibUsb.cs ← LibUSB endpoint wiring
src/Hardware/InterfaceManager.cs         ← VID/PID constants
src/Devices/SmartScope.cs               ← Init sequence + acquisition data parser
src/Devices/SmartScopeSettings.cs       ← Trigger/vertical/horizontal config translation
src/Devices/SmartScopeRom.cs            ← EEPROM calibration read
```

---

## USB device identification

| Property | Value |
|----------|-------|
| Vendor ID | `0x04D8` (Microchip) |
| Product ID | `0x0052` or `0xF4B5` |
| Configuration | 1 |
| Interface | 0 |
| EP1 IN | Bulk — acquisition data stream |
| EP2 OUT | Bulk — command write (max 32 bytes) |
| EP3 IN | Bulk — command response (always 16 bytes) |

---

## Closest existing sigrok driver to copy from

**`src/hardware/hantek-6xxx/`** — almost identical hardware model:
- 2 analog channels, 8-bit interleaved samples from EP1
- FPGA that needs a firmware/bitstream upload at connect time
- libusb bulk transfers
- Per-channel coupling (AC/DC) and gain (V/div)
- Calibration applied during data conversion

Start by copying the hantek-6xxx driver structure and adapting it.

---

## Protocol summary (see PROTOCOL.md for full detail)

### Commands (sent to EP2)
All start with header byte `0xC0`. Key commands:

```c
// 2-byte simple command
{0xC0, CMD}

// PIC read/write (4 bytes)
{0xC0, PIC_READ|PIC_WRITE, address, length}

// EEPROM read/write (4 bytes)
{0xC0, EEPROM_READ|EEPROM_WRITE, address, length}

// I2C write to FPGA (5 bytes + data)
{0xC0, I2C_WRITE, length+2, i2c_addr<<1, reg_addr, data...}

// I2C read from FPGA (4 bytes)
{0xC0, I2C_READ, i2c_addr, length}

// FPGA program start (4 bytes)
{0xC0, PROGRAM_FPGA_START, commands_high, commands_low}
```

Responses come back on EP3 as 16-byte packets. Data at byte offset 4 (or 5 for Flash).

### FPGA I2C addresses
- `0x0C` — settings registers (read/write)
- `0x0D` — ROM (read-only: calibration, FW version)
- `0x0E` — AWG

### Acquisition data (EP1)
Every read starts with a **64-byte header**:
```
[0] 'L'  [1] 'N'         — magic
[2] header_offset
[3] bytes_per_burst       — typically 64
[4-5] n_bursts            — uint16
[6-7] offset              — burst offset within acquisition
[10] flags                — HeaderFlags bitmask
[11] acquisition_id
[15..44] regs[30]         — snapshot of 30 FPGA registers
[45] strobes              — 5 strobe bits packed
```
After the header: `n_bursts × bytes_per_burst` bytes of interleaved Ch A / Ch B 8-bit samples.

**HeaderFlags**:
```
0x01 Acquiring  0x02 IsOverview  0x04 IsLastAcquisition
0x08 Rolling    0x10 TimedOut   0x20 AwaitingTrigger
0x40 Armed      0x80 IsFullAcquisition
```

### Voltage conversion
```c
voltage = (float)(raw_byte * coeff[0] + yoffset_byte * coeff[1] + coeff[2]);
```
`coeff[0..2]` are per-channel-per-gain-setting calibration values read from EEPROM at open time.

---

## Initialization sequence

Must be performed in `dev_open()` before any acquisition:

```
1.  Set USB config 1, claim interface 0
2.  Open EP1 IN, EP2 OUT, EP3 IN
3.  Send PIC_VERSION command → read 16-byte response (sanity check)
4.  Read EEPROM calibration (I2C address 0x0D via EEPROM_READ commands)
5.  Flash FPGA:
      a. Send PROGRAM_FPGA_START with command count =
             (bitstream_len / 32) + 256
      b. Sleep 10ms
      c. Reset EP1 (FlushDataPipe)
      d. Write bitstream in 32-byte chunks to EP2
      e. Write 256 × 32-byte 0xFF dummy packets to EP2
      f. Send PROGRAM_FPGA_END command
      g. Reset EP1 again
6.  Verify FPGA: read ROM registers FW_GIT0..FW_GIT3 via I2C
7.  Assert GLOBAL_RESET strobe
8.  Enable essentials: strobes ENABLE_ADC, ENABLE_RAM, ENABLE_NEG, SCOPE_ENABLE
9.  Configure MAX19506 ADC via SPI (through INIT_SPI_TRANSFER strobe):
      SOFT_RESET=90, POWER_MANAGEMENT=4→3, OUTPUT_PWR_MNGMNT=0,
      FORMAT_PATTERN=16, DATA_CLK_TIMING=24, CHA_TERMINATION=0,
      OUTPUT_FORMAT=0x02
10. Set default vertical range (±1V) and DC coupling on both channels
11. CommitSettings: flush dirty registers, assert SCOPE_UPDATE strobe
12. ADC timing calibration (ramp test):
      - Set FORMAT_PATTERN=80 (ramp mode)
      - Start acquisition with FORCE_TRIGGER
      - Read back samples, verify they are a monotonic ramp
      - Try ADC DATA_CLK_TIMING values {0,1,2,3,5,6,7} until ramp passes
      - Restore FORMAT_PATTERN=16
13. Set default acquisition depth (512K samples) and viewport
14. CommitSettings
```

---

## Key FPGA registers (write via I2C to 0x0C)

| Register | Addr | Notes |
|----------|------|-------|
| `DIVIDER_MULTIPLIER` | 3 | Ch gain: 4 bits per channel; bits[1:0]=div index, bits[3:2]=mul index |
| `CHA_YOFFSET_VOLTAGE` | 4 | Y-offset DAC byte |
| `CHB_YOFFSET_VOLTAGE` | 5 | Y-offset DAC byte |
| `TRIGGER_LEVEL` | 7 | Trigger level as ADC code |
| `TRIGGER_MODE` | 8 | bits[1:0]=mode, [2]=channel, [3]=source, [5:4]=edge, [7:6]=acq mode |
| `INPUT_DECIMATION` | 15 | Sample rate = 100e6 / 2^n |
| `ACQUISITION_DEPTH` | 16 | Depth = 2048 × 2^n |
| `TRIGGERHOLDOFF_B0..B3` | 17-20 | Holdoff in samples (32-bit LE) |
| `VIEW_BURSTS` | 26 | Viewport bursts (log2) |

Strobes are written by setting bits in a strobe register (REG 0) and then reading them back. Key ones:

| Strobe | Bit | Use |
|--------|-----|-----|
| `GLOBAL_RESET` | 0 | Assert on init |
| `LA_ENABLE` | 3 | Enable logic analyser (sacrifices one analog ch) |
| `SCOPE_ENABLE` | 4 | Must be set before acquisition |
| `SCOPE_UPDATE` | 5 | Latch acquisition settings |
| `FORCE_TRIGGER` | 6 | Immediate trigger |
| `ACQ_START` | 10 | Begin acquisition |
| `ACQ_STOP` | 11 | End acquisition |
| `CHA_DCCOUPLING` | 12 | DC=1, AC=0 |
| `CHB_DCCOUPLING` | 13 | DC=1, AC=0 |
| `ENABLE_ADC` | 14 | Must be set |
| `ENABLE_RAM` | 16 | Must be set |
| `ROLL` | 20 | Rolling/continuous mode |

---

## FPGA bitstream

The `.bin` files are embedded in the DeviceInterface repo under `blobs/`:
```
DeviceInterface/blobs/SmartScope_<BASE36_MODEL>.bin
```

One bitstream covers all units. The model byte from the serial number selects the calibration
data, not a different bitstream. For the sigrok driver, ship the single `.bin` as:
```
/usr/share/sigrok-firmware/labnation-smartscope.bin
```

The repo is GPLv3. The blobs directory appears to be covered but **confirm this before redistribution**.
If redistribution is blocked, write a `sigrok-util` extraction script (see PLAN.md Phase 1).

---

## Driver files to create

```
libsigrok/src/hardware/labnation-smartscope/
    api.c        ← sr_dev_driver entry points
    protocol.c   ← USB I/O, command encoding, init, acquisition loop
    protocol.h   ← all constants, enums, structs
```

### Build system changes (in libsigrok root)

**`configure.ac`** — add near other USB driver entries:
```m4
SR_DRIVER([LabNation SmartScope], [labnation-smartscope], [sr_labnation_smartscope_driver_info])
```

**`src/hardware/Makefile.am`** — add:
```makefile
if HW_LABNATION_SMARTSCOPE
libsigrok_la_SOURCES += \
    hardware/labnation-smartscope/api.c \
    hardware/labnation-smartscope/protocol.c \
    hardware/labnation-smartscope/protocol.h
endif
```

**`src/drivers.c`** — add extern and list entry (follow existing pattern).

---

## sigrok config keys to implement

```c
// Driver-level
SR_CONF_CONN

// Device-level get/set
SR_CONF_SAMPLERATE        // discrete: 100e6/2^n for n=0..9
SR_CONF_LIMIT_SAMPLES

// Per-channel-group
SR_CONF_VDIV              // map to divider+multiplier pair
SR_CONF_COUPLING          // AC / DC

// Trigger
SR_CONF_TRIGGER_SOURCE    // "CH1","CH2","EXT"
SR_CONF_TRIGGER_SLOPE     // "r","f","e"
SR_CONF_TRIGGER_LEVEL     // float volts

// Logic analyser
SR_CONF_NUM_LOGIC_CHANNELS  // 0 or 8
```

---

## Data feed packets to send

```c
// Analog (one packet per channel per chunk)
SR_DF_ANALOG   →  sr_datafeed_analog with float32 voltage array

// Logic (when LA enabled)
SR_DF_LOGIC    →  sr_datafeed_logic with unitsize=1, 8 bits per sample

// Framing
SR_DF_HEADER   →  sent once at acquisition start
SR_DF_END      →  sent once at acquisition stop
```

---

## Build environment needed

```bash
# Ubuntu/Debian
sudo apt install \
    autoconf automake libtool pkg-config \
    libusb-1.0-0-dev libglib2.0-dev \
    libzip-dev libglibmm-2.4-dev \
    git gcc make

# macOS (Homebrew)
brew install autoconf automake libtool pkg-config \
             libusb glib libzip

# Clone and bootstrap libsigrok
git clone git://sigrok.org/libsigrok
cd libsigrok
./autogen.sh
./configure --prefix=/usr/local --enable-labnation-smartscope
make -j$(nproc)
sudo make install
```

---

## Suggested first session checklist

- [ ] Clone libsigrok
- [ ] `./autogen.sh && ./configure` to verify build env works (without new driver)
- [ ] Copy `src/hardware/hantek-6xxx/` to `src/hardware/labnation-smartscope/` as starting point
- [ ] Wire it into `configure.ac`, `src/hardware/Makefile.am`, `src/drivers.c`
- [ ] Rename all `hantek_6xxx` symbols to `labnation_smartscope`
- [ ] Replace VID/PID constants
- [ ] Implement `protocol.h` (copy enums from `ScopeConstants_GEN.cs` → C enums)
- [ ] Implement `protocol.c`: `smartscope_write_cmd()`, `smartscope_read_response()`, `smartscope_flash_fpga()`, `smartscope_init_hardware()`
- [ ] Implement `api.c` `scan()` and `dev_open()` — get to the point where `--scan` works
- [ ] Build and iterate

---

## Gotchas to watch for

1. **10ms sleep after PROGRAM_FPGA_START** is required for the FPGA INIT pin to rise. Without it, the second plug-in attempt fails silently on some platforms.

2. **EP1 flush before and after FPGA flash** — call `libusb_clear_halt()` or submit and discard a read on EP1 to clear any stale data.

3. **ADC calibration is mandatory** — the scope silently outputs garbage if `DATA_CLK_TIMING` is wrong. Must run the ramp test on every `dev_open()`.

4. **Header magic check** — always validate `buffer[0]=='L' && buffer[1]=='N'` before parsing a header. On timeout or stale pipe data the magic will be wrong; discard and continue.

5. **`acquisition_id` tracking** — the FPGA increments this byte each time a new trigger fires. Track it to correctly assemble multi-burst acquisitions (the `offset` field tells you where in the acquisition this burst lands).

6. **Calibration coefficients** — stored per channel × per (divider, multiplier) combination. There are 3 dividers × 3 multipliers × 2 channels = 18 coefficient triples. Read them all at open time and cache.

7. **V/div to div/mul mapping** — valid dividers: `{1, 6, 36}`, valid multipliers: `{1.1, 2, 3}`. The front-end `baseRange ≈ 1.3V` (±0.65V) is divided by divider and multiplied by multiplier to get the actual input range. Walk from smallest range upward until the requested V/div fits.

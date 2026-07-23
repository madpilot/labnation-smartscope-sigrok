# LabNation SmartScope — libsigrok driver

A native [libsigrok](https://sigrok.org/wiki/Libsigrok) hardware driver for the
**LabNation SmartScope** USB oscilloscope / logic analyser.

The SmartScope is a 2-channel, 100 Msps, 8-bit USB oscilloscope with an optional
8-channel logic analyser and an arbitrary waveform generator (AWG). It is fully
open-source (hardware + software, GPLv3) but has never had an upstream sigrok
driver — until now.

---

## Repository contents

| Path | Description |
|------|-------------|
| `src/hardware/labnation-smartscope/api.c` | Driver API entry points (scan, open, close, config, acquire) |
| `src/hardware/labnation-smartscope/protocol.c` | USB I/O, command encoding, FPGA init, acquisition loop |
| `src/hardware/labnation-smartscope/protocol.h` | Constants, enums, structs, function prototypes |
| `src/hardware/labnation-smartscope/README` | Driver-specific usage notes and gotchas |
| `src/hardware/labnation-smartscope/Makefile.am.patch` | Lines to add to libsigrok's `Makefile.am` |
| `src/hardware/labnation-smartscope/configure.ac.patch` | Line to add to libsigrok's `configure.ac` |
| `PROTOCOL.md` | Reverse-engineered USB protocol reference |
| `PLAN.md` | Phase-by-phase implementation plan |
| `HANDOVER.md` | Session handover document (research artefacts) |

---

## Features

- **Device detection** — VID `0x04D8`, PID `0x0052` / `0xF4B5`
- **Automatic model selection** — decodes the USB serial number (LabNation Base36
  format) to select the correct model-specific FPGA bitstream (A10 – A18)
- **FPGA programming** — streams bitstream on every `dev_open()`
- **EEPROM calibration** — reads 54 gain coefficients from flash ROM at open time
- **ADC timing calibration** — ramp test across all valid `DATA_CLK_TIMING` values
  on every open; no manual calibration required
- **Analog acquisition** — 2 channels, calibrated float voltage output via `SR_DF_ANALOG`
- **Logic analyser** — 8 digital channels via `SR_DF_LOGIC` when LA mode is enabled
- **Sample rates** — 10 discrete rates from 100 MHz down to ~195 kHz (100 MHz / 2ⁿ,
  n = 0 … 9)
- **V/div** — 8 ranges from 10 mV/div to 2 V/div via hardware divider/multiplier
- **Coupling** — AC / DC per channel
- **Hardware trigger** — edge trigger (rising / falling / either) on CH1, CH2, or
  external; configurable level; auto / normal / single acquisition modes via
  `SR_CONF_TRIGGER_SOURCE`, `SR_CONF_TRIGGER_SLOPE`, `SR_CONF_TRIGGER_LEVEL`
- **Roll / continuous mode** — `SR_CONF_CONTINUOUS`; engages `STR_ROLL` on the
  FPGA when no sample limit is set, streaming indefinitely until interrupted
- **sigrok config keys** — `SR_CONF_CONTINUOUS`, `SR_CONF_SAMPLERATE`,
  `SR_CONF_VDIV`, `SR_CONF_COUPLING`, `SR_CONF_LIMIT_SAMPLES`, `SR_CONF_CONN`,
  `SR_CONF_TRIGGER_SOURCE`, `SR_CONF_TRIGGER_SLOPE`, `SR_CONF_TRIGGER_LEVEL`

---

## Dependencies

| Package | Ubuntu / Debian | Notes |
|---------|----------------|-------|
| `autoconf` | `autoconf` | Build system |
| `automake` | `automake` | Build system |
| `libtool` | `libtool` | Build system |
| `pkg-config` | `pkg-config` | Build system |
| `libusb-1.0` | `libusb-1.0-0-dev` | USB transport |
| `libglib-2.0` | `libglib2.0-dev` | GLib (required by libsigrok) |
| `libzip` | `libzip-dev` | Required by libsigrok |

```bash
sudo apt install autoconf automake libtool pkg-config \
    libusb-1.0-0-dev libglib2.0-dev libzip-dev
```

---

## Build

### 1. Clone libsigrok

```bash
git clone https://github.com/sigrokproject/libsigrok
cd libsigrok
```

### 2. Apply the driver

Copy the driver source files into place:

```bash
cp -r /path/to/this-repo/src/hardware/labnation-smartscope \
      src/hardware/labnation-smartscope
```

Apply the build system changes. Each `.patch` file in the driver directory
contains the exact lines to add (they are annotated text files, not unified
diffs). The three changes needed are:

**`configure.ac`** — add one `SR_DRIVER()` line in alphabetical order:
```m4
SR_DRIVER([LabNation SmartScope], [labnation-smartscope], [libusb])
```

**`Makefile.am`** — add a source block in alphabetical order:
```makefile
if HW_LABNATION_SMARTSCOPE
src_libdrivers_la_SOURCES += \
	src/hardware/labnation-smartscope/protocol.h \
	src/hardware/labnation-smartscope/protocol.c \
	src/hardware/labnation-smartscope/api.c
endif
```

> **Important:** the target must be `src_libdrivers_la_SOURCES`, not
> `libsigrok_la_SOURCES`. Using the wrong target compiles the files but
> does not link the driver, causing `--scan` to report
> `Driver labnation-smartscope not found.`

The `src/drivers.c` change is **not required** — the driver uses
`SR_REGISTER_DEV_DRIVER()` which self-registers via a linker section.

### 3. Install FPGA firmware

The FPGA bitstream files are taken from the
[LabNation DeviceInterface](https://github.com/labnation/DeviceInterface) repository
(GPLv3). Clone it and copy the blobs:

```bash
git clone --depth=1 https://github.com/labnation/DeviceInterface
```

Name each blob after the sigrok firmware convention. The driver selects the correct
file automatically from the device serial number:

```bash
FIRMWARE_DIR=/usr/local/share/sigrok-firmware   # adjust to your --prefix
mkdir -p "$FIRMWARE_DIR"

for f in DeviceInterface/blobs/SmartScope_*.bin; do
    model=$(basename "$f" .bin | sed 's/SmartScope_//')
    cp "$f" "$FIRMWARE_DIR/labnation-smartscope-${model}.bin"
done

# Generic fallback (used if model cannot be decoded)
cp DeviceInterface/blobs/SmartScope_A18.bin \
   "$FIRMWARE_DIR/labnation-smartscope.bin"
```

### 4. Configure and build libsigrok

```bash
./autogen.sh
./configure --prefix=/usr/local --enable-labnation-smartscope
make -j$(nproc)
sudo make install
```

To build **only** the SmartScope driver (faster iteration):

```bash
./configure --prefix=/usr/local \
            --disable-all-drivers \
            --enable-labnation-smartscope
make -j$(nproc)
sudo make install
```

---

## Usage

### Scan for devices

```bash
sigrok-cli --driver labnation-smartscope --scan
```

Expected output:
```
The following devices were found:
labnation-smartscope:conn=3.14 - LabNation SmartScope [S/N: 024460CDA12] with 10 channels: CH1 CH2 D0 D1 D2 D3 D4 D5 D6 D7
```

### Show device capabilities

```bash
sigrok-cli --driver labnation-smartscope --show
```

### Capture analog data

```bash
# 1000 samples at 100 MHz, both channels, CSV output
sigrok-cli --driver labnation-smartscope \
           --channels CH1,CH2 \
           --samples 1000 \
           --output-format csv
```

### Change sample rate

```bash
sigrok-cli --driver labnation-smartscope \
           --config samplerate=10000000 \
           --channels CH1 \
           --samples 1000 \
           --output-format csv
```

### Continuous / roll mode

Omit `--samples` to stream indefinitely (Ctrl-C to stop):

```bash
sigrok-cli --driver labnation-smartscope \
           --channels CH1,CH2 \
           --output-format csv
```

### Save to sigrok session file

```bash
sigrok-cli --driver labnation-smartscope \
           --channels CH1,CH2 \
           --samples 100000 \
           --output-format srzip \
           --output-file capture.sr
```

### Open in PulseView

Once the driver is installed, PulseView will detect the SmartScope automatically
via the `labnation-smartscope` driver entry.

---

## USB permissions (Linux)

Without a udev rule the device requires root. Create
`/etc/udev/rules.d/60-smartscope.rules`:

```
# LabNation SmartScope
SUBSYSTEM=="usb", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="0052", MODE="0664", GROUP="plugdev"
SUBSYSTEM=="usb", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="f4b5", MODE="0664", GROUP="plugdev"
```

Then reload rules and add yourself to the `plugdev` group:

```bash
sudo udevadm control --reload-rules
sudo usermod -aG plugdev $USER
# Log out and back in for the group change to take effect
```

---

## Known limitations

- **AWG not supported** — the arbitrary waveform generator output is not yet
  exposed through the sigrok output model. Planned for a future phase.
- **No `SR_CONF_TRIGGER_MODE`** — sigrok has no standard key for
  auto / normal / single acquisition mode selection. Auto mode (with
  `FORCE_TRIGGER` fallback) is the default. Single-capture behaviour is
  achieved with `--samples 1` / `limit_samples=1`.
- **V/div mapping** — the 9 hardware gain combinations (3 dividers × 3
  multipliers) are mapped to 8 discrete V/div steps. The lowest-gain
  `mul=1.1` / `div=1` combination is omitted for a cleaner UI range.
- **Firmware redistribution** — the FPGA bitstream files ship in the LabNation
  DeviceInterface repository under GPLv3. Confirm the licence terms before
  redistributing packaged firmware.

---

## Tested

Verified against real hardware (S/N `024460CDA12`):

| Test | Result |
|------|--------|
| `--scan` | Device detected with 10 channels (CH1, CH2, D0–D7) |
| `--show` | All config options listed; samplerates, trigger, V/div, coupling |
| Analog at 10 MHz, 2 ch | Calibrated voltage data on both channels |
| Analog at 100 MHz, 1 ch | Working |
| Logic analyser, 8 ch | D0–D7 data at 100 MHz |
| Roll/continuous mode | Streams indefinitely with no sample limit; stopped cleanly with Ctrl-C |

---

## Protocol reference

See [`PROTOCOL.md`](PROTOCOL.md) for the full reverse-engineered USB protocol,
including command packet formats, FPGA register map, strobe bit table, acquisition
header layout, and calibration ROM format.

---

## Licence

GPLv3 — same as libsigrok and the LabNation DeviceInterface reference implementation.

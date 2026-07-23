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
| `labnation-smartscope/` | Driver source (`api.c`, `protocol.c`, `protocol.h`) |
| `build-system.patch` | Patch for `configure.ac` and `Makefile.am` in libsigrok |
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
- **sigrok config keys** — `SR_CONF_SAMPLERATE`, `SR_CONF_VDIV`, `SR_CONF_COUPLING`,
  `SR_CONF_LIMIT_SAMPLES`, `SR_CONF_CONN`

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
cp -r /path/to/this-repo/labnation-smartscope \
      src/hardware/labnation-smartscope
```

Apply the build system patch:

```bash
git apply /path/to/this-repo/build-system.patch
```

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
- **Trigger modes** — the driver always issues `FORCE_TRIGGER` for continuous
  data flow and does not yet expose `SR_CONF_TRIGGER_SOURCE`,
  `SR_CONF_TRIGGER_SLOPE`, or `SR_CONF_TRIGGER_LEVEL`. This is a driver
  limitation: sigrok's framework fully supports hardware trigger configuration
  (as used by e.g. `hantek-dso` and `rigol-ds`), and the SmartScope FPGA
  has the necessary registers. Implementing edge/level/single-shot triggering
  is a planned improvement.
- **V/div mapping** — the 9 hardware gain combinations are mapped to 8 discrete
  V/div steps. The `mul=1.1` multiplier at `div=1` is collapsed with the
  `mul=2` entry for UI simplicity.
- **Firmware redistribution** — the FPGA bitstream files ship in the LabNation
  DeviceInterface repository under GPLv3. Confirm the licence terms before
  redistributing packaged firmware.

---

## Protocol reference

See [`PROTOCOL.md`](PROTOCOL.md) for the full reverse-engineered USB protocol,
including command packet formats, FPGA register map, strobe bit table, acquisition
header layout, and calibration ROM format.

---

## Licence

GPLv3 — same as libsigrok and the LabNation DeviceInterface reference implementation.

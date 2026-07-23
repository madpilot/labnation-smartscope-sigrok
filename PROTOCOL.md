# LabNation SmartScope USB Protocol

Reverse-engineered from the [DeviceInterface](https://github.com/labnation/DeviceInterface) library,
specifically `SmartScopeInterfaceUsb.cs`, `ISmartScopeHardwareUsb.cs`, `ScopeConstants_GEN.cs`,
`SmartScopeHardwareLibUsb.cs`, and `SmartScope.cs`.

---

## 1. USB Device Identification

| Property | Value |
|----------|-------|
| Vendor ID (VID) | `0x04D8` (Microchip Technology) |
| Product ID (PID) | `0x0052` or `0xF4B5` |
| USB Configuration | 1 |
| USB Interface | 0 |
| GUID (Windows) | `{7d2c7901-f90b-434d-aae1-38e3e39a3ca1}` |

---

## 2. USB Endpoints

| Endpoint | Direction | Type | Size | Purpose |
|----------|-----------|------|------|---------|
| EP1 | IN (read) | Bulk | variable | Acquisition data stream |
| EP2 | OUT (write) | Bulk | 32 bytes max | Command write (control) |
| EP3 | IN (read) | Bulk | 16 bytes | Command response (control) |

All USB I/O uses bulk transfers with a 1000 ms timeout.

---

## 3. Protocol Architecture (Layers)

```
  Application
      |
  SmartScope (device model)
      |
  SmartScopeInterfaceUsb  <-- this document covers here down
      |
  ISmartScopeHardwareUsb
      |
  USB Bulk Transfers (EP2 write / EP3 read / EP1 data)
      |
  PIC Microcontroller (firmware in device)
      |
  +------------------+------------------+
  |                  |                  |
  PIC Registers    EEPROM            I2C Bus
  (SPI control)    (ROM/cal)             |
                                +--------+--------+
                                |                 |
                           FPGA (0x0C)        FPGA ROM (0x0D)
                                |
                           SPI Bus
                                |
                           MAX19506 ADC
```

The host sends 2–32-byte command packets to **EP2**. Responses from the PIC come back on **EP3** as 16-byte packets. Acquisition data arrives on **EP1**.

---

## 4. Command Packet Protocol

### 4.1 Common Header Bytes

| Byte | Value | Meaning |
|------|-------|---------|
| Command header | `0xC0` | Marks start of a command packet |
| Response header | `0xAD` | Marks start of a response packet ("Answer Dude") |

All command packets sent to EP2 begin with `0xC0`.

### 4.2 PIC Command Codes

| Name | Value | Description |
|------|-------|-------------|
| `PIC_VERSION` | `0x01` | Read PIC firmware version |
| `PIC_WRITE` | `0x02` | Write to PIC register |
| `PIC_READ` | `0x03` | Read from PIC register |
| `PIC_RESET` | `0x04` | Reset PIC (and device) |
| `PIC_BOOTLOADER` | `0x05` | Enter PIC bootloader mode |
| `EEPROM_READ` | `0x06` | Read from EEPROM (calibration ROM) |
| `EEPROM_WRITE` | `0x07` | Write to EEPROM |
| `FLASH_ROM_READ` | `0x08` | Read from flash ROM |
| `FLASH_ROM_WRITE` | `0x09` | Write to flash ROM |
| `I2C_WRITE` | `0x0A` | Write to I2C device (FPGA/ADC) |
| `I2C_READ` | `0x0B` | Read from I2C device |
| `PROGRAM_FPGA_START` | `0x0C` | Begin FPGA bitstream upload |
| `PROGRAM_FPGA_END` | `0x0D` | End FPGA bitstream upload |
| `I2C_WRITE_START` | `0x0E` | Begin bulk I2C write (AWG) |
| `I2C_WRITE_BULK` | `0x0F` | Continue bulk I2C write body |
| `I2C_WRITE_STOP` | `0x10` | End bulk I2C write |

### 4.3 Packet Formats by Command

**Simple command (2 bytes) — e.g. PIC_RESET, PIC_BOOTLOADER, PIC_VERSION, PROGRAM_FPGA_END:**
```
[0xC0][CMD]
```

**PIC register read/write (4 bytes):**
```
[0xC0][PIC_READ | PIC_WRITE][address][length]
```

**EEPROM read/write (4 bytes):**
```
[0xC0][EEPROM_READ | EEPROM_WRITE][address][length]
```
Response data begins at byte offset 4 of the 16-byte response.

**Flash ROM read/write (5 bytes header + optional data):**
```
[0xC0][FLASH_ROM_READ | FLASH_ROM_WRITE][address_low][length][address_high]
```
Address is 12-bit (`address & 0x0FFF`). Response data begins at byte offset 5 of the 16-byte response.

**I2C write (5 bytes header + data):**
```
[0xC0][I2C_WRITE][length+2][i2c_addr << 1][reg_addr][data...]
```
- `i2c_addr << 1` sets the R/W bit to 0 (write).
- Payload is limited to 27 data bytes (`I2C_MAX_WRITE_LENGTH = 27`).
- Total packet capped at 32 bytes (EP2 endpoint size).

**I2C read (4 bytes):**
```
[0xC0][I2C_READ][i2c_addr][length]
```
- To read FPGA registers, the host must first issue an I2C_WRITE to set the target address, then issue I2C_READ.

**FPGA program start (4 bytes):**
```
[0xC0][PROGRAM_FPGA_START][commands_high][commands_low]
```
`commands` = `(firmware_length / 32) + 256` (32-byte packets + 256 dummy padding packets).

**AWG bulk write start (5 bytes):**
```
[0xC0][I2C_WRITE_START][length+2][FPGA_AWG_I2C_ADDR << 1][awg_reg_addr]
```
- `FPGA_I2C_ADDRESS_AWG = 0x0E`

**AWG bulk write body (3 bytes header + data, up to 29 data bytes):**
```
[0xC0][I2C_WRITE_BULK][length][data...]
```

**AWG bulk write stop (3 bytes):**
```
[0xC0][I2C_WRITE_STOP][length]
```

---

## 5. FPGA I2C Addressing

The PIC firmware bridges the USB protocol to an I2C bus. FPGA subsystems are exposed as distinct I2C devices:

| I2C Address | Target |
|-------------|--------|
| `0x0C` | FPGA settings registers (read/write) |
| `0x0D` | FPGA ROM (read-only calibration/firmware info) |
| `0x0E` | FPGA AWG (arbitrary waveform generator) |

When addressing `ScopeController.FPGA`, the address passed in the command encodes both the I2C device address and register address:
- Bits `[7:0]` = register address within FPGA
- Bits `[14:8]` = I2C device address

---

## 6. FPGA Register Map (I2C address 0x0C)

### 6.1 FPGA Setting Registers (REG enum)

| REG Name | Address | Description |
|----------|---------|-------------|
| `STROBE_UPDATE` | 0 | Write to commit strobe changes |
| `SPI_ADDRESS` | 1 | SPI target register address |
| `SPI_WRITE_VALUE` | 2 | SPI write value |
| `DIVIDER_MULTIPLIER` | 3 | Channel gain settings (both channels packed) |
| `CHA_YOFFSET_VOLTAGE` | 4 | Channel A Y-offset (DAC byte) |
| `CHB_YOFFSET_VOLTAGE` | 5 | Channel B Y-offset (DAC byte) |
| `TRIGGER_PWM` | 6 | External trigger comparison voltage (PWM) |
| `TRIGGER_LEVEL` | 7 | Trigger level (ADC code) |
| `TRIGGER_MODE` | 8 | Trigger mode/channel/source/edge/acquisition mode |
| `TRIGGER_PW_MIN_B0` | 9 | Trigger pulse width min, byte 0 |
| `TRIGGER_PW_MIN_B1` | 10 | Trigger pulse width min, byte 1 |
| `TRIGGER_PW_MIN_B2` | 11 | Trigger pulse width min, byte 2 |
| `TRIGGER_PW_MAX_B0` | 12 | Trigger pulse width max, byte 0 |
| `TRIGGER_PW_MAX_B1` | 13 | Trigger pulse width max, byte 1 |
| `TRIGGER_PW_MAX_B2` | 14 | Trigger pulse width max, byte 2 |
| `INPUT_DECIMATION` | 15 | Input sample rate decimation (power of 2) |
| `ACQUISITION_DEPTH` | 16 | Acquisition depth (log2 of depth / 2048) |
| `TRIGGERHOLDOFF_B0` | 17 | Trigger holdoff samples, byte 0 |
| `TRIGGERHOLDOFF_B1` | 18 | Trigger holdoff samples, byte 1 |
| `TRIGGERHOLDOFF_B2` | 19 | Trigger holdoff samples, byte 2 |
| `TRIGGERHOLDOFF_B3` | 20 | Trigger holdoff samples, byte 3 |
| `VIEW_DECIMATION` | 21 | View port decimation (power of 2) |
| `VIEW_OFFSET_B0` | 22 | View port offset samples, byte 0 |
| `VIEW_OFFSET_B1` | 23 | View port offset samples, byte 1 |
| `VIEW_OFFSET_B2` | 24 | View port offset samples, byte 2 |
| `VIEW_ACQUISITIONS` | 25 | View acquisition count |
| `VIEW_BURSTS` | 26 | View bursts (log2) |
| `VIEW_EXCESS_B0` | 27 | View excess samples, byte 0 |
| `VIEW_EXCESS_B1` | 28 | View excess samples, byte 1 |
| `DIGITAL_TRIGGER_RISING` | 29 | Digital trigger rising edge mask (8 channels) |
| `DIGITAL_TRIGGER_FALLING` | 30 | Digital trigger falling edge mask |
| `DIGITAL_TRIGGER_HIGH` | 31 | Digital trigger high level mask |
| `DIGITAL_TRIGGER_LOW` | 32 | Digital trigger low level mask |
| `DIGITAL_OUT` | 33 | Digital output byte |
| `GENERATOR_DECIMATION_B0` | 34 | AWG output decimation, byte 0 |
| `GENERATOR_DECIMATION_B1` | 35 | AWG output decimation, byte 1 |
| `GENERATOR_DECIMATION_B2` | 36 | AWG output decimation, byte 2 |
| `GENERATOR_SAMPLES_B0` | 37 | AWG number of samples, byte 0 |
| `GENERATOR_SAMPLES_B1` | 38 | AWG number of samples, byte 1 |

### 6.2 FPGA ROM Registers (I2C address 0x0D)

| ROM Name | Address | Description |
|----------|---------|-------------|
| `FW_GIT0` | 0 | FPGA firmware git hash, byte 0 |
| `FW_GIT1` | 1 | FPGA firmware git hash, byte 1 |
| `FW_GIT2` | 2 | FPGA firmware git hash, byte 2 |
| `FW_GIT3` | 3 | FPGA firmware git hash, byte 3 |
| `SPI_RECEIVED_VALUE` | 4 | Last value received via SPI |
| `STROBES` | 5 | Current strobe state readback |

### 6.3 Strobe Bits (STR enum, written via STROBE_UPDATE register)

Strobes are single-bit control signals. They are packed into the `STROBE_UPDATE` register (REG 0).

| STR Name | Bit | Description |
|----------|-----|-------------|
| `GLOBAL_RESET` | 0 | Assert global reset |
| `INIT_SPI_TRANSFER` | 1 | Initiate SPI transfer to ADC |
| `GENERATOR_TO_AWG` | 2 | Route generator to AWG output |
| `LA_ENABLE` | 3 | Enable logic analyser |
| `SCOPE_ENABLE` | 4 | Enable scope data path |
| `SCOPE_UPDATE` | 5 | Latch acquisition settings |
| `FORCE_TRIGGER` | 6 | Force an immediate trigger |
| `VIEW_UPDATE` | 7 | Latch view port settings |
| `VIEW_SEND_OVERVIEW` | 8 | Include overview in next packet |
| `VIEW_SEND_PARTIAL` | 9 | Send partial data immediately |
| `ACQ_START` | 10 | Start acquisition |
| `ACQ_STOP` | 11 | Stop acquisition |
| `CHA_DCCOUPLING` | 12 | Channel A DC coupling (0 = AC) |
| `CHB_DCCOUPLING` | 13 | Channel B DC coupling (0 = AC) |
| `ENABLE_ADC` | 14 | Power on the ADC |
| `ENABLE_NEG` | 15 | Enable negative supply rail |
| `ENABLE_RAM` | 16 | Enable acquisition RAM |
| `DOUT_3V_5V` | 17 | Digital output voltage: 1=3V, 0=5V |
| `EN_OPAMP_B` | 18 | Enable channel B opamp |
| `GENERATOR_TO_DIGITAL` | 19 | Route generator to digital outputs |
| `ROLL` | 20 | Enable roll (continuous scroll) mode |
| `LA_CHANNEL` | 21 | Logic analyser source channel (0=ChA, 1=ChB) |

---

## 7. TRIGGER_MODE Register Bit Layout

The single byte at REG 8 (`TRIGGER_MODE`) encodes multiple fields:

```
Bits [1:0] — TriggerMode
  00 = Edge
  01 = Pulse width
  (other values reserved)

Bit [2] — Trigger channel
  0 = Channel A
  1 = Channel B

Bit [3] — Trigger source
  0 = Channel (analog)
  1 = External

Bits [5:4] — Trigger edge
  00 = Rising
  01 = Falling
  10 = Either (any)

Bits [7:6] — AcquisitionMode
  00 = Auto (free-run)
  01 = Normal (trigger required)
  10 = Single
```

---

## 8. DIVIDER_MULTIPLIER Register Bit Layout

The byte at REG 3 (`DIVIDER_MULTIPLIER`) encodes 2-bit gain indices for both channels:

```
Bits [1:0] — Channel A divider index
Bits [3:2] — Channel A multiplier index (offset by 2)
Bits [5:4] — Channel B divider index
Bits [7:6] — Channel B multiplier index (offset by 2)
```

Valid divider values: `[1, 6, 36]` (indexed 0–2)  
Valid multiplier values: `[1.1, 2, 3]` (indexed 0–2)

---

## 9. Acquisition Data Format

### 9.1 Packet Structure

Each call to read acquisition data begins by reading a 64-byte header from EP1. Data (if any) follows the header in the same bulk read sequence.

```
Total packet = Header (64 bytes) + Data (variable)
```

### 9.2 SmartScopeHeader Structure (64 bytes, little-endian)

```
Offset  0: magic[0]        'L' (0x4C) — validity check
Offset  1: magic[1]        'N' (0x4E) — validity check
Offset  2: header_offset   (uint8)
Offset  3: bytes_per_burst (uint8)  — bytes per data burst (typically 64)
Offset  4: n_bursts        (uint16) — number of bursts in this transfer
Offset  6: offset          (uint16) — burst offset within acquisition
Offset 10: flags           (uint8)  — HeaderFlags bitmask
Offset 11: acquisition_id  (uint8)  — monotonic ID per acquisition
Offset 15: regs[30]        (uint8 x 30) — snapshot of 30 FPGA registers
Offset 45: strobes[1]      (uint8)  — snapshot of 5 strobe bits packed in 1 byte
```

`HDR_OFFSET = 15` (byte offset where register snapshot starts).

### 9.3 HeaderFlags Bitmask

| Bit | Flag | Meaning |
|-----|------|---------|
| 0 | `Acquiring` | Acquisition is currently running |
| 1 | `IsOverview` | Packet contains an overview buffer |
| 2 | `IsLastAcquisition` | This is the last burst of the acquisition |
| 3 | `Rolling` | Device is in roll/continuous mode |
| 4 | `TimedOut` | No trigger occurred; only header returned |
| 5 | `AwaitingTrigger` | Waiting for trigger condition |
| 6 | `Armed` | Trigger circuit is armed |
| 7 | `IsFullAcquisition` | Packet contains full (deep) acquisition data |

### 9.4 Data Layout After Header

```
if TimedOut:
    no data follows (64 bytes total)

if IsOverview:
    2048 * 2 = 4096 bytes of overview data follow the header

else (viewport or full acquisition):
    n_bursts * bytes_per_burst bytes of sample data follow
```

### 9.5 Sample Data Format

- **Interleaved channels**: bytes alternate Ch A / Ch B
- **2 bytes per sample** (1 byte per channel per sample)
- **Encoding**: 8-bit offset binary (0x00 = minimum input, 0xFF = maximum input; two's complement is NOT used unless `FORMAT_PATTERN` ADC register is set differently)
- **Channel splitting**: for `n` channels, sample `i` of channel `j` is at `buffer[2*i + j]`

To convert a raw byte to voltage:
```
voltage = byte * coeff[0] + yOffset_byte * coeff[1] + coeff[2]
```
where `coeff[0..2]` are per-channel calibration coefficients stored in device EEPROM.

### 9.6 Acquisition Depth and Sample Rate

| Parameter | Value |
|-----------|-------|
| Base sample rate | 100 Msps (10 ns period) |
| Input decimation | 2^n, n = 0..9 (effective sample rate = 100 Msps / 2^n) |
| Minimum acquisition depth | 128 samples |
| Maximum acquisition depth | 4,194,304 samples (4 MSa) |
| Default acquisition depth | 524,288 samples (512 KSa) |
| Overview buffer size | 2048 samples |
| Viewport max samples | 2048 samples |
| Bytes per burst | 64 |
| Samples per burst | 32 (64 bytes / 2 bytes per sample) |
| ADC | MAX19506, dual-channel 8-bit |

---

## 10. Initialization Sequence

The following sequence is required before acquisition data can be collected:

```
1. Open USB device (VID=0x04D8, PID=0x0052 or 0xF4B5)
2. Set USB configuration 1
3. Claim USB interface 0
4. Open endpoints:
     EP1 IN  → data
     EP2 OUT → command write
     EP3 IN  → command response
5. Send PIC_VERSION command, read 16-byte response
   → response[4..6] = PIC firmware version bytes (reversed)
6. Read EEPROM calibration data (ROM: gain cal coefficients, ADC timing)
7. Flash FPGA bitstream:
   a. Send PROGRAM_FPGA_START with command count
   b. Sleep 10ms (required for FPGA INIT pin)
   c. Flush EP1 data pipe
   d. Write bitstream in 32-byte packets via WriteControlBytesBulk (EP2)
   e. Write 256 × 32-byte dummy packets (0xFF) to clock FPGA post-config
   f. Send PROGRAM_FPGA_END
   g. Flush EP1 data pipe
8. Verify FPGA version (reads FW_GIT0..3 via I2C ROM)
9. Initialize FPGA:
   a. GLOBAL_RESET strobe
   b. Enable essentials: ENABLE_ADC, ENABLE_RAM, ENABLE_NEG, SCOPE_ENABLE
   c. Configure MAX19506 ADC via SPI (through FPGA):
      - SOFT_RESET = 90
      - POWER_MANAGEMENT = 4, then 3
      - OUTPUT_PWR_MNGMNT = 0
      - FORMAT_PATTERN = 16 (offset binary)
      - DATA_CLK_TIMING = 24
      - CHA_TERMINATION = 0
      - OUTPUT_FORMAT = 0x02 (DDR on ChA)
   d. Set vertical range and coupling for both channels
   e. Calibrate ADC timing (test ramp pattern)
   f. CommitSettings (sends SCOPE_UPDATE + VIEW_UPDATE strobes)
10. Set ACQ_START strobe to begin acquisition
```

---

## 11. Data Acquisition Loop

```
loop:
    Read 64 bytes from EP1 → parse SmartScopeHeader
    Check magic bytes == 'L', 'N'
    if TimedOut flag set → discard, continue
    Read remaining data from EP1:
        if IsOverview → read 4096 bytes
        else          → read n_bursts * bytes_per_burst bytes
    Deinterleave Ch A / Ch B samples
    Apply calibration coefficients → voltage values
    Apply logic analyser demux if LA_ENABLE strobe is set
```

---

## 12. Register Snapshot in Header

The 30-byte register snapshot (bytes 15–44 of the header) mirrors a subset of FPGA registers at the time of acquisition. The mapping is fixed:

| Header Byte | REG | Description |
|------------|-----|-------------|
| 0 | TRIGGER_LEVEL | Trigger level at capture time |
| 1 | TRIGGER_MODE | Trigger configuration |
| 2–5 | TRIGGERHOLDOFF_B0–B3 | Holdoff samples |
| 6 | CHA_YOFFSET_VOLTAGE | ChA Y-offset |
| 7 | CHB_YOFFSET_VOLTAGE | ChB Y-offset |
| 8 | DIVIDER_MULTIPLIER | Channel gain |
| 9 | INPUT_DECIMATION | Sample rate decimation |
| 10–12 | TRIGGER_PW_MIN_B0–B2 | Pulse width min |
| 13–15 | TRIGGER_PW_MAX_B0–B2 | Pulse width max |
| 16 | TRIGGER_PWM | External trigger PWM |
| 17 | DIGITAL_TRIGGER_RISING | Digital rising mask |
| 18 | DIGITAL_TRIGGER_FALLING | Digital falling mask |
| 19 | DIGITAL_TRIGGER_HIGH | Digital high mask |
| 20 | DIGITAL_TRIGGER_LOW | Digital low mask |
| 21 | ACQUISITION_DEPTH | Acquisition depth |
| 22 | VIEW_DECIMATION | View decimation |
| 23–25 | VIEW_OFFSET_B0–B2 | View offset |
| 26 | VIEW_ACQUISITIONS | View acquisitions |
| 27 | VIEW_BURSTS | View bursts |
| 28–29 | VIEW_EXCESS_B0–B1 | View excess |

The 1-byte strobe snapshot (byte 45) packs 5 strobes:

| Bit | STR |
|-----|-----|
| 0 | LA_ENABLE |
| 1 | CHA_DCCOUPLING |
| 2 | CHB_DCCOUPLING |
| 3 | ROLL |
| 4 | LA_CHANNEL |

---

## 13. FPGA Bitstream Loading

The FPGA (Xilinx Spartan 6) must be configured on every power cycle because it does not have on-board persistent configuration storage reachable via USB. The bitstream is loaded via the PIC:

1. PIC enters FPGA programming mode (`PROGRAM_FPGA_START`)
2. Host streams the bitstream in 32-byte chunks via bulk writes to EP2
3. After all bitstream bytes, 256 additional dummy `0xFF`-padded packets are sent to keep the configuration clock running
4. PIC exits programming mode (`PROGRAM_FPGA_END`)
5. Host flushes EP1

The bitstream files are stored in the application as embedded binary resources, named per device model:
```
SmartScope_<BASE36_MODEL>.bin
```

---

## 14. Ethernet/WiFi Bridge Protocol

The `SmartScopeInterfaceEthernet.cs` implements the same logical command set over TCP, forwarded by a WiFi bridge device. This document only covers the USB variant.

---

## 15. Source File Reference

| File | Purpose |
|------|---------|
| `src/Hardware/SmartScopeInterfaceUsb.cs` | USB command encoding/decoding |
| `src/Hardware/ISmartScopeHardwareUsb.cs` | USB HAL interface + header struct |
| `src/Hardware/ScopeConstants_GEN.cs` | All register/strobe enum definitions + header layout |
| `src/Hardware/SmartScopeHardwareLibUsb.cs` | LibUSB bulk transfer implementation |
| `src/Hardware/InterfaceManager.cs` | VID/PID constants, device discovery |
| `src/Devices/SmartScope.cs` | High-level device initialization + data parsing |
| `src/Devices/SmartScopeSettings.cs` | Trigger, vertical, horizontal settings translation |

/*
 * This file is part of the libsigrok project.
 *
 * Copyright (C) 2024 libsigrok contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>
#include <math.h>
#include <string.h>
#include "protocol.h"

/* Valid divider values for documentation; indices match REG_DIVIDER_MULTIPLIER */
/* div: {1, 6, 36}, mul: {1.1, 2.0, 3.0} */

/* --------------------------------------------------------------------------
 * Firmware filename selection from USB serial number
 * -------------------------------------------------------------------------- */

/*
 * Base36 decoder: converts a base-36 string (digits 0-9, letters a-z
 * case-insensitive) to a uint64.  Returns 0 for empty/NULL input.
 */
static uint64_t base36_decode(const char *s)
{
	static const char *charlist = "0123456789abcdefghijklmnopqrstuvwxyz";
	uint64_t result = 0;

	if (!s)
		return 0;
	for (; *s; s++) {
		char c = g_ascii_tolower(*s);
		const char *p = strchr(charlist, c);
		if (!p)
			return 0; /* invalid character */
		result = result * 36 + (uint64_t)(p - charlist);
	}
	return result;
}

/*
 * Re-encode a uint64 as a 3-character upper-case Base36 string.
 * `out` must be at least 4 bytes.
 */
static void base36_encode3(uint64_t val, char *out)
{
	static const char *charlist = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";

	out[2] = charlist[val % 36]; val /= 36;
	out[1] = charlist[val % 36]; val /= 36;
	out[0] = charlist[val % 36];
	out[3] = '\0';
}

/*
 * Derive the FPGA firmware filename from the USB serial number string.
 *
 * LabNation serial number format (11 chars):
 *   [0:2]  plant      (Base36, 2 chars)
 *   [2:3]  year digit (decimal)
 *   [3:5]  week       (decimal, 2 chars)
 *   [5:8]  unit #     (Base36, 3 chars)
 *   [8:11] model      (Base36, 3 chars)  ← we want this
 *
 * Firmware filename: "labnation-smartscope-<MODEL>.bin"
 * e.g. serial "024460CDA12" → model field "A12" → "labnation-smartscope-A12.bin"
 *
 * Falls back to SMARTSCOPE_FIRMWARE_FALLBACK if serial is NULL, too short,
 * or doesn't decode to a known model string.
 */
SR_PRIV void smartscope_firmware_name_for_serial(const char *serial,
		char *name, size_t name_max)
{
	char model[4];

	if (!serial || strlen(serial) < 11) {
		sr_warn("No valid serial number, using fallback firmware.");
		g_strlcpy(name, SMARTSCOPE_FIRMWARE_FALLBACK, name_max);
		return;
	}

	/*
	 * Extract model field: chars [8..10] (3 chars).
	 * Re-encode as upper-case Base36 to normalise (serial may be mixed
	 * case from different firmware revisions).
	 */
	char model_str[4];
	model_str[0] = serial[8];
	model_str[1] = serial[9];
	model_str[2] = serial[10];
	model_str[3] = '\0';

	uint64_t model_val = base36_decode(model_str);
	base36_encode3(model_val, model);

	snprintf(name, name_max, "%s%s%s",
		SMARTSCOPE_FIRMWARE_PREFIX, model, SMARTSCOPE_FIRMWARE_SUFFIX);

	sr_dbg("Serial '%s' → model field '%s' → firmware '%s'.",
		serial, model, name);
}

/* --------------------------------------------------------------------------
 * Low-level USB command transport
 * -------------------------------------------------------------------------- */

/*
 * Write a raw command packet to EP2 (bulk, max 32 bytes).
 */
SR_PRIV int smartscope_write_cmd(const struct sr_dev_inst *sdi,
		const uint8_t *cmd, int len)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	int transferred, ret;

	if (len > CMD_MAX_SIZE) {
		sr_err("Command too long (%d > %d).", len, CMD_MAX_SIZE);
		return SR_ERR_ARG;
	}

	ret = libusb_bulk_transfer(usb->devhdl, EP_CMD_OUT,
			(unsigned char *)cmd, len, &transferred, USB_TIMEOUT_MS);
	if (ret < 0) {
		sr_err("EP2 write failed: %s.", libusb_error_name(ret));
		return SR_ERR_IO;
	}
	if (transferred != len) {
		sr_err("EP2 short write: sent %d of %d.", transferred, len);
		return SR_ERR_IO;
	}
	return SR_OK;
}

/*
 * Read a response from EP3 (always 16 bytes).
 */
SR_PRIV int smartscope_read_response(const struct sr_dev_inst *sdi,
		uint8_t *resp, int len)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	int transferred, ret;

	ret = libusb_bulk_transfer(usb->devhdl, EP_CMD_IN,
			resp, len, &transferred, USB_TIMEOUT_MS);
	if (ret < 0) {
		sr_err("EP3 read failed: %s.", libusb_error_name(ret));
		return SR_ERR_IO;
	}
	return SR_OK;
}

/*
 * Send a 2-byte simple command (header + cmd code).
 */
SR_PRIV int smartscope_send_simple_cmd(const struct sr_dev_inst *sdi,
		enum pic_cmd cmd)
{
	uint8_t buf[2] = { HEADER_CMD_BYTE, (uint8_t)cmd };
	return smartscope_write_cmd(sdi, buf, 2);
}

/* --------------------------------------------------------------------------
 * I2C helpers (via PIC bridge)
 * -------------------------------------------------------------------------- */

/*
 * I2C write: sends up to I2C_MAX_WRITE_LENGTH data bytes to an I2C device
 * at i2c_addr, targeting register reg_addr.
 *
 * Packet: [0xC0][I2C_WRITE][len+2][i2c_addr<<1][reg_addr][data...]
 */
SR_PRIV int smartscope_i2c_write(const struct sr_dev_inst *sdi,
		uint8_t i2c_addr, uint8_t reg_addr, const uint8_t *data, int len)
{
	uint8_t buf[CMD_MAX_SIZE];
	int pkt_len;

	if (len > I2C_MAX_WRITE_LENGTH) {
		sr_err("I2C write too long (%d > %d).", len, I2C_MAX_WRITE_LENGTH);
		return SR_ERR_ARG;
	}

	buf[0] = HEADER_CMD_BYTE;
	buf[1] = (uint8_t)I2C_WRITE;
	buf[2] = (uint8_t)(len + 2);   /* payload length field = data + addr bytes */
	buf[3] = (uint8_t)(i2c_addr << 1); /* write bit = 0 */
	buf[4] = reg_addr;
	if (len > 0 && data)
		memcpy(&buf[5], data, len);
	pkt_len = 5 + len;

	return smartscope_write_cmd(sdi, buf, pkt_len);
}

/*
 * I2C read: reads len bytes from i2c_addr.
 * Packet: [0xC0][I2C_READ][i2c_addr][len]
 * Response data is in the 16-byte EP3 reply (offset 4).
 */
SR_PRIV int smartscope_i2c_read(const struct sr_dev_inst *sdi,
		uint8_t i2c_addr, uint8_t *data, int len)
{
	uint8_t buf[4] = {
		HEADER_CMD_BYTE,
		(uint8_t)I2C_READ,
		i2c_addr,
		(uint8_t)len,
	};
	uint8_t resp[CMD_RESPONSE_SIZE];
	int ret;

	ret = smartscope_write_cmd(sdi, buf, 4);
	if (ret != SR_OK)
		return ret;

	ret = smartscope_read_response(sdi, resp, CMD_RESPONSE_SIZE);
	if (ret != SR_OK)
		return ret;

	if (data && len > 0) {
		int copy_len = MIN(len, CMD_RESPONSE_SIZE - 4);
		memcpy(data, &resp[4], copy_len);
	}
	return SR_OK;
}

/*
 * Write a single byte to an FPGA settings register (I2C 0x0C).
 */
SR_PRIV int smartscope_write_fpga_reg(const struct sr_dev_inst *sdi,
		uint8_t reg, uint8_t val)
{
	return smartscope_i2c_write(sdi, FPGA_I2C_SETTINGS, reg, &val, 1);
}

/*
 * Assert/deassert a strobe bit.
 * Strobes are written to REG_STROBE_UPDATE (FPGA reg 0) as:
 *   (bit_number << 1) | (val ? 1 : 0)
 */
SR_PRIV int smartscope_write_strobe(const struct sr_dev_inst *sdi,
		enum strobe_bit bit, gboolean val)
{
	uint8_t v = (uint8_t)(((unsigned)bit << 1) | (val ? 1u : 0u));
	return smartscope_write_fpga_reg(sdi, REG_STROBE_UPDATE, v);
}

/*
 * Write a MAX19506 ADC register via FPGA SPI bridge:
 *  1. Write address to REG_SPI_ADDRESS
 *  2. Write value to REG_SPI_WRITE_VALUE
 *  3. Toggle INIT_SPI_TRANSFER strobe low then high
 */
SR_PRIV int smartscope_write_adc_spi(const struct sr_dev_inst *sdi,
		enum max19506_reg reg, uint8_t val)
{
	int ret;

	ret = smartscope_write_fpga_reg(sdi, REG_SPI_ADDRESS, (uint8_t)reg);
	if (ret != SR_OK)
		return ret;

	ret = smartscope_write_fpga_reg(sdi, REG_SPI_WRITE_VALUE, val);
	if (ret != SR_OK)
		return ret;

	ret = smartscope_write_strobe(sdi, STR_INIT_SPI_TRANSFER, FALSE);
	if (ret != SR_OK)
		return ret;

	return smartscope_write_strobe(sdi, STR_INIT_SPI_TRANSFER, TRUE);
}

/* --------------------------------------------------------------------------
 * Flash ROM read (calibration data)
 * -------------------------------------------------------------------------- */

/*
 * Read from flash ROM via FLASH_ROM_READ command.
 * Packet: [0xC0][FLASH_ROM_READ][addr_low][len][addr_high]
 * Response data at offset 5 of the 16-byte reply → max 11 bytes per call.
 */
SR_PRIV int smartscope_flash_rom_read(const struct sr_dev_inst *sdi,
		uint16_t address, uint8_t *data, int len)
{
	uint8_t buf[5];
	uint8_t resp[CMD_RESPONSE_SIZE];
	int ret, max_per_read, total_read, chunk;

	max_per_read = CMD_RESPONSE_SIZE - 5; /* = 11 */
	total_read = 0;

	while (total_read < len) {
		uint16_t cur_addr = (uint16_t)(address + total_read);
		chunk = MIN(len - total_read, max_per_read);

		buf[0] = HEADER_CMD_BYTE;
		buf[1] = (uint8_t)FLASH_ROM_READ;
		buf[2] = (uint8_t)(cur_addr & 0xFF);
		buf[3] = (uint8_t)chunk;
		buf[4] = (uint8_t)((cur_addr >> 8) & 0x0F);

		ret = smartscope_write_cmd(sdi, buf, 5);
		if (ret != SR_OK)
			return ret;

		ret = smartscope_read_response(sdi, resp, CMD_RESPONSE_SIZE);
		if (ret != SR_OK)
			return ret;

		memcpy(&data[total_read], &resp[5], chunk);
		total_read += chunk;
	}
	return SR_OK;
}

/* --------------------------------------------------------------------------
 * Flush EP1 data pipe
 * -------------------------------------------------------------------------- */

/*
 * Drain any stale data from EP1 by submitting a short synchronous read
 * (and ignoring the result). libusb_clear_halt() is not always sufficient,
 * so we do a timed-out bulk read instead.
 */
SR_PRIV int smartscope_flush_ep1(const struct sr_dev_inst *sdi)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	uint8_t dummy[4096];
	int transferred;

	/* Drain until we get a timeout (no more data) */
	while (libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
			dummy, sizeof(dummy), &transferred, 100) == 0)
		;
	return SR_OK;
}

/* --------------------------------------------------------------------------
 * FPGA bitstream upload
 * -------------------------------------------------------------------------- */

SR_PRIV int smartscope_flash_fpga(struct sr_dev_inst *sdi)
{
	struct drv_context *drvc = sdi->driver->context;
	struct dev_context *devc = sdi->priv;
	struct sr_usb_dev_inst *usb = sdi->conn;
	struct sr_resource fw;
	uint8_t *buf;
	uint8_t dummy[FPGA_PACKET_SIZE];
	uint8_t start_cmd[4];
	ssize_t chunk_size;
	uint64_t fw_size;
	uint64_t bytes_sent;
	uint16_t commands;
	int transferred, ret;
	const char *fw_name;

	/*
	 * Use the per-device firmware name chosen during scan() from the USB
	 * serial number.  Fall back to the generic name if somehow empty.
	 */
	fw_name = (devc->firmware[0] != '\0') ? devc->firmware
					       : SMARTSCOPE_FIRMWARE_FALLBACK;

	sr_dbg("Uploading FPGA firmware '%s'.", fw_name);

	ret = sr_resource_open(drvc->sr_ctx, &fw, SR_RESOURCE_FIRMWARE, fw_name);
	if (ret != SR_OK) {
		sr_warn("Could not open '%s', trying fallback '%s'.",
			fw_name, SMARTSCOPE_FIRMWARE_FALLBACK);
		ret = sr_resource_open(drvc->sr_ctx, &fw, SR_RESOURCE_FIRMWARE,
				SMARTSCOPE_FIRMWARE_FALLBACK);
		if (ret != SR_OK) {
			sr_err("Failed to open firmware '%s': %s.",
				SMARTSCOPE_FIRMWARE_FALLBACK,
				sr_strerror(ret));
			return ret;
		}
		fw_name = SMARTSCOPE_FIRMWARE_FALLBACK;
	}

	fw_size = fw.size;
	sr_dbg("Firmware size: %" PRIu64 " bytes.", fw_size);

	/* commands = (fw_size / FPGA_PACKET_SIZE) + FPGA_PADDING_PACKETS */
	commands = (uint16_t)(fw_size / FPGA_PACKET_SIZE + FPGA_PADDING_PACKETS);

	start_cmd[0] = HEADER_CMD_BYTE;
	start_cmd[1] = (uint8_t)PROGRAM_FPGA_START;
	start_cmd[2] = (uint8_t)(commands >> 8);
	start_cmd[3] = (uint8_t)(commands & 0xFF);

	ret = smartscope_write_cmd(sdi, start_cmd, 4);
	if (ret != SR_OK) {
		sr_resource_close(drvc->sr_ctx, &fw);
		return ret;
	}

	/* Required: wait for FPGA INIT pin to rise (see Spartan-6 ug380 fig 2.4) */
	g_usleep(10 * 1000);

	/* Flush EP1 to clear any stale data */
	smartscope_flush_ep1(sdi);

	/* Stream the bitstream in FPGA_PACKET_SIZE chunks */
	buf = g_malloc(FPGA_PACKET_SIZE);
	bytes_sent = 0;
	ret = SR_OK;

	while (bytes_sent < fw_size) {
		chunk_size = sr_resource_read(drvc->sr_ctx, &fw, buf, FPGA_PACKET_SIZE);
		if (chunk_size < 0) {
			sr_err("Firmware read error.");
			ret = SR_ERR_IO;
			break;
		}
		if (chunk_size == 0)
			break;

		int r = libusb_bulk_transfer(usb->devhdl, EP_CMD_OUT,
				buf, (int)chunk_size, &transferred, USB_TIMEOUT_MS);
		if (r < 0) {
			sr_err("Firmware upload failed: %s.", libusb_error_name(r));
			ret = SR_ERR_IO;
			break;
		}
		bytes_sent += transferred;
	}
	g_free(buf);
	sr_resource_close(drvc->sr_ctx, &fw);

	if (ret != SR_OK)
		return ret;

	/* Send FPGA_PADDING_PACKETS × 32-byte 0xFF dummy packets */
	memset(dummy, 0xFF, sizeof(dummy));
	for (int j = 0; j < FPGA_PADDING_PACKETS; j++) {
		int r = libusb_bulk_transfer(usb->devhdl, EP_CMD_OUT,
				dummy, FPGA_PACKET_SIZE, &transferred, USB_TIMEOUT_MS);
		if (r < 0) {
			sr_err("Dummy packet write failed: %s.", libusb_error_name(r));
			return SR_ERR_IO;
		}
	}

	/* Send PROGRAM_FPGA_END */
	ret = smartscope_send_simple_cmd(sdi, PROGRAM_FPGA_END);
	if (ret != SR_OK)
		return ret;

	sr_dbg("FPGA firmware upload complete.");

	/* Final EP1 flush */
	smartscope_flush_ep1(sdi);

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * Calibration read from Flash ROM
 * -------------------------------------------------------------------------- */

/*
 * ROM Map (little-endian on device, matches DeviceInterface Map struct):
 *   uint32_t  plugCount
 *   float[54] gainCalibration   (3 coeffs × 3 div × 3 mul × 2 ch)
 *   float[96] magnitudes        (not used here)
 *   uint16_t[96] magnitudesIdx  (not used here)
 *   float[60] phases            (not used here)
 *   uint16_t[60] phasesIdx      (not used here)
 *   uint8_t   adcTimingValue
 *
 * Offsets (bytes):
 *   plugCount            @ 0   (4 bytes)
 *   gainCalibration      @ 4   (54 × 4 = 216 bytes)
 *   magnitudes           @ 220 (96 × 4 = 384 bytes)
 *   magnitudesIdx        @ 604 (96 × 2 = 192 bytes)
 *   phases               @ 796 (60 × 4 = 240 bytes)
 *   phasesIdx            @ 1036 (60 × 2 = 120 bytes)
 *   adcTimingValue       @ 1156 (1 byte)
 */
#define ROM_OFFSET_GAIN_CAL      4
#define ROM_OFFSET_ADC_TIMING    1156
#define ROM_GAIN_CAL_BYTES       (N_CAL_ENTRIES * 4)  /* 54 floats */

SR_PRIV int smartscope_read_calibration(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t raw[ROM_GAIN_CAL_BYTES];
	uint8_t timing_byte[1];
	int ret;
	int offset = 0;

	sr_dbg("Reading calibration from Flash ROM.");

	/* Read gain calibration floats */
	ret = smartscope_flash_rom_read(sdi, ROM_OFFSET_GAIN_CAL, raw, ROM_GAIN_CAL_BYTES);
	if (ret != SR_OK) {
		sr_err("Failed to read gain calibration from ROM.");
		return ret;
	}

	/* Read ADC timing value */
	ret = smartscope_flash_rom_read(sdi, ROM_OFFSET_ADC_TIMING, timing_byte, 1);
	if (ret != SR_OK) {
		sr_err("Failed to read ADC timing from ROM.");
		return ret;
	}
	devc->adc_timing_value = timing_byte[0];

	/*
	 * Unpack: order is channel, divider, multiplier (innermost).
	 * Each entry is 3 × float (little-endian).
	 */
	for (int ch = 0; ch < NUM_ANALOG_CHANNELS; ch++) {
		for (int di = 0; di < N_DIVIDERS; di++) {
			for (int mi = 0; mi < N_MULTIPLIERS; mi++) {
				for (int ci = 0; ci < N_CAL_COEFFICIENTS; ci++) {
					/* Extract float from 4 little-endian bytes */
					uint32_t u32 =
						((uint32_t)raw[offset + 0]) |
						((uint32_t)raw[offset + 1] << 8) |
						((uint32_t)raw[offset + 2] << 16) |
						((uint32_t)raw[offset + 3] << 24);
					float f;
					memcpy(&f, &u32, 4);
					devc->cal_coeff[ch][di][mi][ci] = f;
					offset += 4;
				}
			}
		}
	}

	sr_dbg("Calibration read OK. ADC timing from ROM: %u.", devc->adc_timing_value);
	return SR_OK;
}

/* --------------------------------------------------------------------------
 * ADC configuration via FPGA SPI bridge
 * -------------------------------------------------------------------------- */

SR_PRIV int smartscope_configure_adc(const struct sr_dev_inst *sdi,
		uint8_t timing_val)
{
	int ret;

	ret = smartscope_write_adc_spi(sdi, ADC_SOFT_RESET, 90);
	if (ret != SR_OK) return ret;
	g_usleep(1000); /* allow the ADC soft reset to complete */

	/*
	 * Match the reference DeviceInterface ConfigureAdc() commit order.
	 *
	 * The C# reference uses deferred Set() calls for all ADC registers
	 * except SOFT_RESET (which is WriteImmediate).  When CommitSettings()
	 * calls AdcMemory.Commit(), registers are written in address order:
	 *   POWER_MANAGEMENT (0) → OUTPUT_FORMAT (1) → OUTPUT_PWR_MNGMNT (2)
	 *   → DATA_CLK_TIMING (3) → CHA_TERMINATION (4) → FORMAT_PATTERN (6)
	 *
	 * POWER_MANAGEMENT is Set(4) then Set(3); deferred writes collapse
	 * these to just value 3 (normal mode).  So the ADC is put into normal
	 * mode BEFORE the other configuration registers are written.
	 *
	 * Our original code wrote POWER_MANAGEMENT=4 (standby) first, then
	 * the config registers, then POWER_MANAGEMENT=3.  If the MAX19506
	 * ignores register writes while in standby, the config registers
	 * would silently fail, leaving stale values (e.g. FORMAT_PATTERN=80
	 * from ramp-test calibration).  This produced ~900 mV of voltage
	 * instability.
	 *
	 * Fix: write POWER_MANAGEMENT=3 (normal) first, then config, matching
	 * the reference's effective commit order.
	 */
	ret = smartscope_write_adc_spi(sdi, ADC_POWER_MANAGEMENT, 3);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_adc_spi(sdi, ADC_OUTPUT_FORMAT, 0x02); /* DDR on ChA */
	if (ret != SR_OK) return ret;
	ret = smartscope_write_adc_spi(sdi, ADC_OUTPUT_PWR_MNGMNT, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_adc_spi(sdi, ADC_DATA_CLK_TIMING, timing_val);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_adc_spi(sdi, ADC_CHA_TERMINATION, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_adc_spi(sdi, ADC_FORMAT_PATTERN, 16); /* offset binary */
	return ret;
}

/* --------------------------------------------------------------------------
 * CommitSettings: latch registers and assert SCOPE_UPDATE + VIEW_UPDATE
 * -------------------------------------------------------------------------- */

SR_PRIV int smartscope_commit_settings(const struct sr_dev_inst *sdi)
{
	int ret;

	ret = smartscope_write_strobe(sdi, STR_SCOPE_UPDATE, TRUE);
	if (ret != SR_OK) return ret;
	return smartscope_write_strobe(sdi, STR_VIEW_UPDATE, TRUE);
}

/* --------------------------------------------------------------------------
 * ADC timing calibration (ramp test)
 * -------------------------------------------------------------------------- */

/*
 * Verify that the data stream is a monotonically-incrementing ramp.
 * Returns TRUE if both channels pass.
 */
static gboolean verify_ramp(const uint8_t *buf, int n_samples)
{
	int failures = 0;
	/* Check that samples increment monotonically (wrapping mod 256) */
	for (int i = 1; i < n_samples; i++) {
		if (buf[i] != (uint8_t)(buf[i-1] + 1)) {
			if (failures < 3)
				sr_dbg("Ramp fail at [%d]: %02x -> %02x (expected %02x).",
					i, buf[i-1], buf[i], (uint8_t)(buf[i-1]+1));
			failures++;
		}
	}
	if (failures)
		sr_dbg("Ramp: %d failures out of %d samples.", failures, n_samples);
	return failures == 0;
}

/*
 * Read one acquisition packet from EP1 and check if both channels are
 * monotonic ramps.
 *
 * Returns SR_OK on ramp-pass, SR_ERR on ramp-fail, SR_ERR_IO on USB error.
 */
static int test_adc_ramp_once(const struct sr_dev_inst *sdi)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	uint8_t header[HEADER_SIZE];
	uint8_t flags;
	uint16_t n_bursts;
	uint8_t bpb;
	int transferred, ret;
	int data_bytes;
	uint8_t *data_buf;
	uint8_t *cha_buf, *chb_buf;
	gboolean pass_a, pass_b;

	/* Read header */
	ret = libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
			header, HEADER_SIZE, &transferred, 2000);
	sr_dbg("Ramp header read: ret=%d transferred=%d.", ret, transferred);
	if (ret < 0 || transferred != HEADER_SIZE) {
		sr_dbg("Ramp header IO error: %s.", libusb_error_name(ret));
		return SR_ERR_IO;
	}

	/* Validate magic */
	if (header[0] != HEADER_MAGIC_0 || header[1] != HEADER_MAGIC_1) {
		sr_dbg("Bad ramp magic: %02x %02x.", header[0], header[1]);
		return SR_ERR_IO;
	}

	flags  = header[10];
	bpb    = header[3];
	n_bursts = (uint16_t)((header[4]) | ((uint16_t)header[5] << 8));

	/* On timeout, no data follows */
	if (flags & HDR_FLAG_TIMED_OUT)
		return SR_ERR;

	if (flags & HDR_FLAG_IS_OVERVIEW)
		data_bytes = OVERVIEW_DATA_BYTES;
	else
		data_bytes = (int)n_bursts * (int)bpb;

	if (data_bytes <= 0)
		return SR_ERR;

	data_buf = g_try_malloc(data_bytes);
	if (!data_buf)
		return SR_ERR_MALLOC;

	ret = libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
			data_buf, data_bytes, &transferred, 2000);
	if (ret < 0 || transferred != data_bytes) {
		g_free(data_buf);
		return SR_ERR_IO;
	}

	sr_dbg("Ramp test: flags=0x%02x n_bursts=%u bpb=%u data_bytes=%d.",
		flags, n_bursts, bpb, transferred);

	int n_samples = transferred / 2;

	/* Deinterleave: ChA at even bytes, ChB at odd bytes */
	cha_buf = g_try_malloc(n_samples);
	chb_buf = g_try_malloc(n_samples);
	if (!cha_buf || !chb_buf) {
		g_free(cha_buf);
		g_free(chb_buf);
		g_free(data_buf);
		return SR_ERR_MALLOC;
	}

	for (int i = 0; i < n_samples; i++) {
		cha_buf[i] = data_buf[i * 2 + 0];
		chb_buf[i] = data_buf[i * 2 + 1];
	}
	g_free(data_buf);

	pass_a = verify_ramp(cha_buf, n_samples);
	pass_b = verify_ramp(chb_buf, n_samples);

	sr_dbg("Ramp test: n_samples=%d ChA[0..3]=%02x %02x %02x %02x pass=%d; "
		"ChB[0..3]=%02x %02x %02x %02x pass=%d.",
		n_samples,
		n_samples > 0 ? cha_buf[0] : 0,
		n_samples > 1 ? cha_buf[1] : 0,
		n_samples > 2 ? cha_buf[2] : 0,
		n_samples > 3 ? cha_buf[3] : 0,
		pass_a,
		n_samples > 0 ? chb_buf[0] : 0,
		n_samples > 1 ? chb_buf[1] : 0,
		n_samples > 2 ? chb_buf[2] : 0,
		n_samples > 3 ? chb_buf[3] : 0,
		pass_b);

	g_free(cha_buf);
	g_free(chb_buf);

	return (pass_a && pass_b) ? SR_OK : SR_ERR;
}

SR_PRIV int smartscope_calibrate_adc(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	int ret;

	sr_dbg("Starting ADC timing calibration.");

	/*
	 * Set up acquisition for ramp test:
	 *   - Small depth: 4096 samples (REG_ACQUISITION_DEPTH = 1, i.e. 2048 << 1)
	 *   - SINGLE acquisition mode (TRIGGER_MODE bits[7:6] = 0b10 = 0x80)
	 *   - No decimation
	 *   - VIEW_BURSTS = 6 (2048 viewport samples / 32 samples_per_burst = 64 bursts)
	 *   - Holdoff = 0
	 */
	ret = smartscope_write_fpga_reg(sdi, REG_ACQUISITION_DEPTH, 1);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_INPUT_DECIMATION, 0);
	if (ret != SR_OK) return ret;
	/* SINGLE mode: bits[7:6] = 0b10; keep other trigger bits 0 */
	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGER_MODE, 0x80);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B0, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B1, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B2, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B3, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_BURSTS, 6);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_DECIMATION, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_OFFSET_B0, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_OFFSET_B1, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_OFFSET_B2, 0);
	if (ret != SR_OK) return ret;

	/* Commit: latch acquisition and view settings */
	ret = smartscope_commit_settings(sdi);
	if (ret != SR_OK) return ret;

	/* Build try list: ROM value first (if valid), then all valid values */
	uint8_t timing_start = devc->adc_timing_value;
	gboolean found = FALSE;

	/* Build try list: all valid timing values, ROM value first if valid */
	uint8_t try_order[N_ADC_TIMING_VALUES]; /* 7 entries max */
	int n_try = 0;
	gboolean rom_valid = FALSE;
	for (unsigned ri = 0; ri < N_ADC_TIMING_VALUES; ri++) {
		if (adc_timing_values[ri] == timing_start) { rom_valid = TRUE; break; }
	}
	sr_dbg("ADC ROM timing value = %u, valid = %d.", timing_start, rom_valid);
	if (rom_valid)
		try_order[n_try++] = timing_start;
	for (unsigned ri = 0; ri < N_ADC_TIMING_VALUES; ri++) {
		if (adc_timing_values[ri] != timing_start)
			try_order[n_try++] = adc_timing_values[ri];
	}
	sr_dbg("Calibration try order: n=%d, first=%u.", n_try, try_order[0]);

	/*
	 * Do a single full ADC configure (with SOFT_RESET) at the start,
	 * then just tweak DATA_CLK_TIMING between tries.  Re-doing SOFT_RESET
	 * for every timing value takes the ADC offline each time and introduces
	 * too much latency.
	 *
	 * After configure_adc, override FORMAT_PATTERN to ramp mode and wait
	 * 50 ms for the ADC to stabilise before the first acquisition attempt.
	 */
	ret = smartscope_configure_adc(sdi, try_order[0]);
	if (ret != SR_OK) {
		sr_warn("Initial ADC configure failed.");
		return SR_ERR;
	}
	ret = smartscope_write_adc_spi(sdi, ADC_FORMAT_PATTERN, 80);
	if (ret != SR_OK) return ret;

	/* Latch initial settings */
	ret = smartscope_commit_settings(sdi);
	if (ret != SR_OK) return ret;
	g_usleep(50 * 1000); /* 50 ms for ADC to stabilise */

	for (int t = 0; t < n_try && !found; t++) {
		uint8_t tv = try_order[t];
		sr_dbg("Trying ADC DATA_CLK_TIMING = %u.", tv);

		if (t > 0) {
			/*
			 * For subsequent tries: just change DATA_CLK_TIMING directly
			 * without a full SOFT_RESET, then keep ramp mode.
			 */
			ret = smartscope_write_adc_spi(sdi, ADC_DATA_CLK_TIMING, tv);
			if (ret != SR_OK)
				continue;
			ret = smartscope_write_adc_spi(sdi, ADC_FORMAT_PATTERN, 80);
			if (ret != SR_OK)
				continue;
			g_usleep(5 * 1000); /* short settle */
		}

		/* Start acquisition and force-trigger */
		ret = smartscope_write_strobe(sdi, STR_ACQ_START, TRUE);
		sr_dbg("ACQ_START write ret=%d.", ret);
		if (ret != SR_OK) {
			sr_dbg("ACQ_START failed, skipping.");
			continue;
		}
		g_usleep(5 * 1000);
		ret = smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		sr_dbg("FORCE_TRIGGER write ret=%d.", ret);
		if (ret != SR_OK) {
			sr_dbg("FORCE_TRIGGER failed, skipping.");
			continue;
		}
		sr_dbg("Starting %d-try ramp read loop.", 10);

		for (int tries = 0; tries < 10; tries++) {
			ret = test_adc_ramp_once(sdi);
			if (ret == SR_OK) {
				sr_info("ADC calibration passed with DATA_CLK_TIMING = %u.", tv);
				devc->adc_timing_value = tv;
				found = TRUE;
				break;
			}
			if (ret == SR_ERR_IO) {
				/* USB timeout — no data arrived, retrigger */
				smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
				g_usleep(50 * 1000);
			} else {
				/* Got data but ramp failed — retrigger */
				smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
				g_usleep(10 * 1000);
			}
		}

		smartscope_write_strobe(sdi, STR_ACQ_STOP, TRUE);
		smartscope_flush_ep1(sdi);
		g_usleep(10 * 1000);
	}

	if (!found) {
		sr_warn("ADC calibration failed for all timing values; continuing with default.");
		devc->adc_timing_value = 0;
	}

	/* Restore normal acquisition mode and FORMAT_PATTERN */
	ret = smartscope_configure_adc(sdi, devc->adc_timing_value);
	if (ret != SR_OK)
		return ret;

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * Hardware initialization sequence
 * -------------------------------------------------------------------------- */

SR_PRIV int smartscope_init_hardware(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t resp[CMD_RESPONSE_SIZE];
	int ret;

	/* Step 3: Query PIC firmware version */
	ret = smartscope_send_simple_cmd(sdi, PIC_VERSION);
	if (ret != SR_OK) {
		sr_err("Failed to send PIC_VERSION command.");
		return ret;
	}
	ret = smartscope_read_response(sdi, resp, CMD_RESPONSE_SIZE);
	if (ret != SR_OK) {
		sr_err("No response to PIC_VERSION.");
		return ret;
	}
	sr_dbg("PIC FW version: %u.%u.%u", resp[6], resp[5], resp[4]);

	/* Step 4: Read EEPROM calibration */
	ret = smartscope_read_calibration(sdi);
	if (ret != SR_OK) {
		sr_err("Calibration read failed.");
		return ret;
	}

	/* Step 5: Flash FPGA */
	ret = smartscope_flash_fpga(sdi);
	if (ret != SR_OK) {
		sr_err("FPGA flash failed.");
		return ret;
	}

	/* Step 6: Verify FPGA (read firmware git hash via I2C ROM) */
	{
		uint8_t git[4];
		/* Write I2C address for ROM to read */
		ret = smartscope_i2c_write(sdi, FPGA_I2C_ROM, ROM_FW_GIT0, NULL, 0);
		if (ret != SR_OK) {
			sr_warn("Failed to set ROM read address for FPGA version.");
		} else {
			ret = smartscope_i2c_read(sdi, FPGA_I2C_ROM, git, 4);
			if (ret != SR_OK) {
				sr_warn("Failed to read FPGA firmware version.");
			} else {
				uint32_t ver = ((uint32_t)git[0]) |
					((uint32_t)git[1] << 8) |
					((uint32_t)git[2] << 16) |
					((uint32_t)git[3] << 24);
				if (ver == 0xFFFFFFFF) {
					sr_err("FPGA not programmed (version = 0xFFFFFFFF).");
					return SR_ERR;
				}
				sr_dbg("FPGA firmware git hash: 0x%08X.", ver);
			}
		}
	}

	/* Step 7: Assert GLOBAL_RESET */
	ret = smartscope_write_strobe(sdi, STR_GLOBAL_RESET, TRUE);
	if (ret != SR_OK) return ret;

	/* Step 8: Enable essentials */
	ret = smartscope_write_strobe(sdi, STR_ENABLE_ADC, TRUE);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_strobe(sdi, STR_ENABLE_RAM, TRUE);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_strobe(sdi, STR_ENABLE_NEG, TRUE);
	if (ret != SR_OK) return ret;
	ret = smartscope_write_strobe(sdi, STR_SCOPE_ENABLE, TRUE);
	if (ret != SR_OK) return ret;

	/* Step 9: Configure MAX19506 ADC (initial timing from ROM or default) */
	uint8_t init_timing = devc->adc_timing_value;
	/* Validate it is in the known-good set */
	gboolean valid = FALSE;
	for (unsigned i = 0; i < N_ADC_TIMING_VALUES; i++) {
		if (adc_timing_values[i] == init_timing) { valid = TRUE; break; }
	}
	if (!valid)
		init_timing = 24; /* use hardware default if ROM value is junk */

	ret = smartscope_configure_adc(sdi, init_timing);
	if (ret != SR_OK) {
		sr_err("ADC configuration failed.");
		return ret;
	}

	/* Step 10: Set default vertical range (2 V/div, widest) and DC coupling */
	for (int ch = 0; ch < NUM_ANALOG_CHANNELS; ch++) {
		devc->div_idx[ch] = 2;  /* divider 36 */
		devc->mul_idx[ch] = 0;  /* multiplier 1.1 */
		devc->dc_coupling[ch] = TRUE;
		devc->yoffset[ch] = 127; /* midscale */
	}
	/* smartscope_set_vdiv also computes and writes the correct yoffset byte */
	ret = smartscope_set_vdiv(sdi, 0, 2, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_set_vdiv(sdi, 1, 2, 0);
	if (ret != SR_OK) return ret;
	ret = smartscope_set_coupling(sdi, 0, TRUE);
	if (ret != SR_OK) return ret;
	ret = smartscope_set_coupling(sdi, 1, TRUE);
	if (ret != SR_OK) return ret;

	/* CommitSettings before ADC calibration */
	ret = smartscope_commit_settings(sdi);
	if (ret != SR_OK) return ret;
	smartscope_flush_ep1(sdi);

	/* Step 12: ADC timing calibration (ramp test) */
	ret = smartscope_calibrate_adc(sdi);
	if (ret != SR_OK)
		sr_warn("ADC calibration did not fully pass; continuing.");

	/* Step 13: Set default acquisition depth (512K samples) */
	/* depth = 2048 × 2^n → n = log2(512K / 2048) = log2(256) = 8 */
	ret = smartscope_write_fpga_reg(sdi, REG_ACQUISITION_DEPTH, 8);
	if (ret != SR_OK) return ret;

	/* Set default samplerate (100 Msps, decimation=0) */
	devc->samplerate = SR_MHZ(100);
	devc->decimation = 0;
	ret = smartscope_write_fpga_reg(sdi, REG_INPUT_DECIMATION, 0);
	if (ret != SR_OK) return ret;

	/* Set default viewport (VIEW_BURSTS log2 of viewport bursts) */
	/* 2048 samples / 64 bytes_per_burst × 2 bytes_per_sample = 64 bursts → log2=6 */
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_BURSTS, 6);
	if (ret != SR_OK)
		return ret;
	/*
	 * VIEW_DECIMATION: with a 512K-sample acquisition (depth reg = 8) and a
	 * 2048-sample viewport, the whole acquisition is shown when the viewport
	 * decimates by acq_depth/viewport_samples = 512K/2048 = 256 = 2^8.
	 * The reference (SetViewPort(0,10e-3)) computes this same value.  Reading
	 * with decimation 0 only shows the first 2048 raw samples, which land in
	 * the pre-trigger fill region and read as flat midscale (0x80).
	 */
	ret = smartscope_write_fpga_reg(sdi, REG_VIEW_DECIMATION, 8);
	if (ret != SR_OK)
		return ret;

	/* Step 14: CommitSettings */
	ret = smartscope_commit_settings(sdi);
	if (ret != SR_OK)
		return ret;

	/*
	 * Step 15: Reconfigure ADC after CommitSettings (matches reference
	 * Configure() → ConfigureAdc()).
	 *
	 * IMPORTANT: the reference ConfigureAdc() hardcodes DATA_CLK_TIMING = 24
	 * (0x18 → DCLKTIME=3, DTIME=0), NOT a swept 0..7 value.  Our ramp-sweep
	 * calibration picks a value that makes the *digital* ramp pass, but the
	 * *analog* sample capture needs the reference's timing.  Use 24.
	 */
	ret = smartscope_configure_adc(sdi, 24);
	if (ret != SR_OK)
		return ret;

	sr_dbg("Hardware initialization complete.");
	return SR_OK;
}

/* --------------------------------------------------------------------------
 * Channel/vertical range configuration
 * -------------------------------------------------------------------------- */

/*
 * Write DIVIDER_MULTIPLIER register for both channels.
 * Format: bits[1:0]=ChA div, bits[3:2]=ChA mul, bits[5:4]=ChB div, bits[7:6]=ChB mul
 */
static int update_divmul(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t val;

	val = (uint8_t)(
		((devc->div_idx[0] & 0x3)) |
		((devc->mul_idx[0] & 0x3) << 2) |
		((devc->div_idx[1] & 0x3) << 4) |
		((devc->mul_idx[1] & 0x3) << 6)
	);
	return smartscope_write_fpga_reg(sdi, REG_DIVIDER_MULTIPLIER, val);
}

/*
 * Compute the yoffset DAC byte that centres 0V in the ADC window for the
 * given calibration coefficients.  From the reference SetYOffset:
 *   yoffset_byte = -(c[0] * 127 + c[2]) / c[1]
 * i.e. the byte that makes raw=127 map to exactly 0V.
 */
static uint8_t yoffset_for_zero(const float *coeff)
{
	if (coeff[1] == 0.0f)
		return 127;
	float y = -(coeff[0] * 127.0f + coeff[2]) / coeff[1];
	if (y < 0.0f)   return 0;
	if (y > 255.0f) return 255;
	return (uint8_t)(y + 0.5f);
}

SR_PRIV int smartscope_set_vdiv(struct sr_dev_inst *sdi, int ch,
		int div_idx, int mul_idx)
{
	struct dev_context *devc = sdi->priv;
	enum fpga_reg yoff_reg;
	int ret;

	if (ch < 0 || ch >= NUM_ANALOG_CHANNELS)
		return SR_ERR_ARG;
	if (div_idx < 0 || div_idx >= N_DIVIDERS)
		return SR_ERR_ARG;
	if (mul_idx < 0 || mul_idx >= N_MULTIPLIERS)
		return SR_ERR_ARG;

	devc->div_idx[ch] = div_idx;
	devc->mul_idx[ch] = mul_idx;

	/* Recompute the yoffset byte so that 0V maps to ADC midscale */
	const float *coeff = devc->cal_coeff[ch][div_idx][mul_idx];
	devc->yoffset[ch] = yoffset_for_zero(coeff);
	yoff_reg = (ch == 0) ? REG_CHA_YOFFSET_VOLTAGE : REG_CHB_YOFFSET_VOLTAGE;

	ret = update_divmul(sdi);
	if (ret != SR_OK)
		return ret;
	return smartscope_write_fpga_reg(sdi, yoff_reg, devc->yoffset[ch]);
	/* Caller is responsible for calling smartscope_commit_settings() */
}

SR_PRIV int smartscope_set_coupling(struct sr_dev_inst *sdi, int ch,
		gboolean dc)
{
	struct dev_context *devc = sdi->priv;
	enum strobe_bit strobe;
	int ret;

	if (ch < 0 || ch >= NUM_ANALOG_CHANNELS)
		return SR_ERR_ARG;

	devc->dc_coupling[ch] = dc;
	strobe = (ch == 0) ? STR_CHA_DCCOUPLING : STR_CHB_DCCOUPLING;
	ret = smartscope_write_strobe(sdi, strobe, dc);
	return ret;
}

SR_PRIV int smartscope_set_samplerate(struct sr_dev_inst *sdi, uint64_t rate)
{
	struct dev_context *devc = sdi->priv;
	uint8_t decimation = 0;
	uint64_t base = SR_MHZ(100);

	/* Find the smallest n such that base / 2^n <= rate */
	while (base > rate && decimation < 9) {
		decimation++;
		base /= 2;
	}

	devc->decimation = decimation;
	devc->samplerate = SR_MHZ(100) >> decimation;

	return smartscope_write_fpga_reg(sdi, REG_INPUT_DECIMATION, decimation);
}

/*
 * Convert a voltage in volts to an 8-bit ADC trigger code, using the
 * calibration coefficients for the active channel's div/mul setting.
 *
 * The SmartScope voltage equation is:
 *   V = raw_adc * c[0] + yoffset_byte * c[1] + c[2]
 *
 * Inverting for raw_adc (the value that goes into REG_TRIGGER_LEVEL):
 *   raw_adc = (V - yoffset_byte * c[1] - c[2]) / c[0]
 *
 * Clamped to [0, 255].
 */
static uint8_t volts_to_adc_code(const struct dev_context *devc,
		int ch, double volts)
{
	int di = devc->div_idx[ch];
	int mi = devc->mul_idx[ch];
	const float *c = devc->cal_coeff[ch][di][mi];
	double raw;

	if (c[0] == 0.0f)
		return 127; /* avoid divide-by-zero; return midscale */

	raw = (volts - (double)devc->yoffset[ch] * (double)c[1]
		     - (double)c[2])
	      / (double)c[0];

	if (raw < 0.0)   raw = 0.0;
	if (raw > 255.0) raw = 255.0;

	return (uint8_t)(raw + 0.5); /* round to nearest */
}

/*
 * Pack the TRIGGER_MODE register byte from the structured trigger fields
 * in dev_context and write both TRIGGER_MODE and TRIGGER_LEVEL to hardware.
 *
 * TRIGGER_MODE byte layout:
 *   bits[1:0] = TriggerMode  (always Edge = 0 for now)
 *   bit[2]    = channel       0=ChA, 1=ChB
 *   bit[3]    = source        0=analog channel, 1=external
 *   bits[5:4] = edge          00=rising, 01=falling, 10=either
 *   bits[7:6] = AcquisitionMode  00=auto, 01=normal, 10=single
 */
SR_PRIV int smartscope_apply_trigger(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	uint8_t reg = 0;
	int trig_ch; /* 0=ChA, 1=ChB */
	int ret;

	/* bits[1:0]: TriggerMode = Edge (0) — pulse-width not implemented */
	/* reg |= 0x00; */

	/* bit[2]: channel and bit[3]: source */
	switch (devc->trigger_source) {
	case TRIG_SRC_CH1:
		trig_ch = 0;
		/* channel=ChA, source=analog */
		break;
	case TRIG_SRC_CH2:
		trig_ch = 1;
		reg |= (1 << 2); /* channel = ChB */
		break;
	case TRIG_SRC_EXT:
		trig_ch = 0;
		reg |= (1 << 3); /* source = External */
		break;
	default:
		trig_ch = 0;
		break;
	}

	/* bits[5:4]: edge */
	reg |= ((uint8_t)devc->trigger_slope & 0x03) << 4;

	/* bits[7:6]: AcquisitionMode */
	reg |= ((uint8_t)devc->trigger_acq_mode & 0x03) << 6;

	/* Derive ADC code from the trigger level in volts */
	devc->trigger_level = volts_to_adc_code(devc, trig_ch,
						 devc->trigger_level_v);

	sr_dbg("Trigger: src=%d slope=%d level=%.3fV→%u acq_mode=%d reg=0x%02x.",
		devc->trigger_source, devc->trigger_slope,
		devc->trigger_level_v, devc->trigger_level,
		devc->trigger_acq_mode, reg);

	ret = smartscope_write_fpga_reg(sdi, REG_TRIGGER_LEVEL,
					devc->trigger_level);
	if (ret != SR_OK)
		return ret;
	return smartscope_write_fpga_reg(sdi, REG_TRIGGER_MODE, reg);
}

/* Keep old name as a thin wrapper for any remaining internal callers */
SR_PRIV int smartscope_set_trigger(struct sr_dev_inst *sdi)
{
	return smartscope_apply_trigger(sdi);
}

/* --------------------------------------------------------------------------
 * Acquisition start/stop
 * -------------------------------------------------------------------------- */

SR_PRIV int smartscope_acq_start(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	int ret;

	ret = smartscope_write_strobe(sdi, STR_ACQ_START, TRUE);
	sr_dbg("ACQ_START write ret=%d.", ret);
	if (ret != SR_OK)
		return ret;

	/*
	 * In AUTO and SINGLE modes we issue a software FORCE_TRIGGER to get
	 * the first frame immediately without waiting for a real hardware
	 * edge (mirrors smartscope_calibrate_adc(), which uses SINGLE mode
	 * with an explicit forced trigger).  Only NORMAL mode genuinely
	 * waits for a real hardware trigger edge — do not force there.
	 *
	 * A short settle delay between ACQ_START and FORCE_TRIGGER mirrors
	 * the proven-working sequence in smartscope_calibrate_adc(); sending
	 * them back-to-back with no delay may cause FORCE_TRIGGER to be
	 * missed by the FPGA's state machine.
	 */
	if (devc->trigger_acq_mode != ACQ_MODE_NORMAL) {
		g_usleep(5 * 1000);
		ret = smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		sr_dbg("FORCE_TRIGGER write ret=%d.", ret);
	}
	return ret;
}

SR_PRIV int smartscope_acq_stop(const struct sr_dev_inst *sdi)
{
	return smartscope_write_strobe(sdi, STR_ACQ_STOP, TRUE);
}

/* --------------------------------------------------------------------------
 * Data receive callback (polled from GLib main loop)
 * -------------------------------------------------------------------------- */

/*
 * Convert a raw 8-bit ADC sample to a voltage using calibration coefficients.
 *   voltage = raw * coeff[0] + yoffset_byte * coeff[1] + coeff[2]
 */
static float raw_to_voltage(uint8_t raw, uint8_t yoffset,
		const float *coeff)
{
	return (float)raw * coeff[0] + (float)yoffset * coeff[1] + coeff[2];
}

/*
 * Send one viewport frame directly as SR_DF_ANALOG (+ SR_DF_LOGIC if LA is
 * enabled).  Used only in roll/continuous mode (VIEW_SEND_PARTIAL=TRUE),
 * where the FPGA streams a fresh 2048-sample viewport frame continuously
 * and there is no full-acquisition reassembly step — each frame is a
 * complete, independent unit of data delivered directly to the session,
 * exactly like the original (pre full-acq) implementation.
 */
static void smartscope_send_viewport_data(const struct sr_dev_inst *sdi,
		int n_samples, const uint8_t *data_buf,
		uint8_t h_cha_off, uint8_t h_chb_off,
		const float *coeff_a, const float *coeff_b,
		gboolean la_en, gboolean la_ch,
		uint64_t samplerate)
{
	struct dev_context *devc = sdi->priv;

	sr_session_send_meta(sdi, SR_CONF_SAMPLERATE,
			g_variant_new_uint64(samplerate));

	struct sr_datafeed_packet packet;
	struct sr_datafeed_analog analog;
	struct sr_analog_encoding encoding;
	struct sr_analog_meaning meaning;
	struct sr_analog_spec spec;

	sr_analog_init(&analog, &encoding, &meaning, &spec, 3);
	packet.type = SR_DF_ANALOG;
	packet.payload = &analog;
	analog.num_samples = n_samples;
	analog.meaning->mq = SR_MQ_VOLTAGE;
	analog.meaning->unit = SR_UNIT_VOLT;
	analog.meaning->mqflags = 0;

	float *ch_data = g_try_malloc(n_samples * sizeof(float));
	if (!ch_data) {
		sr_err("Failed to allocate channel data buffer.");
		return;
	}

	/* Channel A (or skip if LA is using it) */
	if (!la_en || la_ch != 0) {
		GSList *ch_a_list = NULL;
		GSList *l;
		for (l = sdi->channels; l; l = l->next) {
			struct sr_channel *ch = l->data;
			if (ch->index == 0 && ch->enabled) {
				ch_a_list = g_slist_append(NULL, ch);
				break;
			}
		}
		if (ch_a_list) {
			float pf_a = (float)devc->probe_factor[0];
			for (int i = 0; i < n_samples; i++)
				ch_data[i] = raw_to_voltage(data_buf[i * 2 + 0],
						h_cha_off, coeff_a) * pf_a;
			analog.meaning->channels = ch_a_list;
			analog.data = ch_data;
			sr_session_send(sdi, &packet);
			g_slist_free(ch_a_list);
		}
	}

	/* Channel B (or skip if LA is using it) */
	if (!la_en || la_ch != 1) {
		GSList *ch_b_list = NULL;
		GSList *l;
		for (l = sdi->channels; l; l = l->next) {
			struct sr_channel *ch = l->data;
			if (ch->index == 1 && ch->enabled) {
				ch_b_list = g_slist_append(NULL, ch);
				break;
			}
		}
		if (ch_b_list) {
			float pf_b = (float)devc->probe_factor[1];
			for (int i = 0; i < n_samples; i++)
				ch_data[i] = raw_to_voltage(data_buf[i * 2 + 1],
						h_chb_off, coeff_b) * pf_b;
			analog.meaning->channels = ch_b_list;
			analog.data = ch_data;
			sr_session_send(sdi, &packet);
			g_slist_free(ch_b_list);
		}
	}

	g_free(ch_data);

	/* --- Send logic data if LA is enabled --- */
	if (la_en) {
		uint8_t ch_src = la_ch ? 1 : 0;
		struct sr_datafeed_packet logic_packet;
		struct sr_datafeed_logic logic;
		uint8_t *logic_buf = g_try_malloc(n_samples);
		if (logic_buf) {
			for (int i = 0; i < n_samples; i++)
				logic_buf[i] = data_buf[i * 2 + ch_src];
			logic_packet.type = SR_DF_LOGIC;
			logic_packet.payload = &logic;
			logic.length = n_samples;
			logic.unitsize = 1;
			logic.data = logic_buf;
			sr_session_send(sdi, &logic_packet);
			g_free(logic_buf);
		}
	}
}

/*
 * Send the reassembled full-acquisition buffer (if any) to the session,
 * then free it.
 *
 * This must be called whenever HDR_FLAG_IS_LAST_ACQ is seen, regardless
 * of which packet type (overview / full-acq chunk / viewport) carries the
 * flag.  In the normal packet sequence (overview -> full-acq chunks ->
 * viewport) the flag is set on the trailing VIEWPORT packet, even though
 * the viewport's own data is discarded — the reassembled full-acq buffer
 * is what actually gets sent here.
 */
static void smartscope_finish_full_acq(const struct sr_dev_inst *sdi,
		uint8_t h_input_dec, uint8_t h_cha_off, uint8_t h_chb_off,
		const float *coeff_a, const float *coeff_b,
		gboolean la_en, gboolean la_ch)
{
	struct dev_context *devc = sdi->priv;

	if (!devc->acq_buf_active) {
		/* Nothing was reassembled this acquisition. */
		sr_warn("LAST_ACQ with no reassembled data — no full-acq "
			"chunks arrived this acquisition.");
		return;
	}

	uint32_t send_samples = devc->acq_buf_write_pos;
	if (devc->limit_samples > 0 && send_samples > devc->limit_samples)
		send_samples = (uint32_t)devc->limit_samples;

	sr_info("LAST_ACQ — sending %u of %u reassembled samples.",
		send_samples, devc->acq_buf_write_pos);

	if (send_samples > 0) {
		uint64_t effective_samplerate = 100000000ULL >> h_input_dec;
		sr_session_send_meta(sdi, SR_CONF_SAMPLERATE,
				g_variant_new_uint64(effective_samplerate));

		struct sr_datafeed_packet packet;
		struct sr_datafeed_analog analog;
		struct sr_analog_encoding encoding;
		struct sr_analog_meaning meaning;
		struct sr_analog_spec spec;

		sr_analog_init(&analog, &encoding, &meaning, &spec, 3);
		packet.type = SR_DF_ANALOG;
		packet.payload = &analog;
		analog.num_samples = send_samples;
		analog.meaning->mq = SR_MQ_VOLTAGE;
		analog.meaning->unit = SR_UNIT_VOLT;
		analog.meaning->mqflags = 0;

		float *ch_data = g_try_malloc(send_samples * sizeof(float));
		if (ch_data) {
			/* Channel A (or skip if LA is using it) */
			if (!la_en || la_ch != 0) {
				GSList *ch_a_list = NULL;
				GSList *l;
				for (l = sdi->channels; l; l = l->next) {
					struct sr_channel *ch = l->data;
					if (ch->index == 0 && ch->enabled) {
						ch_a_list = g_slist_append(NULL, ch);
						break;
					}
				}
				if (ch_a_list) {
					float pf_a = (float)devc->probe_factor[0];
					for (uint32_t i = 0; i < send_samples; i++)
						ch_data[i] = raw_to_voltage(
							devc->acq_buf[i * 2 + 0],
							h_cha_off, coeff_a) * pf_a;
					analog.meaning->channels = ch_a_list;
					analog.data = ch_data;
					sr_session_send(sdi, &packet);
					g_slist_free(ch_a_list);
				}
			}

			/* Channel B (or skip if LA is using it) */
			if (!la_en || la_ch != 1) {
				GSList *ch_b_list = NULL;
				GSList *l;
				for (l = sdi->channels; l; l = l->next) {
					struct sr_channel *ch = l->data;
					if (ch->index == 1 && ch->enabled) {
						ch_b_list = g_slist_append(NULL, ch);
						break;
					}
				}
				if (ch_b_list) {
					float pf_b = (float)devc->probe_factor[1];
					for (uint32_t i = 0; i < send_samples; i++)
						ch_data[i] = raw_to_voltage(
							devc->acq_buf[i * 2 + 1],
							h_chb_off, coeff_b) * pf_b;
					analog.meaning->channels = ch_b_list;
					analog.data = ch_data;
					sr_session_send(sdi, &packet);
					g_slist_free(ch_b_list);
				}
			}
			g_free(ch_data);
		} else {
			sr_err("Failed to allocate channel data buffer.");
		}

		/* Logic data if LA is enabled */
		if (la_en) {
			uint8_t ch_src = la_ch ? 1 : 0;
			uint8_t *logic_buf = g_try_malloc(send_samples);
			if (logic_buf) {
				struct sr_datafeed_packet logic_packet;
				struct sr_datafeed_logic logic;
				for (uint32_t i = 0; i < send_samples; i++)
					logic_buf[i] = devc->acq_buf[i * 2 + ch_src];
				logic_packet.type = SR_DF_LOGIC;
				logic_packet.payload = &logic;
				logic.length = send_samples;
				logic.unitsize = 1;
				logic.data = logic_buf;
				sr_session_send(sdi, &logic_packet);
				g_free(logic_buf);
			}
		}

		devc->samples_sent += send_samples;
	}

	g_free(devc->acq_buf);
	devc->acq_buf = NULL;
	devc->acq_buf_active = FALSE;
}

/*
 * Re-arm the FPGA for the next acquisition, or stop, based on trigger
 * mode and whether the requested sample count has been reached.
 */
static void smartscope_rearm(const struct sr_dev_inst *sdi,
		gboolean in_single, gboolean in_auto)
{
	struct dev_context *devc = sdi->priv;

	if (devc->limit_samples > 0 && devc->samples_sent >= devc->limit_samples) {
		sr_info("Requested sample count reached (%" PRIu64 ").",
			devc->samples_sent);
		devc->state = ACQ_STOPPING;
	} else if (in_single) {
		sr_dbg("Single acquisition complete.");
		devc->state = ACQ_STOPPING;
	} else if (in_auto) {
		smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
	} else {
		/* NORMAL: re-arm for next trigger */
		smartscope_write_strobe(sdi, STR_ACQ_START, TRUE);
	}
}

/* Max retries for a data-less LAST_ACQ before giving up (see below). */
#define ACQ_RETRY_MAX 20

/*
 * Called at every point where HDR_FLAG_IS_LAST_ACQ (or the reassembly
 * buffer being completely full) signals "this acquisition is done".
 *
 * In SINGLE mode the FPGA's re-arm cycle is racy: a LAST_ACQ-flagged
 * viewport packet can arrive before any full-acq chunks do, and the FPGA
 * keeps re-arming (ARMED bit set) for another internal cycle regardless.
 * If we have no reassembled data yet, retry (re-trigger) rather than
 * stopping immediately, giving a cycle that actually carries full-acq
 * chunks a chance to arrive — up to a cap, so we don't hang forever if
 * full-acq delivery genuinely never happens for some configuration.
 */
static void smartscope_complete_or_retry(const struct sr_dev_inst *sdi,
		uint8_t h_input_dec, uint8_t h_cha_off, uint8_t h_chb_off,
		const float *coeff_a, const float *coeff_b,
		gboolean la_en, gboolean la_ch,
		gboolean in_single, gboolean in_auto)
{
	struct dev_context *devc = sdi->priv;

	if (!devc->acq_buf_active && in_single) {
		devc->acq_retry_count++;
		if (devc->acq_retry_count < ACQ_RETRY_MAX) {
			sr_dbg("LAST_ACQ with no data (retry %d/%d) — re-triggering.",
			       devc->acq_retry_count, ACQ_RETRY_MAX);
			smartscope_write_strobe(sdi, STR_ACQ_START, TRUE);
			g_usleep(5 * 1000);
			smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
			return;
		}
		sr_warn("Giving up after %d retries with no full-acq data.",
			devc->acq_retry_count);
	}

	devc->acq_retry_count = 0;
	smartscope_finish_full_acq(sdi, h_input_dec, h_cha_off, h_chb_off,
			coeff_a, coeff_b, la_en, la_ch);
	smartscope_rearm(sdi, in_single, in_auto);
}

SR_PRIV int smartscope_receive_data(int fd, int revents, void *cb_data)
{
	struct sr_dev_inst *sdi = cb_data;
	struct dev_context *devc = sdi->priv;
	struct drv_context *drvc = sdi->driver->context;
	struct sr_usb_dev_inst *usb = sdi->conn;
	struct timeval tv;
	uint8_t header[HEADER_SIZE];
	uint8_t flags;
	uint16_t n_bursts;
	uint8_t bpb;
	int transferred, ret;

	(void)fd;
	(void)revents;

	/* Let libusb process any pending events */
	tv.tv_sec = 0;
	tv.tv_usec = 0;
	libusb_handle_events_timeout(drvc->sr_ctx->libusb_ctx, &tv);


	if (devc->state == ACQ_STOPPING) {
		sr_dbg("Stopping acquisition.");
		smartscope_acq_stop(sdi);
		usb_source_remove(sdi->session, drvc->sr_ctx);
		std_session_send_df_end(sdi);
		devc->state = ACQ_IDLE;
		return TRUE;
	}

	if (devc->state != ACQ_RUNNING)
		return TRUE;

	/* --- Read 64-byte header from EP1 --- */
	ret = libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
			header, HEADER_SIZE, &transferred, 200);
	if (ret < 0 || transferred != HEADER_SIZE) {
		/*
		 * Genuine USB timeout: no header at all arrived.  In
		 * full-acquisition mode the FPGA does not appear to emit
		 * headers spontaneously while armed/waiting for a trigger
		 * (unlike viewport mode, which streams continuously) — so
		 * nudge it periodically in AUTO mode, mirroring the retry
		 * loop in smartscope_calibrate_adc().
		 */
		if (devc->trigger_acq_mode != ACQ_MODE_NORMAL) {
			sr_spew("Header read timeout (%s) — re-nudging FORCE_TRIGGER.",
				libusb_error_name(ret));
			smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		}
		return TRUE;
	}

	/* Validate magic bytes — if wrong, keep reading 64-byte chunks until
	 * we find the 'L','N' magic or time out. */
	if (header[0] != HEADER_MAGIC_0 || header[1] != HEADER_MAGIC_1) {
		sr_dbg("Bad header magic: %02x %02x, resyncing.", header[0], header[1]);
		for (int sync = 0; sync < 128; sync++) {
			ret = libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
					header, HEADER_SIZE, &transferred, 100);
			if (ret < 0 || transferred != HEADER_SIZE)
				return TRUE; /* timed out — nothing to sync to */
			if (header[0] == HEADER_MAGIC_0 && header[1] == HEADER_MAGIC_1)
				goto got_header;
		}
		return TRUE;
	}
got_header:

	flags  = header[10];
	bpb    = header[3];
	n_bursts = (uint16_t)((header[4]) | ((uint16_t)header[5] << 8));

	/*
	 * in_auto: "should we proactively/periodically FORCE_TRIGGER".
	 * True for AUTO (perpetual live-refresh) and SINGLE (one bounded
	 * capture, forced immediately rather than waiting for a real edge —
	 * mirrors smartscope_calibrate_adc()).  False only for NORMAL, which
	 * genuinely waits for a real hardware trigger edge.
	 */
	gboolean in_auto = (devc->trigger_acq_mode != ACQ_MODE_NORMAL);
	gboolean in_single = (devc->trigger_acq_mode == ACQ_MODE_SINGLE);

	/*
	 * TimedOut: the FPGA produced a header but no sample data — the
	 * acquisition's arming appears to have expired/lapsed.  A bare
	 * FORCE_TRIGGER alone is not enough to recover from this state (the
	 * same TIMED_OUT header just repeats forever with an unchanged
	 * acquisition_id).  smartscope_calibrate_adc()'s proven retry loop
	 * re-issues BOTH ACQ_START and FORCE_TRIGGER together on this exact
	 * condition — mirror that here.
	 *
	 * AUTO/SINGLE — re-arm (ACQ_START) and force a fresh trigger so we
	 *               don't wait for the hw timeout to fire again.
	 * NORMAL      — the FPGA is still armed waiting for a real trigger
	 *               edge; do nothing and keep polling.
	 */
	if (flags & HDR_FLAG_TIMED_OUT) {
		if (in_auto) {
			smartscope_write_strobe(sdi, STR_ACQ_START, TRUE);
			g_usleep(5 * 1000);
			smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		}
		return TRUE;
	}

	/*
	 * NOTE: we deliberately do NOT early-return on
	 * HDR_FLAG_AWAITING_TRIGGER / HDR_FLAG_ARMED here.  Those flags are
	 * just status bits and can coexist with a packet that legitimately
	 * carries real, completed data (e.g. flags == ACQUIRING|IS_LAST_ACQ|
	 * ARMED — "this is the final packet of a just-finished acquisition,
	 * AND the scope has already re-armed for the next one").  Treating
	 * ARMED/AWAITING as "no data follows" and skipping the data-body
	 * read (as TIMED_OUT correctly does) would leave that packet's real
	 * data sitting unread in the USB pipe, desyncing every subsequent
	 * header read ("Bad header magic" resyncs) and silently discarding
	 * a completed acquisition on every cycle.  Packets with no
	 * meaningful data (pure pre-trigger fill, no LAST_ACQ) are already
	 * harmlessly discarded further down by the overview/viewport/
	 * full-acq dispatch logic, so no special handling is needed here.
	 */

	/* Determine data size */
	int data_bytes;
	gboolean is_overview = !!(flags & HDR_FLAG_IS_OVERVIEW);
	gboolean is_full_acq = !!(flags & HDR_FLAG_IS_FULL_ACQ);
	gboolean is_viewport = !is_overview && !is_full_acq;

	if (is_overview) {
		data_bytes = OVERVIEW_DATA_BYTES;
	} else {
		data_bytes = (int)n_bursts * (int)bpb;
	}

	if (data_bytes <= 0) {
		if (in_auto)
			smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		return TRUE;
	}

	/* --- Read sample data --- */
	uint8_t *data_buf = g_try_malloc(data_bytes);
	if (!data_buf) {
		sr_err("Failed to allocate data buffer.");
		return TRUE;
	}

	ret = libusb_bulk_transfer(usb->devhdl, EP_DATA_IN,
			data_buf, data_bytes, &transferred, 2000);
	if (ret < 0 || transferred != data_bytes) {
		sr_dbg("EP1 data read failed/short: %s, got %d of %d.",
			libusb_error_name(ret), transferred, data_bytes);
		g_free(data_buf);
		if (in_auto)
			smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
		return TRUE;
	}

	int n_samples = transferred / 2;
	uint8_t *data_alloc = data_buf; /* original pointer — survives ptr adjustment */
	if (n_samples <= 0) {
		g_free(data_alloc);
		return TRUE;
	}

	/*
	 * Fresh-acquisition gating.
	 *
	 * When we start, the EP1 pipe still holds a stale packet left over from
	 * the init-time ADC calibration.  Its acquisition_id (header byte 11) is
	 * whatever the calibration run used.  We must not present that stale data
	 * to the session.
	 *
	 * Strategy: the first packet we see defines the "stale" id.  We keep
	 * discarding packets carrying that id (re-forcing a trigger in AUTO so a
	 * new acquisition is produced) until a DIFFERENT id shows up.  That new id
	 * is our first genuinely fresh frame; from then on we accept everything.
	 *
	 * This runs for ALL packet types — they share the same acquisition id.
	 */
	uint8_t acqid = header[11];
	if (!devc->acq_primed) {
		if (devc->stale_acqid < 0) {
			/* First packet after start — treat its id as stale. */
			devc->stale_acqid = acqid;
			sr_dbg("Priming: stale acqid = %u, discarding.", acqid);
			g_free(data_alloc);
			if (in_auto)
				smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
			return TRUE;
		}
		if (acqid == (uint8_t)devc->stale_acqid) {
			/* Still the same stale acquisition — discard and re-trigger. */
			g_free(data_alloc);
			if (in_auto)
				smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
			return TRUE;
		}
		/* A new acquisition id — we are now locked onto fresh data. */
		devc->acq_primed = TRUE;
		devc->cur_acqid = acqid;
		sr_dbg("Primed on fresh acqid = %u.", acqid);
	}

	/*
	 * --- Read acquisition settings from header register snapshot ---
	 *
	 * All packet types carry the same 30-byte register snapshot at header
	 * offset HDR_REG_OFFSET (15).
	 */
	uint8_t h_divmul    = header[HDR_REG_OFFSET + 8];  /* DIVIDER_MULTIPLIER */
	uint8_t h_cha_off   = header[HDR_REG_OFFSET + 6];  /* CHA_YOFFSET_VOLTAGE */
	uint8_t h_chb_off   = header[HDR_REG_OFFSET + 7];  /* CHB_YOFFSET_VOLTAGE */
	uint8_t h_input_dec = header[HDR_REG_OFFSET + 9];  /* INPUT_DECIMATION */
	uint8_t h_acq_depth = header[HDR_REG_OFFSET + 21]; /* ACQUISITION_DEPTH */

	int div_idx_a  = (h_divmul >> 0) & 0x3;
	int mul_idx_a  = (h_divmul >> 2) & 0x3;
	int div_idx_b  = (h_divmul >> 4) & 0x3;
	int mul_idx_b  = (h_divmul >> 6) & 0x3;

	div_idx_a = MIN(div_idx_a, N_DIVIDERS - 1);
	mul_idx_a = MIN(mul_idx_a, N_MULTIPLIERS - 1);
	div_idx_b = MIN(div_idx_b, N_DIVIDERS - 1);
	mul_idx_b = MIN(mul_idx_b, N_MULTIPLIERS - 1);

	const float *coeff_a = devc->cal_coeff[0][div_idx_a][mul_idx_a];
	const float *coeff_b = devc->cal_coeff[1][div_idx_b][mul_idx_b];

	/* Check if logic analyser is enabled (header strobe byte at offset 45) */
	uint8_t strobe_snap = header[45];
	gboolean la_en = !!(strobe_snap & 0x01); /* bit 0 = LA_ENABLE */
	gboolean la_ch = !!(strobe_snap & 0x10); /* bit 4 = LA_CHANNEL (0=ChA, 1=ChB) */

	/*
	 * Skip overview packets — downsampled 2048-sample summary, not
	 * additional time-domain data.  Consuming without sending avoids
	 * voltage discontinuity at acquisition boundaries.
	 */
	if (is_overview) {
		g_free(data_alloc);
		/* Edge case: overview-only (LAST_ACQ on overview) — finish + re-arm. */
		if (flags & HDR_FLAG_IS_LAST_ACQ) {
			sr_dbg("LAST_ACQ on overview packet.");
			smartscope_complete_or_retry(sdi, h_input_dec, h_cha_off,
					h_chb_off, coeff_a, coeff_b, la_en, la_ch,
					in_single, in_auto);
		}
		return TRUE;
	}

	if (is_viewport) {
		if (devc->roll_mode) {
			/*
			 * Roll/continuous mode (VIEW_SEND_PARTIAL=TRUE): each
			 * viewport frame is a complete, independent unit of
			 * data — send it directly, exactly like the original
			 * (pre full-acquisition) implementation.  There is no
			 * reassembly step and no LAST_ACQ-based completion;
			 * just keep streaming frames until the session stops.
			 */
			uint8_t h_view_dec = header[HDR_REG_OFFSET + 22];
			uint64_t viewport_samplerate =
				100000000ULL >> (h_input_dec + h_view_dec);
			smartscope_send_viewport_data(sdi, n_samples, data_buf,
					h_cha_off, h_chb_off, coeff_a, coeff_b,
					la_en, la_ch, viewport_samplerate);
			g_free(data_alloc);
			devc->samples_sent += n_samples;

			/*
			 * Post-frame re-arm: AUTO mode re-forces a trigger to
			 * keep frames flowing continuously (roll_mode always
			 * forces AUTO — see dev_acquisition_start()).
			 */
			if (in_auto)
				smartscope_write_strobe(sdi, STR_FORCE_TRIGGER, TRUE);
			return TRUE;
		}

		/*
		 * Bounded capture: viewport is redundant when full-acq chunks
		 * are available (VIEW_SEND_PARTIAL=FALSE gets us the complete
		 * capture at full rate via full-acq chunks instead).
		 */
		sr_dbg("Skipping viewport packet (flags=0x%02x, n=%d).",
		       flags, n_samples);
		g_free(data_alloc);
		/*
		 * The FPGA sets LAST_ACQ on the trailing viewport packet —
		 * this is the normal end-of-acquisition signal.  Send the
		 * reassembled full-acq buffer now, then re-arm.
		 */
		if (flags & HDR_FLAG_IS_LAST_ACQ) {
			smartscope_complete_or_retry(sdi, h_input_dec, h_cha_off,
					h_chb_off, coeff_a, coeff_b, la_en, la_ch,
					in_single, in_auto);
		}
		return TRUE;
	}

	/*
	 * --- Full-acquisition chunk processing ---
	 *
	 * The FPGA delivers the full capture buffer in FETCH_SIZE_MAX-sized
	 * chunks (up to 2048 interleaved samples each).  Each chunk carries a
	 * uint16 LE offset field at header bytes 6-7 indicating which chunk
	 * index this is (offset * chunk_n_samples = position in total buffer).
	 *
	 * Reassembly strategy: we allocate a contiguous buffer sized to hold
	 * all post-trigger samples, then place each chunk's trimmed data at
	 * the correct position using the offset field.
	 */
	if (!is_full_acq) {
		/* Unknown packet type — skip. */
		sr_warn("Unknown packet type (flags=0x%02x), skipping.", flags);
		g_free(data_alloc);
		return TRUE;
	}

	uint16_t chunk_offset = (uint16_t)(header[6] |
				((uint16_t)header[7] << 8));
	uint32_t holdoff_raw =
		(uint32_t)header[HDR_REG_OFFSET + 2]        |
		((uint32_t)header[HDR_REG_OFFSET + 3] << 8)  |
		((uint32_t)header[HDR_REG_OFFSET + 4] << 16) |
		((uint32_t)header[HDR_REG_OFFSET + 5] << 24);
	uint8_t trig_mode = header[HDR_REG_OFFSET + 1] & 0x03;

	/*
	 * FPGA pipeline latency between trigger and acquisition
	 * stop — subtracted from the register value to recover
	 * the true post-trigger sample count.
	 */
	int trig_delay;
	if (trig_mode == 3) /* digital trigger */
		trig_delay = 4 >> h_input_dec;
	else if (h_input_dec == 0)
		trig_delay = 7;
	else if (h_input_dec == 1)
		trig_delay = 4;
	else if (h_input_dec == 2)
		trig_delay = 2;
	else
		trig_delay = 1;

	int64_t holdoff = (int64_t)holdoff_raw - trig_delay;
	if (holdoff < 0)
		holdoff = 0;
	uint32_t total_acq = 2048U << h_acq_depth;
	int64_t pre_trig = (int64_t)total_acq - holdoff;
	if (pre_trig < 0)
		pre_trig = 0;
	if (pre_trig > (int64_t)total_acq)
		pre_trig = total_acq;

	sr_dbg("Full-acq chunk %u: n=%d pre_trig=%" PRId64
	       " holdoff=%" PRId64 " total=%u flags=0x%02x",
	       chunk_offset, n_samples, pre_trig,
	       holdoff, total_acq, flags);

	/*
	 * Allocate reassembly buffer on first chunk of a new acquisition.
	 * The buffer holds all post-trigger interleaved samples.
	 */
	if (!devc->acq_buf_active) {
		uint32_t post_trig = total_acq - (uint32_t)pre_trig;
		uint8_t *buf = g_try_malloc(post_trig * 2); /* 2 bytes per sample */
		if (!buf) {
			sr_err("Failed to allocate reassembly buffer (%u samples).",
			       post_trig);
			g_free(data_alloc);
			return TRUE;
		}
		memset(buf, 0x80, post_trig * 2); /* pre-fill midscale */
		devc->acq_buf = buf;
		devc->acq_buf_samples = post_trig;
		devc->acq_buf_write_pos = 0;
		devc->acq_buf_pre_trig = (uint32_t)pre_trig;
		devc->acq_buf_active = TRUE;
		sr_dbg("Allocated reassembly buffer: %u post-trigger samples.",
			post_trig);
	}

	/*
	 * Place this chunk's data into the reassembly buffer.
	 *
	 * chunk_offset tells us where in the total capture this chunk sits.
	 * We need to find where it maps in the post-trigger buffer.
	 *
	 * total chunk position: chunk_offset * chunk_samples
	 * If that position + chunk_samples <= pre_trig: entire chunk is
	 *   pre-trigger — skip.
	 * If that position < pre_trig: trim leading pre-trigger samples.
	 * Otherwise: place at (chunk_position - pre_trig) in reassembly buffer.
	 */
	uint32_t chunk_pos = (uint32_t)chunk_offset * (uint32_t)n_samples;
	uint32_t src_start = 0; /* first sample index within chunk to use */

	if (chunk_pos + (uint32_t)n_samples <= (uint32_t)pre_trig) {
		/* Entirely pre-trigger — skip. */
		sr_dbg("Skipping pre-trigger chunk %u.", chunk_offset);
		g_free(data_alloc);
		goto check_last_acq;
	}

	if (chunk_pos < (uint32_t)pre_trig) {
		/* Straddles boundary — trim leading pre-trigger samples. */
		src_start = (uint32_t)pre_trig - chunk_pos;
		sr_dbg("Trimming %u pre-trigger samples from chunk %u.",
			src_start, chunk_offset);
	}

	int usable = n_samples - (int)src_start;
	uint32_t dst_pos = chunk_pos + src_start - (uint32_t)pre_trig;

	/* Clamp to buffer bounds */
	if (dst_pos + (uint32_t)usable > devc->acq_buf_samples)
		usable = (int)(devc->acq_buf_samples - dst_pos);

	if (usable > 0) {
		memcpy(devc->acq_buf + dst_pos * 2,
		       data_buf + src_start * 2,
		       (size_t)usable * 2);
		if (dst_pos + (uint32_t)usable > devc->acq_buf_write_pos)
			devc->acq_buf_write_pos = dst_pos + (uint32_t)usable;
		sr_dbg("Placed %d samples at buf[%u] from chunk %u.",
		       usable, dst_pos, chunk_offset);
	}

	g_free(data_alloc);

	/*
	 * The reassembly buffer is now completely filled — treat this as
	 * completion even without an explicit LAST_ACQ flag.
	 *
	 * In practice LAST_ACQ is normally signalled on the trailing
	 * viewport packet, but that packet can arrive late enough (past our
	 * ~200ms header-read timeout) that the FPGA reports TIMED_OUT
	 * first.  Our TIMED_OUT handler re-issues ACQ_START, which aborts
	 * the still-in-flight acquisition and starts a fresh one — losing
	 * the fully-collected data we already have.  Since all requested
	 * samples are already in hand at this point, there is nothing to
	 * gain by waiting for the trailing viewport/LAST_ACQ; finish now.
	 */
	if (devc->acq_buf_active &&
	    devc->acq_buf_write_pos >= devc->acq_buf_samples) {
		sr_dbg("Reassembly buffer full (%u/%u) — finishing without "
		       "waiting for LAST_ACQ.",
		       devc->acq_buf_write_pos, devc->acq_buf_samples);
		smartscope_complete_or_retry(sdi, h_input_dec, h_cha_off, h_chb_off,
				coeff_a, coeff_b, la_en, la_ch, in_single, in_auto);
		return TRUE;
	}

check_last_acq:
	/*
	 * LAST_ACQ can also be set here if a full-acq chunk happens to be
	 * the final packet.  Normally it arrives on the trailing viewport
	 * packet instead (handled above), but cover this case too.
	 */
	if (!(flags & HDR_FLAG_IS_LAST_ACQ))
		return TRUE;

	smartscope_complete_or_retry(sdi, h_input_dec, h_cha_off, h_chb_off,
			coeff_a, coeff_b, la_en, la_ch, in_single, in_auto);

	return TRUE;
}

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

#ifndef LIBSIGROK_HARDWARE_LABNATION_SMARTSCOPE_PROTOCOL_H
#define LIBSIGROK_HARDWARE_LABNATION_SMARTSCOPE_PROTOCOL_H

#include <stdint.h>
#include <string.h>
#include <glib.h>
#include <libusb.h>
#include <libsigrok/libsigrok.h>
#include "libsigrok-internal.h"

#define LOG_PREFIX "labnation-smartscope"

/* USB identification */
#define SMARTSCOPE_VID           0x04D8
#define SMARTSCOPE_PID_1         0x0052
#define SMARTSCOPE_PID_2         0xF4B5
#define USB_INTERFACE            0
#define USB_CONFIGURATION        1

/* USB endpoints */
#define EP_DATA_IN               0x81   /* EP1 IN  — acquisition data */
#define EP_CMD_OUT               0x02   /* EP2 OUT — command write    */
#define EP_CMD_IN                0x83   /* EP3 IN  — command response */

/* Protocol constants */
#define HEADER_CMD_BYTE          0xC0
#define HEADER_RESPONSE_BYTE     0xAD
#define USB_TIMEOUT_MS           1000
#define CMD_RESPONSE_SIZE        16     /* EP3 always returns 16 bytes */
#define CMD_MAX_SIZE             32     /* EP2 max packet size */
#define I2C_MAX_WRITE_LENGTH     27

/* FPGA I2C addresses */
#define FPGA_I2C_SETTINGS        0x0C
#define FPGA_I2C_ROM             0x0D
#define FPGA_I2C_AWG             0x0E

/* Acquisition header */
#define HEADER_SIZE              64
#define HEADER_MAGIC_0           'L'
#define HEADER_MAGIC_1           'N'
#define HDR_REG_OFFSET           15    /* byte offset of register snapshot */
#define HDR_N_REGS               30

/* FPGA firmware file prefix — full name is "labnation-smartscope-<MODEL>.bin" */
#define SMARTSCOPE_FIRMWARE_PREFIX  "labnation-smartscope-"
#define SMARTSCOPE_FIRMWARE_SUFFIX  ".bin"
/* Fallback when serial is absent or model cannot be decoded */
#define SMARTSCOPE_FIRMWARE_FALLBACK "labnation-smartscope.bin"
/* Max firmware filename length: prefix + 3 model chars + suffix + NUL */
#define SMARTSCOPE_FIRMWARE_NAME_MAX 64

/* Flash programming constants */
#define FPGA_PACKET_SIZE         32
#define FPGA_PADDING_PACKETS     256   /* 2048/8 dummy packets */

/* Analog channels */
#define NUM_ANALOG_CHANNELS      2
/* Logic analyser channels */
#define NUM_LOGIC_CHANNELS       8

/* Sample/acquisition limits */
#define ACQUISITION_DEPTH_MAX    (4 * 1024 * 1024)
#define ACQUISITION_DEPTH_DEFAULT (512 * 1024)
#define VIEWPORT_SAMPLES         2048
#define OVERVIEW_SAMPLES         2048
#define OVERVIEW_DATA_BYTES      (OVERVIEW_SAMPLES * 2)

/* Valid gain dividers: 1, 6, 36 */
#define N_DIVIDERS               3
/* Valid gain multipliers: 1.1, 2, 3 */
#define N_MULTIPLIERS            3

/* EEPROM/Flash calibration layout (matches DeviceInterface Map struct) */
/* gainCalibration: 3 coeffs × 3 dividers × 3 multipliers × 2 channels = 54 floats */
#define N_CAL_COEFFICIENTS       3
#define N_CAL_ENTRIES            (N_CAL_COEFFICIENTS * N_DIVIDERS * N_MULTIPLIERS * NUM_ANALOG_CHANNELS)

/* ADC timing values to try during calibration */
static const uint8_t adc_timing_values[] = { 0, 1, 2, 3, 5, 6, 7 };
#define N_ADC_TIMING_VALUES      G_N_ELEMENTS(adc_timing_values)

/* Base input range ≈ ±0.65 V (1.3 V peak-to-peak) */
#define BASE_RANGE_V             1.3f

/* PIC command codes */
enum pic_cmd {
	PIC_VERSION           = 0x01,
	PIC_WRITE             = 0x02,
	PIC_READ              = 0x03,
	PIC_RESET             = 0x04,
	PIC_BOOTLOADER        = 0x05,
	EEPROM_READ           = 0x06,
	EEPROM_WRITE          = 0x07,
	FLASH_ROM_READ        = 0x08,
	FLASH_ROM_WRITE       = 0x09,
	I2C_WRITE             = 0x0A,
	I2C_READ              = 0x0B,
	PROGRAM_FPGA_START    = 0x0C,
	PROGRAM_FPGA_END      = 0x0D,
	I2C_WRITE_START       = 0x0E,
	I2C_WRITE_BULK        = 0x0F,
	I2C_WRITE_STOP        = 0x10,
};

/*
 * FPGA settings registers (I2C address 0x0C).
 * Translated from ScopeConstants_GEN.cs REG enum.
 */
enum fpga_reg {
	REG_STROBE_UPDATE           = 0,
	REG_SPI_ADDRESS             = 1,
	REG_SPI_WRITE_VALUE         = 2,
	REG_DIVIDER_MULTIPLIER      = 3,
	REG_CHA_YOFFSET_VOLTAGE     = 4,
	REG_CHB_YOFFSET_VOLTAGE     = 5,
	REG_TRIGGER_PWM             = 6,
	REG_TRIGGER_LEVEL           = 7,
	REG_TRIGGER_MODE            = 8,
	REG_TRIGGER_PW_MIN_B0       = 9,
	REG_TRIGGER_PW_MIN_B1       = 10,
	REG_TRIGGER_PW_MIN_B2       = 11,
	REG_TRIGGER_PW_MAX_B0       = 12,
	REG_TRIGGER_PW_MAX_B1       = 13,
	REG_TRIGGER_PW_MAX_B2       = 14,
	REG_INPUT_DECIMATION        = 15,
	REG_ACQUISITION_DEPTH       = 16,
	REG_TRIGGERHOLDOFF_B0       = 17,
	REG_TRIGGERHOLDOFF_B1       = 18,
	REG_TRIGGERHOLDOFF_B2       = 19,
	REG_TRIGGERHOLDOFF_B3       = 20,
	REG_VIEW_DECIMATION         = 21,
	REG_VIEW_OFFSET_B0          = 22,
	REG_VIEW_OFFSET_B1          = 23,
	REG_VIEW_OFFSET_B2          = 24,
	REG_VIEW_ACQUISITIONS       = 25,
	REG_VIEW_BURSTS             = 26,
	REG_VIEW_EXCESS_B0          = 27,
	REG_VIEW_EXCESS_B1          = 28,
	REG_DIGITAL_TRIGGER_RISING  = 29,
	REG_DIGITAL_TRIGGER_FALLING = 30,
	REG_DIGITAL_TRIGGER_HIGH    = 31,
	REG_DIGITAL_TRIGGER_LOW     = 32,
};

/*
 * FPGA ROM registers (I2C address 0x0D).
 */
enum fpga_rom {
	ROM_FW_GIT0          = 0,
	ROM_FW_GIT1          = 1,
	ROM_FW_GIT2          = 2,
	ROM_FW_GIT3          = 3,
	ROM_SPI_RECEIVED     = 4,
	ROM_STROBES          = 5,
};

/*
 * Strobe bits — written to REG_STROBE_UPDATE as (bit << 1) | value.
 * Translated from ScopeConstants_GEN.cs STR enum.
 */
enum strobe_bit {
	STR_GLOBAL_RESET        = 0,
	STR_INIT_SPI_TRANSFER   = 1,
	STR_GENERATOR_TO_AWG    = 2,
	STR_LA_ENABLE           = 3,
	STR_SCOPE_ENABLE        = 4,
	STR_SCOPE_UPDATE        = 5,
	STR_FORCE_TRIGGER       = 6,
	STR_VIEW_UPDATE         = 7,
	STR_VIEW_SEND_OVERVIEW  = 8,
	STR_VIEW_SEND_PARTIAL   = 9,
	STR_ACQ_START           = 10,
	STR_ACQ_STOP            = 11,
	STR_CHA_DCCOUPLING      = 12,
	STR_CHB_DCCOUPLING      = 13,
	STR_ENABLE_ADC          = 14,
	STR_ENABLE_NEG          = 15,
	STR_ENABLE_RAM          = 16,
	STR_DOUT_3V_5V          = 17,
	STR_EN_OPAMP_B          = 18,
	STR_GENERATOR_TO_DIGITAL= 19,
	STR_ROLL                = 20,
	STR_LA_CHANNEL          = 21,
};

/* MAX19506 ADC SPI registers */
enum max19506_reg {
	ADC_POWER_MANAGEMENT    = 0,
	ADC_OUTPUT_FORMAT       = 1,
	ADC_OUTPUT_PWR_MNGMNT   = 2,
	ADC_DATA_CLK_TIMING     = 3,
	ADC_CHA_TERMINATION     = 4,
	ADC_CHB_TERMINATION     = 5,
	ADC_FORMAT_PATTERN      = 6,
	ADC_COMMON_MODE         = 8,
	ADC_SOFT_RESET          = 10,
};

/* Header flags bitmask */
#define HDR_FLAG_ACQUIRING         0x01
#define HDR_FLAG_IS_OVERVIEW       0x02
#define HDR_FLAG_IS_LAST_ACQ       0x04
#define HDR_FLAG_ROLLING           0x08
#define HDR_FLAG_TIMED_OUT         0x10
#define HDR_FLAG_AWAITING_TRIGGER  0x20
#define HDR_FLAG_ARMED             0x40
#define HDR_FLAG_IS_FULL_ACQ       0x80

/* Trigger source options */
enum trig_source {
	TRIG_SRC_CH1 = 0,
	TRIG_SRC_CH2,
	TRIG_SRC_EXT,
};

/* Trigger slope options */
enum trig_slope {
	TRIG_SLOPE_RISING  = 0,
	TRIG_SLOPE_FALLING = 1,
	TRIG_SLOPE_EITHER  = 2,
};

/*
 * Acquisition / trigger modes (bits[7:6] of TRIGGER_MODE register).
 * AUTO   = FPGA self-triggers on timeout — continuous free-running.
 * NORMAL = arm, wait for hardware trigger, re-arm after each frame.
 * SINGLE = arm, wait for one trigger, stop.
 */
enum acq_mode {
	ACQ_MODE_AUTO   = 0,
	ACQ_MODE_NORMAL = 1,
	ACQ_MODE_SINGLE = 2,
};

/* Acquisition states (driver state machine) */
enum acq_state {
	ACQ_IDLE = 0,
	ACQ_RUNNING,
	ACQ_STOPPING,
};

/*
 * Per-device context.
 */
struct dev_context {
	/* Calibration coefficients [channel][divider_idx][multiplier_idx][coeff_idx] */
	float cal_coeff[NUM_ANALOG_CHANNELS][N_DIVIDERS][N_MULTIPLIERS][N_CAL_COEFFICIENTS];
	uint8_t adc_timing_value;

	/* Current settings */
	uint64_t samplerate;
	int div_idx[NUM_ANALOG_CHANNELS];   /* divider index 0..2 */
	int mul_idx[NUM_ANALOG_CHANNELS];   /* multiplier index 0..2 */
	uint8_t yoffset[NUM_ANALOG_CHANNELS]; /* Y-offset DAC byte */
	gboolean dc_coupling[NUM_ANALOG_CHANNELS];
	gboolean la_enabled;

	/* Trigger settings */
	enum trig_source trigger_source;   /* CH1 / CH2 / EXT */
	enum trig_slope  trigger_slope;    /* rising / falling / either */
	double           trigger_level_v;  /* volts (user-visible) */
	uint8_t          trigger_level;    /* ADC code written to REG_TRIGGER_LEVEL */
	enum acq_mode    trigger_acq_mode; /* auto / normal / single */

	/* Acquisition state */
	enum acq_state state;
	uint64_t limit_samples;
	uint64_t samples_sent;
	gboolean roll_mode;    /* TRUE = continuous roll; no sample limit applied */
	/*
	 * acquisition_id tracking.  The FPGA stamps each acquisition with an id
	 * (header byte 11).  At start we record the id of whatever stale packet
	 * is sitting in the pipe (acq_primed = FALSE) and discard every packet
	 * carrying that id, until a NEW id appears — that is the first genuinely
	 * fresh acquisition triggered by our ACQ_START.
	 */
	gboolean acq_primed;   /* TRUE once we have locked onto a fresh acqid */
	int      stale_acqid;  /* acqid to discard before priming (-1 = none) */
	int      cur_acqid;    /* acqid we are currently accepting */

	/* Probe attenuation factor per channel (1, 2, 5, 10, …) */
	uint64_t probe_factor[NUM_ANALOG_CHANNELS];

	/* Input decimation index (samplerate = 100e6 / 2^n) */
	uint8_t decimation;

	/*
	 * Full-acquisition reassembly state.
	 *
	 * The FPGA delivers the full capture buffer in chunks of up to
	 * FETCH_SIZE_MAX (4096 bytes = 2048 interleaved samples).
	 * We reassemble them into a contiguous buffer and send one
	 * SR_DF_ANALOG packet per channel when the LAST_ACQ flag arrives.
	 */
	uint8_t *acq_buf;            /* interleaved reassembly buffer */
	uint32_t acq_buf_samples;    /* capacity in samples */
	uint32_t acq_buf_write_pos;  /* next write position (samples) */
	uint32_t acq_buf_pre_trig;   /* pre-trigger sample count */
	gboolean acq_buf_active;     /* TRUE while reassembling */

	/*
	 * The FPGA's SINGLE-mode re-arm/retrigger cycle is racy: sometimes a
	 * LAST_ACQ-flagged viewport packet arrives before any full-acq
	 * chunks (leaving nothing to send), and the FPGA keeps re-arming
	 * (ARMED bit set) for another internal cycle regardless.  We retry
	 * (re-trigger) rather than stop on a data-less LAST_ACQ, up to this
	 * cap, to give a cycle carrying real full-acq chunks a chance to
	 * arrive before giving up.
	 */
	int acq_retry_count;

	/* FPGA register shadow */
	uint8_t regs[40];

	/* Firmware filename selected during scan() from device serial number */
	char firmware[SMARTSCOPE_FIRMWARE_NAME_MAX];
};

/* Function prototypes */
SR_PRIV int smartscope_write_cmd(const struct sr_dev_inst *sdi,
		const uint8_t *cmd, int len);
SR_PRIV int smartscope_read_response(const struct sr_dev_inst *sdi,
		uint8_t *resp, int len);
SR_PRIV int smartscope_send_simple_cmd(const struct sr_dev_inst *sdi,
		enum pic_cmd cmd);

SR_PRIV int smartscope_i2c_write(const struct sr_dev_inst *sdi,
		uint8_t i2c_addr, uint8_t reg_addr, const uint8_t *data, int len);
SR_PRIV int smartscope_i2c_read(const struct sr_dev_inst *sdi,
		uint8_t i2c_addr, uint8_t *data, int len);
SR_PRIV int smartscope_write_fpga_reg(const struct sr_dev_inst *sdi,
		uint8_t reg, uint8_t val);
SR_PRIV int smartscope_write_strobe(const struct sr_dev_inst *sdi,
		enum strobe_bit bit, gboolean val);
SR_PRIV int smartscope_write_adc_spi(const struct sr_dev_inst *sdi,
		enum max19506_reg reg, uint8_t val);

SR_PRIV int smartscope_flash_rom_read(const struct sr_dev_inst *sdi,
		uint16_t address, uint8_t *data, int len);

SR_PRIV void smartscope_firmware_name_for_serial(const char *serial,
		char *name, size_t name_max);
SR_PRIV int smartscope_flash_fpga(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_flush_ep1(const struct sr_dev_inst *sdi);
SR_PRIV int smartscope_read_calibration(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_init_hardware(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_commit_settings(const struct sr_dev_inst *sdi);
SR_PRIV int smartscope_calibrate_adc(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_configure_adc(const struct sr_dev_inst *sdi,
		uint8_t timing_val);

SR_PRIV int smartscope_set_samplerate(struct sr_dev_inst *sdi, uint64_t rate);
SR_PRIV int smartscope_set_vdiv(struct sr_dev_inst *sdi, int ch, int div_idx, int mul_idx);
SR_PRIV int smartscope_set_coupling(struct sr_dev_inst *sdi, int ch, gboolean dc);
SR_PRIV int smartscope_set_trigger(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_apply_trigger(struct sr_dev_inst *sdi);

SR_PRIV int smartscope_acq_start(struct sr_dev_inst *sdi);
SR_PRIV int smartscope_acq_stop(const struct sr_dev_inst *sdi);
SR_PRIV int smartscope_receive_data(int fd, int revents, void *cb_data);

#endif /* LIBSIGROK_HARDWARE_LABNATION_SMARTSCOPE_PROTOCOL_H */

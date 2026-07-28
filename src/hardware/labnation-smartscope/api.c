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
#include "protocol.h"

/* GLib event loop polling interval (ms) */
#define TICK_MS  50

/*
 * Supported sample rates: 100 Msps / 2^n, n = 0..9
 */
static const uint64_t samplerates[] = {
	SR_MHZ(100),
	SR_MHZ(50),
	SR_MHZ(25),
	SR_MHZ(12) + SR_MHZ(1) / 2, /* 12.5 MHz */
	SR_MHZ(6) + SR_KHZ(250),    /* 6.25 MHz */
	SR_MHZ(3) + SR_KHZ(125),    /* 3.125 MHz */
	SR_MHZ(1) + SR_KHZ(562) + 500, /* 1.5625 MHz */
	SR_KHZ(781) + 250,          /* 781.25 kHz */
	SR_KHZ(390) + 625,          /* 390.625 kHz */
	195313,                      /* 195.3125 kHz (100 MHz / 2^9, rounded) */
};

/*
 * V/div table (widest range first).
 *
 * V/div = BASE_RANGE_V × div / (mul × 10) where 10 = vertical divisions.
 * BASE_RANGE_V = 1.3 V (ADC p-p input range).
 * dividers = {1, 6, 36}; multipliers = {1.1, 2, 3}.
 */
static const uint64_t vdivs[][2] = {
	/* { numerator (mV), denominator (1000 = milli) } */
	{ 4250, 1000 }, /* 4.25 V — div=36, mul=1.1  (widest) */
	{ 2340, 1000 }, /* 2.34 V — div=36, mul=2    */
	{ 1560, 1000 }, /* 1.56 V — div=36, mul=3    */
	{  709, 1000 }, /* 709 mV — div=6,  mul=1.1  */
	{  390, 1000 }, /* 390 mV — div=6,  mul=2    */
	{  260, 1000 }, /* 260 mV — div=6,  mul=3    */
	{  118, 1000 }, /* 118 mV — div=1,  mul=1.1  */
	{   65, 1000 }, /*  65 mV — div=1,  mul=2    */
	{   43, 1000 }, /*  43 mV — div=1,  mul=3    (narrowest) */
};

/*
 * Map from vdivs index to (div_idx, mul_idx).
 * div_idx: 0=÷1, 1=÷6, 2=÷36
 * mul_idx: 0=×1.1, 1=×2, 2=×3
 */
static const int vdiv_to_divmul[][2] = {
	{ 2, 0 }, /* div=36, mul=1.1 — widest */
	{ 2, 1 }, /* div=36, mul=2   */
	{ 2, 2 }, /* div=36, mul=3   */
	{ 1, 0 }, /* div=6,  mul=1.1 */
	{ 1, 1 }, /* div=6,  mul=2   */
	{ 1, 2 }, /* div=6,  mul=3   */
	{ 0, 0 }, /* div=1,  mul=1.1 */
	{ 0, 1 }, /* div=1,  mul=2   */
	{ 0, 2 }, /* div=1,  mul=3   — narrowest */
};
#define N_VDIVS G_N_ELEMENTS(vdivs)

static const char *coupling_opts[] = { "AC", "DC" };

static const uint64_t probe_factors[] = {
	1, 2, 5, 10, 20, 50, 100, 200, 500, 1000,
};

/* Trigger source strings; order matches enum trig_source */
static const char *trigger_sources[] = { "CH1", "CH2", "EXT" };

/* Trigger slope strings; order matches enum trig_slope */
static const char *trigger_slopes[] = { "r", "f", "e" };


static const uint32_t scanopts[] = {
	SR_CONF_CONN,
};

static const uint32_t drvopts[] = {
	SR_CONF_OSCILLOSCOPE,
	SR_CONF_LOGIC_ANALYZER,
};

static const uint32_t devopts[] = {
	SR_CONF_CONTINUOUS,
	SR_CONF_CONN           | SR_CONF_GET,
	SR_CONF_LIMIT_SAMPLES  | SR_CONF_GET | SR_CONF_SET,
	SR_CONF_SAMPLERATE     | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SOURCE | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_SLOPE  | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_TRIGGER_LEVEL  | SR_CONF_GET | SR_CONF_SET,
};

static const uint32_t devopts_cg[] = {
	SR_CONF_VDIV         | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_COUPLING     | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
	SR_CONF_PROBE_FACTOR | SR_CONF_GET | SR_CONF_SET | SR_CONF_LIST,
};

static const char *analog_channel_names[] = { "CH1", "CH2" };

/* --------------------------------------------------------------------------
 * Helper: find the closest V/div index for a given (div_idx, mul_idx) pair.
 * -------------------------------------------------------------------------- */
static int divmul_to_vdiv_idx(int di, int mi)
{
	for (unsigned i = 0; i < N_VDIVS; i++) {
		if (vdiv_to_divmul[i][0] == di && vdiv_to_divmul[i][1] == mi)
			return (int)i;
	}
	return 0; /* default: widest V/div */
}

/* --------------------------------------------------------------------------
 * Device instance construction
 * -------------------------------------------------------------------------- */

static struct sr_dev_inst *smartscope_dev_new(void)
{
	struct sr_dev_inst *sdi;
	struct sr_channel *ch;
	struct sr_channel_group *cg;
	struct dev_context *devc;

	sdi = g_malloc0(sizeof(struct sr_dev_inst));
	sdi->status = SR_ST_INACTIVE;
	sdi->vendor = g_strdup("LabNation");
	sdi->model  = g_strdup("SmartScope");

	/* Two analog channels, each in its own channel group */
	for (int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
		ch = sr_channel_new(sdi, i, SR_CHANNEL_ANALOG, TRUE,
				analog_channel_names[i]);
		cg = sr_channel_group_new(sdi, analog_channel_names[i], NULL);
		cg->channels = g_slist_append(cg->channels, ch);
	}

	/* Eight logic channels (D0..D7), no separate channel group for now */
	for (int i = 0; i < NUM_LOGIC_CHANNELS; i++) {
		char name[8];
		snprintf(name, sizeof(name), "D%d", i);
		sr_channel_new(sdi, NUM_ANALOG_CHANNELS + i,
				SR_CHANNEL_LOGIC, FALSE, name);
	}

	devc = g_malloc0(sizeof(struct dev_context));
	devc->samplerate       = SR_MHZ(100);
	devc->decimation       = 0;
	devc->limit_samples    = 0;
	devc->state            = ACQ_IDLE;

	/* Trigger defaults: auto mode, CH1, rising edge, 0 V level */
	devc->trigger_source   = TRIG_SRC_CH1;
	devc->trigger_slope    = TRIG_SLOPE_RISING;
	devc->trigger_level_v  = 0.0;
	devc->trigger_level    = 127; /* midscale ADC code */
	devc->trigger_acq_mode = ACQ_MODE_AUTO;

	for (int i = 0; i < NUM_ANALOG_CHANNELS; i++) {
		devc->div_idx[i]     = 0;
		devc->mul_idx[i]     = 0;
		devc->dc_coupling[i] = TRUE;
		devc->yoffset[i]     = 127;
		devc->probe_factor[i] = 1;
	}
	devc->adc_timing_value = 24;
	devc->la_enabled = FALSE;

	sdi->priv = devc;

	return sdi;
}

static void clear_helper(struct dev_context *devc)
{
	(void)devc;
}

static int dev_clear(const struct sr_dev_driver *di)
{
	return std_dev_clear_with_callback(di,
			(std_dev_clear_callback)clear_helper);
}

/* --------------------------------------------------------------------------
 * scan()
 * -------------------------------------------------------------------------- */

static GSList *scan(struct sr_dev_driver *di, GSList *options)
{
	struct drv_context *drvc = di->context;
	struct sr_dev_inst *sdi;
	struct dev_context *devc;
	struct sr_usb_dev_inst *usb;
	struct sr_config *src;
	GSList *l, *devices, *conn_devices;
	struct libusb_device_descriptor des;
	struct libusb_device_handle *hdl;
	libusb_device **devlist;
	const char *conn = NULL;
	char connection_id[64];
	char serial_num[64];
	int ret;

	devices = NULL;
	conn_devices = NULL;

	for (l = options; l; l = l->next) {
		src = l->data;
		if (src->key == SR_CONF_CONN) {
			conn = g_variant_get_string(src->data, NULL);
			break;
		}
	}

	if (conn)
		conn_devices = sr_usb_find(drvc->sr_ctx->libusb_ctx, conn);

	libusb_get_device_list(drvc->sr_ctx->libusb_ctx, &devlist);
	for (int i = 0; devlist[i]; i++) {
		if (conn) {
			gboolean match = FALSE;
			for (l = conn_devices; l; l = l->next) {
				usb = l->data;
				if (usb->bus == libusb_get_bus_number(devlist[i]) &&
				    usb->address == libusb_get_device_address(devlist[i])) {
					match = TRUE;
					break;
				}
			}
			if (!match)
				continue;
		}

		libusb_get_device_descriptor(devlist[i], &des);

		if (des.idVendor != SMARTSCOPE_VID)
			continue;
		if (des.idProduct != SMARTSCOPE_PID_1 &&
		    des.idProduct != SMARTSCOPE_PID_2)
			continue;

		if (usb_get_port_path(devlist[i], connection_id,
					sizeof(connection_id)) < 0)
			continue;

		/*
		 * Open the device briefly to read the serial number string.
		 * We need it to select the correct model-specific FPGA bitstream.
		 */
		serial_num[0] = '\0';
		if ((ret = libusb_open(devlist[i], &hdl)) < 0) {
			sr_warn("Failed to open %s to read serial: %s.",
				connection_id, libusb_error_name(ret));
		} else {
			if (des.iSerialNumber == 0) {
				sr_warn("Device at %s has no serial number descriptor.",
					connection_id);
			} else if ((ret = libusb_get_string_descriptor_ascii(hdl,
					des.iSerialNumber,
					(unsigned char *)serial_num,
					sizeof(serial_num))) < 0) {
				sr_warn("Failed to read serial number from %s: %s.",
					connection_id, libusb_error_name(ret));
				serial_num[0] = '\0';
			} else {
				sr_dbg("SmartScope at %s serial: '%s'.",
					connection_id, serial_num);
			}
			libusb_close(hdl);
		}

		sr_dbg("Found LabNation SmartScope at %s.", connection_id);

		sdi = smartscope_dev_new();
		sdi->connection_id = g_strdup(connection_id);
		sdi->serial_num = g_strdup(serial_num);
		sdi->inst_type = SR_INST_USB;
		sdi->conn = sr_usb_dev_inst_new(
				libusb_get_bus_number(devlist[i]),
				libusb_get_device_address(devlist[i]),
				NULL);

		/* Select the model-specific FPGA firmware from the serial number */
		devc = sdi->priv;
		smartscope_firmware_name_for_serial(
			serial_num[0] ? serial_num : NULL,
			devc->firmware, sizeof(devc->firmware));

		devices = g_slist_append(devices, sdi);
	}

	libusb_free_device_list(devlist, 1);
	g_slist_free_full(conn_devices, (GDestroyNotify)sr_usb_dev_inst_free);

	return std_scan_complete(di, devices);
}

/* --------------------------------------------------------------------------
 * dev_open()
 * -------------------------------------------------------------------------- */

static int dev_open(struct sr_dev_inst *sdi)
{
	struct drv_context *drvc = sdi->driver->context;
	struct sr_usb_dev_inst *usb = sdi->conn;
	struct libusb_device_descriptor des;
	libusb_device **devlist;
	char connection_id[64];
	int ret = SR_ERR;

	libusb_get_device_list(drvc->sr_ctx->libusb_ctx, &devlist);
	for (int i = 0; devlist[i]; i++) {
		libusb_get_device_descriptor(devlist[i], &des);

		if (des.idVendor != SMARTSCOPE_VID)
			continue;
		if (des.idProduct != SMARTSCOPE_PID_1 &&
		    des.idProduct != SMARTSCOPE_PID_2)
			continue;

		if (usb_get_port_path(devlist[i], connection_id,
					sizeof(connection_id)) < 0)
			continue;

		if (strcmp(sdi->connection_id, connection_id))
			continue;

		if (libusb_open(devlist[i], &usb->devhdl) < 0) {
			sr_err("Failed to open USB device.");
			break;
		}

		if (libusb_set_configuration(usb->devhdl, USB_CONFIGURATION) < 0) {
			sr_err("Failed to set USB configuration.");
			libusb_close(usb->devhdl);
			usb->devhdl = NULL;
			break;
		}

		ret = libusb_claim_interface(usb->devhdl, USB_INTERFACE);
		if (ret < 0) {
			sr_err("Failed to claim USB interface: %s.",
				libusb_error_name(ret));
			libusb_close(usb->devhdl);
			usb->devhdl = NULL;
			ret = SR_ERR;
			break;
		}

		sdi->status = SR_ST_ACTIVE;
		ret = SR_OK;
		break;
	}
	libusb_free_device_list(devlist, 1);

	if (ret != SR_OK)
		return ret;

	/* Run full hardware initialization */
	ret = smartscope_init_hardware(sdi);
	if (ret != SR_OK) {
		sr_err("Hardware initialization failed.");
		libusb_release_interface(usb->devhdl, USB_INTERFACE);
		libusb_close(usb->devhdl);
		usb->devhdl = NULL;
		sdi->status = SR_ST_INACTIVE;
		return ret;
	}

	sr_info("LabNation SmartScope opened and initialized.");
	return SR_OK;
}

/* --------------------------------------------------------------------------
 * dev_close()
 * -------------------------------------------------------------------------- */

static int dev_close(struct sr_dev_inst *sdi)
{
	struct sr_usb_dev_inst *usb = sdi->conn;
	struct dev_context *devc = sdi->priv;

	if (!usb->devhdl)
		return SR_OK;

	sr_info("Closing SmartScope on %d.%d.", usb->bus, usb->address);

	/* Free any in-progress reassembly buffer */
	if (devc && devc->acq_buf) {
		g_free(devc->acq_buf);
		devc->acq_buf = NULL;
		devc->acq_buf_active = FALSE;
	}

	smartscope_flush_ep1(sdi);
	libusb_release_interface(usb->devhdl, USB_INTERFACE);
	libusb_close(usb->devhdl);
	usb->devhdl = NULL;
	sdi->status = SR_ST_INACTIVE;

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * config_get()
 * -------------------------------------------------------------------------- */

static int config_get(uint32_t key, GVariant **data,
		const struct sr_dev_inst *sdi,
		const struct sr_channel_group *cg)
{
	struct dev_context *devc;
	struct sr_usb_dev_inst *usb;

	if (!sdi)
		return SR_ERR_ARG;

	devc = sdi->priv;

	if (!cg) {
		switch (key) {
		case SR_CONF_CONN:
			usb = sdi->conn;
			*data = g_variant_new_printf("%d.%d",
					usb->bus, usb->address);
			break;
		case SR_CONF_SAMPLERATE:
			*data = g_variant_new_uint64(devc->samplerate);
			break;
		case SR_CONF_LIMIT_SAMPLES:
			*data = g_variant_new_uint64(devc->limit_samples);
			break;
		case SR_CONF_TRIGGER_SOURCE:
			*data = g_variant_new_string(
				trigger_sources[devc->trigger_source]);
			break;
		case SR_CONF_TRIGGER_SLOPE:
			*data = g_variant_new_string(
				trigger_slopes[devc->trigger_slope]);
			break;
		case SR_CONF_TRIGGER_LEVEL:
			*data = g_variant_new_double(devc->trigger_level_v);
			break;
		default:
			return SR_ERR_NA;
		}
	} else {
		/* Channel-group-level options */
		int ch_idx;
		if (sdi->channel_groups->data == cg)
			ch_idx = 0;
		else if (sdi->channel_groups->next &&
		         sdi->channel_groups->next->data == cg)
			ch_idx = 1;
		else
			return SR_ERR_ARG;

		switch (key) {
		case SR_CONF_VDIV: {
			int vi = divmul_to_vdiv_idx(devc->div_idx[ch_idx],
					devc->mul_idx[ch_idx]);
			*data = g_variant_new("(tt)",
					vdivs[vi][0], vdivs[vi][1]);
			break;
		}
		case SR_CONF_COUPLING:
			*data = g_variant_new_string(
					devc->dc_coupling[ch_idx] ? "DC" : "AC");
			break;
		case SR_CONF_PROBE_FACTOR:
			*data = g_variant_new_uint64(devc->probe_factor[ch_idx]);
			break;
		default:
			return SR_ERR_NA;
		}
	}

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * config_set()
 * -------------------------------------------------------------------------- */

static int config_set(uint32_t key, GVariant *data,
		const struct sr_dev_inst *sdi,
		const struct sr_channel_group *cg)
{
	struct dev_context *devc = sdi->priv;

	/*
	 * Device-level options: handle regardless of channel group.
	 * sigrok-cli passes --config key=value with the active --channel-group
	 * context, so these must not be gated behind the !cg check.
	 */
	switch (key) {
	case SR_CONF_SAMPLERATE:
		return smartscope_set_samplerate(
				(struct sr_dev_inst *)sdi,
				g_variant_get_uint64(data));
	case SR_CONF_LIMIT_SAMPLES:
		devc->limit_samples = g_variant_get_uint64(data);
		return SR_OK;
	case SR_CONF_TRIGGER_SOURCE: {
		int idx = std_str_idx(data, ARRAY_AND_SIZE(trigger_sources));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->trigger_source = (enum trig_source)idx;
		return smartscope_apply_trigger((struct sr_dev_inst *)sdi);
	}
	case SR_CONF_TRIGGER_SLOPE: {
		int idx = std_str_idx(data, ARRAY_AND_SIZE(trigger_slopes));
		if (idx < 0)
			return SR_ERR_ARG;
		devc->trigger_slope = (enum trig_slope)idx;
		return smartscope_apply_trigger((struct sr_dev_inst *)sdi);
	}
	case SR_CONF_TRIGGER_LEVEL: {
		double v = g_variant_get_double(data);
		devc->trigger_level_v = v;
		return smartscope_apply_trigger((struct sr_dev_inst *)sdi);
	}
	default:
		break;
	}

	/* Channel-group-level options */
	if (cg) {
		int ch_idx;
		if (sdi->channel_groups->data == cg)
			ch_idx = 0;
		else if (sdi->channel_groups->next &&
		         sdi->channel_groups->next->data == cg)
			ch_idx = 1;
		else
			return SR_ERR_ARG;

		switch (key) {
		case SR_CONF_VDIV: {
			int idx = std_u64_tuple_idx(data, vdivs, N_VDIVS);
			if (idx < 0)
				return SR_ERR_ARG;
			return smartscope_set_vdiv(
					(struct sr_dev_inst *)sdi,
					ch_idx,
					vdiv_to_divmul[idx][0],
					vdiv_to_divmul[idx][1]);
		}
		case SR_CONF_COUPLING: {
			int idx = std_str_idx(data,
					coupling_opts,
					G_N_ELEMENTS(coupling_opts));
			if (idx < 0)
				return SR_ERR_ARG;
			/* idx 0 = AC, idx 1 = DC */
			return smartscope_set_coupling(
					(struct sr_dev_inst *)sdi,
					ch_idx,
					idx == 1 ? TRUE : FALSE);
		}
		case SR_CONF_PROBE_FACTOR: {
			int idx = std_u64_idx(data, ARRAY_AND_SIZE(probe_factors));
			if (idx < 0)
				return SR_ERR_ARG;
			devc->probe_factor[ch_idx] = probe_factors[idx];
			return SR_OK;
		}
		default:
			return SR_ERR_NA;
		}
	} else {
		return SR_ERR_NA;
	}

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * config_list()
 * -------------------------------------------------------------------------- */

static int config_list(uint32_t key, GVariant **data,
		const struct sr_dev_inst *sdi,
		const struct sr_channel_group *cg)
{
	if (!cg) {
		switch (key) {
		case SR_CONF_SCAN_OPTIONS:
		case SR_CONF_DEVICE_OPTIONS:
			return STD_CONFIG_LIST(key, data, sdi, cg,
					scanopts, drvopts, devopts);
		case SR_CONF_SAMPLERATE:
			*data = std_gvar_samplerates(ARRAY_AND_SIZE(samplerates));
			break;
		case SR_CONF_TRIGGER_SOURCE:
			*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_sources));
			break;
		case SR_CONF_TRIGGER_SLOPE:
			*data = g_variant_new_strv(ARRAY_AND_SIZE(trigger_slopes));
			break;
		default:
			return SR_ERR_NA;
		}
	} else {
		switch (key) {
		case SR_CONF_DEVICE_OPTIONS: {
			/*
			 * Return both device-level and channel-group options
			 * so that check_key() can validate device-level keys
			 * (like samplerate) even when sigrok-cli passes a
			 * --channel-group context for all --config options.
			 */
			uint32_t merged[ARRAY_SIZE(devopts) +
					ARRAY_SIZE(devopts_cg)];
			unsigned int n = 0;
			for (unsigned int i = 0; i < ARRAY_SIZE(devopts); i++)
				merged[n++] = devopts[i];
			for (unsigned int i = 0; i < ARRAY_SIZE(devopts_cg); i++)
				merged[n++] = devopts_cg[i];
			*data = std_gvar_array_u32(merged, n);
			break;
		}
		case SR_CONF_VDIV:
			*data = std_gvar_tuple_array(vdivs, N_VDIVS);
			break;
		case SR_CONF_COUPLING:
			*data = g_variant_new_strv(coupling_opts,
					G_N_ELEMENTS(coupling_opts));
			break;
		case SR_CONF_PROBE_FACTOR:
			*data = std_gvar_array_u64(ARRAY_AND_SIZE(probe_factors));
			break;
		default:
			return SR_ERR_NA;
		}
	}

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * dev_acquisition_start()
 * -------------------------------------------------------------------------- */

static int dev_acquisition_start(const struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;
	struct sr_dev_driver *di = sdi->driver;
	struct drv_context *drvc = di->context;
	int ret;

	devc->samples_sent = 0;
	devc->state = ACQ_RUNNING;

	/* Fresh-acquisition tracking: we have not yet locked onto a real acqid */
	devc->acq_primed = FALSE;
	devc->stale_acqid = -1;
	devc->cur_acqid = -1;

	/* Reset reassembly state */
	devc->acq_buf = NULL;
	devc->acq_buf_samples = 0;
	devc->acq_buf_write_pos = 0;
	devc->acq_buf_pre_trig = 0;
	devc->acq_buf_active = FALSE;
	devc->acq_retry_count = 0;

	/*
	 * Roll (continuous) mode: engage when no sample limit is set.
	 * The FPGA STR_ROLL strobe enables the hardware scroll buffer;
	 * we also force ACQ_MODE_AUTO so the device never stalls waiting
	 * for a trigger.
	 */
	devc->roll_mode = (devc->limit_samples == 0);
	ret = smartscope_write_strobe((struct sr_dev_inst *)sdi,
	                              STR_ROLL, devc->roll_mode);
	if (ret != SR_OK)
		return ret;
	if (devc->roll_mode) {
		devc->trigger_acq_mode = ACQ_MODE_AUTO;
	} else {
		/*
		 * Bounded capture (--samples N): use SINGLE mode instead of
		 * AUTO.  AUTO is a perpetual live-refresh mode and does not
		 * appear to ever signal HDR_FLAG_IS_LAST_ACQ (it just keeps
		 * re-triggering forever) — full-acquisition reassembly relies
		 * on LAST_ACQ to know the capture is complete, so AUTO mode
		 * combined with full-acq delivery hangs indefinitely.  SINGLE
		 * mode captures exactly one bounded acquisition and properly
		 * signals completion (mirrors the proven-working sequence in
		 * smartscope_calibrate_adc(), which also uses SINGLE mode).
		 * We still force-trigger proactively (see below and
		 * smartscope_acq_start()) so the capture fires immediately
		 * without requiring a real hardware trigger edge, preserving
		 * the "just give me N samples now" behaviour sigrok expects.
		 */
		devc->trigger_acq_mode = ACQ_MODE_SINGLE;
	}

	/*
	 * Check whether any logic channels are enabled by the user.
	 * If so, activate LA mode on the hardware (sacrifices one analog ch).
	 */
	devc->la_enabled = FALSE;
	for (const GSList *l = sdi->channels; l; l = l->next) {
		const struct sr_channel *ch = l->data;
		if (ch->type == SR_CHANNEL_LOGIC && ch->enabled) {
			devc->la_enabled = TRUE;
			break;
		}
	}
	ret = smartscope_write_strobe((struct sr_dev_inst *)sdi,
	                              STR_LA_ENABLE, devc->la_enabled);
	if (ret != SR_OK)
		return ret;

	/*
	 * Re-assert the analog front-end enables.  The init-time ADC calibration
	 * issues ACQ_STOP and several commits; make sure the essential enables are
	 * still on before we start a real acquisition (mirrors reference
	 * EnableEssentials(true) at the top of Configure()).
	 */
	smartscope_write_strobe((struct sr_dev_inst *)sdi, STR_ENABLE_ADC, TRUE);
	smartscope_write_strobe((struct sr_dev_inst *)sdi, STR_ENABLE_RAM, TRUE);
	smartscope_write_strobe((struct sr_dev_inst *)sdi, STR_ENABLE_NEG, TRUE);
	smartscope_write_strobe((struct sr_dev_inst *)sdi, STR_SCOPE_ENABLE, TRUE);

	/* Write all trigger and acquisition-mode settings to hardware */
	ret = smartscope_apply_trigger((struct sr_dev_inst *)sdi);
	if (ret != SR_OK)
		return ret;

	/*
	 * Configure the FPGA acquisition depth to match limit_samples.
	 * ACQUISITION_DEPTH is a power-of-2 index: 2048 << reg_value.
	 * If limit_samples == 0 (roll mode), keep the default (8 = 512K).
	 */
	if (devc->limit_samples > 0) {
		/* Ceiling division: depth (in units of 2048 samples) must be
		 * at least enough to hold limit_samples. */
		uint32_t depth = (uint32_t)((devc->limit_samples + 2047) / 2048);
		if (depth < 1)
			depth = 1;
		uint8_t depth_reg = 0;
		while (depth > 1 && depth_reg < 11) {
			depth = (depth + 1) >> 1;
			depth_reg++;
		}
		smartscope_write_fpga_reg(sdi, REG_ACQUISITION_DEPTH, depth_reg);
		sr_dbg("acq depth reg %u -> %u samples (requested %" PRIu64 ")",
		       depth_reg, 2048U << depth_reg, devc->limit_samples);

		/*
		 * VIEW_DECIMATION=0 (undecimated), matching the proven-working
		 * value used by smartscope_calibrate_adc().  Earlier we set
		 * this to depth_reg to make the viewport "cover the whole
		 * acquisition", but that appears to make the FPGA treat the
		 * (decimated) viewport as a complete representation of the
		 * capture and mark LAST_ACQ on it directly — skipping
		 * full-acquisition chunk delivery entirely and giving us
		 * decimated (not raw) data.  With VIEW_DECIMATION=0 the
		 * viewport only shows the first 2048 raw samples, leaving the
		 * rest of the buffer to (hopefully) be delivered via separate
		 * full-acq chunks before LAST_ACQ is signalled.
		 */
		ret = smartscope_write_fpga_reg(sdi, REG_VIEW_DECIMATION, 0);
		if (ret != SR_OK)
			return ret;
		sr_dbg("view decimation reg -> 0 (undecimated, matches calibration)");

		/*
		 * TRIGGERHOLDOFF is left at 0 from smartscope_calibrate_adc()
		 * and smartscope_apply_trigger() never rewrites it.  With
		 * holdoff=0, receive_data()'s pre-trigger math computes
		 * pre_trig = total_acq - holdoff = total_acq, i.e. the ENTIRE
		 * capture would be classified as pre-trigger fill and
		 * discarded, leaving zero post-trigger samples to send.
		 * Set holdoff to the full acquisition depth so effectively
		 * none of it is treated as pre-trigger (trigger positioned at
		 * the very start of the buffer, capturing forward from it —
		 * matches the "just give me N samples now" semantics).
		 */
		uint32_t total_acq_samples = 2048U << depth_reg;
		uint8_t hb0 = (uint8_t)(total_acq_samples & 0xFF);
		uint8_t hb1 = (uint8_t)((total_acq_samples >> 8) & 0xFF);
		uint8_t hb2 = (uint8_t)((total_acq_samples >> 16) & 0xFF);
		uint8_t hb3 = (uint8_t)((total_acq_samples >> 24) & 0xFF);
		smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B0, hb0);
		smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B1, hb1);
		smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B2, hb2);
		smartscope_write_fpga_reg(sdi, REG_TRIGGERHOLDOFF_B3, hb3);
		sr_dbg("trigger holdoff -> %u samples (matched to acq depth)",
		       total_acq_samples);
	}

	/*
	 * VIEW_SEND_PARTIAL controls whether the FPGA delivers full-
	 * acquisition chunks (FALSE) or just streams viewport frames
	 * forever (TRUE):
	 *
	 * Roll/continuous mode (limit_samples == 0) — TRUE.  This is a
	 *   perpetual live-refresh mode; it never signals HDR_FLAG_IS_LAST_ACQ,
	 *   so full-acquisition reassembly (which waits for that flag) would
	 *   hang forever.  Restore the original, proven viewport-streaming
	 *   behaviour: continuous 2048-sample viewport frames, sent directly
	 *   as SR_DF_ANALOG in the receive loop below.
	 * Bounded capture (limit_samples > 0) — FALSE.  SINGLE mode captures
	 *   one bounded acquisition; the FPGA sends overview + full-acq
	 *   chunks + a trailing viewport, and receive_data() reassembles the
	 *   full-acq chunks into one contiguous raw buffer.
	 *
	 * VIEW_SEND_PARTIAL is an acquisition strobe, so committing it
	 * toggles SCOPE_UPDATE and starts a fresh acquisition run.
	 */
	ret = smartscope_write_strobe((struct sr_dev_inst *)sdi,
	                              STR_VIEW_SEND_PARTIAL, devc->roll_mode);
	if (ret != SR_OK)
		return ret;

	ret = smartscope_commit_settings(sdi);
	if (ret != SR_OK)
		return ret;

	/*
	 * Drain whatever stale packet(s) are sitting in the EP1 pipe from the
	 * init-time ADC calibration.  We cannot fully empty it while the FPGA is
	 * streaming, so receive_data additionally discards packets carrying the
	 * pre-existing acquisition_id (see acq_primed / stale_acqid handling).
	 */
	smartscope_flush_ep1(sdi);

	std_session_send_df_header(sdi);

	/* Register USB event source */
	usb_source_add(sdi->session, drvc->sr_ctx, TICK_MS,
			smartscope_receive_data, (void *)sdi);

	/* Start a fresh acquisition */
	ret = smartscope_acq_start((struct sr_dev_inst *)sdi);
	if (ret != SR_OK)
		return ret;

	/*
	 * In AUTO and SINGLE modes, proactively force a trigger right after
	 * ACQ_START.  With VIEW_SEND_PARTIAL=FALSE (full-acquisition
	 * delivery) the FPGA does not appear to emit ANY header
	 * spontaneously while merely armed/waiting — unlike viewport mode,
	 * which streams headers continuously.  Without this nudge,
	 * receive_data() would wait forever for a header that never arrives
	 * (mirrors the explicit ACQ_START + FORCE_TRIGGER pairing used by
	 * smartscope_calibrate_adc(), which also runs in SINGLE mode).
	 * NORMAL mode genuinely waits for a real hardware trigger edge, so
	 * it is excluded.
	 */
	if (devc->trigger_acq_mode != ACQ_MODE_NORMAL) {
		g_usleep(5 * 1000);
		smartscope_write_strobe((struct sr_dev_inst *)sdi,
				STR_FORCE_TRIGGER, TRUE);
	}

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * dev_acquisition_stop()
 * -------------------------------------------------------------------------- */

static int dev_acquisition_stop(struct sr_dev_inst *sdi)
{
	struct dev_context *devc = sdi->priv;

	devc->state = ACQ_STOPPING;

	/* Free any in-progress reassembly buffer */
	if (devc->acq_buf) {
		g_free(devc->acq_buf);
		devc->acq_buf = NULL;
		devc->acq_buf_active = FALSE;
	}

	return SR_OK;
}

/* --------------------------------------------------------------------------
 * Driver info table
 * -------------------------------------------------------------------------- */

static struct sr_dev_driver labnation_smartscope_driver_info = {
	.name            = "labnation-smartscope",
	.longname        = "LabNation SmartScope",
	.api_version     = 1,
	.init            = std_init,
	.cleanup         = std_cleanup,
	.scan            = scan,
	.dev_list        = std_dev_list,
	.dev_clear       = dev_clear,
	.config_get      = config_get,
	.config_set      = config_set,
	.config_list     = config_list,
	.dev_open        = dev_open,
	.dev_close       = dev_close,
	.dev_acquisition_start = dev_acquisition_start,
	.dev_acquisition_stop  = dev_acquisition_stop,
	.context         = NULL,
};
SR_REGISTER_DEV_DRIVER(labnation_smartscope_driver_info);

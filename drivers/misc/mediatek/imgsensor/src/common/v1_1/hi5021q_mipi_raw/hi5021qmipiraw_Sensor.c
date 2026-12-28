// SPDX-License-Identifier: GPL-2.0
/*
 * SK hynix Hi-5021Q (50 MP) image sensor for the TECNO POVA 5 (LH7n).
 *
 * Register settings and behaviour follow the driver of the phone's own
 * 5.10 kernel.
 */
#define PFX "hi5021q_camera_sensor"
#define pr_fmt(fmt) PFX "[%s] " fmt, __func__

#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>

#include "kd_camera_typedef.h"
#include "kd_imgsensor.h"
#include "kd_imgsensor_define.h"
#include "kd_imgsensor_errcode.h"

#include "hi5021qmipiraw_Sensor.h"
#include "hi5021qmipiraw_Setting.h"

#define HI5021Q_I2C_ID		0x40
#define HI5021Q_EEPROM_ID	0xa0
#define HI5021Q_BURST_SPEED	1000

#define HI5021Q_PCLK		124000000
#define HI5021Q_MARGIN		16
#define HI5021Q_MIN_SHUTTER	16
#define HI5021Q_MAX_FRAME	0xffffffff

/* Vendor command of the phone's camera HAL: frame rate limit in 1/10 fps */
#define HI5021Q_FEATURE_SET_FPS_LIMIT	4005

/* One I2C message must stay below the 1 KiB buffer */
#define HI5021Q_BURST_MAX	1020
/* Calibration goes out in blocks of a 2 byte address and 252 data bytes */
#define HI5021Q_CAL_BURST	254

#define HI5021Q_XGC_ADDR	0x0d61
#define HI5021Q_XGC_SUM		0x14e1
#define HI5021Q_XGC_SIZE	0x780
#define HI5021Q_QBGC_ADDR	0x14e3
#define HI5021Q_QBGC_SUM	0x19e3
#define HI5021Q_QBGC_SIZE	0x500
#define HI5021Q_PGC_ADDR	0x19e5
#define HI5021Q_PGC_SUM		0x2149
#define HI5021Q_PGC_SIZE	0x764

struct hi5021q_mode {
	const u16 *regs;
	u32 num_regs;		/* u16 values: address, data, ... */
	u32 linelength;
	u32 framelength;
	u16 width;
	u16 height;
	u16 max_framerate;	/* 1/10 fps */
	u32 mipi_pixel_rate;
	u16 max_gain;		/* 64 is 1x */
	bool pdaf;
};

#define HI5021Q_REGS(t)	.regs = (t), .num_regs = ARRAY_SIZE(t)

/* In the order of enum MSDK_SCENARIO_ID_ENUM */
static const struct hi5021q_mode hi5021q_modes[] = {
	[MSDK_SCENARIO_ID_CAMERA_PREVIEW] = {
		HI5021Q_REGS(hi5021q_preview_regs),
		.linelength = 864, .framelength = 4782,
		.width = 4096, .height = 3072, .max_framerate = 300,
		.mipi_pixel_rate = 588000000, .max_gain = 64 * BASEGAIN,
		.pdaf = true,
	},
	[MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG] = {
		HI5021Q_REGS(hi5021q_capture_regs),
		.linelength = 864, .framelength = 4782,
		.width = 4096, .height = 3072, .max_framerate = 300,
		.mipi_pixel_rate = 588000000, .max_gain = 64 * BASEGAIN,
		.pdaf = true,
	},
	[MSDK_SCENARIO_ID_VIDEO_PREVIEW] = {
		HI5021Q_REGS(hi5021q_video_regs),
		.linelength = 864, .framelength = 4782,
		.width = 4096, .height = 3072, .max_framerate = 300,
		.mipi_pixel_rate = 588000000, .max_gain = 64 * BASEGAIN,
		.pdaf = true,
	},
	[MSDK_SCENARIO_ID_HIGH_SPEED_VIDEO] = {
		HI5021Q_REGS(hi5021q_hs_video_regs),
		.linelength = 1031, .framelength = 1002,
		.width = 2040, .height = 1536, .max_framerate = 1200,
		.mipi_pixel_rate = 588000000, .max_gain = 64 * BASEGAIN,
	},
	[MSDK_SCENARIO_ID_SLIM_VIDEO] = {
		HI5021Q_REGS(hi5021q_slim_video_regs),
		.linelength = 636, .framelength = 812,
		.width = 1280, .height = 720, .max_framerate = 2400,
		.mipi_pixel_rate = 775200000, .max_gain = 64 * BASEGAIN,
	},
	[MSDK_SCENARIO_ID_CUSTOM1] = {
		HI5021Q_REGS(hi5021q_custom1_regs),
		.linelength = 864, .framelength = 4782,
		.width = 4096, .height = 3072, .max_framerate = 300,
		.mipi_pixel_rate = 588000000, .max_gain = 64 * BASEGAIN,
		.pdaf = true,
	},
	[MSDK_SCENARIO_ID_CUSTOM2] = {
		HI5021Q_REGS(hi5021q_custom2_regs),
		.linelength = 624, .framelength = 3311,
		.width = 3840, .height = 2160, .max_framerate = 600,
		.mipi_pixel_rate = 992000000, .max_gain = 32 * BASEGAIN,
	},
	[MSDK_SCENARIO_ID_CUSTOM3] = {
		HI5021Q_REGS(hi5021q_custom3_regs),
		.linelength = 907, .framelength = 13657,
		.width = 8192, .height = 6144, .max_framerate = 100,
		.mipi_pixel_rate = 588000000, .max_gain = 16 * BASEGAIN,
	},
};

static DEFINE_SPINLOCK(imgsensor_drv_lock);

static struct {
	const struct hi5021q_mode *mode;
	bool streaming_mode_set;
	u32 pclk;
	u32 line_length;
	u32 frame_length;
	u32 min_frame_length;
	u32 shutter;
	u16 max_fps;		/* last limit asked for, 1/10 fps */
	bool autoflicker_en;
	u8 scenario;
} hi5021q = {
	.mode = &hi5021q_modes[0],
	.shutter = 0x100,
};

static u8 hi5021q_xgc[HI5021Q_XGC_SIZE];
static u8 hi5021q_qbgc[HI5021Q_QBGC_SIZE];
static u8 hi5021q_pgc[HI5021Q_PGC_SIZE];

static const struct hi5021q_mode *hi5021q_get_mode(u64 scenario)
{
	if (scenario >= ARRAY_SIZE(hi5021q_modes))
		scenario = MSDK_SCENARIO_ID_CAMERA_PREVIEW;
	return &hi5021q_modes[scenario];
}

static u8 read_cmos_sensor_8(u16 addr)
{
	u8 cmd[2] = { addr >> 8, addr & 0xff };
	u8 val = 0;

	iReadRegI2C(cmd, sizeof(cmd), &val, 1, HI5021Q_I2C_ID);
	return val;
}

static void write_cmos_sensor(u16 addr, u16 para)
{
	u8 cmd[4] = { addr >> 8, addr & 0xff, para >> 8, para & 0xff };

	iWriteRegI2C(cmd, sizeof(cmd), HI5021Q_I2C_ID);
}

/* Write address/value pairs, joining runs of consecutive registers */
static void hi5021q_write_table(const u16 *para, u32 len)
{
	static u8 buf[HI5021Q_BURST_MAX];
	u32 i = 0, n;
	u16 next;

	while (i + 1 < len) {
		buf[0] = para[i] >> 8;
		buf[1] = para[i] & 0xff;
		n = 2;
		next = para[i];
		while (i + 1 < len && para[i] == next && n + 2 <= sizeof(buf)) {
			buf[n++] = para[i + 1] >> 8;
			buf[n++] = para[i + 1] & 0xff;
			next += 2;
			i += 2;
		}
		iBurstWriteReg_multi(buf, n, HI5021Q_I2C_ID, n,
				     HI5021Q_BURST_SPEED);
	}
}

/* Calibration blocks start at register 0; the last value goes out alone */
static void hi5021q_write_cal(const u8 *data, u32 size)
{
	static u8 buf[HI5021Q_CAL_BURST];
	u32 pos = 0, last = size - 2, n;

	while (pos < last) {
		n = min_t(u32, last - pos, sizeof(buf) - 2);
		buf[0] = pos >> 8;
		buf[1] = pos & 0xff;
		/* stored low byte first, sent high byte first */
		for (u32 i = 0; i < n; i += 2) {
			buf[2 + i] = data[pos + i + 1];
			buf[3 + i] = data[pos + i];
		}
		if (iBurstWriteReg_multi(buf, n + 2, HI5021Q_I2C_ID, n + 2,
					 HI5021Q_BURST_SPEED))
			return;
		pos += n;
	}
	write_cmos_sensor(last, data[last + 1] << 8 | data[last]);
}

/* The 5.10 driver reads the control register twice before changing it */
static void hi5021q_enable_cal(u8 clear)
{
	u8 hi, lo;

	read_cmos_sensor_8(0x0318);
	read_cmos_sensor_8(0x0319);
	hi = read_cmos_sensor_8(0x0318);
	lo = read_cmos_sensor_8(0x0319);
	write_cmos_sensor(0x0318, hi << 8 | (lo & ~clear));
}

static void hi5021q_apply_calibration(void)
{
	write_cmos_sensor(0x0b00, 0x0000);

	hi5021q_enable_cal(0x10);
	write_cmos_sensor(0xffff, 0x0640);
	hi5021q_write_cal(hi5021q_xgc, HI5021Q_XGC_SIZE / 2);
	write_cmos_sensor(0xffff, 0x0000);
	write_cmos_sensor(0xffff, 0x0740);
	hi5021q_write_cal(hi5021q_xgc + HI5021Q_XGC_SIZE / 2,
			  HI5021Q_XGC_SIZE / 2);
	write_cmos_sensor(0xffff, 0x0000);
	write_cmos_sensor(0x0b32, 0xaaaa);

	hi5021q_enable_cal(0x08);
	write_cmos_sensor(0xffff, 0x0a40);
	hi5021q_write_cal(hi5021q_qbgc, HI5021Q_QBGC_SIZE);
	write_cmos_sensor(0xffff, 0x0000);
	write_cmos_sensor(0x0b32, 0xaaaa);

	hi5021q_enable_cal(0x20);
	write_cmos_sensor(0xffff, 0x0b40);
	hi5021q_write_cal(hi5021q_pgc, HI5021Q_PGC_SIZE / 2);
	write_cmos_sensor(0xffff, 0x0000);
	write_cmos_sensor(0xffff, 0x0c40);
	hi5021q_write_cal(hi5021q_pgc + HI5021Q_PGC_SIZE / 2,
			  HI5021Q_PGC_SIZE / 2);
	write_cmos_sensor(0xffff, 0x0000);
}

static bool hi5021q_read_cal(const char *name, u16 addr, u16 sum_addr,
			     u8 *data, u32 size)
{
	u8 cmd[2], sum = 0, want = 0;
	u32 pos, n;

	for (pos = 0; pos < size; pos += n) {
		n = min_t(u32, size - pos, 255);
		cmd[0] = (addr + pos) >> 8;
		cmd[1] = (addr + pos) & 0xff;
		if (iReadRegI2C(cmd, sizeof(cmd), data + pos, n,
				HI5021Q_EEPROM_ID) < 0) {
			pr_err("%s: read failed\n", name);
			return false;
		}
	}
	cmd[0] = sum_addr >> 8;
	cmd[1] = sum_addr & 0xff;
	if (iReadRegI2C(cmd, sizeof(cmd), &want, 1, HI5021Q_EEPROM_ID) < 0) {
		pr_err("%s: checksum read failed\n", name);
		return false;
	}
	for (pos = 0; pos < size; pos++)
		sum += data[pos];
	if (sum != want)
		pr_err("%s: checksum 0x%02x, expected 0x%02x\n", name, sum, want);
	else
		pr_info("%s: checksum ok\n", name);
	return true;
}

static void set_dummy(void)
{
	write_cmos_sensor(0x0210, hi5021q.frame_length & 0xffff);
	write_cmos_sensor(0x0206, hi5021q.line_length & 0xffff);
}

static u32 hi5021q_fps_to_lines(u32 framerate, u32 line_length)
{
	if (!framerate || !line_length)
		return 0;
	return hi5021q.pclk / framerate * 10 / line_length;
}

static void set_max_framerate(u32 framerate, bool min_framelength_en)
{
	u32 lines = hi5021q_fps_to_lines(framerate, hi5021q.line_length);

	spin_lock(&imgsensor_drv_lock);
	hi5021q.frame_length = max(lines, hi5021q.min_frame_length);
	if (min_framelength_en)
		hi5021q.min_frame_length = hi5021q.frame_length;
	spin_unlock(&imgsensor_drv_lock);
	set_dummy();
}

/* Returns true when it moved the frame rate off the flicker frequency */
static bool hi5021q_avoid_flicker(void)
{
	u32 fps;

	if (hi5021q.autoflicker_en && hi5021q.line_length &&
	    hi5021q.frame_length) {
		fps = hi5021q.pclk / hi5021q.line_length * 10 /
			hi5021q.frame_length;
		if (fps >= 297 && fps <= 305) {
			set_max_framerate(296, false);
			return true;
		}
		if (fps >= 147 && fps <= 150) {
			set_max_framerate(146, false);
			return true;
		}
	}
	return false;
}

static u32 hi5021q_limit_shutter(u32 shutter)
{
	return clamp_t(u32, shutter, HI5021Q_MIN_SHUTTER,
		       HI5021Q_MAX_FRAME - HI5021Q_MARGIN);
}

static void set_shutter(u32 shutter)
{
	unsigned long flags;

	spin_lock_irqsave(&imgsensor_drv_lock, flags);
	hi5021q.shutter = shutter;
	if (shutter > hi5021q.min_frame_length - HI5021Q_MARGIN)
		hi5021q.frame_length = shutter + HI5021Q_MARGIN;
	else
		hi5021q.frame_length = hi5021q.min_frame_length;
	spin_unlock_irqrestore(&imgsensor_drv_lock, flags);

	shutter = hi5021q_limit_shutter(shutter);
	if (!hi5021q_avoid_flicker())
		write_cmos_sensor(0x0210, hi5021q.frame_length & 0xffff);
	write_cmos_sensor(0x0510, shutter & 0xffff);
	write_cmos_sensor(0x0512, shutter >> 16);
}

static void set_shutter_frame_length(u16 shutter, u16 frame_length)
{
	unsigned long flags;

	spin_lock_irqsave(&imgsensor_drv_lock, flags);
	hi5021q.shutter = shutter;
	if (frame_length > 1)
		hi5021q.frame_length = frame_length;
	if (shutter > hi5021q.frame_length - HI5021Q_MARGIN)
		hi5021q.frame_length = shutter + HI5021Q_MARGIN;
	spin_unlock_irqrestore(&imgsensor_drv_lock, flags);

	set_dummy();
	if (hi5021q.autoflicker_en)
		hi5021q_avoid_flicker();
	else
		write_cmos_sensor(0x0210, hi5021q.frame_length & 0xffff);
	write_cmos_sensor(0x0510, hi5021q_limit_shutter(shutter) & 0xffff);
}

static void set_gain(u16 gain)
{
	gain = clamp_t(u16, gain, BASEGAIN, hi5021q.mode->max_gain);
	write_cmos_sensor(0x050a, gain / 4 - 16);
}

static void set_video_mode(u16 framerate)
{
	/* 0 means a variable frame rate */
	if (!framerate)
		return;
	if (framerate == 30 && hi5021q.autoflicker_en)
		framerate = 296;
	else if (framerate == 15 && hi5021q.autoflicker_en)
		framerate = 146;
	else
		framerate *= 10;
	set_max_framerate(framerate, true);
	set_dummy();
}

/* Only lengthens frames; the exposure in use must still fit */
static void hi5021q_limit_framerate(const struct hi5021q_mode *mode,
				    u32 framerate)
{
	u32 lines = hi5021q_fps_to_lines(framerate, mode->linelength);
	bool update;

	spin_lock(&imgsensor_drv_lock);
	hi5021q.frame_length = max(lines, mode->framelength);
	hi5021q.min_frame_length = hi5021q.frame_length;
	update = hi5021q.frame_length > hi5021q.shutter;
	spin_unlock(&imgsensor_drv_lock);
	if (update)
		set_dummy();
}

static void hi5021q_set_fps_limit(u32 framerate)
{
	if (framerate > hi5021q.max_fps || !hi5021q.streaming_mode_set)
		return;
	switch (hi5021q.scenario) {
	case MSDK_SCENARIO_ID_VIDEO_PREVIEW:
		if (!framerate)
			return;
		break;
	case MSDK_SCENARIO_ID_CAMERA_PREVIEW:
	case MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG:
		break;
	default:
		return;
	}
	hi5021q_limit_framerate(&hi5021q_modes[0], framerate);
}

static void set_test_pattern_mode(u32 mode)
{
	switch (mode) {
	case 2:		/* colour bars */
		write_cmos_sensor(0x0b04, 0x0f39);
		write_cmos_sensor(0x0c0a, 0x0200);
		break;
	case 5:		/* solid black */
		write_cmos_sensor(0x0b04, 0x0f39);
		write_cmos_sensor(0x0c0a, 0x0100);
		break;
	default:
		write_cmos_sensor(0x0c0a, 0x0000);
		break;
	}
}

static void streaming_control(bool enable)
{
	write_cmos_sensor(0x0b00, enable ? 0x0100 : 0x0000);
	mdelay(5);
}

static u16 hi5021q_read_id(void)
{
	u16 id = read_cmos_sensor_8(0x0716) << 8;

	return id | read_cmos_sensor_8(0x0717);
}

static bool hi5021q_detect(void)
{
	int retry = 2;

	do {
		if (hi5021q_read_id() == HI5021Q_SENSOR_ID)
			return true;
	} while (--retry > 0);
	return false;
}

static u32 get_imgsensor_id(u32 *sensor_id)
{
	if (!hi5021q_detect()) {
		*sensor_id = 0xffffffff;
		return ERROR_SENSOR_CONNECT_FAIL;
	}
	*sensor_id = HI5021Q_SENSOR_ID;
	pr_info("found sensor 0x%x\n", *sensor_id);

	hi5021q_read_cal("XGC", HI5021Q_XGC_ADDR, HI5021Q_XGC_SUM,
			 hi5021q_xgc, HI5021Q_XGC_SIZE);
	hi5021q_read_cal("QBGC", HI5021Q_QBGC_ADDR, HI5021Q_QBGC_SUM,
			 hi5021q_qbgc, HI5021Q_QBGC_SIZE);
	hi5021q_read_cal("PGC", HI5021Q_PGC_ADDR, HI5021Q_PGC_SUM,
			 hi5021q_pgc, HI5021Q_PGC_SIZE);
	return ERROR_NONE;
}

static void hi5021q_use_mode(const struct hi5021q_mode *mode)
{
	hi5021q.mode = mode;
	hi5021q.pclk = HI5021Q_PCLK;
	hi5021q.line_length = mode->linelength;
	hi5021q.frame_length = mode->framelength;
	hi5021q.min_frame_length = mode->framelength;
	hi5021q.autoflicker_en = false;
}

static MUINT32 open(void)
{
	if (!hi5021q_detect())
		return ERROR_SENSOR_CONNECT_FAIL;

	hi5021q_write_table(hi5021q_init_regs, ARRAY_SIZE(hi5021q_init_regs));
	hi5021q_apply_calibration();

	spin_lock(&imgsensor_drv_lock);
	hi5021q_use_mode(&hi5021q_modes[0]);
	hi5021q.shutter = 0x100;
	hi5021q.scenario = MSDK_SCENARIO_ID_CAMERA_PREVIEW;
	hi5021q.streaming_mode_set = false;
	spin_unlock(&imgsensor_drv_lock);
	return ERROR_NONE;
}

static MUINT32 close(void)
{
	return ERROR_NONE;
}

static MUINT32 get_resolution(
	MSDK_SENSOR_RESOLUTION_INFO_STRUCT *res)
{
	const struct hi5021q_mode *m = hi5021q_modes;

	res->SensorPreviewWidth = m[MSDK_SCENARIO_ID_CAMERA_PREVIEW].width;
	res->SensorPreviewHeight = m[MSDK_SCENARIO_ID_CAMERA_PREVIEW].height;
	res->SensorFullWidth = m[MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG].width;
	res->SensorFullHeight = m[MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG].height;
	res->SensorVideoWidth = m[MSDK_SCENARIO_ID_VIDEO_PREVIEW].width;
	res->SensorVideoHeight = m[MSDK_SCENARIO_ID_VIDEO_PREVIEW].height;
	res->SensorHighSpeedVideoWidth =
		m[MSDK_SCENARIO_ID_HIGH_SPEED_VIDEO].width;
	res->SensorHighSpeedVideoHeight =
		m[MSDK_SCENARIO_ID_HIGH_SPEED_VIDEO].height;
	res->SensorSlimVideoWidth = m[MSDK_SCENARIO_ID_SLIM_VIDEO].width;
	res->SensorSlimVideoHeight = m[MSDK_SCENARIO_ID_SLIM_VIDEO].height;
	res->SensorCustom1Width = m[MSDK_SCENARIO_ID_CUSTOM1].width;
	res->SensorCustom1Height = m[MSDK_SCENARIO_ID_CUSTOM1].height;
	res->SensorCustom2Width = m[MSDK_SCENARIO_ID_CUSTOM2].width;
	res->SensorCustom2Height = m[MSDK_SCENARIO_ID_CUSTOM2].height;
	res->SensorCustom3Width = m[MSDK_SCENARIO_ID_CUSTOM3].width;
	res->SensorCustom3Height = m[MSDK_SCENARIO_ID_CUSTOM3].height;
	return ERROR_NONE;
}

static MUINT32 get_info(enum MSDK_SCENARIO_ID_ENUM scenario_id,
			MSDK_SENSOR_INFO_STRUCT *info,
			MSDK_SENSOR_CONFIG_STRUCT *config)
{
	info->SensorClockPolarity = SENSOR_CLOCK_POLARITY_LOW;
	info->SensorClockFallingPolarity = SENSOR_CLOCK_POLARITY_LOW;
	info->SensorHsyncPolarity = SENSOR_CLOCK_POLARITY_LOW;
	info->SensorVsyncPolarity = SENSOR_CLOCK_POLARITY_LOW;
	info->SensorInterruptDelayLines = 4;
	info->SensorResetActiveHigh = FALSE;
	info->SensorResetDelayCount = 5;

	info->SensroInterfaceType = SENSOR_INTERFACE_TYPE_MIPI;
	info->MIPIsensorType = MIPI_OPHY_NCSI2;
	info->SettleDelayMode = MIPI_SETTLEDELAY_AUTO;
	info->SensorOutputDataFormat = HI5021Q_OUTPUT_FORMAT;

	info->CaptureDelayFrame = 2;
	info->PreviewDelayFrame = 1;
	info->VideoDelayFrame = 2;
	info->HighSpeedVideoDelayFrame = 2;
	info->SlimVideoDelayFrame = 2;
	info->Custom1DelayFrame = 2;
	info->Custom2DelayFrame = 2;
	info->Custom3DelayFrame = 2;

	info->SensorMasterClockSwitch = 0;
	info->SensorDrivingCurrent = ISP_DRIVING_6MA;
	info->AEShutDelayFrame = 0;
	info->AESensorGainDelayFrame = 0;
	info->AEISPGainDelayFrame = 2;
	info->IHDR_Support = 0;
	info->IHDR_LE_FirstLine = 0;
	info->SensorModeNum = 8;
	info->PDAF_Support = PDAF_SUPPORT_CAMSV;

	info->SensorMIPILaneNumber = SENSOR_MIPI_4_LANE;
	info->SensorClockFreq = 24;
	info->SensorClockDividCount = 3;
	info->SensorClockRisingCount = 0;
	info->SensorClockFallingCount = 2;
	info->SensorPixelClockCount = 3;
	info->SensorDataLatchCount = 2;

	info->MIPIDataLowPwr2HighSpeedTermDelayCount = 0;
	info->MIPIDataLowPwr2HighSpeedSettleDelayCount = 85;
	info->MIPICLKLowPwr2HighSpeedTermDelayCount = 0;
	info->SensorWidthSampling = 0;
	info->SensorHightSampling = 0;
	info->SensorPacketECCOrder = 1;

	info->SensorGrabStartX = 0;
	info->SensorGrabStartY = 0;
	return ERROR_NONE;
}

static MUINT32 control(enum MSDK_SCENARIO_ID_ENUM scenario_id,
		       MSDK_SENSOR_EXPOSURE_WINDOW_STRUCT *image_window,
		       MSDK_SENSOR_CONFIG_STRUCT *config)
{
	const struct hi5021q_mode *mode = hi5021q_get_mode(scenario_id);

	spin_lock(&imgsensor_drv_lock);
	hi5021q_use_mode(mode);
	hi5021q.scenario = mode - hi5021q_modes;
	hi5021q.streaming_mode_set = true;
	spin_unlock(&imgsensor_drv_lock);

	hi5021q_write_table(mode->regs, mode->num_regs);
	write_cmos_sensor(0x0202, read_cmos_sensor_8(0x0202));

	if ((u32)scenario_id >= ARRAY_SIZE(hi5021q_modes))
		return ERROR_INVALID_SCENARIO_ID;
	return ERROR_NONE;
}

static MUINT32 feature_control(MSDK_SENSOR_FEATURE_ENUM feature_id,
			       MUINT8 *feature_para, MUINT32 *feature_para_len)
{
	MSDK_SENSOR_REG_INFO_STRUCT *reg = (void *)feature_para;
	u64 *data = (void *)feature_para;
	u32 *data32 = (void *)feature_para;
	u16 *data16 = (void *)feature_para;
	/* most queries pass the scenario first and an output pointer second */
	const struct hi5021q_mode *mode;
	u64 scenario;

	switch ((u32)feature_id) {
	case SENSOR_FEATURE_GET_PERIOD:
		data16[0] = hi5021q.line_length;
		data16[1] = hi5021q.frame_length;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ:
		data32[0] = hi5021q.pclk;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_SET_ESHUTTER:
		set_shutter(data[0]);
		break;
	case SENSOR_FEATURE_SET_GAIN:
		set_gain(data[0]);
		break;
	case SENSOR_FEATURE_SET_REGISTER:
		write_cmos_sensor(reg->RegAddr, reg->RegData);
		break;
	case SENSOR_FEATURE_GET_REGISTER:
		reg->RegData = read_cmos_sensor_8(reg->RegAddr);
		break;
	case SENSOR_FEATURE_GET_LENS_DRIVER_ID:
		data32[0] = LENS_DRIVER_ID_DO_NOT_CARE;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_SET_VIDEO_MODE:
		set_video_mode(data[0]);
		break;
	case SENSOR_FEATURE_CHECK_SENSOR_ID:
		get_imgsensor_id(data32);
		break;
	case SENSOR_FEATURE_SET_AUTO_FLICKER_MODE:
		spin_lock(&imgsensor_drv_lock);
		hi5021q.autoflicker_en = !!(u8)data16[0];
		spin_unlock(&imgsensor_drv_lock);
		break;
	case SENSOR_FEATURE_SET_MAX_FRAME_RATE_BY_SCENARIO:
		hi5021q.max_fps = data[1];
		hi5021q_limit_framerate(hi5021q_get_mode((u32)data[0]),
					data[1]);
		break;
	case HI5021Q_FEATURE_SET_FPS_LIMIT:
		hi5021q_set_fps_limit(data32[0]);
		break;
	case SENSOR_FEATURE_GET_DEFAULT_FRAME_RATE_BY_SCENARIO:
		if ((u32)data[0] < ARRAY_SIZE(hi5021q_modes))
			*(u32 *)(uintptr_t)data[1] =
				hi5021q_modes[(u32)data[0]].max_framerate;
		break;
	case SENSOR_FEATURE_SET_TEST_PATTERN:
		set_test_pattern_mode(data32[0]);
		break;
	case SENSOR_FEATURE_GET_TEST_PATTERN_CHECKSUM_VALUE:
		data32[0] = HI5021Q_TEST_PATTERN_CHECKSUM;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_TEMPERATURE_VALUE:
		data32[0] = 0;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_CROP_INFO:
		mode = hi5021q_get_mode(data32[0]);
		memcpy((void *)(uintptr_t)data[1],
		       &hi5021q_winsize_info[mode - hi5021q_modes],
		       sizeof(struct SENSOR_WINSIZE_INFO_STRUCT));
		break;
	case SENSOR_FEATURE_GET_VC_INFO:
		if (data32[0] == MSDK_SCENARIO_ID_CUSTOM3)
			break;	/* full resolution has no phase data */
		memcpy((void *)(uintptr_t)data[1],
		       data32[0] == MSDK_SCENARIO_ID_CUSTOM2 ?
				&hi5021q_vc_info_crop : &hi5021q_vc_info,
		       sizeof(struct SENSOR_VC_INFO_STRUCT));
		break;
	case SENSOR_FEATURE_GET_PDAF_INFO:
		scenario = data[0];
		if (scenario <= MSDK_SCENARIO_ID_VIDEO_PREVIEW ||
		    scenario == MSDK_SCENARIO_ID_CUSTOM1 ||
		    scenario == MSDK_SCENARIO_ID_CUSTOM3)
			memcpy((void *)(uintptr_t)data[1], &hi5021q_pd_info,
			       sizeof(struct SET_PD_BLOCK_INFO_T));
		break;
	case SENSOR_FEATURE_GET_SENSOR_PDAF_CAPACITY:
		*(u32 *)(uintptr_t)data[1] =
			data[0] < ARRAY_SIZE(hi5021q_modes) &&
			hi5021q_modes[data[0]].pdaf;
		break;
	case SENSOR_FEATURE_SET_SHUTTER_FRAME_TIME:
		set_shutter_frame_length(data[0], data[1]);
		break;
	case SENSOR_FEATURE_SET_STREAMING_SUSPEND:
		streaming_control(false);
		break;
	case SENSOR_FEATURE_SET_STREAMING_RESUME:
		if (data[0])
			set_shutter(data[0]);
		streaming_control(true);
		break;
	case SENSOR_FEATURE_GET_MIPI_PIXEL_RATE:
		*(u32 *)(uintptr_t)data[1] =
			hi5021q_get_mode(data[0])->mipi_pixel_rate;
		break;
	case SENSOR_FEATURE_GET_PIXEL_RATE:
		mode = hi5021q_get_mode(data[0]);
		*(u32 *)(uintptr_t)data[1] =
			HI5021Q_PCLK / (mode->linelength - 80) * mode->width;
		break;
	case SENSOR_FEATURE_GET_OFFSET_TO_START_OF_EXPOSURE:
		*(u32 *)(uintptr_t)data[1] = HI5021Q_EXPOSURE_OFFSET;
		break;
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ_BY_SCENARIO:
		*(u32 *)(uintptr_t)data[1] =
			data[0] < ARRAY_SIZE(hi5021q_modes) ? HI5021Q_PCLK : 0;
		break;
	case SENSOR_FEATURE_GET_PERIOD_BY_SCENARIO:
		mode = hi5021q_get_mode(data[0]);
		*(u32 *)(uintptr_t)data[1] =
			mode->framelength << 16 | mode->linelength;
		break;
	case SENSOR_FEATURE_GET_BINNING_TYPE:
		data32[0] = 1;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_GAIN_RANGE_BY_SCENARIO:
		data[1] = BASEGAIN;
		data[2] = 64 * BASEGAIN;
		break;
	case SENSOR_FEATURE_GET_BASE_GAIN_ISO_AND_STEP:
		data[0] = 50;
		data[1] = 64;
		data[2] = 3;
		break;
	case SENSOR_FEATURE_GET_MIN_SHUTTER_BY_SCENARIO:
		data[1] = HI5021Q_MIN_SHUTTER;
		/* binned modes only expose in steps of two lines */
		data[2] = data[0] < MSDK_SCENARIO_ID_CUSTOM3 ? 2 : 1;
		break;
	case SENSOR_FEATURE_GET_FRAME_CTRL_INFO_BY_SCENARIO:
		data[1] = 1;	/* new software frame sync is supported */
		data[2] = HI5021Q_MARGIN;
		break;
	default:
		break;
	}
	return ERROR_NONE;
}

static struct SENSOR_FUNCTION_STRUCT sensor_func = {
	.SensorOpen = open,
	.SensorGetInfo = get_info,
	.SensorGetResolution = get_resolution,
	.SensorFeatureControl = feature_control,
	.SensorControl = control,
	.SensorClose = close,
};

UINT32 HI5021Q_MIPI_RAW_SensorInit(struct SENSOR_FUNCTION_STRUCT **pfFunc)
{
	if (pfFunc)
		*pfFunc = &sensor_func;
	return ERROR_NONE;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * GalaxyCore GC8034 (8 MP) image sensor for the TECNO POVA 5 (LH7n).
 *
 * Register settings and behaviour follow the driver of the phone's own
 * 5.10 kernel. Two camera modules use this sensor. They only differ in the
 * module ID stored in the sensor's OTP memory and in the ID reported to user
 * space, so one driver serves both.
 */
#define PFX "gc8034_camera_sensor"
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

#include "gc8034mipi_Sensor.h"
#include "gc8034mipi_Setting.h"

#define GC8034_CHIP_ID		0x8044
#define GC8034_I2C_ID		0x6e
#define GC8034_I2C_SPEED	400
#define GC8034_BURST_MAX	510

#define GC8034_PCLK		320000000
#define GC8034_LINE_LENGTH	4272
#define GC8034_FRAME_LENGTH	2500
#define GC8034_MAX_FRAME	10675
#define GC8034_MARGIN		16
#define GC8034_MIN_SHUTTER	4
#define GC8034_VB_BASE		2484	/* frame lines without blanking */
#define GC8034_MAX_GAIN		(16 * BASEGAIN)

/* Vendor command of the phone's camera HAL: 1 leaves out the OTP data */
#define GC8034_FEATURE_SKIP_OTP	4002

/* OTP memory, byte addresses */
#define GC8034_OTP_PAGE		128
#define GC8034_OTP(page, addr)	((page) * GC8034_OTP_PAGE + (addr))
#define GC8034_OTP_DD_FLAG	0x00b
#define GC8034_OTP_DD_COUNT1	0x00c
#define GC8034_OTP_DD_COUNT2	0x00d
#define GC8034_OTP_REG_FLAG	0x14e
#define GC8034_OTP_CHIP_VER	0x168
#define GC8034_OTP_LSC_FLAG	0x1c3
#define GC8034_OTP_WB_FLAG	0x4de
#define GC8034_OTP_MODULE_FLAG	0x4ef

#define GC8034_DD_MAX		160
#define GC8034_DD_SRC_MAX	80
#define GC8034_LSC_LEN		396
#define GC8034_LSC_ROWS		9
#define GC8034_LSC_COLS		11
#define GC8034_REG_MAX		10
#define GC8034_WB_TYPICAL	0x400

struct gc8034_dd {
	u16 x;
	u16 y;
	u8 type;
};

struct gc8034_wb {
	bool valid;
	u16 rg;
	u16 bg;
};

struct gc8034_reg {
	u8 page;
	u8 addr;
	u8 value;
};

struct gc8034_otp {
	u8 module_id;
	u8 num_dd;
	struct gc8034_dd dd[GC8034_DD_MAX];
	struct gc8034_wb wb;
	struct gc8034_wb golden;
	bool lsc_valid;
	u8 lsc[GC8034_LSC_LEN];
	u8 num_regs;
	struct gc8034_reg regs[GC8034_REG_MAX];
};

struct gc8034_mode {
	const u8 *regs;
	u32 num_regs;		/* bytes: address, value, ... */
	u16 width;
	u16 height;
	u32 mipi_pixel_rate;
};

#define GC8034_REGS(t)	.regs = (t), .num_regs = ARRAY_SIZE(t)

/* In the order of enum MSDK_SCENARIO_ID_ENUM */
static const struct gc8034_mode gc8034_modes[] = {
	[MSDK_SCENARIO_ID_CAMERA_PREVIEW] = {
		GC8034_REGS(gc8034_binning_regs),
		.width = 1632, .height = 1224, .mipi_pixel_rate = 134400000,
	},
	[MSDK_SCENARIO_ID_CAMERA_CAPTURE_JPEG] = {
		GC8034_REGS(gc8034_fullsize_regs),
		.width = 3264, .height = 2448, .mipi_pixel_rate = 257200000,
	},
	[MSDK_SCENARIO_ID_VIDEO_PREVIEW] = {
		GC8034_REGS(gc8034_fullsize_regs),
		.width = 3264, .height = 2448, .mipi_pixel_rate = 257200000,
	},
	[MSDK_SCENARIO_ID_HIGH_SPEED_VIDEO] = {
		GC8034_REGS(gc8034_binning_regs),
		.width = 1632, .height = 1224, .mipi_pixel_rate = 134400000,
	},
	[MSDK_SCENARIO_ID_SLIM_VIDEO] = {
		GC8034_REGS(gc8034_binning_regs),
		.width = 1632, .height = 1224, .mipi_pixel_rate = 134400000,
	},
};

/* Analog gain steps, the rest is digital gain */
static const u16 gc8034_gain_steps[] = {
	0x40, 0x58, 0x7d, 0xad, 0xf3, 0x159, 0x1ea,
};

static DEFINE_SPINLOCK(imgsensor_drv_lock);

static struct {
	u32 frame_length;
	u32 min_frame_length;
	/* makes up for the shutter's lost low bits, 256 is 1x */
	u32 dgain_ratio;
	bool active;		/* pixel clock and line length are set */
	bool autoflicker_en;
	bool skip_otp;
} gc8034 = {
	.frame_length = GC8034_FRAME_LENGTH,
	.min_frame_length = GC8034_FRAME_LENGTH,
	.dgain_ratio = 256,
};

static struct gc8034_otp gc8034_otp;

static u8 read_cmos_sensor(u8 addr)
{
	u8 val = 0;

	iReadRegI2C(&addr, 1, &val, 1, GC8034_I2C_ID);
	return val;
}

static void write_cmos_sensor(u8 addr, u8 para)
{
	u8 cmd[2] = { addr, para };

	iWriteRegI2C(cmd, sizeof(cmd), GC8034_I2C_ID);
}

static void gc8034_write_table(const u8 *regs, u32 len)
{
	static u8 buf[GC8034_BURST_MAX];
	u32 pos, n;

	for (pos = 0; pos < len; pos += n) {
		n = min_t(u32, len - pos, sizeof(buf));
		memcpy(buf, regs + pos, n);
		iBurstWriteReg_multi(buf, n, GC8034_I2C_ID, 2,
				     GC8034_I2C_SPEED);
	}
}

/* ---- OTP memory ---- */

static void gc8034_otp_seek(u16 addr)
{
	/* The registers take a bit address */
	write_cmos_sensor(0xd4, (addr << 3) >> 8);
	write_cmos_sensor(0xd5, (addr << 3) & 0xff);
	udelay(1000);
	write_cmos_sensor(0xf3, 0x20);
}

static u8 gc8034_otp_read(u16 addr)
{
	write_cmos_sensor(0xfe, 0x00);
	gc8034_otp_seek(addr);
	return read_cmos_sensor(0xd7);
}

/* Each page has to be started on its own */
static void gc8034_otp_read_block(u16 addr, u8 *data, u32 len)
{
	u8 ctrl = read_cmos_sensor(0xf4);
	u32 i;

	for (i = 0; i < len; i++, addr++) {
		if (i && addr % GC8034_OTP_PAGE == 0) {
			write_cmos_sensor(0xf3, 0x00);
			write_cmos_sensor(0xf4, ctrl & ~0x02);
		}
		if (!i || addr % GC8034_OTP_PAGE == 0) {
			gc8034_otp_seek(addr);
			write_cmos_sensor(0xf4, ctrl | 0x02);
			write_cmos_sensor(0xf3, 0x80);
		}
		data[i] = read_cmos_sensor(0xd7);
	}
	write_cmos_sensor(0xf3, 0x00);
	write_cmos_sensor(0xf4, ctrl & ~0x02);
}

static bool gc8034_otp_sum_ok(const u8 *data, u32 len, u8 want)
{
	u32 sum = 0;

	while (len--)
		sum += *data++;
	return sum % 255 + 1 == want;
}

/* Two groups can hold the same data, a flag of 1 marks one as filled */
static bool gc8034_otp_group_valid(u8 flag, int group)
{
	return (((u32)flag << (2 * group)) & 0x0c) == 0x04;
}

/* A second flag for the golden values sits four bits higher */
static bool gc8034_otp_golden_valid(u8 flag, int group)
{
	return (((u32)flag << (2 * group)) & 0xc0) == 0x40;
}

static void gc8034_otp_read_wb(u16 addr, struct gc8034_wb *wb)
{
	u8 b[4];

	gc8034_otp_read_block(addr, b, sizeof(b));
	if (!gc8034_otp_sum_ok(b, 3, b[3]))
		return;
	wb->rg = (b[1] & 0xf0) << 4 | b[0];
	wb->bg = (b[1] & 0x0f) << 8 | b[2];
	if (!wb->rg)
		wb->rg = GC8034_WB_TYPICAL;
	if (!wb->bg)
		wb->bg = GC8034_WB_TYPICAL;
	wb->valid = true;
}

static void gc8034_otp_read_dd(struct gc8034_otp *otp)
{
	static u8 buf[GC8034_DD_SRC_MAX * 4];
	struct gc8034_dd *dd;
	u8 count, n = 0;
	const u8 *b;
	int i;

	if ((gc8034_otp_read(GC8034_OTP_DD_FLAG) & 0x03) != 1)
		return;
	count = gc8034_otp_read(GC8034_OTP_DD_COUNT1);
	count += gc8034_otp_read(GC8034_OTP_DD_COUNT2);
	if (count > GC8034_DD_SRC_MAX) {
		pr_err("bad defect pixel count %u\n", count);
		return;
	}
	memset(buf, 0, sizeof(buf));
	gc8034_otp_read_block(GC8034_OTP(0, 0x0e), buf, count * 4);

	for (i = 0; i < count; i++) {
		b = buf + i * 4;
		if (!(b[3] & 0x80))
			continue;
		dd = &otp->dd[n++];
		dd->x = (b[1] & 0x0f) << 8 | b[0];
		dd->y = b[2] << 4 | b[1] >> 4;
		dd->type = b[3] & 0x03;
		if (dd->type == 3) {
			/* two pixels above each other */
			dd->type = 2;
			dd[1] = dd[0];
			dd[1].y++;
			n++;
		}
	}
	/* The picture is used upside down */
	for (i = 0; i < n; i++) {
		dd = &otp->dd[i];
		dd->x = (dd->type == 0 ? 3285 : dd->type == 1 ? 3283 : 3284) -
			dd->x;
		dd->y = 2465 - dd->y;
	}
	otp->num_dd = n;
}

static void gc8034_otp_read_module(struct gc8034_otp *otp)
{
	u8 module_flag = gc8034_otp_read(GC8034_OTP_MODULE_FLAG);
	u8 wb_flag = gc8034_otp_read(GC8034_OTP_WB_FLAG);
	u8 b[8];
	int i;

	for (i = 0; i < 2; i++) {
		if (gc8034_otp_group_valid(module_flag, i)) {
			gc8034_otp_read_block(GC8034_OTP(9, 0x70 + i * 8), b,
					      sizeof(b));
			if (gc8034_otp_sum_ok(b, 7, b[7]))
				otp->module_id = b[0];
		}
		if (gc8034_otp_group_valid(wb_flag, i))
			gc8034_otp_read_wb(GC8034_OTP(9, 0x5f + i * 4),
					   &otp->wb);
		if (gc8034_otp_golden_valid(wb_flag, i))
			gc8034_otp_read_wb(GC8034_OTP(9, 0x67 + i * 4),
					   &otp->golden);
	}
}

static void gc8034_otp_read_lsc(struct gc8034_otp *otp)
{
	static const struct {
		u16 data;
		u16 sum;
	} group[] = {
		{ GC8034_OTP(3, 0x44), 0x350 },
		{ GC8034_OTP(6, 0x51), 0x4dd },
	};
	u8 flag = gc8034_otp_read(GC8034_OTP_LSC_FLAG);
	int i;

	for (i = 0; i < ARRAY_SIZE(group); i++) {
		if (!gc8034_otp_group_valid(flag, i))
			continue;
		gc8034_otp_read_block(group[i].data, otp->lsc,
				      sizeof(otp->lsc));
		if (gc8034_otp_sum_ok(otp->lsc, sizeof(otp->lsc),
				      gc8034_otp_read(group[i].sum)))
			otp->lsc_valid = true;
	}
}

static void gc8034_otp_read_regs(struct gc8034_otp *otp)
{
	struct gc8034_reg *reg;
	u16 addr;
	u8 flags;
	int i, j;

	if (gc8034_otp_read(GC8034_OTP_REG_FLAG) != 1)
		return;
	for (i = 0; i < 5; i++) {
		addr = GC8034_OTP(2, 0x4f + i * 5);
		flags = gc8034_otp_read(addr);
		for (j = 0; j < 2; j++, flags >>= 4) {
			if (!(flags & 0x08))
				continue;
			reg = &otp->regs[otp->num_regs++];
			reg->page = flags & 0x03;
			reg->addr = gc8034_otp_read(addr + 1 + j * 2);
			reg->value = gc8034_otp_read(addr + 2 + j * 2);
		}
	}
}

static void gc8034_otp_read_all(struct gc8034_otp *otp)
{
	memset(otp, 0, sizeof(*otp));
	gc8034_otp_read_dd(otp);
	gc8034_otp_read_module(otp);
	gc8034_otp_read_lsc(otp);
	gc8034_otp_read_regs(otp);
}

/* ---- OTP data into the sensor ---- */

static void gc8034_sort_dd(struct gc8034_otp *otp)
{
	struct gc8034_dd *a = otp->dd, tmp;
	int i, j;

	for (i = 0; i < otp->num_dd; i++) {
		for (j = i + 1; j < otp->num_dd; j++) {
			if (a[i].y * 3284 + a[i].x <= a[j].y * 3284 + a[j].x)
				continue;
			tmp = a[i];
			a[i] = a[j];
			a[j] = tmp;
		}
	}
}

static void gc8034_apply_dd(struct gc8034_otp *otp)
{
	const struct gc8034_dd *dd;
	int i;

	gc8034_sort_dd(otp);
	write_cmos_sensor(0xfe, 0x01);
	write_cmos_sensor(0xbe, 0x00);
	write_cmos_sensor(0xa9, 0x01);
	for (i = 0; i < otp->num_dd; i++) {
		dd = &otp->dd[i];
		write_cmos_sensor(0xaa, i);
		write_cmos_sensor(0xac, dd->x & 0xff);
		write_cmos_sensor(0xac, (dd->y & 0x0f) << 4 |
				  ((dd->x >> 8) & 0x0f));
		write_cmos_sensor(0xac, (dd->y >> 4) & 0xff);
		write_cmos_sensor(0xac, dd->type);
	}
	write_cmos_sensor(0xbe, 0x01);
	write_cmos_sensor(0xfe, 0x00);
}

static void gc8034_apply_chip_version(void)
{
	bool old = !(gc8034_otp_read(GC8034_OTP_CHIP_VER) & 0x06);

	write_cmos_sensor(0xfe, 0x00);
	write_cmos_sensor(0xd2, old ? 0xcb : 0xc3);
}

static void gc8034_apply_wb(const struct gc8034_otp *otp)
{
	u16 rg_typ = GC8034_WB_TYPICAL, bg_typ = GC8034_WB_TYPICAL;
	u32 r, g, b, base;

	if (!otp->wb.valid)
		return;
	if (otp->golden.valid) {
		rg_typ = otp->golden.rg;
		bg_typ = otp->golden.bg;
	}
	r = ((rg_typ << 11) / otp->wb.rg) & 0xffff;
	b = ((bg_typ << 11) / otp->wb.bg) & 0xffff;
	base = min_t(u32, min_t(u32, r, b), 2048);
	if (!base) {
		pr_err("bad white balance data\n");
		return;
	}
	g = (2048 << 10) / base;
	r = (r << 10) / base;
	b = (b << 10) / base;

	write_cmos_sensor(0xfe, 0x01);
	write_cmos_sensor(0x84, (g >> 3) & 0xff);
	write_cmos_sensor(0x85, (r >> 3) & 0xff);
	write_cmos_sensor(0x86, (b >> 3) & 0xff);
	write_cmos_sensor(0x87, (g >> 3) & 0xff);
	write_cmos_sensor(0x88, (g & 0x07) << 4 | (r & 0x07));
	write_cmos_sensor(0x89, (b & 0x07) << 4 | (g & 0x07));
	write_cmos_sensor(0xfe, 0x00);
}

static void gc8034_apply_lsc(const struct gc8034_otp *otp)
{
	const u8 *gain;
	int row, col, i;

	if (!otp->lsc_valid)
		return;
	write_cmos_sensor(0xfe, 0x01);
	write_cmos_sensor(0xcf, 0x00);
	write_cmos_sensor(0xc9, 0x01);
	for (row = 0; row < GC8034_LSC_ROWS; row++) {
		write_cmos_sensor(0xca, row * 12);
		for (col = 0; col < GC8034_LSC_COLS; col++) {
			gain = otp->lsc + sizeof(otp->lsc) -
				4 * (row * GC8034_LSC_COLS + col + 1);
			for (i = 0; i < 4; i++)
				write_cmos_sensor(0xcc, gain[i]);
		}
	}
	write_cmos_sensor(0xcf, 0x01);
	write_cmos_sensor(0xa0, 0x13);
	write_cmos_sensor(0xfe, 0x00);
}

static void gc8034_apply_regs(const struct gc8034_otp *otp)
{
	int i;

	for (i = 0; i < otp->num_regs; i++) {
		write_cmos_sensor(0xfe, otp->regs[i].page);
		write_cmos_sensor(otp->regs[i].addr, otp->regs[i].value);
	}
}

static void gc8034_apply_otp(void)
{
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xf7, 0x97);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0xee);
	write_cmos_sensor(0xf2, 0x01);
	write_cmos_sensor(0xf4, 0x88);

	gc8034_otp_read_all(&gc8034_otp);
	gc8034_apply_dd(&gc8034_otp);
	gc8034_apply_chip_version();
	gc8034_apply_wb(&gc8034_otp);
	gc8034_apply_lsc(&gc8034_otp);
	gc8034_apply_regs(&gc8034_otp);

	write_cmos_sensor(0xf2, 0x00);
	write_cmos_sensor(0xf4, 0x80);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xf7, 0x95);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0xee);
}

/* ---- Exposure, gain and frame rate ---- */

static void set_dummy(void)
{
	u32 vb = 0;

	if (gc8034.frame_length > GC8034_VB_BASE)
		vb = gc8034.frame_length - GC8034_VB_BASE;
	vb = clamp_t(u32, vb, 16, 0x1fff);
	write_cmos_sensor(0xfe, 0x00);
	write_cmos_sensor(0x07, vb >> 8);
	write_cmos_sensor(0x08, vb & 0xfe);
}

static u32 gc8034_fps_to_lines(u32 framerate)
{
	if (!framerate || !gc8034.active)
		return 0;
	return GC8034_PCLK / framerate * 10 / GC8034_LINE_LENGTH;
}

static void set_shutter(u16 shutter)
{
	unsigned long flags;
	u32 lines, fps, reg;

	spin_lock_irqsave(&imgsensor_drv_lock, flags);
	lines = gc8034.min_frame_length;
	if (shutter > lines - GC8034_MARGIN)
		lines = shutter + GC8034_MARGIN;
	lines = min_t(u32, lines, GC8034_MAX_FRAME);

	/* Same rounding as the 5.10 driver, which goes through the rate */
	fps = gc8034.active ?
		GC8034_PCLK / GC8034_LINE_LENGTH * 10 / lines : 0;
	if (gc8034.autoflicker_en && fps >= 297 && fps <= 305)
		fps = 296;
	else if (gc8034.autoflicker_en && fps >= 147 && fps <= 150)
		fps = 146;
	lines = max(gc8034_fps_to_lines(fps), gc8034.min_frame_length);
	gc8034.frame_length = min_t(u32, lines, GC8034_MAX_FRAME);
	spin_unlock_irqrestore(&imgsensor_drv_lock, flags);

	set_dummy();

	reg = clamp_t(u32, shutter, GC8034_MIN_SHUTTER,
		      GC8034_MAX_FRAME - GC8034_MARGIN);
	gc8034.dgain_ratio = reg * 256 / (reg & 0x3ffe);
	write_cmos_sensor(0xfe, 0x00);
	write_cmos_sensor(0x03, reg >> 8);
	write_cmos_sensor(0x04, reg & 0xfe);
}

static void set_shutter_frame_length(u16 shutter, u16 frame_length)
{
	spin_lock(&imgsensor_drv_lock);
	gc8034.frame_length = max_t(u32, frame_length, GC8034_FRAME_LENGTH);
	gc8034.min_frame_length = gc8034.frame_length;
	spin_unlock(&imgsensor_drv_lock);
	set_shutter(shutter);
}

static void set_gain(u16 gain)
{
	const u8 *regs;
	u32 dgain;
	int step, i;

	if (gain < BASEGAIN)
		return;
	gain = min_t(u16, gain, GC8034_MAX_GAIN);
	for (step = ARRAY_SIZE(gc8034_gain_steps) - 1; step > 0; step--)
		if (gain >= gc8034_gain_steps[step])
			break;

	dgain = 256 * gain / gc8034_gain_steps[step] * gc8034.dgain_ratio;
	write_cmos_sensor(0xb6, step);
	write_cmos_sensor(0xb1, (dgain >> 16) & 0xff);
	write_cmos_sensor(0xb2, (dgain >> 8) & 0xff);
	regs = gc8034_gain_regs[step];
	for (i = 0; i < ARRAY_SIZE(gc8034_gain_reg_addr); i++)
		write_cmos_sensor(gc8034_gain_reg_addr[i], regs[i]);
}

static void set_max_framerate_by_scenario(u32 scenario, u32 framerate)
{
	u32 lines;

	if (scenario == MSDK_SCENARIO_ID_VIDEO_PREVIEW && !framerate)
		return;
	lines = framerate ?
		GC8034_PCLK / framerate * 10 / GC8034_LINE_LENGTH : 0;
	spin_lock(&imgsensor_drv_lock);
	gc8034.frame_length = max_t(u32, lines, GC8034_FRAME_LENGTH);
	gc8034.min_frame_length = gc8034.frame_length;
	spin_unlock(&imgsensor_drv_lock);
	set_dummy();
}

static void set_test_pattern_mode(u32 mode)
{
	switch (mode) {
	case 2:		/* colour bars */
		gc8034_write_table(gc8034_test_pattern_on_regs,
				   ARRAY_SIZE(gc8034_test_pattern_on_regs));
		break;
	case 5:		/* solid black */
		write_cmos_sensor(0x8c, 0x11);
		write_cmos_sensor(0x8d, 0x0b);
		break;
	default:
		gc8034_write_table(gc8034_test_pattern_off_regs,
				   ARRAY_SIZE(gc8034_test_pattern_off_regs));
		break;
	}
}

static void streaming_control(bool enable)
{
	write_cmos_sensor(0xfe, 0x00);
	write_cmos_sensor(0x3f, enable ? 0x91 : 0x00);
}

/* ---- Interface to the camera framework ---- */

static bool gc8034_detect(void)
{
	int retry = 2;
	u16 id;

	do {
		id = read_cmos_sensor(0xf0) << 8;
		id |= read_cmos_sensor(0xf1);
		if (id == GC8034_CHIP_ID)
			return true;
	} while (--retry > 0);
	return false;
}

/* Clocks for reading the OTP memory before the sensor is set up */
static void gc8034_otp_clock(bool on)
{
	write_cmos_sensor(0xf2, on ? 0x01 : 0x00);
	write_cmos_sensor(0xf4, on ? 0x88 : 0x80);
	write_cmos_sensor(0xf5, 0x19);
	write_cmos_sensor(0xf6, 0x44);
	write_cmos_sensor(0xf8, 0x63);
	write_cmos_sensor(0xfa, 0x45);
	write_cmos_sensor(0xf9, 0x00);
	write_cmos_sensor(0xf7, on ? 0x97 : 0x95);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0x00);
	write_cmos_sensor(0xfc, 0xea);
	write_cmos_sensor(0xfc, 0xee);
}

/* The caller may ask for one module ID, 0 accepts any module */
static void get_imgsensor_id(u32 *sensor_id, u32 id)
{
	u32 module_id = *sensor_id;

	*sensor_id = 0xffffffff;
	if (!gc8034_detect())
		return;

	gc8034_otp_clock(true);
	gc8034_otp_read_all(&gc8034_otp);
	gc8034_otp_clock(false);

	if (module_id && module_id != gc8034_otp.module_id) {
		pr_info("module 0x%x found, 0x%x wanted\n",
			gc8034_otp.module_id, module_id);
		return;
	}
	*sensor_id = id;
	pr_info("found sensor 0x%x, module 0x%x, wb %d, lens shading %d\n",
		id, gc8034_otp.module_id, gc8034_otp.wb.valid,
		gc8034_otp.lsc_valid);
}

static void gc8034_reset_state(void)
{
	spin_lock(&imgsensor_drv_lock);
	gc8034.active = true;
	gc8034.frame_length = GC8034_FRAME_LENGTH;
	gc8034.min_frame_length = GC8034_FRAME_LENGTH;
	spin_unlock(&imgsensor_drv_lock);
}

static MUINT32 open(void)
{
	if (!gc8034_detect())
		return ERROR_SENSOR_CONNECT_FAIL;

	gc8034_write_table(gc8034_init_regs, ARRAY_SIZE(gc8034_init_regs));
	if (!gc8034.skip_otp)
		gc8034_apply_otp();

	gc8034_reset_state();
	gc8034.autoflicker_en = false;
	return ERROR_NONE;
}

static MUINT32 close(void)
{
	return ERROR_NONE;
}

static MUINT32 get_resolution(MSDK_SENSOR_RESOLUTION_INFO_STRUCT *res)
{
	const struct gc8034_mode *m = gc8034_modes;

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
	info->SensorOutputDataFormat = SENSOR_OUTPUT_FORMAT_RAW_B;

	info->CaptureDelayFrame = 2;
	info->PreviewDelayFrame = 2;
	info->VideoDelayFrame = 2;
	info->HighSpeedVideoDelayFrame = 2;
	info->SlimVideoDelayFrame = 2;

	info->SensorMasterClockSwitch = 0;
	info->SensorDrivingCurrent = ISP_DRIVING_6MA;
	info->AEShutDelayFrame = 0;
	info->AESensorGainDelayFrame = 0;
	info->AEISPGainDelayFrame = 2;
	info->IHDR_Support = 0;
	info->IHDR_LE_FirstLine = 0;
	info->SensorModeNum = ARRAY_SIZE(gc8034_modes);

	info->SensorMIPILaneNumber = SENSOR_MIPI_2_LANE;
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

static const struct gc8034_mode *gc8034_get_mode(u64 scenario)
{
	if (scenario >= ARRAY_SIZE(gc8034_modes))
		scenario = MSDK_SCENARIO_ID_CAMERA_PREVIEW;
	return &gc8034_modes[scenario];
}

static MUINT32 control(enum MSDK_SCENARIO_ID_ENUM scenario_id,
		       MSDK_SENSOR_EXPOSURE_WINDOW_STRUCT *image_window,
		       MSDK_SENSOR_CONFIG_STRUCT *config)
{
	const struct gc8034_mode *mode = gc8034_get_mode((u32)scenario_id);

	gc8034_reset_state();
	gc8034.autoflicker_en = true;
	gc8034_write_table(mode->regs, mode->num_regs);

	if ((u32)scenario_id >= ARRAY_SIZE(gc8034_modes))
		return ERROR_INVALID_SCENARIO_ID;
	return ERROR_NONE;
}

static MUINT32 gc8034_feature(MSDK_SENSOR_FEATURE_ENUM feature_id,
			      MUINT8 *feature_para, MUINT32 *feature_para_len,
			      u32 sensor_id)
{
	MSDK_SENSOR_REG_INFO_STRUCT *reg = (void *)feature_para;
	u64 *data = (void *)feature_para;
	u32 *data32 = (void *)feature_para;
	u16 *data16 = (void *)feature_para;

	/* Most queries pass the scenario and then an output pointer */
	switch ((u32)feature_id) {
	case SENSOR_FEATURE_GET_PERIOD:
		data16[0] = gc8034.active ? GC8034_LINE_LENGTH : 0;
		data16[1] = gc8034.frame_length;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ:
		data32[0] = gc8034.active ? GC8034_PCLK : 0;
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
		reg->RegData = read_cmos_sensor(reg->RegAddr);
		break;
	case SENSOR_FEATURE_GET_LENS_DRIVER_ID:
		data32[0] = LENS_DRIVER_ID_DO_NOT_CARE;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_CHECK_SENSOR_ID:
		get_imgsensor_id(data32, sensor_id);
		break;
	case SENSOR_FEATURE_SET_AUTO_FLICKER_MODE:
		gc8034.autoflicker_en = !!(u8)data16[0];
		break;
	case SENSOR_FEATURE_SET_MAX_FRAME_RATE_BY_SCENARIO:
		set_max_framerate_by_scenario(data[0], data[1]);
		break;
	case GC8034_FEATURE_SKIP_OTP:
		gc8034.skip_otp = data16[0] == 1;
		break;
	case SENSOR_FEATURE_GET_DEFAULT_FRAME_RATE_BY_SCENARIO:
		if ((u32)data[0] < ARRAY_SIZE(gc8034_modes))
			*(u32 *)(uintptr_t)data[1] = 300;
		break;
	case SENSOR_FEATURE_SET_TEST_PATTERN:
		set_test_pattern_mode(data32[0]);
		break;
	case SENSOR_FEATURE_GET_TEST_PATTERN_CHECKSUM_VALUE:
		data32[0] = GC8034_TEST_PATTERN_CHECKSUM;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_CROP_INFO:
		memcpy((void *)(uintptr_t)data[1],
		       &gc8034_winsize_info[gc8034_get_mode(data32[0]) -
					    gc8034_modes],
		       sizeof(struct SENSOR_WINSIZE_INFO_STRUCT));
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
			gc8034_get_mode(data[0])->mipi_pixel_rate;
		break;
	case SENSOR_FEATURE_GET_PIXEL_RATE:
		*(u32 *)(uintptr_t)data[1] =
			GC8034_PCLK / (GC8034_LINE_LENGTH - 80) *
			gc8034_get_mode(data[0])->width;
		break;
	case SENSOR_FEATURE_GET_OFFSET_TO_START_OF_EXPOSURE:
		*(u32 *)(uintptr_t)data[1] = GC8034_EXPOSURE_OFFSET;
		break;
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ_BY_SCENARIO:
		*(u32 *)(uintptr_t)data[1] = GC8034_PCLK;
		break;
	case SENSOR_FEATURE_GET_PERIOD_BY_SCENARIO:
		*(u32 *)(uintptr_t)data[1] =
			GC8034_FRAME_LENGTH << 16 | GC8034_LINE_LENGTH;
		break;
	case SENSOR_FEATURE_GET_BINNING_TYPE:
		data32[0] = 1;
		*feature_para_len = 4;
		break;
	case SENSOR_FEATURE_GET_GAIN_RANGE_BY_SCENARIO:
		data[1] = BASEGAIN;
		data[2] = GC8034_MAX_GAIN;
		break;
	case SENSOR_FEATURE_GET_BASE_GAIN_ISO_AND_STEP:
		data[0] = 100;
		data[1] = 1;
		data[2] = 4;
		break;
	case SENSOR_FEATURE_GET_MIN_SHUTTER_BY_SCENARIO:
		data[1] = GC8034_MIN_SHUTTER;
		data[2] = data[0] < ARRAY_SIZE(gc8034_modes) ? 2 : 1;
		break;
	case SENSOR_FEATURE_GET_FRAME_CTRL_INFO_BY_SCENARIO:
		data[1] = 1;	/* new software frame sync is supported */
		data[2] = GC8034_MARGIN;
		break;
	default:
		break;
	}
	return ERROR_NONE;
}

static MUINT32 feature_control(MSDK_SENSOR_FEATURE_ENUM feature_id,
			       MUINT8 *feature_para, MUINT32 *feature_para_len)
{
	return gc8034_feature(feature_id, feature_para, feature_para_len,
			      GC8034_SENSOR_ID);
}

static MUINT32 feature_control_ext2(MSDK_SENSOR_FEATURE_ENUM feature_id,
				    MUINT8 *feature_para,
				    MUINT32 *feature_para_len)
{
	return gc8034_feature(feature_id, feature_para, feature_para_len,
			      GC8034EXT2_SENSOR_ID);
}

static struct SENSOR_FUNCTION_STRUCT sensor_func = {
	.SensorOpen = open,
	.SensorGetInfo = get_info,
	.SensorGetResolution = get_resolution,
	.SensorFeatureControl = feature_control,
	.SensorControl = control,
	.SensorClose = close,
};

static struct SENSOR_FUNCTION_STRUCT sensor_func_ext2 = {
	.SensorOpen = open,
	.SensorGetInfo = get_info,
	.SensorGetResolution = get_resolution,
	.SensorFeatureControl = feature_control_ext2,
	.SensorControl = control,
	.SensorClose = close,
};

UINT32 GC8034_MIPI_RAW_SensorInit(struct SENSOR_FUNCTION_STRUCT **pfFunc)
{
	if (pfFunc)
		*pfFunc = &sensor_func;
	return ERROR_NONE;
}

UINT32 GC8034EXT2_MIPI_RAW_SensorInit(struct SENSOR_FUNCTION_STRUCT **pfFunc)
{
	if (pfFunc)
		*pfFunc = &sensor_func_ext2;
	return ERROR_NONE;
}

/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _HI5021QMIPIRAW_SENSOR_H
#define _HI5021QMIPIRAW_SENSOR_H

#define HI5021Q_OUTPUT_FORMAT		SENSOR_OUTPUT_FORMAT_RAW_4CELL_HW_BAYER_Gr
#define HI5021Q_TEST_PATTERN_CHECKSUM	0x053d607e
#define HI5021Q_EXPOSURE_OFFSET		8569000

extern int iReadRegI2C(u8 *a_pSendData, u16 a_sizeSendData,
		       u8 *a_pRecvData, u16 a_sizeRecvData, u16 i2cId);
extern int iWriteRegI2C(u8 *a_pSendData, u16 a_sizeSendData, u16 i2cId);
extern int iBurstWriteReg_multi(u8 *pData, u32 bytes, u16 i2cId,
				u16 transfer_length, u16 timing);

#endif

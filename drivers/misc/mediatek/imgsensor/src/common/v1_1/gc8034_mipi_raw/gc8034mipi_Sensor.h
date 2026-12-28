/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GC8034MIPI_SENSOR_H
#define _GC8034MIPI_SENSOR_H

#define GC8034_TEST_PATTERN_CHECKSUM	0xa11f4e23
#define GC8034_EXPOSURE_OFFSET		11730000

extern int iReadRegI2C(u8 *a_pSendData, u16 a_sizeSendData,
		       u8 *a_pRecvData, u16 a_sizeRecvData, u16 i2cId);
extern int iWriteRegI2C(u8 *a_pSendData, u16 a_sizeSendData, u16 i2cId);
extern int iBurstWriteReg_multi(u8 *pData, u32 bytes, u16 i2cId,
				u16 transfer_length, u16 timing);

#endif

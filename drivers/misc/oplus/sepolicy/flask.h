/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The kernel makes flask.h while it is built, and a module does not get it.
 * This module only needs the headers that include it to compile; classes and
 * permissions are looked up by name in the ROM's policy.
 */
#ifndef _SELINUX_FLASK_H_
#define _SELINUX_FLASK_H_
#define SECINITSID_NUM 27
#endif

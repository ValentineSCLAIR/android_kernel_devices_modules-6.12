/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Newer drivers name device tree properties with '-', the device trees
 * shipped with 5.10 vendor images name the same properties with '_'.
 */
#ifndef __MTK_DT_NAME_H__
#define __MTK_DT_NAME_H__

#include <linux/of.h>
#include <linux/string.h>

#define MTK_DT_NAME_MAX	64

/* Returns @name if @np has it, else its '_' spelling if @np has that one */
static inline const char *mtk_dt_name(const struct device_node *np,
	const char *name, char buf[MTK_DT_NAME_MAX])
{
	if (!np || of_property_present(np, name) ||
	    strscpy(buf, name, MTK_DT_NAME_MAX) < 0)
		return name;
	strreplace(buf, '-', '_');
	return of_property_present(np, buf) ? buf : name;
}

#endif

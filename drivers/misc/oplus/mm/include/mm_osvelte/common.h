/* SPDX-License-Identifier: GPL-2.0-only */
/* Stand-in for OPlus's mm_osvelte module, which only collects statistics here. */
#ifndef _LH7N_MM_OSVELTE_COMMON_H
#define _LH7N_MM_OSVELTE_COMMON_H

enum { MM_SCENE_DISPLAY_OFF };
static inline void osvelte_set_scene(int scene, bool on) { }

#endif

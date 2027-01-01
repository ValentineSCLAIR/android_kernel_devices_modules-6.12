/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LH7N_GLUE_H
#define LH7N_GLUE_H

int glue_init_speed(void);
int glue_init(void);
void glue_exit(void);
void glue_free(void);

/* What the files in sysfs do for one process, for use in the module */
void fpsgo_com_set_game(int tgid, int on);
void fstb_set_game(int tgid, int on);
void xgf_set_game(int tgid, int on);

/* The hooks of the closed fpsgo.ko */
struct fpsgo_trace_event;
extern struct fpsgo_trace_event *xgf_event_buffer, *fstb_event_buffer;
extern int xgf_event_buffer_size, fstb_event_buffer_size;
extern int (*xgf_est_runtime_fp)(
	int pid, unsigned long long bufID, int tgid, int spid,
	int max_dep_path_num, int max_dep_task_num,
	int ema2_enable, int latest_dep_frames, int ema1_dividend, int do_ex_sub,
	int *raw_dep_list, int *raw_dep_list_num, int max_raw_dep_list_num,
	int *dep_list, int *dep_list_num, int max_dep_list_num,
	int *spid_list, int spid_list_num,
	unsigned long long *raw_t_cpu, unsigned long long *ema_t_cpu,
	unsigned long long *deq_t_cpu, unsigned long long *enq_t_cpu,
	unsigned long long t_dequeue_start, unsigned long long t_dequeue_end,
	unsigned long long t_enqueue_start, unsigned long long t_enqueue_end,
	unsigned long long prev_queue_end_ts, unsigned long long cur_queue_end_ts);
extern void (*xgf_delete_render_info_fp)(int pid, unsigned long long bufID);
extern int (*fstb_get_target_fps_fp)(int pid, unsigned long long bufID, int tgid,
	int dfps_ceiling, int max_dep_path_num, int max_dep_task_num,
	int *target_fps_margin, int *ctrl_fps_tid, int *ctrl_fps_flag,
	unsigned long long cur_queue_end_ts, int eara_is_active, int detect_mode);
int xgf_atomic_read(int op);
int notify_xgf_ko_ready(void);
struct fpsgo_boost_attr;
void fpsgo_reset_attr(struct fpsgo_boost_attr *boost_attr);

#endif

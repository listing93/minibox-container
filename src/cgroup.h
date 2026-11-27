#ifndef MINIBOX_CGROUP_H
#define MINIBOX_CGROUP_H

#include <stdbool.h>
#include <sys/types.h>

/* cpu.max 的週期（微秒）。配額 = CPU 數量 × 週期。 */
#define CGROUP_CPU_PERIOD_US 100000

struct cgroup_limits {
	long long memory_bytes; /* memory.max；0 表示不限制 */
	long cpu_quota_us;      /* cpu.max 的配額；0 表示不限制 */
	long pids_max;          /* pids.max；0 表示不限制 */
};

/* 有沒有設定任何限制。沒有的話就不建立 cgroup，行為和 M1/M2 相同。 */
bool cgroup_limits_enabled(const struct cgroup_limits *limits);

/*
 * 在 clone() 之前呼叫：決定容器 cgroup 要建在哪個父目錄底下，並在父目錄
 * 開啟需要的 controller。父目錄的路徑寫進 parent（長度 PATH_MAX）。
 *
 *   root 模式：     /sys/fs/cgroup/minibox
 *   rootless 模式： minibox 目前所在、由 systemd 委派給使用者的 cgroup
 */
int cgroup_prepare(const struct cgroup_limits *limits, bool rootless,
		   char *parent);

/*
 * 在 clone() 之後、放行子行程之前呼叫：建立 <parent>/<pid>、寫入限制，
 * 再把 pid 移進去。容器 cgroup 的路徑寫進 path（長度 PATH_MAX）。
 */
int cgroup_attach(const char *parent, pid_t pid,
		  const struct cgroup_limits *limits, char *path);

/* exec 呼叫：把自己移進容器的 cgroup，之後 fork 的行程都受同樣的限制。 */
int cgroup_join(const char *path, bool rootless);

/* 容器結束後呼叫：容器裡是否有行程被 OOM killer 殺掉。 */
bool cgroup_oom_killed(const char *path);

/* 容器結束後呼叫：刪除容器的 cgroup 目錄。 */
void cgroup_destroy(const char *path);

#endif /* MINIBOX_CGROUP_H */

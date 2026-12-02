/**
 * Tony Givargis
 * Copyright (C), 2023-2026
 * University of California, Irvine
 *
 * CS 238P - Operating Systems
 * main.c
 *
 * A small "top"-like monitor that refreshes once per second and shows
 * two statistics in each of three categories:
 *
 *   CPU     : utilization (%)       , load average (1/5/15 min)
 *   Memory  : RAM used (%)          , swap used (%)
 *   Network : receive rate (KB/s)   , transmit rate (KB/s)  <- extra credit
 *
 * Portability: the program runs on both Linux and macOS. Only the
 * functions that *read* raw numbers from the OS differ, so there are two
 * sets of them, chosen at compile time with #ifdef __APPLE__:
 *
 *   Linux : plain-text files under /proc, which the kernel generates each
 *           time they are read.
 *   macOS : there is no /proc, so the same numbers come from Mach kernel
 *           calls (host_statistics) and sysctl().
 *
 * Both sets fill the same structs below, so the sampling and display code
 * is shared and does not know which OS it is running on.
 */

#include <signal.h>
#include "system.h"

#ifdef __APPLE__
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/route.h>
#include <mach/mach.h>
#endif

/**
 * Needs:
 *   signal()
 *   macOS only: host_statistics(), host_statistics64(), sysctl(),
 *               sysctlbyname(), getloadavg()
 */

#define INTERVAL_US 1000000 /* refresh period: 1 second */
#define BAR_WIDTH   30      /* width of the text bar drawn for percentages */

/*
 * Most kernel counters are cumulative: they only ever grow, counting
 * from boot. A single reading is therefore meaningless as a "rate". The
 * design used throughout is:
 *
 *   1. take a snapshot of every counter (struct sample),
 *   2. sleep for one interval,
 *   3. take another snapshot,
 *   4. rate = (new - old) / elapsed time.
 */
struct sample {
	uint64_t time_us;          /* when this snapshot was taken */
	unsigned long cpu_busy;    /* CPU ticks spent doing work */
	unsigned long cpu_total;   /* all CPU ticks (busy + idle) */
	unsigned long net_rx;      /* bytes received since boot */
	unsigned long net_tx;      /* bytes transmitted since boot */
};

/*
 * Memory and load average are the exception: the OS reports their
 * current *levels*, not running totals. They are read directly when a
 * frame is drawn and need no previous snapshot.
 */
struct memory {
	unsigned long ram_used_kb;
	unsigned long ram_total_kb;
	unsigned long swap_used_kb;
	unsigned long swap_total_kb;
};

static volatile int done;

static void
_signal_(int signum)
{
	assert( SIGINT == signum );

	done = 1;
}

#ifdef __APPLE__

/*============================================================================
 * macOS readers
 *==========================================================================*/

/* mach_host_self() hands out a new port reference on every call. Asking
   once and caching the result avoids leaking one reference per refresh. */
static mach_port_t
host(void)
{
	static mach_port_t port = MACH_PORT_NULL;

	if (MACH_PORT_NULL == port) {
		port = mach_host_self();
	}
	return port;
}

/*----------------------------------------------------------------------------
 * Category 1: CPU  (host_statistics with HOST_CPU_LOAD_INFO)
 *
 * The kernel keeps cumulative tick counts per state (user, system, idle,
 * nice), summed over all cores. This is the macOS counterpart of the
 * "cpu" line in Linux's /proc/stat.
 *--------------------------------------------------------------------------*/

static int
read_cpu(struct sample *s)
{
	host_cpu_load_info_data_t info;
	mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;

	if (KERN_SUCCESS != host_statistics(host(),
					    HOST_CPU_LOAD_INFO,
					    (host_info_t)&info,
					    &count)) {
		TRACE("host_statistics()");
		return -1;
	}
	s->cpu_busy = info.cpu_ticks[CPU_STATE_USER] +
		info.cpu_ticks[CPU_STATE_SYSTEM] +
		info.cpu_ticks[CPU_STATE_NICE];
	s->cpu_total = s->cpu_busy + info.cpu_ticks[CPU_STATE_IDLE];
	return 0;
}

/* getloadavg() is a BSD library call that reports the 1, 5 and 15 minute
   load averages (the same numbers that top and uptime show). */
static int
read_loadavg(double load[3])
{
	if (3 != getloadavg(load, 3)) {
		TRACE("getloadavg()");
		return -1;
	}
	return 0;
}

/*----------------------------------------------------------------------------
 * Category 2: Memory  (sysctl + host_statistics64 with HOST_VM_INFO64)
 *
 * Total RAM comes from sysctl "hw.memsize". The kernel's VM statistics
 * count pages, and "used" is the same formula Activity Monitor uses for
 * "Memory Used":
 *
 *   app memory (internal - purgeable) + wired + compressed
 *
 * Like MemAvailable on Linux, this leaves out the file cache, which macOS
 * gives back whenever programs need memory.
 *
 * Swap totals come from sysctl "vm.swapusage". macOS grows its swap files
 * on demand, so the total is often 0 until swap is first needed.
 *--------------------------------------------------------------------------*/

static int
read_memory(struct memory *m)
{
	vm_statistics64_data_t vm;
	mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
	struct xsw_usage swap;
	uint64_t total_bytes, used_pages;
	size_t len;

	len = sizeof (total_bytes);
	if (sysctlbyname("hw.memsize", &total_bytes, &len, NULL, 0)) {
		TRACE("sysctlbyname(hw.memsize)");
		return -1;
	}
	if (KERN_SUCCESS != host_statistics64(host(),
					      HOST_VM_INFO64,
					      (host_info64_t)&vm,
					      &count)) {
		TRACE("host_statistics64()");
		return -1;
	}
	len = sizeof (swap);
	if (sysctlbyname("vm.swapusage", &swap, &len, NULL, 0)) {
		TRACE("sysctlbyname(vm.swapusage)");
		return -1;
	}

	used_pages = (uint64_t)vm.internal_page_count - vm.purgeable_count +
		vm.wire_count + vm.compressor_page_count;

	/* page_size() (from system.c) is 16 KB on Apple Silicon and 4 KB on
	   Intel, so it is asked for rather than hard-coded. */
	m->ram_used_kb = (unsigned long)(used_pages * page_size() / 1024);
	m->ram_total_kb = (unsigned long)(total_bytes / 1024);
	m->swap_used_kb = (unsigned long)(swap.xsu_used / 1024);
	m->swap_total_kb = (unsigned long)(swap.xsu_total / 1024);
	return 0;
}

/*----------------------------------------------------------------------------
 * Category 3: Network  (sysctl with NET_RT_IFLIST2)
 *
 * This call returns a buffer of variable-length messages, one per network
 * interface. Messages of type RTM_IFINFO2 carry if_data64 statistics. The
 * same source is used by netstat. Its byte counters are 64-bit, whereas the
 * simpler getifaddrs() API has 32-bit ones that wrap around at 4 GB.
 *
 * Loopback (lo0) is skipped: that traffic never leaves the machine.
 *--------------------------------------------------------------------------*/

static int
read_network(struct sample *s)
{
	int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
	struct if_msghdr2 *ifm;
	char *buf, *p;
	size_t len;

	/* Standard sysctl pattern: the first call (NULL buffer) only reports
	   how many bytes are needed, and the second call fills the buffer. */
	if (sysctl(mib, 6, NULL, &len, NULL, 0)) {
		TRACE("sysctl(NET_RT_IFLIST2)");
		return -1;
	}
	if (!(buf = malloc(len))) {
		TRACE("out of memory");
		return -1;
	}
	if (sysctl(mib, 6, buf, &len, NULL, 0)) {
		FREE(buf);
		TRACE("sysctl(NET_RT_IFLIST2)");
		return -1;
	}

	s->net_rx = s->net_tx = 0;
	/* Each message begins with its own length (ifm_msglen), which is how
	   the loop steps from one message to the next. */
	for (p = buf; p < buf + len; p += ifm->ifm_msglen) {
		ifm = (struct if_msghdr2 *)p;
		if (RTM_IFINFO2 != ifm->ifm_type ||
		    (ifm->ifm_flags & IFF_LOOPBACK)) {
			continue;
		}
		s->net_rx += (unsigned long)ifm->ifm_data.ifi_ibytes;
		s->net_tx += (unsigned long)ifm->ifm_data.ifi_obytes;
	}
	FREE(buf);
	return 0;
}

#else /* Linux */

/*============================================================================
 * Linux readers
 *==========================================================================*/

/*----------------------------------------------------------------------------
 * Category 1: CPU  (/proc/stat and /proc/loadavg)
 *
 * The first line of /proc/stat looks like:
 *   cpu  user nice system idle iowait irq softirq steal ...
 * Every value is a jiffy count (time units since boot). Utilization is
 * the share of jiffies in the last interval that were *not* idle.
 *--------------------------------------------------------------------------*/

static int
read_cpu(struct sample *s)
{
	unsigned long v[8] = { 0 };
	char line[1024];
	FILE *file;
	int i, n;

	if (!(file = fopen("/proc/stat", "r"))) {
		TRACE("fopen(/proc/stat)");
		return -1;
	}
	s->cpu_busy = s->cpu_total = 0;
	/* "cpu " (with a space) is the first line and sums all cores;
	   the per-core "cpu0", "cpu1", ... lines that follow are ignored. */
	if (fgets(line, sizeof (line), file) && !strncmp(line, "cpu ", 4)) {
		/* Older kernels list fewer columns, so accept any count >= 4
		   (idle is the 4th) and leave the rest as zero. */
		n = sscanf(line + 4, "%lu %lu %lu %lu %lu %lu %lu %lu",
			   &v[0], &v[1], &v[2], &v[3],
			   &v[4], &v[5], &v[6], &v[7]);
		if (4 <= n) {
			for (i = 0; i < 8; ++i) {
				s->cpu_total += v[i];
			}
			/* idle (v[3]) + iowait (v[4]) both mean the CPU had
			   nothing to run, so neither counts as busy. */
			s->cpu_busy = s->cpu_total - v[3] - v[4];
		}
	}
	fclose(file);
	return 0;
}

/* /proc/loadavg starts with the 1, 5 and 15 minute load averages:
   "0.52 0.48 0.40 1/123 4567". */
static int
read_loadavg(double load[3])
{
	FILE *file;
	int n;

	if (!(file = fopen("/proc/loadavg", "r"))) {
		TRACE("fopen(/proc/loadavg)");
		return -1;
	}
	n = fscanf(file, "%lf %lf %lf", &load[0], &load[1], &load[2]);
	fclose(file);
	return (3 == n) ? 0 : -1;
}

/*----------------------------------------------------------------------------
 * Category 2: Memory  (/proc/meminfo)
 *
 * Lines look like "MemTotal:  16302868 kB". We match each line against the
 * key we want and pull out the number with sscanf.
 *
 * "Used" RAM is computed as MemTotal - MemAvailable rather than
 * MemTotal - MemFree. MemFree excludes the page cache, which Linux fills
 * aggressively and gives back whenever programs need it. MemAvailable is
 * the kernel's own estimate of what programs can actually still get, and
 * it is also what free(1) and top use.
 *--------------------------------------------------------------------------*/

static int
read_memory(struct memory *m)
{
	unsigned long mem_total, mem_avail, swap_total, swap_free;
	char line[256];
	FILE *file;

	if (!(file = fopen("/proc/meminfo", "r"))) {
		TRACE("fopen(/proc/meminfo)");
		return -1;
	}
	mem_total = mem_avail = swap_total = swap_free = 0;
	while (fgets(line, sizeof (line), file)) {
		/* sscanf returns 0 when the literal key does not match,
		   so each line updates at most one variable. */
		sscanf(line, "MemTotal: %lu", &mem_total);
		sscanf(line, "MemAvailable: %lu", &mem_avail);
		sscanf(line, "SwapTotal: %lu", &swap_total);
		sscanf(line, "SwapFree: %lu", &swap_free);
	}
	fclose(file);

	m->ram_total_kb = mem_total;
	m->ram_used_kb = mem_total - mem_avail;
	m->swap_total_kb = swap_total;
	m->swap_used_kb = swap_total - swap_free;
	return 0;
}

/*----------------------------------------------------------------------------
 * Category 3: Network  (/proc/net/dev)
 *
 * After two header lines, each interface has a line like:
 *   eth0: rx_bytes rx_packets errs drop fifo frame compressed multicast
 *         tx_bytes tx_packets ...
 * We sum the bytes over every interface except loopback ("lo"). Loopback
 * traffic never leaves the machine and would double-count local IPC.
 *--------------------------------------------------------------------------*/

static int
read_network(struct sample *s)
{
	unsigned long rx, tx;
	char line[512];
	char *colon, *name;
	FILE *file;

	if (!(file = fopen("/proc/net/dev", "r"))) {
		TRACE("fopen(/proc/net/dev)");
		return -1;
	}
	s->net_rx = s->net_tx = 0;
	while (fgets(line, sizeof (line), file)) {
		/* Header lines have no ':' after the interface name. */
		if (!(colon = strchr(line, ':'))) {
			continue;
		}
		*colon = '\0';
		/* Interface names are right-aligned with leading spaces. */
		name = line;
		while (isspace((unsigned char)*name)) {
			++name;
		}
		if (!strcmp(name, "lo")) {
			continue;
		}
		/* "%*u" reads a number and discards it, which lets us skip
		   the 7 receive columns between rx_bytes and tx_bytes. */
		if (2 == sscanf(colon + 1,
				"%lu %*u %*u %*u %*u %*u %*u %*u %lu",
				&rx, &tx)) {
			s->net_rx += rx;
			s->net_tx += tx;
		}
	}
	fclose(file);
	return 0;
}

#endif /* __APPLE__ */

/*============================================================================
 * Sampling and display (shared by both operating systems)
 *==========================================================================*/

static int
take_sample(struct sample *s)
{
	s->time_us = ref_time();
	if (read_cpu(s) || read_network(s)) {
		return -1;
	}
	return 0;
}

/* Converts the growth of a counter into a per-second rate. Unsigned
   subtraction gives the right delta even if the counter wraps around. */
static double
rate(unsigned long now, unsigned long before, double seconds)
{
	return (seconds > 0.0) ? (double)(now - before) / seconds : 0.0;
}

/* part / whole as a percentage, guarding against a zero whole (e.g. a
   machine with no swap configured). */
static double
percent(unsigned long part, unsigned long whole)
{
	return whole ? 100.0 * part / whole : 0.0;
}

/* Draws a percentage as a bar, e.g. [##########          ]. */
static void
print_bar(double pct)
{
	int i, filled;

	pct = MAX(0.0, MIN(100.0, pct));
	filled = (int)(pct / 100.0 * BAR_WIDTH + 0.5);
	printf("[");
	for (i = 0; i < BAR_WIDTH; ++i) {
		printf("%c", (i < filled) ? '#' : ' ');
	}
	printf("]");
}

/* Prints a byte rate in the largest unit that keeps it readable. */
static void
print_rate(const char *label, double bytes_per_sec)
{
	if (bytes_per_sec >= 1024.0 * 1024.0) {
		printf("  %-18s %10.2f MB/s\n",
		       label, bytes_per_sec / (1024.0 * 1024.0));
	}
	else {
		printf("  %-18s %10.2f KB/s\n", label, bytes_per_sec / 1024.0);
	}
}

static void
display(const struct sample *old, const struct sample *now)
{
	struct memory mem = { 0, 0, 0, 0 };
	double load[3] = { 0.0, 0.0, 0.0 };
	double seconds, cpu_pct, ram_pct, swap_pct;

	seconds = (now->time_us - old->time_us) / 1e6;

	/* CPU %: the busy share of the ticks that passed this interval. */
	cpu_pct = percent(now->cpu_busy - old->cpu_busy,
			  now->cpu_total - old->cpu_total);

	/* If a read fails, its fields stay at the zeros set above, so the
	   frame still draws instead of the whole monitor stopping. */
	read_loadavg(load);
	read_memory(&mem);
	ram_pct = percent(mem.ram_used_kb, mem.ram_total_kb);
	swap_pct = percent(mem.swap_used_kb, mem.swap_total_kb);

	/* "\033[H" moves the cursor to the top-left and "\033[J" erases
	   everything below it. Redrawing in place this way, as top does,
	   avoids the flicker of clearing the whole screen first. */
	printf("\033[H\033[J");
	printf("CS238P System Monitor  (refresh %.1fs, Ctrl-C to quit)\n\n",
	       INTERVAL_US / 1e6);

	printf("CPU\n");
	printf("  %-18s %9.1f %%  ", "Utilization", cpu_pct);
	print_bar(cpu_pct);
	printf("\n");
	printf("  %-18s %6.2f %6.2f %6.2f   (1, 5, 15 min)\n\n",
	       "Load average", load[0], load[1], load[2]);

	printf("Memory\n");
	printf("  %-18s %9.1f %%  ", "RAM used", ram_pct);
	print_bar(ram_pct);
	printf("  %lu / %lu MB\n",
	       mem.ram_used_kb / 1024, mem.ram_total_kb / 1024);
	printf("  %-18s %9.1f %%  ", "Swap used", swap_pct);
	print_bar(swap_pct);
	printf("  %lu / %lu MB\n\n",
	       mem.swap_used_kb / 1024, mem.swap_total_kb / 1024);

	printf("Network (all interfaces except loopback)\n");
	print_rate("Receive", rate(now->net_rx, old->net_rx, seconds));
	print_rate("Transmit", rate(now->net_tx, old->net_tx, seconds));

	/* stdout is buffered, so flush to show the frame right away. */
	fflush(stdout);
}

int
main(int argc, char *argv[])
{
	struct sample old, now;

	UNUSED(argc);
	UNUSED(argv);

	if (SIG_ERR == signal(SIGINT, _signal_)) {
		TRACE("signal()");
		return -1;
	}

	/* The first snapshot is only a baseline. Without it, the first
	   frame would show averages since boot, not current activity. */
	if (take_sample(&old)) {
		return -1;
	}
	printf("\033[?25l"); /* hide the cursor while the monitor runs */
	while (!done) {
		us_sleep(INTERVAL_US);
		if (take_sample(&now)) {
			break;
		}
		display(&old, &now);
		old = now; /* this snapshot is the next interval's baseline */
	}
	printf("\033[?25h\nDone!\n"); /* show the cursor again */
	return 0;
}

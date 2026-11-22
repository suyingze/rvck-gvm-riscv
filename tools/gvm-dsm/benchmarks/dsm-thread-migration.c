// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Private working-set migration benchmark for a GiantVM DSM guest.
 *
 * One thread first touches every page while pinned to source_cpu. It then
 * stays local, moves within the same physical node, moves to another physical
 * node, or repeatedly moves between nodes. No application page is shared with
 * another thread, so cross-node DSM traffic is caused by execution placement.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum run_mode {
	MODE_FIXED,
	MODE_SAME_NODE,
	MODE_CROSS_NODE,
	MODE_PINGPONG,
	MODE_NATURAL,
};

struct config {
	enum run_mode mode;
	const char *mode_name;
	const char *ready_token;
	unsigned int source_cpu;
	unsigned int target_cpu;
	size_t bytes;
	unsigned long passes;
	unsigned long rounds;
};

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --mode fixed|same-node|cross-node|pingpong|natural "
		"[options]\n"
		"Options:\n"
		"  --bytes N       private working-set bytes (default 1048576)\n"
		"  --source-cpu N  first-touch CPU (default 0)\n"
		"  --target-cpu N  destination CPU; mode default is 0, 1, or 2\n"
		"  --passes N      target/natural passes (default 3)\n"
		"  --rounds N      CPU0/target ping-pong rounds (default 4)\n"
		"  --ready-token S pause before migration until one input byte arrives\n",
		prog);
}

static unsigned long parse_ulong(const char *name, const char *value)
{
	char *end = NULL;
	unsigned long parsed;

	errno = 0;
	parsed = strtoul(value, &end, 10);
	if (errno || !end || *end != '\0') {
		fprintf(stderr, "invalid %s: %s\n", name, value);
		exit(EXIT_FAILURE);
	}
	return parsed;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) < 0) {
		perror("clock_gettime");
		exit(EXIT_FAILURE);
	}
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) +
	       (uint64_t)ts.tv_nsec;
}

static void pin_cpu(unsigned int cpu)
{
	cpu_set_t set;
	unsigned int attempts;

	if (cpu >= CPU_SETSIZE) {
		fprintf(stderr, "CPU %u exceeds CPU_SETSIZE\n", cpu);
		exit(EXIT_FAILURE);
	}

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) < 0) {
		fprintf(stderr, "sched_setaffinity(cpu=%u): %s\n",
			cpu, strerror(errno));
		exit(EXIT_FAILURE);
	}

	for (attempts = 0; attempts < 100000; attempts++) {
		if (sched_getcpu() == (int)cpu)
			return;
		sched_yield();
	}
	fprintf(stderr, "task did not reach CPU %u\n", cpu);
	exit(EXIT_FAILURE);
}

static void allow_cpus(unsigned int first, unsigned int last)
{
	cpu_set_t set;
	unsigned int cpu;

	if (last >= CPU_SETSIZE || first > last) {
		fprintf(stderr, "invalid natural CPU range %u-%u\n", first, last);
		exit(EXIT_FAILURE);
	}
	CPU_ZERO(&set);
	for (cpu = first; cpu <= last; cpu++)
		CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) < 0) {
		perror("sched_setaffinity(natural)");
		exit(EXIT_FAILURE);
	}
}

static uint64_t sweep_pages(unsigned char *area, size_t pages,
			    size_t page_size, uint64_t sequence)
{
	uint64_t checksum = UINT64_C(0xcbf29ce484222325);
	size_t page;

	for (page = 0; page < pages; page++) {
		volatile uint64_t *word;
		uint64_t value;

		word = (volatile uint64_t *)(area + page * page_size);
		value = *word;
		value += UINT64_C(0x9e3779b97f4a7c15) + sequence + page;
		*word = value;
		checksum ^= value + page;
		checksum *= UINT64_C(0x100000001b3);
	}
	return checksum;
}

static uint64_t measured_sweep(unsigned char *area, size_t pages,
			       size_t page_size, uint64_t sequence,
			       const char *phase, unsigned long index,
			       uint64_t *checksum)
{
	int start_cpu = sched_getcpu();
	uint64_t start = now_ns();
	uint64_t elapsed;

	*checksum ^= sweep_pages(area, pages, page_size, sequence);
	elapsed = now_ns() - start;
	printf("PHASE name=%s index=%lu start_cpu=%d end_cpu=%d "
	       "elapsed_ns=%" PRIu64 " checksum=0x%016" PRIx64 "\n",
	       phase, index, start_cpu, sched_getcpu(), elapsed, *checksum);
	return elapsed;
}

static void migrate_and_report(unsigned int from, unsigned int to)
{
	uint64_t start = now_ns();

	pin_cpu(to);
	printf("MIGRATE from_cpu=%u to_cpu=%u observed_cpu=%d elapsed_ns=%" PRIu64
	       "\n", from, to, sched_getcpu(), now_ns() - start);
}

static void wait_for_release(const char *token)
{
	char byte;
	ssize_t received;

	if (!token)
		return;
	printf("READY token=%s\n", token);
	fflush(stdout);
	do {
		received = read(STDIN_FILENO, &byte, sizeof(byte));
	} while (received < 0 && errno == EINTR);
	if (received != sizeof(byte)) {
		fprintf(stderr, "failed to receive release byte: %s\n",
			received < 0 ? strerror(errno) : "end of input");
		exit(EXIT_FAILURE);
	}
	printf("RELEASE token=%s byte=0x%02x\n", token,
	       (unsigned int)(unsigned char)byte);
}

static int parse_mode(struct config *cfg, const char *value)
{
	if (!strcmp(value, "fixed")) {
		cfg->mode = MODE_FIXED;
		cfg->mode_name = "fixed";
		cfg->target_cpu = cfg->source_cpu;
	} else if (!strcmp(value, "same-node")) {
		cfg->mode = MODE_SAME_NODE;
		cfg->mode_name = "same-node";
		cfg->target_cpu = 1;
	} else if (!strcmp(value, "cross-node")) {
		cfg->mode = MODE_CROSS_NODE;
		cfg->mode_name = "cross-node";
		cfg->target_cpu = 2;
	} else if (!strcmp(value, "pingpong")) {
		cfg->mode = MODE_PINGPONG;
		cfg->mode_name = "pingpong";
		cfg->target_cpu = 2;
	} else if (!strcmp(value, "natural")) {
		cfg->mode = MODE_NATURAL;
		cfg->mode_name = "natural";
		cfg->target_cpu = 2;
	} else {
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct config cfg = {
		.mode = MODE_FIXED,
		.mode_name = NULL,
		.source_cpu = 0,
		.target_cpu = 0,
		.bytes = 1024 * 1024,
		.passes = 3,
		.rounds = 4,
	};
	unsigned char *area = NULL;
	unsigned long i;
	unsigned int current_cpu;
	unsigned int natural_transitions = 0;
	unsigned int cpu_counts[CPU_SETSIZE] = { 0 };
	long system_page_size;
	size_t page_size;
	size_t pages;
	uint64_t checksum = 0;
	uint64_t total_ns = 0;
	int target_overridden = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 1; i < (unsigned long)argc; i++) {
		if (!strcmp(argv[i], "--mode") && i + 1 < (unsigned long)argc) {
			if (parse_mode(&cfg, argv[++i])) {
				usage(argv[0]);
				return EXIT_FAILURE;
			}
		} else if (!strcmp(argv[i], "--bytes") &&
			   i + 1 < (unsigned long)argc) {
			cfg.bytes = parse_ulong("bytes", argv[++i]);
		} else if (!strcmp(argv[i], "--source-cpu") &&
			   i + 1 < (unsigned long)argc) {
			cfg.source_cpu = parse_ulong("source-cpu", argv[++i]);
		} else if (!strcmp(argv[i], "--target-cpu") &&
			   i + 1 < (unsigned long)argc) {
			cfg.target_cpu = parse_ulong("target-cpu", argv[++i]);
			target_overridden = 1;
		} else if (!strcmp(argv[i], "--passes") &&
			   i + 1 < (unsigned long)argc) {
			cfg.passes = parse_ulong("passes", argv[++i]);
		} else if (!strcmp(argv[i], "--rounds") &&
			   i + 1 < (unsigned long)argc) {
			cfg.rounds = parse_ulong("rounds", argv[++i]);
		} else if (!strcmp(argv[i], "--ready-token") &&
			   i + 1 < (unsigned long)argc) {
			cfg.ready_token = argv[++i];
		} else {
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	if (!cfg.mode_name || !cfg.bytes || !cfg.passes || !cfg.rounds) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}
	if (!target_overridden) {
		if (cfg.mode == MODE_FIXED)
			cfg.target_cpu = cfg.source_cpu;
		else if (cfg.mode == MODE_SAME_NODE)
			cfg.target_cpu = 1;
		else
			cfg.target_cpu = 2;
	}

	system_page_size = sysconf(_SC_PAGESIZE);
	if (system_page_size <= 0) {
		perror("sysconf(_SC_PAGESIZE)");
		return EXIT_FAILURE;
	}
	page_size = (size_t)system_page_size;
	if (cfg.bytes > SIZE_MAX - page_size) {
		fprintf(stderr, "invalid page size or byte count\n");
		return EXIT_FAILURE;
	}
	pages = (cfg.bytes + page_size - 1) / page_size;
	cfg.bytes = pages * page_size;
	if (posix_memalign((void **)&area, page_size, cfg.bytes)) {
		perror("posix_memalign");
		return EXIT_FAILURE;
	}
	if (madvise(area, cfg.bytes, MADV_NOHUGEPAGE) < 0)
		fprintf(stderr, "warning: MADV_NOHUGEPAGE: %s\n", strerror(errno));

	printf("CONFIG mode=%s bytes=%zu pages=%zu page_size=%zu "
	       "source_cpu=%u target_cpu=%u passes=%lu rounds=%lu\n",
	       cfg.mode_name, cfg.bytes, pages, page_size, cfg.source_cpu,
	       cfg.target_cpu, cfg.passes, cfg.rounds);

	pin_cpu(cfg.source_cpu);
	total_ns += measured_sweep(area, pages, page_size, 1, "first_touch", 0,
				   &checksum);
	total_ns += measured_sweep(area, pages, page_size, 2, "source_steady", 0,
				   &checksum);
	wait_for_release(cfg.ready_token);

	if (cfg.mode == MODE_PINGPONG) {
		current_cpu = cfg.source_cpu;
		for (i = 0; i < cfg.rounds; i++) {
			unsigned int next = current_cpu == cfg.source_cpu ?
					    cfg.target_cpu : cfg.source_cpu;

			migrate_and_report(current_cpu, next);
			current_cpu = next;
			total_ns += measured_sweep(area, pages, page_size, i + 3,
						   "pingpong", i, &checksum);
		}
	} else if (cfg.mode == MODE_NATURAL) {
		int previous_cpu;

		allow_cpus(0, 3);
		previous_cpu = sched_getcpu();
		for (i = 0; i < cfg.passes; i++) {
			int observed;

			total_ns += measured_sweep(area, pages, page_size, i + 3,
						   "natural", i, &checksum);
			observed = sched_getcpu();
			if (observed >= 0 && observed < CPU_SETSIZE)
				cpu_counts[observed]++;
			if (observed != previous_cpu)
				natural_transitions++;
			previous_cpu = observed;
			sched_yield();
		}
		printf("SCHED transitions=%u cpu0_passes=%u cpu1_passes=%u "
		       "cpu2_passes=%u cpu3_passes=%u\n",
		       natural_transitions, cpu_counts[0], cpu_counts[1],
		       cpu_counts[2], cpu_counts[3]);
	} else {
		migrate_and_report(cfg.source_cpu, cfg.target_cpu);
		for (i = 0; i < cfg.passes; i++)
			total_ns += measured_sweep(area, pages, page_size, i + 3,
						   i ? "target_steady" :
						       "target_first",
						   i, &checksum);
	}

	printf("RESULT mode=%s bytes=%zu pages=%zu total_ns=%" PRIu64
	       " checksum=0x%016" PRIx64 " final_cpu=%d\n",
	       cfg.mode_name, cfg.bytes, pages, total_ns, checksum,
	       sched_getcpu());
	free(area);
	return EXIT_SUCCESS;
}

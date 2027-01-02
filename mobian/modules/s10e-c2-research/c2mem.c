/* c2mem CPU ROUNDS SLEEP_US [KB]: does a core keep what it wrote when it powers down in idle?
 * Pinned to CPU: fill a buffer (small enough to stay in the core's own caches), sleep so the core goes idle,
 * then check it; every second round the check runs on another CPU, so the data has to come out of the sleeping
 * core's caches. Prints mismatches and how often the core's idle state 2 was used meanwhile. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void pin(int cpu)
{
	cpu_set_t s;

	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	if (sched_setaffinity(0, sizeof(s), &s)) {
		perror("affinity");
		exit(2);
	}
}

static long usage(int cpu, int state)
{
	char p[96];
	long v = -1;
	FILE *f;

	snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpuidle/state%d/usage", cpu, state);
	f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%ld", &v) != 1)
			v = -1;
		fclose(f);
	}
	return v;
}

int main(int argc, char **argv)
{
	int cpu = atoi(argv[1]), rounds = atoi(argv[2]), us = atoi(argv[3]);
	size_t n = (argc > 4 ? atoi(argv[4]) : 96) * 1024 / 8;
	uint64_t *b = aligned_alloc(4096, n * 8), bad = 0, seed = 0x9e3779b97f4a7c15ull;
	struct timespec ts = { us / 1000000, (us % 1000000) * 1000L };
	long u0 = usage(cpu, 2), slept = 0;
	int other = cpu < 4 ? (cpu + 1) % 4 : cpu ^ 1;

	memset(b, 0, n * 8);
	for (int r = 0; r < rounds; r++) {
		long a;

		pin(cpu);
		for (size_t i = 0; i < n; i++)
			b[i] = (seed + r) * (2 * i + 1);
		a = usage(cpu, 2);
		nanosleep(&ts, NULL);
		if (usage(cpu, 2) > a)
			slept++;
		if (r & 1)
			pin(other);
		for (size_t i = 0; i < n; i++)
			if (b[i] != (seed + r) * (2 * i + 1))
				bad++;
	}
	printf("cpu%d: %d rounds of %zu KB, %d us asleep: %llu bad words; state2 used %ld times, in %ld of the rounds\n",
	       cpu, rounds, n * 8 / 1024, us, (unsigned long long)bad, usage(cpu, 2) - u0, slept);
	return bad ? 1 : 0;
}

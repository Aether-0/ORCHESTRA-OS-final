// SPDX-License-Identifier: MIT
// Sanity check for weighted service. Two CPU-bound tasks share one CPU.
#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t ns(clockid_t id)
{
    struct timespec t;
    if (clock_gettime(id, &t) != 0) _exit(2);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
    int level = argc == 2 ? atoi(argv[1]) : 5;
    if (argc > 2 || (level != 5 && level != 19)) return 2;
    cpu_set_t mask;
    pid_t children[2] = {0};
    uint64_t *times = mmap(NULL, 2*sizeof(*times), PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (times == MAP_FAILED || sched_getaffinity(0, sizeof(mask), &mask))
        return 1;
    size_t cpu = 0;
    while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &mask)) ++cpu;
    if (cpu == CPU_SETSIZE) return 1;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    uint64_t start = ns(CLOCK_MONOTONIC) + 250000000ULL;
    pid_t parent = getpid();
    for (int i = 0; i < 2; ++i) {
        children[i] = fork();
        if (children[i] < 0) {
            if (i) { kill(children[0], SIGKILL); waitpid(children[0], NULL, 0); }
            return 1;
        }
        if (!children[i]) {
            alarm(8);
            struct timespec wake = {(time_t)(start / 1000000000ULL),
                                    (long)(start % 1000000000ULL)};
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
                sched_setaffinity(0, sizeof(mask), &mask) ||
                setpriority(PRIO_PROCESS, 0, i * level) ||
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake, NULL))
                _exit(3);
            uint64_t t0 = ns(CLOCK_PROCESS_CPUTIME_ID);
            volatile unsigned long x = 1;
            while (ns(CLOCK_MONOTONIC) < start + 3000000000ULL)
                for (int j = 0; j < 8192; ++j) x = 3UL*x + 1UL;
            times[i] = ns(CLOCK_PROCESS_CPUTIME_ID) - t0;
            _exit(0);
        }
    }
    int failed = 0;
    for (int i = 0; i < 2; ++i) {
        int status;
        if (waitpid(children[i], &status, 0) != children[i] ||
            !WIFEXITED(status) || WEXITSTATUS(status) || !times[i]) failed = 1;
    }
    if (failed) return 1;
    uint64_t total = times[0] + times[1];
    unsigned int share = (unsigned int)((times[0] * 100u + total / 2u) / total);
    printf("CPU %zu   nice 0 / +%d    %llu / %llu ms    share %u / %u %%\n",
           cpu, level, times[0]/1000000ULL, times[1]/1000000ULL, share, 100u - share);
    return 0;
}

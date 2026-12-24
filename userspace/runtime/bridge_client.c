/* SPDX-License-Identifier: MIT */
/* Bounded stream IPC for optional kernel directives. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../../kernel/sched_ext/include/orchestra_bridge_abi_v2.h"

#include "bridge_client.h"
#include "actions.h"
#include "clock.h"
#include "shared.h"

bool canonical_action_to_wire(action_t action, uint32_t *wire_action) {
    if (wire_action == NULL) return false;
    switch (action) {
        case ACT_RUN: *wire_action = ORCHESTRA_ACTION_RUN; return true;
        case ACT_SLEEP: *wire_action = ORCHESTRA_ACTION_SLEEP; return true;
        case ACT_MIGRATE: *wire_action = ORCHESTRA_ACTION_MIGRATE; return true;
        case ACT_THROTTLE: *wire_action = ORCHESTRA_ACTION_THROTTLE; return true;
        case ACT_YIELD: *wire_action = ORCHESTRA_ACTION_YIELD; return true;
        default: return false;
    }
}

#define BRIDGE_IO_TIMEOUT_NS UINT64_C(1000000000)

static bool bridge_wait_fd(int fd, short events, uint64_t deadline) {
    while (!stop_requested()) {
        uint64_t now = monotonic_ns();
        if (now >= deadline) { errno = ETIMEDOUT; return false; }
        uint64_t remaining_ms = (deadline - now + UINT64_C(999999))
                              / UINT64_C(1000000);
        int wait_ms = remaining_ms > 50u ? 50 : (int)remaining_ms;
        struct pollfd ready = { .fd = fd, .events = events };
        int result = poll(&ready, 1, wait_ms);
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) return false;
        if (result > 0 && (ready.revents & (events | POLLHUP | POLLERR)))
            return true;
        if (result > 0 && (ready.revents & POLLNVAL)) {
            errno = EBADF;
            return false;
        }
    }
    errno = EINTR;
    return false;
}

static bool fd_write_full(int fd, const void *buffer, size_t size) {
    const uint8_t *cursor = buffer;
    size_t offset = 0;
    uint64_t deadline = monotonic_ns() + BRIDGE_IO_TIMEOUT_NS;
    while (offset < size) {
        if (!bridge_wait_fd(fd, POLLOUT, deadline)) return false;
        ssize_t count = write(fd, cursor + offset, size - offset);
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (count <= 0) return false;
        offset += (size_t)count;
    }
    return true;
}

static bool fd_read_full(int fd, void *buffer, size_t size) {
    uint8_t *cursor = buffer;
    size_t offset = 0;
    uint64_t deadline = monotonic_ns() + BRIDGE_IO_TIMEOUT_NS;
    while (offset < size) {
        if (!bridge_wait_fd(fd, POLLIN, deadline)) return false;
        ssize_t count = read(fd, cursor + offset, size - offset);
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (count <= 0) return false;
        offset += (size_t)count;
    }
    return true;
}

static void kernel_bridge_close_fds(kernel_bridge_session_t *session) {
    if (session->request_fd >= 0) close(session->request_fd);
    if (session->response_fd >= 0) close(session->response_fd);
    session->request_fd = -1;
    session->response_fd = -1;
}


/* Keep pipe endpoints out of the standard descriptor range. A service may
 * start with stdin closed. A no-op dup2(0, 0) would retain O_CLOEXEC and
 * closing the original descriptors would then close the child's stdin. */
static bool stream_pipe(int fd[2]) {
    if (pipe2(fd, O_CLOEXEC) != 0) return false;
    for (int i = 0; i < 2; i++) {
        if (fd[i] > STDERR_FILENO) continue;
        int copy = fcntl(fd[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (copy < 0) return false;
        close(fd[i]);
        fd[i] = copy;
    }
    return true;
}

bool kernel_bridge_start(kernel_bridge_session_t *session,
                         const char *bridge_path) {
    int requests[2] = {-1, -1};
    int responses[2] = {-1, -1};
    pid_t pid;

    memset(session, 0, sizeof(*session));
    session->request_fd = -1;
    session->response_fd = -1;
    if (!stream_pipe(requests) || !stream_pipe(responses)) {
        int saved_errno = errno;
        if (requests[0] >= 0) close(requests[0]);
        if (requests[1] >= 0) close(requests[1]);
        if (responses[0] >= 0) close(responses[0]);
        if (responses[1] >= 0) close(responses[1]);
        errno = saved_errno;
        return false;
    }
    pid_t owner = getpid();
    pid = fork();
    if (pid < 0) {
        close(requests[0]); close(requests[1]);
        close(responses[0]); close(responses[1]);
        return false;
    }
    if (pid == 0) {
        /* Avoid orphaned workers or streams if the parent dies before
         * normal cleanup. Cover the window between fork and prctl too. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != owner)
            _exit(125);
        if (dup2(requests[0], STDIN_FILENO) < 0
            || dup2(responses[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(requests[0]); close(requests[1]);
        close(responses[0]); close(responses[1]);
        execl(bridge_path, bridge_path, "--stream", (char *)NULL);
        _exit(127);
    }
    close(requests[0]);
    close(responses[1]);
    session->request_fd = requests[1];
    session->response_fd = responses[0];
    session->pid = pid;
    session->next_sequence = 1;
    session->active = true;
    if (fcntl(requests[1], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(responses[0], F_SETFL, O_NONBLOCK) < 0) {
        int saved_errno = errno;
        kernel_bridge_stop(session);
        errno = saved_errno;
        return false;
    }
    return true;
}

bool kernel_bridge_prepare(kernel_bridge_session_t *session,
                           const worker_block_t *workers,
                           const pid_t pids[MAX_WORKERS]) {
    if (!session->active || session->next_sequence != 1 ||
        workers->worker_count < 1 || workers->worker_count > MAX_WORKERS)
        return false;
    for (int i = 0; i < workers->worker_count; i++) {
        if (atomic_load(&workers->worker[i].exempt_rt)) continue;
        if (pids[i] <= 0) return false;
        struct bridge_stream_request req = {
            .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
            .value_size = sizeof(req), .sequence = session->next_sequence++,
            .stream_flags = BRIDGE_STREAM_F_SESSION | BRIDGE_STREAM_F_PREPARE,
            .target_tid = (uint32_t)pids[i]
        };
        struct bridge_stream_response res;
        if (!fd_write_full(session->request_fd, &req, sizeof(req)) ||
            !fd_read_full(session->response_fd, &res, sizeof(res)) ||
            res.magic != BRIDGE_STREAM_MAGIC || res.abi_version != ORCHESTRA_ABI_VERSION ||
            res.value_size != sizeof(res) || res.sequence != req.sequence ||
            res.status || res.generation) {
            fprintf(stderr, "Bridge preparation failed for worker %d\n", i);
            return false;
        }
    }
    session->prepared = true;
    return true;
}

bool kernel_bridge_stop(kernel_bridge_session_t *session) {
    int status;

    if (!session->active) return true;
    kernel_bridge_close_fds(session);
    /* Closing stdin normally terminates the stream. A stopped or hung child
     * gets a bounded grace period followed by termination and kill. */
    for (unsigned int phase = 0; phase < 3u; phase++) {
        uint64_t deadline = monotonic_ns() + UINT64_C(200000000);
        if (phase == 1u) (void)kill(session->pid, SIGTERM);
        if (phase == 2u) (void)kill(session->pid, SIGKILL);
        do {
            pid_t result = waitpid(session->pid, &status, WNOHANG);
            if (result == session->pid || (result < 0 && errno == ECHILD)) {
                session->active = false;
                return result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            }
            struct timespec pause = { .tv_sec = 0, .tv_nsec = 1000000 };
            (void)nanosleep(&pause, NULL);
        } while (monotonic_ns() < deadline);
    }
    fprintf(stderr, "Bridge child did not reap within the shutdown deadline\n");
    session->active = false;
    return false;
}

static uint32_t signal_permille(double value) {
    if (!isfinite(value) || value <= 0.0) return 0;
    if (value >= 1.0) return BRIDGE_SIGNAL_SCALE;
    return (uint32_t)llround(value * (double)BRIDGE_SIGNAL_SCALE);
}

/* Prepared sleepers share one absolute limit from sampling. The controller
 * still caps actual deferral. Never renew it after a delay or retry. */
static uint64_t frame_sleep_deadline(const signal_payload_t *signal) {
    uint64_t tick_ns = signal->max_age_ns / FRAME_MAX_AGE_MULTIPLIER;
    uint64_t budget = tick_ns - tick_ns / 5u;
    if (budget > UINT64_C(80000000)) budget = UINT64_C(80000000);
    if (!budget || signal->monotonic_ns > UINT64_MAX - budget) return 0;
    return signal->monotonic_ns + budget;
}

static bool prepare_bridge_request(kernel_bridge_session_t *session,
                                  struct bridge_stream_request *out, pid_t tid,
                                  int worker_index,
                                  const worker_snapshot_t *snapshot,
                                  const signal_payload_t *signal,
                                  const coord_metrics_t *metrics,
                                  bool publish_signal,
                                  bool require_signal,
                                  uint64_t frame_max_age_ns,
                                  uint32_t controller_state,
                                  uint32_t policy_mode,
                                  uint64_t policy_generation) {
    if (session->next_sequence == 0 || session->next_sequence == UINT64_MAX)
        return false;
    struct bridge_stream_request request = {
        .magic = BRIDGE_STREAM_MAGIC,
        .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(request),
        .sequence = session->next_sequence++,
        .target_tid = (uint32_t)tid,
        .target_cpu = ORCHESTRA_CPU_ANY,
        .controller_state = controller_state,
        .policy_mode = policy_mode,
        .policy_generation = policy_generation,
        .expiry_duration_ns = frame_max_age_ns,
        .signal_sequence = publish_signal && signal != NULL ? signal->sequence : 0,
        .signal_max_age_ns = publish_signal && signal != NULL
            ? (signal->max_age_ns > BRIDGE_SIGNAL_MAX_AGE_NS
                ? BRIDGE_SIGNAL_MAX_AGE_NS : signal->max_age_ns) : 0,
        .stream_flags = BRIDGE_STREAM_F_SESSION
            | (publish_signal ? BRIDGE_STREAM_F_PUBLISH_SIGNAL : 0u)
            | (require_signal ? BRIDGE_STREAM_F_REQUIRE_SIGNAL : 0u)
    };
    uint32_t wire_action;
    uint64_t now = monotonic_ns();

    if (publish_signal && signal != NULL && metrics != NULL) {
        request.signal_tier = signal->tier;
        request.signal_source_id = signal->source_id;
        request.signal_key_epoch = signal->key_epoch;
        request.signal_directive = signal->directive;
        request.signal_state_schema_version = signal->state_schema_version;
        request.signal_prediction_used = signal->prediction_used;
        request.signal_confidence_permille = signal_permille(signal->confidence);
        request.signal_cpu_now_permille = signal_permille(signal->cpu_now);
        request.signal_cpu_pred_permille = signal_permille(signal->cpu_pred);
        request.signal_decision_cpu_permille = signal_permille(signal->decision_cpu);
        request.signal_memory_pressure_permille =
            signal_permille(signal->memory_pressure);
        request.signal_thermal_permille = signal_permille(signal->thermal_proxy);
        request.signal_s1_permille = signal_permille(metrics->s1);
        request.signal_s2_permille = signal_permille(metrics->s2);
        request.signal_s3_permille = signal_permille(metrics->s3);
        request.signal_s4_permille = signal_permille(metrics->s4);
        request.signal_q_permille = signal_permille(metrics->q);
    }

    if (!canonical_action_to_wire(snapshot->action, &wire_action))
        wire_action = ORCHESTRA_ACTION_RUN;
    request.action = wire_action;
    if (snapshot->action == ACT_SLEEP) {
        request.not_before_ns = session->prepared && signal ?
            frame_sleep_deadline(signal) : now + UINT64_C(35000000);
        if (!request.not_before_ns) return false;
    } else if (snapshot->action == ACT_THROTTLE) {
        request.throttle_period_ns = UINT64_C(27000000);
        request.throttle_budget_ns = UINT64_C(2000000);
    } else if (snapshot->action == ACT_MIGRATE) {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (sched_getaffinity(tid, sizeof(allowed), &allowed) != 0) return false;
        int target = migration_target(&allowed, snapshot->cpu_before_action, worker_index);
        if (target < 0) return false;
        request.target_cpu = (uint32_t)target;
    }
    *out = request;
    return true;
}

static bool accept_bridge_response(kernel_bridge_session_t *session,
                                   int *reply_status, int worker_index,
                                   const struct bridge_stream_request *request,
                                   const struct bridge_stream_response *response) {
    if (response->magic != BRIDGE_STREAM_MAGIC
        || response->abi_version != ORCHESTRA_ABI_VERSION
        || response->value_size != sizeof(*response)
        || response->sequence != request->sequence) {
        return false;
    }
    /* The first response can follow a previous controller session. From
     * then on the writer lock guarantees exactly one reservation per reply. */
    if (!response->generation || (session->last_generation &&
        (session->last_generation == UINT64_MAX ||
         response->generation != session->last_generation + 1u))) {
        fprintf(stderr, "Invalid bridge generation %llu after %llu (status=%d)\n",
                (unsigned long long)response->generation,
                (unsigned long long)session->last_generation, response->status);
        return false;
    }
    session->last_generation = response->generation;
    *reply_status = response->status;
    if (response->status == BRIDGE_STREAM_SLEEP_ELAPSED &&
        request->action == ORCHESTRA_ACTION_SLEEP && request->not_before_ns &&
        request->not_before_ns <= monotonic_ns() && response->generation) {
        /* The nonzero worker status records that SLEEP was not accepted. */
        fprintf(stderr, "Bridge SLEEP elapsed, RUN published for worker %d\n",
                worker_index);
        return true;
    }
    return response->status == 0 && response->generation != 0;
}

bool publish_kernel_decisions(kernel_bridge_session_t *session,
                              worker_block_t *workers,
                              const pid_t pids[MAX_WORKERS],
                              uint64_t frame_sequence,
                              uint64_t frame_max_age_ns,
                              const signal_bus_t *bus,
                              const signal_payload_t *signal,
                              const coord_metrics_t *metrics,
                              uint64_t policy_generation) {
    /* Bound both directions to one Linux pipe page, even for 64 workers.
     * The bridge still validates and commits one ordered record at a time. */
    enum { batch_limit = 8 };
    struct bridge_stream_request requests[batch_limit];
    struct bridge_stream_response responses[batch_limit];
    _Static_assert(sizeof(requests) <= PIPE_BUF && sizeof(responses) <= PIPE_BUF,
                   "bridge batch must fit in a pipe");
    int indices[batch_limit];
    bool signal_published = false;
    worker_snapshot_t decisions[MAX_WORKERS];
    int replies[MAX_WORKERS] = {0};

    if (workers->worker_count <= 0 || workers->worker_count > MAX_WORKERS)
        return false;
    /* Do not publish the first task until the full local frame is ready.
     * Remote I/O errors still terminate the trial and suppress checkpoints. */
    for (int i = 0; i < workers->worker_count; ++i) {
        if (!read_worker_snapshot(&workers->worker[i], &decisions[i]) ||
            !decisions[i].alive || pids[i] <= 0 ||
            (!decisions[i].exempt_rt && (decisions[i].fallback_active ||
             decisions[i].accepted_sequence != frame_sequence))) {
            fprintf(stderr, "Worker %d unavailable for bridge frame %llu\n",
                    i, (unsigned long long)frame_sequence);
            return false;
        }
    }
    for (int i = 0; i < workers->worker_count;) {
        size_t count = 0;
        for (; i < workers->worker_count && count < batch_limit; ++i) {
            if (decisions[i].exempt_rt) continue;
            /* Legacy sleepers have individual 35 ms submission deadlines. */
            if (!session->prepared && count && decisions[i].action == ACT_SLEEP) break;
            if (!prepare_bridge_request(session, &requests[count], pids[i], i,
                    &decisions[i], signal, metrics, !signal_published, true,
                    frame_max_age_ns,
                    (uint32_t)atomic_load_explicit(&bus->controller_state, memory_order_relaxed),
                    (uint32_t)atomic_load_explicit(&bus->policy_mode, memory_order_relaxed),
                    policy_generation))
                return false;
            indices[count++] = i;
            signal_published = true;
        }
        if (!count) continue;
        if (!fd_write_full(session->request_fd, requests, count * sizeof(*requests)) ||
            !fd_read_full(session->response_fd, responses, count * sizeof(*responses))) {
            fprintf(stderr, "Bridge I/O failed at frame %llu\n", (unsigned long long)frame_sequence);
            return false;
        }
        for (size_t j = 0; j < count; ++j) {
            int worker = indices[j];
            if (!accept_bridge_response(session, &replies[worker], worker,
                                         &requests[j], &responses[j])) {
                fprintf(stderr, "Bridge worker %d failed at frame %llu\n",
                        worker, (unsigned long long)frame_sequence);
                return false;
            }
        }
    }
    if (!signal_published) {
        fprintf(stderr, "No worker ready to publish frame %llu\n",
                (unsigned long long)frame_sequence);
        return false;
    }

    /* Wake the workers as one group after all readbacks. The kernel
     * writes are sequential, and failed frames never receive a local ACK. */
    for (int i = 0; i < workers->worker_count; ++i) {
        if (decisions[i].exempt_rt) continue;
        worker_state_t *w = &workers->worker[i];
        atomic_store_explicit(&w->kernel_publish_status, replies[i], memory_order_relaxed);
        atomic_store_explicit(&w->kernel_publish_sequence, frame_sequence, memory_order_release);
    }
    signal_runtime_event(&workers->reply_event);
    return true;
}

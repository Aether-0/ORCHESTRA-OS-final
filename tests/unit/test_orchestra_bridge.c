#define ORCHESTRA_BRIDGE_UNIT_TEST 1
#include "../../kernel/sched_ext/bridge/orchestra_bridge.c"

#include <assert.h>
#include <sys/wait.h>

static void test_checked_parsing(void)
{
    uint32_t u32;
    uint64_t u64;

    assert(parse_u32("1", 1, 100, &u32) && u32 == 1);
    assert(parse_u32("100", 1, 100, &u32) && u32 == 100);
    assert(!parse_u32("0", 1, 100, &u32));
    assert(!parse_u32("101", 1, 100, &u32));
    assert(!parse_u32("-1", 0, UINT32_MAX, &u32));
    assert(!parse_u32("7x", 0, UINT32_MAX, &u32));
    assert(!parse_u32(" 7", 0, UINT32_MAX, &u32));
    assert(!parse_u64("1", 0, UINT64_MAX, NULL));
    assert(!checked_add_u64(1, 1, NULL));
    assert(parse_u64("18446744073709551615", 0, UINT64_MAX, &u64));
    assert(u64 == UINT64_MAX);
    assert(!parse_u64("18446744073709551616", 0, UINT64_MAX, &u64));
}

static void test_proc_stat_parser(void)
{
    const char *line =
        "123 (worker name with ) parens) R 1 2 3 4 5 6 7 8 9 10 11 12 13 "
        "14 15 16 17 18 987654 20 21\n";
    uint64_t ticks = 0;

    assert(parse_proc_stat_start(line, &ticks));
    assert(ticks == UINT64_C(987654));
    assert(!parse_proc_stat_start("123 malformed\n", &ticks));
    assert(!parse_proc_stat_start(NULL, &ticks));
    assert(!parse_proc_stat_start("123 malformed\n", NULL));

    long hz = sysconf(_SC_CLK_TCK);
    assert(hz > 0);
    uint64_t expected_ticks = UINT64_C(12345);
    uint64_t start_ns = (expected_ticks / (uint64_t)hz) * UINT64_C(1000000000)
        + (expected_ticks % (uint64_t)hz) * UINT64_C(1000000000) /
          (uint64_t)hz;
    assert(start_ns_matches_proc_ticks(start_ns, expected_ticks));
    assert(!start_ns_matches_proc_ticks(start_ns, expected_ticks + 1));
    assert(!start_ns_matches_proc_ticks(0, expected_ticks));
}

static void test_action_translation(void)
{
    uint32_t wire = UINT32_MAX;
    uint64_t generation;
    enum orchestra_action_id parsed;

    for (uint32_t action = 0; action < ORCHESTRA_ACTION_COUNT; action++) {
        assert(canonical_to_wire((enum orchestra_action_id)action, &wire));
        assert(wire == action);
    }
    assert(!canonical_to_wire(ORCHESTRA_ACTION_COUNT, &wire));
    assert(!canonical_to_wire(ORCHESTRA_ACTION_RUN, NULL));
    assert(parse_action("sleep", &parsed));
    assert(parsed == ORCHESTRA_ACTION_SLEEP);
    assert(!parse_action(NULL, &parsed));
    assert(!parse_action("RUN", NULL));
    assert(!parse_controller(NULL, &wire));
    assert(!parse_controller("NORMAL", NULL));
    assert(parse_controller("recovery", &wire) &&
           wire == ORCHESTRA_CTRL_RECOVERY);
    assert(next_policy_generation(41, &generation) && generation == 42);
    assert(!next_policy_generation(UINT64_MAX, &generation));
}

static void test_abi_and_snapshot_comparison(void)
{
    struct bridge_control control = {
        .magic = ORCHESTRA_ABI_MAGIC,
        .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(struct bridge_control),
        .capability_flags = BRIDGE_REQUIRED_CAPS,
        .scx_api_version = ORCHESTRA_SCX_API_VERSION,
        .scheduler_epoch = 42
    };
    struct bridge_directive first = {
        .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(struct bridge_directive),
        .scheduler_epoch = 42,
        .generation = 1,
        .identity = { .tgid = 10, .tid = 11, .start_boottime_ns = 12 },
        .action = ORCHESTRA_ACTION_RUN,
        .target_cpu = ORCHESTRA_CPU_ANY,
        .expiry_ns = 99
    };
    struct bridge_directive second = first;

    assert(valid_control(&control));
    assert(!valid_control(NULL));
    control.value_size--;
    assert(!valid_control(&control));
    control.value_size = sizeof(struct bridge_control);
    control.publication_status = BRIDGE_PUB_MAP_FULL + 1u;
    assert(!valid_control(&control));
    control.publication_status = BRIDGE_PUB_OK;
    assert(directive_equal(&first, &second));
    assert(!directive_equal(NULL, &second));
    second.identity.start_boottime_ns++;
    assert(!directive_equal(&first, &second));

    assert(sizeof(struct bridge_stream_request) == 176);
    assert(sizeof(struct bridge_directive) == 112);
    assert(sizeof(struct bridge_signal_frame) == 152);
    assert(sizeof(struct bridge_telemetry) == 328);
}

static void test_exact_map_schema(void)
{
    assert(MAP_ROLE_COUNT == 20);
    for (int role = MAP_CONTROL; role < MAP_ROLE_COUNT; role++) {
        assert(map_specs[role].name != NULL);
        assert(strlen(map_specs[role].name) < BPF_OBJ_NAME_LEN);
        assert(map_specs[role].path != NULL);
        assert(map_specs[role].key_size > 0);
        assert(map_specs[role].value_size > 0);
        assert(map_specs[role].max_entries > 0);
    }
    assert(map_specs[MAP_DIRECTIVE].type == BPF_MAP_TYPE_HASH);
    assert(map_specs[MAP_DIRECTIVE].key_size ==
           sizeof(struct orchestra_task_identity));
    assert(map_specs[MAP_DIRECTIVE].value_size ==
           sizeof(struct bridge_directive));
    assert(map_specs[MAP_DIRECTIVE].max_entries == BRIDGE_MAX_TASKS);
    assert(map_specs[MAP_DEFER_TIMER].type == BPF_MAP_TYPE_ARRAY);
    assert(map_specs[MAP_DEFER_TIMER].value_size ==
           sizeof(struct bridge_defer_timer));
    assert(map_specs[MAP_SIGNAL].type == BPF_MAP_TYPE_ARRAY);
    assert(map_specs[MAP_SIGNAL].value_size ==
           sizeof(struct bridge_signal_frame));
    assert(map_specs[MAP_RUNTIME_V8].type == BPF_MAP_TYPE_ARRAY);
    assert(map_specs[MAP_RUNTIME_V8].value_size ==
           sizeof(struct orchestra_runtime_state_v8));
    assert(map_specs[MAP_POLICY_META_V8].value_size ==
           sizeof(struct orchestra_policy_meta_v8));
    assert(map_specs[MAP_POLICY_ENTRY_V8].max_entries ==
           ORCHESTRA_KERNEL_POLICY_ENTRY_COUNT);
    assert(map_specs[MAP_POLICY_ENTRY_V8].value_size ==
           sizeof(struct orchestra_policy_entry_v8));
    assert(map_specs[MAP_TASK_V8].value_size ==
           sizeof(struct orchestra_task_hot_v8));
    assert(map_specs[MAP_DIAG_V8].value_size ==
           sizeof(struct orchestra_task_diag_v8));
    assert(map_specs[MAP_TEL_V8].value_size ==
           sizeof(struct orchestra_telemetry_v8));
    assert(map_specs[MAP_COORD_V10].type == BPF_MAP_TYPE_ARRAY);
    assert(map_specs[MAP_COORD_V10].value_size ==
           sizeof(struct orchestra_coordination_state_v10));
    assert(map_specs[MAP_COORD_V10].max_entries ==
           ORCHESTRA_COORD_MAP_ENTRY_COUNT);
    assert(map_specs[MAP_COORD_CPU_V10].type == BPF_MAP_TYPE_PERCPU_ARRAY);
    assert(map_specs[MAP_COORD_CPU_V10].value_size ==
           sizeof(struct orchestra_coord_cpu_v10));
    assert(map_specs[MAP_CONTROLLER_V10].value_size ==
           sizeof(struct orchestra_controller_state_v10));
    assert(map_specs[MAP_CONTROLLER_TEL_V10].value_size ==
           sizeof(struct orchestra_controller_telemetry_v10));
    assert(map_specs[MAP_RUNTIME_V10].value_size ==
           sizeof(struct orchestra_runtime_state_v10));
    assert(map_specs[MAP_TASK_COORD_V10].value_size ==
           sizeof(struct orchestra_task_coord_v10));
}

static void test_map_catalogue_contract(void)
{
    /* Match ABI name constants against the actual BPF symbol spelling. */
#define ORCHESTRA_MAP(role, symbol, abi, option, kind, k, v, cap) \
    assert(strcmp(#symbol, abi) == 0);
#include "orchestra_maps.def"
#undef ORCHESTRA_MAP

    for (enum map_role role = MAP_CONTROL; role < MAP_ROLE_COUNT; role++) {
        const struct map_spec *spec = &map_specs[role];
        struct options opts;
        char *args[] = { "bridge", "--pin-maps", (char *)spec->id_option, "123" };
        struct bpf_map_info info = {
            .type = (uint32_t)spec->type,
            .key_size = spec->key_size,
            .value_size = spec->value_size,
            .max_entries = spec->max_entries,
        };
        assert(strlen(spec->name) < sizeof(info.name));
        memcpy(info.name, spec->name, strlen(spec->name) + 1);
        assert(orchestra_map_info_matches(&info, spec));
        assert(!orchestra_map_info_matches(NULL, spec));
        assert(!orchestra_map_info_matches(&info, NULL));
        info.value_size++;
        assert(!orchestra_map_info_matches(&info, spec));
        info.value_size--;
        info.key_size++;
        assert(!orchestra_map_info_matches(&info, spec));
        info.key_size--;
        info.type++;
        assert(!orchestra_map_info_matches(&info, spec));
        info.type--;
        info.max_entries++;
        assert(!orchestra_map_info_matches(&info, spec));
        info.max_entries--;
        info.name[0] ^= 1;
        assert(!orchestra_map_info_matches(&info, spec));

        assert(parse_options(4, args, &opts));
        assert(opts.pin_maps && opts.map_ids[role] == 123);
        for (enum map_role i = MAP_CONTROL; i < role; i++) {
            assert(strcmp(map_specs[i].path, spec->path) != 0);
            assert(strcmp(map_specs[i].id_option, spec->id_option) != 0);
        }
    }

    struct options opts;
    char *duplicate[] = { "bridge", "--pin-maps", "--control-map-id", "1",
                          "--control-map-id", "2" };
    char *conflict[] = { "bridge", "--policy-commit", "--policy-abort" };
    char *unknown[] = { "bridge", "--pin-maps", "--other-map-id", "4" };
    assert(!parse_options(6, duplicate, &opts));
    assert(!parse_options(3, conflict, &opts));
    assert(!parse_options(4, unknown, &opts));
}

static void test_signal_contract_helpers(void)
{
    struct bridge_signal_frame first = {
        .magic = ORCHESTRA_ABI_MAGIC,
        .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(struct bridge_signal_frame),
        .flags = BRIDGE_SIGNAL_F_METRICS_VALID |
                 BRIDGE_SIGNAL_F_CONTROLLER_VALID,
        .scheduler_epoch = 42,
        .sequence = 7,
        .published_ns = 100,
        .expires_ns = 200,
        .state_schema_version = 1,
        .controller_state = ORCHESTRA_CTRL_NORMAL,
        .policy_mode = ORCHESTRA_POLICY_EVALUATE
    };
    struct bridge_signal_frame second = first;
    struct bridge_stream_request request = {
        .stream_flags = BRIDGE_STREAM_F_PUBLISH_SIGNAL |
                        BRIDGE_STREAM_F_REQUIRE_SIGNAL,
        .signal_sequence = 7,
        .signal_max_age_ns = BRIDGE_SIGNAL_MAX_AGE_NS,
        .signal_directive = ORCHESTRA_ACTION_RUN,
        .signal_state_schema_version = 1,
        .signal_prediction_used = 0
    };

    assert(signal_equal(&first, &second));
    assert(!signal_equal(NULL, &second));
    second.sequence++;
    assert(!signal_equal(&first, &second));
    assert(signal_permille_valid(0));
    assert(signal_permille_valid(BRIDGE_SIGNAL_SCALE));
    assert(!signal_permille_valid(BRIDGE_SIGNAL_SCALE + 1));
    assert(stream_signal_fields_valid(&request));
    assert(!stream_signal_fields_valid(NULL));
    request.stream_flags |= 1u << 7;
    assert(!stream_signal_fields_valid(&request));
    request.stream_flags = BRIDGE_STREAM_F_PUBLISH_SIGNAL;
    request.signal_prediction_used = 2;
    assert(!stream_signal_fields_valid(&request));
}

static void test_rt_policy_guard(void)
{
    assert(scheduling_policy_is_rt(SCHED_FIFO));
    assert(scheduling_policy_is_rt(SCHED_RR));
    assert(scheduling_policy_is_rt(SCHED_DEADLINE));
    assert(!scheduling_policy_is_rt(SCHED_OTHER));
    assert(!scheduling_policy_is_rt(SCHED_BATCH));
    assert(!scheduling_policy_is_rt(SCHED_IDLE));
    assert(!scheduling_policy_is_rt(-1));
}

static void test_cli_validation(void)
{
    struct options options;
    char *valid[] = {
        "bridge", "--publish", "--action", "THROTTLE",
        "--target-pid", "123", "--throttle-period-ns", "10000000",
        "--throttle-budget-ns", "2000000", "--expiry-ns", "5000000",
        "--controller-state", "DEGRADED", "--policy-mode", "1",
        "--policy-generation", "18446744073709551615"
    };
    char *bad_pid[] = {
        "bridge", "--publish", "--action", "RUN", "--target-pid", "12x"
    };
    char *target_status[] = {
        "bridge", "--status", "--target-pid", "123"
    };
    char *two_commands[] = { "bridge", "--status", "--clear" };

    assert(parse_options((int)(sizeof(valid) / sizeof(valid[0])), valid, &options));
    assert(options.action == ORCHESTRA_ACTION_THROTTLE);
    assert(options.target_tid == 123);
    assert(options.controller_state == ORCHESTRA_CTRL_DEGRADED);
    assert(options.policy_mode == ORCHESTRA_POLICY_ADAPT);
    assert(options.policy_generation == UINT64_MAX);
    assert(parse_options((int)(sizeof(target_status) / sizeof(target_status[0])),
                         target_status, &options));
    assert(options.status && options.target_set && options.target_tid == 123);
    char *signal[] = {
        "bridge", "--signal-publish", "--signal-sequence", "7",
        "--signal-confidence-permille", "875",
        "--signal-directive", "MIGRATE"
    };
    assert(parse_options((int)(sizeof(signal) / sizeof(signal[0])), signal,
                         &options));
    assert(options.signal_publish && options.signal_sequence == 7);
    assert(options.signal_confidence_permille == 875);
    assert(options.signal_directive == ORCHESTRA_ACTION_MIGRATE);
    char *policy[] = {
        "bridge", "--policy-entry", "--policy-commit",
        "--policy-state-index", "127", "--action", "YIELD",
        "--policy-mode", "1", "--controller-state", "RECOVERY"
    };
    assert(parse_options((int)(sizeof(policy) / sizeof(policy[0])), policy,
                         &options));
    assert(options.policy_entry && options.policy_commit &&
           options.policy_state_set && options.policy_state_index == 127 &&
           options.action == ORCHESTRA_ACTION_YIELD &&
           options.policy_mode == ORCHESTRA_POLICY_ADAPT &&
           options.controller_state == ORCHESTRA_CTRL_RECOVERY);
    char *required_signal[] = {
        "bridge", "--publish", "--require-signal", "--action", "RUN",
        "--target-pid", "123"
    };
    assert(parse_options((int)(sizeof(required_signal) /
                               sizeof(required_signal[0])), required_signal,
                         &options));
    assert(options.publish && options.require_signal);
    assert(!parse_options((int)(sizeof(bad_pid) / sizeof(bad_pid[0])), bad_pid,
                          &options));
    assert(!parse_options((int)(sizeof(two_commands) / sizeof(two_commands[0])),
                          two_commands, &options));
    char *policy_abort[] = { "bridge", "--policy-abort" };
    assert(parse_options((int)(sizeof(policy_abort) / sizeof(policy_abort[0])),
                         policy_abort, &options));
    assert(options.policy_abort);
}

static void test_elapsed_stream_sleep(void)
{
    struct options opts = { .stream = true, .require_signal = true,
        .action = ORCHESTRA_ACTION_SLEEP, .not_before_ns = 100,
        .expiry_duration_ns = 50 };
    assert(!stream_sleep_elapsed(&opts, 99));
    assert(stream_sleep_elapsed(&opts, 100));
    assert(stream_sleep_elapsed(&opts, 149));
    assert(!stream_sleep_elapsed(&opts, 150));
    opts.expiry_duration_ns = UINT64_MAX;
    assert(!stream_sleep_elapsed(&opts, 100 + BRIDGE_SIGNAL_MAX_AGE_NS));
    opts.stream = false;
    assert(!stream_sleep_elapsed(&opts, 101));
    opts.stream = true;
    opts.require_signal = false;
    assert(!stream_sleep_elapsed(&opts, 101));
    opts.require_signal = true;
    opts.action = ORCHESTRA_ACTION_YIELD;
    assert(!stream_sleep_elapsed(&opts, 101));
    opts.action = ORCHESTRA_ACTION_SLEEP;
    opts.not_before_ns = 0;
    assert(!stream_sleep_elapsed(&opts, 101));
}

static void test_stream_resume(void)
{
    struct bridge_signal_frame signal = { .scheduler_epoch = 57, .sequence = 31 };
    struct bridge_control control = { .scheduler_epoch = 57, .last_generation = 121 };
    struct stream_cursor c = {0};
    uint64_t next = 0;
    assert(!next_stream_signal(NULL, &signal, &control, 1, &next));
    assert(next_stream_signal(&c, &signal, &control, 1, &next) && next == 32);
    c = (struct stream_cursor) { 57, 31, 32, 121 };
    signal.sequence = 32;
    assert(!next_stream_signal(&c, &signal, &control, 1, &next));
    assert(next_stream_signal(&c, &signal, &control, 2, &next) && next == 33);
    assert(!next_stream_signal(&c, &signal, &control, UINT64_MAX, &next));
    control.last_generation++;
    assert(!next_stream_signal(&c, &signal, &control, 2, &next));
    control.last_generation--;
    signal.sequence++;
    assert(!next_stream_signal(&c, &signal, &control, 3, &next));
    control.scheduler_epoch++;
    assert(!next_stream_signal(&c, &signal, &control, 3, &next));
    assert(!next_stream_signal(NULL, &signal, &control, 34, &next));
}

static void test_final_observation(void)
{
    const struct stream_ticket ticket = { .generation = 12 };
    struct bridge_task_telemetry t = {
        .generation = 11, .observed = bridge_observed_bit(BRIDGE_OBS_RUNNING, 0)
    };

    assert(!await_execution(0, 11, &ticket, &t));
    assert(!await_execution(10, 9, &ticket, &t));
    assert(await_execution(10, 11, &ticket, &t));
    t.generation = 12;
    assert(!await_execution(10, 11, &ticket, &t));
    t.observed = bridge_observed_bit(BRIDGE_OBS_DISPATCHED, 3);
    assert(await_execution(10, 10 + OBSERVATION_GRACE_NS - 1, &ticket, &t));
    assert(!await_execution(10, 10 + OBSERVATION_GRACE_NS, &ticket, &t));
    t.observed = BRIDGE_OBS_ERROR;
    assert(!await_execution(10, 11, &ticket, &t));
    t.observed = BRIDGE_OBS_HINT_MISS;
    assert(!await_execution(10, 11, &ticket, &t));
    t.generation++;
    t.observed = 0;
    assert(!await_execution(10, 11, &ticket, &t));
}

static void test_thread_lifetime(void)
{
    assert(!thread_handle_live(-1));
    int ends[2];
    assert(pipe(ends) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char b;
        close(ends[1]);
        if (read(ends[0], &b, 1) != 0) _exit(1);
        _exit(0);
    }
    close(ends[0]);
    int fd = open_thread_handle((uint32_t)child);
    if (fd >= 0)
        assert(thread_handle_live(fd));
    close(ends[1]);
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (fd >= 0) {
        assert(!thread_handle_live(fd));
        close(fd);
    }
}

static void test_signal_context_transition(void)
{
    struct stream_cursor cursor = {0};
    struct options opts = { .controller_state = ORCHESTRA_CTRL_DEGRADED,
        .policy_mode = ORCHESTRA_POLICY_EVALUATE, .policy_generation = 42 };
    struct bridge_control control = { .controller_state = ORCHESTRA_CTRL_NORMAL };
    struct bridge_signal_frame frame = {0};
    bind_signal_context(&opts, &control, &frame);
    assert(frame.controller_state == ORCHESTRA_CTRL_NORMAL && !frame.policy_generation);
    opts.cursor = &cursor;
    bind_signal_context(&opts, &control, &frame);
    assert(same_policy_context(&control, &frame));
    assert(frame.controller_state == ORCHESTRA_CTRL_DEGRADED &&
           frame.policy_mode == ORCHESTRA_POLICY_EVALUATE && frame.policy_generation == 42);
    control.controller_state = ORCHESTRA_CTRL_NORMAL;
    assert(!same_policy_context(&control, &frame));
    control.controller_state = frame.controller_state;
    control.policy_generation++;
    assert(!same_policy_context(&control, &frame));
}

static void test_stream_reads(void)
{
    struct bridge_stream_request sent[3] = {
        { .sequence = 1 }, { .sequence = 2 }, { .sequence = 3 }
    }, got = {0};
    struct stream_input in = {0};
    int fd[2];

    assert(pipe(fd) == 0);
    /* Read two requests and half the third in one burst. */
    size_t tail = sizeof(got) / 2;
    assert(write_full(fd[1], sent, sizeof(sent) - tail));
    assert(read_request(fd[0], &in, &got, true) == 1 && got.sequence == 1);
    assert(in.used - in.offset == 2 * sizeof(got) - tail);
    assert(read_request(fd[0], &in, &got, true) == 1 && got.sequence == 2);
    assert(write_full(fd[1], (unsigned char *)sent + sizeof(sent) - tail, tail));
    assert(read_request(fd[0], &in, &got, true) == 1 && got.sequence == 3);
    assert(write_full(fd[1], sent, sizeof(got)));
    assert(read_request(fd[0], &in, &got, true) == 1 && got.sequence == 1);
    close(fd[1]);
    assert(read_request(fd[0], &in, &got, true) == 0);
    close(fd[0]);

    assert(pipe(fd) == 0);
    assert(write_full(fd[1], sent, sizeof(got) + 1));
    close(fd[1]);
    assert(read_request(fd[0], &in, &got, false) == 1 && in.offset == in.used);
    assert(read_request(fd[0], &in, &got, false) == -1);
    close(fd[0]);
}

static void test_fresh_scheduler_state(void)
{
    FILE *state = tmpfile(), *ops = tmpfile();
    assert(state && ops);
    struct scheduler_files files = { .state = dup(fileno(state)), .ops = dup(fileno(ops)) };
    assert(files.state >= 0 && files.ops >= 0);
    assert(!scheduler_current(&files));
    assert(write_full(files.state, "enabled\n", 8));
    assert(write_full(files.ops, BRIDGE_OPS_NAME "\n", sizeof(BRIDGE_OPS_NAME)));
    assert(scheduler_current(&files));
    assert(pwrite(files.state, "disabled\n", 9, 0) == 9);
    assert(!scheduler_current(&files));
    assert(ftruncate(files.state, 8) == 0 && pwrite(files.state, "enabled\n", 8, 0) == 8);
    assert(scheduler_current(&files));
    assert(pwrite(files.ops, "X", 1, 0) == 1);
    assert(!scheduler_current(&files));
    assert(pwrite(files.ops, BRIDGE_OPS_NAME, 1, 0) == 1);
    assert(ftruncate(files.ops, sizeof(BRIDGE_OPS_NAME) - 1) == 0);
    assert(!scheduler_current(&files));
    scheduler_files_close(&files);
    assert(!scheduler_current(&files));
    fclose(state);
    fclose(ops);
}

int main(void)
{
    assert(stream_must_stop(5, 0, EXIT_ARGS));
    assert(stream_must_stop(-1, BRIDGE_STREAM_F_SESSION, EXIT_ARGS));
    assert(!stream_must_stop(-1, 0, EXIT_ARGS));
    assert(!stream_must_stop(5, BRIDGE_STREAM_F_SESSION, EXIT_OK));
    assert(!stream_must_stop(5, BRIDGE_STREAM_F_SESSION, BRIDGE_STREAM_SLEEP_ELAPSED));
    test_stream_reads();
    test_fresh_scheduler_state();
    struct bridge_stream_request r = {
        .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(r), .target_tid = 1, .sequence = 1,
        .stream_flags = BRIDGE_STREAM_F_PREPARE | BRIDGE_STREAM_F_SESSION
    };
    assert(valid_prepare(&r));
    r.action = ORCHESTRA_ACTION_SLEEP;
    assert(!valid_prepare(&r));
    r.action = 0;
    r.signal_sequence = 1;
    assert(!valid_prepare(&r));
    r.signal_sequence = 0;
    r.stream_flags |= BRIDGE_STREAM_F_PUBLISH_SIGNAL;
    assert(!valid_prepare(&r));
    test_signal_context_transition();
    test_thread_lifetime();
    test_final_observation();
    test_stream_resume();
    test_elapsed_stream_sleep();
    test_checked_parsing();
    test_proc_stat_parser();
    test_action_translation();
    test_abi_and_snapshot_comparison();
    test_exact_map_schema();
    test_map_catalogue_contract();
    test_signal_contract_helpers();
    test_rt_policy_guard();
    test_cli_validation();
    puts("PASS bridge parser/ABI/publication-source tests");
    return 0;
}

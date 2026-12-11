/* SPDX-License-Identifier: BSD-2-Clause */
/*******************************************************************************
 * Copyright 2026, Fraunhofer SIT sponsored by Infineon Technologies AG
 * All rights reserved.
 ******************************************************************************/

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "ifapi_io.h"
#include "tss2_common.h"
#include "util/aux_util.h"

static unsigned int check_count;
static unsigned int failure_count;

#define CHECK(condition, message, ...)                                                \
    do {                                                                              \
        check_count++;                                                               \
        if (!(condition)) {                                                          \
            failure_count++;                                                         \
            printf("CHECK failed at %s:%d: ", __FILE__, __LINE__);                   \
            printf(message, ##__VA_ARGS__);                                          \
            fputc('\n', stdout);                                                     \
        }                                                                            \
    } while (0)

static uint64_t
monotonic_ns(void) {
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static int
compare_uint64(const void *left, const void *right) {
    uint64_t left_value = *(const uint64_t *)left;
    uint64_t right_value = *(const uint64_t *)right;

    if (left_value < right_value)
        return -1;
    if (left_value > right_value)
        return 1;
    return 0;
}

static uint64_t
percentile_ns(uint64_t *samples, size_t count, double percentile) {
    size_t index;

    if (count == 0)
        return 0;
    qsort(samples, count, sizeof(*samples), compare_uint64);
    index = (size_t)((double)(count - 1) * percentile);
    return samples[index];
}

#if defined(__linux__)
static bool
fd_references_prefix(int fd, const char *prefix) {
    char proc_path[64];
    char target_path[PATH_MAX];
    ssize_t length;

    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
    length = readlink(proc_path, target_path, sizeof(target_path) - 1);
    if (length < 0)
        return false;
    target_path[length] = '\0';
    return strncmp(target_path, prefix, strlen(prefix)) == 0;
}
#endif

static int
count_prefix_fds(const char *prefix) {
#if defined(__linux__)
    DIR *directory = opendir("/proc/self/fd");
    struct dirent *entry;
    int count = 0;

    if (directory == NULL)
        return -errno;
    while ((entry = readdir(directory)) != NULL) {
        char *end = NULL;
        long fd;

        if (entry->d_name[0] == '.')
            continue;
        fd = strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0' || fd < 0)
            continue;
        if (fd_references_prefix((int)fd, prefix))
            count++;
    }
    closedir(directory);
    return count;
#else
    (void)prefix;
    return 0;
#endif
}

static char *
make_temp_directory(void) {
    char template_path[] = "/tmp/tss2-key-handle-XXXXXX";
    char *directory;

    directory = mkdtemp(template_path);
    if (directory == NULL) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        exit(1);
    }
    return strdup(directory);
}

static void
remove_temp_directory(const char *directory) {
    DIR *entries = opendir(directory);
    struct dirent *entry;

    if (entries != NULL) {
        while ((entry = readdir(entries)) != NULL) {
            char path[PATH_MAX];

            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
            unlink(path);
        }
        closedir(entries);
    }
    rmdir(directory);
}

static TSS2_RC
write_key_file(IFAPI_IO *io, const char *path, const void *data, size_t length) {
    TSS2_RC result = ifapi_io_write_async(io, path, (const uint8_t *)data, length);

    if (result != TSS2_RC_SUCCESS)
        return result;
    do {
        result = ifapi_io_write_finish(io);
    } while (base_rc(result) == TSS2_BASE_RC_TRY_AGAIN);
    return result;
}

static TSS2_RC
read_key_file(IFAPI_IO *io, const char *path, uint8_t **buffer, size_t *length) {
    TSS2_RC result = ifapi_io_read_async(io, path);

    if (result != TSS2_RC_SUCCESS)
        return result;
    do {
        result = ifapi_io_read_finish(io, buffer, length);
    } while (base_rc(result) == TSS2_BASE_RC_TRY_AGAIN);
    return result;
}

static void
test_read_write_accounting(const char *directory) {
    IFAPI_IO io;
    char path[PATH_MAX];
    const char payload[] = "tpm2-tss key-store handle lifecycle UID 80388";
    uint8_t *readback = NULL;
    size_t read_length = 0;
    TSS2_RC result;

    memset(&io, 0, sizeof(io));
    snprintf(path, sizeof(path), "%s/key.json", directory);

    result = write_key_file(&io, path, payload, sizeof(payload) - 1);
    CHECK(result == TSS2_RC_SUCCESS, "write_key_file returned 0x%08x", result);
    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after write");
    CHECK(io.audit.live == 0, "write left %" PRIu64 " live handles", io.audit.live);
    CHECK(count_prefix_fds(directory) == 0,
          "write left %d temporary file descriptors", count_prefix_fds(directory));

    result = read_key_file(&io, path, &readback, &read_length);
    CHECK(result == TSS2_RC_SUCCESS, "read_key_file returned 0x%08x", result);
    CHECK(read_length == sizeof(payload) - 1, "read length %zu", read_length);
    CHECK(readback != NULL && memcmp(readback, payload, sizeof(payload) - 1) == 0,
          "key payload mismatch");
    free(readback);

    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after read");
    CHECK(io.audit.opened == 2, "opened count %" PRIu64, io.audit.opened);
    CHECK(io.audit.closed == 2, "closed count %" PRIu64, io.audit.closed);
    CHECK(io.audit.live == 0, "final live count %" PRIu64, io.audit.live);
    CHECK(io.audit.stage_attempts[IFAPI_IO_STAGE_READ_OPEN] > 0, "missing read-open stage");
    CHECK(io.audit.stage_attempts[IFAPI_IO_STAGE_WRITE_OPEN] > 0, "missing write-open stage");
    CHECK(strcmp(ifapi_io_stage_name(IFAPI_IO_STAGE_READ_OPEN),
                 "key-store-read-open") == 0,
          "read stage name: %s", ifapi_io_stage_name(IFAPI_IO_STAGE_READ_OPEN));
    CHECK(count_prefix_fds(directory) == 0,
          "read/write cycle left %d temporary file descriptors",
          count_prefix_fds(directory));
}

static void
test_abandoned_operation_reset(const char *directory) {
    IFAPI_IO io;
    char path[PATH_MAX];
    TSS2_RC result;

    memset(&io, 0, sizeof(io));
    snprintf(path, sizeof(path), "%s/pending.json", directory);

    result = ifapi_io_write_async(&io, path, (const uint8_t *)"pending", 7);
    CHECK(result == TSS2_RC_SUCCESS, "pending write async returned 0x%08x", result);
    CHECK(io.stream != NULL, "pending stream was not opened");
    CHECK(io.audit.live == 1, "pending live count %" PRIu64, io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "pending audit invariant");
    CHECK(count_prefix_fds(directory) == 1,
          "pending operation holds %d directory descriptors",
          count_prefix_fds(directory));

    ifapi_io_reset(&io);
    CHECK(io.stream == NULL, "reset did not clear stream");
    CHECK(io.char_rbuffer == NULL, "reset did not release buffer");
    CHECK(io.audit.live == 0, "reset left %" PRIu64 " live handles", io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after reset");
    CHECK(count_prefix_fds(directory) == 0,
          "reset left %d temporary file descriptors", count_prefix_fds(directory));

    result = write_key_file(&io, path, "after-reset", 11);
    CHECK(result == TSS2_RC_SUCCESS, "reuse after reset returned 0x%08x", result);
    CHECK(io.audit.live == 0, "reuse left %" PRIu64 " live handles", io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after reuse");
    CHECK(count_prefix_fds(directory) == 0,
          "reuse after reset left %d descriptors", count_prefix_fds(directory));

    ifapi_io_reset(&io);
}

static void
test_failure_stage_attribution(void) {
    IFAPI_IO io;
    TSS2_RC result;

    memset(&io, 0, sizeof(io));
    result = ifapi_io_read_async(&io, "/nonexistent/tpm2-tss-uid80388/key.json");
    CHECK(result == TSS2_FAPI_RC_IO_ERROR, "missing read returned 0x%08x", result);
    CHECK(io.audit.stage_failures[IFAPI_IO_STAGE_READ_OPEN] == 1,
          "read-open failures %" PRIu64,
          io.audit.stage_failures[IFAPI_IO_STAGE_READ_OPEN]);
    CHECK(io.audit.live == 0, "failed read live count %" PRIu64, io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after read failure");

    result = ifapi_io_write_async(&io, "/nonexistent/tpm2-tss-uid80388/key.json",
                                  (const uint8_t *)"x", 1);
    CHECK(result == TSS2_FAPI_RC_IO_ERROR, "missing write directory returned 0x%08x", result);
    CHECK(io.audit.stage_failures[IFAPI_IO_STAGE_WRITE_OPEN] == 1,
          "write-open failures %" PRIu64,
          io.audit.stage_failures[IFAPI_IO_STAGE_WRITE_OPEN]);
    CHECK(io.audit.live == 0, "failed write live count %" PRIu64, io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "audit invariant after write failure");

    ifapi_io_reset(&io);
}

static void
test_repeated_recovery(const char *directory, unsigned int requested_cycles,
                       int soak_seconds) {
    IFAPI_IO io;
    char path[PATH_MAX];
    uint64_t *samples = NULL;
    size_t sample_count = 0;
    unsigned int completed = 0;
    int initial_fds;
    uint64_t started = monotonic_ns();
    uint64_t deadline = soak_seconds > 0 ? started + (uint64_t)soak_seconds * 1000000000ULL : 0;
    uint64_t first_median;
    uint64_t last_median;
    double trend_ratio;

    memset(&io, 0, sizeof(io));
    snprintf(path, sizeof(path), "%s/soak-key.json", directory);
    initial_fds = count_prefix_fds(directory);
    CHECK(initial_fds == 0, "initial soak descriptors %d", initial_fds);

    for (completed = 0; completed < requested_cycles; completed++) {
        char payload[64];
        uint8_t *readback = NULL;
        size_t read_length = 0;
        uint64_t cycle_start = monotonic_ns();
        TSS2_RC result;

        snprintf(payload, sizeof(payload), "cycle-%08u", completed);
        result = write_key_file(&io, path, payload, strlen(payload));
        CHECK(result == TSS2_RC_SUCCESS, "cycle %u write failed 0x%08x", completed, result);
        result = read_key_file(&io, path, &readback, &read_length);
        CHECK(result == TSS2_RC_SUCCESS, "cycle %u read failed 0x%08x", completed, result);
        CHECK(read_length == strlen(payload) &&
              memcmp(readback, payload, read_length) == 0,
              "cycle %u payload mismatch", completed);
        free(readback);

        samples = realloc(samples, (sample_count + 1) * sizeof(*samples));
        if (samples != NULL)
            samples[sample_count++] = monotonic_ns() - cycle_start;

        if ((completed + 1) % 1000 == 0) {
            int current_fds = count_prefix_fds(directory);
            CHECK(current_fds == initial_fds,
                  "FD drift after %u cycles: %d != %d", completed + 1, current_fds,
                  initial_fds);
        }
        if (deadline != 0 && monotonic_ns() >= deadline) {
            completed++;
            break;
        }
    }

    if (deadline != 0 && completed > requested_cycles)
        completed = requested_cycles;

    CHECK(io.audit.opened == 2ULL * completed,
          "opened %" PRIu64 " expected %" PRIu64, io.audit.opened, (uint64_t)(2U * completed));
    CHECK(io.audit.closed == 2ULL * completed,
          "closed %" PRIu64 " expected %" PRIu64, io.audit.closed, (uint64_t)(2U * completed));
    CHECK(io.audit.live == 0, "soak live count %" PRIu64, io.audit.live);
    CHECK(ifapi_io_audit_verify(&io) == 0, "soak audit invariant");
    CHECK(count_prefix_fds(directory) == initial_fds,
          "final descriptor count %d expected %d", count_prefix_fds(directory), initial_fds);
    CHECK(io.audit.acquire_ns_max < 100000000ULL,
          "maximum acquire latency %" PRIu64 " ns", io.audit.acquire_ns_max);

    if (sample_count >= 512) {
        size_t window = sample_count < 1000 ? sample_count / 4 : 256;
        uint64_t *first_samples = calloc(window, sizeof(*first_samples));
        uint64_t *last_samples = calloc(window, sizeof(*last_samples));

        if (first_samples != NULL && last_samples != NULL) {
            memcpy(first_samples, samples, window * sizeof(*first_samples));
            memcpy(last_samples, samples + sample_count - window,
                   window * sizeof(*last_samples));
            first_median = percentile_ns(first_samples, window, 0.50);
            last_median = percentile_ns(last_samples, window, 0.50);
            trend_ratio = first_median == 0 ? 0.0 : (double)last_median / (double)first_median;
            printf("key-handle-lifecycle: cycles=%u samples=%zu p50_first_ns=%" PRIu64
                   " p50_last_ns=%" PRIu64 " trend_ratio=%.3f\n",
                   completed, sample_count, first_median, last_median, trend_ratio);
            CHECK(trend_ratio < 4.0, "latency trend ratio %.3f too high", trend_ratio);
        }
        free(first_samples);
        free(last_samples);
    }

    printf("key-handle-lifecycle: cycles=%u opened=%" PRIu64 " closed=%" PRIu64
           " live=%" PRIu64 " acquire_avg_ns=%" PRIu64 " acquire_max_ns=%" PRIu64 "\n",
           completed, io.audit.opened, io.audit.closed, io.audit.live,
           io.audit.opened == 0 ? 0 : io.audit.acquire_ns_total / io.audit.opened,
           io.audit.acquire_ns_max);

    free(samples);
    ifapi_io_reset(&io);
}

int
main(int argc, char **argv) {
    unsigned int cycles = 20000;
    int soak_seconds = 0;
    bool quick = false;
    char *directory;
    int argument_index;

    for (argument_index = 1; argument_index < argc; argument_index++) {
        if (strcmp(argv[argument_index], "--quick") == 0) {
            quick = true;
            cycles = 2000;
        } else if (strncmp(argv[argument_index], "--cycles=", 9) == 0) {
            cycles = (unsigned int)strtoul(argv[argument_index] + 9, NULL, 10);
        } else if (strncmp(argv[argument_index], "--soak-seconds=", 15) == 0) {
            soak_seconds = atoi(argv[argument_index] + 15);
            if (cycles == 20000)
                cycles = 200000;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[argument_index]);
            return 2;
        }
    }

    directory = make_temp_directory();
    printf("key-handle-lifecycle: profile=%s cycles=%u soak_seconds=%d temp=%s\n",
           quick ? "quick" : "full", cycles, soak_seconds, directory);

    test_read_write_accounting(directory);
    test_abandoned_operation_reset(directory);
    test_failure_stage_attribution();
    test_repeated_recovery(directory, cycles, soak_seconds);

    remove_temp_directory(directory);
    free(directory);

    printf("checks=%u failures=%u\n", check_count, failure_count);
    if (failure_count != 0) {
        printf("KEY_HANDLE_LIFECYCLE: RESULT: FAIL\n");
        return 1;
    }
    printf("KEY_HANDLE_LIFECYCLE: RESULT: PASS\n");
    return 0;
}

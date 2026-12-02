/* SPDX-License-Identifier: GPL-3.0 */

/*
 * Minimal init process and helper for the fake-NUMA QEMU harness.
 *
 * When executed as PID 1 inside the initramfs, it mounts the pseudo
 * filesystems, prints the detected NUMA topology, runs the latbench tests and
 * probes, and powers the VM off. When invoked with "pin" or "deny_mbind", it
 * acts as a small wrapper that constrains the child process before exec:
 *
 *   numa_helper pin <cpu-list> <program> [args...]
 *   numa_helper deny_mbind <program> [args...]
 *
 * The harness compiles this file statically and installs it as /init and
 * /bin/numa_helper in the initramfs.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fails = 0;

/* Read a small sysfs/procfs file and strip trailing newlines. */
static void read_small_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    size_t n = 0;

    buf[0] = '\0';
    if (!f) {
        return;
    }
    n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
}

/* Print the online NUMA nodes and the CPU list attached to each node. */
static void print_nodes_info(void)
{
    char buf[256];
    DIR *d = opendir("/sys/devices/system/node");
    struct dirent *ent;

    read_small_file("/sys/devices/system/node/online", buf, sizeof(buf));
    printf("node/online: %s\n", buf[0] ? buf : "none");
    if (!d) {
        return;
    }
    while ((ent = readdir(d)) != NULL) {
        char path[512];
        if (strncmp(ent->d_name, "node", 4) != 0 || ent->d_name[4] < '0' || ent->d_name[4] > '9') {
            continue;
        }
        snprintf(path, sizeof(path), "/sys/devices/system/node/%s/cpulist", ent->d_name);
        read_small_file(path, buf, sizeof(buf));
        printf("%s cpulist: %s\n", ent->d_name, buf[0] ? buf : "empty");
    }
    closedir(d);
    fflush(stdout);
}

/* Run a program, echo its command line, and count non-zero exits as failures. */
static void run_step(char *const argv[])
{
    pid_t pid;
    int st = 0;

    printf(">>>");
    for (int i = 0; argv[i] != NULL; i++) {
        printf(" %s", argv[i]);
    }
    printf("\n");
    fflush(stdout);
    fflush(stderr);

    pid = fork();
    if (pid < 0) {
        perror("fork");
        g_fails++;
        return;
    }
    if (pid == 0) {
        execv(argv[0], argv);
        perror("execv");
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) {
            perror("waitpid");
            g_fails++;
            return;
        }
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("FAIL (status=%d): %s\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1, argv[0]);
        g_fails++;
    }
    fflush(stdout);
}

/*
 * Run a JSON-producing program, capture its stdout, and emit it on a single
 * JSON_LINE_<tag>=... line. The host-side harness parses these lines to verify
 * that every JSON document is well formed.
 */
static void run_json(const char *tag, char *const argv[])
{
    static char buf[16384];
    int pfd[2];
    pid_t pid;
    int st = 0;
    size_t used = 0;

    if (pipe(pfd) != 0) {
        perror("pipe");
        g_fails++;
        return;
    }
    fflush(stdout);
    fflush(stderr);

    pid = fork();
    if (pid < 0) {
        perror("fork");
        close(pfd[0]);
        close(pfd[1]);
        g_fails++;
        return;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execv(argv[0], argv);
        perror("execv");
        _exit(127);
    }
    close(pfd[1]);
    for (;;) {
        ssize_t n = read(pfd[0], buf + used, sizeof(buf) - 1 - used);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
        if (used >= sizeof(buf) - 1) {
            break;
        }
    }
    close(pfd[0]);
    buf[used] = '\0';
    while (used > 0 && (buf[used - 1] == '\n' || buf[used - 1] == '\r')) {
        buf[--used] = '\0';
    }
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("FAIL JSON (status=%d): %s\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1, tag);
        g_fails++;
    }
    printf("JSON_LINE_%s=%s\n", tag, buf);
    fflush(stdout);
}

/* pin <cpu-list> <program> [args...]: set affinity and exec the program. */
static int cmd_pin(int argc, char **argv)
{
    cpu_set_t set;
    char *copy;
    char *tok;
    char *save = NULL;

    if (argc < 4) {
        return 2;
    }
    CPU_ZERO(&set);
    copy = strdup(argv[2]);
    if (!copy) {
        return 1;
    }
    for (tok = strtok_r(copy, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        CPU_SET((unsigned int)atoi(tok), &set);
    }
    free(copy);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        perror("sched_setaffinity");
        return 1;
    }
    execv(argv[3], &argv[3]);
    perror("execv");
    return 127;
}

/* deny_mbind <program> [args...]: make mbind/set_mempolicy fail with EPERM. */
static int cmd_deny_mbind(int argc, char **argv)
{
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (unsigned int)offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_mbind, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (unsigned int)EPERM),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_set_mempolicy, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (unsigned int)EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
        .filter = filter,
    };

    if (argc < 3) {
        return 2;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("PR_SET_NO_NEW_PRIVS");
        return 1;
    }
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("PR_SET_SECCOMP");
        return 1;
    }
    execv(argv[2], &argv[2]);
    perror("execv");
    return 127;
}

/* PID 1 entry point: mount pseudo filesystems, run the scenario, power off. */
static int run_init(void)
{
    char mode[64];
    char batch[32];

    mkdir("/proc", 0555);
    mkdir("/sys", 0555);
    mkdir("/dev", 0755);
    mkdir("/tmp", 01777);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/shm", 01777);
    chdir("/tmp");
    setenv("PATH", "/bin", 1);

    read_small_file("/etc/numa_mode", mode, sizeof(mode));
    read_small_file("/etc/batch_ms", batch, sizeof(batch));
    if (!batch[0]) {
        strcpy(batch, "20");
    }

    printf("=== Scenario: %s (batch=%s ms) ===\n", mode, batch);
    print_nodes_info();

    {
        char *a_pal[] = {"/bin/test_pal", NULL};
        char *a_bench[] = {"/bin/test_bench", NULL};
        char *a_dist[] = {"/bin/latbench", "numa", "dist", "--batch-ms", batch, "--no-color", NULL};
        char *a_dist_csv[] = {"/bin/latbench", "numa", "dist", "--batch-ms", batch, "--csv", NULL};
        char *a_dist_json[] = {"/bin/latbench", "numa", "dist", "--batch-ms", batch, "--json", NULL};
        char *a_bw[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "16", "--no-color", NULL};
        char *a_bw_t1[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "16", "--threads", "1", "--no-color", NULL};
        char *a_bw_t999[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "8", "--threads", "999", "--no-color", NULL};
        char *a_bw_thp[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "8", "--thp", "--no-color", NULL};
        char *a_bw_csv[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "16", "--csv", NULL};
        char *a_bw_json[] = {"/bin/latbench", "numa", "bw", "--batch-ms", batch, "--max-mem", "16", "--json", NULL};
        char *a_auto[] = {"/bin/latbench", "auto", "--batch-ms", "1", "--max-mem", "16", "--no-color", NULL};
        char *a_auto_json[] = {"/bin/latbench", "auto", "--batch-ms", "1", "--max-mem", "16", "--json", NULL};
        char *a_auto_csv[] = {"/bin/latbench", "auto", "--batch-ms", "1", "--max-mem", "16", "--csv", NULL};

        run_step(a_pal);
        run_step(a_bench);
        run_step(a_dist);
        run_step(a_dist_csv);
        run_json("DIST", a_dist_json);
        run_step(a_bw);
        run_step(a_bw_t1);
        run_step(a_bw_t999);
        run_step(a_bw_thp);
        run_step(a_bw_csv);
        run_json("BW", a_bw_json);
        run_step(a_auto);
        run_json("AUTO", a_auto_json);
        run_step(a_auto_csv);
    }

    if (strcmp(mode, "2node") == 0) {
        char *a_m1_d[] = {"/bin/latbench", "numa", "dist", "--max-mem", "1", "--batch-ms", "1", "--no-color", NULL};
        char *a_m1_b[] = {"/bin/latbench", "numa", "bw", "--max-mem", "1", "--batch-ms", "1", "--no-color", NULL};
        char *a_pin_d[] = {"/bin/numa_helper", "pin", "0,1", "/bin/latbench", "numa", "dist", "--no-color", NULL};
        char *a_pin_b[] = {"/bin/numa_helper", "pin", "0,1", "/bin/latbench", "numa", "bw", "--no-color", NULL};
        char *a_sec_d[] = {"/bin/numa_helper", "deny_mbind", "/bin/latbench", "numa", "dist", "--no-color", NULL};
        char *a_sec_dj[] = {"/bin/numa_helper", "deny_mbind", "/bin/latbench", "numa", "dist", "--json", NULL};
        char *a_sec_b[] = {"/bin/numa_helper", "deny_mbind", "/bin/latbench", "numa", "bw", "--no-color", NULL};
        char *a_sec_bj[] = {"/bin/numa_helper", "deny_mbind", "/bin/latbench", "numa", "bw", "--json", NULL};
        char *a_sec_a[] = {"/bin/numa_helper", "deny_mbind", "/bin/latbench", "auto", "--batch-ms", "1", "--max-mem", "8", "--no-color", NULL};

        printf("=== Edge: --max-mem 1 ===\n");
        run_step(a_m1_d);
        run_step(a_m1_b);
        printf("=== Edge: pinned to node 0 only (CPUs 0,1 -> expect skipped) ===\n");
        run_step(a_pin_d);
        run_step(a_pin_b);
        printf("=== Edge: seccomp mbind/set_mempolicy denied (expect skipped, exit 0) ===\n");
        run_step(a_sec_d);
        run_json("SECCOMP_DIST", a_sec_dj);
        run_step(a_sec_b);
        run_json("SECCOMP_BW", a_sec_bj);
        run_step(a_sec_a);
    }

    printf("NUMA_EMU_DONE mode=%s fails=%d\n", mode, g_fails);
    fflush(stdout);
    sync();
    usleep(100000);
    reboot(RB_POWER_OFF);
    return 0;
}

int main(int argc, char **argv)
{
    if (getpid() == 1) {
        return run_init();
    }
    if (argc >= 2 && strcmp(argv[1], "pin") == 0) {
        return cmd_pin(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "deny_mbind") == 0) {
        return cmd_deny_mbind(argc, argv);
    }
    return 2;
}

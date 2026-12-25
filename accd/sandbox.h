/*
 * sandbox.h -- per-OS privilege reduction
 *
 * Applies the platform's strongest available syscall + filesystem
 * confinement just before the main poll loop.  All paths log via
 * log_warn() on failure and never abort the server; the caller does
 * not need to check the return value.
 *
 *   OpenBSD: pledge("stdio rpath wpath cpath inet") + unveil() on
 *            the two writable directories.
 *   Linux:   seccomp-BPF allowlist (SCMP_ACT_KILL_PROCESS default)
 *            plus a Landlock ruleset scoped to the same directories.
 *            Either feature is skipped at runtime if the kernel or
 *            libseccomp is too old; both are skipped under ASAN /
 *            UBSAN / TSAN builds.
 *   Others:  no-op + one log_warn line.
 *
 * read_path, when not NULL, is a file that must stay readable though
 * it may not exist yet (the agent's commands file, bdr.c): unveiled
 * "r" on OpenBSD; on Linux its directory gets a read-files-only
 * Landlock rule, since a rule needs a path that exists.
 */
#ifndef ACCD_SANDBOX_H
#define ACCD_SANDBOX_H

void sandbox_apply(const char *cfg_dir, const char *results_dir,
    const char *read_path);

#endif

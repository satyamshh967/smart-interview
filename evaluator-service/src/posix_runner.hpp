#pragma once

// Linux process runner: the counterpart of the Windows Job Object code in evaluator.hpp.

#if !defined(__linux__)
#error "The evaluator supports Windows and Linux only"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace posix_runner {

struct Limits {
    int timeoutMs = 0;
    bool allowSubprocesses = false;           // compilers need them, submitted code doesn't
    unsigned long threadLimit = 0;            // 0 = none
    unsigned long long memoryLimit = 0;       // bytes, summed over the process group
    unsigned long long addressSpaceLimit = 0; // bytes per process, 0 = none
    unsigned long long fileSizeLimit = 0;     // bytes per written file
    size_t maxCaptureBytes = 0;               // per output stream
};

struct Result {
    bool launched = false;
    bool timedOut = false;
    bool memoryExceeded = false;
    bool threadLimitExceeded = false;
    int exitCode = 0;  // 128 + signal when killed by a signal
    int signal = 0;
    std::string stdoutData;
    std::string stderrData;
    long long elapsedMs = 0;
    long long peakMemoryKb = 0;
};

namespace detail {

#if defined(__x86_64__)
constexpr unsigned AUDIT_ARCH_CURRENT = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr unsigned AUDIT_ARCH_CURRENT = AUDIT_ARCH_AARCH64;
#else
#error "Add this CPU architecture to the seccomp filter"
#endif

struct Fd {
    int fd = -1;
    Fd() = default;
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    void reset() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
};

inline bool makePipe(Fd& readEnd, Fd& writeEnd) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) return false;
    readEnd.fd = fds[0];
    writeEnd.fd = fds[1];
    return true;
}

inline std::string findInPath(const std::string& program) {
    if (program.find('/') != std::string::npos) return program;
    const char* env = std::getenv("PATH");
    std::string path = (env && *env) ? env : "/usr/local/bin:/usr/bin:/bin";
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = std::min(path.find(':', start), path.size());
        std::string candidate = path.substr(start, end - start) + "/" + program;
        if (end > start && ::access(candidate.c_str(), X_OK) == 0) return candidate;
        start = end + 1;
    }
    return "";
}

/**
 * Stops the child from starting processes (unless allowed), leaving its process group,
 * signalling or tracing other processes, and opening sockets. Refusing fork outright is what
 * contains a fork bomb: it grows too fast to be caught by sampling and killing.
 * Runs between fork and exec, so it only makes system calls.
 */
inline bool installSyscallFilter(bool allowSubprocesses) {
    const unsigned self = static_cast<unsigned>(::getpid());
    constexpr unsigned NR = offsetof(seccomp_data, nr);
    constexpr unsigned ARCH = offsetof(seccomp_data, arch);
    constexpr unsigned ARG0 = offsetof(seccomp_data, args); // low 32 bits: both targets are little-endian
    constexpr unsigned DENY = SECCOMP_RET_ERRNO | EPERM;

#define EVAL_DENY(name) \
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (name), 0, 1), \
        BPF_STMT(BPF_RET | BPF_K, DENY)

    // Creates only threads when subprocesses aren't allowed. An impossible call number disables a rule.
    const unsigned clone = allowSubprocesses ? ~0u : static_cast<unsigned>(SYS_clone);
    const unsigned clone3 = allowSubprocesses ? ~0u : static_cast<unsigned>(SYS_clone3);

    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARCH),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_CURRENT, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, NR),
#if defined(__x86_64__)
        // The x32 ABI numbers the same calls differently
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
#endif
#if defined(SYS_fork)
        EVAL_DENY(allowSubprocesses ? ~0u : static_cast<unsigned>(SYS_fork)),
        EVAL_DENY(allowSubprocesses ? ~0u : static_cast<unsigned>(SYS_vfork)),
#endif
        // clone3 passes its flags in memory, which a filter can't read. libc falls back to clone.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, clone3, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, clone, 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARG0),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, DENY),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        EVAL_DENY(SYS_setsid),
        EVAL_DENY(SYS_setpgid),
        EVAL_DENY(SYS_ptrace),
        EVAL_DENY(SYS_process_vm_readv),
        EVAL_DENY(SYS_process_vm_writev),
        EVAL_DENY(SYS_socket),
        EVAL_DENY(SYS_tkill),
        EVAL_DENY(SYS_rt_sigqueueinfo),
        EVAL_DENY(SYS_rt_tgsigqueueinfo),
        EVAL_DENY(SYS_pidfd_open),
        EVAL_DENY(SYS_pidfd_send_signal),
        // io_uring can open sockets without calling socket()
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
        // kill() and tgkill() may only target the program itself, so abort() still works
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_kill, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_tgkill, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARG0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, self, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, DENY),
    };
#undef EVAL_DENY

    sock_fprog program;
    program.len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0]));
    program.filter = filter;
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

inline bool setLimit(int resource, unsigned long long value) {
    rlimit limit;
    limit.rlim_cur = limit.rlim_max = static_cast<rlim_t>(value);
    return ::setrlimit(static_cast<__rlimit_resource>(resource), &limit) == 0;
}

/** Same stack size on every host, so recursion depth and thread stacks don't depend on its ulimit. */
inline bool setStackLimit(rlim_t value) {
    rlimit limit;
    if (::getrlimit(RLIMIT_STACK, &limit) != 0) return false;
    limit.rlim_cur = std::min(value, limit.rlim_max);
    return ::setrlimit(RLIMIT_STACK, &limit) == 0;
}

/** Child side of the fork. Only async-signal-safe calls: other threads may have held locks. */
[[noreturn]] inline void execChild(const char* program, char* const argv[], char* const envp[],
                                   const char* workingDir, int in, int out, int err, int errorPipe,
                                   const Limits& limits) {
    bool ok = ::setpgid(0, 0) == 0 &&
              ::prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 &&
              ::dup2(in, STDIN_FILENO) >= 0 &&
              ::dup2(out, STDOUT_FILENO) >= 0 &&
              ::dup2(err, STDERR_FILENO) >= 0 &&
              ::chdir(workingDir) == 0 &&
              setLimit(RLIMIT_CORE, 0) &&
              setLimit(RLIMIT_NOFILE, 128) &&
              setStackLimit(8ull * 1024 * 1024) &&
              setLimit(RLIMIT_FSIZE, limits.fileSizeLimit) &&
              (limits.addressSpaceLimit == 0 || setLimit(RLIMIT_AS, limits.addressSpaceLimit));

#ifdef SYS_close_range
    // Another thread may hold a file open without O_CLOEXEC. CLOSE_RANGE_CLOEXEC (4) keeps
    // errorPipe usable until exec. Kernels before 5.11 don't have it; our own fds are O_CLOEXEC.
    ::syscall(SYS_close_range, 3u, ~0u, 4u);
#endif

    ::signal(SIGPIPE, SIG_DFL);
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);

    if (ok && installSyscallFilter(limits.allowSubprocesses)) ::execve(program, argv, envp);

    const int code = errno;
    [[maybe_unused]] ssize_t ignored = ::write(errorPipe, &code, sizeof(code));
    ::_exit(127);
}

/** Private memory of one process, in bytes. */
inline unsigned long long privateMemory(pid_t pid) {
    static const long pageSize = ::sysconf(_SC_PAGESIZE);
    std::ifstream statm("/proc/" + std::to_string(pid) + "/statm");
    unsigned long long size = 0, resident = 0, shared = 0;
    if (!(statm >> size >> resident >> shared) || resident <= shared) return 0;
    return (resident - shared) * static_cast<unsigned long long>(pageSize);
}

/** Private memory of every process in a group, in bytes. */
inline unsigned long long groupMemory(pid_t group) {
    unsigned long long total = 0;
    DIR* proc = ::opendir("/proc");
    if (!proc) return privateMemory(group);
    while (dirent* entry = ::readdir(proc)) {
        const pid_t pid = static_cast<pid_t>(std::atoi(entry->d_name));
        if (pid > 0 && ::getpgid(pid) == group) total += privateMemory(pid);
    }
    ::closedir(proc);
    return total;
}

inline unsigned long threadCount(pid_t pid) {
    struct stat info;
    if (::stat(("/proc/" + std::to_string(pid) + "/task").c_str(), &info) != 0) return 0;
    return info.st_nlink > 2 ? static_cast<unsigned long>(info.st_nlink) - 2 : 0; // one link per thread, plus two
}

/** Reads what is available. Closes the pipe at end of file; output past the cap is discarded. */
inline void readAvailable(Fd& pipe, std::string& out, size_t cap) {
    char buffer[16384];
    while (pipe.fd >= 0) {
        const ssize_t n = ::read(pipe.fd, buffer, sizeof(buffer));
        if (n > 0) {
            if (out.size() < cap) out.append(buffer, std::min<size_t>(static_cast<size_t>(n), cap - out.size()));
            if (static_cast<size_t>(n) < sizeof(buffer)) return;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == EAGAIN) {
            return;
        } else {
            pipe.reset();
        }
    }
}

} // namespace detail

/**
 * Runs a command in its own process group with a clean environment. The whole group is
 * killed on timeout, on a memory or thread-count breach, and when the program exits.
 *
 * Memory and thread count are sampled every few milliseconds, so a program can briefly
 * overshoot. The address-space limit bounds each process between samples.
 */
inline Result run(const std::vector<std::string>& args, const std::string& workingDir,
                  const std::string& input, const Limits& limits) {
    using namespace detail;
    using Clock = std::chrono::steady_clock;
    constexpr int SAMPLE_MS = 10;

    Result result;
    // Writing to a program that has already exited must return EPIPE, not kill the evaluator
    static std::once_flag ignoreSigpipe;
    std::call_once(ignoreSigpipe, [] { std::signal(SIGPIPE, SIG_IGN); });

    if (args.empty()) return result;
    const std::string program = findInPath(args[0]);
    if (program.empty()) return result;

    // Built before fork. The evaluator's own environment (and its token) is not passed on.
    const char* path = std::getenv("PATH");
    std::vector<std::string> env = {
        std::string("PATH=") + ((path && *path) ? path : "/usr/local/bin:/usr/bin:/bin"),
        "HOME=" + workingDir,
        "TMPDIR=" + workingDir,
        "LANG=C.UTF-8",
        "PYTHONDONTWRITEBYTECODE=1",
    };
    std::vector<char*> argv, envp;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    argv.push_back(nullptr);
    envp.push_back(nullptr);

    Fd inRead, inWrite, outRead, outWrite, errRead, errWrite, execRead, execWrite;
    if (!makePipe(inRead, inWrite) || !makePipe(outRead, outWrite) ||
        !makePipe(errRead, errWrite) || !makePipe(execRead, execWrite)) {
        return result;
    }

    const auto start = Clock::now();
    const pid_t child = ::fork();
    if (child < 0) return result;
    if (child == 0) {
        execChild(program.c_str(), argv.data(), envp.data(), workingDir.c_str(),
                  inRead.fd, outWrite.fd, errWrite.fd, execWrite.fd, limits);
    }
    inRead.reset();
    outWrite.reset();
    errWrite.reset();
    execWrite.reset();

    // End of file here means exec succeeded and closed the pipe
    int execError = 0;
    ssize_t got;
    do {
        got = ::read(execRead.fd, &execError, sizeof(execError));
    } while (got < 0 && errno == EINTR);
    if (got != 0) {
        ::kill(child, SIGKILL);
        while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        return result;
    }
    result.launched = true;

    for (int fd : {inWrite.fd, outRead.fd, errRead.fd}) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    Fd childFd; // readable once the child exits; stays -1 (ignored by poll) before Linux 5.3
    childFd.fd = static_cast<int>(::syscall(SYS_pidfd_open, child, 0));

    const auto deadline = start + std::chrono::milliseconds(limits.timeoutMs);
    auto nextSample = start;
    unsigned long long peakBytes = 0;
    size_t written = 0;
    if (input.empty()) inWrite.reset();

    while (true) {
        // WNOWAIT leaves the child as a zombie, so its pid can't be reused before the group is killed
        siginfo_t info;
        info.si_pid = 0;
        if (::waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == child) break;

        const auto now = Clock::now();
        if (now >= deadline) {
            result.timedOut = true;
            break;
        }
        if (now >= nextSample) {
            const unsigned long long memory = limits.allowSubprocesses ? groupMemory(child) : privateMemory(child);
            peakBytes = std::max(peakBytes, memory);
            if (memory > limits.memoryLimit) {
                result.memoryExceeded = true;
                break;
            }
            if (limits.threadLimit != 0 && threadCount(child) > limits.threadLimit) {
                result.threadLimitExceeded = true;
                break;
            }
            nextSample = Clock::now() + std::chrono::milliseconds(SAMPLE_MS);
        }

        std::array<pollfd, 4> fds = {{
            {inWrite.fd, POLLOUT, 0}, {outRead.fd, POLLIN, 0}, {errRead.fd, POLLIN, 0}, {childFd.fd, POLLIN, 0},
        }};
        const auto wake = std::min(deadline, nextSample);
        const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(wake - Clock::now()).count() + 1;
        ::poll(fds.data(), fds.size(), static_cast<int>(std::clamp<long long>(wait, 0, SAMPLE_MS)));

        if (fds[0].revents) {
            const ssize_t n = ::write(inWrite.fd, input.data() + written, input.size() - written);
            if (n > 0) written += static_cast<size_t>(n);
            if (written == input.size() || (n < 0 && errno != EAGAIN && errno != EINTR)) inWrite.reset();
        }
        if (fds[1].revents) readAvailable(outRead, result.stdoutData, limits.maxCaptureBytes);
        if (fds[2].revents) readAvailable(errRead, result.stderrData, limits.maxCaptureBytes);
    }

    result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    ::kill(-child, SIGKILL);

    int status = 0;
    rusage usage{};
    while (::wait4(child, &status, 0, &usage) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(status)) {
        result.signal = WTERMSIG(status);
        result.exitCode = 128 + result.signal;
    } else {
        result.exitCode = WEXITSTATUS(status);
    }

    // Every writer is dead or dying, so both pipes reach end of file
    for (int fd : {outRead.fd, errRead.fd}) {
        if (fd >= 0) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    }
    while (outRead.fd >= 0) readAvailable(outRead, result.stdoutData, limits.maxCaptureBytes);
    while (errRead.fd >= 0) readAvailable(errRead, result.stderrData, limits.maxCaptureBytes);

    result.peakMemoryKb = std::max<long long>(static_cast<long long>(peakBytes / 1024), usage.ru_maxrss);
    // Catches a spike that came and went between two samples
    if (!result.timedOut && static_cast<unsigned long long>(usage.ru_maxrss) * 1024 > limits.memoryLimit) {
        result.memoryExceeded = true;
    }
    return result;
}

} // namespace posix_runner

// Shake-to-Boost v2.2.0 - universal ARM64 Android daemon.
//
// Design rules implemented here (docs/RAG_CONTEXT.md):
//  - accelerometer discovery through evdev/IIO with EVIOCGABS calibration;
//  - cooldown check before any detector mathematics;
//  - two opposite-sign peaks with a sharp front and a settle pause;
//  - launcher/keyguard never receive full boost or background freeze;
//  - only user processes (uid >= 10000, oom_score_adj 250..700, not
//    whitelisted) are frozen through the cgroup v2 freezer;
//  - no drop_caches, no fstrim, no SIGSTOP;
//  - every sysfs write goes through access(W_OK) and is verified;
//  - epoll + timerfd + signalfd + inotify main loop;
//  - mlockall, ordinary scheduling (no RT thread), no RAM page-out claims;
//  - rotating log, machine readable status.json, crash-safe restore.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <deque>
#include <fstream>
#include <fnmatch.h>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sched.h>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SW_FRONT_PROXIMITY
#define SW_FRONT_PROXIMITY 0x05
#endif

// MediaTek sensorhub character devices.  These are the kernel ABI used by
// begonia and several other MTK phones whose accelerometer is not in evdev.
#define MTK_GSENSOR_READ _IOR(0x85, 0x03, int)
#define MTK_ALS_INIT _IO(0x84, 0x01)
#define MTK_ALS_READ _IOR(0x84, 0x03, int)

#ifndef IOPRIO_CLASS_SHIFT
#define IOPRIO_CLASS_SHIFT 13
#endif
#ifndef IOPRIO_WHO_PROCESS
#define IOPRIO_WHO_PROCESS 1
#endif
#ifndef IOPRIO_CLASS_BE
#define IOPRIO_CLASS_BE 2
#endif
#ifndef IOPRIO_CLASS_IDLE
#define IOPRIO_CLASS_IDLE 3
#endif
#ifndef IOPRIO_CLASS_NONE
#define IOPRIO_CLASS_NONE 0
#endif

static const char* kVersion = "v2.2.0";
static const int kVersionCode = 220;

// ---------------------------------------------------------------------------
// Small POSIX/C++ helpers
// ---------------------------------------------------------------------------

static int64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static std::string trim(const std::string& in) {
    size_t b = 0, e = in.size();
    while (b < e && (in[b] == ' ' || in[b] == '\t' || in[b] == '\r' || in[b] == '\n')) b++;
    while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t' || in[e - 1] == '\r' || in[e - 1] == '\n')) e--;
    return in.substr(b, e - b);
}

static bool starts_with(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}


static bool contains(const std::string& s, const std::string& p) {
    return s.find(p) != std::string::npos;
}

static std::string lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static std::string read_text(const std::string& path, size_t limit = 65536) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::string();
    std::string out;
    char buf[4096];
    while (out.size() < limit) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

static bool read_int(const std::string& path, long long& value) {
    std::string raw = trim(read_text(path, 256));
    if (raw.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long long v = strtoll(raw.c_str(), &end, 10);
    if (errno != 0 || end == raw.c_str()) return false;
    value = v;
    return true;
}

static long long read_int_or(const std::string& path, long long fallback) {
    long long v = fallback;
    if (!read_int(path, v)) return fallback;
    return v;
}

static bool exists(const std::string& path) {
    return access(path.c_str(), F_OK) == 0;
}

static bool readable(const std::string& path) {
    return access(path.c_str(), R_OK) == 0;
}

static bool writable(const std::string& path) {
    return access(path.c_str(), W_OK) == 0;
}

static std::string dirname_of(const std::string& path) {
    size_t p = path.find_last_of('/');
    if (p == std::string::npos) return ".";
    if (p == 0) return "/";
    return path.substr(0, p);
}

static bool mkdir_p(const std::string& path) {
    if (path.empty() || path == "/") return true;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i <= path.size()) {
        size_t slash = path.find('/', i);
        std::string part = path.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
        if (!part.empty()) {
            if (cur.size() > 1 && cur.back() != '/') cur += '/';
            cur += part;
            if (mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) return false;
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
    return true;
}

static bool remove_file_checked(const std::string& path) {
    return unlink(path.c_str()) == 0 || errno == ENOENT;
}

static bool write_all(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

// Every sysfs/procfs write must pass access(W_OK); no blind writes.
static bool write_sys(const std::string& path, const std::string& value) {
    if (access(path.c_str(), W_OK) != 0) return false;
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st {};
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (ftruncate(fd, 0) != 0) {
            close(fd);
            return false;
        }
    }
    bool ok = write_all(fd, value);
    if (close(fd) != 0) ok = false;
    return ok;
}

static std::atomic<unsigned long long> g_tmp_counter{0};

static bool write_atomic(const std::string& path, const std::string& data, mode_t mode = 0600) {
    if (!mkdir_p(dirname_of(path))) return false;
    std::string tmp = path + ".tmp." + std::to_string(getpid()) + "." +
                      std::to_string(g_tmp_counter.fetch_add(1));

    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    bool ok = write_all(fd, data);
    if (ok) ok = (fsync(fd) == 0);
    if (close(fd) != 0) ok = false;
    if (!ok) {
        unlink(tmp.c_str());
        return false;
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    chmod(path.c_str(), mode);
    return true;
}

static std::string format_double(double v, int precision = 3) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", precision, v);
    return std::string(buf);
}

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

static bool glob_match(const std::string& pattern, const std::string& text) {
    if (fnmatch(pattern.c_str(), text.c_str(), 0) == 0) return true;
    if (pattern.find('*') == std::string::npos && pattern.find('?') == std::string::npos) {
        return text.find(pattern) != std::string::npos;
    }
    return false;
}

// Executes a binary directly (never through a shell).  Used only for Android
// vendor commands that have no syscall equivalent (ndc/iw/vibrator).
static std::string exec_capture(const std::vector<std::string>& args, int timeout_ms, int* rc, size_t max_out = 8192) {
    if (rc) *rc = -1;
    if (args.empty()) return std::string();
    if (access(args[0].c_str(), X_OK) != 0) return std::string();

    // Build every C++ object before fork: the child of a multithreaded process
    // must restrict itself to async-signal-safe calls until execv.
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return std::string();

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return std::string();
    }
    if (pid == 0) {
        setpgid(0, 0);
        // The daemon blocks SIGTERM/INT/HUP/USR1 through signalfd; vendor
        // helpers must start with a clean mask so they can handle signals.
        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execv(argv[0], argv.data());
        _exit(127);
    }

    setpgid(pid, pid);
    close(pipefd[1]);
    std::string out;
    int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 1200);
    bool timed_out = false;
    char buf[512];
    for (;;) {
        int remaining = static_cast<int>(deadline - now_ms());
        if (remaining <= 0) { timed_out = true; break; }
        struct pollfd pfd { pipefd[0], POLLIN, 0 };
        int pr = poll(&pfd, 1, remaining);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) { timed_out = true; break; }
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            if (out.size() < max_out) {
                size_t to_append = std::min(static_cast<size_t>(n), max_out - out.size());
                out.append(buf, to_append);
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        break;
    }
    close(pipefd[0]);
    if (timed_out) kill(-pid, SIGKILL);

    // Never leave the boost worker stuck in an unbounded waitpid.
    int status = 0;
    pid_t waited = 0;
    int64_t wait_deadline = now_ms() + 500;
    do {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid || (waited < 0 && errno != EINTR)) break;
        if (waited < 0) continue;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (now_ms() < wait_deadline);
    if (waited == 0) {
        timed_out = true;
        kill(-pid, SIGKILL);
        try {
            std::thread([pid]() {
                int child_status = 0;
                while (waitpid(pid, &child_status, 0) < 0 && errno == EINTR) {}
            }).detach();
        } catch (const std::exception&) {
            fprintf(stderr, "shake_boostd: cannot start child reaper for pid %d\n", pid);
        }
    }
    if (rc) {
        if (timed_out) *rc = 124;
        else if (WIFEXITED(status)) *rc = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) *rc = 128 + WTERMSIG(status);
    }
    return out;
}

class UniqueFd {
  public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }
    int get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    int release() {
        int fd = fd_;
        fd_ = -1;
        return fd;
    }
    void reset(int fd = -1) {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }
    explicit operator bool() const { return fd_ >= 0; }

  private:
    int fd_ = -1;
};

// ---------------------------------------------------------------------------
// Rotating logger
// ---------------------------------------------------------------------------

class RotatingLog {
  public:
    RotatingLog() = default;
    RotatingLog(const std::string& path, size_t max_bytes) { open(path, max_bytes); }
    ~RotatingLog() { close(); }
    RotatingLog(const RotatingLog&) = delete;
    RotatingLog& operator=(const RotatingLog&) = delete;

    bool open(const std::string& path, size_t max_bytes) {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
        path_ = path;
        max_bytes_ = max_bytes ? max_bytes : 256 * 1024;
        if (!mkdir_p(dirname_of(path_))) return false;
        fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        return fd_ >= 0;
    }

    void log(char level, const char* tag, const char* fmt, ...) {
        char msg[16384];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        write_line(level, tag, msg);
    }

  private:
    void close() {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
    }

    void close_locked() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    void write_line(char level, const char* tag, const char* msg) {
        struct timespec ts {};
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tmv {};
        localtime_r(&ts.tv_sec, &tmv);
        char head[96];
        std::snprintf(head, sizeof(head), "%04d-%02d-%02d %02d:%02d:%02d.%03ld %c/%s: ",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ts.tv_nsec / 1000000,
                      level, tag ? tag : "daemon");
        std::string line = std::string(head) + msg + "\n";

        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ < 0) return;
        struct stat st {};
        if (fstat(fd_, &st) == 0 && max_bytes_ > 0 &&
            static_cast<size_t>(st.st_size) + line.size() > max_bytes_) {
            std::string rotated = path_ + ".1";
            ::close(fd_);
            fd_ = -1;
            unlink(rotated.c_str());
            rename(path_.c_str(), rotated.c_str());
            fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
            if (fd_ < 0) return;
        }
        write_all(fd_, line);
    }

    std::mutex mu_;
    std::string path_;
    size_t max_bytes_ = 256 * 1024;
    int fd_ = -1;
};

static RotatingLog* g_log = nullptr;
static RotatingLog* g_decisions = nullptr;

#define LOGI(tag, ...) do { if (g_log) g_log->log('I', tag, __VA_ARGS__); } while (0)
#define LOGW(tag, ...) do { if (g_log) g_log->log('W', tag, __VA_ARGS__); } while (0)
#define LOGE(tag, ...) do { if (g_log) g_log->log('E', tag, __VA_ARGS__); } while (0)
#define LOGD(tag, ...) do { if (g_log) g_log->log('D', tag, __VA_ARGS__); } while (0)
#define DECISION(code, ...) do { if (g_decisions) g_decisions->log('D', code, __VA_ARGS__); } while (0)

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

// Companion overlay APK contract (installed by the Magisk module scripts).
static const char* const kOverlayPackage = "com.shakeboost.overlay";
static const char* const kOverlayTriggerAction = "com.shakeboost.overlay.TRIGGER";
static const char* const kOverlayTriggerComponent = "com.shakeboost.overlay/.OverlayTriggerReceiver";

struct Config {
    std::string detector_profile = "standard";
    double shake_threshold_g = 2.0;
    double sharp_rise_g = 2.5;
    double settle_g = 1.5;
    int cooldown_sec = 60;
    int window_ms = 600;
    int min_peaks = 2;
    int peak_sep_min_ms = 100;
    int peak_sep_max_ms = 600;
    int settle_ms = 100;
    int pending_timeout_ms = 1000;
    double strong_single_peak_g = 2.2;
    bool enable_single_peak = false;
    double strict_threshold_g = 2.8;
    double strict_sharp_rise_g = 2.5;
    double strict_settle_g = 1.5;
    int strict_window_ms = 800;
    int strict_peak_sep_min_ms = 150;
    int strict_peak_sep_max_ms = 550;
    int strict_settle_ms = 150;
    int boost_duration_sec = 10;
    int freeze_duration_sec = 20;
    int freeze_oom_min = 250;
    int freeze_oom_max = 1000;
    int freeze_max_pids = 64;
    int read_ahead_kb = 1024;
    int vibrate_ms = 60;
    int sample_hz = 30;
    int log_max_kb = 256;
    int minimal_renice_ms = 3000;
    int minimal_renice_value = -5;
    bool enable_gpu = true;
    bool enable_readahead = true;
    bool enable_freeze = true;
    bool enable_thread_affinity = true;
    bool enable_trim_before_freeze = true;
    int trim_timeout_ms = 500;
    int trim_total_budget_ms = 3000;
    bool enable_compact = false;
    bool enable_schedtune = true;
    int schedtune_boost = 80;
    bool enable_shield = true;
    bool enable_irq_affinity = true;
    bool enable_overlay_trigger = true;
    bool pressure_gate = false;
    double pressure_cpu_max = 10.0;
    double pressure_mem_max = 5.0;
    std::string sensor_backend = "auto";
};

struct Paths {
    std::string module;
    std::string config_dir;
    std::string runtime;
    std::string state;
    std::string module_logs;
    std::string runtime_logs;
    std::string pidfile;
    std::string bin;
    std::string tuning;
    std::string whitelist;
};

static Paths g_paths;
static Config g_cfg;
static std::mutex g_cfg_mu;
static std::atomic<int> g_cooldown_sec{60};

static void set_default_paths(const std::string& module_arg, const std::string& runtime_arg,
                              const std::string& config_arg) {
    g_paths.module = module_arg.empty() ? "/data/adb/modules/shake_boost" : module_arg;
    g_paths.runtime = runtime_arg.empty() ? "/data/adb/shake_boost" : runtime_arg;
    g_paths.config_dir = config_arg.empty() ? g_paths.module + "/config" : config_arg;
    g_paths.state = g_paths.runtime + "/state";
    g_paths.module_logs = g_paths.module + "/logs";
    g_paths.runtime_logs = g_paths.runtime + "/logs";
    g_paths.pidfile = g_paths.runtime + "/shake_boostd.pid";
    g_paths.bin = g_paths.module + "/bin/shake_boostd";
    g_paths.tuning = g_paths.config_dir + "/tuning.conf";
    g_paths.whitelist = g_paths.config_dir + "/whitelist.conf";
}

static int clamp_int(long long v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return static_cast<int>(v);
}

static double clamp_double(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static bool parse_bool(const std::string& v, bool& out) {
    std::string s = lower_copy(trim(v));
    if (s == "1" || s == "true" || s == "yes" || s == "on") { out = true; return true; }
    if (s == "0" || s == "false" || s == "no" || s == "off") { out = false; return true; }
    return false;
}

static void load_config() {
    Config c;
    std::ifstream in(g_paths.tuning);
    std::string line;
    int line_no = 0;
    while (std::getline(in, line)) {
        line_no++;
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) {
            LOGW("config", "line %d ignored: no '='", line_no);
            continue;
        }
        std::string key = trim(s.substr(0, eq));
        std::string val = trim(s.substr(eq + 1));
        size_t comment = val.find(" #");
        if (comment != std::string::npos) val = trim(val.substr(0, comment));
        errno = 0;
        char* end = nullptr;
        if (key == "detector_profile") {
            std::string v = lower_copy(val);
            if (v == "standard" || v == "strict") c.detector_profile = v;
            else LOGW("config", "invalid detector_profile '%s' (standard|strict)", val.c_str());
        } else if (key == "shake_threshold_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.shake_threshold_g = clamp_double(d, 1.4, 3.5);
        } else if (key == "strict_threshold_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.strict_threshold_g = clamp_double(d, 2.0, 4.0);
        } else if (key == "strict_sharp_rise_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.strict_sharp_rise_g = clamp_double(d, 0.5, 3.0);
        } else if (key == "strict_settle_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.strict_settle_g = clamp_double(d, 0.5, 2.0);
        } else if (key == "strict_window_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.strict_window_ms = clamp_int(v, 400, 2000);
        } else if (key == "strict_peak_separation_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.strict_peak_sep_min_ms = clamp_int(v, 100, 400);
        } else if (key == "strict_peak_separation_max_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.strict_peak_sep_max_ms = clamp_int(v, 300, 900);
        } else if (key == "strict_settle_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.strict_settle_ms = clamp_int(v, 80, 400);
        } else if (key == "cooldown_sec") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.cooldown_sec = clamp_int(v, 30, 600);
        } else if (key == "window_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.window_ms = clamp_int(v, 300, 2000);
        } else if (key == "min_peaks") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.min_peaks = clamp_int(v, 2, 4);
        } else if (key == "peak_separation_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.peak_sep_min_ms = clamp_int(v, 50, 400);
        } else if (key == "peak_separation_max_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.peak_sep_max_ms = clamp_int(v, 100, 900);
        } else if (key == "settle_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.settle_ms = clamp_int(v, 50, 400);
        } else if (key == "pending_timeout_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.pending_timeout_ms = clamp_int(v, 500, 3000);
        } else if (key == "settle_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.settle_g = clamp_double(d, 0.5, 2.0);
        } else if (key == "strong_single_peak_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.strong_single_peak_g = clamp_double(d, 1.8, 3.5);
        } else if (key == "enable_single_peak") {
            bool b = c.enable_single_peak;
            if (parse_bool(val, b)) c.enable_single_peak = b;
        } else if (key == "sharp_rise_g") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.sharp_rise_g = clamp_double(d, 0.5, 3.0);
        } else if (key == "boost_duration_sec") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.boost_duration_sec = clamp_int(v, 3, 60);
        } else if (key == "freeze_duration_sec") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.freeze_duration_sec = clamp_int(v, 3, 120);
        } else if (key == "freeze_oom_min") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.freeze_oom_min = clamp_int(v, 0, 900);
        } else if (key == "freeze_oom_max") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.freeze_oom_max = clamp_int(v, 100, 1000);
        } else if (key == "freeze_max_pids") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.freeze_max_pids = clamp_int(v, 1, 256);
        } else if (key == "read_ahead_kb") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.read_ahead_kb = clamp_int(v, 128, 4096);
        } else if (key == "vibrate_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.vibrate_ms = clamp_int(v, 5, 200);
        } else if (key == "sample_hz") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.sample_hz = clamp_int(v, 20, 100);
        } else if (key == "log_max_kb") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.log_max_kb = clamp_int(v, 64, 8192);
        } else if (key == "minimal_renice_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.minimal_renice_ms = clamp_int(v, 500, 10000);
        } else if (key == "minimal_renice_value") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.minimal_renice_value = clamp_int(v, -20, 0);
        } else if (key == "enable_gpu") {
            bool b = c.enable_gpu;
            if (parse_bool(val, b)) c.enable_gpu = b;
        } else if (key == "enable_readahead") {
            bool b = c.enable_readahead;
            if (parse_bool(val, b)) c.enable_readahead = b;
        } else if (key == "enable_freeze") {
            bool b = c.enable_freeze;
            if (parse_bool(val, b)) c.enable_freeze = b;
        } else if (key == "enable_thread_affinity") {
            bool b = c.enable_thread_affinity;
            if (parse_bool(val, b)) c.enable_thread_affinity = b;
        } else if (key == "enable_trim_before_freeze") {
            bool b = c.enable_trim_before_freeze;
            if (parse_bool(val, b)) c.enable_trim_before_freeze = b;
        } else if (key == "trim_timeout_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.trim_timeout_ms = clamp_int(v, 100, 5000);
        } else if (key == "trim_total_budget_ms") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.trim_total_budget_ms = clamp_int(v, 500, 15000);
        } else if (key == "enable_compact") {
            bool b = c.enable_compact;
            if (parse_bool(val, b)) c.enable_compact = b;
        } else if (key == "enable_schedtune") {
            bool b = c.enable_schedtune;
            if (parse_bool(val, b)) c.enable_schedtune = b;
        } else if (key == "enable_shield") {
            bool b = c.enable_shield;
            if (parse_bool(val, b)) c.enable_shield = b;
        } else if (key == "enable_irq_affinity") {
            bool b = c.enable_irq_affinity;
            if (parse_bool(val, b)) c.enable_irq_affinity = b;
        } else if (key == "enable_overlay_trigger") {
            bool b = c.enable_overlay_trigger;
            if (parse_bool(val, b)) c.enable_overlay_trigger = b;
        } else if (key == "schedtune_boost") {
            long long v = strtoll(val.c_str(), &end, 10);
            if (end != val.c_str() && errno == 0) c.schedtune_boost = clamp_int(v, 0, 100);
        } else if (key == "pressure_gate") {
            bool b = c.pressure_gate;
            if (parse_bool(val, b)) c.pressure_gate = b;
        } else if (key == "pressure_cpu_avg10_max") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.pressure_cpu_max = clamp_double(d, 0.0, 100.0);
        } else if (key == "pressure_mem_avg10_max") {
            double d = strtod(val.c_str(), &end);
            if (end != val.c_str() && errno == 0) c.pressure_mem_max = clamp_double(d, 0.0, 100.0);
        } else if (key == "sensor_backend") {
            if (val == "auto" || val == "evdev" || val == "iio" || val == "mtk") {
                c.sensor_backend = val;
            }
        } else {
            LOGW("config", "unknown key '%s' ignored", key.c_str());
        }
    }
    if (c.freeze_oom_min > c.freeze_oom_max) std::swap(c.freeze_oom_min, c.freeze_oom_max);
    if (c.pending_timeout_ms < c.settle_ms) c.pending_timeout_ms = c.settle_ms;
    if (c.peak_sep_min_ms > c.peak_sep_max_ms) std::swap(c.peak_sep_min_ms, c.peak_sep_max_ms);
    if (c.strict_peak_sep_min_ms > c.strict_peak_sep_max_ms)
        std::swap(c.strict_peak_sep_min_ms, c.strict_peak_sep_max_ms);

    if (c.strong_single_peak_g < c.shake_threshold_g) c.strong_single_peak_g = c.shake_threshold_g;

    g_cooldown_sec.store(c.cooldown_sec);
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    g_cfg = c;
}

static Config config_copy() {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    return g_cfg;
}

// Pure argv builder for the asynchronous companion-APK broadcast trigger.
// Kept separate from spawning so the exact command line is unit-testable
// without touching a device.
static std::vector<std::string> build_overlay_trigger_args(bool use_am,
                                                           const std::string& exe,
                                                           long long token) {
    std::vector<std::string> args;
    args.push_back(exe);
    if (!use_am) args.push_back("activity");
    args.push_back("broadcast");
    // FLAG_INCLUDE_STOPPED_PACKAGES (0x00000020): the companion APK has no
    // launcher and is normally in stopped state until the first trigger.
    args.push_back("-f");
    args.push_back("0x00000020");
    args.push_back("-a");
    args.push_back(kOverlayTriggerAction);
    args.push_back("-n");
    args.push_back(kOverlayTriggerComponent);
    args.push_back("--es");
    args.push_back("token");
    args.push_back(std::to_string(token));
    return args;
}

// Fire-and-forget companion overlay trigger (v2.2 Step 2.4).
// Double-fork so the boost worker never waits for `am`/`cmd` and the
// intermediate child is reaped immediately; failures are logged and never
// affect boost/restore state.
static bool spawn_overlay_trigger(const Config& cfg) {
    if (!cfg.enable_overlay_trigger) return true;

    bool use_am = access("/system/bin/am", X_OK) == 0;
    bool use_cmd = !use_am && access("/system/bin/cmd", X_OK) == 0;
    if (!use_am && !use_cmd) {
        LOGW("overlay", "trigger skipped: neither /system/bin/am nor /system/bin/cmd available");
        return false;
    }
    std::string exe = use_am ? "/system/bin/am" : "/system/bin/cmd";
    std::vector<std::string> args = build_overlay_trigger_args(use_am, exe, now_ms());
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull < 0) {
        LOGW("overlay", "trigger skipped: cannot open /dev/null: %s", strerror(errno));
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(devnull);
        LOGW("overlay", "trigger fork failed: %s", strerror(err));
        return false;
    }
    if (pid == 0) {
        // Async-signal-safe calls only until execv.
        setsid();
        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
        pid_t grandchild = fork();
        if (grandchild < 0) _exit(126);
        if (grandchild > 0) _exit(0);
        execv(argv[0], argv.data());
        _exit(127);
    }
    close(devnull);

    // Reap the intermediate child (it exits right after the second fork).
    int status = 0;
    pid_t waited = 0;
    int64_t deadline = now_ms() + 100;
    for (;;) {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) break;
        if (waited < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (now_ms() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (waited != pid) {
        try {
            std::thread([pid]() {
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            }).detach();
        } catch (const std::exception&) {
            LOGW("overlay", "cannot start reaper for trigger helper pid %d", static_cast<int>(pid));
        }
        LOGW("overlay", "trigger helper pid %d did not exit promptly", static_cast<int>(pid));
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOGW("overlay", "trigger helper failed (status=%d)", status);
        return false;
    }
    LOGI("overlay", "companion trigger dispatched via %s", exe.c_str());
    return true;
}

// ---------------------------------------------------------------------------
// Hardware discovery (no model-specific paths or core numbers)
// ---------------------------------------------------------------------------

struct CpuPolicy {
    std::string dir;
    std::string related;
    unsigned long long mask = 0;
    long long max_freq = 0;
    long long min_freq = 0;
    long long cur_min = 0;
    long long cur_max = 0;
    long long capacity = 0;
    std::string governor;
    bool big = false;
    bool w_min = false;
    bool w_max = false;
    bool w_gov = false;
};

struct CpuInfo {
    bool supported = false;
    std::string method = "none";
    unsigned long long big_mask = 0;
    unsigned long long little_mask = 0;
    long long max_freq = 0;
    std::string big_mask_str;
    std::string little_mask_str;
    std::vector<CpuPolicy> policies;
};

struct GpuInfo {
    bool supported = false;
    std::string kind = "none";
    std::string dir;
    std::string max_path;
    std::string min_path;
    std::string gov_path;
    std::string cur_path;
    long long max_freq = 0;
    long long min_freq = 0;
    long long cur_freq = 0;
    long long write_scale = 1;
    std::string governor;
    bool w_max = false;
    bool w_min = false;
    bool w_gov = false;
};

struct StorageNode {
    std::string name;
    std::string path;
    long long read_ahead = 0;
    bool writable = false;
};

struct VibratorProfile {
    bool leds = false;
    bool timed = false;
    bool use_cmd = false;
    std::string base;
    std::string vmax;
    std::string vmax_max;
    std::string brightness;
    std::string max_brightness;
    std::string duration;
    std::string activate;
    std::string state;
    std::string timed_enable;
};

struct StuneNode {
    std::string path;
    std::string boost_path;
    std::string prefer_idle_path;
    std::string boost_value;
    std::string prefer_idle_value;
    bool w_boost = false;
    bool w_prefer_idle = false;
};

struct HardwareSummary {
    CpuInfo cpu;
    GpuInfo gpu;
    std::vector<StorageNode> storage;
    std::string backlight;
    VibratorProfile vib;
    std::string vibrator;
    std::string wifi;
    std::string cgroup;
    double pressure_cpu = -1.0;
    double pressure_mem = -1.0;
    std::string top_app;
    std::vector<StuneNode> stune;
};

static std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = opendir(path.c_str());
    if (!d) return out;
    struct dirent* de = nullptr;
    while ((de = readdir(d)) != nullptr) {
        std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        out.push_back(n);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

static unsigned long long parse_cpu_mask(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) return 0;
    for (char& c : s) {
        if (c == ',' || c == '\t') c = ' ';
    }
    std::vector<std::string> tokens;
    std::stringstream ss(s);
    std::string tok;
    while (ss >> tok) tokens.push_back(tok);
    if (tokens.empty()) return 0;

    unsigned long long mask = 0;
    bool list_form = tokens.size() > 1;
    for (const auto& t : tokens) {
        if (t.find('-') != std::string::npos) list_form = true;
    }
    if (list_form) {
        for (const auto& t : tokens) {
            size_t dash = t.find('-');
            if (dash != std::string::npos) {
                long a = strtol(trim(t.substr(0, dash)).c_str(), nullptr, 10);
                long b = strtol(trim(t.substr(dash + 1)).c_str(), nullptr, 10);
                if (a < 0) a = 0;
                if (b > 63) b = 63;
                for (long i = a; i <= b; ++i) mask |= (1ULL << i);
            } else if (!t.empty()) {
                long a = strtol(t.c_str(), nullptr, 10);
                if (a >= 0 && a < 64) mask |= (1ULL << a);
            }
        }
        return mask;
    }

    bool has_alpha = s.find_first_of("abcdefABCDEF") != std::string::npos;
    if (has_alpha || s.size() >= 8) return strtoull(s.c_str(), nullptr, 16);
    long a = strtol(s.c_str(), nullptr, 10);
    if (a >= 0 && a < 64) return 1ULL << a;
    return strtoull(s.c_str(), nullptr, 16);
}

static std::string mask_to_string(unsigned long long mask) {
    char buf[32];
    if (mask > 0xffffffffULL) std::snprintf(buf, sizeof(buf), "%016llx", mask);
    else std::snprintf(buf, sizeof(buf), "%08llx", mask & 0xffffffffULL);
    return std::string(buf);
}

static bool is_touch_display_irq_name(const std::string& name) {
    std::string n = lower_copy(name);
    static const char* const touch_patterns[] = {
        "touch", "tpd", "goodix", "focal", "ft5", "nvt", "novatek", "synaptic",
        "nt36", "mxt", "ilitek", "ili2", "ts-spi"
    };
    static const char* const display_patterns[] = {
        "dsi", "drm", "lcm", "disp", "mdp", "ovl", "mutex", "esd", "display", "panel"
    };
    for (const char* p : touch_patterns) {
        if (contains(n, p)) return true;
    }
    for (const char* p : display_patterns) {
        if (contains(n, p)) return true;
    }
    return false;
}

// IRQ affinity masks use hex, never the decimal/range parser for CPU lists.
static unsigned long long parse_irq_hex_mask(const std::string& raw) {
    std::string s = trim(raw);
    std::string cleaned;
    cleaned.reserve(s.size());
    for (char c : s) {
        if (c == ',' || c == ' ' || c == '\t') continue;
        cleaned.push_back(c);
    }
    if (cleaned.empty()) return 0;
    for (char c : cleaned) {
        bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                   (c >= 'A' && c <= 'F');
        if (!hex) return 0;
    }
    errno = 0;
    char* end = nullptr;
    unsigned long long v = strtoull(cleaned.c_str(), &end, 16);
    if (errno != 0 || end == cleaned.c_str() || *end != '\0') return 0;
    return v;
}

static std::string format_irq_mask_hex(unsigned long long mask) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llx", mask);
    return std::string(buf);
}

static long long first_cpu_in_mask(unsigned long long mask) {
    for (int i = 0; i < 64; ++i) {
        if (mask & (1ULL << i)) return i;
    }
    return -1;
}

static CpuInfo discover_cpu() {
    CpuInfo info;
    const std::string base = "/sys/devices/system/cpu/cpufreq";
    std::vector<std::string> policies = list_dir(base);
    for (const auto& name : policies) {
        if (!starts_with(name, "policy")) continue;
        std::string dir = base + "/" + name;
        CpuPolicy p;
        p.dir = dir;
        p.max_freq = read_int_or(dir + "/cpuinfo_max_freq", 0);
        if (p.max_freq <= 0) {
            p.max_freq = read_int_or(dir + "/scaling_max_freq", 0);
        }
        if (p.max_freq <= 0) continue;
        p.related = trim(read_text(dir + "/related_cpus", 128));
        if (p.related.empty()) p.related = trim(read_text(dir + "/affected_cpus", 128));
        p.mask = parse_cpu_mask(p.related);
        if (p.mask == 0) {
            long idx = strtol(name.c_str() + 6, nullptr, 10);
            if (idx >= 0 && idx < 64) p.mask = 1ULL << idx;
        }
        p.min_freq = read_int_or(dir + "/cpuinfo_min_freq", 0);
        p.cur_min = read_int_or(dir + "/scaling_min_freq", 0);
        p.cur_max = read_int_or(dir + "/scaling_max_freq", 0);
        p.governor = trim(read_text(dir + "/scaling_governor", 128));
        if (p.cur_min == 0) p.cur_min = p.min_freq;
        if (p.cur_max == 0) p.cur_max = p.max_freq;
        long long first = first_cpu_in_mask(p.mask);
        if (first >= 0) {
            std::string cap = "/sys/devices/system/cpu/cpu" + std::to_string(first) + "/cpu_capacity";
            p.capacity = read_int_or(cap, 0);
            if (p.capacity == 0) p.capacity = read_int_or(dir + "/cpu_capacity", 0);
        }
        p.w_min = writable(dir + "/scaling_min_freq");
        p.w_max = writable(dir + "/scaling_max_freq");
        p.w_gov = writable(dir + "/scaling_governor");
        info.policies.push_back(p);
        if (p.max_freq > info.max_freq) info.max_freq = p.max_freq;
    }
    if (info.policies.empty()) return info;

    std::sort(info.policies.begin(), info.policies.end(),
              [](const CpuPolicy& a, const CpuPolicy& b) {
                  return first_cpu_in_mask(a.mask) < first_cpu_in_mask(b.mask);
              });

    long long max_cap = 0;
    long long min_cap = LLONG_MAX;
    for (const auto& p : info.policies) {
        if (p.capacity > 0) {
            max_cap = std::max(max_cap, p.capacity);
            min_cap = std::min(min_cap, p.capacity);
        }
    }

    bool use_capacity = max_cap > 0 && min_cap != LLONG_MAX && max_cap > min_cap * 11 / 10;
    unsigned long long big = 0, little = 0;
    if (use_capacity) {
        info.method = "capacity";
        for (auto& p : info.policies) {
            p.big = p.capacity >= max_cap * 85 / 100;
        }
    } else {
        info.method = "freq";
        for (auto& p : info.policies) {
            p.big = p.max_freq == info.max_freq;
        }
    }
    for (auto& p : info.policies) {
        if (p.big) big |= p.mask;
        else little |= p.mask;
    }
    if (big == 0 || little == 0) {
        // Capacity may be unavailable or all-equal; fall back to frequency,
        // and only then accept a single-cluster topology.
        info.method = "freq-fallback";
        for (auto& p : info.policies) p.big = p.max_freq == info.max_freq;
        big = 0;
        little = 0;
        for (auto& p : info.policies) {
            if (p.big) big |= p.mask;
            else little |= p.mask;
        }
        if (big == 0 || little == 0) {
            info.method = "single";
            for (auto& p : info.policies) p.big = true;
            big = 0;
            little = 0;
            for (auto& p : info.policies) big |= p.mask;
        }
    }
    info.big_mask = big;
    info.little_mask = little;
    info.big_mask_str = mask_to_string(big);
    info.little_mask_str = mask_to_string(little);
    info.supported = true;
    return info;
}

static bool devfreq_is_gpu(const std::string& name) {
    std::string n = lower_copy(name);
    return contains(n, "gpu") || contains(n, "mali") || contains(n, "kgsl") ||
           contains(n, "adreno") || contains(n, "gegpu") || contains(n, "ged");
}

static GpuInfo discover_gpu() {
    GpuInfo g;
    std::vector<std::string> candidates;
    const std::string kgsl = "/sys/class/kgsl/kgsl-3d0/devfreq";
    if (exists(kgsl + "/max_freq")) candidates.push_back(kgsl);
    for (const auto& name : list_dir("/sys/class/devfreq")) {
        std::string dir = "/sys/class/devfreq/" + name;
        if (devfreq_is_gpu(name) && exists(dir + "/max_freq")) candidates.push_back(dir);
    }
    for (const auto& dir : candidates) {
        if (!exists(dir + "/max_freq")) continue;
        g.supported = true;
        g.kind = "devfreq";
        g.dir = dir;
        g.max_path = dir + "/max_freq";
        g.min_path = dir + "/min_freq";
        g.gov_path = dir + "/governor";
        g.cur_path = dir + "/cur_freq";
        g.max_freq = read_int_or(g.max_path, 0);
        g.min_freq = read_int_or(g.min_path, 0);
        g.cur_freq = read_int_or(g.cur_path, g.max_freq);
        g.governor = trim(read_text(g.gov_path, 128));
        g.w_max = writable(g.max_path);
        g.w_min = writable(g.min_path);
        g.w_gov = writable(g.gov_path);
        if (g.max_freq <= 0) continue;
        return g;
    }

    // MediaTek legacy interface used by MT6785: values are read in MHz,
    // but this kernel accepts writes in kHz. Governor support is discovered
    // separately; begonia exposes only "Default".
    const std::string mtk = "/sys/kernel/gpu";
    if (exists(mtk + "/gpu_max_clock")) {
        std::string max_path = mtk + "/gpu_max_clock";
        long long v = read_int_or(max_path, 0);
        if (v > 0) {
            g.supported = true;
            g.kind = "mtk_legacy";
            g.dir = mtk;
            g.max_path = max_path;
            g.min_path = exists(mtk + "/gpu_min_clock") ? mtk + "/gpu_min_clock" : "";
            g.gov_path = exists(mtk + "/gpu_governor") ? mtk + "/gpu_governor" : "";
            g.cur_path = exists(mtk + "/gpu_clock") ? mtk + "/gpu_clock" : "";
            g.max_freq = v;
            g.min_freq = g.min_path.empty() ? 0 : read_int_or(g.min_path, 0);
            g.cur_freq = read_int_or(g.cur_path, v);
            g.governor = g.gov_path.empty() ? std::string() : trim(read_text(g.gov_path, 128));
            g.write_scale = v < 10000 ? 1000 : 1;
            g.w_max = writable(g.max_path);
            g.w_min = !g.min_path.empty() && writable(g.min_path);
            g.w_gov = !g.gov_path.empty() && writable(g.gov_path);
        }
    }
    return g;
}

static std::vector<StorageNode> discover_storage(bool only_writable) {
    std::vector<StorageNode> out;
    for (const auto& name : list_dir("/sys/block")) {
        bool include = starts_with(name, "sd") || starts_with(name, "mmcblk") ||
                       starts_with(name, "nvme");
        if (!include) continue;
        if (starts_with(name, "loop") || starts_with(name, "ram") ||
            starts_with(name, "zram") || starts_with(name, "dm-") ||
            starts_with(name, "md")) {
            continue;
        }
        std::string ra = "/sys/block/" + name + "/queue/read_ahead_kb";
        if (!exists(ra)) continue;
        StorageNode n;
        n.name = name;
        n.path = ra;
        n.read_ahead = read_int_or(ra, 0);
        n.writable = writable(ra);
        if (only_writable && !n.writable) continue;
        out.push_back(n);
    }
    return out;
}

static std::string discover_backlight() {
    for (const auto& name : list_dir("/sys/class/backlight")) {
        std::string p = "/sys/class/backlight/" + name + "/brightness";
        if (readable(p)) return p;
    }
    const char* led[] = {"/sys/class/leds/lcd-backlight/brightness"};
    for (const char* p : led) {
        if (readable(p)) return p;
    }
    for (const auto& name : list_dir("/sys/class/leds")) {
        std::string ln = lower_copy(name);
        if (contains(ln, "lcd") || contains(ln, "backlight")) {
            std::string p = "/sys/class/leds/" + name + "/brightness";
            if (readable(p)) return p;
        }
    }
    return std::string();
}

static VibratorProfile discover_vibrator(std::string& display) {
    VibratorProfile p;
    for (const auto& name : list_dir("/sys/class/leds")) {
        if (!contains(lower_copy(name), "vibrat")) continue;
        std::string dir = "/sys/class/leds/" + name;
        bool has_activate = writable(dir + "/activate");
        bool has_brightness = writable(dir + "/brightness");
        bool has_vmax = writable(dir + "/vmax");
        if (!has_activate && !has_brightness && !has_vmax) continue;
        p.leds = true;
        p.base = dir;
        p.duration = dir + "/duration";
        p.activate = dir + "/activate";
        p.brightness = dir + "/brightness";
        p.max_brightness = dir + "/max_brightness";
        p.vmax = dir + "/vmax";
        p.vmax_max = dir + "/vmax_max";
        p.state = dir + "/state";
        display = dir;
        return p;
    }
    for (const auto& name : list_dir("/sys/class/timed_output")) {
        std::string enable = "/sys/class/timed_output/" + name + "/enable";
        if (!writable(enable)) continue;
        p.timed = true;
        p.timed_enable = enable;
        display = enable;
        return p;
    }
    if (access("/system/bin/cmd", X_OK) == 0) {
        p.use_cmd = true;
        display = "cmd";
        return p;
    }
    display.clear();
    return p;
}

static std::string discover_wifi() {
    for (const auto& name : list_dir("/sys/class/net")) {
        std::string dir = "/sys/class/net/" + name;
        bool wireless = exists(dir + "/wireless") || exists(dir + "/phy80211");
        if (!wireless) continue;
        std::string n = lower_copy(name);
        if (n == "lo" || starts_with(n, "p2p") || starts_with(n, "ap") ||
            starts_with(n, "dummy") || starts_with(n, "ifb") || starts_with(n, "sit") ||
            starts_with(n, "ip6") || starts_with(n, "rmnet")) {
            continue;
        }
        return name;
    }
    return std::string();
}

static std::string read_mountinfo_fstype(const std::string& fstype, bool want_freezer) {
    std::ifstream in("/proc/self/mountinfo");
    std::string line;
    std::string best;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string tok;
        while (ss >> tok) f.push_back(tok);
        size_t dash = 0;
        for (size_t i = 0; i < f.size(); ++i) {
            if (f[i] == "-") { dash = i; break; }
        }
        if (dash == 0 || dash + 1 >= f.size()) continue;
        if (f[dash + 1] != fstype) continue;
        if (want_freezer) {
            bool has_freezer = false;
            for (size_t i = dash + 3; i < f.size(); ++i) {
                if (contains(f[i], "freezer")) has_freezer = true;
            }
            if (!has_freezer && !contains(f[4], "freezer")) continue;
        }
        std::string mp = f[4];
        if (best.empty() || mp.size() < best.size()) best = mp;
    }
    return best;
}

static std::string cgroup_root() {
    std::string root = read_mountinfo_fstype("cgroup2", false);
    if (!root.empty()) return root;
    if (exists("/sys/fs/cgroup/cgroup.controllers")) return "/sys/fs/cgroup";
    return std::string();
}

static std::string cgroup_freeze_root() {
    std::string root = read_mountinfo_fstype("cgroup", true);
    if (!root.empty()) return root;
    if (exists("/dev/freezer/freezer.state")) return "/dev/freezer";
    if (exists("/sys/fs/cgroup/freezer/freezer.state")) return "/sys/fs/cgroup/freezer";
    return std::string();
}

static std::string detect_cgroup_version() {
    if (!cgroup_root().empty()) return "v2";
    if (!cgroup_freeze_root().empty()) return "v1";
    return "none";
}

static std::vector<StuneNode> discover_stune() {
    std::vector<StuneNode> out;
    std::vector<std::string> candidates;

    // Known fixed paths
    const char* fixed[] = {
        "/dev/stune/top-app",
        "/sys/fs/cgroup/stune/top-app",
        "/sys/fs/cgroup/schedtune/top-app",
    };
    for (const char* p : fixed) {
        candidates.push_back(p);
    }

    // Scan /proc/mounts for stune mountpoints
    std::ifstream in("/proc/mounts");
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string tok;
        while (ss >> tok) f.push_back(tok);
        if (f.size() < 3) continue;
        std::string fstype = f[2];
        std::string mp = f[1];
        if (fstype == "stune" || contains(mp, "/stune")) {
            std::string top_app = mp;
            if (top_app.back() != '/') top_app += '/';
            top_app += "top-app";
            candidates.push_back(top_app);
        }
    }

    // Deduplicate
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    for (const auto& base : candidates) {
        StuneNode node;
        node.path = base;
        node.boost_path = base + "/schedtune.boost";
        node.prefer_idle_path = base + "/schedtune.prefer_idle";

        if (!exists(node.boost_path) && !exists(node.prefer_idle_path)) continue;

        if (readable(node.boost_path)) {
            node.boost_value = trim(read_text(node.boost_path, 64));
            node.w_boost = writable(node.boost_path);
        }
        if (readable(node.prefer_idle_path)) {
            node.prefer_idle_value = trim(read_text(node.prefer_idle_path, 64));
            node.w_prefer_idle = writable(node.prefer_idle_path);
        }

        if (node.w_boost || node.w_prefer_idle) {
            out.push_back(node);
            LOGI("hw", "stune node: %s boost=%s prefer_idle=%s w_boost=%d w_prefer=%d",
                 node.path.c_str(), node.boost_value.c_str(), node.prefer_idle_value.c_str(),
                 node.w_boost ? 1 : 0, node.w_prefer_idle ? 1 : 0);
        }
    }
    return out;
}

// Refresh stune node values from filesystem right before journal/apply.
// Returns true if at least one node remains writable after refresh.
static bool refresh_stune_values(std::vector<StuneNode>& nodes) {
    bool any_writable = false;
    for (auto& node : nodes) {
        if (node.w_boost) {
            std::string val = trim(read_text(node.boost_path, 64));
            if (val.empty()) {
                LOGW("stune", "boost value unreadable/empty for %s, disabling boost write", node.boost_path.c_str());
                node.w_boost = false;
            } else {
                node.boost_value = val;
                any_writable = true;
            }
        }
        if (node.w_prefer_idle) {
            std::string val = trim(read_text(node.prefer_idle_path, 64));
            if (val.empty()) {
                LOGW("stune", "prefer_idle value unreadable/empty for %s, disabling prefer_idle write", node.prefer_idle_path.c_str());
                node.w_prefer_idle = false;
            } else {
                node.prefer_idle_value = val;
                any_writable = true;
            }
        }
    }
    return any_writable;
}

static double pressure_avg10(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!starts_with(line, "some ")) continue;
        size_t p = line.find("avg10=");
        if (p == std::string::npos) continue;
        const char* s = line.c_str() + p + 6;
        char* end = nullptr;
        double v = strtod(s, &end);
        if (end == s) return -1.0;
        return v;
    }
    return -1.0;
}

static long read_uid(pid_t pid);
static std::string read_comm(pid_t pid);
static std::string read_cmdline(pid_t pid);
static long long read_oom(pid_t pid);
static bool matches_list(const std::string& ident, const std::vector<std::string>& list);
static void load_list_file(const std::string& path, std::vector<std::string>& out);

static std::vector<std::string> top_app_sources() {
    std::vector<std::string> out;
    const char* p[] = {
        "/dev/stune/top-app/cgroup.procs",
        "/dev/cpuset/top-app/cgroup.procs",
        "/sys/fs/cgroup/top-app/cgroup.procs",
        "/sys/fs/cgroup/cpuset/top-app/cgroup.procs",
        "/dev/stune/foreground/cgroup.procs",
    };
    for (const char* x : p) {
        if (!readable(x)) continue;
        bool dup = false;
        for (const auto& e : out) {
            if (e == x) { dup = true; break; }
        }
        if (!dup) out.push_back(x);
    }
    return out;
}

static std::string top_app_procs_path() {
    std::vector<std::string> all = top_app_sources();
    return all.empty() ? std::string() : all.front();
}

static bool is_desktop_ident(const std::string& ident) {
    static const char* words[] = {
        "launcher", "lawnchair", "trebuchet", "quickstep", "fallbackhome",
        "miui.home", "oneplus.home", "keyguard", "systemui", "settings"
    };
    for (const char* w : words) {
        if (contains(ident, w)) return true;
    }
    return false;
}

static bool is_launcher_ident(const std::string& ident) {
    static const char* words[] = {
        "launcher", "lawnchair", "trebuchet", "quickstep", "fallbackhome",
        "miui.home", "oneplus.home", "keyguard"
    };
    for (const char* w : words) {
        if (contains(ident, w)) return true;
    }
    return false;
}

static bool is_foreground_protected(const std::string& ident) {
    // The companion overlay package is a transient helper and must never be
    // selected as the boosted foreground app.
    if (contains(ident, kOverlayPackage)) return true;
    static const char* words[] = {
        "system_server", "surfaceflinger", "zygote", "android.process.",
        "inputmethod", "swiftkey", "gboard", "keyboard", "provider"
    };
    for (const char* w : words) {
        if (contains(ident, w)) return true;
    }
    return false;
}

static bool is_ui_thread_comm(const std::string& comm) {
    if (comm == "RenderThread") return true;
    if (starts_with(comm, "hwuiTask")) return true;
    return false;
}

static bool is_input_dispatcher_comm(const std::string& comm) {
    return comm == "InputDispatcher";
}

static bool is_surfaceflinger_main_comm(const std::string& comm) {
    return comm == "surfaceflinger";
}

// Android gives every app process the package name as argv[0]. Helper
// processes that inherit an app uid (a stray "sh" child, for example) do not
// look like a package, so they must not be taken for the visible app.
static bool looks_like_app(const std::string& ident) {
    if (ident.empty()) return false;
    std::string first = ident;
    size_t sp = first.find(' ');
    if (sp != std::string::npos) first = first.substr(0, sp);
    if (first.find('/') != std::string::npos) return false;
    return first.find('.') != std::string::npos;
}

struct ForegroundInfo {
    pid_t pid = 0;
    long uid = -1;
    long long oom = 0;
    std::string comm;
    std::string cmd;
    std::string ident;
    std::string context = "unknown";
    std::string source;
};

struct FgCandidate {
    pid_t pid = 0;
    long uid = -1;
    long long oom = 0;
    std::string comm;
    std::string cmd;
    std::string ident;
    std::string source;
    bool desktop = false;
};

// Pure selector: the most foreground candidate has the smallest oom_score_adj.
static std::string base_package(const std::string& cmd) {
    size_t end = cmd.find_first_of(" :");
    return end == std::string::npos ? cmd : cmd.substr(0, end);
}

static bool is_subprocess_cmd(const std::string& cmd) {
    return cmd.find(':') != std::string::npos && cmd.find(':') < cmd.find(' ');
}

static ForegroundInfo select_foreground(const std::vector<FgCandidate>& cands) {
    ForegroundInfo fg;
    const FgCandidate* best_app = nullptr;
    const FgCandidate* best_desktop = nullptr;
    for (const auto& c : cands) {
        if (c.uid < 10000) continue;
        if (is_foreground_protected(c.ident)) continue;
        if (!looks_like_app(c.ident)) continue;
        // The schedtune "foreground" group is a fallback bucket: while the
        // real top-app is empty it also holds perceptible services (telecom,
        // smspush).  Require oom_score_adj <= 0 there, otherwise fail safe.
        if (contains(c.source, "/foreground/") && c.oom > 0) continue;
        const FgCandidate*& slot = c.desktop ? best_desktop : best_app;
        if (!slot || c.oom < slot->oom ||
            (c.oom == slot->oom && is_subprocess_cmd(slot->cmd) && !is_subprocess_cmd(c.cmd))) {
            slot = &c;
        }
    }
    // SystemUI can remain in foreground with oom=-800 while a real app is
    // resumed. A user app must win over any desktop candidate. However a
    // stale helper process (for example the Google app) can stay in top-app
    // with oom=0 while the real launcher is resumed; when a launcher candidate
    // is present in top-app with oom <= the app candidate, prefer the desktop
    // fail-safe (minimal boost) so the launcher/Binder are never frozen.
    const FgCandidate* best = best_app ? best_app : best_desktop;
    if (best_app && best_desktop && is_launcher_ident(best_desktop->ident) &&
        contains(best_desktop->source, "top-app") &&
        best_desktop->oom <= best_app->oom) {
        best = best_desktop;
    }
    if (!best) return fg;
    fg.pid = best->pid;
    fg.uid = best->uid;
    fg.oom = best->oom;
    fg.comm = best->comm;
    fg.cmd = best->cmd;
    fg.ident = best->ident;
    fg.source = best->source;
    fg.context = best->desktop ? "launcher" : "app";
    return fg;
}

// Whitelist protects processes from freeze/page-out and filters persistent
// services out of the fallback "foreground" bucket (GMS, telecom, etc.). It
// must not hide a real top-app foreground app (Spotify/Maps/music) from the
// boost context selector.
static bool foreground_candidate_allowed(const std::string& source,
                                         const std::string& ident,
                                         const std::vector<std::string>& whitelist,
                                         bool have_primary_candidate) {
    if (contains(source, "foreground")) {
        // Fallback "foreground" bucket also holds cached/foreground-service
        // apps (oom_score_adj 0). Use it only when top-app has no candidate,
        // and never let a whitelisted persistent service become the app.
        if (have_primary_candidate) return false;
        if (matches_list(ident, whitelist)) return false;
    }
    return true;
}

static ForegroundInfo detect_foreground() {
    std::vector<std::string> whitelist;
    load_list_file(g_paths.whitelist, whitelist);
    std::vector<FgCandidate> cands;
    std::vector<pid_t> seen;
    pid_t self = getpid();
    pid_t parent = getppid();
    for (const auto& src : top_app_sources()) {
        std::ifstream in(src);
        std::string line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty()) continue;
            int raw = atoi(line.c_str());
            if (raw <= 0) continue;
            pid_t pid = static_cast<pid_t>(raw);
            if (pid == self || pid == parent) continue;
            bool dup = false;
            for (pid_t x : seen) {
                if (x == pid) { dup = true; break; }
            }
            if (dup) continue;
            seen.push_back(pid);

            long uid = read_uid(pid);
            if (uid < 10000) continue;
            std::string comm = read_comm(pid);
            std::string cmd = read_cmdline(pid);
            std::string ident = lower_copy(cmd.empty() ? comm : cmd);
            if (ident.empty()) continue;
            if (is_foreground_protected(ident)) continue;
            if (!foreground_candidate_allowed(src, ident, whitelist, !cands.empty())) continue;

            FgCandidate c;
            c.pid = pid;
            c.uid = uid;
            c.oom = read_oom(pid);
            c.comm = comm;
            c.cmd = cmd;
            c.ident = ident;
            c.source = src;
            c.desktop = is_desktop_ident(ident);
            cands.push_back(c);
        }
    }
    return select_foreground(cands);
}

static std::string top_app_path() {
    std::string p = top_app_procs_path();
    return p.empty() ? std::string() : p;
}

static HardwareSummary discover_hardware() {
    HardwareSummary h;
    h.cpu = discover_cpu();
    h.gpu = discover_gpu();
    h.storage = discover_storage(false);
    h.backlight = discover_backlight();
    h.vib = discover_vibrator(h.vibrator);
    h.wifi = discover_wifi();
    h.cgroup = detect_cgroup_version();
    h.pressure_cpu = pressure_avg10("/proc/pressure/cpu");
    h.pressure_mem = pressure_avg10("/proc/pressure/memory");
    h.top_app = top_app_path();
    h.stune = discover_stune();
    return h;
}

static HardwareSummary g_hw;

// ---------------------------------------------------------------------------
// Process helpers
// ---------------------------------------------------------------------------

static std::vector<int> list_pids() {
    std::vector<int> pids;
    DIR* d = opendir("/proc");
    if (!d) return pids;
    struct dirent* de = nullptr;
    while ((de = readdir(d)) != nullptr) {
        const char* n = de->d_name;
        bool numeric = n[0] != '\0';
        for (const char* p = n; *p; ++p) {
            if (*p < '0' || *p > '9') { numeric = false; break; }
        }
        if (numeric) {
            int pid = atoi(n);
            if (pid > 0) pids.push_back(pid);
        }
    }
    closedir(d);
    return pids;
}

static long read_uid(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(in, line)) {
        if (starts_with(line, "Uid:")) {
            std::stringstream ss(line.substr(4));
            long uid = -1;
            ss >> uid;
            return uid;
        }
    }
    return -1;
}

static std::string read_comm(pid_t pid) {
    std::string s = trim(read_text("/proc/" + std::to_string(pid) + "/comm", 128));
    return s;
}

static std::string read_cmdline(pid_t pid) {
    std::string s = read_text("/proc/" + std::to_string(pid) + "/cmdline", 1024);
    for (char& c : s) {
        if (c == '\0') c = ' ';
    }
    return trim(s);
}

static long long read_oom(pid_t pid) {
    return read_int_or("/proc/" + std::to_string(pid) + "/oom_score_adj", 0);
}

static unsigned long long proc_starttime(pid_t pid) {
    std::string stat = read_text("/proc/" + std::to_string(pid) + "/stat", 2048);
    size_t rp = stat.rfind(')');
    if (rp == std::string::npos) return 0;
    std::stringstream ss(stat.substr(rp + 1));
    std::string tok;
    int idx = 2;
    while (ss >> tok) {
        ++idx;
        if (idx == 22) {
            return strtoull(tok.c_str(), nullptr, 10);
        }
    }
    return 0;
}

static unsigned long long proc_task_starttime(pid_t pid, pid_t tid) {
    std::string stat = read_text("/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/stat", 2048);
    size_t rp = stat.rfind(')');
    if (rp == std::string::npos) return 0;
    std::stringstream ss(stat.substr(rp + 1));
    std::string tok;
    int idx = 2;
    while (ss >> tok) {
        ++idx;
        if (idx == 22) {
            return strtoull(tok.c_str(), nullptr, 10);
        }
    }
    return 0;
}

static std::string read_boot_id() {
    return trim(read_text("/proc/sys/kernel/random/boot_id", 128));
}

// ---------------------------------------------------------------------------
// Sensor layer: evdev (preferred) or IIO sysfs fallback
// ---------------------------------------------------------------------------

struct RawSample {
    int64_t t = 0;
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

static double infer_unit_scale(double magnitude) {
    if (!(magnitude > 0.0) || !std::isfinite(magnitude)) return 0.0;
    static const double divisors[] = {1.0, 9.80665, 1000.0, 4096.0, 10000.0, 9806.65, 980665.0};
    double best_div = 1.0;
    double best_err = 1e9;
    for (double d : divisors) {
        double err = std::fabs(magnitude / d - 1.0);
        if (err < best_err) {
            best_err = err;
            best_div = d;
        }
    }
    // Only accept a plausible rest vector (0.5 g .. 2.0 g).
    double rest = magnitude / best_div;
    if (rest < 0.5 || rest > 2.0) return 0.0;
    return 1.0 / best_div;
}

class Sensor {
  public:
    Sensor() = default;
    ~Sensor() { close(); }
    Sensor(const Sensor&) = delete;
    Sensor& operator=(const Sensor&) = delete;

    bool open(const std::string& backend) {
        close();
        bool want_evdev = backend == "auto" || backend == "evdev";
        bool want_iio = backend == "auto" || backend == "iio";
        bool want_mtk = backend == "auto" || backend == "mtk";
        if (want_evdev && open_evdev()) return true;
        if (want_iio && open_iio()) return true;
        if (want_mtk && open_mtk()) return true;
        backend_ = "none";
        return false;
    }

    void close() {
        accel_fd_.reset();
        prox_fd_.reset();
        mtk_prox_fd_.reset();
        backend_ = "none";
        calibrated_ = false;
        calib_failed_ = false;
        calib_raw_.clear();
        pending_.clear();
        scale_ = 1.0;
        iio_dir_.clear();
        prox_iio_.clear();
        prox_near_ = false;
        prox_valid_ = false;
        prox_mtk_ok_ = false;
        // prox_hw_seen_ is intentionally kept across close(): once proximity
        // hardware has existed, missing data must stay fail-safe (blocked)
        // rather than silently counting as "not covered".
        mtk_read_failures_ = 0;
        mtk_logged_sample_ = false;
        log_calib_warned_ = false;
        raw_x_ = raw_y_ = raw_z_ = 0;
        accel_dirty_ = false;
        iio_scale_ = 1.0;
        calib_note_ = "not calibrated";
        for (int axis = 0; axis < 3; ++axis) {
            abs_info_[axis] = {};
            abs_valid_[axis] = false;
        }
    }

    void reopen_later() { close(); }

    const std::string& backend() const { return backend_; }
    bool polled() const { return backend_ == "iio" || backend_ == "mtk"; }
    bool calibrated() const { return calibrated_; }
    bool calib_failed() const { return calib_failed_; }
    double scale() const { return scale_; }
    int accel_fd() const { return accel_fd_.get(); }
    int prox_fd() const { return prox_fd_.get(); }
    bool has_prox_fd() const { return prox_fd_.valid(); }
    // Fail-safe: if proximity hardware exists but no valid reading has
    // arrived yet (or the device was lost), treat it as covered/blocked.
    bool prox_near() const {
        if (prox_valid_) return prox_near_;
        return prox_hw_seen_;
    }
    bool prox_known() const { return prox_valid_; }
    bool prox_present() const { return prox_hw_seen_; }
    bool proactive_prox() const { return !prox_iio_.empty() || prox_mtk_ok_; }
    bool uses_epoll() const { return backend_ == "evdev"; }

    // Reads all queued input events; scaled samples are appended to pending_.
    bool read_events() {
        if (!accel_fd_.valid()) return false;
        bool ok = true;
        struct input_event ev {};
        for (;;) {
            ssize_t n = read(accel_fd_.get(), &ev, sizeof(ev));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                LOGW("sensor", "evdev read failed: %s", strerror(errno));
                ok = false;
                break;
            }
            if (n == 0) break;
            if (n != static_cast<ssize_t>(sizeof(ev))) continue;
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X) { raw_x_ = ev.value; accel_dirty_ = true; }
                else if (ev.code == ABS_Y) { raw_y_ = ev.value; accel_dirty_ = true; }
                else if (ev.code == ABS_Z) { raw_z_ = ev.value; accel_dirty_ = true; }
                else if (ev.code == ABS_DISTANCE) {
                    prox_near_ = ev.value == 0;
                    prox_valid_ = true;
                }
            } else if (ev.type == EV_SW) {
                if (ev.code == SW_FRONT_PROXIMITY) {
                    prox_near_ = ev.value != 0;
                    prox_valid_ = true;
                }
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                if (accel_dirty_) {
                    ingest(raw_x_, raw_y_, raw_z_);
                    accel_dirty_ = false;
                }
            }
        }
        return ok;
    }

    bool read_prox_events() {
        if (!prox_fd_.valid()) return false;
        struct input_event ev {};
        for (;;) {
            ssize_t n = read(prox_fd_.get(), &ev, sizeof(ev));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                LOGW("sensor", "proximity read failed: %s", strerror(errno));
                return false;
            }
            if (n == 0) return false;
            if (n != static_cast<ssize_t>(sizeof(ev))) continue;
            if (ev.type == EV_ABS && ev.code == ABS_DISTANCE) {
                prox_near_ = ev.value == 0;
                prox_valid_ = true;
            } else if (ev.type == EV_SW && ev.code == SW_FRONT_PROXIMITY) {
                prox_near_ = ev.value != 0;
                prox_valid_ = true;
            }
        }
        return true;
    }

    // One-shot refresh used by the CLI direct path, which does not run the
    // epoll/poll main loop.
    bool refresh_proximity() {
        if (prox_fd_.valid()) return read_prox_events();
        if (!prox_iio_.empty()) {
            long long v = 0;
            if (read_int(prox_iio_, v)) {
                prox_near_ = v == 0;
                prox_valid_ = true;
                return true;
            }
            return false;
        }
        if (prox_mtk_ok_ && mtk_prox_fd_.valid()) {
            poll_mtk_prox();
            return prox_valid_;
        }
        return true;
    }

    void poll() {
        if (backend_ == "iio") poll_iio();
        else if (backend_ == "mtk") poll_mtk();
    }

    bool pop_sample(RawSample& out) {
        if (pending_.empty()) return false;
        out = pending_.front();
        pending_.pop_front();
        return true;
    }

    std::string calibration_note() const { return calib_note_; }

  private:
    static bool has_bit(const uint8_t* bits, int bit) {
        return (bits[bit / 8] & (1U << (bit % 8))) != 0;
    }

    void poll_iio() {
        if (iio_dir_.empty()) return;
        double x = 0, y = 0, z = 0;
        if (!read_iio_axis("x", x) || !read_iio_axis("y", y) || !read_iio_axis("z", z)) {
            return;
        }
        ingest(x, y, z);
        if (!prox_iio_.empty()) {
            long long v = 0;
            if (read_int(prox_iio_, v)) {
                prox_near_ = v == 0;
                prox_valid_ = true;
            }
        }
    }

    void poll_mtk() {
        if (!accel_fd_.valid()) return;
        unsigned char buf[64];
        std::memset(buf, 0, sizeof(buf));
        errno = 0;
        long rc = ioctl(accel_fd_.get(), MTK_GSENSOR_READ, buf);
        if (rc < 0) {
            if (errno == EINTR || errno == EAGAIN) return;
            mtk_read_failures_++;
            if (mtk_read_failures_ == 1) {
                LOGW("sensor", "MTK sensordata read failed: %s", strerror(errno));
            }
            if (mtk_read_failures_ > 25) {
                LOGW("sensor", "MTK sensor unresponsive; reopening");
                close();
            }
            return;
        }
        mtk_read_failures_ = 0;
        buf[sizeof(buf) - 1] = '\0';
        std::string text(reinterpret_cast<char*>(buf));
        // The MTK driver prefixes the ASCII triplet with a 4-byte status
        // ("ffff" when no new sample); skip it when present.
        const char* p = text.c_str();
        if (text.size() >= 4 && text.compare(0, 4, "ffff") == 0) p += 4;
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        unsigned int x = 0, y = 0, z = 0;
        if (std::sscanf(p, "%x %x %x", &x, &y, &z) != 3) {
            if (!mtk_logged_sample_) {
                std::string hex;
                char b[4];
                for (size_t i = 0; i < text.size() && i < 32; ++i) {
                    std::snprintf(b, sizeof(b), "%02x", static_cast<unsigned char>(text[i]));
                    hex += b;
                }
                LOGD("sensor", "MTK unparsed sample text='%s' hex=%s", text.c_str(), hex.c_str());
                mtk_logged_sample_ = true;
            }
            return;
        }
        if (!mtk_logged_sample_) {
            LOGI("sensor", "MTK sample text='%s' parsed=%u,%u,%u", text.c_str(), x, y, z);
            mtk_logged_sample_ = true;
        }
        double dx = static_cast<int16_t>(static_cast<uint16_t>(x));
        double dy = static_cast<int16_t>(static_cast<uint16_t>(y));
        double dz = static_cast<int16_t>(static_cast<uint16_t>(z));
        ingest(dx, dy, dz);
        poll_mtk_prox();
    }

    void poll_mtk_prox() {
        if (!prox_mtk_ok_ || !mtk_prox_fd_.valid()) return;
        int v[4] = {0};
        long rc = ioctl(mtk_prox_fd_.get(), MTK_ALS_READ, v);
        if (rc >= 0) {
            prox_near_ = v[0] == 0;
            prox_valid_ = true;
        }
    }

    void open_mtk_prox() {
        const char* paths[] = {"/dev/als_ps", "/dev/als", "/dev/psensor"};
        for (const char* path : paths) {
            int fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            long init_rc = ioctl(fd, MTK_ALS_INIT, 0);
            int v[4] = {0};
            long rc = ioctl(fd, MTK_ALS_READ, v);
            if (rc >= 0) {
                mtk_prox_fd_.reset(fd);
                prox_mtk_ok_ = true;
                prox_hw_seen_ = true;
                prox_near_ = v[0] == 0;
                prox_valid_ = true;
                LOGI("sensor", "MTK proximity %s (init rc=%ld near=%d)", path, init_rc,
                     prox_near_ ? 1 : 0);
                return;
            }
            ::close(fd);
        }
    }

    void init_prox_from_fd(int fd, bool has_abs_distance, bool has_sw_prox) {
        if (has_abs_distance) {
            struct input_absinfo ai {};
            if (ioctl(fd, EVIOCGABS(ABS_DISTANCE), &ai) == 0) {
                prox_near_ = ai.value == 0;
                prox_valid_ = true;
                return;
            }
        }
        if (has_sw_prox) {
            unsigned long sw = 0;
            if (ioctl(fd, EVIOCGSW(sizeof(sw)), &sw) >= 0) {
                prox_near_ = (sw & (1UL << SW_FRONT_PROXIMITY)) != 0;
                prox_valid_ = true;
            }
        }
    }

    bool open_mtk() {
        int fd = ::open("/dev/gsensor", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        accel_fd_.reset(fd);
        backend_ = "mtk";
        calibrated_ = false;
        calib_failed_ = false;
        calib_raw_.clear();
        mtk_read_failures_ = 0;
        mtk_logged_sample_ = false;
        open_mtk_prox();
        LOGI("sensor", "MTK sensorhub accelerometer /dev/gsensor");
        return true;
    }

    bool open_evdev() {
        for (const auto& name : list_dir("/dev/input")) {
            if (!starts_with(name, "event")) continue;
            std::string path = "/dev/input/" + name;
            int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            uint8_t evbits[(EV_MAX + 7) / 8] = {0};
            if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
                ::close(fd);
                continue;
            }
            bool is_accel = false;
            bool is_prox = false;
            bool prox_abs = false;
            bool prox_sw = false;
            if (has_bit(evbits, EV_ABS)) {
                uint8_t absbits[(ABS_MAX + 7) / 8] = {0};
                if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
                    if (has_bit(absbits, ABS_X) && has_bit(absbits, ABS_Y) &&
                        has_bit(absbits, ABS_Z)) {
                        is_accel = true;
                        for (int axis = 0; axis < 3; ++axis) {
                            struct input_absinfo ai {};
                            int code = axis == 0 ? ABS_X : (axis == 1 ? ABS_Y : ABS_Z);
                            if (ioctl(fd, EVIOCGABS(code), &ai) == 0) {
                                abs_info_[axis] = ai;
                                abs_valid_[axis] = true;
                            }
                        }
                    }
                    if (has_bit(absbits, ABS_DISTANCE)) {
                        is_prox = true;
                        prox_abs = true;
                    }
                }
            }
            if (has_bit(evbits, EV_SW)) {
                uint8_t swbits[(SW_MAX + 7) / 8] = {0};
                if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(swbits)), swbits) >= 0 &&
                    has_bit(swbits, SW_FRONT_PROXIMITY)) {
                    is_prox = true;
                    prox_sw = true;
                }
            }
            char namebuf[256] = {0};
            ioctl(fd, EVIOCGNAME(sizeof(namebuf) - 1), namebuf);
            if (is_accel && !accel_fd_.valid()) {
                accel_fd_.reset(fd);
                backend_ = "evdev";
                accel_name_ = namebuf;
                if (is_prox) {
                    prox_hw_seen_ = true;
                    init_prox_from_fd(fd, prox_abs, prox_sw);
                }
                LOGI("sensor", "evdev accelerometer %s (%s) resolution %.6f/%.6f/%.6f",
                     path.c_str(), accel_name_.c_str(),
                     abs_valid_[0] ? static_cast<double>(abs_info_[0].resolution) : 0.0,
                     abs_valid_[1] ? static_cast<double>(abs_info_[1].resolution) : 0.0,
                     abs_valid_[2] ? static_cast<double>(abs_info_[2].resolution) : 0.0);
                continue;
            }
            if (is_prox && !prox_fd_.valid() && !(is_accel && accel_fd_.get() == fd)) {
                prox_fd_.reset(fd);
                prox_hw_seen_ = true;
                init_prox_from_fd(fd, prox_abs, prox_sw);
                LOGI("sensor", "evdev proximity %s (%s)", path.c_str(), namebuf);
                continue;
            }
            ::close(fd);
        }
        if (!accel_fd_.valid()) return false;
        if (!prox_fd_.valid()) open_iio_proximity();
        backend_ = "evdev";
        calib_raw_.clear();
        calibrated_ = false;
        calib_failed_ = false;
        return true;
    }

    void open_iio_proximity() {
        for (const auto& dev : list_dir("/sys/bus/iio/devices")) {
            if (!starts_with(dev, "iio:device")) continue;
            std::string dir = "/sys/bus/iio/devices/" + dev;
            std::string p = dir + "/in_proximity_raw";
            if (readable(p)) {
                prox_iio_ = p;
                prox_hw_seen_ = true;
                long long v = 0;
                if (read_int(p, v)) {
                    prox_near_ = v == 0;
                    prox_valid_ = true;
                }
                LOGI("sensor", "IIO proximity %s", p.c_str());
                return;
            }
        }
    }

    bool open_iio() {
        for (const auto& dev : list_dir("/sys/bus/iio/devices")) {
            if (!starts_with(dev, "iio:device")) continue;
            std::string dir = "/sys/bus/iio/devices/" + dev;
            if (!readable(dir + "/in_accel_x_raw") || !readable(dir + "/in_accel_y_raw") ||
                !readable(dir + "/in_accel_z_raw")) {
                continue;
            }
            iio_dir_ = dir;
            iio_scale_ = 1.0;
            std::string scale_path = dir + "/in_accel_scale";
            std::string scale_text = trim(read_text(scale_path, 64));
            if (!scale_text.empty()) {
                char* end = nullptr;
                errno = 0;
                double d = strtod(scale_text.c_str(), &end);
                if (errno == 0 && end != scale_text.c_str() && *end == '\0' && d > 0.0) {
                    iio_scale_ = d;
                }
            }
            backend_ = "iio";
            calibrated_ = false;
            calib_failed_ = false;
            calib_raw_.clear();
            LOGI("sensor", "IIO accelerometer %s scale=%.8f", dir.c_str(), iio_scale_);
            open_iio_proximity();
            return true;
        }
        return false;
    }

    bool read_iio_axis(const char* axis, double& value) {
        long long raw = 0;
        if (!read_int(iio_dir_ + "/in_accel_" + axis + "_raw", raw)) return false;
        value = static_cast<double>(raw) * iio_scale_;
        return true;
    }

    void calibrate(double mag) {
        calib_raw_.push_back(mag);
        if (calib_raw_.size() < 40) return;
        std::vector<double> sorted(calib_raw_.begin(), calib_raw_.end());
        std::sort(sorted.begin(), sorted.end());
        double p20 = sorted[sorted.size() / 5];
        double scale = infer_unit_scale(p20);
        if (scale <= 0.0 && abs_valid_[0] && abs_info_[0].resolution > 0) {
            double res = static_cast<double>(abs_info_[0].resolution);
            if (std::fabs(p20 * res - 1.0) < 0.5) scale = res;
        }
        if (scale <= 0.0 && p20 > 0.01) {
            // Vendor drivers often report arbitrary ADC units.  Calibrating
            // against the rest vector is exactly what the threshold needs.
            scale = 1.0 / p20;
        }
        if (scale <= 0.0) {
            if (calib_raw_.size() >= 400) {
                calib_failed_ = true;
                if (!log_calib_warned_) {
                    LOGW("sensor", "calibration failed: rest vector %.3f is implausible", p20);
                    log_calib_warned_ = true;
                }
            }
            return;
        }
        scale_ = scale;
        calibrated_ = true;
        calib_note_ = "rest=" + format_double(p20, 3) + " scale=" + format_double(scale, 6);
        LOGI("sensor", "calibrated: %s (EVIOCGABS resolution used=%s)",
             calib_note_.c_str(), abs_valid_[0] ? "recorded" : "absent");
    }

    void ingest(double x, double y, double z) {
        if (!calibrated_ && !calib_failed_) {
            calibrate(std::sqrt(x * x + y * y + z * z));
            return;
        }
        if (!calibrated_) return;
        RawSample s;
        s.t = now_ms();
        s.x = x * scale_;
        s.y = y * scale_;
        s.z = z * scale_;
        pending_.push_back(s);
        if (pending_.size() > 512) pending_.pop_front();
    }

    UniqueFd accel_fd_;
    UniqueFd prox_fd_;
    UniqueFd mtk_prox_fd_;
    std::string backend_ = "none";
    std::string accel_name_;
    std::string iio_dir_;
    std::string prox_iio_;
    double iio_scale_ = 1.0;
    bool calibrated_ = false;
    bool calib_failed_ = false;
    bool log_calib_warned_ = false;
    double scale_ = 1.0;
    std::string calib_note_ = "not calibrated";
    std::deque<double> calib_raw_;
    std::deque<RawSample> pending_;
    int raw_x_ = 0, raw_y_ = 0, raw_z_ = 0;
    bool accel_dirty_ = false;
    bool prox_near_ = false;
    bool prox_valid_ = false;
    bool prox_hw_seen_ = false;
    bool prox_mtk_ok_ = false;
    int mtk_read_failures_ = 0;
    bool mtk_logged_sample_ = false;
    struct input_absinfo abs_info_[3] {};
    bool abs_valid_[3] = {false, false, false};
};

// ---------------------------------------------------------------------------
// Anti-walking shake detector
// ---------------------------------------------------------------------------

struct DetSample {
    int64_t t;
    double g;
    double lin;
    double lx;
    double ly;
    double lz;
};

struct DetPeak {
    int64_t t;
    double g;
    int axis;
    int sign;
};

class ShakeDetector {
  public:
    explicit ShakeDetector(const Config& cfg) : cfg_(cfg) {}

    enum class Result { None, Trigger, Reject };

    Result feed(int64_t t, double x, double y, double z, std::string& why) {
        double g = std::sqrt(x * x + y * y + z * z);
        if (!grav_init_) {
            grav_x_ = x;
            grav_y_ = y;
            grav_z_ = z;
            grav_init_ = true;
            grav_t_ = t;
        } else {
            int64_t dt = t - grav_t_;
            if (dt < 1) dt = 1;
            if (dt > 500) dt = 500;
            grav_t_ = t;
            double alpha = std::exp(-2.0 * M_PI * 0.5 * static_cast<double>(dt) / 1000.0);
            grav_x_ = grav_x_ * alpha + x * (1.0 - alpha);
            grav_y_ = grav_y_ * alpha + y * (1.0 - alpha);
            grav_z_ = grav_z_ * alpha + z * (1.0 - alpha);
        }
        double lx = x - grav_x_;
        double ly = y - grav_y_;
        double lz = z - grav_z_;
        double lin = std::sqrt(lx * lx + ly * ly + lz * lz);

        int window = cfg_.detector_profile == "strict" ? cfg_.strict_window_ms : cfg_.window_ms;
        hist_.push_back({t, g, lin, lx, ly, lz});
        while (!hist_.empty() && hist_.front().t < t - window - 300) hist_.pop_front();

        if (cfg_.detector_profile == "strict") return feed_strict(t, g, lx, ly, lz, why);
        return feed_standard(t, g, lin, why);
    }

    Result tick(int64_t t, std::string& why) {
        if (cfg_.detector_profile == "strict") return tick_strict(t, why);
        Result window_result = advance_standard_window(t, why);
        if (window_result != Result::None) return window_result;
        return process_standard_pending(t, last_lin_, why);
    }

    void reset() {
        hist_.clear();
        peaks_.clear();
        pending_ = false;
        pending_for_single_peak_ = false;
        single_peak_settle_started_ = false;
        pending_t_ = 0;
        quiet_since_ = 0;
        last_over_ = false;
        armed_ = true;
        last_g_ = 0.0;
        last_lin_ = 0.0;
        last_peak_g_ = 0.0;
        last_peak_gap_ms_ = 0;
        last_peak_count_ = 0;
        reject_peak_lins_.clear();
        reject_peak_count_ = 0;
        last_reject_g_ = 0.0;
        grav_init_ = false;
        grav_x_ = grav_y_ = grav_z_ = 0.0;
        grav_t_ = 0;
    }

    // Trigger path (status/trace) relies on last_peak_count_ after peaks_ is cleared.
    int peak_count() const { return peaks_.empty() ? last_peak_count_ : static_cast<int>(peaks_.size()); }
    int reject_peak_count() const { return reject_peak_count_; }
    double reject_peak_g() const { return last_reject_g_; }
    double last_peak_g() const { return last_peak_g_; }
    int64_t last_peak_gap_ms() const { return last_peak_gap_ms_; }
    std::string reject_peak_lins_str() const {
        std::string out;
        for (size_t i = 0; i < reject_peak_lins_.size(); ++i) {
            if (i) out += ",";
            out += std::to_string(reject_peak_lins_[i]);
        }
        return out;
    }

  private:
    void snapshot_rejected_peaks() {
        reject_peak_lins_.clear();
        reject_peak_count_ = static_cast<int>(peaks_.size());
        reject_peak_lins_.reserve(peaks_.size());
        last_reject_g_ = 0.0;
        for (const auto& p : peaks_) {
            reject_peak_lins_.push_back(p.g);
            if (p.g > last_reject_g_) last_reject_g_ = p.g;
        }
    }

    void clear_pending_state() {
        pending_ = false;
        pending_for_single_peak_ = false;
        single_peak_settle_started_ = false;
        peaks_.clear();
        quiet_since_ = 0;
    }

    void enter_single_peak_pending(int64_t now, const DetPeak& p) {
        pending_ = true;
        pending_for_single_peak_ = true;
        single_peak_settle_started_ = false;
        // Measure timeout from arming, not from the old peak timestamp: with
        // production timing the peak expires at window_ms == pending_timeout_ms.
        pending_t_ = now;
        quiet_since_ = 0;
        last_peak_g_ = p.g;
        last_peak_gap_ms_ = 0;
        last_peak_count_ = 1;
    }

    // Expire peaks from the standard window.  A strong single peak that is
    // about to expire becomes a single-peak pending gesture instead of a
    // one_peak reject, so the rule works even when arm_delay > window_ms.
    Result advance_standard_window(int64_t t, std::string& why) {
        while (!pending_ && !peaks_.empty() && peaks_.front().t < t - cfg_.window_ms) {
            if (peaks_.size() == 1) {
                const DetPeak p = peaks_.front();
                if (cfg_.enable_single_peak && p.g >= cfg_.strong_single_peak_g) {
                    enter_single_peak_pending(t, p);
                    return Result::None;
                }
                snapshot_rejected_peaks();
                peaks_.pop_front();
                why = "one_peak";
                return Result::Reject;
            }
            peaks_.pop_front();
        }
        if (!pending_ && peaks_.size() == 1) {
            const DetPeak& p = peaks_.front();
            int arm_delay = cfg_.peak_sep_max_ms + cfg_.settle_ms;
            if (cfg_.enable_single_peak && p.g >= cfg_.strong_single_peak_g &&
                t - p.t >= arm_delay) {
                enter_single_peak_pending(t, p);
            }
        }
        return Result::None;
    }

    Result process_standard_pending(int64_t t, double lin, std::string& why) {
        if (!pending_) return Result::None;
        if (lin < cfg_.settle_g) {
            if (pending_for_single_peak_) {
                if (!single_peak_settle_started_) {
                    single_peak_settle_started_ = true;
                    quiet_since_ = t;
                }
            } else if (quiet_since_ == 0) {
                quiet_since_ = t;
            }
            if (t - quiet_since_ >= cfg_.settle_ms) {
                clear_pending_state();
                why = "ok";
                return Result::Trigger;
            }
        } else {
            if (pending_for_single_peak_ && single_peak_settle_started_) {
                snapshot_rejected_peaks();
                clear_pending_state();
                why = "settle";
                return Result::Reject;
            }
            quiet_since_ = 0;
        }
        if (t - pending_t_ > cfg_.pending_timeout_ms) {
            snapshot_rejected_peaks();
            clear_pending_state();
            why = "settle";
            return Result::Reject;
        }
        return Result::None;
    }

    Result tick_strict(int64_t t, std::string& why) {
        if (!pending_) return Result::None;
        int settle_ms = cfg_.strict_settle_ms;
        double settle_g = cfg_.strict_settle_g;
        int pending_timeout = cfg_.strict_settle_ms + 400;
        if (last_g_ < settle_g) {
            if (quiet_since_ == 0) quiet_since_ = t;
            if (t - quiet_since_ >= settle_ms) {
                clear_pending_state();
                why = "ok";
                return Result::Trigger;
            }
        } else {
            quiet_since_ = 0;
        }
        if (t - pending_t_ > pending_timeout) {
            snapshot_rejected_peaks();
            clear_pending_state();
            why = "settle";
            return Result::Reject;
        }
        return Result::None;
    }

    // standard profile: two amplitude peaks (any axis/sign) with hysteresis.
    Result feed_standard(int64_t t, double g, double lin, std::string& why) {
        bool over = lin >= cfg_.shake_threshold_g;
        if (over && !last_over_ && armed_) {
            if (peaks_.empty() || t - peaks_.back().t >= cfg_.peak_sep_min_ms) {
                peaks_.push_back({t, lin, 0, 0});
            } else {
                // A second hit inside the minimum gap is the same stroke:
                // move the peak forward instead of dropping it, otherwise a
                // fast 20 Hz shake never produces two usable peaks.
                DetPeak& back = peaks_.back();
                back.t = t;
                back.g = lin;
            }
            armed_ = false;
            if (pending_) {
                // If pending was armed by the single strong peak rule and a
                // second peak arrives, validate the two-peak pattern.
                if (pending_for_single_peak_ && static_cast<int>(peaks_.size()) >= 2) {
                    const DetPeak& p2 = peaks_[peaks_.size() - 1];
                    const DetPeak& p1 = peaks_[peaks_.size() - 2];
                    int64_t dt = p2.t - p1.t;
                    if (dt >= cfg_.peak_sep_min_ms && dt <= cfg_.peak_sep_max_ms) {
                        pending_for_single_peak_ = false;
                        single_peak_settle_started_ = false;
                        quiet_since_ = 0;
                        pending_t_ = p2.t;
                        last_peak_g_ = p2.g;
                        last_peak_gap_ms_ = dt;
                        last_peak_count_ = static_cast<int>(peaks_.size());
                    } else {
                        snapshot_rejected_peaks();
                        clear_pending_state();
                        why = "gap";
                        return Result::Reject;
                    }
                } else {
                    pending_t_ = t;
                }
            }
        }
        // Rearm on the linear (gravity-free) magnitude: while the phone is in
        // a hand the raw |a| rarely drops below 1.5 g, but the linear part does.
        if (lin < cfg_.settle_g) armed_ = true;
        last_over_ = over;
        last_g_ = g;
        last_lin_ = lin;

        Result window_result = advance_standard_window(t, why);
        if (window_result != Result::None) return window_result;
        Result pending_result = process_standard_pending(t, lin, why);
        if (pending_result != Result::None) return pending_result;
        if (pending_) return Result::None;

        if (static_cast<int>(peaks_.size()) >= cfg_.min_peaks) {
            const DetPeak& p2 = peaks_[peaks_.size() - 1];
            const DetPeak& p1 = peaks_[peaks_.size() - 2];
            int64_t dt = p2.t - p1.t;
            if (dt >= cfg_.peak_sep_min_ms && dt <= cfg_.peak_sep_max_ms) {
                pending_ = true;
                pending_for_single_peak_ = false;
                single_peak_settle_started_ = false;
                pending_t_ = p2.t;
                quiet_since_ = 0;
                last_peak_g_ = p2.g;
                last_peak_gap_ms_ = dt;
                last_peak_count_ = static_cast<int>(peaks_.size());
            } else if (dt < cfg_.peak_sep_min_ms) {
                snapshot_rejected_peaks();
                peaks_.pop_back();
                why = "gap";
                return Result::Reject;
            } else {
                snapshot_rejected_peaks();
                peaks_.pop_front();
                why = "gap";
                return Result::Reject;
            }
        }
        return Result::None;
    }

    // strict profile: legacy anti-walking detector (opposite signs + sharp front).
    Result feed_strict(int64_t t, double g, double lx, double ly, double lz, std::string& why) {
        double prev_axis = 0.0;
        bool have_prev40 = false;
        for (auto it = hist_.rbegin(); it != hist_.rend(); ++it) {
            if (it->t <= t - 40) {
                prev_axis = (std::fabs(it->lx) >= std::fabs(it->ly)) ? it->lx : it->ly;
                have_prev40 = true;
                break;
            }
        }

        if (pending_) {
            if (t - pending_t_ >= cfg_.strict_settle_ms) {
                if (g < cfg_.strict_settle_g) {
                    pending_ = false;
                    peaks_.clear();
                    why = "ok";
                    last_g_ = g;
                    last_over_ = g >= cfg_.strict_threshold_g;
                    return Result::Trigger;
                }
                if (t - pending_t_ > cfg_.strict_settle_ms + 400) {
                    snapshot_rejected_peaks();
                    clear_pending_state();
                    why = "settle";
                    last_g_ = g;
                    last_over_ = g >= cfg_.strict_threshold_g;
                    return Result::Reject;
                }
            }
        }

        double ax = std::fabs(lx), ay = std::fabs(ly), az = std::fabs(lz);
        bool horizontal = std::max(ax, ay) > az * 0.9;
        int axis = ax >= ay ? 0 : 1;
        int sign = (axis == 0 ? lx : ly) >= 0.0 ? 1 : -1;
        bool over = g >= cfg_.strict_threshold_g;
        double axis_now = axis == 0 ? lx : ly;
        double sharp_rise = have_prev40 ? std::fabs(axis_now - prev_axis) : 0.0;

        if (over && !last_over_ && horizontal && sharp_rise >= cfg_.strict_sharp_rise_g) {
            if (peaks_.empty() || t - peaks_.back().t >= 80) {
                peaks_.push_back({t, g, axis, sign});
                while (!peaks_.empty() && peaks_.front().t < t - cfg_.strict_window_ms)
                    peaks_.pop_front();
            }
        }

        last_over_ = over;
        last_g_ = g;

        if (static_cast<int>(peaks_.size()) >= cfg_.min_peaks && !pending_) {
            const DetPeak& p2 = peaks_[peaks_.size() - 1];
            const DetPeak& p1 = peaks_[peaks_.size() - 2];
            int64_t dt = p2.t - p1.t;
            if (p1.axis == p2.axis && p1.sign != p2.sign &&
                dt >= cfg_.strict_peak_sep_min_ms && dt <= cfg_.strict_peak_sep_max_ms) {
                pending_ = true;
                pending_t_ = p2.t;
                quiet_since_ = 0;
                last_peak_g_ = p2.g;
                last_peak_gap_ms_ = dt;
                last_peak_count_ = static_cast<int>(peaks_.size());
            } else if (p1.axis != p2.axis && dt >= cfg_.strict_peak_sep_min_ms &&
                       dt <= cfg_.strict_peak_sep_max_ms) {
                why = "axis";
            }
        }

        if (pending_ && t - pending_t_ >= cfg_.strict_settle_ms) {
            if (g < cfg_.strict_settle_g) {
                pending_ = false;
                peaks_.clear();
                why = "ok";
                return Result::Trigger;
            }
        }
        if (!peaks_.empty() && static_cast<int>(peaks_.size()) >= cfg_.min_peaks) {
            why = "antiwalk";
        }
        return Result::None;
    }

    Config cfg_;
    std::deque<DetSample> hist_;
    std::deque<DetPeak> peaks_;
    bool pending_ = false;
    bool pending_for_single_peak_ = false;
    bool single_peak_settle_started_ = false;
    int64_t pending_t_ = 0;
    int64_t quiet_since_ = 0;
    bool last_over_ = false;
    bool armed_ = true;
    double last_g_ = 0.0;
    double last_lin_ = 0.0;
    double last_peak_g_ = 0.0;
    int64_t last_peak_gap_ms_ = 0;
    int last_peak_count_ = 0;
    std::vector<double> reject_peak_lins_;
    int reject_peak_count_ = 0;
    double last_reject_g_ = 0.0;
    bool grav_init_ = false;
    double grav_x_ = 0.0;
    double grav_y_ = 0.0;
    double grav_z_ = 0.0;
    int64_t grav_t_ = 0;
};

// ---------------------------------------------------------------------------
// Global runtime state
// ---------------------------------------------------------------------------

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_boost_active{false};
static std::atomic<bool> g_journal_dirty{false};
// Shared display guard for the boost worker. Fail-safe defaults are false
// until the main loop (or CLI direct path) reads real screen/proximity state.
static std::atomic<bool> g_screen_on{false};
static std::atomic<bool> g_proximity_clear{false};
static std::atomic<int64_t> g_last_boost_ms{0};
static std::atomic<int64_t> g_boost_started_ms{0};
static std::atomic<int> g_frozen_now{0};
static std::atomic<uint64_t> g_stat_samples{0};
static std::atomic<uint64_t> g_stat_triggers{0};
static std::atomic<uint64_t> g_stat_shake_ok{0};
static std::atomic<uint64_t> g_stat_shake_rej{0};
static std::atomic<uint64_t> g_rej_cooldown{0};
static std::atomic<uint64_t> g_rej_screen{0};
static std::atomic<uint64_t> g_rej_proximity{0};
static std::atomic<uint64_t> g_rej_calib{0};
static std::atomic<uint64_t> g_rej_antiwalk{0};
static std::atomic<uint64_t> g_rej_other{0};
static std::mutex g_status_mu;
static std::string g_last_reason = "none";
static std::string g_last_plan = "none";
static std::string g_last_context = "unknown";
static std::string g_last_result = "idle";

// ---------------------------------------------------------------------------
// Boost trace
// ---------------------------------------------------------------------------

struct VibrateResult {
    bool attempted = false;
    bool ok = false;
    bool fallback = false;
    int ms = 0;
    std::string method = "none";
    std::string path;
    std::string detail;
};

struct DetectorSnapshot {
    double g = 0.0;
    long long gap_ms = 0;
    int peaks = 0;
};

struct MemSnapshot {
    long long total_kb = 0, free_kb = 0, available_kb = 0, buffers_kb = 0;
    long long cached_kb = 0, sreclaimable_kb = 0, swap_total_kb = 0, swap_free_kb = 0;
    long long dirty_kb = 0;
    long long procs_total = 0, procs_zombie = 0, procs_user = 0;
    double load1 = 0.0;
};

struct CpuSnap {
    std::string policy;
    bool big = false;
    long long cur_khz = 0, min_khz = 0, max_khz = 0;
    std::string governor;
};

struct AppSnap {
    pid_t pid = 0;
    long uid = -1;
    int oom = 0;
    long long rss_kb = 0, rss_total_kb = 0, pss_kb = 0;
    unsigned long long cpu_ticks = 0;
    int last_cpu = -1;
    int threads = 0;
    int proc_count = 0;
    std::string cpus_allowed;
    std::string comm;
};

struct Snapshot {
    int64_t t = 0;
    MemSnapshot mem;
    std::vector<CpuSnap> cpu;
    AppSnap app;
};

struct BoostTrace {
    uint64_t id = 0;
    int64_t started_ms = 0;
    std::string trigger = "shake";
    std::string profile = "standard";
    double peak_g = 0.0;
    long long gap_ms = 0;
    int peaks = 0;
    bool cooldown_ok = true;
    bool screen_on = true;
    bool proximity_ok = true;
    bool calibrated = true;
    bool whitelisted = false;
    std::string context = "unknown";
    ForegroundInfo fg;
    std::string plan = "none";
    double psi_cpu = -1.0;
    double psi_mem = -1.0;
    VibrateResult vib;
    bool cpu_ok = false, gpu_ok = false, ra_ok = false, freeze_ok = false;
    bool dns_ok = false, wifi_ok = false, network_ok = false, restore_ok = false;
    bool renice_ok = false;
    bool thread_affinity_ok = false;
    bool ioprio_applied = false;
    std::string ioprio_note = "not modified: class NONE rollback not reliable on kernel 4.14";
    // Trim stats (Step 1.2)
    int trim_attempted = 0;
    int trim_ok = 0;
    int trim_failed = 0;
    bool compact_supported = false;
    bool trim_phase_ok = false;
    // Stune stats (Step 1.3)
    bool stune_supported = false;
    bool stune_applied = false;
    bool stune_restored = false;
    bool stune_phase_ok = false;
    std::string stune_before_boost;
    std::string stune_before_prefer;
    std::string stune_applied_boost;
    std::string stune_applied_prefer;
    // Shield stats (Step 1.4)
    bool shield_supported = false;
    bool shield_restored = false;
    bool shield_phase_ok = false;
    int shield_groups = 0;
    int shield_controls = 0;
    int shield_failed = 0;
    // IRQ stats (Step 1.5)
    bool irq_supported = false;
    bool irq_applied = false;
    bool irq_restored = false;
    bool irq_phase_ok = false;
    int irq_count = 0;
    std::string irq_names;
    // Overlay trigger stats (Step 2.4)
    bool overlay_triggered = false;
    bool overlay_phase_ok = false;
    Snapshot before;
    Snapshot peak;
    Snapshot after;
    bool have_snapshot = false;
    bool have_peak = false;
    int frozen_count = 0, reniced_count = 0, killed_count = 0;
    std::string result = "unknown";
    std::string detail;
    int64_t duration_ms = 0;
};

static BoostTrace g_trace;
static bool g_trace_open = false;
static uint64_t g_trace_seq = 0;
static RotatingLog* g_tracelog = nullptr;

static const char* trace_bool(bool v) { return v ? "true" : "false"; }

static void trace_start(const std::string& trigger, const std::string& profile,
                        const DetectorSnapshot& det) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    g_trace = BoostTrace{};
    g_trace.id = ++g_trace_seq;
    g_trace.started_ms = now_ms();
    g_trace.trigger = trigger;
    g_trace.profile = profile;
    g_trace.peak_g = det.g;
    g_trace.gap_ms = det.gap_ms;
    g_trace.peaks = det.peaks;
    g_trace_open = true;
}

static void trace_set_filters(bool cooldown_ok, bool screen_on, bool proximity_ok,
                              bool calibrated, bool whitelisted) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    g_trace.cooldown_ok = cooldown_ok;
    g_trace.screen_on = screen_on;
    g_trace.proximity_ok = proximity_ok;
    g_trace.calibrated = calibrated;
    g_trace.whitelisted = whitelisted;
}

static void trace_set_foreground(const ForegroundInfo& fg, const std::string& plan,
                                 double psi_cpu, double psi_mem) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    g_trace.fg = fg;
    g_trace.context = fg.context;
    g_trace.plan = plan;
    g_trace.psi_cpu = psi_cpu;
    g_trace.psi_mem = psi_mem;
}

static void trace_phase(const std::string& name, bool ok) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    if (name == "cpu") g_trace.cpu_ok = ok;
    else if (name == "gpu") g_trace.gpu_ok = ok;
    else if (name == "readahead") g_trace.ra_ok = ok;
    else if (name == "freeze") g_trace.freeze_ok = ok;
    else if (name == "dns") g_trace.dns_ok = ok;
    else if (name == "wifi") g_trace.wifi_ok = ok;
    else if (name == "network") g_trace.network_ok = ok;
    else if (name == "restore") g_trace.restore_ok = ok;
    else if (name == "renice") g_trace.renice_ok = ok;
    else if (name == "thread_affinity") g_trace.thread_affinity_ok = ok;
    else if (name == "trim") g_trace.trim_phase_ok = ok;
    else if (name == "stune") g_trace.stune_phase_ok = ok;
    else if (name == "shield") g_trace.shield_phase_ok = ok;
    else if (name == "irq") g_trace.irq_phase_ok = ok;
    else if (name == "overlay") g_trace.overlay_phase_ok = ok;
}

static void trace_vibration(const VibrateResult& vr) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    g_trace.vib = vr;
}

static void parse_proc_stat(const std::string& st, unsigned long long& ticks, int* last_cpu) {
    ticks = 0;
    size_t rp = st.rfind(')');
    if (rp == std::string::npos || rp + 2 >= st.size()) return;
    std::istringstream ss(st.substr(rp + 2));
    std::string tok;
    int idx = 3;
    unsigned long long ut = 0, stt = 0;
    while (ss >> tok) {
        if (idx == 14) ut = strtoull(tok.c_str(), nullptr, 10);
        else if (idx == 15) stt = strtoull(tok.c_str(), nullptr, 10);
        else if (idx == 39) {
            if (last_cpu) *last_cpu = atoi(tok.c_str());
            break;
        }
        idx++;
    }
    ticks = ut + stt;
}

static void read_app_tasks(pid_t pid, AppSnap& a) {
    std::string dir = "/proc/" + std::to_string(pid) + "/task";
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    int threads = 0;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        const char* n = e->d_name;
        if (n[0] < '0' || n[0] > '9') continue;
        threads++;
        if (pid_t(atoi(n)) == pid) {
            unsigned long long t = 0;
            int cpu = -1;
            parse_proc_stat(read_text(dir + "/" + n + "/stat", 1024), t, &cpu);
            if (cpu >= 0) a.last_cpu = cpu;
        }
    }
    closedir(d);
    // /proc/<pid>/stat reports process-wide CPU time on this kernel; keep it
    // (thread sums disagree with it when the main thread has exited).
    if (threads > 0) a.threads = threads;
}

static void read_app_snapshot(pid_t pid, AppSnap& a) {
    a.pid = pid;
    if (pid <= 0) return;
    a.uid = read_uid(pid);
    a.comm = read_comm(pid);
    a.oom = static_cast<int>(read_oom(pid));
    std::string base = "/proc/" + std::to_string(pid);
    {
        std::istringstream ss(read_text(base + "/statm", 128));
        long long size = 0, resident = 0;
        ss >> size >> resident;
        if (resident > 0) a.rss_kb = resident * 4;  // pages * 4096 / 1024
    }
    {
        std::string roll = read_text(base + "/smaps_rollup", 8192);
        size_t at = roll.find("Pss:");
        if (at != std::string::npos) a.pss_kb = strtoll(roll.c_str() + at + 4, nullptr, 10);
    }
    parse_proc_stat(read_text(base + "/stat", 1024), a.cpu_ticks, &a.last_cpu);
    a.cpus_allowed = trim(read_text(base + "/cpuset.cpus.effective", 128));
    if (a.cpus_allowed.empty()) {
        std::ifstream in(base + "/status");
        std::string line;
        while (std::getline(in, line)) {
            if (starts_with(line, "Cpus_allowed_list:")) {
                a.cpus_allowed = trim(line.substr(18));
                break;
            }
        }
    }
    read_app_tasks(pid, a);
}

static Snapshot take_snapshot(const ForegroundInfo& fg) {
    Snapshot s;
    s.t = now_ms();
    {
        std::ifstream in("/proc/meminfo");
        std::string line;
        while (std::getline(in, line)) {
            auto kb = [&](const char* key, long long& out) {
                size_t n = std::string(key).size();
                if (line.size() > n && line.compare(0, n, key) == 0)
                    out = strtoll(line.c_str() + n, nullptr, 10);
            };
            kb("MemTotal:", s.mem.total_kb);
            kb("MemFree:", s.mem.free_kb);
            kb("MemAvailable:", s.mem.available_kb);
            kb("Buffers:", s.mem.buffers_kb);
            kb("Cached:", s.mem.cached_kb);
            kb("SReclaimable:", s.mem.sreclaimable_kb);
            kb("SwapTotal:", s.mem.swap_total_kb);
            kb("SwapFree:", s.mem.swap_free_kb);
            kb("Dirty:", s.mem.dirty_kb);
        }
    }
    {
        std::ifstream in("/proc/loadavg");
        in >> s.mem.load1;
    }
    read_app_snapshot(fg.pid, s.app);
    for (pid_t pid : list_pids()) {
        s.mem.procs_total++;
        std::string st = read_text("/proc/" + std::to_string(pid) + "/stat", 512);
        size_t rp = st.rfind(')');
        if (rp != std::string::npos && rp + 2 < st.size() && st[rp + 2] == 'Z')
            s.mem.procs_zombie++;
        if (read_uid(pid) >= 10000) s.mem.procs_user++;
        if (!fg.cmd.empty()) {
            std::string pkg = base_package(fg.cmd);
            std::string cmd = read_cmdline(pid);
            if (!pkg.empty() && base_package(cmd) == pkg) {
                std::istringstream ss(read_text("/proc/" + std::to_string(pid) + "/statm", 128));
                long long size = 0, resident = 0;
                ss >> size >> resident;
                if (resident > 0) s.app.rss_total_kb += resident * 4;
                s.app.proc_count++;
            }
        }
    }
    if (s.app.proc_count == 0 && fg.pid > 0) {
        s.app.proc_count = 1;
        s.app.rss_total_kb = s.app.rss_kb;
    }
    for (const auto& p : g_hw.cpu.policies) {
        CpuSnap c;
        size_t slash = p.dir.rfind('/');
        c.policy = slash == std::string::npos ? p.dir : p.dir.substr(slash + 1);
        c.big = p.big;
        c.cur_khz = read_int_or(p.dir + "/scaling_cur_freq", 0);
        c.min_khz = read_int_or(p.dir + "/scaling_min_freq", 0);
        c.max_khz = read_int_or(p.dir + "/scaling_max_freq", 0);
        c.governor = trim(read_text(p.dir + "/scaling_governor", 64));
        s.cpu.push_back(c);
    }
    return s;
}

static std::string snapshot_json(const Snapshot& s) {
    std::ostringstream os;
    os << "{\"ts\":" << s.t << ",\"mem\":{\"total_kb\":" << s.mem.total_kb
       << ",\"free_kb\":" << s.mem.free_kb << ",\"available_kb\":" << s.mem.available_kb
       << ",\"buffers_kb\":" << s.mem.buffers_kb << ",\"cached_kb\":" << s.mem.cached_kb
       << ",\"sreclaimable_kb\":" << s.mem.sreclaimable_kb
       << ",\"swap_free_kb\":" << s.mem.swap_free_kb << ",\"dirty_kb\":" << s.mem.dirty_kb
       << "},\"procs\":{\"total\":" << s.mem.procs_total
       << ",\"zombie\":" << s.mem.procs_zombie << ",\"user\":" << s.mem.procs_user
       << "},\"load1\":" << format_double(s.mem.load1, 2) << ",\"cpu\":[";
    for (size_t i = 0; i < s.cpu.size(); ++i) {
        if (i) os << ",";
        os << "{\"policy\":\"" << json_escape(s.cpu[i].policy) << "\",\"big\":"
           << trace_bool(s.cpu[i].big) << ",\"cur_khz\":" << s.cpu[i].cur_khz
           << ",\"min_khz\":" << s.cpu[i].min_khz << ",\"max_khz\":" << s.cpu[i].max_khz
           << ",\"governor\":\"" << json_escape(s.cpu[i].governor) << "\"}";
    }
    os << "],\"app\":{\"pid\":" << s.app.pid << ",\"uid\":" << s.app.uid
       << ",\"oom\":" << s.app.oom << ",\"rss_kb\":" << s.app.rss_kb
       << ",\"rss_total_kb\":" << s.app.rss_total_kb << ",\"pss_kb\":" << s.app.pss_kb
       << ",\"cpu_ticks\":" << s.app.cpu_ticks << ",\"threads\":" << s.app.threads
       << ",\"procs\":" << s.app.proc_count
       << ",\"last_cpu\":" << s.app.last_cpu << ",\"cpus_allowed\":\""
       << json_escape(s.app.cpus_allowed) << "\",\"comm\":\"" << json_escape(s.app.comm)
       << "\"}}";
    return os.str();
}

static std::string delta_json(const Snapshot& a, const Snapshot& b) {
    std::ostringstream os;
    os << "{\"rss_kb\":" << (b.app.rss_kb - a.app.rss_kb)
       << ",\"rss_total_kb\":" << (b.app.rss_total_kb - a.app.rss_total_kb)
       << ",\"pss_kb\":" << (b.app.pss_kb - a.app.pss_kb)
       << ",\"cpu_ticks\":" << static_cast<long long>(b.app.cpu_ticks - a.app.cpu_ticks)
       << ",\"available_kb\":" << (b.mem.available_kb - a.mem.available_kb)
       << ",\"cached_kb\":" << (b.mem.cached_kb - a.mem.cached_kb)
       << ",\"free_kb\":" << (b.mem.free_kb - a.mem.free_kb)
       << ",\"procs_total\":" << (b.mem.procs_total - a.mem.procs_total)
       << ",\"procs_user\":" << (b.mem.procs_user - a.mem.procs_user) << "}";
    return os.str();
}

static std::string cpu_line(const Snapshot& s) {
    std::ostringstream os;
    for (size_t i = 0; i < s.cpu.size(); ++i) {
        const CpuSnap& c = s.cpu[i];
        if (i) os << " | ";
        os << c.policy << (c.big ? "(big)" : "(little)") << " "
           << (c.cur_khz / 1000) << "/" << (c.max_khz / 1000) << "MHz "
           << c.governor;
    }
    return os.str();
}

static void trace_set_snapshots(const Snapshot& before, const Snapshot& after) {
    BoostTrace t;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        if (!g_trace_open) return;
        g_trace.before = before;
        g_trace.after = after;
        g_trace.have_snapshot = true;
        t = g_trace;
    }
    DECISION("MEM",
             "app=%s pid=%d app_procs=%d rss=%lld->%lldKB pss=%lld->%lldKB "
             "cpu_tick=%llu->%llu core=%d cpus=%s | free=%lld->%lldKB "
             "avail=%lld->%lldKB cache=%lld->%lldKB sys_procs=%lld->%lld | "
             "frozen=%d reniced=%d killed=%d",
             t.fg.cmd.empty() ? t.fg.comm.c_str() : t.fg.cmd.c_str(), t.fg.pid,
             before.app.proc_count, (long long)before.app.rss_total_kb,
             (long long)after.app.rss_total_kb, (long long)before.app.pss_kb,
             (long long)after.app.pss_kb, before.app.cpu_ticks, after.app.cpu_ticks,
             after.app.last_cpu, after.app.cpus_allowed.empty() ? "?" : after.app.cpus_allowed.c_str(),
             (long long)before.mem.free_kb, (long long)after.mem.free_kb,
             (long long)before.mem.available_kb, (long long)after.mem.available_kb,
             (long long)before.mem.cached_kb, (long long)after.mem.cached_kb,
             (long long)before.mem.procs_total, (long long)after.mem.procs_total,
             t.frozen_count, t.reniced_count, t.killed_count);
    if (!t.have_peak) {
        DECISION("CPU", "plan=%s before=[%s] after=[%s]", t.plan.c_str(),
                 cpu_line(before).c_str(), cpu_line(after).c_str());
    } else {
        DECISION("CPU", "plan=%s before=[%s] peak=[%s] after=[%s]", t.plan.c_str(),
                 cpu_line(before).c_str(), cpu_line(t.peak).c_str(), cpu_line(after).c_str());
    }
}

static void trace_set_peak(const Snapshot& peak) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    g_trace.peak = peak;
    g_trace.have_peak = true;
}

static void trace_set_actions(int frozen, int reniced, int killed) {
    std::lock_guard<std::mutex> lk(g_status_mu);
    if (!g_trace_open) return;
    g_trace.frozen_count = frozen;
    g_trace.reniced_count = reniced;
    g_trace.killed_count = killed;
}


static std::string trace_json(const BoostTrace& t) {
    std::ostringstream os;
    os << "{\"id\":" << t.id << ",\"trigger\":\"" << json_escape(t.trigger)
       << "\",\"result\":\"" << json_escape(t.result) << "\",\"detail\":\""
       << json_escape(t.detail) << "\",\"profile\":\"" << json_escape(t.profile)
       << "\",\"detector\":{\"g\":" << format_double(t.peak_g, 2)
       << ",\"gap_ms\":" << t.gap_ms << ",\"peaks\":" << t.peaks
       << "},\"filters\":{\"cooldown_ok\":" << trace_bool(t.cooldown_ok)
       << ",\"screen_on\":" << trace_bool(t.screen_on)
       << ",\"proximity_ok\":" << trace_bool(t.proximity_ok)
       << ",\"calibrated\":" << trace_bool(t.calibrated)
       << ",\"whitelisted\":" << trace_bool(t.whitelisted)
       << "},\"context\":\"" << json_escape(t.context) << "\",\"foreground\":{\"pid\":"
       << t.fg.pid << ",\"uid\":" << t.fg.uid << ",\"oom\":" << t.fg.oom
       << ",\"comm\":\"" << json_escape(t.fg.comm) << "\",\"cmd\":\""
       << json_escape(t.fg.cmd) << "\",\"source\":\"" << json_escape(t.fg.source)
       << "\"},\"plan\":\"" << json_escape(t.plan) << "\",\"psi\":{\"cpu\":"
       << format_double(t.psi_cpu, 2) << ",\"mem\":" << format_double(t.psi_mem, 2)
       << "},\"vibration\":{\"attempted\":" << trace_bool(t.vib.attempted)
       << ",\"ok\":" << trace_bool(t.vib.ok) << ",\"ms\":" << t.vib.ms
       << ",\"method\":\"" << json_escape(t.vib.method) << "\",\"path\":\""
       << json_escape(t.vib.path) << "\",\"fallback\":" << trace_bool(t.vib.fallback)
       << ",\"detail\":\"" << json_escape(t.vib.detail) << "\"},\"phases\":{\"cpu\":"
       << trace_bool(t.cpu_ok) << ",\"gpu\":" << trace_bool(t.gpu_ok)
       << ",\"readahead\":" << trace_bool(t.ra_ok) << ",\"freeze\":"
       << trace_bool(t.freeze_ok) << ",\"dns\":" << trace_bool(t.dns_ok)
       << ",\"wifi\":" << trace_bool(t.wifi_ok) << ",\"network\":"
       << trace_bool(t.network_ok) << ",\"restore\":" << trace_bool(t.restore_ok)
       << "},\"renice\":" << trace_bool(t.renice_ok)
        << ",\"thread_affinity\":" << trace_bool(t.thread_affinity_ok)
       << ",\"ioprio\":{\"applied\":" << trace_bool(t.ioprio_applied)
       << ",\"note\":\"" << json_escape(t.ioprio_note) << "\"}"
        << ",\"trim\":{\"attempted\":" << t.trim_attempted << ",\"ok\":" << t.trim_ok << ",\"failed\":" << t.trim_failed << ",\"compact_supported\":" << trace_bool(t.compact_supported) << "}"
        << ",\"stune\":{\"supported\":" << trace_bool(t.stune_supported) << ",\"applied\":" << trace_bool(t.stune_applied) << ",\"restored\":" << trace_bool(t.stune_restored) << ",\"before\":{\"boost\":\"" << json_escape(t.stune_before_boost) << "\",\"prefer_idle\":\"" << json_escape(t.stune_before_prefer) << "\"}" << ",\"target\":{\"boost\":\"" << json_escape(t.stune_applied_boost) << "\",\"prefer_idle\":\"" << json_escape(t.stune_applied_prefer) << "\"}}"
        << ",\"shield\":{\"supported\":" << trace_bool(t.shield_supported) << ",\"restored\":" << trace_bool(t.shield_restored) << ",\"groups\":" << t.shield_groups << ",\"controls\":" << t.shield_controls << ",\"failed\":" << t.shield_failed << "}"
        << ",\"irq\":{\"supported\":" << trace_bool(t.irq_supported) << ",\"applied\":" << trace_bool(t.irq_applied) << ",\"restored\":" << trace_bool(t.irq_restored) << ",\"count\":" << t.irq_count << ",\"names\":\"" << json_escape(t.irq_names) << "\"}"
       << ",\"overlay\":{\"triggered\":" << trace_bool(t.overlay_triggered) << ",\"ok\":" << trace_bool(t.overlay_phase_ok) << "}"
       << ",\"actions\":{\"frozen\":" << t.frozen_count
       << ",\"reniced\":" << t.reniced_count
       << ",\"killed\":" << t.killed_count << "},\"duration_ms\":" << t.duration_ms;
    if (t.have_snapshot) {
        os << ",\"before\":" << snapshot_json(t.before)
           << ",\"peak\":" << (t.have_peak ? snapshot_json(t.peak) : std::string("null"))
           << ",\"after\":" << snapshot_json(t.after)
           << ",\"delta\":" << delta_json(t.before, t.after);
    }
    os << "}";
    return os.str();
}

static bool trace_is_open() {
    std::lock_guard<std::mutex> lk(g_status_mu);
    return g_trace_open;
}

static void trace_finish(const std::string& result, const std::string& detail) {
    BoostTrace t;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        if (!g_trace_open) return;
        g_trace.result = result;
        g_trace.detail = detail;
        g_trace.duration_ms = now_ms() - g_trace.started_ms;
        t = g_trace;
        g_trace_open = false;
    }
    if (g_tracelog) g_tracelog->log('I', "trace", "%s", trace_json(t).c_str());
    if (t.result != "rejected") {
        DECISION("BOOST", "id=%llu result=%s plan=%s vib=%s duration_ms=%lld detail=%s",
                 static_cast<unsigned long long>(t.id), t.result.c_str(), t.plan.c_str(),
                 t.vib.ok ? "ok" : (t.vib.attempted ? "failed" : "none"),
                 static_cast<long long>(t.duration_ms), t.detail.c_str());
    }
}

static int64_t g_started_ms = 0;
static std::string g_sensor_backend = "none";

// ---------------------------------------------------------------------------
// Freezer, journal and boost operations
// ---------------------------------------------------------------------------

struct FrozenEntry {
    pid_t pid = 0;
    unsigned long long start = 0;
    std::string mech;
    std::string cg;
};

static bool verify_read(const std::string& path, const std::string& want) {
    return trim(read_text(path, 128)) == want;
}

static bool write_sys_checked(const std::string& path, const std::string& want,
                              std::vector<std::string>* errors = nullptr) {
    std::string current = trim(read_text(path, 256));
    if (current == want) return true;
    if (!write_sys(path, want)) {
        if (errors) errors->push_back(path + " <- " + want + ": " + strerror(errno));
        return false;
    }
    if (!verify_read(path, want)) {
        if (errors) errors->push_back(path + " readback mismatch (want " + want + ")");
        return false;
    }
    return true;
}

// Freezer transitions are asynchronous on cgroup v1 (FREEZING is an
// intermediate state) and may need a short settle on cgroup v2 as well.
// Never treat a timeout as "not applied": the caller keeps the journal entry
// until a readback confirms the thaw.
static bool write_freeze_state_wait(const std::string& path, const std::string& want,
                                    int timeout_ms, std::vector<std::string>* errors = nullptr) {
    std::string current = trim(read_text(path, 256));
    if (current == want) return true;
    if (!(current == "FREEZING" && want == "FROZEN")) {
        errno = 0;
        if (!write_sys(path, want)) {
            int err = errno;
            if (errors) errors->push_back(path + " <- " + want + ": " + strerror(err));
            return false;
        }
    }
    int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 500);
    for (;;) {
        std::string got = trim(read_text(path, 256));
        if (got == want) return true;
        if (now_ms() >= deadline) {
            if (errors) {
                errors->push_back(path + " readback mismatch (want " + want + ", got " +
                                  (got.empty() ? std::string("<empty>") : got) + ")");
            }
            return false;
        }
        usleep(20000);
    }
}

static bool pid_cgroup_freeze_path(pid_t pid, std::string& path, std::string& mech) {
    std::string v2root = cgroup_root();
    std::string v1root = cgroup_freeze_root();
    std::ifstream in("/proc/" + std::to_string(pid) + "/cgroup");
    std::string line;
    while (std::getline(in, line)) {
        if (starts_with(line, "0::") && !v2root.empty()) {
            std::string rel = line.substr(3);
            if (rel.empty() || rel == "/") continue;
            if (contains(rel, "top-app") || contains(rel, "/system") ||
                contains(rel, "system-background") || contains(rel, "foreground")) {
                continue;
            }
            bool looks_like_app = contains(rel, "/uid_") || contains(rel, "/apps/") ||
                                  contains(rel, "pid_");
            if (!looks_like_app) continue;
            std::string cg = v2root;
            if (cg.back() != '/' && rel[0] != '/') cg += '/';
            cg += rel;
            std::string procs = trim(read_text(cg + "/cgroup.procs", 8192));
            // cgroup.freeze affects every member. On this Android shared groups
            // also contain helper sh/logcat processes, so only a strict per-PID
            // group is eligible.
            if (procs != std::to_string(pid)) continue;
            std::string freeze = cg + "/cgroup.freeze";
            if (writable(freeze)) {
                path = freeze;
                mech = "cgroup2";
                return true;
            }
        }
        size_t c1 = line.find(":freezer:");
        if (c1 != std::string::npos && !v1root.empty()) {
            std::string rel = line.substr(c1 + 9);
            if (rel.empty()) continue;
            std::string cg = v1root;
            if (cg.back() != '/' && rel[0] != '/') cg += '/';
            cg += rel;
            // v1 freezer groups are often shared; only touch a group that
            // contains exactly this PID.
            std::string procs = trim(read_text(cg + "/cgroup.procs", 512));
            if (procs != std::to_string(pid)) continue;
            std::string freeze = cg + "/freezer.state";
            if (writable(freeze)) {
                path = freeze;
                mech = "cgroup1";
                return true;
            }
        }
    }
    return false;
}

static bool apply_freeze_entry(const FrozenEntry& e, std::string& error) {
    const std::string want = e.mech == "cgroup1" ? "FROZEN" : "1";
    std::vector<std::string> errors;
    if (write_freeze_state_wait(e.cg, want, 1000, &errors)) return true;
    error = errors.empty() ? std::string("unknown freezer write error") : errors.front();
    return false;
}

static bool thaw_entry(const FrozenEntry& e, std::vector<std::string>* errors) {
    // A journal entry describes a group that we previously froze. It must be
    // thawed even if the original PID died, moved, or was reused.
    if (e.mech == "cgroup2") {
        if (!exists(e.cg)) return true;
        return write_freeze_state_wait(e.cg, "0", 1000, errors);
    }
    if (e.mech == "cgroup1") {
        if (!exists(e.cg)) return true;
        return write_freeze_state_wait(e.cg, "THAWED", 1000, errors);
    }
    return true;
}

struct TargetProc {
    pid_t pid = 0;
    long uid = 0;
    long long oom = 0;
    unsigned long long start = 0;
    std::string comm;
    std::string cmdline;
};

static void load_list_file(const std::string& path, std::vector<std::string>& out) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        if (s.size() > 256) continue;
        out.push_back(s);
    }
}

static bool protected_process(const std::string& cmd, const std::string& comm) {
    static const char* names[] = {
        "system_server", "surfaceflinger", "zygote", "zygote64", "audioserver",
        "mediaserver", "netd", "vold", "installd", "logd", "servicemanager",
        "hwservicemanager", "android.hardware.", "android.process.",
        "com.android.providers.", "com.android.externalstorage",
        "com.android.cellbroadcastreceiver", "com.android.permissioncontroller",
        "com.android.systemui", "com.android.settings", "com.android.shell",
        "com.android.bluetooth", "com.google.android.webview", "inputmethod",
        "swiftkey", "gboard", "keyboard"
    };
    std::string c = lower_copy(cmd);
    std::string n = lower_copy(comm);
    // Never freeze, renice or re-affinitize the companion overlay package.
    if (contains(c, kOverlayPackage) || contains(n, kOverlayPackage)) return true;
    for (const char* p : names) {
        if (contains(c, p) || contains(n, p)) return true;
    }
    static const char* desktop[] = {
        "launcher", "lawnchair", "trebuchet", "quickstep", "fallbackhome",
        "miui.home", "oneplus.home", "keyguard", "systemui"
    };
    for (const char* p : desktop) {
        if (contains(c, p) || contains(n, p)) return true;
    }
    return false;
}

static bool matches_list(const std::string& ident, const std::vector<std::string>& list) {
    for (const auto& pat : list) {
        if (glob_match(pat, ident)) return true;
        if (pat.find('*') == std::string::npos && contains(ident, pat)) return true;
    }
    return false;
}

static bool is_user_target(const TargetProc& t, const std::vector<std::string>& whitelist) {
    if (t.uid < 10000) return false;
    if (t.pid == getpid()) return false;
    if (t.cmdline.empty()) return false;
    if (protected_process(t.cmdline, t.comm)) return false;
    if (matches_list(t.cmdline, whitelist) || matches_list(t.comm, whitelist)) return false;
    return true;
}

// Returns the process identifier suitable for `am send-trim-memory` / `am compact`.
// Takes the first token from cmdline (split by space), validates it's a safe
// package/process name: non-empty, no leading '/', no control chars, length <= 255.
static std::string trim_process_identifier(const TargetProc& t) {
    if (t.cmdline.empty()) return std::string();
    std::string first = t.cmdline;
    size_t sp = first.find(' ');
    if (sp != std::string::npos) first = first.substr(0, sp);
    if (first.empty() || first[0] == '/' || first[0] == '-') return std::string();
    if (first.size() > 255) return std::string();
    for (char c : first) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return std::string();
    }
    return first;
}

// Capability probe for `am` / `cmd activity` commands.
struct AmCapabilities {
    bool have_am = false;
    bool have_send_trim_memory = false;
    bool have_compact = false;
    bool probe_done = false;
    std::string am_path;       // e.g. "/system/bin/am"
    std::string cmd_path;      // e.g. "/system/bin/cmd"
};

static AmCapabilities probe_am_capabilities() {
    AmCapabilities caps;
    // Find am binary
    const char* am_candidates[] = {"/system/bin/am", "/system/bin/cmd"};
    for (const char* p : am_candidates) {
        if (access(p, X_OK) == 0) {
            std::string path(p);
            if (path.size() >= 3 && path.substr(path.size() - 3) == "/am") caps.am_path = p;
            else if (path.size() >= 4 && path.substr(path.size() - 4) == "/cmd") caps.cmd_path = p;
        }
    }
    if (caps.am_path.empty() && caps.cmd_path.empty()) {
        caps.probe_done = true;
        return caps;
    }
    // Use a higher output limit for help probe
    int rc = -1;
    std::string out;
    if (!caps.am_path.empty()) {
        out = exec_capture({caps.am_path, "help"}, 2000, &rc, 65536);
    } else {
        out = exec_capture({caps.cmd_path, "activity", "help"}, 2000, &rc, 65536);
    }
    if (out.empty()) {
        caps.probe_done = true;
        return caps;
    }
    caps.have_am = true;
    std::string lower = lower_copy(out);
    if (lower.find("send-trim-memory") != std::string::npos) {
        caps.have_send_trim_memory = true;
    }
    if (lower.find("compact") != std::string::npos) {
        caps.have_compact = true;
    }
    caps.probe_done = true;
    return caps;
}

static AmCapabilities& get_am_capabilities() {
    static AmCapabilities caps = probe_am_capabilities();
    return caps;
}

enum class PrioScope { Foreground = 0, Background = 1, All = 2 };

struct ProcPriorityEntry {
    pid_t pid = 0;
    unsigned long long start = 0;
    unsigned long long affinity = 0;
    int nice = 0;
    int ioprio = -1;
    bool have_ioprio = false;
    PrioScope scope = PrioScope::Foreground;
    int retries = 0;
    bool affinity_only = false;  // For thread-level affinity: only change affinity, not nice
};

static int ioprio_get_process(pid_t pid) {
    return static_cast<int>(syscall(SYS_ioprio_get, IOPRIO_WHO_PROCESS, pid, 0));
}

static int ioprio_set_process(pid_t pid, int value) {
    return static_cast<int>(syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid, value));
}

static int ioprio_class(int value) {
    return value < 0 ? IOPRIO_CLASS_NONE : (value >> IOPRIO_CLASS_SHIFT);
}

static bool snapshot_proc_priority(pid_t pid, PrioScope scope, ProcPriorityEntry& entry) {
    if (pid <= 0) return false;
    unsigned long long start = proc_starttime(pid);
    if (start == 0) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(pid, sizeof(set), &set) != 0) return false;
    unsigned long long mask = 0;
    for (int cpu = 0; cpu < 64; ++cpu) {
        if (CPU_ISSET(cpu, &set)) mask |= (1ULL << cpu);
    }
    errno = 0;
    int old_nice = getpriority(PRIO_PROCESS, pid);
    if (old_nice == -1 && errno != 0) return false;
    entry.pid = pid;
    entry.start = start;
    entry.affinity = mask;
    entry.nice = old_nice;
    entry.ioprio = ioprio_get_process(pid);
    // Keep the raw value for legacy journal compatibility; apply no longer
    // changes I/O priority (class NONE cannot be restored reliably).
    entry.have_ioprio = entry.ioprio >= 0 && ioprio_class(entry.ioprio) != IOPRIO_CLASS_NONE;
    entry.scope = scope;
    return true;
}

static bool set_affinity_mask(pid_t pid, unsigned long long mask) {
    if (mask == 0) return true;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu = 0; cpu < 64; ++cpu) {
        if (mask & (1ULL << cpu)) CPU_SET(cpu, &set);
    }
    return sched_setaffinity(pid, sizeof(set), &set) == 0;
}

static unsigned long long effective_cpu_mask(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/cgroup");
    std::string line;
    while (std::getline(in, line)) {
        size_t marker = line.find(":cpuset:");
        if (marker == std::string::npos) continue;
        std::string rel = line.substr(marker + 8);
        std::string path = rel == "/" ? "/dev/cpuset/effective_cpus"
                                      : "/dev/cpuset" + rel + "/effective_cpus";
        if (readable(path)) {
            unsigned long long mask = parse_cpu_mask(read_text(path, 128));
            if (mask != 0) return mask;
        }
        break;
    }
    const char* paths[] = {
        "/dev/cpuset/top-app/effective_cpus",
        "/dev/cpuset/foreground/effective_cpus",
        "/dev/cpuset/background/effective_cpus",
        "/dev/cpuset/restricted/effective_cpus",
        "/dev/cpuset/effective_cpus",
    };
    for (const char* path : paths) {
        if (!readable(path)) continue;
        unsigned long long mask = parse_cpu_mask(read_text(path, 128));
        if (mask != 0) return mask;
    }
    // Current affinity is the mandatory fallback on kernels without v1
    // effective_cpus. Caller intersects it with big/little discovery.
    (void)pid;
    return ~0ULL;
}

static unsigned long long effective_cpu_mask_for_tid(pid_t tid) {
    // First try reading cgroup directly for the TID (works on some kernels).
    unsigned long long mask = effective_cpu_mask(tid);
    if (mask != ~0ULL) return mask;

    // Fallback: read Tgid from /proc/<tid>/status and use the process cgroup.
    std::string status = read_text("/proc/" + std::to_string(tid) + "/status", 2048);
    size_t pos = status.find("Tgid:\t");
    if (pos != std::string::npos) {
        long long tgid = strtoll(status.c_str() + pos + 6, nullptr, 10);
        if (tgid > 0 && tgid != tid) {
            mask = effective_cpu_mask(static_cast<pid_t>(tgid));
            if (mask != ~0ULL) return mask;
        }
    }
    // Ultimate fallback: current affinity.
    return ~0ULL;
}

static bool nonfatal_proc_priority_errno(int err) {
    return err == ESRCH || err == EPERM || err == EINVAL;
}

static unsigned long long achievable_affinity(unsigned long long want,
                                              unsigned long long effective) {
    if (want == 0) return 0;
    unsigned long long allowed = want & effective;
    return allowed != 0 ? allowed : want;
}

static void append_proc_priority_row(std::ostringstream& os, const ProcPriorityEntry& e) {
    os << e.pid << '\t' << e.start << '\t' << e.affinity << '\t' << e.nice << '\t'
       << e.ioprio << '\t' << (e.have_ioprio ? 1 : 0) << '\t'
       << static_cast<int>(e.scope) << '\t' << e.retries << '\n';
}

static bool apply_proc_priority(const ProcPriorityEntry& entry, unsigned long long affinity,
                                int nice_value) {
    if (proc_starttime(entry.pid) != entry.start) return false;
    bool ok = true;
    if (affinity != 0 && !set_affinity_mask(entry.pid, affinity)) ok = false;
    if (!entry.affinity_only) {
        if (setpriority(PRIO_PROCESS, entry.pid, nice_value) != 0) ok = false;
    }
    // I/O priority is deliberately not changed: the original class is NONE
    // on most processes and kernel 4.14 rejects restoring class NONE
    // (EINVAL), so applying BE/IDLE would make full rollback impossible.
    return ok;
}

static bool write_proc_journal(const std::vector<ProcPriorityEntry>& entries) {
    std::ostringstream os;
    for (const auto& e : entries) append_proc_priority_row(os, e);
    if (entries.empty()) {
        return unlink((g_paths.state + "/proc_prio.tsv").c_str()) == 0 || errno == ENOENT;
    }
    return write_atomic(g_paths.state + "/proc_prio.tsv", os.str());
}

static bool restore_proc_priorities(PrioScope scope, std::vector<std::string>& errors) {
    constexpr int kMaxPriorityRestoreRetries = 5;
    std::string path = g_paths.state + "/proc_prio.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string field;
        while (std::getline(ss, field, '\t')) f.push_back(field);
        if (f.size() < 7) {
            ok = false;
            remaining << line << '\n';
            errors.push_back("malformed process priority journal row preserved");
            continue;
        }
        ProcPriorityEntry e;
        e.pid = static_cast<pid_t>(atoi(f[0].c_str()));
        e.start = strtoull(f[1].c_str(), nullptr, 10);
        e.affinity = strtoull(f[2].c_str(), nullptr, 10);
        e.nice = atoi(f[3].c_str());
        e.ioprio = atoi(f[4].c_str());
        e.have_ioprio = f[5] == "1" && ioprio_class(e.ioprio) != IOPRIO_CLASS_NONE;
        e.scope = static_cast<PrioScope>(atoi(f[6].c_str()));
        if (f.size() >= 8) e.retries = atoi(f[7].c_str());
        bool selected = scope == PrioScope::All || e.scope == scope;
        if (!selected) {
            remaining << line << '\n';
            continue;
        }
        unsigned long long current_start = proc_starttime(e.pid);
        if (current_start == 0 || current_start != e.start) {
            // The process exited or the PID was reused: its old attributes are
            // gone with it, so this row is safely complete.
            continue;
        }
        bool row_ok = true;
        bool process_gone = false;
        bool verify_affinity = true;
        bool verify_nice = true;
        bool verify_ioprio = e.have_ioprio && ioprio_class(e.ioprio) != IOPRIO_CLASS_NONE;
        std::string fail_fields;
        // Android cpuset can narrow the allowed CPUs while the process moved
        // to background (e.g. screen off during boost). The kernel clamps
        // sched_setaffinity to the current cpuset effective mask; verify
        // against the achievable mask so the journal is not stuck for 30s.
        unsigned long long restore_affinity = e.affinity;
        if (e.affinity != 0) {
            restore_affinity = achievable_affinity(e.affinity, effective_cpu_mask_for_tid(e.pid));
            errno = 0;
            if (!set_affinity_mask(e.pid, restore_affinity)) {
                int err = errno;
                verify_affinity = false;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d affinity set skipped: process gone (errno=%d)",
                         e.pid, err);
                } else if (nonfatal_proc_priority_errno(err)) {
                    LOGW("restore", "pid=%d field=affinity set skipped: errno=%d (%s)",
                         e.pid, err, strerror(err));
                } else {
                    LOGE("restore", "pid=%d field=affinity set failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "affinity_set:" + std::to_string(err) + " ";
                }
            }
        }
        if (!process_gone) {
            errno = 0;
            if (setpriority(PRIO_PROCESS, e.pid, e.nice) != 0) {
                int err = errno;
                verify_nice = false;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d nice set skipped: process gone (errno=%d)",
                         e.pid, err);
                } else if (nonfatal_proc_priority_errno(err)) {
                    LOGW("restore", "pid=%d field=nice set skipped: errno=%d (%s)",
                         e.pid, err, strerror(err));
                } else {
                    LOGE("restore", "pid=%d field=nice set failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "nice_set:" + std::to_string(err) + " ";
                }
            }
        }
        if (!process_gone && verify_ioprio) {
            errno = 0;
            if (ioprio_set_process(e.pid, e.ioprio) != 0) {
                int err = errno;
                verify_ioprio = false;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d ioprio set skipped: process gone (errno=%d)",
                         e.pid, err);
                } else if (nonfatal_proc_priority_errno(err)) {
                    LOGW("restore", "pid=%d field=ioprio set skipped: errno=%d (%s)",
                         e.pid, err, strerror(err));
                } else {
                    LOGE("restore", "pid=%d field=ioprio set failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "ioprio_set:" + std::to_string(err) + " ";
                }
            }
        }
        if (process_gone) continue;
        if (row_ok && verify_affinity) {
            cpu_set_t actual;
            CPU_ZERO(&actual);
            errno = 0;
            if (sched_getaffinity(e.pid, sizeof(actual), &actual) != 0) {
                int err = errno;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d affinity verify skipped: process gone (errno=%d)",
                         e.pid, err);
                } else {
                    LOGE("restore", "pid=%d field=affinity verify failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "affinity_verify:" + std::to_string(err) + " ";
                }
            } else {
                unsigned long long actual_mask = 0;
                for (int cpu = 0; cpu < 64; ++cpu) {
                    if (CPU_ISSET(cpu, &actual)) actual_mask |= (1ULL << cpu);
                }
                if (actual_mask != restore_affinity) {
                    LOGE("restore", "pid=%d field=affinity verify mismatch: got=%s want=%s",
                         e.pid, mask_to_string(actual_mask).c_str(),
                         mask_to_string(restore_affinity).c_str());
                    row_ok = false;
                    fail_fields += "affinity_mismatch ";
                }
            }
        }
        if (process_gone) continue;
        if (row_ok && verify_nice) {
            errno = 0;
            int actual_nice = getpriority(PRIO_PROCESS, e.pid);
            if (actual_nice == -1 && errno != 0) {
                int err = errno;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d nice verify skipped: process gone (errno=%d)",
                         e.pid, err);
                } else {
                    LOGE("restore", "pid=%d field=nice verify failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "nice_verify:" + std::to_string(err) + " ";
                }
            } else if (actual_nice != e.nice) {
                LOGE("restore", "pid=%d field=nice verify mismatch: got=%d want=%d",
                     e.pid, actual_nice, e.nice);
                row_ok = false;
                fail_fields += "nice_mismatch ";
            }
        }
        if (process_gone) continue;
        if (row_ok && verify_ioprio) {
            errno = 0;
            int actual_ioprio = ioprio_get_process(e.pid);
            if (actual_ioprio < 0) {
                int err = errno;
                if (err == ESRCH) {
                    process_gone = true;
                    LOGW("restore", "pid=%d ioprio verify skipped: process gone (errno=%d)",
                         e.pid, err);
                } else if (nonfatal_proc_priority_errno(err)) {
                    LOGW("restore", "pid=%d field=ioprio verify skipped: errno=%d (%s)",
                         e.pid, err, strerror(err));
                } else {
                    LOGE("restore", "pid=%d field=ioprio verify failed: errno=%d (%s)",
                         e.pid, err, strerror(err));
                    row_ok = false;
                    fail_fields += "ioprio_verify:" + std::to_string(err) + " ";
                }
            } else if (actual_ioprio != e.ioprio) {
                LOGE("restore", "pid=%d field=ioprio verify mismatch: got=%d want=%d",
                     e.pid, actual_ioprio, e.ioprio);
                row_ok = false;
                fail_fields += "ioprio_mismatch ";
            }
        }
        if (process_gone) continue;
        if (!row_ok) {
            if (e.retries >= kMaxPriorityRestoreRetries) {
                // Permanent failure: report this restore cycle as failed, but
                // release the row so journal_dirty cannot block boosts forever.
                LOGE("restore",
                     "permanent priority restore failure pid=%d after %d retries (%s); releasing row",
                     e.pid, e.retries, fail_fields.c_str());
                errors.push_back("permanent process priority restore failure for pid " +
                                 std::to_string(e.pid) + " (" + fail_fields + ")");
                ok = false;
            } else {
                e.retries++;
                ok = false;
                append_proc_priority_row(remaining, e);
                errors.push_back("cannot restore process priority for pid " +
                                 std::to_string(e.pid) + " (" + fail_fields + ") retry " +
                                 std::to_string(e.retries) + "/" +
                                 std::to_string(kMaxPriorityRestoreRetries));
            }
        }
    }
    if (remaining.str().empty()) {
        if (!remove_file_checked(path)) return false;
        return ok;
    }
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool write_cpu_journal(const std::vector<CpuPolicy>& policies) {
    std::ostringstream os;
    for (const auto& p : policies) {
        if (!p.big) continue;
        if (!p.w_min && !p.w_max && !p.w_gov) continue;
        // scaling_min_freq is never modified by the boost; it is journaled
        // with a zero flag so restore never fights firmware/perfmgr.
        os << p.dir << '\t' << p.governor << '\t' << p.cur_min << '\t' << p.cur_max
           << '\t' << (p.w_gov ? 1 : 0) << '\t' << 0 << '\t'
           << (p.w_max ? 1 : 0) << '\n';
    }
    return os.str().empty() || write_atomic(g_paths.state + "/cpu.tsv", os.str());
}

static bool write_gpu_journal(const GpuInfo& g) {
    std::ostringstream os;
    if (g.w_max && !g.max_path.empty())
        os << "max\t" << g.max_path << '\t' << g.max_freq << '\t' << g.write_scale << '\n';
    if (g.w_min && !g.min_path.empty())
        os << "min\t" << g.min_path << '\t' << g.min_freq << '\t' << g.write_scale << '\n';
    if (g.w_gov && !g.gov_path.empty())
        os << "gov\t" << g.gov_path << '\t' << g.governor << '\t' << 1 << '\n';
    return os.str().empty() || write_atomic(g_paths.state + "/gpu.tsv", os.str());
}

static bool write_ra_journal(const std::vector<StorageNode>& nodes) {
    std::ostringstream os;
    for (const auto& n : nodes) {
        if (!n.writable) continue;
        os << n.path << '\t' << n.read_ahead << '\n';
    }
    return os.str().empty() || write_atomic(g_paths.state + "/read_ahead.tsv", os.str());
}

static bool write_frozen_journal(const std::vector<FrozenEntry>& entries) {
    std::ostringstream os;
    for (const auto& e : entries) {
        os << e.pid << '\t' << e.start << '\t' << e.mech << '\t' << e.cg << '\n';
    }
    if (entries.empty()) {
        return unlink((g_paths.state + "/frozen.tsv").c_str()) == 0 || errno == ENOENT;
    }
    return write_atomic(g_paths.state + "/frozen.tsv", os.str());
}

static bool write_stune_journal(const std::vector<StuneNode>& nodes) {
    std::ostringstream os;
    for (const auto& n : nodes) {
        if (n.w_boost) os << n.boost_path << '\t' << n.boost_value << '\n';
        if (n.w_prefer_idle) os << n.prefer_idle_path << '\t' << n.prefer_idle_value << '\n';
    }
    return os.str().empty() || write_atomic(g_paths.state + "/stune.tsv", os.str());
}

static bool write_boot_marker() {
    std::string bid = read_boot_id();
    return !bid.empty() && write_atomic(g_paths.state + "/boot_id", bid + "\n");
}

static bool restore_cpu_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/cpu.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 7) {
            ok = false;
            remaining << line << '\n';
            continue;
        }
        bool row_ok = true;
        if (f[6] == "1") row_ok &= write_sys_checked(f[0] + "/scaling_max_freq", f[3], &errors);
        if (f[5] == "1") row_ok &= write_sys_checked(f[0] + "/scaling_min_freq", f[2], &errors);
        if (f[4] == "1") row_ok &= write_sys_checked(f[0] + "/scaling_governor", f[1], &errors);
        if (!row_ok) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool write_gpu_value(const std::string& path, long long raw_value, long long scale,
                            std::vector<std::string>* errors) {
    long long current = read_int_or(path, LLONG_MIN);
    if (current == raw_value) return true;
    long long safe_scale = scale > 0 ? scale : 1;
    std::string target = std::to_string(raw_value * safe_scale);
    if (!write_sys(path, target)) {
        if (errors) errors->push_back(path + " <- " + target + ": " + strerror(errno));
        return false;
    }
    if (read_int_or(path, LLONG_MIN) != raw_value) {
        if (errors) errors->push_back(path + " readback mismatch (want raw " +
                                      std::to_string(raw_value) + ")");
        return false;
    }
    return true;
}

static bool restore_gpu_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/gpu.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 3) {
            ok = false;
            remaining << line << '\n';
            continue;
        }
        bool row_ok = false;
        if (f[0] == "gov") {
            row_ok = write_sys_checked(f[1], f[2], &errors);
        } else {
            long long raw = strtoll(f[2].c_str(), nullptr, 10);
            long long scale = f.size() >= 4 ? strtoll(f[3].c_str(), nullptr, 10) : 1;
            row_ok = write_gpu_value(f[1], raw, scale, &errors);
        }
        if (!row_ok) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool restore_ra_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/read_ahead.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            ok = false;
            remaining << line << '\n';
            continue;
        }
        std::string node = line.substr(0, tab);
        std::string val = line.substr(tab + 1);
        if (!write_sys_checked(node, val, &errors)) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool restore_frozen_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/frozen.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 4) {
            ok = false;
            remaining << line << '\n';
            continue;
        }
        FrozenEntry e;
        e.pid = static_cast<pid_t>(atoi(f[0].c_str()));
        e.start = strtoull(f[1].c_str(), nullptr, 10);
        e.mech = f[2];
        e.cg = f[3];
        if (e.pid <= 0) {
            continue;
        }
        if (!thaw_entry(e, &errors)) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool restore_stune_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/stune.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 2) {
            ok = false;
            remaining << line << '\n';
            errors.push_back("malformed stune journal row preserved: " + line);
            continue;
        }
        if (!write_sys_checked(f[0], f[1], &errors)) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool restore_shield_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/shield.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 2) {
            ok = false;
            remaining << line << '\n';
            errors.push_back("malformed shield journal row preserved: " + line);
            continue;
        }
        if (!write_sys_checked(f[0], f[1], &errors)) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool restore_irq_journal(std::vector<std::string>& errors) {
    std::string path = g_paths.state + "/irq.tsv";
    if (!exists(path)) return true;
    std::ifstream in(path);
    std::string line;
    std::ostringstream remaining;
    bool ok = true;
    auto valid_path = [&](const std::string& p) {
        bool prefix_ok = starts_with(p, "/proc/irq/");
        if (!prefix_ok && !g_paths.state.empty()) {
            std::string base = g_paths.state;
            if (base.back() != '/') base += '/';
            prefix_ok = starts_with(p, base);
        }
        return prefix_ok && contains(p, "/smp_affinity") && !contains(p, "..");
    };
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
        if (f.size() < 2 || !valid_path(f[0])) {
            ok = false;
            remaining << line << '\n';
            errors.push_back("malformed irq journal row preserved: " + line);
            continue;
        }
        bool row_ok = true;
        unsigned long long want = parse_irq_hex_mask(f[1]);
        std::string current = trim(read_text(f[0], 64));
        if (parse_irq_hex_mask(current) != want) {
            if (!write_sys(f[0], f[1])) {
                errors.push_back("cannot restore irq " + f[0] + " <- " + f[1] + ": " +
                                 strerror(errno));
                row_ok = false;
            } else {
                std::string readback = trim(read_text(f[0], 64));
                if (parse_irq_hex_mask(readback) != want) {
                    errors.push_back("irq readback mismatch for " + f[0]);
                    row_ok = false;
                }
            }
        }
        if (!row_ok) {
            ok = false;
            remaining << line << '\n';
        }
    }
    if (ok) return remove_file_checked(path);
    if (!write_atomic(path, remaining.str())) return false;
    return ok;
}

static bool wifi_power_save(bool enable_off);
static std::string wifi_read_state_for(const std::string& iface);
static bool wifi_write_state_for(const std::string& iface, bool off);
static bool restore_wifi_journal(std::vector<std::string>& errors);

static std::map<std::string, int> g_restore_attempts;

static bool restore_all() {
    std::string boot_path = g_paths.state + "/boot_id";
    std::string saved = trim(read_text(boot_path, 128));
    std::string current = read_boot_id();
    if (!saved.empty() && !current.empty() && saved != current) {
        LOGW("restore", "boot id changed; sysfs values were reset by reboot, clearing journal");
        static const char* files[] = {"cpu.tsv", "gpu.tsv", "read_ahead.tsv", "frozen.tsv",
                                      "proc_prio.tsv", "wifi.tsv", "stune.tsv", "shield.tsv",
                                      "irq.tsv", "boot_id"};
        for (const char* f : files) unlink((g_paths.state + "/" + f).c_str());
        g_restore_attempts.clear();
        return true;
    }
    std::vector<std::string> errors;
    bool ok = true;
    auto track = [&](const char* name, bool res) {
        if (res) {
            g_restore_attempts.erase(name);
            return;
        }
        int attempt = ++g_restore_attempts[name];
        LOGW("restore", "%s restore failed (attempt %d); journal kept", name, attempt);
    };
    bool r = false;
    // schedtune restore MUST run before frozen thaw (per spec)
    r = restore_stune_journal(errors);
    track("stune", r);
    ok = r && ok;
    // IRQ affinity restore MUST run before frozen thaw (per spec)
    r = restore_irq_journal(errors);
    track("irq", r);
    ok = r && ok;
    r = restore_frozen_journal(errors);
    track("frozen", r);
    ok = r && ok;
    // shield restore runs after frozen thaw (per spec)
    r = restore_shield_journal(errors);
    track("shield", r);
    ok = r && ok;
    r = restore_proc_priorities(PrioScope::All, errors);
    track("proc_prio", r);
    ok = r && ok;
    r = restore_cpu_journal(errors);
    track("cpu", r);
    ok = r && ok;
    r = restore_gpu_journal(errors);
    track("gpu", r);
    ok = r && ok;
    r = restore_ra_journal(errors);
    track("read_ahead", r);
    ok = r && ok;
    r = restore_wifi_journal(errors);
    track("wifi", r);
    ok = r && ok;
    if (ok) {
        ok = remove_file_checked(boot_path);
        if (ok) {
            g_restore_attempts.clear();
            LOGI("restore", "previous boost fully restored");
        }
    }
    if (!ok) {
        for (const auto& e : errors) LOGE("restore", "%s", e.c_str());
        LOGE("restore", "restore incomplete; journal kept for retry");
    }
    return ok;
}

static bool vibrate_via_cmd(int ms, const char* why) {
    int rc = -1;
    exec_capture({"/system/bin/cmd", "vibrator_manager", "synced", "oneshot",
                  std::to_string(ms)}, 1500, &rc);
    if (rc != 0) {
        int rc2 = -1;
        exec_capture({"/system/bin/cmd", "vibrator", "vibrate", std::to_string(ms)}, 1500, &rc2);
        LOGW("vibrator", "%s; cmd vibrator_manager rc=%d, cmd vibrator rc=%d", why, rc, rc2);
        return rc2 == 0;
    }
    LOGI("vibrator", "%s; cmd vibrator_manager pulse %d ms", why, ms);
    return true;
}

static VibrateResult vibrate(int ms) {
    VibrateResult vr;
    vr.ms = ms;
    if (ms <= 0) {
        vr.detail = "invalid duration";
        return vr;
    }
    const VibratorProfile& p = g_hw.vib;

    if (p.leds) {
        vr.attempted = true;
        vr.method = "leds";
        vr.path = p.base;
        long long vmax_max = read_int_or(p.vmax_max, -1);
        long long max_bright = read_int_or(p.max_brightness, -1);
        long long state_before = read_int_or(p.state, -1);
        bool ok = true;
        auto put = [&](const std::string& path, long long value, const char* what) {
            if (path.empty() || !exists(path)) return true;
            if (!writable(path)) {
                LOGW("vibrator", "%s not writable: %s", what, path.c_str());
                return false;
            }
            if (!write_sys(path, std::to_string(value))) {
                LOGW("vibrator", "write %s=%lld failed: %s (%s)", what, value,
                     path.c_str(), strerror(errno));
                return false;
            }
            return true;
        };

        if (vmax_max > 0) ok = put(p.vmax, vmax_max, "vmax") && ok;
        if (max_bright > 0) ok = put(p.brightness, max_bright, "brightness") && ok;
        ok = put(p.activate, 0, "activate=0") && ok;
        if (ok && !put(p.duration, ms, "duration")) ok = false;
        if (ok) ok = put(p.activate, 1, "activate=1") && ok;

        if (ok) {
            usleep(static_cast<useconds_t>(ms) * 1000);
            put(p.activate, 0, "activate=0");
            put(p.brightness, 0, "brightness=0");
            put(p.vmax, 0, "vmax=0");
            long long state_after = read_int_or(p.state, -1);
            vr.ok = true;
            vr.detail = "vmax=" + std::to_string(vmax_max) +
                        " brightness=" + std::to_string(max_bright) +
                        " state=" + std::to_string(state_before) + "->" +
                        std::to_string(state_after);
            LOGI("vibrator", "vibrate %dms via %s ok (vmax=%lld brightness=%lld state %lld->%lld)",
                 ms, p.base.c_str(), vmax_max, max_bright, state_before, state_after);
            return vr;
        }
        put(p.activate, 0, "activate=0");
        put(p.brightness, 0, "brightness=0");
        put(p.vmax, 0, "vmax=0");
        vr.fallback = true;
        vr.method = "cmd";
        vr.path = "/system/bin/cmd";
        vr.ok = vibrate_via_cmd(ms, "leds path failed");
        vr.detail = vr.ok ? "leds path failed; cmd fallback ok"
                          : "leds path failed; cmd fallback failed";
        return vr;
    }

    if (p.timed && !p.timed_enable.empty()) {
        vr.attempted = true;
        vr.method = "timed";
        vr.path = p.timed_enable;
        if (write_sys(p.timed_enable, std::to_string(ms))) {
            vr.ok = true;
            vr.detail = "timed_output ok";
            LOGI("vibrator", "vibrate %dms via %s ok", ms, p.timed_enable.c_str());
            return vr;
        }
        LOGW("vibrator", "write %s failed: %s", p.timed_enable.c_str(), strerror(errno));
        vr.fallback = true;
        vr.method = "cmd";
        vr.path = "/system/bin/cmd";
        vr.ok = vibrate_via_cmd(ms, "timed_output failed");
        vr.detail = vr.ok ? "timed_output failed; cmd fallback ok"
                          : "timed_output failed; cmd fallback failed";
        return vr;
    }

    if (p.use_cmd || access("/system/bin/cmd", X_OK) == 0) {
        vr.attempted = true;
        vr.method = "cmd";
        vr.path = "/system/bin/cmd";
        vr.ok = vibrate_via_cmd(ms, "no sysfs vibrator");
        vr.detail = vr.ok ? "cmd ok" : "cmd failed";
        return vr;
    }
    vr.detail = "no vibrator node";
    LOGW("vibrator", "no vibrator node available");
    return vr;
}

static bool dns_flush() {
    std::vector<std::string> args = {"/system/bin/ndc", "resolver", "flushdefaultif"};
    int rc = -1;
    std::string out = exec_capture(args, 1200, &rc);
    std::string response = lower_copy(trim(out));
    bool reported_error = contains(response, "command not recognized") ||
                          contains(response, "unknown command") ||
                          starts_with(response, "500 ");
    if (rc == 0 && !reported_error) {
        LOGI("network", "DNS cache flushed");
        return true;
    }
    LOGD("network", "ndc flush unsupported rc=%d out=%s", rc, trim(out).c_str());
    return false;
}

static std::string wifi_iw_path() {
    for (const char* p : {"/system/bin/iw", "/vendor/bin/iw", "/system/xbin/iw"}) {
        if (access(p, X_OK) == 0) return p;
    }
    return std::string();
}

static std::string wifi_read_state_for(const std::string& iface) {
    if (iface.empty()) return "unknown";
    std::string iw = wifi_iw_path();
    if (iw.empty()) return "unknown";
    int rc = -1;
    std::string state = exec_capture({iw, "dev", iface, "get", "power_save"}, 800, &rc);
    if (rc != 0) return "unknown";
    std::string s = lower_copy(state);
    if (contains(s, "power save: on") || contains(s, "power_save on")) return "on";
    if (contains(s, "power save: off") || contains(s, "power_save off")) return "off";
    return "unknown";
}

static std::string wifi_read_state() {
    return wifi_read_state_for(g_hw.wifi);
}

static bool wifi_write_state_for(const std::string& iface, bool off) {
    std::string iw = wifi_iw_path();
    if (iw.empty() || iface.empty()) return false;
    int rc = -1;
    exec_capture({iw, "dev", iface, "set", "power_save", off ? "off" : "on"}, 800, &rc);
    LOGI("network", "wifi %s power_save %s rc=%d", iface.c_str(), off ? "off" : "on", rc);
    return rc == 0;
}

static bool wifi_write_state(bool off) {
    return wifi_write_state_for(g_hw.wifi, off);
}

static bool write_wifi_journal_row(const std::string& iface, const std::string& state,
                                   int attempts) {
    if (iface.empty()) return false;
    return write_atomic(g_paths.state + "/wifi.tsv",
                        iface + "\t" + state + "\t" + std::to_string(attempts) + "\n");
}

static bool write_wifi_journal() {
    return write_wifi_journal_row(g_hw.wifi, "on", 0);
}

static bool wifi_power_save(bool enable_off) {
    std::string state = wifi_read_state();
    if (enable_off && state == "on") {
        // Snapshot before the first change: SIGKILL must not leave power_save off.
        if (!write_wifi_journal()) return false;
        if (wifi_write_state(true)) return true;
        // Failed apply must not leave a stale journal or an unknown state.
        wifi_write_state(false);
        std::string journal = g_paths.state + "/wifi.tsv";
        unlink(journal.c_str());
        return false;
    }
    if (!enable_off && state == "off") {
        if (!wifi_write_state(false)) return false;
        std::string journal = g_paths.state + "/wifi.tsv";
        return unlink(journal.c_str()) == 0 || errno == ENOENT;
    }
    if (!enable_off && state == "on") {
        // Already restored externally: recovery is idempotent, not a failure.
        std::string journal = g_paths.state + "/wifi.tsv";
        return unlink(journal.c_str()) == 0 || errno == ENOENT;
    }
    return false;
}

// Wi-Fi power_save is a low-risk attribute. State may be undeterminable when
// the interface disappears or iw is missing; after a bounded number of retries
// release the journal with an explicit warning instead of blocking boosts
// forever. CPU/GPU/RA/frozen keep strict verification in restore_all().
static bool restore_wifi_journal(std::vector<std::string>& errors) {
    constexpr int kMaxWifiRestoreAttempts = 6;
    const std::string path = g_paths.state + "/wifi.tsv";
    if (!exists(path)) return true;
    std::string raw = read_text(path, 512);
    std::string line;
    {
        std::istringstream ss(raw);
        while (std::getline(ss, line)) {
            line = trim(line);
            if (!line.empty()) break;
        }
    }
    std::vector<std::string> f;
    if (!line.empty()) {
        std::stringstream ss(line);
        std::string fld;
        while (std::getline(ss, fld, '\t')) f.push_back(fld);
    }
    if (f.size() < 2) {
        LOGE("restore", "malformed wifi journal preserved: %s", line.c_str());
        errors.push_back("malformed wifi.tsv preserved");
        return false;
    }
    std::string iface = trim(f[0]);
    std::string want = trim(f[1]) == "off" ? "off" : "on";
    int attempts = f.size() >= 3 ? atoi(f[2].c_str()) : 0;
    if (iface.empty()) iface = discover_wifi();

    auto fail_or_release = [&](const std::string& reason) -> bool {
        attempts++;
        if (attempts >= kMaxWifiRestoreAttempts || iface.empty()) {
            LOGW("restore",
                 "wifi power_save unverifiable after %d attempts (iface=%s want=%s: %s); "
                 "releasing low-risk wifi journal",
                 attempts, iface.empty() ? "?" : iface.c_str(), want.c_str(), reason.c_str());
            remove_file_checked(path);
            return true;
        }
        if (!write_wifi_journal_row(iface, want, attempts)) {
            LOGE("restore", "cannot update wifi journal attempt counter: %s", strerror(errno));
            errors.push_back("cannot update wifi journal attempt counter");
            return false;
        }
        std::string msg = "wifi power_save restore pending for iface=" + iface + " want=" + want +
                          " (" + reason + "), attempt " + std::to_string(attempts) + "/" +
                          std::to_string(kMaxWifiRestoreAttempts);
        LOGW("restore", "%s", msg.c_str());
        errors.push_back(msg);
        return false;
    };

    if (iface.empty()) return fail_or_release("interface not discovered");
    std::string state = wifi_read_state_for(iface);
    if (state == want) {
        if (!remove_file_checked(path)) return false;
        return true;
    }
    if (state == "unknown") return fail_or_release("iw/interface unavailable or state unknown");
    if (!wifi_write_state_for(iface, want == "off")) {
        return fail_or_release("iw set power_save failed");
    }
    for (int i = 0; i < 5; ++i) {
        usleep(100000);
        if (wifi_read_state_for(iface) == want) {
            if (!remove_file_checked(path)) return false;
            return true;
        }
    }
    return fail_or_release("power_save readback did not change");
}

static pid_t find_process_by_comm(const std::string& comm) {
    for (pid_t pid : list_pids()) {
        if (read_comm(pid) == comm) return pid;
    }
    return 0;
}

static void minimal_boost(const std::string& reason, const Config& cfg) {
    LOGI("boost", "minimal boost (%s)", reason.c_str());
    trace_vibration(vibrate(cfg.vibrate_ms));
    bool dns_ok = dns_flush();
    trace_phase("dns", dns_ok);

    pid_t sf = find_process_by_comm("surfaceflinger");
    pid_t launcher = 0;
    ForegroundInfo fg = detect_foreground();
    if (fg.context == "launcher" && fg.pid > 0) launcher = fg.pid;

    std::vector<ProcPriorityEntry> entries;
    for (pid_t p : {sf, launcher}) {
        ProcPriorityEntry e;
        if (snapshot_proc_priority(p, PrioScope::Foreground, e)) entries.push_back(e);
    }
    bool applied = false;
    if (!entries.empty() && write_boot_marker() && write_proc_journal(entries)) {
        applied = true;
        for (const auto& e : entries) {
            if (proc_starttime(e.pid) == e.start &&
                setpriority(PRIO_PROCESS, e.pid, cfg.minimal_renice_value) != 0) {
                applied = false;
            }
        }
    }
    if (applied) {
        int64_t end = now_ms() + cfg.minimal_renice_ms;
        while (now_ms() < end && g_running.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    std::vector<std::string> restore_errors;
    bool restored = restore_proc_priorities(PrioScope::All, restore_errors);
    if (restored) {
        unlink((g_paths.state + "/boot_id").c_str());
    } else {
        g_journal_dirty.store(true);
    }
    trace_phase("renice", applied && restored);
    trace_set_actions(0, applied ? static_cast<int>(entries.size()) : 0, 0);
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = restored ? "minimal_ok" : "partial";
    }
    LOGI("boost", "minimal boost complete");
}

static void network_boost(const std::string& reason, const Config& cfg) {
    LOGI("boost", "network-only boost (%s)", reason.c_str());
    trace_vibration(vibrate(cfg.vibrate_ms));
    bool dns_ok = dns_flush();
    bool wifi_boosted = wifi_power_save(true);
    trace_phase("dns", dns_ok);
    trace_phase("wifi", wifi_boosted);

    int64_t end = now_ms() + static_cast<int64_t>(cfg.boost_duration_sec) * 1000;
    while (g_running.load() && now_ms() < end) {
        if (!g_screen_on.load() || !g_proximity_clear.load()) {
            LOGW("boost", "network boost early rollback: screen off or proximity covered");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::vector<std::string> restore_errors;
    bool wifi_restored = !wifi_boosted || restore_wifi_journal(restore_errors);
    for (const auto& e : restore_errors) LOGE("restore", "%s", e.c_str());

    bool ok = (dns_ok || wifi_boosted) && wifi_restored;
    if (!wifi_restored) g_journal_dirty.store(true);
    trace_phase("network", ok);
    trace_set_actions(0, 0, 0);
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = ok ? "network_ok" : "network_partial";
    }
    DECISION("NETWORK", "dns=%d wifi=%d result=%s", dns_ok ? 1 : 0, wifi_boosted ? 1 : 0,
             ok ? "ok" : "partial");
    LOGI("boost", "network-only boost complete");
}

static bool apply_cpu_boost(const Config& cfg, std::vector<std::string>& errors) {
    (void)cfg;
    CpuInfo cpu = discover_cpu();
    if (!cpu.supported) {
        LOGW("cpu", "no cpufreq policies found; CPU boost skipped");
        return false;
    }
    if (!write_cpu_journal(cpu.policies)) {
        errors.push_back("cannot persist CPU journal");
        return false;
    }
    bool any = false;
    for (const auto& p : cpu.policies) {
        if (!p.big) continue;
        if (p.w_gov) {
            if (write_sys_checked(p.dir + "/scaling_governor", "performance", &errors)) {
                any = true;
                LOGI("cpu", "governor performance on %s", p.dir.c_str());
            }
        }
        if (p.w_max) {
            if (write_sys_checked(p.dir + "/scaling_max_freq", std::to_string(p.max_freq), &errors)) {
                any = true;
                LOGI("cpu", "max %lld on %s", p.max_freq, p.dir.c_str());
            }
        }
    }
    return any;
}

static bool apply_gpu_boost(const Config& cfg, std::vector<std::string>& errors) {
    if (!cfg.enable_gpu) return false;
    GpuInfo g = discover_gpu();
    if (!g.supported || !g.w_max) {
        LOGD("gpu", "GPU boost unavailable (supported=%d writable_max=%d)",
             g.supported ? 1 : 0, g.w_max ? 1 : 0);
        return false;
    }
    if (!write_gpu_journal(g)) {
        errors.push_back("cannot persist GPU journal");
        return false;
    }
    long long target = g.max_freq;
    if (g.kind == "devfreq") {
        long long avail_max = 0;
        std::string raw = read_text(g.dir + "/available_frequencies", 4096);
        std::istringstream is(raw);
        long long v = 0;
        while (is >> v) avail_max = std::max(avail_max, v);
        if (avail_max > 0) target = avail_max;
    }
    bool ok = write_gpu_value(g.max_path, target, g.write_scale, &errors);
    if (g.w_min && !g.min_path.empty()) {
        ok = write_gpu_value(g.min_path, target, g.write_scale, &errors) && ok;
    }
    if (g.w_gov && !g.gov_path.empty()) {
        std::string available_path = g.kind == "mtk_legacy"
            ? g.dir + "/gpu_available_governor" : g.dir + "/available_governors";
        std::string available = trim(read_text(available_path, 512));
        std::istringstream governors(available);
        std::string name;
        bool performance_supported = false;
        while (governors >> name) {
            if (name == "performance") performance_supported = true;
        }
        if (performance_supported) {
            write_sys_checked(g.gov_path, "performance", &errors);
        }
    }
    if (ok) LOGI("gpu", "boosted %s to raw %lld scale %lld (%s)",
                  g.max_path.c_str(), target, g.write_scale, g.kind.c_str());
    return ok;
}

static bool apply_readahead_boost(const Config& cfg, std::vector<std::string>& errors) {
    if (!cfg.enable_readahead) return false;
    std::vector<StorageNode> nodes = discover_storage(true);
    if (!write_ra_journal(nodes)) {
        errors.push_back("cannot persist read_ahead journal");
        return false;
    }
    bool any = false;
    for (const auto& n : nodes) {
        if (!n.writable) continue;
        std::string target = std::to_string(cfg.read_ahead_kb);
        if (write_sys_checked(n.path, target, &errors)) {
            any = true;
            LOGI("storage", "read_ahead %s = %s", n.name.c_str(), target.c_str());
        }
    }
    if (!any) LOGD("storage", "no writable read_ahead nodes");
    return any;
}

static std::vector<TargetProc> collect_background_targets(const Config& cfg, pid_t top_pid,
                                                           long top_uid,
                                                           const std::vector<std::string>& whitelist) {
    std::vector<TargetProc> targets;
    for (pid_t pid : list_pids()) {
        if (pid == top_pid) continue;
        unsigned long long st = proc_starttime(pid);
        if (st == 0) continue;
        long uid = read_uid(pid);
        if (uid < 10000) continue;
        if (top_uid > 0 && uid == top_uid) continue;
        long long oom = read_oom(pid);
        if (oom < cfg.freeze_oom_min || oom > cfg.freeze_oom_max) continue;
        TargetProc t;
        t.pid = pid;
        t.uid = uid;
        t.oom = oom;
        t.start = st;
        t.comm = read_comm(pid);
        t.cmdline = read_cmdline(pid);
        if (!is_user_target(t, whitelist)) continue;
        targets.push_back(t);
    }
    std::sort(targets.begin(), targets.end(),
              [](const TargetProc& a, const TargetProc& b) { return a.oom > b.oom; });
    if (targets.size() > static_cast<size_t>(cfg.freeze_max_pids)) {
        targets.resize(static_cast<size_t>(cfg.freeze_max_pids));
    }
    return targets;
}

// Re-validate a collected target right before freezing: PIDs may be reused or
// the process may have become foreground/whitelisted while earlier boost work
// (vibration, DNS, Wi-Fi, CPU/GPU, snapshot) was running.
static bool freeze_target_still_valid(const TargetProc& t, const Config& cfg,
                                      const std::vector<std::string>& whitelist,
                                      pid_t top_pid, long top_uid, std::string& why) {
    if (t.pid <= 0 || t.pid == top_pid || t.pid == getpid()) {
        why = "protected pid";
        return false;
    }
    if (t.start == 0 || proc_starttime(t.pid) != t.start) {
        why = "pid gone or reused";
        return false;
    }
    long uid = read_uid(t.pid);
    if (uid < 10000) {
        why = "uid below 10000";
        return false;
    }
    if (top_uid > 0 && uid == top_uid) {
        why = "foreground uid";
        return false;
    }
    long long oom = read_oom(t.pid);
    if (oom < cfg.freeze_oom_min || oom > cfg.freeze_oom_max) {
        why = "oom out of range";
        return false;
    }
    std::string comm = read_comm(t.pid);
    std::string cmdline = read_cmdline(t.pid);
    if (cmdline.empty() || cmdline != t.cmdline || comm != t.comm) {
        why = "cmdline/comm changed";
        return false;
    }
    if (protected_process(cmdline, comm)) {
        why = "protected process";
        return false;
    }
    if (matches_list(cmdline, whitelist) || matches_list(comm, whitelist)) {
        why = "whitelisted";
        return false;
    }
    TargetProc cur = t;
    cur.uid = uid;
    cur.oom = oom;
    cur.comm = comm;
    cur.cmdline = cmdline;
    if (!is_user_target(cur, whitelist)) {
        why = "not a user target";
        return false;
    }
    return true;
}

static bool freeze_user_processes(const Config& cfg, const std::vector<TargetProc>& targets,
                                  const std::vector<std::string>& whitelist, pid_t top_pid,
                                  long top_uid, std::vector<FrozenEntry>& frozen) {
    if (!cfg.enable_freeze) {
        LOGD("freeze", "process freeze disabled (enable_freeze=false)");
        return true;
    }
    if (g_hw.cgroup == "none") {
        LOGW("freeze", "cgroup freezer unsupported; full boost continues without freeze");
        return false;
    }

    // Only probe am capabilities if trim or compact is enabled
    AmCapabilities caps;
    if (cfg.enable_trim_before_freeze || cfg.enable_compact) {
        caps = get_am_capabilities();
    }

    // If trim is required but am/send-trim-memory is unavailable, don't freeze anything
    if (cfg.enable_trim_before_freeze && (!caps.have_am || !caps.have_send_trim_memory)) {
        LOGW("trim", "enable_trim_before_freeze=true but am/send-trim-memory unavailable, aborting freeze for all targets");
        return false;
    }
    if (cfg.enable_compact && caps.have_am && !caps.have_compact) {
        LOGW("trim", "compact not supported by am, compact disabled for this boost");
    }

    int64_t trim_budget_start = now_ms();
    int64_t trim_budget_ms = cfg.trim_total_budget_ms;

    for (const auto& t : targets) {
        // Check total trim budget
        if (cfg.enable_trim_before_freeze && caps.have_am && caps.have_send_trim_memory) {
            int64_t elapsed = now_ms() - trim_budget_start;
            if (elapsed >= trim_budget_ms) {
                LOGW("trim", "total trim budget %lld ms exhausted after %lld ms, skipping remaining targets",
                     static_cast<long long>(trim_budget_ms), static_cast<long long>(elapsed));
                break;
            }
        }

        std::string why;
        if (!freeze_target_still_valid(t, cfg, whitelist, top_pid, top_uid, why)) {
            LOGW("freeze", "skip pid %d (%s): %s", t.pid, t.comm.c_str(), why.c_str());
            continue;
        }
        std::string path, mech;
        if (!pid_cgroup_freeze_path(t.pid, path, mech)) {
            LOGD("freeze", "no per-process freezer for pid %d (%s)", t.pid, t.comm.c_str());
            continue;
        }
        unsigned long long st = proc_starttime(t.pid);
        if (st == 0 || st != t.start) {
            LOGW("freeze", "skip pid %d (%s): starttime changed before freeze",
                 t.pid, t.comm.c_str());
            continue;
        }

        // Trim before freeze (if enabled and supported)
        bool do_trim = cfg.enable_trim_before_freeze && caps.have_am && caps.have_send_trim_memory;
        bool trim_ok = false;
        std::string proc_id;
        if (do_trim) {
            proc_id = trim_process_identifier(t);
            if (proc_id.empty()) {
                LOGW("trim", "skip pid %d (%s): invalid process identifier", t.pid, t.comm.c_str());
            } else {
                int64_t trim_start = now_ms();
                int rc = -1;
                std::string out;
                if (!caps.am_path.empty()) {
                    out = exec_capture({caps.am_path, "send-trim-memory", proc_id, "COMPLETE"}, cfg.trim_timeout_ms, &rc);
                } else {
                    out = exec_capture({caps.cmd_path, "activity", "send-trim-memory", proc_id, "COMPLETE"}, cfg.trim_timeout_ms, &rc);
                }
                int64_t trim_dur = now_ms() - trim_start;
                if (g_trace_open) {
                    std::lock_guard<std::mutex> lk(g_status_mu);
                    g_trace.trim_attempted++;
                }
                bool success = (rc == 0);
                if (success) {
                    std::string lower = lower_copy(out);
                    if (lower.find("unknown error") != std::string::npos ||
                        lower.find("error:") != std::string::npos ||
                        lower.find("unknown process") != std::string::npos ||
                        lower.find("could not find") != std::string::npos) {
                        success = false;
                    }
                }
                if (success) {
                    trim_ok = true;
                    if (g_trace_open) {
                        std::lock_guard<std::mutex> lk(g_status_mu);
                        g_trace.trim_ok++;
                    }
                    LOGI("trim", "pid=%d proc=%s rc=%d dur_ms=%lld", t.pid, proc_id.c_str(), rc, static_cast<long long>(trim_dur));
                } else {
                    if (g_trace_open) {
                        std::lock_guard<std::mutex> lk(g_status_mu);
                        g_trace.trim_failed++;
                    }
                    std::string out_short = out.size() > 200 ? out.substr(0, 200) : out;
                    LOGW("trim", "pid=%d proc=%s failed rc=%d out=%s dur_ms=%lld, skipping freeze",
                         t.pid, proc_id.c_str(), rc, out_short.c_str(), static_cast<long long>(trim_dur));
                }
            }
        }

        // If trim was required but failed, skip freeze for this PID
        if (do_trim && !trim_ok) {
            continue;
        }

        // Compact (if enabled and supported)
        bool do_compact = cfg.enable_compact && caps.have_am && caps.have_compact && trim_ok;
        if (do_compact) {
            int rc = -1;
            std::string out;
            std::string pid_str = std::to_string(t.pid);
            if (!caps.am_path.empty()) {
                out = exec_capture({caps.am_path, "compact", "full", pid_str}, cfg.trim_timeout_ms, &rc);
            } else {
                out = exec_capture({caps.cmd_path, "activity", "compact", "full", pid_str}, cfg.trim_timeout_ms, &rc);
            }
            if (rc != 0) {
                std::string out_short2 = out.size() > 200 ? out.substr(0, 200) : out;
                LOGW("trim", "compact pid=%d failed rc=%d out=%s", t.pid, rc, out_short2.c_str());
            } else {
                LOGI("trim", "compact pid=%d ok", t.pid);
            }
        }
        if (do_compact || trim_ok) {
            if (g_trace_open) {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_trace.compact_supported = caps.have_compact;
            }
        }

        // Re-validate target after trim/compact (PID may have been reused or process changed)
        if (do_trim) {
            std::string why2;
            if (!freeze_target_still_valid(t, cfg, whitelist, top_pid, top_uid, why2)) {
                LOGW("freeze", "skip pid %d (%s) after trim: %s", t.pid, t.comm.c_str(), why2.c_str());
                continue;
            }
            unsigned long long st2 = proc_starttime(t.pid);
            if (st2 == 0 || st2 != t.start) {
                LOGW("freeze", "skip pid %d (%s): starttime changed after trim",
                     t.pid, t.comm.c_str());
                continue;
            }
        }

        // Journal first: a crash between this write and the freezer write
        // leaves a harmless no-op entry for startup recovery.
        FrozenEntry e;
        e.pid = t.pid;
        e.start = st;
        e.mech = mech;
        e.cg = path;
        frozen.push_back(e);
        if (!write_frozen_journal(frozen)) {
            frozen.pop_back();
            LOGW("freeze", "cannot persist freezer journal for pid %d; freeze cancelled", t.pid);
            if (!write_frozen_journal(frozen)) g_journal_dirty.store(true);
            return false;
        }
        std::string ferr;
        if (!apply_freeze_entry(e, ferr)) {
            // The write may have taken effect even though readback failed or a
            // cgroup v1 transition timed out. Keep the entry until thaw is
            // confirmed; try to thaw it immediately, otherwise thaw_all() will
            // retry while the journal still holds it.
            LOGE("freeze", "cannot freeze pid %d (%s) mech=%s: %s",
                 t.pid, t.comm.c_str(), mech.c_str(), ferr.c_str());
            std::vector<std::string> terr;
            if (thaw_entry(e, &terr)) {
                frozen.pop_back();
                if (!write_frozen_journal(frozen)) {
                    LOGW("freeze", "cannot update freezer journal after failed freeze pid %d", t.pid);
                    g_journal_dirty.store(true);
                    return false;
                }
                LOGW("freeze", "pid %d confirmed thawed after failed freeze", t.pid);
            } else {
                for (const auto& te : terr) LOGW("freeze", "thaw retry pid %d: %s", t.pid, te.c_str());
                LOGW("freeze", "pid %d may be frozen; journal entry kept for thaw", t.pid);
            }
            continue;
        }
        LOGI("freeze", "frozen pid %d uid %ld oom %lld (%s, %s)", t.pid, t.uid, t.oom,
             t.comm.c_str(), mech.c_str());
        if (static_cast<int>(frozen.size()) >= cfg.freeze_max_pids) break;
    }
    if (!write_frozen_journal(frozen)) {
        LOGW("freeze", "cannot finalize freezer journal");
        return false;
    }
    LOGI("freeze", "frozen %zu user process(es)", frozen.size());
    return true;
}

static constexpr int kThawStaggerMs = 50;

static bool thaw_all(std::vector<FrozenEntry>& frozen, int attempts = 3) {
    for (int attempt = 0; attempt < attempts; ++attempt) {
        std::vector<FrozenEntry> remaining;
        for (size_t i = 0; i < frozen.size(); ++i) {
            const auto& e = frozen[i];
            std::vector<std::string> errors;
            if (!thaw_entry(e, &errors)) {
                remaining.push_back(e);
                for (const auto& err : errors) LOGW("freeze", "%s", err.c_str());
            }
            // Staggered thaw: sleep 50ms between each thaw (except the last in this attempt)
            if (i + 1 < frozen.size()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kThawStaggerMs));
            }
        }
        frozen = remaining;
        if (frozen.empty()) {
            if (!write_frozen_journal(frozen)) {
                LOGW("freeze", "cannot clear freezer journal");
                return false;
            }
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!write_frozen_journal(frozen)) {
        LOGW("freeze", "cannot persist remaining freezer entries");
    }
    LOGW("freeze", "%zu process(es) still frozen after retries", frozen.size());
    return false;
}

// ============================================================
// Shared cgroup Shield (Step 1.4)
// ============================================================

struct ShieldEntry {
    std::string path;          // Path to the control file (e.g., /dev/cpuctl/background/cpu.shares)
    std::string orig_value;    // Original value for restore
    std::string target_value;  // Target value to apply
    std::string kind;          // "cpu.shares", "cpu.weight", "blkio.weight", "io.weight", "blkio.bfq.weight"
    std::string group;         // cgroup path this entry belongs to
};


// Lower the share/weight value for a control file. Returns true if value was changed.
static bool shield_lower_value(const std::string& kind, long long current, long long& target) {
    if (kind == "cpu.shares") {
        // Range >= 2, default 1024. Lower to 128 if current > 128.
        if (current > 128) {
            target = 128;
            return true;
        }
    } else if (kind == "cpu.weight") {
        // Range 1..10000, default 100. Lower to 20 if current > 20.
        if (current > 20) {
            target = 20;
            return true;
        }
    } else if (kind == "blkio.weight") {
        // Range 10..1000, default 500. Lower to 100 if current > 100.
        if (current > 100) {
            target = 100;
            return true;
        }
    } else if (kind == "blkio.bfq.weight") {
        // Range 1..1000, default 100. Lower to 10 if current > 10.
        if (current > 10) {
            target = 10;
            return true;
        }
    } else if (kind == "io.weight") {
        // Range 1..10000, default 100. Lower to 10 if current > 10.
        if (current > 10) {
            target = 10;
            return true;
        }
    }
    return false;
}

// Check if all PIDs in a cgroup are valid targets (present in targets list and pass validation).
// Returns true if group is valid for shield (all PIDs are valid targets), false otherwise.
static bool cgroup_all_pids_are_valid_targets(const std::string& procs_path,
                                               const std::vector<TargetProc>& targets,
                                               const Config& cfg,
                                               const std::vector<std::string>& whitelist,
                                               pid_t top_pid, long top_uid) {
    std::string procs = trim(read_text(procs_path, 8192));
    if (procs.empty()) return false; // Empty group = invalid

    // Build a map for quick lookup: pid -> TargetProc
    std::map<pid_t, const TargetProc*> target_map;
    for (const auto& t : targets) {
        target_map[t.pid] = &t;
    }

    std::istringstream ss(procs);
    std::string pid_str;
    int pid_count = 0;
    while (ss >> pid_str) {
        pid_t pid = static_cast<pid_t>(atoi(pid_str.c_str()));
        if (pid <= 0) continue;
        pid_count++;

        auto it = target_map.find(pid);
        if (it == target_map.end()) {
            LOGD("shield", "group PID %d not in targets, skipping group", pid);
            return false;
        }

        const TargetProc* t = it->second;

        // Verify starttime matches (protects against PID reuse)
        unsigned long long st = proc_starttime(pid);
        if (st == 0 || st != t->start) {
            LOGD("shield", "group PID %d starttime mismatch, skipping group", pid);
            return false;
        }

        // Re-validate target (similar to freeze_target_still_valid)
        std::string why;
        if (!freeze_target_still_valid(*t, cfg, whitelist, top_pid, top_uid, why)) {
            LOGD("shield", "group PID %d invalid: %s, skipping group", pid, why.c_str());
            return false;
        }
    }

    if (pid_count <= 1) return false; // Not a shared group
    return true;
}

// Apply shared cgroup shield: reduce CPU/I/O shares for shared background cgroups.
// Three-phase: 1) collect entries, 2) journal, 3) apply.
static bool apply_shared_cgroup_shield(const Config& cfg, const std::vector<TargetProc>& targets,
                                       const std::vector<std::string>& whitelist, pid_t top_pid,
                                       long top_uid, std::vector<ShieldEntry>& shield_entries,
                                       std::vector<std::string>& errors) {
    if (!cfg.enable_shield) return true;
    if (!cfg.enable_freeze) return true; // Shield only runs when freeze is enabled
    if (targets.empty()) return true;    // No targets = nothing to shield

    std::string v2root = cgroup_root();
    std::string v1_cpu_root = "";  // cpu controller v1 mountpoint (e.g., /dev/cpuctl)
    std::string v1_blkio_root = ""; // blkio controller v1 mountpoint (e.g., /dev/blkio)

    // Find v1 cpu and blkio mountpoints from /proc/mounts
    std::ifstream min("/proc/mounts");
    std::string line;
    while (std::getline(min, line)) {
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string tok;
        while (ss >> tok) f.push_back(tok);
        if (f.size() < 3) continue;
        std::string fstype = f[2];
        std::string mp = f[1];
        if (fstype == "cpu" && v1_cpu_root.empty()) v1_cpu_root = mp;
        if (fstype == "blkio" && v1_blkio_root.empty()) v1_blkio_root = mp;
    }

    // Collect candidate cgroup paths from all targets
    std::set<std::string> candidate_groups; // deduplicated
    for (const auto& t : targets) {
        std::ifstream in("/proc/" + std::to_string(t.pid) + "/cgroup");
        std::string cline;
        while (std::getline(in, cline)) {
            // cgroup v2: "0::<rel>"
            if (starts_with(cline, "0::") && !v2root.empty()) {
                std::string rel = cline.substr(3);
                if (rel.empty() || rel == "/") continue;
                // Skip protected groups by path
                if (contains(rel, "top-app") || contains(rel, "/system") ||
                    contains(rel, "system-background") || contains(rel, "foreground") ||
                    contains(rel, "ime") || contains(rel, "launcher")) continue;
                std::string cg = v2root;
                if (cg.back() != '/' && rel[0] != '/') cg += '/';
                cg += rel;
                candidate_groups.insert(cg);
            }
            // cgroup v1 cpu
            size_t c1 = cline.find(":cpu:");
            if (c1 != std::string::npos && !v1_cpu_root.empty()) {
                std::string rel = cline.substr(c1 + 5);
                if (rel.empty() || rel == "/") continue; // Skip root - would throttle everything
                std::string cg = v1_cpu_root;
                if (cg.back() != '/' && rel[0] != '/') cg += '/';
                cg += rel;
                candidate_groups.insert(cg);
            }
            // cgroup v1 blkio
            size_t c2 = cline.find(":blkio:");
            if (c2 != std::string::npos && !v1_blkio_root.empty()) {
                std::string rel = cline.substr(c2 + 7);
                if (rel.empty() || rel == "/") continue; // Skip root
                std::string cg = v1_blkio_root;
                if (cg.back() != '/' && rel[0] != '/') cg += '/';
                cg += rel;
                candidate_groups.insert(cg);
            }
        }
    }

    // ============================================================
    // PHASE 1: Collect entries (no writes)
    // ============================================================
    std::vector<ShieldEntry> pending_entries;

    for (const auto& cg : candidate_groups) {
        std::string procs_path = cg + "/cgroup.procs";
        std::string procs = trim(read_text(procs_path, 8192));
        if (procs.empty()) {
            LOGD("shield", "group %s has no tasks, skipping", cg.c_str());
            continue;
        }

        // Count PIDs in group
        std::istringstream ss(procs);
        std::string pid_str;
        int pid_count = 0;
        while (ss >> pid_str) pid_count++;
        if (pid_count <= 1) {
            // Not a shared group (or empty), skip
            LOGD("shield", "group %s has %d PID(s), not shared, skipping", cg.c_str(), pid_count);
            continue;
        }

        // Validate: ALL PIDs in group must be valid targets
        if (!cgroup_all_pids_are_valid_targets(procs_path, targets, cfg, whitelist, top_pid, top_uid)) {
            LOGD("shield", "group %s contains invalid PID(s), skipping", cg.c_str());
            continue;
        }

        // This is a shared background group - collect controls to shield
        bool group_has_controls = false;

        // Helper lambda to check and collect a control
        auto collect_control = [&](const std::string& path, const std::string& kind) -> bool {
            if (!exists(path) || !readable(path)) return false;
            long long current = read_int_or(path, -1);
            if (current < 0) return false;
            long long target = 0;
            if (!shield_lower_value(kind, current, target)) return false;
            if (!writable(path)) return false;

            ShieldEntry e;
            e.path = path;
            e.orig_value = std::to_string(current);
            e.target_value = std::to_string(target);
            e.kind = kind;
            e.group = cg; // Use cg from outer scope
            pending_entries.push_back(e);
            return true;
        };

        // CPU v2: cpu.weight
        std::string cpu_weight_path = cg + "/cpu.weight";
        if (collect_control(cpu_weight_path, "cpu.weight")) group_has_controls = true;

        // CPU v1: cpu.shares
        std::string cpu_shares_path = cg + "/cpu.shares";
        if (collect_control(cpu_shares_path, "cpu.shares")) group_has_controls = true;

        // I/O v2: io.weight
        std::string io_weight_path = cg + "/io.weight";
        if (collect_control(io_weight_path, "io.weight")) group_has_controls = true;

        // I/O v1: blkio.weight
        std::string blkio_weight_path = cg + "/blkio.weight";
        if (collect_control(blkio_weight_path, "blkio.weight")) group_has_controls = true;

        // I/O v1: blkio.bfq.weight (if BFQ scheduler)
        std::string bfq_weight_path = cg + "/blkio.bfq.weight";
        if (collect_control(bfq_weight_path, "blkio.bfq.weight")) group_has_controls = true;

        if (!group_has_controls) {
            // No writable controls found for this group - capability absent
            LOGW("shield", "CPU/I/O share controls unsupported for %s", cg.c_str());
        }
    }

    // ============================================================
    // PHASE 2: Write journal (atomically)
    // ============================================================
    if (!pending_entries.empty()) {
        std::ostringstream os;
        for (const auto& e : pending_entries) {
            os << e.path << '\t' << e.orig_value << '\n';
        }
        if (!write_atomic(g_paths.state + "/shield.tsv", os.str())) {
            errors.push_back("cannot persist shield journal");
            return false;
        }
    }

    // ============================================================
    // PHASE 3: Apply entries
    // ============================================================
    std::set<std::string> applied_groups;
    for (const auto& e : pending_entries) {
        if (write_sys_checked(e.path, e.target_value, &errors)) {
            applied_groups.insert(e.group);
            if (g_trace_open) {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_trace.shield_controls++;
            }
            shield_entries.push_back(e); // Add to output for caller
        } else {
            if (g_trace_open) {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_trace.shield_failed++;
            }
        }
    }

    if (g_trace_open) {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_trace.shield_groups = static_cast<int>(applied_groups.size());
        g_trace.shield_supported = (g_trace.shield_controls > 0);
    }

    return true;
}

static bool display_guard_lost(bool force) {
    if (force) return false;
    if (!g_screen_on.load() || !g_proximity_clear.load()) return true;
    if (!g_hw.backlight.empty()) {
        long long brightness = 0;
        if (!read_int(g_hw.backlight, brightness) || brightness <= 0) return true;
    }
    return false;
}

static void full_boost(const std::string& reason, const Config& cfg, bool force = false) {
    LOGI("boost", "full boost start (%s)", reason.c_str());
    std::vector<std::string> errors;
    std::vector<std::string> restore_errors;
    std::vector<FrozenEntry> frozen;
    g_frozen_now.store(0);

    if (!write_boot_marker()) {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = "partial";
        LOGE("boost", "cannot persist boot marker; full boost cancelled");
        return;
    }

    std::vector<std::string> whitelist;
    load_list_file(g_paths.whitelist, whitelist);
    ForegroundInfo fg = detect_foreground();
    if (fg.context != "app" || fg.pid <= 0) {
        LOGW("boost", "foreground changed before full boost; cancelling");
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = "ignored";
        unlink((g_paths.state + "/boot_id").c_str());
        return;
    }
    pid_t top_pid = fg.pid;
    long top_uid = fg.uid;

    // Companion overlay + vibration start first (same T0); both are short and
    // never wait for priority/hardware work or for the APK animation to finish.
    bool overlay_ok = spawn_overlay_trigger(cfg);
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        if (g_trace_open) {
            g_trace.overlay_triggered = cfg.enable_overlay_trigger && overlay_ok;
        }
    }
    trace_phase("overlay", overlay_ok);
    if (cfg.enable_overlay_trigger && !overlay_ok) {
        LOGW("boost", "overlay trigger failed; full boost continues");
    }
    trace_vibration(vibrate(cfg.vibrate_ms));

    // Snapshot every process before changing any priority. A single TSV keeps
    // foreground and background recovery atomic across SIGKILL/restart.
    std::vector<ProcPriorityEntry> proc_entries;
    ProcPriorityEntry fg_entry;
    bool have_fg_entry = snapshot_proc_priority(top_pid, PrioScope::Foreground, fg_entry);
    if (have_fg_entry) proc_entries.push_back(fg_entry);
    else errors.push_back("cannot snapshot foreground priority");
    std::vector<TargetProc> targets = collect_background_targets(cfg, top_pid, top_uid, whitelist);
    for (const auto& t : targets) {
        ProcPriorityEntry e;
        if (snapshot_proc_priority(t.pid, PrioScope::Background, e)) proc_entries.push_back(e);
    }
    bool proc_journaled = !proc_entries.empty() && write_proc_journal(proc_entries);
    if (!proc_entries.empty() && !proc_journaled) {
        errors.push_back("cannot persist process priority journal");
    }

    bool dns_ok = dns_flush();
    bool wifi_boosted = wifi_power_save(true);
    trace_phase("dns", dns_ok);
    trace_phase("wifi", wifi_boosted);

    int reniced = 0;
    if (proc_journaled && have_fg_entry) {
        unsigned long long big = fg_entry.affinity & effective_cpu_mask(top_pid) & g_hw.cpu.big_mask;
        if (apply_proc_priority(fg_entry, big, -5)) reniced++;
        else errors.push_back("foreground priority apply failed");
    }
    if (proc_journaled) {
        for (const auto& e : proc_entries) {
            if (e.scope != PrioScope::Background) continue;
            unsigned long long little = e.affinity & effective_cpu_mask(e.pid) & g_hw.cpu.little_mask;
            if (apply_proc_priority(e, little, 19)) reniced++;
            else errors.push_back("background priority apply failed for pid " + std::to_string(e.pid));
        }
    }

    // Thread-Level UX Affinity (Step 1.1)
    int thread_affinity_applied = 0;
    if (cfg.enable_thread_affinity && proc_journaled && have_fg_entry) {
        std::vector<ProcPriorityEntry> thread_entries;

        // 1a) Active app UI threads: RenderThread, hwuiTask* (main thread already in fg_entry)
        DIR* task_dir = opendir(("/proc/" + std::to_string(top_pid) + "/task").c_str());
        if (task_dir) {
            struct dirent* de;
            while ((de = readdir(task_dir)) != nullptr) {
                const char* n = de->d_name;
                if (n[0] < '0' || n[0] > '9') continue;
                pid_t tid = static_cast<pid_t>(atoi(n));
                if (tid == top_pid) continue;  // Main thread already snapshotted
                std::string comm = trim(read_text("/proc/" + std::to_string(top_pid) + "/task/" + n + "/comm", 64));
                if (!is_ui_thread_comm(comm)) continue;
                unsigned long long start = proc_task_starttime(top_pid, tid);
                if (start == 0) {
                    LOGW("affinity", "skip tid %d (%s): starttime unavailable", tid, comm.c_str());
                    continue;
                }
                cpu_set_t set;
                CPU_ZERO(&set);
                if (sched_getaffinity(tid, sizeof(set), &set) != 0) {
                    LOGW("affinity", "skip tid %d (%s): sched_getaffinity failed", tid, comm.c_str());
                    continue;
                }
                unsigned long long mask = 0;
                for (int cpu = 0; cpu < 64; ++cpu) {
                    if (CPU_ISSET(cpu, &set)) mask |= (1ULL << cpu);
                }
                errno = 0;
                int old_nice = getpriority(PRIO_PROCESS, tid);
                if (old_nice == -1 && errno != 0) {
                    LOGW("affinity", "skip tid %d (%s): getpriority failed", tid, comm.c_str());
                    continue;
                }
                ProcPriorityEntry e;
                e.pid = tid;
                e.start = start;
                e.affinity = mask;
                e.nice = old_nice;
                e.ioprio = -1;
                e.have_ioprio = false;
                e.scope = PrioScope::Foreground;
                e.affinity_only = true;  // Only change affinity, not nice
                thread_entries.push_back(e);
                LOGI("affinity", "collected app thread tid=%d comm=%s mask=%s", tid, comm.c_str(), mask_to_string(mask).c_str());
            }
            closedir(task_dir);
        } else {
            LOGW("affinity", "cannot open /proc/%d/task", top_pid);
        }

        // 1b) surfaceflinger main thread only
        pid_t sf_pid = find_process_by_comm("surfaceflinger");
        if (sf_pid > 0) {
            std::string comm = read_comm(sf_pid);
            if (is_surfaceflinger_main_comm(comm)) {
                unsigned long long start = proc_starttime(sf_pid);
                if (start > 0) {
                    cpu_set_t set;
                    CPU_ZERO(&set);
                    if (sched_getaffinity(sf_pid, sizeof(set), &set) == 0) {
                        unsigned long long mask = 0;
                        for (int cpu = 0; cpu < 64; ++cpu) {
                            if (CPU_ISSET(cpu, &set)) mask |= (1ULL << cpu);
                        }
                        errno = 0;
                        int old_nice = getpriority(PRIO_PROCESS, sf_pid);
                        if (old_nice == -1 && errno != 0) {
                            LOGW("affinity", "skip surfaceflinger tid %d: getpriority failed", sf_pid);
                        } else {
                            ProcPriorityEntry e;
                            e.pid = sf_pid;
                            e.start = start;
                            e.affinity = mask;
                            e.nice = old_nice;
                            e.ioprio = -1;
                            e.have_ioprio = false;
                            e.scope = PrioScope::Foreground;
                            e.affinity_only = true;
                            thread_entries.push_back(e);
                            LOGI("affinity", "collected surfaceflinger main tid=%d mask=%s", sf_pid, mask_to_string(mask).c_str());
                        }
                    }
                }
            }
        } else {
            LOGI("affinity", "surfaceflinger process not found");
        }

        // 1c) system_server InputDispatcher thread only
        pid_t ss_pid = find_process_by_comm("system_server");
        if (ss_pid > 0) {
            DIR* ss_task_dir = opendir(("/proc/" + std::to_string(ss_pid) + "/task").c_str());
            if (ss_task_dir) {
                struct dirent* de;
                bool found = false;
                while ((de = readdir(ss_task_dir)) != nullptr && !found) {
                    const char* n = de->d_name;
                    if (n[0] < '0' || n[0] > '9') continue;
                    pid_t tid = static_cast<pid_t>(atoi(n));
                    std::string comm = trim(read_text("/proc/" + std::to_string(ss_pid) + "/task/" + n + "/comm", 64));
                    if (!is_input_dispatcher_comm(comm)) continue;
                    unsigned long long start = proc_task_starttime(ss_pid, tid);
                    if (start == 0) {
                        LOGW("affinity", "skip tid %d (%s): starttime unavailable", tid, comm.c_str());
                        continue;
                    }
                    cpu_set_t set;
                    CPU_ZERO(&set);
                    if (sched_getaffinity(tid, sizeof(set), &set) != 0) {
                        LOGW("affinity", "skip tid %d (%s): sched_getaffinity failed", tid, comm.c_str());
                        continue;
                    }
                    unsigned long long mask = 0;
                    for (int cpu = 0; cpu < 64; ++cpu) {
                        if (CPU_ISSET(cpu, &set)) mask |= (1ULL << cpu);
                    }
                    errno = 0;
                    int old_nice = getpriority(PRIO_PROCESS, tid);
                    if (old_nice == -1 && errno != 0) {
                        LOGW("affinity", "skip tid %d (%s): getpriority failed", tid, comm.c_str());
                        continue;
                    }
                    ProcPriorityEntry e;
                    e.pid = tid;
                    e.start = start;
                    e.affinity = mask;
                    e.nice = old_nice;
                    e.ioprio = -1;
                    e.have_ioprio = false;
                    e.scope = PrioScope::Foreground;
                    e.affinity_only = true;
                    thread_entries.push_back(e);
                    LOGI("affinity", "collected system_server InputDispatcher tid=%d mask=%s", tid, mask_to_string(mask).c_str());
                    found = true;
                }
                closedir(ss_task_dir);
                if (!found) LOGI("affinity", "InputDispatcher thread not found in system_server");
            }
        } else {
            LOGI("affinity", "system_server process not found");
        }

        // Snapshot and journal thread entries
        if (!thread_entries.empty()) {
            for (const auto& e : thread_entries) proc_entries.push_back(e);
            if (!write_proc_journal(proc_entries)) {
                errors.push_back("cannot persist thread affinity journal");
            } else {
                // Apply thread affinity (big cores only)
                unsigned long long big_mask = g_hw.cpu.big_mask;
                for (const auto& e : thread_entries) {
                    if (proc_starttime(e.pid) != e.start) {
                        LOGW("affinity", "skip apply tid %d: starttime changed", e.pid);
                        continue;
                    }
                    unsigned long long effective = effective_cpu_mask_for_tid(e.pid);
                    unsigned long long big = e.affinity & effective & big_mask;
                    if (big == 0) {
                        LOGW("affinity", "skip tid %d: no big cores in effective mask", e.pid);
                        continue;
                    }
                    if (apply_proc_priority(e, big, e.nice)) {  // nice unchanged due to affinity_only
                        thread_affinity_applied++;
                        LOGI("affinity", "applied big mask=%s to tid %d", mask_to_string(big).c_str(), e.pid);
                    } else {
                        errors.push_back("thread affinity apply failed for tid " + std::to_string(e.pid));
                    }
                }
            }
        }
    }

    trace_phase("thread_affinity", thread_affinity_applied > 0);
    trace_phase("renice", reniced > 0);
    bool cpu_ok = apply_cpu_boost(cfg, errors);
    bool gpu_ok = apply_gpu_boost(cfg, errors);
    bool ra_ok = apply_readahead_boost(cfg, errors);
    trace_phase("cpu", cpu_ok);
    trace_phase("gpu", gpu_ok);
    trace_phase("readahead", ra_ok);
    if (!cpu_ok && !gpu_ok && !ra_ok) {
        LOGW("boost", "no writable hardware boost nodes; continuing with freeze/network");
        errors.push_back("no hardware boost action succeeded");
    }

    // Stune (schedtune) boost (Step 1.3) - apply before freeze
    bool stune_ok = false;
    bool stune_applied = false;
    if (cfg.enable_schedtune && !g_hw.stune.empty()) {
        // Refresh values from filesystem to capture current state (not stale from daemon start)
        if (!refresh_stune_values(g_hw.stune)) {
            LOGW("stune", "no writable stune nodes after refresh, skipping schedtune boost");
        } else if (write_stune_journal(g_hw.stune)) {
            std::string boost_val = std::to_string(cfg.schedtune_boost);
            for (auto& node : g_hw.stune) {
                if (node.w_boost) {
                    if (g_trace_open) {
                        std::lock_guard<std::mutex> lk(g_status_mu);
                        g_trace.stune_before_boost = node.boost_value;
                        g_trace.stune_applied_boost = boost_val;
                    }
                    if (write_sys_checked(node.boost_path, boost_val, &errors)) {
                        stune_applied = true;
                    } else {
                        errors.push_back("stune boost apply failed for " + node.boost_path);
                    }
                }
                if (node.w_prefer_idle) {
                    if (g_trace_open) {
                        std::lock_guard<std::mutex> lk(g_status_mu);
                        g_trace.stune_before_prefer = node.prefer_idle_value;
                        g_trace.stune_applied_prefer = "1";
                    }
                    if (write_sys_checked(node.prefer_idle_path, "1", &errors)) {
                        stune_applied = true;
                    } else {
                        errors.push_back("stune prefer_idle apply failed for " + node.prefer_idle_path);
                    }
                }
            }
            if (g_trace_open) {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_trace.stune_supported = true;
                g_trace.stune_applied = stune_applied;
            }
            stune_ok = stune_applied;
        } else {
            errors.push_back("cannot persist stune journal");
        }
    }
    trace_phase("stune", stune_ok);

    // Touch/Display IRQ Affinity (Step 1.5) - apply strictly before freeze
    bool irq_ok = true;
    if (!cfg.enable_irq_affinity) {
        if (g_trace_open) {
            std::lock_guard<std::mutex> lk(g_status_mu);
            g_trace.irq_supported = false;
            g_trace.irq_applied = false;
        }
    } else {
        std::string interrupts = read_text("/proc/interrupts", 65536);
        if (interrupts.empty()) {
            LOGW("irq", "cannot read /proc/interrupts; skipping irq affinity");
        } else {
            unsigned long long online_mask =
                parse_cpu_mask(trim(read_text("/sys/devices/system/cpu/online", 128)));
            unsigned long long default_mask =
                parse_irq_hex_mask(read_text("/proc/irq/default_smp_affinity", 64));
            struct IrqCandidate {
                long irq;
                std::string name;
                std::string path;
                std::string orig_raw;
                unsigned long long current;
                unsigned long long target;
            };
            std::vector<IrqCandidate> candidates;
            std::istringstream lines(interrupts);
            std::string line;
            while (std::getline(lines, line)) {
                size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string num = trim(line.substr(0, colon));
                if (num.empty()) continue;
                bool digits_only = true;
                for (char c : num) {
                    if (c < '0' || c > '9') {
                        digits_only = false;
                        break;
                    }
                }
                if (!digits_only) continue;
                long irq = strtol(num.c_str(), nullptr, 10);
                if (irq <= 0) continue;
                std::istringstream tokens(line.substr(colon + 1));
                std::string tok, name;
                while (tokens >> tok) name = tok;
                name = trim(name);
                if (name.empty() || !is_touch_display_irq_name(name)) continue;
                std::string path = "/proc/irq/" + std::to_string(irq) + "/smp_affinity";
                std::string raw = trim(read_text(path, 128));
                unsigned long long current = parse_irq_hex_mask(raw);
                if (current == 0 || !writable(path)) continue;
                if (current == g_hw.cpu.big_mask) {
                    LOGD("irq", "skip irq=%ld name=%s: already big", irq, name.c_str());
                    continue;
                }
                if (current != default_mask && current != online_mask) {
                    LOGD("irq", "skip irq=%ld name=%s: custom mask %s", irq, name.c_str(),
                         format_irq_mask_hex(current).c_str());
                    continue;
                }
                unsigned long long target = g_hw.cpu.big_mask & online_mask;
                if (target == 0 || target == current) continue;
                IrqCandidate c;
                c.irq = irq;
                c.name = name;
                c.path = path;
                c.orig_raw = raw;
                c.current = current;
                c.target = target;
                candidates.push_back(c);
            }
            if (candidates.empty()) {
                LOGI("irq", "no unpinned touch/display IRQs to move; skipping");
            } else {
                std::ostringstream jos;
                for (const auto& c : candidates) {
                    jos << c.path << '\t' << c.orig_raw << '\n';
                }
                int applied_count = 0;
                std::string applied_names;
                if (!write_atomic(g_paths.state + "/irq.tsv", jos.str())) {
                    errors.push_back("cannot persist irq journal");
                    irq_ok = false;
                } else {
                    for (const auto& c : candidates) {
                        std::string target_hex = format_irq_mask_hex(c.target);
                        if (!write_sys(c.path, target_hex)) {
                            LOGW("irq", "irq=%d name=%s write failed: %s (skipped)",
                                 static_cast<int>(c.irq), c.name.c_str(), strerror(errno));
                            continue;
                        }
                        std::string readback = trim(read_text(c.path, 64));
                        unsigned long long got = parse_irq_hex_mask(readback);
                        // Some MTK IRQ controllers clamp a multi-CPU mask to a
                        // single CPU; accept any non-empty subset of big cores.
                        if (got == 0 || (got & c.target) != got) {
                            LOGW("irq", "irq=%d name=%s readback mismatch (got=%s want=%s, skipped)",
                                 static_cast<int>(c.irq), c.name.c_str(),
                                 format_irq_mask_hex(got).c_str(), target_hex.c_str());
                            continue;
                        }
                        applied_count++;
                        if (!applied_names.empty()) applied_names += ",";
                        applied_names += c.name;
                        LOGI("irq", "irq=%d name=%s mask=%s -> %s (got=%s)",
                             static_cast<int>(c.irq), c.name.c_str(),
                             format_irq_mask_hex(c.current).c_str(), target_hex.c_str(),
                             format_irq_mask_hex(got).c_str());
                    }
                }
                if (g_trace_open) {
                    std::lock_guard<std::mutex> lk(g_status_mu);
                    g_trace.irq_supported = true;
                    g_trace.irq_applied = applied_count > 0;
                    g_trace.irq_count = applied_count;
                    g_trace.irq_names = applied_names;
                }
            }
        }
    }
    trace_phase("irq", irq_ok);

    const int64_t freeze_started = now_ms();
    bool freezer_ok = freeze_user_processes(cfg, targets, whitelist, top_pid, top_uid, frozen);
    int frozen_count = static_cast<int>(frozen.size());
    g_frozen_now.store(frozen_count);
    trace_phase("freeze", freezer_ok);
    // Trim phase success = no trim failures (or trim disabled)
    bool trim_phase_ok = true;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        trim_phase_ok = (g_trace.trim_failed == 0);
    }
    trace_phase("trim", trim_phase_ok);

    // Shared cgroup Shield (Step 1.4) - apply after freeze attempts
    std::vector<ShieldEntry> shield_entries;
    bool shield_ok = true;
    if (cfg.enable_shield) {
        shield_ok = apply_shared_cgroup_shield(cfg, targets, whitelist, top_pid, top_uid, shield_entries, errors);
    }
    trace_phase("shield", shield_ok);

    trace_set_peak(take_snapshot(fg));
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = "running";
    }

    const int64_t boost_start = now_ms();
    const int64_t cpu_end = boost_start + static_cast<int64_t>(cfg.boost_duration_sec) * 1000;
    const int64_t freeze_end = freeze_started + static_cast<int64_t>(cfg.freeze_duration_sec) * 1000;
    bool hardware_restored = false;
    bool background_restored = false;
    bool hardware_ok = false;
    bool background_ok = false;
    bool context_changed = false;
    int64_t last_context_check = 0;

    auto restore_hardware = [&]() {
        bool ok = restore_stune_journal(restore_errors);  // schedtune restore before others
        ok = restore_irq_journal(restore_errors) && ok;
        ok = restore_cpu_journal(restore_errors) && ok;
        ok = restore_gpu_journal(restore_errors) && ok;
        ok = restore_ra_journal(restore_errors) && ok;
        ok = restore_proc_priorities(PrioScope::Foreground, restore_errors) && ok;
        if (wifi_boosted) ok = restore_wifi_journal(restore_errors) && ok;
        return ok;
    };
    auto restore_background = [&]() {
        bool ok = thaw_all(frozen);
        g_frozen_now.store(static_cast<int>(frozen.size()));
        // shield restore runs after thaw (per spec)
        ok = restore_shield_journal(restore_errors) && ok;
        ok = restore_proc_priorities(PrioScope::Background, restore_errors) && ok;
        return ok;
    };

    while (g_running.load() && (!hardware_restored || !background_restored)) {
        int64_t now = now_ms();
        if (now - last_context_check >= 500) {
            last_context_check = now;
            bool display_lost = display_guard_lost(force);
            ForegroundInfo current = detect_foreground();
            bool fg_changed = current.context != "app" || current.pid != top_pid ||
                              current.uid != top_uid;
            if ((display_lost || fg_changed) && !context_changed) {
                context_changed = true;
                if (display_lost) {
                    LOGW("boost", "screen off or proximity covered; starting early rollback");
                }
                if (fg_changed) {
                    LOGW("boost", "foreground changed; starting early rollback");
                }
            }
        }
        if (!hardware_restored && (context_changed || now >= cpu_end)) {
            hardware_ok = restore_hardware();
            hardware_restored = true;
        }
        if (!background_restored && (context_changed || now >= freeze_end)) {
            background_ok = restore_background();
            background_restored = true;
        }
        if (!hardware_restored || !background_restored) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
    if (!hardware_restored) hardware_ok = restore_hardware();
    if (!background_restored) background_ok = restore_background();

    // Mark stune as restored if hardware restore succeeded and stune was applied
    if (g_trace_open) {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_trace.stune_restored = hardware_ok && g_trace.stune_applied;
        g_trace.shield_restored = background_ok && g_trace.shield_supported;
        g_trace.irq_restored = hardware_ok && g_trace.irq_applied;
    }

    for (const auto& e : errors) LOGW("boost", "%s", e.c_str());
    bool restore_ok = hardware_ok && background_ok && restore_errors.empty();
    if (restore_ok) restore_ok = remove_file_checked(g_paths.state + "/boot_id");
    bool boost_ok = restore_ok && errors.empty();
    trace_phase("restore", restore_ok);
    trace_set_actions(frozen_count, reniced, 0);
    g_journal_dirty.store(!restore_ok);
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_result = boost_ok ? "ok" : "partial";
    }
    if (restore_ok) {
        LOGI("boost", "full boost restore complete; result=%s", boost_ok ? "ok" : "partial");
    } else {
        for (const auto& e : restore_errors) LOGE("restore", "%s", e.c_str());
        LOGE("boost", "full boost completed with restore errors; journal kept");
    }
    (void)freezer_ok;
}

enum class BoostPlan { Ignore, Minimal, Network, Full };

static const char* plan_name(BoostPlan p) {
    switch (p) {
        case BoostPlan::Ignore: return "ignore";
        case BoostPlan::Minimal: return "minimal";
        case BoostPlan::Network: return "network";
        case BoostPlan::Full: return "full";
    }
    return "none";
}

static BoostPlan decide_plan(const ForegroundInfo& fg, bool manual, double pressure_cpu,
                             double pressure_mem, const Config& cfg) {
    // Only a foreground user app may be boosted automatically.
    if (fg.context != "app") return manual ? BoostPlan::Minimal : BoostPlan::Ignore;
    if (cfg.pressure_gate && !manual && pressure_cpu >= 0.0 && pressure_mem >= 0.0 &&
        pressure_cpu < cfg.pressure_cpu_max && pressure_mem < cfg.pressure_mem_max) {
        return BoostPlan::Network;
    }
    return BoostPlan::Full;
}

struct PlanDecision {
    BoostPlan plan = BoostPlan::Full;
    ForegroundInfo fg;
    pid_t top_pid = 0;
    long top_uid = -1;
    bool desktop = false;
    double pressure_cpu = -1.0;
    double pressure_mem = -1.0;
    std::string ident;
    std::string context = "unknown";
};

static PlanDecision choose_plan(bool manual) {
    Config cfg = config_copy();
    PlanDecision d;
    d.fg = detect_foreground();
    d.top_pid = d.fg.pid;
    d.top_uid = d.fg.uid;
    d.ident = d.fg.ident;
    d.context = d.fg.context;
    d.desktop = d.fg.context != "app";
    d.pressure_cpu = pressure_avg10("/proc/pressure/cpu");
    d.pressure_mem = pressure_avg10("/proc/pressure/memory");
    d.plan = decide_plan(d.fg, manual, d.pressure_cpu, d.pressure_mem, cfg);
    return d;
}

static void execute_boost(const std::string& reason, bool manual, bool force = false) {
    Config cfg = config_copy();
    PlanDecision d = choose_plan(manual);
    if (!trace_is_open())
        trace_start(reason == "manual" ? "manual" : "shake", cfg.detector_profile, {});
    trace_set_foreground(d.fg, plan_name(d.plan), d.pressure_cpu, d.pressure_mem);
    Snapshot snap_before = take_snapshot(d.fg);
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        g_last_reason = reason;
        g_last_plan = plan_name(d.plan);
        g_last_context = d.context;
    }
    if (manual && d.plan == BoostPlan::Full && !force &&
        (!g_screen_on.load() || !g_proximity_clear.load())) {
        DECISION("SHAKE_IGNORED", "manual full blocked: screen off or proximity covered");
        LOGW("boost", "manual full boost blocked: screen off or proximity covered "
                      "(CLI test may use --force)");
        {
            std::lock_guard<std::mutex> lk(g_status_mu);
            g_last_result = "suppressed";
        }
        trace_finish("suppressed", "manual full requires screen on and proximity clear");
        return;
    }
    if (d.plan == BoostPlan::Ignore) {
        DECISION("SHAKE_IGNORED", "system context");
        LOGI("boost", "ignored: no foreground user app (context=%s ident=%s)", d.context.c_str(),
             d.ident.c_str());
        {
            std::lock_guard<std::mutex> lk(g_status_mu);
            g_last_result = "ignored";
        }
        trace_finish("ignored", "system context");
        return;
    }
    DECISION("CONTEXT", "top_pid=%d uid=%ld oom=%lld desktop=%d context=%s source=%s ident=%s",
             d.top_pid, d.top_uid, d.fg.oom, d.desktop ? 1 : 0, d.context.c_str(),
             d.fg.source.c_str(), d.ident.c_str());
    DECISION("PSI", "cpu=%.2f memory=%.2f gate=%d manual=%d plan=%s",
             d.pressure_cpu, d.pressure_mem, cfg.pressure_gate ? 1 : 0,
             manual ? 1 : 0, plan_name(d.plan));
    LOGI("boost", "plan=%s reason=%s context=%s psi(cpu=%.2f mem=%.2f) manual=%d",
         plan_name(d.plan), reason.c_str(), d.context.c_str(),
         d.pressure_cpu, d.pressure_mem, manual ? 1 : 0);
    switch (d.plan) {
        case BoostPlan::Minimal:
            minimal_boost(reason, cfg);
            break;
        case BoostPlan::Network:
            network_boost(reason, cfg);
            break;
        case BoostPlan::Full:
            full_boost(reason, cfg, force);
            break;
        case BoostPlan::Ignore:
            break;
    }
    Snapshot snap_after = take_snapshot(d.fg);
    trace_set_snapshots(snap_before, snap_after);
    std::string detail;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        detail = g_last_result;
    }
    const char* result = "boosted";
    if (detail == "network_partial" || detail == "partial") result = "partial";
    else if (detail == "journal_dirty" || detail == "ignored") result = detail.c_str();
    trace_finish(result, detail);
}

static std::string foreground_json() {
    ForegroundInfo fg = detect_foreground();
    std::ostringstream os;
    os << "{\"pid\":" << fg.pid << ",\"uid\":" << fg.uid << ",\"oom\":" << fg.oom
       << ",\"context\":\"" << json_escape(fg.context) << "\",\"comm\":\""
       << json_escape(fg.comm) << "\",\"cmd\":\"" << json_escape(fg.cmd)
       << "\",\"source\":\"" << json_escape(fg.source) << "\"}";
    return os.str();
}

static std::string trace_status_json() {
    BoostTrace t;
    bool open = false;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        t = g_trace;
        open = g_trace_open;
    }
    std::ostringstream os;
    os << "{\"id\":" << t.id << ",\"open\":" << trace_bool(open)
       << ",\"trigger\":\"" << json_escape(t.trigger) << "\",\"result\":\""
       << json_escape(t.result) << "\",\"detail\":\"" << json_escape(t.detail)
       << "\",\"plan\":\"" << json_escape(t.plan) << "\",\"profile\":\""
       << json_escape(t.profile) << "\",\"context\":\"" << json_escape(t.context)
       << "\",\"vibration\":{\"attempted\":" << trace_bool(t.vib.attempted)
       << ",\"ok\":" << trace_bool(t.vib.ok) << ",\"ms\":" << t.vib.ms
       << ",\"method\":\"" << json_escape(t.vib.method) << "\",\"fallback\":"
       << trace_bool(t.vib.fallback)
       << "},\"ioprio\":{\"applied\":" << trace_bool(t.ioprio_applied)
       << ",\"note\":\"" << json_escape(t.ioprio_note) << "\"}"
       << ",\"duration_ms\":" << t.duration_ms << "}";
    return os.str();
}

static std::string status_json() {
    Config cfg = config_copy();
    int64_t now = now_ms();
    int64_t last = g_last_boost_ms.load();
    int cooldown_left = 0;
    if (last > 0) {
        int64_t left = static_cast<int64_t>(cfg.cooldown_sec) * 1000 - (now - last);
        cooldown_left = left > 0 ? static_cast<int>(left / 1000) : 0;
    }
    std::string last_reason, last_plan, last_result, last_context;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        last_reason = g_last_reason;
        last_plan = g_last_plan;
        last_result = g_last_result;
        last_context = g_last_context;
    }
    std::ostringstream os;
    os << "{";
    os << "\"version\":\"" << kVersion << "\",";
    os << "\"version_code\":" << kVersionCode << ",";
    os << "\"running\":" << (g_running.load() ? "true" : "false") << ",";
    os << "\"pid\":" << getpid() << ",";
    os << "\"uptime_ms\":" << (g_started_ms > 0 ? now - g_started_ms : 0) << ",";
    os << "\"log\":\"" << json_escape(g_paths.module_logs + "/daemon.log") << "\",";
    std::string sensor_backend;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        sensor_backend = g_sensor_backend;
    }
    os << "\"sensor\":{\"backend\":\"" << json_escape(sensor_backend)
       << "\",\"hz\":" << cfg.sample_hz << "},";

    os << "\"hardware\":{";
    os << "\"cpu\":{\"supported\":" << (g_hw.cpu.supported ? "true" : "false")
       << ",\"method\":\"" << json_escape(g_hw.cpu.method)
       << "\",\"big_mask\":\"" << g_hw.cpu.big_mask_str
       << "\",\"little_mask\":\"" << g_hw.cpu.little_mask_str
       << "\",\"max_freq\":" << g_hw.cpu.max_freq << ",\"policies\":[";
    for (size_t i = 0; i < g_hw.cpu.policies.size(); ++i) {
        const auto& p = g_hw.cpu.policies[i];
        if (i) os << ",";
        os << "{\"dir\":\"" << json_escape(p.dir) << "\",\"big\":"
           << (p.big ? "true" : "false") << ",\"max_freq\":" << p.max_freq
           << ",\"capacity\":" << p.capacity << ",\"governor\":\""
           << json_escape(p.governor) << "\",\"writable_min\":"
           << (p.w_min ? "true" : "false") << ",\"writable_max\":"
           << (p.w_max ? "true" : "false") << ",\"writable_gov\":"
           << (p.w_gov ? "true" : "false") << "}";
    }
    os << "]},";
    os << "\"gpu\":{\"supported\":" << (g_hw.gpu.supported ? "true" : "false")
       << ",\"kind\":\"" << json_escape(g_hw.gpu.kind) << "\",\"dir\":\""
       << json_escape(g_hw.gpu.dir) << "\",\"max_freq\":" << g_hw.gpu.max_freq
       << ",\"governor\":\"" << json_escape(g_hw.gpu.governor) << "\"},";
    os << "\"storage\":[";
    for (size_t i = 0; i < g_hw.storage.size(); ++i) {
        if (i) os << ",";
        os << "{\"name\":\"" << json_escape(g_hw.storage[i].name)
           << "\",\"read_ahead_kb\":" << g_hw.storage[i].read_ahead
           << ",\"writable\":" << (g_hw.storage[i].writable ? "true" : "false") << "}";
    }
    os << "],";
    os << "\"backlight\":\"" << json_escape(g_hw.backlight) << "\",";
    os << "\"vibrator\":\"" << json_escape(g_hw.vibrator) << "\","
       << "\"vibrator_kind\":\""
       << (g_hw.vib.leds ? "leds" : (g_hw.vib.timed ? "timed" : (g_hw.vib.use_cmd ? "cmd" : "none")))
       << "\",";
    os << "\"wifi\":\"" << json_escape(g_hw.wifi) << "\",";
    os << "\"cgroup\":\"" << json_escape(g_hw.cgroup) << "\",";
    os << "\"pressure\":{\"cpu_some_avg10\":" << format_double(g_hw.pressure_cpu, 2)
       << ",\"memory_some_avg10\":" << format_double(g_hw.pressure_mem, 2) << "},";
    os << "\"top_app\":\"" << json_escape(g_hw.top_app) << "\"";
    os << "},";

    os << "\"boost\":{\"active\":" << (g_boost_active.load() ? "true" : "false")
       << ",\"last_reason\":\"" << json_escape(last_reason)
       << "\",\"last_plan\":\"" << json_escape(last_plan)
       << "\",\"last_result\":\"" << json_escape(last_result)
       << "\",\"last_boost_ms\":" << last
       << ",\"cooldown_remaining_sec\":" << cooldown_left
       << ",\"frozen_now\":" << g_frozen_now.load()
       << ",\"journal_dirty\":" << (g_journal_dirty.load() ? "true" : "false")
       << ",\"duration_sec\":" << cfg.boost_duration_sec
       << ",\"freeze_duration_sec\":" << cfg.freeze_duration_sec
       << ",\"context\":\"" << json_escape(last_context) << "\"},";
    os << "\"config\":{\"shake_threshold_g\":" << format_double(cfg.shake_threshold_g, 2)
       << ",\"strong_single_peak_g\":" << format_double(cfg.strong_single_peak_g, 2)
       << ",\"enable_single_peak\":" << trace_bool(cfg.enable_single_peak)
       << ",\"enable_freeze\":" << trace_bool(cfg.enable_freeze)
       << ",\"detector_profile\":\"" << json_escape(cfg.detector_profile) << "\""
       << ",\"strict_threshold_g\":" << format_double(cfg.strict_threshold_g, 2)
       << ",\"window_ms\":" << cfg.window_ms
       << ",\"settle_ms\":" << cfg.settle_ms
       << ",\"pending_timeout_ms\":" << cfg.pending_timeout_ms
       << ",\"cooldown_sec\":" << cfg.cooldown_sec
       << ",\"read_ahead_kb\":" << cfg.read_ahead_kb
       << ",\"vibrate_ms\":" << cfg.vibrate_ms << "},";
    os << "\"trace\":" << trace_status_json() << ",";
    os << "\"stats\":{\"samples\":" << g_stat_samples.load()
       << ",\"triggers\":" << g_stat_triggers.load()
       << ",\"shake_detected\":" << g_stat_shake_ok.load()
       << ",\"shake_rejected\":" << g_stat_shake_rej.load()
       << ",\"context\":\"" << json_escape(last_context) << "\""
       << ",\"rejected_cooldown\":" << g_rej_cooldown.load()
       << ",\"rejected_screen\":" << g_rej_screen.load()
       << ",\"rejected_proximity\":" << g_rej_proximity.load()
       << ",\"rejected_calib\":" << g_rej_calib.load()
       << ",\"rejected_antiwalk\":" << g_rej_antiwalk.load()
       << ",\"rejected_other\":" << g_rej_other.load() << "}";
    os << "}";
    return os.str();
}

static void write_status() {
    write_atomic(g_paths.state + "/status.json", status_json() + "\n");
}

// ---------------------------------------------------------------------------
// Daemon
// ---------------------------------------------------------------------------

class Daemon {
  public:
    Daemon() = default;
    ~Daemon() { stop_worker(); }

    int run() {
        g_started_ms = now_ms();
        if (!write_sys("/proc/self/oom_score_adj", "-1000")) {
            LOGW("daemon", "cannot protect daemon oom_score_adj");
        }
        mkdir_p(g_paths.runtime);
        mkdir_p(g_paths.state);
        mkdir_p(g_paths.module_logs);
        chmod(g_paths.runtime.c_str(), 0700);
        chmod(g_paths.state.c_str(), 0700);
        chmod(g_paths.module_logs.c_str(), 0700);

        g_hw = discover_hardware();
        log_hardware();

        if (!restore_all()) {
            g_journal_dirty.store(true);
        }
        write_status();

        if (!open_sensor()) {
            LOGW("sensor", "no accelerometer backend; manual boost still works");
        }

        if (!setup_signals()) return 1;
        if (!setup_epoll()) return 1;
        adapt_timer_interval();

        // The worker is created before MCL_FUTURE: locking future pages on a
        // memory-constrained device would otherwise make thread stack
        // allocation fail with EAGAIN.
        try {
            start_worker();
        } catch (const std::exception& e) {
            LOGE("daemon", "cannot start boost worker: %s", e.what());
            return 1;
        }
        if (mlockall(MCL_CURRENT) != 0) {
            LOGW("daemon", "mlockall(MCL_CURRENT) failed: %s", strerror(errno));
        } else {
            LOGI("daemon", "current pages locked with mlockall");
        }
        // Keep ordinary CFS scheduling: an RT main thread (SCHED_FIFO) can
        // starve the whole system, and status/log writes must not run in RT.
        errno = 0;
        if (setpriority(PRIO_PROCESS, 0, -5) == 0) {
            LOGI("daemon", "main thread runs with ordinary scheduling, nice -5");
        } else {
            LOGW("daemon", "nice -5 unavailable (%s); running at normal priority", strerror(errno));
        }
        LOGI("daemon", "started pid=%d version=%s cooldown=%ds threshold=%.1fg",
             getpid(), kVersion, config_copy().cooldown_sec, config_copy().shake_threshold_g);

        int64_t last_status = 0;
        int64_t last_restore_try = 0;
        int64_t last_sensor_scan = now_ms();
        int64_t last_decision_log = 0;

        while (g_running.load()) {
            struct epoll_event events[16];
            int n = epoll_wait(epfd_.get(), events, 16, 1000);
            if (n < 0) {
                if (errno == EINTR) continue;
                LOGE("daemon", "epoll_wait: %s", strerror(errno));
                break;
            }
            for (int i = 0; i < n; ++i) {
                int fd = events[i].data.fd;
                if (fd == sfd_.get()) {
                    handle_signal();
                } else if (fd == tfd_.get()) {
                    uint64_t exp = 0;
                    while (read(tfd_.get(), &exp, sizeof(exp)) == sizeof(exp)) {}
                } else if (fd == ifd_.get()) {
                    char buf[4096];
                    while (read(ifd_.get(), buf, sizeof(buf)) > 0) {}
                    if (sensor_.uses_epoll()) {
                        LOGI("sensor", "input device change; reopening accelerometer");
                        open_sensor();
                        rebuild_epoll();
                    } else {
                        LOGD("sensor", "ignoring /dev/input change for %s backend",
                             sensor_.backend().c_str());
                    }
                } else if (fd == sensor_.accel_fd()) {
                    bool lost = (events[i].events & (EPOLLHUP | EPOLLERR)) != 0;
                    if (!lost) lost = !sensor_.read_events();
                    if (lost) {
                        LOGW("sensor", "evdev device lost; will reopen");
                        sensor_.reopen_later();
                        rebuild_epoll();
                        last_sensor_scan = now_ms();
                    }
                } else if (fd == sensor_.prox_fd()) {
                    bool lost = (events[i].events & (EPOLLHUP | EPOLLERR)) != 0;
                    if (!lost) lost = !sensor_.read_prox_events();
                    if (lost) {
                        LOGW("sensor", "proximity evdev device lost; will reopen");
                        sensor_.reopen_later();
                        rebuild_epoll();
                        last_sensor_scan = now_ms();
                    }
                }
            }

            int64_t now = now_ms();
            adapt_timer_interval();
            Config loop_cfg = config_copy();
            int64_t last_boost = g_last_boost_ms.load();
            bool cooling_down = last_boost > 0 &&
                now - last_boost < static_cast<int64_t>(loop_cfg.cooldown_sec) * 1000;
            bool loop_screen_on = screen_on_cached();
            if (sensor_.polled() && !cooling_down) {
                int hz = loop_cfg.sample_hz > 0 ? loop_cfg.sample_hz : 30;
                int64_t interval = loop_screen_on ? ((1000 + hz - 1) / hz) : 500;
                if (interval < 10) interval = 10;
                if (now - last_poll_ms_ >= interval) {
                    sensor_.poll();
                    last_poll_ms_ = now;
                }
            }
            g_screen_on.store(loop_screen_on);
            g_proximity_clear.store(!sensor_.prox_near());

            RawSample s;
            while (sensor_.pop_sample(s)) handle_sample(s.t, s.x, s.y, s.z);

            std::string why;
            auto r = detector_.tick(now, why);
            if (r == ShakeDetector::Result::Trigger) {
                if (!screen_on_cached() || sensor_.prox_near() || !sensor_.calibrated()) {
                    detector_.reset();
                } else if (!cooling_down) {
                    DetectorSnapshot snap;
                    snap.g = detector_.last_peak_g();
                    snap.gap_ms = detector_.last_peak_gap_ms();
                    snap.peaks = detector_.peak_count();
                    dispatch_detected_shake(loop_cfg, snap);
                }
            } else if (r == ShakeDetector::Result::Reject) {
                g_rej_antiwalk.fetch_add(1);
                g_stat_shake_rej.fetch_add(1);
                if (now - last_decision_log > 1000) {
                    last_decision_log = now;
                    DECISION("SHAKE_REJECT", "reason=%s profile=%s peaks=%d lin=[%s]", why.c_str(),
                             loop_cfg.detector_profile.c_str(),
                             detector_.reject_peak_count(),
                             detector_.reject_peak_lins_str().c_str());
                }
                if (!g_boost_active.load() && !trace_is_open()) {
                    DetectorSnapshot snap;
                    snap.g = detector_.reject_peak_g();
                    snap.gap_ms = detector_.last_peak_gap_ms();
                    snap.peaks = detector_.reject_peak_count();
                    trace_start("shake", loop_cfg.detector_profile, snap);
                    trace_set_filters(true, true, true, true, false);
                    trace_finish("rejected", why);
                }
            }

            if (g_journal_dirty.load() && now - last_restore_try > 5000) {
                last_restore_try = now;
                if (restore_all()) {
                    g_journal_dirty.store(false);
                    LOGI("restore", "deferred recovery completed; boosts re-enabled");
                }
            }

            int status_interval = screen_on_cached() ? 2000 : 5000;
            if (now - last_status >= status_interval) {
                last_status = now;
                write_status();
            }
            if (sensor_.backend() == "none" && now - last_sensor_scan > 5000) {
                last_sensor_scan = now;
                if (open_sensor()) rebuild_epoll();
            }
        }

        LOGI("daemon", "shutdown requested");
        g_running.store(false);
        stop_worker();
        if (g_boost_active.load()) {
            // The worker restores on its own; if it is stuck, force journal
            // recovery so a process is never left frozen silently.
            restore_all();
        }
        if (sensor_.accel_fd() || sensor_.prox_fd()) sensor_.close();
        write_status();
        unlink(g_paths.pidfile.c_str());
        int exit_code = external_stop_ ? 143 : 0;
        LOGI("daemon", "stopped rc=%d", exit_code);
        return exit_code;
    }

  private:
    void adapt_timer_interval() {
        int wanted = 500;
        if (screen_on_cached()) {
            Config cfg = config_copy();
            int hz = cfg.sample_hz > 0 ? cfg.sample_hz : 30;
            int poll_ms = (1000 + hz - 1) / hz;
            if (poll_ms < 10) poll_ms = 10;
            wanted = poll_ms < 50 ? poll_ms : 50;
        }
        if (wanted == timer_interval_ms_ || tfd_.get() < 0) return;
        struct itimerspec its {};
        its.it_value.tv_sec = wanted / 1000;
        its.it_value.tv_nsec = static_cast<long>(wanted % 1000) * 1000000L;
        its.it_interval = its.it_value;
        if (timerfd_settime(tfd_.get(), 0, &its, nullptr) == 0) {
            timer_interval_ms_ = wanted;
        }
    }

    bool screen_on_cached() {
        int64_t now = now_ms();
        if (last_screen_ms_ == 0 || now - last_screen_ms_ >= 250) {
            last_screen_ms_ = now;
            if (g_hw.backlight.empty()) {
                screen_on_ = false;
                screen_known_ = false;
                if (!screen_warned_) {
                    LOGW("hw", "backlight node not found; auto-shake disabled (fail-safe)");
                    screen_warned_ = true;
                }
            } else {
                long long brightness = 0;
                if (read_int(g_hw.backlight, brightness)) {
                    screen_on_ = brightness > 0;
                    screen_known_ = true;
                    screen_warned_ = false;
                } else {
                    screen_on_ = false;
                    screen_known_ = false;
                    if (!screen_warned_ || now - last_screen_warn_ms_ >= 30000) {
                        LOGW("hw", "backlight read failed (%s); treating screen as off (fail-safe)",
                             g_hw.backlight.c_str());
                        screen_warned_ = true;
                        last_screen_warn_ms_ = now;
                    }
                }
            }
        }
        return screen_on_;
    }

    void log_hardware() {
        LOGI("hw", "CPU method=%s big=%s little=%s max=%lld",
             g_hw.cpu.method.c_str(), g_hw.cpu.big_mask_str.c_str(),
             g_hw.cpu.little_mask_str.c_str(), g_hw.cpu.max_freq);
        for (const auto& p : g_hw.cpu.policies) {
            LOGI("hw", "policy %s mask=%s big=%d cap=%lld max=%lld w(min/max/gov)=%d/%d/%d",
                 p.dir.c_str(), mask_to_string(p.mask).c_str(), p.big ? 1 : 0, p.capacity,
                 p.max_freq, p.w_min ? 1 : 0, p.w_max ? 1 : 0, p.w_gov ? 1 : 0);
        }
        LOGI("hw", "GPU supported=%d kind=%s max=%lld", g_hw.gpu.supported ? 1 : 0,
             g_hw.gpu.kind.c_str(), g_hw.gpu.max_freq);
        LOGI("hw", "storage=%zu backlight=%s vibrator=%s wifi=%s cgroup=%s",
             g_hw.storage.size(), g_hw.backlight.c_str(), g_hw.vibrator.c_str(),
             g_hw.wifi.c_str(), g_hw.cgroup.c_str());
        int dram_nodes = 0;
        if (exists("/proc/perfmgr/boost_ctrl/dram_ctrl/ddr")) dram_nodes++;
        if (exists("/proc/perfmgr/boost_ctrl/dram_ctrl/dram")) dram_nodes++;
        LOGI("hw", "perfmgr found=%s mode=log_only gaming_mode=%s dram_nodes=%d",
             exists("/proc/perfmgr") ? "/proc/perfmgr" : "absent",
             exists("/proc/perfmgr/gaming_mode") ? "present" : "absent", dram_nodes);
    }

    bool open_sensor() {
        Config cfg = config_copy();
        bool ok = sensor_.open(cfg.sensor_backend);
        std::string backend = ok ? sensor_.backend() : "none";
        if (!ok || backend.empty() || backend == "none") {
            {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_sensor_backend = "none";
            }
            LOGW("sensor", "accelerometer not found (backend=%s)", cfg.sensor_backend.c_str());
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(g_status_mu);
            g_sensor_backend = backend;
        }
        detector_.reset();
        LOGI("sensor", "backend=%s", backend.c_str());
        return true;
    }

    bool setup_signals() {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGHUP);
        sigaddset(&mask, SIGUSR1);
        if (pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
            LOGE("daemon", "pthread_sigmask failed");
            return false;
        }
        int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (fd < 0) {
            LOGE("daemon", "signalfd failed: %s", strerror(errno));
            return false;
        }
        sfd_.reset(fd);

        int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (tfd < 0) {
            LOGE("daemon", "timerfd_create failed: %s", strerror(errno));
            return false;
        }
        tfd_.reset(tfd);
        struct itimerspec its {};
        its.it_value.tv_nsec = 50 * 1000000;
        its.it_interval.tv_nsec = 50 * 1000000;
        timerfd_settime(tfd_.get(), 0, &its, nullptr);

        int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (ifd < 0) {
            LOGE("daemon", "inotify_init1 failed: %s", strerror(errno));
            return false;
        }
        ifd_.reset(ifd);
        inotify_add_watch(ifd_.get(), "/dev/input", IN_CREATE | IN_DELETE | IN_ATTRIB | IN_MOVE);
        return true;
    }

    bool setup_epoll() {
        int ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0) {
            LOGE("daemon", "epoll_create1 failed: %s", strerror(errno));
            return false;
        }
        epfd_.reset(ep);
        return rebuild_epoll();
    }

    bool rebuild_epoll() {
        int ep = epfd_.get();
        if (ep < 0) return false;
        struct epoll_event ev {};
        auto add = [&](int fd) {
            if (fd < 0) return;
            ev.events = EPOLLIN;
            ev.data.fd = fd;
            epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
        };
        // A fresh epoll instance avoids stale fd registrations after reopen.
        epfd_.reset(epoll_create1(EPOLL_CLOEXEC));
        ep = epfd_.get();
        if (ep < 0) return false;
        add(sfd_.get());
        add(tfd_.get());
        add(ifd_.get());
        if (sensor_.uses_epoll()) {
            add(sensor_.accel_fd());
            add(sensor_.prox_fd());
        }
        return true;
    }

    void handle_signal() {
        struct signalfd_siginfo si {};
        while (read(sfd_.get(), &si, sizeof(si)) == static_cast<ssize_t>(sizeof(si))) {
            if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                if (!stop_requested_) {
                    stop_requested_ = true;
                    std::string marker = g_paths.runtime + "/stop.requested";
                    if (access(marker.c_str(), F_OK) == 0) {
                        unlink(marker.c_str());
                        external_stop_ = false;
                        LOGI("daemon", "signal %d: intentional stop (marker consumed)",
                             si.ssi_signo);
                    } else {
                        external_stop_ = true;
                        LOGI("daemon", "signal %d: external stop requested", si.ssi_signo);
                    }
                }
                g_running.store(false);
            } else if (si.ssi_signo == SIGHUP) {
                LOGI("daemon", "SIGHUP: reloading configuration");
                load_config();
                detector_ = ShakeDetector(config_copy());
                write_status();
            } else if (si.ssi_signo == SIGUSR1) {
                LOGI("daemon", "SIGUSR1: manual test boost");
                trigger_boost("manual", true);
            }
        }
    }

    void handle_sample(int64_t t, double x, double y, double z) {
        // Rule 1 and always the first check: hard cooldown, before any math.
        int64_t last = g_last_boost_ms.load(std::memory_order_relaxed);
        if (last > 0 &&
            t - last < static_cast<int64_t>(g_cooldown_sec.load(std::memory_order_relaxed)) * 1000) {
            g_rej_cooldown.fetch_add(1);
            return;
        }
        g_stat_samples.fetch_add(1);
        Config cfg = config_copy();

        if (!screen_on_cached()) {
            g_rej_screen.fetch_add(1);
            if (screen_logged_on_) {
                screen_logged_on_ = false;
                DECISION("SCREEN_OFF", "brightness=0");
            }
            return;
        }
        if (!screen_logged_on_) {
            screen_logged_on_ = true;
            DECISION("SCREEN_ON", "brightness>0");
        }
        if (sensor_.prox_near()) {
            g_rej_proximity.fetch_add(1);
            if (t - last_prox_log_ms_ >= 5000) {
                last_prox_log_ms_ = t;
                if (sensor_.prox_present() && !sensor_.prox_known()) {
                    DECISION("PROXIMITY", "proximity state unavailable (fail-safe blocked)");
                } else {
                    DECISION("PROXIMITY", "sensor reports near");
                }
            }
            return;
        }
        if (!sensor_.calibrated()) {
            g_rej_calib.fetch_add(1);
            if (t - last_calib_log_ms_ >= 5000) {
                last_calib_log_ms_ = t;
                DECISION("CALIB", "waiting for accelerometer calibration");
            }
            return;
        }

        std::string why;
        auto r = detector_.feed(t, x, y, z, why);
        if (r == ShakeDetector::Result::Trigger) {
            DetectorSnapshot snap;
            snap.g = detector_.last_peak_g();
            snap.gap_ms = detector_.last_peak_gap_ms();
            snap.peaks = detector_.peak_count();
            dispatch_detected_shake(cfg, snap);
        } else if (r == ShakeDetector::Result::Reject) {
            g_rej_antiwalk.fetch_add(1);
            g_stat_shake_rej.fetch_add(1);
            if (t - last_reject_log_ms_ >= 1000) {
                last_reject_log_ms_ = t;
                DECISION("SHAKE_REJECT", "reason=%s profile=%s peaks=%d lin=[%s]", why.c_str(),
                         cfg.detector_profile.c_str(), detector_.reject_peak_count(),
                         detector_.reject_peak_lins_str().c_str());
            }
            if (!g_boost_active.load() && !trace_is_open()) {
                DetectorSnapshot snap;
                snap.g = detector_.reject_peak_g();
                snap.gap_ms = detector_.last_peak_gap_ms();
                snap.peaks = detector_.reject_peak_count();
                trace_start("shake", cfg.detector_profile, snap);
                trace_set_filters(true, true, true, true, false);
                trace_finish("rejected", why);
            }
        }
    }

    // Shared by the sample path and the tick path: check active/journal/context
    // before opening a new trace, and never count ignored contexts as triggers.
    void dispatch_detected_shake(const Config& cfg, const DetectorSnapshot& snap) {
        if (g_boost_active.load()) {
            DECISION("BUSY", "boost already active");
            return;
        }
        g_stat_shake_ok.fetch_add(1);
        PlanDecision pre = choose_plan(false);
        // The forbidden contexts are ignored before any boost or vibration.
        if (pre.plan == BoostPlan::Ignore) {
            if (!trace_is_open()) {
                trace_start("shake", cfg.detector_profile, snap);
                trace_set_filters(true, true, true, true, false);
                trace_set_foreground(pre.fg, plan_name(pre.plan), pre.pressure_cpu, pre.pressure_mem);
                trace_finish("ignored", "system context");
            }
            {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_last_context = pre.context;
            }
            DECISION("SHAKE_IGNORED", "system context");
            LOGI("shake", "ignored: context=%s ident=%s", pre.context.c_str(), pre.ident.c_str());
            return;
        }
        if (g_journal_dirty.load()) {
            LOGE("boost", "request rejected: journal is dirty, recovery required");
            {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_last_result = "journal_dirty";
                g_last_context = pre.context;
            }
            if (!trace_is_open()) {
                trace_start("shake", cfg.detector_profile, snap);
                trace_set_filters(true, true, true, true, false);
                trace_set_foreground(pre.fg, plan_name(pre.plan), pre.pressure_cpu, pre.pressure_mem);
                trace_finish("suppressed", "journal dirty");
            }
            return;
        }
        trace_start("shake", cfg.detector_profile, snap);
        trace_set_filters(true, true, true, true, false);
        trace_set_foreground(pre.fg, plan_name(pre.plan), pre.pressure_cpu, pre.pressure_mem);
        DECISION("SHAKE", "g=%.2f gap=%lld profile=%s", snap.g, snap.gap_ms,
                 cfg.detector_profile.c_str());
        trigger_boost("shake", false);
    }

    void trigger_boost(const std::string& reason, bool manual) {
        Config cfg = config_copy();
        if (g_boost_active.load()) {
            DECISION("BUSY", "boost already active");
            return;
        }
        if (g_journal_dirty.load()) {
            LOGE("boost", "request rejected: journal is dirty, recovery required");
            {
                std::lock_guard<std::mutex> lk(g_status_mu);
                g_last_result = "journal_dirty";
            }
            if (!trace_is_open())
                trace_start(manual ? "manual" : "shake", cfg.detector_profile, {});
            trace_finish("suppressed", "journal dirty");
            return;
        }
        if (manual) {
            int64_t last = g_last_boost_ms.load();
            if (last > 0 && now_ms() - last < 2000) {
                DECISION("BUSY", "manual boost throttled");
                if (trace_is_open()) trace_finish("suppressed", "manual throttle");
                return;
            }
            PlanDecision pre = choose_plan(true);
            if (pre.plan == BoostPlan::Full &&
                (!g_screen_on.load() || !g_proximity_clear.load())) {
                trace_start("manual", cfg.detector_profile, {});
                trace_set_foreground(pre.fg, plan_name(pre.plan), pre.pressure_cpu, pre.pressure_mem);
                DECISION("SHAKE_IGNORED", "manual full blocked: screen off or proximity covered");
                {
                    std::lock_guard<std::mutex> lk(g_status_mu);
                    g_last_result = "suppressed";
                    g_last_context = pre.context;
                }
                trace_finish("suppressed", "manual full requires screen on and proximity clear");
                return;
            }
        }
        if (manual || !trace_is_open())
            trace_start(manual ? "manual" : "shake", cfg.detector_profile, {});
        // Count only automatic shake boosts: SIGUSR1 tests must not inflate
        // the number the tester compares with the physical shakes.
        if (reason == "shake") g_stat_triggers.fetch_add(1);
        g_last_boost_ms.store(now_ms());
        g_boost_started_ms.store(now_ms());
        g_boost_active.store(true);
        g_frozen_now.store(0);
        {
            std::lock_guard<std::mutex> lk(g_status_mu);
            g_last_reason = reason;
            g_last_result = "queued";
        }
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            request_ = {true, reason, manual};
        }
        q_cv_.notify_one();
    }

    void start_worker() {
        worker_ = std::thread([this] { worker_loop(); });
    }

    void stop_worker() {
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            g_running.store(false);
        }
        q_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void worker_loop() {
        for (;;) {
            Request req;
            {
                std::unique_lock<std::mutex> lk(q_mu_);
                q_cv_.wait(lk, [&] { return request_.active || !g_running.load(); });
                if (!g_running.load() && !request_.active) break;
                req = request_;
                request_.active = false;
            }
            execute_boost(req.reason, req.manual, false);
            g_boost_active.store(false);
            write_status();
        }
    }

    struct Request {
        bool active = false;
        std::string reason;
        bool manual = false;
    };

    Sensor sensor_;
    ShakeDetector detector_{config_copy()};
    bool screen_on_ = false;
    bool screen_known_ = false;
    bool screen_warned_ = false;
    int64_t last_screen_ms_ = 0;
    int64_t last_screen_warn_ms_ = 0;
    int64_t last_poll_ms_ = 0;
    int timer_interval_ms_ = 50;
    int64_t last_prox_log_ms_ = 0;
    int64_t last_calib_log_ms_ = 0;
    int64_t last_reject_log_ms_ = 0;
    bool screen_logged_on_ = true;
    bool stop_requested_ = false;
    bool external_stop_ = false;
    UniqueFd sfd_;
    UniqueFd tfd_;
    UniqueFd ifd_;
    UniqueFd epfd_;
    std::thread worker_;
    std::mutex q_mu_;
    std::condition_variable q_cv_;
    Request request_;
};

// ---------------------------------------------------------------------------
// Pid file
// ---------------------------------------------------------------------------

static UniqueFd acquire_pidfile() {
    int fd = open(g_paths.pidfile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return UniqueFd();
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        long long pid = read_int_or(g_paths.pidfile, 0);
        if (pid > 0 && kill(static_cast<pid_t>(pid), 0) == 0) {
            fprintf(stderr, "shake_boostd already running as pid %lld\n", pid);
            close(fd);
            return UniqueFd();
        }
        close(fd);
        return UniqueFd();
    }
    if (ftruncate(fd, 0) != 0) { /* pid file is advisory */ }
    std::string pid = std::to_string(getpid()) + "\n";
    lseek(fd, 0, SEEK_SET);
    write_all(fd, pid);
    return UniqueFd(fd);
}

// ---------------------------------------------------------------------------
// CLI: probe / status / restore / boost-once / selftest
// ---------------------------------------------------------------------------

static std::string probe_json() {
    std::ostringstream os;
    os << "{\"hardware\":{\"cpu\":{\"supported\":" << (g_hw.cpu.supported ? "true" : "false")
       << ",\"method\":\"" << g_hw.cpu.method << "\",\"big_mask\":\""
       << g_hw.cpu.big_mask_str << "\",\"little_mask\":\"" << g_hw.cpu.little_mask_str
       << "\",\"max_freq\":" << g_hw.cpu.max_freq << ",\"policies\":[";
    for (size_t i = 0; i < g_hw.cpu.policies.size(); ++i) {
        const auto& p = g_hw.cpu.policies[i];
        if (i) os << ",";
        os << "{\"dir\":\"" << json_escape(p.dir) << "\",\"big\":"
           << (p.big ? "true" : "false") << ",\"max_freq\":" << p.max_freq
           << ",\"capacity\":" << p.capacity << ",\"governor\":\""
           << json_escape(p.governor) << "\",\"writable_min\":"
           << (p.w_min ? "true" : "false") << ",\"writable_max\":"
           << (p.w_max ? "true" : "false") << ",\"writable_gov\":"
           << (p.w_gov ? "true" : "false") << "}";
    }
    os << "]},\"gpu\":{\"supported\":" << (g_hw.gpu.supported ? "true" : "false")
       << ",\"kind\":\"" << g_hw.gpu.kind << "\",\"dir\":\"" << json_escape(g_hw.gpu.dir)
       << "\",\"max_freq\":" << g_hw.gpu.max_freq << ",\"write_scale\":"
       << g_hw.gpu.write_scale << "},\"storage\":[";
    for (size_t i = 0; i < g_hw.storage.size(); ++i) {
        if (i) os << ",";
        os << "{\"name\":\"" << g_hw.storage[i].name << "\",\"read_ahead_kb\":"
           << g_hw.storage[i].read_ahead << ",\"writable\":"
           << (g_hw.storage[i].writable ? "true" : "false") << "}";
    }
    os << "],\"backlight\":\"" << json_escape(g_hw.backlight)
       << "\",\"vibrator\":\"" << json_escape(g_hw.vibrator)
       << "\",\"wifi\":\"" << json_escape(g_hw.wifi)
       << "\",\"cgroup\":\"" << json_escape(g_hw.cgroup)
       << "\",\"pressure\":{\"cpu\":" << format_double(g_hw.pressure_cpu, 2)
       << ",\"memory\":" << format_double(g_hw.pressure_mem, 2)
       << "},\"top_app\":\"" << json_escape(g_hw.top_app) << "\"},";
    Sensor s;
    bool ok = s.open(config_copy().sensor_backend);
    std::string backend = ok ? s.backend() : "none";
    os << "\"sensor\":{\"backend\":\"" << json_escape(backend)
       << "\",\"calibrated\":false},";
    ForegroundInfo fg = detect_foreground();
    os << "\"foreground\":{\"pid\":" << fg.pid << ",\"uid\":" << fg.uid
       << ",\"oom\":" << fg.oom << ",\"context\":\"" << json_escape(fg.context)
       << "\",\"comm\":\"" << json_escape(fg.comm) << "\",\"cmd\":\""
       << json_escape(fg.cmd) << "\",\"source\":\"" << json_escape(fg.source)
       << "\"}}";
    return os.str();
}

static void print_probe_text() {
    printf("CPU: supported=%d method=%s big=%s little=%s max=%lld\n",
           g_hw.cpu.supported ? 1 : 0, g_hw.cpu.method.c_str(),
           g_hw.cpu.big_mask_str.c_str(), g_hw.cpu.little_mask_str.c_str(),
           g_hw.cpu.max_freq);
    for (const auto& p : g_hw.cpu.policies) {
        printf("  policy %s mask=%s big=%d cap=%lld max=%lld writable(min/max/gov)=%d/%d/%d\n",
               p.dir.c_str(), mask_to_string(p.mask).c_str(), p.big ? 1 : 0, p.capacity,
               p.max_freq, p.w_min ? 1 : 0, p.w_max ? 1 : 0, p.w_gov ? 1 : 0);
    }
    printf("GPU: supported=%d kind=%s max=%lld scale=%lld dir=%s\n",
           g_hw.gpu.supported ? 1 : 0, g_hw.gpu.kind.c_str(), g_hw.gpu.max_freq,
           g_hw.gpu.write_scale, g_hw.gpu.dir.c_str());
    printf("Storage: %zu node(s)\n", g_hw.storage.size());
    for (const auto& n : g_hw.storage) {
        printf("  %s read_ahead=%lld writable=%d\n", n.name.c_str(), n.read_ahead,
               n.writable ? 1 : 0);
    }
    printf("Backlight: %s\nVibrator: %s\nWiFi: %s\nCgroup: %s\nTop-app: %s\n",
           g_hw.backlight.c_str(), g_hw.vibrator.c_str(), g_hw.wifi.c_str(),
           g_hw.cgroup.c_str(), g_hw.top_app.c_str());
    printf("Pressure: cpu=%.2f memory=%.2f\n", g_hw.pressure_cpu, g_hw.pressure_mem);
    {
        ForegroundInfo fg = detect_foreground();
        printf("Foreground: pid=%d uid=%ld oom=%lld context=%s source=%s ident=%s\n",
               fg.pid, fg.uid, fg.oom, fg.context.c_str(), fg.source.c_str(),
               fg.ident.c_str());
    }
    Sensor s;
    bool ok = s.open(config_copy().sensor_backend);
    std::string backend = ok ? s.backend() : "none";
    printf("Sensor: backend=%s\n", backend.c_str());
}

static std::string make_selftest_dir() {
    std::string base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
    std::string pattern = base + "/sb_r21_XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    char* made = mkdtemp(name.data());
    return made ? std::string(made) : std::string();
}

static void remove_selftest_dir(const std::string& dir) {
    if (dir.empty()) return;
    for (const auto& name : list_dir(dir)) unlink((dir + "/" + name).c_str());
    rmdir(dir.c_str());
}

static bool selftest() {
    int pass = 0, fail = 0;
    auto check = [&](bool cond, const char* name) {
        if (cond) {
            printf("PASS %s\n", name);
            pass++;
        } else {
            printf("FAIL %s\n", name);
            fail++;
        }
    };

    check(std::fabs(infer_unit_scale(9.80665) - 1.0 / 9.80665) < 1e-6,
          "unit calibration detects m/s^2");
    check(std::fabs(infer_unit_scale(1000.0) - 1.0 / 1000.0) < 1e-6,
          "unit calibration detects milli-g");
    check(infer_unit_scale(0.0) == 0.0, "unit calibration rejects zero");
    check(parse_cpu_mask("0-5") == 0x3fULL, "cpu mask range parse");
    check(parse_cpu_mask("000000c0") == 0xc0ULL, "cpu mask hex parse");
    check(parse_cpu_mask("0 1 2 3 4 5") == 0x3fULL, "cpu mask space list parse");
    check(glob_match("com.foo*", "com.foobar") && !glob_match("com.foo*", "org.bar"),
          "whitelist glob match");

    check(Config().enable_freeze, "config: process freeze enabled by default");
    check(!Config().enable_single_peak, "config: single strong peak disabled by default");
    check(Config().enable_thread_affinity, "config: thread affinity enabled by default");
    check(Config().enable_trim_before_freeze, "config: trim before freeze enabled by default");
    check(!Config().enable_compact, "config: compact disabled by default");
    check(Config().enable_schedtune, "config: schedtune enabled by default");
    check(Config().schedtune_boost == 80, "config: schedtune_boost default 80");
    check(Config().enable_shield, "config: shield enabled by default");
    check(Config().enable_overlay_trigger, "config: overlay trigger enabled by default");
    check(Config().trim_timeout_ms == 500, "config: trim_timeout_ms default 500");
    check(Config().trim_total_budget_ms == 3000, "config: trim_total_budget_ms default 3000");

    // Trim config parsing
    {
        Config cfg;
        bool b = cfg.enable_trim_before_freeze;
        parse_bool("false", b);
        check(!b, "config: enable_trim_before_freeze parses false");
        b = cfg.enable_trim_before_freeze;
        parse_bool("true", b);
        check(b, "config: enable_trim_before_freeze parses true");
        b = cfg.enable_compact;
        parse_bool("false", b);
        check(!b, "config: enable_compact parses false");
        b = cfg.enable_compact;
        parse_bool("true", b);
        check(b, "config: enable_compact parses true");
        long long v = strtoll("100", nullptr, 10);
        check(clamp_int(v, 100, 5000) == 100, "config: trim_timeout_ms clamps to 100");
        v = strtoll("5000", nullptr, 10);
        check(clamp_int(v, 100, 5000) == 5000, "config: trim_timeout_ms clamps to 5000");
        v = strtoll("50", nullptr, 10);
        check(clamp_int(v, 100, 5000) == 100, "config: trim_timeout_ms clamps below 100");
        v = strtoll("10000", nullptr, 10);
        check(clamp_int(v, 100, 5000) == 5000, "config: trim_timeout_ms clamps above 5000");
        v = strtoll("500", nullptr, 10);
        check(clamp_int(v, 500, 15000) == 500, "config: trim_total_budget_ms clamps to 500");
        v = strtoll("15000", nullptr, 10);
        check(clamp_int(v, 500, 15000) == 15000, "config: trim_total_budget_ms clamps to 15000");
        v = strtoll("100", nullptr, 10);
        check(clamp_int(v, 500, 15000) == 500, "config: trim_total_budget_ms clamps below 500");
        v = strtoll("20000", nullptr, 10);
        check(clamp_int(v, 500, 15000) == 15000, "config: trim_total_budget_ms clamps above 15000");
    }

    // Schedtune config parsing
    {
        Config cfg;
        bool b = cfg.enable_schedtune;
        parse_bool("false", b);
        check(!b, "config: enable_schedtune parses false");
        b = cfg.enable_schedtune;
        parse_bool("true", b);
        check(b, "config: enable_schedtune parses true");
        b = cfg.enable_schedtune;
        parse_bool("0", b);
        check(!b, "config: enable_schedtune parses 0");
        b = cfg.enable_schedtune;
        parse_bool("1", b);
        check(b, "config: enable_schedtune parses 1");
        long long v = strtoll("-5", nullptr, 10);
        check(clamp_int(v, 0, 100) == 0, "config: schedtune_boost clamps below 0");
        v = strtoll("150", nullptr, 10);
        check(clamp_int(v, 0, 100) == 100, "config: schedtune_boost clamps above 100");
        v = strtoll("50", nullptr, 10);
        check(clamp_int(v, 0, 100) == 50, "config: schedtune_boost clamps to 50");
        v = strtoll("100", nullptr, 10);
        check(clamp_int(v, 0, 100) == 100, "config: schedtune_boost clamps to 100");
    }

    // Shield config parsing
    {
        Config cfg;
        bool b = cfg.enable_shield;
        parse_bool("false", b);
        check(!b, "config: enable_shield parses false");
        b = cfg.enable_shield;
        parse_bool("true", b);
        check(b, "config: enable_shield parses true");
        b = cfg.enable_shield;
        parse_bool("0", b);
        check(!b, "config: enable_shield parses 0");
        b = cfg.enable_shield;
        parse_bool("1", b);
        check(b, "config: enable_shield parses 1");
    }

    // Overlay trigger config parsing
    {
        Config cfg;
        bool b = cfg.enable_overlay_trigger;
        parse_bool("false", b);
        check(!b, "config: enable_overlay_trigger parses false");
        b = cfg.enable_overlay_trigger;
        parse_bool("true", b);
        check(b, "config: enable_overlay_trigger parses true");
        b = cfg.enable_overlay_trigger;
        parse_bool("0", b);
        check(!b, "config: enable_overlay_trigger parses 0");
        b = cfg.enable_overlay_trigger;
        parse_bool("1", b);
        check(b, "config: enable_overlay_trigger parses 1");
    }

    // trace_json includes overlay fields
    {
        BoostTrace t;
        t.overlay_triggered = true;
        t.overlay_phase_ok = true;
        std::string tj = trace_json(t);
        check(contains(tj, "\"overlay\":{\"triggered\":true,\"ok\":true}"),
              "trace_json: overlay fields present and correct");
        t.overlay_triggered = false;
        t.overlay_phase_ok = false;
        std::string tj2 = trace_json(t);
        check(contains(tj2, "\"overlay\":{\"triggered\":false,\"ok\":false}"),
              "trace_json: overlay fields false by default");
    }

    // trace_phase("overlay") sets overlay_phase_ok
    {
        g_trace = BoostTrace{};
        g_trace_open = true;
        trace_phase("overlay", true);
        check(g_trace.overlay_phase_ok == true, "trace_phase: overlay_phase_ok set to true");
        trace_phase("overlay", false);
        check(g_trace.overlay_phase_ok == false, "trace_phase: overlay_phase_ok set to false");
        g_trace_open = false;
        g_trace = BoostTrace{};
    }

    // Companion overlay argv builder and protection
    {
        std::vector<std::string> am = build_overlay_trigger_args(true, "/system/bin/am", 12345);
        check(am.size() == 11 && am[0] == "/system/bin/am" && am[1] == "broadcast" &&
                  am[2] == "-f" && am[3] == "0x00000020" &&
                  am[4] == "-a" && am[5] == kOverlayTriggerAction &&
                  am[6] == "-n" && am[7] == kOverlayTriggerComponent &&
                  am[8] == "--es" && am[9] == "token" && am[10] == "12345",
              "overlay: am argv assembled correctly");
        std::vector<std::string> cmd = build_overlay_trigger_args(false, "/system/bin/cmd", 99);
        check(cmd.size() == 12 && cmd[0] == "/system/bin/cmd" && cmd[1] == "activity" &&
                  cmd[2] == "broadcast" && cmd[3] == "-f" &&
                  cmd[4] == "0x00000020" && cmd[5] == "-a" &&
                  cmd[6] == kOverlayTriggerAction && cmd[7] == "-n" &&
                  cmd[8] == kOverlayTriggerComponent && cmd[9] == "--es" &&
                  cmd[10] == "token" && cmd[11] == "99",
              "overlay: cmd fallback argv assembled correctly");
        check(protected_process(kOverlayPackage, kOverlayPackage),
              "overlay: companion package protected from freeze/renice");
        check(!protected_process("com.example.app", "com.example.app"),
              "overlay: ordinary app not marked protected");
        check(is_foreground_protected(kOverlayPackage),
              "overlay: companion package never selected as foreground app");
        TargetProc t;
        t.pid = 2147480000;
        t.uid = 10999;
        t.oom = 500;
        t.comm = "shakeboost.overlay";
        t.cmdline = kOverlayPackage;
        std::vector<std::string> empty_wl;
        check(!is_user_target(t, empty_wl),
              "overlay: companion package excluded from user targets");
        TargetProc ok;
        ok.pid = 2147480001;
        ok.uid = 10999;
        ok.oom = 500;
        ok.comm = "example";
        ok.cmdline = "com.example.app";
        check(is_user_target(ok, empty_wl), "overlay: ordinary app remains a user target");
        Config disabled;
        disabled.enable_overlay_trigger = false;
        check(spawn_overlay_trigger(disabled),
              "overlay: disabled trigger returns true without spawning");
    }

    // trace_json includes stune fields
    {
        g_trace_open = true;
        g_trace.stune_supported = true;
        g_trace.stune_applied = true;
        g_trace.stune_restored = false;
        g_trace.stune_before_boost = "0";
        g_trace.stune_before_prefer = "0";
        g_trace.stune_applied_boost = "80";
        g_trace.stune_applied_prefer = "1";
        std::string tj = trace_json(g_trace);
        check(contains(tj, "\"stune\":{") && contains(tj, "\"supported\":true") &&
              contains(tj, "\"applied\":true") && contains(tj, "\"restored\":false") &&
              contains(tj, "\"before\":{\"boost\":\"0\",\"prefer_idle\":\"0\"}") &&
              contains(tj, "\"target\":{\"boost\":\"80\",\"prefer_idle\":\"1\"}"),
              "trace_json: stune fields present and correct");
        g_trace_open = false;
    }

    // trace_phase("stune") sets stune_phase_ok
    {
        g_trace_open = true;
        trace_phase("stune", true);
        check(g_trace.stune_phase_ok == true, "trace_phase: stune_phase_ok set to true");
        trace_phase("stune", false);
        check(g_trace.stune_phase_ok == false, "trace_phase: stune_phase_ok set to false");
        g_trace_open = false;
    }

    // trace_json includes shield fields
    {
        g_trace_open = true;
        g_trace.shield_supported = true;
        g_trace.shield_restored = false;
        g_trace.shield_groups = 2;
        g_trace.shield_controls = 5;
        g_trace.shield_failed = 1;
        std::string tj = trace_json(g_trace);
        check(contains(tj, "\"shield\":{") && contains(tj, "\"supported\":true") &&
              contains(tj, "\"restored\":false") &&
              contains(tj, "\"groups\":2") && contains(tj, "\"controls\":5") && contains(tj, "\"failed\":1"),
              "trace_json: shield fields present and correct");
        g_trace_open = false;
    }

    // trace_phase("shield") sets shield_phase_ok
    {
        g_trace_open = true;
        trace_phase("shield", true);
        check(g_trace.shield_phase_ok == true, "trace_phase: shield_phase_ok set to true");
        trace_phase("shield", false);
        check(g_trace.shield_phase_ok == false, "trace_phase: shield_phase_ok set to false");
        g_trace_open = false;
    }

    // trim_process_identifier helper tests
    {
        TargetProc t;
        t.cmdline = "com.example.app";
        check(trim_process_identifier(t) == "com.example.app", "trim_id: simple package");
        t.cmdline = "com.example.app:service";
        check(trim_process_identifier(t) == "com.example.app:service", "trim_id: package with process");
        t.cmdline = "com.foo --arg";
        check(trim_process_identifier(t) == "com.foo", "trim_id: first token only");
        t.cmdline = "";
        check(trim_process_identifier(t).empty(), "trim_id: empty cmdline -> empty");
        t.cmdline = "/system/bin/sh";
        check(trim_process_identifier(t).empty(), "trim_id: leading slash rejected");
        t.cmdline = "-invalid";
        check(trim_process_identifier(t).empty(), "trim_id: leading dash rejected");
        t.cmdline = "com.valid";
        t.cmdline[0] = '\x01';
        check(trim_process_identifier(t).empty(), "trim_id: control char rejected");
        t.cmdline = std::string(300, 'a');
        check(trim_process_identifier(t).empty(), "trim_id: too long rejected");
    }

    // trace_phase("trim") must not reset trim_failed/trim_ok/trim_attempted
    {
        g_trace_open = true;
        g_trace.trim_failed = 5;
        g_trace.trim_ok = 3;
        g_trace.trim_attempted = 10;
        trace_phase("trim", false);
        check(g_trace.trim_failed == 5 && g_trace.trim_ok == 3 && g_trace.trim_attempted == 10,
              "trace_phase: trim phase does not reset trim_failed/trim_ok/trim_attempted");
        check(g_trace.trim_phase_ok == false, "trace_phase: trim_phase_ok set correctly");
        g_trace_open = false;
    }

    // Thread affinity comm matching tests
    check(is_ui_thread_comm("RenderThread"), "affinity: RenderThread matches");
    check(is_ui_thread_comm("hwuiTask0"), "affinity: hwuiTask0 matches");
    check(is_ui_thread_comm("hwuiTask1"), "affinity: hwuiTask1 matches");
    check(is_ui_thread_comm("hwuiTask99"), "affinity: hwuiTask99 matches");
    check(!is_ui_thread_comm("renderthread"), "affinity: case-sensitive RenderThread");
    check(!is_ui_thread_comm("HwuiTask0"), "affinity: case-sensitive hwuiTask");
    check(!is_ui_thread_comm("Binder:123_1"), "affinity: binder thread rejected");
    check(!is_ui_thread_comm("main"), "affinity: main thread rejected");

    check(is_input_dispatcher_comm("InputDispatcher"), "affinity: InputDispatcher matches");
    check(!is_input_dispatcher_comm("inputdispatcher"), "affinity: InputDispatcher case-sensitive");
    check(!is_input_dispatcher_comm("InputReader"), "affinity: InputReader rejected");

    check(is_surfaceflinger_main_comm("surfaceflinger"), "affinity: surfaceflinger main matches");
    check(!is_surfaceflinger_main_comm("app"), "affinity: surfaceflinger EventThread rejected");
    check(!is_surfaceflinger_main_comm("appSf"), "affinity: surfaceflinger appSf rejected");
    check(!is_surfaceflinger_main_comm("Binder:123_1"), "affinity: surfaceflinger binder rejected");

    // Thread affinity config parsing
    {
        Config cfg;
        bool b = cfg.enable_thread_affinity;
        parse_bool("false", b);
        check(!b, "config: enable_thread_affinity parses false");
        b = cfg.enable_thread_affinity;
        parse_bool("true", b);
        check(b, "config: enable_thread_affinity parses true");
        b = cfg.enable_thread_affinity;
        parse_bool("0", b);
        check(!b, "config: enable_thread_affinity parses 0");
        b = cfg.enable_thread_affinity;
        parse_bool("1", b);
        check(b, "config: enable_thread_affinity parses 1");
    }

    // proc_task_starttime test: for current thread (TID == PID in single-threaded test), proc_task_starttime should equal proc_starttime
    {
        unsigned long long main_start = proc_starttime(getpid());
        unsigned long long task_start = proc_task_starttime(getpid(), static_cast<pid_t>(syscall(SYS_gettid)));
        check(main_start > 0 && task_start > 0 && main_start == task_start,
              "proc_task_starttime: matches proc_starttime for main thread (TID==PID)");
    }

    Config std_cfg;
    std_cfg.detector_profile = "standard";
    std_cfg.shake_threshold_g = 2.0;
    std_cfg.strong_single_peak_g = 2.2;
    std_cfg.enable_single_peak = true;
    std_cfg.window_ms = 1000;
    std_cfg.peak_sep_min_ms = 50;
    std_cfg.peak_sep_max_ms = 600;
    std_cfg.settle_ms = 50;
    std_cfg.settle_g = 1.2;
    std_cfg.cooldown_sec = 60;

    Config strict_cfg;
    strict_cfg.detector_profile = "strict";
    strict_cfg.strict_threshold_g = 2.8;
    strict_cfg.strict_sharp_rise_g = 2.5;
    strict_cfg.strict_settle_g = 1.5;
    strict_cfg.strict_peak_sep_min_ms = 150;
    strict_cfg.strict_peak_sep_max_ms = 550;
    strict_cfg.strict_settle_ms = 150;
    strict_cfg.strict_window_ms = 800;

    auto run = [&](const Config& cfg, const std::vector<RawSample>& samples) {
        ShakeDetector d(cfg);
        std::string why;
        int triggers = 0;
        for (const auto& s : samples) {
            if (d.feed(s.t, s.x, s.y, s.z, why) == ShakeDetector::Result::Trigger) triggers++;
        }
        int64_t last_t = samples.empty() ? 0 : samples.back().t;
        for (int64_t extra = 0; extra <= 600; extra += 20) {
            if (d.tick(last_t + extra, why) == ShakeDetector::Result::Trigger) triggers++;
        }
        return triggers;
    };

    // standard: two opposite 2.4 g peaks 200 ms apart -> trigger (F2).
    std::vector<RawSample> std_shake;
    for (int t = 0; t <= 700; t += 20) {
        double x = 0.0;
        if (t >= 180 && t <= 200) x = 2.4;
        if (t >= 380 && t <= 400) x = -2.4;
        std_shake.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_shake) == 1, "standard: two peaks trigger");

    // standard: same sign also triggers (no sign requirement).
    std::vector<RawSample> std_same;
    for (int t = 0; t <= 700; t += 20) {
        double x = 0.0;
        if (t >= 180 && t <= 200) x = 2.4;
        if (t >= 380 && t <= 400) x = 2.4;
        std_same.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_same) == 1, "standard: same-sign peaks trigger");

    // standard: single peak at shake_threshold_g (2.0g) -> no trigger (below strong_single_peak_g).
    std::vector<RawSample> std_single;
    for (int t = 0; t <= 600; t += 20) {
        std_single.push_back({static_cast<int64_t>(t), (t >= 180 && t <= 220) ? 2.0 : 0.0,
                              0.0, 1.0});
    }
    check(run(std_cfg, std_single) == 0, "standard: single peak rejected");

    // standard: single strong peak (2.5g raw -> ~2.27g linear) + settle -> trigger.
    // peak_sep_max_ms=600, settle_ms=50 -> arm at 650ms after peak.
    // Peak at 220 -> arm at 870, settle 50ms -> 920. Samples to 1000ms.
    std::vector<RawSample> std_strong_single;
    for (int t = 0; t <= 1000; t += 20) {
        double x = (t >= 180 && t <= 220) ? 2.5 : 0.0;
        std_strong_single.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_strong_single) == 1, "standard: single strong peak triggers");

    // standard: single peak 1.8g + settle -> reject (below strong_single_peak_g).
    std::vector<RawSample> std_weak_single;
    for (int t = 0; t <= 600; t += 20) {
        double x = (t >= 180 && t <= 220) ? 1.8 : 0.0;
        std_weak_single.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_weak_single) == 0, "standard: single weak peak rejected");

    // standard: walking samples (lin < 1.6) -> 0 triggers.
    std::vector<RawSample> std_walk_low;
    for (int t = 0; t <= 2000; t += 20) {
        double phase = static_cast<double>(t) / 1000.0 * 2.0 * M_PI;
        double x = 0.6 * std::sin(phase);
        double z = 1.0 + 0.6 * std::sin(phase * 2.0);
        std_walk_low.push_back({static_cast<int64_t>(t), x, 0.2, z});
    }
    check(run(std_cfg, std_walk_low) == 0, "standard: low-g walking rejected");

    // standard: walking-like 1.6 g oscillation -> no trigger.
    std::vector<RawSample> std_walk;
    for (int t = 0; t <= 2000; t += 20) {
        double phase = static_cast<double>(t) / 1000.0 * 2.0 * M_PI;
        double x = 0.8 * std::sin(phase);
        double z = 1.0 + 0.8 * std::sin(phase * 2.0);
        std_walk.push_back({static_cast<int64_t>(t), x, 0.2, z});
    }
    check(run(std_cfg, std_walk) == 0, "standard: walking rejected");

    // standard: held in hand, raw |a| stays 1.8 g, only the linear part
    // returns to rest.  Rearm/settle must use the linear magnitude.
    std::vector<RawSample> std_hand;
    for (int t = 0; t <= 900; t += 20) {
        double x = 0.0;
        if (t >= 200 && t <= 220) x = 2.4;
        if (t >= 400 && t <= 420) x = -2.4;
        std_hand.push_back({static_cast<int64_t>(t), x, 0.0, 1.8});
    }
    check(run(std_cfg, std_hand) == 1, "standard: trigger while |a| stays above 1.5 g");

    // standard: settle must be continuous, not one quiet sample between hits.
    // The hand keeps moving for the whole window, so the refreshed pending
    // deadline must not fire early.
    std::vector<RawSample> std_noisy_settle;
    for (int t = 0; t <= 1380; t += 20) {
        double x = 0.0;
        if ((t >= 180 && t <= 200) || (t >= 380 && t <= 400)) x = 2.4;
        if (t > 400 && t <= 1380 && (t / 20) % 3 == 0) x = 2.4;
        std_noisy_settle.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_noisy_settle) == 0, "standard: interrupted settle rejected");

    // standard: a new peak after 300 ms must restart the settle deadline.
    // Without the refresh a ~0.7 s stroke is rejected mid-motion.
    std::vector<RawSample> std_late_peak;
    for (int t = 0; t <= 1400; t += 20) {
        double x = 0.0;
        if ((t >= 100 && t <= 120) || (t >= 280 && t <= 300) ||
            (t >= 680 && t <= 700)) x = 2.4;
        std_late_peak.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_late_peak) == 1, "standard: late peak refreshes settle deadline");

    // standard: peaks 720 ms apart (both above threshold) -> gap reject.
    // Two strong peaks with gap > peak_sep_max_ms (600ms) should be rejected by two-peak logic.
    std::vector<RawSample> std_gap;
    for (int t = 0; t <= 1400; t += 20) {
        double x = 0.0;
        if (t >= 100 && t <= 120) x = 2.4;
        if (t >= 820 && t <= 840) x = 2.4;
        std_gap.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(std_cfg, std_gap) == 0, "standard: 700 ms gap rejected");

    // production-like config from module/config/tuning.conf.
    Config prod_cfg;
    prod_cfg.detector_profile = "standard";
    prod_cfg.shake_threshold_g = 1.4;
    prod_cfg.strong_single_peak_g = 2.2;
    prod_cfg.window_ms = 1000;
    prod_cfg.min_peaks = 2;
    prod_cfg.peak_sep_min_ms = 50;
    prod_cfg.peak_sep_max_ms = 1000;
    prod_cfg.settle_ms = 50;
    prod_cfg.settle_g = 1.2;
    prod_cfg.pending_timeout_ms = 1000;
    prod_cfg.cooldown_sec = 60;

    // Idle samples must not produce one_peak rejects.
    {
        ShakeDetector idle_det(prod_cfg);
        std::string idle_why;
        int idle_rejects = 0;
        for (int t = 0; t <= 1000; t += 50) {
            if (idle_det.feed(t, 0.0, 0.0, 1.0, idle_why) == ShakeDetector::Result::Reject)
                idle_rejects++;
        }
        check(idle_rejects == 0, "standard: idle samples do not reject");
    }

    // production: strong single peak is opt-in and must NOT trigger with the
    // shipped default config.
    std::vector<RawSample> prod_strong50;
    for (int t = 0; t <= 1600; t += 50) {
        double x = (t >= 200 && t <= 250) ? 3.0 : 0.0;
        prod_strong50.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(prod_cfg, prod_strong50) == 0,
          "standard production: strong single peak off by default");
    std::vector<RawSample> prod_strong20;
    for (int t = 0; t <= 1600; t += 20) {
        double x = (t >= 200 && t <= 240) ? 3.0 : 0.0;
        prod_strong20.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    Config prod_single_cfg = prod_cfg;
    prod_single_cfg.enable_single_peak = true;
    check(run(prod_single_cfg, prod_strong50) == 1,
          "standard production: opt-in strong single peak triggers (50 ms)");
    check(run(prod_single_cfg, prod_strong20) == 1,
          "standard production: opt-in strong single peak triggers (20 ms)");

    // production: weak single peak (lin between 1.4 and 2.2g) is rejected.
    std::vector<RawSample> prod_weak;
    for (int t = 0; t <= 1600; t += 50) {
        double x = (t >= 200 && t <= 250) ? 2.0 : 0.0;
        prod_weak.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(prod_cfg, prod_weak) == 0, "standard production: weak single peak rejected");

    // production: reject snapshot keeps the rejected peak amplitude.
    {
        ShakeDetector snap_det(prod_cfg);
        std::string snap_why;
        bool saw_reject = false;
        int snap_count = 0;
        std::string snap_lins;
        for (const auto& s : prod_weak) {
            if (snap_det.feed(s.t, s.x, s.y, s.z, snap_why) ==
                ShakeDetector::Result::Reject) {
                saw_reject = true;
                snap_count = snap_det.reject_peak_count();
                snap_lins = snap_det.reject_peak_lins_str();
                break;
            }
        }
        check(saw_reject && snap_count == 1 && !snap_lins.empty(),
              "standard: reject snapshot keeps peak amplitudes");
    }

    // production: two-peak shake still triggers.
    std::vector<RawSample> prod_shake;
    for (int t = 0; t <= 1000; t += 50) {
        double x = 0.0;
        if (t >= 200 && t <= 250) x = 2.4;
        if (t >= 500 && t <= 550) x = -2.4;
        prod_shake.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(prod_cfg, prod_shake) == 1, "standard production: two-peak shake triggers");

    // production: low-g walking-like oscillation is still rejected.
    std::vector<RawSample> prod_walk;
    for (int t = 0; t <= 2500; t += 50) {
        double phase = static_cast<double>(t) / 1000.0 * 2.0 * M_PI;
        double x = 0.6 * std::sin(phase);
        double z = 1.0 + 0.6 * std::sin(phase * 2.0);
        prod_walk.push_back({static_cast<int64_t>(t), x, 0.2, z});
    }
    check(run(prod_cfg, prod_walk) == 0,
          "standard production: walking-like samples rejected");

    // strict: legacy behaviour is preserved.
    std::vector<RawSample> strict_shake;
    for (int t = 0; t <= 700; t += 20) {
        double x = 0.0;
        if (t == 180 || t == 200) x = 3.2;
        if (t == 380 || t == 400) x = -3.2;
        strict_shake.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(strict_cfg, strict_shake) == 1, "strict: opposite sharp peaks trigger");

    std::vector<RawSample> strict_same;
    for (int t = 0; t <= 700; t += 20) {
        double x = 0.0;
        if (t >= 180 && t <= 220) x = 3.2;
        if (t >= 380 && t <= 420) x = 3.0;
        strict_same.push_back({static_cast<int64_t>(t), x, 0.0, 1.0});
    }
    check(run(strict_cfg, strict_same) == 0, "strict: same sign rejected");

    std::vector<RawSample> strict_vertical;
    for (int t = 0; t <= 700; t += 20) {
        double z = 1.0;
        if (t >= 180 && t <= 220) z = 3.5;
        if (t >= 380 && t <= 420) z = -3.5;
        strict_vertical.push_back({static_cast<int64_t>(t), 0.0, 0.0, z});
    }
    check(run(strict_cfg, strict_vertical) == 0, "strict: Z-dominant rejected");

    // Foreground selection (F3).
    auto cand = [](pid_t pid, long uid, long long oom, const char* ident) {
        FgCandidate c;
        c.pid = pid;
        c.uid = uid;
        c.oom = oom;
        c.comm = ident;
        c.cmd = ident;
        c.ident = ident;
        c.source = "test";
        c.desktop = is_desktop_ident(ident);
        return c;
    };
    check(select_foreground({cand(100, 1000, -900, "system_server"),
                             cand(200, 10386, 0, "com.lawnchair.launcher"),
                             cand(300, 10200, 200, "com.google.android.inputmethod.latin")})
              .context == "launcher",
          "foreground: launcher wins over system and IME");

    check(select_foreground({cand(100, 1000, -900, "system_server"),
                             cand(400, 10123, 0, "org.mozilla.firefox")})
              .context == "app",
          "foreground: firefox wins over system_server");

    check(select_foreground({cand(500, 10386, 0, "sh"),
                             cand(200, 10386, 100, "app.lawnchair.play")})
              .context == "launcher",
          "foreground: helper child ignored, launcher kept");

    auto fg_cand = [&](pid_t pid, long uid, long long oom, const char* ident,
                       const char* src) {
        FgCandidate c = cand(pid, uid, oom, ident);
        c.source = src;
        return c;
    };
    check(select_foreground({fg_cand(1847, 10343, -800, "com.android.systemui",
                                     "/dev/stune/foreground/cgroup.procs"),
                             fg_cand(9202, 10390, 0, "org.mozilla.firefox",
                                     "/dev/stune/top-app/cgroup.procs")})
              .context == "app",
          "foreground: app wins over persistent SystemUI");

    check(select_foreground({fg_cand(700, 10357, 100, "com.android.smspush",
                                     "/dev/stune/foreground/cgroup.procs")})
              .context == "unknown",
          "foreground: perceptible service in fallback group is unknown");

    check(select_foreground({fg_cand(200, 10386, 0, "app.lawnchair.play",
                                     "/dev/stune/top-app/cgroup.procs"),
                             fg_cand(700, 10357, 100, "com.android.smspush",
                                     "/dev/stune/foreground/cgroup.procs")})
              .context == "launcher",
          "foreground: top-app launcher wins over fallback service");

    check(select_foreground({fg_cand(3357, 10386, 0, "app.lawnchair.play",
                                     "/dev/stune/top-app/cgroup.procs"),
                             fg_cand(12802, 10309, 0,
                                     "com.google.android.googlequicksearchbox:googleapp",
                                     "/dev/stune/top-app/cgroup.procs")})
              .context == "launcher",
          "foreground: top-app launcher wins over equal-oom stale app");

    check(select_foreground({}).context == "unknown", "foreground: empty is unknown");

    check(achievable_affinity(0xffULL, 0x0fULL) == 0x0fULL &&
              achievable_affinity(0xffULL, 0ULL) == 0xffULL,
          "restore: cpuset-clamped affinity is verified against effective mask");

    {
        std::vector<std::string> wl = {"com.spotify.music", "com.google.android.gms",
                                       "com.google.android.apps.maps"};
        check(foreground_candidate_allowed("/dev/stune/top-app/cgroup.procs",
                                           "com.spotify.music", wl, false),
              "foreground: whitelisted top-app remains an app candidate");
        check(!foreground_candidate_allowed("/dev/stune/foreground/cgroup.procs",
                                            "com.google.android.gms", wl, false),
              "foreground: whitelisted service filtered from fallback bucket");
        check(foreground_candidate_allowed("/dev/stune/foreground/cgroup.procs",
                                           "org.mozilla.firefox", wl, false),
              "foreground: regular app allowed in fallback bucket when top-app empty");
        check(!foreground_candidate_allowed("/dev/stune/foreground/cgroup.procs",
                                            "com.instagram.android", wl, true),
              "foreground: fallback app ignored when top-app has a candidate");
    }

    ForegroundInfo app_fg;
    app_fg.context = "app";
    ForegroundInfo desk_fg;
    desk_fg.context = "launcher";
    ForegroundInfo unknown_fg;

    Config plan_cfg;
    plan_cfg.pressure_gate = true;
    plan_cfg.pressure_cpu_max = 10.0;
    plan_cfg.pressure_mem_max = 5.0;
    check(decide_plan(desk_fg, false, 0.0, 0.0, plan_cfg) == BoostPlan::Ignore,
          "plan: desktop auto shake ignored");
    check(decide_plan(desk_fg, true, 0.0, 0.0, plan_cfg) == BoostPlan::Minimal,
          "plan: desktop manual is minimal");
    check(decide_plan(unknown_fg, false, 0.0, 0.0, plan_cfg) == BoostPlan::Ignore,
          "plan: unknown auto shake ignored");
    check(decide_plan(app_fg, false, 5.0, 2.0, plan_cfg) == BoostPlan::Network,
          "plan: app low PSI is network");
    check(decide_plan(app_fg, true, 5.0, 2.0, plan_cfg) == BoostPlan::Full,
          "plan: manual app bypasses low PSI");
    check(decide_plan(app_fg, false, 20.0, 10.0, plan_cfg) == BoostPlan::Full,
          "plan: app high PSI is full");

    // R21 regression: GPU governor is text, never a scaled frequency.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            std::string governor = root + "/gpu_governor";
            write_atomic(governor, "Default\n");
            write_atomic(root + "/gpu.tsv", "gov\t" + governor + "\tDefault\t1\n");
            std::vector<std::string> errors;
            ok = restore_gpu_journal(errors) && trim(read_text(governor)) == "Default" &&
                 !exists(root + "/gpu.tsv");
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "R21: GPU governor restore is not frequency-scaled");
    }

    // Stune (schedtune) journal restore test
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            // Create two writable regular files to simulate stune nodes
            std::string boost_path = root + "/schedtune.boost";
            std::string prefer_path = root + "/schedtune.prefer_idle";
            write_atomic(boost_path, "0\n");
            write_atomic(prefer_path, "0\n");
            write_atomic(root + "/stune.tsv", boost_path + "\t0\n" + prefer_path + "\t0\n");
            // Modify the files
            write_atomic(boost_path, "80\n");
            write_atomic(prefer_path, "1\n");
            std::vector<std::string> errors;
            ok = restore_stune_journal(errors) && trim(read_text(boost_path)) == "0" &&
                 trim(read_text(prefer_path)) == "0" && !exists(root + "/stune.tsv");
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "stune: journal restore works for regular files");
    }

    // Stune malformed journal row preserved
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            write_atomic(root + "/stune.tsv", "malformed\n");
            std::vector<std::string> errors;
            bool restored = restore_stune_journal(errors);
            ok = !restored && contains(read_text(root + "/stune.tsv"), "malformed") && !errors.empty();
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "stune: malformed journal row preserved");
    }

    // Shield lower_value helper tests
    {
        long long target = 0;
        check(shield_lower_value("cpu.shares", 1024, target) && target == 128, "shield: cpu.shares 1024 -> 128");
        check(!shield_lower_value("cpu.shares", 64, target), "shield: cpu.shares 64 unchanged");
        check(shield_lower_value("cpu.weight", 100, target) && target == 20, "shield: cpu.weight 100 -> 20");
        check(!shield_lower_value("cpu.weight", 10, target), "shield: cpu.weight 10 unchanged");
        check(shield_lower_value("blkio.weight", 500, target) && target == 100, "shield: blkio.weight 500 -> 100");
        check(!shield_lower_value("blkio.weight", 50, target), "shield: blkio.weight 50 unchanged");
        check(shield_lower_value("blkio.bfq.weight", 100, target) && target == 10, "shield: blkio.bfq.weight 100 -> 10");
        check(!shield_lower_value("blkio.bfq.weight", 5, target), "shield: blkio.bfq.weight 5 unchanged");
        check(shield_lower_value("io.weight", 100, target) && target == 10, "shield: io.weight 100 -> 10");
        check(!shield_lower_value("io.weight", 5, target), "shield: io.weight 5 unchanged");
        check(!shield_lower_value("unknown.kind", 100, target), "shield: unknown kind unchanged");
    }

    // Shield (schedtune) journal restore test
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            // Create two writable regular files to simulate shield nodes
            std::string cpu_shares_path = root + "/cpu.shares";
            std::string io_weight_path = root + "/io.weight";
            write_atomic(cpu_shares_path, "1024\n");
            write_atomic(io_weight_path, "100\n");
            write_atomic(root + "/shield.tsv", cpu_shares_path + "\t1024\n" + io_weight_path + "\t100\n");
            // Modify the files
            write_atomic(cpu_shares_path, "128\n");
            write_atomic(io_weight_path, "10\n");
            std::vector<std::string> errors;
            ok = restore_shield_journal(errors) && trim(read_text(cpu_shares_path)) == "1024" &&
                 trim(read_text(io_weight_path)) == "100" && !exists(root + "/shield.tsv");
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "shield: journal restore works for regular files");
    }

    // Shield malformed journal row preserved
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            write_atomic(root + "/shield.tsv", "malformed\n");
            std::vector<std::string> errors;
            bool restored = restore_shield_journal(errors);
            ok = !restored && contains(read_text(root + "/shield.tsv"), "malformed") && !errors.empty();
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "shield: malformed journal row preserved");
    }

    // IRQ affinity config parsing
    {
        Config cfg;
        check(cfg.enable_irq_affinity, "config: enable_irq_affinity enabled by default");
        bool b = cfg.enable_irq_affinity;
        parse_bool("false", b);
        check(!b, "config: enable_irq_affinity parses false");
        b = cfg.enable_irq_affinity;
        parse_bool("true", b);
        check(b, "config: enable_irq_affinity parses true");
        b = cfg.enable_irq_affinity;
        parse_bool("0", b);
        check(!b, "config: enable_irq_affinity parses 0");
        b = cfg.enable_irq_affinity;
        parse_bool("1", b);
        check(b, "config: enable_irq_affinity parses 1");
    }

    // IRQ name filtering
    check(is_touch_display_irq_name("nvt-ts-spi"), "irq name: nvt-ts-spi matches");
    check(is_touch_display_irq_name("dsi0"), "irq name: dsi0 matches");
    check(is_touch_display_irq_name("ovl0"), "irq name: ovl0 matches");
    check(is_touch_display_irq_name("ovl0_2l"), "irq name: ovl0_2l matches");
    check(is_touch_display_irq_name("mutex"), "irq name: mutex matches");
    check(is_touch_display_irq_name("goodix-ts"), "irq name: goodix-ts matches");
    check(is_touch_display_irq_name("focaltech"), "irq name: focaltech matches");
    check(!is_touch_display_irq_name("arch_timer"), "irq name: arch_timer rejected");
    check(!is_touch_display_irq_name("mtk-kpd"), "irq name: mtk-kpd rejected");
    check(!is_touch_display_irq_name("fingerprint"), "irq name: fingerprint rejected");
    check(!is_touch_display_irq_name("wlan0"), "irq name: wlan0 rejected");
    check(!is_touch_display_irq_name("mtk-thermal"), "irq name: mtk-thermal rejected");
    check(!is_touch_display_irq_name("5-0034"), "irq name: 5-0034 rejected");
    check(!is_touch_display_irq_name("accdet"), "irq name: accdet rejected");
    check(!is_touch_display_irq_name("pwrkey"), "irq name: pwrkey rejected");

    // IRQ hex mask parse/format
    check(parse_irq_hex_mask("01") == 1ULL, "irq mask: 01 -> 1");
    check(parse_irq_hex_mask("10") == 0x10ULL, "irq mask: 10 -> 0x10");
    check(parse_irq_hex_mask("40") == 0x40ULL, "irq mask: 40 -> 0x40");
    check(parse_irq_hex_mask("c0") == 0xc0ULL, "irq mask: c0 -> 0xc0");
    check(parse_irq_hex_mask("000000c0") == 0xc0ULL, "irq mask: 000000c0 -> 0xc0");
    check(parse_irq_hex_mask("") == 0ULL, "irq mask: empty -> 0");
    check(parse_irq_hex_mask("garbage") == 0ULL, "irq mask: garbage -> 0");
    check(format_irq_mask_hex(0) == "0" && format_irq_mask_hex(0xc0) == "c0",
          "irq mask: format hex");
    check(parse_irq_hex_mask(format_irq_mask_hex(0x40)) == 0x40ULL &&
              parse_irq_hex_mask(format_irq_mask_hex(0x1)) == 1ULL,
          "irq mask: format roundtrip");

    // IRQ journal restore test on regular files
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            std::string first = root + "/smp_affinity_1";
            std::string second = root + "/smp_affinity_2";
            write_atomic(first, "01\n");
            write_atomic(second, "01\n");
            write_atomic(root + "/irq.tsv", first + "\t01\n" + second + "\t01\n");
            write_atomic(first, "c0\n");
            write_atomic(second, "c0\n");
            std::vector<std::string> errors;
            ok = restore_irq_journal(errors) && errors.empty() &&
                 trim(read_text(first)) == "01" && trim(read_text(second)) == "01" &&
                 !exists(root + "/irq.tsv");
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "irq: journal restore works for regular files");
    }

    // IRQ malformed journal row preserved
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            write_atomic(root + "/irq.tsv", "bad\n");
            std::vector<std::string> errors;
            bool restored = restore_irq_journal(errors);
            ok = !restored && contains(read_text(root + "/irq.tsv"), "bad") && !errors.empty();
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "irq: malformed journal row preserved");
    }

    // trace_json includes irq fields
    {
        g_trace_open = true;
        g_trace.irq_supported = true;
        g_trace.irq_applied = true;
        g_trace.irq_restored = false;
        g_trace.irq_count = 2;
        g_trace.irq_names = "nvt-ts-spi,dsi0";
        std::string tj = trace_json(g_trace);
        check(contains(tj, "\"irq\":{") && contains(tj, "\"supported\":true") &&
                  contains(tj, "\"applied\":true") && contains(tj, "\"restored\":false") &&
                  contains(tj, "\"count\":2") &&
                  contains(tj, "\"names\":\"nvt-ts-spi,dsi0\""),
              "trace_json: irq fields present and correct");
        g_trace_open = false;
    }

    // trace_phase("irq") sets irq_phase_ok
    {
        g_trace_open = true;
        trace_phase("irq", true);
        check(g_trace.irq_phase_ok == true, "trace_phase: irq_phase_ok set to true");
        trace_phase("irq", false);
        check(g_trace.irq_phase_ok == false, "trace_phase: irq_phase_ok set to false");
        g_trace_open = false;
    }

    // R21 regression: a malformed scoped row must remain for the next recovery.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            write_atomic(root + "/proc_prio.tsv", "malformed\n");
            std::vector<std::string> errors;
            bool restored = restore_proc_priorities(PrioScope::Foreground, errors);
            ok = !restored && contains(read_text(root + "/proc_prio.tsv"), "malformed");
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "R21: malformed priority journal is preserved");
    }

    // R21 regression: stale processes and non-fatal priority errors are dropped.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            ProcPriorityEntry base;
            ok = snapshot_proc_priority(getpid(), PrioScope::Foreground, base);
            if (ok) {
                ProcPriorityEntry stale = base;
                stale.start += 1;
                std::ostringstream os;
                append_proc_priority_row(os, stale);
                write_atomic(root + "/proc_prio.tsv", os.str());
                std::vector<std::string> errors;
                bool restored = restore_proc_priorities(PrioScope::All, errors);
                ok = restored && !exists(root + "/proc_prio.tsv") && errors.empty();
            }
            if (ok) {
                ProcPriorityEntry bad = base;
                bad.have_ioprio = true;
                bad.ioprio = 7 << IOPRIO_CLASS_SHIFT;
                std::ostringstream os;
                append_proc_priority_row(os, bad);
                write_atomic(root + "/proc_prio.tsv", os.str());
                std::vector<std::string> errors;
                bool restored = restore_proc_priorities(PrioScope::All, errors);
                ok = restored && !exists(root + "/proc_prio.tsv") && errors.empty();
            }
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "R21: stale/non-fatal priority journal rows are dropped");
    }

    // P0 regression: freeze disabled does nothing; target revalidation
    // rejects stale PID starttime / non-user uid; freeze apply/thaw verifies
    // through the checked freezer path.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            Config off_cfg;
            off_cfg.enable_freeze = false;
            std::vector<TargetProc> targets;
            TargetProc self;
            self.pid = getpid();
            self.uid = static_cast<long>(read_uid(getpid()));
            self.oom = read_oom(getpid());
            self.start = proc_starttime(getpid());
            self.comm = read_comm(getpid());
            self.cmdline = read_cmdline(getpid());
            targets.push_back(self);
            std::vector<FrozenEntry> frozen;
            std::vector<std::string> wl;
            ok = freeze_user_processes(off_cfg, targets, wl, 0, -1, frozen) &&
                 frozen.empty() && !exists(root + "/frozen.tsv");

            Config on_cfg;
            on_cfg.enable_freeze = true;
            on_cfg.freeze_oom_min = -1000;
            on_cfg.freeze_oom_max = 1000;
            std::string why;
            TargetProc stale = self;
            stale.start = self.start + 1;
            stale.uid = 10000;
            ok = ok && !freeze_target_still_valid(stale, on_cfg, wl, 0, -1, why);
            TargetProc low_uid = self;
            low_uid.uid = 9999;
            ok = ok && (read_uid(getpid()) < 10000
                            ? !freeze_target_still_valid(low_uid, on_cfg, wl, 0, -1, why)
                            : true);
            std::vector<std::string> wl_self = {self.comm};
            TargetProc self_target = self;
            self_target.uid = 10000;
            ok = ok && !freeze_target_still_valid(self_target, on_cfg, wl_self, 0, -1, why);

            std::string freezer = root + "/cgroup.freeze";
            write_atomic(freezer, "0\n");
            FrozenEntry fe;
            fe.pid = getpid();
            fe.start = self.start;
            fe.mech = "cgroup2";
            fe.cg = freezer;
            std::string ferr;
            ok = ok && apply_freeze_entry(fe, ferr) && trim(read_text(freezer)) == "1";
            std::vector<std::string> terr;
            ok = ok && thaw_entry(fe, &terr) && trim(read_text(freezer)) == "0";
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "P0: freezer disable/revalidate/apply-thaw regression");
    }

    // P0 regression: bounded Wi-Fi restore retries release an unverifiable
    // low-risk journal and boot_id is removed only after a full restore.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            g_paths.state = root;
            std::vector<std::string> errors;
            write_atomic(root + "/wifi.tsv", "nonexistent_if0\ton\t0\n");
            bool r = restore_wifi_journal(errors);
            ok = !r && exists(root + "/wifi.tsv") &&
                 contains(read_text(root + "/wifi.tsv", 128), "\t1");
            if (ok) {
                write_atomic(root + "/wifi.tsv", "nonexistent_if0\ton\t6\n");
                errors.clear();
                r = restore_wifi_journal(errors);
                ok = r && !exists(root + "/wifi.tsv");
            }
            if (ok) {
                std::string cur_boot = read_boot_id();
                std::string boot = cur_boot.empty() ? std::string("test-boot") : cur_boot;
                write_atomic(root + "/boot_id", boot + "\n");
                write_atomic(root + "/gpu.tsv",
                             "max\t" + root + "/missing_gpu_node\t100\t1\n");
                errors.clear();
                g_restore_attempts.clear();
                bool restored = restore_all();
                ok = !restored && exists(root + "/boot_id");
            }
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "P0: wifi journal bounded release and boot_id kept on failure");
    }

    // R21 regression: remaining TSV files are restored even without boot_id.
    {
        std::string old_state = g_paths.state;
        std::string root = make_selftest_dir();
        bool ok = !root.empty();
        if (ok) {
            std::string state = root + "/state";
            std::string policy = root + "/policy";
            mkdir(state.c_str(), 0700);
            mkdir(policy.c_str(), 0700);
            g_paths.state = state;
            write_atomic(policy + "/scaling_governor", "performance\n");
            write_atomic(policy + "/scaling_min_freq", "774000\n");
            write_atomic(policy + "/scaling_max_freq", "2050000\n");
            write_atomic(state + "/cpu.tsv", policy + "\tschedutil\t774000\t2050000\t1\t0\t1\n");
            ok = restore_all() && trim(read_text(policy + "/scaling_governor")) == "schedutil" &&
                 !exists(state + "/cpu.tsv");
            remove_selftest_dir(state);
            remove_selftest_dir(policy);
            remove_selftest_dir(root);
        }
        g_paths.state = old_state;
        check(ok, "R21: restore works without boot marker");
    }

    // Telemetry/trace regressions: snapshot fallback has non-zero RSS total,
    // trace honestly reports disabled I/O priority and removed page-out.
    {
        ForegroundInfo self_fg;
        self_fg.pid = getpid();
        Snapshot snap = take_snapshot(self_fg);
        check(snap.app.proc_count == 1 && snap.app.rss_kb > 0 &&
                  snap.app.rss_total_kb == snap.app.rss_kb,
              "telemetry: snapshot fallback rss_total equals real rss");
        BoostTrace t;
        std::string tj = trace_json(t);
        check(contains(tj, "\"ioprio\":{\"applied\":false") && !contains(tj, "pageout"),
              "trace: ioprio reported disabled and pageout removed");
        ProcPriorityEntry pe;
        bool snapped = snapshot_proc_priority(getpid(), PrioScope::Foreground, pe);
        int io_before = ioprio_get_process(getpid());
        bool applied = snapped && apply_proc_priority(pe, 0, pe.nice);
        int io_after = ioprio_get_process(getpid());
        check(applied && io_before == io_after,
              "priority: apply leaves I/O priority unchanged");
    }

    printf("SELFTEST %s (%d passed, %d failed)\n", fail == 0 ? "OK" : "FAILED", pass, fail);
    return fail == 0;
}

static void refresh_direct_display_guard(bool force) {
    if (force) {
        g_screen_on.store(true);
        g_proximity_clear.store(true);
        return;
    }
    bool screen_on = false;
    if (!g_hw.backlight.empty()) {
        long long brightness = 0;
        if (read_int(g_hw.backlight, brightness)) screen_on = brightness > 0;
    }
    g_screen_on.store(screen_on);
    bool prox_clear = false;
    Config cfg = config_copy();
    Sensor s;
    if (s.open(cfg.sensor_backend)) {
        s.refresh_proximity();
        prox_clear = !s.prox_near();
        s.close();
    }
    g_proximity_clear.store(prox_clear);
}

static int run_direct_boost(bool dry_run, bool force) {
    g_hw = discover_hardware();
    print_probe_text();
    if (dry_run) {
        Config cfg = config_copy();
        PlanDecision d = choose_plan(force ? true : false);
        printf("{\"dry_run\":true,\"plan\":\"%s\",\"top_app\":%d,"
               "\"desktop\":%s,\"backend\":\"%s\",\"pressure_cpu\":%.2f,"
               "\"pressure_memory\":%.2f,\"boost_duration_sec\":%d,"
               "\"freeze_duration_sec\":%d,\"force\":%s}\n",
               plan_name(d.plan), d.top_pid, d.desktop ? "true" : "false",
               g_sensor_backend.c_str(), d.pressure_cpu, d.pressure_mem,
               cfg.boost_duration_sec, cfg.freeze_duration_sec,
               force ? "true" : "false");
        return 0;
    }
    // One direct boost at a time, sharing the daemon pidfile flock. If a
    // daemon or another direct boost owns the lock, refuse to run in parallel.
    UniqueFd boost_lock;
    {
        int fd = open(g_paths.pidfile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) {
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
                boost_lock.reset(fd);
            } else {
                close(fd);
                LOGE("boost", "direct boost rejected: pid lock is held by another instance");
                return 4;
            }
        }
    }
    g_started_ms = now_ms();
    if (!restore_all()) {
        LOGE("restore", "direct boost rejected: previous state is not restored");
        return 6;
    }
    refresh_direct_display_guard(force);
    execute_boost("manual", true, force);
    write_status();
    std::string result;
    {
        std::lock_guard<std::mutex> lk(g_status_mu);
        result = g_last_result;
    }
    return (result == "partial" || result == "journal_dirty" || result == "suppressed")
               ? 6 : 0;
}

static int usage() {
    printf("shake_boostd %s\n", kVersion);
    printf("usage: shake_boostd [--daemon] [--module DIR] [--runtime-dir DIR] "
           "[--config-dir DIR]\n"
           "       shake_boostd --probe [--json]\n"
           "       shake_boostd --status [--json]\n"
           "       shake_boostd --restore\n"
           "       shake_boostd --boost-once [--force] [--dry-run]\n"
           "       shake_boostd --vibrate MS\n"
           "       shake_boostd --selftest\n"
           "       shake_boostd --version\n");
    return 0;
}

int main(int argc, char** argv) {
    std::string module_arg, runtime_arg, config_arg;
    bool do_probe = false, do_status = false, do_restore = false;
    bool do_boost = false, dry_run = false, force = false;
    bool do_selftest = false, do_daemon = false;
    bool do_vibrate = false;
    int vibrate_arg = 500;
    bool json = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--daemon") do_daemon = true;
        else if (a == "--probe") do_probe = true;
        else if (a == "--status") do_status = true;
        else if (a == "--restore") do_restore = true;
        else if (a == "--boost-once") do_boost = true;
        else if (a == "--selftest") do_selftest = true;
        else if (a == "--vibrate" && i + 1 < argc) {
            do_vibrate = true;
            vibrate_arg = atoi(argv[++i]);
        }
        else if (a == "--dry-run") dry_run = true;
        else if (a == "--force") force = true;
        else if (a == "--json") json = true;
        else if (a == "--version") {
            printf("%s (%d)\n", kVersion, kVersionCode);
            return 0;
        } else if (a == "--help" || a == "-h") {
            return usage();
        } else if (a == "--module" && i + 1 < argc) {
            module_arg = argv[++i];
        } else if (a == "--runtime-dir" && i + 1 < argc) {
            runtime_arg = argv[++i];
        } else if (a == "--config-dir" && i + 1 < argc) {
            config_arg = argv[++i];
        } else {
            fprintf(stderr, "unknown argument: %s\n", a.c_str());
            return 2;
        }
    }

    set_default_paths(module_arg, runtime_arg, config_arg);
    mkdir_p(g_paths.runtime);
    mkdir_p(g_paths.state);
    mkdir_p(g_paths.module_logs);
    mkdir_p(g_paths.runtime_logs);

    static RotatingLog log;
    static RotatingLog decisions;
    static RotatingLog tracelog;
    Config initial = config_copy();
    log.open(g_paths.module_logs + "/daemon.log",
             static_cast<size_t>(initial.log_max_kb) * 1024);
    decisions.open(g_paths.module_logs + "/decisions.log",
                   static_cast<size_t>(initial.log_max_kb) * 1024);
    tracelog.open(g_paths.module_logs + "/boost_trace.log",
                  static_cast<size_t>(initial.log_max_kb) * 1024);
    g_log = &log;
    g_decisions = &decisions;
    g_tracelog = &tracelog;
    load_config();
    initial = config_copy();
    log.open(g_paths.module_logs + "/daemon.log",
             static_cast<size_t>(initial.log_max_kb) * 1024);
    decisions.open(g_paths.module_logs + "/decisions.log",
                   static_cast<size_t>(initial.log_max_kb) * 1024);
    tracelog.open(g_paths.module_logs + "/boost_trace.log",
                  static_cast<size_t>(initial.log_max_kb) * 1024);

    if (do_selftest) {
        return selftest() ? 0 : 7;
    }
    if (do_status) {
        std::string st = trim(read_text(g_paths.state + "/status.json", 65536));
        if (st.empty()) {
            printf("{\"running\":false,\"daemon\":\"not started\"}\n");
            return 0;
        }
        // The daemon does not scan /proc every two seconds; the CLI adds the
        // live foreground context so --status shows what a shake would do.
        if (st.back() == '}') {
            st.pop_back();
            st += ",\"foreground\":" + foreground_json() + "}";
        }
        printf("%s\n", st.c_str());
        return 0;
    }
    if (do_probe) {
        g_hw = discover_hardware();
        if (json) printf("%s\n", probe_json().c_str());
        else print_probe_text();
        return 0;
    }
    if (do_vibrate) {
        g_hw = discover_hardware();
        int ms = vibrate_arg > 0 ? vibrate_arg : 500;
        VibrateResult vr = vibrate(ms);
        printf("vibrate %d ms via %s (ok=%d fallback=%d %s)\n", ms,
               g_hw.vibrator.empty() ? "none" : g_hw.vibrator.c_str(),
               vr.ok ? 1 : 0, vr.fallback ? 1 : 0, vr.detail.c_str());
        return vr.ok ? 0 : 5;
    }
    if (do_restore) {
        // CLI recovery must discover Wi-Fi/cgroup/hardware so wifi.tsv is
        // restored by interface name and not failed by an empty g_hw.wifi.
        g_hw = discover_hardware();
        bool ok = restore_all();
        write_status();
        return ok ? 0 : 6;
    }
    if (do_boost) {
        long long pid = read_int_or(g_paths.pidfile, 0);
        if (!dry_run && pid > 0 && kill(static_cast<pid_t>(pid), 0) == 0 &&
            read_comm(static_cast<pid_t>(pid)) == "shake_boostd") {
            if (kill(static_cast<pid_t>(pid), SIGUSR1) == 0) {
                LOGI("cli", "SIGUSR1 sent to pid %lld", pid);
                return 0;
            }
        }
        return run_direct_boost(dry_run, force);
    }
    if (!do_probe && !do_status && !do_restore && !do_boost && !do_selftest && !do_vibrate) {
        // Default mode, with or without option arguments: run the daemon.
        do_daemon = true;
    }
    if (!do_daemon) return usage();

    UniqueFd lock = acquire_pidfile();
    if (!lock.valid()) return 3;

    Daemon daemon;
    return daemon.run();
}

#include "rootless_instance.h"
#include "vulkan_stage.h"
#include "gpu_path.h"
#include "../utils/vine_utils.h"
#include "../display/vinefb.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace vine::rootless {

namespace {

const char* const kStateNames[] = {"stopped", "booting", "running", "error", "paused"};
const int64_t kBinderdStartMs = 10000;

// Android's default PATH (init sets it, init.environ.rc does not)
const char* const kGuestPath =
    "/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:/system_ext/bin:/system/bin:/system/xbin:"
    "/odm/bin:/vendor/bin:/vendor/xbin";

std::vector<char*> cstrings(const std::vector<std::string>& v) {
    std::vector<char*> out;
    for (const auto& s : v) out.push_back(const_cast<char*>(s.c_str()));
    out.push_back(nullptr);
    return out;
}

// Every fd but 0-2 and `keep`, for a forked child that is not about to exec
// (and before exec too: the helper's pipes must not leak into guests)
void close_other_fds(int keep = -1) {
    std::vector<int> fds;
    if (DIR* d = opendir("/proc/self/fd")) {
        while (dirent* e = readdir(d)) {
            const int fd = atoi(e->d_name);
            if (fd > 2 && fd != keep && fd != dirfd(d)) fds.push_back(fd);
        }
        closedir(d);
    }
    for (int fd : fds) close(fd);
}

// stdin from /dev/null, stdout and stderr to `out_fd`
void redirect_stdio(int out_fd) {
    const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null >= 0) dup2(null, 0);
    if (out_fd >= 0) {
        dup2(out_fd, 1);
        dup2(out_fd, 2);
    }
}

int open_log(const std::string& path, bool truncate) {
    return open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | (truncate ? O_TRUNC : 0), 0644);
}

// A host process of the instance: dies with the helper. extra_env is
// "NAME=value" entries added to the inherited environment for this child only.
pid_t spawn(const std::vector<std::string>& argv, const std::string& cwd, const std::string& log_path,
            const std::vector<std::string>& extra_env = {}) {
    const int log = open_log(log_path, true);
    const pid_t pid = fork();
    if (pid != 0) {
        if (log >= 0) close(log);
        return pid;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    redirect_stdio(log);
    close_other_fds();
    if (chdir(cwd.c_str()) != 0) _exit(126);
    auto args = cstrings(argv);
    // A variable we set for the child wins: the loader reads the first match, so
    // an inherited LD_LIBRARY_PATH would silently shadow the one we pass.
    auto shadowed = [&extra_env](const char* entry) {
        const std::string kv(entry);
        const size_t eq = kv.find('=');
        if (eq == std::string::npos) return false;
        for (const auto& extra : extra_env) {
            if (extra.compare(0, eq + 1, kv, 0, eq + 1) == 0) return true;
        }
        return false;
    };
    std::vector<char*> env;
    for (char** e = environ; e && *e; ++e) {
        if (!shadowed(*e)) env.push_back(*e);
    }
    for (const auto& kv : extra_env) env.push_back(const_cast<char*>(kv.c_str()));
    env.push_back(nullptr);
    execve(args[0], args.data(), env.data());
    fprintf(stderr, "exec %s: %s\n", args[0], strerror(errno));
    _exit(127);
}

pid_t parent_of(pid_t pid) {
    const auto stat = read_file_prefix("/proc/" + std::to_string(pid) + "/stat", 1024);
    if (!stat) return -1;
    const size_t close_paren = stat->rfind(')');
    if (close_paren == std::string::npos) return -1;
    int ppid = -1;
    char state = 0;
    return sscanf(stat->c_str() + close_paren + 1, " %c %d", &state, &ppid) == 2 ? ppid : -1;
}

std::vector<pid_t> all_pids() {
    std::vector<pid_t> pids;
    if (DIR* d = opendir("/proc")) {
        while (dirent* e = readdir(d)) {
            const pid_t p = atoi(e->d_name);
            if (p > 0) pids.push_back(p);
        }
        closedir(d);
    }
    return pids;
}

std::vector<pid_t> children_of(pid_t parent) {
    std::vector<pid_t> out;
    for (pid_t p : all_pids())
        if (parent_of(p) == parent) out.push_back(p);
    return out;
}

// Every process below `root` right now
std::vector<pid_t> descendants_of(pid_t root) {
    std::vector<std::pair<pid_t, pid_t>> links;
    for (pid_t p : all_pids()) links.emplace_back(p, parent_of(p));
    std::vector<pid_t> out, frontier{root};
    while (!frontier.empty()) {
        const pid_t parent = frontier.back();
        frontier.pop_back();
        for (const auto& [child, ppid] : links) {
            if (ppid == parent) {
                out.push_back(child);
                frontier.push_back(child);
            }
        }
    }
    return out;
}

// As a subreaper: kill every child until none is left (orphaned
// grandchildren become children as their parents die)
void kill_own_tree() {
    const int64_t deadline = monotonic_ms() + 5000;
    while (monotonic_ms() < deadline) {
        while (waitpid(-1, nullptr, WNOHANG) > 0) {
        }
        const auto kids = children_of(getpid());
        if (kids.empty()) {
            if (waitpid(-1, nullptr, WNOHANG) < 0 && errno == ECHILD) return;
        }
        for (pid_t k : kids) kill(k, SIGKILL);
        usleep(10000);
    }
}

// The keeper: subreaper for init and everything it starts. Exits with
// init's status (128 + signal when killed) after killing the rest, or
// with 0 after a SIGTERM.
[[noreturn]] void keeper_main(const std::vector<std::string>& argv, const std::vector<std::string>& env,
                              const std::string& cwd, int log, int report_fd) {
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    redirect_stdio(log);
    close_other_fds(report_fd);
    sigset_t set;
    sigemptyset(&set);
    for (int s : {SIGCHLD, SIGTERM, SIGINT, SIGHUP}) sigaddset(&set, s);
    sigprocmask(SIG_BLOCK, &set, nullptr);

    const pid_t init = fork();
    if (init == 0) {
        sigprocmask(SIG_UNBLOCK, &set, nullptr);
        close(report_fd);
        if (chdir(cwd.c_str()) != 0) _exit(126);
        auto args = cstrings(argv);
        auto envp = cstrings(env);
        execve(args[0], args.data(), envp.data());
        fprintf(stderr, "exec %s: %s\n", args[0], strerror(errno));
        _exit(127);
    }
    (void)!write(report_fd, &init, sizeof init);
    close(report_fd);
    if (init < 0) _exit(125);
    for (;;) {
        siginfo_t info{};
        if (sigwaitinfo(&set, &info) < 0) continue;
        if (info.si_signo != SIGCHLD) {
            kill_own_tree();
            _exit(0);
        }
        int st = 0;
        for (pid_t w; (w = waitpid(-1, &st, WNOHANG)) > 0;) {
            if (w != init) continue;
            const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            fprintf(stderr, "--- init exited: %d\n", code);
            kill_own_tree();
            _exit(code);
        }
    }
}

// Waits up to timeout_ms for pid, SIGKILLs it after that
void reap(pid_t& pid, int signal_first, int timeout_ms) {
    if (pid <= 0) return;
    if (signal_first) kill(pid, signal_first);
    const int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        const pid_t w = waitpid(pid, nullptr, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) break;
        if (monotonic_ms() >= deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            break;
        }
        usleep(20000);
    }
    pid = -1;
}

// True once pid has exited (reaped), with its exit code
bool exited(pid_t pid, int* code) {
    if (pid <= 0) return false;
    int st = 0;
    const pid_t w = waitpid(pid, &st, WNOHANG);
    if (w != pid) return false;
    if (code) *code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return true;
}

// The last `lines` lines of a file, NULs (kmsg records) as line breaks
// The last n lines of a string already in memory
std::string tail_of(const std::string& text, size_t lines) {
    size_t at = text.size();
    for (size_t i = 0; i < lines; ++i) {
        if (at == 0) break;
        const size_t nl = text.rfind('\n', at - 1);
        if (nl == std::string::npos) {
            at = 0;
            break;
        }
        at = nl;
    }
    return at == 0 ? text : text.substr(at + 1);
}

// The first n lines of a string already in memory
std::string head_of(const std::string& text, size_t lines) {
    size_t at = 0;
    for (size_t i = 0; i < lines; ++i) {
        const size_t nl = text.find('\n', at);
        if (nl == std::string::npos) return text;
        at = nl + 1;
    }
    return text.substr(0, at);
}

std::string tail_file(const std::string& path, size_t lines, size_t max_bytes = 65536) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    struct stat st{};
    fstat(fd, &st);
    const off_t from = st.st_size > (off_t)max_bytes ? st.st_size - (off_t)max_bytes : 0;
    std::string text(st.st_size - from, '\0');
    const ssize_t n = pread(fd, text.data(), text.size(), from);
    close(fd);
    text.resize(n > 0 ? (size_t)n : 0);
    std::replace(text.begin(), text.end(), '\0', '\n');
    auto all = split_lines(text);
    all.erase(std::remove(all.begin(), all.end(), std::string()), all.end());
    const size_t first = all.size() > lines ? all.size() - lines : 0;
    std::string out;
    for (size_t i = first; i < all.size(); ++i) out += all[i] + "\n";
    return out;
}

} // namespace

const char* state_name(Instance::State s) { return kStateNames[(int)s]; }

Instance::Instance(InstanceConfig cfg) : cfg_(std::move(cfg)), layout_(layout_for(cfg_.path)) {}

Instance::~Instance() { teardown(); }

bool Instance::start(std::string* error) {
    if (active()) {
        if (error) *error = "instance is already running";
        return false;
    }
    for (const char* tool : {"libtawcroot.so", "libbinderd.so", "libvine_wl.so", "libvine_pulse.so", "libvine_lmkd.so"}) {
        if (!is_regular_file(cfg_.lib_dir + "/" + tool)) {
            if (error) *error = std::string("this build has no ") + tool;
            return false;
        }
    }
    for (const char* tool : {"libvine_kumquat.so", "libgfxstream_backend.so", "libvine_vk_gfxstream.so"}) {
        if (cfg_.gpu && !is_regular_file(cfg_.lib_dir + "/" + tool)) {
            if (error) *error = "this build has no GPU acceleration";
            return false;
        }
    }
    if (!mkdirs(layout_.logs)) {
        if (error) *error = "could not create " + layout_.logs;
        return false;
    }
    error_.clear();
    booted_ = false;
    const std::string log_path = layout_.logs + "/prepare.log";
    const int log = open_log(log_path, true);
    prep_pid_ = fork();
    if (prep_pid_ == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(log);
        close_other_fds();
        PrepOptions o;
        o.lib_dir = cfg_.lib_dir;
        o.dpi = cfg_.dpi;
        o.host_has_32bit = cfg_.host_has_32bit;
        o.gpu = cfg_.gpu;
        o.vulkan = cfg_.vulkan;
        o.ram_mb = cfg_.ram_mb;
        std::string why;
        const bool ok = extract_rootfs(layout_, &why) && prepare_rootfs(layout_, o, &why);
        if (!ok) fprintf(stderr, "%s\n", why.c_str());
        _exit(ok ? 0 : 1);
    }
    if (log >= 0) close(log);
    if (prep_pid_ < 0) {
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    state_ = State::Booting;
    phase_ = Phase::Preparing;
    phase_since_ms_ = monotonic_ms();
    return true;
}

// Loads the staged libraries in a child process, dependencies first, and then
// the driver - the same order kumquat's loader will see. Done in a child so the
// vendor libraries never end up in this long-lived process's global scope, and
// so a driver that aborts on load takes only the child with it.
std::string probe_staged_driver(const std::string& dir, const std::string& driver) {
    int fds[2];
    if (pipe(fds) != 0) return std::string("probe: pipe: ") + strerror(errno);
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return std::string("probe: fork: ") + strerror(errno);
    }
    if (pid == 0) {
        close(fds[0]);
        std::string result;
        std::vector<std::string> pending;
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d)) {
                const std::string name = e->d_name;
                if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0 && dir + "/" + name != driver)
                    pending.push_back(dir + "/" + name);
            }
            closedir(d);
        }
        for (bool progress = true; progress && !pending.empty();) {
            progress = false;
            for (size_t i = 0; i < pending.size();) {
                if (dlopen(pending[i].c_str(), RTLD_NOW | RTLD_GLOBAL)) {
                    pending.erase(pending.begin() + (long)i);
                    progress = true;
                } else {
                    ++i;
                }
            }
        }
        if (!pending.empty()) {
            result = "probe: cannot load " + pending.front().substr(dir.size() + 1);
        } else if (void* h = dlopen(driver.c_str(), RTLD_NOW)) {
            result = "probe: loads";
            dlclose(h);
        } else {
            const char* err = dlerror();
            result = std::string("probe: does not load: ") + (err ? err : "unknown");
        }
        result += "\n";
        ssize_t ignored = write(fds[1], result.data(), result.size());
        (void)ignored;
        _exit(0);
    }
    close(fds[1]);
    std::string out;
    char buf[256];
    for (ssize_t n = 0; (n = read(fds[0], buf, sizeof buf)) > 0;) out.append(buf, (size_t)n);
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (out.empty()) return "probe: the loader child died before reporting";
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

bool Instance::launch_services(std::string* error) {
    const std::string lib = cfg_.lib_dir + "/";
    const std::string& W = layout_.work;
    // Paths relative to W: the app data dir leaves no room in sun_path
    binderd_pid_ = spawn({lib + "libbinderd.so", "binderfs"}, W, layout_.logs + "/binderd.log");
    wl_pid_ = spawn({lib + "libvine_wl.so", "--socket", "run/wayland-0", "--vinefb", layout_.vinefb, "--create",
                     std::to_string(cfg_.width) + "x" + std::to_string(cfg_.height), "--input", "input",
                     "--refresh", std::to_string(std::clamp(cfg_.refresh_hz, 1, 240))},
                    W, layout_.logs + "/vine_wl.log");
    pulse_pid_ = spawn({lib + "libvine_pulse.so", "--socket", "run/pulse/native"}, W, layout_.logs + "/vine_pulse.log");
    // The guest's GPU and gralloc service, its sockets in /run/user/1000
    if (cfg_.gpu) {
        const std::string staged = layout_.work + "/vkicd";
        const VulkanStage stage = stage_vendor_vulkan(staged, {cfg_.lib_dir});
        const std::string& driver = stage.driver;
        // Record what the renderer was given, and whether the library actually
        // loads here: a missing dependency shows up as dlerror() instead of a
        // Vulkan-less kumquat and a SurfaceFlinger crash loop.
        std::string note = "staged " + std::to_string(stage.files) + " file(s) into " + staged + "\n";
        if (!stage.source.empty()) note += "source: " + stage.source + "\n";
        for (const auto& name : stage.names) note += "  " + name + "\n";
        if (!stage.error.empty()) note += "stage error: " + stage.error + "\n";
        if (driver.empty()) {
            note += "no Vulkan driver; kumquat will try the platform loader\n";
        } else {
            note += "driver: " + driver + "\n";
            note += probe_staged_driver(staged, driver) + "\n";
        }
        std::vector<std::string> kumquat_env;
        // Which capset the host serves has to match what the guest's EGL driver
        // can speak. With gfxstream's guest encoder staged, the guest's GLES
        // runs on the host's GLES and the host needs the GLES capset (and
        // ANDROID_EGL_ON_EGL, or gfxstream takes the Vulkan path anyway).
        // Without it the guest is on ANGLE over the host's Vulkan, and asking
        // for GLES only breaks it: the host then builds EGL-on-EGL buffers the
        // Vulkan renderer refuses ("Data buffers should be vulkanOnly").
        // Only what was actually staged decides the capset (gpu_path.h). The
        // encoder sitting in the APK's lib dir means nothing if the guest was
        // never given it.
        bool guest_gles = false;
        if (gpu_path::stage_gles_encoder(cfg_.vulkan)) {
            for (const char* name : {"libEGL_gfxstream.so", "libEGL_emulation.so"}) {
                if (is_regular_file(cfg_.lib_dir + "/" + name)) {
                    guest_gles = true;
                    break;
                }
            }
        }
        if (guest_gles) {
            kumquat_env.push_back("VINE_GPU_CAPS=gfxstream-gles");
            kumquat_env.push_back("ANDROID_EGL_ON_EGL=1");
            note += "host capset: gfxstream-gles (guest EGL is gfxstream's)\n";
        } else {
            kumquat_env.push_back("VINE_GPU_CAPS=gfxstream-vulkan");
            note += "host capset: gfxstream-vulkan (no guest GLES encoder; EGL-on-EGL off)\n";
        }
        // gfxstream takes ANDROID_EMU_VK_LOADER_PATH to be a *loader*, and a raw
        // vendor driver is not one: pointed at the staged copy it dlopens, is
        // logged as "Added library", and then finds no dispatch table at all
        // ("Dispatch is invalid"). The platform loader is a loader, it is the one
        // the probe already brought an instance, a device and an EGL context up
        // through, and it finds the vendor ICD itself.
        const char* const platform_loader = "/system/lib64/libvulkan.so";
        std::string loader_path;
        if (is_regular_file(platform_loader)) {
            loader_path = platform_loader;
        } else if (!stage.source.empty() && is_regular_file(stage.source)) {
            loader_path = stage.source;
        } else {
            loader_path = driver;
        }
        if (!loader_path.empty()) {
            kumquat_env.push_back("ANDROID_EMU_VK_LOADER_PATH=" + loader_path);
            note += "loader: " + loader_path + "\n";
        }
        // A driver loaded from a private copy needs its own vendor dependencies
        // from that copy: the app's namespace cannot see /vendor/lib64, and the
        // linker does not look in the library's own directory. The directory
        // holds vendor libraries only - anything the platform provides is left
        // out of the staging - so putting it on the path cannot change how the
        // platform's own libraries resolve.
        if (stage.files > 0) kumquat_env.push_back("LD_LIBRARY_PATH=" + staged);
        kumquat_pid_ = spawn({lib + "libvine_kumquat.so", "kumquat-gpu-0", "vine-gralloc",
                              vine::display::gpu_ahb_socket(layout_.vinefb)}, layout_.run,
                             layout_.logs + "/vine_kumquat.log", kumquat_env);
        if (FILE* f = fopen((layout_.logs + "/vulkan-driver.txt").c_str(), "w")) {
            fputs(note.c_str(), f);
            fclose(f);
        }
    }
    if (binderd_pid_ < 0 || wl_pid_ < 0 || pulse_pid_ < 0 || (cfg_.gpu && kumquat_pid_ < 0)) {
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    return true;
}

static std::vector<std::string> binds(const Layout& l) {
    std::vector<std::string> out;
    for (const auto& b : std::vector<std::string>{
             l.binderfs + ":/dev/binderfs", l.data + ":/data", "/proc:/proc", "/sys:/sys", "/dev/null:/dev/null",
             "/dev/zero:/dev/zero", "/dev/random:/dev/random", "/dev/urandom:/dev/urandom", "/dev/ptmx:/dev/ptmx",
             "/dev/pts:/dev/pts", l.run + ":/run/user/1000"}) {
        out.push_back("-b");
        out.push_back(b);
    }
    return out;
}

// Milliseconds since the host booted, for INIT_STARTED_AT below.
static long long ms_since_boot() {
    const auto text = read_file("/proc/uptime");
    if (!text) return 0;
    return static_cast<long long>(strtod(text->c_str(), nullptr) * 1000.0);
}

std::vector<std::string> Instance::guest_env() const {
    std::vector<std::string> env;
    bool has_path = false;
    for (const auto& [k, v] : parse_environ_rc(read_file(layout_.rootfs + "/init.environ.rc").value_or(""))) {
        env.push_back(k + "=" + v);
        has_path = has_path || k == "PATH";
    }
    if (!has_path) env.push_back(std::string("PATH=") + kGuestPath);
    // Android 10's init second stage reads these two without a null check:
    //   property_set("ro.boottime.init", getenv("INIT_STARTED_AT"));
    // and property_set takes a const std::string&, so a missing variable is a
    // strlen(NULL) in the first thing init does after parsing the device tree.
    // init segfaults, the panic handler calls RebootSystem, reboot() is ENOSYS
    // inside the app, and init spins logging "Reboot ending" until it dies.
    // First stage normally sets both; we start init at second_stage, so we set
    // them here. Android 13's init guards both with an if, which is why the 20
    // image boots with no first stage at all. (docs/rootless-boot.md)
    env.push_back("INIT_STARTED_AT=" + std::to_string(ms_since_boot()));
    env.push_back("INIT_SELINUX_TOOK=0");
    return env;
}

bool Instance::launch_init(std::string* error) {
    std::vector<std::string> argv = {cfg_.lib_dir + "/libtawcroot.so", "-r", layout_.rootfs, "--init", "--all-caps", "--fake-net", "--cgroup", "--owners"};
    for (const auto& b : binds(layout_)) argv.push_back(b);
    for (const char* a : {"--", "/system/bin/init", "second_stage"}) argv.push_back(a);
    const auto env = guest_env();

    int report[2];
    if (pipe2(report, O_CLOEXEC) != 0) {
        if (error) *error = std::string("pipe: ") + strerror(errno);
        return false;
    }
    const int log = open_log(layout_.logs + "/init.log", true);
    keeper_pid_ = fork();
    if (keeper_pid_ == 0) {
        close(report[0]);
        keeper_main(argv, env, layout_.rootfs, log, report[1]); // init (and every service it forks) starts at the guest's /
    }
    close(report[1]);
    if (log >= 0) close(log);
    if (keeper_pid_ < 0) {
        close(report[0]);
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    pid_t init = -1;
    const bool got = read(report[0], &init, sizeof init) == (ssize_t)sizeof init;
    close(report[0]);
    init_pid_ = got ? init : -1;
    return true;
}

void Instance::poll() {
    for (auto it = detached_.begin(); it != detached_.end();) {
        if (exited(*it, nullptr)) it = detached_.erase(it);
        else ++it;
    }
    if (!active()) return;
    int code = 0;
    std::string why;
    switch (phase_) {
    case Phase::Preparing:
        if (!exited(prep_pid_, &code)) return;
        prep_pid_ = -1;
        if (code != 0) {
            const std::string msg = tail_file(layout_.logs + "/prepare.log", 1);
            return fail("Preparing the rootfs failed: " + (msg.empty() ? "exit " + std::to_string(code) : msg.substr(0, msg.size() - 1)));
        }
        if (!launch_services(&why)) return fail(why);
        phase_ = Phase::WaitBinderd;
        phase_since_ms_ = monotonic_ms();
        return;
    case Phase::WaitBinderd:
        if (exited(binderd_pid_, &code)) {
            binderd_pid_ = -1;
            return fail("binderd exited (" + std::to_string(code) + ")");
        }
        if (!path_exists(layout_.binderfs + "/ready")) {
            if (monotonic_ms() - phase_since_ms_ > kBinderdStartMs) fail("binderd did not start");
            return;
        }
        if (!launch_init(&why)) return fail(why);
        phase_ = Phase::Booting;
        phase_since_ms_ = monotonic_ms();
        return;
    case Phase::Booting:
    case Phase::Up:
        break;
    case Phase::Idle:
        return;
    }
    if (exited(keeper_pid_, &code)) {
        keeper_pid_ = -1;
        return fail("Android stopped (init exited with " + std::to_string(code) + ")");
    }
    if (exited(binderd_pid_, &code)) {
        binderd_pid_ = -1;
        return fail("binderd exited (" + std::to_string(code) + ")");
    }
    if (exited(wl_pid_, &code)) {
        wl_pid_ = -1;
        return fail("The display server exited (" + std::to_string(code) + ")");
    }
    if (exited(kumquat_pid_, &code)) {
        kumquat_pid_ = -1;
        return fail("The GPU server exited (" + std::to_string(code) + ")");
    }
    if (logcat_pid_ > 0 && exited(logcat_pid_, nullptr)) logcat_pid_ = -1;
    if (pulse_pid_ > 0 && exited(pulse_pid_, nullptr)) pulse_pid_ = -1; // the guest goes on without sound
    if (phase_ == Phase::Booting || phase_ == Phase::Up) start_logcat_capture();
    if (phase_ == Phase::Booting) {
        // A guest that stalls leaves no evidence unless it is collected while it
        // is still alive, and by then logcat has something to say.
        if (monotonic_ms() - last_capture_ms_ > 10000) {
            last_capture_ms_ = monotonic_ms();
            capture_guest_diagnostics("still booting");
        }
        if (path_exists(layout_.run + "/boot_completed")) {
            booted_ = true;
            phase_ = Phase::Up;
            if (state_ == State::Booting) state_ = State::Running;
            capture_guest_diagnostics("booted");
            booted_ms_ = monotonic_ms();
            settled_captured_ = false;
        } else if (monotonic_ms() - phase_since_ms_ > (int64_t)cfg_.boot_timeout_s * 1000) {
            fail("Android did not finish booting in " + std::to_string(cfg_.boot_timeout_s) + " s");
        }
    }
    // boot.sh's boot-complete stage runs on the same sys.boot_completed=1
    // trigger as the guest's own boot_completed file, and its fetched probe
    // writes /data/magisk-boot.log. One more capture after it has had time to
    // finish puts the complete log into the bundle.
    if (phase_ == Phase::Up && !settled_captured_ && booted_ms_ > 0 && monotonic_ms() - booted_ms_ > 15000) {
        settled_captured_ = true;
        capture_guest_diagnostics("booted, settled");
    }
}

void Instance::fail(const std::string& why) {
    // Before teardown: once the guest is gone there is nothing left to ask.
    capture_guest_diagnostics(why);
    teardown();
    error_ = why;
    state_ = State::Error;
}

void Instance::teardown() {
    if (state_ == State::Paused) resume();
    reap(prep_pid_, SIGKILL, 1000);
    reap(keeper_pid_, SIGTERM, 8000);
    reap(binderd_pid_, SIGTERM, 2000);
    reap(kumquat_pid_, SIGTERM, 2000);
    reap(wl_pid_, SIGTERM, 2000);
    reap(pulse_pid_, SIGTERM, 2000);
    reap(logcat_pid_, SIGTERM, 1000);
    logcat_pid_ = -1;
    for (pid_t& p : detached_) reap(p, SIGKILL, 1000);
    detached_.clear();
    if (input_fd_ >= 0) close(input_fd_);
    input_fd_ = -1;
    init_pid_ = -1;
    phase_ = Phase::Idle;
}

void Instance::stop() {
    teardown();
    error_.clear();
    state_ = State::Stopped;
}

bool Instance::pause() {
    if (state_ != State::Running || keeper_pid_ <= 0) return false;
    // Twice: a process forked during the first pass is caught by the second
    for (int pass = 0; pass < 2; ++pass)
        for (pid_t p : descendants_of(keeper_pid_)) kill(p, SIGSTOP);
    state_ = State::Paused;
    return true;
}

bool Instance::resume() {
    if (state_ != State::Paused) return false;
    if (keeper_pid_ > 0)
        for (pid_t p : descendants_of(keeper_pid_)) kill(p, SIGCONT);
    state_ = State::Running;
    return true;
}

std::vector<std::string> Instance::exec_argv(const std::vector<std::string>& argv) const {
    std::vector<std::string> out = {cfg_.lib_dir + "/libtawcroot.so", "-r", layout_.rootfs, "--owners"};
    for (const auto& b : binds(layout_)) out.push_back(b);
    for (const char* a : {"--", "/system/bin/sh", "-c", "exec \"$@\"", "sh"}) out.push_back(a);
    out.insert(out.end(), argv.begin(), argv.end());
    return out;
}

ExecResult Instance::exec(const std::vector<std::string>& argv, int timeout_ms) const {
    ExecResult r;
    if (phase_ != Phase::Booting && phase_ != Phase::Up) {
        r.error = "instance is not running";
        return r;
    }
    const auto args = exec_argv(argv);
    const auto env = guest_env();
    int out[2];
    if (pipe2(out, O_CLOEXEC) != 0) {
        r.error = std::string("pipe: ") + strerror(errno);
        return r;
    }
    const pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(out[1]);
        close_other_fds();
        if (chdir(layout_.rootfs.c_str()) != 0) _exit(126);
        auto a = cstrings(args);
        auto e = cstrings(env);
        execve(a[0], a.data(), e.data());
        _exit(127);
    }
    close(out[1]);
    if (pid < 0) {
        close(out[0]);
        r.error = std::string("fork: ") + strerror(errno);
        return r;
    }
    const int64_t deadline = monotonic_ms() + timeout_ms;
    char buf[4096];
    for (;;) {
        const int64_t left = deadline - monotonic_ms();
        if (left <= 0) {
            r.timed_out = true;
            break;
        }
        pollfd p{out[0], POLLIN, 0};
        const int pr = ::poll(&p, 1, (int)std::min<int64_t>(left, 1000));
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        const ssize_t n = read(out[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (r.output.size() < (1u << 20)) r.output.append(buf, (size_t)n);
    }
    close(out[0]);
    if (r.timed_out) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    r.exit_code = r.timed_out ? -1 : (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return r;
}

void Instance::exec_detached(const std::vector<std::string>& argv) {
    if (phase_ != Phase::Booting && phase_ != Phase::Up) return;
    const auto args = exec_argv(argv);
    const auto env = guest_env();
    const pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(-1);
        const int null = open("/dev/null", O_WRONLY);
        if (null >= 0) {
            dup2(null, 1);
            dup2(null, 2);
        }
        close_other_fds();
        if (chdir(layout_.rootfs.c_str()) != 0) _exit(126);
        auto a = cstrings(args);
        auto e = cstrings(env);
        execve(a[0], a.data(), e.data());
        _exit(127);
    }
    if (pid > 0) detached_.push_back(pid);
}

bool Instance::send_input(const std::string& line) {
    if (phase_ != Phase::Booting && phase_ != Phase::Up) return false;
    const std::string msg = line + "\n";
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (input_fd_ < 0) {
            // Through a dir fd: the socket's full path does not fit in sun_path
            const int dir = open(layout_.work.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (dir < 0) return false;
            sockaddr_un sa{};
            sa.sun_family = AF_UNIX;
            snprintf(sa.sun_path, sizeof sa.sun_path, "/proc/self/fd/%d/input", dir);
            const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            const bool ok = fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
            close(dir);
            if (!ok) {
                if (fd >= 0) close(fd);
                return false;
            }
            timeval tv{0, 200000};
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
            input_fd_ = fd;
        }
        if (send(input_fd_, msg.data(), msg.size(), MSG_NOSIGNAL) == (ssize_t)msg.size()) return true;
        close(input_fd_);
        input_fd_ = -1;
    }
    return false;
}

bool Instance::start_logcat_capture() {
    if (logcat_pid_ > 0) return true;
    // logd may not be listening for the first second of init; retry, but not in
    // a fork storm.
    if (monotonic_ms() - logcat_started_ms_ < 2000) return false;
    logcat_started_ms_ = monotonic_ms();
    const std::string path = layout_.logs + "/logcat.txt";
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 16 * 1024 * 1024) {
        // A stalled boot can log for a long time; keep the stream bounded.
        reap(logcat_pid_, SIGTERM, 1000);
        logcat_pid_ = -1;
        truncate(path.c_str(), 0);
    }
    const auto args = exec_argv({"logcat", "-v", "threadtime", "-b", "all"});
    const auto env = guest_env();
    const int out = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (out < 0) return false;
    // A marker per start: an empty file is then visibly a capture that never
    // wrote, rather than looking like a guest with nothing to say.
    const std::string marker = "--- logcat stream started\n";
    if (write(out, marker.data(), marker.size()) < 0) { /* the file is still usable */ }
    const pid_t pid = fork();
    if (pid == 0) {
        // No PDEATHSIG here: it fires when the *thread* that forked exits, and
        // poll() does not have to run on the same thread every time. teardown()
        // kills this explicitly, and the guest dies with the instance anyway.
        const int null_in = open("/dev/null", O_RDONLY);
        if (null_in >= 0) {
            dup2(null_in, 0);
            close(null_in);
        }
        dup2(out, 1);
        const int null_err = open("/dev/null", O_WRONLY);
        if (null_err >= 0) {
            dup2(null_err, 2);
            close(null_err);
        }
        close_other_fds();
        if (chdir(layout_.rootfs.c_str()) != 0) _exit(126);
        auto a = cstrings(args);
        auto e = cstrings(env);
        execve(a[0], a.data(), e.data());
        _exit(127);
    }
    close(out);
    if (pid < 0) return false;
    logcat_pid_ = pid;
    return true;
}

void Instance::capture_guest_diagnostics(const std::string& reason) {
    std::string status = "reason: " + reason + "\n";

    // logcat is the only place the framework says why it died. It answers while
    // the guest is up, even mid-boot, which is exactly when it is needed.
    // A labelled snapshot at this moment, next to the continuous stream rather
    // than over it.
    const ExecResult lc = exec({"logcat", "-d", "-t", "800", "-v", "threadtime"}, 15000);
    const std::string logcat_path = layout_.logs + "/logcat-tail.txt";
    if (!lc.output.empty()) {
        write_file(logcat_path, lc.output);
        status += "logcat: " + std::to_string(split_lines(lc.output).size()) + " line(s)\n";
    } else {
        std::string why = lc.error.empty() ? std::string() : "error: " + lc.error + "\n";
        if (lc.timed_out) why += "the guest did not answer within 15 s\n";
        write_file(logcat_path, "no logcat output\n" + why);
        std::string note = "logcat: EMPTY";
        if (lc.timed_out) note += " (timed out)";
        if (!lc.error.empty()) note += " (" + lc.error + ")";
        status += note + "\n";
    }

    // A native crash writes a tombstone into the guest's /data, which is this
    // instance's data directory on the host.
    const std::string tombstones = layout_.data + "/tombstones";
    std::string newest;
    time_t newest_time = 0;
    if (DIR* d = opendir(tombstones.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.rfind("tombstone", 0) != 0) continue;
            const std::string p = tombstones + "/" + n;
            struct stat st {};
            if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (newest.empty() || st.st_mtime >= newest_time) {
                newest = p;
                newest_time = st.st_mtime;
            }
        }
        closedir(d);
    }
    if (!newest.empty()) {
        const std::string name = newest.substr(newest.rfind('/') + 1);
        if (const auto text = read_file(newest)) {
            write_file(layout_.logs + "/tombstone-" + name + ".txt", *text);
            status += "tombstone: " + name + ", " + std::to_string(text->size()) + " bytes\n";
        } else {
            status += "tombstone: " + name + " present but unreadable\n";
        }
    } else {
        status += "tombstone: none in " + tombstones + "\n";
    }

    // A process that is up but wedged leaves no tombstone: system_server's
    // watchdog dumps its native stacks into the guest's /data/anr instead. When
    // SurfaceFlinger stops answering, that dump is the only place that names the
    // call it is stuck in.
    const std::string anr_dir = layout_.data + "/anr";
    std::string anr_newest;
    time_t anr_time = 0;
    if (DIR* d = opendir(anr_dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            const std::string p = anr_dir + "/" + n;
            struct stat st {};
            if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (anr_newest.empty() || st.st_mtime >= anr_time) {
                anr_newest = p;
                anr_time = st.st_mtime;
            }
        }
        closedir(d);
    }
    if (!anr_newest.empty()) {
        const std::string name = anr_newest.substr(anr_newest.rfind('/') + 1);
        if (const auto text = read_file(anr_newest)) {
            // The dump carries every thread of every process; the wedged process
            // and its main thread are at the head, so keep that much.
            const size_t keep = text->size() < 400u * 1024u ? text->size() : 400u * 1024u;
            write_file(layout_.logs + "/anr-" + name + ".txt", text->substr(0, keep));
            status += "anr: " + name + ", " + std::to_string(text->size()) + " bytes (" +
                      std::to_string(keep) + " kept)\n";
        } else {
            status += "anr: " + name + " present but unreadable\n";
        }
    } else {
        status += "anr: none in " + anr_dir + "\n";
    }

    // The kernel log already records every service death; keep the lines that
    // say which, so the reason does not have to be fished out of 6000 lines.
    std::string hits;
    if (const auto kmsg = read_file(layout_.rootfs + "/dev/kmsg")) {
        for (const auto& line : split_lines(*kmsg)) {
            if (line.find("exited") != std::string::npos || line.find("Abort message") != std::string::npos ||
                line.find("SIGSEGV") != std::string::npos || line.find("SIGABRT") != std::string::npos ||
                line.find("FATAL") != std::string::npos || line.find("died") != std::string::npos)
                hits += line + "\n";
        }
        write_file(layout_.logs + "/guest-exits.txt", hits.empty() ? "no service exit in the kernel log\n" : hits);
        status += "guest-exits: " + std::to_string(hits.empty() ? 0 : split_lines(hits).size()) + " line(s)\n";
    } else {
        status += "guest-exits: the kernel log is not readable\n";
    }

    // The linker config first stage would have generated: what an APEX library
    // is found through, and the first thing to look at when one is not.
    {
        std::string listing;
        for (const char* dir : {"/linkerconfig", "/linkerconfig/bootstrap"}) {
            const std::string p = layout_.rootfs + dir;
            listing += std::string(dir) + ":\n";
            if (DIR* d = opendir(p.c_str())) {
                while (dirent* e = readdir(d)) {
                    const std::string n = e->d_name;
                    if (n == "." || n == "..") continue;
                    struct stat st {};
                    if (stat((p + "/" + n).c_str(), &st) == 0 && S_ISREG(st.st_mode))
                        listing += "  " + n + " " + std::to_string((long long)st.st_size) + " bytes\n";
                    else
                        listing += "  " + n + "\n";
                }
                closedir(d);
            } else {
                listing += "  (missing)\n";
            }
        }
        write_file(layout_.logs + "/linkerconfig.txt", listing);
        status += "linkerconfig: see linkerconfig.txt\n";
    }

    // Magisk's own logs live inside the guest's filesystems, which are host
    // directories here. logcat's last 800 lines are mostly Fence spam, so the
    // probe's output (also written to /data/magisk-boot.log) is the only place
    // the boot stages' full story survives; copy the tail into logs/ so the
    // exported bundle carries it next to everything else.
    {
        const std::pair<std::string, const char*> gmagisk[] = {
            {layout_.data + "/magisk-boot.log", "magisk-boot.log"},
            {layout_.data + "/adb/magisk.log", "magisk.log"},
            {layout_.data + "/adb/magiskd.log", "magiskd.log"},
            {layout_.rootfs + "/cache/magisk.log", "magisk-cache.log"},
            {layout_.data + "/cache/magisk.log", "magisk-data-cache.log"},
        };
        for (const auto& [src, dst] : gmagisk) {
            const std::string text = tail_file(src, 3000, 512u * 1024u);
            if (!text.empty()) write_file(layout_.logs + "/" + dst, text);
        }
    }

    struct stat stream_st {};
    if (stat((layout_.logs + "/logcat.txt").c_str(), &stream_st) == 0)
        status += "stream: " + std::to_string(stream_st.st_size) + " bytes in logcat.txt\n";
    else
        status += "stream: logcat.txt does not exist\n";

    write_file(layout_.logs + "/diagnostics.txt", status);
}

std::string Instance::diagnostics() const {
    std::string out = std::string("Engine: rootless (tawcroot)\nState: ") + state_name(state_) + (booted_ ? ", booted" : "") + "\n";
    if (!error_.empty()) out += "Error: " + error_ + "\n";
    out += "Instance: " + layout_.work + "\n";
    const std::pair<const char*, size_t> logs[] = {
        {"prepare.log", 5}, {"init.log", 30}, {"binderd.log", 10}, {"vine_wl.log", 10}, {"vine_pulse.log", 5}, {"vine_kumquat.log", 10}, {"vulkan-probe.txt", 40}};
    for (const auto& [name, lines] : logs) {
        const std::string t = tail_file(layout_.logs + "/" + name, lines);
        if (!t.empty()) out += std::string("\n--- ") + name + "\n" + t;
    }
    const std::string kmsg = tail_file(layout_.rootfs + "/dev/kmsg", 40);
    if (!kmsg.empty()) out += "\n--- kmsg\n" + kmsg;
    // What the capture wrote, and whether it worked: an absent section is a
    // failure of collection and says so, rather than looking like a quiet guest.
    if (const auto status = read_file(layout_.logs + "/diagnostics.txt")) out += "\n--- capture\n" + *status;
    if (const auto exits = read_file(layout_.logs + "/guest-exits.txt")) out += "\n--- guest-exits\n" + *exits;
    if (const auto logcat = read_file(layout_.logs + "/logcat.txt"))
        out += "\n--- logcat (last 150 lines of the stream)\n" + tail_of(*logcat, 150);
    if (const auto snapshot = read_file(layout_.logs + "/logcat-tail.txt"))
        out += "\n--- logcat at the failure\n" + tail_of(*snapshot, 80);
    if (DIR* d = opendir(layout_.logs.c_str())) {
        std::string newest;
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.rfind("tombstone-", 0) == 0 && n.size() > 4 && n.compare(n.size() - 4, 4, ".txt") == 0) newest = n;
        }
        closedir(d);
        if (!newest.empty()) {
            if (const auto t = read_file(layout_.logs + "/" + newest)) out += "\n--- " + newest + "\n" + head_of(*t, 60);
        }
    }
    return out;
}

} // namespace vine::rootless

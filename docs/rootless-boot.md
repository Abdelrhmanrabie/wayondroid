# Rootless boot status (Waydroid LineageOS 20, on device)

Galaxy S24 (Android 17, kernel 6.1, 4K pages, arm64 only, SELinux
enforcing), app uid via `run-as`, `scripts/rootless/boot-init.sh`.

## Where it is

The guest boots to its lock screen and is usable through injected
input: a swipe unlocks to the launcher, taps open apps (Settings), HOME
and BACK work, and text typed into a search field arrives. init runs
the whole boot sequence, zygote forks system_server, SurfaceFlinger
composes in software (ANGLE on lavapipe) and Waydroid's hwcomposer
posts each frame as a `wl_shm` buffer to `vine_wl`, which writes it into
`w/vinefb`. Not stable yet, see the gaps below.

## Display path

- `vine_wl --socket w/run/wayland-0 --vinefb w/vinefb --create WxH`
  (`app/src/main/cpp/display/wayland/`): a small Wayland server for one
  client, Waydroid's hwcomposer in single-window mode. Globals
  wl_compositor, wl_shm, xdg_wm_base, wl_output, wl_seat (touch and
  keyboard); no subcompositor or viewporter, so the client stays on the
  single-surface path. `w/run` is bound to `/run/user/1000`.
- Input: `vine_wl --input w/input` takes the guest agent's lines
  (`touch`, `key`, `text`, as `GuestProtocol.kt` writes them) and sends
  them as wl_touch/wl_keyboard events; the hwcomposer writes evdev
  events into `/dev/input/wl_{touch,keyboard}_events` FIFOs, which the
  image's EventHub opens as `wayland_touch` and `wayland_keyboard`
  (Generic.kl). Android keycodes map to evdev codes below 239 (the
  hwcomposer's limit): APP_SWITCH has none. `vine_wl --send w/input
  LINE...` injects from a shell.
- `/vendor/waydroid.prop`, what Waydroid's host writes: gralloc
  `default`, egl `angle`, vulkan `lvp`, `sys.use_memfd=true`, GLES 3.2,
  `ro.sf.lcd_density`, plus `waydroid.background_start=false` (else the
  first window is destroyed and no frame is posted) and
  `waydroid.stub_sensors_hal=1` (else the sensors HAL never registers and
  system_server waits for it).

## Audio path

- `vine_pulse --socket w/run/pulse/native` (`app/src/main/cpp/audio/pulse/`):
  a small PulseAudio server (native protocol 32, no shared memory) for
  Waydroid's audio HAL, whose ALSA `pulse` plugin (libpulse 12) connects
  to `/run/user/1000/pulse/native`. Each playback stream plays through
  its own AAudio stream, each record stream captures through AAudio
  (silence when AAudio can't open it). Tested on the host with libpulse
  and the ALSA plugin; on device the server starts, but no stream has
  reached it yet (see the gaps).
- The image's `mediaserver` (`media.player`, `libmediaplayerservice`) is
  32-bit only, so on 64-bit-only hosts every `MediaPlayer` user waits
  for a service that never comes (ringtone previews hang Settings), and
  codec lists fall back to slow local lookups. Fixing that takes a
  64-bit-only image or 32-bit emulation.

## Rootfs preparation (host contract)

What the engine must do to an extracted image: the app's rootless engine
does it in `app/src/main/cpp/rootless/rootless_prep.cpp` before every
boot, the dev loop in `boot-init.sh`:

- Hosts without AArch32 (Exynos 2400 and other recent SoCs): rewrite the
  `ro.*.product.cpu.abilist*` props to 64-bit only and `ro.zygote` to
  `zygote64`; derive `init.zygote64.rc` from `init.zygote64_32.rc` minus
  `zygote_secondary`. Otherwise init runs 32-bit services
  (`boringssl_self_test32`, `reboot_on_failure`) that cannot exec.
- `/dev/{binder,hwbinder,vndbinder}` symlinks into `/dev/binderfs`:
  libbinder `access()`es the driver path before opening it.
- Bind host `/dev/ptmx` and `/dev/pts`: init's logwrapper needs a pty
  (linkerconfig, vdc), without which no linker namespaces get generated.
- Shared storage: Android 13 mounts `/storage/emulated` only through
  FUSE. `vine-rootless.rc` binds `/data/media` on `/mnt/user/0/emulated`
  and `/mnt/pass_through/0/emulated`, and `/mnt/user/0` on `/storage`, at
  post-fs-data (before zygote). `libvine_vold_shim`, preloaded into vold
  (`setenv LD_PRELOAD` added to vold.rc), hands out a socket holding a
  FUSE_INIT for `/dev/fuse` (MediaProvider's daemon starts on it and then
  idles) and turns vold's fuse mount and lower-directory binds into
  no-ops, so the volume reaches MOUNTED. tawcroot carries submounts along
  on `MS_BIND|MS_REC` (zygote's `/storage` bind) and maps an fd's path
  back through the newest bind of its directory, so real paths stay
  under `/storage/emulated`.
- lmkd: `/product/etc/init/vine-rootless.rc` replaces it with
  `vine_lmkd` (`app/src/main/cpp/rootless/vine_lmkd.c`). The real one
  needs PSI or memcg, both closed to apps; without any lmkd every oom-adj
  update stalls system_server for about 3 s, and without kills a guest
  (GApps above all) grows until the host's lmkd kills the whole app.
  vine_lmkd takes system_server's priorities and kills the least
  important cached app while the apps' private memory is over the
  instance's RAM (`--budget-mb`), or the host's MemAvailable is under
  1/8 of RAM (under 1/16, background apps too).
- Audio HAL: in 64_32 images Waydroid's service is 32-bit only. `vine_hal_service`
  (`rootless/hal_service.cpp`) registers the 64-bit passthrough
  implementations instead (audioserver and AudioService wait for them).
  `waydroid_arm64_only` images ship a 64-bit service (and a 64-bit
  mediaserver), which is kept.
- Hosts without AArch32 also drop the image's other 32-bit-only vendor
  services (64_32 images: omx, camera provider, cas): their rc files and
  VINTF entries go, so system_server does not wait forever for a
  declared IOmxStore and init does not keep restarting them. statsd is
  disabled (it cannot find libstatssocket and restarts every few
  seconds).
- No keychords: `vine-rootless.rc` overrides bugreport without its
  `keycodes`, else init opens the input FIFOs and blocks until the
  hwcomposer writes one. `/dev/input` starts empty each boot.
- Boot signal: `vine-rootless.rc` writes `/run/user/1000/boot_completed`
  on `sys.boot_completed=1`; the engine reports the instance running when
  it appears.
- Socket paths: an app data dir leaves no room in `sun_path` (108 bytes)
  for `<instance>/rootless/run/pulse/native` and the like. binderd,
  vine_wl and vine_pulse run with their cwd in `<instance>/rootless` and
  listen on relative paths; the binder shim connects through the bind's
  directory fd when the full path does not fit.
- First boot: seed `/data/system/appops.xml` with one op SystemUI
  watches (the system package's SYSTEM_ALERT_WINDOW). LineageOS 20's
  `AppOpsControllerImpl.fetchCurrentActiveOps` iterates
  `getPackagesForOps()` without a null check and SystemUI crash-loops
  while no app has used one of those ops.
- Start init with its cwd at the guest's `/`: services inherit it, and a
  cwd outside the view reads back as `getcwd` -ENOENT (libopenjdk crashes
  on it in `System_specialProperties`).
- Write files outside tawcroot with care: rc files must not be group or
  world writable (init skips them; app umask is 0), and absolute symlinks
  in the image (`/product`) resolve against the host there.
- Clear the previous boot's runtime state (`/dev/__properties__`,
  `/dev/cgroup_info`, ...) and tawcroot's per-session store files.

## tawcroot / binderd fixes this needed

- epoll_ctl on synthesized mountinfo fds used the x86_64 (packed)
  `epoll_event` layout on arm64, cutting `data` to 32 bits: init's
  MountHandler got a truncated pointer back and segfaulted.
- Denied `security.selinux` writes succeed without effect (restorecon in
  init/apexd treats the denial as fatal).
- `--all-caps`: fake capabilities start full instead of nspawn's set;
  init aborts services whose capset is refused (logd's CAP_SYSLOG).
- Fake securebits incl. `PR_SET_KEEPCAPS` (the host app's are locked).
- setrlimit/prlimit64 raising a hard limit past the host's clamp for a
  fake CAP_SYS_RESOURCE holder (bpfloader's 1 GiB RLIMIT_MEMLOCK).
- `/proc/self/stat` startstack is the guest's stack: bionic sizes the
  main thread's stack from it, and ART's stack guard failed.
- Emulated mount namespaces (`unshare(CLONE_NEWNS)`): zygote and every
  app fork unshare and mount privately.
- binderd: a dying process's last ref could wake the node's owner, whose
  read freed the node before the release finished (double free, killed
  binderd and with it every service).
- selinuxfs: `/sys/fs/selinux/{status,enforce}` read as permissive
  (installd and libselinux's status page).
- Netlink: denied binds succeed, and NFLOG/NETFILTER sockets get a
  loopback stub in init sessions (netd exits on either failure).
- `/proc/<pid>/status` shows virtual Uid/Gid: ActivityManager checks a
  provider host's Uid line, and detached SettingsProvider (hosted in
  system_server) as "crashing" without it.
- SO_PEERCRED reports the fake init as pid 1: init's property service
  took its own "restorecon done" set for a new request and looped
  forever, leaving vold (and system_server's unlock) waiting.
- Abstract unix sockets are one namespace for every app: each guest
  app's ADB-JDWP thread reached the host adbd's `@jdwp-control`, was
  refused and reconnected at once, burning the phone's CPU (adbd plus
  every guest app). An init session now prefixes its abstract names with
  `tawc<init pid>.`, invisibly to the guest.
- init spun a whole core: its MountHandler rewinds its /proc/mounts fd
  instead of reopening it, so the mount-change wake tawcroot emulates
  (an inotify watch, drained only on reopen) never cleared after the
  first change. A rewind (lseek, trapped on synthesized mount fds)
  now renders the table afresh and acknowledges the change, as the
  kernel does.
- set*id privilege followed euid 0 only: webview_zygote is not root but
  holds CAP_SETUID/CAP_SETGID (emulated) to move its children to
  isolated uids, and every WebView aborted on `setresgid(99001)`.
- llvmpipe's rasterizer threads now and then ran a shader whose JIT code
  was already released (SEGV_ACCERR in `llvmpipe-N`, taking
  SurfaceFlinger or SystemUI down); `vine-rootless.rc` exports
  `LP_NUM_THREADS=0` so drawing threads rasterize themselves.
- binderd freed a transaction's target node while the buffer still
  pointed at it (`free_buffer` then touched freed memory); a buffer now
  pins its target node.
- The binder shim's thread table lives in memory a vfork child shares: a
  child closing the binder fd (ART's Runtime.exec child closes every fd)
  tore down the parent's binder threads, which then failed with EIO
  (SurfaceFlinger aborted; init restarted zygote with it).

## Known gaps, next

- Now and then system_server's watchdog fired with ActivityManager's lock
  held by a binder thread in a oneway `scheduleStopService` that never
  completes (after an app death). Not seen since the target node fix
  above; binderd's SIGUSR1 state dump is the starting point if it returns.
- Some Waydroid vendor HALs are 32-bit only (camera, cas, media.omx): no
  camera on 64-bit-only hosts without a rebuild.
- mdnsd aborts on `FD_SET` with fd 1056+: guest-visible fds at or above
  tawcroot's reserved floor (1000) break `select()` users.
- statsd and others fail on missing `libstatssocket` (APEX libs not
  reachable in the default namespace) and on iptables.

## Android 10 (LineageOS 17.1): init segfaults right after the device tree

Symptom: with the rootfs staged and init execing correctly, the guest kernel log
shows `init second stage started!`, the `oom_score_adj` permission warning, and
`Using Android DT directory /proc/device-tree/firmware/android/`, and then
hundreds of repetitions of `Reboot ending, jumping to kernel` /
`reboot call returned: Function not implemented`. `init.log` ends with
`init exited: 139`.

The reboot is not a mount failure and not fs_mgr. Android 10's second stage does
not mount partitions at all - that is first stage, which we never run - so the
first thing it does after parsing the device tree is:

```c
// system/core/init/init.cpp (android-10.0.0)
property_set("ro.boottime.init", getenv("INIT_STARTED_AT"));
property_set("ro.boottime.init.selinux", getenv("INIT_SELINUX_TOOK"));
```

`property_set` is `uint32_t (*)(const std::string&, const std::string&)`, so a
null `getenv()` builds a `std::string` from NULL: `strlen(NULL)`, SIGSEGV. First
stage sets both variables (`first_stage_init.cpp`); we start init at
`second_stage`, so nothing does. The panic handler
(`InstallRebootSignalHandlers`, on in userdebug builds) catches the SIGSEGV,
calls `RebootSystem`, `reboot(2)` returns ENOSYS under the app's seccomp
policy, and `RebootSystem` calls `abort()`, which the same handler catches:
hence the spin, and hence the exit code 139.

Android 13's init guards both reads (`if (auto v = getenv(...); v)`), which is
exactly why the LineageOS 20 image boots with no first stage.

Fix: `Instance::guest_env()` now puts `INIT_STARTED_AT` (milliseconds from
`/proc/uptime`) and `INIT_SELINUX_TOOK=0` into the environment the engine hands
to init. Anything else that reads first-stage state would show up the same way,
so the next thing to check on a new image is what else its init expects from
first stage.

## 16 KB page size

Android 15+ devices can run a 16 KB kernel and Android 17 warns about libraries
that cannot be mapped there: a LOAD segment whose `p_align` is 4096 is a hard
wall. Every target in `app/src/main/cpp/CMakeLists.txt` is linked with
`-Wl,-z,max-page-size=16384` (now globally, via `add_link_options`), and so are
the binaries built outside CMake: `tawcroot/build.sh` (the engine and binderd),
`scripts/gpu/build-gfxstream-backend.sh` and
`scripts/gpu/build-mesa-gfxstream-android.sh` (the host renderer and the guest's
Vulkan HAL, the two that were genuinely unaligned). `scripts/check-16kb.sh`
prints the ELF alignment and the zip position of every library in a built APK,
and the workflow runs it after `assembleDebug`.

## 64-bit only images (LineageOS 17.1 on a kernel with no AArch32)

The 17.1 pair is a 64_32 build: `ro.zygote=zygote64_32`, `abilist`
`arm64-v8a,armeabi-v7a,armeabi`, and `init.zygote64_32.rc` starts a second,
32-bit zygote. Every 32-bit binary in the guest then fails with ENOEXEC and
`zygote_secondary`'s own `onrestart restart zygote` kills the 64-bit zygote
before boot finishes: the display connects, nothing ever draws.

That ENOEXEC is not the kernel. The guest runs inside tawcroot, which traps
every `execve` with seccomp and loads the executable itself: `loader_elf.c`
returns `TAWC_ENOEXEC` for anything whose `EI_CLASS` is not `ELFCLASS64`, and
`exec_handler.c` rejects an `e_machine` that is not the host's before that
(`loader_elf.h`: "We only do 64-bit ELF - ELFCLASS32 is rejected at parse
time"). The kernel never sees the 32-bit file, so its AArch32 support is
irrelevant - and the host usually does support it: the engine's own
`host_supports_aarch32()` said yes on the A34, which is why the 64-bit-only prep
path never ran there. A phone that advertises `armeabi-v7a` and still cannot run
`app_process32` inside the guest is showing the engine's limit, not the device's.

`logs/host.txt`, written by every prep, records which of the two a given run is
looking at: the host's abilist properties, `uname`, the AArch32 sysctls, the
kernel's `CONFIG_COMPAT` from `/proc/config.gz`, and the verdict.

`rom/patch_a10_64bit_only.py` fixes the image pair itself, with debugfs, at CI
time:

- `init.zygote64_32.rc` is truncated at the `zygote_secondary` service and
  written back under the same name *and* as `init.zygote64.rc`, so whichever
  name `ro.zygote` resolves to there is exactly one zygote;
- `/init.rc` loses its `start zygote_secondary` commands;
- `build.prop` in both images gets `ro.zygote=zygote64` and `arm64-v8a` as the
  only advertised ABI;
- every service file whose services are all 32-bit is removed, so init stops
  restarting binaries that cannot exec. In this pair that is nine files: the
  four system servers (media, mediadrm, drm, cameraserver) and five vendor HALs
  (audio@2.0, camera.provider@2.4, cas@1.1, drm@1.0, media.omx@1.0).

Consequence, and it is real: those subsystems do not exist on this build. The
image has no 64-bit replacement for any of them, so media/camera/DRM are gone
until an arm64-only image is built - but this is not a cost the patch adds. Those
binaries are 32-bit and could never exec under tawcroot; removing their service
files only stops init restarting them every few seconds. Getting them back means
a 32-bit ELF loader in the engine, not a different image. Audio is not reachable either, because the
engine stages its own 64-bit audio HAL only when it finds a 32-bit
`/vendor/bin/hw/android.hardware.audio.service`, a name this image does not use
(it ships `android.hardware.audio@2.0-service`).

The engine's own prep does the same 64-bit-only rewriting when it detects a host
without AArch32 (`props_64bit_only`, `zygote64_rc`, `drop_32bit_services`), and
now looks for the zygote rc in either layout. Doing it in the image as well
means the artifact is correct whatever the host detection decides.

## Where a boot stops dead, and the two container-hostile steps

A 20.0 run with the GPU on reaches `post-fs-data` and then nothing: the last
line init writes is the completion of

    exec 8 (/system/bin/vdc keymaster earlyBootEnded)

and no service is ever started again - not `logd-reinit`, not `apexd`'s
restart, not `zygote`. `surfaceflinger` therefore never registers, which is what
`system_server`'s watchdog reports. Reading the log correctly matters here: init
logs a command only when it *fails* or when it starts a service, so a silent
`guest-kmsg` does not mean init is idle, it means init is executing commands that
succeed. The last thing it says before the silence is
`Couldn't load property file '/data/local.prop'`, which init reaches at
`init.rc:718` (`load_persist_props`); everything after that line is either
silent-success or blocked.

`/data` in this guest is a userspace mount, not a block device. The kernel says
so in the same log: `restorecon /data` and `chmod 0770 /cache` both fail with
`Operation not supported on transport endpoint` (ENOTSUP), the answer a
userspace filesystem gives for an xattr or ioctl it does not implement. That
makes init's `mkdir ... encryption=Require` lines the only blocking candidates in
that region: each one asks the filesystem for an fscrypt policy, the mount does
not support fscrypt, and the request has nowhere to go. There is also no fscrypt
key and no working keymaster in this guest (`vdc keymaster earlyBootEnded` fails
with `-68`), so no policy init installs could ever be used.

`patch_init_rc_for_container()` in `rootless_prep.cpp` therefore rewrites the
image's own `/system/etc/init/hw/init.rc` at prep time:

- every `encryption=Require` and `encryption=DeleteIfNecessary` becomes
  `encryption=None`, so init never asks a userspace mount for a policy;
- kmsg markers are written around `mark_post_data`, the keymaster exec,
  `load_persist_props`, the `load_persist_props_action` trigger and
  `restart apexd`, and at both `on zygote-start` sections, so the next bundle
  names the exact command instead of ending in silence;
- nothing else in the file changes, and the rewrite is idempotent (a second prep
  sees its own marker and leaves the file alone). What happened is recorded in
  `logs/init-rc.txt`.

The markers are the honest part of this fix: the ENOTSUP evidence points at the
fscrypt lines, but only the next `guest-kmsg` can say which command was last. If
the bundle comes back with `after restart apexd` and `zygote-start` and still no
zygote, the stall is past this action and belongs to the next one.

## mdnsd, and guest fds above FD_SETSIZE

Two tombstones in the same bundle are `mdnsd` aborting in bionic's
`__FD_SET_chk`: it hands `select()` an fd of 1024 or more. The fd is not mdnsd's
own - it is tawcroot's numbering. `TAWCROOT_RESERVED_FD_BASE` is 1000
(`tawcroot/include/fdtab.h`) and `tawcroot_fd_reserve()` moves fds up to that
floor with `F_DUPFD_CLOEXEC`, so a guest process can be handed a descriptor in
the 1000+ range; the SIGSYS handler protects that range precisely because the
guest is expected to see it. Any guest library built with `_FORTIFY_SOURCE` that
puts such an fd into an `fd_set` aborts instead of returning `EBADF`, and mdnsd
does exactly that.

mdnsd is mDNS discovery: in a container with no network discovery to do, it
cannot do anything useful, and it was the only process observed tripping the
limit. The injected rc now overrides the service with a stub
(`/system/bin/sh -c "exit 0"`), so a client that asks init to start it gets a
service that exits instead of one that aborts on every start. The underlying
engine behaviour is unchanged and still worth fixing properly: a guest-visible fd
should be handed out below `FD_SETSIZE`, either by lowering the reserved floor or
by duplicating a reserved fd back down before returning it to the guest.

Both changes are in `rootless_prep.cpp`, and the tree is compile-checked outside
the NDK: every `.cpp` this branch touches passes
`g++ -std=c++17 -fsyntax-only -Wall -Wextra -Wpedantic -Wshadow` with stub
`jni.h`, `android/log.h`, `android/hardware_buffer.h`, `android/native_window*.h`
and `sys/system_properties.h` standing in for the NDK's, which is the same
warning set the Gradle build uses. It catches scope and shadowing errors before
CI does; it does not replace the CI build.

## SurfaceFlinger does start; it wedges in graphics init

Once init gets past `post-fs-data` (see above), the guest looks like this: zygote
up, `system_server` up and reaching DisplayManagerService, hwcomposer up with
wayland connected, and `system_server` waiting for SurfaceFlinger once a second.
It is easy to read that as "init never started SurfaceFlinger". It did:

    I SurfaceFlinger: Using HWComposer service: default
    I SurfaceFlinger: SurfaceFlinger is starting
    D RenderEngine: Threaded RenderEngine with SkiaGL Backend
    D libEGL  : loaded /vendor/lib64/egl/libEGL_angle.so
    D libEGL  : dlopen (libGLESv2_angle.so) success
    <nothing, for the rest of the run>

SurfaceFlinger is `class core animation`, so `class_start core` starts it early.
It then blocks inside EGL initialisation on ANGLE, whose Vulkan backend talks to
the guest's gfxstream driver, and it never reaches the point where it registers
its AIDL service. `vine_kumquat.log` holds one line, `listening on
kumquat-gpu-0`, and no client connection: the guest's Vulkan HAL hangs before it
opens the socket, so this is a guest-side gfxstream init hang, not composition
and not init.

Two things follow from that, and both are in the prep now.

`surfaceflinger.rc` in this image has the service and its three pdx sockets but
no `interface aidl SurfaceFlinger` line. Without it init does not know the
service answers to that name, so every `ctl.interface_start aidl/SurfaceFlinger`
from servicemanager fails with 0x20 ("Could not find 'aidl/SurfaceFlinger'") and
the lazy start path is dead. Prep adds the line through `with_service_option`,
which is idempotent and leaves the rest of the file alone.

A wedged process leaves no tombstone. system_server's watchdog dumps the native
stacks of whatever stops answering into the guest's `/data/anr`, and that dump is
the only place that names the frame SurfaceFlinger is stuck in. Diagnostics now
carry the newest `/data/anr` file (400 KB of it, which is the wedged process and
its main thread) next to the tombstones.

## /linkerconfig and /dev/cpuset

The image ships no `ld.config` anywhere except inside two APEXes, and its
`/linkerconfig` is an empty directory: on a device first stage's linkerconfig
fills it. It does ship `/system/etc/linker.config.pb`, so the guest's own
`linkerconfig` has its input and our early-init exec of it should produce
`/linkerconfig/ld.config.txt`. An extraction that only creates the directories it
has files for can drop an empty one, which leaves linkerconfig with nowhere to
write - it exits 0 and says nothing. Prep now creates `/linkerconfig` and
`/linkerconfig/bootstrap`, and diagnostics list what is in them
(`logs/linkerconfig.txt`).

The missing config does not stop SurfaceFlinger: the linker falls back to the
default namespace config compiled into it, which is enough for `/system` and
`/vendor` libraries - SurfaceFlinger loaded `/vendor/lib64/egl/libEGL_angle.so`
without it. What it does break is libraries inside APEXes, because those need a
generated APEX namespace: statsd dies on `libstatssocket.so` for exactly that
reason.

`/dev/cpuset` is not mounted in the container, so init cannot apply task
profiles and says so (`Failed to apply SFRenderEnginePolicy task profile`). It is
a warning: SurfaceFlinger runs at normal priority instead of a boosted one. It
does not block anything, and it is not fixed here - mounting a cgroup v1 layout
for a guest on an Android 15 host is its own job.

## The kumquat handshake, and what the log now says

The ANR dump of the wedged SurfaceFlinger names the chain exactly:

    SkiaGLRenderEngine::create -> eglInitialize (ANGLE) -> volkGetInstanceVersion
    -> EnumerateInstanceVersion -> OpenHAL -> recvmsg  [vulkan.gfxstream.so]

So the guest wrote its first request to the GPU socket and is waiting for a reply
that never comes. `vine_kumquat.log` held one line for the whole run, which
cannot distinguish an unaccepted client from a blocked server.

Reading the server explains why that is the blind spot: `Kumquat::run` accepts a
GPU client and then builds the host renderer *inside* that branch, on the event
loop, before it ever reads the request. `KumquatGpu::new` builds a `Rutabaga`
with `set_use_egl(true)`, i.e. it initialises the host's Vulkan (the phone's
Mali driver, inside the app process). While that runs, nothing is logged, nothing
is read, and the guest sits in `recvmsg` - indistinguishable from an idle
server. `08-log-the-gpu-handshake.patch` makes it visible:

- the loop waits with a 5 s timeout and logs a heartbeat every 30 s: connections,
  requests served, renderer up or not. No heartbeat at all means a handler is
  blocking the loop; heartbeats with no accept mean the guest never reached us;
- both listeners log every accept, and `vine_kumquat` logs the three socket paths
  it was given (gpu, gralloc, ahb) so they can be compared with the guest's
  `VIRTGPU_KUMQUAT_GPU_SOCKET`;
- the renderer build is bracketed with `building the host renderer`, `renderer up
  in N ms` or the error, and a build that has not returned keeps printing
  `renderer still building (N s)` every 5 s;
- a failed build now closes only that client's socket instead of `?`-ing out of
  `run()` and taking the server down, so the guest's HAL reports the failure
  instead of waiting forever;
- every served request is logged with its duration, and gralloc ops other than
  the per-frame TRANSFER are logged by op number.

What this does not do is make the guest itself time out: that lives in the
guest's gfxstream HAL, and it is only worth patching once the log says whether
the block is ours (host renderer build) or the guest's (wrong socket, or a
request the server never reads).

## One run has to be enough: the build, the stacks, the probe

Three rounds of "one more log line, one more run" is a bad trade for him, so
this bundle is built to decide the next move in a single run.

Inside the build, every boundary we own now prints a timestamped step: capset
mask, fence handler, `RutabagaBuilder::build`, and - in rutabaga's gfxstream
backend - the single `stream_renderer_init` call that does all of the host's
Vulkan work, with its return code and duration. A step whose exit line never
appears is the one that hangs, and `renderer still building (N ms), last step N`
keeps saying where we are.

The part that ends the guessing is the stack dump. At 20 s and again at 60 s the
watchdog unwinds every thread of the process through libutils'
`dump_backtrace_to_file` - the unwinder debuggerd uses, resolved with dlopen so
the binary does not depend on it - one header per tid, straight into
`vine_kumquat.log`. If the build hangs, the log names the frame. Every way the
dump can fail (no libutils, no symbol, no stderr) is its own line, because a
dump that silently does nothing is worse than none.

At `VINE_GPU_BUILD_TIMEOUT_MS` (default 60 s) the watchdog logs the step it
reached and shuts down that client's socket. The guest's Vulkan HAL then reports
a failure instead of waiting forever, and the server process stays up for the
next client. The heartbeat, accept and per-request lines from the previous round
are unchanged.

`vulkan_probe()` (diagnostics/vulkan_probe.cpp) answers the other half of the
question from inside the same process, without a guest: it loads libvulkan.so
and libEGL.so with dlopen, spells out the small slice of the Vulkan and EGL ABI
it needs so it does not depend on the NDK headers, and walks instance, physical
devices (name, api version, driver version, vendor, device id), queue families,
logical device, then EGL display, config and context - each step logged with
milliseconds and entry/exit. Vulkan and EGL run on their own threads so a hang
in one cannot hide the other, the whole probe has a deadline, and it ends with a
summary: finished or not, and the last step it reached. Prep runs it when the
GPU is on, writes `logs/vulkan-probe.txt`, and diagnostics carry it.

Read together, one run separates the three cases: the probe failing (the phone's
driver cannot come up in this process), the probe passing while the build hangs
(gfxstream's sequence, and the stack dump names where), or both passing (the
guest, not the host).

## The hang is inside stream_renderer_init, and gfxstream picks the wrong renderer

The stack and the probe together narrowed it: the phone's Vulkan and EGL come up
inside the app process in under a second (instance, "Mali-G68 MC4", api 1.3.278,
a device, an EGL context), while the GPU server hangs inside
`stream_renderer_init`. Reading that function explains how a working driver and a
hang fit together:

    stream_renderer_init -> GetRenderer -> InitRenderer
        vkDispatch
        gfxstream::initLibrary()            // a dlopen
        MaybeConfigureRenderer(...)
        sRendererLibrary->initRenderer(...) // the Vulkan/EGL renderer
        FrameBuffer::waitUntilInitialized() // no timeout upstream

`MaybeConfigureRenderer` reads `ANDROID_EMU_RENDERER` and, when it is unset,
configures the library for `swiftshader_indirect`. This build ships no
SwiftShader, so that selection can only fail - and `waitUntilInitialized` has no
timeout, so a renderer that failed to initialise reads as a hang instead of an
error. That is the shape of the failure we have been chasing.

So the GPU server now sets `ANDROID_EMU_RENDERER=host` when the caller has not,
which is the phone's own Vulkan. The gfxstream backend logs the selection either
way (`06-name-each-step-of-the-host-renderer-build.patch`), and brackets
`vkDispatch`, `initLibrary`, `initRenderer` with its return value, and the frame
buffer wait, so if a later step hangs the log says which one.

Two more corrections from the same round. The watchdog's "last step" was reading
a counter that only the kumquat crate wrote, so it kept saying 2 while gfxstream
was inside step 3; there is one counter in rutabaga_gfx now, written from both
sides. And the stack dump assumed libutils exports `dump_backtrace_to_file`,
which it does not on this device: the dump now falls back to a SIGUSR1 into each
thread whose handler unwinds with `_Unwind_Backtrace`, printing raw program
counters next to `/proc/self/maps`.

The hwcomposer crash in the same run (`eglInitialize` failing, then a null
dereference inside the guest's own `libEGL`) is downstream of this: the composer
is the vendor image's `android.hardware.graphics.composer@2.1-service`, which we
do not build, so it is not ours to guard - it goes away with a renderer that
comes up.

## It was never a hang: initRenderer returns null, and nobody was told

With `ANDROID_EMU_RENDERER=host` in place the log finally says what happens:

    gfxstream renderer from ANDROID_EMU_RENDERER=host
    InitRenderer: initRenderer entering (1280x1024, flags 0x80000061)
    InitRenderer: initRenderer returned null
    GetRenderer: waiting for the frame buffer

So the renderer fails, and `FrameBuffer::waitUntilInitialized()` - which has no
timeout and can only be signalled by a renderer that exists - turns that failure
into a minute-long wait. Two things follow, and both are in the tree now.

`07-a-null-renderer-fails-instead-of-waiting.patch` returns from `GetRenderer`
as soon as the renderer is null, so `stream_renderer_init` returns `-EINVAL`, the
client's socket closes and the guest reports the failure in about a second.

`11-surface-gfxstreams-own-errors.patch` installs the debug handler gfxstream
reports through. Without one, every message was dropped, which is how a null
renderer managed to fail without a single line. Its errors, warnings and info
now land in `vine_kumquat.log` next to everything else, so the next failure says
why - a missing extension, a feature the driver does not expose, or an object
that could not be created.

The probe now answers the extension question before the guest is involved: it
prints every instance and device extension the driver offers, checks them
against the set gfxstream enables at the pinned commit
(`host/vulkan/vk_common_operations.cpp`: the five `VK_KHR_*_capabilities`/surface
instance extensions, and `VK_KHR_swapchain`, `VK_KHR_external_memory`,
`VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`,
`VK_ANDROID_external_memory_android_hardware_buffer` at device level), creates a
device with the ones that are present, and ends with either "device created with
gfxstream's requirement set" or the names that are missing.

## The dispatch table was empty because we gave gfxstream a driver, not a loader

With gfxstream's own errors in the log the failure is exact:

    gfxstream info: SharedLibrary::open for [.../rootless/vkicd/vulkan.mali.so]
    gfxstream info: Added library: .../rootless/vkicd/vulkan.mali.so
    gfxstream error: [vk_common_operations.cpp(771)] Dispatch is invalid.

The GPU server was launched with `ANDROID_EMU_VK_LOADER_PATH` pointing at the
staged copy of the vendor driver. gfxstream treats that variable as the path of
a *loader*, and a raw ICD is not one: it dlopened, was logged as added, and
exported none of `vkEnumerateInstanceExtensionProperties`, `vkGetInstanceProcAddr`
or `vkGetDeviceProcAddr`, so every dispatch slot stayed null.

The platform loader is a loader, and it is the one the probe already brought an
instance, a physical device, a logical device and an EGL context up through: it
reads `/vendor/etc/vulkan/icd.d` and opens the vendor driver itself, in the same
process. `launch_services` now prefers `/system/lib64/libvulkan.so`, falls back
to the vendor driver's own path, and only then to the staged copy, and records
which one it chose in `logs/vulkan-driver.txt`.

`08-name-the-missing-dispatch-entry-point.patch` makes the failure say which
part is missing next time: `vkDispatchValid` prints the three pointers it checks
when they are all null, and `SharedLibraries::dlsym` says so explicitly when a
loaded library exports neither loader entry point.

## The renderer comes up; the compositor picks a memory type the driver lacks

With the platform loader in place the host renderer initialises for the first
time and the frame buffer comes up. What follows is smaller and nastier:

    gfxstream error: [compositor_vk.cpp(1102)] Failed to find memory type for creating buffer.
    gfxstream InitRenderer: initRenderer returned a renderer

and then ten SurfaceFlinger tombstones in the guest, all in ANGLE's buffer path.
`createBuffer` returns `std::nullopt` when the requested memory properties are
absent - Mali-G68 has no host-visible+coherent type for every buffer use - and
its callers take `.value()` on the result, so a miss does not fail the
compositor, it hands back a garbage handle that the guest dereferences.

`09-fall-back-to-a-real-memory-type.patch` makes `createBuffer` dump the device's
memory-type table once (count, flags and heap per type), then walk down
host-visible+coherent, host-visible, host-visible+cached, device-local and
finally any type, logging which one it took and why. The nullopt path stays as
the last resort, unreachable unless the driver reports no usable type at all.
The same patch prints the names behind "Warning: Vulkan 1.0 APIs missing from
instance", which decides whether the instance was created wrong or the driver
simply lacks an entry point.

If SurfaceFlinger still dies after this, the Vulkan compositor is the wrong
target for this driver and the half-mode is the answer: Mesa/llvmpipe for the
render engine with `gralloc.vine` kept for composition, behind the GPU toggle.
That is a guest-side change (`ro.hardware.egl=mesa` with `gralloc=vine`), and it
costs CPU rasterisation of every app frame while composition stays on the host.

## The GLES path: the guest's GLES on the host's GLES

Everything above this section is the Vulkan road: the guest's ANGLE talks Vulkan
to gfxstream's host renderer, which talks to the host's Vulkan, and its compositor
then asks for memory types Mali does not have. Other projects do not work that
way, and gfxstream does not have to either: its `EglOnEgl` renderer runs the
guest's GLES calls on the host's own EGL/GLES, which is the path every driver
supports.

Turning it on takes three pieces, all in this bundle:

- `scripts/gpu/build-gfxstream-backend.sh` builds the host backend with
  `-Ddecoders=gles,vulkan` (it was Vulkan-only), and adds a second pass that
  builds gfxstream's **guest GLES encoder** (`-Dgfxstream-build=guest
  -Ddecoders=gles`) and stages whatever EGL/GLES libraries it produces into the
  APK's library directory. A guest encoder that fails to build only logs a
  warning: the APK still ships, on the Vulkan path.
- `vine_kumquat` now negotiates `gfxstream-gles` first (then
  `gfxstream-vulkan`), sets `ANDROID_EGL_ON_EGL=1` because gfxstream's host only
  takes the EGL path when it is set, and logs the capset it asked for.
  `VINE_GPU_CAPS` overrides the list.
- prep stages the guest encoder into `/vendor/lib64/egl/libEGL_gfxstream.so` when
  it is present and puts `gfxstream` first in the EGL driver order, so
  `ro.hardware.egl=gfxstream` in the guest. ANGLE stays as the fallback.

The Vulkan compositor keeps its memory-type fix and stays available through
`VINE_GPU_CAPS=gfxstream-vulkan`; it is no longer the default. What to look for
in the log: `capset gfxstream-gles:gfxstream-vulkan`, gfxstream's own line about
the renderer it built, `frame buffer initialized`, and then whether
SurfaceFlinger registers.

## The decoder list, and why the link failed

Switching the host build from `-Ddecoders=auto` to `-Ddecoders=gles,vulkan` broke
the link:

    ld.lld: error: undefined symbol:
      gfxstream::renderControl_decoder_context_t::decode(void*, unsigned long, ...)

gfxstream builds that decoder only under the composer decoder
(`host/meson.build`: `if use_composer: subdir('renderControl_dec')`), and the host
backend links against it once GLES is enabled. `auto` happens to mean
`gles,vulkan,composer`, which is why the old build linked: the GLES decoder was
already in it, and the script's header ("Vulkan-only, no GLES") was stale. The
explicit list now names all three, so the requirement is visible rather than
implied by an `auto`.

Two checks keep that class of failure out of CI: the script warns before the
link if the build graph has no renderControl decoder, and after the build it
runs `nm -D` on `libgfxstream_backend.so` and fails with the symbol names if any
`gfxstream` symbol is still undefined, or if the entry points the server calls
(`stream_renderer_init`, `stream_renderer_resource_create`,
`stream_renderer_create_blob`) are missing.

# wayondroid — handoff

Everything a new developer needs to continue this fork without re-deriving what
was already learned the hard way. Written 2 Jan 2027, at the point where the GPU
path works, root inside the guest works, and the last Magisk fix is built but
not yet booted.

Repo: https://github.com/Abdelrhmanrabie/wayondroid (public, fork of
https://github.com/yoro1836/wayondroid)
Working branch: `wayondroid-bench`

---

## 1. What the project is

An Android app that boots a full Waydroid LineageOS 20 (Android 13) guest
rootless on the phone — no host root, no KVM — through `tawcroot` (its own ELF
loader and syscall layer), `binderd`, and `gfxstream` over `vine_kumquat` for
graphics. The guest screen is drawn inside the app.

The owner's goals, in his own priority order:

1. A real, working Magisk inside the guest (modules, root) — the most important.
2. WhatsApp installed, registered and able to play video inside the guest.
3. Light on the phone, comparable to the closed apps (Virtual Master, VPhoneOS).
4. Free, his own, no subscription.

Device under test: Samsung Galaxy A34 5G (SM-A346E), MediaTek Dimensity 1080,
**Mali-G68 MC4**, Android 17 host, 64+32-bit ABIs, unrooted and not rootable
(Samsung removed OEM unlocking), Shizuku available at uid 2000, 4 KB pages.
The guest is `waydroid_arm64_only` LineageOS 20, because the engine's loader is
64-bit only and Waydroid ships an arm64-only image only for Android 13.

## 2. How work flows

* Everything is pushed to `wayondroid-bench`. GitHub Actions
  (`.github/workflows/wayondroid-bench.yml`) runs three jobs on every push:
  `apk` (debug APK with the FPS overlay), `rom` (vanilla `.vrom`),
  `rom-a13-magisk` (the slim Android 13 image with Magisk injected).
* Artifacts are published to release tags, so the URLs are stable:
  * APK: `releases/download/bench-apk/app-debug.apk`
  * Magisk ROM: `releases/download/a13-magisk-slim/waydroid-lineage20-magisk-slim.vrom`
* The owner downloads the `.vrom` (about 633 MB) and imports it in the app. A
  `.vrom` download is expensive for him, so **batch ROM changes**: anything that
  can be made fetchable at boot should be, and only real image changes should
  cost a download.
* A failed job publishes its log to the orphan branch `ci-log` as `ci.log`
  (`raw.githubusercontent.com/Abdelrhmanrabie/wayondroid/ci-log/ci.log`) because
  reading a job log through the API needs admin rights. Always read that first
  when a build fails.
* The APK can be pushed by the owner himself; the ROM is built only in CI,
  because injecting into `system.img` needs a Linux host with loopback ext4.

## 3. Graphics — solved, do not regress it

`app/src/main/cpp/rootless/gpu_path.h` holds the whole map. Short version:

* Two possible guest EGL paths. **ANGLE over gfxstream's Vulkan HAL** is the only
  one that can ever hand out a zero-copy buffer, and it **does not work on this
  image**: the tombstone is a SIGSEGV in the image's own `libGLESv2_angle.so`
  (`gl::VertexArray::detachBuffer` from `GL_DeleteBuffers` inside Skia's
  `GrGLBuffer::Make`). The RenderEngine Vulkan backend is not an option either —
  this Android 13 branch rejects `skiavkthreaded` with "Unrecognized
  RenderEngineType"; only `gles`, `threaded`, `skiagl`, `skiaglthreaded` exist.
* **gfxstream's own GLES encoder (EglOnEgl)** is the path that works. The host
  runs `ANDROID_EGL_ON_EGL=1` with `VINE_GPU_CAPS=gfxstream-gles`; the guest's
  GLES is forwarded to the host's GLES. Confirmed in the log:
  `EglOnEgl: enabled` and `Graphics Adapter Android Emulator OpenGL ES Translator
  (Mali-G68 MC4)`, guest boots to the launcher, zero fatals.
* The cost is **one full readback per frame**, which is what the owner feels as a
  few milliseconds of touch latency. That is not fixable in this path.
* **Zero-copy is closed with evidence, not abandoned.** The AHB is allocated by
  the Mali driver during host export; gfxstream never allocates it, so there is
  no usage flag of ours to set. The clean shared-memory route needs
  `VK_EXT_external_memory_host`, which the phone's driver does not expose (145
  enumerated extensions, not one of them). A server-side copy is the same cost we
  already pay. Do not spend builds on this again on this image.
* `kStageGlesEncoder` used to be a compile-time constant. It is now
  `gpu_path::stage_gles_encoder(bool vulkan_requested)`, fed from a `vulkan` key
  on the start request → `InstanceConfig::vulkan` → `PrepOptions::vulkan`, and
  exposed as a switch in Settings ("Vulkan rendering (experimental)", off by
  default). `VineVMManager.fail()` turns the switch back off when a start fails
  while it is on, because the two paths cannot be swapped inside a running guest.
  **Vulkan on this image still crashes**; the switch exists for the day the base
  image moves to Android 14, which does have the RenderEngine Vulkan backend.

## 4. Magisk — how it is injected, and what is still broken

### Injection (works)

`rom/magisk_inject.py` takes the Magisk APK, extracts its binaries, and writes
them into `system.img` with `debugfs` (no mount needed):
`/system/etc/init/magisk/` (payload + `install.sh` + `boot.sh` +
`install-app.sh` + the APK), `/sbin/magisk`, an init rc that runs `boot.sh` at
`post-fs-data`, on `vold.decrypt=trigger_restart_framework`, and at
`boot-complete`, and `/system/bin/su` + `/system/bin/magisk` as two-line
wrappers.

Facts that cost a lot of builds — keep them:

* **magiskd refuses to start unless `/proc/self/exe` lives inside the magisk
  tmp dir** (`daemon.rs`, `connect_daemon`: "Start daemon on magisk tmpfs"). The
  payload is therefore copied to `/debug_ramdisk/` (a real directory), and
  `/debug_ramdisk/.magisk` is created, which is what `get_magisk_tmp()` picks.
  `/sbin` and symlinks do not work — `/proc/self/exe` resolves them back.
* **magiskd binds `<tmp>/…/device/socket` and `UnixListener` does not create
  parents.** `.magisk/device` and `.magisk/worker` must exist before the daemon
  starts, or the daemon logs "daemon started" and dies on the bind while the
  client retries forever (that is the rc=124 seen for hours).
* **The magic mount happens in magiskd's `post-fs-data` stage, i.e.
  `magisk --post-fs-data`.** `boot.sh` used to start the daemon and never call
  it, so no module could ever mount. It is called now, bounded at 60 s.
* **SELinux is permissive in this container** (`enforce=0`), so `magiskpolicy
  --live` is useless here and was the step that hung `post-fs-data` once. Do not
  call it.
* **Every step in `post-fs-data` must be under `timeout`.** `post-fs-data` is a
  blocking trigger in init; one hung command is a guest that never reaches the
  desktop.
* **The guest's rootfs is a host directory passed through, and it does not
  behave like a real kernel filesystem for `chmod` and `mount`.** As root with
  full caps (`CapEff 000001ffffff`), `chmod` and bind mounts inside it fail with
  `EACCES`. The fix that works is a **tmpfs mounted on `/debug_ramdisk/.magisk`
  before the daemon starts**, with `device/` and `worker/` created inside it.
* **Mount that tmpfs exactly once.** It sits in `boot.sh`'s common preamble,
  which runs for every stage; mounting unconditionally gave each stage a fresh
  empty tmpfs and wiped the daemon's socket and the module mounts three times a
  boot (`02:22:10 mount` → `02:22:11 "No daemon is currently running!"`). It is
  guarded by a `/proc/mounts` check now — keep the guard.
* **The Magisk app finds the daemon by calling `su` from `PATH`.** Without
  `/system/bin/su` it reports `Installed: N/A` against a daemon that is running
  perfectly well. That is why the wrappers exist.
* **"Direct install" / "Update" in the app can never work here** and fails with
  "Unable to detect target image": it patches a `boot.img`, and this Magisk is
  injected into the image. Tell users to ignore that button.
* **`pm install` of the APK from `/data/local/tmp` fails** because the directory
  is `0771 shell:shell` and `system_server` cannot traverse it. `chmod 755` on
  the directory plus `chmod 644` on the file is the fix; the SELinux label
  (`chcon u:object_r:apk_data_file:s0`) was only half of it.
* **Zygisk needs the same mounts as the magic mount.** With them failing, a
  zygisk module (`zygisk_vector`) made magiskd's `libzygisk.so` mount fail, the
  zygote died, and the guest soft-rebooted on every app start. With the tmpfs in
  place this should now work; it is **not yet verified**.

### Boot safety net

`boot.sh` writes `/data/adb/.boot-attempt` at `post-fs-data` and removes it at
`boot-complete`. If it is still there on the next boot, the previous boot never
finished and every module gets a `.disable` file, which magiskd honours. There
is no recovery key in a container, so this is the only way out of a bad module.

### Diagnostics that cost the owner nothing

`rom/magisk-probe.sh` is **fetched from the branch at `boot-complete`** and run
by `boot.sh`, so it can be changed and used without a new `.vrom`. It prints
what root can do (`unshare -m`, tmpfs mount, caps), the magisk tmp state, the
mount list, `magisk -V`, `su -c id`, `magisk.db` settings, and a late
`magisk --post-fs-data` run. Extend this file first for anything that can be
answered at boot.

## 5. Where it stands, and what is left

Verified by log on 2 Jan 2027, from the guest's own exported log bundle:

* `EglOnEgl: enabled`, renderer `Mali-G68 MC4`, guest boots to the launcher, no
  tombstones, no fatal signals. GPU: **working**.
* `magisk -V` → `29000`, `ps` shows the magisk daemon, `su -c id` →
  `uid=0(root) gid=0(root)`. Root: **working**.
* `unshare -m` rc=0 and `mount -t tmpfs` rc=0 as root: the container can do
  what module mounting needs.
* The Magisk app showed `Installed 29.0 (29000)`, `Zygisk: No`, `Ramdisk: Yes`
  once the wrappers were in place.

**Not yet verified (the immediate work):**

1. The last build (`760ced2`) mounts the tmpfs once. Boot it and confirm the
   app keeps showing `Installed 29.0` after a reboot, and that `magisk -V`
   answers at every stage, not only at `post-fs-data`.
2. With that stable, install a module and confirm the mounts appear in
   `/proc/mounts` and the module's files show up over `/system`.
3. Then Zygisk and a zygisk module, watching for a zygote crash.
4. Then the Magisk app installing itself at boot (`install-app.sh`), so the
   user never has to sideload it.
5. Then the owner's real goal: WhatsApp inside the guest, with root, and video
   playback.

**Performance, still open:** the guest feels a few milliseconds behind the
touch. The cause is the per-frame readback in the GLES encoder, not logging and
not scheduling. Do not chase it with log level changes. The only real fixes are
a zero-copy path (needs a newer base image with a Vulkan RenderEngine, see
section 3) or upstream work in the engine.

## 6. Other projects worth taking code or ideas from

Compared so far: **MagiskOnWSA only, and it is a different design.** Everything
above was otherwise derived from this tree, from Magisk's own source (v30.7, the
Rust rewrite — `native/src/core/daemon.rs`, `bootstages.rs`, `magisk.rs`), and
from the guest's logs.

What MagiskOnWSA actually does (read 2 Jan 2027, `scripts/build.sh`): it
repacks the WSA **initrd** with `magiskboot cpio` — moving `/init` to
`/wsainit`, linking `/lspinit` to `/init`, adding `/magiskinit`, and shipping the
payload as `overlay.d/sbin/magisk64.xz` with an `init.lsp.magisk.rc` that only
runs a `post-fs-data.sh`. In other words **magiskinit is the init there**, which
is Magisk's intended flow: magiskinit does pre-init mounts, sets up the tmp dir
and hands over to the real init.

That path is not available to us: a Waydroid `.vrom` has no initrd, the guest's
init is `/system/bin/init` inside the system image, and the engine launches it
directly. Replacing it with magiskinit would be a rewrite of the boot with a
high chance of a guest that does not start, for a problem we have already
solved by hand (daemon from init.rc, tmpfs tmp dir, `post-fs-data` stage called
explicitly). **Conclusion: read it for how Magisk expects to be booted, take no
code from it unless the base image changes to something with an initrd.**

Still worth reading before the next big step, in order of expected value:

1. **MagiskOnWSA / WSABuilds** (`LSPosed/MagiskOnWSA`) — the closest solved
   problem to ours: injecting Magisk into a *virtualised* Android image that has
   no real boot partition, and keeping it working across updates. Their
   injection and their handling of `post-fs-data` in a container is the single
   most useful reference for section 4.
2. **waydroid-magisk** (`Casuals/waydroid-magisk` and forks) — patches exactly
   the Waydroid LineageOS images we boot, for a host that does have root. Useful
   for which init rc hooks it uses and where it puts `/data/adb`.
3. **Waydroid itself** — the reference for how a LineageOS image expects
   `/data`, `init.rc` and `bootanim`; our `patch_init_rc_for_container` should
   stay close to their assumptions.
4. **redroid** — runs the same LineageOS images containerised with a real
   kernel; its Docker/init arrangement shows which init stages can be skipped
   and how `/data/adb` is persisted.
5. **Cuttlefish / Android emulator images** — the reference implementation for
   gfxstream host/guest pairs, useful if the renderer ever moves past this fork.
6. **Anbox / Anbox Cloud** — older, but its binder and container plumbing is
   still the clearest write-up of what a rootless Android guest can and cannot
   do.

Closed competitors (Virtual Master, VPhoneOS, VMOS) are useful only as a feature
checklist, not as code.

## 7. Ground rules that keep this work honest

* Read the guest's log bundle before changing anything. It carries the probe
  output, the magisk log, `guest-exits`, ANRs and tombstones.
* One change per build where possible, and say in the commit message **what the
  log said** that justified it. Every fix above was found that way.
* Anything that can be answered at boot by `magisk-probe.sh` should not cost the
  owner a 633 MB download.
* Keep `docs`/commit history in English; talk to the owner in Egyptian Arabic.
